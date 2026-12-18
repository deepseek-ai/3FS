#include <atomic>
#include <gtest/gtest.h>
#include <map>
#include <thread>
#include <vector>

#include "common/monitor/Recorder.h"
#include "common/monitor/Sample.h"

namespace hf3fs::monitor::test {
namespace {

// Every case runs with per-thread and with shared counting.
class TestKeyedCountRecorder : public ::testing::TestWithParam<bool> {};
INSTANTIATE_TEST_SUITE_P(PerThread, TestKeyedCountRecorder, ::testing::Bool());

TagSet keyTags(KeyedCountRecorder::Key key) { return {{TagKey::kUid, std::to_string(key)}}; }

// Counts per key reported by one collection, each key at most once.
std::map<KeyedCountRecorder::Key, int64_t> collect(KeyedCountRecorder &recorder) {
  std::vector<Sample> samples;
  recorder.collect(samples);
  std::map<KeyedCountRecorder::Key, int64_t> counts;
  for (const auto &sample : samples) {
    EXPECT_EQ(sample.name, recorder.name());
    EXPECT_TRUE(sample.isNumber());
    EXPECT_TRUE(sample.tags.contains("host"));
    EXPECT_TRUE(sample.tags.contains("pod"));
    auto key = std::stoull(sample.tags.find("uid")->second);
    EXPECT_FALSE(counts.contains(key)) << "key reported twice: " << key;
    counts[key] = sample.number();
  }
  return counts;
}

TEST_P(TestKeyedCountRecorder, ReportsSumsPerKeyAndResets) {
  KeyedCountRecorder recorder("test_keyed_count.reset", &keyTags, GetParam());
  recorder.addSample(1, 4);
  recorder.addSample(1);
  recorder.addSample(2, 1);
  recorder.addSample(2, -1);
  EXPECT_EQ(collect(recorder), (std::map<KeyedCountRecorder::Key, int64_t>{{1, 5}}));
  EXPECT_TRUE(collect(recorder).empty());
  recorder.addSample(1);
  EXPECT_EQ(collect(recorder), (std::map<KeyedCountRecorder::Key, int64_t>{{1, 1}}));
}

TEST_P(TestKeyedCountRecorder, ExitedThreadsKeepTheirCounts) {
  KeyedCountRecorder recorder("test_keyed_count.exit", &keyTags, GetParam());
  constexpr int kThreads = 32;
  // Threads come and go between collections, as with dynamically sized pools.
  for (int round = 0; round < 3; ++round) {
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
      threads.emplace_back([&recorder, t] {
        recorder.addSample(t);
        recorder.addSample(1000);
      });
    }
    for (auto &thread : threads) thread.join();
  }
  auto counts = collect(recorder);
  ASSERT_EQ(counts.size(), kThreads + 1);
  for (int t = 0; t < kThreads; ++t) EXPECT_EQ(counts[t], 3) << t;
  EXPECT_EQ(counts[1000], 3 * kThreads);
  EXPECT_TRUE(collect(recorder).empty());
}

TEST_P(TestKeyedCountRecorder, ConcurrentCollectionsLoseNothing) {
  KeyedCountRecorder recorder("test_keyed_count.concurrent", &keyTags, GetParam());
  constexpr int kThreads = 8;
  constexpr int kSamples = 200000;
  constexpr int kKeys = 64;
  std::atomic<bool> done = false;
  std::map<KeyedCountRecorder::Key, int64_t> total;
  std::thread collector([&] {
    while (!done.load()) {
      for (auto [key, count] : collect(recorder)) total[key] += count;
    }
  });
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&recorder] {
      for (int i = 0; i < kSamples; ++i) recorder.addSample(i % kKeys);
    });
  }
  for (auto &thread : threads) thread.join();
  done = true;
  collector.join();
  for (auto [key, count] : collect(recorder)) total[key] += count;

  ASSERT_EQ(total.size(), kKeys);
  for (auto [key, count] : total) EXPECT_EQ(count, kThreads * kSamples / kKeys) << key;
}

}  // namespace
}  // namespace hf3fs::monitor::test
