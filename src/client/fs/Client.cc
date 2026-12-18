#include "Client.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <folly/ScopeGuard.h>
#include <folly/container/EvictingCacheMap.h>
#include <folly/hash/Hash.h>
#include <limits>
#include <mutex>
#include <sys/stat.h>

#include "BlobScan.h"
#include "client/blobdir/PutSession.h"
#include "client/meta/MetaClientImpl.h"
#include "client/mgmtd/MgmtdClientForAdmin.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/serde/Serde.h"
#include "common/utils/LogCommands.h"
#include "common/utils/Result.h"
#include "common/utils/SysResource.h"
#include "core/user_token/UserToken.h"
#include "fbs/core/user/User.h"
#include "fbs/mgmtd/RoutingInfo.h"
#include "stubs/common/RealStubFactory.h"
#include "stubs/mgmtd/MgmtdServiceStub.h"

namespace hf3fs::client::fs {

namespace {

// Meta's ".." resolver can pair the parent's inode id with the child's ACL.
// Reject literal parent components in native open. Symlink targets and other
// namespace methods still use meta resolution; this is not a subtree boundary.
bool hasParentReference(const Path &path) {
  return std::any_of(path.begin(), path.end(), [](const Path &component) { return component.native() == ".."; });
}

// FUSE's attribute/entry TTLs live in the kernel. Native callers keep a bounded
// cache here instead, without sharing authorization results between identities.
class StatCache {
 public:
  StatCache(Duration ttl, size_t capacity)
      : ttl_(ttl),
        entries_(capacity) {}

  CoTryTask<meta::Inode> stat(meta::client::MetaClient &meta,
                              const flat::UserInfo &user,
                              const Path &path,
                              bool follow) {
    if (ttl_ == 0_s) co_return co_await meta.stat(user, meta::InodeId::root(), path, follow);

    Key key{user, path, follow};
    // Like FUSE, entries age from query issue, not reply.
    const auto issued = RelativeTime::now();
    uint64_t generation;
    {
      std::lock_guard lock(mutex_);
      auto it = entries_.find(key);
      if (it != entries_.end() && issued - it->second.issued < ttl_) co_return it->second.inode;
      generation = generation_;
    }

    auto result = co_await meta.stat(user, meta::InodeId::root(), path, follow);
    if (result) {
      std::lock_guard lock(mutex_);
      // A reply issued before a local mutation must not repopulate the cache.
      if (generation == generation_) entries_.set(key, Entry{*result, issued});
    }
    co_return result;
  }

  void invalidate() {
    std::lock_guard lock(mutex_);
    ++generation_;
    // Clearing all keys handles aliases, hardlinks and renamed/deleted subtrees.
    entries_.clear();
  }

 private:
  struct Key {
    flat::UserInfo user;
    Path path;
    bool follow;
    bool operator==(const Key &other) const {
      return user == other.user && path.native() == other.path.native() && follow == other.follow;
    }
  };
  struct Hash {
    size_t operator()(const Key &key) const {
      return folly::hash::hash_combine(key.user.uid.toUnderType(),
                                       key.user.gid.toUnderType(),
                                       std::string_view(key.path.native()),
                                       key.follow);
    }
  };
  struct Entry {
    meta::Inode inode;
    RelativeTime issued;
  };

  const Duration ttl_;
  std::mutex mutex_;
  uint64_t generation_ = 0;
  folly::EvictingCacheMap<Key, Entry, Hash> entries_;
};

// Calls makeIO(chainId, chunkId, chunkOffset, length, buffer) for the next batch of [offset, end)
// and advances offset. IOs stay within one chunk, the RDMA buffer and the storage per-IO byte limit.
template <typename MakeIO>
Result<Void> planBatch(const meta::Inode &inode,
                       const flat::RoutingInfo &routing,
                       net::RDMABuf &buffer,
                       uint64_t maxIoBytes,
                       uint64_t &offset,
                       uint64_t end,
                       MakeIO &&makeIO) {
  if (!maxIoBytes) return makeError(StorageClientCode::kInvalidArg, "max_batch_bytes = 0");
  const auto &file = inode.asFile();
  const uint64_t chunkSize = file.layout.chunkSize;
  for (uint64_t bufferOffset = 0; offset < end && bufferOffset < buffer.size();) {
    auto chainId = file.getChainId(inode, offset, routing);
    RETURN_ON_ERROR(chainId);
    auto chunkId = file.getChunkId(inode.id, offset);
    RETURN_ON_ERROR(chunkId);
    const uint64_t chunkOffset = offset % chunkSize;
    const uint64_t length = std::min({chunkSize - chunkOffset, end - offset, buffer.size() - bufferOffset, maxIoBytes});
    makeIO(*chainId, storage::ChunkId(*chunkId), chunkOffset, length, buffer.ptr() + bufferOffset);
    offset += length;
    bufferOffset += length;
  }
  return Void{};
}

}  // namespace

flat::Uid Client::defaultUid = flat::Uid{getuid()};
flat::Gid Client::defaultGid = flat::Gid{getgid()};
std::vector<flat::Gid> Client::defaultGids = [] {
  static_assert(sizeof(gid_t) == sizeof(flat::Gid));
  std::vector<flat::Gid> out(getgroups(0, nullptr));
  getgroups(out.size(), reinterpret_cast<gid_t *>(out.data()));
  return out;
}();

struct Inner {
  explicit Inner(std::shared_ptr<const Client::Config> config)
      : config(std::move(config)),
        statCache(this->config->metadata_cache_ttl(), this->config->metadata_cache_capacity()) {}
  ~Inner() { stop(); }

  std::shared_ptr<const Client::Config> config;
  ClientId clientId;
  flat::UserInfo userInfo;
  std::shared_ptr<net::Client> client;
  std::shared_ptr<MgmtdClientForAdmin> mgmtd;
  std::shared_ptr<meta::client::MetaClient> meta;
  std::shared_ptr<storage::client::StorageClient> storage;
  std::shared_ptr<net::RDMABufPool> rdmabufPool;
  std::unique_ptr<blobdir::BlobDirectory> blobs;
  StatCache statCache;
  std::atomic<bool> stopped{false};

  void stop() {
    if (stopped.exchange(true)) return;
    if (meta) meta->stop();
    if (storage) storage->stop();
    if (mgmtd) folly::coro::blockingWait(mgmtd->stop());
    if (client) client->stopAndJoin();
  }

  CoTryTask<meta::Inode> open(const flat::UserInfo &user,
                              meta::InodeId parent,
                              const Path &path,
                              int flags,
                              meta::Permission perm,
                              std::optional<meta::client::SessionId> sessionId) {
    if (!(flags & O_NOFOLLOW)) {
      if (flags & O_CREAT) co_return co_await meta->create(user, parent, path, sessionId, perm, flags);
      co_return co_await meta->open(user, parent, path, sessionId, flags);
    }
    // Meta's path-based open follows symlinks regardless of O_NOFOLLOW. Pin an
    // existing regular file by inode instead. Single-name exclusive create goes
    // directly to the parent's batch operation, which never follows a symlink.
    auto existing = co_await meta->stat(user, parent, path, false);
    if (!existing && existing.error().code() == MetaCode::kNotFound && (flags & O_CREAT)) {
      auto created = co_await meta->create(user, parent, path, sessionId, perm, flags | O_EXCL);
      if (created || created.error().code() != MetaCode::kExists || (flags & O_EXCL)) co_return created;
      // Another creator won; open its file without following the final component.
      existing = co_await meta->stat(user, parent, path, false);
    }
    CO_RETURN_ON_ERROR(existing);
    if (flags & O_EXCL) co_return makeError(MetaCode::kExists);
    if (existing->isSymlink()) co_return makeError(MetaCode::kTooManySymlinks);
    // Meta rejects writable path opens under a deleted directory, but not inode opens.
    if ((flags & O_ACCMODE) != O_RDONLY) {
      auto directory = co_await meta->stat(user, parent, std::nullopt, false);
      CO_RETURN_ON_ERROR(directory);
      if (!directory->nlink) co_return makeError(MetaCode::kNotFound, "parent directory was deleted");
    }
    co_return co_await meta->open(user, existing->id, std::nullopt, sessionId, flags & ~(O_CREAT | O_NOFOLLOW));
  }
};

namespace {

CoTryTask<meta::Inode> checkBlobDirectory(std::shared_ptr<Inner> inner,
                                          flat::UserInfo user,
                                          meta::InodeId inode,
                                          meta::AccessType access,
                                          std::optional<meta::Layout> expectedLayout,
                                          bool removing = false) {
  if (!inner) co_return makeError(StatusCode::kIOError, "filesystem client not started");
  if (inner->stopped.load()) co_return makeError(StatusCode::kIOError, "filesystem client stopped");
  if (!inner->blobs)
    co_return makeError(StatusCode::kNotSupported, "storage backend does not support blob directories");
  if (removing) access = meta::AccessType(access | meta::AccessType::WRITE | meta::AccessType::EXEC);
  if (access & meta::AccessType::WRITE) {
    // readonly is server-local and is not serialized back by stat().
    const auto token = core::decodeUserToken(user.token);
    if (user.readonly || (token && token->readonly)) {
      co_return makeError(StatusCode::kReadOnlyMode, "read-only blob identity");
    }
  }
  const auto requestedAt = BootClock::now();
  auto current = co_await inner->meta->stat(user, inode, std::nullopt, false);
  CO_RETURN_ON_ERROR(current);
  if (!current->nlink) co_return makeError(MetaCode::kNotFound, "blob directory was deleted");
  if (!current->isBlobDir()) co_return makeError(MetaCode::kNotDirectory, "not a blob directory");
  CO_RETURN_ON_ERROR(blobdir::BlobDirectory::checkDirFormat(*current));
  if (expectedLayout && current->asDirectory().layout != *expectedLayout) {
    co_return makeError(MetaCode::kInvalidFileLayout, "blob directory layout changed");
  }
  if (BootClock::now() - requestedAt > inner->config->blob_dir_stat_max_age()) {
    co_return makeError(MetaCode::kOperationTimeout, "blob directory stat exceeded blob_dir_stat_max_age");
  }
  if (removing && (current->acl.perm & S_ISVTX) && !user.isRoot() && user.uid != current->acl.uid) {
    co_return makeError(MetaCode::kNoPermission, "sticky blob directory owned by another user");
  }
  CO_RETURN_ON_ERROR(current->acl.checkPermission(user, access));
  co_return std::move(*current);
}

// Returns the checked directory inode.
CoTryTask<meta::Inode> checkBlobPut(std::shared_ptr<Inner> inner,
                                    flat::UserInfo user,
                                    meta::InodeId inode,
                                    meta::Layout layout,
                                    BootTime openedAt) {
  if (!inner) co_return makeError(StatusCode::kIOError, "filesystem client not started");
  if (inner->stopped.load()) co_return makeError(StatusCode::kIOError, "filesystem client stopped");
  auto checkAge = [&]() -> Result<Void> {
    if (BootClock::now() - openedAt > inner->config->blob_put_max_duration()) {
      return makeError(MetaCode::kOperationTimeout, "blob put exceeded blob_put_max_duration");
    }
    return Void{};
  };
  CO_RETURN_ON_ERROR(checkAge());
  auto directory = co_await checkBlobDirectory(inner,
                                               user,
                                               inode,
                                               meta::AccessType(meta::AccessType::WRITE | meta::AccessType::EXEC),
                                               layout);
  CO_RETURN_ON_ERROR(directory);
  CO_RETURN_ON_ERROR(checkAge());
  co_return std::move(*directory);
}

CoTryTask<void> checkBlobPreIndex(std::shared_ptr<Inner> inner,
                                  flat::UserInfo user,
                                  meta::InodeId inode,
                                  meta::Layout layout,
                                  BootTime openedAt) {
  CO_RETURN_ON_ERROR(co_await checkBlobPut(std::move(inner), std::move(user), inode, std::move(layout), openedAt));
  co_return Void{};
}

CoTryTask<void> checkBlobScan(std::shared_ptr<Inner> inner,
                              flat::UserInfo user,
                              meta::InodeId inode,
                              meta::Layout layout) {
  CO_RETURN_ON_ERROR(
      co_await checkBlobDirectory(std::move(inner), std::move(user), inode, meta::AccessType::READ, std::move(layout)));
  co_return Void{};
}

CoTryTask<BlobScan> scanBlobs(std::shared_ptr<Inner> inner, flat::UserInfo user, meta::InodeId inode) {
  auto directory = co_await checkBlobDirectory(inner, user, inode, meta::AccessType::READ, std::nullopt);
  CO_RETURN_ON_ERROR(directory);
  auto layout = directory->asDirectory().layout;
  BlobScan::Check check = [inner, user, inode, layout] {
    // The task owns its arguments even if the scan and this callback are moved.
    return checkBlobScan(inner, user, inode, layout);
  };
  co_return BlobScan::create(std::shared_ptr<storage::client::StorageClient>(inner, inner->storage.get()),
                             std::move(user),
                             inode,
                             layout,
                             std::move(check));
}

}  // namespace

Result<std::shared_ptr<blobdir::BlobDirectory>> Client::blob_client() const {
  if (!inner_) return makeError(StatusCode::kIOError, "filesystem client not started");
  if (inner_->stopped.load()) return makeError(StatusCode::kIOError, "filesystem client stopped");
  if (!inner_->blobs) return makeError(StatusCode::kNotSupported, "storage backend does not support blob directories");
  return std::shared_ptr<blobdir::BlobDirectory>(inner_, inner_->blobs.get());
}

CoTryTask<meta::Inode> Client::check_blob_directory(const flat::UserInfo &user,
                                                    meta::InodeId inode,
                                                    meta::AccessType access,
                                                    std::optional<meta::Layout> expectedLayout,
                                                    bool removing) const {
  return checkBlobDirectory(inner_, user, inode, access, std::move(expectedLayout), removing);
}

CoTryTask<BlobPut> Client::begin_blob_put(flat::UserInfo user,
                                          meta::InodeId inode,
                                          meta::Layout layout,
                                          std::string name,
                                          blobdir::BlobDirectory::PutMode mode,
                                          std::optional<blobdir::BlobDirectory::BlobAttr> existingGeneration,
                                          bool enableCommitMarker) const {
  // Capture the runtime and deadline now; the returned task need not be awaited
  // immediately, and must not refer to this Client or the caller's arguments.
  return BlobPut::begin(inner_,
                        std::move(user),
                        inode,
                        std::move(layout),
                        std::move(name),
                        mode,
                        std::move(existingGeneration),
                        enableCommitMarker,
                        BootClock::now());
}

CoTryTask<BlobPut> BlobPut::begin(std::shared_ptr<Inner> inner,
                                  flat::UserInfo user,
                                  meta::InodeId inode,
                                  meta::Layout layout,
                                  std::string name,
                                  blobdir::BlobDirectory::PutMode mode,
                                  std::optional<blobdir::BlobDirectory::BlobAttr> existingGeneration,
                                  bool enableCommitMarker,
                                  BootTime openedAt) {
  Session::PreIndexCheck check = [inner, user, inode, layout, openedAt] {
    // The task owns its arguments even if this callback is a temporary copy.
    return checkBlobPreIndex(inner, user, inode, layout, openedAt);
  };
  auto directory = co_await checkBlobPut(inner, user, inode, layout, openedAt);
  CO_RETURN_ON_ERROR(directory);
  // New data goes to the directory's current data layout, fixed for the session.
  auto dataLayout = blobdir::BlobDirectory::putDataLayout(directory->asDirectory());
  const uint64_t chunkSize = (dataLayout ? *dataLayout : layout).chunkSize.u64();
  const auto maxIo = inner->config->storage().traffic_control().write().max_batch_bytes();
  if (chunkSize > maxIo) {
    co_return makeError(
        StatusCode::kInvalidArg,
        fmt::format("blob directory chunk size {} exceeds storage write max_batch_bytes {}", chunkSize, maxIo));
  }
  auto session =
      co_await inner->blobs
          ->beginPut(user, inode, layout, name, mode, existingGeneration, enableCommitMarker, std::move(dataLayout));
  CO_RETURN_ON_ERROR(session);
  co_return BlobPut(std::move(*session), std::move(check));
}

CoTryTask<BlobScan> Client::scan_blobs(flat::UserInfo user, meta::InodeId inode) const {
  // Like begin_blob_put, bind the runtime now: the lazy task must not refer to
  // this Client, which may be destroyed or restarted before it is awaited.
  return scanBlobs(inner_, std::move(user), inode);
}

File::~File() {
  // A stopped runtime can no longer close the session; don't block on it.
  if (inner_ && !inner_->stopped.load() && !readonly_ && sessionId_.has_value()) {
    auto result = folly::coro::blockingWait(close());
    XLOGF_IF(ERR, !result, "close file {} error {}", serde::toJsonString(*this), result.error().describe());
  }
}

CoTryTask<uint64_t> File::read(std::string &data, uint64_t offset, bool fillZero /* = false */) const {
  if (!readable_) {
    co_return makeError(MetaCode::kNoPermission, "the file is opened as write-only");
  }
  if (data.empty() || offset >= localLength_) co_return uint64_t(0);
  const uint64_t endOffset = offset + std::min<uint64_t>(data.size(), localLength_ - offset);
  const auto routing = inner_->mgmtd->getRoutingInfo()->raw();
  const uint64_t maxIoBytes = inner_->config->storage().traffic_control().read().max_batch_bytes();
  auto rdmabuf = co_await inner_->rdmabufPool->allocate();
  if (!rdmabuf) co_return makeError(StorageClientCode::kMemoryError, "failed to allocate read buffer");
  auto readBuffer = storage::client::IOBuffer{rdmabuf};
  storage::client::ReadOptions readOptions{};
  readOptions.set_enableChecksum(true);
  auto isHole = [fillZero](const storage::client::ReadIO &io) {
    return fillZero && !io.result.lengthInfo &&
           io.result.lengthInfo.error().code() == StorageClientCode::kChunkNotFound;
  };

  uint64_t readLength = 0;
  while (offset < endOffset) {
    std::vector<storage::client::ReadIO> batch;
    auto planned = planBatch(
        inode_,
        *routing,
        rdmabuf,
        maxIoBytes,
        offset,
        endOffset,
        [&](auto chainId, auto chunkId, uint32_t chunkOffset, uint32_t length, uint8_t *buffer) {
          batch.push_back(inner_->storage->createReadIO(chainId, chunkId, chunkOffset, length, buffer, &readBuffer));
        });
    CO_RETURN_AND_LOG_ON_ERROR(planned);
    CO_RETURN_AND_LOG_ON_ERROR(co_await inner_->storage->batchRead(batch, user_, readOptions));
    if (std::any_of(batch.begin(), batch.end(), isHole)) {
      // Migration removes the chunks of an old layout; they must not read as holes.
      auto current = co_await inner_->meta->stat(user_, inode_.id, std::nullopt, false);
      CO_RETURN_ON_ERROR(current);
      if (current->asFile().layout != file().layout) {
        co_return makeError(MetaCode::kInvalidFileLayout, "file layout changed; sync or reopen before reading");
      }
    }
    uint64_t copied = 0;
    bool shortRead = false;
    for (auto &io : batch) {
      if (!isHole(io)) CO_RETURN_AND_LOG_ON_ERROR(io.result.lengthInfo);
      uint32_t length = io.result.lengthInfo ? *io.result.lengthInfo : 0;
      if (length > io.length) {
        co_return makeError(StatusCode::kInvalidFormat, "read returned more than the requested length");
      }
      if (length < io.length && fillZero) {
        // Pooled buffers keep old contents.
        std::memset(io.data + length, 0, io.length - length);
        length = io.length;
      }
      copied += length;
      if (length < io.length) {
        shortRead = true;
        break;
      }
    }
    std::memcpy(data.data() + readLength, rdmabuf.ptr(), copied);
    readLength += copied;
    if (shortRead) break;
  }
  readTime_ = UtcClock::now();
  co_return readLength;
}

CoTryTask<Void> File::write(std::string_view data,
                            size_t offset,
                            const storage::client::WriteOptions &options /* = {} */) const {
  if (readonly_) {
    co_return makeError(MetaCode::kNoPermission, "the file is opened as read-only");
  }
  if (data.size() > std::numeric_limits<uint64_t>::max() - offset) {
    co_return makeError(StatusCode::kInvalidArg, "write range overflows the file offset");
  }
  const uint64_t beginOffset = offset;
  const uint64_t endOffset = offset + data.size();
  const auto routing = inner_->mgmtd->getRoutingInfo()->raw();
  const uint64_t maxIoBytes = inner_->config->storage().traffic_control().write().max_batch_bytes();
  auto rdmabuf = co_await inner_->rdmabufPool->allocate();
  if (!rdmabuf) co_return makeError(StorageClientCode::kMemoryError, "failed to allocate write buffer");
  auto writeBuffer = storage::client::IOBuffer{rdmabuf};

  while (offset < endOffset) {
    std::vector<storage::client::WriteIO> batch;
    const uint64_t batchOffset = offset;
    auto planned = planBatch(inode_,
                             *routing,
                             rdmabuf,
                             maxIoBytes,
                             offset,
                             endOffset,
                             [&](auto chainId, auto chunkId, uint32_t chunkOffset, uint32_t length, uint8_t *buffer) {
                               batch.push_back(inner_->storage->createWriteIO(chainId,
                                                                              chunkId,
                                                                              chunkOffset,
                                                                              length,
                                                                              file().layout.chunkSize,
                                                                              buffer,
                                                                              &writeBuffer));
                             });
    CO_RETURN_AND_LOG_ON_ERROR(planned);
    std::memcpy(rdmabuf.ptr(), data.data() + (batchOffset - beginOffset), offset - batchOffset);
    // Like FUSE, a failed or canceled write may still have changed storage.
    // Mark it before awaiting: retry backoff can throw OperationCancelled.
    writeTime_ = UtcClock::now();
    auto result = co_await inner_->storage->batchWrite(batch, user_, options);
    CO_RETURN_AND_LOG_ON_ERROR(result);
    for (auto &io : batch) {
      CO_RETURN_AND_LOG_ON_ERROR(io.result.lengthInfo);
      if (*io.result.lengthInfo != io.length) {
        co_return makeError(StatusCode::kInvalidFormat, "write returned a different length than requested");
      }
    }
    localLength_ = std::max(localLength_, offset);
  }
  co_return Void{};
}

CoTryTask<Void> File::sync() { return publish(false); }

CoTryTask<Void> File::close() { return publish(true); }

CoTryTask<Void> File::publish(bool close) {
  // Without local writes, refresh metadata without publishing another writer's length.
  // Only published writes change cached stats; read-only handles merely update atime.
  const bool written = writeTime_.has_value();
  SCOPE_EXIT {
    if (written) inner_->statCache.invalidate();
  };
  // A failed batch may have extended storage beyond localLength_. Omit the
  // length hint so meta queries storage, including after cancellation.
  auto result = co_await (close ? inner_->meta->close(user_, inode_.id, sessionId_, written, readTime_, writeTime_)
                                : inner_->meta->sync(user_, inode_.id, written, readTime_, writeTime_, std::nullopt));
  CO_RETURN_AND_LOG_ON_ERROR(result);
  inode_ = std::move(*result);
  localLength_ = inode_.asFile().length;
  readTime_.reset();
  writeTime_.reset();
  if (close) sessionId_.reset();
  co_return Void{};
}

Result<Void> Client::start() {
  auto inner = std::make_shared<Inner>(config_);
  const auto &config = *inner->config;
  RETURN_AND_LOG_ON_ERROR(net::IBManager::start(config.ib_devices()));
  inner->userInfo = userInfo_;
  inner->rdmabufPool = net::RDMABufPool::create(64_MB, 64);

  auto hostname = SysResource::hostname(/*physicalMachineName=*/true);
  RETURN_ON_ERROR(hostname);
  auto podname = SysResource::hostname(/*physicalMachineName=*/false);
  RETURN_ON_ERROR(podname);
  inner->clientId = ClientId::random(*hostname);
  inner->client = std::make_shared<net::Client>(config.client());
  RETURN_AND_LOG_ON_ERROR(inner->client->start());

  auto ctxCreator = [client = inner->client](net::AddressList addr) { return client->serdeCtx(std::move(addr)); };
  auto mgmtd =
      std::make_shared<MgmtdClient>(config.cluster_id(),
                                    std::make_unique<stubs::RealStubFactory<mgmtd::MgmtdServiceStub>>(ctxCreator),
                                    config.mgmtd());
  mgmtd->setClientSessionPayload(
      {.clientId = inner->clientId.uuid.toHexString(),
       .nodeType = flat::NodeType::CLIENT,
       .data = {.universalId = *hostname,
                .description = fmt::format("fs-client: {} pid={}", *podname, SysResource::pid()),
                .serviceGroups = {},
                .releaseVersion = flat::ReleaseVersion::fromVersionInfo()},
       .userInfo = inner->userInfo});
  inner->mgmtd = std::make_shared<MgmtdClientForAdmin>(mgmtd);
  folly::coro::blockingWait(mgmtd->start(&inner->client->tpg().bgThreadPool().pickNext()));
  RETURN_ON_ERROR(folly::coro::blockingWait(mgmtd->refreshRoutingInfo(false, "fs_client_startup")));
  if (auto ri = mgmtd->getRoutingInfo(); !ri || !ri->raw()) {
    return makeError(MgmtdClientCode::kRoutingInfoNotReady);
  }
  // Establish the client session before any file session; mgmtd renews it in the background.
  RETURN_ON_ERROR(folly::coro::blockingWait(mgmtd->extendClientSession()));

  inner->storage = storage::client::StorageClient::create(inner->clientId,
                                                          config.storage(),
                                                          *inner->mgmtd,
                                                          &inner->client->tpg().bgThreadPool().randomPick());
  if (!inner->storage) {
    return makeError(StatusCode::kIOError, "failed to start filesystem storage client");
  }
  if (dynamic_cast<storage::client::StorageClientImpl *>(inner->storage.get()) ||
      dynamic_cast<storage::client::blob::StorageClientBlobImpl *>(inner->storage.get())) {
    inner->blobs = std::make_unique<blobdir::BlobDirectory>(inner->storage, inner->rdmabufPool);
  }
  auto metaResult = meta::client::MetaClientImpl::create(
      inner->clientId,
      config.meta(),
      inner->mgmtd,
      inner->storage,
      false /* dynStripe: writable opens disable partial dynamic striping before IO */);
  RETURN_ON_ERROR(metaResult);
  inner->meta = std::move(*metaResult);
  inner_ = std::move(inner);
  return Void{};
}

void Client::stop() {
  if (inner_) inner_->stop();
}

CoTryTask<meta::Inode> Client::mkdir(const Path &path,
                                     meta::Permission perm,
                                     bool recursive,
                                     std::optional<meta::Layout> layout) {
  return mkdir(userInfo_, path, perm, recursive, layout);
}

CoTryTask<meta::Inode> Client::mkdir(const flat::UserInfo &user,
                                     const Path &path,
                                     meta::Permission perm,
                                     bool recursive,
                                     std::optional<meta::Layout> layout) {
  SCOPE_EXIT { inner_->statCache.invalidate(); };
  co_return co_await inner_->meta->mkdirs(user, meta::InodeId::root(), path, perm, recursive, layout);
}

CoTryTask<File> Client::open(const Path &path, int flags, meta::Permission perm) {
  return open_at(meta::InodeId::root(), path, flags, perm);
}

CoTryTask<File> Client::open_at(meta::InodeId parent, const Path &path, int flags, meta::Permission perm) {
  return open_at(userInfo_, parent, path, flags, perm);
}

CoTryTask<File> Client::open_at(const flat::UserInfo &user,
                                meta::InodeId parent,
                                const Path &path,
                                int flags,
                                meta::Permission perm) {
  // IO uses explicit offsets and publishes via File::sync(), so e.g. O_APPEND or O_SYNC can't be honored.
  constexpr int supportedFlags = O_ACCMODE | O_CREAT | O_EXCL | O_TRUNC | O_NOFOLLOW;
  if ((flags & O_ACCMODE) == O_ACCMODE || (flags & ~supportedFlags)) {
    co_return makeError(StatusCode::kInvalidArg, "unsupported filesystem open flags");
  }
  if (hasParentReference(path)) {
    co_return makeError(StatusCode::kInvalidArg, "paths containing '..' are not supported");
  }
  const bool readonly = (flags & O_ACCMODE) == O_RDONLY;
  // O_TRUNC requires a writable access mode, even when the caller owns the file.
  // Meta's CreateReq validation does not enforce this for existing files, unlike OpenReq.
  if (readonly && (flags & O_TRUNC)) {
    co_return makeError(StatusCode::kInvalidArg, "O_TRUNC requires write access");
  }
  if ((flags & O_NOFOLLOW) && (path.empty() || path.has_parent_path() || path == ".")) {
    co_return makeError(StatusCode::kInvalidArg, "O_NOFOLLOW requires a single basename");
  }
  SCOPE_EXIT {
    // Writable opens may change the layout even without create/truncate flags.
    if (!readonly || (flags & O_CREAT)) inner_->statCache.invalidate();
  };
  // Meta registers file sessions only for writable opens.
  std::optional<meta::client::SessionId> sessionId;
  if (!readonly) sessionId = meta::client::SessionId::random();
  auto result = co_await inner_->open(user, parent, path, flags, perm, sessionId);
  CO_RETURN_ON_ERROR(result);
  if (!result->isFile()) {
    co_return makeError(MetaCode::kNotFile);
  }

  bool readable = (flags & O_ACCMODE) != O_WRONLY;
  co_return Result<File>{std::in_place, inner_, user, *result, readonly, sessionId, readable};
}

CoTryTask<meta::Inode> Client::stat(const Path &path, bool followLastSymlink) {
  return stat(userInfo_, path, followLastSymlink);
}

CoTryTask<meta::Inode> Client::stat(const flat::UserInfo &user, const Path &path, bool followLastSymlink) {
  return inner_->statCache.stat(*inner_->meta, user, path, followLastSymlink);
}

CoTryTask<meta::ListRsp> Client::list(const Path &path, std::string prev, int32_t limit, bool needStatus) {
  return list(userInfo_, path, std::move(prev), limit, needStatus);
}

CoTryTask<meta::ListRsp> Client::list(const flat::UserInfo &user,
                                      const Path &path,
                                      std::string prev,
                                      int32_t limit,
                                      bool needStatus) {
  co_return co_await inner_->meta->list(user, meta::InodeId::root(), path, prev, limit, needStatus);
}

CoTryTask<Void> Client::remove(const Path &path, bool recursive) { return remove(userInfo_, path, recursive); }

CoTryTask<Void> Client::remove(const flat::UserInfo &user, const Path &path, bool recursive) {
  SCOPE_EXIT { inner_->statCache.invalidate(); };
  co_return co_await inner_->meta->remove(user, meta::InodeId::root(), path, recursive);
}

CoTryTask<meta::Inode> Client::rename(const Path &src, const Path &dst, uint8_t flags) {
  return rename(userInfo_, src, dst, flags);
}

CoTryTask<meta::Inode> Client::rename(const flat::UserInfo &user, const Path &src, const Path &dst, uint8_t flags) {
  SCOPE_EXIT { inner_->statCache.invalidate(); };
  co_return co_await inner_->meta->rename(user, meta::InodeId::root(), src, meta::InodeId::root(), dst, false, flags);
}

ClientForAdmin Client::client_for_admin() const { return {inner_}; }

// Sub-clients share the runtime's lifetime, like file handles.
std::shared_ptr<MgmtdClientForAdmin> Client::mgmtd_client() const { return {inner_, inner_->mgmtd.get()}; }

std::shared_ptr<meta::client::MetaClient> Client::meta_client() const { return {inner_, inner_->meta.get()}; }

std::shared_ptr<storage::client::StorageClient> Client::storage_client() const {
  return {inner_, inner_->storage.get()};
}

std::shared_ptr<storage::client::StorageClientImpl> Client::storage_client_impl() const {
  return std::dynamic_pointer_cast<storage::client::StorageClientImpl>(storage_client());
}

std::shared_ptr<storage::client::txn::StorageClientTxn> Client::storage_client_txn() const {
  return std::dynamic_pointer_cast<storage::client::txn::StorageClientTxn>(storage_client());
}

std::shared_ptr<flat::RoutingInfo> ClientForAdmin::routing_info(bool force) const {
  folly::coro::blockingWait(inner_->mgmtd->refreshRoutingInfo(force));
  return inner_->mgmtd->getRoutingInfo()->raw();
}

CoTryTask<Void> ClientForAdmin::create_target(flat::NodeId node_id, storage::CreateTargetReq req) {
  req.userInfo = inner_->userInfo;
  CO_RETURN_AND_LOG_ON_ERROR(co_await inner_->storage->createTarget(node_id, req));
  co_return Void{};
}

CoTryTask<Void> ClientForAdmin::set_chains(const std::vector<flat::ChainSetting> &chains) {
  CO_RETURN_AND_LOG_ON_ERROR(co_await inner_->mgmtd->setChains(inner_->userInfo, chains));
  co_return Void{};
}

CoTryTask<Void> ClientForAdmin::set_chain_table(flat::ChainTableId tableId,
                                                const std::vector<flat::ChainId> &chains,
                                                std::string_view desc /* = {} */) {
  CO_RETURN_AND_LOG_ON_ERROR(
      co_await inner_->mgmtd->setChainTable(inner_->userInfo, tableId, chains, std::string{desc}));
  co_return Void{};
}

CoTryTask<Void> ClientForAdmin::add_cr_ec_mapping(flat::CrEcMappingId id,
                                                  flat::ChainTableId crChainTableId,
                                                  flat::ChainTableId ecChainTableId,
                                                  uint32_t crGroupSize,
                                                  uint32_t dataFragments,
                                                  uint32_t parityFragments) {
  flat::CrEcMappingInfo info;
  info.crEcMappingId = id;
  info.crChainTableId = crChainTableId;
  info.crChainTableVersion = flat::ChainTableVersion(1);
  info.ecChainTableId = ecChainTableId;
  info.ecChainTableVersion = flat::ChainTableVersion(1);
  info.crGroupSize = crGroupSize;
  info.encodingArgs.encodingType = erasure_coding::EncodingType::ISA_L_RS_CAUCHY;
  info.encodingArgs.wordSize = 8;
  info.encodingArgs.dataFragments = dataFragments;
  info.encodingArgs.parityFragments = parityFragments;
  CO_RETURN_AND_LOG_ON_ERROR(co_await inner_->mgmtd->addCrEcMapping(inner_->userInfo, info));
  co_return Void{};
}

}  // namespace hf3fs::client::fs
