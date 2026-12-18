#include "meta/components/AtimeTracker.h"

#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/hash/Hash.h>
#include <folly/logging/xlog.h>

#include "common/kv/WithTransaction.h"
#include "common/monitor/Recorder.h"
#include "fdb/FDBRetryStrategy.h"
#include "meta/store/Inode.h"

namespace hf3fs::meta::server {

namespace {
// Incoming updates
monitor::CountRecorder atimeReceived("meta_server.atime_received");
monitor::CountRecorder atimeDedupFiltered("meta_server.atime_dedup_filtered");
monitor::CountRecorder atimeBufferDropped("meta_server.atime_buffer_dropped");

// Flush metrics
monitor::CountRecorder atimeFlushTotal("meta_server.atime_flush_total");
monitor::CountRecorder atimeFlushedInodes("meta_server.atime_flushed_inodes");
monitor::CountRecorder atimeUpdated("meta_server.atime_updated");
monitor::CountRecorder atimeSkippedNotFound("meta_server.atime_skipped_not_found");
monitor::CountRecorder atimeSkippedRecent("meta_server.atime_skipped_recent");
monitor::CountRecorder atimeBatchCommitted("meta_server.atime_batch_committed");
monitor::CountRecorder atimeBatchFailed("meta_server.atime_batch_failed");
monitor::LatencyRecorder atimeFlushLatency("meta_server.atime_flush_latency");

// Buffer and deduplication gauges
monitor::ValueRecorder atimeBufferSize("meta_server.atime_buffer_size");
monitor::ValueRecorder atimeDedupSize("meta_server.atime_dedup_size");
monitor::ValueRecorder atimeEstimatedUnique("meta_server.atime_estimated_unique");
}  // namespace

// --- Buffer ---

size_t AtimeTracker::bufferSize() {
  size_t total = 0;
  buffer_.iterate([&](BufferSet &set) { total += set.size(); });
  return total;
}

void AtimeTracker::addInodes(const std::vector<InodeId> &inodes) {
  auto maxPerShard = config_.max_buffer_entries() / kNumShards;
  auto now = UtcClock::now();

  atimeReceived.addSample(inodes.size());

  std::array<std::vector<InodeId>, kNumShards> perShard;
  size_t dedupFiltered = 0;
  for (auto id : inodes) {
    if (isDedupRecent(id)) {
      ++dedupFiltered;
      continue;
    }
    addToSample(id, now);
    perShard[buffer_.position(id)].push_back(id);
  }
  atimeDedupFiltered.addSample(dedupFiltered);

  for (size_t i = 0; i < kNumShards; i++) {
    if (perShard[i].empty()) continue;
    buffer_.withLockAt(
        [&](BufferSet &set) {
          for (auto id : perShard[i]) {
            if (set.size() >= maxPerShard) {
              atimeBufferDropped.addSample(1);
              continue;
            }
            set.insert(id);
          }
        },
        i);
  }
}

// --- Dedup ---

int64_t AtimeTracker::getBucketId(UtcTime t) const {
  auto intervalSecs =
      std::max(int64_t{1}, std::chrono::duration_cast<std::chrono::seconds>(config_.dedup_interval()).count());
  return t.toSeconds() / intervalSecs;
}

bool AtimeTracker::isDedupRecent(InodeId id) {
  auto minBucketId = getBucketId(UtcClock::now()) - 1;
  bool found = false;
  dedupBuckets_.forEach([&](TimeBucket &bucket) {
    if (!found && bucket.bucketId.load(std::memory_order_relaxed) >= minBucketId) found = bucket.contains(id);
  });
  return found;
}

void AtimeTracker::markDeduped(InodeId id, UtcTime now) {
  dedupBuckets_.current(getBucketId(now)).insert(id, config_.max_dedup_entries());
}

// --- Sampling ---

bool AtimeTracker::shouldSample(InodeId id) const { return std::hash<InodeId>{}(id) % config_.sampling_rate() == 0; }

void AtimeTracker::addToSample(InodeId id, UtcTime now) {
  if (!shouldSample(id)) return;
  sampleBuckets_.current(getBucketId(now)).insert(id, config_.max_sample_entries());
}

size_t AtimeTracker::currentSampleSize() {
  size_t size = 0;
  auto curBucketId = getBucketId(UtcClock::now());
  sampleBuckets_.forEach([&](TimeBucket &sb) {
    if (sb.bucketId.load(std::memory_order_relaxed) == curBucketId) size = sb.count.load(std::memory_order_relaxed);
  });
  return size;
}

// --- Lifecycle ---

void AtimeTracker::start(CPUExecutorGroup &exec) {
  XLOGF(INFO, "AtimeTracker start");
  runner_ = std::make_unique<BackgroundRunner>(&exec.pickNext());
  runner_->start("AtimeFlush", [this]() -> CoTask<void> { co_await tick(); }, config_.check_interval_getter());
}

void AtimeTracker::stopAndJoin() {
  if (runner_) {
    XLOGF(INFO, "AtimeTracker stopping, flushing remaining buffer");
    folly::coro::blockingWait(runner_->stopAll());
    runner_.reset();

    try {
      folly::coro::blockingWait(doFlush(/*bestEffort=*/true));
    } catch (const std::exception &e) {
      XLOGF(WARN, "AtimeTracker final flush failed: {}", e.what());
    }
    XLOGF(INFO, "AtimeTracker stopped");
  }
}

// --- Tick / Flush ---

CoTask<void> AtimeTracker::tick() {
  auto now = UtcClock::now();
  auto count = bufferSize();
  auto lastFlush = UtcTime::fromMicroseconds(lastFlushTimeUs_.load(std::memory_order_relaxed));
  bool shouldFlush = config_.enable() && ((count >= config_.flush_min_count()) ||
                                          (count > 0 && (now - lastFlush) >= config_.flush_max_delay()));

  atimeBufferSize.set(count);
  atimeEstimatedUnique.set(currentSampleSize() * config_.sampling_rate());
  size_t dedupSize = 0;
  auto minBucketId = getBucketId(now) - 1;
  dedupBuckets_.forEach([&](TimeBucket &b) {
    if (b.bucketId.load(std::memory_order_relaxed) >= minBucketId) dedupSize += b.count.load(std::memory_order_relaxed);
  });
  atimeDedupSize.set(dedupSize);

  if (!shouldFlush) co_return;

  atimeFlushTotal.addSample(1);
  auto begin = SteadyClock::now();
  co_await doFlush();
  atimeFlushLatency.addSample(SteadyClock::now() - begin);
  lastFlushTimeUs_.store(UtcClock::now().toMicroseconds(), std::memory_order_relaxed);
}

CoTask<void> AtimeTracker::doFlush(bool bestEffort) {
  auto now = UtcClock::now();
  auto concurrency = config_.flush_concurrency();

  size_t total = 0;
  std::vector<BufferSet> drainedShards;
  for (size_t i = 0; i < kNumShards; i++) {
    BufferSet shard;
    buffer_.withLockAt([&](BufferSet &set) { shard.swap(set); }, i);
    if (shard.empty()) continue;
    total += shard.size();
    drainedShards.push_back(std::move(shard));
  }

  if (drainedShards.empty()) co_return;

  atimeFlushedInodes.addSample(total);

  // Dry runs drain the buffer and still deduplicate updates, but skip FDB writes.
  if (config_.dry_run()) {
    XLOGF(INFO, "atime flush (dry_run): {} inodes drained", total);
    for (auto &shard : drainedShards) {
      for (auto id : shard) {
        markDeduped(id, now);
      }
    }
    co_return;
  }

  auto flushAtime = now.castGranularity(config_.atime_granularity());
  XLOGF(INFO, "atime flush: {} inodes, atime={}", total, flushAtime);

  std::vector<CoTask<void>> tasks;
  for (auto &shard : drainedShards) {
    tasks.push_back(flushSet(std::move(shard), flushAtime, now, bestEffort));
  }

  co_await folly::coro::collectAllWindowed(std::move(tasks), concurrency);
}

CoTask<void> AtimeTracker::flushSet(BufferSet inodes, UtcTime flushAtime, UtcTime now, bool bestEffort) {
  auto batchSize = config_.flush_batch_size();

  std::vector<InodeId> batch;
  batch.reserve(batchSize);

  for (auto inodeId : inodes) {
    if (isDedupRecent(inodeId)) continue;
    batch.push_back(inodeId);

    if (batch.size() >= batchSize) {
      co_await flushBatch(batch, flushAtime, now, bestEffort);
      batch.clear();
    }
  }

  if (!batch.empty()) {
    co_await flushBatch(batch, flushAtime, now, bestEffort);
  }
}

CoTask<void> AtimeTracker::flushBatch(const std::vector<InodeId> &batch,
                                      UtcTime flushAtime,
                                      UtcTime now,
                                      bool bestEffort) {
  auto minInterval = config_.relatime_threshold();
  auto loadConcurrency = config_.flush_load_concurrency();
  auto &retryConfig = config_.retry_transaction();
  auto retryCount = bestEffort ? 0u : retryConfig.max_retry_count();
  auto strategy = kv::FDBRetryStrategy({retryConfig.max_backoff(), retryCount, false});
  auto txn = kvEngine_->createReadWriteTransaction();

  size_t updated = 0;
  size_t skippedNotFound = 0;
  size_t skippedRecent = 0;

  auto result = co_await kv::WithTransaction(strategy).run(
      std::move(txn),
      [&](kv::IReadWriteTransaction &txn) -> CoTryTask<Void> {
        updated = 0;
        skippedNotFound = 0;
        skippedRecent = 0;

        std::vector<CoTryTask<std::optional<Inode>>> loadTasks;
        loadTasks.reserve(batch.size());
        for (auto id : batch) {
          loadTasks.push_back(Inode::load(txn, id));
        }
        auto loadResults = co_await folly::coro::collectAllWindowed(std::move(loadTasks), loadConcurrency);

        for (size_t i = 0; i < batch.size(); i++) {
          auto &loadResult = loadResults[i];

          if (!loadResult || !loadResult->has_value()) {
            ++skippedNotFound;
            continue;
          }

          auto &inode = loadResult->value();
          if (!inode.needsAtimeUpdate(flushAtime, minInterval)) {
            ++skippedRecent;
            continue;
          }

          inode.atime = flushAtime;
          CO_RETURN_ON_ERROR(co_await inode.store(txn));
          ++updated;
        }

        co_return Void{};
      });

  if (!result) {
    XLOGF(WARN, "atime flush batch failed after retries: {}", result.error());
    atimeBatchFailed.addSample(1);
    co_return;
  }

  atimeBatchCommitted.addSample(1);
  atimeUpdated.addSample(updated);
  atimeSkippedNotFound.addSample(skippedNotFound);
  atimeSkippedRecent.addSample(skippedRecent);

  for (auto id : batch) {
    markDeduped(id, now);
  }
}

}  // namespace hf3fs::meta::server
