#pragma once

#include <algorithm>
#include <atomic>
#include <folly/concurrency/ConcurrentHashMap.h>
#include <folly/hash/Hash.h>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "ClientRequestContext.h"
#include "PendingReadQueue.h"
#include "StorageClient.h"
#include "StorageMessenger.h"
#include "UpdateChannelAllocator.h"
#include "common/logging/LogHelper.h"
#include "common/net/Allocator.h"
#include "common/net/Client.h"
#include "common/utils/Address.h"
#include "common/utils/Coroutine.h"
#include "common/utils/ExponentialBackoffRetry.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCodeConversion.h"
#include "fbs/storage/Common.h"

namespace hf3fs::storage::client {

class ClientRequestContext;

template <IOType IO>
class MultiIO : public OpBase<IOResult> {
 public:
  MultiIO(const RequestId &requestId, std::span<IO> ios, bool failFastIfChainUnavailable, void *const userCtx)
      : OpBase(requestId, ios.front().routingTarget.chainId, userCtx),
        ios(ios) {
    this->failFastIfChainUnavailable = failFastIfChainUnavailable;
    this->failFastIfBandwidthThrottled =
        std::any_of(ios.begin(), ios.end(), [](const auto &io) { return io.failFastIfBandwidthThrottled; });
#ifndef NDEBUG
    for (const auto &io : ios) {
      XLOGF_IF(FATAL,
               io.chainId() != ios.front().chainId(),
               "Current chain id {} not equal to first chain id {}, stack trace: {}",
               io.chainId(),
               ios[0].chainId(),
               folly::symbolizer::getStackTraceStr());
    }
#endif
  }

  ChunkIdRange chunkRange() const override {
    return ChunkIdRange{.begin = ios.front().chunkId,
                        .end = ios.back().chunkId,
                        .maxNumChunkIdsToProcess = static_cast<uint32_t>(ios.size())};
  };

  std::vector<ChunkId> chunkIds() const override {
    std::vector<ChunkId> chunkIds;
    for (const auto &io : ios) chunkIds.push_back(io.chunkId);
    return chunkIds;
  }
  size_t numChunkIds() const override { return ios.size(); }

  uint32_t resultLen() const override {
    uint32_t len = 0;
    for (const auto &io : ios) len += io.resultLen();
    return len;
  }

  size_t dataLen() const override {
    size_t len = 0;
    for (const auto &io : ios) len += io.dataLen();
    return len;
  }

  uint8_t *dataEnd() const override { return nullptr; }

  bool inlineOnly() const {
    return std::all_of(ios.begin(), ios.end(), [](const IO &io) { return io.inlineOnly(); });
  }

  uint32_t numProcessedChunks() const override { return ios.size(); };

  void setResult(IOResult res) override {
    for (auto &io : ios) io.setResult(res);
    OpBase::setResult(std::move(res));
  }

  void updateStatus(bool allowPartialSuccess) {
    std::vector<const IO *> failedIOs;
    uint32_t totalLen = 0;

    for (const auto &io : ios) {
      if (io.failure()) {
        failedIOs.push_back(&io);
      } else {
        totalLen += io.resultLen();
      }
    }

    if (failedIOs.empty()) {
      result.lengthInfo = totalLen;
      return;
    }

    // Default to the first failed IO; prefer one with a permanent error.
    const IO *failed = failedIOs.front();
    for (const auto *io : failedIOs) {
      if (io->hasPermanentError() || (failFastIfChainUnavailable && io->chainUnavailable())) {
        failed = io;
        break;
      }
    }

    const auto &errorStatus = failed->status();
    OpBase::setResult(makeError(Status(
        errorStatus.code(),
        fmt::format("Found a failed IO {} in the multi IO, error: '{}'", failed->chunkId, errorStatus.message()))));

    bool onlyChunkNotFoundError = std::all_of(failedIOs.begin(), failedIOs.end(), [](const IO *io) {
      return io->statusCode() == StorageClientCode::kChunkNotFound;
    });

    if (onlyChunkNotFoundError) {
      return;
    }

    for (auto &io : ios) {
      if (io.success()) {
        io.setErrorCode(Status(errorStatus.code(),
                               fmt::format("This IO {} succeeded but another IO {} failed, error: '{}'",
                                           io.chunkId,
                                           failed->chunkId,
                                           errorStatus.message())));
        WARNLOGF_IF(DFATAL,
                    allowPartialSuccess,
                    "{} is not atomic, succeeded IO: {}, failed IO: {}, routing target: {}",
                    nameof::nameof_short_type<IO>(),
                    io.chunkId,
                    failed->chunkId,
                    routingTarget);
      }
    }
  }

  void setRoutingTarget(const ChainVer &chainVer,
                        const flat::RoutingInfoVersion &routingInfoVer,
                        const SlimTargetInfo &targetInfo) override {
    OpBase::setRoutingTarget(chainVer, routingInfoVer, targetInfo);
    for (auto &io : ios) {
      io.setRoutingTarget(chainVer, routingInfoVer, targetInfo);
    }
  }

  void allocateChannel(UpdateChannelAllocator::Batch &chanBatch, bool reallocate) override {
    for (auto &io : ios) io.allocateChannel(chanBatch, reallocate);
  }

  void releaseChannel(UpdateChannelAllocator::Batch &chanBatch) override {
    for (auto &io : ios) io.releaseChannel(chanBatch);
  }

  bool allocatedChannel() const override {
    for (auto &io : ios)
      if (io.routingTarget.channel.id != ChannelId{0}) return true;
    return false;
  }

  friend class StorageClientImpl;

 public:
  std::span<IO> ios;
};

class UpdateOp : public IOBase {
 protected:
  UpdateOp(RequestId requestId,
           ChainId chainId,
           const ChunkId &chunkId,
           uint32_t offset,
           uint32_t length,
           uint32_t chunkSize,
           uint8_t *data,
           IOBuffer *buffer,
           UpdateType updateType,
           UpdateFlags flags,
           const ETag &expectedTag,
           const ETag &desiredTag,
           const std::optional<ChecksumInfo> checksum,
           uint64_t maxAccessTimestamp,
           const AccessTimestamp &accessTimestamp,
           void *userCtx)
      : IOBase(requestId, chainId, chunkId, offset, length, chunkSize, data, buffer, userCtx),
        updateType(updateType),
        flags(flags),
        expectedTag(expectedTag),
        desiredTag(desiredTag),
        checksum(checksum.value_or(ChecksumInfo{})),
        maxAccessTimestamp(maxAccessTimestamp),
        accessTimestamp(accessTimestamp) {}

 public:
  size_t dataLen() const override {
    return updateType == UpdateType::READ_LOCK ? expectedInlineData_.size() : IOBase::dataLen();
  }

  uint8_t *dataEnd() const override { return updateType == UpdateType::READ_LOCK ? nullptr : IOBase::dataEnd(); }

  std::span<const uint8_t> expectedInlineData() const { return expectedInlineData_; }

  bool validateDataRange() const override {
    if (updateType != UpdateType::WRITE) {
      if (this->data != nullptr || this->buffer != nullptr) {
        XLOGF(ERR, "Operation {} should have null data/buffer pointer", magic_enum::enum_name(updateType));
        return false;
      }
      return true;
    }

    if (this->data == nullptr) {  // updateType == UpdateType::WRITE
      XLOGF(ERR, "User data of the write is null");
      return false;
    }

    return IOBase::validateDataRange();
  }

  void computeChecksum(ChecksumType checksumType, bool injectError = false) {
    checksum = FAULT_INJECTION_POINT(injectError,
                                     ChecksumInfo::create(checksumType, data, std::max(length / 2, 1U)),
                                     ChecksumInfo::create(checksumType, data, length));
  }

 public:
  friend class StorageClientImpl;

  std::vector<uint8_t> tempbuf;  // used by blob client to simplify buffer management

  const UpdateType updateType;
  const UpdateFlags flags;
  const ETag expectedTag;
  const ETag desiredTag;
  ChecksumInfo checksum;
  // When non-zero, both components of the chunk's access_timestamp must be <= the corresponding
  // components of this value (primary_ts and secondary_ts). Returns ChunkETagMismatch if violated.
  const uint64_t maxAccessTimestamp;
  // When non-zero, override the chunk's access_timestamp with this value instead
  // of using the current wall-clock time. Used during sync or migration to preserve the original access time.
  const AccessTimestamp accessTimestamp;

 private:
  // READ_LOCK owns its comparison bytes independently of the caller's buffer.
  std::vector<uint8_t> expectedInlineData_;
};

class MultiReadIO : public MultiIO<ReadIO> {
  using MultiIO<ReadIO>::MultiIO;
};

class MultiUpdateIO : public MultiIO<UpdateOp> {
  using MultiIO<UpdateOp>::MultiIO;
};

// Generic aggregate for several sub-ops of the same kind on the SAME chain, sent together in one
// RPC. Unlike MultiIO (which is bound to IOBase / IOResult and read/write specifics such as data
// buffers, channels and checksums), MultiOp only touches the generic OpBase interface, so it works
// for query-style ops with arbitrary result types. Currently used only by MultiListChunksOp.
//
// After the call, per-sub-op results live in each sub-op's `.result`; call updateStatus() to fold
// them into the aggregate `status()` (failure if any sub-op failed). setResult() broadcasts a
// whole-batch error to every sub-op. The result type is expected to expose a `.statusCode` field.
template <OpType Op>
class MultiOp : public OpBase<typename Op::typeOfResult> {
 public:
  using ResultT = typename Op::typeOfResult;
  using Base = OpBase<ResultT>;

  MultiOp(const RequestId &requestId, std::span<Op> ops, void *const userCtx)
      : Base(requestId, ops.empty() ? ChainId{} : ChainId(ops.front().routingTarget.chainId), userCtx),
        ops(ops) {
#ifndef NDEBUG
    for (const auto &op : ops) {
      XLOGF_IF(FATAL,
               op.chainId() != ops.front().chainId(),
               "MultiOp mixes chains: {} vs {}",
               op.chainId(),
               ops.front().chainId());
    }
#endif
  }

  ChunkIdRange chunkRange() const override { return ops.empty() ? ChunkIdRange{} : ops.front().chunkRange(); }

  std::vector<ChunkId> chunkIds() const override {
    std::vector<ChunkId> ids;
    for (const auto &op : ops) {
      auto sub = op.chunkIds();
      ids.insert(ids.end(), sub.begin(), sub.end());
    }
    return ids;
  }
  size_t numChunkIds() const override {
    size_t n = 0;
    for (const auto &op : ops) n += op.numChunkIds();
    return n;
  }

  uint32_t numProcessedChunks() const override {
    uint32_t n = 0;
    for (const auto &op : ops) n += op.numProcessedChunks();
    return n;
  }

  void setRoutingTarget(const ChainVer &chainVer,
                        const flat::RoutingInfoVersion &routingInfoVer,
                        const SlimTargetInfo &targetInfo) override {
    Base::setRoutingTarget(chainVer, routingInfoVer, targetInfo);
    for (auto &op : ops) op.setRoutingTarget(chainVer, routingInfoVer, targetInfo);
  }

  // Only invoked via setErrorCode on whole-batch failures (routing mismatch, node down), before
  // per-sub-op results are set: propagate the error to sub-ops so the user sees it on each.
  void setResult(ResultT res) override {
    for (auto &op : ops) op.setResult(res);
    Base::setResult(std::move(res));
  }

  // Fold sub-op statuses into the aggregate after a successful RPC. Bypasses the propagating
  // setResult override so per-sub-op results are preserved.
  void updateStatus() {
    const Op *failed = nullptr;
    for (const auto &op : ops) {
      if (op.failure() && (failed == nullptr || op.hasPermanentError())) failed = &op;
    }
    if (failed == nullptr) {
      if constexpr (requires { this->result.statusCode; }) this->result.statusCode = Result<Void>{Void{}};
      return;
    }
    Base::setResult(makeError(failed->status()));
  }

  friend class StorageClientImpl;

 public:
  std::span<Op> ops;
};

// Aggregates several ListChunksOp on the SAME chain so that all of their chunk id ranges are
// listed in a single RPC. The storage server groups payloads by chain and serves them from one
// batchQueryChunks call, i.e. a single snapshot, so the ranges of one MultiListChunksOp are listed
// atomically with respect to each other. Ranges of DIFFERENT MultiListChunksOp are not mutually
// atomic. Only chunk id ranges are supported (timestampRange is rejected). Client-only.
class MultiListChunksOp : public MultiOp<ListChunksOp> {
  using MultiOp<ListChunksOp>::MultiOp;
};

class WriteUpdate : public UpdateOp {
 private:
  WriteUpdate(RequestId requestId,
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
              std::optional<ChecksumInfo> checksum,
              uint64_t maxAccessTimestamp,
              const AccessTimestamp &accessTimestamp,
              void *userCtx = nullptr)
      : UpdateOp(requestId,
                 chainId,
                 chunkId,
                 offset,
                 length,
                 chunkSize,
                 data,
                 buffer,
                 UpdateType::WRITE,
                 flags,
                 expectedTag,
                 desiredTag,
                 checksum,
                 maxAccessTimestamp,
                 accessTimestamp,
                 userCtx) {}

  friend class StorageClientImpl;
};

class RemoveUpdate : public UpdateOp {
 private:
  RemoveUpdate(RequestId requestId,
               ChainId chainId,
               const ChunkId &chunkId,
               UpdateFlags flags,
               const ETag &expectedTag,
               uint64_t maxAccessTimestamp,
               void *userCtx = nullptr)
      : UpdateOp(requestId,
                 chainId,
                 chunkId,
                 0 /*offset*/,
                 0 /*length*/,
                 0 /*chunkSize*/,
                 nullptr /*data*/,
                 nullptr /*buffer*/,
                 UpdateType::REMOVE,
                 flags,
                 expectedTag,
                 "" /*desiredTag*/,
                 std::nullopt /* checksum */,
                 maxAccessTimestamp,
                 AccessTimestamp{},
                 userCtx) {}

  friend class StorageClientImpl;
};

class TruncateUpdate : public UpdateOp {
  TruncateUpdate(RequestId requestId,
                 ChainId chainId,
                 const ChunkId &chunkId,
                 uint32_t chunkLen,
                 uint32_t chunkSize,
                 bool onlyExtendChunk,
                 UpdateFlags flags,
                 const ETag &expectedTag,
                 const ETag &desiredTag,
                 uint64_t maxAccessTimestamp,
                 const AccessTimestamp &accessTimestamp = AccessTimestamp{},
                 void *userCtx = nullptr)
      : UpdateOp(requestId,
                 chainId,
                 chunkId,
                 0 /*offset*/,
                 chunkLen,
                 chunkSize,
                 nullptr /*data*/,
                 nullptr /*buffer*/,
                 onlyExtendChunk ? UpdateType::EXTEND : UpdateType::TRUNCATE,
                 flags,
                 expectedTag,
                 desiredTag,
                 std::nullopt /* checksum */,
                 maxAccessTimestamp,
                 accessTimestamp,
                 userCtx) {}

  friend class StorageClientImpl;
};

class StorageClientImpl : public StorageClient {
 public:
  StorageClientImpl(const ClientId &clientId, const Config &config, hf3fs::client::ICommonMgmtdClient &mgmtdClient);

  ~StorageClientImpl() override;

  Result<Void> start(folly::Executor::KeepAlive<>) override;

  void stop() override;

  folly::Executor *getBgExecutor() override { return &messenger_.getThreadPoolGroup().bgThreadPool().pickNext(); }

  hf3fs::client::ICommonMgmtdClient &getMgmtdClient() override { return mgmtdClient_; }

  WriteIO createWriteIO(ChainId chainId,
                        const ChunkId &chunkId,
                        uint32_t offset,
                        uint32_t length,
                        uint32_t chunkSize,
                        uint8_t *data,
                        IOBuffer *buffer,
                        void *userCtx = nullptr) override;

  // Re-export the base-class createWriteIO overloads (notably the flags/etag
  // variant now defined on StorageClient) that would otherwise be hidden by
  // the override above (C++ name hiding).
  using StorageClient::createWriteIO;

  UpdateOp createWriteUpdate(ChainId chainId,
                             const ChunkId &chunkId,
                             uint32_t offset,
                             uint32_t length,
                             uint32_t chunkSize,
                             uint8_t *data,
                             IOBuffer *buffer,
                             UpdateFlags flags = UpdateFlags{},
                             const ETag &expectedTag = "",
                             const ETag &desiredTag = "",
                             std::optional<ChecksumInfo> checksum = std::nullopt,
                             uint64_t maxAccessTimestamp = 0,
                             const AccessTimestamp &accessTimestamp = AccessTimestamp{},
                             void *userCtx = nullptr);

  UpdateOp createTruncateUpdate(ChainId chainId,
                                const ChunkId &chunkId,
                                uint32_t chunkLen,
                                uint32_t chunkSize,
                                bool onlyExtendChunk = false,
                                UpdateFlags flags = UpdateFlags{},
                                const ETag &expectedTag = "",
                                const ETag &desiredTag = "",
                                uint64_t maxAccessTimestamp = 0,
                                const AccessTimestamp &accessTimestamp = AccessTimestamp{},
                                void *userCtx = nullptr);

  UpdateOp createRemoveUpdate(ChainId chainId,
                              const ChunkId &chunkId,
                              UpdateFlags flags = {},
                              const ETag &expectedTag = "",
                              uint64_t maxAccessTimestamp = 0,
                              void *userCtx = nullptr);

  // Create a shared chunk lock for createMultiUpdateIO()/batchMultiUpdate() or transaction
  // multiUpdate(). The lock lasts until the entire update batch finishes and writes no data.
  // Every replica in the target chain must support UpdateType::READ_LOCK.
  // Non-empty expectedTag must match. Non-empty expectedInlineData requires an inline chunk
  // whose entire contents match in length and bytes; both conditions apply when provided.
  // Empty conditions only lock, including absent chunks. Comparison data is copied into the
  // returned operation, so the caller's buffer need not outlive this call. No RDMA buffer is
  // required; offset, length, chunkSize and checksum remain at their defaults.
  // flags may contain only FromBlobClient; other flags are rejected by Storage.
  UpdateOp createReadLockUpdate(ChainId chainId,
                                const ChunkId &chunkId,
                                const ETag &expectedTag = "",
                                std::span<const uint8_t> expectedInlineData = {},
                                UpdateFlags flags = {},
                                void *userCtx = nullptr);

  CoTryTask<void> batchRead(std::span<ReadIO> readIOs,
                            const flat::UserInfo &userInfo,
                            const ReadOptions &options = ReadOptions(),
                            std::vector<ReadIO *> *failedIOs = nullptr) override;

  CoTryTask<void> batchWrite(std::span<WriteIO> writeIOs,
                             const flat::UserInfo &userInfo,
                             const WriteOptions &options = WriteOptions(),
                             std::vector<WriteIO *> *failedIOs = nullptr) override;

  CoTryTask<void> read(ReadIO &readIO,
                       const flat::UserInfo &userInfo,
                       const ReadOptions &options = ReadOptions()) override;

  CoTryTask<void> write(WriteIO &writeIO,
                        const flat::UserInfo &userInfo,
                        const WriteOptions &options = WriteOptions()) override;

  CoTryTask<void> queryLastChunk(std::span<QueryLastChunkOp> ops,
                                 const flat::UserInfo &userInfo,
                                 const ReadOptions &options = ReadOptions(),
                                 std::vector<QueryLastChunkOp *> *failedOps = nullptr) override;

  CoTryTask<void> removeChunks(std::span<RemoveChunksOp> ops,
                               const flat::UserInfo &userInfo,
                               const WriteOptions &options = WriteOptions(),
                               std::vector<RemoveChunksOp *> *failedOps = nullptr) override;

  CoTryTask<void> truncateChunks(std::span<TruncateChunkOp> ops,
                                 const flat::UserInfo &userInfo,
                                 const WriteOptions &options = WriteOptions(),
                                 std::vector<TruncateChunkOp *> *failedOps = nullptr) override;

  CoTryTask<void> listChunks(std::span<ListChunksOp> ops,
                             const flat::UserInfo &userInfo,
                             const ReadOptions &options = ReadOptions(),
                             std::vector<ListChunksOp *> *failedOps = nullptr) override;

  CoTryTask<MergeQueryChunksRsp> mergeQueryChunks(std::span<const ChainId> chainIds,
                                                  const ChunkIdRange &range,
                                                  const flat::UserInfo &userInfo,
                                                  const ReadOptions &options = ReadOptions()) override;

  CoTryTask<void> batchCopy(std::span<CopyIO> copyIOs,
                            const flat::UserInfo &userInfo,
                            const WriteOptions &options = WriteOptions(),
                            std::vector<CopyIO *> *failedIOs = nullptr) override;

  CoTryTask<SpaceInfoRsp> querySpaceInfo(NodeId nodeId) override;

  CoTryTask<CreateTargetRsp> createTarget(NodeId nodeId, const CreateTargetReq &req) override;

  CoTryTask<OfflineTargetRsp> offlineTarget(NodeId nodeId, const OfflineTargetReq &req) override;

  CoTryTask<RemoveTargetRsp> removeTarget(NodeId nodeId, const RemoveTargetReq &req) override;

  CoTryTask<QueryTargetsRsp> queryTargets(NodeId nodeId, const QueryTargetsReq &req) override;

  CoTryTask<EnableTargetRsp> enableTarget(NodeId nodeId, const EnableTargetReq &req) override;

  CoTryTask<std::vector<Result<QueryChunkRsp>>> queryChunk(const QueryChunkReq &req) override;

  CoTryTask<ChunkMetaVector> getAllChunkMetadata(const ChainId &chainId,
                                                 const TargetId &targetId,
                                                 ChunkId begin = {},
                                                 uint32_t batchSize = 0,
                                                 std::optional<ChunkId> *nextBegin = nullptr) override;

  virtual MultiReadIO createMultiReadIO(std::span<ReadIO> readIOs,
                                        bool failFastIfChainUnavailable = false,
                                        void *const userCtx = nullptr);

  virtual MultiUpdateIO createMultiUpdateIO(std::span<UpdateOp> updateOps,
                                            bool failFastIfChainUnavailable = false,
                                            void *const userCtx = nullptr);

  virtual CoTryTask<void> batchMultiRead(std::span<MultiReadIO> multiReads,
                                         const flat::UserInfo &userInfo,
                                         const ReadOptions &options = ReadOptions(),
                                         std::vector<MultiReadIO *> *failedMultiReads = nullptr);

  virtual CoTryTask<void> batchMultiUpdate(std::span<MultiUpdateIO> multiUpdates,
                                           const flat::UserInfo &userInfo,
                                           const WriteOptions &options = WriteOptions(),
                                           std::vector<MultiUpdateIO *> *failedMultiUpdates = nullptr);

  // Wrap several ListChunksOp on the same chain so their ranges are listed atomically in one RPC.
  virtual MultiListChunksOp createMultiListChunksOp(std::span<ListChunksOp> ops, void *const userCtx = nullptr);

  virtual CoTryTask<void> batchMultiListChunks(std::span<MultiListChunksOp> multiListChunks,
                                               const flat::UserInfo &userInfo,
                                               const ReadOptions &options = ReadOptions(),
                                               std::vector<MultiListChunksOp *> *failedMultiListChunks = nullptr);

 protected:
  CoTryTask<void> batchReadWithRetry(ClientRequestContext &requestCtx,
                                     const std::vector<ReadIO *> &readIOs,
                                     const flat::UserInfo &userInfo,
                                     const ReadOptions &options,
                                     std::vector<ReadIO *> &failedIOs);

  CoTryTask<void> batchReadWithoutRetry(ClientRequestContext &requestCtx,
                                        const std::vector<ReadIO *> &readIOs,
                                        const flat::UserInfo &userInfo,
                                        const ReadOptions &options);

  CoTryTask<void> batchWriteWithRetry(ClientRequestContext &requestCtx,
                                      const std::vector<WriteIO *> &writeIOs,
                                      const flat::UserInfo &userInfo,
                                      const WriteOptions &options,
                                      std::vector<WriteIO *> &failedIOs);

  CoTryTask<void> batchWriteWithoutRetry(ClientRequestContext &requestCtx,
                                         const std::vector<WriteIO *> &writeIOs,
                                         const flat::UserInfo &userInfo,
                                         const WriteOptions &options);

  CoTryTask<void> sendWriteRequest(ClientRequestContext &requestCtx,
                                   WriteIO *writeIO,
                                   const hf3fs::flat::NodeInfo &nodeInfo,
                                   const flat::UserInfo &userInfo,
                                   const WriteOptions &options);

  CoTryTask<void> sendWriteRequestsSequentially(ClientRequestContext &requestCtx,
                                                const std::vector<WriteIO *> &writeIOs,
                                                std::shared_ptr<hf3fs::client::RoutingInfo const> routingInfo,
                                                NodeId nodeId,
                                                const flat::UserInfo &userInfo,
                                                const WriteOptions &options);

  CoTryTask<void> queryLastChunkWithoutRetry(ClientRequestContext &requestCtx,
                                             const std::vector<QueryLastChunkOp *> &ops,
                                             const flat::UserInfo &userInfo,
                                             const ReadOptions &options);

  CoTryTask<void> removeChunksWithoutRetry(ClientRequestContext &requestCtx,
                                           const std::vector<RemoveChunksOp *> &ops,
                                           const flat::UserInfo &userInfo,
                                           const WriteOptions &options);

  CoTryTask<void> removePointChunks(const std::vector<RemoveChunksOp *> &ops,
                                    const flat::UserInfo &userInfo,
                                    const WriteOptions &options);

  CoTryTask<void> truncateChunksWithoutRetry(ClientRequestContext &requestCtx,
                                             const std::vector<TruncateChunkOp *> &ops,
                                             const flat::UserInfo &userInfo,
                                             const WriteOptions &options);

  CoTryTask<void> listChunksWithoutRetry(ClientRequestContext &requestCtx,
                                         const std::vector<ListChunksOp *> &ops,
                                         const flat::UserInfo &userInfo,
                                         const ReadOptions &options);

  CoTryTask<void> batchCopyWithRetry(ClientRequestContext &requestCtx,
                                     const std::vector<CopyIO *> &copyIOs,
                                     const flat::UserInfo &userInfo,
                                     const WriteOptions &options,
                                     std::vector<CopyIO *> &failedIOs);

  CoTryTask<void> batchCopyWithoutRetry(ClientRequestContext &requestCtx,
                                        const std::vector<CopyIO *> &copyIOs,
                                        const flat::UserInfo &userInfo,
                                        const WriteOptions &options);

  CoTryTask<void> batchMultiReadWithRetry(ClientRequestContext &requestCtx,
                                          const std::vector<MultiReadIO *> &multiReads,
                                          const flat::UserInfo &userInfo,
                                          const ReadOptions &options,
                                          std::vector<MultiReadIO *> &failedMultiReads);

  CoTryTask<void> batchMultiReadWithoutRetry(ClientRequestContext &requestCtx,
                                             const std::vector<MultiReadIO *> &multiReads,
                                             const flat::UserInfo &userInfo,
                                             const ReadOptions &options);

  CoTryTask<void> batchMultiUpdateWithRetry(ClientRequestContext &requestCtx,
                                            const std::vector<MultiUpdateIO *> &multiUpdates,
                                            const flat::UserInfo &userInfo,
                                            const WriteOptions &options,
                                            std::vector<MultiUpdateIO *> &failedMultiUpdates);

  CoTryTask<void> batchMultiUpdateWithoutRetry(ClientRequestContext &requestCtx,
                                               const std::vector<MultiUpdateIO *> &multiUpdates,
                                               const flat::UserInfo &userInfo,
                                               const WriteOptions &options);

  CoTryTask<void> batchMultiListChunksWithRetry(ClientRequestContext &requestCtx,
                                                const std::vector<MultiListChunksOp *> &multiListChunks,
                                                const flat::UserInfo &userInfo,
                                                const ReadOptions &options,
                                                std::vector<MultiListChunksOp *> &failedMultiListChunks);

  CoTryTask<void> batchMultiListChunksWithoutRetry(ClientRequestContext &requestCtx,
                                                   const std::vector<MultiListChunksOp *> &multiListChunks,
                                                   const flat::UserInfo &userInfo,
                                                   const ReadOptions &options);

 protected:
  static inline std::shared_ptr<hf3fs::client::RoutingInfo const> convertRoutingInfo(
      std::shared_ptr<const CompleteRoutingInfo> ptr) {
    if (UNLIKELY(ptr == nullptr)) {
      return nullptr;
    }
    auto routingInfo = &ptr->routingInfo;
    return std::shared_ptr<hf3fs::client::RoutingInfo const>(std::move(ptr), routingInfo);
  }

  void updateCurrentRoutingInfo(std::shared_ptr<hf3fs::client::RoutingInfo const> routingInfo);

 public:
  void setCurrentRoutingInfo(std::shared_ptr<hf3fs::client::RoutingInfo const> latestRoutingInfo);

  std::shared_ptr<hf3fs::client::RoutingInfo const> getCurrentRoutingInfo() {
    return convertRoutingInfo(currentRoutingInfo_.load(std::memory_order_acquire));
  }

 protected:
  struct ReadBatchParams {
    std::shared_ptr<const hf3fs::client::RoutingInfo> routingInfo;
    flat::UserInfo user;
    uint32_t retryCount;
    Duration timeout;
    ChecksumType checksum;
    uint32_t featureFlags;
    bool rdmaPull;
    size_t inlineReadBytes;

    bool operator==(const ReadBatchParams &other) const {
      return routingInfo == other.routingInfo && user == other.user && user.readonly == other.user.readonly &&
             retryCount == other.retryCount && timeout == other.timeout && checksum == other.checksum &&
             featureFlags == other.featureFlags && rdmaPull == other.rdmaPull &&
             inlineReadBytes == other.inlineReadBytes;
    }
  };

  using ReadQueue = PendingReadQueue<ReadBatchParams, std::span<ReadIO *const>>;

  template <OpType Op>
  CoTask<void> processReadBatches(ClientRequestContext &requestCtx,
                                  std::shared_ptr<const hf3fs::client::RoutingInfo> routingInfo,
                                  const std::vector<Op *> &ops,
                                  const flat::UserInfo &userInfo,
                                  const ReadOptions &options);

  template <OpType Op>
  CoTask<bool> submitReadBatch(ClientRequestContext &requestCtx,
                               std::shared_ptr<const hf3fs::client::RoutingInfo> routingInfo,
                               NodeId node,
                               const std::vector<Op *> &ops,
                               const flat::UserInfo &userInfo,
                               const ReadOptions &options,
                               size_t maxOps,
                               size_t maxBytes);

  CoTask<void> sendPendingReadBatch(ClientRequestContext &requestCtx,
                                    hf3fs::Semaphore &perServerSemaphore,
                                    ReadQueue *queue,
                                    std::shared_ptr<ReadQueue::Batch> batch);

  virtual CoTask<bool> sendReadBatch(ClientRequestContext &requestCtx,
                                     NodeId nodeId,
                                     const std::vector<ReadIO *> &reads,
                                     const ReadBatchParams &params);

  StorageMessenger &getStorageMessengerForUpdates() {
    return config_.create_net_client_for_updates() ? messengerForUpdates_ : messenger_;
  }

  template <typename Req, typename Rsp, auto Method>
  CoTryTask<Rsp> callMessengerMethod(StorageMessenger &messenger,
                                     ClientRequestContext &requestCtx,
                                     const hf3fs::flat::NodeInfo &nodeInfo,
                                     const Req &request);

  template <OpType Op, typename BatchReq, typename BatchRsp, auto Method>
  CoTryTask<BatchRsp> sendBatchRequest(StorageMessenger &messenger,
                                       ClientRequestContext &requestCtx,
                                       std::shared_ptr<hf3fs::client::RoutingInfo const> routingInfo,
                                       const NodeId &nodeId,
                                       const BatchReq &batchReq,
                                       const std::vector<Op *> &ops,
                                       std::function<CoTryTask<void>(BatchRsp &)> beforeCommit = {});

  template <OpType Op>
  using BatchProcessFunc = std::function<CoTask<bool>(size_t, const NodeId &, const std::vector<Op *> &)>;

  template <OpType Op>
  CoTask<void> processBatches(ClientRequestContext &requestCtx,
                              const std::vector<std::vector<Op *>> &batches,
                              BatchProcessFunc<Op> processFunc,
                              const HotLoadOperationConcurrency &config);

  template <OpType Op>
  using SendOpsFunc = std::function<CoTryTask<void>(const std::vector<Op *> &)>;

  template <OpType Op>
  CoTask<void> sendOpsWithRetry(ClientRequestContext &requestCtx,
                                const std::vector<Op *> &ops,
                                SendOpsFunc<Op> sendOps,
                                const RetryOptions &options);

  template <OpType Op>
  std::vector<Op *> selectRoutingTargetForOps(ClientRequestContext &requestCtx,
                                              const CompleteRoutingInfo *completeRoutingInfo,
                                              const TargetSelectionSnapshot &options,
                                              const std::vector<Op *> &ops);

  void warmupConnections(const std::shared_ptr<hf3fs::client::RoutingInfo const> &routingInfo);

  // Returns the client-level user info (initialized from getuid()/getgid() in start()) if the
  // caller does not specify one, i.e. both uid and gid in reqUserInfo are zero.
  const flat::UserInfo &effectiveUserInfo(const flat::UserInfo &reqUserInfo) const {
    return reqUserInfo.uid == 0 && reqUserInfo.gid == 0 ? userInfo_ : reqUserInfo;
  }

 public:
  class OperationConcurrencyLimit {
   public:
    static constexpr size_t kUnlimitedUserCalls = 4096;

    struct PerServerState {
      explicit PerServerState(size_t tokens)
          : semaphore(tokens) {}

      virtual ~PerServerState() = default;

      hf3fs::Semaphore semaphore;
    };

    struct PerServerStateWithRQ final : PerServerState {
      PerServerStateWithRQ(NodeId node, size_t tokens)
          : PerServerState(tokens),
            reads(node.toUnderType()),
            multiReads(node.toUnderType()) {}

      ReadQueue reads;
      ReadQueue multiReads;
    };

    OperationConcurrencyLimit(size_t maxConcurrentRequests,
                              size_t maxConcurrentRequestsPerServer,
                              size_t maxConcurrentUserCalls = kUnlimitedUserCalls)
        : maxConcurrentRequests_(maxConcurrentRequests),
          maxConcurrentRequestsPerServer_(maxConcurrentRequestsPerServer),
          concurrencySemaphore_(maxConcurrentRequests_),
          userCallSemaphore_(maxConcurrentUserCalls, kUnlimitedUserCalls) {}

    OperationConcurrencyLimit(const OperationConcurrency &config)
        : OperationConcurrencyLimit(config.max_concurrent_requests(), config.max_concurrent_requests_per_server()) {}

    virtual ~OperationConcurrencyLimit() = default;

    hf3fs::Semaphore &getConcurrencySemaphore() { return concurrencySemaphore_; }
    hf3fs::Semaphore &getUserCallSemaphore() { return userCallSemaphore_; }

    virtual hf3fs::Semaphore &getPerServerSemaphore(const NodeId &nodeId) {
      return getPerServerState(nodeId).semaphore;
    }

    PerServerState &getPerServerState(const NodeId &nodeId) {
      {
        auto iter = perServer_.find(nodeId);
        if (iter != perServer_.end()) {
          return *iter->second;
        }
      }

      std::lock_guard lock(perServerUpdateMutex_);

      auto iter = perServer_.find(nodeId);
      if (iter != perServer_.end()) {
        return *iter->second;
      }

      // Read the current limit under the creation lock so a racing hot update
      // either initializes this entry or updates it after publication.
      auto state = makePerServerState(nodeId, perServerInitialTokens());
      auto inserted = perServer_.insert(nodeId, std::move(state));
      return *inserted.first->second;
    }

   protected:
    virtual std::unique_ptr<PerServerState> makePerServerState(NodeId, size_t tokens) {
      return std::make_unique<PerServerState>(tokens);
    }

    virtual size_t perServerInitialTokens() const { return maxConcurrentRequestsPerServer_; }

    static size_t userCallTokens(uint32_t maxUserCalls) {
      return maxUserCalls == 0 ? kUnlimitedUserCalls : std::min<size_t>(maxUserCalls, kUnlimitedUserCalls);
    }

   protected:
    const size_t maxConcurrentRequests_;
    const size_t maxConcurrentRequestsPerServer_;
    hf3fs::Semaphore concurrencySemaphore_;
    hf3fs::Semaphore userCallSemaphore_;
    // Serialize first publication with hot updates; existing-node lookups do
    // not take this lock.
    std::mutex perServerUpdateMutex_;
    // Entries are never erased. References remain valid across coroutine waits;
    // all operations must finish before the limiter is destroyed.
    folly::ConcurrentHashMap<NodeId, std::unique_ptr<PerServerState>> perServer_;
  };

  class HotLoadOperationConcurrencyLimit : public OperationConcurrencyLimit {
   public:
    HotLoadOperationConcurrencyLimit(const HotLoadOperationConcurrency &config)
        : OperationConcurrencyLimit(config.max_concurrent_requests(),
                                    config.max_concurrent_requests_per_server(),
                                    userCallTokens(config.max_concurrent_user_calls())),
          config_(config),
          onConfigUpdated_(config_.addCallbackGuard([this]() { updateUsableTokens(); })) {}

   private:
    size_t perServerInitialTokens() const override { return config_.max_concurrent_requests_per_server(); }

    void updateUsableTokens() {
      concurrencySemaphore_.changeUsableTokens(config_.max_concurrent_requests());
      userCallSemaphore_.changeUsableTokens(userCallTokens(config_.max_concurrent_user_calls()));

      std::lock_guard lock(perServerUpdateMutex_);
      for (const auto &[_, state] : perServer_) {
        state->semaphore.changeUsableTokens(config_.max_concurrent_requests_per_server());
      }
    }

   private:
    const HotLoadOperationConcurrency &config_;
    std::unique_ptr<ConfigCallbackGuard> onConfigUpdated_;
  };

  class ReadOperationConcurrencyLimit final : public HotLoadOperationConcurrencyLimit {
   public:
    using HotLoadOperationConcurrencyLimit::HotLoadOperationConcurrencyLimit;

    PerServerStateWithRQ &getPerServerState(const NodeId &nodeId) {
      // This final class creates only PerServerStateWithRQ, including lookups
      // through the base semaphore accessor.
      return static_cast<PerServerStateWithRQ &>(OperationConcurrencyLimit::getPerServerState(nodeId));
    }

   private:
    std::unique_ptr<PerServerState> makePerServerState(NodeId node, size_t tokens) override {
      return std::make_unique<PerServerStateWithRQ>(node, tokens);
    }
  };

 protected:
  bool clientStarted_;
  flat::UserInfo userInfo_;  // initialized in start() from getuid()/getgid()
  hf3fs::client::ICommonMgmtdClient &mgmtdClient_;
  StorageMessenger messenger_;
  StorageMessenger messengerForUpdates_;
  UpdateChannelAllocator chanAllocator_;
  folly::atomic_shared_ptr<const CompleteRoutingInfo> currentRoutingInfo_;

  // All per-target failure/cooldown state. A target enters cooldown after crossing the
  // consecutive-failure threshold; further failures re-arm the fixed cooldown window, and the
  // whole state is cleared by a successful op sent after the last failure.
  struct TargetFailureState {
    uint32_t consecutiveFailures;  // failures since last success/cooldown trip; arms cooldown at threshold
    uint64_t lastFailTimeMs;       // most recent failure; guards stale-success clearing
    uint64_t cooldownStartTimeMs;  // when the current cooldown window started (0 = not in cooldown)
  };

  // Reads are lock-free on the IO hot path. Read-modify-write updates in the failure path are
  // serialized by targetFailureMutex_; the success path erases lock-free via the atomic
  // erase_key_if, and the routing-refresh cleanup erases lock-free by immutable key (a racing
  // failure-path re-insert may override such an erase, which is benign: concurrent ops admit
  // either serialization, and stale-keyed entries are inert until the next refresh cleanup).
  folly::ConcurrentHashMap<TargetOnChain, TargetFailureState> targetFailureState_;
  std::mutex targetFailureMutex_;  // serializes read-modify-write updates to targetFailureState_

  ReadOperationConcurrencyLimit readConcurrencyLimit_;
  HotLoadOperationConcurrencyLimit writeConcurrencyLimit_;
  HotLoadOperationConcurrencyLimit queryConcurrencyLimit_;
  HotLoadOperationConcurrencyLimit removeConcurrencyLimit_;
  HotLoadOperationConcurrencyLimit truncateConcurrencyLimit_;
};

template <OpType Op>
CoTask<void> StorageClientImpl::sendOpsWithRetry(ClientRequestContext &requestCtx,
                                                 const std::vector<Op *> &ops,
                                                 SendOpsFunc<Op> sendOps,
                                                 const RetryOptions &options) {
  ExponentialBackoffRetry backoffRetry(options.init_wait_time().asMs(),
                                       options.max_wait_time().asMs(),
                                       options.max_retry_time().asMs());
  std::chrono::milliseconds requestTimeout;
  uint32_t retryCount = 0;
  bool requestTimeoutScaled = false;

  if (ops.empty()) co_return;

  std::vector<Op *> pendingOps(begin(ops), end(ops));
  for (auto &op : pendingOps) {
    op->resetResult();
    if constexpr (std::is_same_v<Op, ReadIO>) op->mismatchedTargetIds.clear();
  }

  while (!pendingOps.empty()) {
    requestTimeout = backoffRetry.getWaitTime();

    if (requestTimeout.count() == 0) {
      XLOGF(ERR,
            "Give up retrying {} {}/{} ops {} after #{} retries, "
            "elapsed time: {}, max retry time: {}, user: {}/{}, usercall: #{}{}",
            nameof::nameof_short_type<Op>(),
            pendingOps.size(),
            ops.size(),
            fmt::ptr(&ops),
            retryCount,
            backoffRetry.getElapsedTime(),
            backoffRetry.getMaxRetryTime(),
            requestCtx.userInfo.uid,
            requestCtx.userInfo.gid,
            requestCtx.userCallId,
            pendingOps.front()->callerInfo.empty() ? std::string()
                                                   : fmt::format(", caller: {}", pendingOps.front()->callerInfo));

      {
        auto chanBatch = chanAllocator_.batch();
        for (const auto &op : pendingOps) {
          op->releaseChannel(chanBatch);
          if (op->statusCode() == StorageClientCode::kNotInitialized) {
            op->setErrorCode(Status(StorageClientCode::kTimeout, "Request timeout during retry"));
          }
        }
      }

      co_return;
    }

    XLOGF_IF(INFO,
             retryCount > 0,
             "Sending {} request with {}/{} ops {}, #{} retry, "
             "timeout {}, elapsed time: {}, max retry time: {}, user: {}/{}, usercall: #{}{}",
             nameof::nameof_short_type<Op>(),
             pendingOps.size(),
             ops.size(),
             fmt::ptr(&ops),
             retryCount,
             requestTimeout,
             backoffRetry.getElapsedTime(),
             backoffRetry.getMaxRetryTime(),
             requestCtx.userInfo.uid,
             requestCtx.userInfo.gid,
             requestCtx.userCallId,
             pendingOps.front()->callerInfo.empty() ? std::string()
                                                    : fmt::format(", caller: {}", pendingOps.front()->callerInfo));

    requestCtx.retryCount = retryCount;
    requestCtx.requestTimeout = Duration(requestTimeout);
    requestCtx.reinitDebugFlags();

    auto requestStartTime = SteadyClock::now();
    auto sendTimeMs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(UtcClock::now().time_since_epoch()).count());
    auto sendResult = co_await folly::coro::co_awaitTry(sendOps(pendingOps));
    auto requestLatency = std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - requestStartTime);
    auto waitTime = std::max(std::chrono::milliseconds(0), requestTimeout - requestLatency);

    const bool requestCanceled = sendResult.template hasException<OperationCancelled>();
    if (!requestCanceled) {
      sendResult.throwUnlessValue();
    } else {
      for (auto *op : pendingOps) {
        if (!op->success()) op->setErrorCode(Status(StorageClientCode::kRequestCanceled));
      }
    }

    XLOGF_IF(INFO,
             retryCount > 0,
             "Completed request with {} {}/{} ops {}, #{} retry, timeout {}, latency {}, elapsed time: {}, user: "
             "{}/{}, usercall: #{}{}",
             nameof::nameof_short_type<Op>(),
             pendingOps.size(),
             ops.size(),
             fmt::ptr(&ops),
             retryCount,
             requestTimeout,
             requestLatency,
             backoffRetry.getElapsedTime(),
             requestCtx.userInfo.uid,
             requestCtx.userInfo.gid,
             requestCtx.userCallId,
             pendingOps.front()->callerInfo.empty() ? std::string()
                                                    : fmt::format(", caller: {}", pendingOps.front()->callerInfo));

    std::vector<Op *> remainingOps;
    std::unordered_set<TargetOnChain> failedTargets;
    std::unordered_set<TargetOnChain> succeededTargets;
    bool staleRoutingInfo = false;
    bool hasConnectTimeout = false;

    {
      auto chanBatch = chanAllocator_.batch();

      // Read quorum: count this round's usable successes before classifying failures, so
      // a success anywhere in the batch can release sibling failures from further retries.
      if constexpr (std::is_same_v<Op, ReadIO>) {
        for (auto op : pendingOps) {
          if (op->quorum && op->success()) op->quorum->recordSuccess(op->result.etag);
        }
      }

      for (size_t opIndex = 0; opIndex < pendingOps.size(); opIndex++) {
        auto op = pendingOps[opIndex];
        XLOGF_IF(
            DBG5,
            op->failure(),
            "#{}/{} Failed {} operation {} with id {}, routing target: {}, fast retry/permanent err: {}/{}, status: {}",
            opIndex + 1,
            pendingOps.size(),
            nameof::nameof_short_type<Op>(),
            fmt::ptr(op),
            op->requestId,
            op->routingTarget,
            op->hasFastRetryError(),
            op->hasPermanentError(),
            op->status());

        if (op->failure()) {
          // Read quorum satisfied: the caller no longer needs this read — drop it from
          // the retry set like a permanent error, keeping the error of its last attempt.
          bool abortedByQuorum = false;
          if constexpr (std::is_same_v<Op, ReadIO>) {
            abortedByQuorum = op->quorum && op->quorum->isSatisfied();
          }

          bool drop = abortedByQuorum || op->statusCode() == StorageClientCode::kRequestCanceled;
          bool retryOtherTarget = false;
          if constexpr (std::is_same_v<Op, ReadIO>) {
            auto &mismatched = op->mismatchedTargetIds;
            if (!drop && op->statusCode() == StorageClientCode::kChecksumMismatch) {
              retryOtherTarget = op->hasOtherTarget;
              if (retryOtherTarget) {
                mismatched.push_back(op->routingTarget.targetInfo.targetId);
                waitTime = 0_ms;
              } else {
                mismatched.clear();
              }
            } else if (!mismatched.empty() && op->statusCode() == StorageClientCode::kChunkNotFound) {
              // Another target has the chunk, so the caller must not treat it as a hole.
              op->setErrorCode(
                  Status(StorageClientCode::kChecksumMismatch, "corrupt on one target, missing on another"));
            }
          }

          if (drop || (!options.retry_permanent_error() && op->hasPermanentError() && !retryOtherTarget)) {
            op->releaseChannel(chanBatch);
          } else {
            remainingOps.push_back(op);
          }

          if (op->targetTempUnavailable())
            failedTargets.emplace(op->routingTarget.targetInfo.targetId,
                                  op->routingTarget.chainId,
                                  op->routingTarget.chainVer);

          staleRoutingInfo |= (op->statusCode() == StorageClientCode::kTargetOffline ||
                               op->statusCode() == StorageClientCode::kRoutingVersionMismatch);
          if (op->hasFastRetryError()) waitTime = std::min(waitTime, options.init_wait_time().asMs() / 2);
          if (op->abortedByBatch()) waitTime = 0_ms;
          if (op->connectTimeout()) hasConnectTimeout = true;
        } else if (op->success()) {
          succeededTargets.emplace(op->routingTarget.targetInfo.targetId,
                                   op->routingTarget.chainId,
                                   op->routingTarget.chainVer);
        }
      }
    }

    if (hasConnectTimeout && !requestTimeoutScaled) {
      auto multiplier = options.connect_timeout_multiplier();
      if (multiplier > 1) {
        backoffRetry.scaleTimeouts(multiplier);
        XLOGF(INFO,
              "Connect timeout detected, scaling retry timeouts by {}x for {} ops {}, user: {}/{}, usercall: #{}",
              multiplier,
              nameof::nameof_short_type<Op>(),
              fmt::ptr(&ops),
              requestCtx.userInfo.uid,
              requestCtx.userInfo.gid,
              requestCtx.userCallId);
      }
      requestTimeoutScaled = true;
    }

    // Clear failure/cooldown state for targets that served an op successfully. Only clear if the
    // op was sent after the most recent failure: a stale success from an op dispatched before the
    // latest failure must not prove the target has recovered.
    for (const auto &target : succeededTargets) {
      // Lock-free pre-check: the common all-healthy path must not take the segment lock
      // that erase_key_if acquires even for absent keys.
      if (targetFailureState_.find(target) == targetFailureState_.end()) continue;

      targetFailureState_.erase_key_if(target, [&](const TargetFailureState &state) {
        bool wasInCooldown = state.cooldownStartTimeMs != 0;
        bool targetOk = state.lastFailTimeMs < sendTimeMs;
        const auto &[targetId, chainId, chainVer] = target;
        XLOGF_IF(INFO,
                 targetOk && wasInCooldown,
                 "Cleared cooldown state of storage target {} on {}@{} after success",
                 targetId,
                 chainId,
                 chainVer);
        return targetOk;
      });
    }

    auto maxFailures = requestCtx.clientConfig.retry().max_failures_before_failover();
    std::vector<TargetOnChain> cooldownTargets;

    if (!failedTargets.empty()) {
      auto nowMs = static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::milliseconds>(UtcClock::now().time_since_epoch()).count());
      std::lock_guard lock(targetFailureMutex_);
      for (const auto &target : failedTargets) {
        auto stateIter = targetFailureState_.find(target);
        TargetFailureState state = stateIter == targetFailureState_.end() ? TargetFailureState{} : stateIter->second;
        state.consecutiveFailures++;
        state.lastFailTimeMs = std::max(state.lastFailTimeMs, nowMs);
        if (state.consecutiveFailures >= maxFailures && state.cooldownStartTimeMs < nowMs) {
          // Start a (re-)cooldown: as long as the target keeps crossing the failure
          // threshold, it re-enters the fixed cooldown window.
          state.consecutiveFailures = 0;
          state.cooldownStartTimeMs = nowMs;
          cooldownTargets.push_back(target);
        }
        targetFailureState_.insert_or_assign(target, state);
      }
    }

    for (const auto &cooldownTarget : cooldownTargets) {
      const auto &[targetId, chainId, chainVer] = cooldownTarget;
      XLOGF(INFO,
            "Cannot access storage target {} on {}@{} during processing of {} {}/{} ops {}, "
            "user: {}/{}, usercall: #{}",
            targetId,
            chainId,
            chainVer,
            nameof::nameof_short_type<Op>(),
            pendingOps.size(),
            ops.size(),
            fmt::ptr(&ops),
            requestCtx.userInfo.uid,
            requestCtx.userInfo.gid,
            requestCtx.userCallId);
    }

    if (remainingOps.empty()) {
      XLOGF_IF(INFO,
               retryCount > 0,
               "All {} {}/{} pending ops {} processed after #{} retries, elapsed time: {}, user: {}/{}, usercall: #{}",
               nameof::nameof_short_type<Op>(),
               pendingOps.size(),
               ops.size(),
               fmt::ptr(&ops),
               retryCount,
               backoffRetry.getElapsedTime(),
               requestCtx.userInfo.uid,
               requestCtx.userInfo.gid,
               requestCtx.userCallId);
      co_return;
    }

    reportNumRetriedOps(remainingOps, requestCtx);
    pendingOps.swap(remainingOps);

    auto sleepTime = waitTime;
    if (sleepTime.count() > 1)
      sleepTime = std::chrono::milliseconds(folly::Random::rand64(sleepTime.count() / 2, sleepTime.count() + 1));
    retryCount++;
    XLOGF(INFO,
          "Waiting {} before #{} retrying {} {}/{} remaining ops {}, elapsed time: {}, user: {}/{}, usercall: #{}",
          sleepTime,
          retryCount,
          nameof::nameof_short_type<Op>(),
          pendingOps.size(),
          ops.size(),
          fmt::ptr(&ops),
          backoffRetry.getElapsedTime(),
          requestCtx.userInfo.uid,
          requestCtx.userInfo.gid,
          requestCtx.userCallId);

    if (staleRoutingInfo)
      co_await mgmtdClient_.refreshRoutingInfo(/*force=*/false, "storage_client_retry", /*async=*/true);
    if (sleepTime.count() > 0) co_await folly::coro::sleep(sleepTime);
  }
}

}  // namespace hf3fs::storage::client
