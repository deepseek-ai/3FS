#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>

#include "fdb/HybridKvEngine.h"
#include "fdb/HybridKvEngineConfig.h"

namespace hf3fs::kv {
namespace {
void checkMemKV(const std::shared_ptr<HybridKvEngine> &engine) {
  auto txn = engine->createReadWriteTransaction();
  ASSERT_TRUE(folly::coro::blockingWait(txn->set("key", "value")));
  ASSERT_TRUE(folly::coro::blockingWait(txn->commit()));
  auto read = engine->createReadonlyTransaction();
  auto result = folly::coro::blockingWait(read->get("key"));
  ASSERT_TRUE(result);
  ASSERT_TRUE(result->has_value());
  EXPECT_EQ(**result, "value");
}
}  // namespace

TEST(HybridKvEngine, BackendSelection) {
  // Check both top-level modes against every explicit backend selection.
  for (bool fallbackMemKV : {false, true}) {
    for (bool explicitMemKV : {false, true}) {
      for (bool explicitFdb : {false, true}) {
        SCOPED_TRACE(::testing::Message() << fallbackMemKV << "," << explicitMemKV << "," << explicitFdb);
        HybridKvEngineConfig config;
        fdb::FDBConfig fallback;
        fallback.set_clusterFile("fallback.cluster");
        config.set_use_memkv(explicitMemKV);
        if (explicitFdb) config.fdb().set_clusterFile("explicit.cluster");
        auto selected = HybridKvEngine::selectConfig(config, fallbackMemKV, fallback);
        if (explicitMemKV || explicitFdb) {
          EXPECT_TRUE(selected.fromKvEngine);
          EXPECT_EQ(selected.useMemKV, explicitMemKV);
          EXPECT_EQ(&selected.fdb, &config.fdb());
        } else {
          EXPECT_FALSE(selected.fromKvEngine);
          EXPECT_EQ(selected.useMemKV, fallbackMemKV);
          EXPECT_EQ(&selected.fdb, &fallback);
        }
      }
    }
  }
}

TEST(HybridKvEngine, TuningWithoutClusterFileFallsBack) {
  HybridKvEngineConfig config;
  fdb::FDBConfig fallback;
  fallback.set_clusterFile("fallback.cluster");
  fallback.set_casual_read_risky(false);
  // Reproduce MetaServer's customized default and an independently changed tuning parameter.
  config.fdb().set_casual_read_risky(true);
  config.fdb().set_location_cache_size(123);
  auto selected = HybridKvEngine::selectConfig(config, false, fallback);
  EXPECT_FALSE(selected.fromKvEngine);
  EXPECT_FALSE(selected.useMemKV);
  EXPECT_EQ(&selected.fdb, &fallback);
  EXPECT_FALSE(selected.fdb.casual_read_risky());
  checkMemKV(HybridKvEngine::from(config, true, fallback));
}

TEST(HybridKvEngine, ExplicitFdbDoesNotMergeFallbackSettings) {
  HybridKvEngineConfig config;
  fdb::FDBConfig fallback;
  fallback.set_casual_read_risky(true);
  fallback.set_trace_file("fallback-trace");
  config.fdb().set_clusterFile("explicit.cluster");
  config.fdb().set_casual_read_risky(false);
  auto selected = HybridKvEngine::selectConfig(config, true, fallback);
  EXPECT_FALSE(selected.useMemKV);
  EXPECT_EQ(&selected.fdb, &config.fdb());
  EXPECT_FALSE(selected.fdb.casual_read_risky());
  EXPECT_TRUE(selected.fdb.trace_file().empty());
}

TEST(HybridKvEngine, ExplicitMemKVOverridesFallbackFdb) {
  HybridKvEngineConfig config;
  fdb::FDBConfig fallback;
  fallback.set_clusterFile("unused.cluster");
  config.set_use_memkv(true);
  checkMemKV(HybridKvEngine::from(config, false, fallback));
}
}  // namespace hf3fs::kv
