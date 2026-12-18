#pragma once

#include <cstdint>

#include "meta_cache_directory/common/Protocol.h"

namespace hf3fs::meta_cache_directory {

// Read sessions record which inodes clients still have open, so ordinary GC can
// postpone their reclamation. Each inode is owned by exactly one directory
// shard; Meta forwards reports and GC queries there.
//
// A real inode id has 57 significant bits. Its low 25 bits are uniform over
// allocation batches but may repeat strides (for example directories and files
// created alternately), so they pass through a fixed bijection. The top 7 bits
// of the result select the shard, the other 18 a bucket within it, and the
// remaining high 32 id bits are the key stored in that bucket. Because
// (shard, bucket, key) maps back to exactly one inode, answers are exact.
//
// Like the cache bucket mapping, this is a cluster-wide contract: changing it
// requires a new format version.
struct ReadSessionLayout {
  static constexpr uint32_t kIdBits = 57;
  static constexpr uint32_t kPartitionBits = 25;
  static constexpr uint32_t kBucketBits = kPartitionBits - Layout::shardBits;
  static constexpr uint64_t kMaxId = (uint64_t{1} << kIdBits) - 1;
  static_assert(kIdBits - kPartitionBits == 32, "read-session keys are 32-bit");

  static constexpr uint64_t bucketsPerShard() { return uint64_t{1} << kBucketBits; }

  struct Location {
    uint32_t shard = 0;
    uint32_t bucket = 0;  // within the shard
    uint32_t key = 0;
  };

  // A bijection on 25-bit values: xor-shifts and odd multiplications modulo 2^25.
  static constexpr uint32_t permute(uint32_t x) {
    constexpr uint64_t mask = (uint64_t{1} << kPartitionBits) - 1;
    uint64_t v = x & mask;
    v ^= v >> 12;
    v = (v * 0x9E3779B97F4A7C15ull) & mask;
    v ^= v >> 13;
    v = (v * 0xBF58476D1CE4E5B9ull) & mask;
    v ^= v >> 12;
    return static_cast<uint32_t>(v);
  }

  // `id` must not exceed kMaxId.
  static constexpr Location locate(uint64_t id) {
    const auto partition = permute(static_cast<uint32_t>(id & ((uint64_t{1} << kPartitionBits) - 1)));
    return Location{partition >> kBucketBits,
                    partition & static_cast<uint32_t>(bucketsPerShard() - 1),
                    static_cast<uint32_t>(id >> kPartitionBits)};
  }
  static constexpr uint32_t shardOf(uint64_t id) { return locate(id).shard; }
};

}  // namespace hf3fs::meta_cache_directory
