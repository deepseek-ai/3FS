#pragma once

#include <algorithm>
#include <array>
#include <asm-generic/errno-base.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <folly/Likely.h>
#include <folly/Range.h>
#include <folly/Utility.h>
#include <folly/experimental/coro/Mutex.h>
#include <folly/fibers/Semaphore.h>
#include <folly/futures/detail/Types.h>
#include <folly/io/IOBufQueue.h>
#include <folly/logging/xlog.h>
#include <gtest/gtest_prod.h>
#include <infiniband/verbs.h>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <sys/socket.h>
#include <utility>

#include "common/net/ib/IBDevice.h"
#include "common/serde/Serde.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"

namespace hf3fs::net {

using RDMABufMR = ibv_mr *;

class RDMARemoteBuf {
  struct Rkey {
    uint32_t rkey = 0;
    int devId = -1;

    bool operator==(const Rkey &) const = default;
  };

 public:
  RDMARemoteBuf()
      : addr_(0),
        length_(0),
        rkeys_() {}

  RDMARemoteBuf(uint64_t addr, size_t length, std::array<Rkey, IBDevice::kMaxDeviceCnt> rkeys)
      : addr_(addr),
        length_(length),
        rkeys_(rkeys) {}

  ~RDMARemoteBuf() = default;

  uint64_t addr() const { return addr_; }
  size_t size() const { return length_; }

  std::optional<uint32_t> getRkey(int devId) const {
    if (UNLIKELY(devId < 0)) {
      return std::nullopt;
    }
    for (auto &rkey : rkeys_) {
      if (rkey.devId == devId) {
        return rkey.rkey;
      }
    }
    return std::nullopt;
  }

  bool advance(size_t len) {
    if (UNLIKELY(length_ < len)) {
      return false;
    }
    addr_ += len;
    length_ -= len;
    return true;
  }
  bool subtract(size_t n) {
    if (UNLIKELY(n > size())) {
      return false;
    }
    length_ -= n;
    return true;
  }

  RDMARemoteBuf subrange(size_t offset, size_t len) const {
    if (UNLIKELY(offset > length_ || len > length_ - offset || addr_ > UINT64_MAX - offset)) {
      return RDMARemoteBuf();
    }
    RDMARemoteBuf remote = *this;
    remote.addr_ = addr_ + offset;
    remote.length_ = len;
    return remote;
  }

  RDMARemoteBuf first(size_t len) const { return subrange(0, len); }
  RDMARemoteBuf takeFirst(size_t len) {
    auto buf = first(len);
    advance(len);
    return buf;
  }

  RDMARemoteBuf last(size_t len) const {
    if (UNLIKELY(len > length_)) {
      return RDMARemoteBuf();
    }
    return subrange(length_ - len, len);
  }
  RDMARemoteBuf takeLast(size_t len) {
    auto buf = last(len);
    subtract(len);
    return buf;
  }

  bool valid() const { return addr_ != 0; }
  explicit operator bool() const { return valid(); }

  bool operator==(const RDMARemoteBuf &o) const = default;

  auto &rkeys() { return rkeys_; }
  const auto &rkeys() const { return rkeys_; }

 private:
  friend class RDMABuf;
  FRIEND_TEST(TestRDMARemoteBuf, Basic);
  FRIEND_TEST(TestIBSocket, RDMAFailure);

  uint64_t addr_;
  uint64_t length_;
  std::array<Rkey, IBDevice::kMaxDeviceCnt> rkeys_;
};

class RDMABufPool;

class RDMABuf {
 public:
  RDMABuf()
      : RDMABuf(nullptr, nullptr, 0) {}

  RDMABuf(const RDMABuf &) = default;
  RDMABuf(RDMABuf &&) = default;

  RDMABuf &operator=(const RDMABuf &) = default;
  RDMABuf &operator=(RDMABuf &&) = default;

  static RDMABuf allocate(size_t size) { return allocate(size, {}); }

  bool valid() const { return buf_ != nullptr; }
  explicit operator bool() const { return valid(); }
  auto raw() const { return buf_.get(); }

  const uint8_t *ptr() const { return begin_; }
  uint8_t *ptr() { return begin_; }

  size_t capacity() const { return buf_ ? buf_->capacity() : 0; }
  size_t size() const { return length_; }
  bool empty() const { return size() == 0; }

  bool contains(const uint8_t *data, uint32_t len) const {
    if (UNLIKELY(!valid())) {
      return false;
    }
    auto base = reinterpret_cast<uintptr_t>(ptr());
    auto addr = reinterpret_cast<uintptr_t>(data);
    return addr >= base && (addr - base) <= size() && len <= size() - (addr - base);
  }

  void resetRange() {
    if (LIKELY(buf_ != nullptr)) {
      begin_ = buf_->ptr();
      length_ = buf_->capacity();
    }
  }

  bool advance(size_t n) {
    if (UNLIKELY(n > size())) {
      return false;
    }
    begin_ = reinterpret_cast<uint8_t *>(reinterpret_cast<uintptr_t>(begin_) + n);
    length_ -= n;
    return true;
  }
  bool subtract(size_t n) {
    if (UNLIKELY(n > size())) {
      return false;
    }
    length_ -= n;
    return true;
  }

  RDMABuf subrange(size_t offset, size_t length) const {
    if (UNLIKELY(offset > size() || length > size() - offset)) {
      return RDMABuf();
    }
    return RDMABuf(buf_, reinterpret_cast<uint8_t *>(reinterpret_cast<uintptr_t>(begin_) + offset), length);
  }

  RDMABuf first(size_t length) const { return subrange(0, length); }
  RDMABuf takeFirst(size_t length) {
    auto buf = first(length);
    advance(length);
    return buf;
  }

  RDMABuf last(size_t length) const {
    if (UNLIKELY(length > size())) {
      return RDMABuf();
    }
    return subrange(size() - length, length);
  }
  RDMABuf takeLast(size_t length) {
    auto buf = last(length);
    subtract(length);
    return buf;
  }

  RDMABufMR getMR(int dev) const {
    if (UNLIKELY(buf_ == nullptr)) {
      return RDMABufMR();
    }
    return buf_->getMR(dev);
  }

  RDMARemoteBuf toRemoteBuf() const {
    std::array<RDMARemoteBuf::Rkey, IBDevice::kMaxDeviceCnt> rkeys;
    if (UNLIKELY(!buf_ || !buf_->getRkeys(rkeys))) {
      return RDMARemoteBuf();
    }
    return RDMARemoteBuf((uint64_t)begin_, length_, rkeys);
  }

  operator RDMARemoteBuf() { return toRemoteBuf(); }

  operator std::span<const uint8_t>() const { return {hostPtr(), size()}; }
  operator std::span<uint8_t>() { return {hostPtr(), size()}; }

  operator folly::MutableByteRange() { return {hostPtr(), size()}; }
  operator folly::ByteRange() const { return {hostPtr(), size()}; }

  bool isDeviceMemory() const { return buf_ && buf_->isDeviceMemory(); }
  int8_t preferredIbDevId() const { return buf_ ? buf_->preferredIbDevId() : -1; }
  uint32_t registeredDevMask() const { return buf_ ? buf_->registeredDevMask() : 0; }

  bool operator==(const RDMABuf &o) const = default;

 private:
  friend class RDMABufPool;

  class Inner : folly::MoveOnly {
   public:
    static constexpr int kStrictAccessFlags = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ;
    static constexpr int kAccessFlags = kStrictAccessFlags | IBV_ACCESS_RELAXED_ORDERING;

    Inner(size_t capacity)
        : Inner(std::weak_ptr<RDMABufPool>(), capacity) {}

    Inner(std::weak_ptr<RDMABufPool> pool, size_t capacity)
        : pool_(std::move(pool)),
          ptr_(nullptr),
          capacity_(capacity),
          mrs_(),
          userBuffer_(false) {}

    Inner(uint8_t *buf, size_t len, bool isDeviceMemory = false)
        : pool_(std::weak_ptr<RDMABufPool>()),
          ptr_(buf),
          capacity_(len),
          mrs_(),
          userBuffer_(true),
          isDeviceMemory_(isDeviceMemory) {}

    Inner(Inner &&o)
        : pool_(std::move(o.pool_)),
          ptr_(std::exchange(o.ptr_, nullptr)),
          capacity_(std::exchange(o.capacity_, 0)),
          mrs_(std::exchange(o.mrs_, std::array<RDMABufMR, IBDevice::kMaxDeviceCnt>())),
          userBuffer_(std::exchange(o.userBuffer_, false)),
          registeredDevs_(std::move(o.registeredDevs_)),
          isDeviceMemory_(o.isDeviceMemory_),
          preferredIbDevId_(o.preferredIbDevId_) {}

    ~Inner();

    static void deallocate(Inner *ptr);

    int init();
    int allocateMemory();
    int registerMemory();
    int registerDmabufMemory(int dmabufFd, std::span<const uint8_t> ibDevIds, int accessFlags);

    RDMABufMR getMR(int dev) const;
    bool getRkeys(std::array<RDMARemoteBuf::Rkey, IBDevice::kMaxDeviceCnt> &rkeys) const;

    const uint8_t *ptr() const { return ptr_; }
    uint8_t *ptr() { return ptr_; }
    size_t capacity() const { return capacity_; }
    bool isDeviceMemory() const { return isDeviceMemory_; }
    int8_t preferredIbDevId() const { return preferredIbDevId_; }
    uint32_t registeredDevMask() const {
      uint32_t mask = 0;
      for (size_t i = 0; i < mrs_.size(); ++i) {
        mask |= mrs_[i] ? (1u << i) : 0u;
      }
      return mask;
    }

   private:
    std::weak_ptr<RDMABufPool> pool_;
    uint8_t *ptr_;
    size_t capacity_;
    std::array<RDMABufMR, IBDevice::kMaxDeviceCnt> mrs_;
    bool userBuffer_;
    // Keeps devices alive until their MRs are deregistered, even across IBManager::reset().
    std::array<IBDevice::Ptr, IBDevice::kMaxDeviceCnt> registeredDevs_{};
    bool isDeviceMemory_ = false;
    int8_t preferredIbDevId_ = -1;  // first successfully registered affine device (DMA-BUF only)
  };

  static RDMABuf allocate(size_t size, std::weak_ptr<RDMABufPool> pool);

 public:
  RDMABuf(Inner *buf)
      : RDMABuf(std::shared_ptr<Inner>(buf, Inner::deallocate)) {}

  RDMABuf(std::shared_ptr<Inner> buf)
      : buf_(std::move(buf)) {
    begin_ = buf_->ptr();
    length_ = buf_->capacity();
  }

  RDMABuf(std::shared_ptr<Inner> buf, uint8_t *begin, size_t length)
      : buf_(std::move(buf)),
        begin_(begin),
        length_(length) {}

  static RDMABuf createFromUserBuffer(uint8_t *buf, size_t len);

  /**
   * Register a GPU DMA-BUF region with the specified PCIe-affine IB devices and
   * return a view over [alignedIova + viewOffset, alignedIova + viewOffset + viewLen).
   * Does not take ownership of or close dmabufFd.
   */
  static Result<RDMABuf> createFromDmabuf(uint64_t alignedIova,
                                          size_t alignedLen,
                                          size_t viewOffset,
                                          size_t viewLen,
                                          int dmabufFd,
                                          std::span<const uint8_t> affineIbDevIds,
                                          bool allowRelaxedOrdering = true);

 private:
  uint8_t *hostPtr() const {
    XLOGF_IF(FATAL, isDeviceMemory(), "Device memory cannot be accessed as a host byte range");
    return begin_;
  }

  std::shared_ptr<Inner> buf_;
  uint8_t *begin_;
  size_t length_;
};

class RDMABufPool : public std::enable_shared_from_this<RDMABufPool>, folly::MoveOnly {
  struct PrivateTag {};

 public:
  RDMABufPool(PrivateTag, size_t bufSize, size_t bufCnt)
      : bufSize_(bufSize),
        bufAllocated_(0),
        sem_(bufCnt),
        mutex_(),
        freeList_() {}

  ~RDMABufPool();

  static std::shared_ptr<RDMABufPool> create(size_t bufSize, size_t bufCnt) {
    return std::make_shared<RDMABufPool>(PrivateTag(), bufSize, bufCnt);
  }

  CoTask<RDMABuf> allocate(std::optional<folly::Duration> timeout = std::nullopt);
  void deallocate(RDMABuf::Inner *buf);

  size_t bufSize() const { return bufSize_; }
  size_t freeCnt() const { return sem_.getAvailableTokens(); }
  size_t totalCnt() const { return sem_.getCapacity(); }

 private:
  size_t bufSize_;
  std::atomic<size_t> bufAllocated_;

  folly::fibers::Semaphore sem_;
  std::mutex mutex_;
  std::deque<RDMABuf::Inner *> freeList_;
};

}  // namespace hf3fs::net

template <>
struct ::hf3fs::serde::SerdeMethod<::hf3fs::net::RDMARemoteBuf> {
  static constexpr auto serialize(const net::RDMARemoteBuf &buf, auto &out) {
    // rkeys are sparse (indexed by devId), serialize only valid entries.
    uint8_t len = 0;
    for (auto it = buf.rkeys().rbegin(); it != buf.rkeys().rend(); ++it) {
      if (it->devId >= 0) {
        serde::serialize(it->devId, out);
        serde::serialize(it->rkey, out);
        ++len;
      }
    }
    serde::serialize(len, out);

    serde::serialize(buf.size(), out);
    serde::serialize(buf.addr(), out);
  }

  static Result<Void> deserialize(net::RDMARemoteBuf &buf, auto &&in) {
    uint64_t addr;
    uint64_t size;
    RETURN_AND_LOG_ON_ERROR(serde::deserialize(addr, in));
    RETURN_AND_LOG_ON_ERROR(serde::deserialize(size, in));

    uint8_t len;
    RETURN_AND_LOG_ON_ERROR(serde::deserialize(len, in));
    if (UNLIKELY(addr > UINT64_MAX - size)) {
      return makeError(StatusCode::kDataCorruption,
                       fmt::format("RDMARemoteBuf addr {:#x} + size {} overflows", addr, size));
    }

    auto rkeys = net::RDMARemoteBuf().rkeys();
    if (UNLIKELY(len > rkeys.size())) {
      return makeError(StatusCode::kDataCorruption,
                       fmt::format("RDMARemoteBuf rkey count {} exceeds max {}", len, rkeys.size()));
    }
    for (uint8_t i = 0; i < len; ++i) {
      uint32_t rkey;
      int devId;
      RETURN_AND_LOG_ON_ERROR(serde::deserialize(rkey, in));
      RETURN_AND_LOG_ON_ERROR(serde::deserialize(devId, in));
      if (UNLIKELY(devId < 0 || devId >= (int)rkeys.size() || rkeys[devId].devId >= 0)) {
        return makeError(StatusCode::kDataCorruption, fmt::format("RDMARemoteBuf invalid/duplicate devId {}", devId));
      }
      rkeys[devId] = {rkey, devId};
    }
    buf = net::RDMARemoteBuf(addr, size, rkeys);
    return Void{};
  }

  static auto serializeReadable(const net::RDMARemoteBuf &buf, auto &out) {
    auto start = out.tableBegin(false);
    {
      out.key("addr");
      serde::serialize(buf.addr(), out);
      out.key("size");
      serde::serialize(buf.size(), out);

      out.key("rkeys");
      out.arrayBegin();
      {
        for (auto &rkey : buf.rkeys()) {
          if (rkey.devId < 0) {
            continue;
          }

          auto start = out.tableBegin(false);
          out.key("rkey");
          serde::serialize(rkey.rkey, out);
          out.key("devId");
          serde::serialize(rkey.devId, out);
          out.tableEnd(start);
        }
      }
      out.arrayEnd(0);
    }
    out.tableEnd(start);
  };

  static std::string serdeToReadable(const net::RDMARemoteBuf &rdmabuf) { return serde::toJsonString(rdmabuf); }

  static Result<net::RDMARemoteBuf> serdeFromReadable(const std::string &str) {
    net::RDMARemoteBuf rdmabuf;
    auto result = serde::fromJsonString(rdmabuf, str);
    if (result) return rdmabuf;
    return makeError(result.error());
  }
};
