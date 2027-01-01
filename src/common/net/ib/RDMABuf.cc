#include "RDMABuf.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <folly/Likely.h>
#include <folly/experimental/coro/Mutex.h>
#include <folly/experimental/coro/Timeout.h>
#include <folly/logging/xlog.h>
#include <memory>
#include <mutex>
#include <unistd.h>
#include <utility>
#include <vector>

#include "common/monitor/Recorder.h"
#include "common/net/ib/IBDevice.h"
#include "memory/common/GlobalMemoryAllocator.h"

namespace hf3fs::net {

namespace {
monitor::CountRecorder rdmaBufMem("common.ib.rdma_buf_mem", {}, false);
}

/** RDMABuf */
#ifndef NDEBUG
bool RDMABuf::injectFailure = false;
#endif

void RDMABuf::Inner::deallocate(Inner *ptr) {
  if (ptr) {
    auto pool = ptr->pool_.lock();
    if (pool) {
      pool->deallocate(ptr);
      return;
    }
  }
  delete ptr;
}

RDMABuf RDMABuf::allocate(size_t size, std::weak_ptr<RDMABufPool> pool) {
  auto inner = std::make_unique<Inner>(std::move(pool), size);
  return inner->init() == 0 ? RDMABuf(inner.release()) : RDMABuf{};
}

RDMABuf RDMABuf::allocate(size_t size, int accessFlags) {
  auto inner = std::make_shared<Inner>(size, accessFlags);
  return inner->init() == 0 ? RDMABuf(std::move(inner)) : RDMABuf{};
}

RDMABuf RDMABuf::createFromUserBuffer(uint8_t *buf, size_t len) {
  auto inner = std::make_shared<Inner>(buf, len);
  return inner->registerMemory() == 0 ? RDMABuf(std::move(inner)) : RDMABuf{};
}

RDMABuf RDMABuf::createFromDmaBuf(uint8_t *address,
                                  size_t size,
                                  int fd,
                                  RDMAAffinity affinity,
                                  std::shared_ptr<CudaContext> cuda) {
  if (!address || !size || fd < 0 || !cuda || !affinity.allowed) return {};
  auto inner = std::make_shared<Inner>(address, size);
  inner->cuda = std::move(cuda);
  inner->affinity = affinity;
  return inner->registerMemory(fd) == 0 ? RDMABuf(std::move(inner)) : RDMABuf{};
}

RDMABuf::Inner::~Inner() {
  XLOGF(DBG, "RDMABuf free and deregister, ptr {}", (void *)ptr_);
  for (const auto &dev : devices_) {
    auto ret = dev->deregMemory(mrs_[dev->id()]);
    XLOGF_IF(DFATAL, UNLIKELY(ret != 0), "RDMABuf failed to dereg buffer {} ({} bytes)", (void *)ptr_, capacity_);
  }
  if (ptr_ && !userBuffer_) {
    rdmaBufMem.addSample(-capacity_);
    hf3fs::memory::deallocate(ptr_);
  }
}

RDMABufMR RDMABuf::Inner::getMR(int dev) const {
  XLOGF_IF(FATAL, UNLIKELY((size_t)dev >= IBDevice::kMaxDeviceCnt), "{} >= {}", dev, IBDevice::kMaxDeviceCnt);
  return mrs_.at(dev);
}

int RDMABuf::Inner::allocateMemory() {
  static size_t kPageSize = sysconf(_SC_PAGESIZE);

  ptr_ = (uint8_t *)hf3fs::memory::memalign(kPageSize, capacity_);
  if (!ptr_) {
    XLOGF(CRITICAL, "RDMABuf failed to allocate memory, len {}.", capacity_);
    return -ENOMEM;
  }
  rdmaBufMem.addSample(capacity_);

  XLOGF(DBG, "RDMABuf allocated, ptr {}, capacity {}", (void *)ptr_, capacity_);
  return 0;
}

int RDMABuf::Inner::registerMemory(int dmaBuf) {
  devices_.reserve(IBDevice::all().size());
  for (const auto &dev : IBDevice::all()) {
    auto id = dev->id();
    if (!affinity.allows(id)) continue;
    if (mrs_[id]) return -1;
    // Never opt GPU writes into PCIe relaxed ordering.
    int flags = cuda ? accessFlags_ & ~IBV_ACCESS_RELAXED_ORDERING : accessFlags_;
    auto mr = dev->regMemory(ptr_, capacity_, flags, dmaBuf);
    if (!mr) {
      if (cuda) continue;
      return -1;
    }
    mrs_[id] = mr;
    devices_.push_back(dev);
    rkeys.insert(id, mr->rkey);
  }
  if (cuda) {
    affinity = affinity.registeredOn(rkeys.mask);
    if (!affinity.allowed) return -1;
  }

  XLOGF(DBG, "RDMABuf registered, ptr {}, capacity {}", (void *)ptr_, capacity_);
  return 0;
}

int RDMABuf::Inner::init() {
  int ret = 0;
#ifndef NDEBUG
  if (injectFailure) return -1;
#endif
  if ((ret = allocateMemory())) return ret;
  if ((ret = registerMemory())) return ret;
  return 0;
}

/** RDMABufPool */
RDMABufPool::~RDMABufPool() {
  std::lock_guard<std::mutex> lock(mutex_);
  while (!freeList_.empty()) {
    auto *buf = freeList_.front();
    freeList_.pop_front();
    delete buf;
  }
}

CoTask<RDMABuf> RDMABufPool::allocate(std::optional<folly::Duration> timeout) {
  // wait available RDMA buf
  if (UNLIKELY(!sem_.try_wait())) {
    if (timeout.has_value()) {
      // timeoutNoDiscard is required: plain folly::coro::timeout discards the result when the
      // timer fired, even if co_wait() was handed a token concurrently, leaking a pool slot.
      auto result = co_await folly::coro::co_awaitTry(folly::coro::timeoutNoDiscard(sem_.co_wait(), timeout.value()));
      if (result.hasException()) {
        co_return RDMABuf();
      }
    } else {
      co_await sem_.co_wait();
    }
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    activeCnt_ += 1;
    peakActive_ = std::max(activeCnt_, peakActive_);
    if (!freeList_.empty()) {
      auto *buf = freeList_.back();
      freeList_.pop_back();
      co_return RDMABuf(buf);
    }
    createdCnt_ += 1;
  }

  auto buf = RDMABuf::allocate(bufSize(), shared_from_this());
  if (UNLIKELY(!buf)) {
    std::lock_guard<std::mutex> lock(mutex_);
    XLOGF_IF(FATAL, activeCnt_ == 0 || createdCnt_ == 0, "BUG");
    activeCnt_ -= 1;
    createdCnt_--;
    sem_.signal();
  }
  co_return buf;
}

std::optional<RDMABuf> RDMABufPool::tryAllocate() {
  if (!sem_.try_wait()) {
    return std::nullopt;
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    activeCnt_ += 1;
    peakActive_ = std::max(activeCnt_, peakActive_);
    if (!freeList_.empty()) {
      auto *buf = freeList_.back();
      freeList_.pop_back();
      return RDMABuf(buf);
    }
    createdCnt_ += 1;
  }

  auto buf = RDMABuf::allocate(bufSize(), shared_from_this());
  if (UNLIKELY(!buf)) {
    std::lock_guard<std::mutex> lock(mutex_);
    XLOGF_IF(FATAL, activeCnt_ == 0 || createdCnt_ == 0, "BUG");
    activeCnt_ -= 1;
    createdCnt_--;
    sem_.signal();
    return std::nullopt;
  }
  return buf;
}

void RDMABufPool::deallocate(RDMABuf::Inner *buf) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    XLOGF_IF(FATAL, activeCnt_ == 0, "BUG");
    activeCnt_ -= 1;
    if (createdCnt_ <= bufCnt_) {
      freeList_.push_back(buf);
      sem_.signal();
      return;
    }
    createdCnt_--;
  }
  delete buf;
}

void RDMABufPool::setBufCnt(size_t newCnt) {
  std::vector<RDMABuf::Inner *> vec;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t oldCnt = bufCnt_;
    bufCnt_ = newCnt;
    if (newCnt > oldCnt) {
      for (size_t i = 0; i < newCnt - oldCnt; i++) {
        sem_.signal();
      }
    } else {
      size_t diff = oldCnt - newCnt;
      for (size_t i = 0; i < diff; ++i) {
        if (!sem_.try_wait() || freeList_.empty()) {
          break;
        }
        vec.push_back(freeList_.back());
        freeList_.pop_back();
        createdCnt_--;
      }
    }
  }
  for (auto ptr : vec) {
    delete ptr;
  }
}

size_t RDMABufPool::releaseUnused(size_t extraCnt) {
  std::vector<RDMABuf::Inner *> vec;
  size_t res = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t targetCnt = peakActive_ + extraCnt;
    while (createdCnt_ > targetCnt && !freeList_.empty()) {
      vec.push_back(freeList_.back());
      freeList_.pop_back();
      createdCnt_--;
    }
    peakActive_ = activeCnt_;
    res = createdCnt_;
  }
  for (auto ptr : vec) {
    delete ptr;
  }
  return res;
}

}  // namespace hf3fs::net
