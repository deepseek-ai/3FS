#include "meta/service/MetaOperator.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <fcntl.h>
#include <fmt/core.h>
#include <folly/Conv.h>
#include <folly/Expected.h>
#include <folly/Overload.h>
#include <folly/Random.h>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Invoke.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/functional/Invoke.h>
#include <folly/functional/Partial.h>
#include <folly/logging/xlog.h>
#include <functional>
#include <memory>
#include <optional>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <vector>

#include "common/app/NodeId.h"
#include "common/kv/ITransaction.h"
#include "common/kv/WithTransaction.h"
#include "common/monitor/Recorder.h"
#include "common/serde/ClientContext.h"
#include "common/utils/BackgroundRunner.h"
#include "common/utils/CPUExecutorGroup.h"
#include "common/utils/Coroutine.h"
#include "common/utils/CoroutinesPool.h"
#include "common/utils/Duration.h"
#include "common/utils/FaultInjection.h"
#include "common/utils/MagicEnum.hpp"
#include "common/utils/Result.h"
#include "common/utils/RobinHood.h"
#include "common/utils/UtcTime.h"
#include "fbs/meta/Service.h"
#include "fbs/meta/Utils.h"
#include "fdb/FDBRetryStrategy.h"
#include "meta/components/BalancedChainAllocator.h"
#include "meta/components/ChainAllocator.h"
#include "meta/components/Distributor.h"
#include "meta/components/FileHelper.h"
#include "meta/components/Forward.h"
#include "meta/components/InodeIdAllocator.h"
#include "meta/components/MetaCache.h"
#include "meta/components/SessionManager.h"
#include "meta/service/JsonOperations.h"
#include "meta/store/Idempotent.h"
#include "meta/store/Inode.h"
#include "meta/store/MetaStore.h"
#include "meta/store/Operation.h"
#include "meta/store/PathResolve.h"
#include "meta/store/Utils.h"
#include "meta/store/ops/BatchOperation.h"

#define AUTHENTICATE(user)                             \
  do {                                                 \
    if (config_.authenticate()) {                      \
      CO_RETURN_ON_ERROR(co_await authenticate(user)); \
    }                                                  \
  } while (0)

namespace hf3fs::meta::server {
using namespace std::chrono_literals;

namespace {
// GC reads must not evict what foreground requests cache.
std::shared_ptr<kv::IKVEngine> withoutReadFill(std::shared_ptr<kv::IKVEngine> engine) {
  if (auto *cacheAware = dynamic_cast<CacheAwareKVEngine *>(engine.get())) return cacheAware->withoutReadFill();
  return engine;
}
}  // namespace

template <typename Func, typename Arg>
auto MetaOperator::runOp(Func &&func, Arg &&arg)
    -> CoTryTask<typename std::invoke_result_t<Func, MetaStore, Arg &&>::element_type::RspT> {
#ifndef NDEBUG
  auto fi = FaultInjection::clone();
#endif
  auto deadline = std::optional<SteadyTime>();
  bool readonly = config_.readonly();
  if constexpr (std::is_base_of_v<ReqBase, std::remove_reference_t<Arg>>) {
    CO_RETURN_ON_ERROR(arg.valid());
    // requests authenticated with a read-only token are restricted to read-only operations
    readonly |= arg.user.readonly;
    if (config_.operation_timeout() != 0_s) {
      deadline = SteadyClock::now() + config_.operation_timeout();
    }
  }
  auto txn = kvEngine_->createReadWriteTransaction();
  auto op = ((*metaStore_).*func)(std::forward<Arg>(arg));
  auto driver = OperationDriver(*op, arg, deadline);
  auto result = co_await driver.run(std::move(txn), createRetryConfig(), readonly);
  if constexpr (std::is_base_of_v<ReqBase, std::remove_reference_t<Arg>>) {
    if (result) CO_RETURN_ON_ERROR(arg.adaptResponseFeatures(*result));
  }
  co_return result;
}

CoTryTask<Inode> MetaOperator::runBatch(InodeId inodeId,
                                        std::unique_ptr<BatchedOp> op,
                                        std::optional<SteadyTime> deadline) {
#ifndef NDEBUG
  auto fi = FaultInjection::clone();
#endif
  assert(op);
  Result<Inode> result = makeError(MetaCode::kOperationTimeout);
  auto cached = op->replayCachedResults();
  // The driver's admission checks, which must also hold once the asynchronous
  // validation of a cached answer has finished.
  const auto admitted = [&] { return !config_.readonly() && (!deadline || SteadyClock::now() < *deadline); };
  if (!cached && config_.meta_cache().cached_data_sync() && admitted()) {
    if (auto *cache = metaStore_->readCache()) {
      cached = co_await op->tryCachedDataSync(*cache, *kvEngine_);
      if (!admitted()) cached.reset();
    }
  }
  if (cached) {
    result = std::move(*cached);
    op->finish(result);
  } else {
    auto txn = kvEngine_->createReadWriteTransaction();
    auto driver = OperationDriver(*op, Void{}, deadline);
    result = co_await driver.run(std::move(txn), createRetryConfig(), config_.readonly());
  }
  if (!result.hasError()) {
    XLOGF_IF(FATAL, inodeId != result->id, "expected {}, get {}", inodeId, result->id);
  }

  batches_.withLock(
      [&](auto &map) {
        auto iter = map.find(op->inodeId_);
        XLOGF_IF(FATAL, iter == map.end(), "shouldn't happen");
        if (!iter->second.wakeupNext()) {
          map.erase(iter);
        }
      },
      op->inodeId_);
  co_return result;
}

template <typename Req, typename Rsp>
CoTryTask<Rsp> MetaOperator::runInBatch(InodeId inodeId, Req req) {
  CO_RETURN_ON_ERROR(req.valid());
  auto deadline = std::optional<SteadyTime>();
  if (config_.operation_timeout() != 0_s) {
    deadline = SteadyClock::now() + config_.operation_timeout();
  }
  // req.forward is set when another meta forwarded this request to its owner;
  // it is caller-supplied, so the split reflects the declared source.
  auto opName = fmt::format("{}_{}", MetaSerde<>::getRpcName(req), req.forward ? "forwarded" : "local");
  OperationRecorder::Guard guard(OperationRecorder::server(), opName, req.user.uid);
  if constexpr (std::is_same_v<Req, SyncReq> || std::is_same_v<Req, CloseReq>) {
    constexpr auto method = std::is_same_v<Req, SyncReq> ? ResultCache::Method::Sync : ResultCache::Method::Close;
    // A completed retry need not wait behind an unrelated operation on this inode. A timestamp
    // event also needs deduplication when no storage length query was required.
    if (BatchedOp::mayHaveCachedResult(req)) {
      bool timesCommitted = true;
      if (auto cached = metaStore_->getResultCache().get({req.client.uuid, req.uuid, method, req.inode, req.user.uid},
                                                         std::nullopt,
                                                         &timesCommitted)) {
        Result<Rsp> result = Rsp(std::move(*cached));
        if constexpr (std::is_same_v<Req, SyncReq>) result->timesCommitted = timesCommitted;
        // A cache hit must obey the requesting client's capabilities as well.
        auto supported = req.adaptResponseFeatures(*result);
        if (!supported) result = makeError(supported.error());
        guard.finish(result, true);
        co_return result;
      }
    }
  }
  BatchedOp::Waiter<Req, Rsp> waiter(std::move(req));
  auto op = addBatchReq(inodeId, waiter);
  co_await waiter.baton;
  if (op) {
    co_await runBatch(inodeId, std::move(op), deadline);
  }
  auto result = waiter.getResult();
  if (result) {
    auto supported = waiter.req.adaptResponseFeatures(*result);
    if (!supported) result = makeError(supported.error());
  }
  guard.finish(result, waiter.replayed);
  co_return result;
}

MetaOperator::MetaOperator(const Config &cfg,
                           flat::NodeId nodeId,
                           std::shared_ptr<kv::IKVEngine> kvEngine,
                           std::shared_ptr<client::ICommonMgmtdClient> mgmtdClient,
                           std::shared_ptr<storage::client::StorageClient> storageClient,
                           std::vector<std::shared_ptr<storage::client::StorageClient>> gcStorageClients,
                           std::unique_ptr<Forward> forward,
                           std::shared_ptr<MetaCache> cache,
                           meta_cache_directory::client::ReadSessionClient *readSessions)
    : config_(cfg),
      nodeId_(nodeId),
      metaEventTraceLog_(config_.event_trace_log()),
      kvEngine_(kvEngine),
      mgmtd_(mgmtdClient),
      distributor_(std::make_shared<Distributor>(cfg.distributor(), nodeId, kvEngine)),
      userStore_(std::make_shared<core::UserStoreEx>(*kvEngine_, config_.retry_transaction(), config_.user_cache())),
      inodeIdAlloc_(InodeIdAllocator::create(kvEngine)),
      chainAlloc_(std::make_shared<BalancedChainAllocator>(mgmtdClient, storageClient, cfg.balanced_chain_allocator())),
      fileHelper_(std::make_shared<FileHelper>(cfg, mgmtdClient, storageClient)),
      sessionManager_(
          std::make_shared<SessionManager>(cfg.session_manager(), nodeId, kvEngine_, mgmtdClient, metaEventTraceLog_)),
      gcManager_(std::make_shared<GcManager>(cfg,
                                             nodeId,
                                             metaEventTraceLog_,
                                             withoutReadFill(kvEngine_),
                                             mgmtdClient,
                                             inodeIdAlloc_,
                                             fileHelper_,
                                             sessionManager_,
                                             userStore_,
                                             std::move(gcStorageClients))),
      forward_(std::move(forward)),
      readSessions_(std::make_unique<ReadSessionManager>(cfg.read_sessions(), readSessions)),
      metaStore_(std::make_unique<MetaStore>(cfg,
                                             metaEventTraceLog_,
                                             distributor_,
                                             inodeIdAlloc_,
                                             chainAlloc_,
                                             fileHelper_,
                                             sessionManager_,
                                             gcManager_,
                                             std::move(cache))) {
  sessionManager_->setCloseFunc(
      [&](const auto &req) -> CoTryTask<void> { co_return (co_await close(req)).then([](auto &) { return Void{}; }); });
  sessionManager_->setTimeGranularity([this] { return config_.time_granularity(); });
  gcManager_->setReadSessionCheck(
      [this](std::vector<InodeId> inodes) { return readSessions_->check(std::move(inodes)); });
}

CoTryTask<void> MetaOperator::init(std::optional<Layout> layout) {
  XLOGF(INFO, "MetaOperator::init");
  if (layout.has_value()) {
    CO_RETURN_ON_ERROR(co_await runOp(&MetaStore::initFs, *layout));
  }

  if (!metaEventTraceLog_.open()) {
    XLOGF(CRITICAL, "Failed to open trace log in directory: {}", config_.event_trace_log().trace_file_dir());
    co_return makeError(StatusCode::kIOError);
  }

  CO_RETURN_ON_ERROR(co_await gcManager_->init());
  XLOGF(INFO, "MetaOperator::init success.");
  co_return Void{};
}

void MetaOperator::start(CPUExecutorGroup &exec) {
  XLOGF(INFO,
        "MetaOperator::start, executor name={}, threads={}, strategy={}",
        exec.getName(),
        exec.size(),
        magic_enum::enum_name(exec.getStrategy()));

  distributor_->start(exec);
  fileHelper_->start(exec);
  sessionManager_->start(exec);
  gcManager_->start();
  chainAlloc_->start(exec);

  bgRunner_ = std::make_unique<BackgroundRunner>(&exec.randomPick());
  bgRunner_->start(
      "sync_close_result_cache_clean",
      [&]() -> CoTask<void> {
        metaStore_->getResultCache().pruneExpired();
        co_return;
      },
      [] { return 1_min; });
  bgRunner_->start(
      "top_inodes",
      [&]() -> CoTask<void> {
        TopK::inodes().log(config_.top_inodes());
        TopK::entries().log(config_.top_inodes());
        co_return;
      },
      config_.top_inodes().interval_getter());

  // Always create the tracker so atime updates can be enabled at runtime.
  atimeTracker_ = std::make_unique<AtimeTracker>(config_.atime(), kvEngine_);
  atimeTracker_->start(exec);

  bgRunner_->start(
      "idempotent_clean",
      [&]() -> CoTask<void> {
        if (!isFirstMeta(*mgmtd_, nodeId_)) co_return;

        auto prev = std::optional<std::string>();
        size_t total = 0, cleaned = 0;
        auto more = true;
        while (more && !stop_) {
          size_t t = 0, c = 0;
          auto strategy = kv::FDBRetryStrategy(createRetryConfig());
          auto txn = kvEngine_->createReadWriteTransaction();
          auto result = co_await kv::WithTransaction(strategy).run(
              std::move(txn),
              [&](kv::IReadWriteTransaction &txn) -> CoTryTask<std::pair<std::string, bool>> {
                co_return co_await Idempotent::clean(txn, prev, config_.idempotent_record_expire(), 2048, t, c);
              });
          if (!result) {
            XLOGF(ERR, "Clean idempotent record failed, {}", result.error());
            break;
          }
          total += t;
          cleaned += c;
          prev = result->first;
          more = result->second;
        }
        XLOGF(INFO, "Clean idempotent record, total {}, cleaned {}", total, cleaned);
        co_return;
      },
      config_.idempotent_record_clean_getter());
}

void MetaOperator::beforeStop() {
  XLOGF(INFO, "MetaOperator::beforeStop");
  stop_ = true;
  if (distributor_) {
    distributor_->stopAndJoin(true);
  }
  XLOGF(INFO, "MetaOperator::beforeStop finished");
}

void MetaOperator::afterStop() {
  XLOGF(INFO, "MetaOperator::afterStop");
  if (bgRunner_) {
    XLOGF(INFO, "MetaOperator stop bgRunner");
    folly::coro::blockingWait(bgRunner_->stopAll());
    bgRunner_.reset();
  }
  if (atimeTracker_) {
    XLOGF(INFO, "MetaOperator stop atimeTracker");
    atimeTracker_->stopAndJoin();
    atimeTracker_.reset();
  }
  if (gcManager_) {
    XLOGF(INFO, "MetaOperator stop gcManager");
    gcManager_->stopAndJoin();
  }
  if (sessionManager_) {
    XLOGF(INFO, "MetaOperator stop sessionManager");
    sessionManager_->stopAndJoin();
  }
  if (fileHelper_) {
    XLOGF(INFO, "MetaOperator stop fileHelper");
    fileHelper_->stopAndJoin();
  }
  if (chainAlloc_) {
    XLOGF(INFO, "MetaOperator stop chain allocator");
    chainAlloc_->stopAndJoin();
  }
  XLOGF(INFO, "MetaOperator close event trace log");
  metaEventTraceLog_.close();
  XLOGF(INFO, "MetaOperator::afterStop finished");
}

kv::FDBRetryStrategy::Config MetaOperator::createRetryConfig() const {
  return kv::FDBRetryStrategy::Config{config_.retry_transaction().max_backoff(),
                                      config_.retry_transaction().max_retry_count(),
                                      true};
}

CoTryTask<void> MetaOperator::authenticate(UserInfo &userInfo) {
  static monitor::CountRecorder failed("meta_server.auth_failed");
  auto guard = folly::makeGuard(
      [&]() { failed.addSample(1, {{monitor::TagKey::kUid, folly::to<std::string>(userInfo.uid.toUnderType())}}); });

  auto ret = co_await userStore_->authenticate(userInfo, config_.authenticate_allow_any_uid());
  CO_RETURN_ON_ERROR(ret);

  guard.dismiss();
  co_return Void{};
}

CoTryTask<std::optional<flat::UserAttr>> MetaOperator::findUser(Uid uid) {
  auto user = co_await userStore_->getUser(uid);
  if (user) co_return std::move(*user);
  // The user store reports an unknown uid as an authentication failure; anything else is a real error.
  if (user.error().code() == StatusCode::kAuthenticationFail) co_return std::nullopt;
  CO_RETURN_ERROR(user);
}

CoTryTask<void> MetaOperator::prepareTransfer(SetAttrReq &req) {
  constexpr auto kChownTransfer = flat::UserCapabilities::kChownTransfer;
  // Only a non-root caller giving an inode away may transfer it, see SetAttr::chownTransfer.
  if (!req.uid || *req.uid == req.user.uid || req.user.isRoot()) co_return Void{};
  if (config_.authenticate_allow_any_uid()) {
    // This mode trusts the identity a root token claims without loading the user, so load the capabilities here,
    // for this request only. The token could act as uid 0 anyway; a token of the caller itself loaded the same.
    auto caller = co_await findUser(req.user.uid);
    CO_RETURN_ON_ERROR(caller);
    if (*caller) req.user.capabilities = (*caller)->capabilities;
  }
  if (!req.user.capabilities.has(kChownTransfer) || *req.uid == Uid(0)) co_return Void{};
  auto target = co_await findUser(*req.uid);
  CO_RETURN_ON_ERROR(target);
  // Excluding chown-transfer users keeps a transferred inode from being passed on again.
  if (*target && !(*target)->root && !(*target)->admin && !(*target)->capabilities.has(kChownTransfer)) {
    req.transferTarget = UserInfo((*target)->uid, (*target)->gid, (*target)->groups);
  }
  co_return Void{};
}

CoTryTask<JsonRsp> MetaOperator::jsonRequest(JsonReq req) {
  CO_RETURN_ON_ERROR(req.valid());
  AUTHENTICATE(req.user);
  co_return co_await JsonOperations::execute(*this, req);
}

CoTryTask<AuthRsp> MetaOperator::authenticate(AuthReq req) {
  AUTHENTICATE(req.user);
  co_return AuthRsp(std::move(req.user));
}

CoTryTask<StatFsRsp> MetaOperator::statFs(StatFsReq req) {
  AUTHENTICATE(req.user);
  co_return co_await runOp(&MetaStore::statFs, req);
}

CoTryTask<StatRsp> MetaOperator::stat(StatReq req) {
  AUTHENTICATE(req.user);
  co_return co_await runOp(&MetaStore::stat, req);
}

CoTryTask<BatchStatRsp> MetaOperator::batchStat(BatchStatReq req) {
  AUTHENTICATE(req.user);
  co_return co_await runOp(&MetaStore::batchStat, req);
}

CoTryTask<BatchStatByPathRsp> MetaOperator::batchStatByPath(BatchStatByPathReq req) {
  AUTHENTICATE(req.user);
  co_return co_await runOp(&MetaStore::batchStatByPath, req);
}

CoTryTask<GetRealPathRsp> MetaOperator::getRealPath(GetRealPathReq req) {
  AUTHENTICATE(req.user);
  co_return co_await runOp(&MetaStore::getRealPath, req);
}

CoTryTask<OpenRsp> MetaOperator::open(OpenReq req) {
  AUTHENTICATE(req.user);
  co_return co_await runOp(&MetaStore::open, req);
}

CoTryTask<TruncateRsp> MetaOperator::truncate(TruncateReq req) {
  // Compatibility endpoint only: method 13 must never be reused.
  XLOGF(WARN, "truncate is deprecated, update client {}", req.client.hostname);
  co_return makeError(StatusCode::kNotImplemented, "truncate is deprecated, update client");
}

CoTryTask<SyncRsp> MetaOperator::sync(SyncReq req) {
  // NOTE: don't auth user for sync, except a truncate: it drops set-ID bits after a write permission check, which
  // needs the caller's groups from the user store. Like create, it runs in batch and bypasses runOp's readonly check.
  if (req.truncated) {
    AUTHENTICATE(req.user);
    if (req.user.readonly) {
      co_return makeError(StatusCode::kReadOnlyMode, "Rejected by read-only token");
    }
  }
  auto node = distributor_->getServer(req.inode);
  if (node == distributor_->nodeId()) {
    auto inodeId = req.inode;
    co_return co_await runInBatch<SyncReq, SyncRsp>(inodeId, std::move(req));
  } else {
    co_return co_await forward_->forward<SyncReq, SyncRsp>(node, std::move(req));
  }
}

CoTryTask<CloseRsp> MetaOperator::close(CloseReq req) {
  // Note: don't auth user here
  auto node = distributor_->getServer(req.inode);
  if (node == distributor_->nodeId()) {
    auto inodeId = req.inode;
    co_return co_await runInBatch<CloseReq, CloseRsp>(inodeId, std::move(req));
  } else {
    co_return co_await forward_->forward<CloseReq, CloseRsp>(node, std::move(req));
  }
}

CoTryTask<CreateRsp> MetaOperator::create(CreateReq req) {
  AUTHENTICATE(req.user);
  // create may run in batch and bypass runOp's readonly check, so reject read-only tokens here
  if (req.user.readonly) {
    co_return makeError(StatusCode::kReadOnlyMode, "Rejected by read-only token");
  }
  CO_RETURN_ON_ERROR(req.valid());

  XLOGF(DBG, "create {}", req);

  if (req.path.path->has_parent_path()) {
    // try open first.
    auto result = co_await runOp(&MetaStore::tryOpen, req);
    if (result.hasValue() || req.path.path->has_parent_path()) {
      co_return result;
    }
    if (!req.valid()) {
      auto msg = fmt::format("req {} not valid after try open", req);
      XLOG(DFATAL, msg);
      co_return makeError(MetaCode::kFoundBug, std::move(msg));
    }

    XLOGF(DBG, "create {}", req);
  }

  auto node = distributor_->getServer(req.path.parent);
  if (node == distributor_->nodeId()) {
    auto parentId = req.path.parent;
    co_return co_await runInBatch<CreateReq, CreateRsp>(parentId, std::move(req));
  } else {
    co_return co_await forward_->forward<CreateReq, CreateRsp>(node, std::move(req));
  }
}

CoTryTask<MkdirsRsp> MetaOperator::mkdirs(MkdirsReq req) {
  AUTHENTICATE(req.user);
  co_return co_await runOp(&MetaStore::mkdirs, req);
}

CoTryTask<SymlinkRsp> MetaOperator::symlink(SymlinkReq req) {
  AUTHENTICATE(req.user);
  co_return co_await runOp(&MetaStore::symlink, req);
}

CoTryTask<MknodRsp> MetaOperator::mknod(MknodReq req) {
  AUTHENTICATE(req.user);
  co_return co_await runOp(&MetaStore::mknod, req);
}

CoTryTask<RemoveRsp> MetaOperator::remove(RemoveReq req) {
  AUTHENTICATE(req.user);
  co_return co_await runOp(&MetaStore::remove, req);
}

CoTryTask<RenameRsp> MetaOperator::rename(RenameReq req) {
  AUTHENTICATE(req.user);
  co_return co_await runOp(&MetaStore::rename, req);
}

CoTryTask<ListRsp> MetaOperator::list(ListReq req) {
  AUTHENTICATE(req.user);
  co_return co_await runOp(&MetaStore::list, req);
}

CoTryTask<HardLinkRsp> MetaOperator::hardLink(HardLinkReq req) {
  AUTHENTICATE(req.user);
  co_return co_await runOp(&MetaStore::hardLink, req);
}

CoTryTask<SetAttrRsp> MetaOperator::setAttr(SetAttrReq req) {
  // Only the user store grants capabilities, never the caller; see SetAttr::chownTransfer.
  req.user.capabilities = {};
  req.transferTarget.reset();
  AUTHENTICATE(req.user);
  // setAttr without a path runs in batch and bypasses runOp's readonly check, so reject here
  if (req.user.readonly) {
    co_return makeError(StatusCode::kReadOnlyMode, "Rejected by read-only token");
  }
  if (config_.authenticate()) CO_RETURN_ON_ERROR(co_await prepareTransfer(req));
  if (req.path.path) {
    co_return co_await runOp(&MetaStore::setAttr, req);
  }

  auto node = distributor_->getServer(req.path.parent);
  if (node == distributor_->nodeId()) {
    auto parentId = req.path.parent;
    co_return co_await runInBatch<SetAttrReq, SetAttrRsp>(parentId, std::move(req));
  } else {
    co_return co_await forward_->forward<SetAttrReq, SetAttrRsp>(node, std::move(req));
  }
}

CoTryTask<LockDirectoryRsp> MetaOperator::lockDirectory(LockDirectoryReq req) {
  AUTHENTICATE(req.user);
  co_return co_await runOp(&MetaStore::lockDirectory, req);
}

CoTryTask<PruneSessionRsp> MetaOperator::pruneSession(PruneSessionReq req) {
  co_return co_await runOp(&MetaStore::pruneSession, req);
}

CoTryTask<DropUserCacheRsp> MetaOperator::dropUserCache(DropUserCacheReq req) {
  if (req.dropAll) {
    userStore_->cache().clear();
  } else if (req.uid) {
    userStore_->cache().clear(*req.uid);
  }
  co_return DropUserCacheRsp{};
}

CoTryTask<StartMigrationRsp> MetaOperator::startMigration(StartMigrationReq req) {
  AUTHENTICATE(req.user);
  co_return co_await runOp(&MetaStore::startMigration, req);
}

CoTryTask<CompleteMigrationRsp> MetaOperator::completeMigration(CompleteMigrationReq req) {
  AUTHENTICATE(req.user);
  co_return co_await runOp(&MetaStore::completeMigration, req);
}

CoTryTask<RemoveSecondLayoutRsp> MetaOperator::removeSecondLayout(RemoveSecondLayoutReq req) {
  AUTHENTICATE(req.user);
  co_return co_await runOp(&MetaStore::removeSecondLayout, req);
}

CoTryTask<BatchUpdateAtimeRsp> MetaOperator::batchUpdateAtime(BatchUpdateAtimeReq req) {
  if (!config_.atime().enable()) co_return BatchUpdateAtimeRsp{};

  bool shouldForward = atimeTracker_->enableForward() && !req.forward;

  std::vector<InodeId> local;
  std::map<flat::NodeId, std::vector<InodeId>> remote;

  for (auto id : req.inodes) {
    if (!shouldForward || distributor_->getServer(id) == distributor_->nodeId()) {
      local.push_back(id);
    } else {
      remote[distributor_->getServer(id)].push_back(id);
    }
  }

  atimeTracker_->addInodes(local);

  if (remote.empty()) co_return BatchUpdateAtimeRsp{};

  auto fwdTimeout = atimeTracker_->forwardTimeout();
  std::vector<CoTask<void>> tasks;
  for (auto &[nodeId, inodes] : remote) {
    tasks.push_back([](Forward *fwd,
                       AtimeTracker *tracker,
                       flat::NodeId nodeId,
                       UserInfo user,
                       std::vector<InodeId> inodes,
                       Duration timeout) -> CoTask<void> {
      auto subReq = BatchUpdateAtimeReq(std::move(user), inodes);
      auto result = co_await fwd->forward<BatchUpdateAtimeReq, BatchUpdateAtimeRsp>(nodeId, std::move(subReq), timeout);
      if (!result) {
        XLOGF(DBG, "atime forward to {} failed: {}, processing locally", nodeId, result.error());
        tracker->addInodes(inodes);
      }
    }(forward_.get(), atimeTracker_.get(), nodeId, req.user, std::move(inodes), fwdTimeout));
  }

  co_await folly::coro::collectAllRange(std::move(tasks));

  co_return BatchUpdateAtimeRsp{};
}

CoTryTask<ReportReadSessionsRsp> MetaOperator::reportReadSessions(ReportReadSessionsReq req) {
  // Like atime reports, this mount-wide lifecycle RPC relies on peer admission. It bypasses
  // runOp, so it records its own operation metrics, including the directory round trip.
  OperationRecorder::Guard guard(OperationRecorder::server(), MetaSerde<>::getRpcName(req), req.user.uid);
  auto result = co_await readSessions_->report(req);
  guard.finish(result);
  co_return result;
}

CoTryTask<QueryReadSessionsRsp> MetaOperator::queryReadSessions(QueryReadSessionsReq req) {
  OperationRecorder::Guard guard(OperationRecorder::server(), MetaSerde<>::getRpcName(req), req.user.uid);
  auto result = co_await readSessions_->query(req);
  guard.finish(result);
  co_return result;
}

CoTryTask<TestRpcRsp> MetaOperator::testRpc(TestRpcReq req) {
  // don't need auth user
  co_return co_await runOp(&MetaStore::testRpc, req);
}

}  // namespace hf3fs::meta::server
