#include <chrono>
#include <fcntl.h>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Sleep.h>
#include <gtest/gtest.h>
#include <map>
#include <mutex>
#include <vector>

#include "client/fs/Client.h"
#include "common/kv/mem/MemKVEngine.h"
#include "fbs/monitor_collector/MonitorCollectorService.h"
#include "meta/components/MetaCache.h"
#include "meta/store/Inode.h"
#include "meta_cache_directory/client/ControlView.h"
#include "meta_cache_directory/client/Directory.h"
#include "meta_cache_directory/client/TrackedTransaction.h"
#include "meta_cache_directory/client/Writer.h"
#include "meta_cache_directory/common/ControlStore.h"
#include "tests/GtestHelpers.h"
#include "tests/lib/Cluster.h"
#include "tests/meta/ListTestHelpers.h"

namespace hf3fs::meta::server {
class MetaServerTestHelper {
 public:
  static net::Client *cacheDirectoryClient(MetaServer &server) { return server.cacheDirectoryClient_.get(); }
};
}  // namespace hf3fs::meta::server

namespace hf3fs::testing {
namespace {

using meta_cache_directory::Control;
using meta_cache_directory::ControlStore;
using meta_cache_directory::Layout;

// Receives production monitoring RPCs; it observes the Meta process without
// replacing any cache, directory, FDB or transport implementation.
class CacheMetrics final : public serde::ServiceWrapper<CacheMetrics, monitor::MonitorCollector> {
 public:
  CoTryTask<monitor::MonitorCollectorRsp> write(serde::CallContext &, std::vector<monitor::Sample> &samples) {
    std::lock_guard lock(mutex_);
    for (const auto &sample : samples) {
      if (!sample.isNumber()) continue;
      if (sample.name == "common.ib.rdma_read_bytes") rdmaBytes_ += sample.number();
      // Validated local hits per kind: meta_cache.<kind>_access{tag=hit}, and
      // tag=negative for a cached absent directory entry.
      std::string_view name = sample.name;
      if (!name.starts_with("meta_cache.") || !name.ends_with("_access")) continue;
      auto outcome = sample.tags.find("tag");
      if (outcome == sample.tags.end()) continue;
      if (outcome->second == "hit") hits_[String(name.substr(11, name.size() - 11 - 7))] += sample.number();
      if (outcome->second == "negative") hits_["negative"] += sample.number();
    }
    ++reports_;
    co_return monitor::MonitorCollectorRsp{};
  }

  struct Snapshot {
    uint64_t reports;
    int64_t hits, rdmaBytes;
  };
  Snapshot snapshot(std::string_view kind) const {
    std::lock_guard lock(mutex_);
    auto it = hits_.find(kind);
    return {reports_, it == hits_.end() ? 0 : it->second, rdmaBytes_};
  }

 private:
  mutable std::mutex mutex_;
  std::map<String, int64_t, std::less<>> hits_;
  uint64_t reports_ = 0;
  int64_t rdmaBytes_ = 0;
};

// Real MetaServer + MetaCacheDirectoryServer child processes over the real protocol:
// RPC registration, RDMA reads and FDB control records. Asserts the directory
// reaches ACTIVE, meta stays correct while reading through the cache, and that
// losing the directory degrades to plain FDB reads.
class TestMetaCacheIntegration : public ::testing::Test {
 protected:
  void SetUp() override {
    metricsConfig_.set_groups_length(1);
    metricsConfig_.groups(0).set_network_type(net::Address::LOCAL);
    metricsConfig_.groups(0).set_services({"MonitorCollector"});
    metricsConfig_.groups(0).listener().set_listen_port(0);
    metricsServer_ = std::make_unique<net::Server>(metricsConfig_);
    ASSERT_OK(metricsServer_->setup());
    auto service = std::make_unique<CacheMetrics>();
    metrics_ = service.get();
    ASSERT_OK(metricsServer_->addSerdeService(std::move(service), true));
    ASSERT_OK(metricsServer_->start());
    const auto addresses = metricsServer_->groups().front()->addressList();
    ASSERT_FALSE(addresses.empty());
    // MonitorCollectorClient expects ip:port without the transport prefix.
    const auto address = addresses.front();
    config_.set_meta_monitor_collector(fmt::format("{}:{}", address.ipStr(), address.port));
    config_.set_num_storage_servers(1);
    config_.set_enable_meta_cache(true);
    // These tests observe Meta's own cache; a current client copy would be
    // answered without reaching it.
    client::fs::Client::Config fsClientConfig;
    fsClientConfig.meta().set_stat_version_cache_size(0_B);
    cluster_ = std::make_unique<Cluster>(config_, fsClientConfig);
    ASSERT_OK(cluster_->start());
    ASSERT_TRUE(cluster_->waitStorageNodeStatus(cluster_->nodeIds()));
    // One storage node: the default 1 target/disk with 2 targets/chain yields no
    // chain at all, so ask for a table that can actually be built.
    ASSERT_OK(cluster_->createTargetsAndChainTable(kChainTableId, /*numTargetsPerDisk=*/2, /*numTargetsPerChain=*/1));
    ASSERT_TRUE(cluster_->waitStorageTargetStatus(cluster_->targetIds()));
    client_ = cluster_->createFsClient();
    ASSERT_TRUE(client_);
    db_ = std::make_unique<kv::fdb::DB>(cluster_->fdbClusterFile().string(), false);
    ASSERT_EQ(db_->error(), 0);
    store_ = std::make_unique<ControlStore>(
        ControlStore::forTesting(*db_, meta_cache_directory::kPermitTTL, meta_cache_directory::kTransitionWait));
    ASSERT_OK(folly::coro::blockingWait(waitShards(Control::Mode::Active, std::chrono::seconds(60))));
  }

  void TearDown() override {
    if (client_) {
      client_->stop();
      client_.reset();
    }
    if (cluster_) {
      cluster_->stop();
      cluster_.reset();
    }
    if (metricsServer_) {
      metricsServer_->stopAndJoin();
      metricsServer_.reset();
    }
  }

  // Number of shards whose control record is in `mode`; absent records are BYPASS.
  CoTryTask<size_t> shardsIn(Control::Mode mode) {
    auto txn = store_->newTransaction();
    auto records = co_await store_->readAll(*txn);
    CO_RETURN_ON_ERROR(records);
    size_t count = 0;
    for (const auto &record : *records) {
      const auto current = record ? record->mode : Control::Mode::Bypass;
      if (current == mode) ++count;
    }
    co_return count;
  }

  CoTryTask<void> waitShards(Control::Mode mode, std::chrono::seconds timeout) {
    const auto deadline = SteadyClock::now() + timeout;
    while (true) {
      auto count = co_await shardsIn(mode);
      CO_RETURN_ON_ERROR(count);
      if (*count == Layout::shardCount()) co_return Void{};
      if (SteadyClock::now() > deadline)
        co_return makeError(RPCCode::kTimeout, fmt::format("{} of {} shards", *count, Layout::shardCount()));
      co_await folly::coro::sleep(std::chrono::milliseconds(500));
    }
  }

  // Let prior metric reports drain, then require both a real cache hit and
  // one-sided RDMA bytes from reads issued by this phase. Returning correct FDB
  // values alone cannot satisfy this check.
  template <typename Read>
  CoTryTask<void> waitForHit(std::string_view kind, Read read) {
    auto before = metrics_->snapshot(kind);
    const auto reportingDeadline = SteadyClock::now() + std::chrono::seconds(10);
    while (metrics_->snapshot(kind).reports < before.reports + 2) {
      if (SteadyClock::now() >= reportingDeadline)
        co_return makeError(RPCCode::kTimeout, "Meta metric reports did not arrive");
      co_await folly::coro::sleep(std::chrono::milliseconds(20));
    }
    before = metrics_->snapshot(kind);
    const auto deadline = SteadyClock::now() + std::chrono::seconds(10);
    do {
      CO_RETURN_ON_ERROR(co_await read());
      const auto after = metrics_->snapshot(kind);
      if (after.hits > before.hits && after.rdmaBytes > before.rdmaBytes) co_return Void{};
      co_await folly::coro::sleep(std::chrono::milliseconds(50));
    } while (SteadyClock::now() < deadline);
    co_return makeError(RPCCode::kTimeout, "Meta did not report a cache hit with RDMA validation");
  }

  // A separate writer goes through the real begin/commit/finish protocol, on
  // the production TrackedTransaction. It cannot erase values in the Meta
  // process's local cache.
  CoTryTask<void> changeFromAnotherWriter(meta::InodeId id, meta::Permission permission) {
    // Meta's key policy without a local cache: this process has nothing to erase.
    struct RemotePolicy final : meta_cache_directory::client::KeyPolicy {
      void dependencies(std::string_view key, std::vector<meta_cache_directory::Dependency> &out) const override {
        meta::server::MetaKeyPolicy::dependenciesOf(key, out);
      }
      void committed(std::span<const String>) const override {}
    } policy;
    net::Client::Config rpcConfig;
    // Client is cacheline-aligned; coroutine frame allocation need not honor
    // over-aligned locals. Aligned new keeps it valid in optimized builds too.
    auto rpc = std::make_unique<net::Client>(rpcConfig);
    CO_RETURN_ON_ERROR(rpc->start());
    SCOPE_EXIT { rpc->stopAndJoin(); };
    meta_cache_directory::client::RpcDirectory directory(*rpc);
    meta_cache_directory::client::ControlView view(*store_);
    CO_RETURN_ON_ERROR(co_await view.refresh());
    meta_cache_directory::client::Writer writer(directory, view);
    SCOPE_EXIT { folly::coro::blockingWait(writer.stop()); };
    meta_cache_directory::client::TrackedTransaction<kv::FDBTransaction> transaction(
        kv::FDBTransaction{kv::fdb::Transaction(*db_)},
        writer,
        policy);
    auto inode = co_await meta::server::Inode::load(transaction, id);
    CO_RETURN_ON_ERROR(inode);
    if (!*inode) co_return makeError(MetaCode::kNotFound);
    (*inode)->acl.perm = permission;
    CO_RETURN_ON_ERROR(co_await transaction.set(meta::server::Inode::packKey(id), serde::serialize((*inode)->data())));
    co_return co_await transaction.commit();
  }

  CoTryTask<meta::ListRsp> listAll(meta::InodeId dir, int32_t limit, bool status) {
    co_return co_await meta::test::listAll(
        [&](const String &prev) { return meta().list(user(), dir, std::nullopt, prev, limit, status); });
  }

  meta::client::MetaClient &meta() { return *client_->meta_client(); }
  const flat::UserInfo &user() const { return user_; }

  net::Server::Config metricsConfig_;
  std::unique_ptr<net::Server> metricsServer_;
  CacheMetrics *metrics_ = nullptr;
  ClusterConfig config_;
  const flat::UserInfo user_{flat::Uid(0), flat::Gid(0), {}, kFDBToken};
  std::unique_ptr<Cluster> cluster_;
  std::unique_ptr<client::fs::Client> client_;
  std::unique_ptr<kv::fdb::DB> db_;
  std::unique_ptr<ControlStore> store_;
};

TEST_F(TestMetaCacheIntegration, MetaServerStartupFailureAfterCacheSetupStopsCleanly) {
  meta::server::MetaServer::Config config;
  config.set_use_memkv(true);
  config.mgmtd_client().set_mgmtd_server_addresses({cluster_->mgmtdAddress()});
  // Setup succeeds, but registering MetaSerde after setupCache must fail.
  for (size_t index = 0; index < config.base().groups_length(); ++index) {
    auto &group = config.base().groups(index);
    group.set_network_type(net::Address::LOCAL);
    group.listener().set_listen_port(0);
    group.set_services({"Core"});
  }
  config.meta().meta_cache().client().directory().read_buffer().set_bytes_per_shard(128_KB);
  config.meta().meta_cache().client().directory().read_buffer().set_shards(1);
  auto engine = std::make_shared<kv::MemKVEngine>();
  std::weak_ptr<kv::IKVEngine> lifetime = engine;
  auto server = std::make_unique<meta::server::MetaServer>(config);
  ASSERT_OK(server->setup());
  flat::AppInfo info;
  info.clusterId = cluster_->clusterId();
  info.nodeId = flat::NodeId{3};
  info.hostname = "cache-startup-failure";
  ASSERT_ERROR(server->start(info, engine), RPCCode::kInvalidServiceName);
  // Failure must finish cleanup before returning, not rely on the explicit
  // stop or destructor below to stop a partially started server later.
  EXPECT_EQ(server->tpg().bgThreadPool().getPoolStats().threadCount, 0);
  EXPECT_EQ(server->tpg().procThreadPool().getPoolStats().threadCount, 0);
  auto *cacheDirectoryClient = meta::server::MetaServerTestHelper::cacheDirectoryClient(*server);
  ASSERT_NE(cacheDirectoryClient, nullptr);
  auto &cachePools = cacheDirectoryClient->tpg();
  EXPECT_EQ(cachePools.bgThreadPool().getPoolStats().threadCount, 0);
  EXPECT_EQ(cachePools.ioThreadPool().getPoolStats().threadCount, 0);
  EXPECT_EQ(cachePools.procThreadPool().getPoolStats().threadCount, 0);
  EXPECT_EQ(cachePools.connThreadPool().numThreads(), 0);
  engine.reset();
  // Stopped cache objects retain their base engine and borrowed dependencies
  // until teardown; stopping twice and then destroying the server must be safe.
  EXPECT_FALSE(lifetime.expired());
  server->stopAndJoin();
  server.reset();
  EXPECT_TRUE(lifetime.expired());
}

TEST_F(TestMetaCacheIntegration, CachedReadsStayCorrectAndDegradeWithoutTheDirectory) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto root = meta::InodeId::root();
    auto created =
        co_await meta().create(user(), root, Path("cached.txt"), std::nullopt, meta::Permission(0644), O_RDONLY);
    CO_ASSERT_OK(created);
    const auto id = created->id;

    CO_ASSERT_OK(co_await waitForHit("inode", [&]() -> CoTryTask<void> {
      auto byId = co_await meta().stat(user(), id, std::nullopt, false);
      CO_RETURN_ON_ERROR(byId);
      EXPECT_EQ(byId->acl.perm, meta::Permission(0644));
      co_return Void{};
    }));
    CO_ASSERT_OK(co_await waitForHit("dentry", [&]() -> CoTryTask<void> {
      auto byName = co_await meta().stat(user(), root, Path("cached.txt"), false);
      CO_RETURN_ON_ERROR(byName);
      EXPECT_EQ(byName->id, id);
      co_return Void{};
    }));

    // A write through meta is visible to the very next cached stat.
    CO_ASSERT_OK(co_await meta().setPermission(user(), id, std::nullopt, false, {}, {}, meta::Permission(0600)));
    auto changed = co_await meta().stat(user(), id, std::nullopt, false);
    CO_ASSERT_OK(changed);
    EXPECT_EQ(changed->acl.perm, meta::Permission(0600));
    auto changedByName = co_await meta().stat(user(), root, Path("cached.txt"), false);
    CO_ASSERT_OK(changedByName);
    EXPECT_EQ(changedByName->acl.perm, meta::Permission(0600));

    // A negative entry is dropped by the create that fills it.
    CO_ASSERT_OK(co_await waitForHit("negative", [&]() -> CoTryTask<void> {
      auto absent = co_await meta().stat(user(), root, Path("later.txt"), false);
      if (absent) co_return makeError(MetaCode::kFoundBug, "missing name unexpectedly exists");
      if (absent.error().code() != MetaCode::kNotFound) co_return makeError(absent.error());
      co_return Void{};
    }));
    auto later =
        co_await meta().create(user(), root, Path("later.txt"), std::nullopt, meta::Permission(0644), O_RDONLY);
    CO_ASSERT_OK(later);
    auto laterStat = co_await meta().stat(user(), root, Path("later.txt"), false);
    CO_ASSERT_OK(laterStat);
    EXPECT_EQ(laterStat->id, later->id);

    // Removal: name and inode both read as gone, never as inconsistent.
    CO_ASSERT_OK(co_await meta().remove(user(), root, Path("cached.txt"), false));
    CO_ASSERT_ERROR(co_await meta().stat(user(), root, Path("cached.txt"), false), MetaCode::kNotFound);

    // The directory goes away: its shards retire to BYPASS and meta keeps
    // answering from FDB, including names it had cached.
    cluster_->stopMetaCacheDirectory();
    CO_ASSERT_OK(co_await waitShards(Control::Mode::Bypass, std::chrono::seconds(60)));
    auto afterStop = co_await meta().stat(user(), root, Path("later.txt"), false);
    CO_ASSERT_OK(afterStop);
    EXPECT_EQ(afterStop->id, later->id);
    CO_ASSERT_OK(co_await meta().setPermission(user(), later->id, std::nullopt, false, {}, {}, meta::Permission(0640)));
    auto afterWrite = co_await meta().stat(user(), later->id, std::nullopt, false);
    CO_ASSERT_OK(afterWrite);
    EXPECT_EQ(afterWrite->acl.perm, meta::Permission(0640));
  }());
}

TEST_F(TestMetaCacheIntegration, BatchStatHitsRdmaCacheAndObservesAnotherWriter) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const auto root = meta::InodeId::root();
    std::vector<meta::InodeId> ids;
    for (int i = 0; i < 20; ++i) {
      auto created = co_await meta().create(user(),
                                            root,
                                            Path(fmt::format("batch-{:02}", i)),
                                            std::nullopt,
                                            meta::Permission(0644),
                                            O_RDONLY);
      CO_ASSERT_OK(created);
      ids.push_back(created->id);
    }
    // Explicitly warm the inode that will be modified outside this Meta process.
    CO_ASSERT_OK(co_await waitForHit("inode", [&]() -> CoTryTask<void> {
      auto stat = co_await meta().stat(user(), ids[5], std::nullopt, false);
      CO_RETURN_ON_ERROR(stat);
      EXPECT_EQ(stat->acl.perm, meta::Permission(0644));
      co_return Void{};
    }));
    auto request = ids;
    request.push_back(ids[5]);
    request.push_back(meta::InodeId(UINT64_MAX));
    CO_ASSERT_OK(co_await waitForHit("inode", [&]() -> CoTryTask<void> {
      auto stats = co_await meta().batchStat(user(), request);
      CO_RETURN_ON_ERROR(stats);
      if (stats->size() != request.size()) co_return makeError(StatusCode::kDataCorruption);
      for (size_t i = 0; i + 1 < request.size(); ++i) {
        if (!(*stats)[i]) co_return makeError(MetaCode::kNotFound);
        EXPECT_EQ((*stats)[i]->id, request[i]);
        EXPECT_EQ((*stats)[i]->acl.perm, meta::Permission(0644));
        EXPECT_EQ((*stats)[i]->nlink, 1);
      }
      EXPECT_FALSE(stats->back());
      co_return Void{};
    }));

    CO_ASSERT_OK(co_await changeFromAnotherWriter(ids[5], meta::Permission(0600)));
    auto updated = co_await meta().batchStat(user(), request);
    CO_ASSERT_OK(updated);
    CO_ASSERT_EQ(updated->size(), request.size());
    CO_ASSERT_TRUE((*updated)[5]);
    CO_ASSERT_TRUE((*updated)[20]);
    EXPECT_EQ((*updated)[5]->acl.perm, meta::Permission(0600));
    EXPECT_EQ((*updated)[20]->acl.perm, meta::Permission(0600));
    EXPECT_FALSE(updated->back());
    CO_ASSERT_OK(co_await meta().remove(user(), root, Path("batch-02"), false));
    CO_ASSERT_ERROR(co_await meta().stat(user(), root, Path("batch-02"), false), MetaCode::kNotFound);
    auto removed = co_await meta().batchStat(user(), {ids[2], ids[5], meta::InodeId(UINT64_MAX)});
    CO_ASSERT_OK(removed);
    CO_ASSERT_EQ(removed->size(), 3);
    // Unlink leaves an inode with nlink=0 until asynchronous GC removes it.
    // Both states are valid; the old cached nlink=1 is not.
    if ((*removed)[0]) EXPECT_EQ((*removed)[0]->nlink, 0);
    CO_ASSERT_TRUE((*removed)[1]);
    EXPECT_EQ((*removed)[1]->acl.perm, meta::Permission(0600));
    EXPECT_FALSE((*removed)[2]);
  }());
}

TEST_F(TestMetaCacheIntegration, ListPagesHitRdmaCacheAndInvalidateAfterChanges) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto createdDir =
        co_await meta().mkdirs(user(), meta::InodeId::root(), Path("pages"), meta::Permission(0755), false);
    CO_ASSERT_OK(createdDir);
    const auto dir = createdDir->id;
    std::vector<String> expected;
    std::vector<meta::InodeId> ids;
    for (int i = 0; i < 35; ++i) {
      auto name = fmt::format("file-{:02}", i);
      auto created = co_await meta().create(user(), dir, Path(name), std::nullopt, meta::Permission(0644), O_RDONLY);
      CO_ASSERT_OK(created);
      expected.push_back(name);
      ids.push_back(created->id);
    }
    CO_ASSERT_OK(co_await waitForHit("list", [&]() -> CoTryTask<void> {
      auto page = co_await listAll(dir, 100, true);
      CO_RETURN_ON_ERROR(page);
      EXPECT_EQ(meta::test::namesOf(*page), expected);
      EXPECT_EQ(page->inodes.size(), expected.size());
      co_return Void{};
    }));
    for (int32_t limit : {1, 7, 16}) {
      auto page = co_await listAll(dir, limit, true);
      CO_ASSERT_OK(page);
      EXPECT_EQ(meta::test::namesOf(*page), expected);
      CO_ASSERT_EQ(page->inodes.size(), ids.size());
      for (size_t i = 0; i < ids.size(); ++i) {
        EXPECT_EQ(page->inodes[i].id, ids[i]);
        EXPECT_EQ(page->inodes[i].acl.perm, meta::Permission(0644));
      }
    }
    auto eof = co_await meta().list(user(), dir, std::nullopt, expected.back(), 4, false);
    CO_ASSERT_OK(eof);
    EXPECT_TRUE(eof->entries.empty());
    EXPECT_FALSE(eof->more);
    CO_ASSERT_OK(co_await meta().create(user(), dir, Path("file-35"), std::nullopt, meta::Permission(0644), O_RDONLY));
    expected.push_back("file-35");
    CO_ASSERT_OK(co_await meta().remove(user(), dir, Path("file-00"), false));
    expected.erase(expected.begin());
    CO_ASSERT_OK(co_await changeFromAnotherWriter(ids[8], meta::Permission(0600)));
    auto changed = co_await listAll(dir, 5, true);
    CO_ASSERT_OK(changed);
    EXPECT_EQ(meta::test::namesOf(*changed), expected);
    CO_ASSERT_EQ(changed->inodes.size(), expected.size());
    EXPECT_EQ(changed->inodes[7].id, ids[8]);
    EXPECT_EQ(changed->inodes[7].acl.perm, meta::Permission(0600));
    auto noStatus = co_await listAll(dir, 9, false);
    CO_ASSERT_OK(noStatus);
    EXPECT_EQ(meta::test::namesOf(*noStatus), expected);
    EXPECT_TRUE(noStatus->inodes.empty());
  }());
}

}  // namespace
}  // namespace hf3fs::testing
