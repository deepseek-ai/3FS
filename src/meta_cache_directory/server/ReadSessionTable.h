#pragma once

#include <cstddef>
#include <cstdint>
#include <folly/sorted_vector_types.h>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

#include "meta_cache_directory/common/ReadSessionLayout.h"

namespace hf3fs::meta_cache_directory::server {

// The read sessions of one shard: inode key -> last receipt second. Stamps are
// BootClock seconds rounded up, so protection never ends early.
//
// ReadSessionLayout spreads inodes over 2^18 buckets per shard; each bucket is a
// folly::sorted_vector_map<uint32_t, uint32_t>, 8 bytes per inode. Buckets stay
// small, so lookups are a short binary search and inserts a short memmove.
// A full bucket first drops its expired entries and then grows by 1.25x rather
// than the vector's 2x; sweeps trim spare capacity. Lock stripes each cover 256
// contiguous buckets, so a sweep takes one lock per stripe.
class ReadSessionTable {
 public:
  using Bucket = folly::sorted_vector_map<uint32_t, uint32_t>;
  static constexpr uint32_t kStripeShift = 8;

  // An entry with `stamp + ttlSeconds <= now` is expired.
  explicit ReadSessionTable(uint32_t ttlSeconds);

  // Ids must not exceed ReadSessionLayout::kMaxId. A stamp only moves forward.
  void record(std::span<const uint64_t> inodes, uint32_t now);
  // The stamp regardless of expiry, or nullopt when absent.
  std::optional<uint32_t> find(uint64_t inode) const;

  struct Usage {
    size_t entries = 0;
    size_t bytes = 0;  // bucket headers, lock stripes and allocated entry capacity
  };
  // Drops expired entries, trims spare capacity, and reports the remaining usage.
  Usage sweep(uint32_t now);
  // Current usage without sweeping, for tests and diagnostics.
  Usage usage() const;

 private:
  bool expired(uint32_t stamp, uint32_t now) const { return uint64_t(stamp) + ttlSeconds_ <= now; }
  std::mutex &stripe(size_t bucket) const { return stripes_[bucket >> kStripeShift]; }
  void insert(Bucket &bucket, uint32_t key, uint32_t now);
  static void trim(Bucket &bucket);
  size_t fixedBytes() const;

  const uint32_t ttlSeconds_;
  std::vector<Bucket> buckets_;
  std::unique_ptr<std::mutex[]> stripes_;
};

}  // namespace hf3fs::meta_cache_directory::server
