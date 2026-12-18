#pragma once

#include <cstdint>
#include <folly/Random.h>
#include <folly/concurrency/AtomicSharedPtr.h>
#include <folly/container/Enumerate.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/logging/xlog.h>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "client/kvcache/KvCacheBlobMeta.h"
#include "client/kvcache/KvCacheChainMapping.h"
#include "client/kvcache/KvCacheKey.h"
#include "client/kvcache/Metrics.h"
#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientTxn.h"
#include "client/storage/blob/ErasureCode.h"
#include "common/app/ClientId.h"
#include "common/net/ib/RDMABuf.h"
#include "common/serde/Serde.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Coroutine.h"
#include "common/utils/FaultInjection.h"
#include "common/utils/RandomUtils.h"
#include "common/utils/Result.h"
#include "common/utils/Shards.h"
#include "common/utils/Size.h"
#include "common/utils/StatusCode.h"
#include "common/utils/TokenBucketRateLimiter.h"
#include "common/utils/UtcTime.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/mgmtd/RoutingInfo.h"
#include "fbs/storage/Common.h"

namespace hf3fs::kvcache {

// Use the client-layer types (which extend the storage-layer types).
namespace txn = hf3fs::storage::client::txn;
using hf3fs::storage::ChainId;
using hf3fs::storage::ChecksumInfo;
using hf3fs::storage::ChecksumType;
using hf3fs::storage::ChunkId;
using hf3fs::storage::ChunkIdRange;
using hf3fs::storage::ChunkMeta;
using hf3fs::storage::ETag;
using hf3fs::storage::IOResult;
using hf3fs::storage::ListChunksResult;
using hf3fs::storage::ReadFlags;
using hf3fs::storage::TargetId;
using hf3fs::storage::UpdateFlags;
using hf3fs::storage::UpdateType;
using hf3fs::storage::client::IOBuffer;
using hf3fs::storage::client::isPermanentError;
using hf3fs::storage::client::ListChunksOp;
using hf3fs::storage::client::MultiReadIO;
using hf3fs::storage::client::ReadIO;
using hf3fs::storage::client::ReadOptions;
using hf3fs::storage::client::ReadQuorum;
using hf3fs::storage::client::StorageClient;
using hf3fs::storage::client::UpdateOp;

// ============================================================================
// Constants
// ============================================================================

/// Maximum GcChunk inline size. Previously ~60-80 bytes (implicitEtag + implicitStarted + timestamp).
/// With pendingGroups/removingGroups (each ~30-40 bytes per entry) the GcChunk can grow.
/// 4KB comfortably holds dozens of explicit groups.
static constexpr uint32_t kMaxGcChunkSize = 4096;
/// Default MetaChunk inline read size — the fallback for context.maxMetaChunkSize before a front-end
/// path overrides it with config.max_meta_chunk_size. GcChunk read sizing uses kMaxGcChunkSize, not this.
static constexpr uint32_t kMaxMetaChunkSize = 4096;

// ============================================================================
// Public data structures
// ============================================================================

/// Data to write for a blob — user provides the buffer.
/// buffer.ptr() points to the start of user data; buffer must be large enough
/// to hold data (dataLength bytes) plus any EC parity space.
struct KvBlobUpdate {
  KvBlobKey key;
  net::RDMABuf buffer;                 // RDMA buffer (user-provided, must hold data + parity)
  uint64_t dataLength = 0;             // Actual data length in bytes (starts at buffer.ptr())
  std::optional<KvBlobKey> parentKey;  // Optional parent key for tree structure (per-blob)
  TagsMap userAttrs;                   // User-defined attributes

  KvBlobUpdate() = default;
  KvBlobUpdate(KvBlobKey key,
               net::RDMABuf buffer,
               uint64_t dataLength,
               std::optional<KvBlobKey> parentKey = std::nullopt,
               TagsMap userAttrs = {})
      : key(std::move(key)),
        buffer(std::move(buffer)),
        dataLength(dataLength),
        parentKey(std::move(parentKey)),
        userAttrs(std::move(userAttrs)) {}

  /// Validate input consistency.
  Result<Void> validate() const {
    RETURN_ON_ERROR(key.validate());
    // A zero-length blob is stored as MetaChunk only (no DataChunk), so it needs no buffer at all.
    // For non-empty data the buffer must be present and large enough.
    if (dataLength > 0) {
      if (!buffer) {
        return makeError(StorageClientCode::kInvalidArg, "buffer is null");
      }
      if (dataLength > buffer.size()) {
        return makeError(StorageClientCode::kInvalidArg, "data length exceeds buffer size");
      }
    }
    if (parentKey) {
      RETURN_ON_ERROR(parentKey->validate());
      if (parentKey->root != key.root) {
        return makeError(StorageClientCode::kInvalidArg, "parentKey root mismatch");
      }
      if (key.depth == 0) {
        return makeError(StorageClientCode::kInvalidArg, "root node (depth=0) must not have parentKey");
      }
      if (parentKey->depth != key.depth - 1) {
        return makeError(StorageClientCode::kInvalidArg, "parentKey depth must be depth-1");
      }
    }
    return Void{};
  }
};

/// Successful result of reading a single blob.
/// Data is written to the beginning of the buffer provided in KvBlobReadReq.
struct KvBlobReadRsp {
  KvCacheBlobMeta meta;     // Blob metadata
  uint64_t dataLength = 0;  // Actual data length (data starts at buffer.ptr())
};

/// Read request for a single blob — user provides the buffer for data output.
/// Data will be written starting at buffer.ptr().
struct KvBlobReadReq {
  KvBlobKey key;
  net::RDMABuf buffer;  // RDMA buffer (user-provided, data will be read into buffer.ptr())

  KvBlobReadReq() = default;
  KvBlobReadReq(KvBlobKey key, net::RDMABuf buffer)
      : key(std::move(key)),
        buffer(std::move(buffer)) {}

  /// Validate input consistency.
  ///
  /// NOTE: The buffer is deliberately NOT validated here. A zero-length blob has no DataChunk and is
  /// read with no buffer at all, and for non-empty blobs the required size depends on meta.length,
  /// which is only known after the MetaChunk is read. readImpl enforces the size against meta.length.
  Result<Void> validate() const {
    RETURN_ON_ERROR(key.validate());
    return Void{};
  }
};

/// Internal data structures — not part of the public API.
namespace detail {

/// Classification of a single EC fragment read result.
enum class ECFragmentReadStatus : uint8_t {
  kNotRead,            // Not read (chain unavailable, not selected)
  kSuccess,            // Read ok, etag matches expected
  kDefinitiveFailure,  // Etag mismatch or kChunkNotFound — definitive, triggers reconstruct
  kTransientError,     // Timeout / server error — unknown state, don't trigger reconstruct
};

/// Per-fragment state collected during EC read, used by reconstructOnRead and cleanupUnrecoverableBlob.
struct ECFragmentState {
  ETag currentEtag;  // Actual etag read (empty if missing/not-read)
  ECFragmentReadStatus status = ECFragmentReadStatus::kNotRead;
  std::optional<ChecksumInfo> ioChecksum;  // IO-returned checksum (set when kSuccess)
};

/// Zero-copy view over an EC group's k+m chains. The chains form a contiguous slice
/// [ecChainStart, ecChainStart+k+m) of the EC chain table; `rotateBy` (= ecOffset) applies
/// the per-blob ring rotation on indexing so callers can index directly (fragment i → [i]).
/// Holds the RoutingInfo shared_ptr that backs `slice` to keep it alive across co_awaits.
struct ECChainsView {
  std::shared_ptr<const flat::RoutingInfo> routing;
  std::span<const flat::ChainId> slice;
  uint8_t rotateBy = 0;

  flat::ChainId operator[](size_t idx) const { return slice[(idx + rotateBy) % slice.size()]; }
  size_t size() const { return slice.size(); }
  bool empty() const { return slice.empty(); }
  // Membership is order-independent, so the un-rotated slice is searched directly.
  bool contains(flat::ChainId id) const { return std::find(slice.begin(), slice.end(), id) != slice.end(); }
};

/// A fully-resolved EC group selected for reading a single blob. Chains are exposed
/// pre-rotated by ecOffset (via ECChainsView) so direct indexing is safe without knowing the offset.
/// Produced by KvCacheClient::resolveEcGroup from a KvCacheEcGroup (implicit or per-blob).
/// Resolved EC group: k+m chains + the KvCacheEcGroup that produced them.
struct ResolvedEcGroup {
  ECChainsView chains;   // k+m chains, pre-rotated (zero-copy view into the chain table)
  KvCacheEcGroup group;  // always populated (synthesized for implicit, allocated for per-blob)

  flat::ChainId operator[](size_t idx) const { return chains[idx]; }
  size_t size() const { return chains.size(); }
  EncodingArgs encodingArgs() const { return group.encodingArgs(); }
};

/// Bitmask indicating which chunks were requested in readCR().
/// Distinguishes "not requested" (bit unset) from "requested but not found" (bit set, field is nullopt).
enum KvCRReadMask : uint8_t {
  kReadMeta = 1 << 0,
  kReadData = 1 << 1,
  kReadGc = 1 << 2,
};

/// Internal result of a CR read (MetaChunk + DataChunk + optional GcChunk).
/// std::nullopt means the chunk was requested but not found on storage.
/// If the corresponding bit in readMask is not set, the field was not requested.
struct KvCRReadResult {
  uint8_t readMask = 0;
  std::optional<IOResult> dataResult;
  std::optional<KvCacheBlobMeta> meta;
  std::optional<KvCacheGcInfo> gcInfo;
};

/// The EC write decision for a single blob, fixed on the first attempt and reused on
/// every retry. usePerBlob and the chosen group are random on first compute, so they MUST
/// persist across retries (same reason as ecOffsetSeed) — otherwise a retry would write to
/// a different group/chains and orphan the previous attempt's fragments. Chains are NOT
/// cached (recomputed from `group` each attempt, since routing may refresh).
struct EcWriteDecision {
  bool usePerBlob;
  KvCacheEcGroup group;
};

/// Per-blob write context, persisted across transaction retries.
/// Groups etag, ecOffsetSeed, data checksum, and the EC write decision so that all remain
/// stable when the transaction framework retries writeImpl.
struct BlobWriteCtx {
  ETag etag;
  uint32_t ecOffsetSeed;
  std::optional<ChecksumInfo> dataChecksum;
  std::optional<EcWriteDecision> ecDecision;

  const ChecksumInfo &ensureChecksum(const uint8_t *data, uint64_t length) {
    if (!dataChecksum) {
      dataChecksum = ChecksumInfo::create(ChecksumType::CRC32C, data, length);
    }
    return *dataChecksum;
  }
};

}  // namespace detail

/// Response for a single blob write.
struct KvWriteRsp {
  /// The blob metadata after writing.
  /// NOTE: createTime, accessTimestamp, accessCount are NOT populated —
  /// storage only returns these fields on read, not on write.
  KvCacheBlobMeta meta;

  /// If an existing blob was overwritten, this contains the old blob's metadata.
  /// Populated from readCR before overwrite, so all fields (including createTime etc.) are available.
  /// std::nullopt if this was a fresh write (no prior blob existed).
  std::optional<KvCacheBlobMeta> overwrittenMeta;
};

/// Response for a single blob remove.
struct KvRemoveRsp {
  /// If a blob was actually removed, this contains its metadata.
  /// std::nullopt if the blob didn't exist (force remove is idempotent).
  std::optional<KvCacheBlobMeta> removedMeta;

  /// If GC was performed (EC fragment cleanup), this contains the GC info.
  /// Includes cases: EC blob removal, EC→CR overwrite cleanup, stale GcChunk cleanup.
  std::optional<KvCacheGcInfo> gcInfo;
};

/// Response for a single blob migrate (converges a blob to its configured EC layout — implicit or
/// per-blob — as decided by the same deterministic gate the write path uses).
struct KvMigrateRsp {
  enum class Outcome {
    kMigrated,             // fragments relocated, meta committed to the target group/layout
    kSkippedNotEc,         // blob missing or not EC — nothing to migrate
    kSkippedActiveWriter,  // a GcChunk is present (writer active or cleanup pending) — retry later
    kSkippedIdentical,     // current chains == expected target chains — already on the right group
    kSkippedOverlap,       // expected target chains overlap current chains — can't relocate, skipped
  };
  Outcome outcome = Outcome::kSkippedNotEc;
  std::optional<KvCacheBlobMeta> meta;  // new meta when outcome == kMigrated
};

/// Migrate request for a single blob — caller provides the scratch buffer.
/// migrate does NOT allocate internally: this one buffer is used for BOTH the EC read of the current
/// fragments AND the in-place re-encode into the target layout (readEC decodes the data contiguously
/// at buffer.ptr(), then ecEncode re-encodes from those same front bytes — no copy). It must therefore
/// be large enough for the larger of the two layouts: max(oldFragmentLen*(oldK+oldM),
/// newFragmentLen*(newK+newM)). Since those sizes depend on the blob's length and both EC groups
/// (known only after reading meta), size the buffer for the worst case you intend to migrate; migrate
/// returns kInvalidArg for any key whose buffer is too small.
struct KvBlobMigrateReq {
  KvBlobKey key;
  net::RDMABuf buffer;  // RDMA buffer (user-provided, used for read + in-place re-encode)

  KvBlobMigrateReq() = default;
  KvBlobMigrateReq(KvBlobKey key, net::RDMABuf buffer)
      : key(std::move(key)),
        buffer(std::move(buffer)) {}
};

/// Blob information — key + metadata. Returned by listBlobs, accepted by conditional remove.
struct KvBlobInfo {
  KvBlobKey key;
  KvCacheBlobMeta meta;
  std::optional<flat::ChainId> chainId =
      std::nullopt;  // If set, removeCond uses this chain directly (e.g. from listBlobs).

  Result<Void> validate() const { return key.validate(); }
};

/// Opaque pagination cursor for listBlobs.
/// Pass std::nullopt on first call to scan from the end; pass the returned cursor to continue.
struct ListCursor {
  ChunkId chunkIdEnd;      // Internal: exclusive upper bound, or next unread ID when inclusive is true.
  bool inclusive = false;  // Used by unknown-table scans to resume in storage's native key order.
};

/// Opaque pagination cursor for scanAndGC.
/// Pass std::nullopt on first call to scan from the end; pass the returned cursor to continue.
struct GcScanCursor {
  ChunkId chunkIdEnd;      // Internal: exclusive upper bound, or next unread ID when inclusive is true.
  bool inclusive = false;  // Used by unknown-table scans to resume in storage's native key order.
};

/// Result of a single scanAndGC call.
struct GcScanResult {
  uint32_t processed = 0;  // GcChunks fully cleaned (fragments removed + GcChunk deleted).
  uint32_t skipped = 0;    // GcChunks skipped (started=false, writer still within gc_mark_started_after).
  uint32_t failed = 0;     // GcChunks where cleanup failed (IO error or preempted by concurrent writer).

  std::optional<GcScanCursor> nextCursor;  // Non-null if more GcChunks may exist on this chain.
};

/// Result of listing blobs on a chain.
/// blobs can be passed directly to remove(span<KvBlobRemove>) for conditional delete.
struct KvBlobList {
  std::vector<KvBlobInfo> blobs;
  std::optional<ListCursor> nextCursor;  // Set if more blobs exist; pass to next listBlobs call.
};

/// A blob discovered outside the configured table names.
struct KvUnknownTableBlobInfo {
  std::string tableName;
  KvBlobInfo blob;
};

struct KvUnknownTableBlobList {
  std::vector<KvUnknownTableBlobInfo> blobs;
  std::optional<ListCursor> nextCursor;
};

/// Result of inspecting a single blob — shows all chunk-level detail.
struct KvBlobInspectResult {
  std::optional<KvCacheBlobMeta> meta;  // MetaChunk (nullopt = blob not found)
  std::optional<IOResult> dataResult;   // DataChunk (CR only)
  std::optional<KvCacheGcInfo> gcInfo;  // GcChunk
  flat::ChainId crChainId;              // CR chain

  struct ECFragmentStatus {
    flat::ChainId chainId;
    bool exists = false;
    ETag etag;
    bool etagMatches = false;  // etag == meta.etag
  };
  std::vector<ECFragmentStatus> ecFragments;  // Populated when includeECFragments=true
};

// ============================================================================
// ExecutionContextWrapper — adapted for KvChunkType
// Ref: blob::ExecutionContextWrapper in blob/StorageClientBlobImpl.h
// ============================================================================

struct ResolvedTableConfig;

/// Wrapper around txn::ExecutionContext providing KvCache-specific helpers.
/// Key difference from blob::ExecutionContextWrapper: createWriteUpdate() allows
/// CAS on EC fragments (removes the assertion that forbids expectedTag on ECFragmentChunk).
struct KvExecutionContextWrapper {
  txn::StorageClientTxn &client;
  txn::ExecutionContext *ctx;
  const flat::UserInfo &userInfo;
  const txn::TransactionOptions &options;
  /// Resolved table config for this operation's batch. Bound at construction by
  /// startTransactions — avoids threading `config` through every impl method.
  const ResolvedTableConfig &config;

  uint64_t randomSeed = folly::Random::rand64();
  uint32_t maxMetaChunkSize = kMaxMetaChunkSize;
  /// Pre-built IO tag cache — avoids dynamic TagSet construction per IO step.
  /// Also holds opTagSet {instance=<api>, uid=<table>} for Layer 2/3 metrics.
  const IOTagCache &ioTagCache;
  /// CR chains resolved at operation entry from routing info — avoids repeated
  /// getCurrentRoutingInfo() + getChainTable() calls. Set by the entry point.
  const std::vector<flat::ChainId> *crChains{nullptr};
  /// Accumulated chunk-level IO metrics — flushed once at end of transaction.
  ChunkIOAccumulator chunkIO;

  /// Absolute deadline for the current read operation (steady clock).
  /// Set by read() before calling readImpl(). std::nullopt = no deadline.
  std::optional<RelativeTime> readDeadline;

  /// Check whether enough time remains to attempt a side-effect write.
  /// Returns true (always attempt) when no deadline is set or skipThreshold is zero.
  bool shouldAttemptSideEffect(Duration skipThreshold) const {
    if (!readDeadline || skipThreshold == Duration::zero()) return true;
    return RelativeTime::now() + skipThreshold <= *readDeadline;
  }

  KvExecutionContextWrapper(txn::StorageClientTxn &client,
                            const flat::UserInfo &userInfo,
                            const txn::TransactionOptions &options,
                            const ResolvedTableConfig &config,
                            const IOTagCache &ioTagCache)
      : client(client),
        ctx(nullptr),
        userInfo(userInfo),
        options(options),
        config(config),
        ioTagCache(ioTagCache) {}

  /// Create a whole-chunk read for the given KvChunkType.
  ReadIO createGet(const ChainId &chainId,
                   const ChunkId &blobId,
                   KvChunkType chunkType,
                   uint32_t length,
                   uint8_t *data,
                   IOBuffer *buffer,
                   ReadFlags readFlags = ReadFlags{}) {
    return createGet(chainId, getKvChunkId(blobId, chunkType), length, data, buffer, readFlags);
  }

  /// Create a whole-chunk read with a pre-computed ChunkId (avoids redundant getKvChunkId calls in loops).
  ReadIO createGet(const ChainId &chainId,
                   const ChunkId &chunkId,
                   uint32_t length,
                   uint8_t *data,
                   IOBuffer *buffer,
                   ReadFlags readFlags = ReadFlags{}) {
    auto io = client.createReadIO(chainId, chunkId, 0, length, data, buffer);
    io.readFlags = readFlags;
    return io;
  }

  /// Create a whole-chunk put for KvDataChunk or KvECFragmentChunk.
  /// Unlike blob's version, this ALLOWS CAS (non-empty expectedTag) on KvECFragmentChunk.
  /// NOTE: KvCache semantics require whole-chunk put (not partial update). The storage
  /// layer currently does not expose a put-only API, so we use createWriteUpdate with offset=0.
  UpdateOp createPut(const ChainId &chainId,
                     const ChunkId &blobId,
                     KvChunkType chunkType,
                     uint32_t length,
                     uint32_t chunkSize,
                     uint8_t *data,
                     IOBuffer *buffer,
                     UpdateFlags flags,
                     const ETag &expectedTag,
                     const ETag &desiredTag,
                     std::optional<ChecksumInfo> checksum) {
    // NOTE: No assertion forbidding expectedTag on KvECFragmentChunk — this is
    // intentional for KvCache's EC overwrite support (CAS on fragments).
    bool validBlobId = isKvBlobId(blobId);
    bool validChunkType = (chunkType == KvDataChunk || chunkType == KvECFragmentChunk);
    XLOGF_IF(FATAL,
             !validBlobId || !validChunkType || desiredTag.empty(),
             "BUG, chunkType={} flags={} expectedTag={} desiredTag={}",
             (int)chunkType,
             (int)flags,
             expectedTag,
             desiredTag);
    // EC fragments must have concurrency control: either CAS (non-empty expectedTag) or FailIfExists.
    // Only DataChunk allows unconditional write (concurrency is guarded by MetaChunk in the same batch).
    XLOGF_IF(FATAL,
             chunkType != KvDataChunk && expectedTag.empty() && !(flags & UpdateFlags::FailIfExists),
             "BUG: EC fragment write without expectedTag or FailIfExists, chunkType={} flags={}",
             (int)chunkType,
             (int)flags);
    XLOGF_IF(FATAL, data == nullptr && length != 0, "BUG: data is nullptr but length={}", length);

    return createPut(chainId,
                     getKvChunkId(blobId, chunkType),
                     length,
                     chunkSize,
                     data,
                     buffer,
                     flags,
                     expectedTag,
                     desiredTag,
                     checksum);
  }

  /// Create a whole-chunk put with a pre-computed ChunkId (avoids redundant getKvChunkId calls in loops).
  UpdateOp createPut(const ChainId &chainId,
                     const ChunkId &chunkId,
                     uint32_t length,
                     uint32_t chunkSize,
                     uint8_t *data,
                     IOBuffer *buffer,
                     UpdateFlags flags,
                     const ETag &expectedTag,
                     const ETag &desiredTag,
                     std::optional<ChecksumInfo> checksum) {
    auto prefix = chunkId.data().empty() ? 0 : static_cast<uint8_t>(chunkId.data()[0]);
    XLOGF_IF(FATAL,
             prefix != KvDataChunk && prefix != KvECFragmentChunk,
             "BUG: createPut with invalid kvcache chunkId prefix: 0x{:02x}",
             prefix);
    static uint8_t dummy = 0;
    auto actualData = (length == 0 && !data) ? &dummy : data;
    auto actualBuf = (length == 0 && !data) ? nullptr : buffer;

    return client.createWriteUpdate(
        chainId,
        chunkId,
        0,
        length,
        chunkSize,
        actualData,
        actualBuf,
        flags | UpdateFlags::FromBlobClient | UpdateFlags::PutChunk | UpdateFlags::ExactChunkSize,
        expectedTag,
        desiredTag,
        checksum);
  }

  /// Create an inline write for KvMetaChunk or KvGcChunk (serialized struct data).
  /// Returns error if the serialized data exceeds maxChunkSize.
  template <typename T>
  Result<UpdateOp> createInlineWrite(flat::ChainId chainId,
                                     const ChunkId &blobId,
                                     KvChunkType chunkType,
                                     const T &obj,
                                     UpdateFlags flags,
                                     ETag expectedTag,
                                     ETag desiredTag) {
    bool validChunkType = (chunkType == KvChunkType::KvMetaChunk || chunkType == KvChunkType::KvGcChunk);
    bool isCreate = !!(flags & UpdateFlags::FailIfExists);
    bool hasExpectedTag = !expectedTag.empty();
    // Either creating (FailIfExists, no expectedTag) or updating (CAS with expectedTag).
    bool validEtags = (isCreate && !hasExpectedTag) || (!isCreate && hasExpectedTag);
    XLOGF_IF(FATAL,
             !validChunkType || !validEtags || expectedTag == desiredTag || desiredTag.empty(),
             "BUG, chunkType={} flags={} expectedTag={} desiredTag={}",
             (int)chunkType,
             (int)flags,
             expectedTag,
             desiredTag);

    auto buf = serde::serializeBytes(obj);
    auto bytes = std::vector<uint8_t>(buf.data(), buf.data() + buf.size());
    auto checksum = ChecksumInfo::create(ChecksumType::CRC32C, bytes.data(), bytes.size());
    auto chunkSize = (chunkType == KvChunkType::KvGcChunk) ? kMaxGcChunkSize : maxMetaChunkSize;
    if (chunkType == KvChunkType::KvMetaChunk) {
      meta_size.addSample(bytes.size(), ioTagCache.opTagSet);
    }
    if (bytes.size() > chunkSize) {
      return MAKE_ERROR_F(StorageClientCode::kInvalidArg,
                          "serialized chunkType={} ({} bytes) exceeds maxChunkSize ({})",
                          (int)chunkType,
                          bytes.size(),
                          chunkSize);
    }
    auto update = client.createWriteUpdate(chainId,
                                           getKvChunkId(blobId, chunkType),
                                           0,
                                           bytes.size(),
                                           chunkSize,
                                           bytes.data(),
                                           nullptr,
                                           flags | UpdateFlags::FromBlobClient | UpdateFlags::InlineChunk,
                                           expectedTag,
                                           desiredTag,
                                           checksum);
    update.tempbuf = std::move(bytes);
    return update;
  }

  /// Create a remove update for any KvChunkType.
  /// @param maxAccessTimestamp  When non-zero, the server rejects the remove if the chunk's
  ///   access_timestamp exceeds this bound (returns kChunkETagMismatch). Used by conditional
  ///   delete to skip blobs that have been accessed since the caller's snapshot.
  UpdateOp createRemoveUpdate(const ChainId &chainId,
                              const ChunkId &blobId,
                              KvChunkType chunkType,
                              const ETag &expectedTag,
                              uint64_t maxAccessTimestamp = 0) {
    // KvDataChunk removal does not require expectedTag (unconditional delete);
    // all other chunk types require CAS via expectedTag.
    bool needExpectedTag = (chunkType != KvDataChunk);
    XLOGF_IF(FATAL,
             !isKvBlobId(blobId) || (needExpectedTag && expectedTag.empty()),
             "BUG, blobId={} chunkType={} expectedTag={}",
             blobId,
             (int)chunkType,
             expectedTag);
    return createRemoveUpdate(chainId, getKvChunkId(blobId, chunkType), expectedTag, maxAccessTimestamp);
  }

  /// Create a remove update with a pre-computed ChunkId (avoids redundant getKvChunkId calls in loops).
  UpdateOp createRemoveUpdate(const ChainId &chainId,
                              const ChunkId &chunkId,
                              const ETag &expectedTag,
                              uint64_t maxAccessTimestamp = 0) {
    auto prefix = chunkId.data().empty() ? 0 : static_cast<uint8_t>(chunkId.data()[0]);
    XLOGF_IF(FATAL,
             prefix < KvDataChunk || prefix > KvECFragmentChunk,
             "BUG: createRemoveUpdate with invalid kvcache chunkId prefix: 0x{:02x}",
             prefix);
    return client.createRemoveUpdate(chainId, chunkId, UpdateFlags::FromBlobClient, expectedTag, maxAccessTimestamp);
  }

  /// Assert that a chunk does not exist (for transaction conflict detection).
  /// If the chunk exists, the batch returns kChunkAlreadyExists.
  /// Mirrors blob client's createCheckNotExists().
  UpdateOp createCheckNotExists(const ChainId &chainId, const ChunkId &blobId, KvChunkType chunkType) {
    XLOGF_IF(FATAL, chunkType == KvDataChunk, "BUG: checkNotExists on DataChunk");
    return client.createRemoveUpdate(chainId,
                                     getKvChunkId(blobId, chunkType),
                                     UpdateFlags::FromBlobClient | UpdateFlags::FailIfExists,
                                     "");
  }

  /// Batch read — with fault injection support (mirrors blob client).
  CoTask<void> multiRead(std::span<ReadIO> readIOs,
                         bool failFastIfChainUnavailable,
                         const IOStepTag &step,
                         storage::client::TargetSelectionMode tsMode = storage::client::TargetSelectionMode::Default) {
    return multiReadWithInject(readIOs, failFastIfChainUnavailable, step, FAULT_INJECTION(), tsMode);
  }

  CoTask<void> multiReadWithInject(
      std::span<ReadIO> readIOs,
      bool failFastIfChainUnavailable,
      const IOStepTag &step,
      bool inject,
      storage::client::TargetSelectionMode tsMode = storage::client::TargetSelectionMode::Default) {
    if (!readIOs.empty()) {
      monitor::ScopedLatencyWriter lat(io_latency, step.tagSet);
      io_num_ops.addSample(readIOs.size(), step.tagSet);
      if (inject) {
        for (auto &read : readIOs) {
          read.callerInfo = step.callerInfo;
          read.result =
              makeError(hf3fs::RandomUtils::randomSelect(
                            std::vector<status_code_t>{StorageClientCode::kTimeout, StorageClientCode::kServerError}),
                        "fault injection");
        }
      } else {
        co_await ctx->multiRead(readIOs, failFastIfChainUnavailable, step.callerInfo, nullptr, tsMode);
      }
      checkReadResult(readIOs);
    }
  }

  /// Execute each read independently in parallel (not atomically batched).
  /// Used for EC fragment reads where each fragment is on a different chain.
  /// Factor = batch size so that per-IO injection probability is reduced proportionally.
  CoTask<void> batchRead(std::span<ReadIO> readIOs,
                         bool failFastIfChainUnavailable,
                         const IOStepTag &step,
                         bool failFastIfBandwidthThrottled = false) {
    if (readIOs.empty()) co_return;
    monitor::ScopedLatencyWriter lat(io_latency, step.tagSet);
    io_num_ops.addSample(readIOs.size(), step.tagSet);
    for (auto &read : readIOs) {
      read.failFastIfBandwidthThrottled = failFastIfBandwidthThrottled;
    }
    FAULT_INJECTION_SET_FACTOR(readIOs.size());
    if (FAULT_INJECTION()) {
      for (auto &read : readIOs) {
        read.callerInfo = step.callerInfo;
        read.result =
            makeError(hf3fs::RandomUtils::randomSelect(
                          std::vector<status_code_t>{StorageClientCode::kTimeout, StorageClientCode::kServerError}),
                      "fault injection");
      }
    } else {
      co_await ctx->batchRead(readIOs, failFastIfChainUnavailable, step.callerInfo);
    }
    checkReadResult(readIOs);
  }

  /// Batch update — with fault injection support (mirrors blob client).
  CoTask<void> multiUpdate(std::span<UpdateOp> updateOps, bool failFastIfChainUnavailable, const IOStepTag &step) {
    return multiUpdateWithInject(updateOps, failFastIfChainUnavailable, step, FAULT_INJECTION());
  }

  CoTask<void> multiUpdateWithInject(std::span<UpdateOp> updateOps,
                                     bool failFastIfChainUnavailable,
                                     const IOStepTag &step,
                                     bool inject) {
    if (!updateOps.empty()) {
      monitor::ScopedLatencyWriter lat(io_latency, step.tagSet);
      io_num_ops.addSample(updateOps.size(), step.tagSet);
      auto doInject = [&]() {
        for (auto &update : updateOps) {
          update.callerInfo = step.callerInfo;
          update.result = makeError(
              hf3fs::RandomUtils::randomSelect(
                  std::vector<status_code_t>{StorageClientCode::kTimeout, StorageClientCode::kAbortedByBatch}),
              "fault injection");
        }
      };
      auto doResetResults = [&]() {
        for (auto &update : updateOps) {
          update.resetResult();
        }
      };
      if (!inject) {
        co_await ctx->multiUpdate(updateOps, failFastIfChainUnavailable, step.callerInfo);
      } else {
        // Three equally-likely fault injection modes:
        //   0 — error only (skip actual call)
        //   1 — real call, then overwrite results with error
        //   2 — real call executed twice (duplicate delivery)
        switch (folly::Random::rand32(3)) {
          case 0:
            doInject();
            break;
          case 1:
            co_await ctx->multiUpdate(updateOps, failFastIfChainUnavailable, step.callerInfo);
            doInject();
            break;
          default:  // case 2
            co_await ctx->multiUpdate(updateOps, failFastIfChainUnavailable, step.callerInfo);
            doResetResults();
            co_await ctx->multiUpdate(updateOps, failFastIfChainUnavailable, step.callerInfo);
            break;
        }
      }
      checkUpdateResult(updateOps);
    }
  }

  /// Execute each update independently in parallel (not atomically batched).
  /// Used for EC fragment writes where each fragment goes to a different chain.
  /// Factor = batch size so that per-IO injection probability is reduced proportionally.
  CoTask<void> batchUpdate(std::span<UpdateOp> updateOps, bool failFastIfChainUnavailable, const IOStepTag &step) {
    if (updateOps.empty()) co_return;
    monitor::ScopedLatencyWriter lat(io_latency, step.tagSet);
    io_num_ops.addSample(updateOps.size(), step.tagSet);
    FAULT_INJECTION_SET_FACTOR(updateOps.size());
    if (FAULT_INJECTION()) {
      if (folly::Random::oneIn(2)) {
        // Error only (skip actual call).
        for (auto &update : updateOps) {
          update.callerInfo = step.callerInfo;
          update.result = makeError(
              hf3fs::RandomUtils::randomSelect(
                  std::vector<status_code_t>{StorageClientCode::kTimeout, StorageClientCode::kAbortedByBatch}),
              "fault injection");
        }
      } else {
        // Execute twice (duplicate delivery).
        co_await ctx->batchUpdate(updateOps, failFastIfChainUnavailable, step.callerInfo);
        for (auto &update : updateOps) {
          update.resetResult();
        }
        co_await ctx->batchUpdate(updateOps, failFastIfChainUnavailable, step.callerInfo);
      }
    } else {
      co_await ctx->batchUpdate(updateOps, failFastIfChainUnavailable, step.callerInfo);
    }
    checkUpdateResult(updateOps);
  }

  /// Sanity-check update results and record chunk-level IO metrics (Layer 4b).
  /// Success-path metrics are accumulated in chunkIO and flushed at transaction end.
  void checkUpdateResult(std::span<UpdateOp> updateOps) {
    for (auto &update : updateOps) {
      if (update.result.lengthInfo) {
        XLOGF_IF(FATAL,
                 update.updateType != UpdateType::REMOVE && update.result.etag.empty(),
                 "ETag is empty after successful update, updateType={}",
                 (int)update.updateType);
        auto type = kvChunkMetricType(update.chunkId);
        int64_t bytes = (update.updateType != UpdateType::REMOVE) ? *update.result.lengthInfo : 0;
        chunkIO.addWrite(type, 1, bytes);
      } else {
        switch (update.result.lengthInfo.error().code()) {
          case StorageClientCode::kChunkNotFound:
            XLOGF_IF(FATAL, !update.result.etag.empty(), "kUpdateChunkNotFound but ETag is not empty");
            XLOGF_IF(FATAL,
                     update.flags & UpdateFlags::TagMatchOrCreate,
                     "BUG: TagMatchOrCreate was set but storage returned ChunkNotFound");
            update.result.lengthInfo = makeError(StorageClientCode::kUpdateChunkNotFound);
            break;
          case StorageClientCode::kChunkAlreadyExists:
            XLOGF_IF(FATAL, update.result.etag.empty(), "kChunkAlreadyExists but ETag is empty");
            break;
          case StorageClientCode::kChunkETagMismatch:
            XLOGF_IF(FATAL,
                     update.flags & UpdateFlags::FailIfExists,
                     "FailIfExists but get ChunkETagMismatch instead of ChunkAlreadyExists");
            XLOGF_IF(FATAL, update.result.etag.empty(), "ChunkETagMismatch but ETag is empty");
            break;
        }
        const auto &chunkTag = ioTagCache.chunkTag(kvChunkMetricType(update.chunkId));
        io_write_failed.addSample(1, errorTagSet(chunkTag, update.statusCode()));
      }
    }
  }

  /// Sanity-check read results and record chunk-level IO metrics (Layer 4b).
  /// Success-path metrics are accumulated in chunkIO and flushed at transaction end.
  void checkReadResult(std::span<ReadIO> readIOs) {
    for (auto &read : readIOs) {
      if (read.result.lengthInfo) {
        XLOGF_IF(FATAL, read.result.etag.empty(), "ETag is empty after successful read, {}", read.result);
        chunkIO.addRead(kvChunkMetricType(read.chunkId), 1, *read.result.lengthInfo);
      } else {
        const auto &chunkTag = ioTagCache.chunkTag(kvChunkMetricType(read.chunkId));
        io_read_failed.addSample(1, errorTagSet(chunkTag, read.statusCode()));
      }
    }
  }

  /// List chunks on a chain.
  ListChunksOp createListChunksOp(ChainId chainId,
                                  const ChunkId &chunkIdBegin,
                                  const ChunkId &chunkIdEnd,
                                  uint32_t maxNumChunkIdsToProcess) {
    return client.createListChunksOp(chainId, chunkIdBegin, chunkIdEnd, maxNumChunkIdsToProcess);
  }

  /// List chunks. Uses wait() internally — must not overlap with other IO operations.
  /// With fault injection support (mirrors blob client).
  CoTask<void> listChunks(std::span<ListChunksOp> ops) {
    if (!ops.empty()) {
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
    }
  }

  /// Wait for an externally-created coroutine to complete within the current
  /// transaction context.
  ///
  /// IMPORTANT constraints:
  /// - wait() submits the pending IO batch and then suspends until `task` completes.
  ///   Therefore it MUST NOT be called concurrently with another wait() or any
  ///   other IO operation (multiRead/multiUpdate/batchRead/...) — doing so
  ///   would corrupt the IO batch.
  /// - Callers must ensure that all prior IO operations have completed before
  ///   calling wait(), and must not issue new IOs until wait() returns.
  template <typename T>
  CoTask<T> wait(CoTask<T> task) {
    return ctx->wait(std::move(task));
  }
};

// ============================================================================
// Per-table config — data layout fields are mandatory; hot-updatable fields
// are optional and fall back to KvCacheClientConfig defaults.
// Keep configuration changes in sync with kvcache_client_config.toml.example.
// ============================================================================

// ----------------------------------------------------------------------------
// Optional per-table EC group allocator. For selected keys, writeEC allocates a group from the
// configured EC chain table and records it in meta.ec_groups. Other keys use implicit CrEcMapping
// with empty meta.ec_groups. Disabling the allocator or setting key_ratio to zero preserves legacy placement.
// Keep configuration changes in sync with kvcache_client_config.toml.example.
// ----------------------------------------------------------------------------
class PerBlobEcGroupConfig : public ConfigBase<PerBlobEcGroupConfig> {
 public:
  // When disabled, all writes to this table use implicit placement.
  CONFIG_HOT_UPDATED_ITEM(enabled, false);
  // First filter: fraction of eligible roots in [0.0, 1.0]. The default 1.0 accepts all roots.
  // Below 1.0, hash(root) < root_ratio selects an entire tree for the second filter.
  CONFIG_HOT_UPDATED_ITEM(root_ratio, 1.0, [](auto v) { return v >= 0.0 && v <= 1.0; });
  // Second filter: select per-blob placement when hash(physicalKey) falls in [0, key_ratio).
  // The ratio ranges from 0.0 to 1.0. Other keys use implicit placement.
  CONFIG_HOT_UPDATED_ITEM(key_ratio, 0.0, [](auto v) { return v >= 0.0 && v <= 1.0; });
  // Hot updates to the EC chain table affect only new writes. Reads resolve encoding parameters
  // from meta.ec_groups recorded at write time, independently of the current configuration.
  CONFIG_HOT_UPDATED_ITEM(chain_table_id, flat::ChainTableId(0));
  CONFIG_HOT_UPDATED_ITEM(chain_table_version, flat::ChainTableVersion(0));
  CONFIG_HOT_UPDATED_ITEM(data_fragments, uint8_t(10));   // k
  CONFIG_HOT_UPDATED_ITEM(parity_fragments, uint8_t(2));  // m
  CONFIG_HOT_UPDATED_ITEM(encoding_type, EncodingType::ISA_L_RS_CAUCHY);
  // By default, map each CR group to the EC group with the same index for F=1. For F>1, use
  // key-based selection within a pool of adjacent partitions. Random groups are for tests only.
  CONFIG_HOT_UPDATED_ITEM(random_group_id, false);
  // Number of CR chains per EC group, as in CrEcMapping.crGroupSize. For F=1, groupIdx =
  // crChainIdx / cr_group_size. Must be positive in deterministic mode and is unused in random mode.
  CONFIG_HOT_UPDATED_ITEM(cr_group_size, 0u);
  // Adjacent CR partitions sharing EC groups. One preserves the original mapping. Larger values require
  // hash_v3, chains_per_tree divisible by cr_group_size, a CR table divisible by chains_per_tree,
  // and a partition count divisible by F.
  CONFIG_HOT_UPDATED_ITEM(ec_spread_factor, 1u, [](auto v) { return v > 0; });
  // Tests only. Bypass both shouldUsePerBlobEc filters and choose implicit or per-blob placement
  // with equal probability on every write to exercise overwrites across modes. Keep false in production
  // to ensure repeated writes to the same key use stable placement.
  CONFIG_HOT_UPDATED_ITEM(random_mode_select, false);
};

class KvTableConfig : public ConfigBase<KvTableConfig> {
 public:
  // Required table name.
  CONFIG_ITEM(name, std::string(""));

  // Set these layout fields separately for each table.
  CONFIG_ITEM(chains_per_tree, 0u, [](auto v) { return v > 0; });   // Required, must be positive
  CONFIG_ITEM(cr_chain_table_id, flat::ChainTableId(0));            // Required
  CONFIG_ITEM(cr_chain_table_version, flat::ChainTableVersion(0));  // Required

  // Chain mapping policy (default hash_v1).
  CONFIG_ITEM(chain_mapper, std::string("hash_v1"));

  // Optional per-blob EC group allocator.
  // writeEC selects groups deterministically by key when enabled. Otherwise it uses implicit CrEcMapping.
  CONFIG_OBJ(per_blob_ec_group, PerBlobEcGroupConfig);

  // Hot-reloadable table settings inherit global defaults unless overridden.
  CONFIG_HOT_UPDATED_ITEM(direct_write_ec_threshold, std::optional<Size>(std::nullopt));
  CONFIG_HOT_UPDATED_ITEM(max_tolerated_failures, std::optional<uint32_t>(std::nullopt));
  CONFIG_HOT_UPDATED_ITEM(overwrite_existing_after, std::optional<Duration>(std::nullopt));
  CONFIG_HOT_UPDATED_ITEM(overwrite_in_progress_after, std::optional<Duration>(std::nullopt));
  CONFIG_HOT_UPDATED_ITEM(preempt_inprogress_write_after, std::optional<Duration>(std::nullopt));
  CONFIG_HOT_UPDATED_ITEM(gc_mark_started_after, std::optional<Duration>(std::nullopt));
  CONFIG_HOT_UPDATED_ITEM(enable_reconstruct_on_read, std::optional<double>(std::nullopt));
  CONFIG_HOT_UPDATED_ITEM(ec_read_prefer_data_fragments, std::optional<double>(std::nullopt));
  CONFIG_HOT_UPDATED_ITEM(ec_read_extra_fragments, std::optional<uint32_t>(std::nullopt));
  CONFIG_HOT_UPDATED_ITEM(read_cr_buffer_size, std::optional<Size>(std::nullopt));
  CONFIG_HOT_UPDATED_ITEM(max_meta_chunk_size, std::optional<Size>(std::nullopt));
  // Per-table uid override — overrides the uid from the UserInfo passed to KvCacheClient constructor.
  // Use this to isolate storage quota/permission accounting per table.
  CONFIG_HOT_UPDATED_ITEM(uid, std::optional<flat::Uid>(std::nullopt));
  CONFIG_HOT_UPDATED_ITEM(enable_checksum_on_read, std::optional<bool>(std::nullopt));
  CONFIG_HOT_UPDATED_ITEM(enable_check_fast_path, std::optional<bool>(std::nullopt));
  CONFIG_HOT_UPDATED_ITEM(check_update_all_replicas_access_ts, std::optional<bool>(std::nullopt));
  CONFIG_HOT_UPDATED_ITEM(read_update_all_replicas_access_ts, std::optional<bool>(std::nullopt));

  // Read side effects
  CONFIG_HOT_UPDATED_ITEM(read_side_effect_skip_threshold, std::optional<Duration>(std::nullopt));

  // Access time protection during removal
  CONFIG_HOT_UPDATED_ITEM(force_remove_min_access_age, std::optional<Duration>(std::nullopt));

  // Removed migration scheme: accept and ignore historical configuration nodes.
  CONFIG_DEPRECATED(migration_source_table,
                    parallel_read_migration_source,
                    background_migration,
                    enable_migration_on_read,
                    remove_migration_source_on_delete);

 public:
  // Runs at the end of every update, including the per-element rebuild inside the
  // table_configs vector. Unlike per-item checkers (which only fire when the key is
  // present in the TOML), this catches required keys that are MISSING entirely.
  Result<Void> overallValidate() const override {
    if (name().empty()) {
      return makeError(StatusCode::kConfigValidateFailed, "table config: 'name' is required and must not be empty");
    }
    if (chains_per_tree() == 0) {
      return makeError(StatusCode::kConfigValidateFailed,
                       fmt::format("table '{}': 'chains_per_tree' is required and must be > 0", name()));
    }
    const auto &pb = per_blob_ec_group();
    if (pb.ec_spread_factor() == 0) {
      return makeError(StatusCode::kConfigValidateFailed, "ec_spread_factor must be > 0");
    }
    if (pb.enabled() && pb.ec_spread_factor() > 1) {
      if (chain_mapper() != "hash_v3" || pb.random_group_id() || pb.random_mode_select()) {
        return makeError(StatusCode::kConfigValidateFailed,
                         "EC spread requires hash_v3 and deterministic per-blob selection");
      }
      if (cr_chain_table_id() == flat::ChainTableId(0) || cr_chain_table_version() == flat::ChainTableVersion(0)) {
        return makeError(StatusCode::kConfigValidateFailed,
                         "EC spread requires a non-zero CR table id and pinned version");
      }
      if (pb.chain_table_id() == flat::ChainTableId(0) || pb.chain_table_version() == flat::ChainTableVersion(0) ||
          pb.data_fragments() <= 1 || pb.parity_fragments() <= 1 || pb.cr_group_size() == 0) {
        return makeError(StatusCode::kConfigValidateFailed, "EC spread requires a valid per-blob EC layout");
      }
      if (chains_per_tree() % pb.cr_group_size() != 0) {
        return MAKE_ERROR_F(StatusCode::kConfigValidateFailed,
                            "chains_per_tree ({}) must be a multiple of cr_group_size ({})",
                            chains_per_tree(),
                            pb.cr_group_size());
      }
    }
    return Void{};
  }
};

/// Resolved config — all fields populated after merging per-table overrides with defaults.
/// Resolved per-blob EC group allocator — present only when the per-table
/// allocator is enabled. Groups all attributes needed to allocate a per-blob
/// EC group and to decide (by key) whether a write uses one.
struct ResolvedPerBlobEcGroup {
  flat::ChainTableId chain_table_id;
  flat::ChainTableVersion chain_table_version;
  uint8_t data_fragments;    // k
  uint8_t parity_fragments;  // m
  EncodingType encoding_type;
  // First-level (root) gate fraction [0.0, 1.0]. >= 1.0 → no root gating.
  double root_ratio;
  // Second-level (key) fraction [0.0, 1.0] that use a per-blob EC group (deterministic on key).
  double key_ratio;
  // EC group selection: false → deterministic by CR group; true → random (testing only).
  bool random_group_id;
  // CR chains per group; F=1 selects crChainIdx / cr_group_size.
  uint32_t cr_group_size;
  // Testing only: true → pick implicit/per-blob at random per write (50%) instead of the
  // deterministic gate, so overwrites of the same blob flip-flop between modes.
  bool random_mode_select;
  uint32_t ec_spread_factor = 1;
};

struct ResolvedTableConfig {
  std::string table_name;
  std::string chain_mapper_name;
  Size direct_write_ec_threshold;
  uint32_t max_tolerated_failures;
  Duration overwrite_existing_after;
  Duration overwrite_in_progress_after;
  Duration preempt_inprogress_write_after;
  Duration gc_mark_started_after;
  uint32_t chains_per_tree;
  flat::ChainTableId cr_chain_table_id;
  flat::ChainTableVersion cr_chain_table_version;
  // Per-blob EC group allocator — nullopt when the per-table allocator is disabled.
  std::optional<ResolvedPerBlobEcGroup> per_blob_ec_group;
  double enable_reconstruct_on_read;
  double ec_read_prefer_data_fragments;
  uint32_t ec_read_extra_fragments;
  bool ec_read_full_scan_fail_fast_if_chain_unavailable;
  Size read_cr_buffer_size;
  Size max_meta_chunk_size;
  std::shared_ptr<KvChainMapper> chain_mapper;
  /// Resolved uid: per-table > global config > nullopt (use userInfo_.uid at call time).
  std::optional<flat::Uid> uid;
  bool enable_checksum_on_read;
  bool enable_check_fast_path;
  bool check_update_all_replicas_access_ts;
  bool read_update_all_replicas_access_ts;
  // Read side effects
  Duration read_side_effect_skip_threshold;
  // Access time protection during removal
  Duration force_remove_min_access_age;
  // Global rollback flag from KvCacheClientConfig::per_blob_ec_rollback.
  bool per_blob_ec_rollback;
  // Pre-built IO tag caches — one per API type, built in rebuildResolvedTableConfigs().
  std::array<IOTagCache, static_cast<size_t>(KvApiType::kCount)> ioTagCaches;
};

/// Entry for fast-path check: resolved routing for one blob.
struct CheckEntry {
  size_t reqIdx;          // Index into the original reqs[]
  flat::ChainId chainId;  // Primary chain
  ChunkId blobId;         // Primary blob id
};

/// Immutable context shared across all batch read rounds in a single checkFastPath call.
struct CheckBatchContext {
  const ResolvedTableConfig &config;
  const std::vector<CheckEntry> &entries;
  const flat::UserInfo &userInfo;
  const ReadOptions &readOptions;
  ReadFlags metaReadFlags;
  bool updateAllReplicasAccessTs;
  uint64_t checkId;
};

// ============================================================================
// KvCacheClientConfig — client configuration
// Keep configuration changes in sync with kvcache_client_config.toml.example.
// ============================================================================

class KvCacheClientConfig : public ConfigBase<KvCacheClientConfig> {
 public:
  // Global defaults with optional per-table overrides.

  /// Global emergency rollback for per-blob EC groups. Hot-reloadable and off by default.
  /// All new writes use implicit placement. Reads and checks report per-blob data as missing.
  /// Writes can replace existing per-blob data immediately, regardless of overwrite_existing_after.
  CONFIG_HOT_UPDATED_ITEM(per_blob_ec_rollback, false);

  /// Blobs smaller than this threshold are stored as CR (DataChunk).
  /// Blobs >= this threshold are stored as EC fragments.
  CONFIG_HOT_UPDATED_ITEM(direct_write_ec_threshold, 64_KB);

  /// Maximum number of EC fragment write failures tolerated.
  /// Must be < parityFragments (m).
  CONFIG_HOT_UPDATED_ITEM(max_tolerated_failures, 0u);

  /// Overwrite decision: existing blob's timestamp must be older than this age to allow overwrite.
  /// Set to 0 to always overwrite (last-writer-wins).
  CONFIG_HOT_UPDATED_ITEM(overwrite_existing_after, 30_s);

  /// Overwrite decision: GcChunk's timestamp must be older than this age to allow overwrite
  /// of an in-progress write. Protects active writers from being preempted.
  /// This is the IN-PLACE case: an implicit write overwrites the old fragments on the same mapping
  /// chains, so preempting it leaves no orphans — a small value is safe.
  CONFIG_HOT_UPDATED_ITEM(overwrite_in_progress_after, 30_s);

  /// Conservative takeover threshold for an in-progress write whose preemption would leave orphans.
  /// The leak: an out-of-place writer (per-blob writeEC / migration, fragments on disjoint chains) does
  /// not learn it was preempted until it tries to commit, so taking it over too early lets our cleanup
  /// delete its not-yet-written fragments and drop the GcChunk reference; the writer then finishes
  /// writing fragments that no GcChunk references — a permanent orphan leak (GC only scans GcChunks).
  /// So this must be large enough that the original writer has almost certainly committed or died; keep
  /// it on the same scale as gc_mark_started_after. Applied to:
  ///   - writeImpl: only when taking over a GcChunk with foreign pendingGroups (out-of-place write).
  ///     An in-place implicit overwrite (no pendingGroups) CAS-overwrites old fragments and leaves no
  ///     orphans, so it uses the smaller overwrite_in_progress_after instead.
  ///   - removeForceImpl: ALWAYS — force remove writes no new data, so it never gets the in-place
  ///     "no orphans" benefit; preempting any in-progress writer early is purely destructive and racy.
  CONFIG_HOT_UPDATED_ITEM(preempt_inprogress_write_after, 300_s);

  /// GC scan: a GcChunk with started=false is considered stale (writer abandoned) after this age.
  /// GC scanner will CAS it to started=true and proceed to clean up the EC fragments.
  /// Should be significantly larger than overwrite_in_progress_after to avoid racing with active writers.
  CONFIG_HOT_UPDATED_ITEM(gc_mark_started_after, 300_s);

  /// Probability [0.0, 1.0] to attempt reconstruct-on-read for inconsistent EC fragments.
  /// 1.0 = always attempt (old true), 0.0 = never attempt (old false).
  CONFIG_HOT_UPDATED_ITEM(enable_reconstruct_on_read, 1.0, [](auto v) { return v >= 0.0 && v <= 1.0; });

  /// Reconstruct write bandwidth limit (bytes/sec). 0 = unlimited.
  CONFIG_HOT_UPDATED_ITEM(reconstruct_write_bandwidth_limit, 500_MB);

  /// Burst window for reconstruction writes, in seconds. The budget is bandwidth_limit * burst_seconds
  /// bytes. At 100 MB/s, a 0.5 s window allows 50 MB immediately, then 100 MB/s. Shorter windows
  /// smooth traffic but may defer large reconstructions. Longer windows allow larger bursts.
  /// A single reconstruction larger than the budget can still proceed to prevent starvation.
  CONFIG_HOT_UPDATED_ITEM(reconstruct_write_bandwidth_burst_seconds, 0.2, [](auto v) { return v > 0.0; });

  /// Probability [0.0, 1.0] to prefer data fragments (indices 0..k-1) on EC read.
  /// 1.0 (default): always prefer data fragments, avoid decode overhead.
  /// 0.0: always randomly shuffle available fragments and pick k (better load distribution).
  /// In between: probabilistically choose the strategy per request.
  CONFIG_HOT_UPDATED_ITEM(ec_read_prefer_data_fragments, 1.0, [](auto v) { return v >= 0.0 && v <= 1.0; });

  /// Number of extra EC fragments to read speculatively beyond the minimum k.
  /// When > 0, the normal read path reads k + extra fragments, tolerating up to
  /// 'extra' individual fragment failures (timeout, mismatch, chain down) without
  /// falling back to a full-scan of all k+m fragments.
  /// Must be <= m (parity count). Clamped to available chain count at runtime.
  /// Default 0 preserves existing behavior (read exactly k).
  CONFIG_HOT_UPDATED_ITEM(ec_read_extra_fragments, 0u);

  /// EC read full-scan: when a read fails with kChainUnavailable, treat it as a permanent
  /// error (abandon immediately, no retry) instead of retrying. Default false.
  /// The normal readEC path always fail-fasts on chain unavailable; this switch only
  /// tunes the full-scan path.
  /// Normally leave this fallback switch unchanged.
  CONFIG_HOT_UPDATED_ITEM(ec_read_full_scan_fail_fast_if_chain_unavailable, false);

  /// Maximum buffer size for the speculative CR DataChunk read in readImpl.
  /// 0 (default) = do NOT speculatively read the DataChunk; readAndValidateCRData then re-reads it.
  /// When set to a positive value, the initial readCR reads at most this many bytes for the
  /// DataChunk (clamped to the caller's buffer size). If the MetaChunk indicates the actual CR data
  /// is larger, readImpl re-reads the DataChunk with the full size. This avoids wasting bandwidth
  /// when most CR blobs are small. Zero-length blobs never trigger the speculative read.
  CONFIG_HOT_UPDATED_ITEM(read_cr_buffer_size, 0_KB);

  /// Maximum size of inline chunks (MetaChunk, GcChunk).
  /// Serialized metadata must fit within this limit.
  CONFIG_HOT_UPDATED_ITEM(max_meta_chunk_size, 4_KB);

  /// Global default uid override for storage requests. When set, overrides the uid from
  /// the UserInfo passed to KvCacheClient constructor for all tables that don't set a per-table uid.
  /// Leave unset (nullopt) to use the uid from the constructor UserInfo.
  CONFIG_HOT_UPDATED_ITEM(uid, std::optional<flat::Uid>(std::nullopt));

  /// Enable fast-path check: bypass transaction framework for metaOnly reads.
  /// true (default): use checkFastPath (direct batchMultiRead, lower coroutine overhead).
  /// false: use the original transaction-based read path for check operations.
  CONFIG_HOT_UPDATED_ITEM(enable_check_fast_path, true);

  /// Send check batchRead to both head and tail targets to update access timestamps on all replicas.
  CONFIG_HOT_UPDATED_ITEM(check_update_all_replicas_access_ts, false);

  /// Send read batchRead to both head and tail targets to update access timestamps on all replicas.
  CONFIG_HOT_UPDATED_ITEM(read_update_all_replicas_access_ts, true);

  /// Enable INFO logging when a blob is not found during read.
  /// false (default): silent skip. true: log each not-found blob at INFO level.
  CONFIG_HOT_UPDATED_ITEM(enable_log_blob_not_found, true);

  /// Enable ERR logging for final transaction failures in startTransactions.
  /// true (default): log each failure with operation description.
  CONFIG_HOT_UPDATED_ITEM(enable_log_txn_failure, true);

  /// Also log kBlobAlreadyExists failures (skipped by default because they are too frequent).
  /// Only effective when enable_log_txn_failure is true.
  CONFIG_HOT_UPDATED_ITEM(enable_log_txn_failure_blob_already_exists, false);

  /// Also log kChunkAccessTimestampMismatch failures (skipped by default — expected during force remove).
  /// Only effective when enable_log_txn_failure is true.
  CONFIG_HOT_UPDATED_ITEM(enable_log_txn_failure_access_time_mismatch, false);

  /// Removal metrics
  /// When secondaryTs age < this threshold, the blob was recently checked before deletion.
  /// Duration::zero() = disabled. Logged at INFO with probability remove_log_recent_secondary_prob.
  CONFIG_HOT_UPDATED_ITEM(remove_log_recent_secondary_age, Duration::zero());
  /// Probability [0.0, 1.0] of logging a deletion whose secondaryTs age is below the threshold.
  CONFIG_HOT_UPDATED_ITEM(remove_log_recent_secondary_prob, 0.0, [](auto v) { return v >= 0.0 && v <= 1.0; });
  /// Probability [0.0, 1.0] for tree-root deletions. Effective probability is
  /// max(remove_log_recent_secondary_prob, remove_log_recent_secondary_prob_root),
  /// ensuring root removals are sampled at a higher rate.
  CONFIG_HOT_UPDATED_ITEM(remove_log_recent_secondary_prob_root, 0.0, [](auto v) { return v >= 0.0 && v <= 1.0; });

  /// Force remove: reject deletion if the blob was accessed within this duration.
  /// Enforced server-side via maxAccessTimestamp on the remove operation.
  /// Duration::zero() (default) = no check (original behavior).
  CONFIG_HOT_UPDATED_ITEM(force_remove_min_access_age, Duration::zero());

  /// Requests per parallel batch when building check fast-path entries. Zero runs serially in the
  /// current coroutine. Positive values schedule batches concurrently via collectAllRange.
  CONFIG_HOT_UPDATED_ITEM(check_fast_path_resolve_batch_size, 32u);

  /// Results per parallel batch for metadata deserialization and classification on the check fast path.
  /// Zero runs serially in the current coroutine. Positive values schedule batches concurrently.
  CONFIG_HOT_UPDATED_ITEM(check_fast_path_deser_batch_size, 32u);

  /// Enable CRC checksum verification on read path.
  /// true (default): verify checksums at all layers (storage, meta deserialization, data).
  /// false: skip all checksum verification for lower latency.
  CONFIG_HOT_UPDATED_ITEM(enable_checksum_on_read, true);

  // Removed migration scheme: accept and ignore historical configuration nodes.
  CONFIG_DEPRECATED(parallel_read_migration_source,
                    background_migration,
                    enable_migration_on_read,
                    remove_migration_source_on_delete,
                    migration_thread_pool_size,
                    migration_buffer_count,
                    migration_buffer_size);

  /// Skip inline reconstruction and cleanup when the remaining read time falls below this threshold.
  /// Duration::zero() always allows these side effects.
  CONFIG_HOT_UPDATED_ITEM(read_side_effect_skip_threshold, 500_ms);

  /// Timeouts and retries
  /// The API timeout_us is a hard deadline that caps max_retry_time at every layer.
  CONFIG_OBJ(txn_retry, storage::client::RetryOptions, [](auto &c) {  // Transaction retries
    c.set_init_wait_time(200_ms);
    c.set_max_wait_time(500_ms);
    c.set_max_retry_time(5_s);
  });
  CONFIG_OBJ(read_retry, storage::client::RetryOptions, [](auto &c) {  // Read I/O retries
    c.set_init_wait_time(500_ms);
    c.set_max_wait_time(1_s);
    c.set_max_retry_time(2_s);
  });
  CONFIG_OBJ(check_read_retry, storage::client::RetryOptions, [](auto &) {
  });  // Check I/O retries inherit read_retry for zero values
  CONFIG_OBJ(check_txn_retry, storage::client::RetryOptions, [](auto &) {
  });  // Check transaction retries inherit txn_retry for zero values
  CONFIG_OBJ(write_retry, storage::client::RetryOptions, [](auto &c) {  // Write I/O retries
    c.set_init_wait_time(500_ms);
    c.set_max_wait_time(1_s);
    c.set_max_retry_time(2_s);
  });
  CONFIG_OBJ(read_side_effect_write_retry, storage::client::RetryOptions, [](auto &c) {  // Read-side write retries
    c.set_init_wait_time(0_ms);
    c.set_max_wait_time(0_ms);
    c.set_max_retry_time(0_ms);
  });

  /// Per-table configs. Every table must be declared here.
  /// Data layout fields (chains_per_tree, cr_chain_table_id) are mandatory per-table.
  /// TOML format: [[table_configs]] with name = "table_name"
  /// Hot-updatable as a whole: tables can be added/removed dynamically since every element
  /// is rebuilt from defaults on each update (per-element rules are enforced by
  /// KvTableConfig::overallValidate). This also means layout fields of EXISTING tables
  /// (chains_per_tree etc.) are no longer protected against hot updates — changing them
  /// remaps keys (reads miss, writes duplicate data), so ops must never touch them.
  /// The checker enforces per-element validity plus the only cross-element invariant:
  /// table names must be unique.
  CONFIG_HOT_UPDATED_ITEM(table_configs, std::vector<KvTableConfig>{}, [](const std::vector<KvTableConfig> &tables) {
    std::set<std::string_view> names;
    for (const auto &t : tables) {
      if (t.overallValidate().hasError() || !names.insert(t.name()).second) {
        return false;
      }
    }
    return true;
  });
};

/// Drop from `removing` every group whose resolved physical chains are FULLY COVERED by `newChains`
/// (the chains a new EC write lands on) — i.e. the group's fragments are overwritten in place, so
/// there is nothing left to clean. `resolveChains` maps a group to its k+m chains; if it fails (e.g.
/// the group's chain table/version no longer exists after an expansion) the group is conservatively
/// KEPT. This is a best-effort optimization for the expansion case where a changed chain table still
/// resolves to the same chains (which the cheap KvCacheEcGroup::sameEcGroup tuple check misses);
/// correctness never depends on it — the GC Meta-reference check is the backstop.
void pruneFullyCoveredGroups(std::vector<KvCacheEcGroup> &removing,
                             const detail::ECChainsView &newChains,
                             const std::function<Result<detail::ECChainsView>(const KvCacheEcGroup &)> &resolveChains);

// ============================================================================
// KvCacheClient — main client class
// Ref: StorageClientBlobImpl in blob/StorageClientBlobImpl.h
// ============================================================================

class KvCacheClient {
 public:
  KvCacheClient(const KvCacheClientConfig &config,
                const StorageClient::Config &storageConfig,
                hf3fs::client::ICommonMgmtdClient &mgmtdClient);

  ~KvCacheClient();

  /// Start the underlying storage client. Must be called before any operations.
  Result<Void> start(folly::Executor::KeepAlive<> executor);

  /// Stop the underlying storage client. Must be called before destruction.
  void stop();

  // --------------------------------------------------------------------------
  // Public interface
  // --------------------------------------------------------------------------

  /// Batch read blobs by keys.
  /// @param table      Table name for namespace isolation.
  /// @param reqs       Read requests (key + data + length + buffer).
  /// @param metaOnly   If true, only read MetaChunk, skip data.
  /// @param timeout    Optional timeout in microseconds. 0 or nullopt means use default.
  /// @param skipUpdateAccessTs  If true, skip updating access timestamps on read.
  ///        By default (false), metaOnly reads update secondaryTs, full reads update primaryTs.
  ///        Only MetaChunk's access timestamp is updated (per-chunk ReadFlags).
  /// @return Vector of Result<std::optional<KvBlobReadRsp>>, one per request.
  ///         std::nullopt means blob not found; error means IO failure.
  CoTask<std::vector<Result<std::optional<KvBlobReadRsp>>>> read(const std::string &table,
                                                                 std::span<KvBlobReadReq> reqs,
                                                                 bool metaOnly,
                                                                 std::optional<uint64_t> timeout_us = std::nullopt,
                                                                 bool skipUpdateAccessTs = false);

  /// Fast-path check: bypass transaction framework, directly call batchMultiRead.
  /// Only reads MetaChunk (no data, no GC).
  CoTask<std::vector<Result<std::optional<KvBlobReadRsp>>>> checkFastPath(const std::string &table,
                                                                          std::span<KvBlobReadReq> reqs,
                                                                          std::optional<uint64_t> timeout_us,
                                                                          bool skipUpdateAccessTs);

  /// Batch write blobs.
  /// @param table      Table name for namespace isolation.
  /// @param blobs      Blob updates with data and metadata (each blob carries its own optional parentKey).
  /// @param timeout    Optional timeout in microseconds. 0 or nullopt means use default.
  /// @return Vector of Result<KvWriteRsp>, one per blob.
  CoTask<std::vector<Result<KvWriteRsp>>> write(const std::string &table,
                                                std::span<KvBlobUpdate> blobs,
                                                std::optional<uint64_t> timeout_us = std::nullopt);

  /// Batch force remove — reads current state and deletes, retries on CAS failure.
  /// Idempotent: returns OK if the blob does not exist.
  /// @param table    Table name for namespace isolation.
  /// @param keys     Blob keys to remove.
  /// @param timeout  Optional timeout in microseconds. 0 or nullopt means use default.
  /// @return Vector of Result<KvRemoveRsp>, one per key.
  CoTask<std::vector<Result<KvRemoveRsp>>> remove(const std::string &table,
                                                  std::span<KvBlobKey> keys,
                                                  std::optional<uint64_t> timeout_us = std::nullopt);

  /// Batch conditional remove — deletes only if metadata matches (CAS on etag).
  /// NOT idempotent: returns kStaleVersion if the blob does not exist (CAS on MetaChunk fails).
  /// Unconfigured tables use global client settings. Every target must then carry a nonzero
  /// actual chainId, a nonempty metadata etag, and the original storageType and ec_groups.
  /// The metadata accessTimestamp is the maximum permitted access time for deletion;
  /// zero disables the access-time guard. Incomplete EC cleanup leaves a GcChunk for later GC.
  /// @param table    Table name for namespace isolation.
  /// @param targets  Blob info with expected metadata (e.g. from listBlobs).
  /// @param timeout  Optional timeout in microseconds. 0 or nullopt means use default.
  /// @return Vector of Result<KvRemoveRsp>, one per target.
  CoTask<std::vector<Result<KvRemoveRsp>>> remove(const std::string &table,
                                                  std::span<KvBlobInfo> targets,
                                                  std::optional<uint64_t> timeout_us = std::nullopt);

  /// Batch migrate EC blobs to their CONFIGURED layout, converging each key in either direction:
  /// implicit → per-blob, or per-blob → implicit. The target for each key is decided by the SAME
  /// deterministic two-level gate the write path uses (shouldUsePerBlobEc on root+key); a blob already
  /// at its target layout is skipped. Data stays readable throughout (MetaChunk is never deleted); the
  /// blob's etag changes. Idempotent per key: returns a skip outcome (not an error) when the blob is
  /// missing/not-EC, already at target, has a GcChunk present, or the target chains are identical-to /
  /// overlapping the current chains. Migration only relocates when target chains are fully disjoint.
  /// Rejected (kInvalidArg for every key) when the per_blob_ec_group allocator has a TESTING-ONLY
  /// non-determinism switch on (random_group_id or random_mode_select) — migrate relies on a stable,
  /// deterministic target per key.
  /// Intended for an external migration driver; the driver must NOT migrate the same key concurrently.
  /// @param table                  Table name for namespace isolation. Its per_blob_ec_group config
  ///                               decides each key's target layout (and supplies the per-blob group's
  ///                               chain table / k / m / encoding when the target is per-blob).
  /// @param reqs                   Blobs to migrate, each with a caller-provided scratch buffer (see
  ///                               KvBlobMigrateReq). migrate does NOT allocate internally; an
  ///                               undersized buffer yields kInvalidArg for that key.
  /// @param timeout_us             Optional timeout in microseconds. 0 or nullopt means use default.
  /// @return Vector of Result<KvMigrateRsp>, one per req.
  CoTask<std::vector<Result<KvMigrateRsp>>> migrate(const std::string &table,
                                                    std::span<KvBlobMigrateReq> reqs,
                                                    std::optional<uint64_t> timeout_us = std::nullopt);

  /// List blobs on a specific chain.
  /// @param table      Table name for namespace isolation.
  /// @param chainId    The chain to list.
  /// @param cursor     Pagination cursor from previous call, or nullopt to start from the end.
  /// @param maxResults Maximum number of blobs to return per page.
  /// @param targetIds  Target selection:
  ///                   - Empty (default): use the storage layer's default target selection.
  ///                   - Single element: route to that specific target.
  ///                   - Multiple elements: list from each target in parallel, merge results
  ///                     by key taking max access timestamp per blob. Partial failures are
  ///                     tolerated — results from successful targets are merged. Cursor comes
  ///                     from the first successful target.
  /// @param timeout    Optional timeout in microseconds. 0 or nullopt means use default.
  CoTryTask<KvBlobList> listBlobs(const std::string &table,
                                  flat::ChainId chainId,
                                  std::optional<ListCursor> cursor = std::nullopt,
                                  uint32_t maxResults = 1000,
                                  std::vector<flat::TargetId> targetIds = {},
                                  std::optional<uint64_t> timeout_us = std::nullopt);

  /// List every blob whose table is absent from the effective table configs on an explicit chain.
  /// No key-to-chain mapping is required. Empty table_configs lists all tables.
  /// Configured table MetaChunk ranges are skipped by storage seeks.
  /// Each call lists at most one remaining range and returns at most maxResults blobs.
  /// Pass back only cursors returned by this method. Empty pages can have nextCursor:
  /// continue until nextCursor is absent. Keep chainId,
  /// table_configs and targetId unchanged between pages. Uses the existing listChunks RPC in
  /// storage's native key order, with an inclusive lookahead cursor to support prefix-related keys.
  /// No storage upgrade is required. Cursors are opaque; pass back the entire returned cursor.
  /// Malformed keys/metadata and storage failures are returned as errors, never silently skipped.
  /// Uses the accepted global uid (or storage client's identity), without per-table config overrides.
  /// Covers blobs with MetaChunks, including CR and EC; orphan Data/GC/EC chunks are not blobs.
  /// Online enumeration is not a snapshot across calls. It does not read blob payloads.
  CoTryTask<KvUnknownTableBlobList> listUnknownTableBlobs(flat::ChainId chainId,
                                                          std::optional<ListCursor> cursor = std::nullopt,
                                                          uint32_t maxResults = 1000,
                                                          std::optional<flat::TargetId> targetId = std::nullopt,
                                                          std::optional<uint64_t> timeout_us = std::nullopt);

  /// Scan GcChunks on a chain and clean up leftover EC fragments.
  /// For each GcChunk found in this table's namespace:
  ///   - started=true:  clean fragments immediately (removeECFragments + removeGC).
  ///   - started=false + age > gc_mark_started_after: writer is considered abandoned;
  ///     CAS GcChunk to started=true, then clean fragments and remove GcChunk.
  ///   - started=false + age <= gc_mark_started_after: skip (writer may still be active).
  /// Called repeatedly by a GC service; pass the returned nextCursor to continue scanning.
  /// @param table      Table name for namespace isolation.
  /// @param chainId    The CR chain to scan.
  /// @param cursor      Pagination cursor from previous call, or nullopt to start from the end.
  /// @param maxBlobs    Maximum number of GcChunks to scan (list) per call.
  /// @param gcBatchSize Maximum number of GcChunks to process in parallel per batch.
  ///                    0 means process all scanned GcChunks at once (no sub-batching).
  /// @param timeout     Optional timeout in microseconds. 0 or nullopt means use default.
  CoTryTask<GcScanResult> scanAndGC(const std::string &table,
                                    flat::ChainId chainId,
                                    std::optional<GcScanCursor> cursor,
                                    uint32_t maxBlobs,
                                    uint32_t gcBatchSize,
                                    std::optional<uint64_t> timeout_us = std::nullopt);

  /// Scan and recover GcChunks belonging to tables absent from effective table configs on an explicit chain.
  /// This includes tables with no remaining MetaChunks. Configured table ranges are skipped by seeks.
  /// Uses global gc_mark_started_after and preserves the normal writer-grace, ownership and CAS checks.
  /// Each call scans at most one complement range; empty pages can carry nextCursor. Keep the chain
  /// and table_configs unchanged across pages, and continue until nextCursor is absent. Uses the same
  /// prefix-safe pagination as listUnknownTableBlobs. gcBatchSize=0 processes the page at once.
  CoTryTask<GcScanResult> scanAndGCUnknownTables(flat::ChainId chainId,
                                                 std::optional<GcScanCursor> cursor = std::nullopt,
                                                 uint32_t maxChunks = 1000,
                                                 uint32_t gcBatchSize = 0,
                                                 std::optional<uint64_t> timeout_us = std::nullopt);

  /// Inspect a single blob: read MetaChunk, DataChunk, GcChunk, and optionally EC fragments.
  /// Returns all chunk-level status for diagnostics. Does NOT read blob data contents.
  /// @param includeECFragments  If true and blob is EC, probes each EC fragment chain.
  CoTryTask<KvBlobInspectResult> inspect(const std::string &table,
                                         const KvBlobKey &key,
                                         bool includeECFragments = false,
                                         std::optional<uint64_t> timeout_us = std::nullopt);

  /// Get all CR chain IDs for a table from routing info.
  Result<std::vector<flat::ChainId>> getAllCRChainIds(const std::string &table);

  /// Get the resolved table config. Returns error if table is not registered.
  Result<std::shared_ptr<ResolvedTableConfig>> getTableConfig(const std::string &table) const;

  /// Table definitions and global maintenance defaults are published together.
  using TableConfigs = std::map<std::string, std::shared_ptr<ResolvedTableConfig>>;
  struct EffectiveConfig {
    TableConfigs tables;
    Duration gc_mark_started_after = Duration::zero();
    std::optional<flat::Uid> uid;
    Size max_meta_chunk_size;
    bool enable_checksum_on_read = false;
  };
  std::shared_ptr<const EffectiveConfig> getEffectiveConfig() const { return effectiveConfig_.load(); }

  /// Validate table name and get resolved config in one step.
  Result<std::shared_ptr<ResolvedTableConfig>> validateAndGetConfig(const std::string &table) const;

  /// For testing only: directly inject a GcChunk for a given key.
  /// Used by tests to set up GcChunk residual state without going through writeEC
  /// (which has a fail-fast check that skips GcChunk creation when EC chains are down).
  /// When deleteMetaChunk=true, atomically deletes the existing MetaChunk and creates
  /// GcChunk with the MetaChunk's etag — simulating remove step 1 without EC cleanup.
  CoTryTask<void> injectGcChunkForTest(const std::string &table,
                                       const KvBlobKey &key,
                                       bool started = false,
                                       bool deleteMetaChunk = false);

  /// Get all configured table names.
  std::vector<std::string> getConfiguredTableNames() const;

  /// For testing only: exercise the per-blob EC group-id selection in isolation, without
  /// driving the full write path. Forwards to the private allocator so tests can assert the
  /// deterministic selection and its out-of-range error.
  Result<KvCacheEcGroup> allocatePerBlobEcGroupForTest(const ResolvedTableConfig &config,
                                                       uint32_t crChainIdx,
                                                       uint32_t ecOffsetSeed,
                                                       const std::string &key = {}) {
    return allocatePerBlobEcGroup(config, key, crChainIdx, ecOffsetSeed);
  }

 private:
  using BlobWriteCtx = detail::BlobWriteCtx;
  using EcWriteDecision = detail::EcWriteDecision;
  using ECFragmentReadStatus = detail::ECFragmentReadStatus;
  using ECFragmentState = detail::ECFragmentState;
  using ECChainsView = detail::ECChainsView;
  using ResolvedEcGroup = detail::ResolvedEcGroup;
  using KvCRReadMask = detail::KvCRReadMask;
  using KvCRReadResult = detail::KvCRReadResult;
  static constexpr auto kReadData = detail::KvCRReadMask::kReadData;
  static constexpr auto kReadGc = detail::KvCRReadMask::kReadGc;
  static constexpr auto kReadMeta = detail::KvCRReadMask::kReadMeta;

  // --------------------------------------------------------------------------
  // Routing info
  // --------------------------------------------------------------------------

  /// Update crEcMapping_ from latest routing info.
  void updateCrEcMapping(std::shared_ptr<const hf3fs::client::RoutingInfo> routing);

  /// Build a candidate from raw config; publish only after every table validates.
  /// On error the existing effective snapshot is unchanged.
  Result<Void> rebuildResolvedTableConfigs();

  /// Create a KvChainMapper by name. Returns error if name is unknown.
  static Result<std::shared_ptr<KvChainMapper>> createChainMapper(const std::string &name);

  // --------------------------------------------------------------------------
  // Read path
  // Ref: blob/BatchRead.cc (batchRead), blob/CRRead.cc (readCR),
  //      blob/ECRead.cc (readEC)
  // --------------------------------------------------------------------------

  /// Single blob read implementation.
  /// Reads MetaChunk (+ DataChunk for CR), dispatches to readEC if needed.
  /// Ref: blob readImpl() in blob/BatchRead.cc
  CoTask<Result<std::optional<KvBlobReadRsp>>> readImpl(KvExecutionContextWrapper &context,
                                                        const std::string &table,
                                                        KvBlobReadReq &req,
                                                        bool metaOnly,
                                                        ReadFlags metaReadFlags);

  // --- check fast-path helpers ---

  /// Build a MetaChunk ReadIO and append to ios.
  void appendMetaReadIO(std::vector<ReadIO> &ios,
                        flat::ChainId chainId,
                        const ChunkId &blobId,
                        uint32_t maxMetaSize,
                        ReadFlags readFlags);

  /// Build primary ReadIOs for all pending entries.
  std::vector<ReadIO> buildPrimaryReadIOs(const CheckBatchContext &ctx, const std::vector<size_t> &pendingIndices);

  /// Deserialize primary ReadIO results. Returns entry indices that had transient errors.
  /// When skipResolved is true, entries whose result is already a success or permanent error are skipped —
  /// only transient-error entries are reprocessed (used for tail fallback in dual-target mode).
  CoTask<std::vector<size_t>> processPrimaryResults(const CheckBatchContext &ctx,
                                                    const std::vector<size_t> &pendingIndices,
                                                    std::vector<ReadIO> &readIOs,
                                                    std::vector<Result<std::optional<KvBlobReadRsp>>> &results,
                                                    bool skipResolved = false);

  /// Resolve routing for one check entry. Returns nullopt on validation/routing failure (result set directly).
  std::optional<CheckEntry> resolveCheckEntry(size_t reqIdx,
                                              KvBlobReadReq &req,
                                              const std::string &table,
                                              const ResolvedTableConfig &config,
                                              const std::vector<flat::ChainId> &crChains,
                                              std::vector<Result<std::optional<KvBlobReadRsp>>> &results);

  // --- check fast-path batch read ---

  /// Single batchRead round (no migration fallback).
  CoTask<std::vector<size_t>> checkBatchRead(const CheckBatchContext &ctx,
                                             const std::vector<size_t> &pendingIndices,
                                             std::vector<Result<std::optional<KvBlobReadRsp>>> &results);

  /// Meta-only read sent to both head and tail targets to update access timestamps on all replicas.
  /// Does NOT read DataChunk — caller must use readAndValidateCRData afterwards for CR blobs.
  CoTryTask<detail::KvCRReadResult> readCRMetaAllReplicas(KvExecutionContextWrapper &context,
                                                          flat::ChainId chainId,
                                                          const ChunkId &blobId,
                                                          const KvBlobKey &blobKey,
                                                          ReadFlags metaReadFlags);

  /// Handle CR data: re-read if truncated, verify etag/checksum, copy to user buffer.
  /// Returns actual data length on success.
  CoTryTask<uint64_t> readAndValidateCRData(KvExecutionContextWrapper &context,
                                            flat::ChainId chainId,
                                            const ChunkId &blobId,
                                            const KvBlobKey &blobKey,
                                            const KvCacheBlobMeta &meta,
                                            detail::KvCRReadResult &crResult,
                                            net::RDMABuf buffer);

  /// Read CR state: MetaChunk is always read; DataChunk and GcChunk are controlled by readMask.
  /// @param readMask  Bitmask of KvCRReadMask flags. kReadMeta is always implicitly set.
  /// @param dataBuffer  Optional user-provided RDMA buffer for DataChunk. When valid, RDMA reads
  ///                    directly into it, avoiding a memcpy. Must be >= direct_write_ec_threshold.
  CoTryTask<KvCRReadResult> readCR(KvExecutionContextWrapper &context,
                                   flat::ChainId chainId,
                                   const ChunkId &blobId,
                                   const KvBlobKey &blobKey = {},
                                   uint8_t readMask = kReadMeta | kReadData | kReadGc,
                                   net::RDMABuf dataBuffer = {},
                                   ReadFlags metaReadFlags = ReadFlags{},
                                   const IOStepTag *ioTag = nullptr);

  /// EC read normal path: select k fragments, verify etag, decode.
  /// Returns decoded data on success; enters full scan on etag mismatch.
  /// Ref: blob readEC() in blob/ECRead.cc — but KvCache does NOT retry on
  ///      etag mismatch (no kTxnWaitAndRetry), instead enters readECWithFullScan.
  CoTryTask<void> readEC(KvExecutionContextWrapper &context,
                         flat::ChainId chainId,
                         const ChunkId &blobId,
                         const KvBlobKey &blobKey,
                         const KvCacheBlobMeta &meta,
                         net::RDMABuf buffer);

  /// EC read full-scan path: read all k+m fragments, group by etag,
  /// decode from k matching fragments. Reuses already-classified fragment states from
  /// the normal path to skip re-reading definitive results.
  CoTryTask<void> readECWithFullScan(KvExecutionContextWrapper &context,
                                     flat::ChainId chainId,
                                     const ChunkId &blobId,
                                     const KvBlobKey &blobKey,
                                     const KvCacheBlobMeta &meta,
                                     net::RDMABuf buffer,
                                     const ResolvedEcGroup &ecGroup,
                                     std::vector<ECFragmentState> fragmentStates = {});

  // --------------------------------------------------------------------------
  // Write path
  // Ref: blob/write.cc (writeCRImpl, directWriteECImpl),
  //      blob/Encode.cc (encodeWrite, writeECFragments)
  // --------------------------------------------------------------------------

  /// Single blob write implementation.
  /// Reads current meta, checks overwrite decision, then dispatches to writeCR/writeEC.
  /// writeCtx holds etag, ecOffsetSeed, and data checksum — all generated once per blob in write()
  /// and persisted across transaction retries for idempotency.
  CoTask<Result<KvWriteRsp>> writeImpl(KvExecutionContextWrapper &context,
                                       const std::string &table,
                                       KvBlobUpdate &blob,
                                       BlobWriteCtx &writeCtx);

  /// Write small data as CR (DataChunk + MetaChunk).
  /// Handles two cases: new/CR-overwrite vs EC→CR conversion.
  /// Ref: blob writeCRImpl() in blob/write.cc — KvCache differs in that
  ///      MetaChunk is always present (updated, not created/deleted).
  CoTask<Result<KvWriteRsp>> writeCR(KvExecutionContextWrapper &context,
                                     flat::ChainId chainId,
                                     const ChunkId &blobId,
                                     KvBlobUpdate &blob,
                                     const ETag &newEtag,
                                     const ChecksumInfo &dataChecksum,
                                     std::optional<KvCacheBlobMeta> existingMeta,
                                     std::optional<KvCacheGcInfo> existingGcInfo);

  /// Write large data as EC — unified flow for both new and overwrite.
  /// Flow: atomic(delete Meta/Data + GcChunk) → EC fragments → atomic commit.
  CoTask<Result<KvWriteRsp>> writeEC(KvExecutionContextWrapper &context,
                                     flat::ChainId chainId,
                                     uint32_t crChainIdx,
                                     const ChunkId &blobId,
                                     KvBlobUpdate &blob,
                                     const ETag &newEtag,
                                     const ChecksumInfo &dataChecksum,
                                     BlobWriteCtx &writeCtx,
                                     std::optional<KvCacheBlobMeta> existingMeta,
                                     std::optional<KvCacheGcInfo> existingGcInfo);

  /// Decide per-blob vs implicit and construct the EC group for a blob's first write attempt.
  /// The per-blob-vs-implicit choice is the deterministic two-level gate (shouldUsePerBlobEc);
  /// the group is built via allocatePerBlobEcGroup (per-blob) or buildImplicitEcGroup (implicit).
  /// Result is cached in BlobWriteCtx so every retry reuses the identical decision/group.
  Result<EcWriteDecision> decideEcWrite(const ResolvedTableConfig &config,
                                        const KvBlobUpdate &blob,
                                        flat::ChainId chainId,
                                        uint32_t crChainIdx,
                                        uint32_t ecOffsetSeed);

  /// Fail-fast before doing any work: error if more than max_tolerated_failures of the target
  /// EC chains are currently unavailable per routing.
  Result<Void> checkEcChainsAvailable(KvExecutionContextWrapper &context,
                                      const ECChainsView &ecChains,
                                      flat::ChainId chainId,
                                      const KvBlobKey &key);

  /// Takeover coverage test: does THIS write's chains (ecChains) fully cover every in-progress
  /// fragment chain of the victim writer (its implicit write when usePerBlob, plus each foreign
  /// pendingGroup)? Full coverage means each victim fragment is CAS-overwritten in place, leaving
  /// no orphan — which lets writeEC use the small overwrite_in_progress_after window.
  bool ecWriteCoversInProgressWriters(const KvCacheEcGroup &group,
                                      const ECChainsView &ecChains,
                                      flat::ChainId chainId,
                                      uint32_t ecOffsetSeed,
                                      bool usePerBlob,
                                      const ETag &newEtag,
                                      const KvCacheGcInfo &victim);

  /// Build the per-chain expectedTags (parallel to ecChains) for the EC fragment write: each
  /// chain's best guess of the etag currently on it, drawn from the committed live version and
  /// the residual/in-progress fragment sets. Best-effort — chains whose group fails to resolve
  /// are simply left empty (corrected per-fragment in round 2). See writeECFragments.
  std::vector<ETag> buildEcExpectedTags(const ECChainsView &ecChains,
                                        const KvCacheEcGroup &group,
                                        flat::ChainId chainId,
                                        uint32_t ecOffsetSeed,
                                        const std::optional<KvCacheBlobMeta> &existingMeta,
                                        const std::optional<KvCacheGcInfo> &existingGcInfo);

  /// Write EC fragments to EC chains.
  /// Tolerates up to max_tolerated_failures write failures.
  /// @param ecChains  Pre-resolved, pre-rotated k+m EC chains. Caller is responsible
  ///                  for resolving chains (via resolveEcGroup / resolveEcGroupChains) before calling.
  /// @param expectedTags  Per-chain best-guess of the etag currently on each EC chain (parallel to
  ///                  ecChains): non-empty → TagMatchOrCreate (CAS if present, create if empty);
  ///                  empty entry → FailIfExists. An empty vector means "all empty" (all FailIfExists).
  ///                  Wrong per-chain guesses are corrected per-fragment in round 2.
  CoTryTask<void> writeECFragments(KvExecutionContextWrapper &context,
                                   flat::ChainId crChainId,
                                   const ChunkId &blobId,
                                   const ETag &desiredTag,
                                   std::vector<std::pair<net::RDMABuf, ChecksumInfo>> fragments,
                                   const ECChainsView &ecChains,
                                   std::vector<ETag> expectedTags = {},
                                   const ETag &ownGcEtag = ETag(),
                                   const KvBlobKey &blobKey = {});

  /// Static EC encode helper: encode buffer[0, length) into k+m fragments, parity placed right after
  /// the data in `buffer` (ISA-L types only). Overwrites `buffer` past `length`: the zero padding of
  /// the last data fragment and the parity region (see blob::encodeFragments).
  static Result<std::vector<std::pair<net::RDMABuf, ChecksumInfo>>> ecEncode(uint64_t length,
                                                                             const EncodingArgs &encodingArgs,
                                                                             net::RDMABuf buffer);

  // --------------------------------------------------------------------------
  // Remove
  // Ref: blob/Remove.cc (removeChunksImpl)
  // --------------------------------------------------------------------------

  /// Force delete: reads CR state, dispatches to removeCR/removeEC, retries on CAS failure.
  /// Returns OK if blob does not exist (idempotent).
  CoTask<Result<KvRemoveRsp>> removeForceImpl(KvExecutionContextWrapper &context,
                                              const std::string &table,
                                              KvBlobKey &key);

  /// Conditional delete: skips readCR, uses provided metadata, returns kStaleVersion on CAS failure.
  /// Also returns kStaleVersion if blob does not exist (CAS on MetaChunk fails).
  CoTask<Result<KvRemoveRsp>> removeConditionalImpl(KvExecutionContextWrapper &context,
                                                    const std::string &table,
                                                    KvBlobInfo &target);

  // --------------------------------------------------------------------------
  // List
  // Ref: blob/ListChunks.cc, blob/ListECBlobs.cc
  // --------------------------------------------------------------------------

  /// Single blob inspect implementation.
  CoTryTask<KvBlobInspectResult> inspectImpl(KvExecutionContextWrapper &context,
                                             const std::string &table,
                                             const KvBlobKey &key,
                                             bool includeECFragments);

  /// Single blob migrate implementation (converges to the target layout in either direction).
  /// targetUsePerBlob: the layout this key should end up in (computed once by the caller via the
  /// deterministic gate).
  CoTask<Result<KvMigrateRsp>> migrateImpl(KvExecutionContextWrapper &context,
                                           const std::string &table,
                                           const KvBlobKey &key,
                                           net::RDMABuf buffer,
                                           BlobWriteCtx &writeCtx);

  /// List blobs on a chain by scanning KvMetaChunks (0x11 prefix).
  CoTryTask<KvBlobList> listBlobsImpl(KvExecutionContextWrapper &context,
                                      const std::string &table,
                                      flat::ChainId chainId,
                                      std::optional<ListCursor> cursor,
                                      uint32_t maxResults,
                                      std::optional<flat::TargetId> targetId);

  struct UnknownTableScanRange {
    ChunkId begin;
    ChunkId end;
    std::optional<ChunkId> nextRangeEnd;
  };
  Result<UnknownTableScanRange> unknownTableScanRange(const TableConfigs &tables,
                                                      KvChunkType chunkType,
                                                      std::optional<ChunkId> cursor) const;

  struct UnknownTableChunkList {
    std::shared_ptr<const EffectiveConfig> config;
    storage::ChunkMetaVector chunks;
    std::optional<ListCursor> nextCursor;
  };
  CoTryTask<UnknownTableChunkList> listUnknownTableChunks(KvChunkType chunkType,
                                                          flat::ChainId chainId,
                                                          std::optional<ListCursor> cursor,
                                                          uint32_t maxResults,
                                                          std::optional<flat::TargetId> targetId,
                                                          std::optional<uint64_t> timeout_us);

  /// Only for maintenance paths with explicit chains; leaves key-to-chain layout unset.
  ResolvedTableConfig maintenanceConfig(const EffectiveConfig &snapshot,
                                        const std::string &table,
                                        KvApiType apiType) const;

  /// List GcChunks (0x12 prefix) on a chain — Phase 1 of scanAndGC.
  /// Returns the raw GcChunk entries (blobId + gcInfo) and pagination cursor.
  struct GcEntry {
    ChunkId blobId;
    KvCacheGcInfo gcInfo;
  };
  struct GcListResult {
    std::vector<GcEntry> entries;
    std::optional<GcScanCursor> nextCursor;
  };
  CoTryTask<GcListResult> listGcChunksImpl(KvExecutionContextWrapper &context,
                                           const std::string &table,
                                           flat::ChainId chainId,
                                           std::optional<GcScanCursor> cursor,
                                           uint32_t maxBlobs);

  /// Process a single GcChunk: clean fragments and remove GcChunk if safe.
  /// @return true if the GcChunk was fully processed, false if skipped (writer still active).
  ///         Returns error on IO failure.
  CoTryTask<bool> processGcChunk(KvExecutionContextWrapper &context,
                                 flat::ChainId chainId,
                                 const ChunkId &blobId,
                                 const KvCacheGcInfo &gcInfo);

  /// Clean a GcChunk that has no active-writer suspect (implicit cleanable or no implicit, no
  /// pendingGroups): delete implicit fragments (if implicitEtag non-empty + implicitStarted) + every
  /// removingGroup, then remove the GcChunk. @return true if fully cleaned, false if preempted.
  /// Shared by GC (after promotion) and removeForce (after takeover).
  CoTryTask<bool> cleanupGcChunk(KvExecutionContextWrapper &context,
                                 flat::ChainId chainId,
                                 const ChunkId &blobId,
                                 const KvCacheGcInfo &gcInfo);

  // --------------------------------------------------------------------------
  // GC helpers
  // Ref: blob/GC.cc (startGC, removeGC, gcImpl),
  //      blob/Encode.cc (removeECFragments)
  // --------------------------------------------------------------------------

  /// Remove implicit EC fragments by ecEtag (chains obtained from CrEcMapping).
  /// Delegates to removeFragmentsOnChains, which performs a MetaChunk read for the
  /// live-version safety check (required under the relaxed Meta(EC)+GcChunk invariant).
  /// @param ownGcEtag  The caller's GcChunk etag — used to detect preemption by a concurrent writer.
  /// @return true if fragments were cleaned and it is safe to remove the GcChunk; false if a
  ///         concurrent change interrupted cleanup (see removeFragmentsOnChains for the exact cases).
  CoTryTask<bool> removeECFragmentsForImplicitGroup(KvExecutionContextWrapper &context,
                                                    flat::ChainId crChainId,
                                                    const ChunkId &blobId,
                                                    const ETag &ecEtag,
                                                    const ETag &ownGcEtag,
                                                    const KvBlobKey &blobKey = {});

  /// Core fragment deletion over a resolved chain set.
  /// Round 1: exact CAS(expectedTag=ecEtag). Round 2: for fragments whose etag differs,
  /// read the current MetaChunk and force-delete only those whose actual etag != metaEtag
  /// (i.e. not the live version) — this avoids deleting fragments shared via overlapping
  /// chains with a newer committed version. Shared by implicit and explicit-group paths.
  ///
  /// Return semantics — three distinct outcomes:
  ///   - true:  fragments cleaned (or already gone); the caller may safely remove the GcChunk.
  ///   - false: this GC attempt lost a race to concurrent activity and did NOT remove anything
  ///            unsafe; the GcChunk is left intact for a later GC pass to retry. Two such cases:
  ///            (a) the GcChunk was removed or its gcEtag changed (ownership lost to another actor);
  ///            (b) a fragment's etag changed between the round-1 read and the round-2 force-delete
  ///                (a concurrent writer rewrote the slot; the CAS failed so nothing was clobbered).
  ///   - error: an unexpected/hard failure (e.g. storage error) — propagate it.
  CoTryTask<bool> removeFragmentsOnChains(KvExecutionContextWrapper &context,
                                          flat::ChainId crChainId,
                                          const ChunkId &blobId,
                                          const ECChainsView &chains,
                                          const ETag &ecEtag,
                                          const ETag &ownGcEtag,
                                          const KvBlobKey &blobKey = {});

  /// Delete the fragments of one explicit EC group, located via the group's own chain table.
  /// @return true if fragments were cleaned and it is safe to remove the GcChunk; false if a
  ///         concurrent change interrupted cleanup (see removeFragmentsOnChains for the exact cases).
  CoTryTask<bool> removeECFragmentsForGroup(KvExecutionContextWrapper &context,
                                            flat::ChainId crChainId,
                                            const ChunkId &blobId,
                                            const KvCacheEcGroup &gcGroup,
                                            const ETag &ownGcEtag,
                                            const KvBlobKey &blobKey = {});

  /// Remove GcChunk with CAS.
  CoTryTask<void> removeGC(KvExecutionContextWrapper &context,
                           flat::ChainId chainId,
                           const ChunkId &blobId,
                           const KvCacheGcInfo &gcInfo,
                           const KvBlobKey &blobKey = {});

  // --------------------------------------------------------------------------
  // Reconstruct-on-read
  // Ref: blob/Reconstruct.cc (reconstructImpl) — blob uses a separate
  //      batchReconstruct API; KvCache does inline reconstruct during read.
  // --------------------------------------------------------------------------

  /// Shared gate for best-effort reconstruct-on-read, called by readEC / readECWithFullScan
  /// when the read saw at least one definitive fragment failure. Records
  /// num_ec_reconstruct_needed, then applies the enable_reconstruct_on_read probability,
  /// write-bandwidth and read-deadline gates (each recording its skip metric) before
  /// invoking reconstructOnRead. Reconstruct failures are logged, never propagated.
  CoTask<void> maybeReconstructOnRead(KvExecutionContextWrapper &context,
                                      flat::ChainId crChainId,
                                      const ChunkId &blobId,
                                      const KvBlobKey &blobKey,
                                      const KvCacheBlobMeta &meta,
                                      net::RDMABuf buffer,
                                      const ResolvedEcGroup &ecGroup,
                                      const std::vector<ECFragmentState> &fragmentStates);

  /// Best-effort repair of missing/inconsistent EC fragments after a successful read.
  /// Writes back correct fragment data using CAS. Failures do not affect read result.
  CoTryTask<void> reconstructOnRead(KvExecutionContextWrapper &context,
                                    flat::ChainId crChainId,
                                    const ChunkId &blobId,
                                    const KvBlobKey &blobKey,
                                    const KvCacheBlobMeta &meta,
                                    net::RDMABuf buffer,
                                    const ResolvedEcGroup &ecGroup,
                                    const std::vector<ECFragmentState> &fragmentStates);

  /// Best-effort cleanup of a permanently unrecoverable EC blob (unavailable fragments > m).
  /// Step 1 (atomic delete MetaChunk + create GcChunk) is always executed unconditionally.
  /// Step 2-3 (fragment cleanup + GcChunk removal) are gated by sideEffectSkipThreshold —
  /// if deadline is too tight, they are skipped and left for background GC.
  CoTryTask<void> cleanupUnrecoverableBlob(KvExecutionContextWrapper &context,
                                           flat::ChainId crChainId,
                                           const ChunkId &blobId,
                                           const KvBlobKey &blobKey,
                                           const KvCacheBlobMeta &meta,
                                           const std::vector<ECFragmentState> &fragmentStates,
                                           Duration sideEffectSkipThreshold);

  // --------------------------------------------------------------------------
  // Batch transaction helper
  // Ref: blob startTransactions() in blob/StorageClientBlobImpl.h
  // --------------------------------------------------------------------------

  /// Build the effective UserInfo for a table operation, applying per-table uid from config.
  flat::UserInfo effectiveUserInfo(const ResolvedTableConfig &config) const {
    flat::UserInfo ui;
    if (config.uid) {
      ui.uid = *config.uid;
    }
    return ui;
  }

  /// Resolve a retry duration: zero means "use storage client default".
  /// Mirrors RetryConfig::mergeWith behavior for zero-valued fields.
  Duration resolveRetryDuration(Duration current) const {
    return (current == Duration::zero()) ? storageConfig_.retry().max_retry_time() : current;
  }

  /// Resolve, then cap with timeout: resolve zero to storage default, then min(resolved, cap).
  /// Shared by startTransactions and checkFastPath to ensure consistent timeout behavior.
  Duration capRetryDuration(Duration current, Duration cap) const {
    return std::min(resolveRetryDuration(current), cap);
  }

  /// Build ReadOptions from kvConfig_.read_retry(), applying timeout_us cap if present.
  /// Shared by startTransactions and checkFastPath.
  ReadOptions buildReadOptions(bool enableChecksum, std::optional<uint64_t> timeout_us) const {
    ReadOptions opts;
    opts.set_enableChecksum(enableChecksum);
    opts.retry().set_init_wait_time(kvConfig_.read_retry().init_wait_time());
    opts.retry().set_max_wait_time(kvConfig_.read_retry().max_wait_time());
    opts.retry().set_max_retry_time(kvConfig_.read_retry().max_retry_time());
    if (timeout_us.has_value() && *timeout_us > 0) {
      auto cap = Duration(std::chrono::microseconds(*timeout_us));
      opts.retry().set_max_retry_time(capRetryDuration(opts.retry().max_retry_time(), cap));
    }
    return opts;
  }

  /// Build outer retry config for checkFastPath, consistent with sendOpsWithRetry's
  /// config_.retry().mergeWith(options.retry()) pattern: zero fields resolve to storage defaults.
  ExponentialBackoffRetry buildOuterRetry(std::optional<uint64_t> timeout_us) const {
    const auto &storageRetry = storageConfig_.retry();
    auto txnRetry = kvConfig_.txn_retry();
    auto initWait =
        (txnRetry.init_wait_time() == Duration::zero()) ? storageRetry.init_wait_time() : txnRetry.init_wait_time();
    auto maxWait =
        (txnRetry.max_wait_time() == Duration::zero()) ? storageRetry.max_wait_time() : txnRetry.max_wait_time();
    auto maxRetry = resolveRetryDuration(txnRetry.max_retry_time());
    if (timeout_us.has_value() && *timeout_us > 0) {
      maxRetry = std::min(maxRetry, Duration(std::chrono::microseconds(*timeout_us)));
    }
    return ExponentialBackoffRetry(initWait.asMs(), maxWait.asMs(), maxRetry.asMs());
  }

  /// Build ReadOptions for check, using check_read_retry with fallback to read_retry.
  ReadOptions buildCheckReadOptions(bool enableChecksum, std::optional<uint64_t> timeout_us) const {
    auto checkRetry = kvConfig_.read_retry().mergeWith(kvConfig_.check_read_retry());
    ReadOptions opts;
    opts.set_enableChecksum(enableChecksum);
    opts.retry().set_init_wait_time(checkRetry.init_wait_time());
    opts.retry().set_max_wait_time(checkRetry.max_wait_time());
    opts.retry().set_max_retry_time(checkRetry.max_retry_time());
    if (timeout_us.has_value() && *timeout_us > 0) {
      auto cap = Duration(std::chrono::microseconds(*timeout_us));
      opts.retry().set_max_retry_time(capRetryDuration(opts.retry().max_retry_time(), cap));
    }
    return opts;
  }

  /// Build outer retry for check, using check_txn_retry with fallback to txn_retry.
  ExponentialBackoffRetry buildCheckOuterRetry(std::optional<uint64_t> timeout_us) const {
    const auto &storageRetry = storageConfig_.retry();
    auto checkTxnRetry = kvConfig_.txn_retry().mergeWith(kvConfig_.check_txn_retry());
    auto initWait = (checkTxnRetry.init_wait_time() == Duration::zero()) ? storageRetry.init_wait_time()
                                                                         : checkTxnRetry.init_wait_time();
    auto maxWait = (checkTxnRetry.max_wait_time() == Duration::zero()) ? storageRetry.max_wait_time()
                                                                       : checkTxnRetry.max_wait_time();
    auto maxRetry = resolveRetryDuration(checkTxnRetry.max_retry_time());
    if (timeout_us.has_value() && *timeout_us > 0) {
      maxRetry = std::min(maxRetry, Duration(std::chrono::microseconds(*timeout_us)));
    }
    return ExponentialBackoffRetry(initWait.asMs(), maxWait.asMs(), maxRetry.asMs());
  }

  static folly::Unexpected<Status> toTransactionError(const Status status) {
    switch (status.code()) {
      case StorageClientCode::kChunkETagMismatch:
      case StorageClientCode::kChunkAlreadyExists:
        return makeError(StorageClientCode::kTxnWaitAndRetry, status.message());
      default:
        return makeError(status);
    }
  }

  /// Per-API transaction policy: which CR-chain resolution and retry profile overrides an API needs.
  /// std::nullopt override → use the KvCacheClientConfig defaults. Returned by txnPolicyForApi.
  struct ApiTxnPolicy {
    using RetryRef = std::reference_wrapper<const storage::client::RetryOptions>;
    bool resolveCrChains = false;
    std::optional<RetryRef> writeRetryOverride;
    std::optional<RetryRef> readRetryOverride;
    std::optional<RetryRef> txnRetryOverride;
  };

  /// Single source of truth mapping each API to its CR-chain + retry policy (see KvCacheClient.cc).
  ApiTxnPolicy txnPolicyForApi(KvApiType apiType) const;

  /// Build the TransactionOptions for a batch: merge the policy's retry overrides over the config
  /// defaults, cap all max_retry_time by timeout_us, and set the read/write checksum flags.
  txn::TransactionOptions buildTxnOptions(const ApiTxnPolicy &policy,
                                          bool enableChecksumOnRead,
                                          std::optional<uint64_t> timeout_us) const;

  /// Wraps each element in ops into a transaction with context and calls batchTransaction.
  /// @param Op             Operation type.
  /// @param Ret            Result value type (default Void).
  /// @param Func           Callable: CoTask<Result<Ret>>(KvExecutionContextWrapper&, Op&)
  /// @param ops            Span of operations.
  /// @param func           The callable.
  /// @param descFunc       Callable: std::string(const Op&) producing a per-op log description.
  /// @param config         Resolved table config — source of userInfo, ioTagCache, maxMetaChunkSize, etc.
  /// @param apiType        Which public API; selects ioTagCache and the per-API policy (txnPolicyForApi).
  /// @param timeout_us     Optional hard cap on all retry max_retry_time values.
  /// @param resolveCrChains False only for maintenance callers that require explicit chains on every operation.
  /// @return Vector of Result<Ret>, one per op.
  ///
  /// Everything except the per-op work (ops/func/descFunc) and the runtime timeout is derived from
  /// `config` + `apiType`: userInfo, ioTagCache, maxMetaChunkSize, the read-checksum toggle (only the
  /// kRead/kCheck APIs honor config.enable_checksum_on_read — every other API always verifies read
  /// checksums, since its internal reads are correctness-critical), whether to resolve CR chains, and
  /// the per-API retry profile overrides (see txnPolicyForApi — the single source of truth for that policy).
  template <typename Op, typename Ret = Void, typename Func, typename DescFunc = std::nullptr_t>
  CoTask<std::vector<Result<Ret>>> startTransactions(std::span<Op> ops,
                                                     Func func,
                                                     DescFunc descFunc,
                                                     const ResolvedTableConfig &config,
                                                     KvApiType apiType,
                                                     std::optional<uint64_t> timeout_us = std::nullopt,
                                                     bool resolveCrChains = true) {
    auto userInfo = effectiveUserInfo(config);
    const IOTagCache &ioTagCache = config.ioTagCaches[static_cast<size_t>(apiType)];
    const bool enableChecksumOnRead =
        (apiType == KvApiType::kRead || apiType == KvApiType::kCheck) ? config.enable_checksum_on_read : true;

    // Per-API CR-chain + retry policy, and the resulting transaction options (retry profiles merged,
    // timeout cap applied, checksum set) — both are non-templated machinery (see KvCacheClient.cc).
    const ApiTxnPolicy policy = txnPolicyForApi(apiType);
    const auto txnOptions = buildTxnOptions(policy, enableChecksumOnRead, timeout_us);

    // Resolve CR chains once at entry point (key→chain paths only). The routing handle is kept
    // alive for the whole call so the chains span stays valid across the contexts/transactions.
    std::shared_ptr<const hf3fs::client::RoutingInfo> routing;
    const std::vector<flat::ChainId> *crChains = nullptr;
    if (policy.resolveCrChains && resolveCrChains) {
      routing = txnClient_->getCurrentRoutingInfo();
      const auto *chainTable = routing->raw()->getChainTable(config.cr_chain_table_id, config.cr_chain_table_version);
      if (!chainTable) {
        co_return std::vector<Result<Ret>>(ops.size(),
                                           MAKE_ERROR_F(StorageClientCode::kRoutingError,
                                                        "CR chain table not found, tableId={} version={}",
                                                        config.cr_chain_table_id,
                                                        config.cr_chain_table_version));
      }
      crChains = &chainTable->chains;
    }

    std::vector<Result<Ret>> results(ops.size(), makeError(StorageClientCode::kNotInitialized));

    std::vector<txn::Transaction> transactions;
    transactions.reserve(ops.size());

    // Create contexts outside the lambda so that randomSeed stays stable across retries.
    std::vector<KvExecutionContextWrapper> contexts;
    contexts.reserve(ops.size());

    for (size_t i = 0; i < ops.size(); i++) {
      contexts.emplace_back(*txnClient_, userInfo, txnOptions, config, ioTagCache);
      contexts[i].crChains = crChains;
      contexts[i].maxMetaChunkSize = config.max_meta_chunk_size;
      transactions.push_back(txnClient_->createTransaction(
          [&ops, &func, &contexts, &results, &ioTagCache, i, iter = 0](txn::ExecutionContext &ctx,
                                                                       txn::Transaction &) mutable -> CoTryTask<Void> {
            contexts[i].ctx = &ctx;
            // Layer 2: per-transaction latency and retry tracking
            monitor::ScopedLatencyWriter txnLat(txn_latency, ioTagCache.opTagSet);
            if (iter > 0) {
              num_txn_retries.addSample(1, ioTagCache.opTagSet);
            }
            iter++;
            contexts[i].chunkIO.reset();

            auto result = co_await func(contexts[i], ops[i]);
            contexts[i].chunkIO.flush(contexts[i].ioTagCache);
            results[i] = std::move(result);
            if (results[i]) {
              co_return Void{};
            } else {
              // Record the error that caused the retry before propagating
              num_txn_retry_errors.addSample(1, errorTagSet(ioTagCache.opTagSet, results[i].error().code()));
              co_return toTransactionError(results[i].error());
            }
          },
          [&]() -> std::string {
            if constexpr (std::is_same_v<DescFunc, std::nullptr_t>) {
              return {};
            } else {
              return descFunc(ops[i]);
            }
          }()));
    }

    co_await txnClient_->batchTransaction({transactions.begin(), transactions.end()}, userInfo, txnOptions);

    // Log final transaction failures — the txn client only logs at DBG3 level.
    if (kvConfig_.enable_log_txn_failure()) {
      for (size_t i = 0; i < results.size(); i++) {
        if (!results[i]) {
          auto errCode = results[i].error().code();
          if (errCode == StorageClientCode::kBlobAlreadyExists &&
              !kvConfig_.enable_log_txn_failure_blob_already_exists()) {
            continue;
          }
          if (errCode == StorageClientCode::kChunkAccessTimestampMismatch &&
              !kvConfig_.enable_log_txn_failure_access_time_mismatch()) {
            continue;
          }
          const auto message = [&](std::string_view prefix) {
            if constexpr (std::is_same_v<DescFunc, std::nullptr_t>) {
              return fmt::format("{} [{}] error={}", prefix, i, results[i].error());
            } else {
              return fmt::format("{} {} error={}", prefix, descFunc(ops[i]), results[i].error());
            }
          };
          if (errCode == StorageClientCode::kWriteConflict) {
            // Another writer still holds this key, so the client declines the overwrite instead of retrying.
            // This is normal under concurrency, so WARN rather than ERR.
            XLOG(WARN, message("Transaction failed:"));
          } else {
            // kChunkAlreadyExists triggers transaction retries; a final failure is logged as ERR.
            XLOG(ERR, message("Transaction failed after all retries:"));
          }
        }
      }
    }

    co_return results;
  }

  // --------------------------------------------------------------------------
  // Chain mapping helpers
  // Ref: blob CrEcMapping in blob/StorageClientBlobImpl.h
  // --------------------------------------------------------------------------

  /// Compute CR chain for a KvBlobKey using internal hash mapping.
  /// Note: No blob client equivalent — blob client receives chain mapping from
  ///       external caller. KvCache computes key→CR chain internally via hash.
  Result<CrChainSelection> getCRChain(const std::string &table,
                                      const KvBlobKey &key,
                                      const ResolvedTableConfig &config,
                                      const std::vector<flat::ChainId> &crChains);

  // --------------------------------------------------------------------------
  // CrEcMapping — reuses blob client pattern
  // Ref: blob CrEcMapping in blob/StorageClientBlobImpl.h
  // --------------------------------------------------------------------------

  struct CrEcMapping {
    struct MappingInfo {
      flat::ChainTableId ecTableId;
      flat::ChainTableVersion ecTableVersion;
      uint32_t ecGroupId;
      erasure_coding::EncodingArgs encodingArgs;
    };

    std::unordered_map<flat::CrEcMappingId, flat::CrEcMappingInfo> mappings;
    std::unordered_map<flat::ChainId, MappingInfo> chainsMapping;

    bool needUpdate(const std::shared_ptr<flat::RoutingInfo> routing);
    static Result<std::shared_ptr<CrEcMapping>> create(std::shared_ptr<const flat::RoutingInfo> routing);
  };

  /// Resolve the EC group to use for reading a blob, hiding implicit-vs-new details.
  /// Explicit meta.ec_groups are used directly; an empty ec_groups (implicit
  /// group) is synthesized from the global CrEcMapping. Randomly picks one group when
  /// several exist, then resolves its chains from the chain table.
  /// Returns an owning, ecOffset-rotated view.
  Result<ResolvedEcGroup> resolveReadEcGroup(flat::ChainId crChainId, const KvCacheBlobMeta &meta);

  /// Allocate a per-blob EC group from the chain table specified in config.
  /// Deterministic placement uses the CR index and, when spreading, the blob key.
  Result<KvCacheEcGroup> allocatePerBlobEcGroup(const ResolvedTableConfig &config,
                                                const std::string &key,
                                                uint32_t crChainIdx,
                                                uint32_t ecOffsetSeed);

  /// Build the implicit EC group for a CR chain from the live CrEcMapping (load + find).
  /// Layout source depends on `meta`:
  ///   - meta == nullptr (write/GC): derive k/encoding from the mapping's encodingArgs and
  ///     ecOffset from `ecOffsetSeed` (seed % (k+m)).
  ///   - meta != nullptr (read): use the blob's persisted meta.implicit* (k/encoding/ecOffset)
  ///     so the read reproduces the exact layout the blob was written with; `ecOffsetSeed` is ignored.
  /// Group only — chains are resolved separately via resolveEcGroup.
  Result<KvCacheEcGroup> buildImplicitEcGroup(flat::ChainId crChainId,
                                              const KvCacheBlobMeta *meta = nullptr,
                                              uint32_t ecOffsetSeed = 0);

  /// Resolve a KvCacheEcGroup into a ResolvedEcGroup (k+m chains pre-rotated by ecOffset
  /// + the group). The single "group → resolved" step shared by read and write paths.
  Result<ResolvedEcGroup> resolveEcGroup(KvCacheEcGroup group);

  /// One-shot implicit resolve for the write path: buildImplicitEcGroup + resolveEcGroup.
  /// For callers that already know the group is implicit (overwrite coverage checks).
  Result<ResolvedEcGroup> resolveImplicitWriteEcGroup(flat::ChainId crChainId, uint32_t ecOffsetSeed);

  /// Build a KvCacheEcGroup from a CrEcMapping entry plus per-blob parameters.
  /// Shared by read, write, and GC implicit paths.
  static Result<KvCacheEcGroup> synthesizeImplicitEcGroup(const CrEcMapping::MappingInfo &info,
                                                          uint8_t dataFragments,
                                                          EncodingType encoding,
                                                          uint8_t ecOffset);

  /// Resolve the k+m EC chains of an explicit KvCacheEcGroup from its own chain table
  /// (ecChainStart = (k+m) * ecGroupId) as a zero-copy view, pre-rotated by ecOffset.
  /// Shared by read, write, and GC paths.
  Result<ECChainsView> resolveEcGroupChains(const KvCacheEcGroup &group);

  // --------------------------------------------------------------------------
  // Member variables
  // --------------------------------------------------------------------------

  hf3fs::client::ICommonMgmtdClient &mgmtdClient_;
  ClientId clientId_;
  std::unique_ptr<txn::StorageClientTxn> txnClient_;
  folly::atomic_shared_ptr<CrEcMapping> crEcMapping_;
  const KvCacheClientConfig &kvConfig_;
  folly::atomic_shared_ptr<EffectiveConfig> effectiveConfig_;
  std::unique_ptr<config::ConfigCallbackGuard> onConfigUpdated_;
  const StorageClient::Config &storageConfig_;

  // Reconstruct-on-read write bandwidth limiter (shared across all tables).
  TokenBucketRateLimiter reconstructWriteLimiter_;
};

}  // namespace hf3fs::kvcache
