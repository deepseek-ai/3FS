#include "storage/service/HotChunkCache.h"

#include <folly/small_vector.h>
#include <iterator>

#include "common/monitor/Recorder.h"

namespace hf3fs::storage {
namespace {

constexpr size_t kCleanupEntriesPerShard = 256;
constexpr size_t kCleanupEntriesPerBatch = 64 * kCleanupEntriesPerShard;

monitor::CountRecorder hotChunkCacheHits{"storage.hot_chunk_cache.hits"};
monitor::CountRecorder hotChunkCacheMisses{"storage.hot_chunk_cache.misses"};
monitor::CountRecorder hotChunkCacheStales{"storage.hot_chunk_cache.stales"};
monitor::CountRecorder hotChunkCacheEvicts{"storage.hot_chunk_cache.evicts"};
monitor::CountRecorder hotChunkCacheInserts{"storage.hot_chunk_cache.inserts"};
monitor::CountRecorder hotChunkCachePopulateDrops{"storage.hot_chunk_cache.populate_drops"};
monitor::CountRecorder hotChunkCacheUnreferencedEvictions{"storage.hot_chunk_cache.unreferenced_evictions"};
monitor::CountRecorder hotChunkCacheCleanupScanned{"storage.hot_chunk_cache.cleanup_scanned"};
monitor::LatencyRecorder hotChunkCacheCleanupLatency{"storage.hot_chunk_cache.cleanup_latency"};

}  // namespace

HotChunkCache::HotChunkCache(const Config &config)
    : config_(config),
      shards_(config.shards()) {
  onConfigUpdated_ = config_.addCallbackGuard([this] {
    if (!config_.enable()) {
      clear();
    }
  });
}

HotChunkCache::~HotChunkCache() { stopAndJoin(); }

Result<Void> HotChunkCache::stopAndJoin() {
  if (!stopped_.exchange(true)) {
    onConfigUpdated_.reset();
    clear();
  }
  return Void{};
}

HotChunkCache::EntryPtr HotChunkCache::lookup(std::string_view key, const chunk_engine::Chunk &chunk) {
  if (!enabled()) {
    return nullptr;
  }
  EntryPtr entry;
  bool stale = false;
  {
    auto &shard = getShard(key);
    std::lock_guard lock(shard.mutex);
    // A hit moves its entry to the front. Advance first if this lookup will
    // validate the cursor's entry, so the sweep keeps its position.
    if (shard.cleanupCursor != shard.map.end() && shard.cleanupCursor->first == key) {
      ++shard.cleanupCursor;
    }
    auto it = shard.map.find(key);  // promotes to most-recently-used on hit.
    if (it != shard.map.end()) {
      if (it->second->identity->matches(chunk)) {
        entry = it->second;
      } else {
        stale = true;
        entry = removeLocked(shard, it);
      }
    }
  }
  if (!entry) {
    hotChunkCacheMisses.addSample(1);
    misses_.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }
  if (stale) {
    hotChunkCacheStales.addSample(1);
    stales_.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }
  hotChunkCacheHits.addSample(1);
  hits_.fetch_add(1, std::memory_order_relaxed);
  return entry;
}

bool HotChunkCache::canStore(std::string_view key, uint32_t chunkSize) const {
  return enabled() && itemBytes(key, chunkSize) <= perShardCapacity();
}

bool HotChunkCache::tryBeginPopulate(std::string_view key, uint32_t chunkSize) {
  if (!canStore(key, chunkSize)) {
    return false;
  }
  {
    auto guard = populating_.lock();
    if (guard->size() < config_.max_concurrent_populates()) {
      return guard->emplace(key).second;
    }
  }
  hotChunkCachePopulateDrops.addSample(1);
  return false;
}

void HotChunkCache::finishPopulate(std::string_view key) { populating_.lock()->erase(key); }

void HotChunkCache::insert(std::string_view key, EntryPtr entry) {
  if (!enabled() || entry == nullptr) {
    return;
  }
  const auto entryBytes = itemBytes(key, entry->data.size());
  folly::small_vector<EntryPtr, 2> removed;
  size_t evicted = 0;
  {
    auto &shard = getShard(key);
    std::lock_guard lock(shard.mutex);
    if (!enabled()) {
      return;
    }
    const auto capacity = perShardCapacity();
    if (entryBytes > capacity) {
      return;
    }

    // Replace the old value and evict the least recently used entries until the new value fits.
    if (auto it = shard.map.findWithoutPromotion(key); it != shard.map.end()) {
      removed.push_back(removeLocked(shard, it));
    }
    while (shard.bytes > capacity - entryBytes) {
      removed.push_back(removeLocked(shard, std::prev(shard.map.end())));
      ++evicted;
    }

    shard.map.set(key, std::move(entry));
    shard.bytes += entryBytes;
    totalBytes_.fetch_add(entryBytes, std::memory_order_relaxed);
    totalEntries_.fetch_add(1, std::memory_order_relaxed);
  }
  if (evicted != 0) {
    hotChunkCacheEvicts.addSample(evicted);
  }
  hotChunkCacheInserts.addSample(1);
}

void HotChunkCache::invalidate(std::string_view key) {
  if (totalEntries_.load(std::memory_order_relaxed) == 0) {
    return;
  }
  EntryPtr removed;
  auto &shard = getShard(key);
  std::lock_guard lock(shard.mutex);
  auto it = shard.map.findWithoutPromotion(key);
  if (it != shard.map.end()) {
    removed = removeLocked(shard, it);
  }
}

uint64_t HotChunkCache::evictUnreferenced() {
  if (!enabled() || totalEntries_.load(std::memory_order_relaxed) == 0) {
    return 0;
  }

  const auto started = RelativeTime::now();
  const auto limit = std::min(kCleanupEntriesPerShard, kCleanupEntriesPerBatch / shards_.size());
  uint64_t scanned = 0;
  uint64_t evicted = 0;
  std::vector<EntryPtr> removed;
  for (auto &shard : shards_) {
    {
      std::lock_guard lock(shard.mutex);
      if (!enabled()) {
        break;
      }
      if (shard.cleanupCursor == shard.map.end()) {
        shard.cleanupCursor = shard.map.begin();
      }
      for (size_t checked = 0; checked < limit && shard.cleanupCursor != shard.map.end(); ++checked) {
        auto it = shard.cleanupCursor++;
        ++scanned;
        if (!it->second->identity->expired()) {
          continue;
        }
        removed.push_back(removeLocked(shard, it));
      }
    }
    evicted += removed.size();
    removed.clear();
  }
  hotChunkCacheCleanupScanned.addSample(scanned);
  hotChunkCacheCleanupLatency.addSample(RelativeTime::now() - started);
  if (evicted != 0) {
    hotChunkCacheUnreferencedEvictions.addSample(evicted);
  }
  return evicted;
}

void HotChunkCache::clear() {
  for (auto &shard : shards_) {
    // Detach all entries under the lock and release their buffers after unlocking.
    Shard::Map removed{0};
    std::lock_guard lock(shard.mutex);
    if (shard.map.empty()) {
      continue;
    }
    totalBytes_.fetch_sub(shard.bytes, std::memory_order_relaxed);
    totalEntries_.fetch_sub(shard.map.size(), std::memory_order_relaxed);
    shard.bytes = 0;
    std::swap(removed, shard.map);
    shard.cleanupCursor = shard.map.end();
  }
}

HotChunkCache::EntryPtr HotChunkCache::removeLocked(Shard &shard, Shard::Map::iterator it) {
  if (it == shard.cleanupCursor) {
    ++shard.cleanupCursor;
  }
  auto entry = std::move(it->second);
  const auto bytes = itemBytes(it->first, entry->data.size());
  shard.bytes -= bytes;
  totalBytes_.fetch_sub(bytes, std::memory_order_relaxed);
  totalEntries_.fetch_sub(1, std::memory_order_relaxed);
  shard.map.erase(it);
  return entry;
}

}  // namespace hf3fs::storage
