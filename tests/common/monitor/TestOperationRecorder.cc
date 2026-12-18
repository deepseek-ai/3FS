#include <atomic>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "common/monitor/Monitor.h"
#include "common/monitor/Recorder.h"
#include "common/monitor/Sample.h"

namespace hf3fs::monitor {

// Defined in TestMonitor.cc, friend of Recorder.
bool checkRecorderHasTag(const Recorder &rec, const TagSet &tag);

namespace test {
namespace {

std::vector<int64_t> numberSamples(const std::vector<Sample> &samples, const std::string &name) {
  std::vector<int64_t> values;
  for (const auto &s : samples) {
    if (s.name == name && s.isNumber()) {
      values.push_back(s.number());
    }
  }
  return values;
}

int64_t sumNumberSamples(const std::vector<Sample> &samples, const std::string &name) {
  int64_t sum = 0;
  for (auto v : numberSamples(samples, name)) {
    sum += v;
  }
  return sum;
}

void expectNoNegativeSample(const std::vector<Sample> &samples, const std::string &name) {
  for (auto v : numberSamples(samples, name)) {
    EXPECT_GE(v, 0) << "negative sample reported for " << name;
  }
}

template <typename RecorderT>
class TestOperationRecorderSuccess : public ::testing::Test {};

using OperationRecorderTypes = ::testing::Types<OperationRecorder, SimpleOperationRecorder>;
TYPED_TEST_SUITE(TestOperationRecorderSuccess, OperationRecorderTypes);

TYPED_TEST(TestOperationRecorderSuccess, SuccReportsImmediatelyAndOnlyOnce) {
  auto &collector = Monitor::getDefaultInstance().getCollector();
  TypeParam rec("test_oprec_succ");
  TagSet tag{{monitor::TagKey::kInstance, "x"}};

  for (bool tagged : {false, true}) {
    SCOPED_TRACE(tagged);
    std::vector<Sample> samples;
    {
      auto guard = tagged ? rec.record(tag) : rec.record();
      EXPECT_FALSE(guard.latency().has_value());
      collector.collectAll(0, samples, false);
      EXPECT_EQ(sumNumberSamples(samples, "test_oprec_succ.current"), 1);

      auto beforeSucc = guard.ellipse();
      guard.succ();
      auto afterSucc = guard.ellipse();
      ASSERT_TRUE(guard.latency().has_value());
      auto latency = *guard.latency();
      EXPECT_GE(latency, beforeSucc);
      EXPECT_LE(latency, afterSucc);

      // Completion must be observable while the guard is still alive.
      samples.clear();
      collector.collectAll(0, samples, false);
      EXPECT_EQ(sumNumberSamples(samples, "test_oprec_succ.current"), 0);
      EXPECT_EQ(sumNumberSamples(samples, "test_oprec_succ.total"), 1);
      EXPECT_EQ(sumNumberSamples(samples, "test_oprec_succ.fails"), 0);
      size_t latencySamples = 0;
      for (const auto &sample : samples) {
        if (sample.name == "test_oprec_succ.succ_latency") {
          ASSERT_TRUE(sample.isDistribution());
          EXPECT_EQ(sample.dist().cnt, 1);
          EXPECT_DOUBLE_EQ(sample.dist().sum, latency.count());
          ++latencySamples;
        }
        EXPECT_NE(sample.name, "test_oprec_succ.fail_latency");
      }
      EXPECT_EQ(latencySamples, 1);

      auto moved = std::move(guard);
      moved.succ();
      moved.reportWithCode(StatusCode::kUnknown);
      moved.dismiss();
      EXPECT_EQ(moved.latency(), latency);
    }

    // Repeated completion, moving and destruction must not change the metrics.
    samples.clear();
    collector.collectAll(0, samples, false);
    EXPECT_EQ(sumNumberSamples(samples, "test_oprec_succ.current"), 0);
    expectNoNegativeSample(samples, "test_oprec_succ.current");
    for (const auto &sample : samples) {
      EXPECT_FALSE(sample.name.starts_with("test_oprec_succ."));
    }
  }
}

TYPED_TEST(TestOperationRecorderSuccess, SuccDoesNotOverrideFailureOrDismissal) {
  auto &collector = Monitor::getDefaultInstance().getCollector();
  TypeParam rec("test_oprec_succ_terminal");
  TagSet tag{{monitor::TagKey::kInstance, "x"}};

  for (bool tagged : {false, true}) {
    SCOPED_TRACE(tagged);
    {
      auto failed = tagged ? rec.record(tag) : rec.record();
      failed.reportWithCode(StatusCode::kUnknown);
      auto latency = failed.latency();
      failed.succ();
      EXPECT_EQ(failed.latency(), latency);

      auto dismissed = tagged ? rec.record(tag) : rec.record();
      dismissed.dismiss();
      dismissed.succ();
      EXPECT_FALSE(dismissed.latency().has_value());
    }

    std::vector<Sample> samples;
    collector.collectAll(0, samples, false);
    EXPECT_EQ(sumNumberSamples(samples, "test_oprec_succ_terminal.current"), 0);
    expectNoNegativeSample(samples, "test_oprec_succ_terminal.current");
    EXPECT_EQ(sumNumberSamples(samples, "test_oprec_succ_terminal.total"), 1);
    EXPECT_EQ(sumNumberSamples(samples, "test_oprec_succ_terminal.fails"), 1);
    for (const auto &sample : samples) {
      EXPECT_NE(sample.name, "test_oprec_succ_terminal.succ_latency");
    }
  }
}

// The current gauge (+1 on record, -1 on report) must report exactly once per guard,
// even when the guard is moved (e.g. into a std::optional, as in StorageService.cc).
TEST(TestOperationRecorder, GuardMoveReportsOnce) {
  auto &collector = Monitor::getDefaultInstance().getCollector();
  OperationRecorder rec("test_oprec_move");
  TagSet tag{{monitor::TagKey::kInstance, "x"}};

  {
    auto g = rec.record(tag);
    auto g2 = std::move(g);  // moved-from guard must not report
    std::optional<OperationRecorder::Guard> opt{rec.record(tag)};

    std::vector<Sample> samples;
    collector.collectAll(0, samples, false);
    EXPECT_EQ(sumNumberSamples(samples, "test_oprec_move.current"), 2);

    g2.reportWithCode(StatusCode::kOK);
    opt->reportWithCode(StatusCode::kOK);
  }  // destructors of g/g2/opt must not report again

  std::vector<Sample> samples;
  collector.collectAll(0, samples, false);
  EXPECT_EQ(sumNumberSamples(samples, "test_oprec_move.current"), 0);
  expectNoNegativeSample(samples, "test_oprec_move.current");
  EXPECT_EQ(sumNumberSamples(samples, "test_oprec_move.total"), 2);
}

// Deterministic model of the cleanup race that used to corrupt the current gauge:
// the collector erases a tagged sub-recorder whose pending +1 it has not observed yet.
// Holding a TagRef (hazard pointer) must keep the erased object alive so that the
// +1 and -1 cancel out on the same object instead of the -1 recreating a fresh
// sub-recorder with a permanent negative value.
TEST(TestOperationRecorder, InFlightSurvivesCleanup) {
  auto &collector = Monitor::getDefaultInstance().getCollector();
  CountRecorder gauge("test_current_gauge", std::nullopt, /*resetWhenCollect=*/false);
  TagSet tag{{monitor::TagKey::kUid, "42"}};

  auto ref = gauge.getRecoderWithTag(tag);
  ASSERT_TRUE(checkRecorderHasTag(gauge, tag));

  // Two cleaning passes observing 0 erase the sub-recorder (simulates the collector
  // not seeing the +1 of an operation that is just starting).
  std::vector<Sample> samples;
  collector.collectAll(0, samples, true);
  collector.collectAll(0, samples, true);
  ASSERT_FALSE(checkRecorderHasTag(gauge, tag));

  // The +1/-1 pair lands on the erased-but-alive object and cancels out.
  ref->addSample(1);
  ref->addSample(-1);

  samples.clear();
  collector.collectAll(0, samples, false);
  expectNoNegativeSample(samples, "test_current_gauge");

  // A new operation gets a fresh sub-recorder with a correct value.
  gauge.addSample(1, tag);
  samples.clear();
  collector.collectAll(0, samples, false);
  EXPECT_EQ(sumNumberSamples(samples, "test_current_gauge"), 1);
  gauge.addSample(-1, tag);
}

// Stress: concurrent operations with tags while a collector thread continuously runs
// cleaning collections. After quiescence the current gauge must be exactly zero
// (reported as no sample or 0), never negative.
TEST(TestOperationRecorder, CurrentNeverNegativeUnderCleanup) {
  auto &collector = Monitor::getDefaultInstance().getCollector();
  OperationRecorder rec("test_oprec_stress");

  std::atomic<bool> done{false};
  std::thread cleaner([&] {
    while (!done.load(std::memory_order_relaxed)) {
      std::vector<Sample> samples;
      collector.collectAll(0, samples, true);
    }
  });

  constexpr auto N = 8;
  constexpr auto M = 2000;
  std::vector<std::thread> threads(N);
  for (auto i = 0; i < N; ++i) {
    threads[i] = std::thread([&, i] {
      for (auto m = 0; m < M; ++m) {
        TagSet tag{{monitor::TagKey::kUid, std::to_string((i + m) % 4)}};
        auto guard = rec.record(tag);
        auto moved = std::move(guard);  // exercise move under concurrency
        if (m % 3 == 0) {
          moved.dismiss();
        } else {
          moved.reportWithCode(m % 2 ? StatusCode::kOK : StatusCode::kUnknown);
        }
      }
    });
  }
  for (auto &thread : threads) {
    thread.join();
  }
  done = true;
  cleaner.join();

  // All operations finished: current must be zero for every tag, and never negative.
  std::vector<Sample> samples;
  collector.collectAll(0, samples, false);
  expectNoNegativeSample(samples, "test_oprec_stress.current");
  EXPECT_EQ(sumNumberSamples(samples, "test_oprec_stress.current"), 0);
}

}  // namespace
}  // namespace test
}  // namespace hf3fs::monitor
