#pragma once

#include <atomic>
#include <folly/container/F14Set.h>
#include <memory>
#include <utility>
#include <vector>

#include "common/kv/IKVEngine.h"
#include "common/kv/TransactionRetry.h"
#include "common/utils/BackgroundRunner.h"
#include "common/utils/CPUExecutorGroup.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Duration.h"
#include "common/utils/Shards.h"
#include "common/utils/UtcTime.h"
#include "fbs/meta/Common.h"

namespace hf3fs::meta::server {

// Batch best-effort atime updates and deduplicate recently accessed inodes
// to reduce metadata writes.

class AtimeTracker {
 public:
  struct Config : ConfigBase<Config> {
    CONFIG_HOT_UPDATED_ITEM(enable, false);
    // Collect metrics and samples without writing to FDB.
    CONFIG_HOT_UPDATED_ITEM(dry_run, false);

    // Flush thresholds and concurrency
    CONFIG_HOT_UPDATED_ITEM(check_interval, 50_ms);
    CONFIG_HOT_UPDATED_ITEM(flush_min_count, 1024u);
    CONFIG_HOT_UPDATED_ITEM(flush_max_delay, 30_s);
    CONFIG_HOT_UPDATED_ITEM(flush_batch_size, 50u, ConfigCheckers::checkPositive);
    CONFIG_HOT_UPDATED_ITEM(flush_concurrency, 4u, ConfigCheckers::checkPositive);
    CONFIG_HOT_UPDATED_ITEM(flush_load_concurrency, 8u, ConfigCheckers::checkPositive);

    // Timestamp precision
    CONFIG_HOT_UPDATED_ITEM(atime_granularity, 1_h);
    // Skip inodes with a recent atime during flush.
    CONFIG_HOT_UPDATED_ITEM(relatime_threshold, 3_h);
    // Duration of each deduplication window.
    CONFIG_HOT_UPDATED_ITEM(dedup_interval, 1_h);

    // Memory limits
    CONFIG_HOT_UPDATED_ITEM(max_buffer_entries, (1ll << 20), ConfigCheckers::checkPositive);
    CONFIG_HOT_UPDATED_ITEM(max_dedup_entries, (1ll << 30));

    // Cardinality estimation
    CONFIG_HOT_UPDATED_ITEM(sampling_rate, 1000ll, ConfigCheckers::checkPositive);
    CONFIG_HOT_UPDATED_ITEM(max_sample_entries, (100ll << 20));

    // FDB transaction retries
    CONFIG_OBJ(retry_transaction, kv::TransactionRetry, [](auto &c) { c.set_max_retry_count(3); });

    // Forwarding
    CONFIG_HOT_UPDATED_ITEM(enable_forward, true);
    CONFIG_HOT_UPDATED_ITEM(forward_timeout, 3_s);
  };

  AtimeTracker(const Config &config, std::shared_ptr<kv::IKVEngine> kvEngine)
      : config_(config),
        kvEngine_(std::move(kvEngine)) {}

  ~AtimeTracker() { stopAndJoin(); }

  void start(CPUExecutorGroup &exec);
  void stopAndJoin();

  void addInodes(const std::vector<InodeId> &inodes);

  bool enableForward() const { return config_.enable_forward(); }
  Duration forwardTimeout() const { return config_.forward_timeout(); }

 private:
  static constexpr size_t kNumShards = 83;

  // Rotation clears a bucket in place, so references stay valid. A concurrent
  // insert may land in a reused bucket and extend deduplication slightly.
  template <typename Bucket>
  class RollingBuckets {
   public:
    Bucket &current(int64_t curBucketId) {
      for (auto &b : buckets_) {
        if (b.bucketId.load(std::memory_order_acquire) == curBucketId) return b;
      }
      std::lock_guard lock(mtx_);
      for (auto &b : buckets_) {
        if (b.bucketId.load(std::memory_order_acquire) == curBucketId) return b;
      }
      auto prevId = curBucketId - 1;
      auto &victim = (buckets_[0].bucketId.load(std::memory_order_relaxed) != prevId) ? buckets_[0] : buckets_[1];
      victim.clear();
      victim.bucketId.store(curBucketId, std::memory_order_release);
      return victim;
    }

    template <typename F>
    void forEach(F &&f) {
      for (auto &b : buckets_) {
        if (b.bucketId.load(std::memory_order_acquire) >= 0) f(b);
      }
    }

   private:
    std::mutex mtx_;
    std::array<Bucket, 2> buckets_;
  };

  // --- Buffer ---
  using BufferSet = folly::F14FastSet<InodeId>;

  size_t bufferSize();

  // Time buckets shared by deduplication and sampling
  using InodeSet = folly::F14FastSet<InodeId>;

  struct TimeBucket {
    std::atomic<int64_t> bucketId{-1};
    Shards<InodeSet, kNumShards> shards;
    std::atomic<size_t> count{0};

    void clear() {
      shards.iterate([](auto &set) { set.clear(); });
      count.store(0, std::memory_order_relaxed);
    }

    bool contains(InodeId id) {
      return shards.withLock([&](InodeSet &set) { return set.count(id) > 0; }, id);
    }

    bool insert(InodeId id, size_t maxEntries) {
      if (count.load(std::memory_order_relaxed) >= maxEntries) return false;
      bool inserted = false;
      shards.withLock(
          [&](InodeSet &set) {
            auto [_, ins] = set.insert(id);
            if (ins) {
              count.fetch_add(1, std::memory_order_relaxed);
              inserted = true;
            }
          },
          id);
      return inserted;
    }
  };

  int64_t getBucketId(UtcTime t) const;
  bool isDedupRecent(InodeId id);
  void markDeduped(InodeId id, UtcTime now);

  bool shouldSample(InodeId id) const;
  void addToSample(InodeId id, UtcTime now);
  size_t currentSampleSize();

  // --- Tick / Flush ---
  CoTask<void> tick();
  CoTask<void> doFlush(bool bestEffort = false);
  CoTask<void> flushSet(BufferSet inodes, UtcTime flushAtime, UtcTime now, bool bestEffort);
  CoTask<void> flushBatch(const std::vector<InodeId> &batch, UtcTime flushAtime, UtcTime now, bool bestEffort);

  const Config &config_;
  std::shared_ptr<kv::IKVEngine> kvEngine_;

  Shards<BufferSet, kNumShards> buffer_;
  RollingBuckets<TimeBucket> dedupBuckets_;
  RollingBuckets<TimeBucket> sampleBuckets_;

  std::atomic<int64_t> lastFlushTimeUs_{0};
  std::unique_ptr<BackgroundRunner> runner_;
};

}  // namespace hf3fs::meta::server
