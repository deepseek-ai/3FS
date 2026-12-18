#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "client/blob_kv/BlobKVConfig.h"
#include "client/blob_kv/BlobKVTypes.h"
#include "client/blob_kv/KeyStore.h"
#include "common/utils/Result.h"

namespace hf3fs::blob_kv {

using GetResults = std::vector<Result<std::optional<GetRsp>>>;

/// Controls which value payloads are retained or planned after reading SSD MetaChunks.
///
/// Mode          | SSD Inline Payload | HDD Data Parts   | maxLogicalBytes | Metric Tag & Count Limit
/// --------------+--------------------+------------------+-----------------+-------------------------------------
/// kMetadataOnly | discard            | skip             | skip            | "get_meta", max_batch_get_meta_count
/// kInlineOnly   | retain & verify    | skip (meta only) | skip            | "get_meta", max_batch_get_meta_count
/// kFullValues   | retain & verify    | plan & fetch     | enforce         | "get",      max_batch_get_count
///
/// Typical callers:
///   - `batchGet(metaOnly=true)`  -> `kMetadataOnly`
///   - `Client::openBlob`         -> `kInlineOnly` (reads HDD slices on demand in `BlobReader::readNext` /
///                                   `readRanges`; must not be capped by `max_batch_get_bytes` or double-count
///                                   `data_bytes`)
///   - `batchGet(metaOnly=false)` -> `kFullValues`
enum class ReadPayloadMode : uint8_t {
  kMetadataOnly,
  kInlineOnly,
  kFullValues,
};

struct ValidatedKeyRecord {
  KeyRecord record;
  uint64_t logicalSize;
};

// Shared by foreground reads and inline metadata scans.
Result<ValidatedKeyRecord> decodeKeyRecord(std::string_view bytes, const TableConfig &config);

/// Validated requests ready for the SSD metadata read. The parallel arrays
/// preserve the mapping to the caller's request order while exposing a
/// contiguous ChunkId span to KeyStore.
class MetaReadBatch {
 public:
  static MetaReadBatch build(Uuid table, std::span<const GetReq> reqs, uint32_t maxKeyLen, GetResults &results);

  std::span<const ChunkId> chunkIds() const { return metaChunkIds_; }
  size_t requestIndex(size_t index) const { return requestIndices_[index]; }
  size_t size() const { return requestIndices_.size(); }
  bool empty() const { return requestIndices_.empty(); }

 private:
  std::vector<ChunkId> metaChunkIds_;
  std::vector<size_t> requestIndices_;
};

/// One validated physical slice in a logical read request. Routing is
/// filled after metadata preparation and before locality sorting/bin planning.
struct ReadPartPlan {
  size_t requestIndex;  // index into the original requests/results
  size_t partIndex;     // 0-based logical slice index into ReadRequestRuntime::partCrc32cs
  uint32_t length;
  uint64_t logicalOffset;
  ChunkId dataChunkId;
  flat::ChainTableId tableId;
  flat::ChainTableVersion tableVersion;
  flat::ChainId chainId{};
  uint32_t chunkOffset;
};

/// Destination buffer for one logical value read: either caller-provided (via `attach`, e.g. slice reads
/// or Python pre-allocated `PyBytes`) or lazily heap-allocated on demand (via `ensureAllocated`).
/// Move-only so `span_` never dangles into a copied `owned_`.
class ReadOutputBuffer {
 public:
  ReadOutputBuffer() = default;
  ReadOutputBuffer(const ReadOutputBuffer &) = delete;
  ReadOutputBuffer &operator=(const ReadOutputBuffer &) = delete;
  ReadOutputBuffer(ReadOutputBuffer &&) noexcept = default;
  ReadOutputBuffer &operator=(ReadOutputBuffer &&) noexcept = default;

  void attach(std::span<uint8_t> callerOutput) noexcept {
    span_ = callerOutput;
    attached_ = true;
  }

  /// Lazily allocate `owned_` (uninitialized, `size` bytes) when no caller buffer is attached.
  std::span<uint8_t> ensureAllocated(uint64_t size);

  void release() noexcept {
    span_ = {};
    attached_ = false;
    std::vector<uint8_t>{}.swap(owned_);
  }

  [[nodiscard]] std::span<uint8_t> span() const noexcept { return span_; }
  [[nodiscard]] bool isAttached() const noexcept { return attached_; }
  [[nodiscard]] std::vector<uint8_t> takeOwned() noexcept {
    span_ = {};
    return std::move(owned_);
  }

 private:
  std::span<uint8_t> span_;
  std::vector<uint8_t> owned_;
  bool attached_ = false;
};

/// Per-request read state bridging the two-phase `prepareBatchGet` -> `finishBatchGet` boundary:
///
///   Phase 1 (prepare)                  Between phases (optional)        Phase 2 (finish)
///   ─────────────────                  ─────────────────────────        ────────────────
///   HDD:    plan parts + partCrc32cs ─┐                               ┌─ commitPart() into destination
///                                     ├─ caller may attachOutput() ──▶│
///   Inline: move MetaChunk bytes ─────┘  (e.g. Python PyBytes)        └─ materializeInlineValue() into destination
///           into inlineMetaChunk                                         (verify CRC, 1 memcpy, free inlineMetaChunk)
///
/// Keeping `destination` (write sink) separate from `inlineMetaChunk` (SSD read source) lets callers
/// attach a target buffer between phases so both HDD and inline reads copy payload bytes at most once.
struct ReadRequestRuntime {
  struct PartCrc32c {
    uint32_t length = 0;
    uint32_t crc32c = 0;
  };

  KeyRecord meta;
  ETag etag;  // Revision of the KeyRecord read, so a missing Blob can be told apart from a replaced value.
  uint64_t logicalSize = 0;

  // Destination for the assembled value (caller-attached buffer or lazily allocated vector).
  ReadOutputBuffer destination;

  // Source-tier state (mutually exclusive: HDD reads use `partCrc32cs`, inline reads use `inlineMetaChunk`).
  std::vector<PartCrc32c> partCrc32cs;
  // Raw SSD MetaChunk bytes moved zero-copy from KeyStore::ReadResult when `meta.isInlineValue()`.
  // `decodeMetaChunkRecord` guarantees the inline payload occupies the trailing `logicalSize` bytes.
  std::vector<uint8_t> inlineMetaChunk;

  bool hasInlineValue() const noexcept { return meta.isInlineValue(); }
  bool hasPendingValue() const noexcept { return !meta.locations.empty() || hasInlineValue(); }

  /// Read into the caller's `callerOutput` (exactly `logicalSize` bytes) instead of allocating an owned vector.
  void attachOutput(std::span<uint8_t> callerOutput);

  /// Lazily allocate the cross-round logical output if no caller buffer is attached.
  void ensureOutputBuffer();

  /// Free the destination buffer and any retained inline MetaChunk buffer of a request that failed.
  void releaseOutput();

  /// Commit one successful physical read and its CRC32C from round scratch into its logical
  /// range in `destination`.
  void commitPart(const ReadPartPlan &part, const uint8_t *scratchData, uint32_t scratchCrc32c);

  /// Verify CRC32C when requested, copy an inline value once from `inlineMetaChunk` into `destination`,
  /// and release `inlineMetaChunk`.
  Result<Void> materializeInlineValue(bool verifyCrc);

  /// Move this request's assembled metadata and payload into a `GetRsp`.
  GetRsp intoResponse() &&;

  /// Combine `partCrc32cs` in logical `partIndex` order (`0 .. K - 1`).
  uint32_t computeCombinedCrc32c() const;
};

/// Cross-round state for one batchGet after metadata preparation.
struct ReadBatchRuntime {
  // Dense array aligned with the original batch: requests[i] belongs to
  // reqs[i]/results[i] and owns that request's logical output assembly.
  std::vector<ReadRequestRuntime> requests;

  // Flat physical-read worklist. Each part references its logical owner above
  // through part.requestIndex; one request may therefore own multiple parts.
  std::vector<ReadPartPlan> parts;

  size_t numNotFound = 0;       // SSD metadata misses observed during preparation.
  bool hasInlineReads = false;  // True when at least one request holds an inline value to materialize.

  /// Materialize any pending SSD-inline values into their destinations and populate `*results`.
  /// No-op returning false when `!hasInlineReads`.
  bool materializeInlineValues(bool verifyCrc, GetResults *results);
};

/// Convert SSD metadata results into the flat physical-part plan consumed by
/// routing and HDD dispatch. A returned error is batch-wide (the values exceed
/// maxLogicalBytes, or an internal result-count mismatch); per-request decode
/// and validation errors are written to results.
Result<ReadBatchRuntime> prepareReadBatch(const MetaReadBatch &metaBatch,
                                          std::span<KeyStore::ReadResult> metaResults,
                                          Uuid table,
                                          ReadPayloadMode mode,
                                          const TableConfig &tableConfig,
                                          uint64_t maxLogicalBytes,
                                          GetResults &results);

/// Drop the parts of requests that already hold an error, so later steps neither read them nor overwrite the error.
void eraseFailedParts(std::vector<ReadPartPlan> &parts, const GetResults &results);

/// Total logical bytes of found values in `results`.
uint64_t returnedValueBytes(const GetResults &results);

/// Requests whose planned value failed with a missing Blob (kChunkNotFound): reclamation may have removed it after
/// the KeyRecord was read, so a re-read of the KeyRecord decides the result.
std::vector<size_t> requestsToReread(const ReadBatchRuntime &batch, const GetResults &results);

/// Reorder physical parts by HDD locality so reads hitting the same node/chunk
/// are adjacent. Sort key is (chainId, dataChunkId, chunkOffset):
///   - same chainId  → one batched RPC to that HDD node;
///   - same dataChunkId → reads within the same 16MiB extent;
///   - ascending chunkOffset → sequential disk access (prefetch-friendly).
/// This is physical order, NOT logical order — multipart reassembly uses each
/// part's logicalOffset/partIndex, so reordering here never affects output.
void sortReadPartsByLocality(std::span<ReadPartPlan> parts);

/// Append physical read parts of a validated `KeyRecord` overlapping `[sliceOffset, sliceOffset + sliceLength)` into
/// `batch->parts`, initializing matching logical `PartCrc32c` slots in `batch->requests[requestIndex].partCrc32cs`.
/// Emitted `ReadPartPlan::logicalOffset` values are relative to `sliceOffset`.
void appendReadParts(Uuid table,
                     size_t requestIndex,
                     const KeyRecord &meta,
                     uint64_t sliceOffset,
                     uint64_t sliceLength,
                     ReadBatchRuntime *batch);

}  // namespace hf3fs::blob_kv
