#include <atomic>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Sleep.h>
#include <functional>

#include "client/storage/StorageClientImpl.h"
#include "common/utils/RequestInfo.h"
#include "common/utils/SemaphoreGuard.h"
#include "fbs/meta/FileOperation.h"
#include "fbs/meta/Utils.h"
#include "meta/components/FileHelper.h"
#include "tests/FakeMgmtdClient.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::meta::server {
namespace {

class CancelFlag : public hf3fs::RequestInfo {
 public:
  std::string describe() const override { return "test cancellation"; }
  bool canceled() const override { return cancel.load(); }
  std::atomic_bool cancel = false;
};

class ObservedStorageClient : public storage::client::StorageClientImpl {
 public:
  ObservedStorageClient(const Config &config, client::ICommonMgmtdClient &mgmtd)
      : StorageClientImpl(ClientId::random(), config, mgmtd) {
    setCurrentRoutingInfo(mgmtd.getRoutingInfo());
  }

  Semaphore &queue(size_t level) {
    if (level == 0) return queryConcurrencyLimit_.getUserCallSemaphore();
    if (level == 1) return queryConcurrencyLimit_.getPerServerSemaphore(storage::NodeId(10000));
    return queryConcurrencyLimit_.getConcurrencySemaphore();
  }

  CoTryTask<void> queryLastChunk(std::span<storage::client::QueryLastChunkOp> ops,
                                 const flat::UserInfo &user,
                                 const storage::client::ReadOptions &options,
                                 std::vector<storage::client::QueryLastChunkOp *> *failed) override {
    inspect();
    co_await beforeResponse();
    if (mockResponses) {
      for (auto &op : ops) op.setResult(storage::QueryLastChunkResult(Void{}, {}, 0, 0, 0, false));
      co_return Void{};
    }
    co_return co_await StorageClientImpl::queryLastChunk(ops, user, options, failed);
  }

  CoTryTask<void> listChunks(std::span<storage::client::ListChunksOp> ops,
                             const flat::UserInfo &user,
                             const storage::client::ReadOptions &options,
                             std::vector<storage::client::ListChunksOp *> *failed) override {
    inspect();
    co_await beforeResponse();
    if (mockResponses) {
      for (auto &op : ops) op.setResult(storage::ListChunksResult(Void{}, {}, false));
      co_return Void{};
    }
    co_return co_await StorageClientImpl::listChunks(ops, user, options, failed);
  }

  std::function<void()> inspect = [] {};
  std::function<CoTask<void>()> beforeResponse = []() -> CoTask<void> { co_return; };
  bool mockResponses = false;
};

class TestFileHelperRequestInfo : public ::testing::Test {
 protected:
  void SetUp() override {
    config_.set_operation_timeout(1_s);
    config_.set_query_length_concurrency(1);
    storageConfig_.retry().set_init_wait_time(10_ms);
    storageConfig_.retry().set_max_wait_time(10_ms);
    storageConfig_.retry().set_max_retry_time(5_s);
    storageConfig_.traffic_control().query().set_max_concurrent_user_calls(1);
    storageConfig_.traffic_control().query().set_max_concurrent_requests_per_server(1);
    storageConfig_.traffic_control().query().set_max_concurrent_requests(1);
    mgmtd_ = tests::FakeMgmtdClient::create({{flat::ChainTableId(1), 1, 1}});
    auto routing = mgmtd_->cloneRoutingInfo();
    for (auto &[id, target] : routing->raw()->targets) {
      target.nodeId = flat::NodeId(10000);
      target.publicState = flat::PublicTargetState::SERVING;
    }
    // No network is started. Reaching address selection instead of cancellation
    // returns kNoRDMAInterface, so cancellation must happen in the pre-RPC check.
    routing->raw()->nodes.at(flat::NodeId(10000)).app.serviceGroups.clear();
    mgmtd_->setRoutingInfo(routing);
    storage_ = std::make_shared<ObservedStorageClient>(storageConfig_, *mgmtd_);
    helper_ = std::make_unique<FileHelper>(config_, mgmtd_, storage_);
    auto layout = Layout::newChainList(ChainTableId(1), ChainTableVersion(1), 128_KB, {1});
    file_ = Inode::newFile(InodeId(0x10000), {}, layout, UtcClock::now());
    directory_ = Inode::newDirectory(InodeId(0x20000), InodeId::root(), "blobs", {}, layout, UtcClock::now());
    directory_.asDirectory().blobDir.emplace();
  }

  CoTryTask<void> query(bool blobDirectory) {
    if (blobDirectory) {
      CO_RETURN_ON_ERROR(co_await helper_->containsAnyBlob({}, directory_));
    } else {
      CO_RETURN_ON_ERROR(co_await helper_->queryLength({}, file_));
    }
    co_return Void{};
  }

  Config config_;
  storage::client::StorageClient::Config storageConfig_;
  std::shared_ptr<tests::FakeMgmtdClient> mgmtd_;
  std::shared_ptr<ObservedStorageClient> storage_;
  std::unique_ptr<FileHelper> helper_;
  Inode file_;
  Inode directory_;
};

TEST_F(TestFileHelperRequestInfo, ExpiredQueriesAreCanceledAfterAdmission) {
  for (bool blobDirectory : {false, true}) {
    for (size_t level = 0; level < 3; ++level) {
      SCOPED_TRACE(fmt::format("blobDirectory={}, queue={}", blobDirectory, level));
      SemaphoreGuard held(storage_->queue(level));
      ASSERT_TRUE(held.tryWait());
      folly::coro::Baton entered;
      std::atomic_bool completed = false;
      storage_->inspect = [&] {
        entered.post();
        auto info = hf3fs::RequestInfo::get();
        ASSERT_NE(info, nullptr);
        EXPECT_FALSE(info->canceled());
      };
      folly::coro::blockingWait([&]() -> CoTask<void> {
        auto original = hf3fs::RequestInfo::get();
        auto runQuery = [&]() -> CoTryTask<void> {
          auto result = co_await query(blobDirectory);
          completed = true;
          co_return result;
        };
        auto releaseQueue = [&]() -> CoTask<void> {
          co_await entered;
          co_await folly::coro::sleep(config_.operation_timeout() + 10_ms);
          EXPECT_FALSE(completed.load());  // Expiry alone does not interrupt admission.
          held.release();
        };
        auto [result, ignored] = co_await folly::coro::collectAll(runQuery(), releaseQueue());
        CO_ASSERT_ERROR(result, StorageClientCode::kRequestCanceled);
        EXPECT_TRUE(ErrorHandling::retryable(result.error()));
        EXPECT_EQ(hf3fs::RequestInfo::get(), original);
      }());
      EXPECT_TRUE(storage_->queue(level).try_wait());
      storage_->queue(level).signal();
    }
  }
}

TEST_F(TestFileHelperRequestInfo, PreservesParentCancellationAndRestoresContext) {
  storage_->mockResponses = true;
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto flag = std::make_unique<CancelFlag>();
    auto parent = flag.get();
    folly::ShallowCopyRequestContextScopeGuard guard(hf3fs::RequestInfo::token(), std::move(flag));
    storage_->inspect = [&] {
      auto info = hf3fs::RequestInfo::get();
      ASSERT_NE(info, nullptr);
      EXPECT_NE(info, parent);
      EXPECT_FALSE(info->canceled());
      parent->cancel = true;
      EXPECT_TRUE(info->canceled());
    };
    for (bool blobDirectory : {false, true}) {
      parent->cancel = false;
      CO_ASSERT_OK(co_await query(blobDirectory));
      EXPECT_EQ(hf3fs::RequestInfo::get(), parent);
    }
  }());
}

TEST_F(TestFileHelperRequestInfo, ZeroTimeoutPreservesExistingContext) {
  config_.set_operation_timeout(0_s);
  storage_->mockResponses = true;
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto flag = std::make_unique<CancelFlag>();
    auto parent = flag.get();
    folly::ShallowCopyRequestContextScopeGuard guard(hf3fs::RequestInfo::token(), std::move(flag));
    storage_->inspect = [&] { EXPECT_EQ(hf3fs::RequestInfo::get(), parent); };
    for (bool blobDirectory : {false, true}) {
      CO_ASSERT_OK(co_await query(blobDirectory));
      EXPECT_EQ(hf3fs::RequestInfo::get(), parent);
    }
  }());
}

TEST_F(TestFileHelperRequestInfo, LengthQueueTimesOutWithoutEnteringStorage) {
  config_.set_query_length_queue_timeout(30_ms);
  storage_->mockResponses = true;
  folly::coro::Baton entered, release;
  size_t calls = 0;
  storage_->beforeResponse = [&]() -> CoTask<void> {
    if (++calls == 1) {
      entered.post();
      co_await release;
    }
  };
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto competingQuery = [&]() -> CoTask<void> {
      co_await entered;
      auto start = SteadyClock::now();
      auto result = co_await helper_->queryLength({}, file_);
      EXPECT_TRUE(result.hasError());
      if (result.hasError()) EXPECT_EQ(result.error().code(), MetaCode::kOperationTimeout);
      EXPECT_GE(SteadyClock::now() - start, 30_ms);
      EXPECT_EQ(calls, 1);
      release.post();
    };
    auto [result, ignored] = co_await folly::coro::collectAll(helper_->queryLength({}, file_), competingQuery());
    CO_ASSERT_OK(result);
    CO_ASSERT_OK(co_await helper_->queryLength({}, file_));
    EXPECT_EQ(calls, 2);  // Timed-out waiter did not consume or leak a permit.
  }());
}

TEST_F(TestFileHelperRequestInfo, LengthQueueResumesWhenQueryFinishes) {
  config_.set_query_length_queue_timeout(1_s);
  storage_->mockResponses = true;
  folly::coro::Baton entered, waiting;
  size_t calls = 0;
  storage_->beforeResponse = [&]() -> CoTask<void> {
    if (++calls == 1) {
      entered.post();
      co_await waiting;
      co_await folly::coro::sleep(30_ms);
      EXPECT_EQ(calls, 1);
    }
  };
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto competingQuery = [&]() -> CoTryTask<uint64_t> {
      co_await entered;
      waiting.post();
      co_return co_await helper_->queryLength({}, file_);
    };
    auto [first, second] = co_await folly::coro::collectAll(helper_->queryLength({}, file_), competingQuery());
    CO_ASSERT_OK(first);
    CO_ASSERT_OK(second);
    EXPECT_EQ(calls, 2);
  }());
}

TEST_F(TestFileHelperRequestInfo, QueuedLengthQueryGetsFreshOperationDeadline) {
  config_.set_operation_timeout(100_ms);
  config_.set_query_length_queue_timeout(1_s);
  storage_->mockResponses = true;
  folly::coro::Baton entered, waiting;
  size_t calls = 0;
  storage_->inspect = [&] {
    ++calls;
    auto info = hf3fs::RequestInfo::get();
    ASSERT_NE(info, nullptr);
    // In particular, the second query must not inherit an expired local deadline
    // merely because it waited longer than operation_timeout for admission.
    EXPECT_FALSE(info->canceled());
  };
  storage_->beforeResponse = [&]() -> CoTask<void> {
    if (calls == 1) {
      entered.post();
      co_await waiting;
      co_await folly::coro::sleep(150_ms);
    }
  };
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto second = [&]() -> CoTryTask<uint64_t> {
      co_await entered;
      waiting.post();
      auto start = SteadyClock::now();
      auto result = co_await helper_->queryLength({}, file_);
      EXPECT_GE(SteadyClock::now() - start, config_.operation_timeout());
      co_return result;
    };
    auto [firstResult, secondResult] = co_await folly::coro::collectAll(helper_->queryLength({}, file_), second());
    CO_ASSERT_OK(firstResult);
    CO_ASSERT_OK(secondResult);
    EXPECT_EQ(calls, 2);
  }());
}

TEST_F(TestFileHelperRequestInfo, HotUpdateGrowsAndShrinksActiveLengthQueries) {
  config_.set_query_length_queue_timeout(1_s);
  storage_->mockResponses = true;
  folly::coro::Baton firstEntered, secondEntered, releaseFirst, releaseSecond, firstFinished;
  size_t calls = 0;
  storage_->beforeResponse = [&]() -> CoTask<void> {
    auto call = ++calls;
    if (call == 1) {
      firstEntered.post();
      co_await releaseFirst;
    } else if (call == 2) {
      secondEntered.post();
      co_await releaseSecond;
    }
  };
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto first = [&]() -> CoTryTask<uint64_t> {
      auto result = co_await helper_->queryLength({}, file_);
      firstFinished.post();
      co_return result;
    };
    auto second = [&]() -> CoTryTask<uint64_t> {
      co_await firstEntered;
      co_return co_await helper_->queryLength({}, file_);
    };
    auto resize = [&]() -> CoTask<void> {
      co_await firstEntered;
      // Increase while the second request is queued; do not release the first.
      co_await folly::coro::sleep(5_ms);
      EXPECT_TRUE(config_.update(toml::parse("query_length_concurrency = 2"), true));
      co_await secondEntered;
      EXPECT_TRUE(
          config_.update(toml::parse("query_length_concurrency = 1\nquery_length_queue_timeout = \"30ms\""), true));
      auto timedOut = co_await helper_->queryLength({}, file_);
      EXPECT_TRUE(timedOut.hasError());
      if (timedOut.hasError()) EXPECT_EQ(timedOut.error().code(), MetaCode::kOperationTimeout);
      EXPECT_EQ(calls, 2);
      releaseFirst.post();
      co_await firstFinished;
      // Retire the first permit; the second query still occupies the new limit.
      timedOut = co_await helper_->queryLength({}, file_);
      EXPECT_TRUE(timedOut.hasError());
      if (timedOut.hasError()) EXPECT_EQ(timedOut.error().code(), MetaCode::kOperationTimeout);
      EXPECT_EQ(calls, 2);
      releaseSecond.post();
    };
    auto [a, b, ignored] = co_await folly::coro::collectAll(first(), second(), resize());
    CO_ASSERT_OK(a);
    CO_ASSERT_OK(b);
    CO_ASSERT_OK(co_await helper_->queryLength({}, file_));
    EXPECT_EQ(calls, 3);
    CO_ASSERT_OK(config_.update(toml::parse("query_length_concurrency = 8192"), true));
    CO_ASSERT_OK(co_await helper_->queryLength({}, file_));
    CO_ASSERT_OK(config_.update(toml::parse("query_length_concurrency = 1"), true));
    CO_ASSERT_OK(co_await helper_->queryLength({}, file_));
  }());
  helper_.reset();
  ASSERT_OK(config_.update(toml::parse("query_length_concurrency = 2"), true));
}

TEST_F(TestFileHelperRequestInfo, LengthQueryErrorsReleasePermit) {
  storage_->beforeResponse = []() -> CoTask<void> {
    throw std::runtime_error("mock storage failure");
    co_return;
  };
  EXPECT_THROW(folly::coro::blockingWait(helper_->queryLength({}, file_)), std::runtime_error);
  storage_->beforeResponse = []() -> CoTask<void> { co_return; };
  // With networking disabled this reaches storage but returns an error. Repeat to
  // check both exception unwinding and ordinary error returns release the permit.
  config_.set_query_length_queue_timeout(0_s);
  storage_->inspect = [] { EXPECT_NE(hf3fs::RequestInfo::get(), nullptr); };
  for (int i = 0; i < 2; ++i) {
    auto result = folly::coro::blockingWait(helper_->queryLength({}, file_));
    ASSERT_TRUE(result.hasError());
    EXPECT_NE(result.error().code(), MetaCode::kOperationTimeout);
  }
}

TEST_F(TestFileHelperRequestInfo, SharedFileOperationDoesNotInstallDeadline) {
  storage_->mockResponses = true;
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto original = hf3fs::RequestInfo::get();
    storage_->inspect = [&] { EXPECT_EQ(hf3fs::RequestInfo::get(), original); };
    flat::UserInfo user;
    FileOperation operation(*storage_, *mgmtd_->getRoutingInfo()->raw(), user, file_);
    CO_ASSERT_OK(co_await operation.queryChunks(false, false));
    EXPECT_EQ(hf3fs::RequestInfo::get(), original);
  }());
}

}  // namespace
}  // namespace hf3fs::meta::server
