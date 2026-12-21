#pragma once

#include <atomic>
#include <boost/core/ignore_unused.hpp>
#include <cstdint>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

#include "TargetSelection.h"
#include "UpdateChannelAllocator.h"
#include "client/mgmtd/ICommonMgmtdClient.h"
#include "client/storage/blob/DmaPoolAllocator.h"
#include "common/net/Client.h"
#include "common/utils/Address.h"
#include "common/utils/CPUExecutorGroup.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "common/utils/Semaphore.h"
#include "common/utils/StatusCode.h"
#include "common/utils/StatusCodeConversion.h"
#include "fbs/mgmtd/RoutingInfo.h"
#include "fbs/storage/Common.h"

namespace hf3fs::storage::client {

/* Dynamic routing info for accessing a storage target */

class RoutingTarget {
 public:
  RoutingTarget() = default;

  RoutingTarget(ChainId chainId)
      : chainId(chainId) {}

  ~RoutingTarget() {
    XLOGF_IF(DFATAL,
             channel.id != ChannelId{0},
             "Leaked update channel, routing target: {}, stack trace: {}",
             *this,
             folly::symbolizer::getStackTraceStr());
  }

  const hf3fs::storage::VersionedChainId getVersionedChainId() const { return {chainId, chainVer}; };

 public:
  ChainId chainId;
  ChainVer chainVer;
  flat::RoutingInfoVersion routingInfoVer;
  SlimTargetInfo targetInfo;
  UpdateChannel channel;
};

/* Helper functions for status code */

inline bool isPermanentError(status_code_t statusCode) {
  switch (statusCode) {
    case StorageClientCode::kMemoryError:
    case StorageClientCode::kInvalidArg:
    case StorageClientCode::kChunkNotFound:
    case StorageClientCode::kBadConfig:
    case StorageClientCode::kProtocolMismatch:
    case StorageClientCode::kRequestCanceled:
    case StorageClientCode::kReadOnlyServer:
    case StorageClientCode::kAccessDenied:
    case StorageClientCode::kFoundBug:
    case StorageClientCode::kChunkVersionChanged:
    case StorageClientCode::kChecksumMismatch:
    case StorageClientCode::kChunkETagMismatch:
    case StorageClientCode::kChunkDataMismatch:
    case StorageClientCode::kChunkAccessTimestampMismatch:
    case StorageClientCode::kChunkAlreadyExists:
    case StorageClientCode::kTxnPermanentError:
    case StorageClientCode::kStaleVersion:
    case StorageClientCode::kBlobAlreadyExists:
    case StorageClientCode::kECBlobUnrecoverable:
    case StorageClientCode::kWriteConflict:
      return true;
  }

  return false;
}

inline bool isTemporarilyUnavailable(status_code_t statusCode) {
  switch (statusCode) {
    case StorageClientCode::kCommError:
    case StorageClientCode::kTimeout:
    case StorageClientCode::kRemoteIOError:
    case StorageClientCode::kConnectTimeout:
    case StorageClientCode::kTargetOffline:
      return true;
  }

  return false;
}

inline bool isFastRetryError(status_code_t statusCode) {
  switch (statusCode) {
    case StorageClientCode::kRoutingVersionMismatch:
    case StorageClientCode::kChunkNotCommit:
    case StorageClientCode::kTxnFastRetry:
      return true;
  }

  return false;
}

/* Storage operation shared interface */

template <typename ResultType>
class OpBase {
 public:
  using typeOfResult = ResultType;

 public:
  OpBase(const RequestId &requestId, const ChainId &chainId, void *const userCtx)
      : requestId(requestId),
        routingTarget(chainId),
        userCtx(userCtx),
        callerInfo() {}
  virtual ~OpBase() = default;

  virtual Status status() const {
    if constexpr (requires { result.statusCode; }) {
      return result.statusCode ? Status(StatusCode::kOK) : result.statusCode.error();
    } else if constexpr (requires { result.lengthInfo; }) {
      return result.lengthInfo ? Status(StatusCode::kOK) : result.lengthInfo.error();
    } else {
      return result ? Status(StatusCode::kOK) : result.error();
    }
  };

  virtual status_code_t statusCode() const {
    if constexpr (requires { result.statusCode; }) {
      return hf3fs::getStatusCode(result.statusCode);
    } else if constexpr (requires { result.lengthInfo; }) {
      return hf3fs::getStatusCode(result.lengthInfo);
    } else {
      return hf3fs::getStatusCode(result);
    }
  };

  // Use statusCode() instead of status(): status() deep-copies the error Status (heap-allocated
  // rep + message) which is hot when checked per-op on error-heavy paths (e.g. cache misses).
  virtual bool success() const { return statusCode() == StatusCode::kOK; }
  virtual bool failure() const { return statusCode() != StatusCode::kOK; }

  virtual uint32_t resultLen() const { return 0; }
  virtual size_t dataLen() const { return 0; }
  virtual uint8_t *dataEnd() const { return nullptr; }

  virtual ChainId chainId() const { return routingTarget.chainId; }
  virtual ChunkIdRange chunkRange() const = 0;
  virtual uint32_t numProcessedChunks() const = 0;
  virtual std::vector<ChunkId> chunkIds() const = 0;
  virtual size_t numChunkIds() const = 0;

  /// Returns context string for log output. Default: routing target + chunk range.
  /// Override in subclasses where those fields are meaningless (e.g. Transaction).
  virtual std::string logContext() const {
    return fmt::format("routing target: {}, chunk range: {}", routingTarget, chunkRange());
  }

  virtual void resetResult() { result = initialResult(); };

  virtual void setResult(ResultType res) {
    result = std::move(res);

    if constexpr (requires { result.statusCode; }) {
      result.statusCode = StatusCodeConversion::convertToStorageClientCode(std::move(result.statusCode));
    } else if constexpr (requires { result.lengthInfo; }) {
      result.lengthInfo = StatusCodeConversion::convertToStorageClientCode(std::move(result.lengthInfo));
    } else {
      result = StatusCodeConversion::convertToStorageClientCode(std::move(result));
    }

    const auto code = statusCode();
    XLOGF_IF(DBG3,
             code != StatusCode::kOK && code != StorageClientCode::kChunkNotFound &&
                 code != StorageClientCode::kBlobAlreadyExists && !hasFastRetryError(),
             "Operation {} with id {}, {}, status: {}{}",
             fmt::ptr(this),
             requestId,
             logContext(),
             status(),
             callerInfo.empty() ? std::string() : fmt::format(", caller: {}", callerInfo));
  }

  virtual void setErrorCode(Status status) {
    if constexpr (requires { ResultType(status); }) {
      setResult(ResultType(status));
    } else {
      setResult(makeError(status));
    }
  }

  virtual bool hasPermanentError() const {
    return isPermanentError(statusCode()) || (failFastIfChainUnavailable && chainUnavailable()) ||
           (failFastIfBandwidthThrottled && bandwidthThrottled());
  }
  virtual bool hasFastRetryError() const { return isFastRetryError(statusCode()); }
  virtual bool targetTempUnavailable() const { return isTemporarilyUnavailable(statusCode()); }
  virtual bool chainUnavailable() const { return statusCode() == StorageClientCode::kChainUnavailable; }
  virtual bool bandwidthThrottled() const { return statusCode() == StorageClientCode::kBandwidthThrottled; }
  virtual bool abortedByBatch() const { return statusCode() == StorageClientCode::kAbortedByBatch; }
  virtual bool connectTimeout() const { return statusCode() == StorageClientCode::kConnectTimeout; }

  virtual void setRoutingTarget(const ChainVer &chainVer,
                                const flat::RoutingInfoVersion &routingInfoVer,
                                const SlimTargetInfo &targetInfo) {
    routingTarget.chainVer = chainVer;
    routingTarget.routingInfoVer = routingInfoVer;
    routingTarget.targetInfo = targetInfo;
  }

  virtual void allocateChannel(UpdateChannelAllocator::Batch &chanBatch, bool reallocate) {
    if (reallocate || routingTarget.channel.id == ChannelId{0}) {
      chanBatch.allocate(routingTarget.channel, chunkRange().maxNumChunkIdsToProcess);
    }
  }

  virtual void releaseChannel(UpdateChannelAllocator::Batch &chanBatch) {
    if (routingTarget.channel.id != ChannelId{0}) {
      XLOGF(DBG7, "Released {} of operation {} with {}", routingTarget.channel, fmt::ptr(this), requestId);
      chanBatch.release(routingTarget.channel);
      routingTarget.channel.id = ChannelId{0};
    }
  }

  virtual bool allocatedChannel() const { return routingTarget.channel.id != ChannelId{0}; }

  static ResultType initialResult() {
    if constexpr (requires { ResultType{}; }) {
      return ResultType{};
    } else {
      return makeError(StorageClientCode::kNotInitialized);
    }
  }

 public:
  RequestId requestId;
  RoutingTarget routingTarget;
  void *const userCtx;
  ResultType result = initialResult();
  std::string_view callerInfo;  // upper-layer caller tag for debug logging
  bool failFastIfChainUnavailable = false;
  bool failFastIfBandwidthThrottled = false;

  /// When set, selectRoutingTargetForOps will route this op to the specified target
  /// instead of using the TargetSelectionStrategy. The target must be in servingTargets.
  std::optional<TargetId> preferredTargetId;
};

template <typename ResultType>
class RangeOpBase : public OpBase<ResultType> {
 public:
  RangeOpBase(const RequestId &requestId, const ChainId &chainId, const ChunkIdRange &range, void *const userCtx)
      : OpBase<ResultType>(requestId, chainId, userCtx),
        range(range) {}

  ChunkIdRange chunkRange() const override { return range; };

  std::vector<ChunkId> chunkIds() const override { return {range.begin, range.end}; }
  size_t numChunkIds() const override { return 2; }

 public:
  const ChunkIdRange range;
};

template <typename ResultType>
class PointOpBase : public OpBase<ResultType> {
 public:
  PointOpBase(const RequestId &requestId, const ChainId &chainId, const ChunkId &chunkId, void *const userCtx)
      : OpBase<ResultType>(requestId, chainId, userCtx),
        chunkId(chunkId) {}

  ChunkIdRange chunkRange() const override { return {chunkId, chunkId, 1}; }

  std::vector<ChunkId> chunkIds() const override { return {chunkId}; }
  size_t numChunkIds() const override { return 1; }

 public:
  const ChunkId chunkId;
};

template <typename T, typename R = typename T::typeOfResult>
concept OpType = std::is_base_of_v<OpBase<R>, T>;

/* Read/write IOs */

class IOBuffer : public folly::MoveOnly {
 public:
  uint8_t *data() const { return const_cast<uint8_t *>(rdmabuf.ptr()); }
  uint8_t *address() const { return rdmabuf.address(); }
  size_t offsetOf(const uint8_t *ptr) const { return rdmabuf.offsetOf(ptr); }
  net::CudaContext *cuda() const { return rdmabuf.cuda(); }
  net::RDMAAffinity affinity() const { return rdmabuf.affinity(); }

  size_t size() const { return rdmabuf.size(); }

  bool contains(const uint8_t *data, uint32_t len) const { return rdmabuf.contains(data, len); }

  net::RDMABuf subrange(size_t offset, size_t length) const { return rdmabuf.subrange(offset, length); }

  // Convert a subrange to a remote buffer without creating an intermediate RDMABuf.
  net::RDMARemoteBuf toRemoteBuf(size_t offset, size_t length) const { return rdmabuf.toRemoteBuf(offset, length); }

  IOBuffer(hf3fs::net::RDMABuf rdmabuf)
      : rdmabuf(std::move(rdmabuf)) {}

 private:
  const hf3fs::net::RDMABuf rdmabuf;

  friend class IOBase;
  friend class StorageClient;
  friend class StorageClientImpl;
  friend class StorageClientBlobImpl;
  friend class StorageClientInMem;
  friend class EncodeIO;
  friend class ReconstructIO;
};

class IOBase : public PointOpBase<IOResult>, folly::MoveOnly {
 protected:
  IOBase(RequestId requestId,
         ChainId chainId,
         const ChunkId &chunkId,
         uint32_t offset,
         uint32_t length,
         uint32_t chunkSize,
         uint8_t *data,
         IOBuffer *buffer,
         void *userCtx)
      : PointOpBase(requestId, chainId, chunkId, userCtx),
        offset(offset),
        length(length),
        chunkSize(chunkSize),
        data(data),
        buffer(buffer),
        inlineXmit(false) {}

 public:
  uint32_t resultLen() const override { return result.lengthInfo ? *result.lengthInfo : 0; }
  size_t dataLen() const override { return length; }
  uint8_t *dataEnd() const override { return reinterpret_cast<uint8_t *>(reinterpret_cast<uintptr_t>(data) + length); }
  uint32_t numProcessedChunks() const override { return bool(result.lengthInfo); }

  net::RDMABuf rdmabuf(std::optional<uint32_t> length = {}) const {
    auto len = length.value_or(this->length);
    if (!buffer || len > this->length) return {};
    return buffer->subrange(buffer->offsetOf(data), len);
  }

  virtual bool validateDataRange() const {
    if (this->chunkSize > 0 && this->offset + this->length > this->chunkSize) {
      XLOGF(ERR,
            "IO range is out of the chunk boundary: offset {}, length {}, chunk size {}",
            this->offset,
            this->length,
            this->chunkSize);
      return {};
    }

    if (this->buffer != nullptr && this->data != nullptr) {
      if (!this->buffer->contains(this->data, this->length)) {
        XLOGF(ERR,
              "User data does not fall in the range of IO buffer {} (address {}, size {}): data address {}, "
              "length {}",
              fmt::ptr(this->buffer),
              fmt::ptr(this->buffer->address()),
              this->buffer->size(),
              fmt::ptr(this->data),
              this->length);
        return false;
      }
    }

    return true;
  }

 public:
  const uint32_t offset;
  const uint32_t length;
  const uint32_t chunkSize;
  uint8_t *const data;
  // for batch read, if the user does not provide rdmabuf, the payload arrives inline
  // (result.allocatedBuf) and is copied into `data`; the blob client does the same,
  // staging EC-form reads through its DMA pool (see StorageClientBlobImpl::readImpl).
  IOBuffer *const buffer;
  bool inlineXmit;

  bool inlineOnly() const { return buffer == nullptr; }
  net::RDMAAffinity affinity() const { return buffer ? buffer->affinity() : net::RDMAAffinity{}; }
  net::CudaContext *cuda() const { return buffer ? buffer->cuda() : nullptr; }
  bool canInline(bool small) const { return inlineOnly() || (small && !cuda()); }

  friend class ReadIO;
  friend class WriteIO;
  friend class CopyIO;
  friend class EncodeIO;
  friend class ReconstructIO;
  friend class GCIO;
};

template <typename T>
concept IOType = std::is_base_of_v<IOBase, T>;

/// Shared by a group of sibling reads of which the caller needs only `required` usable
/// successes (e.g. EC reads that decode from any k of the k+m fragments). Once satisfied,
/// the retry loop abandons the group's remaining failed reads (each keeps the error of
/// its last attempt) instead of retrying them. When expectedEtag is non-empty, only reads
/// returning that etag count as usable. Not owned by the IOs — must outlive the batchRead call.
struct ReadQuorum {
  ReadQuorum(uint32_t required, ETag expectedEtag = {}, uint32_t alreadySatisfied = 0)
      : required(required),
        expectedEtag(std::move(expectedEtag)),
        satisfied(alreadySatisfied) {}

  void recordSuccess(const ETag &etag) {
    if (expectedEtag.empty() || etag == expectedEtag) satisfied.fetch_add(1, std::memory_order_relaxed);
  }

  bool isSatisfied() const { return satisfied.load(std::memory_order_relaxed) >= required; }

  const uint32_t required;
  const ETag expectedEtag;
  std::atomic<uint32_t> satisfied;
};

class ReadIO : public IOBase {
 private:
  ReadIO(ChainId chainId,
         const ChunkId &chunkId,
         uint32_t offset,
         uint32_t length,
         uint8_t *data,
         IOBuffer *buffer,
         void *userCtx)
      : IOBase(RequestId{0}, chainId, chunkId, offset, length, 0 /*chunkSize*/, data, buffer, userCtx) {}

 public:
  uint32_t setData(const uint8_t *const buffer, uint32_t len) {
    if (len != resultLen()) {
      XLOGF(DFATAL, "[BUG] Buffer size {} not equal to result size {}", len, resultLen());
      setErrorCode(Status(StorageClientCode::kFoundBug));
      return 0;
    }

    if (this->data == nullptr) {
      XLOGF(DFATAL, "[BUG] Data buffer of {} is null", fmt::ptr(this));
      setErrorCode(Status(StorageClientCode::kFoundBug));
      return 0;
    }

    if (UNLIKELY(cuda() != nullptr)) {
      setErrorCode(Status(StorageClientCode::kProtocolMismatch, "inline data for CUDA destination"));
      return 0;
    }
    uint32_t copyLen = std::min(len, this->length);
    std::memcpy(this->data, buffer, copyLen);
    return copyLen;
  }

  bool verifyChecksum(bool injectError = false) {
    if (UNLIKELY(cuda() != nullptr)) {
      setErrorCode(Status(StorageClientCode::kInvalidArg, "CUDA reads require batch verification"));
      return false;
    }
    if (this->data && this->result.lengthInfo && *this->result.lengthInfo > 0) {
      auto checksum = ChecksumInfo::create(this->result.checksum.type, this->data, *this->result.lengthInfo);
      if (FAULT_INJECTION_POINT(injectError, true, checksum != this->result.checksum)) {
        XLOGF_IF(DFATAL,
                 !injectError,
                 "Local checksum {} not equal to checksum {} generated by server, routing target: {}",
                 checksum,
                 this->result.checksum,
                 this->routingTarget);
        this->setErrorCode(Status(StorageClientCode::kChecksumMismatch));
        return false;
      }
    }
    return true;
  }

  bool validateDataRange() const override {
    if (this->buffer != nullptr && this->data == nullptr) {
      XLOGF(ERR, "IO buffer is {} but user data of the read {} is null", fmt::ptr(this->buffer), fmt::ptr(this->data));
      return false;
    }

    return IOBase::validateDataRange();
  }

  friend class StorageClient;
  friend class StorageClientImpl;
  friend class StorageClientBlobImpl;
  friend class StorageClientInMem;

 public:
  std::vector<ReadIO> splittedIOs;
  ReadFlags readFlags{};
  ReadQuorum *quorum = nullptr;  // optional sibling-read quorum, see ReadQuorum
};

class WriteIO : public IOBase {
 private:
  WriteIO(RequestId requestId,
          ChainId chainId,
          const ChunkId &chunkId,
          uint32_t offset,
          uint32_t length,
          uint32_t chunkSize,
          uint8_t *data,
          IOBuffer *buffer,
          void *userCtx)
      : IOBase(requestId, chainId, chunkId, offset, length, chunkSize, data, buffer, userCtx) {}

  WriteIO(RequestId requestId,
          ChainId chainId,
          const ChunkId &chunkId,
          uint32_t offset,
          uint32_t length,
          uint32_t chunkSize,
          uint8_t *data,
          IOBuffer *buffer,
          UpdateFlags flags,
          const ETag &expectedTag,
          const ETag &desiredTag,
          void *userCtx)
      : IOBase(requestId, chainId, chunkId, offset, length, chunkSize, data, buffer, userCtx),
        flags(flags),
        expectedTag(expectedTag),
        desiredTag(desiredTag) {}

 public:
  const ChecksumInfo &localChecksum() const { return checksum; }

  void computeChecksum(ChecksumType checksumType, bool injectError = false) {
    checksum = FAULT_INJECTION_POINT(injectError,
                                     ChecksumInfo::create(checksumType, data, std::max(length / 2, 1U)),
                                     ChecksumInfo::create(checksumType, data, length));
  }

  bool validateDataRange() const override {
    if (this->data == nullptr) {
      XLOGF(ERR, "User data of the write is null");
      return false;
    }

    return IOBase::validateDataRange();
  }

#ifndef NDEBUG
  int testAction = 0;
#endif

 private:
  friend class StorageClient;
  friend class StorageClientImpl;
  friend class StorageClientBlobImpl;
  friend class StorageClientInMem;

 public:
  const UpdateFlags flags{};
  const ETag expectedTag;
  const ETag desiredTag;
  mutable ChecksumInfo checksum;
};

class CopyIO : public IOBase {
 private:
  static uint32_t getTotalLength(const std::vector<SourceChunk> sourceChunks) {
    uint32_t totalLength = 0;
    for (auto &c : sourceChunks) {
      totalLength += c.length;
    }
    return totalLength;
  }

  CopyIO(RequestId requestId,
         ChainId chainId,
         const ChunkId &chunkId,
         uint32_t chunkSize,
         std::vector<SourceChunk> sourceChunks,
         void *userCtx)
      : IOBase(requestId,
               chainId,
               chunkId,
               0,
               getTotalLength(sourceChunks),
               chunkSize,
               nullptr /* data */,
               nullptr /* buffer */,
               userCtx),
        sourceChunks(std::move(sourceChunks)) {}

  friend class StorageClient;
  friend class StorageClientImpl;
  friend class StorageClientBlobImpl;
  friend class StorageClientInMem;

 public:
  std::vector<SourceChunk> sourceChunks;
};

/* Read/write options */

class DebugOptions : public hf3fs::ConfigBase<DebugOptions> {
  CONFIG_HOT_UPDATED_ITEM(bypass_disk_io, false);
  CONFIG_HOT_UPDATED_ITEM(bypass_rdma_xmit, false);
  CONFIG_HOT_UPDATED_ITEM(inject_random_server_error, false);
  CONFIG_HOT_UPDATED_ITEM(inject_random_client_error, false);
  CONFIG_HOT_UPDATED_ITEM(max_num_of_injection_points, 100);

 public:
  DebugFlags toDebugFlags() const {
#ifndef NDEBUG
    return DebugFlags{
        .injectRandomServerError = inject_random_server_error(),
        .injectRandomClientError = inject_random_client_error(),
        .numOfInjectPtsBeforeFail = (uint16_t)folly::Random::rand32(1, max_num_of_injection_points() + 1)};
#else
    return DebugFlags{};
#endif
  }
};

class RetryOptions : public hf3fs::ConfigBase<RetryOptions> {
  CONFIG_HOT_UPDATED_ITEM(init_wait_time, Duration::zero());  // if set to zero, use the value from client config
  CONFIG_HOT_UPDATED_ITEM(max_wait_time, Duration::zero());   // if set to zero, use the value from client config
  CONFIG_HOT_UPDATED_ITEM(max_retry_time, Duration::zero());  // if set to zero, use the value from client config
  CONFIG_HOT_UPDATED_ITEM(retry_permanent_error, false);
  CONFIG_HOT_UPDATED_ITEM(max_failures_before_failover,
                          0U);  // max number of failed retries before switching to alternative targets;
                                // if set to zero, use the value from client config
  CONFIG_HOT_UPDATED_ITEM(cooldown_secs_after_failure,
                          0U);  // duration in seconds to skip a target after it crosses the failure threshold;
                                // if set to zero, use the value from client config
  CONFIG_HOT_UPDATED_ITEM(connect_timeout_multiplier,
                          0U);  // scale retry timeouts by this factor on connect timeout;
                                // if set to zero, use the value from client config

 public:
  /// Return a copy of `override` with zero fields filled from `*this`.
  RetryOptions mergeWith(RetryOptions override) const {
    if (override.init_wait_time() == Duration::zero()) override.set_init_wait_time(this->init_wait_time());
    if (override.max_wait_time() == Duration::zero()) override.set_max_wait_time(this->max_wait_time());
    if (override.max_retry_time() == Duration::zero()) override.set_max_retry_time(this->max_retry_time());
    override.set_retry_permanent_error(this->retry_permanent_error() || override.retry_permanent_error());
    if (override.max_failures_before_failover() == 0)
      override.set_max_failures_before_failover(this->max_failures_before_failover());
    if (override.cooldown_secs_after_failure() == 0)
      override.set_cooldown_secs_after_failure(this->cooldown_secs_after_failure());
    if (override.connect_timeout_multiplier() == 0)
      override.set_connect_timeout_multiplier(this->connect_timeout_multiplier());
    return override;
  }
};

class ReadOptions : public hf3fs::ConfigBase<ReadOptions> {
  CONFIG_OBJ(debug, DebugOptions);
  CONFIG_OBJ(retry, RetryOptions);
  CONFIG_OBJ(targetSelection, TargetSelectionOptions);
  CONFIG_HOT_UPDATED_ITEM(enableChecksum, false);
  CONFIG_HOT_UPDATED_ITEM(allowReadUncommitted, false);
  CONFIG_HOT_UPDATED_ITEM(updateAccessTsPrimary, false);
  CONFIG_HOT_UPDATED_ITEM(updateAccessTsSecondary, false);

 public:
  bool verifyChecksum() const {
#ifndef NDEBUG
    bool enabled = true;
#else
    bool enabled = enableChecksum();
#endif

    return enabled && !debug().bypass_disk_io() && !debug().bypass_rdma_xmit();
  }
};

class WriteOptions : public hf3fs::ConfigBase<WriteOptions> {
  CONFIG_OBJ(debug, DebugOptions);
  CONFIG_OBJ(retry, RetryOptions);
  CONFIG_OBJ(targetSelection, TargetSelectionOptions);  // for test only
  CONFIG_HOT_UPDATED_ITEM(enableChecksum, true);
  // A retry may execute the entire update request again when this is enabled.
  CONFIG_HOT_UPDATED_ITEM(skipDeduplication, false);

 public:
  bool verifyChecksum() const {
#ifndef NDEBUG
    bool enabled = true;
#else
    bool enabled = enableChecksum();
#endif

    return enabled && !debug().bypass_disk_io() && !debug().bypass_rdma_xmit();
  }
};

class IoOptions : public ConfigBase<IoOptions> {
  CONFIG_OBJ(read, ReadOptions);
  CONFIG_OBJ(write, WriteOptions);
};

/* queryLastChunk */

class QueryLastChunkOp : public RangeOpBase<QueryLastChunkResult>, folly::MoveOnly {
 private:
  QueryLastChunkOp(ChainId chainId, ChunkIdRange range, void *userCtx)
      : RangeOpBase(RequestId{}, chainId, range, userCtx) {}

 public:
  uint32_t numProcessedChunks() const override { return result.statusCode ? result.totalNumChunks : 0; }

 public:
  friend class StorageClient;
  friend class StorageClientImpl;
  friend class StorageClientBlobImpl;
  friend class StorageClientInMem;
};

/* listChunks */
class ListChunksOp : public RangeOpBase<ListChunksResult>, folly::MoveOnly {
 private:
  ListChunksOp(ChainId chainId, ChunkIdRange range, void *userCtx)
      : RangeOpBase(RequestId{}, chainId, range, userCtx) {}

  ListChunksOp(ChainId chainId, TimestampRange range, uint32_t maxNumChunkIdsToProcess, void *userCtx)
      : RangeOpBase(RequestId{}, chainId, ChunkIdRange{{}, {}, maxNumChunkIdsToProcess}, userCtx),
        timestampRange(range) {}

  ListChunksOp(ChainId chainId, ChunkIdRange chunkRange, TimestampRange timeRange, void *userCtx)
      : RangeOpBase(RequestId{}, chainId, chunkRange, userCtx),
        timestampRange(timeRange) {}

 public:
  uint32_t numProcessedChunks() const override { return result.statusCode ? result.chunkMetaVec.size() : 0; }
  const ChunkMetaVector *chunkMetaVec() { return result.statusCode ? &result.chunkMetaVec : nullptr; }

 public:
  const std::optional<TimestampRange> timestampRange;
  mutable std::optional<TimestampRange> nextTimestampRange;

 public:
  friend class StorageClient;
  friend class StorageClientImpl;
  friend class StorageClientBlobImpl;
  friend class StorageClientInMem;
};

/* removeChunks */

class RemoveChunksOp : public RangeOpBase<RemoveChunksResult>, folly::MoveOnly {
 private:
  RemoveChunksOp(RequestId requestId, ChainId chainId, ChunkIdRange range, void *userCtx)
      : RangeOpBase(requestId, chainId, range, userCtx) {}

  RemoveChunksOp(RequestId requestId,
                 ChainId chainId,
                 ChunkIdRange range,
                 UpdateFlags flags,
                 ETag expectedEtag,
                 uint64_t maxAccessTimestamp,
                 void *userCtx)
      : RangeOpBase(requestId, chainId, range, userCtx),
        flags(flags),
        expectedEtag(std::move(expectedEtag)),
        maxAccessTimestamp(maxAccessTimestamp) {}

 public:
  // A range remove is not atomic. Preserve the number removed before an error so callers can
  // observe partial progress.
  uint32_t numProcessedChunks() const override { return result.numChunksRemoved; }

  // The blob client rejects ops that set conditional guards or flags (kInvalidArg).
  UpdateFlags flags{};
  ETag expectedEtag;
  uint64_t maxAccessTimestamp = 0;

 public:
  friend class StorageClient;
  friend class StorageClientImpl;
  friend class StorageClientBlobImpl;
  friend class StorageClientInMem;
};

/* truncateChunks */

class TruncateChunkOp : public PointOpBase<IOResult>, folly::MoveOnly {
 private:
  TruncateChunkOp(RequestId requestId,
                  ChainId chainId,
                  const ChunkId &chunkId,
                  uint32_t chunkLen,
                  uint32_t chunkSize,
                  bool onlyExtendChunk,
                  void *userCtx)
      : PointOpBase(requestId, chainId, chunkId, userCtx),
        chunkLen(chunkLen),
        chunkSize(chunkSize),
        onlyExtendChunk(onlyExtendChunk) {}

 public:
  uint32_t numProcessedChunks() const override { return bool(result.lengthInfo); }

 public:
  const uint32_t chunkLen;
  const uint32_t chunkSize;
  bool onlyExtendChunk;
  // IOResult result; result.lengthInfo == chunkLen if the op succeeds

  friend class StorageClient;
  friend class StorageClientImpl;
  friend class StorageClientBlobImpl;
  friend class StorageClientInMem;
};

/* Storage client */

class StorageClient : public folly::MoveOnly {
 public:
  enum class ImplementationType {
    RPC,
    InMem,
    Blob,
    Txn,
  };

  enum class BatchPackingMode {
    FillToLimit,
    Balanced,
  };

  enum class MethodType {
    batchRead = 0,
    batchWrite,
    read,
    write,
    queryLastChunk,
    removeChunks,
    truncateChunks,
    querySpaceInfo,
    createTarget,
    offlineTarget,
    removeTarget,
    queryTargets,
    queryChunk,
    getAllChunkMetadata,
    listChunks,
    copy,
    batchCopy,
    batchMultiRead,
    batchMultiUpdate,
    batchMultiListChunks,
    batchTransaction,
    /** for blob client */
    batchEncode,
    batchReconstruct,
    batchGC,
    batchInterruptEncode,
    listECBlobs,
    listGCInfos,
    batchCheckBlobs,
    enableTarget,
    mergeQueryChunks,
    /* enum sentinel */
    METHOD_COUNT,
  };

  class RetryConfig : public RetryOptions {
   public:
    RetryConfig() {
      set_init_wait_time(10_s);
      set_max_wait_time(30_s);
      set_max_retry_time(60_s);
      set_max_failures_before_failover(3);
      set_cooldown_secs_after_failure(10);
      set_connect_timeout_multiplier(1);
    }
  };

  class OperationConcurrency : public hf3fs::ConfigBase<OperationConcurrency> {
    CONFIG_ITEM(max_batch_size, 128U);
    CONFIG_ITEM(max_batch_bytes, 64_MB);
    CONFIG_ITEM(max_concurrent_requests, 32U);
    CONFIG_ITEM(max_concurrent_requests_per_server, 8U);
    CONFIG_HOT_UPDATED_ITEM(random_shuffle_requests, true);
    CONFIG_HOT_UPDATED_ITEM(process_batches_in_parallel, true);  // legacy, kept for config compatibility
  };

  class HotLoadOperationConcurrency : public hf3fs::ConfigBase<HotLoadOperationConcurrency> {
    // FillToLimit fills to the caps; Balanced balances batches using total operation sizes.
    CONFIG_HOT_UPDATED_ITEM(batch_packing_mode, BatchPackingMode::Balanced);
    CONFIG_HOT_UPDATED_ITEM(max_batch_size, 128U);
    CONFIG_HOT_UPDATED_ITEM(max_batch_bytes, 64_MB);
    CONFIG_HOT_UPDATED_ITEM(max_concurrent_requests, 32U);
    CONFIG_HOT_UPDATED_ITEM(max_concurrent_requests_per_server, 8U);
    CONFIG_HOT_UPDATED_ITEM(max_concurrent_batches_per_call, 0U);
    CONFIG_HOT_UPDATED_ITEM(max_concurrent_user_calls, 0U);
    CONFIG_HOT_UPDATED_ITEM(random_shuffle_requests, true);
    CONFIG_HOT_UPDATED_ITEM(process_batches_in_parallel, true);  // legacy, kept for config compatibility
    // Batches of one call start inline, one after another: each runs until its RPC is in flight
    // before the next starts. A call with more batches than this is split into slices of at most
    // this size; the caller starts the first slice and each other slice costs two executor
    // handoffs (start and rejoin). 0 = no limit (no slicing). Ignored when
    // max_concurrent_batches_per_call limits the call.
    CONFIG_HOT_UPDATED_ITEM(max_dispatch_slice_size, 0U);

   public:
    // Returns effective batch concurrency: respects legacy process_batches_in_parallel flag.
    size_t effectiveBatchConcurrency() const {
      return process_batches_in_parallel() ? max_concurrent_batches_per_call() : 1;
    }
  };

  class TrafficControlConfig : public hf3fs::ConfigBase<TrafficControlConfig> {
    CONFIG_OBJ(read, HotLoadOperationConcurrency);
    CONFIG_OBJ(write, HotLoadOperationConcurrency);
    CONFIG_OBJ(query, HotLoadOperationConcurrency);
    CONFIG_OBJ(remove, HotLoadOperationConcurrency);
    CONFIG_OBJ(truncate, HotLoadOperationConcurrency);
    CONFIG_OBJ(copy, HotLoadOperationConcurrency);
    // Merge compatible read and multiread batches while waiting for concurrency permits.
    CONFIG_HOT_UPDATED_ITEM(merge_pending_read_batches, false);
    CONFIG_HOT_UPDATED_ITEM(reallocate_channel, false);

   public:
    size_t maxConcurrentUpdates() const {
      return std::max({write().max_concurrent_requests() * write().max_batch_size(),
                       remove().max_concurrent_requests() * remove().max_batch_size(),
                       truncate().max_concurrent_requests() * truncate().max_batch_size(),
                       copy().max_concurrent_requests() * copy().max_batch_size()});
    }

    Result<Void> overallValidate() const override {
      const auto maxConcurrentUpdates = this->maxConcurrentUpdates();
      const bool validConfig = maxConcurrentUpdates <= UpdateChannelAllocator::kMaxNumChannels;

      if (!validConfig) {
        XLOGF(DFATAL,
              "Bad config: traffic_control.maxConcurrentUpdates {} > UpdateChannelAllocator::kMaxNumChannels {}",
              maxConcurrentUpdates,
              UpdateChannelAllocator::kMaxNumChannels);
        return makeError(StorageClientCode::kBadConfig);
      }

      return Void{};
    }
  };

  class Config : public hf3fs::ConfigBase<Config> {
   public:
    CONFIG_OBJ(net_client, hf3fs::net::Client::Config);
    CONFIG_OBJ(net_client_for_updates, hf3fs::net::Client::Config);
    CONFIG_OBJ(retry, RetryConfig);
    CONFIG_OBJ(traffic_control, TrafficControlConfig);
    CONFIG_ITEM(implementation_type, ImplementationType::RPC);
    CONFIG_ITEM(chunk_checksum_type, ChecksumType::CRC32C);
    // Keep the transport on timeout for RPCs without one-sided RDMA data access.
    // Disabling this does not affect CHECK_RDMA_BUFFER or RDMA pull exemptions.
    CONFIG_HOT_UPDATED_ITEM(keep_transport_on_non_rdma_timeout, true);
    CONFIG_ITEM(create_net_client_for_updates, false);
    CONFIG_ITEM(warmup_connections_on_startup, false);
    CONFIG_HOT_UPDATED_ITEM(offload_checksum_computation, false);
    CONFIG_HOT_UPDATED_ITEM(check_overlapping_read_buffers, true);
    CONFIG_HOT_UPDATED_ITEM(check_overlapping_write_buffers, false);
    CONFIG_HOT_UPDATED_ITEM(max_inline_read_bytes, Size{0});
    CONFIG_HOT_UPDATED_ITEM(max_inline_write_bytes, Size{0});
    CONFIG_HOT_UPDATED_ITEM(enable_batch_read_rdma_pull, false);
    // Confirm the sender RPC is pending before chunk updates, including inline writes and removes.
    // For RDMA writes, the check also validates the completed buffer copy. Requires upgraded servers.
    CONFIG_HOT_UPDATED_ITEM(enable_write_rdma_buffer_check, false);
    CONFIG_HOT_UPDATED_ITEM(max_read_io_bytes, Size{0});  // deprecated
    // Run single-transaction batches on DirectExecutionContext: IOs dispatch inline instead
    // of going through the IO queue / collector coroutine. Hot-updatable kill switch.
    CONFIG_HOT_UPDATED_ITEM(direct_single_transaction, true);

    // blob client config
    CONFIG_DEPRECATED(buffer_allocator);
    CONFIG_OBJ(dma_pool, blob::DmaPoolAllocatorConfig, [](auto &config) {
      config.set_cap_bytes(4_GB);
      config.set_chunk_bytes(128_MB);
      config.set_decay_time(30_s);
    });
    CONFIG_HOT_UPDATED_ITEM(dma_pool_alloc_timeout, 30_min);
    CONFIG_HOT_UPDATED_ITEM(ec_inline_read_size, 128u << 10);
    CONFIG_HOT_UPDATED_ITEM(fault_injection_ec_read, false);  // only for debug
    // Verify reconstructed data against BlobMeta.checksum before writing the target
    // fragment (see verifyBlobChecksumForReconstruct). Hot-updatable kill switch.
    CONFIG_HOT_UPDATED_ITEM(verify_blob_checksum_on_reconstruct, true);
    CONFIG_HOT_UPDATED_ITEM(direct_write_ec, false);
    CONFIG_HOT_UPDATED_ITEM(direct_wirte_ec_threshould, 8ul << 20);
    // Skip the readCR probe before a direct EC write: optimistically assume no blob
    // meta / gc info exists (existing CR data is simply overwritten by the full-chunk
    // write) and let insert-only update semantics surface conflicts, then fall back to
    // a CR write (start-batch conflict) or the read-based transaction retry rounds.
    // Hot-updatable kill switch.
    CONFIG_HOT_UPDATED_ITEM(direct_write_ec_optimistic, true);
    // New EC blobs persist the placement seed. Readers always honor the stored seed.
    CONFIG_HOT_UPDATED_ITEM(shuffle_ec_chains, true);
    // When shuffle_ec_chains is on and the EC ratio has pre-searched rotation-equivalent
    // seeds (kRotationSeedTables, 3 to 12 chains), write one of those seeds so the
    // read side can rebuild the chain order with std::rotate instead of an mt19937_64.
    // The permutation is one of the cyclic shifts: per-chain marginal placement stays
    // uniform (each chain carries parity with the same probability as a full shuffle),
    // while the joint distribution is restricted to rotations. Disable to fall back to a
    // random safe seed. Hot-updatable kill switch.
    CONFIG_HOT_UPDATED_ITEM(shuffle_ec_chains_rotation, true);
    // Number of blobs whose remove ops are coalesced into a single multiUpdate RPC by
    // removeChunks.  1 keeps the legacy one-blob-per-RPC behavior; larger values trade a
    // small risk of whole-batch retry for far fewer round trips when deleting files.
    CONFIG_HOT_UPDATED_ITEM(remove_batch_size, 1u, [](auto v) { return v >= 1; });
    // Read fast path: serve batchRead without the transaction framework (one batchMultiRead
    // for CR data + blob meta, then one batchRead for EC fragments of blobs that need no
    // reconstruction). IOs the fast path cannot complete fall back to the transaction path.
    // Hot-updatable kill switch.
    CONFIG_HOT_UPDATED_ITEM(read_fast_path, true);
    // Cap on the retry time of the fast-path batch calls so failures fall back to the
    // transaction path (which owns the full retry semantics) quickly. Zero keeps the
    // retry time from the client / caller options.
    CONFIG_HOT_UPDATED_ITEM(read_fast_path_max_retry_time, 30_s);
  };

 public:
  StorageClient(const ClientId &clientId, const Config &config)
      : clientId_(clientId),
        config_(config) {}

  StorageClient()
      : StorageClient(ClientId::random(), kDefaultConfig) {}

  virtual ~StorageClient() = default;

  static std::shared_ptr<StorageClient> create(ClientId clientId,
                                               const Config &config,
                                               hf3fs::client::ICommonMgmtdClient &mgmtdClient,
                                               folly::Executor::KeepAlive<> executor);

  // Optionally offload a CPU-heavy function to a background executor.
  // If offload is true and getBgExecutor() returns a non-null executor,
  // the function is scheduled on that executor; otherwise it runs inline.
  template <typename Func>
  CoTask<void> maybeOffloadToBgPool(bool offload, Func &&func) {
    folly::Executor *exec = offload ? getBgExecutor() : nullptr;
    if (exec) {
      co_await folly::coro::co_invoke([&func]() -> folly::coro::Task<void> {
        func();
        co_return;
      }).scheduleOn(exec);
    } else {
      func();
    }
  }

  virtual hf3fs::client::ICommonMgmtdClient &getMgmtdClient() = 0;

  virtual Result<Void> start(folly::Executor::KeepAlive<>) { return Void{}; }

  // If the user does not call `stop()', the client is stopped in destructor.
  virtual void stop() {}

  /* Read `length' bytes from `offset' of the chunk.
     The memory pointed by `data' should be large enough to store the data, fall in the range of
     the registered `buffer' and does not overlap with other IOs in the same batch (can be disable by
     setting `check_overlapping_read_buffers').
   */
  virtual ReadIO createReadIO(ChainId chainId,
                              const ChunkId &chunkId,
                              uint32_t offset,
                              uint32_t length,
                              uint8_t *data,
                              IOBuffer *buffer,
                              void *userCtx = nullptr);

  /* Write `length' bytes of data at `offset' of the chunk.
     The memory pointed by `data' should be large enough to store the data, fall in the range of
     the registered `buffer' and does not overlap with other IOs in the same batch (can be disable by
     setting `check_overlapping_write_buffers').
     If option `chunk_checksum_type' is not none, a checksum will be calculated for the write buffer.
   */
  virtual WriteIO createWriteIO(ChainId chainId,
                                const ChunkId &chunkId,
                                uint32_t offset,
                                uint32_t length,
                                uint32_t chunkSize,
                                uint8_t *data,
                                IOBuffer *buffer,
                                void *userCtx = nullptr);

  /* If `expectedTag' is not empty and the etag of chunk being updated is different from `expectedTag', the write
   * fails and returns StorageClientCode::kChunkETagMismatch error.
   * If `desiredTag' is not empty and the the write succeeds, the etag of chunk being updated is set to `desiredTag'.
   */
  virtual WriteIO createWriteIO(ChainId chainId,
                                const ChunkId &chunkId,
                                uint32_t offset,
                                uint32_t length,
                                uint32_t chunkSize,
                                uint8_t *data,
                                IOBuffer *buffer,
                                UpdateFlags flags,
                                const ETag &expectedTag,
                                const ETag &desiredTag,
                                void *userCtx = nullptr);

  /* Query the chunk with largest lexicographical id in range [chunkIdBegin, chunkIdEnd).
     `totalChunkLen' and `totalNumChunks' of chunks in the range are calculated and included in
     `QueryLastChunkResult'.
     If `moreChunksInRange' in `QueryLastChunkResult' is true, there exist more than
     `maxNumChunkIdsToProcess' chunks in range [chunkIdBegin, chunkIdEnd).
     For ordered IDs (first byte >= 0x80), only an empty range or the exact-point range
     [id, id.rangeEndForCurrentChunk()) is supported; other ranges return kInvalidArg.
  */
  virtual QueryLastChunkOp createQueryOp(ChainId chainId,
                                         ChunkId chunkIdBegin,
                                         ChunkId chunkIdEnd,
                                         uint32_t maxNumChunkIdsToProcess = 1,
                                         void *userCtx = nullptr);

  /* Remove chunks in the range [chunkIdBegin, chunkIdEnd).
     Removal is performed one chunk at a time and is not atomic. If a guard fails for a chunk,
     processing stops and chunks already removed by this attempt are not restored. The failed
     result's `numChunksRemoved' and `numProcessedChunks()' report that partial progress.
     Note that the `numChunksRemoved' in `RemoveChunksResult' might be less or equal to
     the number of chunks actually removed by storage service if the request fails and is
     automatically retried until it succeeds.
     If `moreChunksInRange' in `RemoveChunksResult' is true, there exist more than
     `maxNumChunkIdsToProcess' chunks in range [chunkIdBegin, chunkIdEnd).
   */
  virtual RemoveChunksOp createRemoveOp(ChainId chainId,
                                        ChunkId chunkIdBegin,
                                        ChunkId chunkIdEnd,
                                        uint32_t maxNumChunkIdsToProcess = 1,
                                        void *userCtx = nullptr);

  virtual RemoveChunksOp createRemoveOp(ChainId chainId,
                                        ChunkId chunkIdBegin,
                                        ChunkId chunkIdEnd,
                                        uint32_t maxNumChunkIdsToProcess,
                                        const ETag &expectedEtag,
                                        uint64_t maxAccessTimestamp,
                                        void *userCtx = nullptr);

  virtual RemoveChunksOp createRemoveOp(ChainId chainId,
                                        ChunkId chunkIdBegin,
                                        ChunkId chunkIdEnd,
                                        uint32_t maxNumChunkIdsToProcess,
                                        UpdateFlags flags,
                                        const ETag &expectedEtag,
                                        uint64_t maxAccessTimestamp,
                                        void *userCtx = nullptr);

  /* Truncate the chunk to `chunkLen' and create the chunk if it does not exist.
     `chunkSize' must equal to the size when the chunk was created if it already exists.
     A chunk of size `chunkSize' is created if does not exist.
     If `onlyExtendChunk' = true, extend the chunk if its length is less than `chunkLen';
     noop if its length is already greater or equal to `chunkLen'.
     The truncated/extended chunk size is returned as `lengthInfo' in the IO result;
     the user should check if the chunk size is expected.
  */
  virtual TruncateChunkOp createTruncateOp(ChainId chainId,
                                           const ChunkId &chunkId,
                                           uint32_t chunkLen,
                                           uint32_t chunkSize,
                                           bool onlyExtendChunk = false,
                                           void *userCtx = nullptr);

  /* List chunks in the range [chunkIdBegin, chunkIdEnd), within one encoding region.
     IDs whose first byte is >= 0x80 use ascending unsigned-byte lexicographic order on the chunk engine.
     Lower IDs retain the legacy complemented-byte scan order (descending for IDs with no mutual prefixes).
     A range crossing the 0x80 boundary is invalid; a legacy range may end at the single-byte ID 0x80.
     If `moreChunksInRange' is true, advance the range with ChunkIdRange::advancePast(lastReturnedId):
     ordered scans set begin to lastReturnedId + '\0', and legacy scans set end to lastReturnedId.
     Legacy continuation requires IDs with no mutual prefixes.
   */
  virtual ListChunksOp createListChunksOp(ChainId chainId,
                                          ChunkId chunkIdBegin,
                                          ChunkId chunkIdEnd,
                                          uint32_t maxNumChunkIdsToProcess,
                                          void *userCtx = nullptr);

  /* List CR chunks whose modification time is in the range [range.timestampBegin, range.timestampEnd).
    If lastChunkId is not empty, list chunks will start from
  results **greater than** (timestampRange.begin, lastChunkId).
     The order of list chunks is from oldest to newest. If `moreChunksInRange' in `ListChunksResult' is true, there
     exist more than `maxNumChunkIdsToProcess' chunks whose modification time is in the range [timestampBegin,
     timestampEnd). Caller need to update range to op->nextTimestampRange and list again.
   */
  virtual ListChunksOp createListCRChunksByTimestampOp(ChainId chainId,
                                                       TimestampRange range,
                                                       uint32_t maxNumChunkIdsToProcess,
                                                       void *userCtx = nullptr);

  /*
    Read data from source chunks and write to target chunk, used by file migration service.
    Caller needs to specify chunk version to be read. The chunk version should be the version obtained
    from listChunks. For chunks that are expected not to exist, chunk version should be set to 0. If the chunk
    version read does not match the expected version, return a ChunkVersionChanged error.
    Data from source chunks will be concatenated. If a chunk doesn't exist or is shorter than requested, fill
    corresponding area with zeros.
   */
  virtual CopyIO createCopyIO(ChainId chainId,
                              ChunkId chunkId,
                              uint32_t chunkSize,
                              std::vector<SourceChunk> sourceChunks,
                              void *userCtx = nullptr);

  // delete the returned IOBuffer object to deregister the buffer
  virtual Result<IOBuffer> registerIOBuffer(uint8_t *buf, size_t len);

  virtual CoTryTask<void> batchRead(std::span<ReadIO> readIOs,
                                    const flat::UserInfo &userInfo,
                                    const ReadOptions &options = ReadOptions(),
                                    std::vector<ReadIO *> *failedIOs = nullptr) = 0;

  virtual CoTryTask<void> batchWrite(std::span<WriteIO> writeIOs,
                                     const flat::UserInfo &userInfo,
                                     const WriteOptions &options = WriteOptions(),
                                     std::vector<WriteIO *> *failedIOs = nullptr) = 0;

  virtual CoTryTask<void> read(ReadIO &readIO,
                               const flat::UserInfo &userInfo,
                               const ReadOptions &options = ReadOptions()) = 0;

  virtual CoTryTask<void> write(WriteIO &writeIO,
                                const flat::UserInfo &userInfo,
                                const WriteOptions &options = WriteOptions()) = 0;

  // the following interfaces are assumed to be used at server-side (e.g. in meta service)

  virtual CoTryTask<void> queryLastChunk(std::span<QueryLastChunkOp> ops,
                                         const flat::UserInfo &userInfo,
                                         const ReadOptions &options = ReadOptions(),
                                         std::vector<QueryLastChunkOp *> *failedOps = nullptr) = 0;

  virtual CoTryTask<void> removeChunks(std::span<RemoveChunksOp> ops,
                                       const flat::UserInfo &userInfo,
                                       const WriteOptions &options = WriteOptions(),
                                       std::vector<RemoveChunksOp *> *failedOps = nullptr) = 0;

  virtual CoTryTask<void> truncateChunks(std::span<TruncateChunkOp> ops,
                                         const flat::UserInfo &userInfo,
                                         const WriteOptions &options = WriteOptions(),
                                         std::vector<TruncateChunkOp *> *failedOps = nullptr) = 0;

  virtual CoTryTask<void> listChunks(std::span<ListChunksOp> ops,
                                     const flat::UserInfo &userInfo,
                                     const ReadOptions &options = ReadOptions(),
                                     std::vector<ListChunksOp *> *failedOps = nullptr) = 0;

  // Merge ordered [begin, end) ranges over distinct chains with one global limit.
  // Equal IDs are retained in input-chain order. There is no cross-chain snapshot or
  // pagination cursor: resuming at lastId + '\0' requires globally unique chunk IDs.
  virtual CoTryTask<MergeQueryChunksRsp> mergeQueryChunks(std::span<const ChainId> chainIds,
                                                          const ChunkIdRange &range,
                                                          const flat::UserInfo &userInfo,
                                                          const ReadOptions &options = ReadOptions());

  virtual CoTryTask<void> batchCopy(std::span<CopyIO> copyIOs,
                                    const flat::UserInfo &userInfo,
                                    const WriteOptions &options = WriteOptions(),
                                    std::vector<CopyIO *> *failedIOs = nullptr) = 0;

  virtual CoTryTask<SpaceInfoRsp> querySpaceInfo(NodeId nodeId) = 0;

  virtual CoTryTask<CreateTargetRsp> createTarget(NodeId nodeId, const CreateTargetReq &req) = 0;

  virtual CoTryTask<OfflineTargetRsp> offlineTarget(NodeId nodeId, const OfflineTargetReq &req) = 0;

  virtual CoTryTask<RemoveTargetRsp> removeTarget(NodeId nodeId, const RemoveTargetReq &req) = 0;

  virtual CoTryTask<QueryTargetsRsp> queryTargets(NodeId nodeId, const QueryTargetsReq &req) = 0;

  virtual CoTryTask<EnableTargetRsp> enableTarget(NodeId nodeId, const EnableTargetReq &req) = 0;

  virtual CoTryTask<std::vector<Result<QueryChunkRsp>>> queryChunk(const QueryChunkReq &req) = 0;

  // A zero batch size requests the full target and ignores begin. For pagination, start with an empty ID.
  // On success, nextBegin receives the first unreturned ID or nullopt at EOF. Pass it back to the same target.
  // An older server may return the entire target in the first response, exceeding the requested batch size.
  virtual CoTryTask<ChunkMetaVector> getAllChunkMetadata(const ChainId &chainId,
                                                         const TargetId &targetId,
                                                         ChunkId begin = {},
                                                         uint32_t batchSize = 0,
                                                         std::optional<ChunkId> *nextBegin = nullptr) = 0;

 protected:
  // Override to provide a background executor for offloading CPU-heavy work (e.g. checksum).
  // Default returns nullptr — always runs inline.
  virtual folly::Executor *getBgExecutor() { return nullptr; }

  static const Config kDefaultConfig;
  const ClientId clientId_;
  const Config &config_;
  std::atomic_uint64_t nextRequestId_ = 1;
};

}  // namespace hf3fs::storage::client

FMT_BEGIN_NAMESPACE

template <>
struct formatter<hf3fs::storage::client::RoutingTarget> : formatter<std::string_view> {
  template <typename FormatContext>
  auto format(const hf3fs::storage::client::RoutingTarget &routingTarget, FormatContext &ctx) const {
    return fmt::format_to(ctx.out(),
                          "{}@{}@{}:{}@{}:{}#{}",
                          routingTarget.chainId,
                          routingTarget.chainVer,
                          routingTarget.routingInfoVer,
                          routingTarget.targetInfo.targetId,
                          routingTarget.targetInfo.nodeId,
                          routingTarget.channel.id,
                          routingTarget.channel.seqnum);
  }
};

FMT_END_NAMESPACE
