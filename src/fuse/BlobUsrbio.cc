#include "fuse/BlobUsrbio.h"

#include <folly/experimental/coro/Collect.h>
#include <map>
#include <vector>

#include "client/blobdir/PutSession.h"
#include "common/utils/StatusCode.h"
#include "fuse/AsyncFuse.h"
#include "fuse/BlobDir.h"
#include "fuse/BlobUsrbioRecord.h"
#include "fuse/virt/BlobDirNode.h"
#include "fuse/virt/BlobUsrbioNode.h"

namespace hf3fs::fuse {
namespace {

using blobdir::BlobDirectory;

// Blob operations of one ring job in flight at once.
constexpr size_t kConcurrency = 64;

struct Op {
  BlobUsrbioIo *io;
  BlobUsrbioRecord record;
  const meta::Inode *dir;  // owned by the job's DirCache
};

// A read of the current generation; ESTALE when it is replaced or deleted meanwhile.
CoTryTask<uint64_t> readOne(FuseClients &d, const meta::UserInfo &ui, const Op &op) {
  const auto &layout = op.dir->asDirectory().layout;
  auto attr = co_await d.blobDir->statBlob(ui, op.dir->id, layout, op.record.name);
  CO_RETURN_ON_ERROR(attr);
  if (!*attr) {
    co_return makeError(MetaCode::kNotFound, "blob not found");
  }
  if ((*attr)->length > kBlobUsrbioMaxLength) {
    co_return makeError(MetaCode::kFileTooLarge, "blob exceeds the 4 GiB USRBIO limit");
  }
  auto read = co_await d.blobDir->readBlob(ui,
                                           op.dir->id,
                                           layout,
                                           op.record.name,
                                           **attr,
                                           op.record.blobOff,
                                           op.record.data,
                                           op.record.dataLen,
                                           op.io->buffer);
  if (!read.hasError()) {
    setBlobUsrbioLength(op.io->record, uint32_t((*attr)->length));
  }
  co_return read;
}

// A whole-blob put straight from the ring buffer.
CoTryTask<uint64_t> putOne(FuseClients &d, const meta::UserInfo &ui, const Op &op) {
  const auto started = boottimeNow();
  const auto &dir = op.dir->asDirectory();
  const auto mode =
      op.record.op == HF3FS_BLOB_IO_PUT_EXCL ? BlobDirectory::PutMode::kFailIfExists : BlobDirectory::PutMode::kReplace;
  auto session = co_await d.blobDir->beginPut(ui,
                                              op.dir->id,
                                              dir.layout,
                                              op.record.name,
                                              mode,
                                              std::nullopt,
                                              d.config->blob_dir().enable_commit_marker(),
                                              BlobDirectory::putDataLayout(dir));
  CO_RETURN_ON_ERROR(session);
  // The commit gate of the kernel path's puts: the
  // session age cap the scrub's stale-uuid TTL relies on, and, as puts bypass meta, an
  // index only in a directory confirmed alive after the data phase, or directory GC
  // could miss it.
  auto committed =
      co_await session->commitWhole(op.record.data, op.record.dataLen, op.io->buffer, [&]() -> CoTryTask<void> {
        if (boottimeNow() - started > d.config->blob_dir().max_put_duration()) {
          co_return makeError(MetaCode::kOperationTimeout, "blob put exceeded max_put_duration");
        }
        co_return co_await d.ensureBlobDirAlive(op.dir->id, ui);
      });
  if (committed.hasError() && BlobDirectory::isAlreadyExists(committed.error().code())) {
    co_return makeError(MetaCode::kExists, "blob already exists");
  }
  CO_RETURN_ON_ERROR(committed);
  co_return op.record.dataLen;
}

CoTryTask<uint64_t> deleteOne(FuseClients &d, const meta::UserInfo &ui, const Op &op) {
  auto removed = co_await d.blobDir->removeBlob(ui, op.dir->id, op.dir->asDirectory().layout, op.record.name);
  CO_RETURN_ON_ERROR(removed);
  if (!*removed) {
    co_return makeError(MetaCode::kNotFound, "blob not found");
  }
  co_return 0;
}

CoTask<void> runOne(FuseClients &d, const meta::UserInfo &ui, const Op &op) {
  auto result = op.record.op == HF3FS_BLOB_IO_READ     ? co_await readOne(d, ui, op)
                : op.record.op == HF3FS_BLOB_IO_DELETE ? co_await deleteOne(d, ui, op)
                                                       : co_await putOne(d, ui, op);
  op.io->result = result.hasError() ? -static_cast<ssize_t>(result.error().code()) : static_cast<ssize_t>(*result);
}

// A directory looked up once per ring job: its SQEs usually all target the same one.
struct CachedDir {
  std::shared_ptr<RcInode> rcinode;  // set unless inode has an error
  Result<meta::Inode> inode;
};
using DirCache = std::map<meta::InodeId, CachedDir>;

// The record of `io`, checked against the ring direction, the user's opens of the
// control file and the directory ACL.
CoTryTask<Op> prepare(const meta::UserInfo &ui, bool forRead, BlobUsrbioIo &io, DirCache &dirs) {
  auto record = parseBlobUsrbioRecord(io.record, io.length, io.fileOff, forRead);
  CO_RETURN_ON_ERROR(record);
  const auto dirId = BlobUsrbioNode::dirOf(meta::InodeId(io.fileIid));
  auto it = dirs.find(dirId);
  if (it == dirs.end()) {
    std::shared_ptr<RcInode> rcinode;
    auto inode = co_await blobDirInode(dirId, false, &rcinode);
    it = dirs.emplace(dirId, CachedDir{std::move(rcinode), std::move(inode)}).first;
  }
  const auto &[rcinode, dir] = it->second;
  CO_RETURN_ON_ERROR(dir);
  // The submission id is caller-controlled. Like the files of other SQEs, the directory
  // must be held open by the ring's user (through its control file, so the kernel checked
  // the path to it); the directory ACL is checked again like the path operation's.
  const auto access = record->op == HF3FS_BLOB_IO_READ
                          ? meta::AccessType::EXEC
                          : meta::AccessType(meta::AccessType::WRITE | meta::AccessType::EXEC);
  if (!rcinode->userOpens.allows(ui.uid, forRead)) {
    co_return makeError(MetaCode::kNoPermission, "the ring's user does not hold the blob usrbio file open");
  }
  CO_RETURN_ON_ERROR(dir->acl.checkPermission(ui, access));
  co_return Op{&io, std::move(*record), &*dir};
}

}  // namespace

CoTask<void> processBlobUsrbio(const meta::UserInfo &ui, bool forRead, std::span<BlobUsrbioIo> ios) {
  auto &d = AsyncFuse::getFuseClientsInstance();
  if (!d.blobDirActive()) {
    for (auto &io : ios) io.result = -static_cast<ssize_t>(MetaCode::kNotFound);
    co_return;
  }
  std::vector<Op> ops;
  ops.reserve(ios.size());
  DirCache dirs;
  for (auto &io : ios) {
    auto op = co_await prepare(ui, forRead, io, dirs);
    if (op.hasError()) {
      io.result = -static_cast<ssize_t>(op.error().code());
    } else {
      ops.push_back(std::move(*op));
    }
  }
  // Each op runs the single-blob protocol; the storage client batches its chunk IOs.
  std::vector<CoTask<void>> tasks;
  tasks.reserve(ops.size());
  for (const auto &op : ops) tasks.push_back(runOne(d, ui, op));
  co_await folly::coro::collectAllWindowed(std::move(tasks), kConcurrency);
}

}  // namespace hf3fs::fuse
