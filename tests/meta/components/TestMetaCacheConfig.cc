#include <atomic>
#include <chrono>
#include <folly/experimental/coro/SharedPromise.h>
#include <gtest/gtest.h>
#include <memory>
#include <thread>

#include "meta/service/MetaServer.h"
#include "tests/GtestHelpers.h"
#include "tests/meta/CacheConfig.h"
#include "tests/meta_cache_directory/common/MemoryDirectory.h"

namespace hf3fs::meta::server {

// Exercise the production binding without starting network services or a
// cluster. The same server shutdown path still removes and drains its worker.
class MetaCacheConfigTestHelper {
 public:
  static Result<Void> start(MetaServer &server,
                            std::shared_ptr<MetaCache> cache,
                            std::shared_ptr<kv::IKVEngine> control,
                            CPUExecutorGroup &executor) {
    server.metaCache_ = std::move(cache);
    server.baseKvEngine_ = std::move(control);
    return server.startCacheRefresh(executor);
  }
  static void callInitialCallback(MetaServer &server) { server.cacheConfigGuard_->callCallback(); }
};

namespace {
struct RefreshState {
  folly::coro::SharedPromise<int64_t> version;
  std::atomic<size_t> reads{0}, transactions{0}, canceled{0};
  std::atomic<bool> engineDestroyed{false};
};

// A deliberately pending GRV, with the same cancellable promise primitive as
// the real FDB transaction. No data reads are needed to test the config worker.
class PendingVersionTransaction final : public kv::IReadOnlyTransaction {
 public:
  explicit PendingVersionTransaction(std::shared_ptr<RefreshState> state)
      : state_(std::move(state)) {
    ++state_->transactions;
  }
  ~PendingVersionTransaction() override {
    EXPECT_FALSE(state_->engineDestroyed.load());
    --state_->transactions;
  }
  void setReadVersion(int64_t) override {}
  CoTryTask<int64_t> getReadVersion() override {
    ++state_->reads;
    try {
      co_return co_await state_->version.getFuture();
    } catch (const folly::OperationCancelled &) {
      ++state_->canceled;
      throw;
    }
  }
  CoTryTask<std::optional<String>> snapshotGet(std::string_view) override {
    co_return makeError(StatusCode::kInvalidArg, "unexpected data read");
  }
  CoTryTask<GetRangeResult> snapshotGetRange(const KeySelector &, const KeySelector &, int32_t) override {
    co_return makeError(StatusCode::kInvalidArg, "unexpected range read");
  }
  CoTryTask<GetRangeResult> getRange(const KeySelector &begin, const KeySelector &end, int32_t limit) override {
    co_return co_await snapshotGetRange(begin, end, limit);
  }
  CoTryTask<void> cancel() override { co_return Void{}; }
  void reset() override {}

 private:
  std::shared_ptr<RefreshState> state_;
};

class PendingVersionEngine final : public kv::IKVEngine {
 public:
  explicit PendingVersionEngine(std::shared_ptr<RefreshState> state)
      : state_(std::move(state)) {}
  ~PendingVersionEngine() override { state_->engineDestroyed = true; }
  std::unique_ptr<kv::IReadOnlyTransaction> createReadonlyTransaction() override {
    return std::make_unique<PendingVersionTransaction>(state_);
  }
  std::unique_ptr<kv::IReadWriteTransaction> createReadWriteTransaction() override { return nullptr; }

 private:
  std::shared_ptr<RefreshState> state_;
};

class TestMetaCacheConfig : public ::testing::Test {
 protected:
  void SetUp() override {
    config.base().set_groups_length(0);
    config.meta().meta_cache().set_audit_sample_rate(0.0);
    cache = std::make_shared<MetaCache>(validator, TestCacheConfig(0, 1), control.get());
    server = std::make_unique<MetaServer>(config);
    ASSERT_OK(MetaCacheConfigTestHelper::start(*server, cache, control, executor));
    EXPECT_FALSE(cache->readReady());
  }
  void TearDown() override {
    if (server) server->stopAndJoin();
    server.reset();
  }
  Result<Void> enable(bool value) {
    return config.meta().meta_cache().update(toml::table{{"enable_read", value}}, true);
  }
  static bool waitUntil(auto &&condition) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!condition()) {
      if (std::chrono::steady_clock::now() >= deadline) return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
  }

  std::shared_ptr<RefreshState> state = std::make_shared<RefreshState>();
  std::shared_ptr<PendingVersionEngine> control = std::make_shared<PendingVersionEngine>(state);
  meta_cache_directory::ControlStore store{*control};
  meta_cache_directory::client::ControlView view{store};
  meta_cache_directory::test::MemoryDirectory directory;
  meta_cache_directory::client::Validator validator{directory, view};
  std::shared_ptr<MetaCache> cache;
  CPUExecutorGroup executor{1, "CacheConfigTest"};
  MetaServer::Config config;
  std::unique_ptr<MetaServer> server;
};

TEST_F(TestMetaCacheConfig, HotUpdateUsesBackgroundRefreshAndRepeatedEnableIsIdempotent) {
  ASSERT_OK(enable(true));
  EXPECT_FALSE(cache->readReady());
  ASSERT_TRUE(waitUntil([&] { return state->reads.load() == 1; }));
  EXPECT_FALSE(cache->readReady());  // The config update did not wait for GRV.
  state->version.setValue(42);
  ASSERT_TRUE(waitUntil([&] { return cache->readReady(); }));
  EXPECT_EQ(cache->readVersionFloor(), 42);

  ASSERT_OK(enable(true));
  EXPECT_TRUE(cache->readReady());
  // Let the actual periodic worker run again; identical config must not start
  // another transaction or make cached reads pending again.
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  EXPECT_EQ(state->reads.load(), 1);
  EXPECT_TRUE(cache->readReady());

  server->stopAndJoin();
  ASSERT_OK(enable(false));
  EXPECT_TRUE(cache->readReady());  // The stopped server detached its callback.
}

TEST_F(TestMetaCacheConfig, FillSwitchesAreHotUpdated) {
  // Benchmark mode needs no read permit, so only the switches decide below.
  server->stopAndJoin();
  server.reset();
  TestCacheConfig benchmark(0, 1);
  benchmark.set_unsafe_skip_validation_for_benchmark(true);
  cache = std::make_shared<MetaCache>(validator, benchmark, control.get());
  server = std::make_unique<MetaServer>(config);
  ASSERT_OK(MetaCacheConfigTestHelper::start(*server, cache, control, executor));
  ASSERT_OK(enable(true));
  ASSERT_TRUE(waitUntil([&] { return state->reads.load() == 1; }));
  state->version.setValue(42);
  ASSERT_TRUE(waitUntil([&] { return cache->readReady(); }));

  using Source = MetaCache::FillSource;
  const auto key = Inode::packKey(InodeId(1));
  auto &switches = config.meta().meta_cache();
  EXPECT_TRUE(cache->fills(Source::Read, key) && cache->fills(Source::Commit, key));
  ASSERT_OK(switches.update(toml::table{{"fill_on_read", false}}, true));
  EXPECT_TRUE(!cache->fills(Source::Read, key) && cache->fills(Source::Commit, key));
  ASSERT_OK(switches.update(toml::table{{"fill_on_read", true}, {"fill_on_commit", false}}, true));
  EXPECT_TRUE(cache->fills(Source::Read, key) && !cache->fills(Source::Commit, key));
}

TEST_F(TestMetaCacheConfig, StopCancelsPendingRefreshBeforeReleasingItsEngine) {
  std::weak_ptr<kv::IKVEngine> lifetime = control;
  control.reset();  // The server now keeps the borrowed dependency alive.
  ASSERT_OK(enable(true));
  ASSERT_TRUE(waitUntil([&] { return state->reads.load() == 1; }));
  EXPECT_EQ(state->transactions.load(), 1);
  server->stopAndJoin();  // The promise is deliberately never fulfilled.
  EXPECT_EQ(state->canceled.load(), 1);
  EXPECT_EQ(state->transactions.load(), 0);
  EXPECT_FALSE(cache->readReady());
  EXPECT_FALSE(lifetime.expired());
  EXPECT_FALSE(state->engineDestroyed.load());
  ASSERT_OK(enable(false));
  ASSERT_OK(enable(true));
  EXPECT_EQ(state->reads.load(), 1);
  server.reset();
  EXPECT_TRUE(lifetime.expired());
  EXPECT_TRUE(state->engineDestroyed.load());
}

TEST_F(TestMetaCacheConfig, InitialCallbackAndHotUpdatesCanRunConcurrently) {
  state->version.setValue(42);
  std::atomic<bool> valid{true};
  std::jthread initial([&] {
    for (size_t i = 0; i < 5000; ++i) MetaCacheConfigTestHelper::callInitialCallback(*server);
  });
  std::jthread updates([&] {
    for (size_t i = 0; i < 1000; ++i) {
      if (!enable(false) || !enable(true)) valid = false;
    }
  });
  initial.join();
  updates.join();
  EXPECT_TRUE(valid.load());
  EXPECT_TRUE(config.meta().meta_cache().enable_read());
  ASSERT_TRUE(waitUntil([&] { return cache->readReady(); }));
  EXPECT_EQ(cache->readVersionFloor(), 42);
}

}  // namespace
}  // namespace hf3fs::meta::server
