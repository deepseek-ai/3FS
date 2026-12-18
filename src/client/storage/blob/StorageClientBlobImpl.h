#pragma once

#include <array>
#include <atomic>
#include <boost/core/ignore_unused.hpp>
#include <boost/detail/bitmask.hpp>
#include <chrono>
#include <cstdint>
#include <fmt/core.h>
#include <fmt/format.h>
#include <folly/Expected.h>
#include <folly/Likely.h>
#include <folly/Random.h>
#include <folly/ScopeGuard.h>
#include <folly/Synchronized.h>
#include <folly/Utility.h>
#include <folly/concurrency/AtomicSharedPtr.h>
#include <folly/container/Enumerate.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/functional/Partial.h>
#include <folly/hash/Hash.h>
#include <folly/lang/Assume.h>
#include <folly/logging/xlog.h>
#include <folly/small_vector.h>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientImpl.h"
#include "client/storage/StorageClientTxn.h"
#include "client/storage/blob/Blob.h"
#include "client/storage/blob/DmaPoolAllocator.h"
#include "client/storage/blob/ErasureCode.h"
#include "client/storage/blob/Helper.h"
#include "client/storage/blob/Metrics.h"
#include "common/monitor/Sample.h"
#include "common/net/ib/RDMABuf.h"
#include "common/serde/Serde.h"
#include "common/utils/Coroutine.h"
#include "common/utils/FaultInjection.h"
#include "common/utils/MagicEnum.hpp"
#include "common/utils/RandomUtils.h"
#include "common/utils/Result.h"
#include "common/utils/Shards.h"
#include "common/utils/Status.h"
#include "common/utils/StatusCode.h"
#include "common/utils/UtcTime.h"
#include "erasure_coding/IErasureCode.h"
#include "fbs/core/user/User.h"
#include "fbs/mgmtd/ChainTable.h"
#include "fbs/mgmtd/CrEcMappingInfo.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/mgmtd/RoutingInfo.h"
#include "fbs/storage/Common.h"

namespace hf3fs::storage::client::blob {

class EncodeIO;

using GetEncodingArgs = std::function<std::optional<EncodingArgs>(const EncodeIO &encode, const IOResult &readData)>;

enum EncodeTest { NOOP = 0, TEST_INTERRUPT = 1, TEST_CONCURRENT_ENCODE = 2, TEST_CORRUPT_BUFFER = 3 };

class EncodeIO : public IOBase {
 private:
  EncodeIO(RequestId requestId,
           ChainId chainId,
           ChunkId chunkId,
           uint8_t *data,
           uint32_t length,
           IOBuffer *buffer,
           GetEncodingArgs encoding,
           flat::ChainTableId ecTableId,
           flat::ChainTableVersion ecTableVersion,
           uint32_t ecChainStart,
           void *userCtx)
      : IOBase(requestId, chainId, chunkId, 0, length, 4 << 20 /** not used chunkSize */, data, buffer, userCtx),
        encoding(std::move(encoding)),
        ecTableId(ecTableId),
        ecTableVersion(ecTableVersion),
        ecChainStart(ecChainStart) {}

 public:
#ifndef NDEBUG
  EncodeTest testAction = EncodeTest::NOOP;
#endif

  const GetEncodingArgs encoding;
  const flat::ChainTableId ecTableId;
  const flat::ChainTableVersion ecTableVersion;
  const uint32_t ecChainStart;

  friend class StorageClientBlobImpl;
};

class ReconstructIO : public IOBase {
 private:
  ReconstructIO(RequestId requestId,
                ChainId chainId,
                ChunkId chunkId,
                BlobMeta blobMeta,
                flat::ChainId originChainId,
                flat::ChainId targetChainId,
                uint8_t *data,
                uint32_t length,
                IOBuffer *buffer,
                void *userCtx)
      : IOBase(requestId, chainId, chunkId, 0, length, 4 << 20 /** not used chunkSize */, data, buffer, userCtx),
        blobMeta(std::move(blobMeta)),
        originChainId(originChainId),
        targetChainId(targetChainId) {}

 public:
  const BlobMeta blobMeta;
  const flat::ChainId originChainId;
  const flat::ChainId targetChainId;
  mutable std::optional<uint32_t> fragmentIdx;

  friend class StorageClientBlobImpl;
};

class GCIO : public PointOpBase<Result<Void>> {
 private:
  GCIO(RequestId requestId, ChainId chainId, ChunkId chunkId, GcInfo gcInfo, void *userCtx)
      : PointOpBase(requestId, chainId, chunkId, userCtx),
        gcInfo(gcInfo) {}

 public:
  const GcInfo gcInfo;
  mutable bool retry = false;

  uint32_t resultLen() const override { return 0; }
  size_t dataLen() const override { return 0; }
  uint8_t *dataEnd() const override { return nullptr; }
  uint32_t numProcessedChunks() const override { return bool(result); }

  friend class StorageClientBlobImpl;
};

struct BlobList {
  struct BlobInfo {
    ChunkId blobId;
    BlobMeta blobMeta;
  };

  struct CorruptBlobInfo {
    ChunkId blobId;
    BlobMeta blobMeta;
    std::string message;
  };

  std::vector<BlobInfo> blobs;
  std::vector<CorruptBlobInfo> corruptBlobs;
  // Blobs this round could not verify: the blob's EC chain set could not be resolved
  // from the routing info, or (group mode) an EC chain failed to list / the caller's
  // chain set doesn't cover all of the blob's chains. Not evidence of corruption; the
  // caller may rescan them later.
  std::vector<BlobInfo> unverifiedBlobs;
  // EC chains whose fragment listing failed this round (the usual reason blobs land in
  // `unverifiedBlobs`). Empty when every requested chain listed successfully.
  std::vector<flat::ChainId> failedEcChains;
  std::optional<ChunkIdRange> nextRange;
};

class ListECBlobs : public RangeOpBase<Result<BlobList>>, folly::MoveOnly {
 private:
  ListECBlobs(flat::ChainId chainId, ChunkIdRange range, void *userCtx)
      : RangeOpBase(RequestId{}, chainId, range, userCtx) {}

 public:
  uint32_t numProcessedChunks() const override { return result ? result->blobs.size() : 0; }

  friend class StorageClientBlobImpl;
};

struct GcInfoList {
  struct GcInfoWithChunkId {
    ChunkId blobId;
    GcInfo gcInfo;
  };

  std::vector<GcInfoWithChunkId> gcInfos;
  std::optional<ChunkIdRange> nextRange;
};

class ListGCInfos : public RangeOpBase<Result<GcInfoList>>, folly::MoveOnly {
 private:
  ListGCInfos(flat::ChainId chainId, ChunkIdRange range, void *userCtx)
      : RangeOpBase(RequestId{}, chainId, range, userCtx) {}

 public:
  uint32_t numProcessedChunks() const override { return result ? result->gcInfos.size() : 0; }

  friend class StorageClientBlobImpl;
};

struct CRReadResult {
  std::optional<IOResult> dataResult;
  std::optional<BlobMeta> blobMeta;
  std::optional<GcInfo> gcInfo;
};

struct ECReadResult {
  ChecksumInfo checksum1;
  ChecksumInfo checksum2;
  // RAII handle for DMA-pool buffers allocated during readEC.
  // Non-null only when the caller did NOT provide rdmabuf (writeEC / truncate paths).
  // The caller must keep this alive while using the `rdmabuf` reference returned
  // by readEC, since rdmabuf aliases into the first block of this allocation.
  // When the caller provided rdmabuf (batchRead / reconstruct), this is always null.
  std::unique_ptr<Allocation> alloc;
};

struct InterruptEncodeResult {
  std::vector<ChunkId> interrupted;
  std::optional<ChunkIdRange> nextRange;
};

class InterruptEncodeOp : public RangeOpBase<Result<InterruptEncodeResult>>, folly::MoveOnly {
 private:
  InterruptEncodeOp(RequestId requestId, ChainId chainId, ChunkIdRange chunkRange, void *userCtx)
      : RangeOpBase(requestId, chainId, chunkRange, userCtx) {}

 public:
  uint32_t numProcessedChunks() const override { return result ? result->interrupted.size() : 0; }
  friend class StorageClientBlobImpl;
};

inline ChunkIdRange getChunkIdRange(ChunkIdRange range, ChunkType prefix) {
  XLOGF_IF(
      FATAL,
      range.begin > range.end || !isBlobId(range.begin) || range.end.data() > std::string(1, ChunkType::DataChunk + 1),
      "bug, invalid range {}",
      range);
  range.begin = getChunkId(range.begin, prefix);
  if (isBlobId(range.end)) {
    range.end = getChunkId(range.end, prefix);
  } else {
    range.end = ChunkId(std::string(1, prefix + 1));
  }
  return range;
}

inline monitor::TagSet errorTagSet(const monitor::TagSet &tagset, status_code_t errorCode) {
  constexpr auto kMetricStatusCodeTag = monitor::TagKey::kStatusCode;
  return tagset.newTagSet(kMetricStatusCodeTag, std::string(StatusCode::toString(errorCode)));
}

// The per-chunk-type ("tag": data/meta/gc/ec/other) variants of one request tag set.
// TagSet::newTagSet deep-copies the whole tag map, so deriving the variant per sub-IO
// (checkReadResult / checkUpdateResult / checkAndRecordListResult) costs several small
// allocations per chunk; prebuild the five variants once per user call instead.
struct ChunkTagSets {
  explicit ChunkTagSets(const monitor::TagSet &base)
      : sets{base.newTagSet(monitor::TagKey::kTag, "data"),
             base.newTagSet(monitor::TagKey::kTag, "meta"),
             base.newTagSet(monitor::TagKey::kTag, "gc"),
             base.newTagSet(monitor::TagKey::kTag, "ec"),
             base.newTagSet(monitor::TagKey::kTag, "other")} {}

  const monitor::TagSet &of(const ChunkId &chunkId) const {
    auto tp = static_cast<size_t>((unsigned char)chunkId.data()[0]);
    return sets[std::min(tp, sets.size() - 1)];
  }

  std::array<monitor::TagSet, 5> sets;
};

// Validate a listChunks result and record the num_listed_chunks metric. Shared by every listing
// path so they enforce the same invariants: a non-empty result when moreChunksInRange is set, and
// strictly descending chunk ids (chunk-id-range listing only).
inline void checkAndRecordListResult(const ListChunksOp &op, const ChunkTagSets &chunkTags) {
  if (!op.status()) return;
  XLOGF_IF(FATAL,
           op.result.moreChunksInRange && op.result.chunkMetaVec.empty(),
           "BUG: moreChunksInRange set but chunkMetaVec empty");
  if (op.timestampRange) return;
  for (size_t idx = 1; idx < op.result.chunkMetaVec.size(); idx++) {
    auto &curr = op.result.chunkMetaVec[idx];
    auto &prev = op.result.chunkMetaVec[idx - 1];
    XLOGF_IF(FATAL, curr.chunkId >= prev.chunkId, "{} >= {}", curr, prev);
  }
  for (auto &chunk : op.result.chunkMetaVec) {
    num_listed_chunks.addSample(1, chunkTags.of(chunk.chunkId));
  }
}

using CheckBlobsResult = BlobList;

class CheckBlobsOp : public RangeOpBase<Result<CheckBlobsResult>>, folly::MoveOnly {
 private:
  CheckBlobsOp(flat::ChainId chainId, std::vector<flat::ChainId> ecChains, ChunkIdRange range, void *const userCtx)
      : RangeOpBase(RequestId{}, chainId, range, userCtx),
        ecChains(std::move(ecChains)) {}

 public:
  uint32_t numProcessedChunks() const override {
    return result ? result->blobs.size() + result->corruptBlobs.size() + result->unverifiedBlobs.size() : 0;
  }

 public:
  // Single-chain mode (size == 1): per-fragment etag check against this EC chain only.
  // Group mode (size > 1): the caller passes the CR group's full EC chain set; every
  // fragment of a blob is checked (presence + etag) and the data-fragment CRCs are
  // combined and compared against BlobMeta::checksum.
  const std::vector<flat::ChainId> ecChains;

  friend class StorageClient;
  friend class StorageClientImpl;
  friend class StorageClientBlobImpl;
  friend class StorageClientInMem;
};

using EmptyResult = Result<Void>;

struct ExecutionContextWrapper {
#ifndef NDEBUG
  static bool injectDelay;
#endif

  txn::StorageClientTxn &client;
  txn::ExecutionContext *ctx;
  const flat::UserInfo &userInfo;
  const txn::TransactionOptions &options;
  const monitor::TagSet &requestTagSet;
  // Prebuilt per-chunk-type variants of requestTagSet, shared by every context of one
  // user call; must outlive the transactions (see ChunkTagSets).
  const ChunkTagSets &chunkTags;

  uint64_t randomSeed = folly::Random::rand64();
  size_t removedBlobs = 0;
  // Transaction retry round, starting at 0; set by runTransactions before each attempt.
  // Lets per-call hints (e.g. a cached BlobMeta from the read fast path) apply to the
  // first attempt only, so retries always re-read fresh state.
  size_t iteration = 0;
  // encode etags start by this client
  std::set<ETag> encodeEtags;
  // unexpected blob meta etags
  std::set<ETag> unexpectedEtags;
  // Stable etag for FailIfExists creates, generated lazily and kept across transaction
  // retries: a retry that hits kChunkAlreadyExists can recognize the DataChunk written
  // by an earlier attempt whose response was lost.
  ETag createEtag;

  ExecutionContextWrapper(txn::StorageClientTxn &client,
                          const flat::UserInfo &userInfo,
                          const txn::TransactionOptions &options,
                          const monitor::TagSet &requestTagSet,
                          const ChunkTagSets &chunkTags)
      : client(client),
        ctx(nullptr),
        userInfo(userInfo),
        options(options),
        requestTagSet(requestTagSet),
        chunkTags(chunkTags) {}

  ReadIO createReadIO(const ChainId &chainId,
                      const ChunkId &blobId,
                      ChunkType chunkType,
                      uint32_t offset,
                      uint32_t length,
                      uint8_t *data,
                      IOBuffer *buffer) {
    if (chunkType == ChunkType::DataChunk) {
      // the blob id already is the DataChunk id; skip the getChunkId copy
      XLOGF_IF(FATAL, !isBlobId(blobId), "BUG");
      return client.createReadIO(chainId, blobId, offset, length, data, buffer);
    }
    return client.createReadIO(chainId, getChunkId(blobId, chunkType), offset, length, data, buffer);
  }

  UpdateOp createWriteUpdate(const ChainId &chainId,
                             const ChunkId &blobId,
                             const ChunkType chunkType,
                             uint32_t offset,
                             uint32_t length,
                             uint32_t chunkSize,
                             uint8_t *data,
                             IOBuffer *buffer,
                             UpdateFlags flags,
                             const ETag &expectedTag,
                             const ETag &desiredTag,
                             std::optional<ChecksumInfo> checksum,
                             uint64_t maxAccessTimestamp = 0) {
    XLOGF_IF(FATAL,
             !isBlobId(blobId)                                                // must be blob
                 || (chunkType != DataChunk && chunkType != ECFragmentChunk)  // should be data or ec fragment
                 || desiredTag.empty()                                        // should set desired etag
                 || (chunkType == ECFragmentChunk && (!expectedTag.empty() || !(flags & UpdateFlags::FailIfExists))),
             "BUG, {} {} {} {}",
             magic_enum::enum_name(chunkType),
             (int)flags,
             expectedTag,
             desiredTag);

    static uint8_t dummy = 0;
    return client.createWriteUpdate(chainId,
                                    getChunkId(blobId, chunkType),
                                    offset,
                                    length,
                                    chunkSize,
                                    (length == 0 && !data) ? &dummy : data,
                                    (length == 0 && !data) ? nullptr : buffer,
                                    flags | UpdateFlags::FromBlobClient,
                                    expectedTag,
                                    desiredTag,
                                    checksum,
                                    maxAccessTimestamp);
  }

  template <typename T>
  UpdateOp createInlineWrite(flat::ChainId chainId,
                             const ChunkId &blobId,
                             ChunkType chunkType,
                             const T &obj,
                             UpdateFlags flags,
                             ETag expectedTag,
                             ETag desiredTag) {
    XLOGF_IF(FATAL,
             chunkType == ChunkType::DataChunk || (expectedTag.empty() && !(flags & UpdateFlags::FailIfExists)) ||
                 expectedTag == desiredTag || desiredTag.empty(),
             "BUG, {} {} {} {}",
             magic_enum::enum_name(chunkType),
             (int)flags,
             expectedTag,
             desiredTag);

    // serialize straight into the vector (exact-size pattern, see serializeToUserBuffer)
    // instead of serializeBytes + copy
    auto bytes = std::vector<uint8_t>(serde::serializeLength(obj));
    serde::serializeToUserBuffer(obj, bytes.data(), bytes.size());
    auto checksum = ChecksumInfo::create(ChecksumType::CRC32C, bytes.data(), bytes.size());
    auto update = client.createWriteUpdate(chainId,
                                           getChunkId(blobId, chunkType),
                                           0,
                                           bytes.size(),
                                           4096,
                                           bytes.data(),
                                           nullptr,
                                           flags | UpdateFlags::FromBlobClient | UpdateFlags::InlineChunk,
                                           expectedTag,
                                           desiredTag,
                                           checksum);
    update.tempbuf = std::move(bytes);
    return update;
  }

  UpdateOp createTruncateUpdate(const ChainId &chainId,
                                const ChunkId &blobId,
                                uint32_t chunkLen,
                                uint32_t chunkSize,
                                bool onlyExtendChunk,
                                UpdateFlags flags,
                                const ETag &expectedTag,
                                const ETag &desiredTag,
                                uint64_t maxAccessTimestamp = 0) {
    XLOGF_IF(FATAL, !isBlobId(blobId) || desiredTag.empty(), "bug {} {}", blobId, desiredTag);
    return client.createTruncateUpdate(chainId,
                                       blobId,
                                       chunkLen,
                                       chunkSize,
                                       onlyExtendChunk,
                                       flags | UpdateFlags::FromBlobClient,
                                       expectedTag,
                                       desiredTag,
                                       maxAccessTimestamp);
  }

  UpdateOp createCheckNotExists(const ChainId &chainId, const ChunkId &blobId, ChunkType chunkType) {
    XLOGF_IF(FATAL, chunkType == ChunkType::DataChunk, "BUG");
    return client.createRemoveUpdate(chainId,
                                     getChunkId(blobId, chunkType),
                                     UpdateFlags::FromBlobClient | UpdateFlags::FailIfExists,
                                     "");
  }

  UpdateOp createRemoveUpdate(const ChainId &chainId,
                              const ChunkId &blobId,
                              ChunkType chunkType,
                              const ETag &expectedTag,
                              uint64_t maxAccessTimestamp = 0) {
    XLOGF_IF(FATAL,
             !isBlobId(blobId) || (chunkType != DataChunk && expectedTag.empty()),
             "bug {} {} {}",
             blobId,
             magic_enum::enum_name(chunkType),
             expectedTag);
    return client.createRemoveUpdate(chainId,
                                     getChunkId(blobId, chunkType),
                                     UpdateFlags::FromBlobClient,
                                     expectedTag,
                                     maxAccessTimestamp);
  }

  // Plain forwarding, not a coroutine: no extra frame per submission. The debug-only
  // delay injection needs a real coroutine, so it lives in delayedMultiRead.
  CoTask<void> multiRead(std::span<ReadIO> readIOs, bool failFastIfChainUnavailable = false) {
#ifndef NDEBUG
    if (injectDelay) return delayedMultiRead(readIOs, failFastIfChainUnavailable);
#endif
    return multiReadWithInject(readIOs, failFastIfChainUnavailable, FAULT_INJECTION());
  }

#ifndef NDEBUG
  CoTask<void> delayedMultiRead(std::span<ReadIO> readIOs, bool failFastIfChainUnavailable) {
    co_await ctx->wait(folly::coro::sleep(std::chrono::milliseconds(folly::Random::rand32(100, 1000))));
    co_await multiReadWithInject(readIOs, failFastIfChainUnavailable, FAULT_INJECTION());
  }
#endif

  CoTask<void> multiReadWithInject(std::span<ReadIO> readIOs, bool failFastIfChainUnavailable, bool inject) {
    if (!readIOs.empty()) {
      if (inject) {
        for (auto &read : readIOs) {
          read.result =
              makeError(hf3fs::RandomUtils::randomSelect(
                            std::vector<status_code_t>{StorageClientCode::kTimeout, StorageClientCode::kServerError}),
                        "fault injection");
        }
      } else {
        co_await ctx->multiRead(readIOs, failFastIfChainUnavailable);
      }
      checkReadResult(readIOs);
    }
  }

  // Plain forwarding, not a coroutine — see multiRead.
  CoTask<void> multiUpdate(std::span<UpdateOp> updateOps, bool failFastIfChainUnavailable = false) {
#ifndef NDEBUG
    if (injectDelay) return delayedMultiUpdate(updateOps, failFastIfChainUnavailable);
#endif
    return multiUpdateWithInject(updateOps, failFastIfChainUnavailable, FAULT_INJECTION());
  }

#ifndef NDEBUG
  CoTask<void> delayedMultiUpdate(std::span<UpdateOp> updateOps, bool failFastIfChainUnavailable) {
    co_await ctx->wait(folly::coro::sleep(std::chrono::milliseconds(folly::Random::rand32(100, 1000))));
    co_await multiUpdateWithInject(updateOps, failFastIfChainUnavailable, FAULT_INJECTION());
  }
#endif

  CoTask<void> multiUpdateWithInject(std::span<UpdateOp> updateOps, bool failFastIfChainUnavailable, bool inject) {
    if (!updateOps.empty()) {
      auto doInject = [&]() {
        for (auto &update : updateOps) {
          update.result = makeError(
              hf3fs::RandomUtils::randomSelect(
                  std::vector<status_code_t>{StorageClientCode::kTimeout, StorageClientCode::kAbortedByBatch}),
              "fault injection");
        }
      };
      if (inject && folly::Random::oneIn(2)) {
        doInject();
      } else {
        co_await ctx->multiUpdate(updateOps, failFastIfChainUnavailable);
        if (inject) {
          doInject();
        }
      }
      checkUpdateResult(updateOps);
    }
  }

  CoTask<void> batchUpdate(std::span<UpdateOp> updateOps, bool failFastIfChainUnavailable) {
#ifndef NDEBUG
    if (injectDelay) {
      co_await ctx->wait(folly::coro::sleep(std::chrono::milliseconds(folly::Random::rand32(100, 1000))));
    }
#endif
    if (updateOps.empty()) co_return;
    if (FAULT_INJECTION()) {
      // Per-op dispatch under fault injection: each op is injected with probability 2/n
      // (~2 ops per batch), so one injection hit doesn't fail every op in the batch.
      std::vector<CoTask<void>> tasks;
      for (auto &update : updateOps) {
        auto injectThis = folly::Random::rand32(static_cast<uint32_t>(updateOps.size())) < 2;
        tasks.push_back(multiUpdateWithInject({&update, 1}, failFastIfChainUnavailable, injectThis));
      }
      co_await folly::coro::collectAllRange(std::move(tasks));
    } else {
      // One IOWork for the whole span: the txn client still wraps each op in its own
      // MultiUpdateIO (same per-op failure isolation), but the transaction coroutine
      // suspends/resumes once instead of once per op.
      co_await ctx->batchUpdate(updateOps, failFastIfChainUnavailable);
      checkUpdateResult(updateOps);
    }
  }

  CoTask<void> batchRead(std::span<ReadIO> readIOs, bool failFastIfChainUnavailable) {
#ifndef NDEBUG
    if (injectDelay) {
      co_await ctx->wait(folly::coro::sleep(std::chrono::milliseconds(folly::Random::rand32(100, 1000))));
    }
#endif
    if (readIOs.empty()) co_return;
    if (FAULT_INJECTION()) {
      // Per-op dispatch under fault injection: each op is injected with probability 2/n
      // (~2 ops per batch), so one injection hit doesn't fail every op in the batch.
      std::vector<CoTask<void>> tasks;
      for (auto &read : readIOs) {
        auto injectThis = folly::Random::rand32(static_cast<uint32_t>(readIOs.size())) < 2;
        tasks.push_back(multiReadWithInject({&read, 1}, failFastIfChainUnavailable, injectThis));
      }
      co_await folly::coro::collectAllRange(std::move(tasks));
    } else {
      // One IOWork for the whole span, dispatched per-IO by the txn client, so the
      // transaction coroutine suspends/resumes once instead of once per op.
      co_await ctx->batchRead(readIOs, failFastIfChainUnavailable);
      checkReadResult(readIOs);
    }
  }

  void checkUpdateResult(std::span<UpdateOp> updateOps) {
    for (auto &update : updateOps) {
      const auto &tagset = chunkTags.of(update.chunkId);
      if (!update.result.lengthInfo) {
        switch (update.result.lengthInfo.error().code()) {
          case StorageClientCode::kChunkNotFound:
            XLOGF_IF(FATAL, !update.result.etag.empty(), "kUpdateChunkNotFound but ETag is not empty");
            update.result.lengthInfo = makeError(StorageClientCode::kUpdateChunkNotFound);
            break;
          case StorageClientCode::kChunkETagMismatch:
            XLOGF_IF(FATAL,
                     update.flags & UpdateFlags::FailIfExists,
                     "FailIfExists but get ChunkETagMismatch instead of ChunkAlreadyExists");
            XLOGF_IF(FATAL, update.result.etag.empty(), "ChunkETagMismatch but ETag is empty");
            break;
        }
        num_update_chunk_failed.addSample(1, errorTagSet(requestTagSet, update.statusCode()));
      } else {
        // etag should set
        XLOGF_IF(FATAL,
                 update.updateType != UpdateType::REMOVE && update.result.etag.empty(),
                 "ETag is empty, should update storage server, {} {}",
                 magic_enum::enum_name(update.updateType),
                 update.result);
        num_updated_chunks.addSample(1, tagset);
        if (update.updateType != UpdateType::REMOVE) {
          num_updated_chunk_bytes.addSample(*update.result.lengthInfo, tagset);
        }
      }
    }
  }

  void checkReadResult(std::span<ReadIO> readIOs) {
    for (auto &read : readIOs) {
      const auto &tagset = chunkTags.of(read.chunkId);
      if (read.result.lengthInfo) {
        XLOGF_IF(FATAL, read.result.etag.empty(), "ETag is empty, should update storage server, {}", read.result);
        num_readed_chunks.addSample(1, tagset);
        num_readed_chunk_bytes.addSample(*read.result.lengthInfo, tagset);
        num_read_chunk_exists.addSample(1, tagset);
      } else if (read.statusCode() != StorageClientCode::kChunkNotFound) {
        num_read_chunk_failed.addSample(1, errorTagSet(requestTagSet, read.statusCode()));
      } else {
        num_read_chunk_not_found.addSample(1, tagset);
      }
    }
  }

  ListChunksOp createListChunksOp(ChainId chainId,
                                  ChunkId chunkIdBegin,
                                  ChunkId chunkIdEnd,
                                  uint32_t maxNumChunkIdsToProcess,
                                  void *userCtx = nullptr) {
    return client.createListChunksOp(chainId, chunkIdBegin, chunkIdEnd, maxNumChunkIdsToProcess, userCtx);
  }

  CoTask<void> listChunks(std::span<ListChunksOp> ops) {
#ifndef NDEBUG
    if (injectDelay) {
      co_await ctx->wait(folly::coro::sleep(std::chrono::milliseconds(folly::Random::rand32(100, 1000))));
    }
#endif
    if (FAULT_INJECTION()) {
      for (auto &op : ops) {
        op.result =
            makeError(hf3fs::RandomUtils::randomSelect(
                          std::vector<status_code_t>{StorageClientCode::kTimeout, StorageClientCode::kServerError}),
                      "fault injection");
      }
    } else {
      auto result = co_await ctx->wait(client.listChunks(ops, userInfo, options.read()));
      XLOGF_IF(FATAL, !result, "BUG");
    }
    for (auto &op : ops) {
      checkAndRecordListResult(op, chunkTags);
    }
  }

  // Lists the chunk-id ranges of each MultiListChunksOp atomically: all ranges of one op are served
  // by a single batchQueryChunks snapshot (and re-listed together on retry). Used by removeChunks
  // so the data-chunk and meta-chunk ranges of a blob listing come from the same snapshot.
  CoTask<void> batchMultiListChunks(std::span<MultiListChunksOp> ops) {
#ifndef NDEBUG
    if (injectDelay) {
      co_await ctx->wait(folly::coro::sleep(std::chrono::milliseconds(folly::Random::rand32(100, 1000))));
    }
#endif
    if (FAULT_INJECTION()) {
      for (auto &op : ops) {
        op.setResult(
            makeError(hf3fs::RandomUtils::randomSelect(
                          std::vector<status_code_t>{StorageClientCode::kTimeout, StorageClientCode::kServerError}),
                      "fault injection"));
      }
    } else {
      auto result = co_await ctx->wait(client.batchMultiListChunks(ops, userInfo, options.read()));
      XLOGF_IF(FATAL, !result, "BUG");
    }
    for (auto &op : ops) {
      if (!op.status()) continue;
      for (auto &sub : op.ops) {
        checkAndRecordListResult(sub, chunkTags);
      }
    }
  }

  template <typename T>
  CoTask<T> wait(CoTask<T> task) {
    // plain forwarding, not a coroutine: no extra frame per wait
    return ctx->wait(std::move(task));
  }
};

// A hint about the blob's meta state that a caller already learned, letting
// writeCRImpl skip redundant probes:
//  - metaExists: caller knows a MetaChunk exists -> skip the speculative CR-write
//    batch, whose CheckNotExists(Meta) would abort it anyway (saves one RPC).
//  - blobMeta: caller already holds the meta content -> additionally skip the
//    readCR(META) reload in the restore path (saves another RPC). Implies metaExists.
// Both are pure optimizations: the hint may be stale (concurrent change after the
// caller's read), but every commit re-validates via etag / FailIfExists, so a stale
// hint at worst costs a transaction retry, never correctness.
struct WriteCRHint {
  bool metaExists = false;
  const BlobMeta *blobMeta = nullptr;
};

// How the caller of encodeWrite should proceed when the encode did not succeed.
// Reported through encodeWrite's out-param and set only for failures *before* any EC
// fragment is written, i.e. while nothing durable is left on disk. Once fragments are
// in flight the value stays kRetry so the failure follows the interrupt/retry protocol.
enum class EncodeFallback {
  // Return the error result to the transaction-level retry; do NOT demote the blob to a
  // CR write. Covers ambiguous/transient encode-start failures (the batch may have
  // landed), data-integrity errors that must surface, and any post-fragment failure.
  kRetry,
  // Switch to a plain CR write: the attempt conflicted or failed locally but left
  // nothing on disk and the blob has no meta.
  kWriteCR,
  // Switch to a CR write; encodeStart saw an existing blob meta, so writeCRImpl can skip
  // its otherwise-doomed speculative write.
  kWriteCRMetaExists,
};

class StorageClientBlobImpl final : public StorageClient {
 public:
  StorageClientBlobImpl(const ClientId &clientId, const Config &config, hf3fs::client::ICommonMgmtdClient &mgmtdClient);

  ~StorageClientBlobImpl() { stop(); }

  const Config &getConfig() const { return config_; }

  StorageClient &getRawClient() { return *txnClient_; }

  hf3fs::client::ICommonMgmtdClient &getMgmtdClient() override { return txnClient_->getMgmtdClient(); }

  folly::Executor *getBgExecutor() override { return txnClient_->getBgExecutor(); }

  Result<Void> start(folly::Executor::KeepAlive<>) override;
  void stop() override;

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

  // Logical blob view: lists the data-chunk and meta-chunk ranges and merges CR DataChunks with
  // EC MetaChunks into blob ids, so every blob is returned exactly once regardless of whether it
  // is currently stored as CR or EC. Use this to enumerate blobs.
  CoTryTask<void> listChunks(std::span<ListChunksOp> ops,
                             const flat::UserInfo &userInfo,
                             const ReadOptions &options = ReadOptions(),
                             std::vector<ListChunksOp *> *failedOps = nullptr) override;

  // Physical chunk view: passes the range straight through with no blob-level merging, so the
  // caller sees individual chunks and must range over a single ChunkType prefix itself (data
  // [0x00, 0x01), meta [0x01, 0x02), gc [0x02, 0x03)). Use this to inspect physical layout, e.g.
  // counting chunks per type; listChunks() above cannot answer that.
  CoTryTask<void> listRawChunks(std::span<ListChunksOp> ops,
                                const flat::UserInfo &userInfo,
                                const ReadOptions &options = ReadOptions(),
                                std::vector<ListChunksOp *> *failedOps = nullptr) {
    co_return co_await txnClient_->listChunks(ops, userInfo, options, failedOps);
  }

  CoTryTask<void> batchCopy(std::span<CopyIO> copyIOs,
                            const flat::UserInfo &userInfo,
                            const WriteOptions &options = WriteOptions(),
                            std::vector<CopyIO *> *failedIOs = nullptr) override {
    boost::ignore_unused(copyIOs, userInfo, options, failedIOs);
    co_return makeError(StatusCode::kNotImplemented);
  }

  // NOTE: ecChainStart starts with 0, but ChainRef starts with 1 ...
  EncodeIO createEncodeIO(ChainId chainId,
                          ChunkId chunkId,
                          uint8_t *data,
                          uint32_t length,
                          IOBuffer *buffer,
                          EncodingArgs encoding,
                          flat::ChainTableId ecTableId,
                          flat::ChainTableVersion ecTableVersion,
                          uint32_t ecChainStart,
                          void *userCtx = nullptr) {
    return createEncodeIO(
        chainId,
        chunkId,
        data,
        length,
        buffer,
        [encoding](auto &, auto &) { return std::optional(encoding); },
        ecTableId,
        ecTableVersion,
        ecChainStart,
        userCtx);
  }

  EncodeIO createEncodeIO(ChainId chainId,
                          ChunkId chunkId,
                          uint8_t *data,
                          uint32_t length,
                          IOBuffer *buffer,
                          GetEncodingArgs encoding,
                          flat::ChainTableId ecTableId,
                          flat::ChainTableVersion ecTableVersion,
                          uint32_t ecChainStart,
                          void *userCtx = nullptr);

  CoTryTask<void> batchEncode(std::span<EncodeIO> encodeIOs,
                              const flat::UserInfo &userInfo,
                              const txn::TransactionOptions &options = txn::TransactionOptions(),
                              std::vector<EncodeIO *> *failedIOs = nullptr);

  /* Reconstruct EC data framgent of the chunk.
     The `originChainId` specifies the original EC chain that needs to be reconstructed,
     `targetChainId` is a temporary chain ID used to store the reconstructed data.
     Caller needs to provide sufficient memory space for recovery.
     The size of the buffer should be greater than or equal to `fragmentLength * dataFragments`.
  */
  ReconstructIO createReconstructIO(ChainId chainId,
                                    ChunkId chunkId,
                                    BlobMeta blobMeta,
                                    flat::ChainId originChainId,
                                    flat::ChainId targetChainId,
                                    uint8_t *data,
                                    uint32_t length,
                                    IOBuffer *buffer,
                                    void *userCtx = nullptr);

  CoTryTask<void> batchReconstruct(std::span<ReconstructIO> reconstructIOs,
                                   const flat::UserInfo &userInfo,
                                   const txn::TransactionOptions &options = txn::TransactionOptions(),
                                   std::vector<ReconstructIO *> *failedIOs = nullptr);

  ListECBlobs createListECBlobs(ChainId chainId,
                                ChunkId chunkIdBegin,
                                ChunkId chunkIdEnd,
                                uint32_t maxNumChunkIdsToProcess,
                                void *userCtx = nullptr);

  CoTryTask<void> listECBlobs(std::span<ListECBlobs> listOps,
                              const flat::UserInfo &userInfo,
                              const ReadOptions &options = ReadOptions(),
                              std::vector<ListECBlobs *> *failedOps = nullptr);

  ListGCInfos createListGCInfos(ChainId chainId,
                                ChunkId chunkIdBegin,
                                ChunkId chunkIdEnd,
                                uint32_t maxNumChunkIdsToProcess,
                                void *userCtx = nullptr);

  CoTryTask<void> listGCInfos(std::span<ListGCInfos> listOps,
                              const flat::UserInfo &userInfo,
                              const ReadOptions &options = ReadOptions(),
                              std::vector<ListGCInfos *> *failedOps = nullptr);

  GCIO createGCIO(ChainId chainId, ChunkId blobId, GcInfo gcInfo, void *userCtx = nullptr);

  CoTryTask<void> batchGC(std::span<GCIO> gcIOs,
                          const flat::UserInfo &userInfo,
                          const txn::TransactionOptions &options = txn::TransactionOptions(),
                          std::vector<GCIO *> *failedIOs = nullptr);

  InterruptEncodeOp createInterruptEncodeOp(ChainId chainId,
                                            ChunkId chunkIdBegin,
                                            ChunkId chunkIdEnd,
                                            uint32_t maxNumChunkIdsToProcess,
                                            void *userCtx = nullptr);

  CoTryTask<void> batchInterruptEncode(std::span<InterruptEncodeOp> interruptOps,
                                       const flat::UserInfo &userInfo,
                                       const txn::TransactionOptions &options = txn::TransactionOptions(),
                                       std::vector<InterruptEncodeOp *> *failedIOs = nullptr);

  CheckBlobsOp createCheckBlobsOp(ChainId chainId,
                                  ChainId ecChainId,
                                  ChunkId chunkIdBegin,
                                  ChunkId chunkIdEnd,
                                  uint32_t maxNumChunkIdsToProcess,
                                  void *userCtx = nullptr);

  // Group mode: check every blob in range against the CR group's full EC chain set in
  // one scan — fragment presence + etag on each chain, plus a data-fragment CRC combine
  // compared against BlobMeta::checksum (no fragment data is read). ecChainIds must be
  // non-empty and duplicate-free.
  CheckBlobsOp createCheckBlobsOp(ChainId chainId,
                                  std::vector<ChainId> ecChainIds,
                                  ChunkId chunkIdBegin,
                                  ChunkId chunkIdEnd,
                                  uint32_t maxNumChunkIdsToProcess,
                                  void *userCtx = nullptr);

  CoTryTask<void> batchCheckBlobs(std::span<CheckBlobsOp> checkOps,
                                  const flat::UserInfo &userInfo,
                                  const txn::TransactionOptions &options = txn::TransactionOptions(),
                                  std::vector<CheckBlobsOp *> *failedIOs = nullptr);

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

  // for admin client
  CoTryTask<CRReadResult> readCR(flat::ChainId chainId,
                                 ChunkId blobId,
                                 uint32_t offset,
                                 uint32_t length,
                                 net::RDMABuf rdmabuf,
                                 const flat::UserInfo &userInfo = {},
                                 const txn::TransactionOptions &txnOptions = {});
  struct AllBlobsList {
    struct BlobInfo {
      SERDE_STRUCT_FIELD(blobId, ChunkId{});
      SERDE_STRUCT_FIELD(data, std::optional<ChunkMeta>{});
      SERDE_STRUCT_FIELD(blobMeta, std::optional<BlobMeta>{});
      SERDE_STRUCT_FIELD(metaChunk, std::optional<ChunkMeta>());
      SERDE_STRUCT_FIELD(gcInfo, std::optional<GcInfo>{});
      SERDE_STRUCT_FIELD(gcChunk, std::optional<ChunkMeta>());
    };

    std::vector<BlobInfo> blobs;
    std::optional<ChunkIdRange> nextRange;
  };
  CoTryTask<AllBlobsList> listBlobs(flat::ChainId chainId,
                                    ChunkId blobIdBegin,
                                    ChunkId blobIdEnd,
                                    uint32_t maxNumChunkIdsToProcess,
                                    const flat::UserInfo &userInfo = {},
                                    const txn::TransactionOptions &txnOptions = {});

  struct VerifyResult {
    SERDE_STRUCT_FIELD(chainId, flat::ChainId());
    SERDE_STRUCT_FIELD(blobId, ChunkId());
    SERDE_STRUCT_FIELD(error, std::vector<Status>());
    SERDE_STRUCT_FIELD(data, std::optional<IOResult>{});
    SERDE_STRUCT_FIELD(blobMeta, std::optional<BlobMeta>{});
    SERDE_STRUCT_FIELD(metaChunk, std::optional<IOResult>());
    SERDE_STRUCT_FIELD(gcInfo, std::optional<GcInfo>{});
    SERDE_STRUCT_FIELD(gcChunk, std::optional<IOResult>());
    SERDE_STRUCT_FIELD(fragments, std::vector<std::optional<IOResult>>());
    SERDE_STRUCT_FIELD(broken, std::vector<std::string>());
  };

  CoTryTask<std::vector<VerifyResult>> verifyBlobs(std::vector<std::pair<flat::ChainId, ChunkId>> blobs);

  // only for test
  bool checkECChainsBeforeEncode = true;
  const DmaPoolAllocator &dmaAllocator() const { return allocator_; }

 private:
  // DMA-pool allocation with collector-aware waiting: a warm-pool allocation
  // completes synchronously in startAlloc (no Blocked/Resumed queue events);
  // only a pending one suspends, under context.wait so the batch collector
  // stops waiting for this transaction's IO.
  CoTryTask<std::unique_ptr<Allocation>> allocateDma(ExecutionContextWrapper &context, std::span<const uint32_t> sizes);

  CoTask<IOResult> readImpl(ExecutionContextWrapper &context, const ReadIO &read);

  // Body of readImpl. When metaHint is set the readCR probe is skipped and the hinted
  // BlobMeta is used directly (fast-path fallback with a cached meta). A stale hint is
  // caught by the fragment etag checks in readEC (-> kTxnWaitAndRetry), so callers must
  // pass it on the first transaction attempt only; retries re-read the meta.
  CoTask<IOResult> readImplInner(ExecutionContextWrapper &context, const ReadIO &read, const BlobMeta *metaHint);

  // Read fast path (config read_fast_path): serve a whole batchRead with two batched,
  // transaction-less rounds — batchMultiRead for CR data + blob meta, then batchRead for
  // the EC fragments — and fall back to the transaction path for whatever cannot be
  // completed (reconstruction needed, races, errors).
  CoTryTask<void> batchReadFastPath(std::span<ReadIO> readIOs,
                                    const flat::UserInfo &userInfo,
                                    const ReadOptions &options,
                                    std::vector<ReadIO *> *failedIOs);

  // The two fast-path rounds. Completed IOs get their result set; the rest are appended
  // to fallbackIOs, with the step-1 BlobMeta stashed in metaHints when it is known not
  // to be stale (keys point at the caller's ReadIOs).
  CoTask<void> fastReadAttempt(const std::vector<ReadIO *> &readIOs,
                               const flat::UserInfo &userInfo,
                               const ReadOptions &options,
                               const monitor::TagSet &requestTagSet,
                               std::vector<ReadIO *> &fallbackIOs,
                               std::unordered_map<const ReadIO *, BlobMeta> &metaHints);

  CoTask<IOResult> writeImpl(ExecutionContextWrapper &context, const WriteIO &write);

  CoTask<IOResult> directWriteECImpl(ExecutionContextWrapper &context, const WriteIO &write);

  CoTask<IOResult> writeCRImpl(ExecutionContextWrapper &context, const WriteIO &write, WriteCRHint hint = {});

  CoTask<IOResult> truncateImpl(ExecutionContextWrapper &context, const TruncateChunkOp &truncate);

  CoTask<RemoveChunksResult> removeChunksImpl(ExecutionContextWrapper &context, const RemoveChunksOp &remove);

  CoTask<IOResult> encodeImpl(ExecutionContextWrapper &context, const EncodeIO &encode);

  // Orchestrates a full encode: local prepare -> encodeStart (GcChunk on disk) ->
  // prepareFragments (local; GcChunk rolled back on failure) -> EC fragment writes ->
  // commit. The expensive local work runs after encodeStart so a conflicting blob
  // fails on the cheap start RPC before any encoding effort.
  //
  // fallback (optional) reports, via a scope guard covering every failure exit before
  // the EC fragment writes begin, how the caller should recover — see EncodeFallback.
  // kWriteCR / kWriteCRMetaExists mean the attempt left nothing on disk (start
  // conflicts, local prepare failures, parity buffers unavailable with the GcChunk
  // rolled back) so a CR write is the right next step with no CR read and no retry
  // backoff; the MetaExists variant additionally tells writeCRImpl the blob meta is
  // present. The guard is dismissed (leaving kRetry) on transient encode-start failures
  // (the batch outcome is unknown, so the transaction-level retry must re-read and
  // resume instead of demoting the blob to CR) and on data-integrity failures (which
  // surface to the caller instead of being masked by a CR write).
  CoTask<IOResult> encodeWrite(ExecutionContextWrapper &context,
                               const flat::ChainId chainId,
                               const ChunkId &blobId,
                               CRReadResult &crReadResult,
                               const EncodingArgs &encodingArgs,
                               flat::ChainTableId ecTableId,
                               flat::ChainTableVersion ecTableVersion,
                               uint32_t ecChainStart,
                               net::RDMABuf buffer,
                               uint32_t dataLength,
                               bool retryOnInterrupt,
                               EncodeTest encodeTest,
                               EncodeFallback *fallback);

  // The encode-start step: finishes any leftover GC task (oldGcInfo), then atomically
  // {assert MetaChunk absent, insert GcChunk}. The batch is all-or-nothing, so on
  // failure nothing of the new encode is persisted.
  CoTryTask<void> encodeStart(ExecutionContextWrapper &context,
                              flat::ChainId chainId,
                              const ChunkId &blobId,
                              std::optional<GcInfo> &oldGcInfo,
                              const GcInfo &gcInfo);

  // The local encode phase: acquire parity buffers (slice from `buffer`, or allocate
  // from the DMA pool into `parityAlloc` — the caller must keep it alive while the
  // fragments are in use), EC-encode and verify the fragment checksums. Writes nothing
  // to storage.
  CoTryTask<std::vector<std::pair<net::RDMABuf, ChecksumInfo>>> prepareFragments(
      ExecutionContextWrapper &context,
      const BlobMeta &blobMeta,
      const ChecksumInfo &checksum,
      net::RDMABuf buffer,
      uint32_t dataLength,
      std::unique_ptr<Allocation> &parityAlloc);

  CoTryTask<void> gcImpl(ExecutionContextWrapper &context, const GCIO &gc);

  CoTryTask<InterruptEncodeResult> interruptEncodeImpl(ExecutionContextWrapper &context,
                                                       const InterruptEncodeOp &interrupt);

  CoTask<IOResult> reconstructImpl(ExecutionContextWrapper &context, const ReconstructIO &reconstruct);

  CoTryTask<BlobList> listECBlobsImpl(ExecutionContextWrapper &context, const ListECBlobs &listECBlobs);

  CoTryTask<GcInfoList> listGCInfosImpl(ExecutionContextWrapper &context, const ListGCInfos &listGCInfos);

  // Chunk-id-range listing: lists the data-chunk and meta-chunk ranges of every op via a single
  // atomic batchMultiListChunks RPC, bypassing the transaction framework.
  CoTryTask<void> listChunksBypassTxn(std::span<ListChunksOp> ops,
                                      const flat::UserInfo &userInfo,
                                      const ReadOptions &options,
                                      std::vector<ListChunksOp *> *failedOps);

  // Timestamp-range listing: forwards the ops to the storage client and keeps only DataChunk
  // entries. The two listing kinds must not be mixed in one listChunks call.
  CoTryTask<void> listChunksByTimestamp(std::span<ListChunksOp> ops,
                                        const flat::UserInfo &userInfo,
                                        const ReadOptions &options,
                                        std::vector<ListChunksOp *> *failedOps);

  CoTryTask<CheckBlobsResult> checkBlobsImpl(ExecutionContextWrapper &context, const CheckBlobsOp &checkBlobs);

 private:
  void setCurrentRoutingInfo(std::shared_ptr<hf3fs::client::RoutingInfo const> latestRoutingInfo) {
    txnClient_->setCurrentRoutingInfo(latestRoutingInfo);
  }

  std::shared_ptr<hf3fs::client::RoutingInfo const> getCurrentRoutingInfo() {
    return txnClient_->getCurrentRoutingInfo();
  }

  enum ReadCRMask { READ_DATA = 1, READ_META = 2, READ_GC = 4 };

  CoTryTask<CRReadResult> readCR(ExecutionContextWrapper &context,
                                 flat::ChainId chainId,
                                 const ChunkId &blobId,
                                 uint32_t offset,
                                 uint32_t length,
                                 net::RDMABuf rdmabuf,
                                 int mask = READ_DATA | READ_META);

  // Read EC blob data into rdmabuf. If rdmabuf is empty on entry, DMA-pool
  // buffers are allocated and rdmabuf is set to alias into them; the returned
  // ECReadResult::alloc keeps them alive — caller must hold ECReadResult while
  // using rdmabuf. If rdmabuf is non-empty on entry, data is copied into it and
  // ECReadResult::alloc is always null.
  CoTryTask<ECReadResult> readEC(ExecutionContextWrapper &context,
                                 flat::ChainId chainId,
                                 const ChunkId &blobId,
                                 const BlobMeta &blobMeta,
                                 uint32_t offset,
                                 uint32_t length,
                                 uint32_t writeOffset,
                                 uint32_t writeLength,
                                 net::RDMABuf &rdmabuf,
                                 bool reconstruct = false);

  CoTryTask<void> startGC(ExecutionContextWrapper &context, flat::ChainId chainId, ChunkId blobId, GcInfo &gcInfo);

  CoTryTask<void> removeGC(ExecutionContextWrapper &context, flat::ChainId chainId, ChunkId blobId, GcInfo &gcInfo);

  CoTryTask<void> writeECFragments(ExecutionContextWrapper &context,
                                   flat::ChainId chainId,
                                   ChunkId blobId,
                                   const BlobMeta &blobMeta,
                                   std::vector<std::pair<net::RDMABuf, ChecksumInfo>> fragments);

  CoTryTask<void> removeECFragments(ExecutionContextWrapper &context,
                                    flat::ChainId chainId,
                                    ChunkId blobId,
                                    const GcInfo &gcInfo);

  CoTryTask<void> removeECFragmentsIfUnneed(ExecutionContextWrapper &context,
                                            flat::ChainId chainId,
                                            ChunkId blobId,
                                            std::map<uint32_t, std::pair<flat::ChainId, ETag>> fragments);

  // Best-effort, batched-by-chain cleanup of EC fragments + GcChunks for a window of
  // blobs being removed. Leftovers are reclaimed by the GC scanner, so failures are
  // swallowed (a blob whose fragments are not confirmed gone keeps its GcChunk).
  CoTask<void> removeECBlobsBatched(ExecutionContextWrapper &context,
                                    flat::ChainId chainId,
                                    std::span<const ChunkId> blobIds,
                                    std::span<GcInfo> gcInfos);

  // `offset'/`extraFlags' support put semantics: the new DataChunk is written at `offset'
  // (the server zero-fills [0, offset) for a fresh insert) with rdmabuf as the payload.
  CoTask<IOResult> writeCRAndRemoveEC(ExecutionContextWrapper &context,
                                      flat::ChainId chainId,
                                      ChunkId blobId,
                                      size_t chunkSize,
                                      net::RDMABuf rdmabuf,
                                      ChecksumInfo checksum,
                                      const BlobMeta &blobMeta,
                                      uint32_t offset = 0,
                                      UpdateFlags extraFlags = UpdateFlags{});

  txn::TransactionOptions createOptions(ReadOptions readOptions) {
    auto opts = txn::TransactionOptions{};
    opts.retry() = readOptions.retry();
    opts.read() = readOptions;
    opts.write().debug() = readOptions.debug();
    opts.write().retry() = readOptions.retry();
    opts.write().set_enableChecksum(true);
    return opts;
  }

  txn::TransactionOptions createOptions(WriteOptions writeOptions) {
    auto opts = txn::TransactionOptions{};
    opts.retry() = writeOptions.retry();
    opts.read().debug() = writeOptions.debug();
    opts.read().retry() = writeOptions.retry();
    opts.read().set_enableChecksum(true);
    opts.write() = writeOptions;
    opts.write().set_enableChecksum(true);
    return opts;
  }

  txn::TransactionOptions createOptions(txn::TransactionOptions opts) {
    opts.read().set_enableChecksum(true);
    opts.write().set_enableChecksum(true);
    return opts;
  }

  template <typename Op, typename Result>
  using MemberFunc = CoTask<Result> (StorageClientBlobImpl::*)(ExecutionContextWrapper &, const Op &);

  template <typename Op>
  using CheckFunc = std::vector<Op *>(const std::vector<Op *> &);

  template <typename Op>
  void addMetrics(std::span<Op> ops, monitor::TagSet &requestTagSet, monitor::TagSet &userTagSet, auto startTime) {
    ops_per_user_call.addSample(ops.size(), requestTagSet);
    uint64_t bytes = 0;
    for (auto &op : ops) {
      bytes += op.dataLen();
      bytes_per_operation.addSample(op.dataLen());
    }
    bytes_per_user_call.addSample(bytes, requestTagSet);

    uint64_t totalResultBytes = 0;
    uint64_t totalBlobs = 0;
    auto errorCodeCount = std::unordered_map<status_code_t, uint32_t>{};
    uint32_t failed = 0;
    for (auto &op : ops) {
      totalResultBytes += op.resultLen();
      totalBlobs += op.numProcessedChunks();
      if (!op.status()) {
        failed += 1;
        errorCodeCount[op.statusCode()]++;
      }
    }
    Duration elapsedTime(hf3fs::SteadyClock::now() - startTime);
    double bytesPerSec = totalResultBytes * 1e6 / std::max(elapsedTime.asUs().count(), 1l);

    num_processed_blobs.addSample(totalBlobs, requestTagSet);
    num_processed_blobs_per_user.addSample(totalBlobs, userTagSet);
    request_bw.addSample(bytesPerSec, requestTagSet);
    data_payload_bytes.addSample(totalResultBytes, requestTagSet);
    data_payload_bytes_per_user.addSample(totalResultBytes, userTagSet);
    for (const auto &[error, count] : errorCodeCount) {
      num_error_codes.addSample(count, errorTagSet(requestTagSet, error));
      num_error_codes_per_user.addSample(count, errorTagSet(userTagSet, error));
    }

    num_failed_ops.addSample(failed, requestTagSet);
    num_failed_ops_per_user.addSample(failed, userTagSet);
    num_completed_ops.addSample(ops.size(), requestTagSet);
    num_completed_ops_per_user.addSample(ops.size(), userTagSet);
  }

  folly::Unexpected<Status> toTransactionError(const Status status, std::optional<MethodType> methodType) {
    auto msg = std::string();
    if (methodType) {
      msg = fmt::format("method: {}, msg: {}", magic_enum::enum_name(*methodType), status.message());
    } else {
      msg = status.message();
    }
    switch (status.code()) {
      case StorageClientCode::kChunkETagMismatch:
      case StorageClientCode::kChunkAlreadyExists:
        return makeError(StorageClientCode::kTxnWaitAndRetry, msg);
      case StorageClientCode::kChainUnavailable:
        if (methodType && (*methodType == MethodType::batchEncode || *methodType == MethodType::batchGC)) {
          return makeError(StorageClientCode::kTxnPermanentError, msg);
        }
      default:
        return makeError(status.code(), msg);
    }
  }

  // Run one transaction per op and wait for the whole batch. `func` is either a
  // MemberFunc<Op, Result> or any callable (ExecutionContextWrapper &, const Op &)
  // -> CoTask<Result>; it may consult ExecutionContextWrapper::iteration.
  template <typename Op, typename Func>
  CoTask<void> runTransactions(StorageClient::MethodType methodType,
                               const std::vector<Op *> &ops,
                               Func func,
                               const flat::UserInfo &userInfo,
                               const txn::TransactionOptions &txnOptions,
                               const monitor::TagSet &requestTagSet,
                               const monitor::TagSet &userTagSet) {
    // Shared by every transaction's context; runTransactions outlives batchTransaction.
    ChunkTagSets chunkTagSets{requestTagSet};
    std::vector<txn::Transaction> transactions;
    transactions.reserve(ops.size());
    for (auto op : ops) {
      transactions.push_back(txnClient_->createTransaction(
          [&,
           op,
           iter = 0,
           contextWrapper = ExecutionContextWrapper{*txnClient_, userInfo, txnOptions, requestTagSet, chunkTagSets}](
              txn::ExecutionContext &context,
              txn::Transaction &) mutable -> CoTryTask<Void> {
            contextWrapper.ctx = &context;
            contextWrapper.iteration = iter;
            if (iter == 1) {
              num_retried_ops.addSample(1, requestTagSet);
              num_retried_ops_per_user.addSample(1, userTagSet);
            }
            iter++;

            auto invokeFunc = [&]() {
              if constexpr (std::is_member_function_pointer_v<Func>) {
                return (this->*func)(contextWrapper, *op);
              } else {
                return func(contextWrapper, *op);
              }
            };
            auto result = co_await invokeFunc();
            setResultOfOp(op, std::move(result));
            if (op->status()) {
              co_return Void{};
            } else {
              co_return toTransactionError(op->status(), methodType);
            }
          }));
    }
    co_await txnClient_->batchTransaction({transactions.begin(), transactions.end()}, userInfo, txnOptions);
  }

  template <typename Op, typename Result, typename Options>
  CoTask<void> startTransactions(StorageClient::MethodType methodType,
                                 std::span<Op> ops,
                                 MemberFunc<Op, Result> func,
                                 const flat::UserInfo &userInfo,
                                 Options options,
                                 CheckFunc<Op> valid,
                                 std::vector<Op *> *failedIOs) {
    auto startTime = hf3fs::SteadyClock::now();
    auto requestTagSet = monitor::instanceTagSet(std::string{magic_enum::enum_name(methodType)});
    auto userTagSet = requestTagSet.newTagSet(monitor::TagKey::kUid, fmt::to_string(userInfo.uid));
    monitor::ScopedLatencyWriter overallLatency(overall_latency, requestTagSet);
    monitor::ScopedCounterWriter userCalls(concurrent_user_calls,
                                           atomic_concurrent_user_calls[static_cast<size_t>(methodType)].value,
                                           1,
                                           requestTagSet);
    num_running_ops.addSample(1, requestTagSet);
    SCOPE_EXIT { num_running_ops.addSample(-1, requestTagSet); };

    std::vector<Op *> ioPtrs = createVectorOfPtrsFromOps<Op>(ops);
    std::vector<Op *> failedIOVec;
    if (failedIOs == nullptr) failedIOs = &failedIOVec;

    auto validOps = valid(ioPtrs);
    XLOGF_IF(ERR,
             validOps.empty(),
             "Empty list of IOs: all the {} {} IOs are invalid",
             ops.size(),
             magic_enum::enum_name(methodType));

    auto txnOptions = createOptions(options);
    co_await runTransactions(methodType, validOps, func, userInfo, txnOptions, requestTagSet, userTagSet);

    addMetrics(ops, requestTagSet, userTagSet, startTime);
    collectFailedOps(ioPtrs, *failedIOs, methodType, userInfo);
    reportNumFailedOps(*failedIOs, methodType, userInfo);
  }

  // A real failure takes precedence over a kAbortedByBatch status (which only means
  // a sibling op in the same multiUpdate batch failed), so report it first.
  template <typename T>
  Result<Void> checkUpdateResults(const std::vector<T> &updates) {
    for (auto &update : updates) {
      auto status = update.status();
      if (!status && status.code() != StorageClientCode::kAbortedByBatch) {
        return makeError(status);
      }
    }
    for (auto &update : updates) {
      auto status = update.status();
      if (!status) {
        return makeError(status);
      }
    }
    return Void{};
  }

 private:
  RequestId nextRequestId() { return RequestId(nextRequestId_.fetch_add(1, std::memory_order_relaxed)); }

  auto nextRequestIdFunc() { return folly::partial(&StorageClientBlobImpl::nextRequestId, this); }

  struct [[nodiscard]] BlobLockGuard : folly::MoveOnly {
    StorageClientBlobImpl *client;
    size_t shard;
    ChunkId blobId;

    BlobLockGuard(StorageClientBlobImpl *client, size_t shard, ChunkId blobId)
        : client(client),
          shard(shard),
          blobId(std::move(blobId)) {}

    BlobLockGuard(BlobLockGuard &&o)
        : client(o.client),
          shard(o.shard),
          blobId(std::move(o.blobId)) {
      o.client = nullptr;
    }

    ~BlobLockGuard() {
      if (client) {
        client->blobLock_.withLockAt([&](auto &set) { set.erase(blobId); }, shard);
      }
    }
  };

  Result<BlobLockGuard> lockBlob(ChunkId blobId) {
    XLOGF_IF(FATAL, !isBlobId(blobId), "BUG");
    auto shard = blobLock_.position(blobId.data());
    auto succ = blobLock_.withLockAt([&blobId](auto &set) -> bool { return set.insert(blobId).second; }, shard);
    if (!succ) {
      return makeError(StorageClientCode::kTxnFastRetry);
    }
    return folly::makeExpected<Status>(BlobLockGuard{this, shard, std::move(blobId)});
  }

#define LOCK_BLOB(blobId)                                     \
  auto blobLockGuard = lockBlob(blobId);                      \
  if (!blobLockGuard) {                                       \
    num_lock_blob_failed.addSample(1, context.requestTagSet); \
    CO_RETURN_ERROR(blobLockGuard);                           \
  }

  std::unique_ptr<txn::StorageClientTxn> txnClient_;
  Shards<std::set<ChunkId>, 31> blobLock_;
  DmaPoolAllocator allocator_;

 public:
  struct CrEcMapping {
    struct MappingInfo {
      flat::ChainTableId ecTableId;
      flat::ChainTableVersion ecTableVersion;
      uint32_t ecChainStart;
      std::vector<flat::ChainId> chains;
      erasure_coding::EncodingArgs encodingArgs;
    };
    std::unordered_map<flat::CrEcMappingId, flat::CrEcMappingInfo> mappings;
    std::unordered_map<flat::ChainId, MappingInfo> chainsMapping;

    bool needUpdate(const std::shared_ptr<flat::RoutingInfo> routing) {
      if (routing->crEcMappings.size() != mappings.size()) {
        return true;
      }
      for (auto &[id, mapping] : routing->crEcMappings) {
        if (!mappings.contains(id) || mappings[id] != mapping) {
          return true;
        }
      }
      return false;
    }

    static Result<std::shared_ptr<CrEcMapping>> create(std::shared_ptr<const flat::RoutingInfo> routing) {
      std::unordered_map<flat::CrEcMappingId, flat::CrEcMappingInfo> mappings;
      std::unordered_map<flat::ChainId, MappingInfo> chainsMapping;
      for (auto &[id, mapping] : routing->crEcMappings) {
        mappings[id] = mapping;
        if (mapping.crChainTableVersion == flat::ChainTableVersion(0)) {
          XLOGF(DFATAL, "CR/EC mapping id {}, cr table version == 0", id);
          return makeError(StorageClientCode::kFoundBug, "invalid CR/EC mapping");
        }
        auto table = routing->getChainTable(mapping.crChainTableId, mapping.crChainTableVersion);
        if (!table) {
          XLOGF(DFATAL,
                "CR/EC mapping id {}, cr chain table {}@{} not found",
                id,
                mapping.crChainTableId,
                mapping.crChainTableVersion);
          return MAKE_ERROR_F(StorageClientCode::kRoutingError,
                              "CR/EC mapping id {}, cr chain table {}@{} not found",
                              id,
                              mapping.crChainTableId,
                              mapping.crChainTableVersion);
        }
        for (auto [crChainIdx, crChain] : folly::enumerate(table->chains)) {
          auto groupIdx = crChainIdx / mapping.crGroupSize;
          auto ecChainStart = mapping.getEcGroupSize() * groupIdx;
          auto ecChains = getECChains(*routing,
                                      mapping.ecChainTableId,
                                      mapping.ecChainTableVersion,
                                      ecChainStart,
                                      mapping.getEcGroupSize(),
                                      0 /* only get ec chains don't need shuffle */);
          if (!ecChains) {
            XLOGF(DFATAL,
                  "not valid map, id {}, cr table {} version {}, failed to get ec chains of {}, {}",
                  id,
                  mapping.ecChainTableId,
                  mapping.ecChainTableVersion,
                  crChain,
                  ecChains.error());
            RETURN_ERROR(ecChains);
          }
          auto &chains = *ecChains;
          if (chainsMapping.contains(crChain) && chainsMapping[crChain].chains != chains) {
            XLOGF(DFATAL,
                  "invalid mapping, chain {}, [{}] != {}",
                  crChain,
                  fmt::join(chainsMapping[crChain].chains.begin(), chainsMapping[crChain].chains.end(), ","),
                  fmt::join(chains.begin(), chains.end(), ","));
            return makeError(StorageClientCode::kFoundBug);
          }
          chainsMapping[crChain] = {mapping.ecChainTableId,
                                    mapping.ecChainTableVersion,
                                    (uint32_t)ecChainStart,
                                    chains,
                                    mapping.encodingArgs};
        }
      }
      return std::make_shared<CrEcMapping>(CrEcMapping{mappings, chainsMapping});
    }
  };

 private:
  void updateCrEcMapping(std::shared_ptr<const hf3fs::client::RoutingInfo> routing);

  folly::atomic_shared_ptr<CrEcMapping> crEcMapping_;

#ifndef NDEBUG
  folly::Executor::KeepAlive<> testExec_;
#endif
};

}  // namespace hf3fs::storage::client::blob