#include "RDMABuf.h"

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fmt/core.h>
#include <folly/experimental/coro/Mutex.h>
#include <folly/experimental/coro/Timeout.h>
#include <folly/logging/xlog.h>
#include <memory>
#include <mutex>
#include <unistd.h>
#include <utility>

#include "common/monitor/Recorder.h"
#include "common/net/ib/IBDevice.h"
#include "memory/common/GlobalMemoryAllocator.h"

namespace hf3fs::net {

namespace {
monitor::CountRecorder rdmaBufMem("common.ib.rdma_buf_mem", {}, false);
}

/** RDMABuf */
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
  RDMABuf::Inner inner(std::move(pool), size);
  if (inner.init() != 0) {
    return RDMABuf();
  }
  return RDMABuf(std::shared_ptr<RDMABuf::Inner>(new RDMABuf::Inner(std::move(inner)), RDMABuf::Inner::deallocate));
}

RDMABuf RDMABuf::createFromUserBuffer(uint8_t *buf, size_t len) {
  RDMABuf::Inner inner(buf, len);
  if (inner.registerMemory() != 0) {
    return RDMABuf();
  }
  return RDMABuf(std::shared_ptr<RDMABuf::Inner>(new RDMABuf::Inner(std::move(inner)), RDMABuf::Inner::deallocate));
}

Result<RDMABuf> RDMABuf::createFromDmabuf(uint64_t alignedIova,
                                          size_t alignedLen,
                                          size_t viewOffset,
                                          size_t viewLen,
                                          int dmabufFd,
                                          std::span<const uint8_t> affineIbDevIds,
                                          bool allowRelaxedOrdering) {
  if (alignedIova == 0 || alignedLen == 0 || viewLen == 0 || viewOffset > alignedLen ||
      viewLen > alignedLen - viewOffset || alignedIova > UINT64_MAX - alignedLen || dmabufFd < 0 ||
      affineIbDevIds.empty()) {
    return makeError(StatusCode::kInvalidArg,
                     fmt::format("invalid DMA-BUF region: iova {:#x}, len {}, view [{}, +{}), fd {}, {} devices",
                                 alignedIova,
                                 alignedLen,
                                 viewOffset,
                                 viewLen,
                                 dmabufFd,
                                 affineIbDevIds.size()));
  }
  if (!IBManager::initialized()) {
    return makeError(RPCCode::kIBDeviceNotInitialized, "IB is not initialized");
  }

  RDMABuf::Inner inner(reinterpret_cast<uint8_t *>(alignedIova), alignedLen, true /* isDeviceMemory */);
  int err = -inner.registerDmabufMemory(dmabufFd,
                                        affineIbDevIds,
                                        allowRelaxedOrdering ? Inner::kAccessFlags : Inner::kStrictAccessFlags);
  if (err != 0) {
    auto code = (err == ENOTSUP || err == EOPNOTSUPP) ? StatusCode::kNotImplemented
                : err == ENODEV                       ? RPCCode::kIBDeviceNotFound
                                                      : StatusCode::kIOError;
    return makeError(code, fmt::format("failed to register DMA-BUF on affine IB devices: {}", std::strerror(err)));
  }
  auto innerPtr = std::shared_ptr<RDMABuf::Inner>(new RDMABuf::Inner(std::move(inner)), RDMABuf::Inner::deallocate);
  return RDMABuf(std::move(innerPtr), reinterpret_cast<uint8_t *>(alignedIova + viewOffset), viewLen);
}

RDMABuf::Inner::~Inner() {
  XLOGF(DBG, "RDMABuf free and deregister, ptr {}", (void *)ptr_);
  for (size_t i = 0; i < IBDevice::kMaxDeviceCnt; ++i) {
    if (mrs_[i]) {
      registeredDevs_[i]->deregMemory(mrs_[i]);
    }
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

bool RDMABuf::Inner::getRkeys(std::array<RDMARemoteBuf::Rkey, IBDevice::kMaxDeviceCnt> &rkeys) const {
  // Host buffers are registered on all devices; DMA-BUF only on the affine subset.
  bool any = false;
  for (size_t i = 0; i < IBDevice::kMaxDeviceCnt; ++i) {
    if (mrs_[i]) {
      rkeys[i] = RDMARemoteBuf::Rkey{.rkey = mrs_[i]->rkey, .devId = (int)i};
      any = true;
    }
  }
  return any || (!isDeviceMemory_ && IBDevice::all().empty());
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

int RDMABuf::Inner::registerMemory() {
  size_t devs = 0;
  for (auto &dev : IBDevice::all()) {
    XLOGF_IF(FATAL,
             UNLIKELY(dev->id() >= IBDevice::kMaxDeviceCnt || (devs++) >= IBDevice::kMaxDeviceCnt),
             "{} >= {} || {} >= {}, {}",
             dev->id(),
             IBDevice::kMaxDeviceCnt,
             devs,
             IBDevice::kMaxDeviceCnt,
             IBDevice::all().size());
    auto mr = dev->regMemory(ptr_, capacity_, kAccessFlags);
    if (!mr) {
      return -1;
    }
    mrs_[dev->id()] = mr;
    registeredDevs_[dev->id()] = dev;
  }

  XLOGF(DBG, "RDMABuf registered, ptr {}, capacity {}", (void *)ptr_, capacity_);
  return 0;
}

int RDMABuf::Inner::registerDmabufMemory(int dmabufFd, std::span<const uint8_t> ibDevIds, int accessFlags) {
  int err = ENODEV;
  for (auto devId : ibDevIds) {
    auto dev = devId < IBDevice::kMaxDeviceCnt && !mrs_[devId] ? IBDevice::get(devId) : nullptr;
    if (!dev) {
      continue;
    }
    auto mr = dev->regDmabufMemory(0, capacity_, (uint64_t)ptr_, dmabufFd, accessFlags);
    if (!mr) {
      err = errno ? errno : EIO;
      continue;
    }
    mrs_[devId] = mr;
    registeredDevs_[devId] = std::move(dev);
    if (preferredIbDevId_ < 0) {
      preferredIbDevId_ = devId;
    }
  }
  return preferredIbDevId_ >= 0 ? 0 : -err;
}

int RDMABuf::Inner::init() {
  int ret = 0;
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
      auto result = co_await folly::coro::co_awaitTry(folly::coro::timeout(sem_.co_wait(), timeout.value()));
      if (result.hasException()) {
        co_return RDMABuf();
      }
    } else {
      co_await sem_.co_wait();
    }
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!freeList_.empty()) {
      auto *buf = freeList_.back();
      freeList_.pop_back();
      co_return RDMABuf(buf);
    }
  }

  co_return RDMABuf::allocate(bufSize(), shared_from_this());
}

void RDMABufPool::deallocate(RDMABuf::Inner *buf) {
  std::lock_guard<std::mutex> lock(mutex_);
  freeList_.push_back(buf);
  sem_.signal();
}

}  // namespace hf3fs::net