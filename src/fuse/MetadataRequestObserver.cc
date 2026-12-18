#include "MetadataRequestObserver.h"

#include <algorithm>
#include <cerrno>
#include <folly/hash/Hash.h>

#include "common/monitor/Recorder.h"

namespace hf3fs::fuse {
namespace {
monitor::CountRecorder requests("fuse.metadata_observer.requests");
monitor::CountRecorder repeatedRequests("fuse.metadata_observer.repeated");
monitor::CountRecorder untracked("fuse.metadata_observer.untracked");

std::string opName(MetadataRequestObserver::Op op) {
  return op == MetadataRequestObserver::Op::Lookup ? "lookup" : "getattr";
}
}  // namespace

MetadataRequestObserver::Ticket MetadataRequestObserver::begin(Op op, uint64_t keyHash, SteadyTime arrival) {
  const uint64_t epoch = arrival.time_since_epoch() / kBucketWidth;
  const uint64_t hash = folly::hash::hash_combine(static_cast<int>(op), keyHash);
  auto &shard = shards_[hash % kShards];
  const char *skipReason = nullptr;
  bool isRepeated = false;
  {
    std::lock_guard lock(shard.mutex);
    shard.newest = std::max(shard.newest, epoch);
    if (shard.newest - epoch >= kBuckets) {
      skipReason = "expired";  // A callback was descheduled for a full ring.
    } else {
      auto &bucket = shard.buckets[epoch % kBuckets];
      if (bucket.epoch != epoch) {
        bucket.hashes.clear();
        bucket.epoch = epoch;
      }
      if (bucket.hashes.contains(hash)) {
        isRepeated = true;
      } else if (bucket.hashes.size() >= capacity_) {
        skipReason = "capacity";
      } else {
        bucket.hashes.insert(hash);
      }
    }
  }
  if (skipReason) {
    untracked.addSample(1, {{monitor::TagKey::kIo, opName(op)}, {monitor::TagKey::kTag, skipReason}});
  }
  return Ticket(op, skipReason == nullptr, isRepeated);
}

size_t MetadataRequestObserver::expire(SteadyTime now) {
  const uint64_t epoch = now.time_since_epoch() / kBucketWidth;
  size_t bytes = 0;
  for (auto &shard : shards_) {
    // Destroy the detached tables after releasing the lock, so freeing a large
    // bucket does not hold up request admission on this shard.
    std::array<robin_hood::unordered_flat_set<uint64_t>, kBuckets> expired;
    {
      std::lock_guard lock(shard.mutex);
      shard.newest = std::max(shard.newest, epoch);
      for (size_t i = 0; i < kBuckets; ++i) {
        auto &bucket = shard.buckets[i];
        if (bucket.epoch != UINT64_MAX && shard.newest - bucket.epoch >= kBuckets) {
          bucket.hashes.swap(expired[i]);
          bucket.epoch = UINT64_MAX;
        }
        const auto &hashes = bucket.hashes;
        if (hashes.mask()) {
          bytes += hashes.calcNumBytesTotal(hashes.calcNumElementsWithBuffer(hashes.mask() + 1));
        }
      }
    }
  }
  return bytes;
}

void MetadataRequestObserver::Ticket::finish(int error, mode_t mode) {
  if (!std::exchange(active_, false)) return;
  std::string type = "unknown";
  if (!error) {
    type = S_ISREG(mode) ? "file" : S_ISDIR(mode) ? "dir" : S_ISLNK(mode) ? "symlink" : "other";
  }
  const monitor::TagSet tags{{monitor::TagKey::kIo, opName(op_)},
                             {monitor::TagKey::kTag, type},
                             {monitor::TagKey::kStatusCode,
                              !error            ? "success"
                              : error == ENOENT ? "not_found"
                                                : "error"}};
  requests.addSample(1, tags);
  if (repeated_) repeatedRequests.addSample(1, tags);
}

}  // namespace hf3fs::fuse
