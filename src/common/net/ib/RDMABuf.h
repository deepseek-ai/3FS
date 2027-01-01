#pragma once

#include <algorithm>
#include <array>
#include <asm-generic/errno-base.h>
#include <atomic>
#include <bit>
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
#include <folly/small_vector.h>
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
 public:
  // Device IDs need not be contiguous. A zero rkey is valid; the bitmap is
  // the sole source of presence. No allocation or device scan on lookup.
  struct Keys {
    uint16_t mask = 0;
    std::array<uint32_t, IBDevice::kMaxDeviceCnt> values{};

    bool insert(unsigned dev, uint32_t key) {
      auto bit = RDMAAffinity::bit(dev);
      if (!bit || (mask & bit)) return false;
      mask |= bit;
      values[dev] = key;
      return true;
    }

    bool operator==(const Keys &) const = default;
  };

  RDMARemoteBuf() = default;
  RDMARemoteBuf(uint64_t addr, size_t length, const Keys &keys)
      : addr_(addr),
        length_(length),
        keys_(keys) {}

  uint64_t addr() const { return addr_; }
  size_t size() const { return length_; }

  std::optional<uint32_t> getRkey(int devId) const {
    if (!(keys_.mask & RDMAAffinity::bit(devId))) return std::nullopt;
    return keys_.values[devId];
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
    if (UNLIKELY(offset > length_ || len > length_ - offset)) {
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

  const Keys &keys() const { return keys_; }

 private:
  uint64_t addr_ = 0;
  uint64_t length_ = 0;
  Keys keys_;
};

class RDMABufPool;
class CudaContext;

class RDMABuf {
 public:
#ifndef NDEBUG
  static bool injectFailure;
#endif
  RDMABuf()
      : RDMABuf(nullptr, nullptr, 0) {}

  RDMABuf(const RDMABuf &) = default;
  RDMABuf(RDMABuf &&) = default;

  RDMABuf &operator=(const RDMABuf &) = default;
  RDMABuf &operator=(RDMABuf &&) = default;

  // Registration for peers that may only read the buffer.
  static constexpr int kRemoteReadFlags = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_READ;

  static RDMABuf allocate(size_t size) { return allocate(size, std::weak_ptr<RDMABufPool>()); }
  static RDMABuf allocate(size_t size, int accessFlags);

  bool valid() const { return buf_ != nullptr; }
  explicit operator bool() const { return valid(); }
  auto raw() const { return buf_.get(); }

  // An RDMA address is not necessarily CPU-accessible.
  uint8_t *address() const { return begin_; }
  bool isCuda() const { return buf_ && buf_->cuda; }
  CudaContext *cuda() const { return buf_ ? buf_->cuda.get() : nullptr; }
  RDMAAffinity affinity() const { return buf_ ? buf_->affinity : RDMAAffinity{}; }
  const uint8_t *ptr() const {
    XLOGF_IF(FATAL, UNLIKELY(isCuda()), "CPU access to a CUDA buffer");
    return begin_;
  }
  uint8_t *ptr() { return const_cast<uint8_t *>(std::as_const(*this).ptr()); }

  size_t capacity() const { return buf_ ? buf_->capacity() : 0; }
  size_t size() const { return length_; }
  bool empty() const { return size() == 0; }

  size_t offsetOf(const uint8_t *data) const {
    return reinterpret_cast<uintptr_t>(data) - reinterpret_cast<uintptr_t>(begin_);
  }
  bool contains(const uint8_t *data, size_t len) const { return len <= length_ && offsetOf(data) <= length_ - len; }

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

  bool tryExtend(const RDMABuf &next) {
    if (UNLIKELY(!buf_ || buf_ != next.buf_ || offsetOf(next.begin_) != length_)) {
      return false;
    }
    length_ += next.length_;
    return true;
  }

  RDMABufMR getMR(int dev) const {
    if (UNLIKELY(buf_ == nullptr)) {
      return RDMABufMR();
    }
    return buf_->getMR(dev);
  }

  RDMARemoteBuf toRemoteBuf() const { return toRemoteBuf(0, length_); }

  // Compute a remote buffer for a subrange without creating an intermediate RDMABuf
  // (avoids shared_ptr atomic refcount increment/decrement).
  RDMARemoteBuf toRemoteBuf(size_t offset, size_t length) const {
    if (UNLIKELY(!buf_) || UNLIKELY(offset > size() || length > size() - offset)) {
      return RDMARemoteBuf();
    }
    return RDMARemoteBuf(reinterpret_cast<uintptr_t>(begin_) + offset, length, buf_->rkeys);
  }

  operator RDMARemoteBuf() { return toRemoteBuf(); }

  operator std::span<const uint8_t>() const { return {ptr(), size()}; }
  operator std::span<uint8_t>() { return {ptr(), size()}; }

  operator folly::MutableByteRange() { return {ptr(), size()}; }
  operator folly::ByteRange() const { return {ptr(), size()}; }

  bool operator==(const RDMABuf &o) const = default;

 private:
  friend class RDMABufPool;
  friend class CudaContext;

  class Inner : folly::MoveOnly {
   public:
    static constexpr int kAccessFlags =
        IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ | IBV_ACCESS_RELAXED_ORDERING;

    Inner(size_t capacity, int accessFlags = kAccessFlags)
        : Inner(std::weak_ptr<RDMABufPool>(), capacity, accessFlags) {}

    Inner(std::weak_ptr<RDMABufPool> pool, size_t capacity, int accessFlags = kAccessFlags)
        : pool_(std::move(pool)),
          ptr_(nullptr),
          capacity_(capacity),
          mrs_(),
          accessFlags_(accessFlags),
          userBuffer_(false) {}

    Inner(uint8_t *buf, size_t len)
        : pool_(std::weak_ptr<RDMABufPool>()),
          ptr_(buf),
          capacity_(len),
          mrs_(),
          accessFlags_(kAccessFlags),
          userBuffer_(true) {}

    ~Inner();

    static void deallocate(Inner *ptr);

    int init();
    int allocateMemory();
    int registerMemory(int dmaBuf = -1);

    RDMABufMR getMR(int dev) const;
    std::shared_ptr<CudaContext> cuda;
    RDMAAffinity affinity;
    RDMARemoteBuf::Keys rkeys;

    const uint8_t *ptr() const { return ptr_; }
    uint8_t *ptr() { return ptr_; }
    size_t capacity() const { return capacity_; }

   private:
    std::weak_ptr<RDMABufPool> pool_;
    uint8_t *ptr_;
    size_t capacity_;
    std::array<RDMABufMR, IBDevice::kMaxDeviceCnt> mrs_;
    int accessFlags_;
    bool userBuffer_;
    folly::small_vector<IBDevice::Ptr, 4> devices_;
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

 private:
  static RDMABuf createFromDmaBuf(uint8_t *address,
                                  size_t size,
                                  int fd,
                                  RDMAAffinity affinity,
                                  std::shared_ptr<CudaContext> cuda);

  std::shared_ptr<Inner> buf_;
  uint8_t *begin_;
  size_t length_;
};

class RDMABufPool : public std::enable_shared_from_this<RDMABufPool>, folly::MoveOnly {
  struct PrivateTag {};

 public:
  RDMABufPool(PrivateTag, size_t bufSize, size_t bufCnt)
      : bufSize_(bufSize),
        sem_(bufCnt),
        mutex_(),
        freeList_(),
        bufCnt_(bufCnt),
        createdCnt_(0),
        activeCnt_(0),
        peakActive_(0) {}

  ~RDMABufPool();

  static std::shared_ptr<RDMABufPool> create(size_t bufSize, size_t bufCnt) {
    return std::make_shared<RDMABufPool>(PrivateTag(), bufSize, bufCnt);
  }

  CoTask<RDMABuf> allocate(std::optional<folly::Duration> timeout = std::nullopt);
  std::optional<RDMABuf> tryAllocate();
  void deallocate(RDMABuf::Inner *buf);

  size_t bufSize() const { return bufSize_; }
  size_t freeCnt() const { return sem_.getAvailableTokens(); }
  size_t bufCnt() const {
    std::lock_guard<std::mutex> guard(mutex_);
    return bufCnt_;
  }
  size_t createdCnt() const {
    std::lock_guard<std::mutex> guard(mutex_);
    return createdCnt_;
  }

  void setBufCnt(size_t newCnt);

  size_t releaseUnused(size_t extraCnt);

 private:
  size_t bufSize_;
  folly::fibers::Semaphore sem_;
  mutable std::mutex mutex_;
  std::deque<RDMABuf::Inner *> freeList_;
  size_t bufCnt_;
  size_t createdCnt_;
  size_t activeCnt_;
  size_t peakActive_;
};

}  // namespace hf3fs::net

template <>
struct ::hf3fs::serde::SerdeMethod<::hf3fs::net::RDMARemoteBuf> {
  static constexpr auto serialize(const net::RDMARemoteBuf &buf, auto &out) {
    // Serde prepends fields; visit set bits in reverse to emit ascending IDs.
    const auto &keys = buf.keys();
    for (auto mask = keys.mask; mask;) {
      int id = std::bit_width(mask) - 1;
      serde::serialize(id, out);
      serde::serialize(keys.values[id], out);
      mask ^= net::RDMAAffinity::bit(id);
    }
    serde::serialize(uint8_t(std::popcount(keys.mask)), out);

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
    if (len > net::IBDevice::kMaxDeviceCnt || size > UINT64_MAX - addr) {
      return makeError(StatusCode::kInvalidArg, "invalid RDMA descriptor");
    }
    net::RDMARemoteBuf::Keys keys;
    for (unsigned i = 0; i < len; ++i) {
      uint32_t rkey;
      int devId;
      RETURN_AND_LOG_ON_ERROR(serde::deserialize(rkey, in));
      RETURN_AND_LOG_ON_ERROR(serde::deserialize(devId, in));
      if (!keys.insert(devId, rkey)) {
        return makeError(StatusCode::kInvalidArg, "invalid or duplicate RDMA device");
      }
    }
    buf = net::RDMARemoteBuf(addr, size, keys);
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
        const auto &keys = buf.keys();
        for (auto mask = keys.mask; mask; mask &= mask - 1) {
          int id = std::countr_zero(mask);
          auto start = out.tableBegin(false);
          out.key("rkey");
          serde::serialize(keys.values[id], out);
          out.key("devId");
          serde::serialize(id, out);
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
