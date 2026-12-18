#pragma once

#include <algorithm>
#include <atomic>
#include <folly/FBString.h>
#include <folly/Synchronized.h>
#include <folly/container/EvictingCacheMap.h>
#include <folly/container/F14Set.h>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "chunk_engine/src/cxx.rs.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/ConstructLog.h"
#include "common/utils/Duration.h"
#include "common/utils/Size.h"
#include "fbs/storage/Common.h"

namespace hf3fs::storage {

// The Rust Weak keeps the original Arc allocation's identity unique. The cached
// bytes have their own lifetime and a reader holds its own physical chunk reference.
struct HotChunkCacheEntry {
  HotChunkCacheEntry(std::string data, rust::Box<chunk_engine::WeakChunk> identity)
      : data(std::move(data)),
        identity(std::move(identity)) {}

  std::string data;
  rust::Box<chunk_engine::WeakChunk> identity;
};

// A server-wide, sharded LRU cache holding full chunk contents to mitigate disk read hotspots.
// By default, the storage server's top-k read statistics (`Components::topChunks`) drive
// admission. A positive `admission_read_ratio` selects admission by read coverage.
// Population requires no background IO threads: the admitting read job is expanded to cover
// the whole chunk, the AioReadWorker reads it as usual (verified against the whole-chunk
// checksum), and the content is inserted at the end of batchRead.
class HotChunkCache {
 public:
  struct Config : ConfigBase<Config> {
    CONFIG_HOT_UPDATED_ITEM(enable, false);
    // total cache capacity in bytes, shared by all disks/targets on this server.
    CONFIG_HOT_UPDATED_ITEM(capacity, 4_GB);
    // chunks larger than this size are never cached.
    CONFIG_HOT_UPDATED_ITEM(max_chunk_size, 4_MB);
    // estimated read count (within one top_chunks interval) required to admit a chunk.
    CONFIG_HOT_UPDATED_ITEM(admission_read_count, 100u);
    // A positive value requires the read to cover at least this fraction of the chunk.
    // Zero uses the TopK read-count threshold.
    CONFIG_HOT_UPDATED_ITEM(admission_read_ratio, 0.0, [](double ratio) { return ratio >= 0.0 && ratio <= 1.0; });
    // max number of concurrent expanded (whole-chunk) populate reads.
    CONFIG_HOT_UPDATED_ITEM(max_concurrent_populates, 64u);
    // Interval between batches of checks for expired chunk identities.
    // Zero disables periodic cleanup.
    CONFIG_HOT_UPDATED_ITEM(cleanup_interval, 1_s, [](auto interval) { return interval >= 0_s; });
    // number of LRU shards, each using an equal share of the cache capacity.
    CONFIG_ITEM(shards, 64u, [](auto v) { return v >= 1 && v <= 1024; });
  };

  using EntryPtr = std::shared_ptr<const HotChunkCacheEntry>;

  explicit HotChunkCache(const Config &config);
  ~HotChunkCache();

  const Config &config() const { return config_; }

  bool enabled() const { return !stopped_ && config_.enable() && config_.capacity() > 0; }

  static folly::fbstring makeKey(ChainId chainId, const ChunkId &chunkId) {
    const auto &chunk = chunkId.data();
    folly::fbstring key;
    key.reserve(sizeof(chainId) + chunk.size());
    key.append(reinterpret_cast<const char *>(&chainId), sizeof(chainId));
    key.append(chunk.data(), chunk.size());
    return key;
  }

  // The caller holds its read reference throughout lookup. Erase a cached copy
  // whose identity differs from the chunk selected for this request.
  EntryPtr lookup(std::string_view key, const chunk_engine::Chunk &chunk);

  // Check whether the entry fits before expanding a read or copying its bytes.
  bool canStore(std::string_view key, uint32_t chunkSize) const;

  // try to acquire the (deduplicated, bounded) right to populate the given chunk: returns true
  // if the caller should expand its read job to the whole chunk and insert the content later.
  // every successful call must be paired with `finishPopulate` (whether or not the population
  // succeeded).
  bool tryBeginPopulate(std::string_view key, uint32_t chunkSize);
  void finishPopulate(std::string_view key);

  // erase an entry (called on chunk update to release the stale copy promptly).
  void invalidate(std::string_view key);

  // insert an entry, evicting LRU entries when over capacity.
  void insert(std::string_view key, EntryPtr entry);

  // Scan a bounded batch for entries whose source Chunk has lost its last strong reference.
  uint64_t evictUnreferenced();

  void clear();

  Result<Void> stopAndJoin();

  uint64_t totalBytes() const { return totalBytes_.load(std::memory_order_relaxed); }
  uint64_t totalEntries() const { return totalEntries_.load(std::memory_order_relaxed); }
  uint64_t hitCount() const { return hits_.load(std::memory_order_relaxed); }
  uint64_t missCount() const { return misses_.load(std::memory_order_relaxed); }
  uint64_t staleCount() const { return stales_.load(std::memory_order_relaxed); }

 private:
  struct Shard {
    using Map = folly::EvictingCacheMap<std::string, EntryPtr>;

    std::mutex mutex;
    // LRU map from folly; max size 0 disables its count-based eviction -- we evict manually
    // by accumulated bytes (see `insert`).
    Map map{0};
    // Next entry to check in MRU-to-LRU order, or end() between sweeps.
    Map::iterator cleanupCursor = map.end();
    uint64_t bytes = 0;
  };

  static uint64_t itemBytes(std::string_view key, uint64_t chunkSize) {
    constexpr uint64_t kPerEntryOverhead = 128;
    return key.size() + chunkSize + kPerEntryOverhead;
  }

  Shard &getShard(std::string_view key) { return shards_[std::hash<std::string_view>{}(key) % shards_.size()]; }

  uint64_t perShardCapacity() const { return std::max<uint64_t>(uint64_t(config_.capacity()) / shards_.size(), 1); }

  // Detach an entry and update the accounting while holding the shard lock.
  EntryPtr removeLocked(Shard &shard, Shard::Map::iterator it);

  ConstructLog<"storage::HotChunkCache"> constructLog_;
  const Config &config_;
  std::unique_ptr<ConfigCallbackGuard> onConfigUpdated_;
  std::vector<Shard> shards_;
  folly::Synchronized<folly::F14FastSet<std::string>, std::mutex> populating_;
  std::atomic<uint64_t> totalBytes_{};
  std::atomic<uint64_t> totalEntries_{};
  std::atomic<uint64_t> hits_{};
  std::atomic<uint64_t> misses_{};
  std::atomic<uint64_t> stales_{};
  std::atomic<bool> stopped_{false};
};

}  // namespace hf3fs::storage
