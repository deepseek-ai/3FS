#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <folly/MPMCQueue.h>
#include <folly/Random.h>
#include <folly/Utility.h>
#include <folly/logging/xlog.h>
#include <limits>
#include <memory>
#include <optional>
#include <utility>

#include "common/net/ib/RDMABuf.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Size.h"

namespace hf3fs::meta_cache_directory::client {

// Fixed, pre-registered storage for directory read results. Each shard has its
// own arena and free-index ring. Acquiring a slot never allocates memory,
// registers an MR or waits for another reader. The pool must outlive its leases
// and all submitted reads.
class ReadBufferPool : public folly::NonCopyableNonMovable {
 public:
  using Index = uint32_t;
  static constexpr size_t kSlotBytes = 128;
  static constexpr size_t kWordsPerSlot = kSlotBytes / sizeof(uint64_t);
  static constexpr uint32_t kDefaultShardCount = 8;
  static constexpr size_t kDefaultBytesPerShard = 8 * 1024 * 1024;

  static bool validSize(size_t bytesPerShard) {
    return bytesPerShard >= kSlotBytes && bytesPerShard % kSlotBytes == 0 &&
           bytesPerShard / kSlotBytes <= std::numeric_limits<Index>::max();
  }

  struct Config : ConfigBase<Config> {
    // Fixed arenas and queues allocated at startup. Slots are 128 bytes.
    CONFIG_ITEM(bytes_per_shard, Size(kDefaultBytesPerShard), [](Size v) { return validSize(v.toInt()); });
    CONFIG_ITEM(shards, kDefaultShardCount, ConfigCheckers::checkPositive);
  };

 private:
  struct Shard {
    // Separate registrations also separate RDMABuf view reference counts.
    net::RDMABuf memory;
    // MPMCQueue aligns its counters and the containing shard to cache lines.
    folly::MPMCQueue<Index> free;
  };

 public:
  class Lease : public folly::MoveOnly {
   public:
    Lease(Lease &&other) noexcept
        : shard_(std::exchange(other.shard_, nullptr)),
          index_(other.index_) {}
    Lease &operator=(Lease &&other) noexcept {
      if (this != &other) {
        reset();
        shard_ = std::exchange(other.shard_, nullptr);
        index_ = other.index_;
      }
      return *this;
    }
    ~Lease() { reset(); }

    uint8_t *data() const { return shard_->memory.ptr() + size_t(index_) * kSlotBytes; }
    // Views share the shard's registration, not the slot lease. Keep this lease
    // until every read using a view has consumed its terminal completion.
    net::RDMABuf buffer(size_t offset, size_t bytes) const {
      assert(offset <= kSlotBytes && bytes <= kSlotBytes - offset);
      return shard_->memory.subrange(size_t(index_) * kSlotBytes + offset, bytes);
    }

   private:
    friend class ReadBufferPool;
    Lease(Shard &shard, Index index)
        : shard_(&shard),
          index_(index) {}
    void reset() {
      if (auto *shard = std::exchange(shard_, nullptr)) ReadBufferPool::release(*shard, index_);
    }
    Shard *shard_;
    Index index_;
  };

  explicit ReadBufferPool(const Config &config)
      : ReadBufferPool(config.bytes_per_shard().toInt(), config.shards()) {}

  explicit ReadBufferPool(size_t bytesPerShard = kDefaultBytesPerShard, uint32_t shardCount = kDefaultShardCount)
      : shardCount_(shardCount) {
    XLOGF_IF(FATAL, shardCount_ == 0, "Directory read buffer shard count must be positive");
    XLOGF_IF(FATAL, !validSize(bytesPerShard), "Invalid directory read buffer shard capacity: {}", bytesPerShard);
    shards_ = std::make_unique<Shard[]>(shardCount_);
    const auto slotCount = bytesPerShard / kSlotBytes;
    for (uint32_t shardIndex = 0; shardIndex < shardCount_; ++shardIndex) {
      auto &shard = shards_[shardIndex];
      shard.free = folly::MPMCQueue<Index>(slotCount);
      shard.memory = net::RDMABuf::allocate(bytesPerShard, IBV_ACCESS_LOCAL_WRITE);
      if (!shard.memory) {
        XLOGF(ERR, "Cannot register {} bytes for directory read buffer shard {}", bytesPerShard, shardIndex);
        continue;
      }
      for (size_t index = 0; index < slotCount; ++index) {
        const bool added = shard.free.write(static_cast<Index>(index));
        XLOGF_IF(FATAL, !added, "Cannot initialize directory read buffer ring");
      }
    }
  }
  std::optional<Lease> tryAcquire() {
    // Folly uses a thread-local PRNG, without a shared selection counter.
    auto shardIndex = folly::Random::rand32(shardCount_);
    for (uint32_t checked = 0; checked < shardCount_; ++checked) {
      auto &shard = shards_[shardIndex];
      Index index;
      // read() does not wait for an in-progress enqueue. Try each shard at most
      // once so one busy ring need not force a cache bypass.
      if (shard.free.read(index)) return Lease(shard, index);
      if (++shardIndex == shardCount_) shardIndex = 0;
    }
    return std::nullopt;
  }

 private:
  static void release(Shard &shard, Index index) {
    // Return to the owning shard, including after a coroutine changes threads.
    // A checked-out slot guarantees capacity. This can synchronize with an
    // in-progress dequeue, but never waits for another buffer to return.
    const bool returned = shard.free.writeIfNotFull(index);
    XLOGF_IF(FATAL, !returned, "Directory read buffer returned twice: {}", index);
  }

  const uint32_t shardCount_;
  std::unique_ptr<Shard[]> shards_;
};

}  // namespace hf3fs::meta_cache_directory::client
