#include <atomic>
#include <folly/experimental/coro/Sleep.h>

#include "common/net/Client.h"
#include "common/net/Server.h"
#include "common/utils/FaultInjection.h"
#include "meta/components/MetaCache.h"
#include "meta_cache_directory/client/Directory.h"
#include "meta_cache_directory/server/MetaCacheDirectoryService.h"
#include "tests/meta/CacheStack.h"
#include "tests/meta/MetaTestBase.h"
#include "tests/meta/MonitorSamples.h"
#include "tests/meta_cache_directory/common/RdmaTestHelpers.h"
#include "tests/meta_cache_directory/common/ShardMemory.h"

namespace hf3fs::meta::server {
namespace {
namespace cache = meta_cache_directory;

struct ReadMetrics {
  std::map<String, int64_t> hits;
  int64_t rdmaBytes = 0;
};

// Phase-local delta of validated hits per kind and of one-sided RDMA bytes.
ReadMetrics collectReads() {
  const CollectedSamples samples;
  return {samples.cacheHits(), samples.sum("common.ib.rdma_read_bytes")};
}
}  // namespace

struct MetaTestBase<RealCacheFDB>::CacheContext {
  cache::test::RdmaTestEnvironment rdma;
  net::Server::Config serverConfig;
  net::Client::Config clientConfig;
  std::shared_ptr<IKVEngine> base;
  std::unique_ptr<net::Server> server;
  std::unique_ptr<net::Client> rpc;
  std::unique_ptr<cache::client::RpcDirectory> directory;
  std::shared_ptr<cache::server::DirectoryShard> table;
  std::vector<cache::ShardDescriptor> descriptors;
  CacheStack stack;

  // The server half: one directory node serving every shard over real RPC and
  // RDMA, then the client stack over it.
  Result<Void> start(std::shared_ptr<IKVEngine> engine) {
    base = std::move(engine);
    RETURN_ON_ERROR(rdma.start());
    serverConfig = rdma.serverConfig();
    server = std::make_unique<net::Server>(serverConfig);
    RETURN_ON_ERROR(server->setup());
    const auto ids = cache::test::shardIds();
    auto created =
        cache::server::DirectoryShard::create(net::AddressList::from(server->groups().front()->addressList()), ids);
    RETURN_ON_ERROR(created);
    table = std::move(*created);
    cache::server::MetaCacheDirectoryService::ShardMap shards;
    for (auto id : ids) {
      shards.emplace(id, table);
      descriptors.push_back(table->descriptor(id));
    }
    RETURN_ON_ERROR(
        server->addSerdeService(std::make_unique<cache::server::MetaCacheDirectoryService>(std::move(shards)), true));
    RETURN_ON_ERROR(server->start());
    rpc = std::make_unique<net::Client>(clientConfig);
    RETURN_ON_ERROR(rpc->start());
    directory = std::make_unique<cache::client::RpcDirectory>(*rpc);
    RETURN_ON_ERROR(stack.start(*base, *directory, descriptors, 32, "real_cache_test"));
    return Void{};
  }

  CoTryTask<void> recover() {
    // This fixture has no ShardLifecycle workers. Run the server's real fence
    // recovery before warming instead, with no age delay for test registrations.
    for (const auto &descriptor : descriptors)
      CO_RETURN_ON_ERROR(co_await table->recover(*stack.store, descriptor.shard, 0_s, 10_s, 1024));
    co_return Void{};
  }

  ~CacheContext() {
    stack.stop();
    // Drain the client before shutting down the service and its registered table.
    if (rpc) rpc->stopAndJoin();
    if (server) server->stopAndJoin();
  }
};

MetaTestBase<RealCacheFDB>::MetaTestBase() = default;
MetaTestBase<RealCacheFDB>::~MetaTestBase() = default;

void MetaTestBase<RealCacheFDB>::SetUp() {
  KvTestBase<fdb::DB>::SetUp();
  if (HasFatalFailure() || IsSkipped()) return;
  context_ = std::make_unique<CacheContext>();
  // Real RDMA is required here, not optional: a missing NIC is a failure.
  ASSERT_OK(context_->start(engine_));
  // Direct test transactions must register writes too; otherwise they could
  // silently bypass the protocol while changing values already in the cache.
  engine_ = std::make_shared<CacheAwareKVEngine>(engine_, *context_->stack.writer, *context_->stack.metaCache);
}

void MetaTestBase<RealCacheFDB>::TearDown() {
  engine_.reset();
  context_.reset();
  KvTestBase<fdb::DB>::TearDown();
}

MockCluster MetaTestBase<RealCacheFDB>::createMockCluster() { return createMockCluster(defaultConfig_); }

MockCluster MetaTestBase<RealCacheFDB>::createMockCluster(MockCluster::Config &config) {
  config.mock_meta().meta_cache().set_enable_read(true);
  auto cluster = MockCluster::create(engine_, config, context_->stack.metaCache);
  // Every real-cache case must demonstrate a validated hit, even when the
  // operation under test only writes. This does not replace warming the actual
  // objects before mutation in invalidation tests.
  auto ready = folly::coro::blockingWait(warmCache(cluster.meta().getOperator(), InodeId::root()));
  EXPECT_TRUE(ready) << ready.error().describe();
  return cluster;
}

CoTryTask<void> MetaTestBase<RealCacheFDB>::warmCache(MetaOperator &meta, const PathAt &at) {
  // Preconditions must not consume faults intended for the operation under test.
  FAULT_INJECTION_SET(0, 0);
  CO_RETURN_ON_ERROR(co_await context_->recover());
  collectReads();
  const auto deadline = SteadyClock::now() + std::chrono::seconds(10);
  do {
    auto result = co_await meta.stat({SUPER_USER, at, AtFlags(AT_SYMLINK_NOFOLLOW)});
    if (!result && result.error().code() != MetaCode::kNotFound) co_return makeError(result.error());
    auto delta = collectReads();
    // Require the requested entry itself, not just its cached parent inode.
    const bool hit =
        !result ? delta.hits["negative"] > 0 : delta.hits["inode"] > 0 && (!at.path || delta.hits["dentry"] > 0);
    if (hit && delta.rdmaBytes > 0) co_return Void{};
    co_await folly::coro::sleep(std::chrono::milliseconds(10));
  } while (SteadyClock::now() < deadline);
  co_return makeError(RPCCode::kTimeout, "Expected a real Meta cache hit and RDMA validation");
}

CoTryTask<void> MetaTestBase<RealCacheFDB>::warmList(MetaOperator &meta, InodeId parent) {
  FAULT_INJECTION_SET(0, 0);
  CO_RETURN_ON_ERROR(co_await context_->recover());
  collectReads();
  const auto deadline = SteadyClock::now() + std::chrono::seconds(10);
  do {
    auto result = co_await meta.list({SUPER_USER, parent, "", 256, false});
    CO_RETURN_ON_ERROR(result);
    auto delta = collectReads();
    if (delta.hits["list"] > 0 && delta.rdmaBytes > 0) co_return Void{};
    co_await folly::coro::sleep(std::chrono::milliseconds(10));
  } while (SteadyClock::now() < deadline);
  co_return makeError(RPCCode::kTimeout, "Expected a real list cache hit and RDMA validation");
}

class TestRealCacheRecovery : public MetaTestBase<RealCacheFDB> {
 protected:
  CoTask<void> checkWarmup(bool list) {
    auto cluster = createMockCluster();
    auto &meta = cluster.meta().getOperator();
    std::vector<cache::Dependency> dependencies{cache::Dependency::point(Inode::packKey(InodeId::root())),
                                                MetaKeyPolicy::listing(InodeId::root())};
    // The fixture shares one table across all logical shards. Recovery must
    // scan each shard, not just the shard used by the subsequent cache lookup.
    for (uint32_t shard = 0; shard < cache::Layout::shardCount(); ++shard)
      dependencies.push_back(cache::inShard(cache::Dependency::point("unknown-commit"), shard));
    auto transaction = context_->base->createReadWriteTransaction();
    CO_ASSERT_OK(co_await transaction->set("unittest.real-cache-recovery", "committed"));
    auto attempt = co_await context_->stack.writer->prepare(*transaction, dependencies);
    CO_ASSERT_OK(attempt);
    CO_ASSERT_TRUE(attempt->permitsValid());
    CO_ASSERT_OK(co_await transaction->commit());
    auto version = transaction->getCommittedVersionResult();
    CO_ASSERT_OK(version);
    // Lose the reply after a real commit, deterministically. The Writer must
    // leave every registration locked for server recovery.
    const auto outcome = co_await context_->stack.writer->complete(std::move(*attempt),
                                                                   *transaction,
                                                                   makeError(TransactionCode::kMaybeCommitted));
    CO_ASSERT_EQ(outcome, cache::CommitOutcome::Unknown);
    const auto buckets = cache::Dependency::buckets(dependencies);
    auto word = [&](uint64_t bucket) {
      return std::atomic_ref<uint64_t>(context_->table->words()[cache::Layout::localBucket(bucket)]).load();
    };
    for (auto bucket : buckets) CO_ASSERT_EQ(word(bucket), cache::kLocked);

    if (list) {
      CO_ASSERT_OK(co_await warmList(meta, InodeId::root()));
    } else {
      CO_ASSERT_OK(co_await warmCache(meta, InodeId::root()));
    }
    for (auto bucket : buckets) {
      CO_ASSERT_NE(word(bucket), cache::kLocked);
      CO_ASSERT_GE(word(bucket), uint64_t(*version));
    }
  }
};

TEST_F(TestRealCacheRecovery, PointWarmupRecoversUnknownCommitOnEveryShard) {
  folly::coro::blockingWait(checkWarmup(false));
}

TEST_F(TestRealCacheRecovery, ListWarmupRecoversUnknownCommitOnEveryShard) {
  folly::coro::blockingWait(checkWarmup(true));
}

}  // namespace hf3fs::meta::server
