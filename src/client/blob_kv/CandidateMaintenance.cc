#include "client/blob_kv/CandidateMaintenance.h"

#include <bit>
#include <folly/container/F14Map.h>
#include <folly/experimental/Bits.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/small_vector.h>
#include <limits>
#include <numeric>

#include "client/blob_kv/BlobKVClient.h"
#include "client/blob_kv/TableCatalog.h"
#include "common/utils/LockManager.h"
#include "common/utils/SemaphoreGuard.h"

namespace hf3fs::blob_kv::maintenance {
namespace {

using Bits = folly::Bits<uint64_t>;

constexpr auto kCasBackoff = std::chrono::milliseconds(1);
constexpr uint32_t kErrorLogIntervalMs = 10'000;

// Zero means no observation; a backward wall clock must not satisfy the interval.
bool hasElapsed(uint64_t nowUs, uint64_t sinceUs, Duration interval) {
  return sinceUs != 0 && nowUs >= sinceUs && nowUs - sinceUs >= uint64_t(interval.asUs().count());
}

// UTC timestamp at which `interval` has elapsed since `sinceUs`; nullopt when `sinceUs == 0` (unset).
std::optional<uint64_t> elapsesAt(uint64_t sinceUs, Duration interval) {
  if (!sinceUs) return std::nullopt;
  const auto waitUs = static_cast<uint64_t>(std::max<int64_t>(0, interval.asUs().count()));
  return sinceUs > std::numeric_limits<uint64_t>::max() - waitUs ? std::numeric_limits<uint64_t>::max()
                                                                 : sinceUs + waitUs;
}

// Marks `ranges` retired in `record`; returns how many of them were not retired yet.
Result<uint64_t> retireRanges(ChunkCandidateRecord &record, std::span<const RetiredRange> ranges) {
  const uint64_t before = record.retiredCount();
  for (const RetiredRange &range : ranges) RETURN_ON_ERROR(record.retire(range.offset, range.size));
  return record.retiredCount() - before;
}

// Counts a fully retired Candidate left in place by this pass.
void countReclaimBacklog(CandidatePassResult &result, const ChunkCandidateRecord &record, uint64_t nowUs) {
  ++result.reclaimBacklog;
  if (record.unreferencedSinceUs && nowUs >= record.unreferencedSinceUs) {
    result.reclaimOldestAgeUs = std::max(result.reclaimOldestAgeUs, nowUs - record.unreferencedSinceUs);
  }
}

void observe(ChunkCandidateRecord &record, const ChunkInspection &inspection) {
  record.recordObservation(UtcTime::now().toMicroseconds(), inspection.references.liveBytes);
  // Blobs are immutable: a Footer matching the saved directory supplies an old record's missing lengths.
  if (!record.blobLength && inspection.footerOffsets && *inspection.footerOffsets == record.offsets) {
    record.blobLength = inspection.layout.blobLength;
    record.footerLength = inspection.layout.footerLength;
  }
}

struct CandidateItem {
  ChunkCandidateRecord record;
  ETag etag;
};

// Created only after reader grace and either a full bitmap or a fresh full check and its observation CAS.
struct PreparedReclaim {
  ChunkStore::RemoveOp blob;
  KeyStore::RemoveOp candidate;
  uint64_t blobLength;                               // From the Candidate; 0 when an old record never learned it.
  std::optional<ChunkCandidateRecord> fullyRetired;  // Set for bitmap evidence; a failed removal stays backlog.
};

Result<ChunkCandidateRecord> decodeCandidate(const KeyStore::ReadResult &read, const TableConfig &config) {
  CHECK_RESULT(record,
               deserializeCandidateRecord({reinterpret_cast<const char *>(read.data.data()), read.data.size()}));
  if (read.etag.empty()) return makeError(StatusCode::kDataCorruption, "Candidate has no ETag");
  RETURN_ON_ERROR(record.validateLayout(config));
  return record;
}

// One Chunk of a closed Allocation. Entries are numbered within the Chunk: Footer directory order = offset order =
// Allocation numbering, so they index the Candidate bitmap directly.
struct ClosedChunk {
  uint64_t entries = 0;               // entryCounts of the Chunk; must match the Candidate directory.
  std::vector<uint64_t> unpublished;  // Never published by the group: as good as retired.
  std::vector<Varint64> offsets;      // From entryLengths: a new Candidate's directory without a Footer read.

  bool allUnpublished() const { return unpublished.size() == entries; }
};

// What to do with chunk `range` of a closed, validated Allocation; nullopt when nothing: fully published and not
// what Compaction would select.
std::optional<ClosedChunk> planClosedChunk(const PendingRecord &record,
                                           AllocationEntryRange range,
                                           FooterReadLayout layout,
                                           const TableConfig &config,
                                           double compactUtilizationThreshold) {
  ClosedChunk chunk{.entries = range.end - range.begin, .unpublished = {}, .offsets = {}};
  for (auto entry = range.begin; entry < range.end; ++entry) {
    if (record.outcome->isUnpublished(entry)) chunk.unpublished.push_back(entry - range.begin);
  }
  if (chunk.allUnpublished()) return chunk;
  uint64_t lengths = 0;  // Sum of the Chunk's entryLengths.
  const auto &entryLengths = record.outcome->entryLengths;
  if (!entryLengths.empty()) {
    chunk.offsets.emplace_back(lengths);
    for (auto entry = range.begin; entry < range.end; ++entry) {
      chunk.offsets.emplace_back(lengths += entryLengths[entry]);
    }
  }
  if (!chunk.unpublished.empty()) return chunk;
  // A group of several chunks is a multipart value, whose parts Compaction never relocates: nothing to register.
  if (record.chunkUuids.size() > 1) return std::nullopt;
  // Without entryLengths, blobLength - footerLength bounds the payload from above (padding included), so borderline
  // Chunks are left out. Unknown lengths register nothing.
  if (!layout.valid(config.chunk_size(), config.footer_reserved()) || !layout.footerLength) return std::nullopt;
  const uint64_t payload = chunk.offsets.empty() ? layout.blobLength - layout.footerLength : lengths;
  if (!isUnderutilized(config, compactUtilizationThreshold, payload, layout.footerLength)) return std::nullopt;
  return chunk;
}

// How the table's journaled counts change once this Pending is consumed. A closed Allocation adds its published
// keys and the chunks it keeps; a RemoveRef subtracts its keys and the bytes of its refs. An unclosed Allocation was
// never counted: maintenance cannot know what it published.
TableStatsDelta pendingStatsDelta(const PendingRecord &record) {
  TableStatsDelta delta;
  if (record.kind == PendingKind::kRemoveRef) {
    delta.liveKeys = -static_cast<int64_t>(record.keys.size());
    for (const auto &ref : record.refs) delta.logicalBytes -= static_cast<int64_t>(uint64_t(ref.size));
    return delta;
  }
  if (!record.outcome) return delta;
  const auto &outcome = *record.outcome;
  delta.liveKeys = uint32_t(outcome.publishedKeys);
  delta.logicalBytes = static_cast<int64_t>(uint64_t(outcome.publishedBytes));
  const auto ranges = allocationEntryRanges(outcome);
  const bool withLengths = record.blobLengths.size() == record.chunkUuids.size();
  for (size_t chunk = 0; chunk < ranges.size(); ++chunk) {
    bool kept = false;  // A wholly unpublished chunk is removed unread.
    for (auto entry = ranges[chunk].begin; entry < ranges[chunk].end && !kept; ++entry) {
      kept = !outcome.isUnpublished(entry);
    }
    if (!kept) continue;
    ++delta.hddBlobs;
    if (withLengths) delta.hddCapacityBytes += uint32_t(record.blobLengths[chunk]);
  }
  return delta;
}

// Pending hints for one physical Chunk, merged within the current SSD page.
struct CandidateHints {
  Uuid uuid;
  flat::ChainId chain;  // HDD chain resolved from the historical chain-table version.
  uint32_t version;
  std::vector<std::string> keys;            // Owner hints, not a complete list of keys in the Chunk.
  std::vector<RetiredRange> retiredRanges;  // Entries to mark in Candidate's bitmap.
  // Page-local Pending indices; each Pending is acknowledged only after all its Chunks succeed.
  std::vector<size_t> pendingIndices;
  bool hasLegacyRemoveRef = false;  // RemoveRef without ranges needs the compatibility inspection path.
  bool settleUnclosed = false;      // From an old enough unclosed Allocation: retire all unreferenced entries.
  FooterReadLayout layout;
  std::optional<ClosedChunk> closed;  // From a closed Allocation: delete the Blob if all unpublished, else register.
};

class CandidatePass {
 public:
  CandidatePass(KeyStore &keys,
                ChunkStore &chunks,
                ChunkBufAllocator &allocator,
                Uuid table,
                const TableConfig &config,
                const CandidatePassOptions &options,
                const flat::UserInfo &user,
                Deadline deadline,
                const std::atomic<bool> &stop)
      : keys_(keys),
        chunks_(chunks),
        allocator_(allocator),
        table_(table),
        config_(config),
        options_(options),
        user_(user),
        stop_(stop),
        deadline_(deadline),
        chunkSlots_(options.scan.chainConcurrency, options.scan.chainConcurrency),
        pendingLocks_(options.mode == CandidatePassOptions::Mode::kCollect ? std::make_unique<CoUniqueLockManager>(4099)
                                                                           : nullptr) {}

  CoTryTask<CandidatePassResult> run(std::span<ChainScanCursor> cursors);
  // The stats changes run consumed, also when it fails: the Pendings and Blobs behind them are gone.
  const TableStatsDelta &statsDelta() const { return statsDelta_; }
  // Refresh the observation; only kReclaim may also delete the Blob.
  CoTryTask<void> processCandidates(std::span<const ChunkId> ids, CandidatePassResult &result);

 private:
  std::string_view metricWork() const { return options_.workName(); }

  Result<Void> running() const {
    if (stop_.load(std::memory_order_relaxed)) return makeError(StatusCode::kInterrupted);
    if (deadline_.expired()) return makeError(deadlineExceeded("Candidate maintenance"));
    return Void{};
  }

  CoTryTask<std::optional<CandidateItem>> read(const ChunkId &id);
  CoTryTask<ETag> write(const ChunkId &id, const CandidateItem &item, CandidatePassResult *outResult);
  CoTryTask<uint64_t> remove(const ChunkId &id, const ETag &etag);
  CoTryTask<ChunkInspection> inspect(const CandidateHints &hint, FooterReadLayout layout);
  CoTryTask<ChunkInspection> inspectUnreferenced(const CandidateHints &hint, CandidateItem &item);
  CoTryTask<void> collectPending(size_t chainIndex, ChainScanCursor &cursor, CandidatePassResult &result);
  CoTryTask<void> scanCandidates(flat::ChainId chain, ChainScanCursor &cursor, CandidatePassResult &result);
  CoTryTask<CandidatePassResult> collectChunk(const CandidateHints &hint);
  CoTryTask<CandidatePassResult> checkCandidate(const ChunkId &id, std::optional<PreparedReclaim> &reclaim);
  CoTryTask<CandidatePassResult> settleFullyRetired(const ChunkId &id,
                                                    CandidateItem &item,
                                                    uint64_t nowUs,
                                                    std::optional<PreparedReclaim> &reclaim);
  Result<flat::ChainId> resolveChain(const Uuid &uuid, uint32_t version) const;
  // Records a Candidate left untouched by this pass (not due yet, or assigned to another pass).
  void deferCandidate(CandidatePassResult &result, const ChunkCandidateRecord &record, uint64_t nowUs) const {
    ++result.deferred;
    if (const auto dueUs = options_.inspectionDueUs(record)) {
      result.nextDueUs = std::min(result.nextDueUs.value_or(*dueUs), *dueUs);
    }
    if (record.fullyRetired()) countReclaimBacklog(result, record, nowUs);
  }
  CoTryTask<void> reclaimPrepared(std::span<const PreparedReclaim> prepared, CandidatePassResult &result);

  KeyStore &keys_;
  ChunkStore &chunks_;
  ChunkBufAllocator &allocator_;
  Uuid table_;
  const TableConfig &config_;
  const CandidatePassOptions &options_;
  const flat::UserInfo &user_;
  const std::atomic<bool> &stop_;
  Deadline deadline_;
  Semaphore chunkSlots_;  // Active Chunk budget shared by all chain scans, including CAS and IO.
  std::unique_ptr<CoUniqueLockManager> pendingLocks_;  // Collect only; same-Chunk waiters hold no IO slot.
  std::atomic<bool> failed_{false};
  std::atomic<uint64_t> scanned_{0};
  std::atomic<uint64_t> removed_{0};
  TableStatsDelta statsDelta_;
};

CoTryTask<CandidatePassResult> CandidatePass::run(std::span<ChainScanCursor> cursors) {
  const bool sliced = !cursors.empty();
  std::vector<ChainScanCursor> local(sliced ? 0 : keys_.chains().size());
  if (!sliced) cursors = local;
  std::vector<CandidatePassResult> results(keys_.chains().size());
  const auto scanChain = [&](size_t chain) -> CoTryTask<void> {
    if (options_.mode == CandidatePassOptions::Mode::kCollect) {
      return collectPending(chain, cursors[chain], results[chain]);
    }
    return scanCandidates(keys_.chains()[chain], cursors[chain], results[chain]);
  };
  const auto scan = [&](size_t chain) -> CoTryTask<void> {
    auto part = co_await scanChain(chain);
    if (!part) {
      if (!sliced) failed_.store(true, std::memory_order_relaxed);
      cursors[chain].retryLater();
    }
    co_return part;
  };
  const std::vector<size_t> active = selectScanChains(cursors, options_.scan, std::identity{});
  std::vector<CoTryTask<void>> tasks;
  for (auto chain : active) tasks.push_back(scan(chain));
  auto parts = co_await folly::coro::collectAllWindowed(std::move(tasks), options_.scan.chainConcurrency);
  for (auto &part : results) statsDelta_ += std::exchange(part.statsDelta, {});
  CandidatePassResult result;
  for (const auto &part : parts) {
    if (!part) {
      if (!sliced) co_return makeError(part.error());
      recordMaintenanceIssue(table_, metricWork(), part.error());
      ++result.skipped;
      XLOGF(WARN, "Candidate scan slice failed: table={} error={}", table_, part.error());
    }
  }
  for (const auto &part : results) result += part;
  if (!sliced) CO_RETURN_ON_ERROR(running());
  if (stop_.load(std::memory_order_relaxed)) co_return makeError(StatusCode::kInterrupted);
  co_return result;
}

CoTryTask<std::optional<CandidateItem>> CandidatePass::read(const ChunkId &id) {
  CO_RETURN_ON_ERROR(running());
  auto reads = co_await keys_.batchRead(table_, {&id, 1}, user_, deadline_);
  CO_RETURN_ON_ERROR(reads);
  auto &read = reads->front();
  if (!read.found) {
    if (read.status.code() == StorageClientCode::kChunkNotFound) co_return std::nullopt;
    co_return makeError(std::move(read.status));
  }
  auto record = decodeCandidate(read, config_);
  CO_RETURN_ON_ERROR(record);
  co_return CandidateItem{.record = std::move(*record), .etag = std::move(read.etag)};
}

CoTryTask<ETag> CandidatePass::write(const ChunkId &id, const CandidateItem &item, CandidatePassResult *outResult) {
  CO_RETURN_ON_ERROR(running());
  auto bytes = serde::serialize(item.record);
  KeyStore::WriteOp op{
      .chunkId = id,
      .data = {reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()},
      .expectedTag = item.etag,
      .failIfExists = item.etag.empty(),
  };
  CO_RETURN_ON_ERROR(co_await keys_.batchWrite(table_, {&op, 1}, user_, deadline_));
  if (!op.result.isOK()) co_return makeError(std::move(op.result));
  if (op.resultEtag.empty()) co_return makeError(StatusCode::kDataCorruption, "Candidate write returned no ETag");
  if (options_.collectReclaimHints && options_.mode != CandidatePassOptions::Mode::kReclaim) {
    maybeRecordReclaimHint(id, item.record, outResult != nullptr ? &outResult->reclaimHints : nullptr);
  }
  co_return std::move(op.resultEtag);
}

CoTryTask<uint64_t> CandidatePass::remove(const ChunkId &id, const ETag &etag) {
  CO_RETURN_ON_ERROR(running());
  KeyStore::RemoveOp op{.chunkId = id, .expectedTag = etag, .result = Status::OK};
  CO_RETURN_ON_ERROR(co_await keys_.batchRemove(table_, {&op, 1}, user_, deadline_));
  if (!op.result.isOK()) co_return makeError(std::move(op.result));
  co_return op.numRemoved;
}

CoTryTask<ChunkInspection> CandidatePass::inspect(const CandidateHints &hint, FooterReadLayout layout) {
  CO_RETURN_ON_ERROR(running());
  ChunkInspectionRequest request{.uuid = hint.uuid,
                                 .tableId = config_.chunk_chain_table_id(),
                                 .version = flat::ChainTableVersion(hint.version),
                                 .checkMode = PendingCheckMode::kAllKeys,
                                 .layout = layout,
                                 .hintAllFooterKeys = hint.settleUnclosed};
  for (const auto &key : hint.keys) request.keys.push_back(key);
  auto inspection = co_await inspectChunk(keys_, chunks_, allocator_, table_, request, config_, user_, deadline_);
  CO_RETURN_ON_ERROR(inspection);
  if (inspection->chunk.chainId != hint.chain) {
    co_return makeError(StorageClientCode::kRoutingError, "Candidate historical chain mismatch");
  }
  co_return inspection;
}

// Old RemoveRef hints have no exact offsets. Inspect the Footer, but retire only hinted keys' unreferenced entries.
// Allocation and explicit refs never read KeyRecords here.
// A complete reference check of the chunk: entries of hint keys (all keys when settling) no KeyRecord references.
CoTryTask<ChunkInspection> CandidatePass::inspectUnreferenced(const CandidateHints &hint, CandidateItem &item) {
  FooterReadLayout layout = hint.layout;
  if (!item.etag.empty()) layout = item.record.footerLayout(config_.chunk_size());
  auto inspection = co_await inspect(hint, layout);
  Status status = inspection ? inspection->status : inspection.error();
  if (inspection && status.isOK() && !inspection->hddMissing) {
    if (!inspection->references.liveBytes.has_value() || !inspection->footerOffsets ||
        inspection->references.unreferencedHintEntries.empty() ||
        (!item.etag.empty() && item.record.offsets != *inspection->footerOffsets)) {
      status = Status(StatusCode::kDataCorruption, "Incomplete or mismatched Footer directory for a reference check");
    }
  }
  if (!status.isOK()) {
    if (!item.etag.empty()) {
      observe(item.record, {});
      CO_RETURN_ON_ERROR(co_await write(makeCandidateChunkId(table_, hint.uuid), item, /*outResult=*/nullptr));
    }
    co_return makeError(std::move(status));
  }
  co_return inspection;
}

CoTryTask<CandidatePassResult> CandidatePass::collectChunk(const CandidateHints &hint) {
  // Cross-process updates still use CAS. Waiters hold no Chunk slot; every holder shares this pass's deadline.
  auto lock = co_await pendingLocks_->co_scoped_lock(hint.uuid);
  SemaphoreGuard guard(chunkSlots_);
  if (!co_await guard.coTryWaitFor(deadline_.timePoint() - SteadyClock::now()))
    co_return makeError(deadlineExceeded("Pending chunk slot"));
  CO_RETURN_ON_ERROR(running());
  // No KeyRecord references the chunk now or later: delete the Blob without a Candidate. Removing an absent Blob
  // succeeds. A RemoveRef for it in the same page only adds that fact (see AllocationOutcome::unpublishedBitmap).
  const auto id = makeCandidateChunkId(table_, hint.uuid);
  if (hint.closed && hint.closed->allUnpublished()) {
    ChunkStore::RemoveOp blob{.chunkId = makeBlobId(table_, hint.uuid), .chainId = hint.chain};
    CO_RETURN_ON_ERROR(co_await chunks_.batchRemove(table_, {&blob, 1}, user_, deadline_));
    if (!blob.result.isOK()) co_return makeError(std::move(blob.result));
    CandidatePassResult result{.blobsRemoved = blob.numRemoved};
    // A RemoveRef consumed in an earlier pass may have registered the chunk with a partial bitmap. Nothing would
    // remove that Candidate once its Blob is gone: a bitmap-only Reclaim never selects it, and HDD inventory never
    // lists it. A conflict keeps the Pending for the next pass.
    auto found = co_await read(id);
    CO_RETURN_ON_ERROR(found);
    if (found->has_value()) {
      auto removed = co_await remove(id, (*found)->etag);
      CO_RETURN_ON_ERROR(removed);
      result.candidatesRemoved = *removed;
    }
    co_return result;
  }
  auto found = co_await read(id);
  CO_RETURN_ON_ERROR(found);
  CandidateItem item = found->has_value() ? std::move(**found) : CandidateItem{};
  if (!item.etag.empty() && item.record.chainId != hint.chain) {
    co_return makeError(StatusCode::kDataCorruption, "Candidate chain conflicts with Pending");
  }

  std::optional<ChunkInspection> observation;
  if (hint.hasLegacyRemoveRef || hint.settleUnclosed) {
    auto inspected = co_await inspectUnreferenced(hint, item);
    CO_RETURN_ON_ERROR(inspected);
    if (inspected->hddMissing) {
      XLOGF_EVERY_MS(WARN, kErrorLogIntervalMs, "Pending Blob missing: table={} chunk={}", table_, hint.uuid);
      // A Candidate of a deleted Blob would stay forever where only full bitmaps are reclaimed.
      CandidatePassResult missing{.missing = 1};
      if (!item.etag.empty()) {
        auto removed = co_await remove(id, item.etag);
        CO_RETURN_ON_ERROR(removed);
        missing.candidatesRemoved = *removed;
      }
      co_return missing;
    }
    observation = std::move(*inspected);
  }
  // A repeated or late Allocation only ensures registration; never reset bits or check timestamps.
  const bool retiresUnpublished = hint.closed && !hint.closed->unpublished.empty();
  if (!item.etag.empty() && hint.retiredRanges.empty() && !retiresUnpublished && !observation)
    co_return CandidatePassResult{};
  if (item.etag.empty() && observation && observation->footerOffsets) {
    item.record.offsets = std::move(*observation->footerOffsets);
    item.record.blobLength = observation->layout.blobLength;
    item.record.footerLength = observation->layout.footerLength;
  } else if (item.etag.empty() && hint.closed && !hint.closed->offsets.empty() &&
             hint.layout.valid(config_.chunk_size(), config_.footer_reserved())) {
    // The Allocation's entry lengths and Blob layout replace the Footer read; Compaction verifies them against the
    // Footer before merging.
    item.record.offsets = hint.closed->offsets;
    item.record.blobLength = hint.layout.blobLength;
    item.record.footerLength = hint.layout.footerLength;
  } else if (item.etag.empty()) {
    CO_RETURN_ON_ERROR(running());
    const auto blob = makeBlobId(table_, hint.uuid);
    auto footers = co_await batchReadFooters(chunks_,
                                             allocator_,
                                             table_,
                                             {&blob, 1},
                                             {&hint.chain, 1},
                                             {&hint.layout, 1},
                                             config_.chunk_size(),
                                             config_.footer_reserved(),
                                             user_,
                                             deadline_);
    CO_RETURN_ON_ERROR(footers);
    const auto &footer = footers->front();
    if (footer.isMissing()) {
      XLOGF_EVERY_MS(WARN, kErrorLogIntervalMs, "Pending Blob missing: table={} chunk={}", table_, hint.uuid);
      co_return CandidatePassResult{.missing = 1};
    }
    auto directory = footerDirectory(footer, table_);
    CO_RETURN_ON_ERROR(directory);
    item.record.offsets = std::move(directory->offsets);
    item.record.blobLength = footer.blobLength;
    item.record.footerLength = footer.footer.wireSize();
  }
  if (item.etag.empty()) {
    if (item.record.offsets.empty() || item.record.payloadBytes() > config_.chunkDataCapacity()) {
      co_return makeError(StatusCode::kDataCorruption, "Candidate requires contiguous payload within capacity");
    }
    item.record.chainId = hint.chain;
    item.record.chunkChainTableId = config_.chunk_chain_table_id().toUnderType();
    item.record.chunkChainTableVersion = hint.version;
    item.record.capacityBytes = config_.chunkDataCapacity();
    item.record.retired.resize(Bits::blockCount(item.record.offsets.size() - 1), 0);
  }
  // The directory comes from a Footer (read now or when the Candidate was created) unless it was built from this
  // Allocation's lengths. A different entry count means the numbering does not match: retire nothing. This checks
  // only this chunk; its first group index comes from earlier chunks' entryCounts, trusted like the outcome itself.
  if (hint.closed && hint.closed->entries != item.record.offsets.size() - 1) {
    co_return makeError(StatusCode::kDataCorruption,
                        fmt::format("Allocation entryCounts {} differs from the {} entries of the Footer directory",
                                    hint.closed->entries,
                                    item.record.offsets.size() - 1));
  }

  while (true) {
    const auto previousBits = item.record.retired;
    for (const auto &range : hint.retiredRanges) CO_RETURN_ON_ERROR(item.record.retire(range.offset, range.size));
    // In range: the entry count matches the directory, which sizes the bitmap.
    if (hint.closed) {
      for (auto entry : hint.closed->unpublished) Bits::set(item.record.retired.data(), entry);
    }
    if (observation) {
      for (size_t i = 0; i < item.record.retired.size(); ++i) {
        item.record.retired[i] |= observation->references.unreferencedHintEntries[i];
      }
      if (item.record.fullyRetired() && observation->references.liveBytes.value_or(0)) {
        reportFullBitmapLiveBytes(table_, metricWork(), hint.uuid, *observation->references.liveBytes);
      }
      observe(item.record, *observation);
    } else {
      if (!item.etag.empty() && item.record.retired == previousBits) co_return CandidatePassResult{};
      // The write that fills the bitmap also records the zero observation that starts the reader grace.
      if (item.record.fullyRetired()) item.record.recordObservation(UtcTime::now().toMicroseconds(), 0);
    }
    CandidatePassResult result{.updated = 1};
    auto written = co_await write(id, item, &result);
    if (written) {
      co_return result;
    }
    if (!KeyStore::isWriteConflict(written.error()) || observation) co_return makeError(std::move(written.error()));
    co_await folly::coro::sleep(kCasBackoff);
    found = co_await read(id);
    CO_RETURN_ON_ERROR(found);
    // Do not recreate a concurrently removed Candidate from an old initialization.
    if (!found->has_value()) co_return makeError(StorageClientCode::kChunkNotFound);
    if ((**found).record.chainId != hint.chain || (**found).record.offsets != item.record.offsets) {
      co_return makeError(StatusCode::kDataCorruption, "Candidate immutable metadata changed");
    }
    item = std::move(**found);
  }
}

CoTryTask<void> CandidatePass::collectPending(size_t chainIndex,
                                              ChainScanCursor &progress,
                                              CandidatePassResult &result) {
  PendingScanCursor cursor{.chainIndex = chainIndex, .end = progress.end};
  for (uint32_t pages = 0; !options_.scan.pagesPerChain || pages < options_.scan.pagesPerChain; ++pages) {
    if (failed_.load(std::memory_order_relaxed)) co_return Void{};
    CO_RETURN_ON_ERROR(running());
    auto page = co_await scanPendingPage(keys_, table_, cursor, options_.scan.pageSize, user_, deadline_);
    CO_RETURN_ON_ERROR(page);
    result.scanned += page->records.numDiscovered;
    result.skipped += page->records.numInvalid + page->records.numReadFailed;
    auto routing = chunks_.mgmtdClient().getRoutingInfo();
    if (!routing) co_return makeError(StorageClientCode::kRoutingError);
    auto &items = page->records.items;
    const uint64_t nowUs = UtcTime::now().toMicroseconds();
    const uint64_t minAgeUs = options_.pendingMinAge.asUs().count();
    const bool settle = options_.settleUnclosedAfter.has_value();
    const uint64_t settleAgeUs =
        settle ? std::max(minAgeUs, uint64_t(options_.settleUnclosedAfter->asUs().count())) : 0;
    // An unclosed Allocation is handled at the settle age, or at minAgeUs when this pass settles nothing.
    const uint64_t unclosedAgeUs = settle ? settleAgeUs : minAgeUs;
    std::vector<bool> pendingComplete(items.size(), true);
    std::vector<CandidateHints> hints;
    folly::F14FastMap<std::pair<flat::ChainId, Uuid>, size_t> indices;
    for (size_t i = 0; i < items.size(); ++i) {
      const auto &record = items[i].record;
      // A time base in the future is too young at any age limit.
      const bool future = nowUs < record.createTimestampUs;
      const auto age = future ? 0 : nowUs - record.createTimestampUs;
      const bool tooYoung = future || age < minAgeUs;
      const bool settleUnclosed = settle && record.kind == PendingKind::kAllocation && !record.outcome;
      // The settle age must hold by the storage clock too, so a writer whose clock runs behind cannot make a group
      // whose publications may still land look old enough.
      const auto storedUs = static_cast<uint64_t>(std::max<int64_t>(0, items[i].storedAt.toMicroseconds()));
      // No storage time is no evidence of age: keep waiting.
      const bool storedYoung = !storedUs || nowUs < storedUs || nowUs - storedUs < settleAgeUs;
      if (record.kind != PendingKind::kAllocation) {
        result.pendingBacklog.ready.add(age);
      } else if (!record.outcome && (future || age < unclosedAgeUs || (settleUnclosed && storedYoung))) {
        result.pendingBacklog.unclosed.add(age);
      } else if (tooYoung) {
        result.pendingBacklog.young.add(age);
      } else {
        result.pendingBacklog.ready.add(age);
      }
      if (record.kind == PendingKind::kAllocation &&
          (tooYoung || (settleUnclosed && (age < settleAgeUs || storedYoung)))) {
        pendingComplete[i] = false;
        continue;
      }
      const auto version = flat::ChainTableVersion(static_cast<uint32_t>(record.chunkChainTableVersion));
      const auto *route =
          ChunkStore::findHistoricalChainTable(routing->raw().get(), config_.chunk_chain_table_id(), version);
      if (record.chunkChainTableId != config_.chunk_chain_table_id().toUnderType() || !route) {
        pendingComplete[i] = false;
        ++result.skipped;
        recordMaintenanceIssue(table_, "pending", Status(StorageClientCode::kRoutingError));
        XLOGF_EVERY_MS(WARN,
                       kErrorLogIntervalMs,
                       "Pending route unavailable or mismatched: table={} pending={} chain_table={} version={} "
                       "expected_chain_table={}",
                       table_,
                       items[i].pendingChunkId,
                       static_cast<uint32_t>(record.chunkChainTableId),
                       version,
                       config_.chunk_chain_table_id());
        continue;
      }
      // Allocation length arrays use the same indices as chunkUuids.
      // Old or incomplete records have no usable arrays; do not index them.
      const bool hasAllocationLengths = record.kind == PendingKind::kAllocation &&
                                        record.blobLengths.size() == record.chunkUuids.size() &&
                                        record.footerLengths.size() == record.chunkUuids.size();
      // Index refs once instead of scanning all refs for every Chunk.
      // Allocation and legacy hints have no refs and need no index.
      folly::small_vector<bool, 4> chunksWithRefs;
      folly::small_vector<size_t, 4> hintIndices;
      if (!record.refs.empty()) {
        chunksWithRefs.resize(record.chunkUuids.size(), false);
        hintIndices.resize(record.chunkUuids.size());
        for (const auto &ref : record.refs) chunksWithRefs[ref.chunkIndex] = true;
      }
      // Validated by scanPendingPage: a closed record has one entry range per Chunk.
      const auto entryRanges =
          record.outcome ? allocationEntryRanges(*record.outcome) : std::vector<AllocationEntryRange>{};
      for (size_t c = 0; c < record.chunkUuids.size(); ++c) {
        const bool hasRef = !chunksWithRefs.empty() && chunksWithRefs[c];
        if (record.kind == PendingKind::kRemoveRef && !hasRef && tooYoung) {
          pendingComplete[i] = false;
          continue;
        }
        std::optional<ClosedChunk> closed;
        if (record.outcome) {
          const auto layout = hasAllocationLengths ? FooterReadLayout{record.blobLengths[c], record.footerLengths[c]}
                                                   : FooterReadLayout{};
          closed = planClosedChunk(record, entryRanges[c], layout, config_, options_.compactUtilizationThreshold);
          if (!closed) continue;  // Fully published and not small: nothing to register.
          if (closed->allUnpublished() && !options_.removeUnpublished) {
            pendingComplete[i] = false;  // Deletion is off: keep the Pending until it is on.
            continue;
          }
        }
        Uuid uuid;
        std::memcpy(uuid.data, record.chunkUuids[c].data(), sizeof(uuid.data));
        auto blob = makeBlobId(table_, uuid);
        auto chain = route->chains[chunks_.chainMapper()->mapToIndex(table_, blob, route->chains.size())];
        auto [index, inserted] = indices.try_emplace(std::make_pair(chain, uuid), hints.size());
        if (inserted) hints.push_back({.uuid = uuid, .chain = chain, .version = version.toUnderType()});
        auto &hint = hints[index->second];
        // Several Pending records may refer to this same immutable Blob.
        // Keep the first layout with valid bounds; reads still verify it against storage.
        // Missing/invalid layouts fall back to storage discovery when reading the Footer.
        if (hasAllocationLengths && !hint.layout.valid(config_.chunk_size(), config_.footer_reserved())) {
          hint.layout = {record.blobLengths[c], record.footerLengths[c]};
        }
        hint.pendingIndices.push_back(i);
        if (closed) hint.closed = std::move(closed);
        if (settleUnclosed) hint.settleUnclosed = true;
        if (hasRef) hintIndices[c] = index->second;
        if (record.kind == PendingKind::kRemoveRef && !hasRef) {
          hint.hasLegacyRemoveRef = true;
          hint.keys.insert(hint.keys.end(), record.keys.begin(), record.keys.end());
        }
      }
      // Ref indices were validated by scanPendingPage; chunks with refs are never age-skipped.
      for (const auto &ref : record.refs) {
        hints[hintIndices[ref.chunkIndex]].retiredRanges.push_back({.offset = ref.offset, .size = ref.size});
      }
    }
    std::vector<CoTryTask<CandidatePassResult>> tasks;
    for (auto &hint : hints) {
      std::sort(hint.keys.begin(), hint.keys.end());
      hint.keys.erase(std::unique(hint.keys.begin(), hint.keys.end()), hint.keys.end());
      tasks.push_back(collectChunk(hint));
    }
    auto handled = co_await folly::coro::collectAllWindowed(std::move(tasks), options_.scan.chainConcurrency);
    for (size_t i = 0; i < handled.size(); ++i) {
      if (handled[i]) {
        result += *handled[i];
      } else {
        ++result.skipped;
        for (size_t pendingIndex : hints[i].pendingIndices) pendingComplete[pendingIndex] = false;
        recordMaintenanceIssue(table_, "pending", handled[i].error());
        XLOGF_EVERY_MS(WARN,
                       kErrorLogIntervalMs,
                       "Candidate collect failed: table={} chunk={} error={}",
                       table_,
                       hints[i].uuid,
                       handled[i].error());
      }
    }
    CO_RETURN_ON_ERROR(running());
    std::vector<KeyStore::RemoveOp> removes;
    std::vector<size_t> removedItems;
    for (size_t i = 0; i < items.size(); ++i) {
      if (pendingComplete[i]) {
        removes.push_back({.chunkId = std::move(items[i].pendingChunkId),
                           .expectedTag = std::move(items[i].etag),
                           .result = Status::OK});
        removedItems.push_back(i);
      }
    }
    CO_RETURN_ON_ERROR(co_await keys_.batchRemove(table_, removes, user_, deadline_));
    for (size_t r = 0; r < removes.size(); ++r) {
      const auto &op = removes[r];
      if (op.result.isOK()) {
        result.pendingFinished += op.numRemoved;
        // Count each Pending once: only the pass that removed it.
        if (op.numRemoved) result.statsDelta += pendingStatsDelta(items[removedItems[r]].record);
      } else {
        ++result.skipped;  // Never retry against a replacement Pending revision.
        recordMaintenanceIssue(table_, "pending", op.result);
      }
    }
    recordMaintenanceProgress(table_, "pending");
    if (page->next.chainIndex != chainIndex) {
      progress.done = true;
      break;
    }
    cursor = std::move(page->next);
    progress.end = cursor.end;
  }
  co_return Void{};
}

CoTryTask<CandidatePassResult> CandidatePass::checkCandidate(const ChunkId &id,
                                                             std::optional<PreparedReclaim> &reclaimItem) {
  CO_RETURN_ON_ERROR(running());
  auto found = co_await read(id);
  CO_RETURN_ON_ERROR(found);
  if (!found->has_value()) co_return CandidatePassResult{};
  auto item = std::move(**found);
  const auto now = static_cast<uint64_t>(UtcTime::now().toMicroseconds());
  if (!options_.needsInspection(item.record, now)) {
    CandidatePassResult deferred;
    deferCandidate(deferred, item.record, now);
    co_return deferred;
  }
  if (item.record.fullyRetired()) co_return co_await settleFullyRetired(id, item, now, reclaimItem);
  const bool reclaim = options_.mode == CandidatePassOptions::Mode::kReclaim;
  // Capture the previous observation's age: this pass cannot start and finish the grace period.
  const bool waited = hasElapsed(now, item.record.unreferencedSinceUs, options_.reclaimGrace);
  auto parsed = parseCandidateChunkId(table_, id);
  CO_RETURN_ON_ERROR(parsed);
  const Uuid uuid = *parsed;
  CandidateHints hint{.uuid = uuid,
                      .chain = item.record.chainId,
                      .version = static_cast<uint32_t>(item.record.chunkChainTableVersion)};
  auto inspected = co_await inspect(hint, item.record.footerLayout(config_.chunk_size()));
  if (inspected && inspected->hddMissing) {
    XLOGF_EVERY_MS(WARN, kErrorLogIntervalMs, "Candidate Blob missing: table={} chunk={}", table_, uuid);
    auto removed = co_await remove(id, item.etag);
    CO_RETURN_ON_ERROR(removed);
    co_return CandidatePassResult{.missing = 1, .candidatesRemoved = *removed};
  }
  if (inspected) {
    observe(item.record, *inspected);
  } else {
    observe(item.record, {});
  }
  // Commit the observation against the pre-check revision before taking action.
  CandidatePassResult result{.updated = 1};
  auto written = co_await write(id, item, &result);
  CO_RETURN_ON_ERROR(written);
  if (!inspected || !inspected->references.liveBytes.has_value()) {
    recordMaintenanceIssue(table_, metricWork(), inspected ? inspected->status : inspected.error());
    result.skipped = 1;
    co_return result;
  }
  if (!reclaim || !waited || inspected->references.state != ReferenceState::kUnreferenced) co_return result;
  reclaimItem = PreparedReclaim{.blob = {.chunkId = makeBlobId(table_, uuid), .chainId = hint.chain},
                                .candidate = {.chunkId = id, .expectedTag = std::move(*written), .result = Status::OK},
                                .blobLength = item.record.blobLength,
                                .fullyRetired = std::nullopt};
  co_return result;
}

Result<flat::ChainId> CandidatePass::resolveChain(const Uuid &uuid, uint32_t version) const {
  auto routing = chunks_.mgmtdClient().getRoutingInfo();
  if (!routing) return makeError(StorageClientCode::kRoutingError, "Routing info unavailable");
  const auto *route = ChunkStore::findHistoricalChainTable(routing->raw().get(),
                                                           config_.chunk_chain_table_id(),
                                                           flat::ChainTableVersion(version));
  if (!route) return makeError(StorageClientCode::kRoutingError, "Candidate historical route unavailable");
  const auto blob = makeBlobId(table_, uuid);
  return route->chains[chunks_.chainMapper()->mapToIndex(table_, blob, route->chains.size())];
}

// A full bitmap needs no inspection: no Footer or KeyRecord read. Start the grace if an older record lacks the
// zero observation; once it has elapsed, delete the Blob and then the Candidate at this revision. Only deletion
// needs the route.
CoTryTask<CandidatePassResult> CandidatePass::settleFullyRetired(const ChunkId &id,
                                                                 CandidateItem &item,
                                                                 uint64_t nowUs,
                                                                 std::optional<PreparedReclaim> &reclaimItem) {
  CandidatePassResult result;
  if (!item.record.zeroObserved()) {
    item.record.recordObservation(nowUs, 0);
    CO_RETURN_ON_ERROR(co_await write(id, item, &result));
    result.updated = 1;
    countReclaimBacklog(result, item.record, nowUs);
    co_return result;
  }
  if (options_.mode != CandidatePassOptions::Mode::kReclaim ||
      !hasElapsed(nowUs, item.record.unreferencedSinceUs, options_.reclaimGrace)) {
    deferCandidate(result, item.record, nowUs);
    co_return result;
  }
  auto parsed = parseCandidateChunkId(table_, id);
  CO_RETURN_ON_ERROR(parsed);
  const Uuid uuid = *parsed;
  // Deletion must target the chain that holds the Blob.
  auto chain = resolveChain(uuid, item.record.chunkChainTableVersion);
  CO_RETURN_ON_ERROR(chain);
  if (*chain != item.record.chainId) {
    co_return makeError(StorageClientCode::kRoutingError, "Candidate historical chain mismatch");
  }
  reclaimItem = PreparedReclaim{.blob = {.chunkId = makeBlobId(table_, uuid), .chainId = *chain},
                                .candidate = {.chunkId = id, .expectedTag = std::move(item.etag), .result = Status::OK},
                                .blobLength = item.record.blobLength,
                                .fullyRetired = std::move(item.record)};
  co_return result;
}

CoTryTask<void> CandidatePass::reclaimPrepared(std::span<const PreparedReclaim> prepared, CandidatePassResult &result) {
  if (prepared.empty()) co_return Void{};
  CO_RETURN_ON_ERROR(running());
  std::vector<ChunkStore::RemoveOp> blobs;
  for (const auto &item : prepared) blobs.push_back(item.blob);
  CO_RETURN_ON_ERROR(co_await chunks_.batchRemove(table_, blobs, user_, deadline_));
  const uint64_t nowUs = UtcTime::now().toMicroseconds();
  std::vector<KeyStore::RemoveOp> candidates;
  std::vector<size_t> candidateIndices;
  for (size_t i = 0; i < blobs.size(); ++i) {
    if (blobs[i].result.isOK()) {
      // Removing an absent Blob succeeds (an empty range): a replay after a lost Candidate removal.
      result.blobsRemoved += blobs[i].numRemoved;
      if (blobs[i].numRemoved) {
        result.statsDelta.hddBlobs -= blobs[i].numRemoved;
        result.statsDelta.hddCapacityBytes -= static_cast<int64_t>(prepared[i].blobLength);
      }
      if (prepared[i].fullyRetired && !blobs[i].numRemoved) ++result.missing;
      candidates.push_back(prepared[i].candidate);
      candidateIndices.push_back(i);
    } else {
      ++result.skipped;
      recordMaintenanceIssue(table_, metricWork(), blobs[i].result);
      XLOGF_EVERY_MS(WARN,
                     kErrorLogIntervalMs,
                     "Candidate Blob removal failed: table={} blob={} error={}",
                     table_,
                     blobs[i].chunkId,
                     blobs[i].result);
      if (prepared[i].fullyRetired) countReclaimBacklog(result, *prepared[i].fullyRetired, nowUs);
    }
  }
  // Failed/uncertain Blob removals keep their Candidate. Successful ones use the
  // post-observation ETag, so a concurrent Candidate update survives this cleanup.
  CO_RETURN_ON_ERROR(running());
  CO_RETURN_ON_ERROR(co_await keys_.batchRemove(table_, candidates, user_, deadline_));
  for (size_t i = 0; i < candidates.size(); ++i) {
    const auto &op = candidates[i];
    if (op.result.isOK())
      result.candidatesRemoved += op.numRemoved;
    else {
      // A conflicting Candidate stays for the next pass, which removes the absent Blob again.
      ++result.skipped;
      recordMaintenanceIssue(table_, metricWork(), op.result);
      XLOGF_EVERY_MS(WARN,
                     kErrorLogIntervalMs,
                     "Candidate removal failed: table={} candidate={} error={}",
                     table_,
                     op.chunkId,
                     op.result);
      const auto &fullyRetired = prepared[candidateIndices[i]].fullyRetired;
      if (fullyRetired) countReclaimBacklog(result, *fullyRetired, nowUs);
    }
  }
  co_return Void{};
}

constexpr size_t kReclaimBatchSize = 32;

CoTryTask<void> CandidatePass::processCandidates(std::span<const ChunkId> ids, CandidatePassResult &result) {
  while (!ids.empty()) {
    SemaphoreGuard firstSlot(chunkSlots_);
    if (!co_await firstSlot.coTryWaitFor(deadline_.timePoint() - SteadyClock::now()))
      co_return makeError(deadlineExceeded("Candidate chunk slot"));
    CO_RETURN_ON_ERROR(running());
    size_t count = 1;
    SCOPE_EXIT {
      for (size_t i = 1; i < count; ++i) chunkSlots_.signal();
    };
    // Never wait while holding a partial batch: concurrent pages could otherwise
    // consume all slots and deadlock. Keep acquired slots through checks and deletion.
    while (count < std::min(ids.size(), kReclaimBatchSize) && chunkSlots_.try_wait()) ++count;
    std::vector<std::optional<PreparedReclaim>> prepared(count);
    std::vector<CoTryTask<CandidatePassResult>> tasks;
    for (size_t i = 0; i < count; ++i) tasks.push_back(checkCandidate(ids[i], prepared[i]));
    auto checked = co_await folly::coro::collectAllWindowed(std::move(tasks), count);
    std::vector<PreparedReclaim> ready;
    for (size_t i = 0; i < count; ++i) {
      if (checked[i]) {
        result += *checked[i];
        if (prepared[i]) ready.push_back(std::move(*prepared[i]));
      } else {
        ++result.skipped;
        recordMaintenanceIssue(table_, metricWork(), checked[i].error());
        XLOGF_EVERY_MS(WARN,
                       kErrorLogIntervalMs,
                       "Candidate check failed: table={} candidate={} error={}",
                       table_,
                       ids[i],
                       checked[i].error());
      }
    }
    CO_RETURN_ON_ERROR(co_await reclaimPrepared(ready, result));
    ids = ids.subspan(count);
  }
  co_return Void{};
}

CoTryTask<void> CandidatePass::scanCandidates(flat::ChainId chain,
                                              ChainScanCursor &progress,
                                              CandidatePassResult &result) {
  const auto [begin, tableEnd] = candidateChunkRangeForTable(table_);
  CO_RETURN_ON_ERROR(progress.validateRange(begin, tableEnd));
  auto end = progress.end.value_or(tableEnd);
  for (uint32_t pages = 0; !options_.scan.pagesPerChain || pages < options_.scan.pagesPerChain; ++pages) {
    if (failed_.load(std::memory_order_relaxed)) co_return Void{};
    CO_RETURN_ON_ERROR(running());
    KeyStore::ListOp op{.chainId = chain,
                        .chunkIdBegin = begin,
                        .chunkIdEnd = end,
                        .maxResults = options_.scan.pageSize};
    CO_RETURN_ON_ERROR(co_await keys_.listChunks({&op, 1}, user_, deadline_));
    if (!op.status.isOK()) co_return makeError(std::move(op.status));
    const auto removedBefore = result.blobsRemoved;
    const uint64_t now = UtcTime::now().toMicroseconds();
    std::vector<ChunkId> ids;
    for (const auto &meta : op.results) {
      end = meta.chunkId;
      ++result.scanned;
      if (auto parsed = parseCandidateChunkId(table_, meta.chunkId); !parsed) {
        ++result.skipped;
        recordMaintenanceIssue(table_, metricWork(), parsed.error());
        XLOGF_EVERY_MS(WARN, kErrorLogIntervalMs, "Candidate scan skipped: {}", parsed.error());
        continue;
      }
      // Listing may be stale: it can defer work, never authorize a mutation. Selected records are re-read below.
      // Keep the full-scan CLI path unchanged; split service passes use this to cross irrelevant pages cheaply.
      if (options_.selection != CandidatePassOptions::Selection::kAll && !meta.inlineData.empty() &&
          meta.inlineData.size() == meta.length) {
        auto record = deserializeCandidateRecord(meta.inlineData);
        if (record && record->validateLayout(config_) && !options_.needsInspection(*record, now)) {
          deferCandidate(result, *record, now);
          continue;
        }
      }
      ids.push_back(meta.chunkId);
    }
    CO_RETURN_ON_ERROR(co_await processCandidates(ids, result));
    const auto scanned = scanned_.fetch_add(op.results.size(), std::memory_order_relaxed) + op.results.size();
    const auto removed = removed_.fetch_add(result.blobsRemoved - removedBefore, std::memory_order_relaxed) +
                         result.blobsRemoved - removedBefore;
    XLOGF_EVERY_MS(INFO,
                   kErrorLogIntervalMs,
                   "Candidate progress: table={} scanned={} blobs_removed={}",
                   table_,
                   scanned,
                   removed);
    CO_RETURN_ON_ERROR(running());
    progress.end = end;
    recordMaintenanceProgress(table_, metricWork());
    if (!op.moreChunksInRange) {
      progress.done = true;
      break;
    }
  }
  co_return Void{};
}

}  // namespace

bool ChunkCandidateRecord::fullyRetired() const {
  if (offsets.size() < 2 || retired.size() != Bits::blockCount(offsets.size() - 1)) return false;
  return retiredCount() == offsets.size() - 1;
}

uint64_t ChunkCandidateRecord::estimatedLiveBytes() const {
  uint64_t living = payloadBytes();
  for (size_t i = 0; i + 1 < offsets.size(); ++i) {
    if (Bits::test(retired.data(), i)) living -= uint64_t(offsets[i + 1]) - uint64_t(offsets[i]);
  }
  return living;
}

std::optional<uint64_t> ChunkCandidateRecord::estimatedLiveFooterBytes() const {
  const uint64_t fixedBytes = ChunkFooter::bodyFixedWireSize(kTableIdSize) + ChunkFooter::TRAILER_SIZE;
  // A damaged length must not silently rule the source out; unknown means a full check.
  if (!footerLength || !blobLength || footerLength < fixedBytes || footerLength >= blobLength || offsets.size() < 2)
    return std::nullopt;
  const uint64_t entryBytes = footerLength - fixedBytes;
  const uint64_t entries = offsets.size() - 1;
  const uint64_t living = entries - retiredCount();
  return fixedBytes + entryBytes * living / entries;
}

Result<Void> ChunkCandidateRecord::retire(uint64_t offset, uint64_t size) {
  if (offsets.size() < 2 || retired.size() != Bits::blockCount(offsets.size() - 1)) {
    return makeError(StatusCode::kDataCorruption, "Candidate directory is not initialized");
  }
  // Exclude the final payload boundary: it is not an entry.
  const auto end = offsets.end() - 1;
  const auto entry = std::lower_bound(offsets.begin(), end, offset);
  if (entry == end || uint64_t(*entry) != offset || uint64_t(*(entry + 1)) - offset != size) {
    return makeError(StatusCode::kDataCorruption, "Pending reference is not a Candidate entry");
  }
  Bits::set(retired.data(), entry - offsets.begin());
  return Void{};
}

void ChunkCandidateRecord::recordObservation(uint64_t nowUs, std::optional<uint64_t> observedLiveBytes) {
  checkedAtUs = nowUs;

  // A full bitmap already proves no key references this Blob, regardless of inspection results.
  if (fullyRetired()) {
    observedLiveBytes = 0;
  }

  // Case 1: Check failed/incomplete, or produced values that deserializeCandidateRecord() rejects.
  if (nowUs == 0 || !observedLiveBytes.has_value() || *observedLiveBytes > capacityBytes) {
    observationComplete = false;
    liveBytes = 0;
    unreferencedSinceUs = 0;
    return;
  }

  // Case 2: Complete check found live references; record live bytes and reset the reader-grace timer.
  if (*observedLiveBytes > 0) {
    observationComplete = true;
    liveBytes = *observedLiveBytes;
    unreferencedSinceUs = 0;
    return;
  }

  // Case 3: Complete check found zero live references; start or keep the reader-grace timer.
  // If the clock stepped backward (unreferencedSinceUs > nowUs), restart from nowUs so we never
  // write unreferencedSinceUs > checkedAtUs.
  observationComplete = true;
  liveBytes = 0;
  if (unreferencedSinceUs == 0 || unreferencedSinceUs > nowUs) {
    unreferencedSinceUs = nowUs;
  }
}

Result<ChunkCandidateRecord> deserializeCandidateRecord(std::string_view bytes) {
  CHECK_RESULT(record, deserializeMaintenanceRecord<ChunkCandidateRecord>(bytes));
  if (record.offsets.size() < 2 || record.offsets.front() != 0 || !record.capacityBytes ||
      record.payloadBytes() > record.capacityBytes || record.chunkChainTableVersion == 0 ||
      record.chainId == flat::ChainId(0) ||
      (record.observationComplete && (!record.checkedAtUs || record.liveBytes > record.capacityBytes)) ||
      (record.unreferencedSinceUs &&
       (!record.observationComplete || record.liveBytes || record.unreferencedSinceUs > record.checkedAtUs))) {
    return makeError(StatusCode::kDataCorruption, "invalid Candidate metadata");
  }
  for (size_t i = 1; i < record.offsets.size(); ++i) {
    if (record.offsets[i] <= record.offsets[i - 1]) {
      return makeError(StatusCode::kDataCorruption, "Candidate offsets must strictly increase");
    }
  }
  const auto entries = record.offsets.size() - 1;
  const auto tailBits = entries % Bits::bitsPerBlock;
  if (record.retired.size() != Bits::blockCount(entries) || (tailBits && (record.retired.back() >> tailBits))) {
    return makeError(StatusCode::kDataCorruption, "invalid Candidate bitmap");
  }
  return record;
}

void reportFullBitmapLiveBytes(Uuid table, std::string_view work, const Uuid &chunk, uint64_t liveBytes) {
  recordMaintenanceIssue(table, work, Status(StatusCode::kDataCorruption));
  XLOGF_EVERY_MS(ERR,
                 kErrorLogIntervalMs,
                 "Full Candidate bitmap has live references: table={} chunk={} liveBytes={}",
                 table,
                 chunk,
                 liveBytes);
}

Result<Void> validateReclaimGrace(Duration grace) {
  if (grace < kCandidateReclaimGrace) {
    return makeError(StatusCode::kInvalidArg, "Candidate reclaim grace must be at least 10 minutes");
  }
  return Void{};
}

Result<Void> CandidatePassOptions::validate(const TableConfig &config, size_t cursorCount, size_t chainCount) const {
  RETURN_ON_ERROR(scan.validate());
  RETURN_ON_ERROR(scan.validateCursors(cursorCount, chainCount));
  if (pendingMinAge < 0_s) return makeError(StatusCode::kInvalidArg, "Pending minimum age must not be negative");
  if (checkInterval < 0_s) return makeError(StatusCode::kInvalidArg, "Candidate check interval must not be negative");
  if (settleUnclosedAfter && *settleUnclosedAfter < 0_s) {
    return makeError(StatusCode::kInvalidArg, "Unclosed Allocation settle age must not be negative");
  }
  if (mode == Mode::kCollect && !(compactUtilizationThreshold > 0 && compactUtilizationThreshold <= 1)) {
    return makeError(StatusCode::kInvalidArg, "Compaction utilization threshold must be in (0, 1]");
  }
  RETURN_ON_ERROR(ChunkFooter::validateBudget(config.chunk_size(), config.footer_reserved()));
  switch (mode) {
    case Mode::kCollect:
    case Mode::kCheck:
      break;
    case Mode::kReclaim:
      RETURN_ON_ERROR(validateReclaimGrace(reclaimGrace));
      break;
    default:
      return makeError(StatusCode::kInvalidArg, "unknown Candidate maintenance mode");
  }
  switch (selection) {
    case Selection::kAll:
      break;
    case Selection::kNeedsObservation:
      if (mode == Mode::kCheck) break;
      return makeError(StatusCode::kInvalidArg, "Observation selection requires Candidate check mode");
    case Selection::kReadyToReclaim:
    case Selection::kFullyRetired:
      if (mode == Mode::kReclaim) break;
      return makeError(StatusCode::kInvalidArg, "Reclaim selection requires Candidate reclaim mode");
    default:
      return makeError(StatusCode::kInvalidArg, "unknown Candidate selection");
  }
  return Void{};
}

std::optional<uint64_t> CandidatePassOptions::inspectionDueUs(const ChunkCandidateRecord &record) const {
  if (selection == Selection::kFullyRetired && !record.fullyRetired()) return std::nullopt;
  if (selection == Selection::kReadyToReclaim) {
    return record.zeroObserved() ? elapsesAt(record.unreferencedSinceUs, reclaimGrace) : std::nullopt;
  }
  if (record.fullyRetired()) {
    // A full bitmap needs no reference check: write its initial zero observation if absent, then wait reader grace.
    if (!record.zeroObserved()) return 0;
    return mode == Mode::kReclaim ? elapsesAt(record.unreferencedSinceUs, reclaimGrace) : std::nullopt;
  }
  if (selection == Selection::kNeedsObservation && record.liveBytes == 0) {
    // Complete zero observations belong to the reclaim pass; incomplete or unstarted ones need an observation now.
    return record.zeroObserved() ? std::nullopt : std::optional<uint64_t>(0);
  }
  if (!record.observationComplete) return 0;
  if (mode == Mode::kReclaim && record.liveBytes == 0) {
    return record.zeroObserved() ? elapsesAt(record.unreferencedSinceUs, reclaimGrace) : std::optional<uint64_t>(0);
  }
  return elapsesAt(record.checkedAtUs, checkInterval);
}

bool CandidatePassOptions::needsInspection(const ChunkCandidateRecord &record, uint64_t nowUs) const {
  const std::optional<uint64_t> dueUs = inspectionDueUs(record);
  return dueUs.has_value() && nowUs >= *dueUs;
}

CoTryTask<CandidatePassResult> runCandidatePass(KeyStore &keyStore,
                                                ChunkStore &chunkStore,
                                                ChunkBufAllocator &allocator,
                                                Uuid table,
                                                const TableConfig &config,
                                                const CandidatePassOptions &options,
                                                const flat::UserInfo &user,
                                                const std::atomic<bool> &stopRequested,
                                                std::span<ChainScanCursor> cursors,
                                                TableStatsDelta &statsDelta) {
  CO_RETURN_ON_ERROR(validateTableId(table));
  CO_RETURN_ON_ERROR(options.validate(config, cursors.size(), keyStore.chains().size()));
  CandidatePass pass(keyStore,
                     chunkStore,
                     allocator,
                     table,
                     config,
                     options,
                     user,
                     Deadline::fromTimeout(options.scan.timeoutUs),
                     stopRequested);
  auto result = co_await pass.run(cursors);
  statsDelta += pass.statsDelta();
  const std::string_view work = options.workName();
  if (result) {
    recordMaintenanceResult(table, work, *result);
    // An unsliced pass covers the whole range; sliced callers report per completed sweep.
    if (cursors.empty() && options.mode == CandidatePassOptions::Mode::kCollect) {
      recordPendingBacklog(table, result->pendingBacklog);
    } else if (cursors.empty()) {
      recordReclaimBacklog(table, work, *result);
    }
  } else {
    recordMaintenanceIssue(table, work, result.error());
  }
  co_return result;
}

CoTryTask<std::vector<RetirementOutcome>> retireInCandidates(KeyStore &keyStore,
                                                             Uuid table,
                                                             const TableConfig &config,
                                                             std::span<const ChunkRetirement> chunks,
                                                             const flat::UserInfo &user,
                                                             Deadline deadline,
                                                             const std::atomic<bool> &stopRequested,
                                                             std::vector<ReclaimCandidateHint> *reclaimHints) {
  const auto conflicting = []() -> RetirementOutcome {
    return makeError(StorageClientCode::kChunkETagMismatch, "Candidate retirement kept conflicting");
  };
  std::vector<RetirementOutcome> results(chunks.size(), conflicting());
  std::vector<size_t> unsettled(chunks.size());  // Indices into `chunks` still to read and write.
  std::iota(unsettled.begin(), unsettled.end(), 0);
  for (uint32_t attempt = 0; attempt < kCandidateRetireAttempts && !unsettled.empty(); ++attempt) {
    if (attempt) co_await folly::coro::sleep(kCasBackoff * (1u << std::min(attempt - 1, 5u)));
    if (stopRequested.load(std::memory_order_relaxed)) co_return makeError(StatusCode::kInterrupted);
    if (deadline.expired()) co_return makeError(deadlineExceeded("Candidate retirement"));
    std::vector<ChunkId> candidateIds;
    candidateIds.reserve(unsettled.size());
    for (const size_t chunk : unsettled) candidateIds.push_back(makeCandidateChunkId(table, chunks[chunk].chunk));
    Result<std::vector<KeyStore::ReadResult>> reads = co_await keyStore.batchRead(table, candidateIds, user, deadline);
    CO_RETURN_ON_ERROR(reads);
    std::vector<size_t> writtenChunks;          // The chunk of each write op.
    std::vector<uint64_t> writtenReadySinceUs;  // Non-zero when this write fills the bitmap.
    std::vector<std::string> encoded;           // The record each write op carries; spans are set once all are encoded.
    std::vector<KeyStore::WriteOp> writes;
    for (size_t slot = 0; slot < unsettled.size(); ++slot) {
      const size_t chunk = unsettled[slot];
      KeyStore::ReadResult &read = (*reads)[slot];
      RetirementOutcome &result = results[chunk];
      if (!read.found) {
        if (read.status.code() == StorageClientCode::kChunkNotFound) {
          result = std::nullopt;
        } else {
          result = makeError(std::move(read.status));
        }
        continue;
      }
      Result<ChunkCandidateRecord> record = decodeCandidate(read, config);
      if (!record) {
        result = makeError(std::move(record.error()));
        continue;
      }
      Result<uint64_t> newlyRetired = retireRanges(*record, chunks[chunk].ranges);
      if (!newlyRetired) {
        result = makeError(std::move(newlyRetired.error()));
        continue;
      }
      result = *newlyRetired;
      if (!*newlyRetired) continue;
      // The write that fills the bitmap also records the zero observation that starts the reader grace.
      uint64_t readySinceUs = 0;
      if (record->fullyRetired()) {
        record->recordObservation(UtcTime::now().toMicroseconds(), 0);
        readySinceUs = record->unreferencedSinceUs;
      }
      encoded.push_back(serde::serialize(*record));
      // FIXME: if conflicts turn out frequent, retire without a read-modify-write, e.g. a storage-side "set these
      // bits" update. A plain unconditional write is not that: it would drop bits other writers set meanwhile and
      // could recreate a Candidate that reclamation just removed.
      writes.push_back({.chunkId = std::move(candidateIds[slot]), .expectedTag = std::move(read.etag)});
      writtenChunks.push_back(chunk);
      writtenReadySinceUs.push_back(readySinceUs);
    }
    for (size_t op = 0; op < writes.size(); ++op) {
      writes[op].data = {reinterpret_cast<const uint8_t *>(encoded[op].data()), encoded[op].size()};
    }
    unsettled.clear();
    if (writes.empty()) break;
    CO_RETURN_ON_ERROR(co_await keyStore.batchWrite(table, writes, user, deadline));
    for (size_t op = 0; op < writes.size(); ++op) {
      Status &written = writes[op].result;
      if (written.isOK()) {
        if (reclaimHints != nullptr && writtenReadySinceUs[op] != 0) {
          reclaimHints->push_back(
              ReclaimCandidateHint{.candidateId = writes[op].chunkId, .unreferencedSinceUs = writtenReadySinceUs[op]});
        }
        continue;
      }
      const size_t chunk = writtenChunks[op];
      if (KeyStore::isWriteConflict(written)) {
        results[chunk] = conflicting();
        unsettled.push_back(chunk);
      } else {
        results[chunk] = makeError(std::move(written));
      }
    }
  }
  co_return results;
}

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
                                                 TableStatsDelta &statsDelta) {
  if (candidateIds.empty()) {
    co_return CandidatePassResult{};
  }
  if (options.mode != CandidatePassOptions::Mode::kReclaim) {
    co_return makeError(StatusCode::kInvalidArg, "reclaimCandidates requires kReclaim mode");
  }
  CO_RETURN_ON_ERROR(validateReclaimGrace(options.reclaimGrace));
  for (const auto &id : candidateIds) {
    CO_RETURN_ON_ERROR(parseCandidateChunkId(table, id));
  }
  CandidatePass pass(keyStore, chunkStore, allocator, table, config, options, user, deadline, stopRequested);
  // Fan out batches concurrently like CandidatePass::run(); shared `chunkSlots_` caps total in-flight concurrency.
  const size_t batchCount = (candidateIds.size() + kReclaimBatchSize - 1) / kReclaimBatchSize;
  std::vector<CandidatePassResult> parts(batchCount);
  std::vector<CoTryTask<void>> tasks;
  tasks.reserve(batchCount);
  for (size_t i = 0; i < batchCount; ++i) {
    const size_t begin = i * kReclaimBatchSize;
    tasks.push_back(
        pass.processCandidates(candidateIds.subspan(begin, std::min(kReclaimBatchSize, candidateIds.size() - begin)),
                               parts[i]));
  }
  auto statuses = co_await folly::coro::collectAllRange(std::move(tasks));
  CandidatePassResult result;
  for (const auto &part : parts) {
    result += part;
  }
  statsDelta += std::exchange(result.statsDelta, {});
  for (auto &status : statuses) {
    CO_RETURN_ON_ERROR(status);
  }
  co_return result;
}

}  // namespace hf3fs::blob_kv::maintenance

namespace hf3fs::blob_kv {

CoTryTask<maintenance::CandidatePassResult> Client::maintainCandidates(Uuid table,
                                                                       const TableConfig &config,
                                                                       const maintenance::CandidatePassOptions &options,
                                                                       const std::atomic<bool> &stopRequested,
                                                                       std::span<ChainScanCursor> cursors,
                                                                       TableStatsDelta &statsDelta) {
  CO_RETURN_ON_ERROR(validateTableConfig(config));
  co_return co_await maintenance::runCandidatePass(*keyStore_,
                                                   *chunkStore_,
                                                   *allocator_,
                                                   table,
                                                   config,
                                                   options,
                                                   makeUserInfo(),
                                                   stopRequested,
                                                   cursors,
                                                   statsDelta);
}

CoTryTask<maintenance::CandidatePassResult> Client::reclaimCandidates(Uuid table,
                                                                      const TableConfig &config,
                                                                      std::span<const ChunkId> candidateIds,
                                                                      const maintenance::CandidatePassOptions &options,
                                                                      const std::atomic<bool> &stopRequested,
                                                                      TableStatsDelta &statsDelta) {
  CO_RETURN_ON_ERROR(validateTableConfig(config));
  CO_RETURN_ON_ERROR(options.validate(config, /*cursorCount=*/0, keyStore_->chains().size()));
  auto result = co_await maintenance::reclaimCandidates(*keyStore_,
                                                        *chunkStore_,
                                                        *allocator_,
                                                        table,
                                                        candidateIds,
                                                        config,
                                                        options,
                                                        makeUserInfo(),
                                                        Deadline::fromTimeout(options.scan.timeoutUs),
                                                        stopRequested,
                                                        statsDelta);
  const std::string_view work = options.workName();
  if (result) {
    recordMaintenanceResult(table, work, *result);
    if (result->blobsRemoved || result->candidatesRemoved) {
      recordMaintenanceProgress(table, work);
    }
  } else {
    recordMaintenanceIssue(table, work, result.error());
  }
  co_return result;
}

}  // namespace hf3fs::blob_kv
