#include "meta/components/GcManager.h"

#include <algorithm>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/functional/Partial.h>
#include <folly/logging/xlog.h>
#include <linux/fs.h>
#include <string_view>

#include "client/blobdir/BlobDirectory.h"
#include "common/utils/Path.h"
#include "common/utils/RequestInfo.h"
#include "common/utils/StatusCode.h"
#include "meta/components/FileHelper.h"
#include "meta/components/GcLegacyQueues.h"
#include "meta/components/GcQueues.h"
#include "meta/store/Inode.h"
#include "meta/store/ops/SetAttr.h"

namespace hf3fs::meta::server {

monitor::ValueRecorder GcManager::gcFileDelayMs_("meta_server.gc_file_delay_ms", std::nullopt, false, true);
monitor::ValueRecorder GcManager::gcDirectoryDelayMs_("meta_server.gc_directory_delay_ms", std::nullopt, false, true);

namespace {
monitor::CountRecorder gcSuccCount("meta_server.gc_success");
monitor::CountRecorder gcFailCount("meta_server.gc_fail");
monitor::LatencyRecorder gcLatency("meta_server.gc_latency");
monitor::DistributionRecorder chunksDist("meta_server.gc_chunks");
monitor::ValueRecorder gcEffectiveFileDelayMs("meta_server.gc_effective_file_delay_ms", std::nullopt, false, true);
monitor::ValueRecorder gcEffectiveDirectoryDelayMs("meta_server.gc_effective_directory_delay_ms",
                                                   std::nullopt,
                                                   false,
                                                   true);
monitor::ValueRecorder gcSessionReady("meta_server.gc_session_ready", std::nullopt, false, true);

class RequestInfo : public hf3fs::RequestInfo, folly::NonCopyableNonMovable {
 public:
  RequestInfo(const std::atomic_bool &stopping)
      : stopping_(stopping) {}

  static auto set(const std::atomic_bool &stopping) {
    return folly::ShallowCopyRequestContextScopeGuard(hf3fs::RequestInfo::token(),
                                                      std::make_unique<RequestInfo>(stopping));
  }

  std::string describe() const override { return "GC"; }
  bool canceled() const override { return stopping_.load(std::memory_order::relaxed); }

 private:
  const std::atomic_bool &stopping_;
};

}  // namespace

CoTryTask<flat::UserAttr> GcManager::getGcUser(flat::Uid uid) {
  auto res = co_await userStore_->getUser(uid);
  if (res.hasError() && res.error().code() == StatusCode::kAuthenticationFail) {
    // user not found, maybe running in unittest, or user has been removed
    co_return flat::UserAttr{.gid = flat::Gid(uid.toUnderType()), .uid = uid};
  }
  co_return res;
}

bool GcManager::directoryAclAllowsGc(const Acl &acl, const flat::UserAttr &user, bool checkRecursive) {
  if (!checkRecursive) return !(acl.iflags & FS_IMMUTABLE_FL);
  return acl.checkRecursiveRmPerm(flat::UserInfo(user.uid, user.gid, user.groups), false).hasValue();
}

CoTryTask<bool> GcManager::moveToOrphanIfNeeded(IReadWriteTransaction &txn,
                                                const DirEntry &entry,
                                                Inode &inode,
                                                const flat::UserAttr &user,
                                                const GcInfo &parentInfo) {
  const bool checkRecursive = inode.isDirectory();
  if (directoryAclAllowsGc(inode.acl, user, checkRecursive)) co_return false;
  if (!(inode.acl.iflags & FS_IMMUTABLE_FL) && !inode.isBlobDir()) {
    auto empty = co_await DirEntryList::checkEmpty(txn, inode.id);
    CO_RETURN_ON_ERROR(empty);
    if (*empty) co_return false;
  }
  XLOGF_IF(FATAL, entry.id != inode.id, "entry {}, inode {}", entry, inode);

  if (isProtectedDirectory(inode.id)) {
    co_return makeError(MetaCode::kInconsistent, "GC cannot move its protected directories");
  }

  auto orphan = entry;
  orphan.parent = orphanDir_;
  orphan.name = fmt::format("{}-{}", inode.id, Uuid::random());
  CO_RETURN_ON_ERROR(co_await orphan.store(txn));
  if (inode.isDirectory()) {
    inode.asDirectory().parent = orphan.parent;
    inode.asDirectory().name = orphan.name;
    CO_RETURN_ON_ERROR(co_await inode.store(txn));
  }
  CO_RETURN_ON_ERROR(co_await entry.remove(txn));
  // Record the observed source before commit: a MaybeCommitted retry may no longer see it.
  // This is a move attempt; retries can repeat it and the destination must be checked in metadata.
  const auto origPath = parentInfo.origPath / entry.name;
  Event(Event::Type::GCOrphan)
      .addField("phase", "attempt")
      .addField("inode", inode.id)
      .addField("owner", inode.acl.uid)
      .addField("user", user.uid)
      .addField("srcParent", entry.parent)
      .addField("srcName", entry.name)
      .addField("dstParent", orphan.parent)
      .addField("dstName", orphan.name)
      .addField("origPath", origPath.string())
      .log();
  metaEventTraceLog_.append(MetaEventTrace{.eventType = Event::Type::GCOrphan,
                                           .inodeId = inode.id,
                                           .parentId = entry.parent,
                                           .entryName = entry.name,
                                           .dstParentId = orphan.parent,
                                           .dstEntryName = orphan.name,
                                           .ownerId = inode.acl.uid,
                                           .userId = user.uid,
                                           .inodeType = inode.getType(),
                                           .origPath = origPath,
                                           .extraInfo = "attempt"});
  co_return true;
}

GcManager::GcManager(const Config &config,
                     flat::NodeId nodeId,
                     analytics::StructuredTraceLog<MetaEventTrace> &metaEventTraceLog,
                     std::shared_ptr<kv::IKVEngine> kvEngine,
                     std::shared_ptr<ICommonMgmtdClient> mgmtd,
                     std::shared_ptr<InodeIdAllocator> idAlloc,
                     std::shared_ptr<FileHelper> fileHelper,
                     std::shared_ptr<SessionManager> sessionManager,
                     std::shared_ptr<core::UserStoreEx> userStore,
                     std::vector<std::shared_ptr<storage::client::StorageClient>> storageClients)
    : config_(config),
      nodeId_(nodeId),
      metaEventTraceLog_(metaEventTraceLog),
      kvEngine_(kvEngine),
      mgmtd_(mgmtd),
      idAlloc_(idAlloc),
      fileHelper_(fileHelper),
      sessionManager_(std::move(sessionManager)),
      userStore_(userStore),
      storageClients_(std::move(storageClients)),
      directoryPermits_(config.gc().gc_directory_concurrent()) {
  XLOGF_IF(FATAL, !nodeId_, "invalid node id {}", nodeId_);
  XLOGF_IF(FATAL, storageClients_.empty(), "GcManager needs at least one storage client");
  for (const auto &client : storageClients_) {
    if (auto blobDir = FileHelper::createBlobDirectory(client)) {
      blobDirs_.push_back(std::move(blobDir));
    }
  }
}

GcManager::~GcManager() = default;

CoTryTask<void> GcManager::init() {
  XLOGF(INFO, "GcManager::init");
  CO_RETURN_ON_ERROR(co_await initOrphanDirectories());
  queues_ = std::make_unique<GcQueues>(*this);
  queues_->init();
  legacy_ = std::make_unique<GcLegacyQueues>(*this, *queues_);
  XLOGF(INFO, "GcManager::init success.");
  co_return Void{};
}

CoTryTask<void> GcManager::initOrphanDirectories() {
  auto directories = co_await runReadWrite([&](IReadWriteTransaction &txn) -> CoTryTask<std::pair<InodeId, InodeId>> {
    Layout parentLayout;
    for (auto id : {InodeId::root(), InodeId::gcRoot()}) {
      auto root = co_await Inode::load(txn, id);
      CO_RETURN_ON_ERROR(root);
      if (!root->has_value() || !(*root)->isDirectory()) {
        co_return makeError(MetaCode::kBadFileSystem, fmt::format("Missing directory root {}", id));
      }
      if (id == InodeId::root()) parentLayout = (*root)->asDirectory().layout;
    }

    auto parent = InodeId::root();
    auto trash = parent;
    for (std::string_view name : {"trash", "gc-orphans"}) {
      auto existing = co_await DirEntry::load(txn, parent, name);
      CO_RETURN_ON_ERROR(existing);
      Inode directory;
      DirEntry entry;
      if (existing->has_value()) {
        entry = std::move(**existing);
        auto loaded = co_await entry.loadInode(txn);
        CO_RETURN_ON_ERROR(loaded);
        directory = std::move(*loaded);
        if (!directory.isDirectory() || directory.isBlobDir() || directory.nlink != 1 ||
            directory.asDirectory().parent != parent ||
            (!directory.asDirectory().name.empty() && directory.asDirectory().name != name)) {
          co_return makeError(MetaCode::kBadFileSystem,
                              fmt::format("GC path {}/{} is not a live ordinary directory", parent, name));
        }
      } else {
        auto id = co_await idAlloc_->allocate();
        CO_RETURN_ON_ERROR(id);
        auto old = co_await Inode::load(txn, *id);
        CO_RETURN_ON_ERROR(old);
        XLOGF_IF(FATAL, old->has_value(), "Found duplicated InodeId {}", *id);
        auto acl = Acl(flat::Uid(0), flat::Gid(0), flat::Permission(0755), IFlags(FS_IMMUTABLE_FL));
        directory = Inode::newDirectory(*id,
                                        parent,
                                        std::string(name),
                                        acl,
                                        parentLayout,
                                        UtcTime::now().castGranularity(config_.time_granularity()));
        entry = DirEntry::newDirectory(parent, std::string(name), *id, acl);
      }
      auto acl = directory.acl;
      acl.uid = flat::Uid(0);
      acl.gid = flat::Gid(0);
      if (name == "gc-orphans") acl.perm = flat::Permission(0700);
      acl.iflags = IFlags(acl.iflags | FS_IMMUTABLE_FL);
      // Older orphan directories used an unset layout. Preserve configured layouts; otherwise
      // inherit the parent's default, as ordinary mkdir does.
      const bool inheritLayout = directory.asDirectory().layout == Layout();
      if (!existing->has_value() || directory.acl != acl || directory.asDirectory().name.empty() || inheritLayout) {
        if (inheritLayout) directory.asDirectory().layout = parentLayout;
        directory.acl = acl;
        directory.asDirectory().name = std::string(name);
        SetAttr::advanceAuto(directory.ctime, UtcTime::now().castGranularity(config_.time_granularity()));
        CO_RETURN_ON_ERROR(co_await directory.store(txn));
      }
      if (!existing->has_value() || entry.dirAcl != acl) {
        entry.dirAcl = acl;
        CO_RETURN_ON_ERROR(co_await entry.store(txn));
      }
      if (name == "trash") trash = directory.id;
      parent = directory.id;
      parentLayout = directory.asDirectory().layout;
    }
    co_return std::make_pair(trash, parent);
  });
  CO_RETURN_ON_ERROR(directories);
  // Publish only committed ids. Concurrent initializers resolve the same fixed paths on retry.
  trashDir_ = directories->first;
  orphanDir_ = directories->second;
  co_return Void{};
}

// sync gc_*_concurrent hot-updates to the pools. set_coroutines_num on a standalone config copy
// does not fire its callbacks (only ConfigBase::update() does), so resize each pool directly;
// the copies are just kept in sync for the change detection here. 0 is rejected by the config
// checkers, so it can never reach the pools.
void GcManager::syncConcurrency() {
  std::lock_guard lock(concurrencyMutex_);
  auto fileConcurrent = config_.gc().gc_file_concurrent();
  if (fileConcurrent != gcFileWorkerConfig_.coroutines_num()) {
    XLOGF(INFO, "GcManager set gc file concurrent to {}", fileConcurrent);
    gcFileWorkerConfig_.set_coroutines_num(fileConcurrent);
    gcWorkers_->setCoroutinesNum(fileConcurrent);
  }
  const auto dirConcurrent = static_cast<uint32_t>(config_.gc().gc_directory_concurrent());
  if (dirConcurrent != gcDirWorkerConfig_.coroutines_num()) {
    XLOGF(INFO, "GcManager set gc directory concurrent to {}", dirConcurrent);
    gcDirWorkerConfig_.set_coroutines_num(dirConcurrent);
    directoryPermits_.resize(dirConcurrent);
    gcDirWorkers_->setCoroutinesNum(dirConcurrent);
  }
}

void GcManager::start() {
  XLOGF_IF(FATAL, !queues_, "GcManager::init not called");

  // GC runs on its own dedicated thread pool instead of sharing the server's bgThreadPool.
  executor_ = std::make_unique<CPUExecutorGroup>("Gc", config_.gc().executor());
  auto &exec = *executor_;

  // start GC workers, each pool's concurrency is driven by the corresponding gc_*_concurrent config
  gcFileWorkerConfig_.set_coroutines_num(config_.gc().gc_file_concurrent());
  gcWorkers_ = std::make_unique<FileWorkerPool>(gcFileWorkerConfig_);
  gcWorkers_->start(folly::partial(&GcManager::runGcJob, this), exec);

  const auto dirConcurrent = static_cast<uint32_t>(config_.gc().gc_directory_concurrent());
  gcDirWorkerConfig_.set_coroutines_num(dirConcurrent);
  directoryPermits_.resize(dirConcurrent);
  gcDirWorkers_ = std::make_unique<PriorityCoroutinePool<GcJob>>(gcDirWorkerConfig_, 1 /* numPriorities */);
  gcDirWorkers_->start(folly::partial(&GcManager::runGcJob, this), exec);

  // Sync after registering too: an update between the reads above and the registration has no callback.
  guard_ = config_.gc().addCallbackGuard([this]() { syncConcurrency(); });
  syncConcurrency();

  // Publish entry-queue delays before starting scanners. Refresh independently of space RPCs
  // and queue discovery, so a slow request cannot stall sample expiry handling.
  refreshGcDelays();
  gcRunner_ = std::make_unique<BackgroundRunner>(&exec.pickNext());
  gcRunner_->start(
      "RefreshGcDelays",
      [this]() -> CoTask<void> {
        if (config_.gc().enable()) refreshGcDelays();
        co_return;
      },
      []() { return 1_s; });
  queues_->start(exec);
  legacy_->start(exec);
  XLOGF(INFO, "GcManager started!");
}

void GcManager::stopAndJoin() {
  XLOGF(INFO, "GcManager stop.");
  if (stop_.exchange(true)) {
    return;
  }
  directoryPermits_.close();
  if (legacy_) legacy_->stopAndJoin();
  if (queues_) queues_->stopAndJoin();
  if (gcRunner_) {
    folly::coro::blockingWait(gcRunner_->stopAll());
    gcRunner_.reset();
  }
  if (guard_) {
    guard_->dismiss();
    guard_.reset();
  }
  if (gcDirWorkers_) {
    gcDirWorkers_->stopAndJoin();
    gcDirWorkers_.reset();
  }
  if (gcWorkers_) {
    gcWorkers_->stopAndJoin();
    gcWorkers_.reset();
  }
  if (executor_) {
    executor_->join();
    executor_.reset();
  }
  XLOGF(INFO, "GcManager stopped!");
}

CoTryTask<void> GcManager::removeEntry(IReadWriteTransaction &txn,
                                       const DirEntry &entry,
                                       Inode &inode,
                                       GcInfo gcInfo,
                                       std::optional<UtcTime> now) {
  XLOGF(DBG, "GcManager remove entry {}", entry);
  if (inode.nlink == 0) {
    auto msg = fmt::format("DirEntry {} exists, but inode {}'s nlink is 0, shouldn't happen!!!", entry, inode);
    XLOG(DFATAL, msg);
    co_return makeError(MetaCode::kInconsistent, msg);
  }
  if (inode.acl.iflags & FS_IMMUTABLE_FL) {
    auto msg = fmt::format("can't remove inode {} with FS_IMMUTABLE_FL", inode.id);
    XLOG(CRITICAL, msg);
    co_return makeError(MetaCode::kNoPermission, msg);
  }

  inode.nlink--;
  SetAttr::advanceAuto(inode.ctime, now.value_or(UtcClock::now().castGranularity(config_.time_granularity())));

  // add into read conflict set
  CO_RETURN_ON_ERROR(co_await inode.addIntoReadConflict(txn));
  CO_RETURN_ON_ERROR(co_await entry.addIntoReadConflict(txn));

  if (entry.isSymlink() || entry.isSpecial()) {
    // remove symlink or special inode: no data to reclaim
    CO_RETURN_ON_ERROR(co_await entry.remove(txn));
    if (inode.nlink != 0) {
      CO_RETURN_ON_ERROR(co_await inode.store(txn));
    } else {
      CO_RETURN_ON_ERROR(co_await inode.remove(txn));
    }
  } else {
    // remove directory or file
    CO_RETURN_ON_ERROR(co_await inode.store(txn));
    CO_RETURN_ON_ERROR(co_await entry.remove(txn));

    if (inode.isDirectory()) {
      if (inode.nlink != 0) {
        XLOGF(DFATAL, "Directory {} nlink != 0", inode);
        co_return makeError(MetaCode::kFoundBug);
      }
      if (inode.asDirectory().parent != entry.parent) {
        XLOGF(DFATAL, "Directory inode {}, entry {}, parent not match", inode.asDirectory(), entry);
        co_return makeError(MetaCode::kFoundBug);
      }
    }

    if (inode.nlink != 0) {
      // this is not last reference, can't remove
      XLOGF(DBG, "Inode {} has {} links after remove {}", inode.id, inode.nlink, entry);
    } else {
      CO_RETURN_ON_ERROR(co_await queues_->add(txn, inode, std::move(gcInfo)));
    }
  }
  co_return Void{};
}

GcSessionView GcManager::sessionView() const {
  GcSessionView view{.check = config_.gc().check_session(), .memory = config_.gc().session_check_mode() == "memory"};
  if (!view.memory) return view;
  auto snapshot = sessionManager_->snapshot();
  if (snapshot) {
    const auto age = SteadyClock::now() - snapshot->steadyStartedAt;
    if (age <= std::chrono::nanoseconds(config_.gc().session_snapshot_max_age()) &&
        snapshot->startedAt <= UtcTime::now()) {
      view.snapshot = std::move(snapshot);
    }
    if (!view.snapshot) {
      XLOGF_EVERY_MS(
          WARN,
          60000,
          "GC session snapshot unavailable: reason={}, age_ms={}, max_age_ms={}, scan_started_at={}, now={}; "
          "check full scan duration, failures and clock synchronization",
          age > std::chrono::nanoseconds(config_.gc().session_snapshot_max_age()) ? "expired" : "future timestamp",
          std::chrono::duration_cast<std::chrono::milliseconds>(age).count(),
          config_.gc().session_snapshot_max_age().asMs().count(),
          snapshot->startedAt,
          UtcTime::now());
    }
  } else {
    XLOGF_EVERY_MS(WARN, 60000, "GC session snapshot unavailable: no complete successful scan has been published");
  }
  return view;
}

void GcManager::refreshGcDelays() {
  const auto config = config_.gc().clone();
  const auto space = fileHelper_->gcSpaceStatus();
  const auto baseDelay = [&](bool directory) {
    const auto &steps = directory ? config.gc_directory_delay_steps() : config.gc_file_delay_steps();
    const auto defaultDelay = directory ? config.gc_directory_delay() : config.gc_file_delay();
    auto base = defaultDelay;
    const bool fallback = !steps.empty() && !space.complete;
    if (steps.empty()) {
      // Already bounded by defaultDelay; incomplete samples need no additional cap.
      if (space.minFreeRatio && *space.minFreeRatio * 100 < config.gc_delay_free_space_threshold()) base = 0_s;
    } else {
      base = steps.front().delay();
      if (space.maxUsedRatio) {
        for (const auto &step : steps) {
          if (*space.maxUsedRatio < step.used_ratio()) break;
          base = step.delay();
        }
      }
      // Unknown active-node space caps retention; inactive nodes without a valid
      // sample are excluded. Valid pressure can still select a shorter delay.
      if (fallback) base = std::min(base, defaultDelay);
    }
    auto &previous = directory ? directoryDelayState_ : fileDelayState_;
    const GcDelayState current{base, fallback, space.historyNodes != 0};
    if (!previous || *previous != current) {
      XLOGF_IF(WARN,
               previous || fallback || space.historyNodes != 0 || base < defaultDelay,
               "GC {} delay policy: previous_ms={}, current_ms={}, min_free_ratio={}, complete={}, fallback={}, "
               "history_nodes={}",
               directory ? "directory" : "file",
               previous ? previous->delay.asMs().count() : -1,
               base.asMs().count(),
               space.minFreeRatio.value_or(-1),
               space.complete,
               fallback,
               space.historyNodes);
      previous = current;
    }
    (directory ? gcDirectoryDelayMs_ : gcFileDelayMs_).set(base.asMs().count());
    return base;
  };
  const auto file = baseDelay(false);
  const auto fileEntry = config_.read_sessions().enable() ? std::max(file, config.normal_gc_min_delay()) : file;
  const auto directoryBase = baseDelay(true);
  // Once admitted, any node's fresh complete scan must cover the write-open grace window.
  // Apply this in both modes: a distributed task may execute on a memory-mode node.
  // Disabling checks must not let re-enabling bypass the entry safety window either.
  // Execution, continuations and moves only require a fresh scan.
  const auto directory = std::max(directoryBase, config.session_snapshot_max_age() + config.session_check_grace());
  gcFileDelayNs_.store(fileEntry.count(), std::memory_order_relaxed);
  gcDirectoryDelayNs_.store(directory.count(), std::memory_order_relaxed);
  gcBlobDelayNs_.store((file + config.blob_dir_gc_delay()).count(), std::memory_order_relaxed);
  // File admission follows scan progress; directory admission uses the fixed safety floor.
  // Keep both effective delays separate from the space-policy gauges/logs.
  const auto sessions = sessionView();
  gcSessionReady.set(!sessions.memory || sessions.snapshot != nullptr);
  gcEffectiveDirectoryDelayMs.set(directory.asMs().count());
  if (!sessions.ready()) {
    gcEffectiveFileDelayMs.set(-1);
  } else {
    const auto sessionDelay =
        sessions.usesMemory() ? Duration(UtcTime::now() - sessions.snapshot->startedAt) + config.session_check_grace()
                              : 0_s;
    gcEffectiveFileDelayMs.set(std::max(fileEntry, sessionDelay).asMs().count());
  }
}

CoTryTask<size_t> GcManager::scavengeBlobDirChunks(const Inode &inode) {
  const auto &dir = inode.asDirectory();
  if (UNLIKELY(!dir.isBlobDir() || dir.layout.empty())) {
    // a blob dir gets a non-empty layout at mkdir and both are immutable afterwards
    XLOGF(DFATAL, "blob dir tombstone {} has no blobDir flag or an empty layout", inode);
    co_return makeError(MetaCode::kFoundBug, fmt::format("invalid blob dir tombstone {}", inode.id));
  }
  // The sweep ranges follow the directory format; a newer format may place objects outside
  // them. Keep the tombstone queued (the task fails and is rescanned, like a missing client)
  // until a meta server that understands the format sweeps it — never drop it half-swept.
  if (auto format = blobdir::BlobDirectory::checkDirFormat(inode); format.hasError()) {
    XLOGF_EVERY_MS(ERR,
                   60000,
                   "blob dir tombstone {} cannot be swept by this meta server: {}",
                   inode.id,
                   format.error());
    CO_RETURN_ERROR(format);
  }
  // removeDirChunks covers both namespaces (index on the index layout, data on it and every data
  // layout the directory ever listed) and runs the backend's logical deletion state machine per
  // object; the addressing needs nothing beyond the inode id and
  // the layouts, fixed or append-only since mkdir
  auto blobDir = pickBlobDir();
  if (UNLIKELY(blobDir == nullptr)) {
    // keep the tombstone queued (the task fails and is rescanned) instead of sweeping
    // nothing and dropping the inode, which would silently leak every chunk
    co_return makeError(StatusCode::kInvalidConfig, "meta storage client cannot serve blob directories");
  }
  auto removed = co_await blobDir->removeDirChunks(UserInfo(storage::kMetaUid, Gid(0)),
                                                   inode.id,
                                                   dir.layout,
                                                   config_.gc().remove_chunks_batch_size(),
                                                   dir.blobDir->dataLayouts);
  CO_RETURN_ON_ERROR(removed);
  chunksDist.addSample(*removed, {{monitor::TagKey::kInstance, instanceOf(GcLane::BLOB_DIRECTORY)}});
  co_return *removed;
}

void GcManager::logDirectoryGc(const Inode &inode) {
  Event(Event::Type::GC)
      .addField("inode", inode.id)
      .addField("owner", inode.acl.uid)
      .addField("parent", inode.asDirectory().parent)
      .addField("name", inode.asDirectory().name)
      .log();
  metaEventTraceLog_.append(MetaEventTrace{.eventType = Event::Type::GC,
                                           .inodeId = inode.id,
                                           .parentId = inode.asDirectory().parent,
                                           .entryName = inode.asDirectory().name,
                                           .ownerId = inode.acl.uid});
}

void GcManager::logFileGc(const GcFile &file, size_t chunks, GcLane lane) {
  chunksDist.addSample(chunks, {{monitor::TagKey::kInstance, instanceOf(lane)}});
  Event(Event::Type::GC)
      .addField("inode", file.id)
      .addField("owner", file.owner)
      .addField("length", file.length)
      .addField("chunks", chunks)
      .log();
  metaEventTraceLog_.append(MetaEventTrace{
      .eventType = Event::Type::GC,
      .inodeId = file.id,
      .ownerId = file.owner,
      .length = file.length,
      .removedChunks = chunks,
  });
}

GcManager::GcLane GcManager::fileLaneOf(uint8_t priority) {
  for (size_t i = 1; i < kFileLanes.size(); ++i) {
    if (priority < kFileLanes[i].priority) return kFileLanes[i - 1].lane;
  }
  return kFileLanes.back().lane;
}

GcWorkerPriority::Lane GcManager::workerPriorityOf(uint8_t priority) {
  switch (fileLaneOf(priority)) {
    case GcLane::FILE_XLARGE:
      return GcWorkerPriority::kXLarge;
    case GcLane::FILE_LARGE:
      return GcWorkerPriority::kLarge;
    case GcLane::FILE_MEDIUM:
      return GcWorkerPriority::kMedium;
    case GcLane::FILE_SMALL:
      return GcWorkerPriority::kSmall;
    default:
      XLOGF(FATAL, "invalid file GC lane for priority {}", priority);
  }
}

CoTask<void> GcManager::runGcJob(GcJob job) {
  // Every storage call observes shutdown through the same request context.
  auto ctxGuard = RequestInfo::set(stop_);
  const bool enabled = config_.gc().enable() && !stop_;
  auto begin = SteadyClock::now();
  // Disabled jobs still hand off their durable entry. Shutdown waits for the current request
  // to return, then explicit stop_ checks leave unfinished tasks in place for restart.
  auto result = co_await job.job();
  if (!enabled || stop_) co_return;
  monitor::TagSet tag{{monitor::TagKey::kInstance, instanceOf(job.lane)}};
  if (result.hasError()) {
    XLOGF(ERR, "GC task {} failed, error {}", job.name, result.error());
    gcFailCount.addSample(1, tag);
  } else {
    gcSuccCount.addSample(1, tag);
    gcLatency.addSample(SteadyClock::now() - begin, tag);
  }
}

}  // namespace hf3fs::meta::server
