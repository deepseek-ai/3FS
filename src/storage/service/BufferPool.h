#pragma once

#include <folly/IntrusiveList.h>
#include <folly/Synchronized.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/fibers/Semaphore.h>
#include <limits>

#include "common/net/ib/RDMABuf.h"
#include "common/utils/CPUExecutorGroup.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/ConstructLog.h"
#include "common/utils/RobinHood.h"
#include "common/utils/Size.h"

namespace hf3fs::storage {

class BufferPool {
 public:
  class Config : public ConfigBase<Config> {
    CONFIG_ITEM(rdmabuf_size, 4_MB);
    CONFIG_ITEM(rdmabuf_count, 1024u);
    CONFIG_ITEM(big_rdmabuf_size, 64_MB);
    CONFIG_ITEM(big_rdmabuf_count, 64u);
    CONFIG_ITEM(update_reserve_ratio, 0.125, [](double value) { return value >= 0.0 && value < 1.0; });
  };
  BufferPool(const Config &config)
      : config_(config) {}

  Result<Void> init(CPUExecutorGroup &executor);

  struct PreAllocation {
    uint32_t bufCount16MiB = 0;
    uint32_t bufCount64MiB = 0;
    uint32_t offset16MiB = 16_MB;
    uint32_t offset64MiB = 64_MB;

    void add(uint32_t size);
  };

  class Allocation {
   public:
    Allocation() = default;
    explicit Allocation(BufferPool &pool, uint32_t bufCount16MiB, uint32_t bufCount64MiB)
        : pool_(&pool),
          bufCount16MiB_(bufCount16MiB),
          bufCount64MiB_(bufCount64MiB) {}
    Allocation(const Allocation &) = delete;
    Allocation(Allocation &&other) { *this = std::move(other); }
    Allocation &operator=(Allocation &&other) {
      reset();
      pool_ = std::exchange(other.pool_, nullptr);
      bufCount16MiB_ = other.bufCount16MiB_;
      bufCount64MiB_ = other.bufCount64MiB_;
      indices16MiB_ = std::move(other.indices16MiB_);
      indices64MiB_ = std::move(other.indices64MiB_);
      offset16MiB_ = std::move(other.offset16MiB_);
      offset64MiB_ = std::move(other.offset64MiB_);
      return *this;
    }

    ~Allocation() { reset(); }

    Result<net::RDMABuf> allocate(uint32_t size);

    void reset();

   private:
    friend class BufferPool;
    BufferPool *pool_{};
    uint32_t bufCount16MiB_{};
    uint32_t bufCount64MiB_{};
    std::vector<uint32_t> indices16MiB_{};
    std::vector<uint32_t> indices64MiB_{};
    // <current_index, current_offset>.
    std::pair<uint32_t, uint32_t> offset16MiB_{};
    std::pair<uint32_t, uint32_t> offset64MiB_{};
  };

  enum class AllocationType { Normal, Update };

  CoTryTask<Allocation> allocate(uint32_t bufCount16MiB, uint32_t bufCount64MiB, AllocationType type);

  void clear(CPUExecutorGroup &executor);

 protected:
  void deallocate(std::vector<uint32_t> indices16MiB, std::vector<uint32_t> indices64MiB);

 private:
  ConstructLog<"storage::BufferPool"> constructLog_;
  const Config &config_;
  std::vector<net::RDMABuf> buffers_;

  struct Waiter {
    explicit Waiter(BufferPool &pool, uint32_t bufCount16MiB, uint32_t bufCount64MiB, AllocationType type)
        : allocation(pool, bufCount16MiB, bufCount64MiB),
          type(type) {}
    Waiter(const Waiter &) = delete;
    Waiter &operator=(const Waiter &) = delete;

    folly::coro::Baton baton;
    Allocation allocation;
    AllocationType type;
    uint64_t sequence{};
    bool cancelled{};
    folly::SafeIntrusiveListHook hook;
  };

  struct State {
    struct Arena {
      uint32_t bufferCount_{};
      uint32_t freeCount16MiB_{};
      std::map<uint32_t, uint8_t> freeIndices16MiB_;
      std::vector<uint32_t> freeIndices64MiB_;

      bool allocatable(const Allocation &allocation) const;
      void allocate(Allocation &allocation);
      void allocate64MiB(Allocation &allocation, uint32_t count);
      void allocate16MiB(Allocation &allocation, uint32_t count);
      void deallocate16MiB(uint32_t index);
    };

    Arena shared_;
    Arena update_;
    folly::CountedIntrusiveList<Waiter, &Waiter::hook> normalQueue_;
    folly::CountedIntrusiveList<Waiter, &Waiter::hook> updateQueue_;
    uint64_t nextSequence_{};

    bool allocatable(const Allocation &allocation, AllocationType type) const;
    void allocate(Allocation &allocation, AllocationType type);
    void enqueue(Waiter &waiter);
    void erase(Waiter &waiter);
    bool allocateNext();
    void drain();
  };
  folly::Synchronized<State, std::mutex> state_;
};

}  // namespace hf3fs::storage
