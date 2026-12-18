#pragma once

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <optional>
#include <string_view>

#include "client/blob_kv/PendingMaintenance.h"
#include "client/blob_kv/TableScan.h"
#include "client/blob_kv/TableStats.h"
#include "common/utils/Duration.h"

namespace hf3fs::blob_kv::maintenance {

inline constexpr auto kCandidatePrefix = static_cast<uint8_t>(storage::ChunkIdPrefix::BlobKvCandidate);
inline constexpr Duration kCandidateReclaimGrace = 10_min;

Result<Void> validateReclaimGrace(Duration grace);

/// Live references found on a full bitmap mean a bug in the evidence chain (or a late publication). Raises a
/// kDataCorruption issue and an ERR log; the bitmap still decides reclamation.
void reportFullBitmapLiveBytes(Uuid table, std::string_view work, const Uuid &chunk, uint64_t liveBytes);

inline ChunkId makeCandidateChunkId(const Uuid &table, const Uuid &chunk) {
  std::string id(1, kCandidatePrefix);
  id.append(table.asStringView());
  id.append(chunk.asStringView());
  return ChunkId(std::move(id));
}

/// The chunk UUID of a Candidate ID of `table`, as built by makeCandidateChunkId.
inline Result<Uuid> parseCandidateChunkId(const Uuid &table, const ChunkId &id) {
  const auto &data = id.data();
  if (data.size() != 1 + 2 * sizeof(Uuid) || data[0] != kCandidatePrefix ||
      std::string_view(data).substr(1, sizeof(Uuid)) != table.asStringView()) {
    return makeError(StatusCode::kInvalidArg, fmt::format("invalid Candidate ID {} for table {}", id, table));
  }
  Uuid uuid;
  std::memcpy(uuid.data, data.data() + 1 + sizeof(Uuid), sizeof(uuid.data));
  return uuid;
}

inline std::pair<ChunkId, ChunkId> candidateChunkRangeForTable(const Uuid &table) {
  std::string prefix(1, kCandidatePrefix);
  prefix.append(table.asStringView());
  ChunkId begin(std::move(prefix));
  return {begin, begin.incrementedAsBigEndian()};
}

// Maintenance hint, not an owner directory or permission to remove data.
DEFINE_SERDE_HELPER_STRUCT(ChunkCandidateRecord) {
  SERDE_STRUCT_FIELD(chainId, flat::ChainId{});
  SERDE_STRUCT_FIELD(chunkChainTableId, Varint32{});
  SERDE_STRUCT_FIELD(chunkChainTableVersion, Varint32{});
  SERDE_STRUCT_FIELD(capacityBytes, uint64_t{});
  SERDE_STRUCT_FIELD(offsets, std::vector<Varint64>{});  // N+1 immutable payload boundaries, starting at zero.
  SERDE_STRUCT_FIELD(retired, std::vector<uint64_t>{});  // One bit per entry; fixed word count.
  SERDE_STRUCT_FIELD(checkedAtUs, uint64_t{});
  SERDE_STRUCT_FIELD(liveBytes, uint64_t{});  // Full-check result for reclamation/old readers, not bitmap accounting.
  SERDE_STRUCT_FIELD(observationComplete, bool{false});
  SERDE_STRUCT_FIELD(unreferencedSinceUs, uint64_t{});
  // Saved at creation. Old records gain them from a full check whose Footer matches the directory.
  SERDE_STRUCT_FIELD(blobLength, uint32_t{});
  SERDE_STRUCT_FIELD(footerLength, uint32_t{});

 public:
  FooterReadLayout footerLayout(uint32_t legacyChunkSize) const {
    if (!blobLength) return {legacyChunkSize, 0};
    return {blobLength, footerLength};
  }
  uint64_t payloadBytes() const { return offsets.empty() ? 0 : uint64_t(offsets.back()); }
  // Every entry retired. Each bit is evidence, so no KeyRecord references the Blob now or later.
  bool fullyRetired() const;
  // Entries the bitmap marks retired. Unused bits of the last word are always zero (the decoder checks it).
  uint64_t retiredCount() const {
    uint64_t count = 0;
    for (const uint64_t word : retired) count += std::popcount(word);
    return count;
  }
  // A complete zero-reference observation that has started the reader grace.
  bool zeroObserved() const { return observationComplete && liveBytes == 0 && unreferencedSinceUs != 0; }
  // Updates the reference-check state at `nowUs` (`observedLiveBytes` is nullopt when the check did not complete).
  void recordObservation(uint64_t nowUs, std::optional<uint64_t> observedLiveBytes);
  // Sum of entries not marked retired; used for selection, never deletion.
  uint64_t estimatedLiveBytes() const;
  // Footer bytes left by unretired entries: the fixed part, as the full check counts it, plus the saved entry
  // bytes scaled by the unretired count. Selection only. The average errs high when retired entries had larger
  // keys/tags than the rest, which can delay re-selection until more entries retire. nullopt for old records
  // and for lengths that cannot belong to the Blob, so callers fall back to the full check.
  std::optional<uint64_t> estimatedLiveFooterBytes() const;
  Result<Void> retire(uint64_t offset, uint64_t size);
  Result<Void> validateLayout(const TableConfig &config) const {
    if (chunkChainTableId != config.chunk_chain_table_id().toUnderType() ||
        capacityBytes != config.chunkDataCapacity()) {
      return makeError(StatusCode::kDataCorruption, "Candidate table layout mismatch");
    }
    return Void{};
  }
};

Result<ChunkCandidateRecord> deserializeCandidateRecord(std::string_view bytes);

/// Compaction's source rule: payload / data capacity and Footer bytes / Footer budget are both below `threshold`.
/// Pending collection registers closed, fully published Chunks by the same rule.
inline bool isUnderutilized(const TableConfig &config, double threshold, uint64_t payloadBytes, uint64_t footerBytes) {
  return static_cast<double>(payloadBytes) / config.chunkDataCapacity() < threshold &&
         static_cast<double>(footerBytes) / config.footer_reserved() < threshold;
}

struct CandidatePassOptions {
  enum class Mode {
    kCollect,  // Consume Pending hints. Removes Blobs only for never-published chunks (removeUnpublished).
    kCheck,    // Refresh Candidate observations, never remove Blobs.
    // Fully retired Candidates: reader grace from the zero observation, then delete without inspection.
    // Others: complete zero-reference observation, reader grace, then a fresh reference check.
    kReclaim,
  };
  enum class Selection {
    kAll,
    kNeedsObservation,  // Incomplete or expired positive observations; leave complete zeros to the reclaim pass.
    kReadyToReclaim,    // Complete zero observations whose reader grace has elapsed.
    // Full bitmaps only, from the inline value: no Footer or KeyRecord read. For tables counted by the journal,
    // which drop observation-based reclamation. Reclaim mode.
    kFullyRetired,
  };
  Mode mode = Mode::kCollect;
  Selection selection = Selection::kAll;
  TableScanOptions scan{};          // Bounds active chains and their shared Chunk-processing concurrency.
  Duration pendingMinAge = 10_min;  // Allocation and legacy RemoveRef only; explicit refs can be merged immediately.
  Duration checkInterval = 30_min;
  Duration reclaimGrace = kCandidateReclaimGrace;
  // Collect only: a closed Allocation's fully published Chunk gets a Candidate when isUnderutilized, so Compaction
  // can merge it. The service and CLI pass compact_utilization_percent, Compaction's threshold. Range (0, 1].
  double compactUtilizationThreshold = 0.5;
  // Collect only: remove the Blob of a closed group's chunk whose entries were all unpublished. Off keeps such
  // Pendings for a later pass, so the service's reclaim switch also stops this physical deletion.
  bool removeUnpublished = false;
  // Collect only: an unclosed Allocation waits this long (at least pendingMinAge), then the entries of its chunks
  // that no KeyRecord references are retired. Every publication of the group has ended by then. Unset registers
  // its chunks at pendingMinAge without a reference check.
  std::optional<Duration> settleUnclosedAfter{};
  // Service only: populate `CandidatePassResult::reclaimHints` for in-process FastReclaim. CLI leaves this false so
  // whole-table scans never accumulate unconsumed hints.
  bool collectReclaimHints = false;

  Result<Void> validate(const TableConfig &config, size_t cursorCount, size_t chainCount) const;
  // Earliest UTC timestamp (0 = immediately) at which `needsInspection` holds for `record` without a write;
  // nullopt if this pass never acts on `record` in its current state (assigned to another pass, or unset timestamp).
  std::optional<uint64_t> inspectionDueUs(const ChunkCandidateRecord &record) const;
  bool needsInspection(const ChunkCandidateRecord &record, uint64_t nowUs) const;
  std::string_view workName() const {
    if (mode == Mode::kCollect) return "pending";
    return selection == Selection::kReadyToReclaim || selection == Selection::kFullyRetired ? "reclaim" : "candidate";
  }
};

// The Pendings a collect pass listed, sorted by what the pass could do with each when it listed it: per kind, the
// record count and the age of the oldest record. A gauge over one sweep, not a counter.
struct PendingBacklog {
  struct CountAndOldest {
    uint64_t records = 0;
    uint64_t oldestAgeUs = 0;

    void add(uint64_t ageUs) {
      ++records;
      oldestAgeUs = std::max(oldestAgeUs, ageUs);
    }
    CountAndOldest &operator+=(const CountAndOldest &other) {
      records += other.records;
      oldestAgeUs = std::max(oldestAgeUs, other.oldestAgeUs);
      return *this;
    }
  };

  // Allocations without an outcome, younger than the settle age (pendingMinAge when the pass settles nothing).
  CountAndOldest unclosed;
  // Other Allocations younger than pendingMinAge.
  CountAndOldest young;
  // Allocations at least that old, and every RemoveRef: the pass's work.
  CountAndOldest ready;

  PendingBacklog &operator+=(const PendingBacklog &other) {
    unclosed += other.unclosed;
    young += other.young;
    ready += other.ready;
    return *this;
  }
};

// Hint that a Candidate transitioned to fullyRetired / zeroObserved and will become eligible for reclamation after
// `kCandidateReclaimGrace`. Pure in-memory hint: the Candidate record in KeyStore remains the single source of truth.
struct ReclaimCandidateHint {
  ChunkId candidateId;
  uint64_t unreferencedSinceUs = 0;
};

inline void maybeRecordReclaimHint(const ChunkId &candidateId,
                                   const ChunkCandidateRecord &record,
                                   std::vector<ReclaimCandidateHint> *outHints) {
  if (outHints != nullptr && (record.fullyRetired() || record.zeroObserved()) && record.unreferencedSinceUs != 0) {
    outHints->push_back(
        ReclaimCandidateHint{.candidateId = candidateId, .unreferencedSinceUs = record.unreferencedSinceUs});
  }
}

struct CandidatePassResult {
  uint64_t scanned = 0;
  uint64_t updated = 0;
  uint64_t pendingFinished = 0;
  uint64_t missing = 0;
  uint64_t blobsRemoved = 0;
  uint64_t candidatesRemoved = 0;
  uint64_t deferred = 0;  // Left untouched: not due yet, or assigned to another pass; no HDD IO or mutation.
  // Earliest inspectionDueUs among `deferred` Candidates; nullopt if none becomes due by time alone.
  std::optional<uint64_t> nextDueUs{};
  uint64_t skipped = 0;
  // Fully retired Candidates left in place by this pass (still in reader grace, reclaim disabled, or blocked),
  // and the longest wait among them since their zero observation. A gauge over one sweep, not a counter.
  uint64_t reclaimBacklog = 0;
  uint64_t reclaimOldestAgeUs = 0;
  // Collect only: the decoded Pendings this pass listed. A failed page that is listed again counts again.
  PendingBacklog pendingBacklog;
  // From Pendings removed and Blobs reclaimed. Internal per-batch accumulator: runCandidatePass and
  // reclaimCandidates move these into their `statsDelta` output argument before returning.
  TableStatsDelta statsDelta{};
  // Candidates that became fullyRetired or zeroObserved during this pass (waiting out reader grace in ReclaimQueue).
  std::vector<ReclaimCandidateHint> reclaimHints;

  CandidatePassResult &operator+=(const CandidatePassResult &other) {
    scanned += other.scanned;
    updated += other.updated;
    pendingFinished += other.pendingFinished;
    missing += other.missing;
    blobsRemoved += other.blobsRemoved;
    candidatesRemoved += other.candidatesRemoved;
    deferred += other.deferred;
    if (other.nextDueUs) nextDueUs = std::min(nextDueUs.value_or(*other.nextDueUs), *other.nextDueUs);
    skipped += other.skipped;
    reclaimBacklog += other.reclaimBacklog;
    reclaimOldestAgeUs = std::max(reclaimOldestAgeUs, other.reclaimOldestAgeUs);
    pendingBacklog += other.pendingBacklog;
    statsDelta += other.statsDelta;
    reclaimHints.insert(reclaimHints.end(), other.reclaimHints.begin(), other.reclaimHints.end());
    return *this;
  }
};

CoTryTask<CandidatePassResult> runCandidatePass(KeyStore &keyStore,
                                                ChunkStore &chunkStore,
                                                ChunkBufAllocator &allocator,
                                                Uuid table,
                                                const TableConfig &config,
                                                const CandidatePassOptions &options,
                                                const flat::UserInfo &user,
                                                const std::atomic<bool> &stopRequested,
                                                std::span<ChainScanCursor> cursors,
                                                TableStatsDelta &statsDelta);

// One entry of a chunk, by its payload offset and length, as Pending refs and KeyRecord locations give it.
struct RetiredRange {
  uint64_t offset;
  uint64_t size;
};

// Entries of one chunk that no KeyRecord references now or later: the same evidence as a RemoveRef with these refs.
struct ChunkRetirement {
  Uuid chunk;
  std::vector<RetiredRange> ranges;
};

// Marks each chunk's entries retired in its Candidate: one batch read and one batch of ETag CAS writes. A CAS
// conflict is ordinary (Pending collection, other outputs of the same Compaction and observations write the same
// Candidates; bits only get set, so re-reading and setting again is safe): conflicting chunks are re-read and written
// again, with a backoff doubling from 1ms to 32ms, up to kCandidateRetireAttempts rounds in all and within `deadline`.
// Any other failure ends a chunk at once. A write that fills a bitmap records the zero observation that starts the
// reader grace. Per chunk, in order: the bits newly set (0: all set already, nothing written), nullopt without writing
// when the chunk has no Candidate, or an error (conflicts persisted, the Candidate disagrees with a range, IO).
inline constexpr uint32_t kCandidateRetireAttempts = 10;
using RetirementOutcome = Result<std::optional<uint64_t>>;
CoTryTask<std::vector<RetirementOutcome>> retireInCandidates(KeyStore &keyStore,
                                                             Uuid table,
                                                             const TableConfig &config,
                                                             std::span<const ChunkRetirement> chunks,
                                                             const flat::UserInfo &user,
                                                             Deadline deadline,
                                                             const std::atomic<bool> &stopRequested,
                                                             std::vector<ReclaimCandidateHint> *reclaimHints);

// Batched point reclamation for Candidate ChunkIds already known to be due (e.g. from Compaction or ReclaimQueue).
// Stats changes (including from partial batches on error) are always moved into `statsDelta`.
CoTryTask<CandidatePassResult> reclaimCandidates(KeyStore &keyStore,
                                                 ChunkStore &chunkStore,
                                                 ChunkBufAllocator &allocator,
                                                 Uuid table,
                                                 std::span<const ChunkId> candidateIds,
                                                 const TableConfig &config,
                                                 const CandidatePassOptions &options,
                                                 const flat::UserInfo &user,
                                                 Deadline deadline,
                                                 const std::atomic<bool> &stopRequested,
                                                 TableStatsDelta &statsDelta);

}  // namespace hf3fs::blob_kv::maintenance
