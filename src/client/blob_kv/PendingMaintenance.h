#pragma once

#include <folly/container/F14Set.h>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "client/blob_kv/BlobKVTypes.h"
#include "client/blob_kv/ChunkBufAllocator.h"
#include "client/blob_kv/ChunkFooter.h"
#include "client/blob_kv/ChunkStore.h"
#include "client/blob_kv/Deadline.h"
#include "client/blob_kv/KeyStore.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "common/utils/Uuid.h"
#include "fbs/core/user/User.h"

namespace hf3fs::blob_kv::maintenance {

// Read-only Pending discovery and Chunk inspection. Reclamation lives in CandidateMaintenance.

/// A scanned PENDING record with its parsed content.
struct PendingItem {
  ChunkId pendingChunkId;  // SSD key (0x21 + table UUID + task UUID)
  PendingRecord record;    // deserialized PendingRecord
  ETag etag;               // From the listing or read that returned the body; acknowledges only this Pending revision.
  // When storage last wrote the record, by the storage clock (zero if unknown: an unclosed Allocation is then never
  // settled). An unclosed Allocation is written once.
  UtcTime storedAt{};
};

struct PendingScanResult {
  size_t numDiscovered = 0;  // PendingChunk IDs returned by listChunks
  size_t numReadFailed = 0;  // dispatched SSD reads that failed per item
  size_t numInvalid = 0;     // values that could not be deserialized or whose IDs were invalid
  std::vector<PendingItem> items;
};

/// Cursor is bound to the same table and KeyStore chain ordering for its lifetime.
/// Listing is descending; end is exclusive. Restart at {} for periodic coverage.
struct PendingScanCursor {
  size_t chainIndex = 0;
  std::optional<ChunkId> end;
};

struct PendingScanPage {
  PendingScanResult records;
  PendingScanCursor next;
  bool done = false;
};

/// Read at most pageSize IDs from one SSD chain and return validated records
/// with their read ETags. Errors do not advance the supplied cursor.
/// Per-item read/decode errors are counted and omitted, not interpreted as absent;
/// advancing past them requires another pass to retry them. No snapshot guarantee.
CoTryTask<PendingScanPage> scanPendingPage(KeyStore &keyStore,
                                           Uuid table,
                                           const PendingScanCursor &cursor,
                                           uint32_t pageSize,
                                           const flat::UserInfo &userInfo,
                                           Deadline deadline);

/// Convenience collector over scanPendingPage. Materializes the whole scan.
/// List or batch-read failure returns an error; per-item errors remain counted.
CoTryTask<PendingScanResult> scanAllPending(KeyStore &keyStore,
                                            Uuid table,
                                            uint32_t pageSize,
                                            const flat::UserInfo &userInfo,
                                            Deadline deadline);

/// Result of reading a chunk's footer from HDD.
struct ReadFooterResult {
  bool exists = false;             // HDD chunk exists
  bool footerParseFailed = false;  // Whether footer parsing failed, maybe from higher version.
  ChunkFooter footer;              // deserialized footer (when exists=true and parse succeeded)
  Status status = Status::OK;      // error details (read error, or footer parse error when exists=true)
  uint32_t blobLength = 0;         // Storage-confirmed full length; never the table's maximum.

  bool isMissing() const { return !exists && status.isOK(); }
};

struct FooterDirectory {
  folly::F14FastSet<std::string_view> keys;  // Borrow the Footer.
  std::vector<Varint64> offsets;             // N+1 boundaries; empty for non-contiguous payloads.
};

Result<FooterDirectory> footerDirectory(const ReadFooterResult &read, Uuid table);

// Optional layout hints; zero means unknown, not an empty Blob or Footer.
// {0, 0}: query the Blob length, then read its tail using the Footer budget.
// {C, 0}: Blob length C is known (e.g. HDD listing); read its tail using the Footer budget.
// {C, F}: both lengths are known (e.g. Allocation); read exactly [C-F, C).
// All reads verify storage's returned Blob length; bad hints fall back to discovery.
struct FooterReadLayout {
  uint32_t blobLength = 0;    // Full committed Blob length, including padding and Footer.
  uint32_t footerLength = 0;  // Exact Footer size, not footer_reserved.

  bool valid(uint32_t maxChunkSize, uint32_t footerBudget) const {
    return blobLength > ChunkFooter::TRAILER_SIZE && blobLength <= maxChunkSize &&
           (footerLength == 0 ||
            (footerLength >= ChunkFooter::TRAILER_SIZE && footerLength <= footerBudget && footerLength < blobLength));
  }
};

/// Batch-read TailRecord footers. chunkSize is the table maximum, not each Blob's length.
/// Empty layouts or invalid hints probe storage first; known lengths avoid the probe.
/// With no exact Footer size, read min(actualLength, footerReserved) bytes at the actual tail.
/// The caller owns the registered-buffer pool; footer reads are packed into its
/// buffers and dispatched in bounded rounds through ChunkStore::batchReadBuf.
/// Simultaneously determines existence: read success = exists, kChunkNotFound = missing,
/// any other error = exists=false with status carrying the error (caller must
/// NOT treat that as missing).
CoTryTask<std::vector<ReadFooterResult>> batchReadFooters(ChunkStore &chunkStore,
                                                          ChunkBufAllocator &bufferAllocator,
                                                          Uuid table,
                                                          std::span<const ChunkId> chunkIds,
                                                          std::span<const flat::ChainId> chainIds,
                                                          std::span<const FooterReadLayout> layouts,
                                                          uint32_t chunkSize,
                                                          uint32_t footerReserved,
                                                          const flat::UserInfo &userInfo,
                                                          Deadline deadline);

enum class ReferenceState {
  kUnknown,
  kReferenced,
  kUnreferenced,
};

struct ChunkInspectionRequest {
  Uuid uuid;
  flat::ChainTableId tableId;
  flat::ChainTableVersion version;
  std::vector<std::string_view> keys;  // Borrow owner hints until inspection completes.
  PendingCheckMode checkMode = PendingCheckMode::kHintKeysFirst;
  FooterReadLayout layout{};
  // Treat every Footer key as a hint, so unreferencedHintEntries covers all members: settling an unclosed group.
  bool hintAllFooterKeys = false;
};

struct ChunkAddress {
  ChunkId id;
  flat::ChainId chainId;  // Resolved before inspection; route failures return an error instead.
};

struct ReferenceInspection {
  ReferenceState state = ReferenceState::kUnknown;
  // Distinct hint/Footer keys checked, including missing keys and failed reads.
  size_t numKeysChecked = 0;
  // Keys whose records reference this Chunk UUID, even if route/range validation fails.
  size_t numKeysReferencingChunk = 0;
  // nullopt: HintKeysFirst stopped at a positive hint, the Blob/Footer is unavailable,
  // or a key read/validation failed. kReferenced with OK status alone does not imply complete usage.
  // Present only after all Footer owners and hint keys were checked successfully.
  // A value of zero means a complete check observed no live payload, not "unknown".
  std::optional<uint64_t> liveBytes;
  // Bitmap: one bit per Footer member in footerOffsets order, packed into uint64_t words.
  // A set bit means this member belongs to request.keys (any key with hintAllFooterKeys) and was observed
  // unreferenced.
  // Other Footer members stay unset, even if unreferenced.
  // Usable only with a complete observation and a contiguous layout.
  std::vector<uint64_t> unreferencedHintEntries;
};

struct ChunkInspection {
  ChunkAddress chunk;
  ReferenceInspection references;
  // Present after a valid Footer was read. An empty vector means non-contiguous payload.
  std::optional<std::vector<Varint64>> footerOffsets;
  FooterReadLayout layout;  // Confirmed by a valid Footer, independently of subsequent key-check results.
  // Definite NOT_FOUND, not an IO error. A stale Pending hint may legitimately outlive its Chunk.
  bool hddMissing = false;
  // A current KeyRecord references this missing Chunk on the same resolved chain: suspected data loss,
  // not ordinary hint residue. Recheck to confirm because KeyRecord and HDD reads are not a snapshot.
  bool referencedDataMissing = false;
  Status status = Status::OK;  // Errors retain positive-reference evidence but invalidate usage.

  bool resolved() const { return status.isOK() && references.state != ReferenceState::kUnknown; }
};

// Read-only. Full usage requires a valid Footer and successful checks of all owners and hints.
// HintKeysFirst may protect a Chunk early, but cannot establish complete usage or physical integrity.
// Historical versions may differ if they resolve to the same chain. Errors retain positive references.
CoTryTask<ChunkInspection> inspectChunk(KeyStore &keyStore,
                                        ChunkStore &chunkStore,
                                        ChunkBufAllocator &bufferAllocator,
                                        Uuid table,
                                        const ChunkInspectionRequest &request,
                                        const TableConfig &config,
                                        const flat::UserInfo &userInfo,
                                        Deadline deadline);

}  // namespace hf3fs::blob_kv::maintenance
