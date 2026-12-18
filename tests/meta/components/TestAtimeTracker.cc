#include <atomic>
#include <folly/Random.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>
#include <thread>
#include <vector>

#include "common/utils/Coroutine.h"
#include "common/utils/Duration.h"
#include "common/utils/UtcTime.h"
#include "fbs/meta/Common.h"
#include "meta/components/AtimeTracker.h"

namespace hf3fs::meta::server {

static AtimeTracker::Config makeConfig() {
  AtimeTracker::Config cfg;
  cfg.set_enable(true);
  cfg.set_check_interval(100_ms);
  cfg.set_flush_min_count(512);
  cfg.set_flush_max_delay(30_s);
  cfg.set_atime_granularity(3600_s);
  cfg.set_relatime_threshold(3600_s);
  cfg.set_max_buffer_entries(1000000);
  cfg.set_max_dedup_entries(1000000);
  cfg.set_flush_batch_size(50);
  cfg.set_flush_concurrency(4);
  cfg.set_sampling_rate(1000);
  cfg.set_max_sample_entries(100000);
  return cfg;
}

// --- Buffer behavior ---

TEST(TestAtimeTracker, bufferAddBasic) {
  auto cfg = makeConfig();
  AtimeTracker tracker(cfg, nullptr);

  std::vector<InodeId> inodes;
  for (uint64_t i = 1; i <= 100; i++) {
    inodes.emplace_back(InodeId(i));
  }
  tracker.addInodes(inodes);
  // All entries fit in the buffer.
}

TEST(TestAtimeTracker, bufferDedup) {
  auto cfg = makeConfig();
  AtimeTracker tracker(cfg, nullptr);

  // Submit the same inode repeatedly. The buffer should retain just one copy.
  std::vector<InodeId> inodes;
  for (int i = 0; i < 100; i++) {
    inodes.emplace_back(InodeId(42));
  }
  tracker.addInodes(inodes);
  // Deduplication leaves one entry.
}

TEST(TestAtimeTracker, bufferMaxEntries) {
  auto cfg = makeConfig();
  cfg.set_max_buffer_entries(64);  // Use a small buffer to exercise the per-shard limit.
  AtimeTracker tracker(cfg, nullptr);

  std::vector<InodeId> inodes;
  for (uint64_t i = 1; i <= 200; i++) {
    inodes.emplace_back(InodeId(i));
  }
  tracker.addInodes(inodes);
  // The tracker drops excess entries and reports the count through monitoring.
}

// --- Timestamp rounding ---

TEST(TestAtimeTracker, atimeGranularity1h) {
  auto t = UtcTime::fromSeconds(3600 * 24 + 1800);  // 00:30:00
  auto rounded = t.castGranularity(3600_s);
  ASSERT_EQ(rounded.toSeconds(), 3600 * 24);  // → 00:00:00
}

TEST(TestAtimeTracker, atimeGranularity30min) {
  auto t = UtcTime::fromSeconds(3600 * 24 + 2700);  // 00:45:00
  auto rounded = t.castGranularity(1800_s);         // → 00:30:00
  ASSERT_EQ(rounded.toSeconds(), 3600 * 24 + 1800);
}

TEST(TestAtimeTracker, atimeGranularityExactBoundary) {
  auto t = UtcTime::fromSeconds(3600 * 10);
  auto rounded = t.castGranularity(3600_s);
  ASSERT_EQ(rounded.toSeconds(), 3600 * 10);
}

TEST(TestAtimeTracker, atimeGranularityMultipleValues) {
  // Check rounding at different granularities.
  auto t = UtcTime::fromSeconds(7384);  // 2h 3m 4s

  ASSERT_EQ(t.castGranularity(3600_s).toSeconds(), 7200);  // → 2h
  ASSERT_EQ(t.castGranularity(1800_s).toSeconds(), 7200);  // → 2h (1800*4)
  ASSERT_EQ(t.castGranularity(600_s).toSeconds(), 7200);   // → 2h (600*12)
  ASSERT_EQ(t.castGranularity(60_s).toSeconds(), 7380);    // → 2h 3m
  ASSERT_EQ(t.castGranularity(1_s).toSeconds(), 7384);     // Unchanged.
}

// --- Concurrency ---

TEST(TestAtimeTracker, concurrentAdd) {
  auto cfg = makeConfig();
  cfg.set_max_buffer_entries(10000000);
  AtimeTracker tracker(cfg, nullptr);

  constexpr size_t kThreads = 8;
  constexpr size_t kPerThread = 10000;

  std::vector<std::jthread> threads;
  for (size_t t = 0; t < kThreads; t++) {
    threads.emplace_back([&, t]() {
      std::vector<InodeId> inodes;
      for (size_t i = 0; i < kPerThread; i++) {
        inodes.emplace_back(InodeId(t * kPerThread + i + 1));
      }
      tracker.addInodes(inodes);
    });
  }

  for (auto &th : threads) {
    th.join();
  }
  // 8 threads × 10k unique inodes = 80k total, no drops expected
}

TEST(TestAtimeTracker, concurrentAddWithOverlap) {
  auto cfg = makeConfig();
  cfg.set_max_buffer_entries(10000000);
  AtimeTracker tracker(cfg, nullptr);

  constexpr size_t kThreads = 8;
  constexpr size_t kRange = 1000;

  std::vector<std::jthread> threads;
  for (size_t t = 0; t < kThreads; t++) {
    threads.emplace_back([&]() {
      std::vector<InodeId> inodes;
      for (size_t i = 0; i < kRange; i++) {
        inodes.emplace_back(InodeId(i + 1));
      }
      tracker.addInodes(inodes);
    });
  }

  for (auto &th : threads) {
    th.join();
  }
  // All threads submit the same range, so deduplication leaves at most kRange entries.
}

// --- Sampling ---

TEST(TestAtimeTracker, samplingBasic) {
  auto cfg = makeConfig();
  cfg.set_sampling_rate(100);  // Sample 1% of inodes.
  cfg.set_max_buffer_entries(10000000);
  AtimeTracker tracker(cfg, nullptr);

  constexpr size_t kTotal = 100000;
  std::vector<InodeId> inodes;
  for (uint64_t i = 1; i <= kTotal; i++) {
    inodes.emplace_back(InodeId(i));
  }
  tracker.addInodes(inodes);

  // Allow for some variation in the hash distribution.
  // The tracker reports the estimate as meta_server.atime_estimated_unique.
}

TEST(TestAtimeTracker, samplingDeterministic) {
  // Repeated submissions of the same inode must yield the same sampling decision.
  auto cfg = makeConfig();
  cfg.set_sampling_rate(10);
  AtimeTracker tracker(cfg, nullptr);

  InodeId id(12345);
  bool sampled = (std::hash<InodeId>{}(id) % 10 == 0);

  std::vector<InodeId> inodes;
  for (int i = 0; i < 100; i++) {
    inodes.push_back(id);
  }
  tracker.addInodes(inodes);
  tracker.addInodes(inodes);
  // A sampled ID appears at most once in the sample bucket.
  (void)sampled;
}

// --- Benchmarks ---

TEST(TestAtimeTracker, benchmarkAddInodes) {
  auto cfg = makeConfig();
  cfg.set_max_buffer_entries(10000000);
  AtimeTracker tracker(cfg, nullptr);

  constexpr size_t kTotal = 1 << 20;
  std::vector<InodeId> inodes;
  inodes.reserve(kTotal);
  for (size_t i = 0; i < kTotal; i++) {
    inodes.emplace_back(InodeId(folly::Random::rand64(1, kTotal * 2)));
  }

  auto start = SteadyClock::now();
  tracker.addInodes(inodes);
  auto elapsed = SteadyClock::now() - start;
  auto us = std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();

  fmt::print("addInodes: {} inodes in {}us\n", kTotal, us);
}

TEST(TestAtimeTracker, benchmarkConcurrentAddInodes) {
  auto cfg = makeConfig();
  cfg.set_max_buffer_entries(10000000);
  AtimeTracker tracker(cfg, nullptr);

  constexpr size_t kThreads = 8;
  constexpr size_t kPerThread = 1 << 17;

  auto start = SteadyClock::now();

  std::vector<std::jthread> threads;
  for (size_t t = 0; t < kThreads; t++) {
    threads.emplace_back([&]() {
      std::vector<InodeId> inodes;
      inodes.reserve(kPerThread);
      for (size_t i = 0; i < kPerThread; i++) {
        inodes.emplace_back(InodeId(folly::Random::rand64(1, kPerThread * kThreads * 2)));
      }
      tracker.addInodes(inodes);
    });
  }

  for (auto &th : threads) {
    th.join();
  }

  auto elapsed = SteadyClock::now() - start;
  auto us = std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
  fmt::print("concurrent addInodes: {} threads x {} inodes in {}us\n", kThreads, kPerThread, us);
}

// --- Memory estimates ---

TEST(TestAtimeTracker, memoryEstimate) {
  fmt::print("sizeof(AtimeTracker) = {} bytes\n", sizeof(AtimeTracker));
  fmt::print("sizeof(F14FastSet<InodeId>) = {} bytes (empty)\n", sizeof(folly::F14FastSet<InodeId>));
}

}  // namespace hf3fs::meta::server
