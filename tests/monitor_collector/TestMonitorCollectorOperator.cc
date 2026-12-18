#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <folly/experimental/coro/BlockingWait.h>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include "monitor_collector/service/MonitorCollectorOperator.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::monitor {
namespace {

using namespace std::chrono_literals;

struct RecordingState {
  std::mutex mutex;
  std::condition_variable cv;
  std::vector<std::vector<Sample>> commits;
  size_t active = 0;
  size_t peakActive = 0;
  size_t initialized = 0;
  bool blocked = false;
  bool injectFailures = false;
  bool correctThread = true;

  bool waitForCommits(size_t count, std::chrono::milliseconds timeout = 2s) {
    std::unique_lock lock(mutex);
    return cv.wait_for(lock, timeout, [&] { return commits.size() >= count; });
  }

  void release() {
    std::lock_guard lock(mutex);
    blocked = false;
    cv.notify_all();
  }
};

class RecordingReporter : public Reporter {
 public:
  explicit RecordingReporter(std::shared_ptr<RecordingState> state)
      : state_(std::move(state)),
        owner_(std::this_thread::get_id()) {}

  Result<Void> init() override {
    std::lock_guard lock(state_->mutex);
    state_->correctThread &= owner_ == std::this_thread::get_id();
    ++state_->initialized;
    return Void{};
  }

  Result<Void> commit(const std::vector<Sample> &samples) override {
    std::unique_lock lock(state_->mutex);
    state_->correctThread &= owner_ == std::this_thread::get_id();
    ++state_->active;
    state_->peakActive = std::max(state_->peakActive, state_->active);
    state_->commits.push_back(samples);
    state_->cv.notify_all();
    state_->cv.wait(lock, [&] { return !state_->blocked; });
    --state_->active;
    if (state_->injectFailures) {
      if (state_->commits.size() == 1) return makeError(StatusCode::kInvalidArg, "injected commit failure");
      if (state_->commits.size() == 2) throw std::runtime_error("injected commit exception");
      if (state_->commits.size() == 3) throw error_t{1};
    }
    return Void{};
  }

 private:
  std::shared_ptr<RecordingState> state_;
  std::thread::id owner_;
};

struct ReleaseOnExit {
  std::shared_ptr<RecordingState> state;
  ~ReleaseOnExit() { state->release(); }
};

auto reporterFactory(const std::shared_ptr<RecordingState> &state) {
  return [state] { return std::make_unique<RecordingReporter>(state); };
}

void configure(MonitorCollectorService::Config &config) {
  config.set_conn_threads(1);
  config.set_queue_capacity(32);
  config.set_batch_rows(4);
  config.set_batch_bytes(16_MB);
  config.set_batch_wait(5_s);
  config.set_batch_queue_capacity(2);
}

Sample number(int64_t value, std::string name = "counter") {
  Sample sample;
  sample.name = std::move(name);
  sample.timestamp = UtcTime::fromMicroseconds(1'700'000'000'000'123 + value * 1'000'000);
  sample.value = value;
  sample.tags = {{TagKey::kHost, "host-a"}, {TagKey::kInstance, "instance-a"}};
  return sample;
}

Sample distribution(int64_t value) {
  auto sample = number(value, "distribution");
  Distribution dist;
  dist.cnt = value;
  dist.sum = value * 3;
  dist.min = 1;
  dist.max = 5;
  dist.p50 = 2;
  dist.p90 = 3;
  dist.p95 = 4;
  dist.p99 = 5;
  sample.value = dist;
  return sample;
}

std::vector<int64_t> committedNumbers(const RecordingState &state) {
  std::vector<int64_t> values;
  for (const auto &batch : state.commits) {
    for (const auto &sample : batch) values.push_back(sample.number());
  }
  std::sort(values.begin(), values.end());
  return values;
}

TEST(MonitorCollectorOperator, CombinesRowsFromSeparateRpcBatches) {
  MonitorCollectorService::Config config;
  configure(config);
  auto state = std::make_shared<RecordingState>();
  {
    MonitorCollectorOperator collector(config, reporterFactory(state));
    ASSERT_OK(folly::coro::blockingWait(collector.write({number(1), number(2)})));
    EXPECT_FALSE(state->waitForCommits(1, 30ms));
    ASSERT_OK(folly::coro::blockingWait(collector.write({number(3), number(4)})));
    ASSERT_TRUE(state->waitForCommits(1));
  }
  ASSERT_EQ(state->commits.size(), 1);
  ASSERT_EQ(state->commits.front().size(), 4);
  EXPECT_EQ(committedNumbers(*state), (std::vector<int64_t>{1, 2, 3, 4}));
  EXPECT_EQ(state->initialized, 1);
  EXPECT_TRUE(state->correctThread);
}

TEST(MonitorCollectorOperator, SplitsLargeRpcAtRowLimitAndDrainsRemainder) {
  MonitorCollectorService::Config config;
  configure(config);
  config.set_batch_rows(3);
  auto state = std::make_shared<RecordingState>();
  {
    MonitorCollectorOperator collector(config, reporterFactory(state));
    ASSERT_OK(folly::coro::blockingWait(
        collector.write({number(1), number(2), number(3), number(4), number(5), number(6), number(7)})));
    ASSERT_TRUE(state->waitForCommits(2));
  }
  ASSERT_EQ(state->commits.size(), 3);
  EXPECT_EQ(state->commits[0].size(), 3);
  EXPECT_EQ(state->commits[1].size(), 3);
  EXPECT_EQ(state->commits[2].size(), 1);
  EXPECT_EQ(committedNumbers(*state), (std::vector<int64_t>{1, 2, 3, 4, 5, 6, 7}));
}

TEST(MonitorCollectorOperator, FlushesSparseTrafficAtDeadline) {
  MonitorCollectorService::Config config;
  configure(config);
  config.set_batch_wait(50_ms);
  auto state = std::make_shared<RecordingState>();
  {
    MonitorCollectorOperator collector(config, reporterFactory(state));
    ASSERT_OK(folly::coro::blockingWait(collector.write({number(1)})));
    ASSERT_TRUE(state->waitForCommits(1));
  }
  ASSERT_EQ(state->commits.size(), 1);
  EXPECT_EQ(state->commits.front().size(), 1);
}

TEST(MonitorCollectorOperator, LaterArrivalsDoNotResetOldestDeadline) {
  MonitorCollectorService::Config config;
  configure(config);
  config.set_batch_rows(10000);
  config.set_batch_wait(200_ms);
  auto state = std::make_shared<RecordingState>();
  std::atomic<int64_t> accepted = 0;
  {
    MonitorCollectorOperator collector(config, reporterFactory(state));
    std::jthread producer([&](std::stop_token stop) {
      while (!stop.stop_requested()) {
        auto result = folly::coro::blockingWait(collector.write({number(accepted.load())}));
        if (!result) return;
        ++accepted;
        std::this_thread::sleep_for(10ms);
      }
    });
    EXPECT_TRUE(state->waitForCommits(1, 800ms));
    producer.request_stop();
    producer.join();
  }
  auto values = committedNumbers(*state);
  ASSERT_EQ(values.size(), accepted.load());
  for (size_t i = 0; i < values.size(); ++i) EXPECT_EQ(values[i], i);
}

TEST(MonitorCollectorOperator, ByteLimitSplitsRpcAndAllowsOversizedSingleRow) {
  MonitorCollectorService::Config config;
  configure(config);
  config.set_batch_rows(100);
  config.set_batch_bytes(1_KB);
  auto state = std::make_shared<RecordingState>();
  {
    MonitorCollectorOperator collector(config, reporterFactory(state));
    ASSERT_OK(folly::coro::blockingWait(collector.write(
        {number(1, std::string(700, 'a')), number(2, std::string(700, 'b')), number(3, std::string(2048, 'c'))})));
  }
  ASSERT_EQ(state->commits.size(), 3);
  for (const auto &batch : state->commits) ASSERT_EQ(batch.size(), 1);
  EXPECT_EQ(committedNumbers(*state), (std::vector<int64_t>{1, 2, 3}));
  EXPECT_EQ(state->commits[2][0].name.size(), 2048);
}

TEST(MonitorCollectorOperator, BatchesTablesIndependentlyAndPreservesSamples) {
  MonitorCollectorService::Config config;
  configure(config);
  config.set_batch_rows(2);
  auto state = std::make_shared<RecordingState>();
  const auto counter1 = number(1);
  const auto counter2 = number(2);
  const auto dist1 = distribution(3);
  const auto dist2 = distribution(4);
  {
    MonitorCollectorOperator collector(config, reporterFactory(state));
    ASSERT_OK(folly::coro::blockingWait(collector.write({counter1, dist1})));
    ASSERT_OK(folly::coro::blockingWait(collector.write({counter2})));
    ASSERT_TRUE(state->waitForCommits(1));
    EXPECT_FALSE(state->waitForCommits(2, 30ms));
    ASSERT_OK(folly::coro::blockingWait(collector.write({dist2})));
    ASSERT_TRUE(state->waitForCommits(2));
  }
  ASSERT_EQ(state->commits.size(), 2);
  ASSERT_EQ(state->commits[0].size(), 2);
  ASSERT_EQ(state->commits[1].size(), 2);
  const std::vector<Sample> expected = {counter1, counter2, dist1, dist2};
  size_t index = 0;
  for (const auto &batch : state->commits) {
    for (const auto &sample : batch) {
      const auto &original = expected[index++];
      EXPECT_EQ(sample.name, original.name);
      EXPECT_EQ(sample.timestamp, original.timestamp);
      EXPECT_EQ(sample.tags, original.tags);
      ASSERT_EQ(sample.isNumber(), original.isNumber());
      if (sample.isNumber()) {
        EXPECT_EQ(sample.number(), original.number());
      } else {
        EXPECT_EQ(sample.dist().cnt, original.dist().cnt);
        EXPECT_EQ(sample.dist().sum, original.dist().sum);
        EXPECT_EQ(sample.dist().min, original.dist().min);
        EXPECT_EQ(sample.dist().max, original.dist().max);
        EXPECT_EQ(sample.dist().p50, original.dist().p50);
        EXPECT_EQ(sample.dist().p90, original.dist().p90);
        EXPECT_EQ(sample.dist().p95, original.dist().p95);
        EXPECT_EQ(sample.dist().p99, original.dist().p99);
      }
    }
  }
}

TEST(MonitorCollectorOperator, FiltersBeforeCountingRowsAndNeverCommitsEmptyBatches) {
  MonitorCollectorService::Config config;
  configure(config);
  config.set_batch_rows(2);
  config.set_blacklisted_metric_names({"ignored"});
  auto state = std::make_shared<RecordingState>();
  {
    MonitorCollectorOperator collector(config, reporterFactory(state));
    ASSERT_OK(folly::coro::blockingWait(collector.write({})));
    ASSERT_OK(folly::coro::blockingWait(collector.write({number(0, "ignored"), number(1)})));
    EXPECT_FALSE(state->waitForCommits(1, 30ms));
    ASSERT_OK(folly::coro::blockingWait(collector.write({number(2), number(3, "ignored")})));
    ASSERT_TRUE(state->waitForCommits(1));
    ASSERT_OK(folly::coro::blockingWait(collector.write({number(4, "ignored")})));
  }
  ASSERT_EQ(state->commits.size(), 1);
  EXPECT_EQ(committedNumbers(*state), (std::vector<int64_t>{1, 2}));
}

TEST(MonitorCollectorOperator, RpcBatchLimitRemainsAFlushCondition) {
  MonitorCollectorService::Config config;
  configure(config);
  config.set_batch_rows(100);
  config.set_batch_commit_size(2);
  auto state = std::make_shared<RecordingState>();
  {
    MonitorCollectorOperator collector(config, reporterFactory(state));
    ASSERT_OK(folly::coro::blockingWait(collector.write({number(1)})));
    ASSERT_OK(folly::coro::blockingWait(collector.write({number(2)})));
    ASSERT_TRUE(state->waitForCommits(1));
  }
  ASSERT_EQ(state->commits.size(), 1);
  EXPECT_EQ(committedNumbers(*state), (std::vector<int64_t>{1, 2}));
}

TEST(MonitorCollectorOperator, CloseRejectsNewRequestsAndDrainsAcceptedRows) {
  MonitorCollectorService::Config config;
  configure(config);
  config.set_batch_rows(100);
  auto state = std::make_shared<RecordingState>();
  {
    MonitorCollectorOperator collector(config, reporterFactory(state));
    ASSERT_OK(folly::coro::blockingWait(collector.write({number(1), number(2)})));
    ASSERT_OK(folly::coro::blockingWait(collector.write({number(3)})));
    collector.close();
    collector.close();
    EXPECT_TRUE(folly::coro::blockingWait(collector.write({number(4)})).hasError());
  }
  EXPECT_EQ(committedNumbers(*state), (std::vector<int64_t>{1, 2, 3}));
}

TEST(MonitorCollectorOperator, BoundedQueuesBackpressureProducersWhileWritersRunInParallel) {
  MonitorCollectorService::Config config;
  configure(config);
  config.set_conn_threads(2);
  config.set_batch_rows(1);
  config.set_queue_capacity(1);
  config.set_batch_queue_capacity(1);
  auto state = std::make_shared<RecordingState>();
  state->blocked = true;
  {
    MonitorCollectorOperator collector(config, reporterFactory(state));
    ReleaseOnExit release{state};
    ASSERT_OK(folly::coro::blockingWait(collector.write({number(0)})));
    ASSERT_OK(folly::coro::blockingWait(collector.write({number(1)})));
    ASSERT_TRUE(state->waitForCommits(2));
    auto producer = std::async(std::launch::async, [&] {
      for (int64_t value = 2; value < 22; ++value) {
        if (!folly::coro::blockingWait(collector.write({number(value)}))) return false;
      }
      return true;
    });
    EXPECT_EQ(producer.wait_for(50ms), std::future_status::timeout);
    {
      std::lock_guard lock(state->mutex);
      EXPECT_EQ(state->active, 2);
      EXPECT_EQ(state->peakActive, 2);
    }
    state->release();
    EXPECT_TRUE(producer.get());
  }
  EXPECT_EQ(state->initialized, 2);
  EXPECT_TRUE(state->correctThread);
  const auto values = committedNumbers(*state);
  ASSERT_EQ(values.size(), 22);
  for (size_t i = 0; i < values.size(); ++i) EXPECT_EQ(values[i], i);
}

TEST(MonitorCollectorOperator, CommitErrorsAndExceptionsDoNotStopWriter) {
  MonitorCollectorService::Config config;
  configure(config);
  config.set_batch_rows(1);
  auto state = std::make_shared<RecordingState>();
  state->injectFailures = true;
  {
    MonitorCollectorOperator collector(config, reporterFactory(state));
    ASSERT_OK(folly::coro::blockingWait(collector.write({number(1), number(2), number(3), number(4)})));
    ASSERT_TRUE(state->waitForCommits(4));
  }
  EXPECT_EQ(committedNumbers(*state), (std::vector<int64_t>{1, 2, 3, 4}));
}

TEST(MonitorCollectorOperator, ExpiredBacklogStillCombinesQueuedRpcBatches) {
  MonitorCollectorService::Config config;
  configure(config);
  config.set_batch_wait(50_ms);
  config.set_batch_queue_capacity(1);
  auto state = std::make_shared<RecordingState>();
  state->blocked = true;
  {
    MonitorCollectorOperator collector(config, reporterFactory(state));
    ReleaseOnExit release{state};
    ASSERT_OK(folly::coro::blockingWait(collector.write({number(0), number(1), number(2), number(3)})));
    ASSERT_TRUE(state->waitForCommits(1));
    ASSERT_OK(folly::coro::blockingWait(collector.write({number(4), number(5), number(6), number(7)})));
    ASSERT_OK(folly::coro::blockingWait(collector.write({number(8), number(9), number(10), number(11)})));
    for (int64_t value = 12; value < 20; ++value) {
      ASSERT_OK(folly::coro::blockingWait(collector.write({number(value)})));
    }
    // Wait beyond the oldest input's deadline while one INSERT and the ready
    // queue are blocked. The backlog should resume as full batches.
    EXPECT_FALSE(state->waitForCommits(2, 100ms));
    state->release();
    ASSERT_TRUE(state->waitForCommits(5));
  }
  ASSERT_EQ(state->commits.size(), 5);
  for (const auto &batch : state->commits) EXPECT_EQ(batch.size(), 4);
  const auto values = committedNumbers(*state);
  ASSERT_EQ(values.size(), 20);
  for (size_t i = 0; i < values.size(); ++i) EXPECT_EQ(values[i], i);
}

TEST(MonitorCollectorOperator, CloseWakesProducerBlockedOnFullInputQueue) {
  MonitorCollectorService::Config config;
  configure(config);
  config.set_batch_rows(1);
  config.set_queue_capacity(1);
  config.set_batch_queue_capacity(1);
  auto state = std::make_shared<RecordingState>();
  state->blocked = true;
  {
    MonitorCollectorOperator collector(config, reporterFactory(state));
    ReleaseOnExit release{state};
    ASSERT_OK(folly::coro::blockingWait(collector.write({number(0)})));
    ASSERT_TRUE(state->waitForCommits(1));
    // Fill the ready queue, block the batcher, then fill the input queue.
    ASSERT_OK(folly::coro::blockingWait(collector.write({number(1)})));
    ASSERT_OK(folly::coro::blockingWait(collector.write({number(2)})));
    ASSERT_OK(folly::coro::blockingWait(collector.write({number(3)})));
    auto producer =
        std::async(std::launch::async, [&] { return folly::coro::blockingWait(collector.write({number(4)})); });
    EXPECT_EQ(producer.wait_for(50ms), std::future_status::timeout);
    collector.close();
    EXPECT_TRUE(producer.get().hasError());
    state->release();
  }
  EXPECT_EQ(committedNumbers(*state), (std::vector<int64_t>{0, 1, 2, 3}));
}

TEST(MonitorCollectorConfig, RejectsNonpositiveLimitsAndNegativeWait) {
  for (const auto *invalid : {"conn_threads = 0",
                              "conn_threads = -1",
                              "queue_capacity = 0",
                              "batch_commit_size = 0",
                              "batch_rows = 0",
                              "batch_bytes = '0B'",
                              "batch_queue_capacity = 0",
                              "batch_wait = '-1ms'"}) {
    SCOPED_TRACE(invalid);
    MonitorCollectorService::Config config;
    EXPECT_FALSE(config.update(toml::parse(invalid), false));
  }
  MonitorCollectorService::Config config;
  ASSERT_OK(config.validate());
  ASSERT_OK(config.update(toml::parse("batch_wait = '0ms'"), false));
}

}  // namespace
}  // namespace hf3fs::monitor
