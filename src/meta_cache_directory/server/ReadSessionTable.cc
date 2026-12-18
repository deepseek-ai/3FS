#include "meta_cache_directory/server/ReadSessionTable.h"

#include <algorithm>

namespace hf3fs::meta_cache_directory::server {

ReadSessionTable::ReadSessionTable(uint32_t ttlSeconds)
    : ttlSeconds_(ttlSeconds),
      buckets_(ReadSessionLayout::bucketsPerShard()),
      stripes_(std::make_unique<std::mutex[]>(ReadSessionLayout::bucketsPerShard() >> kStripeShift)) {}

size_t ReadSessionTable::fixedBytes() const {
  return buckets_.size() * sizeof(Bucket) + (buckets_.size() >> kStripeShift) * sizeof(std::mutex);
}

void ReadSessionTable::insert(Bucket &bucket, uint32_t key, uint32_t now) {
  if (bucket.size() == bucket.capacity()) {
    // Reclaim expired entries of a bucket that is being written anyway before allocating more.
    // `now` is a receipt stamp, rounded up, so the true time may be up to a second earlier:
    // keep entries that expire exactly at `now`.
    erase_if(bucket, [&](const auto &entry) { return uint64_t(entry.second) + ttlSeconds_ < now; });
    // Grow by 1.25x instead of the vector's 2x to bound spare capacity.
    if (bucket.size() == bucket.capacity()) bucket.reserve(bucket.size() + std::max<size_t>(bucket.size() / 4, 4));
  }
  bucket.emplace_hint(bucket.lower_bound(key), key, now);
}

void ReadSessionTable::record(std::span<const uint64_t> inodes, uint32_t now) {
  for (auto inode : inodes) {
    const auto location = ReadSessionLayout::locate(inode);
    std::lock_guard lock(stripe(location.bucket));
    auto &bucket = buckets_[location.bucket];
    auto it = bucket.find(location.key);
    if (it == bucket.end()) {
      insert(bucket, location.key, now);
    } else if (it->second < now) {
      // Reports may take the lock in a different order from their stamps.
      it->second = now;
    }
  }
}

std::optional<uint32_t> ReadSessionTable::find(uint64_t inode) const {
  const auto location = ReadSessionLayout::locate(inode);
  std::lock_guard lock(stripe(location.bucket));
  const auto &bucket = buckets_[location.bucket];
  auto it = bucket.find(location.key);
  if (it == bucket.end()) return std::nullopt;
  return it->second;
}

void ReadSessionTable::trim(Bucket &bucket) {
  const auto size = bucket.size();
  if (size == 0) {
    Bucket().swap(bucket);
  } else if (bucket.capacity() > size + std::max<size_t>(size / 4, 4)) {
    // Shrink only past one growth step, so a stable bucket is not reallocated every sweep.
    bucket.shrink_to_fit();
  }
}

ReadSessionTable::Usage ReadSessionTable::sweep(uint32_t now) {
  Usage usage{0, fixedBytes()};
  constexpr size_t kPerStripe = size_t{1} << kStripeShift;
  for (size_t begin = 0; begin < buckets_.size(); begin += kPerStripe) {
    std::lock_guard lock(stripe(begin));
    for (size_t i = begin; i < begin + kPerStripe; ++i) {
      auto &bucket = buckets_[i];
      if (bucket.capacity() == 0) continue;
      erase_if(bucket, [&](const auto &entry) { return expired(entry.second, now); });
      trim(bucket);
      usage.entries += bucket.size();
      usage.bytes += bucket.capacity() * sizeof(Bucket::value_type);
    }
  }
  return usage;
}

ReadSessionTable::Usage ReadSessionTable::usage() const {
  Usage usage{0, fixedBytes()};
  constexpr size_t kPerStripe = size_t{1} << kStripeShift;
  for (size_t begin = 0; begin < buckets_.size(); begin += kPerStripe) {
    std::lock_guard lock(stripe(begin));
    for (size_t i = begin; i < begin + kPerStripe; ++i) {
      usage.entries += buckets_[i].size();
      usage.bytes += buckets_[i].capacity() * sizeof(Bucket::value_type);
    }
  }
  return usage;
}

}  // namespace hf3fs::meta_cache_directory::server
