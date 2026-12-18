#include "MgmtdState.h"

#include "MgmtdConfig.h"
#include "fbs/mgmtd/NodeConversion.h"
#include "helpers.h"

namespace hf3fs::mgmtd {
namespace {
ClientSessionMap initClientSessionShard() {
  ClientSessionMap map;
  map.reserve(ShardedClientSessionMap::kInitialShardCapacity);
  return map;
}

template <size_t... Indexes>
std::array<ShardedClientSessionMap::Shard, ShardedClientSessionMap::kShardCount> initClientSessionShards(
    std::index_sequence<Indexes...>) {
  return {((void)Indexes, ShardedClientSessionMap::Shard(initClientSessionShard()))...};
}

flat::NodeInfo initSelfNodeInfo(core::ServerEnv &env) {
  flat::NodeInfo selfNodeInfo;
  const auto &appInfo = env.appInfo();
  selfNodeInfo.app = appInfo;
  selfNodeInfo.type = flat::NodeType::MGMTD;
  selfNodeInfo.status = flat::NodeStatus::PRIMARY_MGMTD;
  return selfNodeInfo;
}

void recordWriterLatency(std::string_view method, Duration latency) {
  // Shared by every MgmtdState in the process (tests run several), so the per-method series
  // live in the recorders' own concurrent tag map instead of a map guarded by one writer lock.
  static monitor::LatencyRecorder latencyRecorder("MgmtdService.WriterLatency");
  static monitor::CountRecorder usageRecorder("MgmtdService.WriterUsage");
  auto tags = monitor::instanceTagSet(String(method));
  latencyRecorder.addSample(latency, tags);
  usageRecorder.addSample(latency.count(), tags);
}

}  // namespace

ShardedClientSessionMap::ShardedClientSessionMap()
    : shards_(initClientSessionShards(std::make_index_sequence<kShardCount>{})) {}

MgmtdState::MgmtdState(std::shared_ptr<core::ServerEnv> env, const MgmtdConfig &config)
    : env_(std::move(env)),
      config_(config),
      userStore_(*env_->kvEngine(), config_.retry_transaction(), config_.user_cache()),
      data_(std::make_shared<const MgmtdData>()),
      lease_(std::make_shared<const LeaseInfo>()) {
  selfNodeInfo_ = initSelfNodeInfo(*env_);
  selfPersistentNodeInfo_ = flat::toPersistentNode(selfNodeInfo_);
}

MgmtdState::~MgmtdState() {}

UtcTime MgmtdState::utcNow() { return env_->utcTimeGenerator()(); }

Result<Void> MgmtdState::validateClusterId(const core::ServiceOperation &ctx, std::string_view clusterId) {
  if (clusterId != env_->appInfo().clusterId) {
    RETURN_AND_LOG_OP_ERR(ctx, MgmtdCode::kClusterIdMismatch, "Cluster id mismatch");
  }
  return Void{};
}

CoTryTask<void> MgmtdState::validateAdmin(const core::ServiceOperation &ctx, const flat::UserInfo &userInfo) {
  if (config_.authenticate()) {
    bool readonly = false;
    auto ret = co_await userStore_.getUser(userInfo.token, &readonly);
    CO_RETURN_ON_ERROR(ret);
    if (!ret->admin) {
      CO_RETURN_AND_LOG_OP_ERR(ctx, MgmtdCode::kNotAdmin, "");
    }
    if (readonly) {
      // all operations guarded by validateAdmin mutate cluster state
      CO_RETURN_AND_LOG_OP_ERR(ctx, MgmtdCode::kNotAdmin, "read-only token cannot perform admin operations");
    }
    XLOG_OP_INFO(ctx, "Act as admin user {}({})", ret->name, ret->uid.toUnderType());
  }
  co_return Void{};
}

CoTask<std::optional<flat::MgmtdLeaseInfo>> MgmtdState::currentLease(UtcTime now) {
  auto leasePtr = loadLease();
  const auto &lease = *leasePtr;
  bool canTrustLease =
      lease.lease.has_value() && now + config_.suspicious_lease_interval().asUs() < lease.lease->leaseEnd;
  if (canTrustLease && !lease.bootstrapping) {
    co_return lease.lease;
  }
  co_return std::nullopt;
}

flat::NodeId MgmtdState::selfId() const {
  assert(env_->appInfo().nodeId != 0);
  return flat::NodeId{env_->appInfo().nodeId};
}

MgmtdState::WriterMutexGuard::~WriterMutexGuard() {
  // coScopedLock hands the guard out by move. Only the final owner still holds the lock; the
  // moved-from temporaries must stay silent, or each acquisition reports extra near-zero samples.
  if (!mu_.owns_lock()) return;
  recordWriterLatency(method_, Duration(SteadyClock::now() - start_));
}

kv::FDBRetryStrategy MgmtdState::createRetryStrategy() {
  return kv::FDBRetryStrategy({config_.retry_transaction().max_backoff(),
                               config_.retry_transaction().max_retry_count(),
                               /*retryMaybeCommitted=*/true});
}

}  // namespace hf3fs::mgmtd
