#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Sleep.h>

#include "meta/base/Config.h"
#include "meta/components/Forward.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::meta::server {

class TestForwardConcurrency : public ::testing::Test {
 protected:
  void SetUp() override {
    config_.set_max_concurrent_requests(2);
    config_.set_queue_timeout(30_ms);
    forward_ = std::make_unique<Forward>(config_, flat::NodeId(1), std::ref(clients_), nullptr);
  }

  Semaphore &semaphore() { return forward_->semaphore_; }

  CoTryTask<SyncRsp> forwardSync() {
    co_return co_await forward_->forward<SyncReq, SyncRsp>(flat::NodeId(2), SyncReq{});
  }

  Forward::Config config_;
  std::map<flat::NodeId, serde::ClientMockContext> clients_;
  std::unique_ptr<Forward> forward_;
};

TEST_F(TestForwardConcurrency, Defaults) {
  Config config;
  EXPECT_EQ(config.query_length_concurrency(), 2048);
  EXPECT_EQ(config.query_tail_concurrency(), 2048);
  EXPECT_EQ(config.query_length_queue_timeout(), 1_s);
  EXPECT_EQ(config.forward().max_concurrent_requests(), 2048);
  EXPECT_EQ(config.forward().queue_timeout(), 1_s);
}

TEST_F(TestForwardConcurrency, SaturationTimesOutAcrossMethodsAndDoesNotLeak) {
  SemaphoreGuard first(semaphore()), second(semaphore());
  ASSERT_TRUE(first.tryWait());
  ASSERT_TRUE(second.tryWait());
  auto start = SteadyClock::now();
  ASSERT_ERROR(folly::coro::blockingWait(forwardSync()), MetaCode::kForwardTimeout);
  EXPECT_GE(SteadyClock::now() - start, 30_ms);
  ASSERT_ERROR((folly::coro::blockingWait(forward_->forward<CloseReq, CloseRsp>(flat::NodeId(3), CloseReq{}))),
               MetaCode::kForwardTimeout);
  first.release();
  // Missing mock destination proves admission succeeded. Errors must release the
  // only available permit so the next request can also reach destination lookup.
  for (int i = 0; i < 2; ++i) {
    ASSERT_ERROR(folly::coro::blockingWait(forwardSync()), MetaCode::kForwardFailed);
  }
  second.release();
  EXPECT_TRUE(first.tryWait());
  EXPECT_TRUE(second.tryWait());
  EXPECT_FALSE(semaphore().try_wait());
}

TEST_F(TestForwardConcurrency, QueuedRequestResumesAfterRelease) {
  config_.set_queue_timeout(1_s);
  SemaphoreGuard first(semaphore()), second(semaphore());
  ASSERT_TRUE(first.tryWait());
  ASSERT_TRUE(second.tryWait());
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto release = [&]() -> CoTask<void> {
      co_await folly::coro::sleep(30_ms);
      first.release();
    };
    auto [result, ignored] = co_await folly::coro::collectAll(forwardSync(), release());
    CO_ASSERT_ERROR(result, MetaCode::kForwardFailed);
  }());
  EXPECT_TRUE(first.tryWait());
}

TEST_F(TestForwardConcurrency, InvalidForwardDoesNotWaitForPermit) {
  SemaphoreGuard first(semaphore()), second(semaphore());
  ASSERT_TRUE(first.tryWait());
  ASSERT_TRUE(second.tryWait());
  SyncReq req;
  req.forward = flat::NodeId(3);
  ASSERT_ERROR((folly::coro::blockingWait(forward_->forward<SyncReq, SyncRsp>(flat::NodeId(2), std::move(req)))),
               MetaCode::kForwardFailed);
}

TEST_F(TestForwardConcurrency, HotUpdateResizesHeldPermitsWithoutLeaks) {
  SemaphoreGuard first(semaphore()), second(semaphore());
  ASSERT_TRUE(first.tryWait());
  ASSERT_TRUE(second.tryWait());
  ASSERT_OK(config_.update(toml::parse("max_concurrent_requests = 1"), true));
  EXPECT_EQ(semaphore().getUsableTokens(), 1);
  EXPECT_EQ(semaphore().getDeficit(), 1);
  ASSERT_ERROR(folly::coro::blockingWait(forwardSync()), MetaCode::kForwardTimeout);

  // Grow beyond the initial capacity while shrink debt is outstanding.
  ASSERT_OK(config_.update(toml::parse("max_concurrent_requests = 4"), true));
  EXPECT_EQ(semaphore().getDeficit(), 0);
  SemaphoreGuard third(semaphore()), fourth(semaphore());
  ASSERT_TRUE(third.tryWait());
  ASSERT_TRUE(fourth.tryWait());
  EXPECT_FALSE(semaphore().try_wait());

  ASSERT_OK(config_.update(toml::parse("max_concurrent_requests = 1"), true));
  EXPECT_EQ(semaphore().getDeficit(), 3);
  first.release();
  second.release();
  third.release();
  EXPECT_EQ(semaphore().getDeficit(), 0);
  ASSERT_ERROR(folly::coro::blockingWait(forwardSync()), MetaCode::kForwardTimeout);
  fourth.release();
  EXPECT_TRUE(first.tryWait());
  EXPECT_FALSE(semaphore().try_wait());
  first.release();

  // Repeated updates and timeouts must neither lose nor create permits.
  for (int i = 0; i < 20; ++i) {
    ASSERT_OK(config_.update(toml::parse("max_concurrent_requests = 4"), true));
    ASSERT_OK(config_.update(toml::parse("max_concurrent_requests = 1"), true));
    ASSERT_ERROR(folly::coro::blockingWait(forwardSync()), MetaCode::kForwardFailed);
  }
  EXPECT_EQ(semaphore().getDeficit(), 0);
  EXPECT_TRUE(first.tryWait());
  EXPECT_FALSE(semaphore().try_wait());
}

TEST_F(TestForwardConcurrency, HotUpdateGrowthWakesQueuedForward) {
  config_.set_queue_timeout(1_s);
  SemaphoreGuard first(semaphore()), second(semaphore());
  ASSERT_TRUE(first.tryWait());
  ASSERT_TRUE(second.tryWait());
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto grow = [&]() -> CoTask<void> {
      co_await folly::coro::sleep(30_ms);
      CO_ASSERT_OK(config_.update(toml::parse("max_concurrent_requests = 3"), true));
    };
    auto [result, ignored] = co_await folly::coro::collectAll(forwardSync(), grow());
    CO_ASSERT_ERROR(result, MetaCode::kForwardFailed);
  }());
  EXPECT_EQ(semaphore().getUsableTokens(), 3);
  SemaphoreGuard third(semaphore());
  EXPECT_TRUE(third.tryWait());
  EXPECT_FALSE(semaphore().try_wait());
}

TEST_F(TestForwardConcurrency, HotUpdateRejectsInvalidCapacityAndUnregistersCallback) {
  Config queryConfig;
  for (auto limit : {0, 8193}) {
    EXPECT_FALSE(config_.update(toml::parse(fmt::format("max_concurrent_requests = {}", limit)), true));
    EXPECT_FALSE(queryConfig.update(toml::parse(fmt::format("query_length_concurrency = {}", limit)), true));
  }
  EXPECT_EQ(semaphore().getUsableTokens(), 2);
  ASSERT_OK(config_.update(toml::parse("max_concurrent_requests = 8192"), true));
  EXPECT_EQ(semaphore().getUsableTokens(), 8192);
  size_t recovered = 0;
  while (semaphore().try_wait()) ++recovered;
  EXPECT_EQ(recovered, 8192);
  for (size_t i = 0; i < recovered; ++i) semaphore().signal();
  ASSERT_OK(config_.update(toml::parse("max_concurrent_requests = 1"), true));
  EXPECT_TRUE(semaphore().try_wait());
  EXPECT_FALSE(semaphore().try_wait());
  semaphore().signal();
  forward_.reset();
  ASSERT_OK(config_.update(toml::parse("max_concurrent_requests = 1"), true));
}

}  // namespace hf3fs::meta::server
