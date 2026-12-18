#pragma once

#include <cstdint>
#include <fmt/format.h>
#include <folly/logging/xlog.h>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "client/storage/blob/ErasureCode.h"
#include "common/serde/Serde.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "common/utils/TagsMap.h"
#include "common/utils/UtcTime.h"
#include "common/utils/Uuid.h"
#include "common/utils/Varint32.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/storage/ChunkIdPrefix.h"
#include "fbs/storage/Common.h"

namespace hf3fs::kvcache {

using hf3fs::storage::AccessTimestamp;
using hf3fs::storage::ChecksumInfo;
using hf3fs::storage::ChecksumType;
using hf3fs::storage::ChunkId;
using hf3fs::storage::ChunkIdRange;
using hf3fs::storage::ETag;
using hf3fs::storage::IOResult;
using hf3fs::storage::client::blob::EncodingArgs;
using hf3fs::storage::client::blob::EncodingType;
using hf3fs::storage::client::blob::ErasureCodeFactory;
using hf3fs::storage::client::blob::IErasureCode;
using hf3fs::storage::client::blob::IErasureCodePtr;

// ============================================================================
// KvChunkType — Chunk type prefix for KvCache (0x10~0x13, distinct from blob's 0x00~0x03)
// ============================================================================

/// Internal implementation details — not part of the public API.
namespace detail {

enum KvChunkType : uint8_t {
  KvDataChunk = 0x10,        // Small data storage (CR state)
  KvMetaChunk = 0x11,        // Blob metadata (always exists)
  KvGcChunk = 0x12,          // GC tracking info (during EC transitions)
  KvECFragmentChunk = 0x13,  // EC-encoded data fragments
};

// Bound to the central chunk id prefix registry (fbs/storage/ChunkIdPrefix.h).
static_assert(KvDataChunk == static_cast<uint8_t>(storage::ChunkIdPrefix::KvData));
static_assert(KvMetaChunk == static_cast<uint8_t>(storage::ChunkIdPrefix::KvMeta));
static_assert(KvGcChunk == static_cast<uint8_t>(storage::ChunkIdPrefix::KvGC));
static_assert(KvECFragmentChunk == static_cast<uint8_t>(storage::ChunkIdPrefix::KvEC));

// ============================================================================
// Chunk ID helper functions (adapted for 0x10 prefix)
// ============================================================================

/// Returns [begin, end) range for KvDataChunk IDs.
inline std::pair<ChunkId, ChunkId> kvBlobIdRange() {
  return {ChunkId(std::string(1, KvChunkType::KvDataChunk)), ChunkId(std::string(1, KvChunkType::KvDataChunk + 1))};
}

/// Returns [begin, end) range for KvECFragmentChunk IDs.
inline std::pair<ChunkId, ChunkId> kvEcFragmentChunkRange() {
  return {ChunkId(std::string(1, KvChunkType::KvECFragmentChunk)),
          ChunkId(std::string(1, KvChunkType::KvECFragmentChunk + 1))};
}

/// Returns [begin, end) range for KvMetaChunk IDs (0x11 prefix).
inline std::pair<ChunkId, ChunkId> kvMetaChunkRange() {
  return {ChunkId(std::string(1, KvChunkType::KvMetaChunk)), ChunkId(std::string(1, KvChunkType::KvMetaChunk + 1))};
}

/// Checks if chunkId starts with KvDataChunk prefix (0x10).
inline bool isKvBlobId(const ChunkId &chunkId) {
  return !chunkId.data().empty() && static_cast<uint8_t>(chunkId.data()[0]) == KvChunkType::KvDataChunk;
}

/// Extracts the blob ID by replacing the first byte with KvDataChunk prefix.
inline ChunkId getKvBlobId(const ChunkId &chunkId) {
  XLOGF_IF(FATAL, chunkId.data().empty(), "BUG: empty chunkId");
  auto blobId = chunkId.data();
  blobId[0] = KvChunkType::KvDataChunk;
  return ChunkId(std::move(blobId));
}

/// Constructs a chunk ID with specific KvChunkType from a KvDataChunk-prefixed blob ID.
inline ChunkId getKvChunkId(const ChunkId &blobId, KvChunkType chunkType) {
  XLOGF_IF(FATAL, !isKvBlobId(blobId), "BUG: not a kv blob id");
  auto id = blobId.data();
  id[0] = chunkType;
  return ChunkId(std::move(id));
}

}  // namespace detail

// Re-export internal types used extensively in implementation.
using detail::getKvBlobId;
using detail::getKvChunkId;
using detail::isKvBlobId;
using detail::kvBlobIdRange;
using detail::KvChunkType;
using detail::kvEcFragmentChunkRange;
using detail::kvMetaChunkRange;
using detail::KvChunkType::KvDataChunk;
using detail::KvChunkType::KvECFragmentChunk;
using detail::KvChunkType::KvGcChunk;
using detail::KvChunkType::KvMetaChunk;

// ============================================================================
// StorageType — CR vs EC
// ============================================================================

enum class StorageType : uint8_t {
  CR = 0,  // Data stored in KvDataChunk
  EC = 1,  // Data stored in KvECFragmentChunks
};

// Per-blob EC group: records the EC location of a blob's fragments, replacing the
// global crEcMapping for flexible scaling. A blob may hold multiple groups (multi-replica
// for load balancing). When ec_groups is empty and storageType==EC, the blob uses
// an implicit group whose position is determined by the global CrEcMapping.

struct KvCacheEcGroup {
  SERDE_STRUCT_FIELD(ecChainTable, Varint32{0});
  SERDE_STRUCT_FIELD(ecChainTableVer, Varint32{0});
  SERDE_STRUCT_FIELD(ecDataFragments, uint8_t(0));
  SERDE_STRUCT_FIELD(ecParityFragments, uint8_t(0));
  SERDE_STRUCT_FIELD(ecGroupId, Varint32{0});
  // Per-blob rotation offset within the group's k+m chains (0 = no rotation).
  // Fragment i lives on chain[(i + ecOffset) % (k+m)].
  SERDE_STRUCT_FIELD(ecOffset, uint8_t(0));
  // Erasure-coding scheme for this group. Self-describing so a blob may hold
  // multiple EC groups encoded differently.
  SERDE_STRUCT_FIELD(ecEncoding, EncodingType());
  // CAS etag of this group's fragments. Its meaning differs by where the group is stored:
  //
  //   - In KvCacheBlobMeta.ec_groups (a live blob's committed groups): normally LEFT EMPTY. An EC
  //     fragment is written under the same etag as its MetaChunk, so a committed group's fragment etag
  //     is just meta.etag — storing it here would be redundant. The read path falls back to meta.etag
  //     when this is empty (and the synthesized implicit group never carries one). The field is
  //     reserved only for a future blob whose groups were written at different times with diverging
  //     etags (e.g. multi-replica).
  //   - In KvCacheGcInfo.pendingGroups / removingGroups (groups tracked for cleanup): REQUIRED and
  //     authoritative — it is the CAS etag the GC/delete path uses to remove the fragments, and the
  //     reason this field exists at all.
  //
  // Kept as the last serde field per the "append only" rule.
  SERDE_STRUCT_FIELD(etag, ETag());

 public:
  size_t totalFragments() const { return (size_t)ecDataFragments + ecParityFragments; }

  /// Return a copy of this group tagged with `e`. Used to pair a group with its fragments' etag when
  /// recording it in a GcChunk's pending/removing groups.
  KvCacheEcGroup withEtag(ETag e) const {
    KvCacheEcGroup g = *this;
    g.etag = std::move(e);
    return g;
  }

  EncodingArgs encodingArgs() const {
    return EncodingArgs{
        .encodingType = ecEncoding,
        .dataFragments = ecDataFragments,
        .parityFragments = ecParityFragments,
        .wordSize = 8,
    };
  }

  /// Whether two groups are the SAME EC group — identical (ecChainTable, ecChainTableVer,
  /// ecDataFragments, ecParityFragments, ecGroupId). This is the group's identity/placement; ecOffset
  /// (only rotates fragment→chain assignment within the batch), ecEncoding and etag are attributes, not
  /// identity, and are intentionally NOT compared.
  ///
  /// Directional guarantee (the whole point): a TRUE result GUARANTEES the two groups resolve to the
  /// same batch of physical chains (no false positive — same table@ver + same groupId + same k/m ⇒ same
  /// k+m chains). A FALSE result does NOT prove they are disjoint: different (ecChainTable,
  /// ecChainTableVer) can still resolve to the same physical chains (the chain-table→chain mapping is
  /// neither injective nor predictable here), so this has false negatives. Therefore it is an
  /// OPTIMIZATION / diagnostic only — never rely on it to prove two groups are disjoint. Correctness
  /// under chain overlap is guaranteed solely by the GC Meta-reference check (removeFragmentsOnChains
  /// round 2), which refuses to delete any fragment whose actual etag equals the live
  /// MetaChunk etag. sameEcGroup only lets us skip the obvious same-table same-groupId case to avoid
  /// needless GC churn and a benign cross-check trip.
  bool sameEcGroup(const KvCacheEcGroup &o) const {
    return ecChainTable.value == o.ecChainTable.value && ecChainTableVer.value == o.ecChainTableVer.value &&
           ecDataFragments == o.ecDataFragments && ecParityFragments == o.ecParityFragments &&
           ecGroupId.value == o.ecGroupId.value;
  }
};

// ============================================================================
// KvCacheBlobMeta — Blob metadata (stored in KvMetaChunk, always present)
//
// SERDE compatibility: binary serialization is positional (field order matters).
// After launch, only APPEND new fields at the end. Do NOT delete or insert
// fields in the middle — this would break deserialization of existing data.
// ============================================================================

struct KvCacheBlobMeta {
  // --- Core fields ---
  SERDE_STRUCT_FIELD(length, uint64_t(0));
  SERDE_STRUCT_FIELD(checksum, uint32_t(0));
  SERDE_STRUCT_FIELD(storageType, StorageType::CR);

  // --- EC encoding parameters for the IMPLICIT (mapping-based) group only ---
  // Authoritative only when storageType == EC AND ec_groups is empty (implicit blob). For per-blob
  // blobs each KvCacheEcGroup in ec_groups is self-describing; these mirror group[0] but are never
  // read on the per-blob path (see resolveReadEcGroup). Named implicit* to make that scope explicit.
  SERDE_STRUCT_FIELD(implicitEncoding, EncodingType());
  SERDE_STRUCT_FIELD(implicitDataFragments, uint8_t(0));
  SERDE_STRUCT_FIELD(implicitEcOffset, uint8_t(0));  // EC chain rotation offset (0 = no rotation)

  // --- Tree structure fields ---
  SERDE_STRUCT_FIELD(root, std::string());        // Root key of the tree
  SERDE_STRUCT_FIELD(depth, uint32_t(0));         // Depth in the tree (root node depth=0)
  SERDE_STRUCT_FIELD(parentKey, std::string());   // Parent key (empty string means no parent, i.e. root node)
  SERDE_STRUCT_FIELD(parentEtag, std::string());  // Parent's etag at write time (reserved, not yet used)

  // --- Business fields ---
  // User-defined attributes. A TagsMap keeps map semantics but stores the tags as a flat vector of
  // pairs (insertion-ordered, no per-element node allocation); serde serialization is binary- and
  // readable-format compatible with the std::map used historically, so old on-disk data keeps parsing.
  //
  // Tags are written as-is and TagsMap does NOT deduplicate — the writer must guarantee unique keys.
  SERDE_STRUCT_FIELD(userAttrs, TagsMap{});

  // An EC blob with empty ec_groups uses the implicit group from the global CR-to-EC mapping.
  // KvCacheClient::resolveReadEcGroup synthesizes that group on read and uses explicit groups as stored.
  SERDE_STRUCT_FIELD(ec_groups, std::vector<KvCacheEcGroup>{});

 public:
  // Non-serialized fields (populated from IOResult / ChunkMeta after deserialization)
  ETag etag;
  UtcTime createTime;  // From IOResult.timestamp / ChunkMeta.timestamp
  AccessTimestamp accessTimestamp;
  uint32_t accessCount = 0;
  std::optional<IOResult> ioresult;

  /// Deserialize from IOResult (after reading KvMetaChunk).
  /// NOTE: checksum verification is NOT done here — the storage client already verifies
  /// via ReadIO::verifyChecksum() when enableChecksum(true) is set.
  Result<Void> deserialize(flat::ChainId chainId, const ChunkId &blobId, IOResult ioresult) {
    auto result = serde::deserialize(*this, ioresult.allocatedBuf);
    if (!result) {
      XLOGF(CRITICAL, "Failed to deserialize KvCacheBlobMeta {}@{}, checksum {}", blobId, chainId, ioresult.checksum);
      return makeError(StorageClientCode::kDataCorruption, "failed to deserialize kvcache meta");
    }
    this->etag = ioresult.etag;
    this->createTime = ioresult.timestamp;
    this->accessTimestamp = ioresult.accessTimestamp;
    this->accessCount = ioresult.accessCount;
    this->ioresult = std::move(ioresult);
    return Void{};
  }

  /// Deserialize from ChunkMeta (inline data from listChunks).
  /// NOTE: checksum IS verified here because the storage client does NOT verify
  /// checksums in the listChunks path — this is the only verification point.
  Result<Void> deserializeFromChunkMeta(flat::ChainId chainId, const storage::ChunkMeta &chunkMeta) {
    auto checksum = ChecksumInfo::create(chunkMeta.checksum.type,
                                         (const uint8_t *)chunkMeta.inlineData.data(),
                                         chunkMeta.inlineData.size());
    if (chunkMeta.checksum != checksum) {
      XLOGF(DFATAL, "KvCacheBlobMeta listChunks {}@{}, checksum mismatch", chunkMeta.chunkId, chainId);
      return makeError(StorageClientCode::kDataCorruption, "kvcache meta checksum mismatch");
    }
    storage::UInt8Vector buf((uint8_t *)chunkMeta.inlineData.data(), chunkMeta.inlineData.size());
    auto result = serde::deserialize(*this, buf);
    if (!result) {
      XLOGF(CRITICAL, "Failed to deserialize KvCacheBlobMeta from listChunks {}@{}", chunkMeta.chunkId, chainId);
      return makeError(StorageClientCode::kDataCorruption, "failed to deserialize kvcache meta");
    }
    this->etag = chunkMeta.etag;
    this->createTime = chunkMeta.timestamp;
    this->accessTimestamp = chunkMeta.accessTimestamp;
    this->accessCount = chunkMeta.accessCount;
    return Void{};
  }

  /// True iff this blob carries a per-blob EC group (storageType==EC AND ec_groups non-empty).
  /// Empty ec_groups under EC means the implicit (mapping-based) group. Single source of truth
  /// for the per-blob vs implicit discriminator used across read/check/write rollback paths.
  bool isPerBlobEc() const { return storageType == StorageType::EC && !ec_groups.empty(); }

  /// Compute the length of each EC fragment for a given data-fragment count k.
  /// k comes from the EC group used to read (see KvCacheClient::ResolvedEcGroup);
  /// length is blob-level so the fragment length is ALIGN_UPPER(length, k) / k.
  uint32_t fragmentLength(uint8_t k) const {
    XLOGF_IF(FATAL, !k, "Invalid EC args");
    return ALIGN_UPPER(length, k) / k;
  }

  /// Factory method for CR storage type.
  static KvCacheBlobMeta createCR(uint64_t length,
                                  uint32_t checksum,
                                  const std::string &root,
                                  uint32_t depth,
                                  const std::string &parentKey,
                                  const TagsMap &userAttrs) {
    KvCacheBlobMeta meta;
    meta.length = length;
    meta.checksum = checksum;
    meta.storageType = StorageType::CR;
    meta.root = root;
    meta.depth = depth;
    meta.parentKey = parentKey;
    meta.userAttrs = userAttrs;
    return meta;
  }

  /// Factory method for EC storage type.
  static KvCacheBlobMeta createEC(uint64_t length,
                                  uint32_t checksum,
                                  const EncodingArgs &args,
                                  const std::string &root,
                                  uint32_t depth,
                                  const std::string &parentKey,
                                  const TagsMap &userAttrs,
                                  uint8_t ecOffset = 0) {
    KvCacheBlobMeta meta;
    meta.length = length;
    meta.checksum = checksum;
    meta.storageType = StorageType::EC;
    meta.implicitEncoding = args.encodingType;
    meta.implicitDataFragments = args.dataFragments;
    meta.implicitEcOffset = ecOffset;
    meta.root = root;
    meta.depth = depth;
    meta.parentKey = parentKey;
    meta.userAttrs = userAttrs;
    return meta;
  }

  /// Return this blob's explicit EC groups tagged for recording in a GcChunk's removingGroups. Each
  /// group keeps its own etag; a group with no etag of its own falls back to the blob's meta.etag (an
  /// EC fragment is written with its MetaChunk's etag, so today they coincide). etag must be non-empty
  /// (populated from deserialization) when ec_groups is non-empty.
  std::vector<KvCacheEcGroup> toGcEcGroups() const {
    XLOGF_IF(FATAL, !ec_groups.empty() && etag.empty(), "Cannot create GcEcGroups with empty etag");
    std::vector<KvCacheEcGroup> result = ec_groups;
    for (auto &g : result) {
      if (g.etag.empty()) g.etag = etag;
    }
    return result;
  }
};

// ============================================================================
// KvCacheGcInfo — GC tracking info (stored in KvGcChunk during EC transitions)
//
// SERDE compatibility: same rules as KvCacheBlobMeta — only append at end.
// ============================================================================

struct KvCacheGcInfo {
  // --- Implicit group (mapping-based) fields. Named implicit* — they describe ONLY the
  //     implicit group's cleanup state; per-blob groups carry their own etag in
  //     pending/removingGroups. ---
  // implicitEtag is the etag of implicit fragments to track. Non-empty → implicit group exists;
  // empty → no implicit group (blob uses per-blob ec_groups only).
  SERDE_STRUCT_FIELD(implicitEtag, ETag());
  // implicitStarted=false: writer may still be active (implicit fragments being written, NOT safe to clean).
  // implicitStarted=true: no active writer for the implicit group — fragments are safe to delete / takeover.
  SERDE_STRUCT_FIELD(implicitStarted, false);
  SERDE_STRUCT_FIELD(timestamp, UtcTime{});
  // --- Explicit-group fields (appended for per-blob EC group support) ---
  SERDE_STRUCT_FIELD(pendingGroups, std::vector<KvCacheEcGroup>{});   // explicit groups being written (writer active)
  SERDE_STRUCT_FIELD(removingGroups, std::vector<KvCacheEcGroup>{});  // explicit groups pending deletion

 public:
  // Non-serialized fields
  ETag gcEtag;
  std::optional<IOResult> ioresult;

  // Whether the blob has an implicit (mapping-based) group. Encoded in implicitEtag non-emptiness:
  // writeEC Step1 sets implicitEtag=newEtag (non-empty); remove/GC sets implicitEtag=oldEtag (non-empty).
  // createForRemovingGroups (explicit-group-only) sets implicitEtag="".
  bool implicitExists() const { return !implicitEtag.empty(); }
  // Implicit group exists and has no active writer — fragments are safe to delete.
  bool implicitCleanable() const { return !implicitEtag.empty() && implicitStarted; }
  // Implicit group exists and its writer may still be active (fragments NOT safe to clean / take over).
  bool implicitWriteInProgress() const { return implicitExists() && !implicitStarted; }

  /// True if a writer may still be active (implicit group not yet started, or explicit
  /// groups still being written). Such GcChunks are protected by the grace period.
  bool hasActiveWriterSuspect() const { return implicitWriteInProgress() || !pendingGroups.empty(); }

  /// True if an in-progress write owned by `writerEtag` created/owns this GcChunk:
  /// either an implicit write still in progress (implicitEtag==writerEtag, not yet started/taken over),
  /// or a per-blob write whose group is recorded in pendingGroups under writerEtag.
  /// Used to recognize our own previous attempt (resume) vs another writer's in-progress write.
  ///
  /// `expectUsePerBlob`/`expectedGroup` let a caller that KNOWS the exact shape of its own in-progress
  /// write assert it (so resume never runs on a foreign / garbled GcChunk):
  ///   - nullopt (default): lenient — match the etag in EITHER slot (the write path's takeover gates
  ///     only need the boolean).
  ///   - true:  expect a per-blob write — must match a pendingGroup (and, if `expectedGroup` is given,
  ///            the same chain batch).
  ///   - false: expect an implicit write — must match the implicit slot.
  /// etags are globally unique, so a match in the WRONG slot / group is an impossible state / logic bug:
  /// it is DFATAL'd AND reported as "not ours" (returns false) so the caller skips rather than resuming.
  bool writeInProgressBy(const ETag &writerEtag,
                         std::optional<bool> expectUsePerBlob = std::nullopt,
                         const KvCacheEcGroup *expectedGroup = nullptr) const {
    if (writerEtag.empty()) return false;
    bool implicitMatch = (implicitEtag == writerEtag && !implicitStarted);
    const KvCacheEcGroup *pendingMatch = nullptr;
    for (const auto &g : pendingGroups) {
      if (g.etag == writerEtag) {
        pendingMatch = &g;
        break;
      }
    }
    if (!implicitMatch && !pendingMatch) return false;
    if (!expectUsePerBlob.has_value()) return true;  // lenient: etag matched in some slot
    if (*expectUsePerBlob) {
      if (!pendingMatch || (expectedGroup && !pendingMatch->sameEcGroup(*expectedGroup))) {
        XLOGF(DFATAL,
              "writeInProgressBy: expected per-blob in-progress write tagged {} not tracked as such",
              writerEtag);
        return false;
      }
      return true;
    }
    if (!implicitMatch) {
      XLOGF(DFATAL, "writeInProgressBy: expected implicit in-progress write tagged {} not tracked as such", writerEtag);
      return false;
    }
    return true;
  }

  /// True if the write identified by `writerEtag` (our own) has been preempted — taken over into a
  /// cleanable form by a concurrent delete/GC: implicit write promoted (implicitEtag==writerEtag &&
  /// implicitStarted), or a per-blob pendingGroup moved into removingGroups under writerEtag. etags are
  /// globally unique, so a removingGroup tagged writerEtag can only be our own promoted pending group.
  /// NOTE: writerEtag is the victim (our write), not the preemptor.
  bool writePreempted(const ETag &writerEtag) const {
    if (writerEtag.empty()) return false;
    if (implicitEtag == writerEtag && implicitStarted) return true;
    for (const auto &g : removingGroups) {
      if (g.etag == writerEtag) return true;
    }
    return false;
  }

  /// Best-effort diagnostic, NOT an invariant: returns a human-readable reason if
  /// this GcChunk provably shares physical chains with the live Meta(EC) @p meta — i.e. an in-progress
  /// write or a pending-delete sitting on the live committed version's fragments (in-place clobber /
  /// wrong delete) — else an empty view. Only flags collisions cheaply provable via sameEcGroup; misses
  /// (different chain table/ver resolving to the same chains) are acceptable. The real safety net is
  /// the fragment-delete Meta-reference check; callers must NOT treat a hit as fatal — disjoint-
  /// chain out-of-place transitions (migration) are legitimate and live data stays readable.
  std::string_view liveMetaChainCollision(const KvCacheBlobMeta &meta) const {
    if (meta.ec_groups.empty() && implicitWriteInProgress()) {
      return "implicit live version + implicit write in progress (same mapping chains)";
    }
    for (const auto &pg : pendingGroups) {
      for (const auto &mg : meta.ec_groups) {
        if (pg.sameEcGroup(mg)) return "pending group reuses a live meta group's chains";
      }
    }
    for (const auto &rg : removingGroups) {
      for (const auto &mg : meta.ec_groups) {
        if (rg.sameEcGroup(mg)) return "removing group reuses a live meta group's chains";
      }
    }
    return {};
  }

  /// True when there is nothing left to clean: no implicit group, no pending and no removing groups.
  bool isFullyCleaned() const { return !implicitExists() && pendingGroups.empty() && removingGroups.empty(); }

  /// Return a copy promoted to a cleanable form (no active-writer suspect):
  /// implicitStarted: false→true, pendingGroups moved into removingGroups, fresh timestamp + gcEtag.
  /// Used when a writer has timed out and GC/remove takes over.
  KvCacheGcInfo promotedForCleanup() const {
    KvCacheGcInfo p = *this;
    p.implicitStarted = true;
    p.removingGroups.insert(p.removingGroups.end(),
                            std::make_move_iterator(p.pendingGroups.begin()),
                            std::make_move_iterator(p.pendingGroups.end()));
    p.pendingGroups.clear();
    p.timestamp = UtcClock::now();
    p.gcEtag = Uuid::random().asString();
    return p;
  }

  /// Deserialize from IOResult (after reading KvGcChunk).
  /// NOTE: checksum verification is NOT done here — the storage client already verifies
  /// via ReadIO::verifyChecksum() when enableChecksum(true) is set.
  Result<Void> deserialize(flat::ChainId chainId, const ChunkId &blobId, IOResult ioresult) {
    auto result = serde::deserialize(*this, ioresult.allocatedBuf);
    if (!result) {
      XLOGF(CRITICAL, "Failed to deserialize KvCacheGcInfo {}@{}, checksum {}", blobId, chainId, ioresult.checksum);
      return makeError(StorageClientCode::kDataCorruption, "failed to deserialize kvcache gc info");
    }
    this->gcEtag = ioresult.etag;
    this->ioresult = std::move(ioresult);
    return Void{};
  }

  /// Deserialize from ChunkMeta (inline data from listChunks / scanAndGC).
  /// NOTE: checksum IS verified here because the storage client does NOT verify
  /// checksums in the listChunks path — this is the only verification point.
  Result<Void> deserializeFromChunkMeta(flat::ChainId chainId, const storage::ChunkMeta &chunkMeta) {
    auto checksum = ChecksumInfo::create(chunkMeta.checksum.type,
                                         (const uint8_t *)chunkMeta.inlineData.data(),
                                         chunkMeta.inlineData.size());
    if (chunkMeta.checksum != checksum) {
      XLOGF(DFATAL, "KvCacheGcInfo listChunks {}@{}, checksum mismatch", chunkMeta.chunkId, chainId);
      return makeError(StorageClientCode::kDataCorruption, "kvcache gc info checksum mismatch");
    }
    storage::UInt8Vector buf((uint8_t *)chunkMeta.inlineData.data(), chunkMeta.inlineData.size());
    auto result = serde::deserialize(*this, buf);
    if (!result) {
      XLOGF(CRITICAL, "Failed to deserialize KvCacheGcInfo from listChunks {}@{}", chunkMeta.chunkId, chainId);
      return makeError(StorageClientCode::kDataCorruption, "failed to deserialize kvcache gc info");
    }
    this->gcEtag = chunkMeta.etag;
    return Void{};
  }

  KvCacheGcInfo() = default;

  /// Factory for an implicit (mapping-based) group GcChunk. `implicitStarted` keeps the original
  /// bool semantics: false=writer active, true=safe to delete.
  static KvCacheGcInfo create(const ETag &implicitEtag, bool implicitStarted) {
    KvCacheGcInfo info;
    info.implicitEtag = implicitEtag;
    info.implicitStarted = implicitStarted;
    info.timestamp = UtcClock::now();
    info.gcEtag = Uuid::random().asString();
    return info;
  }

  /// Factory for a GcChunk that only tracks explicit groups pending deletion
  /// (no implicit group). implicitEtag is empty → implicitExists() returns false.
  static KvCacheGcInfo createForRemovingGroups(std::vector<KvCacheEcGroup> removing) {
    KvCacheGcInfo info;
    info.implicitStarted = true;  // irrelevant since implicitEtag empty, but consistent with "safe to clean"
    info.timestamp = UtcClock::now();
    info.removingGroups = std::move(removing);
    info.gcEtag = Uuid::random().asString();
    return info;
  }

  /// Build a cleanable GcChunk (hasActiveWriterSuspect == false) for an existing blob.
  ///
  /// Core: implicit blob → implicit slot (implicitEtag=meta.etag); per-blob blob → removingGroups from
  /// meta.ec_groups. When @p existingGc is set — takeover of a coexisting GcChunk residual (prior
  /// overwrite, incomplete delete, migration crash) — its removingGroups and pendingGroups are appended
  /// (pending promoted to removing, so no active writer remains), and its implicit slot is adopted with
  /// implicitStarted=true if we don't already carry one. The forced promotion is symmetric with
  /// promotedForCleanup and prevents a not-started implicit slot from being carried forward verbatim,
  /// which would make the merged GcChunk active-writer-suspect and cause cleanupGcChunk to skip the
  /// implicit fragments then delete the GcChunk — permanently leaking them.
  ///
  /// Always satisfies cleanupGcChunk's precondition.
  static KvCacheGcInfo forCleanup(const KvCacheBlobMeta &meta, const std::optional<KvCacheGcInfo> &existingGc) {
    auto gcInfo = meta.ec_groups.empty() ? create(meta.etag, true) : createForRemovingGroups(meta.toGcEcGroups());
    if (existingGc) {
      gcInfo.removingGroups.insert(gcInfo.removingGroups.end(),
                                   existingGc->removingGroups.begin(),
                                   existingGc->removingGroups.end());
      gcInfo.removingGroups.insert(gcInfo.removingGroups.end(),
                                   existingGc->pendingGroups.begin(),
                                   existingGc->pendingGroups.end());
      if (existingGc->implicitExists() && !gcInfo.implicitExists()) {
        gcInfo.implicitEtag = existingGc->implicitEtag;
        gcInfo.implicitStarted = true;
      }
    }
    return gcInfo;
  }

  /// Build the in-progress GcChunk for a MIGRATION (converging to the target layout). Unlike writeEC,
  /// migration does NOT delete the live MetaChunk — the blob stays readable on its old group (E_old)
  /// throughout. So the old fragments are STILL LIVE and must NOT be recorded for cleanup here (doing so
  /// would let GC reclaim the live blob). Track ONLY the new (target) group under `newEtag` for
  /// crash recovery / writer identity; the old group's residual is added only at commit, once MetaChunk
  /// flips to E_new and E_old becomes stale (migrateImpl Step 3 CASes this into forCleanup(meta)).
  /// The shape of the in-progress tracking mirrors writeEC's new-write tracking for the SAME target:
  ///   - targetUsePerBlob: new group → pendingGroups (per-blob writer identity); implicit slot empty.
  ///   - !targetUsePerBlob (implicit target): new implicit fragments → implicitEtag=newEtag,
  ///     implicitStarted=false (active writer on the mapping chains); pendingGroups empty.
  /// hasActiveWriterSuspect()/writeInProgressBy(newEtag) are both true either way.
  static KvCacheGcInfo forMigrationInProgress(const ETag &newEtag,
                                              const KvCacheEcGroup &newGroup,
                                              bool targetUsePerBlob) {
    KvCacheGcInfo info;
    info.timestamp = UtcClock::now();
    info.gcEtag = Uuid::random().asString();
    if (targetUsePerBlob) {
      info.pendingGroups.push_back(newGroup.withEtag(newEtag));
    } else {
      info.implicitEtag = newEtag;
      info.implicitStarted = false;
    }
    return info;
  }

  /// Build the GcChunk for an EC write that is IN PROGRESS — the one written atomically when writeEC
  /// makes the blob invisible (MetaChunk deleted/absent), before any fragment is written. It records
  /// (a) the in-progress new write of `newGroup` under `newEtag`, for crash recovery / writer
  /// identity, and (b) every OLD fragment set still to clean. `existingMeta`/`existingGc` are the
  /// state readCR observed. NOTE: this is a "writer active" GcChunk — `hasActiveWriterSuspect()` is
  /// true for its output (implicit `implicitStarted=false`, or a non-empty `pendingGroups`); it must NOT
  /// be confused with the `implicitStarted`/`implicitCleanable()` "safe to clean" notion.
  ///   - per-blob new write: new group → pendingGroups; the overwritten implicit group (if any) →
  ///     implicitEtag=E_old, implicitStarted=true (recorded for separate cleanup). Whether E_old's
  ///     mapping chains overlap the new group's chains is a per-chain question (a per-blob group CAN
  ///     resolve onto the mapping chains, e.g. expansion remap) — do NOT assume disjoint. Any overlap is
  ///     harmless: cleanup of E_old is gated by the GC Meta-reference check, which refuses to delete a
  ///     fragment whose etag equals the live MetaChunk etag (our just-committed new data).
  ///   - implicit new write: implicitEtag=newEtag, implicitStarted=false; the old implicit fragments share the
  ///     mapping chains and are CAS-overwritten in place while writing fragments, needing no tracking.
  ///   - old explicit ec_groups → removingGroups; a coexisting GcChunk's residual is merged.
  ///   - a DIFFERENT writer's in-progress pendingGroups (existingGc->pendingGroups whose etag !=
  ///     newEtag) → removingGroups: taking over a timed-out per-blob writer, its fragments live on
  ///     their own chains and must be cleaned, or they leak (GC scans GcChunks, so a dropped pending
  ///     group is never reclaimed). Our own resume (etag == newEtag) is re-added to pendingGroups
  ///     above, NOT promoted to removing.
  /// When per-blob, any old removing/explicit/pending group sharing newGroup's physical location is
  /// dropped (it is overwritten in place, not separately cleaned) — guards the random-ecGroupId
  /// collision. Pairs with toEcWriteResidual(), which transforms this into the post-commit form.
  static KvCacheGcInfo forEcWriteInProgress(const ETag &newEtag,
                                            const KvCacheEcGroup &newGroup,
                                            bool usePerBlob,
                                            const std::optional<KvCacheBlobMeta> &existingMeta,
                                            const std::optional<KvCacheGcInfo> &existingGc) {
    ETag implicitEtag;
    if (existingGc && existingGc->implicitExists()) {
      implicitEtag = existingGc->implicitEtag;  // carry forward a residual implicit group to clean
    } else if (existingMeta && existingMeta->storageType == StorageType::EC && existingMeta->ec_groups.empty()) {
      implicitEtag = existingMeta->etag;  // overwriting an implicit EC blob
    }

    KvCacheGcInfo info;
    if (usePerBlob) {
      info.implicitEtag = implicitEtag;              // E_old or empty — a real implicit etag, never newEtag
      info.implicitStarted = !implicitEtag.empty();  // old implicit is committed-stale → safe to clean
      info.timestamp = UtcClock::now();
      info.gcEtag = Uuid::random().asString();
      info.pendingGroups.push_back(newGroup.withEtag(newEtag));
    } else {
      info = create(newEtag, false);  // implicit write in progress
    }

    // Best-effort: skip recording an old group that obviously reuses the new group's chain batch
    // (overwritten in place, not separately cleaned). This is an optimization, not a correctness
    // guard — overlap missed here (e.g. different chain table) is caught by the GC Meta-reference
    // check (see sameEcGroup).
    if (existingMeta && !existingMeta->ec_groups.empty()) {
      for (auto &g : existingMeta->toGcEcGroups()) {
        if (usePerBlob && g.sameEcGroup(newGroup)) continue;
        info.removingGroups.push_back(std::move(g));
      }
    }
    if (existingGc) {
      for (const auto &g : existingGc->removingGroups) {
        if (usePerBlob && g.sameEcGroup(newGroup)) continue;
        info.removingGroups.push_back(g);
      }
      // Take over a different writer's timed-out in-progress per-blob write: promote its pending
      // group to removing so its fragments get cleaned. Our own resume (etag == newEtag) is already
      // re-added to pendingGroups above and must NOT be promoted to removing.
      for (const auto &g : existingGc->pendingGroups) {
        if (g.etag == newEtag) continue;
        if (usePerBlob && g.sameEcGroup(newGroup)) continue;
        info.removingGroups.push_back(g);
      }
    }
    return info;
  }

  /// Transform an in-progress-write GcChunk (built by forEcWriteInProgress) into the residual GcChunk
  /// written after writeEC commits. The new group is now live (committed into meta.ec_groups), so its
  /// tracking is dropped; what REMAINS is only the OLD fragments still to clean. The result has no
  /// active writer, so it may coexist with the committed Meta(EC) (relaxed invariant); if it
  /// isFullyCleaned() the caller deletes the GcChunk instead of writing this residual.
  ///   - per-blob: keep implicitEtag=E_old (+implicitStarted) and removingGroups; drop pendingGroups (the new group).
  ///   - implicit: implicitEtag was newEtag = just-committed live data → drop it; keep only removingGroups.
  /// A fresh gcEtag is assigned (the residual is a distinct GcChunk version). Pairs with
  /// forEcWriteInProgress().
  KvCacheGcInfo toEcWriteResidual(bool usePerBlob) const {
    XLOGF_IF(DFATAL, !hasActiveWriterSuspect(), "toEcWriteResidual: source GcChunk is not an in-progress write");
    KvCacheGcInfo residual;
    if (usePerBlob) {
      XLOGF_IF(DFATAL,
               pendingGroups.empty() || implicitWriteInProgress(),
               "toEcWriteResidual(per-blob): expected non-empty pendingGroups and a non-in-progress implicit slot");
      residual = *this;
      residual.pendingGroups.clear();
    } else {
      XLOGF_IF(DFATAL,
               !pendingGroups.empty() || !implicitWriteInProgress(),
               "toEcWriteResidual(implicit): expected empty pendingGroups and an in-progress implicit slot");
      residual = createForRemovingGroups(removingGroups);
    }
    residual.gcEtag = Uuid::random().asString();
    // Post-commit residual is by definition cleanable: the new group is now live, so nothing here may
    // still have an active writer (no pendingGroups; any implicit slot must be the started E_old).
    XLOGF_IF(DFATAL,
             residual.hasActiveWriterSuspect(),
             "toEcWriteResidual produced an active-writer-suspect GcChunk (usePerBlob={})",
             usePerBlob);
    return residual;
  }
};

}  // namespace hf3fs::kvcache
