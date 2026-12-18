#include "storage/service/BufferPool.h"

#include <cmath>
#include <folly/CancellationToken.h>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Invoke.h>
#include <folly/experimental/coro/Task.h>
#include <sys/uio.h>

#include "common/monitor/Recorder.h"
#include "common/net/ib/RDMABuf.h"
#include "common/utils/MagicEnum.hpp"
#include "fbs/storage/Common.h"

namespace hf3fs::storage {

static inline uint32_t alignedSize(uint32_t size) { return (size + kAIOAlignSize - 1) / kAIOAlignSize * kAIOAlignSize; }

Result<Void> BufferPool::init(CPUExecutorGroup &executor) {
  auto totalBufferSize =
      config_.rdmabuf_size() * config_.rdmabuf_count() + config_.big_rdmabuf_size() * config_.big_rdmabuf_count();
  constexpr auto bufferSize = 64_MB;
  auto bufferCount = (totalBufferSize + bufferSize - 1) / bufferSize;

  auto pool = net::RDMABufPool::create(bufferSize, bufferCount);
  std::vector<folly::coro::TaskWithExecutor<net::RDMABuf>> tasks;
  tasks.reserve(bufferCount);
  for (auto i = 0u; i < bufferCount; ++i) {
    tasks.push_back(pool->allocate().scheduleOn(&executor.pickNext()));
  }
  XLOGF(INFO, "allocate {} * {} RDMA buffers started", bufferCount, Size{bufferSize});
  auto buffers = folly::coro::blockingWait(folly::coro::collectAllRange(std::move(tasks)));
  XLOGF(INFO, "allocate {} * {} RDMA buffers finished", bufferCount, Size{bufferSize});

  buffers_.clear();
  buffers_.reserve(bufferCount);
  for (auto &buf : buffers) {
    if (UNLIKELY(!buf)) {
      auto msg = fmt::format("storage init buffer pool failed");
      XLOG(ERR, msg);
      return makeError(StorageCode::kStorageInitFailed, std::move(msg));
    }
    XLOGF_IF(FATAL, uintptr_t(buf.ptr()) % kAIOAlignSize != 0, "rdma buffer is not aligned: {}", fmt::ptr(buf.ptr()));
    buffers_.push_back(buf);
  }

  uint32_t updateBufferCount = 0;
  if (bufferCount > 1 && config_.update_reserve_ratio() > 0) {
    updateBufferCount = std::min<uint32_t>(std::ceil(static_cast<double>(bufferCount) * config_.update_reserve_ratio()),
                                           bufferCount - 1);
  }
  auto sharedBufferCount = static_cast<uint32_t>(bufferCount) - updateBufferCount;
  auto state = state_.lock();
  state->shared_ = {};
  state->shared_.bufferCount_ = sharedBufferCount;
  state->shared_.freeIndices64MiB_.reserve(sharedBufferCount);
  state->update_ = {};
  state->update_.bufferCount_ = updateBufferCount;
  state->update_.freeIndices64MiB_.reserve(updateBufferCount);
  for (uint32_t index = 0; index < bufferCount; ++index) {
    auto &arena = index < sharedBufferCount ? state->shared_ : state->update_;
    arena.freeIndices64MiB_.push_back(index);
  }
  while (!state->normalQueue_.empty()) {
    state->normalQueue_.pop_front();
  }
  while (!state->updateQueue_.empty()) {
    state->updateQueue_.pop_front();
  }
  state->nextSequence_ = 0;
  XLOGF(INFO, "RDMA buffer pool has {} shared and {} update-reserved buffers", sharedBufferCount, updateBufferCount);

  return Void{};
}

void BufferPool::PreAllocation::add(uint32_t size) {
  size = alignedSize(size);
  if (size <= 16_MB) {
    if (offset16MiB + size > 16_MB) {
      ++bufCount16MiB;
      offset16MiB = 0;
    }
    offset16MiB += size;
  } else {
    if (offset64MiB + size > 64_MB) {
      ++bufCount64MiB;
      offset64MiB = 0;
    }
    offset64MiB += size;
  }
}

void BufferPool::Allocation::reset() {
  if (pool_) {
    pool_->deallocate(std::move(indices16MiB_), std::move(indices64MiB_));
  } else {
    XLOGF_IF(DFATAL, !indices16MiB_.empty() || !indices64MiB_.empty(), "indices is not empty!");
  }
}

Result<net::RDMABuf> BufferPool::Allocation::allocate(uint32_t size) {
  if (size == 0) {
    return net::RDMABuf{};
  }
  if (size <= 16_MB) {
    if (offset16MiB_.second + size > 16_MB) {
      offset16MiB_.first += 1;
      offset16MiB_.second = 0;
    }
    if (offset16MiB_.first >= indices16MiB_.size() || size + offset16MiB_.second > 16_MB) {
      auto msg = fmt::format("cannot allocate 16MiB buffer anymore: {} >= {} || {} + {} > 16MiB",
                             offset16MiB_.first,
                             indices16MiB_.size(),
                             size,
                             offset16MiB_.second);
      XLOG(DFATAL, msg);
      return makeError(StorageCode::kBufferSizeExceeded, std::move(msg));
    }
    auto index = indices16MiB_[offset16MiB_.first];
    auto ret = pool_->buffers_[index / 4].subrange((index % 4) * 16_MB + offset16MiB_.second, size);
    offset16MiB_.second += alignedSize(size);
    return ret;
  } else if (size <= 64_MB) {
    if (offset64MiB_.second + size > 64_MB) {
      offset64MiB_.first += 1;
      offset64MiB_.second = 0;
    }
    if (offset64MiB_.first >= indices64MiB_.size() || size + offset64MiB_.second > 64_MB) {
      auto msg = fmt::format("cannot allocate 64MiB buffer anymore: {} >= {} || {} + {} > 64MiB",
                             offset64MiB_.first,
                             indices64MiB_.size(),
                             size,
                             offset64MiB_.second);
      XLOG(DFATAL, msg);
      return makeError(StorageCode::kBufferSizeExceeded, std::move(msg));
    }
    auto index = indices64MiB_[offset64MiB_.first];
    auto ret = pool_->buffers_[index].subrange(offset64MiB_.second, size);
    offset64MiB_.second += alignedSize(size);
    return ret;
  } else {
    auto msg = fmt::format("invalid buffer allocation size: {}", size);
    XLOG(DFATAL, msg);
    return makeError(StorageCode::kBufferSizeExceeded, std::move(msg));
  }
}

void BufferPool::clear(CPUExecutorGroup &executor) {
  std::vector<folly::coro::TaskWithExecutor<void>> tasks;
  tasks.reserve(buffers_.size());
  for (auto &buffer : buffers_) {
    tasks.push_back(folly::coro::co_invoke([&, buf = std::move(buffer)]() mutable -> CoTask<void> {
                      buf = {};
                      co_return;
                    }).scheduleOn(&executor.pickNext()));
  }
  XLOGF(INFO, "deallocate {} RDMA buffers started", buffers_.size());
  folly::coro::blockingWait(folly::coro::collectAllRange(std::move(tasks)));
  XLOGF(INFO, "deallocate {} RDMA buffers finished", buffers_.size());
}

CoTryTask<BufferPool::Allocation> BufferPool::allocate(uint32_t bufCount16MiB,
                                                       uint32_t bufCount64MiB,
                                                       AllocationType type) {
  if (bufCount16MiB == 0 && bufCount64MiB == 0) {
    co_return Allocation(*this, 0, 0);
  }

  Waiter waiter(*this, bufCount16MiB, bufCount64MiB, type);
  do {
    auto state = state_.lock();
    auto requiredBuffers = (uint64_t{bufCount16MiB} + 3) / 4 + bufCount64MiB;
    auto availableBuffers = type == AllocationType::Normal ? state->shared_.bufferCount_
                                                           : state->shared_.bufferCount_ + state->update_.bufferCount_;
    if (requiredBuffers > availableBuffers) {
      auto msg = fmt::format("cannot allocate {} 16MiB + {} 64MiB {} buffers",
                             bufCount16MiB,
                             bufCount64MiB,
                             magic_enum::enum_name(type));
      XLOG(DFATAL, msg);
      co_return makeError(StorageCode::kBufferSizeExceeded, std::move(msg));
    }

    auto mustQueue = !state->normalQueue_.empty() || !state->updateQueue_.empty();
    if (mustQueue || !state->allocatable(waiter.allocation, type)) {
      state->enqueue(waiter);
      state->drain();
      break;
    }

    state->allocate(waiter.allocation, type);
    co_return std::move(waiter.allocation);
  } while (false);

  auto unlinkGuard = folly::makeGuard([&] {
    auto state = state_.lock();
    if (waiter.hook.is_linked()) {
      state->erase(waiter);
      state->drain();
    }
  });
  const auto &token = co_await folly::coro::co_current_cancellation_token;
  folly::CancellationCallback cancellationCallback(token, [&] {
    {
      auto state = state_.lock();
      if (!waiter.hook.is_linked()) {
        return;
      }
      state->erase(waiter);
      waiter.cancelled = true;
      state->drain();
    }
    waiter.baton.post();
  });
  co_await waiter.baton;
  if (waiter.cancelled) {
    co_yield folly::coro::co_cancelled;
  }
  co_return std::move(waiter.allocation);
}

void BufferPool::deallocate(std::vector<uint32_t> indices16MiB, std::vector<uint32_t> indices64MiB) {
  {
    auto state = state_.lock();
    for (auto index : indices64MiB) {
      auto &arena = index < state->shared_.bufferCount_ ? state->shared_ : state->update_;
      arena.freeIndices64MiB_.push_back(index);
    }
    for (auto index : indices16MiB) {
      auto &arena = index / 4 < state->shared_.bufferCount_ ? state->shared_ : state->update_;
      arena.deallocate16MiB(index);
    }
    state->drain();
  }
}

bool BufferPool::State::Arena::allocatable(const Allocation &allocation) const {
  return freeIndices64MiB_.size() >= allocation.bufCount64MiB_ &&
         freeCount16MiB_ + (freeIndices64MiB_.size() - allocation.bufCount64MiB_) * 4 >= allocation.bufCount16MiB_;
}

bool BufferPool::State::allocatable(const Allocation &allocation, AllocationType type) const {
  if (type == AllocationType::Normal) {
    return shared_.allocatable(allocation);
  }
  auto free64MiB = shared_.freeIndices64MiB_.size() + update_.freeIndices64MiB_.size();
  auto free16MiB = shared_.freeCount16MiB_ + update_.freeCount16MiB_;
  return free64MiB >= allocation.bufCount64MiB_ &&
         free16MiB + (free64MiB - allocation.bufCount64MiB_) * 4 >= allocation.bufCount16MiB_;
}

void BufferPool::State::Arena::allocate64MiB(Allocation &allocation, uint32_t count) {
  XLOGF_IF(DFATAL,
           freeIndices64MiB_.size() < count,
           "64MiB buffer is not enough: {} < {}",
           freeIndices64MiB_.size(),
           count);
  for (auto i = 0u; i < count; ++i) {
    allocation.indices64MiB_.push_back(freeIndices64MiB_.back());
    freeIndices64MiB_.pop_back();
  }
}

void BufferPool::State::Arena::allocate16MiB(Allocation &allocation, uint32_t count) {
  for (auto i = 0u; i < count; ++i) {
    if (freeIndices16MiB_.empty()) {
      XLOGF_IF(DFATAL, freeIndices64MiB_.empty(), "64MiB buffer is not enough");
      auto index = freeIndices64MiB_.back();
      freeIndices64MiB_.pop_back();
      freeIndices16MiB_[index] = 15 - 1;
      allocation.indices16MiB_.push_back(index * 4);
      freeCount16MiB_ += 4;
    } else {
      auto it = freeIndices16MiB_.begin();
      auto index = it->first;
      auto &flags = it->second;
      for (auto j = 0; j < 4; ++j) {
        if (flags & (1 << j)) {
          allocation.indices16MiB_.push_back(index * 4 + j);
          flags ^= (1 << j);
          break;
        }
      }
      if (flags == 0) {
        freeIndices16MiB_.erase(it);
      }
    }
  }
  freeCount16MiB_ -= count;
}

void BufferPool::State::Arena::allocate(Allocation &allocation) {
  allocate64MiB(allocation, allocation.bufCount64MiB_);
  allocate16MiB(allocation, allocation.bufCount16MiB_);
}

void BufferPool::State::Arena::deallocate16MiB(uint32_t index) {
  freeCount16MiB_ += 1;
  auto &flag = freeIndices16MiB_[index / 4];
  auto mark = (1 << (index % 4));
  XLOGF_IF(DFATAL, flag & mark, "flag is already set: flag {}, index {}", flag, index);
  flag |= mark;
  if (flag == 15) {
    freeIndices64MiB_.push_back(index / 4);
    freeIndices16MiB_.erase(index / 4);
    freeCount16MiB_ -= 4;
  }
}

void BufferPool::State::allocate(Allocation &allocation, AllocationType type) {
  if (type == AllocationType::Normal) {
    shared_.allocate(allocation);
    return;
  }
  if (update_.allocatable(allocation)) {
    update_.allocate(allocation);
    return;
  }

  auto update64MiB = std::min<uint32_t>(allocation.bufCount64MiB_, update_.freeIndices64MiB_.size());
  update_.allocate64MiB(allocation, update64MiB);
  shared_.allocate64MiB(allocation, allocation.bufCount64MiB_ - update64MiB);

  for (uint32_t i = 0; i < allocation.bufCount16MiB_; ++i) {
    if (!update_.freeIndices16MiB_.empty()) {
      update_.allocate16MiB(allocation, 1);
    } else if (!shared_.freeIndices16MiB_.empty()) {
      shared_.allocate16MiB(allocation, 1);
    } else if (!update_.freeIndices64MiB_.empty()) {
      update_.allocate16MiB(allocation, 1);
    } else {
      shared_.allocate16MiB(allocation, 1);
    }
  }
}

void BufferPool::State::enqueue(Waiter &waiter) {
  waiter.sequence = nextSequence_++;
  auto &queue = waiter.type == AllocationType::Normal ? normalQueue_ : updateQueue_;
  queue.push_back(waiter);
}

void BufferPool::State::erase(Waiter &waiter) {
  auto &queue = waiter.type == AllocationType::Normal ? normalQueue_ : updateQueue_;
  queue.erase(queue.iterator_to(waiter));
}

bool BufferPool::State::allocateNext() {
  // Updates that fit entirely in the reserved arena never wait behind shared-capacity users.
  for (auto it = updateQueue_.begin(); it != updateQueue_.end(); ++it) {
    if (!update_.allocatable(it->allocation)) {
      continue;
    }
    auto &waiter = *it;
    updateQueue_.erase(it);
    update_.allocate(waiter.allocation);
    waiter.baton.post();
    return true;
  }

  auto updateIt = updateQueue_.end();
  for (auto it = updateQueue_.begin(); it != updateQueue_.end(); ++it) {
    if (allocatable(it->allocation, it->type)) {
      updateIt = it;
      break;
    }
  }

  auto normalAllocatable =
      !normalQueue_.empty() && allocatable(normalQueue_.front().allocation, AllocationType::Normal);
  if (updateIt == updateQueue_.end() && !normalAllocatable) {
    return false;
  }

  Waiter *selected;
  if (normalAllocatable && (updateIt == updateQueue_.end() || normalQueue_.front().sequence < updateIt->sequence)) {
    selected = &normalQueue_.front();
    normalQueue_.pop_front();
  } else {
    selected = &*updateIt;
    updateQueue_.erase(updateIt);
  }
  auto &waiter = *selected;
  allocate(waiter.allocation, waiter.type);
  waiter.baton.post();
  return true;
}

void BufferPool::State::drain() {
  while (allocateNext()) {
  }
}

}  // namespace hf3fs::storage
