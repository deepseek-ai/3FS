#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "client/blob_kv/BlobKVConfig.h"
#include "client/blob_kv/BlobKVTypes.h"
#include "client/blob_kv/ChunkFooter.h"
#include "common/net/ib/RDMABuf.h"
#include "common/utils/Uuid.h"

namespace hf3fs::blob_kv {

/// Upper bound on the serialized size of a writer's Allocation PendingRecord with `chunks` chunks and `entries`
/// entries, closed. Route ids, the struct lengths and the varints are counted at their maximum width.
size_t allocationRecordMaxSize(size_t chunks, size_t entries);

/// Intermediate struct before packing.
struct PackEntry {
  size_t reqIndex;         // index into the original PutReq span
  uint64_t offset;         // byte offset within data region of the chunk
  uint64_t size;           // data length
  uint32_t crc32c;         // CRC32C of the data
  uint16_t partIndex = 0;  // 0-based part position (large-object dedicated chunk only)
  uint16_t partCount = 1;  // total parts; 1 = single-part (packed / whole value)

  Location buildLocation(const Uuid &chunkUuid) const;

  /// Build a complete KeyRecord only for a packed/single-location value.
  /// Multipart records require group-level location ordering and CRC combine.
  KeyRecord buildSingleLocationKeyRecord(const Uuid &chunkUuid,
                                         const std::map<std::string, std::string> &tags,
                                         flat::ChainTableId chunkChainTableId,
                                         flat::ChainTableVersion chunkChainTableVersion,
                                         uint64_t createTimestampUs) const;
};

/// Final Packed request, with entry and packed payload.
struct PackedChunk {
  Uuid chunkUuid;                  // UUIDv4 identifier
  net::RDMABuf buf;                // RDMA-registered buffer (data + zero gap + TailRecord footer)
  std::vector<PackEntry> entries;  // per-key position info
  uint64_t usedDataBytes;          // actual data bytes (excluding gap + footer)
  uint64_t chunkSize;              // sealed Blob length captured in PhysicalChunkPlan.chunkSize
};

/// A request rejected during planning with a per-request terminal error
/// (e.g. oversized value, key too long for the footer).
struct PackReject {
  size_t reqIndex;  // index into the input PutReq span
  Status status;    // terminal error for this request
};

/// One logical value slice placed into a physical chunk.
struct PlannedEntry {
  size_t reqIndex;
  uint64_t valueOffset;
  uint64_t size;
  uint16_t partIndex = 0;
  uint16_t partCount = 1;
};

/// Plan for one physical chunk, in data-region order.
/// Layout parameters are captured from config at plan time — fillChunk and
/// downstream writers consume them from the plan, never re-reading config,
/// so one batch always uses one consistent layout.
struct PhysicalChunkPlan {
  Uuid chunkUuid;
  std::vector<PlannedEntry> entries{};
  uint64_t dataBytes = 0;
  uint64_t footerBytes = 0;
  uint64_t chunkSize = 0;
};

enum class WriteGroupShape : uint8_t {
  kPacked,
  kMultipart,
};

/// What a PUT did with one request's value, as the closure of its Allocation records it.
enum class Publication : uint8_t {
  kUncertain,  // The KeyRecord write may have committed or not: the group stays unclosed.
  kPublished,  // The KeyRecord write committed.
  // No KeyRecord references the value now or later: never dispatched, or every attempt failed its condition. A
  // commit replaced before its retry could recognize it also lands here.
  kUnpublished,
};

/// One physical write / publication group. Packed groups contain one physical
/// chunk with M independent keys; multipart groups contain N physical chunks
/// that publish one logical key only after every part succeeds.
struct WriteGroupPlan {
  WriteGroupShape shape;
  Uuid pendingGroupId;
  std::vector<PhysicalChunkPlan> chunks;

  /// Build the persisted discovery record for this physical write group.
  PendingRecord buildPendingRecord(uint64_t createTimestampUs,
                                   flat::ChainTableId chunkChainTableId,
                                   flat::ChainTableVersion chunkChainTableVersion) const;

  /// Build the published multipart KeyRecord from per-part CRC32Cs in plan (`partIndex`) order.
  KeyRecord buildMultipartKeyRecord(std::span<const uint32_t> partCrcs,
                                    const std::map<std::string, std::string> &tags,
                                    flat::ChainTableId chunkChainTableId,
                                    flat::ChainTableVersion chunkChainTableVersion,
                                    uint64_t createTimestampUs) const;

  /// The closure of this group's Allocation, with `publication` indexed by request; nullopt while any of its
  /// requests is uncertain. Entries are numbered in plan order, which is the Footer's offset order; entryLengths is
  /// filled when the group has at most maxEntryLengths entries.
  std::optional<AllocationOutcome> buildOutcome(std::span<const Publication> publication,
                                                uint32_t maxEntryLengths) const;
};

/// Complete pack plan for a batch. planPack is the single classification
/// authority: only the last occurrence of a key is planned; earlier duplicates
/// are listed in superseded so the caller can copy the last occurrence's result.
/// Each surviving request ends up in exactly one of three buckets.
///   - writeGroups:   packed and multipart physical write groups (HDD).
///   - inlineIndices: SSD-only writes (empty values and inline values) — no
///                    physical HDD chunk; the caller publishes them directly to KeyStore.
///   - rejected:      genuine terminal per-request errors (bad key, oversize
///                    value, tags that don't fit the footer). NOT used for
///                    zero/inline/large values. All buckets are known before buffers.
///
/// Physical chunks are immutable after planning and can be flattened into
/// buffer-sized jobs without re-planning between rounds. Write-group boundaries
/// remain explicit so packed M-key publication and multipart N-part atomicity
/// cannot be confused.
struct PackPlan {
  std::vector<WriteGroupPlan> writeGroups;
  std::vector<size_t> inlineIndices;                  // SSD-only writes (empty values + inline values)
  std::vector<PackReject> rejected;                   // genuine terminal errors (never zero/inline/large)
  std::vector<std::pair<size_t, size_t>> superseded;  // Earlier request index -> last occurrence of the same key.
};

/// PackEngine packs a batch of PutReqs into chunks, in two phases:
///   1. planPack — pure planning: validates requests and assigns them to
///      chunks, accounting for both data region and footer budgets. No
///      buffer, no memcpy, no CRC.
///   2. fillChunk — execution: fills one planned chunk into an RDMA buffer
///      (memcpy + CRC32C + zero gap + TailRecord footer at the chunk tail).
/// Chunks are padded to their sealed plan length; the footer ends at that boundary
/// and the gap between data and footer is zero-filled.
/// Budget: dataBytes <= chunk_size - footer_reserved, and TailRecord wire
/// size <= footer_reserved. Small plans use actual Footer size, not the reserved budget.
class PackEngine {
 public:
  explicit PackEngine(const TableConfig &config);

  /// Pure planning and classification: assign every request to exactly one of
  /// PackPlan's three buckets (writeGroups / inlineIndices / rejected), following
  /// `config_.max_inline_meta_chunk_size()` for inline routing.
  PackPlan planPack(Uuid table, std::span<const PutReq> reqs, bool adaptiveChunkSize) const;

  /// Sealed Blob length for one packed chunk: chunk_size without adaptive sizing, otherwise the
  /// smallest 64KiB power-of-two class holding the data and actual Footer, capped at chunk_size.
  uint64_t sealedChunkSize(uint64_t dataBytes, uint64_t footerBytes, bool adaptiveChunkSize) const;

  /// Fill one planned chunk into an RDMA buffer: copy data, compute per-entry
  /// CRC32C, zero the gap, serialize the TailRecord footer at the chunk tail.
  /// The UUID and layout come from the immutable physical plan.
  /// @param reqs  The same request span that was passed to planPack.
  /// @param batchTimestampUs  Pack materialization time; foreground PUT uses its LWW timestamp.
  Result<PackedChunk> fillChunk(Uuid table,
                                std::span<const PutReq> reqs,
                                const PhysicalChunkPlan &plan,
                                uint64_t batchTimestampUs,
                                net::RDMABuf buf) const;

 private:
  /// Zero the gap and serialize the TailRecord footer at the tail of the
  /// chunk buffer (ends exactly at chunkSize).
  /// @param reqs  Same span as fillChunk — source of per-entry tags.
  static Result<Void> finalizeChunk(PackedChunk &chunk,
                                    Uuid table,
                                    std::span<const PutReq> reqs,
                                    const PhysicalChunkPlan &plan,
                                    uint64_t batchTimestampUs);

  /// Per-request validation for planPack — the single authority for
  /// PackPlan::rejected terminal errors. Returns Status::OK when the request is
  /// storable (zero-size / packed / large), else the terminal error.
  /// planPack runs this for every request in a first pass, then packs the
  /// valid ones with only debug asserts for the invariants it guarantees.
  Status validateRequestForPacking(const PutReq &req,
                                   uint64_t chunkDataCapacity,
                                   uint64_t maxValueSize,
                                   size_t footerBase,
                                   uint64_t footerBudget,
                                   uint32_t maxInlineMetaChunkBytes) const;

  const TableConfig &config_;
};

}  // namespace hf3fs::blob_kv
