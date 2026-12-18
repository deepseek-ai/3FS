#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <folly/container/EvictingCacheMap.h>
#include <folly/hash/Hash.h>
#include <optional>

#include "common/utils/Duration.h"
#include "common/utils/Shards.h"
#include "common/utils/UtcTime.h"
#include "common/utils/Uuid.h"
#include "fbs/meta/Schema.h"

namespace hf3fs::meta::server {

// Best-effort replay of committed sync/close results; eviction or restart permits reexecution.
class ResultCache {
 public:
  static constexpr size_t kNumShards = 64;
  static constexpr size_t kDefaultMaxEntries = 1'000'000;
  static constexpr Duration kMaxTtl = 10_min;

  enum class Method : uint8_t { Sync, Close };

  struct Key {
    Uuid clientId;
    Uuid requestId;
    Method method;
    InodeId inode;
    flat::Uid user;

    bool operator==(const Key &) const = default;
  };

  explicit ResultCache(size_t maxEntries = kDefaultMaxEntries, Duration ttl = kMaxTtl)
      : ttl_(maxEntries ? std::min(ttl, kMaxTtl) : 0_s) {
    if (ttl_ <= 0_s) return;
    for (size_t i = 0; i < kNumShards; ++i) {
      auto quota = maxEntries / kNumShards + (i < maxEntries % kNumShards);
      // folly interprets zero capacity as unlimited; leave zero-quota shards empty.
      if (quota) shards_.withLockAt([&](auto &cache) { cache.emplace(quota); }, i);
    }
  }

  std::optional<meta::Inode> get(const Key &key,
                                 std::optional<SteadyTime> now = std::nullopt,
                                 bool *timesCommitted = nullptr) {
    if (ttl_ <= 0_s || !valid(key)) return std::nullopt;
    return shards_.withLock(
        [&](auto &cache) -> std::optional<meta::Inode> {
          if (!cache) return std::nullopt;
          const auto timestamp = now.value_or(SteadyClock::now());
          auto iter = cache->find(key);
          if (iter == cache->end()) return std::nullopt;
          if (iter->second.expiresAt <= timestamp) {
            cache->erase(iter);
            return std::nullopt;
          }
          if (timesCommitted) *timesCommitted = iter->second.timesCommitted;
          return iter->second.inode;
        },
        key.requestId);
  }

  // Publish only after commit. Hits promote recency, never replace the result or renew expiry.
  bool put(const Key &key,
           const meta::Inode &inode,
           std::optional<SteadyTime> now = std::nullopt,
           bool timesCommitted = true) {
    if (ttl_ <= 0_s || !valid(key) || inode.id != key.inode) return false;
    return shards_.withLock(
        [&](auto &cache) {
          if (!cache) return false;
          const auto timestamp = now.value_or(SteadyClock::now());
          auto iter = cache->find(key);
          if (iter != cache->end()) {
            if (iter->second.expiresAt > timestamp) return false;
            cache->erase(iter);
          }
          cache->set(key, Entry{timestamp + ttl_, inode, timesCommitted});
          return true;
        },
        key.requestId);
  }

  size_t pruneExpired(SteadyTime now = SteadyClock::now()) {
    size_t removed = 0;
    shards_.iterate([&](auto &cache) {
      if (!cache) return;
      // LRU promotion means expiry order differs from recency order: inspect every entry.
      for (auto iter = cache->begin(); iter != cache->end();) {
        if (iter->second.expiresAt <= now) {
          iter = cache->erase(iter);
          ++removed;
        } else {
          ++iter;
        }
      }
    });
    return removed;
  }

  size_t size() const {
    size_t entries = 0;
    shards_.iterate([&](const auto &cache) {
      if (cache) entries += cache->size();
    });
    return entries;
  }

 private:
  struct Entry {
    SteadyTime expiresAt;
    meta::Inode inode;
    bool timesCommitted;
  };

  struct KeyHash {
    size_t operator()(const Key &key) const {
      return folly::hash::hash_combine(key.clientId,
                                       key.requestId,
                                       static_cast<uint8_t>(key.method),
                                       key.inode,
                                       key.user);
    }
  };

  static bool valid(const Key &key) {
    return key.clientId != Uuid::zero() && key.requestId != Uuid::zero() &&
           (key.method == Method::Sync || key.method == Method::Close);
  }

  using Cache = folly::EvictingCacheMap<Key, Entry, KeyHash>;
  const Duration ttl_;
  mutable Shards<std::optional<Cache>, kNumShards> shards_;
};

}  // namespace hf3fs::meta::server
