#include <chrono>
#include <folly/experimental/coro/BlockingWait.h>
#include <limits>
#include <optional>
#include <set>
#include <thread>

#include "MgmtdTestHelper.h"
#include "common/kv/KeyPrefix.h"
#include "common/kv/mem/MemKVEngine.h"
#include "common/monitor/Monitor.h"
#include "mgmtd/background/MgmtdChainsUpdater.h"
#include "mgmtd/background/MgmtdRoutingInfoVersionUpdater.h"
#include "mgmtd/background/MgmtdTargetInfoLoader.h"
#include "mgmtd/background/MgmtdTargetInfoPersister.h"
#include "mgmtd/ops/Include.h"
#include "mgmtd/service/MgmtdOperator.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::mgmtd::testing {
class MgmtdOperatorTest : public ::testing::Test {
 protected:
  MgmtdOperatorTest() {
    flat::AppInfo info;
    info.nodeId = flat::NodeId(10000);
    info.clusterId = "clusterId";
    info.hostname = "hostname0";
    info.pid = 100;

    flat::ServiceGroupInfo sgi0;
    sgi0.services.insert("MgmtdService");
    sgi0.endpoints.push_back(net::Address::fromString("127.0.0.1:9999"));
    info.serviceGroups.push_back(std::move(sgi0));

    defaultConfig_.set_lease_length(1_ms);
    defaultConfig_.set_extend_lease_interval(0_s);
    defaultConfig_.set_suspicious_lease_interval(100_us);
    defaultConfig_.set_heartbeat_timestamp_valid_window(1_ms);
    defaultConfig_.set_allow_heartbeat_from_unregistered(false);

    env_ = std::make_shared<core::ServerEnv>();
    env_->setAppInfo(info);
    env_->setKvEngine(std::make_shared<kv::MemKVEngine>());
    env_->setUtcTimeGenerator(generator_);
    env_->setBackgroundExecutor(&executor_);
  }

  flat::HeartbeatInfo from(flat::NodeId id) {
    flat::HeartbeatInfo info;
    info.app.nodeId = id;
    return info;
  }

  flat::HeartbeatInfo from(flat::NodeId id, flat::HeartbeatInfo info) {
    info.app.nodeId = id;
    return info;
  }

  CoTryTask<void> setPrimary(MgmtdOperator &mgmtd, flat::NodeId primaryId, UtcTime now) {
    MgmtdStore store;
    flat::PersistentNodeInfo info;
    info.nodeId = primaryId;

    MgmtdTestHelper helper(mgmtd);
    now_ = now;
    auto txn = helper.getEngine().createReadWriteTransaction();
    auto result = co_await store.extendLease(*txn, info, std::chrono::microseconds(1000), now);
    CO_RETURN_ON_ERROR(result);
    co_return co_await txn->commit();
  }

  CoTryTask<mgmtd::GetPrimaryMgmtdRsp> getPrimaryMgmtd(MgmtdOperator &mgmtd, const String &clusterId) {
    co_return co_await mgmtd.getPrimaryMgmtd(mgmtd::GetPrimaryMgmtdReq::create(clusterId), {});
  }

  CoTryTask<mgmtd::GetRoutingInfoRsp> getRoutingInfo(MgmtdOperator &mgmtd,
                                                     const String &clusterId,
                                                     flat::RoutingInfoVersion version) {
    co_return co_await mgmtd.getRoutingInfo(mgmtd::GetRoutingInfoReq::create(clusterId, version), {});
  }

  CoTryTask<mgmtd::HeartbeatRsp> heartbeat(MgmtdOperator &mgmtd,
                                           const String &clusterId,
                                           const flat::HeartbeatInfo &hb,
                                           UtcTime timestamp) {
    co_return co_await mgmtd.heartbeat(mgmtd::HeartbeatReq::create(clusterId, hb, timestamp), {});
  }

  CoTryTask<mgmtd::EnableNodeRsp> enableNode(MgmtdOperator &mgmtd, const String &clusterId, flat::NodeId nodeId) {
    co_return co_await mgmtd.enableNode(mgmtd::EnableNodeReq::create(clusterId, nodeId), {});
  }

  CoTryTask<mgmtd::DisableNodeRsp> disableNode(MgmtdOperator &mgmtd, const String &clusterId, flat::NodeId nodeId) {
    co_return co_await mgmtd.disableNode(mgmtd::DisableNodeReq::create(clusterId, nodeId), {});
  }

  CoTryTask<mgmtd::RegisterNodeRsp> registerNode(MgmtdOperator &mgmtd,
                                                 const String &clusterId,
                                                 flat::NodeId nodeId,
                                                 flat::NodeType type) {
    co_return co_await mgmtd.registerNode(mgmtd::RegisterNodeReq::create(clusterId, nodeId, type), {});
  }

  CoTryTask<mgmtd::SetConfigRsp> setConfig(MgmtdOperator &mgmtd,
                                           const String &clusterId,
                                           flat::NodeType nodeType,
                                           const String &content) {
    co_return co_await mgmtd.setConfig(mgmtd::SetConfigReq::create(clusterId, nodeType, content), {});
  }

  CoTryTask<mgmtd::GetConfigRsp> getConfig(MgmtdOperator &mgmtd,
                                           const String &clusterId,
                                           flat::NodeType nodeType,
                                           flat::ConfigVersion version) {
    co_return co_await mgmtd.getConfig(mgmtd::GetConfigReq::create(clusterId, nodeType, version), {});
  }

  CoTryTask<mgmtd::SetChainTableRsp> setChainTable(MgmtdOperator &mgmtd,
                                                   const String &clusterId,
                                                   flat::ChainTableId tableId,
                                                   const std::vector<flat::ChainId> &chains) {
    co_return co_await mgmtd.setChainTable(mgmtd::SetChainTableReq::create(clusterId, tableId, chains), {});
  }

  CoTryTask<mgmtd::ExtendClientSessionRsp> extendClientSession(MgmtdOperator &mgmtd, auto &&...args) {
    co_return co_await mgmtd.extendClientSession(
        mgmtd::ExtendClientSessionReq::create(std::forward<decltype(args)>(args)...),
        {});
  }

  CoTryTask<mgmtd::ListClientSessionsRsp> listClientSessions(MgmtdOperator &mgmtd, const String &clusterId) {
    co_return co_await mgmtd.listClientSessions(mgmtd::ListClientSessionsReq::create(clusterId), {});
  }

  CoTryTask<mgmtd::SetNodeTagsRsp> setNodeTags(MgmtdOperator &mgmtd,
                                               const String &clusterId,
                                               flat::NodeId nodeId,
                                               std::vector<flat::TagPair> tags,
                                               flat::SetTagMode mode) {
    co_return co_await mgmtd.setNodeTags(mgmtd::SetNodeTagsReq::create(clusterId, nodeId, std::move(tags), mode), {});
  }

  CoTryTask<mgmtd::SetUniversalTagsRsp> setUniversalTags(MgmtdOperator &mgmtd,
                                                         const String &clusterId,
                                                         const String &universalId,
                                                         std::vector<flat::TagPair> tags,
                                                         flat::SetTagMode mode) {
    co_return co_await mgmtd.setUniversalTags(
        mgmtd::SetUniversalTagsReq::create(clusterId, universalId, std::move(tags), mode),
        {});
  }

  CoTryTask<mgmtd::ListUniversalTagsRsp> listUniversalTags(MgmtdOperator &mgmtd,
                                                           const String &clusterId,
                                                           const String &prefix) {
    co_return co_await mgmtd.listUniversalTags(mgmtd::ListUniversalTagsReq::create(clusterId, prefix), {});
  }

  UtcTime now_ = UtcTime::fromMicroseconds(10000);
  std::function<UtcTime()> generator_ = [this] { return now_; };
  MgmtdConfig defaultConfig_;
  std::shared_ptr<core::ServerEnv> env_;
  CPUExecutorGroup executor_{4, "TEST"};
};

TEST_F(MgmtdOperatorTest, testKvCacheClientSession) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto mgmtd = std::make_unique<MgmtdOperator>(env_, defaultConfig_);
    co_await MgmtdTestHelper(*mgmtd).extendLease();

    CO_AWAIT_ASSERT_OK(setConfig(*mgmtd, "clusterId", flat::NodeType::CLIENT, "client-v1"));
    CO_AWAIT_ASSERT_OK(setConfig(*mgmtd, "clusterId", flat::NodeType::KVCACHE, "kvcache-v1"));
    CO_AWAIT_ASSERT_OK(setConfig(*mgmtd, "clusterId", flat::NodeType::KVCACHE, "kvcache-v2"));

    // KVCACHE sessions receive configs from their own namespace, not CLIENT's.
    ExtendClientSessionReq req;
    req.clusterId = "clusterId";
    req.clientId = Uuid::random().toHexString();
    req.type = flat::NodeType::KVCACHE;
    auto result = co_await mgmtd->extendClientSession(req, {});
    CO_ASSERT_OK(result);
    CO_ASSERT_TRUE(result->config);
    CO_ASSERT_EQ(result->config->content, "kvcache-v2");
    CO_ASSERT_EQ(result->config->configVersion, flat::ConfigVersion(2));

    req.configVersion = flat::ConfigVersion(2);
    ++req.clientSessionVersion;
    result = co_await mgmtd->extendClientSession(req, {});
    CO_ASSERT_OK(result);
    CO_ASSERT_FALSE(result->config);

    auto sessions = co_await listClientSessions(*mgmtd, "clusterId");
    CO_ASSERT_OK(sessions);
    CO_ASSERT_EQ(sessions->sessions.size(), 1);
    CO_ASSERT_EQ(sessions->sessions[0].type, flat::NodeType::KVCACHE);
    CO_ASSERT_EQ(sessions->sessions[0].configVersion, flat::ConfigVersion(2));

    // A fresh primary decodes persisted KVCACHE config keys.
    mgmtd = std::make_unique<MgmtdOperator>(env_, defaultConfig_);
    co_await MgmtdTestHelper(*mgmtd).extendLease();
    auto latest = co_await getConfig(*mgmtd, "clusterId", flat::NodeType::KVCACHE, flat::ConfigVersion(0));
    CO_ASSERT_OK(latest);
    CO_ASSERT_TRUE(latest->info);
    CO_ASSERT_EQ(latest->info->content, "kvcache-v2");
  }());
}

TEST_F(MgmtdOperatorTest, testGetConfigRejectsUnknownOrEmptyConfigTable) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto mgmtd = std::make_unique<MgmtdOperator>(env_, defaultConfig_);
    MgmtdTestHelper helper(*mgmtd);
    co_await helper.extendLease();

    helper.getState().rcuUpdateData([](MgmtdData &data) { data.configMap.erase(flat::NodeType::MGMTD); });

    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg,
                          getConfig(*mgmtd, "clusterId", flat::NodeType::MGMTD, flat::ConfigVersion(0)));

    helper.getState().rcuUpdateData([](MgmtdData &data) { data.configMap[flat::NodeType::META].clear(); });

    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg,
                          getConfig(*mgmtd, "clusterId", flat::NodeType::META, flat::ConfigVersion(0)));

    auto unknownType = static_cast<flat::NodeType>(255);
    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg, getConfig(*mgmtd, "clusterId", unknownType, flat::ConfigVersion(0)));
  }());
}

TEST_F(MgmtdOperatorTest, testVeCacheClientSession) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto mgmtd = std::make_unique<MgmtdOperator>(env_, defaultConfig_);
    co_await MgmtdTestHelper(*mgmtd).extendLease();

    CO_AWAIT_ASSERT_OK(setConfig(*mgmtd, "clusterId", flat::NodeType::KVCACHE, "kvcache-v1"));
    CO_AWAIT_ASSERT_OK(setConfig(*mgmtd, "clusterId", flat::NodeType::KVCACHE, "kvcache-v2"));
    CO_AWAIT_ASSERT_OK(setConfig(*mgmtd, "clusterId", flat::NodeType::VECACHE, "vecache-v1"));

    // VECACHE and KVCACHE sessions each receive configs from their own namespace.
    ExtendClientSessionReq vecacheReq;
    vecacheReq.clusterId = "clusterId";
    vecacheReq.clientId = Uuid::random().toHexString();
    vecacheReq.type = flat::NodeType::VECACHE;
    auto result = co_await mgmtd->extendClientSession(vecacheReq, {});
    CO_ASSERT_OK(result);
    CO_ASSERT_TRUE(result->config);
    CO_ASSERT_EQ(result->config->content, "vecache-v1");
    CO_ASSERT_EQ(result->config->configVersion, flat::ConfigVersion(1));

    ExtendClientSessionReq kvcacheReq;
    kvcacheReq.clusterId = "clusterId";
    kvcacheReq.clientId = Uuid::random().toHexString();
    kvcacheReq.type = flat::NodeType::KVCACHE;
    result = co_await mgmtd->extendClientSession(kvcacheReq, {});
    CO_ASSERT_OK(result);
    CO_ASSERT_TRUE(result->config);
    CO_ASSERT_EQ(result->config->content, "kvcache-v2");

    auto sessions = co_await listClientSessions(*mgmtd, "clusterId");
    CO_ASSERT_OK(sessions);
    CO_ASSERT_EQ(sessions->sessions.size(), 2);
    std::set<flat::NodeType> types;
    for (const auto &session : sessions->sessions) {
      types.insert(session.type);
    }
    CO_ASSERT_EQ(types, (std::set<flat::NodeType>{flat::NodeType::KVCACHE, flat::NodeType::VECACHE}));

    // Server node types cannot hold client sessions.
    ExtendClientSessionReq storageReq = kvcacheReq;
    storageReq.clientId = Uuid::random().toHexString();
    storageReq.type = flat::NodeType::STORAGE;
    CO_ASSERT_ERROR(co_await mgmtd->extendClientSession(storageReq, {}), StatusCode::kInvalidArg);

    // A fresh primary decodes persisted VECACHE config keys.
    mgmtd = std::make_unique<MgmtdOperator>(env_, defaultConfig_);
    co_await MgmtdTestHelper(*mgmtd).extendLease();
    auto latest = co_await getConfig(*mgmtd, "clusterId", flat::NodeType::VECACHE, flat::ConfigVersion(0));
    CO_ASSERT_OK(latest);
    CO_ASSERT_TRUE(latest->info);
    CO_ASSERT_EQ(latest->info->content, "vecache-v1");
  }());
}

TEST_F(MgmtdOperatorTest, testGetPrimaryMgmtd) {
  MgmtdOperator mgmtd(env_, defaultConfig_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // wrong clusterid
    CO_AWAIT_ASSERT_ERROR(MgmtdCode::kClusterIdMismatch, getPrimaryMgmtd(mgmtd, "wrong"));

    // no lease holder
    {
      auto ret = co_await getPrimaryMgmtd(mgmtd, "clusterId");
      CO_ASSERT_OK(ret);
      CO_ASSERT_TRUE(!ret->primary.has_value());
    }

    // node1 got lease
    CO_AWAIT_ASSERT_OK(setPrimary(mgmtd, flat::NodeId(1), UtcTime::fromMicroseconds(10000)));

    // node0 doesn't know node1's lease, load from store
    {
      auto ret = co_await getPrimaryMgmtd(mgmtd, "clusterId");
      CO_ASSERT_OK(ret);
      CO_ASSERT_TRUE(ret->primary.has_value());
      CO_ASSERT_EQ(ret->primary->nodeId, flat::NodeId(1));
    }

    // node0 has known node1's lease, directly return
    {
      MgmtdTestHelper helper(mgmtd);
      co_await helper.extendLease();
      // hack: erase lease from engine to ensure the result come from cached lease
      auto txn = helper.getEngine().createReadWriteTransaction();
      auto key = fmt::format("{}MgmtdLease", kv::toStr(kv::KeyPrefix::Single));
      CO_AWAIT_ASSERT_OK(txn->clear(key));
      CO_AWAIT_ASSERT_OK(txn->commit());

      auto ret = co_await getPrimaryMgmtd(mgmtd, "clusterId");
      CO_ASSERT_OK(ret);
      CO_ASSERT_TRUE(ret->primary.has_value());
      CO_ASSERT_EQ(ret->primary->nodeId, flat::NodeId(1));
    }

    // node1's lease isn't trustable
    {
      // node2 got lease
      CO_AWAIT_ASSERT_OK(setPrimary(mgmtd, flat::NodeId(2), UtcTime::fromMicroseconds(11001)));
      now_ = UtcTime::fromMicroseconds(10950);

      auto ret = co_await getPrimaryMgmtd(mgmtd, "clusterId");
      CO_ASSERT_OK(ret);
      CO_ASSERT_TRUE(ret->primary.has_value());
      CO_ASSERT_EQ(ret->primary->nodeId, flat::NodeId(2));
    }
  }());
}

TEST_F(MgmtdOperatorTest, testRegisterNode) {
  MgmtdOperator mgmtd(env_, defaultConfig_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // wrong clusterid
    CO_AWAIT_ASSERT_ERROR(MgmtdCode::kClusterIdMismatch,
                          registerNode(mgmtd, "wrong", flat::NodeId(1), flat::NodeType::MGMTD));

    // not primary: no primary right now
    CO_AWAIT_ASSERT_ERROR(MgmtdCode::kNotPrimary,
                          registerNode(mgmtd, "clusterId", flat::NodeId(1), flat::NodeType::MGMTD));

    // not primary: not self
    CO_AWAIT_ASSERT_OK(setPrimary(mgmtd, flat::NodeId(1), UtcTime::fromMicroseconds(10000)));
    CO_AWAIT_ASSERT_ERROR(MgmtdCode::kNotPrimary,
                          registerNode(mgmtd, "clusterId", flat::NodeId(2), flat::NodeType::MGMTD));

    // not primary: cached lease isn't trustable
    {
      now_ = UtcTime::fromMicroseconds(10950);
      CO_AWAIT_ASSERT_ERROR(MgmtdCode::kNotPrimary,
                            registerNode(mgmtd, "clusterId", flat::NodeId(2), flat::NodeType::MGMTD));
    }

    // succeed: self holds un-suspicious lease
    {
      now_ = UtcTime::fromMicroseconds(12000);
      co_await MgmtdTestHelper(mgmtd).extendLease();

      CO_AWAIT_ASSERT_OK(registerNode(mgmtd, "clusterId", flat::NodeId(1), flat::NodeType::MGMTD));

      auto ret = co_await getRoutingInfo(mgmtd, "clusterId", flat::RoutingInfoVersion(0));
      CO_ASSERT_OK(ret);
      CO_ASSERT_TRUE(bool(ret->info));
      CO_ASSERT_TRUE(ret->info->nodes.contains(flat::NodeId(1)));
      const auto &node = ret->info->nodes[flat::NodeId(1)];
      CO_ASSERT_EQ(node.app.nodeId, flat::NodeId(1));
      CO_ASSERT_EQ(node.type, flat::NodeType::MGMTD);
      CO_ASSERT_EQ(node.status, flat::NodeStatus::HEARTBEAT_CONNECTING);
    }

    // duplicated
    CO_AWAIT_ASSERT_ERROR(MgmtdCode::kRegisterFail,
                          registerNode(mgmtd, "clusterId", flat::NodeId(1), flat::NodeType::MGMTD));

    // not primary: self lease is suspicious
    {
      now_ = UtcTime::fromMicroseconds(12950);
      CO_AWAIT_ASSERT_ERROR(MgmtdCode::kNotPrimary,
                            registerNode(mgmtd, "clusterId", flat::NodeId(2), flat::NodeType::MGMTD));
    }
  }());
}

// Lease ABA: a write computed under an earlier lease must not commit after the node lost the lease
// and acquired a new one, or it would blindly roll the stored routing info version back.
TEST_F(MgmtdOperatorTest, testWriteFencedOnLeaseStart) {
  MgmtdOperator mgmtd(env_, defaultConfig_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MgmtdTestHelper helper(mgmtd);
    auto &state = helper.getState();
    auto storedVersion = [&]() -> CoTryTask<flat::RoutingInfoVersion> {
      auto txn = helper.getEngine().createReadonlyTransaction();
      co_return co_await helper.getStore().loadRoutingInfoVersion(*txn);
    };

    // Lease 1: self acquires the lease and loads the data.
    now_ = UtcTime::fromMicroseconds(10000);
    co_await helper.extendLease();
    auto data1 = state.loadData();
    auto lease1 = state.loadLease()->lease;
    CO_ASSERT_TRUE(lease1.has_value());
    CO_ASSERT_EQ(lease1->primary.nodeId, state.selfId());
    CO_ASSERT_TRUE(data1->leaseStart == lease1->leaseStart);
    auto staleVersion = nextVersion(data1->routingInfo.routingInfoVersion);

    // node1 takes over after the lease expired and bumps the stored version.
    CO_AWAIT_ASSERT_OK(setPrimary(mgmtd, flat::NodeId(1), UtcTime::fromMicroseconds(11001)));
    {
      auto txn = helper.getEngine().createReadWriteTransaction();
      CO_AWAIT_ASSERT_OK(
          helper.getStore().storeRoutingInfoVersion(*txn, flat::RoutingInfoVersion(staleVersion.toUnderType() + 5)));
      CO_AWAIT_ASSERT_OK(txn->commit());
    }

    // Lease 2: self acquires a new lease after node1's expired and bootstraps from the stored version.
    now_ = UtcTime::fromMicroseconds(12002);
    co_await helper.extendLease();
    auto data2 = state.loadData();
    CO_ASSERT_TRUE(data2->leaseStart != data1->leaseStart);
    auto version2 = co_await storedVersion();
    CO_ASSERT_OK(version2);
    CO_ASSERT_EQ(*version2, data2->routingInfo.routingInfoVersion);
    CO_ASSERT_GT(*version2, staleVersion);

    // A write computed under lease 1 is rejected although self holds the lease again.
    auto stale = co_await withReadWriteTxn(
        state,
        [&](kv::IReadWriteTransaction &txn) -> CoTryTask<void> {
          co_return co_await state.store_.storeRoutingInfoVersion(txn, staleVersion);
        },
        /*expectSelfPrimary=*/true,
        data1->leaseStart);
    CO_ASSERT_ERROR(stale, MgmtdCode::kNotPrimary);
    {
      auto v = co_await storedVersion();
      CO_ASSERT_OK(v);
      CO_ASSERT_EQ(*v, *version2);
    }

    // Writes under the current lease still commit.
    CO_AWAIT_ASSERT_OK(registerNode(mgmtd, "clusterId", flat::NodeId(2), flat::NodeType::STORAGE));
    {
      auto v = co_await storedVersion();
      CO_ASSERT_OK(v);
      CO_ASSERT_EQ(*v, nextVersion(*version2));
    }
  }());
}

TEST_F(MgmtdOperatorTest, testGetRoutingInfo) {
  MgmtdOperator mgmtd(env_, defaultConfig_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // wrong clusterid
    CO_AWAIT_ASSERT_ERROR(MgmtdCode::kClusterIdMismatch, getRoutingInfo(mgmtd, "wrong", flat::RoutingInfoVersion(0)));

    // not primary: no primary right now
    CO_AWAIT_ASSERT_ERROR(MgmtdCode::kNotPrimary, getRoutingInfo(mgmtd, "clusterId", flat::RoutingInfoVersion(1)));

    // init
    co_await MgmtdTestHelper(mgmtd).extendLease();
    {
      auto ret = co_await getRoutingInfo(mgmtd, "clusterId", flat::RoutingInfoVersion(0));
      CO_ASSERT_OK(ret);
      CO_ASSERT_TRUE(bool(ret->info));
      CO_ASSERT_EQ(ret->info->routingInfoVersion, flat::RoutingInfoVersion(1));
      CO_ASSERT_EQ(ret->info->nodes.size(), 1);
      CO_ASSERT_TRUE(ret->info->nodes.contains(flat::NodeId(10000)));  // self
      const auto &node = ret->info->nodes[flat::NodeId(10000)];
      CO_ASSERT_EQ(node.app.nodeId, flat::NodeId(10000));
      CO_ASSERT_EQ(node.type, flat::NodeType::MGMTD);
      CO_ASSERT_EQ(node.status, flat::NodeStatus::PRIMARY_MGMTD);
    }

    // return nullopt when version is up-to-date
    {
      auto ret = co_await getRoutingInfo(mgmtd, "clusterId", flat::RoutingInfoVersion(1));
      CO_ASSERT_OK(ret);
      CO_ASSERT_TRUE(!ret->info);
    }

    // return error when version is newer than server's
    CO_AWAIT_ASSERT_ERROR(MgmtdCode::kInvalidRoutingInfoVersion,
                          getRoutingInfo(mgmtd, "clusterId", flat::RoutingInfoVersion(2)));
  }());
}

// Only the primary answers GetRoutingInfo: a follower sends the requester to the primary.
TEST_F(MgmtdOperatorTest, testGetRoutingInfoRejectedByFollower) {
  MgmtdOperator mgmtd(env_, defaultConfig_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_AWAIT_ASSERT_OK(setPrimary(mgmtd, flat::NodeId(1), UtcTime::fromMicroseconds(10000)));
    CO_AWAIT_ASSERT_ERROR(MgmtdCode::kNotPrimary, getRoutingInfo(mgmtd, "clusterId", flat::RoutingInfoVersion(0)));
    CO_AWAIT_ASSERT_ERROR(MgmtdCode::kNotPrimary, getRoutingInfo(mgmtd, "clusterId", flat::RoutingInfoVersion(3)));
  }());
}

// Keys of the removed follower routing info serving are ignored, so configs written for older
// versions keep loading.
TEST_F(MgmtdOperatorTest, testRemovedFollowerRoutingInfoKeysAreIgnored) {
  for (bool isHotUpdate : {false, true}) {
    auto config = defaultConfig_;
    ASSERT_OK(config.update(std::string_view("enable_follower_routing_info_serving = true\n"
                                             "follower_routing_info_sync_interval = '1s'\n"
                                             "follower_routing_info_max_staleness = '10s'"),
                            isHotUpdate));
  }
}

TEST_F(MgmtdOperatorTest, testHeartbeat) {
  MgmtdOperator mgmtd(env_, defaultConfig_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // wrong clusterid
    CO_AWAIT_ASSERT_ERROR(MgmtdCode::kClusterIdMismatch, heartbeat(mgmtd, "wrong", from(flat::NodeId{1}), now_));

    flat::HeartbeatInfo info1;
    {
      info1.app.nodeId = flat::NodeId(1);
      info1.app.hostname = "hostname1";
      info1.app.pid = 101;

      flat::ServiceGroupInfo sgi0;
      sgi0.services.emplace("MgmtdService");
      sgi0.endpoints.emplace_back(net::Address::fromString("127.0.0.1:9876"));

      info1.app.serviceGroups.push_back(sgi0);
      info1.set(flat::MgmtdHeartbeatInfo{});
      info1.hbVersion = flat::HeartbeatVersion{1};
    }
    // not primary
    CO_AWAIT_ASSERT_ERROR(MgmtdCode::kNotPrimary, heartbeat(mgmtd, "clusterId", from(flat::NodeId(1), info1), now_));

    co_await MgmtdTestHelper(mgmtd).extendLease();

    // forbid self heartbeat
    CO_AWAIT_ASSERT_ERROR(MgmtdCode::kHeartbeatFail, heartbeat(mgmtd, "clusterId", from(flat::NodeId(10000)), now_));

    // timestamp deviation
    CO_AWAIT_ASSERT_ERROR(
        MgmtdCode::kHeartbeatFail,
        heartbeat(mgmtd, "clusterId", from(flat::NodeId(1), info1), now_ + std::chrono::microseconds(2500)));

    // unregistered
    CO_AWAIT_ASSERT_ERROR(MgmtdCode::kHeartbeatFail, heartbeat(mgmtd, "clusterId", from(flat::NodeId(1), info1), now_));

    CO_AWAIT_ASSERT_OK(registerNode(mgmtd, "clusterId", flat::NodeId(1), flat::NodeType::MGMTD));

    // type mismatch with registered
    {
      auto info2 = info1;
      info2.set(flat::MetaHeartbeatInfo{});
      CO_AWAIT_ASSERT_ERROR(MgmtdCode::kHeartbeatFail,
                            heartbeat(mgmtd, "clusterId", from(flat::NodeId(1), info2), now_));
    }

    // first successful heartbeat, status changed to CONNECTED
    {
      now_ = UtcTime::fromMicroseconds(10500);
      CO_AWAIT_ASSERT_OK(heartbeat(mgmtd, "clusterId", from(flat::NodeId(1), info1), now_));
      auto node = co_await MgmtdTestHelper(mgmtd).getNodeInfo(flat::NodeId(1));
      CO_ASSERT_EQ(node.base().type, flat::NodeType::MGMTD);
      CO_ASSERT_EQ(node.base().status, flat::NodeStatus::HEARTBEAT_CONNECTED);
      CO_ASSERT_EQ(node.base().app, info1.app) << fmt::format("node.app = {} info1.app = {}",
                                                              serde::toJsonString(node.base().app),
                                                              serde::toJsonString(info1.app));
      CO_ASSERT_EQ(MgmtdTestHelper(mgmtd).getNodeLastHeartbeatTs(flat::NodeId(1)), now_);
    }

    // extend heartbeat: nothing changed
    {
      info1.hbVersion = flat::HeartbeatVersion{3};
      auto node1 = co_await MgmtdTestHelper(mgmtd).getNodeInfo(flat::NodeId(1));
      now_ = UtcTime::fromMicroseconds(10501);
      CO_AWAIT_ASSERT_OK(heartbeat(mgmtd, "clusterId", from(flat::NodeId(1), info1), now_));
      auto node2 = co_await MgmtdTestHelper(mgmtd).getNodeInfo(flat::NodeId(1));
      CO_ASSERT_EQ(MgmtdTestHelper(mgmtd).getNodeLastHeartbeatTs(flat::NodeId(1)), now_);
      // lastHeartbeatTs is in hot data now, compare the rest of flat::NodeInfo
      CO_ASSERT_EQ(node1.base(), node2.base());
    }

    // stale heartbeat version
    {
      info1.hbVersion = flat::HeartbeatVersion{2};
      now_ = UtcTime::fromMicroseconds(10502);
      CO_AWAIT_ASSERT_ERROR(MgmtdCode::kHeartbeatVersionStale,
                            heartbeat(mgmtd, "clusterId", from(flat::NodeId(1), info1), now_));
    }

    // service info changed without restarting
    {
      auto info2 = info1;
      info2.hbVersion = flat::HeartbeatVersion{4};
      info2.app.serviceGroups[0].services.emplace("OtherService");
      CO_AWAIT_ASSERT_OK(heartbeat(mgmtd, "clusterId", from(flat::NodeId(1), info2), now_));

      auto node = co_await MgmtdTestHelper(mgmtd).getNodeInfo(flat::NodeId(1));
      CO_ASSERT_EQ(node.base().app, info2.app);
    }

    // restart: lastHeartbeatTs changed
    {
      auto node1 = co_await MgmtdTestHelper(mgmtd).getNodeInfo(flat::NodeId(1));

      auto info2 = info1;
      info2.app.hostname = "hostname0-2";
      info2.hbVersion = flat::HeartbeatVersion{1};

      now_ = UtcTime::fromMicroseconds(10502);
      CO_AWAIT_ASSERT_ERROR(MgmtdCode::kHeartbeatVersionStale,
                            heartbeat(mgmtd, "clusterId", from(flat::NodeId(1), info2), now_));

      info2.hbVersion = flat::HeartbeatVersion{5};
      CO_AWAIT_ASSERT_OK(heartbeat(mgmtd, "clusterId", from(flat::NodeId(1), info2), now_));

      auto node2 = co_await MgmtdTestHelper(mgmtd).getNodeInfo(flat::NodeId(1));

      CO_ASSERT_EQ(node2.base().type, node1.base().type);
      CO_ASSERT_EQ(node2.base().status, node1.base().status);
      CO_ASSERT_EQ(node2.base().app, info2.app);
      CO_ASSERT_EQ(MgmtdTestHelper(mgmtd).getNodeLastHeartbeatTs(flat::NodeId(1)), now_);

      info2.app.pid = 102;
      info2.hbVersion = flat::HeartbeatVersion{6};
      now_ = UtcTime::fromMicroseconds(10503);
      CO_AWAIT_ASSERT_OK(heartbeat(mgmtd, "clusterId", from(flat::NodeId(1), info2), now_));

      auto node3 = co_await MgmtdTestHelper(mgmtd).getNodeInfo(flat::NodeId(1));

      CO_ASSERT_EQ(node3.base().type, node1.base().type);
      CO_ASSERT_EQ(node3.base().status, node1.base().status);
      CO_ASSERT_EQ(node3.base().app, info2.app);
      CO_ASSERT_EQ(MgmtdTestHelper(mgmtd).getNodeLastHeartbeatTs(flat::NodeId(1)), now_);
    }

    // reconnected
    {
      MgmtdTestHelper(mgmtd).updateNodeInfo(flat::NodeId(1), [](auto &node) {
        node.base().status = flat::NodeStatus::HEARTBEAT_FAILED;
      });

      now_ = UtcTime::fromMicroseconds(10504);
      info1.hbVersion = flat::HeartbeatVersion{7};
      CO_AWAIT_ASSERT_OK(heartbeat(mgmtd, "clusterId", from(flat::NodeId(1), info1), now_));

      auto node = co_await MgmtdTestHelper(mgmtd).getNodeInfo(flat::NodeId(1));
      CO_ASSERT_EQ(node.base().status, flat::NodeStatus::HEARTBEAT_CONNECTED);
      CO_ASSERT_EQ(MgmtdTestHelper(mgmtd).getNodeLastHeartbeatTs(flat::NodeId(1)), now_);
    }

    // reject heartbeats from offlined nodes
    {
      MgmtdTestHelper(mgmtd).updateNodeInfo(flat::NodeId(1),
                                            [](auto &node) { node.base().status = flat::NodeStatus::DISABLED; });

      CO_AWAIT_ASSERT_ERROR(MgmtdCode::kHeartbeatFail,
                            heartbeat(mgmtd, "clusterId", from(flat::NodeId(1), info1), now_));
    }

    // allow timestamp deviation and unregistered
    {
      auto options = defaultConfig_.clone();
      options.set_heartbeat_timestamp_valid_window(0_ms);
      options.set_allow_heartbeat_from_unregistered(true);
      auto env = env_;
      env->setKvEngine(std::make_shared<kv::MemKVEngine>());
      MgmtdOperator mgmtd1(std::move(env), options);

      now_ = UtcTime::fromMicroseconds(10000);
      co_await MgmtdTestHelper(mgmtd1).extendLease();

      CO_AWAIT_ASSERT_OK(
          heartbeat(mgmtd1, "clusterId", from(flat::NodeId(1), info1), UtcTime::fromMicroseconds(12500)));
      auto node = co_await MgmtdTestHelper(mgmtd1).getNodeInfo(flat::NodeId(1));
      CO_ASSERT_EQ(node.base().type, flat::NodeType::MGMTD);
      CO_ASSERT_EQ(node.base().status, flat::NodeStatus::HEARTBEAT_CONNECTED);
      CO_ASSERT_EQ(node.base().app, info1.app);
      CO_ASSERT_EQ(MgmtdTestHelper(mgmtd1).getNodeLastHeartbeatTs(flat::NodeId(1)), now_);
    }
  }());
}

TEST_F(MgmtdOperatorTest, testRecovery) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto mgmtd1 = std::make_unique<MgmtdOperator>(env_, defaultConfig_);

    co_await MgmtdTestHelper(*mgmtd1).extendLease();

    flat::HeartbeatInfo info1;
    {
      info1.app.hostname = "hostname1";
      info1.app.pid = 101;

      flat::ServiceGroupInfo sgi0;
      sgi0.services.emplace("MgmtdService");
      sgi0.endpoints.emplace_back(net::Address::fromString("127.0.0.1:9876"));

      info1.app.serviceGroups.push_back(sgi0);
      info1.set(flat::MgmtdHeartbeatInfo{});
    }

    auto info2 = info1;
    info2.set(flat::MetaHeartbeatInfo{});

    CO_AWAIT_ASSERT_OK(registerNode(*mgmtd1, "clusterId", flat::NodeId(1), flat::NodeType::MGMTD));
    CO_AWAIT_ASSERT_OK(registerNode(*mgmtd1, "clusterId", flat::NodeId(2), flat::NodeType::META));
    CO_AWAIT_ASSERT_OK(registerNode(*mgmtd1, "clusterId", flat::NodeId(3), flat::NodeType::STORAGE));

    now_ += std::chrono::microseconds(10);
    CO_AWAIT_ASSERT_OK(heartbeat(*mgmtd1, "clusterId", from(flat::NodeId(1), info1), now_));
    CO_AWAIT_ASSERT_OK(heartbeat(*mgmtd1, "clusterId", from(flat::NodeId(2), info2), now_));

    co_await disableNode(*mgmtd1, "clusterId", flat::NodeId(2));

    mgmtd1.reset();
    mgmtd1 = std::make_unique<MgmtdOperator>(env_, defaultConfig_);

    co_await MgmtdTestHelper(*mgmtd1).extendLease();

    auto node1 = co_await MgmtdTestHelper(*mgmtd1).getNodeInfo(flat::NodeId(1));
    CO_ASSERT_EQ(node1.base().status, flat::NodeStatus::HEARTBEAT_CONNECTING);

    auto node2 = co_await MgmtdTestHelper(*mgmtd1).getNodeInfo(flat::NodeId(2));
    CO_ASSERT_EQ(node2.base().status, flat::NodeStatus::DISABLED);

    auto node3 = co_await MgmtdTestHelper(*mgmtd1).getNodeInfo(flat::NodeId(3));
    CO_ASSERT_EQ(node3.base().status, flat::NodeStatus::HEARTBEAT_CONNECTING);
  }());
}

TEST_F(MgmtdOperatorTest, testDisable) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MgmtdOperator mgmtd(env_, defaultConfig_);
    // wrong clusterid
    CO_AWAIT_ASSERT_ERROR(MgmtdCode::kClusterIdMismatch, disableNode(mgmtd, "wrong", flat::NodeId(1)));
    // offline primary mgmtd
    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg, disableNode(mgmtd, "clusterId", flat::NodeId(10000)));
    // not primary
    CO_AWAIT_ASSERT_ERROR(MgmtdCode::kNotPrimary, disableNode(mgmtd, "clusterId", flat::NodeId(1)));

    co_await MgmtdTestHelper(mgmtd).extendLease();
    // not registered
    CO_AWAIT_ASSERT_ERROR(MgmtdCode::kNodeNotFound, disableNode(mgmtd, "clusterId", flat::NodeId(1)));

    CO_AWAIT_ASSERT_OK(registerNode(mgmtd, "clusterId", flat::NodeId(1), flat::NodeType::MGMTD));
    CO_AWAIT_ASSERT_OK(disableNode(mgmtd, "clusterId", flat::NodeId(1)));

    auto info1 = co_await MgmtdTestHelper(mgmtd).getNodeInfo(flat::NodeId(1));
    CO_ASSERT_EQ(info1.base().status, flat::NodeStatus::DISABLED);

    // duplicated offline has no effect
    CO_AWAIT_ASSERT_OK(disableNode(mgmtd, "clusterId", flat::NodeId(1)));
    auto info2 = co_await MgmtdTestHelper(mgmtd).getNodeInfo(flat::NodeId(1));
    CO_ASSERT_EQ(info1.base(), info2.base());
  }());
}

TEST_F(MgmtdOperatorTest, testEnable) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MgmtdOperator mgmtd(env_, defaultConfig_);
    // wrong clusterid
    CO_AWAIT_ASSERT_ERROR(MgmtdCode::kClusterIdMismatch, enableNode(mgmtd, "wrong", flat::NodeId(1)));
    // offline primary mgmtd
    CO_AWAIT_ASSERT_ERROR(StatusCode::kInvalidArg, enableNode(mgmtd, "clusterId", flat::NodeId(10000)));
    // not primaryA
    CO_AWAIT_ASSERT_ERROR(MgmtdCode::kNotPrimary, enableNode(mgmtd, "clusterId", flat::NodeId(1)));

    co_await MgmtdTestHelper(mgmtd).extendLease();
    // not registered
    CO_AWAIT_ASSERT_ERROR(MgmtdCode::kNodeNotFound, enableNode(mgmtd, "clusterId", flat::NodeId(1)));

    CO_AWAIT_ASSERT_OK(registerNode(mgmtd, "clusterId", flat::NodeId(1), flat::NodeType::MGMTD));

    flat::HeartbeatInfo hb;
    hb.set(flat::MgmtdHeartbeatInfo{});
    CO_AWAIT_ASSERT_OK(heartbeat(mgmtd, "clusterId", from(flat::NodeId(1), hb), now_));

    auto info1 = co_await MgmtdTestHelper(mgmtd).getNodeInfo(flat::NodeId(1));
    CO_ASSERT_EQ(info1.base().status, flat::NodeStatus::HEARTBEAT_CONNECTED);

    // online an online node has no effect
    CO_AWAIT_ASSERT_OK(enableNode(mgmtd, "clusterId", flat::NodeId(1)));
    auto info2 = co_await MgmtdTestHelper(mgmtd).getNodeInfo(flat::NodeId(1));
    CO_ASSERT_EQ(info1.base(), info2.base());

    CO_AWAIT_ASSERT_OK(disableNode(mgmtd, "clusterId", flat::NodeId(1)));
    CO_AWAIT_ASSERT_OK(enableNode(mgmtd, "clusterId", flat::NodeId(1)));

    auto info3 = co_await MgmtdTestHelper(mgmtd).getNodeInfo(flat::NodeId(1));
    CO_ASSERT_EQ(info3.base().status, flat::NodeStatus::HEARTBEAT_CONNECTING);
  }());
}

TEST_F(MgmtdOperatorTest, testSetNodeTags) {
  auto f = [&]() -> CoTask<void> {
    MgmtdOperator mgmtd(env_, defaultConfig_);
    co_await MgmtdTestHelper(mgmtd).extendLease();

    CO_AWAIT_ASSERT_OK(registerNode(mgmtd, "clusterId", flat::NodeId(1), flat::NodeType::MGMTD));

    auto info1 = (co_await MgmtdTestHelper(mgmtd).getNodeInfo(flat::NodeId(1))).base();
    CO_ASSERT_TRUE(info1.tags.empty());

    auto setRes = co_await setNodeTags(mgmtd,
                                       "clusterId",
                                       flat::NodeId(1),
                                       {flat::TagPair("A", "1"), flat::TagPair("B", "2"), flat::TagPair("C")},
                                       flat::SetTagMode::UPSERT);
    CO_ASSERT_OK(setRes);

    auto expected = std::vector{flat::TagPair("A", "1"), flat::TagPair("B", "2"), flat::TagPair("C")};
    info1 = (co_await MgmtdTestHelper(mgmtd).getNodeInfo(flat::NodeId(1))).base();
    CO_ASSERT_EQ(setRes->info, info1);
    CO_ASSERT_EQ(info1.tags, expected);

    setRes = co_await setNodeTags(mgmtd,
                                  "clusterId",
                                  flat::NodeId(1),
                                  {flat::TagPair("B", "3"), flat::TagPair("D", "4")},
                                  flat::SetTagMode::UPSERT);
    CO_ASSERT_OK(setRes);

    expected =
        std::vector{flat::TagPair("A", "1"), flat::TagPair("B", "3"), flat::TagPair("C"), flat::TagPair("D", "4")};
    info1 = (co_await MgmtdTestHelper(mgmtd).getNodeInfo(flat::NodeId(1))).base();
    CO_ASSERT_EQ(setRes->info, info1);
    CO_ASSERT_EQ(info1.tags, expected) << fmt::format("actual: \n{}\nexpectd: {}",
                                                      serde::toJsonString(info1.tags),
                                                      serde::toJsonString(expected));

    setRes = co_await setNodeTags(mgmtd,
                                  "clusterId",
                                  flat::NodeId(1),
                                  {flat::TagPair("A", "2"), flat::TagPair("C", "3")},
                                  flat::SetTagMode::REPLACE);
    CO_ASSERT_OK(setRes);

    expected = std::vector{flat::TagPair("A", "2"), flat::TagPair("C", "3")};
    info1 = (co_await MgmtdTestHelper(mgmtd).getNodeInfo(flat::NodeId(1))).base();
    CO_ASSERT_EQ(setRes->info, info1);
    CO_ASSERT_EQ(info1.tags, expected);

    setRes =
        co_await setNodeTags(mgmtd, "clusterId", flat::NodeId(1), {flat::TagPair("A", "1")}, flat::SetTagMode::REMOVE);
    CO_ASSERT_ERROR(setRes, MgmtdCode::kInvalidTag);

    setRes = co_await setNodeTags(mgmtd, "clusterId", flat::NodeId(1), {flat::TagPair("A")}, flat::SetTagMode::REMOVE);

    expected = std::vector{flat::TagPair("C", "3")};
    info1 = (co_await MgmtdTestHelper(mgmtd).getNodeInfo(flat::NodeId(1))).base();
    CO_ASSERT_EQ(setRes->info, info1);
  };
  folly::coro::blockingWait(f());
}

TEST_F(MgmtdOperatorTest, testListUniversalTags) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MgmtdOperator mgmtd(env_, defaultConfig_);
    // wrong clusterId
    CO_AWAIT_ASSERT_ERROR(MgmtdCode::kClusterIdMismatch, listUniversalTags(mgmtd, "wrong", ""));
    // not primary
    CO_AWAIT_ASSERT_ERROR(MgmtdCode::kNotPrimary, listUniversalTags(mgmtd, "clusterId", ""));

    co_await MgmtdTestHelper(mgmtd).extendLease();

    // empty store
    auto listRes = co_await listUniversalTags(mgmtd, "clusterId", "");
    CO_ASSERT_OK(listRes);
    CO_ASSERT_TRUE(listRes->entries.empty());

    CO_AWAIT_ASSERT_OK(setUniversalTags(mgmtd,
                                        "clusterId",
                                        "ResyncMark900001",
                                        {flat::TagPair("ChainVer", "3")},
                                        flat::SetTagMode::UPSERT));
    CO_AWAIT_ASSERT_OK(setUniversalTags(mgmtd,
                                        "clusterId",
                                        "ResyncMark900002",
                                        {flat::TagPair("ChainVer", "5")},
                                        flat::SetTagMode::UPSERT));
    CO_AWAIT_ASSERT_OK(
        setUniversalTags(mgmtd, "clusterId", "hostA", {flat::TagPair("zone", "z1")}, flat::SetTagMode::UPSERT));

    // empty prefix lists everything, sorted by universal id
    listRes = co_await listUniversalTags(mgmtd, "clusterId", "");
    CO_ASSERT_OK(listRes);
    CO_ASSERT_EQ(listRes->entries.size(), 3);
    CO_ASSERT_EQ(listRes->entries[0].universalId, "ResyncMark900001");
    CO_ASSERT_EQ(listRes->entries[1].universalId, "ResyncMark900002");
    CO_ASSERT_EQ(listRes->entries[2].universalId, "hostA");
    CO_ASSERT_EQ(listRes->entries[0].tags, std::vector{flat::TagPair("ChainVer", "3")});

    // prefix filter
    listRes = co_await listUniversalTags(mgmtd, "clusterId", "ResyncMark");
    CO_ASSERT_OK(listRes);
    CO_ASSERT_EQ(listRes->entries.size(), 2);

    listRes = co_await listUniversalTags(mgmtd, "clusterId", "nomatch");
    CO_ASSERT_OK(listRes);
    CO_ASSERT_TRUE(listRes->entries.empty());
  }());
}

TEST_F(MgmtdOperatorTest, testSetChainTableVersionMonotonicity) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MgmtdOperator mgmtd(env_, defaultConfig_);
    co_await MgmtdTestHelper(mgmtd).extendLease();

    // Prepare two Chains
    co_await MgmtdTestHelper(mgmtd).setRoutingInfo([](flat::RoutingInfo &ri) {
      for (auto cid : {flat::ChainId(1), flat::ChainId(2)}) {
        flat::ChainInfo chain;
        chain.chainId = cid;
        chain.chainVersion = flat::ChainVersion(1);
        flat::ChainTargetInfo cti;
        cti.targetId = flat::TargetId(100 + (uint32_t)cid);
        cti.publicState = flat::PublicTargetState::SERVING;
        chain.targets.push_back(cti);
        ri.chains[cid] = chain;
      }
    });

    // Step 1: upload ChainTable, with version 1
    {
      mgmtd::SetChainTableReq req;
      req.clusterId = "clusterId";
      req.chainTableId = flat::ChainTableId(1);
      req.chains = {flat::ChainId(1)};
      req.desc = "old_desc";
      auto ret = co_await mgmtd.setChainTable(req, {});
      CO_ASSERT_OK(ret);
      CO_ASSERT_EQ(ret->chainTableVersion, flat::ChainTableVersion(1));
    }

    // Step 2: update chains of ChainTable, increase version to 2
    {
      mgmtd::SetChainTableReq req;
      req.clusterId = "clusterId";
      req.chainTableId = flat::ChainTableId(1);
      req.chains = {flat::ChainId(1), flat::ChainId(2)};
      req.desc = "old_desc";
      auto ret = co_await mgmtd.setChainTable(req, {});
      CO_ASSERT_OK(ret);
      CO_ASSERT_EQ(ret->chainTableVersion, flat::ChainTableVersion(2));
    }

    // Step 3: update desc of ChainTable, the version should be 3
    {
      mgmtd::SetChainTableReq req;
      req.clusterId = "clusterId";
      req.chainTableId = flat::ChainTableId(1);
      req.chains = {flat::ChainId(1), flat::ChainId(2)};  // keep same
      req.desc = "new_desc";                              // only desc changed
      auto ret = co_await mgmtd.setChainTable(req, {});
      CO_ASSERT_OK(ret);
      CO_ASSERT_EQ(ret->chainTableVersion, flat::ChainTableVersion(3));
    }
  }());
}

TEST_F(MgmtdOperatorTest, testDisableTargetPropagatesViaBackgroundPersist) {
  MgmtdOperator mgmtd(env_, defaultConfig_);
  MgmtdOperator mgmtd2(env_, defaultConfig_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto versionOf = [](MgmtdOperator &op) {
      return MgmtdTestHelper(op).getState().loadData()->routingInfo.routingInfoVersion;
    };
    auto targetOf = [](MgmtdOperator &op, uint32_t i) {
      const auto *ti = MgmtdTestHelper(op).getState().loadData()->routingInfo.getTargets().find(flat::TargetId(i));
      EXPECT_NE(ti, nullptr);
      return ti->base();
    };
    auto disable = [&](uint32_t i, UtcTime ts) {
      return mgmtd.disableTarget(
          mgmtd::DisableTargetReq::create(String("clusterId"), flat::UserInfo{}, flat::TargetId(i), ts),
          {});
    };

    MgmtdTestHelper helper(mgmtd);
    auto &state = helper.getState();
    co_await helper.extendLease();
    CO_AWAIT_ASSERT_OK(registerNode(mgmtd, "clusterId", flat::NodeId(1), flat::NodeType::STORAGE));
    CO_AWAIT_ASSERT_OK(helper.setRoutingInfo([&](flat::RoutingInfo &ri) {
      for (uint32_t i = 1; i <= 2; ++i) {
        flat::ChainInfo chain;
        chain.chainId = flat::ChainId(i);
        chain.chainVersion = flat::ChainVersion(1);
        flat::ChainTargetInfo cti;
        cti.targetId = flat::TargetId(i);
        cti.publicState = flat::PublicTargetState::SERVING;
        chain.targets.push_back(cti);
        ri.chains[chain.chainId] = chain;

        flat::TargetInfo ti;
        ti.targetId = flat::TargetId(i);
        ti.publicState = flat::PublicTargetState::SERVING;
        ti.localState = flat::LocalTargetState::ONLINE;
        ti.chainId = flat::ChainId(i);
        ti.nodeId = flat::NodeId(1);
        ri.targets[ti.targetId] = ti;
      }
    }));
    // Production flow: after a new lease MgmtdTargetInfoLoader marks targets as
    // locationInitLoaded; the persister only handles loader-initialized targets.
    co_await MgmtdTargetInfoLoader(state).run();

    // disableTarget only updates the in-memory target info; the version is
    // untouched (a memory-only bump would be lost on restart and the served
    // version would go backwards, which clients treat as fatal).
    auto v0 = versionOf(mgmtd);
    auto ts = UtcTime::now();
    for (uint32_t i = 1; i <= 2; ++i) {
      CO_AWAIT_ASSERT_OK(disable(i, ts));
    }
    CO_ASSERT_EQ(versionOf(mgmtd), v0);
    auto t1 = targetOf(mgmtd, 1);
    CO_ASSERT_TRUE(t1.disabled);
    CO_ASSERT_EQ(t1.disabledTimestamp, ts);
    CO_ASSERT_NE(t1.disabledPersistTimestamp, ts);

    // The persister pushes the change to the KV store and records it in
    // disabledPersistTimestamp, which the client polls for.
    co_await MgmtdTargetInfoPersister(state).run();
    t1 = targetOf(mgmtd, 1);
    CO_ASSERT_EQ(t1.disabledTimestamp, ts);
    CO_ASSERT_EQ(t1.disabledPersistTimestamp, ts);

    // The version updater then does the paired stored+memory version bump.
    CO_ASSERT_EQ(versionOf(mgmtd), v0);
    co_await MgmtdRoutingInfoVersionUpdater(state).update();
    CO_ASSERT_EQ(versionOf(mgmtd).toUnderType(), v0.toUnderType() + 1);

    // "Restart": a fresh operator over the same KV engine acquires the lease
    // and reloads all state; the version must not go backwards and the
    // disabled state must survive.
    MgmtdTestHelper helper2(mgmtd2);
    co_await helper2.extendLease();
    CO_ASSERT_GT(versionOf(mgmtd2), versionOf(mgmtd));
    co_await MgmtdTargetInfoLoader(helper2.getState()).run();
    auto t2 = targetOf(mgmtd2, 1);
    CO_ASSERT_TRUE(t2.disabled);
    CO_ASSERT_EQ(t2.disabledTimestamp, ts);
    CO_ASSERT_EQ(t2.disabledPersistTimestamp, ts);
  }());
}

TEST_F(MgmtdOperatorTest, testPersistDisableOfForceRemovedUnpersistedTarget) {
  MgmtdOperator mgmtd(env_, defaultConfig_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MgmtdTestHelper helper(mgmtd);
    auto &state = helper.getState();
    co_await helper.extendLease();

    // A new chain whose target has never been persisted: no heartbeat has reported
    // its location yet, so MgmtdTargetInfoPersister has no reason to store it.
    {
      flat::ChainSetting chain;
      chain.chainId = flat::ChainId(1);
      flat::ChainTargetSetting target;
      target.targetId = flat::TargetId(1);
      chain.targets.push_back(target);
      mgmtd::SetChainsReq req;
      req.clusterId = "clusterId";
      req.chains.push_back(chain);
      CO_AWAIT_ASSERT_OK(mgmtd.setChains(req, {}));
    }

    // EC resync of an (almost) empty chain finishes before the first heartbeat and
    // force-removes the backup target from its chain: the target stays in memory
    // but has no record in kv and is not a member of any chain.
    {
      mgmtd::UpdateChainReq req;
      req.clusterId = "clusterId";
      req.chainId = flat::ChainId(1);
      req.targetId = flat::TargetId(1);
      req.mode = mgmtd::UpdateChainReq::Mode::FORCE_REMOVE;
      CO_AWAIT_ASSERT_OK(mgmtd.updateChain(req, {}));
    }

    auto targetOf = [&] {
      const auto *ti = state.loadData()->routingInfo.getTargets().find(flat::TargetId(1));
      EXPECT_NE(ti, nullptr);
      return ti->base();
    };

    auto ts = UtcTime::now();
    CO_AWAIT_ASSERT_OK(mgmtd.disableTarget(
        mgmtd::DisableTargetReq::create(String("clusterId"), flat::UserInfo{}, flat::TargetId(1), ts),
        {}));
    CO_ASSERT_EQ(targetOf().disabledTimestamp, ts);
    CO_ASSERT_NE(targetOf().disabledPersistTimestamp, ts);

    // The persister must still persist the disable: the client polls
    // disabledPersistTimestamp and would otherwise wait forever.
    co_await MgmtdTargetInfoPersister(state).run();
    CO_ASSERT_EQ(targetOf().disabledPersistTimestamp, ts);
  }());
}

TEST_F(MgmtdOperatorTest, testForceAddRejectsTargetInAnotherChain) {
  MgmtdOperator mgmtd(env_, defaultConfig_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MgmtdTestHelper helper(mgmtd);
    co_await helper.extendLease();
    mgmtd::SetChainsReq chains;
    chains.clusterId = "clusterId";
    for (uint32_t id : {1, 2}) {
      flat::ChainSetting chain;
      chain.chainId = flat::ChainId(id);
      flat::ChainTargetSetting target;
      target.targetId = flat::TargetId(id);
      chain.targets.push_back(target);
      chains.chains.push_back(chain);
    }
    CO_AWAIT_ASSERT_OK(mgmtd.setChains(chains, {}));
    helper.getState().rcuUpdateData([&](MgmtdData &data) {
      auto chain = data.routingInfo.getChain(flat::ChainId(2));
      chain.targets.front().publicState = flat::PublicTargetState::OFFLINE;
      data.routingInfo.updateChain(chain.chainId, chain);
      data.routingInfo.updateTarget(flat::TargetId(2), [&](auto &target) {
        target.base().publicState = flat::PublicTargetState::OFFLINE;
      });
    });
    auto before = helper.getState().loadData();
    auto beforeTxn = helper.getEngine().createReadonlyTransaction();
    auto storedVersion = co_await helper.getStore().loadRoutingInfoVersion(*beforeTxn);
    CO_ASSERT_OK(storedVersion);

    mgmtd::UpdateChainReq req;
    req.clusterId = "clusterId";
    req.chainId = flat::ChainId(2);
    req.targetId = flat::TargetId(1);
    req.mode = mgmtd::UpdateChainReq::Mode::FORCE_ADD;
    CO_AWAIT_ASSERT_ERROR(MgmtdCode::kTargetExisted, mgmtd.updateChain(req, {}));

    auto after = helper.getState().loadData();
    CO_ASSERT_EQ(after->routingInfo.routingInfoVersion, before->routingInfo.routingInfoVersion);
    CO_ASSERT_EQ(after->routingInfo.getChain(flat::ChainId(1)).targets.size(), 1u);
    CO_ASSERT_EQ(after->routingInfo.getChain(flat::ChainId(2)).targets.size(), 1u);
    CO_ASSERT_EQ(after->routingInfo.getTargets().find(req.targetId)->base().chainId, flat::ChainId(1));
    auto txn = helper.getEngine().createReadonlyTransaction();
    auto chain = co_await helper.getStore().loadChainInfo(*txn, req.chainId);
    CO_ASSERT_OK(chain);
    CO_ASSERT_TRUE(chain->has_value());
    CO_ASSERT_EQ((*chain)->chainVersion, before->routingInfo.getChain(req.chainId).chainVersion);
    CO_ASSERT_EQ((*chain)->targets.size(), 1u);
    CO_ASSERT_EQ((*chain)->targets.front().targetId, flat::TargetId(2));
    auto version = co_await helper.getStore().loadRoutingInfoVersion(*txn);
    CO_ASSERT_OK(version);
    CO_ASSERT_EQ(*version, *storedVersion);
  }());
}

TEST_F(MgmtdOperatorTest, testForceAddMovesDetachedTarget) {
  MgmtdOperator mgmtd(env_, defaultConfig_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MgmtdTestHelper helper(mgmtd);
    auto &state = helper.getState();
    co_await helper.extendLease();
    mgmtd::SetChainsReq chains;
    chains.clusterId = "clusterId";
    for (uint32_t id : {1, 2}) {
      flat::ChainSetting chain;
      chain.chainId = flat::ChainId(id);
      flat::ChainTargetSetting target;
      target.targetId = flat::TargetId(id);
      chain.targets.push_back(target);
      chains.chains.push_back(chain);
    }
    CO_AWAIT_ASSERT_OK(mgmtd.setChains(chains, {}));
    state.rcuUpdateData([&](MgmtdData &data) {
      data.routingInfo.updateTarget(flat::TargetId(1), [&](auto &target) {
        target.base().nodeId = flat::NodeId(101);
        target.base().diskIndex = 7;
        target.base().disabled = true;
        target.base().disabledTimestamp = now_;
        target.base().disabledPersistTimestamp = now_;
        target.locationInitLoaded = true;
        target.persistedNodeId = target.base().nodeId;
        target.persistedDiskIndex = target.base().diskIndex;
      });
    });
    mgmtd::UpdateChainReq req;
    req.clusterId = "clusterId";
    req.chainId = flat::ChainId(1);
    req.targetId = flat::TargetId(1);
    req.mode = mgmtd::UpdateChainReq::Mode::FORCE_REMOVE;
    CO_AWAIT_ASSERT_OK(mgmtd.updateChain(req, {}));
    auto detached = state.loadData();
    CO_ASSERT_TRUE(detached->routingInfo.getChain(req.chainId).targets.empty());
    CO_ASSERT_EQ(detached->routingInfo.getTargets().find(req.targetId)->base().chainId, flat::ChainId(1));

    req.chainId = flat::ChainId(2);
    req.mode = mgmtd::UpdateChainReq::Mode::FORCE_ADD;
    state.rcuUpdateData([&](MgmtdData &data) {
      auto chain = data.routingInfo.getChain(req.chainId);
      chain.targets.front().publicState = flat::PublicTargetState::SERVING;
      data.routingInfo.updateChain(req.chainId, chain);
    });
    CO_AWAIT_ASSERT_ERROR(MgmtdCode::kTargetExisted, mgmtd.updateChain(req, {}));
    state.rcuUpdateData([&](MgmtdData &data) {
      auto chain = data.routingInfo.getChain(req.chainId);
      chain.targets.front().publicState = flat::PublicTargetState::OFFLINE;
      data.routingInfo.updateChain(req.chainId, chain);
    });
    CO_AWAIT_ASSERT_OK(mgmtd.updateChain(req, {}));

    auto after = state.loadData();
    const auto *target = after->routingInfo.getTargets().find(req.targetId);
    CO_ASSERT_NE(target, nullptr);
    CO_ASSERT_EQ(target->base().chainId, req.chainId);
    CO_ASSERT_EQ(target->base().publicState, flat::PublicTargetState::OFFLINE);
    CO_ASSERT_EQ(target->base().nodeId, flat::NodeId(101));
    CO_ASSERT_EQ(target->base().diskIndex, 7u);
    CO_ASSERT_TRUE(target->base().disabled);
    CO_ASSERT_EQ(target->base().disabledTimestamp, now_);
    CO_ASSERT_EQ(target->base().disabledPersistTimestamp, now_);
    CO_ASSERT_TRUE(target->locationInitLoaded);
    CO_ASSERT_EQ(target->persistedNodeId, flat::NodeId(101));
    CO_ASSERT_EQ(target->persistedDiskIndex, 7u);
    CO_ASSERT_TRUE(after->routingInfo.getChain(flat::ChainId(1)).targets.empty());
    CO_ASSERT_EQ(after->routingInfo.getChain(req.chainId).targets.back().targetId, req.targetId);
    auto txn = helper.getEngine().createReadonlyTransaction();
    auto chain = co_await helper.getStore().loadChainInfo(*txn, req.chainId);
    CO_ASSERT_OK(chain);
    CO_ASSERT_TRUE(chain->has_value());
    CO_ASSERT_EQ((*chain)->targets.back().targetId, req.targetId);
  }());
}

TEST_F(MgmtdOperatorTest, testForceAddExistingMemberIsIdempotent) {
  MgmtdOperator mgmtd(env_, defaultConfig_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MgmtdTestHelper helper(mgmtd);
    co_await helper.extendLease();
    flat::ChainSetting chain;
    chain.chainId = flat::ChainId(1);
    flat::ChainTargetSetting target;
    target.targetId = flat::TargetId(1);
    chain.targets.push_back(target);
    mgmtd::SetChainsReq chains;
    chains.clusterId = "clusterId";
    chains.chains.push_back(chain);
    CO_AWAIT_ASSERT_OK(mgmtd.setChains(chains, {}));
    helper.getState().rcuUpdateData([&](MgmtdData &data) {
      auto current = data.routingInfo.getChain(chain.chainId);
      current.targets.front().publicState = flat::PublicTargetState::SERVING;
      data.routingInfo.updateChain(chain.chainId, current);
      data.routingInfo.updateTarget(target.targetId,
                                    [&](auto &info) { info.base().publicState = flat::PublicTargetState::SERVING; });
    });
    auto before = helper.getState().loadData();
    mgmtd::UpdateChainReq req;
    req.clusterId = "clusterId";
    req.chainId = chain.chainId;
    req.targetId = target.targetId;
    req.mode = mgmtd::UpdateChainReq::Mode::FORCE_ADD;
    CO_AWAIT_ASSERT_OK(mgmtd.updateChain(req, {}));
    auto after = helper.getState().loadData();
    CO_ASSERT_EQ(after->routingInfo.routingInfoVersion, before->routingInfo.routingInfoVersion);
    CO_ASSERT_EQ(after->routingInfo.getChain(req.chainId).chainVersion,
                 before->routingInfo.getChain(req.chainId).chainVersion);
    CO_ASSERT_EQ(after->routingInfo.getChain(req.chainId).targets.size(), 1u);
    CO_ASSERT_EQ(after->routingInfo.getTargets().find(req.targetId)->base().publicState,
                 flat::PublicTargetState::SERVING);
  }());
}

TEST_F(MgmtdOperatorTest, testForceAddRejectsUnknownTarget) {
  MgmtdOperator mgmtd(env_, defaultConfig_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    MgmtdTestHelper helper(mgmtd);
    co_await helper.extendLease();
    flat::ChainSetting chain;
    chain.chainId = flat::ChainId(1);
    flat::ChainTargetSetting target;
    target.targetId = flat::TargetId(1);
    chain.targets.push_back(target);
    mgmtd::SetChainsReq chains;
    chains.clusterId = "clusterId";
    chains.chains.push_back(chain);
    CO_AWAIT_ASSERT_OK(mgmtd.setChains(chains, {}));
    helper.getState().rcuUpdateData([&](MgmtdData &data) {
      auto current = data.routingInfo.getChain(chain.chainId);
      current.targets.front().publicState = flat::PublicTargetState::OFFLINE;
      data.routingInfo.updateChain(chain.chainId, current);
      data.routingInfo.updateTarget(target.targetId,
                                    [&](auto &info) { info.base().publicState = flat::PublicTargetState::OFFLINE; });
    });
    auto before = helper.getState().loadData();
    mgmtd::UpdateChainReq req;
    req.clusterId = "clusterId";
    req.chainId = chain.chainId;
    req.targetId = flat::TargetId(999);
    req.mode = mgmtd::UpdateChainReq::Mode::FORCE_ADD;
    CO_AWAIT_ASSERT_ERROR(MgmtdCode::kTargetNotFound, mgmtd.updateChain(req, {}));
    auto after = helper.getState().loadData();
    CO_ASSERT_EQ(after->routingInfo.routingInfoVersion, before->routingInfo.routingInfoVersion);
    CO_ASSERT_EQ(after->routingInfo.getChain(req.chainId).targets.size(), 1u);
    CO_ASSERT_EQ(after->routingInfo.getTargets().find(req.targetId), nullptr);
  }());
}

TEST_F(MgmtdOperatorTest, testPromoteOnlyChainsUpdateDefersVersionBump) {
  MgmtdOperator mgmtd(env_, defaultConfig_);
  MgmtdOperator mgmtd2(env_, defaultConfig_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto versionOf = [](MgmtdOperator &op) {
      return MgmtdTestHelper(op).getState().loadData()->routingInfo.routingInfoVersion;
    };

    MgmtdTestHelper helper(mgmtd);
    auto &state = helper.getState();
    co_await helper.extendLease();
    CO_AWAIT_ASSERT_OK(registerNode(mgmtd, "clusterId", flat::NodeId(1), flat::NodeType::STORAGE));
    CO_AWAIT_ASSERT_OK(helper.setRoutingInfo([&](flat::RoutingInfo &ri) {
      flat::ChainInfo chain;
      chain.chainId = flat::ChainId(1);
      chain.chainVersion = flat::ChainVersion(1);
      flat::ChainTargetInfo cti;
      cti.targetId = flat::TargetId(1);
      cti.publicState = flat::PublicTargetState::SERVING;
      chain.targets.push_back(cti);
      ri.chains[chain.chainId] = chain;

      flat::TargetInfo ti;
      ti.targetId = flat::TargetId(1);
      ti.publicState = flat::PublicTargetState::SERVING;
      ti.localState = flat::LocalTargetState::ONLINE;
      ti.chainId = flat::ChainId(1);
      ti.nodeId = flat::NodeId(1);
      ri.targets[ti.targetId] = ti;
    }));

    auto loadStoredVersion = [&]() -> CoTask<flat::RoutingInfoVersion> {
      auto txn = helper.getEngine().createReadonlyTransaction();
      auto res = co_await helper.getStore().loadRoutingInfoVersion(*txn);
      EXPECT_FALSE(res.hasError());
      co_return res ? *res : flat::RoutingInfoVersion(0);
    };

    auto lastUpdateTs = SteadyClock::now();
    auto markImportantInfoChanged = [&] {
      auto changedTime = SteadyClock::now();
      EXPECT_GT(changedTime, lastUpdateTs);
      state.rcuUpdateData([&](MgmtdData &data) {
        data.routingInfo.updateTarget(flat::TargetId(1),
                                      [&](TargetInfo &ti) { ti.importantInfoChangedTime = changedTime; });
      });
    };

    auto v0 = versionOf(mgmtd);
    CO_ASSERT_EQ((co_await loadStoredVersion()).toUnderType(), v0.toUnderType());
    CO_ASSERT_FALSE(state.loadData()->routingInfo.routingInfoChanged);
    MgmtdChainsUpdater updater(state);

    // Several promote-only rounds (important info changed, hot steadyTs untouched)
    // must coalesce into one deferred bump.
    for (int i = 0; i < 3; ++i) {
      markImportantInfoChanged();
      co_await updater.update(lastUpdateTs);
      CO_ASSERT_EQ(versionOf(mgmtd).toUnderType(), v0.toUnderType());
      CO_ASSERT_EQ((co_await loadStoredVersion()).toUnderType(), v0.toUnderType());
      CO_ASSERT_TRUE(state.loadData()->routingInfo.routingInfoChanged);
    }

    // The version updater performs the paired bump; stored must not lag behind memory
    // (a restarted primary serves stored+1).
    co_await MgmtdRoutingInfoVersionUpdater(state).update();
    auto v1 = versionOf(mgmtd);
    CO_ASSERT_EQ(v1.toUnderType(), v0.toUnderType() + 1);
    CO_ASSERT_GE((co_await loadStoredVersion()).toUnderType(), v1.toUnderType());
    CO_ASSERT_FALSE(state.loadData()->routingInfo.routingInfoChanged);

    // The last event was consumed by updateChains and must not be rediscovered.
    co_await updater.update(lastUpdateTs);
    CO_ASSERT_EQ(versionOf(mgmtd).toUnderType(), v1.toUnderType());
    CO_ASSERT_FALSE(state.loadData()->routingInfo.routingInfoChanged);

    // "Restart": a fresh operator over the same KV engine must serve a version
    // strictly greater than anything served before.
    MgmtdTestHelper helper2(mgmtd2);
    co_await helper2.extendLease();
    CO_ASSERT_GT(versionOf(mgmtd2), v1);
  }());
}

// The guard reaches its owner through several moves. Each acquisition must still report one
// WriterLatency sample: extra samples from the moved-from temporaries are near zero and skew
// every average built on the series.
TEST_F(MgmtdOperatorTest, testWriterLatencyOneSamplePerAcquisition) {
  static constexpr size_t kAcquisitions = 5;
  static constexpr auto kHold = std::chrono::milliseconds(20);

  struct Collected {
    size_t count = 0;
    double min = std::numeric_limits<double>::max();
  };
  auto collect = [] {
    std::vector<monitor::Sample> samples;
    monitor::Monitor::getDefaultInstance().getCollector().collectAll(0, samples, false);
    Collected collected;
    for (const auto &sample : samples) {
      const auto instanceTag = sample.tags.find("instance");
      if (sample.name == "MgmtdService.WriterLatency" && instanceTag != sample.tags.end() &&
          instanceTag->second == "WriterLatencyOneSample" && sample.isDistribution()) {
        collected.count += static_cast<size_t>(sample.dist().cnt);
        collected.min = std::min(collected.min, sample.dist().min);
      }
    }
    return collected;
  };

  // Drop samples left by an earlier run of this test in the same process.
  collect();

  folly::coro::blockingWait([&]() -> CoTask<void> {
    MgmtdOperator mgmtd(env_, defaultConfig_);
    auto &state = MgmtdTestHelper(mgmtd).getState();
    for (size_t i = 0; i < kAcquisitions; ++i) {
      // The optional adds one more move on top of those inside coScopedLock.
      auto writerLock = std::make_optional(co_await state.coScopedLock<"WriterLatencyOneSample">());
      std::this_thread::sleep_for(kHold);
    }
  }());

  auto collected = collect();
  ASSERT_EQ(collected.count, kAcquisitions);
  // Every reported sample covers a real hold; none comes from a short-lived temporary.
  const double holdNanos = std::chrono::duration<double, std::nano>(kHold).count();
  ASSERT_GE(collected.min, holdNanos);
}
}  // namespace hf3fs::mgmtd::testing
