#include <cassert>
#include <fcntl.h>
#include <folly/logging/xlog.h>
#include <memory>
#include <optional>
#include <utility>

#include "common/kv/ITransaction.h"
#include "common/utils/Result.h"
#include "fbs/meta/Common.h"
#include "meta/components/SessionManager.h"
#include "meta/store/DirEntry.h"
#include "meta/store/MetaStore.h"
#include "meta/store/Operation.h"
#include "meta/store/PathResolve.h"
#include "meta/store/Utils.h"
#include "meta/store/ops/CreateReplay.h"
#include "meta/store/ops/SetAttr.h"

#define BEGIN_WRITE()                                                                              \
  if (this->isReadOnly()) {                                                                        \
    auto msg = fmt::format("Op {}{} shouldn't be readonly!", MetaSerde<>::getRpcName(req_), req_); \
    XLOG(DFATAL, msg);                                                                             \
    co_return makeError(MetaCode::kFoundBug, std::move(msg));                                      \
  }                                                                                                \
  auto &rwTxn = dynamic_cast<IReadWriteTransaction &>(txn);

namespace hf3fs::meta::server {
monitor::CountRecorder openWrite("meta_server.open_write");

/** MetaStore::open */
template <typename Req, typename Rsp>
class OpenOp : public Operation<Rsp> {
 public:
  OpenOp(MetaStore &meta, Req &req)
      : Operation<Rsp>(meta),
        req_(req) {}

  OPERATION_TAGS(req_);

  bool isReadOnly() final {
    return !req_.session.has_value() && req_.flags.accessType() == AccessType::READ && !req_.flags.contains(O_TRUNC) &&
           !req_.flags.contains(O_CREAT);
  }

  CoTryTask<Rsp> run(IReadWriteTransaction &txn) final {
    XLOGF(DBG, "OpenOp: {}", req_);

    CHECK_REQUEST(req_);
    inodeWritten_ = false;

    if (!req_.path.path.has_value()) {
      // open by inodeId
      auto inode =
          co_await this->resolve(txn, req_.user)
              .inode(req_.path, AtFlags(AT_SYMLINK_FOLLOW) /* open/create follow symlink*/, true /* checkRefCnt */);
      CO_RETURN_ON_ERROR(inode);
      auto rsp = co_await openExists(txn, std::nullopt, std::move(*inode), this->config().check_file_hole());
      CO_RETURN_ON_ERROR(rsp);
      co_await label(txn, *rsp, false);
      co_return rsp;
    } else {
      // Open by path; truncation is performed by the client on the existing inode.
      auto resolveResult = co_await this->resolve(txn, req_.user).path(req_.path, AtFlags(AT_SYMLINK_FOLLOW));
      CO_RETURN_ON_ERROR(resolveResult);
      auto &entry = resolveResult->dirEntry;
      if (!entry.has_value()) {
        if constexpr (std::is_same_v<Req, CreateReq>) {
          req_.path = PathAt(resolveResult->getParentId(), req_.path.path->filename());
        }
        co_return makeError(MetaCode::kNotFound);
      }
      assert(!entry->isSymlink());
      auto inode = co_await entry->snapshotLoadInode(txn);
      CO_RETURN_ON_ERROR(inode);
      // Only the request's own entry labels it; a followed symlink led elsewhere.
      const bool ownEntry = entry->parent == req_.path.parent && entry->name == req_.path.path->native();
      auto rsp = co_await openExists(txn, std::move(*entry), std::move(*inode), this->config().check_file_hole());
      CO_RETURN_ON_ERROR(rsp);
      co_await label(txn, *rsp, ownEntry);
      co_return rsp;
    }
  }

  // Conditional-stat labels of an inode (and its entry) this attempt read but
  // did not write: the value at the attempt's read version. A written inode is
  // left unlabeled; its commit version is known only after the reply is built.
  CoTask<void> label(IReadWriteTransaction &txn, Rsp &rsp, bool ownEntry) {
    // Only fetch the version here when the reply can carry a cache label.
    if (inodeWritten_ || !this->meta_.readCache()) co_return;
    auto version = co_await txn.getReadVersion();  // already known after the reads
    if (!version || *version <= 0) co_return;
    rsp.version = this->meta_.labelOf(rsp.stat, *version);
    if (ownEntry) rsp.entryVersion = rsp.version;
  }

  CoTryTask<Rsp> openExists(IReadWriteTransaction &txn, std::optional<DirEntry> entry, Inode inode, bool checkHole) {
    XLOGF(DBG, "inode {}", inode);
    assert(!entry.has_value() || inode.id == entry->id);
    bool replay = false;
    if constexpr (std::is_same_v<Req, CreateReq>) {
      // A detached parent hides its children before target-specific errors,
      // including O_EXCL, just as the parent-inode batch path does.
      if (needsParentCheck(entry)) CO_RETURN_ON_ERROR(co_await checkParent(txn, *entry));
      replay = entry && isCreateReplay(*entry, req_);
    }
    CO_RETURN_ON_ERROR(req_.checkInodeFeatures(inode));
    if (req_.flags.contains(O_EXCL) && !replay) {
      co_return makeError(MetaCode::kExists);
    }

    switch (inode.getType()) {
      case InodeType::Directory:
        co_return openExistsDirectory(inode);
      case InodeType::File:
        co_return co_await openExistsFile(txn, entry, inode, checkHole, replay);
      case InodeType::Special:
        // the kernel serves FIFOs and sockets itself, nothing to open on 3FS
        co_return makeError(MetaCode::kNotFile, fmt::format("inode {} is a special file", inode.id));
      default:
        XLOGF(FATAL, "inode {} invalide type {}", inode, (int)inode.getType());
    }
  }

  Result<Rsp> openExistsDirectory(Inode &inode) {
    XLOGF_IF(FATAL, !inode.isDirectory(), "Inode {} is not directory", inode);
    if (req_.flags.accessType() != AccessType::READ || req_.flags.contains(O_TRUNC) || std::is_same_v<Req, CreateReq>) {
      return makeError(MetaCode::kIsDirectory);
    }
    RETURN_ON_ERROR(inode.acl.checkPermission(req_.user, req_.flags.accessType()));
    return Rsp(std::move(inode), false);
  }

  bool needsParentCheck(const std::optional<DirEntry> &entry) const {
    return entry && entry->parent != InodeId::root() &&
           (std::is_same_v<Req, CreateReq> || req_.flags.accessType() != AccessType::READ ||
            req_.flags.contains(O_TRUNC));
  }

  CoTryTask<void> checkParent(IReadOnlyTransaction &txn, const DirEntry &entry) {
    auto parent = co_await Inode::snapshotLoad(txn, entry.parent);
    CO_RETURN_ON_ERROR(parent);
    if (!parent->has_value() || !(*parent)->nlink) {
      co_return makeError(MetaCode::kNotFound, fmt::format("{}, parent directory {} is removed", entry, entry.parent));
    }
    co_return Void{};
  }

  CoTryTask<Rsp> openExistsFile(IReadWriteTransaction &txn,
                                std::optional<DirEntry> &entry,
                                Inode &inode,
                                bool checkHole,
                                bool replay) {
    XLOGF_IF(FATAL, !inode.isFile(), "Inode {} is not file", inode);

    bool dirty = false;

    // check permission
    if (req_.flags.contains(O_DIRECTORY)) {
      co_return makeError(MetaCode::kNotDirectory);
    }
    if (req_.flags.accessType() != AccessType::READ && (inode.acl.iflags & FS_IMMUTABLE_FL)) {
      co_return makeError(MetaCode::kNoPermission, fmt::format("FS_IMMUTABLE_FL set on inode {}", inode.id));
    }
    if (req_.flags.accessType() != AccessType::READ &&
        inode.asFile().secondaryLayoutStatus == SecondaryLayoutStatus::MIGRATING) {
      co_return makeError(MetaCode::kNoPermission, fmt::format("{} is migrating", inode.id));
    }
    if (!replay) {
      CO_RETURN_ON_ERROR(inode.acl.checkPermission(req_.user, req_.flags.accessType()));
    }

    // Create checked its parent before inspecting the target. Ordinary opens
    // retain their existing checks and read-only detached-directory semantics.
    if constexpr (!std::is_same_v<Req, CreateReq>) {
      if (needsParentCheck(entry)) CO_RETURN_ON_ERROR(co_await checkParent(txn, *entry));
    }

    // check hole
    auto rdonly = req_.flags.accessType() == AccessType::READ;
    if (rdonly && inode.asFile().hasHole() && checkHole) {
      XLOGF(WARN, "Inode {} contains hole, don't allow O_RDONLY", inode.id);
      co_return makeError(MetaCode::kFileHasHole);
    }

    if constexpr (std::is_same_v<Req, CreateReq>) {
      if (replay) {
        auto changed = co_await prepareCreateReplay(txn, inode, req_);
        CO_RETURN_ON_ERROR(changed);
        if (*changed) {
          inodeWritten_ = true;
          CO_RETURN_ON_ERROR(co_await inode.store(txn));
        }
        co_return Rsp(std::move(inode), false /* needTruncate */);
      }
    }

    // handle otrunc
    bool otrunc = req_.flags.contains(O_TRUNC);
    XLOGF(DBG, "inode {}, otrunc {}", inode, otrunc);
    if (!rdonly) dirty |= SetAttr::killPrivileges(inode, req_.user, this->now());

    if (!rdonly) {
      if (req_.session.has_value()) {
        BEGIN_WRITE();
        auto session = co_await createSession(rwTxn, inode, req_.flags);
        CO_RETURN_ON_ERROR(session);
        dirty |= *session;
      } else {
        // Revoke the credential visible in this snapshot. The read conflict protects transactions
        // that write. An otherwise read-only open can be ordered before a concurrent grant.
        CO_RETURN_ON_ERROR(checkSessionlessWrite(this->config()));
        CO_RETURN_ON_ERROR(co_await inode.addIntoReadConflict(txn));
        dirty |= std::exchange(inode.asFile().exclusiveWriteToken, std::nullopt).has_value();
        openWrite.addSample(1);
        addOpenWriteEvent(inode, req_.flags);
      }

      if (!req_.dynStripe && inode.asFile().dynStripe && inode.asFile().dynStripe < inode.asFile().layout.stripeSize) {
        inode.asFile().dynStripe = 0;
        dirty = true;
      }
    }

    if (dirty) {
      BEGIN_WRITE();
      inodeWritten_ = true;
      CO_RETURN_ON_ERROR(co_await inode.addIntoReadConflict(rwTxn));
      CO_RETURN_ON_ERROR(co_await inode.store(rwTxn));
    }

    XLOGF(DBG, "inode {}, otrunc {}", inode, otrunc);

    auto token = otrunc ? inode.asFile().exclusiveWriteToken : std::nullopt;
    co_return Rsp(std::move(inode), otrunc, token);
  }

  CoTryTask<bool> createSession(IReadWriteTransaction &txn, Inode &inode, OpenFlags oflags) {
    if (!inode.isFile()) {
      assert(false);
      co_return makeError(MetaCode::kNotFile);
    }
    if (!req_.session.has_value()) {
      co_return false;
    }

    auto session = FileSession::create(inode.id, req_.session.value());
    // Only an O_TRUNC open is granted the writer credential for now.
    const bool grant = oflags.contains(O_TRUNC) && this->config().otrunc_completion_hint();
    auto updated = co_await session.storeForOpen(txn, inode, grant);
    CO_RETURN_ON_ERROR(updated);
    openWrite.addSample(1);
    addOpenWriteEvent(inode, oflags);
    co_return *updated;
  }

  void addOpenWriteEvent(const Inode &inode, OpenFlags oflags) {
    this->addEvent(Event::Type::OpenWrite)
        .addField("inode", inode.id)
        .addField("owner", inode.acl.uid)
        .addField("user", req_.user.uid)
        .addField("host", req_.client.hostname)
        .addRequestIps(req_)
        .addField("length", inode.asFile().length)
        .addField("truncateVer", inode.asFile().truncateVer)
        .addField("dynStripe", inode.asFile().dynStripe)
        .addField("otrunc", oflags.contains(O_TRUNC));
    this->addTrace(
        MetaEventTrace{
            .eventType = Event::Type::OpenWrite,
            .inodeId = inode.id,
            .ownerId = inode.acl.uid,
            .userId = req_.user.uid,
            .client = req_.client,
            .length = inode.asFile().length,
            .truncateVer = inode.asFile().truncateVer,
            .dynStripe = inode.asFile().dynStripe,
            .oflags = oflags,
        },
        req_);
  }

 private:
  Req &req_;
  bool inodeWritten_ = false;  // in this attempt
};

MetaStore::OpPtr<OpenRsp> MetaStore::open(OpenReq &req) {
  return std::make_unique<OpenOp<OpenReq, OpenRsp>>(*this, req);
}

MetaStore::OpPtr<CreateRsp> MetaStore::tryOpen(CreateReq &req) {
  return std::make_unique<OpenOp<CreateReq, CreateRsp>>(*this, req);
}

}  // namespace hf3fs::meta::server
