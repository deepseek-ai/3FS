#pragma once

#include <array>
#include <cstdint>
#include <mutex>
#include <sys/stat.h>
#include <utility>

#include "common/utils/RobinHood.h"
#include "common/utils/UtcTime.h"

namespace hf3fs::fuse {

// Observes arrivals, independently of handler scheduling, RPCs and cache policy.
// Hash-only identity is approximate and must never be used to serve requests.
class MetadataRequestObserver {
 public:
  enum class Op { Lookup, Getattr };
  static constexpr size_t kShards = 32;
  static constexpr size_t kBuckets = 10;
  static constexpr auto kBucketWidth = std::chrono::milliseconds(100);

  class Ticket {
   public:
    Ticket(const Ticket &) = delete;
    Ticket &operator=(const Ticket &) = delete;
    Ticket(Ticket &&other) noexcept
        : op_(other.op_),
          tracked_(other.tracked_),
          repeated_(other.repeated_),
          active_(std::exchange(other.active_, false)) {}

    bool tracked() const { return tracked_; }
    bool repeated() const { return repeated_; }
    // Exactly once; errno=0 means success. Error replies have unknown type.
    void finish(int error, mode_t mode = 0);

   private:
    friend class MetadataRequestObserver;
    Ticket(Op op, bool tracked, bool repeated)
        : op_(op),
          tracked_(tracked),
          repeated_(repeated) {}
    Op op_;
    bool tracked_;
    bool repeated_;
    bool active_ = true;
  };

  // Default upper bound: 32 * 10 * 16384 hashes (about 90 MiB with table overhead).
  // A skewed hash distribution can fill an individual shard before this bound.
  explicit MetadataRequestObserver(size_t maxKeysPerShardBucket = 16384)
      : capacity_(maxKeysPerShardBucket) {}
  Ticket begin(Op op, uint64_t keyHash, SteadyTime arrival = SteadyClock::now());
  // Release expired table allocations; return remaining table bytes, excluding
  // the fixed shard/bucket objects and any allocator-retained free memory.
  size_t expire(SteadyTime now = SteadyClock::now());

 private:
  struct Bucket {
    uint64_t epoch = UINT64_MAX;
    robin_hood::unordered_flat_set<uint64_t> hashes;
  };
  struct Shard {
    std::mutex mutex;
    uint64_t newest = 0;
    std::array<Bucket, kBuckets> buckets;
  };
  const size_t capacity_;
  std::array<Shard, kShards> shards_;
};

}  // namespace hf3fs::fuse
