#include <atomic>
#include <chrono>
#include <cstdint>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <folly/logging/xlog.h>
#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <ratio>
#include <thread>
#include <vector>

#include "common/monitor/Monitor.h"
#include "common/monitor/Recorder.h"
#include "common/monitor/Sample.h"

namespace hf3fs::monitor {

bool checkRecorderHasTag(const Recorder &rec, const TagSet &tag) { return rec.map_.find(tag) != rec.map_.end(); }

void printSamples(const std::vector<Sample> &samples) {
  XLOGF(INFO, "{} Samples:", samples.size());
  for (auto &sample : samples) {
    if (sample.isNumber()) {
      XLOGF(INFO, "\t{}: {}", sample.name, sample.number());
    } else if (sample.isDistribution()) {
      auto &dist = sample.dist();
      XLOGF(INFO,
            "\t{}: cnt {} sum {} min {} p50 {} p90 {} p95 {} p99 {} max {}",
            sample.name,
            dist.cnt,
            dist.sum,
            dist.min,
            dist.p50,
            dist.p90,
            dist.p95,
            dist.p99,
            dist.max);
    }
  }
}

namespace test {

size_t countMatchedSamples(const std::string &counterPrefix, const std::vector<Sample> &samples) {
  size_t sampleSize = 0;
  for (const auto &s : samples)
    if (s.name.starts_with(counterPrefix)) sampleSize++;
  return sampleSize;
}

size_t filterSamples(const std::string &counterPrefix, std::vector<Sample> &samples) {
  std::vector<Sample> matchedSamples;
  for (const auto &s : samples)
    if (s.name.starts_with(counterPrefix)) matchedSamples.push_back(s);
  matchedSamples.swap(samples);
  return samples.size();
}

TEST(TestMonitor, StartAndStop) {
  Monitor::Config config;
  Monitor::start(config);
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  Monitor::stop();
}

TEST(TestMonitor, CountRecorder) {
  auto &collector = Monitor::getDefaultInstance().getCollector();
  CountRecorder testAdder("test_addr");
  CountRecorder tagAdderA("tag_adder", monitor::TagSet{{TagKey::kTag, "a"}});
  CountRecorder tagAdderB("tag_adder", monitor::TagSet{{TagKey::kTag, "b"}});

  constexpr auto N = 8;
  constexpr auto M = 1000000;
  std::vector<std::thread> threads(N);
  for (auto &thread : threads) {
    thread = std::thread([&] {
      for (auto m = 0; m < M; ++m) {
        testAdder.addSample(1);
      }
    });
  }
  for (auto &thread : threads) {
    thread.join();
  }

  std::vector<Sample> samples;
  testAdder.collect(samples);
  ASSERT_EQ(countMatchedSamples(testAdder.name(), samples), 1);
  filterSamples(testAdder.name(), samples);
  ASSERT_EQ(samples.front().number(), N * M);

  // TODO_221013
  monitor::TagSet recorder_tag_a;
  recorder_tag_a.addTag(TagKey::kTag, "a");
  monitor::TagSet recorder_tag_b;
  recorder_tag_b.addTag(TagKey::kTag, "b");
  testAdder.addSample(1, recorder_tag_a);
  testAdder.addSample(1, recorder_tag_b);
  samples.clear();
  collector.collectAll(0, samples, true);
  ASSERT_EQ(countMatchedSamples(testAdder.name(), samples), 2);
  ASSERT_TRUE(checkRecorderHasTag(testAdder, recorder_tag_a));
  ASSERT_TRUE(checkRecorderHasTag(testAdder, recorder_tag_b));

  testAdder.addSample(1, recorder_tag_b);
  samples.clear();
  collector.collectAll(0, samples, true);
  ASSERT_EQ(countMatchedSamples(testAdder.name(), samples), 1);
  printSamples(samples);
  ASSERT_FALSE(checkRecorderHasTag(testAdder, recorder_tag_a));
  ASSERT_TRUE(checkRecorderHasTag(testAdder, recorder_tag_b));

  testAdder.addSample(1, recorder_tag_a);
  testAdder.addSample(1, recorder_tag_b);
  samples.clear();
  collector.collectAll(0, samples, false);
  printSamples(samples);

  monitor::TagSet recorder_tag_1{{TagKey::kInstance, "1"}};
  monitor::TagSet recorder_tag_2{{TagKey::kInstance, "2"}};
  tagAdderA.addSample(1, recorder_tag_1);
  tagAdderA.addSample(1, recorder_tag_2);
  samples.clear();
  collector.collectAll(0, samples, true);
  ASSERT_EQ(countMatchedSamples(tagAdderA.name(), samples), 2);
  tagAdderB.addSample(1, recorder_tag_1);
  tagAdderB.addSample(1, recorder_tag_2);
  samples.clear();
  collector.collectAll(0, samples, true);
  ASSERT_EQ(countMatchedSamples(tagAdderB.name(), samples), 2);
  tagAdderA.addSample(1, recorder_tag_1);
  tagAdderB.addSample(1, recorder_tag_2);
  samples.clear();
  collector.collectAll(0, samples, true);
  ASSERT_EQ(countMatchedSamples(tagAdderA.name(), samples), 2);
  tagAdderA.addSample(1, recorder_tag_1);
  tagAdderA.addSample(1, recorder_tag_2);
  tagAdderB.addSample(1, recorder_tag_1);
  tagAdderB.addSample(1, recorder_tag_2);
  samples.clear();
  collector.collectAll(0, samples, true);
  ASSERT_EQ(countMatchedSamples(tagAdderA.name(), samples), 4);
}

TEST(TestMonitor, LatencyRecorder) {
  auto &collector = Monitor::getDefaultInstance().getCollector();
  LatencyRecorder testLatency("test_latency");
  LatencyRecorder tagLatencyA("tag_latency", monitor::TagSet{{TagKey::kTag, "a"}});
  LatencyRecorder tagLatencyB("tag_latency", monitor::TagSet{{TagKey::kTag, "b"}});

  constexpr auto N = 10;
  constexpr auto M = 1000000;
  std::vector<std::thread> threads(N);
  int cnt = 0;
  for (auto &thread : threads) {
    thread = std::thread([&, duration = cnt++ * M] {
      for (auto m = 0; m < M; ++m) {
        testLatency.addSample(std::chrono::nanoseconds(duration + m));
      }
    });
  }
  for (auto &thread : threads) {
    thread.join();
  }

  std::vector<Sample> samples;
  testLatency.collect(samples);
  ASSERT_EQ(countMatchedSamples(testLatency.name(), samples), 1);
  auto &sample = samples.front();
  ASSERT_TRUE(sample.isDistribution());

  ASSERT_EQ(sample.dist().cnt, N * M);
  ASSERT_NEAR(sample.dist().mean(), N * M / 2.0, 1e1);
  ASSERT_NEAR(sample.dist().min, 0, 1e-4);
  ASSERT_NEAR(sample.dist().max, N * M - 1.0, 1e-4);
  ASSERT_NEAR(sample.dist().p90, N * M * 0.9, 1e4);
  ASSERT_NEAR(sample.dist().p99, N * M * 0.99, 1e4);

  samples.clear();
  testLatency.collect(samples);
  ASSERT_EQ(countMatchedSamples(testLatency.name(), samples), 0);

  // TODO_221013
  monitor::TagSet recorder_tag_a;
  recorder_tag_a.addTag(TagKey::kTag, "a");
  monitor::TagSet recorder_tag_b;
  recorder_tag_b.addTag(TagKey::kTag, "b");
  testLatency.addSample(std::chrono::nanoseconds(1), recorder_tag_a);
  testLatency.addSample(std::chrono::nanoseconds(1), recorder_tag_b);
  samples.clear();
  collector.collectAll(0, samples, true);
  ASSERT_EQ(countMatchedSamples(testLatency.name(), samples), 2);
  printSamples(samples);
  ASSERT_TRUE(checkRecorderHasTag(testLatency, recorder_tag_a));
  ASSERT_TRUE(checkRecorderHasTag(testLatency, recorder_tag_b));

  testLatency.addSample(std::chrono::nanoseconds(1), recorder_tag_b);
  samples.clear();
  collector.collectAll(0, samples, true);
  ASSERT_EQ(countMatchedSamples(testLatency.name(), samples), 1);
  ASSERT_FALSE(checkRecorderHasTag(testLatency, recorder_tag_a));
  ASSERT_TRUE(checkRecorderHasTag(testLatency, recorder_tag_b));

  testLatency.addSample(std::chrono::nanoseconds(1), recorder_tag_a);
  testLatency.addSample(std::chrono::nanoseconds(1), recorder_tag_b);
  samples.clear();
  collector.collectAll(0, samples, false);
  printSamples(samples);

  monitor::TagSet recorder_tag_1{{TagKey::kInstance, "1"}};
  monitor::TagSet recorder_tag_2{{TagKey::kInstance, "2"}};
  tagLatencyA.addSample(std::chrono::nanoseconds(1), recorder_tag_1);
  tagLatencyA.addSample(std::chrono::nanoseconds(1), recorder_tag_2);
  samples.clear();
  collector.collectAll(0, samples, true);
  ASSERT_EQ(countMatchedSamples(tagLatencyA.name(), samples), 2);
  tagLatencyB.addSample(std::chrono::nanoseconds(1), recorder_tag_1);
  tagLatencyB.addSample(std::chrono::nanoseconds(1), recorder_tag_2);
  samples.clear();
  collector.collectAll(0, samples, true);
  ASSERT_EQ(countMatchedSamples(tagLatencyB.name(), samples), 2);
  tagLatencyA.addSample(std::chrono::nanoseconds(1), recorder_tag_1);
  tagLatencyB.addSample(std::chrono::nanoseconds(1), recorder_tag_2);
  samples.clear();
  collector.collectAll(0, samples, true);
  ASSERT_EQ(countMatchedSamples(tagLatencyA.name(), samples), 2);
  tagLatencyA.addSample(std::chrono::nanoseconds(1), recorder_tag_1);
  tagLatencyA.addSample(std::chrono::nanoseconds(1), recorder_tag_2);
  tagLatencyB.addSample(std::chrono::nanoseconds(1), recorder_tag_1);
  tagLatencyB.addSample(std::chrono::nanoseconds(1), recorder_tag_2);
  samples.clear();
  collector.collectAll(0, samples, true);
  ASSERT_EQ(countMatchedSamples(tagLatencyA.name(), samples), 4);
}

TEST(TestMonitor, ValueRecorderZeroSamples) {
  std::vector<Sample> samples;
  ValueRecorder legacy("legacy_value_zero");
  for (auto value : {0, -1, -42}) {
    legacy.set(value);
    legacy.collect(samples);
    EXPECT_TRUE(samples.empty());  // Existing callers keep their previous behavior.
  }
  for (bool reset : {false, true}) {
    ValueRecorder recorder("explicit_value_zero", std::nullopt, reset, true);
    samples.clear();
    recorder.collect(samples);
    EXPECT_TRUE(samples.empty());  // Unset is distinct from zero.
    recorder.set(0);
    recorder.collect(samples);
    ASSERT_EQ(samples.size(), 1);
    EXPECT_EQ(samples.front().number(), 0);
    samples.clear();
    recorder.collect(samples);
    EXPECT_EQ(samples.size(), reset ? 0 : 1);
    for (auto value : {-1, -42}) {
      recorder.set(value);
      samples.clear();
      recorder.collect(samples);
      EXPECT_TRUE(samples.empty());  // reportZero does not opt into negative samples.
    }
    recorder.set(0, {{TagKey::kUid, "1234"}});
    recorder.collectAndClean(samples, false);
    ASSERT_EQ(samples.size(), 1);
    EXPECT_EQ(samples.front().number(), 0);
    EXPECT_EQ(samples.front().tags.find("uid")->second, "1234");
  }
}

TEST(TestMonitor, LambdaRecorderDropsZeroSamplesByDefault) {
  std::vector<Sample> samples;
  std::atomic<int64_t> value{0};
  LambdaRecorder recorder("lambda_value", monitor::TagSet{{TagKey::kInstance, "0"}});
  recorder.setLambda([&value] { return value.load(std::memory_order_relaxed); });

  recorder.collect(samples);
  EXPECT_TRUE(samples.empty());
  value.store(42, std::memory_order_relaxed);
  recorder.collect(samples);
  ASSERT_EQ(samples.size(), 1);
  EXPECT_EQ(samples.front().name, "lambda_value");
  EXPECT_EQ(samples.front().number(), 42);
  auto instance = samples.front().tags.find("instance");
  ASSERT_NE(instance, samples.front().tags.end());
  EXPECT_EQ(instance->second, "0");

  value.store(0, std::memory_order_relaxed);
  samples.clear();
  recorder.collect(samples);
  EXPECT_TRUE(samples.empty());

  value.store(42, std::memory_order_relaxed);
  recorder.reset();
  samples.clear();
  recorder.collect(samples);
  // reset() detaches the getter, so the previous 42 is not read anymore.
  EXPECT_TRUE(samples.empty());
}

TEST(TestMonitor, LambdaRecorderReportsZeroWhenRequested) {
  std::vector<Sample> samples;
  std::atomic<int64_t> value{0};
  LambdaRecorder recorder("lambda_zero", monitor::TagSet{{TagKey::kInstance, "0"}}, /*reportZero=*/true);
  recorder.collect(samples);
  EXPECT_TRUE(samples.empty());  // No getter is installed, so there is nothing to report yet.
  recorder.setLambda([&value] { return value.load(std::memory_order_relaxed); });

  recorder.collect(samples);
  ASSERT_EQ(samples.size(), 1);
  EXPECT_EQ(samples.front().name, "lambda_zero");
  EXPECT_EQ(samples.front().number(), 0);
  auto instance = samples.front().tags.find("instance");
  ASSERT_NE(instance, samples.front().tags.end());
  EXPECT_EQ(instance->second, "0");

  value.store(7, std::memory_order_relaxed);
  samples.clear();
  recorder.collect(samples);
  ASSERT_EQ(samples.size(), 1);
  EXPECT_EQ(samples.front().number(), 7);

  value.store(0, std::memory_order_relaxed);
  samples.clear();
  recorder.collect(samples);
  ASSERT_EQ(samples.size(), 1);
  EXPECT_EQ(samples.front().number(), 0);

  value.store(7, std::memory_order_relaxed);
  recorder.reset();
  samples.clear();
  recorder.collect(samples);
  // reset() detaches the getter, so reportZero has nothing to report.
  EXPECT_TRUE(samples.empty());
}

TEST(TestMonitor, CountAndMicrosRecorder) {
  std::vector<Sample> samples;
  CountAndMicrosRecorder recorder("pair_test");
  recorder.collect(samples);
  EXPECT_TRUE(samples.empty());  // An interval without writes reports neither series.

  recorder.setLambda([] { return CountAndMicrosRecorder::Values{.count = 3, .micros = 1500}; });
  recorder.collect(samples);
  ASSERT_EQ(samples.size(), 2);
  EXPECT_EQ(samples[0].name, "pair_test.count");
  EXPECT_EQ(samples[0].number(), 3);
  EXPECT_EQ(samples[1].name, "pair_test.micros");
  EXPECT_EQ(samples[1].number(), 1500);
  // Both samples describe one interval read from one snapshot.
  EXPECT_EQ(samples[0].timestamp, samples[1].timestamp);

  // A zero half does not suppress the other.
  samples.clear();
  recorder.setLambda([] { return CountAndMicrosRecorder::Values{.count = 2, .micros = 0}; });
  recorder.collect(samples);
  ASSERT_EQ(samples.size(), 1);
  EXPECT_EQ(samples.front().name, "pair_test.count");
  EXPECT_EQ(samples.front().number(), 2);
}

TEST(TestMonitor, DISABLED_abort_on_duplicate) {
  LatencyRecorder recorder1("tag_latency", monitor::TagSet{{TagKey::kTag, "a"}});
  LatencyRecorder recorder2("tag_latency", monitor::TagSet{{TagKey::kTag, "b"}});
  // abort here.
  LatencyRecorder recorder3("tag_latency", monitor::TagSet{{TagKey::kTag, "b"}});
}

}  // namespace test
}  // namespace hf3fs::monitor
