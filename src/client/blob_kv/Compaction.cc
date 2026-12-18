#include "client/blob_kv/Compaction.h"

#include <bit>
#include <folly/ScopeGuard.h>
#include <folly/String.h>
#include <folly/container/F14Map.h>
#include <folly/container/F14Set.h>
#include <folly/experimental/Bits.h>
#include <folly/experimental/coro/Collect.h>
#include <iterator>
#include <mutex>

#include "client/blob_kv/BlobKVClient.h"
#include "client/blob_kv/TableCatalog.h"
#include "common/monitor/ScopedMetricsWriter.h"
#include "common/utils/Result.h"
#include "common/utils/SemaphoreGuard.h"

namespace hf3fs::blob_kv::maintenance {
namespace {

using Bits = folly::Bits<uint64_t>;

constexpr uint32_t kLogIntervalMs = 10'000;
constexpr size_t kMaxSourceReadBatch = 8;
monitor::LatencyRecorder publicationLatency{"blobkv.compaction.publication_latency"};
monitor::LatencyRecorder passLatency{"blobkv.compaction.pass_latency"};
monitor::LatencyRecorder sourceLatency{"blobkv.compaction.source_latency"};

// One observed key revision. Its original ETag guards publication after the value has been copied.
struct CompactionEntry {
  Uuid sourceChunkUuid;
  std::string key;
  KeyRecord originalRecord;
  ETag expectedTag;
  std::vector<uint8_t> data;
  uint64_t bufferedBytes = 0;  // Value + key + serialized KeyRecord; used for the packing window budget.
};

// Starts with one source Chunk, then also holds merged entries in a packing window.
struct CompactionBatch {
  std::vector<CompactionEntry> entries;
  uint64_t bufferedBytes = 0;
  size_t chunkBudget = 0;  // Sources admitted minus outputs already written in this window.

  void append(CompactionBatch other) {
    bufferedBytes += other.bufferedBytes;
    chunkBudget += other.chunkBudget;
    entries.insert(entries.end(),
                   std::make_move_iterator(other.entries.begin()),
                   std::make_move_iterator(other.entries.end()));
  }
};

// Readers fill one shared window; workers take full windows to flush() outside the lock.
// Relocation leaves old Blobs intact. Physical deletion goes through Candidate maintenance.
class CompactionPass {
 public:
  CompactionPass(KeyStore &keys,
                 ChunkStore &chunks,
                 ChunkBufAllocator &allocator,
                 Uuid table,
                 const TableConfig &config,
                 const ClientConfig &clientConfig,
                 const CompactionOptions &options,
                 flat::ChainTableVersion writeVersion,
                 const flat::UserInfo &user,
                 const std::atomic<bool> &stop)
      : keys_(keys),
        chunks_(chunks),
        allocator_(allocator),
        table_(table),
        config_(config),
        clientConfig_(clientConfig),
        options_(options),
        user_(user),
        stop_(stop),
        deadline_(Deadline::fromTimeout(options.scan.timeoutUs)),
        startedAt_(UtcTime::now()),
        windowKeyLimit_(clientConfig.max_batch_put_count()),
        packConfig_(config),
        packer_(packConfig_),
        writeVersion_(writeVersion),
        tailSources_(options.tailSources.begin(), options.tailSources.end()),
        sourceReadSlots_(options.scan.chainConcurrency, options.scan.chainConcurrency),
        publicationSlots_(options.scan.chainConcurrency, options.scan.chainConcurrency) {
    // Compaction repacks HDD chunks only and must never route entries into SSD inline storage.
    packConfig_.set_max_inline_meta_chunk_size(0);
    // Repack persisted keys up to the configurable ceiling even if TableDirectory has not refreshed
    // after an increase-max-key-len Catalog update.
    packConfig_.set_max_key_len(kMaxConfigurableKeyLen);
  }

  CoTryTask<CompactionResult> run(std::span<ChainScanCursor> cursors);
  // The stats changes run made, also when it fails: the Blobs behind them are gone.
  const TableStatsDelta &statsDelta() const { return statsDelta_; }

 private:
  std::string_view metricWork() const { return options_.inventoryOnly() ? "inventory" : "compaction"; }

  Result<Void> running() const {
    if (stop_.load(std::memory_order_relaxed)) return makeError(StatusCode::kInterrupted);
    if (deadline_.expired()) return makeError(deadlineExceeded("compaction"));
    return Void{};
  }

  // Long scans still obey the client limit for each source read and output publication.
  Deadline operationDeadline() const {
    Deadline deadline = Deadline::fromTimeout(clientConfig_.max_timeout_us());
    if (deadline_.timePoint() < deadline.timePoint()) return deadline_;
    return deadline;
  }

  bool isUnderutilized(uint64_t payloadBytes, uint64_t footerBytes) const {
    return maintenance::isUnderutilized(config_, options_.sourceUtilizationThreshold, payloadBytes, footerBytes);
  }

  Result<flat::ChainId> route(const Uuid &chunkUuid, uint32_t chainTableVersion) const {
    const auto it = chainsByTableVersion_.find(chainTableVersion);
    if (it == chainsByTableVersion_.end() || it->second.empty()) {
      return MAKE_ERROR_F(StorageClientCode::kRoutingError,
                          "Compaction source route missing: chunk={} chainTableVersion={}",
                          chunkUuid,
                          chainTableVersion);
    }
    const auto blobId = makeBlobId(table_, chunkUuid);
    return it->second[chunks_.chainMapper()->mapToIndex(table_, blobId, it->second.size())];
  }

  bool tryReserveSourceChunk() {
    uint64_t count = selected_.load(std::memory_order_relaxed);
    do {
      if (options_.maxSourceChunks && count >= options_.maxSourceChunks) return false;
    } while (!selected_.compare_exchange_weak(count, count + 1, std::memory_order_relaxed));
    return true;
  }

  CoTryTask<CompactionBatch> load(const storage::ChunkMeta &meta, flat::ChainId scanChainId, CompactionResult &result);

  // A source chunk's identity, Candidate and historical HDD route, resolved before its Footer is read.
  struct SourceChunk {
    Uuid chunkUuid;  // Single identity; dataChunkId and candidateChunkId are both derived from (table_, chunkUuid).
    std::optional<ChunkCandidateRecord> candidate;
    ETag candidateEtag;
    flat::ChainId chainId;
    uint32_t chainTableVersion = 0;  // Historical HDD chain-table version where this chunk resides.
  };
  // nullopt when the scan skips this chunk: too young, no Candidate, reclaimed, or estimated well-utilized.
  CoTryTask<std::optional<SourceChunk>> resolveSourceChunk(const storage::ChunkMeta &meta,
                                                           flat::ChainId scanChainId,
                                                           CompactionResult &result,
                                                           Deadline readDeadline);
  // Checks SSD KeyRecords for a source chunk's Footer keys to find which keys still reference this chunk ("live").
  // liveBytes counts every referenced key (multipart parts included); relocatableBatch holds only the non-multipart
  // live keys eligible for compaction.
  struct LiveKeyCheck {
    CompactionBatch relocatableBatch;
    // One bit per Footer entry in physical offset order (packed in uint64_t words); empty unless retiring
    // unreferenced keys.
    std::vector<uint64_t> unreferencedBitmap;
    uint64_t liveBytes = 0;
    uint64_t liveFooterBytes = 0;
  };
  CoTryTask<LiveKeyCheck> checkLiveKeys(const Uuid &chunkUuid,
                                        flat::ChainId chainId,
                                        std::span<const FooterEntry> footerEntries,
                                        bool retireUnreferenced,
                                        CompactionResult &result,
                                        Deadline readDeadline);
  // Caller has checked running() and that batch fits the window; one allocator buffer carries every payload.
  CoTryTask<CompactionBatch> readChunkPayloads(CompactionBatch batch,
                                               const ChunkId &dataChunkId,
                                               flat::ChainId chainId,
                                               Deadline readDeadline);
  CoTryTask<void> drop(const ChunkId &id, CompactionResult &result, Deadline deadline) {
    if (!options_.reclaim) {
      co_return Void{};
    }
    CandidatePassOptions passOptions{
        .mode = CandidatePassOptions::Mode::kReclaim,
        .selection = options_.reclaimFullyRetiredOnly ? CandidatePassOptions::Selection::kFullyRetired
                                                      : CandidatePassOptions::Selection::kAll,
        .reclaimGrace = options_.reclaimGrace,
    };
    auto reclaimed = co_await reclaimCandidates(keys_,
                                                chunks_,
                                                allocator_,
                                                table_,
                                                {&id, 1},
                                                config_,
                                                passOptions,
                                                user_,
                                                deadline,
                                                stop_,
                                                result.statsDelta);
    CO_RETURN_ON_ERROR(reclaimed);
    result.candidatesUpdated += reclaimed->updated;
    result.blobsRemoved += reclaimed->blobsRemoved;
    result.candidatesRemoved += reclaimed->candidatesRemoved;
    result.errors += reclaimed->skipped;
    co_return Void{};
  }
  Result<PackPlan> plan(std::span<const PutReq> reqs) const;
  CoTryTask<void> appendToPackingWindow(CompactionBatch source, CompactionBatch &publishing, CompactionResult &result);
  CoTryTask<void> flush(CompactionBatch &window, bool flushTail, CompactionResult &result);
  CoTryTask<void> publishChunk(const WriteGroupPlan &group,
                               std::span<const PutReq> reqs,
                               std::span<const CompactionEntry> entries,
                               CompactionResult &result);
  // The entries one publication moved out of one source: their old locations, and the KeyRecord writes that moved
  // them, from which RemoveRef hints are built only if the source cannot be updated directly.
  struct SourceMoves {
    std::vector<RetiredRange> oldLocations;
    std::vector<size_t> keyWrites;
  };
  // Retires the moved entries in their sources' Candidates in one batch, and counts them in the stats journal as
  // consuming their RemoveRefs would. Returns the sources left for RemoveRef hints: Candidate gone, update failed or
  // interrupted.
  CoTask<std::vector<Uuid>> retireSources(folly::F14FastMap<Uuid, SourceMoves> &moves,
                                          CompactionResult &result,
                                          Deadline deadline);
  CoTryTask<void> scan(flat::ChainId chain, ChainScanCursor &cursor, CompactionBatch &window, CompactionResult &result);

  KeyStore &keys_;
  ChunkStore &chunks_;
  ChunkBufAllocator &allocator_;
  Uuid table_;
  const TableConfig &config_;
  const ClientConfig &clientConfig_;
  const CompactionOptions &options_;
  const flat::UserInfo &user_;
  const std::atomic<bool> &stop_;
  Deadline deadline_;
  UtcTime startedAt_;
  uint32_t windowKeyLimit_;  // Flush target, not a limit on existing Chunk membership.
  TableConfig packConfig_;   // Copy of `config_` with `max_inline_meta_chunk_size = 0` for HDD-only repacking.
  PackEngine packer_;
  flat::ChainTableVersion writeVersion_;
  std::map<uint32_t, std::vector<flat::ChainId>> chainsByTableVersion_;
  folly::F14FastSet<ChunkId> tailSources_;
  // Only in-memory moves happen under this lock. Full windows publish independently.
  std::mutex packingMutex_;
  CompactionBatch packingWindow_;
  // Multiple sources on one chain can read concurrently within the shared source budget.
  size_t sourceReadBatchSize_ = 1;
  Semaphore sourceReadSlots_;
  // Shared by every worker flush and the merged tail; acquire before taking any RDMA buffer.
  Semaphore publicationSlots_;
  std::atomic<uint64_t> selected_{0};
  TableStatsDelta statsDelta_;
  std::atomic<bool> failed_{false};
};

CoTryTask<std::optional<CompactionPass::SourceChunk>> CompactionPass::resolveSourceChunk(const storage::ChunkMeta &meta,
                                                                                         flat::ChainId scanChainId,
                                                                                         CompactionResult &result,
                                                                                         Deadline readDeadline) {
  SourceChunk sourceChunk;
  ChunkId candidateChunkId;
  if (options_.scansHdd()) {
    const UtcTime createdAt = meta.timestamp;
    if (createdAt <= UtcTime{} || createdAt > startedAt_ || startedAt_ - createdAt < options_.minChunkAge) {
      co_return std::nullopt;
    }
    auto parsed = parseBlobKvBlobId(meta.chunkId);
    CO_RETURN_ON_ERROR(parsed);
    if (parsed->table != table_) {
      co_return MAKE_ERROR_F(StatusCode::kDataCorruption,
                             "Wrong compaction table: dataChunkId={} parsedTable={} expectedTable={}",
                             meta.chunkId,
                             parsed->table,
                             table_);
    }
    sourceChunk.chunkUuid = parsed->uuid;
    candidateChunkId = makeCandidateChunkId(table_, sourceChunk.chunkUuid);
  } else {
    auto parsed = parseCandidateChunkId(table_, meta.chunkId);
    if (!parsed) {
      co_return makeError(StatusCode::kDataCorruption, parsed.error().message());
    }
    sourceChunk.chunkUuid = *parsed;
    candidateChunkId = meta.chunkId;
  }

  if (!options_.scansHdd() && !meta.inlineData.empty() && meta.inlineData.size() == meta.length) {
    auto record = deserializeCandidateRecord(meta.inlineData);
    CO_RETURN_ON_ERROR(record);
    sourceChunk.candidate = std::move(*record);
    sourceChunk.candidateEtag = meta.etag;
  } else {
    monitor::ScopedLatencyWriter latency(sourceLatency, tableMetricTag(table_, "candidate_read"));
    auto reads = co_await keys_.batchRead(table_, {&candidateChunkId, 1}, user_, readDeadline);
    CO_RETURN_ON_ERROR(reads);
    auto &read = reads->front();
    if (read.found) {
      auto record = deserializeCandidateRecord({reinterpret_cast<const char *>(read.data.data()), read.data.size()});
      CO_RETURN_ON_ERROR(record);
      sourceChunk.candidate = std::move(*record);
      sourceChunk.candidateEtag = std::move(read.etag);
    } else if (read.status.code() != StorageClientCode::kChunkNotFound) {
      co_return makeError(std::move(read.status));
    } else if (!options_.scansHdd()) {
      co_return std::nullopt;
    }
  }

  sourceChunk.chainId = scanChainId;
  if (!sourceChunk.candidate) {
    for (const auto &[tableVersion, chains] : chainsByTableVersion_) {
      auto routedChain = route(sourceChunk.chunkUuid, tableVersion);
      if (routedChain && *routedChain == sourceChunk.chainId) {
        sourceChunk.chainTableVersion = tableVersion;
        break;
      }
    }
    if (!sourceChunk.chainTableVersion) {
      co_return MAKE_ERROR_F(StorageClientCode::kRoutingError,
                             "No historical route for inventory chunk: chunk={} scanChain={}",
                             sourceChunk.chunkUuid,
                             scanChainId);
    }
    co_return sourceChunk;
  }

  CO_RETURN_ON_ERROR(sourceChunk.candidate->validateLayout(config_));
  sourceChunk.chainTableVersion = sourceChunk.candidate->chunkChainTableVersion;
  auto routedChain = route(sourceChunk.chunkUuid, sourceChunk.chainTableVersion);
  CO_RETURN_ON_ERROR(routedChain);
  if (*routedChain != sourceChunk.candidate->chainId || (options_.scansHdd() && *routedChain != scanChainId)) {
    co_return MAKE_ERROR_F(
        StorageClientCode::kRoutingError,
        "Candidate chain mismatch: chunk={} chainTableVersion={} routedChain={} candidateChain={} scanChain={}",
        sourceChunk.chunkUuid,
        sourceChunk.chainTableVersion,
        *routedChain,
        sourceChunk.candidate->chainId,
        scanChainId);
  }
  sourceChunk.chainId = *routedChain;
  // Inventory also repairs missed hints, so it must not trust the bitmap's estimate.
  if (!options_.scansHdd()) {
    const uint64_t estimatedLiveBytes = sourceChunk.candidate->estimatedLiveBytes();
    const bool zeroObserved = sourceChunk.candidate->observationComplete && sourceChunk.candidate->liveBytes == 0;
    // A source chunk last observed (empty) longer than retireUnreferencedAfter ago is at least that old: check it
    // again so its unreferenced keys get the bits a bitmap-only reclaim needs. Each check renews the observation, so
    // a chunk still too young by its Footer time is read at most once per that age, not every round.
    const auto observedAt = UtcTime::fromMicroseconds(sourceChunk.candidate->checkedAtUs);
    const bool retireEmpty = zeroObserved && estimatedLiveBytes && options_.retireUnreferencedAfter &&
                             sourceChunk.candidate->checkedAtUs && observedAt <= startedAt_ &&
                             startedAt_ - observedAt >= *options_.retireUnreferencedAfter;
    if (!estimatedLiveBytes || (zeroObserved && !retireEmpty)) {
      monitor::ScopedLatencyWriter latency(sourceLatency, tableMetricTag(table_, "reclaim"));
      CO_RETURN_ON_ERROR(co_await drop(candidateChunkId, result, readDeadline));
      co_return std::nullopt;
    }
    // Packs of tiny values fill the Footer before the payload. With a saved Footer length, skip them here instead of
    // re-reading the Footer and every KeyRecord each sweep; a retirement lowers the estimate. Old records, and
    // lengths no Footer within this table's budget can have, use the full check below.
    auto estimatedFooterBytes = sourceChunk.candidate->estimatedLiveFooterBytes();
    if (sourceChunk.candidate->footerLength > config_.footer_reserved()) {
      estimatedFooterBytes.reset();
    }
    if (!isUnderutilized(estimatedLiveBytes, estimatedFooterBytes.value_or(0))) {
      co_return std::nullopt;
    }
  }
  co_return sourceChunk;
}

CoTryTask<CompactionPass::LiveKeyCheck> CompactionPass::checkLiveKeys(const Uuid &chunkUuid,
                                                                      flat::ChainId chainId,
                                                                      std::span<const FooterEntry> footerEntries,
                                                                      bool retireUnreferenced,
                                                                      CompactionResult &result,
                                                                      Deadline readDeadline) {
  // footerDirectory() has already verified unique keys and contiguous non-empty ranges starting at 0,
  // so sorting Footer entries by offset aligns index `i` 1-to-1 with Candidate bitmap bit `i`.
  std::vector<const FooterEntry *> entriesByOffsetOrder;
  entriesByOffsetOrder.reserve(footerEntries.size());
  for (const FooterEntry &entry : footerEntries) {
    entriesByOffsetOrder.push_back(&entry);
  }
  std::sort(entriesByOffsetOrder.begin(), entriesByOffsetOrder.end(), [](const FooterEntry *a, const FooterEntry *b) {
    return a->offset < b->offset;
  });

  // Footer keys are historical; read current SSD KeyRecords (saving ETags for later CAS) to see which keys are live.
  std::vector<ChunkId> keyChunkIds;
  keyChunkIds.reserve(entriesByOffsetOrder.size());
  for (const FooterEntry *entry : entriesByOffsetOrder) {
    keyChunkIds.push_back(makeMetaChunkId(table_, entry->key));
  }
  Result<std::vector<KeyStore::ReadResult>> reads = makeError(StatusCode::kUnknown);
  {
    monitor::ScopedLatencyWriter latency(sourceLatency, tableMetricTag(table_, "key_read"));
    reads = co_await keys_.batchRead(table_, keyChunkIds, user_, readDeadline);
  }
  CO_RETURN_ON_ERROR(reads);

  LiveKeyCheck check;
  const size_t entryCount = entriesByOffsetOrder.size();
  if (retireUnreferenced) {
    result.entriesChecked += entryCount;
    check.unreferencedBitmap.assign(Bits::blockCount(entryCount), ~uint64_t{0});
    if (const auto tailBits = entryCount % Bits::bitsPerBlock) {
      check.unreferencedBitmap.back() = (uint64_t{1} << tailBits) - 1;
    }
  }
  check.liveFooterBytes = ChunkFooter::bodyFixedWireSize(kTableIdSize) + ChunkFooter::TRAILER_SIZE;

  for (size_t i = 0; i < entryCount; ++i) {
    const FooterEntry &footerEntry = *entriesByOffsetOrder[i];
    auto &read = (*reads)[i];
    if (!read.found) {
      if (read.status.code() == StorageClientCode::kChunkNotFound) {
        continue;
      }
      co_return makeError(std::move(read.status));
    }
    auto decoded = decodeKeyRecord({reinterpret_cast<const char *>(read.data.data()), read.data.size()}, config_);
    CO_RETURN_ON_ERROR(decoded);
    auto &keyRecord = decoded->record;
    if (keyRecord.tombstone) {
      continue;
    }
    const auto matchingLoc = std::find_if(keyRecord.locations.begin(),
                                          keyRecord.locations.end(),
                                          [&](const auto &part) { return part.chunkUuid == chunkUuid.asStringView(); });
    if (matchingLoc == keyRecord.locations.end()) {
      continue;
    }

    // Keys in a Footer are unique, so if this key still references `chunkUuid`, its location must match `footerEntry`.
    // A multipart value has one location per part and a whole-value CRC, so only its part range is checked here.
    const bool isMultiPart = footerEntry.isMultiPart();
    if (read.etag.empty() || matchingLoc->offset != footerEntry.offset || matchingLoc->size != footerEntry.size ||
        (!isMultiPart && (keyRecord.locations.size() != 1 || keyRecord.crc32 != footerEntry.crc32))) {
      co_return MAKE_ERROR_F(
          StatusCode::kDataCorruption,
          "Compaction KeyRecord does not match Footer: chunk={} key_hex={} hasEtag={} locOffset={} entryOffset={} "
          "locSize={} entrySize={} locations={} multiPart={} recordCrc={:08x} entryCrc={:08x}",
          chunkUuid,
          folly::hexlify(footerEntry.key),
          !read.etag.empty(),
          uint64_t(matchingLoc->offset),
          footerEntry.offset,
          uint64_t(matchingLoc->size),
          footerEntry.size,
          keyRecord.locations.size(),
          isMultiPart,
          uint32_t(keyRecord.crc32),
          footerEntry.crc32);
    }
    auto keyChainId = route(chunkUuid, keyRecord.chunkChainTableVersion);
    CO_RETURN_ON_ERROR(keyChainId);
    if (*keyChainId != chainId || keyRecord.chunkChainTableId != config_.chunk_chain_table_id().toUnderType()) {
      co_return MAKE_ERROR_F(StorageClientCode::kRoutingError,
                             "Compaction KeyRecord chain mismatch: chunk={} key_hex={} keyChain={} expectedChain={} "
                             "keyTableId={} expectedTableId={}",
                             chunkUuid,
                             folly::hexlify(footerEntry.key),
                             *keyChainId,
                             chainId,
                             uint32_t(keyRecord.chunkChainTableId),
                             config_.chunk_chain_table_id());
    }

    if (!check.unreferencedBitmap.empty()) {
      Bits::clear(check.unreferencedBitmap.data(), i);
    }
    check.liveBytes += footerEntry.size;
    if (isMultiPart) {
      continue;
    }
    check.liveFooterBytes +=
        ChunkFooter::entryWireSize(footerEntry.key.size(), ChunkFooter::tagsWireSize(keyRecord.tags), false);
    const uint64_t bufferedBytes = footerEntry.size + footerEntry.key.size() + read.data.size();
    check.relocatableBatch.bufferedBytes += bufferedBytes;
    check.relocatableBatch.entries.push_back({.sourceChunkUuid = chunkUuid,
                                              .key = footerEntry.key,
                                              .originalRecord = std::move(keyRecord),
                                              .expectedTag = std::move(read.etag),
                                              .bufferedBytes = bufferedBytes});
  }
  co_return check;
}

CoTryTask<CompactionBatch> CompactionPass::readChunkPayloads(CompactionBatch batch,
                                                             const ChunkId &dataChunkId,
                                                             flat::ChainId chainId,
                                                             Deadline readDeadline) {
  std::optional<net::RDMABuf> buffer;
  {
    monitor::ScopedLatencyWriter latency(sourceLatency, tableMetricTag(table_, "buffer_wait"));
    buffer = co_await allocator_.alloc(readDeadline.timePoint());
  }
  if (!buffer) {
    co_return makeError(deadlineExceeded("compaction read buffer"));
  }
  IOBuffer io(*buffer);
  std::vector<ChunkStore::ReadOpBuf> ops;
  ops.reserve(batch.entries.size());
  size_t bufferOffset = 0;
  for (auto &entry : batch.entries) {
    const auto &loc = entry.originalRecord.locations.front();
    ops.push_back({.chunkId = dataChunkId,
                   .offset = static_cast<uint32_t>(loc.offset),
                   .length = static_cast<uint32_t>(loc.size),
                   .data = io.data() + bufferOffset,
                   .ioBufIndex = 0,
                   .chainId = chainId,
                   .result = Status::OK});
    bufferOffset += loc.size;
  }
  {
    monitor::ScopedLatencyWriter latency(sourceLatency, tableMetricTag(table_, "payload_read"));
    auto dispatched = co_await chunks_.batchReadBuf(table_, ops, {&io, 1}, user_, readDeadline);
    if (dispatched.isNotDispatched()) {
      co_return makeError(dispatched.error());
    }
  }
  for (auto &op : ops) {
    if (!op.result.isOK()) {
      co_return makeError(std::move(op.result));
    }
  }
  for (size_t i = 0; i < ops.size(); ++i) {
    batch.entries[i].data.assign(ops[i].data, ops[i].data + ops[i].length);
  }
  batch.chunkBudget = 1;
  co_return batch;
}

CoTryTask<CompactionBatch> CompactionPass::load(const storage::ChunkMeta &meta,
                                                flat::ChainId scanChainId,
                                                CompactionResult &result) {
  SemaphoreGuard slot(sourceReadSlots_);
  {
    monitor::ScopedLatencyWriter latency(sourceLatency, tableMetricTag(table_, "slot_wait"));
    if (!co_await slot.coTryWaitFor(deadline_.timePoint() - SteadyClock::now())) {
      co_return makeError(deadlineExceeded("compaction source slot"));
    }
  }
  const Deadline readDeadline = operationDeadline();
  monitor::ScopedLatencyWriter totalLatency(sourceLatency, tableMetricTag(table_, "total"));
  if (options_.TEST_beforeSourceRead) {
    CO_RETURN_ON_ERROR(co_await options_.TEST_beforeSourceRead());
  }
  CO_RETURN_ON_ERROR(running());
  auto resolved = co_await resolveSourceChunk(meta, scanChainId, result, readDeadline);
  CO_RETURN_ON_ERROR(resolved);
  if (!*resolved) {
    co_return CompactionBatch{};
  }
  SourceChunk &sourceChunk = **resolved;

  const ChunkId dataChunkId = makeBlobId(table_, sourceChunk.chunkUuid);
  const ChunkId candidateChunkId = makeCandidateChunkId(table_, sourceChunk.chunkUuid);
  FooterReadLayout footerLayout{options_.scansHdd() ? meta.length : 0, 0};
  if (sourceChunk.candidate && (!options_.scansHdd() || sourceChunk.candidate->blobLength)) {
    footerLayout = sourceChunk.candidate->footerLayout(config_.chunk_size());
  }
  Result<std::vector<ReadFooterResult>> footers = makeError(StatusCode::kUnknown);
  {
    monitor::ScopedLatencyWriter latency(sourceLatency, tableMetricTag(table_, "footer_read"));
    footers = co_await batchReadFooters(chunks_,
                                        allocator_,
                                        table_,
                                        {&dataChunkId, 1},
                                        {&sourceChunk.chainId, 1},
                                        {&footerLayout, 1},
                                        config_.chunk_size(),
                                        config_.footer_reserved(),
                                        user_,
                                        readDeadline);
  }
  CO_RETURN_ON_ERROR(footers);
  const auto &footerResult = footers->front();
  if (footerResult.isMissing() && !options_.scansHdd() && !sourceChunk.candidateEtag.empty()) {
    // The data chunk is gone: drop its Candidate, which nothing else would where only full bitmaps are reclaimed.
    KeyStore::RemoveOp op{.chunkId = candidateChunkId, .expectedTag = sourceChunk.candidateEtag, .result = Status::OK};
    CO_RETURN_ON_ERROR(co_await keys_.batchRemove(table_, {&op, 1}, user_, readDeadline));
    if (!op.result.isOK() && !KeyStore::isWriteConflict(op.result)) {
      co_return makeError(std::move(op.result));
    }
    result.candidatesRemoved += op.numRemoved;
    co_return CompactionBatch{};
  }
  auto directory = footerDirectory(footerResult, table_);
  CO_RETURN_ON_ERROR(directory);
  if (directory->offsets.empty()) {
    co_return MAKE_ERROR_F(StatusCode::kDataCorruption,
                           "Compaction requires contiguous entries: chunk={}",
                           sourceChunk.chunkUuid);
  }
  // A multipart chunk holds one part of a large value: never relocated, only reconciled.
  const bool isMultiPart = std::any_of(footerResult.footer.entries.begin(),
                                       footerResult.footer.entries.end(),
                                       [](const FooterEntry &entry) { return entry.isMultiPart(); });
  bool retireUnreferenced = options_.source == CompactionOptions::Source::kHddReconcile;
  if (options_.retireUnreferencedAfter) {
    // A time base in the future is too young.
    const auto writtenAt = UtcTime::fromMicroseconds(footerResult.footer.createTimestampUs);
    retireUnreferenced =
        writtenAt > UtcTime{} && writtenAt <= startedAt_ && startedAt_ - writtenAt >= *options_.retireUnreferencedAfter;
  }
  if (isMultiPart && !retireUnreferenced) {
    co_return CompactionBatch{};
  }
  if (sourceChunk.candidate && sourceChunk.candidate->offsets != directory->offsets) {
    co_return MAKE_ERROR_F(StatusCode::kDataCorruption,
                           "Candidate directory mismatch: chunk={} candidateEntries={} footerEntries={}",
                           sourceChunk.chunkUuid,
                           sourceChunk.candidate->offsets.size() - 1,
                           directory->offsets.size() - 1);
  }

  auto liveCheck = co_await checkLiveKeys(sourceChunk.chunkUuid,
                                          sourceChunk.chainId,
                                          footerResult.footer.entries,
                                          retireUnreferenced,
                                          result,
                                          readDeadline);
  CO_RETURN_ON_ERROR(liveCheck);
  auto relocatableBatch = std::move(liveCheck->relocatableBatch);
  auto &unreferencedBitmap = liveCheck->unreferencedBitmap;
  const uint64_t liveBytes = liveCheck->liveBytes;
  const uint64_t liveFooterBytes = liveCheck->liveFooterBytes;

  if (liveBytes && sourceChunk.candidate && sourceChunk.candidate->fullyRetired()) {
    reportFullBitmapLiveBytes(table_, metricWork(), sourceChunk.chunkUuid, liveBytes);
  }
  // Keep only bits the Candidate lacks, so a repeated reconciliation writes and counts nothing new.
  uint64_t newlyRetired = 0;
  for (size_t i = 0; i < unreferencedBitmap.size(); ++i) {
    if (sourceChunk.candidate) {
      unreferencedBitmap[i] &= ~sourceChunk.candidate->retired[i];
    }
    newlyRetired += std::popcount(unreferencedBitmap[i]);
  }
  // Tiny values can fill the Footer long before the payload. Moving those live keys
  // again cannot improve packing; only retired keys free their Footer space.
  // Reconciliation still records new retirement bits on such chunks; a multipart chunk is written only for them.
  const bool shouldRelocate = !isMultiPart && (!liveBytes || isUnderutilized(liveBytes, liveFooterBytes));
  if (!shouldRelocate && !newlyRetired) {
    co_return CompactionBatch{};
  }

  // Register inventory chunks, and remember complete zero observations from normal scans too.
  // Otherwise a slow Pending/reclaim sweep makes compaction repeatedly read the same empty chunk.
  // An observation does not retire bitmap entries or authorize deletion; only reconciliation adds
  // its unreferenced keys to the bitmap in the same write.
  // CAS against the pre-inspection revision; a conflict discards this observation.
  // A chunk with live keys left records only its new retirements: its observation is about to change.
  const bool shouldObserve = options_.scansHdd() || relocatableBatch.entries.empty();
  if (shouldObserve || newlyRetired) {
    if (!sourceChunk.candidate) {
      sourceChunk.candidate.emplace();
      sourceChunk.candidate->chainId = sourceChunk.chainId;
      sourceChunk.candidate->chunkChainTableId = config_.chunk_chain_table_id().toUnderType();
      sourceChunk.candidate->chunkChainTableVersion = sourceChunk.chainTableVersion;
      sourceChunk.candidate->capacityBytes = config_.chunkDataCapacity();
      sourceChunk.candidate->offsets = std::move(directory->offsets);
      sourceChunk.candidate->retired.resize(Bits::blockCount(sourceChunk.candidate->offsets.size() - 1), 0);
      sourceChunk.candidate->blobLength = footerResult.blobLength;
      sourceChunk.candidate->footerLength = footerResult.footer.wireSize();
    } else if (sourceChunk.candidateEtag.empty()) {
      co_return MAKE_ERROR_F(StatusCode::kDataCorruption, "Candidate has no ETag: chunk={}", sourceChunk.chunkUuid);
    }
    auto &record = *sourceChunk.candidate;
    for (size_t i = 0; i < unreferencedBitmap.size(); ++i) {
      record.retired[i] |= unreferencedBitmap[i];
    }
    if (shouldObserve) {
      record.recordObservation(UtcTime::now().toMicroseconds(), liveBytes);
    }
    auto bytes = serde::serialize(record);
    KeyStore::WriteOp op{.chunkId = candidateChunkId,
                         .data = {reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()},
                         .expectedTag = sourceChunk.candidateEtag,
                         .failIfExists = sourceChunk.candidateEtag.empty()};
    CO_RETURN_ON_ERROR(co_await keys_.batchWrite(table_, {&op, 1}, user_, readDeadline));
    // The Candidate changed since it was read: skip this chunk until the next run. Live keys still move; their
    // source chunk's retirements wait for the next check. Counted, so a leak sweep knows this chunk went unchecked.
    if (KeyStore::isWriteConflict(op.result)) {
      ++result.conflicts;
      if (shouldObserve || !shouldRelocate) {
        co_return CompactionBatch{};
      }
    } else if (!op.result.isOK()) {
      co_return makeError(std::move(op.result));
    } else {
      ++result.candidatesUpdated;
      result.entriesRetired += newlyRetired;
      if (options_.collectReclaimHints) {
        maybeRecordReclaimHint(candidateChunkId, *sourceChunk.candidate, &result.reclaimHints);
      }
    }
    if (options_.inventoryOnly() || !shouldRelocate) {
      co_return CompactionBatch{};
    }
  }
  if (relocatableBatch.entries.empty()) {
    if (!options_.scansHdd()) {
      CO_RETURN_ON_ERROR(co_await drop(candidateChunkId, result, readDeadline));
    }
    co_return relocatableBatch;
  }
  if (relocatableBatch.bufferedBytes > options_.windowBytes) {
    co_return MAKE_ERROR_F(StatusCode::kInvalidArg,
                           "Source chunk exceeds compaction window: chunk={} bufferedBytes={} windowBytes={}",
                           sourceChunk.chunkUuid,
                           relocatableBatch.bufferedBytes,
                           options_.windowBytes);
  }

  CO_RETURN_ON_ERROR(running());
  co_return co_await readChunkPayloads(std::move(relocatableBatch), dataChunkId, sourceChunk.chainId, readDeadline);
}

Result<PackPlan> CompactionPass::plan(std::span<const PutReq> reqs) const {
  // Reuse foreground validation and entry sizing, then replace only its grouping with denser packing.
  // Compaction repacks HDD chunks only and must never route entries into SSD inline storage.
  auto result = packer_.planPack(table_, reqs, /*adaptiveChunkSize=*/false);
  if (!result.rejected.empty()) return makeError(std::move(result.rejected.front().status));
  if (!result.inlineIndices.empty()) {
    return makeError(StatusCode::kFoundBug, "Compaction received a non-HDD entry during repacking");
  }
  std::vector<PlannedEntry> order;
  order.reserve(reqs.size());
  for (const auto &group : result.writeGroups) {
    if (group.shape != WriteGroupShape::kPacked || group.chunks.size() != 1)
      return makeError(StatusCode::kFoundBug, "Compaction produced a multipart group");
    for (const auto &entry : group.chunks.front().entries) order.push_back(entry);
  }
  std::sort(order.begin(), order.end(), [](const auto &a, const auto &b) {
    return a.size != b.size ? a.size > b.size : a.reqIndex < b.reqIndex;
  });

  // First-fit decreasing within this window; foreground packing and validation stay unchanged.
  const auto capacity = config_.chunkDataCapacity();
  const auto footerBudget = config_.footer_reserved();
  const auto footerBase = ChunkFooter::bodyFixedWireSize(kTableIdSize) + ChunkFooter::TRAILER_SIZE;
  result.writeGroups.clear();
  for (const auto &entry : order) {
    const auto &req = reqs[entry.reqIndex];
    const auto footerBytes =
        ChunkFooter::entryWireSize(req.key.size(), ChunkFooter::tagsWireSize(req.tags), /*multiPart=*/false);
    auto group = std::find_if(result.writeGroups.begin(), result.writeGroups.end(), [&](const auto &group) {
      const auto &chunk = group.chunks.front();
      return chunk.dataBytes + entry.size <= capacity && chunk.footerBytes + footerBytes <= footerBudget;
    });
    if (group == result.writeGroups.end()) {
      result.writeGroups.push_back({.shape = WriteGroupShape::kPacked,
                                    .pendingGroupId = Uuid::random(),
                                    .chunks = {{.chunkUuid = Uuid::zero(),
                                                .entries = {},
                                                .dataBytes = 0,
                                                .footerBytes = footerBase,
                                                .chunkSize = config_.chunk_size()}}});
      group = std::prev(result.writeGroups.end());
    }
    auto &chunk = group->chunks.front();
    chunk.entries.push_back(entry);
    chunk.dataBytes += entry.size;
    chunk.footerBytes += footerBytes;
  }
  // Seal like foreground writes: a small tail must not occupy a full chunk_size Blob.
  // Output chunk UUIDs are assigned in flush() only for groups actually published.
  const bool adaptive = clientConfig_.adaptive_chunk_size();
  for (auto &group : result.writeGroups) {
    auto &chunk = group.chunks.front();
    chunk.chunkSize = packer_.sealedChunkSize(chunk.dataBytes, chunk.footerBytes, adaptive);
  }
  return result;
}

CoTryTask<void> CompactionPass::appendToPackingWindow(CompactionBatch source,
                                                      CompactionBatch &publishing,
                                                      CompactionResult &result) {
  {
    std::lock_guard lock(packingMutex_);
    packingWindow_.append(std::move(source));
    if (packingWindow_.bufferedBytes < options_.windowBytes && packingWindow_.entries.size() < windowKeyLimit_)
      co_return Void{};
    publishing = std::exchange(packingWindow_, {});
  }
  // Keep failed/partially published entries in this worker's window for source-ID based recovery.
  CO_RETURN_ON_ERROR(co_await flush(publishing, /*flushTail=*/false, result));
  {
    std::lock_guard lock(packingMutex_);
    // Successful tails join fresh input immediately, rather than waiting for every scan worker.
    packingWindow_.append(std::move(publishing));
    publishing = {};
  }
  co_return Void{};
}

CoTryTask<void> CompactionPass::flush(CompactionBatch &window, bool flushTail, CompactionResult &result) {
  auto &entries = window.entries;
  if (entries.empty()) co_return Void{};
  CO_RETURN_ON_ERROR(running());
  // Concurrent overwrites can put two revisions of a key in the same window.
  // Keep one original snapshot; a stale one still loses its ETag CAS.
  folly::F14FastSet<std::string> keys;
  std::erase_if(entries, [&](const auto &entry) {
    if (keys.insert(entry.key).second) return false;
    window.bufferedBytes -= entry.bufferedBytes;
    return true;
  });
  std::vector<PutReq> reqs;
  reqs.reserve(entries.size());
  folly::F14FastSet<Uuid> sources;
  for (const auto &entry : entries) {
    reqs.push_back(
        {.key = entry.key, .data = entry.data.data(), .size = entry.data.size(), .tags = entry.originalRecord.tags});
    sources.insert(entry.sourceChunkUuid);
  }
  // A single source cannot save a Chunk; keep it for later input until the sweep ends.
  if (!flushTail && sources.size() == 1) co_return Void{};
  auto planned = plan(reqs);
  CO_RETURN_ON_ERROR(planned);
  PackPlan &plan = *planned;
  size_t publishCount = plan.writeGroups.size();
  uint64_t retainedBytes = 0;
  if (!flushTail) {
    const auto &tail = plan.writeGroups.back().chunks.front();
    for (const auto &entry : tail.entries) retainedBytes += entries[entry.reqIndex].bufferedBytes;
    // A full or metadata-heavy tail cannot accept more entries within the window budget.
    if (tail.dataBytes < config_.chunkDataCapacity() && retainedBytes < options_.windowBytes &&
        tail.entries.size() < windowKeyLimit_) {
      --publishCount;
    } else {
      retainedBytes = 0;
    }
  }
  if (!publishCount) co_return Void{};
  // Require a net reduction, including the retained tail. chunkBudget accounts for output already
  // written from these sources, so carrying entries forward cannot count the same saving twice.
  if (plan.writeGroups.size() >= sources.size() || plan.writeGroups.size() >= window.chunkBudget) {
    result.skipped += sources.size();
    window = {};
    co_return Void{};
  }
  // Assign final placement UUIDs in one batch only for groups actually published.
  chunks_.assignChunkUuids(table_, std::span<WriteGroupPlan>(plan.writeGroups).first(publishCount));
  std::vector<CompactionResult> results(publishCount);
  std::atomic<bool> publicationFailed{false};
  const auto publish = [&](size_t index) -> CoTryTask<void> {
    if (publicationFailed.load(std::memory_order_relaxed)) co_return Void{};
    SemaphoreGuard slot(publicationSlots_);
    bool completed = false;
    // Stop admitting this flush's remaining outputs on a hard error, including exceptions.
    SCOPE_EXIT {
      if (!completed) publicationFailed.store(true, std::memory_order_relaxed);
    };
    CO_RETURN_ON_ERROR(running());
    {
      monitor::ScopedLatencyWriter latency(publicationLatency, "slot_wait");
      if (!co_await slot.coTryWaitFor(deadline_.timePoint() - SteadyClock::now()))
        co_return makeError(deadlineExceeded("compaction publication slot"));
    }
    if (publicationFailed.load(std::memory_order_relaxed)) {
      completed = true;
      co_return Void{};
    }
    CO_RETURN_ON_ERROR(running());
    if (options_.TEST_publicationActive) options_.TEST_publicationActive(true);
    SCOPE_EXIT {
      if (options_.TEST_publicationActive) options_.TEST_publicationActive(false);
    };
    auto outcome = co_await publishChunk(plan.writeGroups[index], reqs, entries, results[index]);
    completed = outcome.hasValue();
    co_return outcome;
  };
  std::vector<CoTryTask<void>> tasks;
  tasks.reserve(publishCount);
  for (size_t i = 0; i < publishCount; ++i) tasks.push_back(publish(i));
  // Drain even on exceptions: tasks borrow this window and plan. Merge successful work before
  // returning an error, and leave the original window intact for source-ID based recovery.
  auto outcomes = co_await folly::coro::collectAllTryWindowed(std::move(tasks), options_.scan.chainConcurrency);
  for (const auto &part : results) result += part;
  for (auto &outcome : outcomes) {
    CO_RETURN_ON_ERROR(outcome.value());
  }
  // Backfilled packs are not contiguous in the input; retain entries by their original request indices.
  std::vector<CompactionEntry> retained;
  if (publishCount < plan.writeGroups.size()) {
    const auto &tail = plan.writeGroups.back().chunks.front();
    retained.reserve(tail.entries.size());
    for (const auto &entry : tail.entries) retained.push_back(std::move(entries[entry.reqIndex]));
  }
  entries = std::move(retained);
  window.bufferedBytes = retainedBytes;
  window.chunkBudget = entries.empty() ? 0 : window.chunkBudget - publishCount;
  co_return Void{};
}

CoTryTask<void> CompactionPass::publishChunk(const WriteGroupPlan &group,
                                             std::span<const PutReq> reqs,
                                             std::span<const CompactionEntry> entries,
                                             CompactionResult &result) {
  // Buffer wait, Allocation, HDD write, CAS and closure share this one deadline.
  const Deadline publicationDeadline = operationDeadline();
  std::optional<net::RDMABuf> buffer;
  {
    monitor::ScopedLatencyWriter latency(publicationLatency, "buffer_wait");
    buffer = co_await allocator_.alloc(publicationDeadline.timePoint());
  }
  if (!buffer) co_return makeError(deadlineExceeded("compaction write buffer"));
  CO_RETURN_ON_ERROR(running());
  const uint64_t now = UtcTime::now().toMicroseconds();
  auto packed = [&] {
    monitor::ScopedLatencyWriter latency(publicationLatency, "pack");
    return packer_.fillChunk(table_, reqs, group.chunks.front(), now, std::move(*buffer));
  }();
  CO_RETURN_ON_ERROR(packed);
  for (const auto &entry : packed->entries) {
    if (entry.crc32c != entries[entry.reqIndex].originalRecord.crc32) {
      co_return makeError(StatusCode::kDataCorruption, "Compaction value CRC mismatch");
    }
  }
  // Persist the cleanup hint before HDD dispatch; failed or partial publication can leave orphan data.
  const auto pending = group.buildPendingRecord(now, config_.chunk_chain_table_id(), writeVersion_);
  const auto pendingBytes = serde::serialize(pending);
  KeyStore::WriteOp allocation{.chunkId = makePendingChunkId(table_, group.pendingGroupId),
                               .data = {reinterpret_cast<const uint8_t *>(pendingBytes.data()), pendingBytes.size()},
                               .failIfExists = true};
  {
    monitor::ScopedLatencyWriter latency(publicationLatency, "allocation");
    CO_RETURN_ON_ERROR(running());
    CO_RETURN_ON_ERROR(co_await keys_.batchWrite(table_, {&allocation, 1}, user_, publicationDeadline));
    if (!allocation.result.isOK()) co_return makeError(std::move(allocation.result));
    if (allocation.resultEtag.empty()) co_return makeError(StatusCode::kDataCorruption, "Allocation has no ETag");
  }
  ChunkStore::WriteOp write{.chunkUuid = packed->chunkUuid,
                            .buf = std::move(packed->buf),
                            .dataLen = static_cast<uint32_t>(packed->chunkSize),
                            .chunkSize = static_cast<uint32_t>(packed->chunkSize),
                            .result = Status::OK};
  {
    monitor::ScopedLatencyWriter latency(publicationLatency, "hdd_write");
    CO_RETURN_ON_ERROR(running());
    CO_RETURN_ON_ERROR(co_await chunks_.batchWrite(table_, {&write, 1}, user_, publicationDeadline));
    if (!write.result.isOK()) co_return makeError(std::move(write.result));
  }
  write.buf = {};
  ++result.chunksWritten;
  if (options_.TEST_beforeKeyPublish) CO_RETURN_ON_ERROR(co_await options_.TEST_beforeKeyPublish());

  std::vector<std::string> serialized;
  std::vector<KeyStore::WriteOp> publications;
  serialized.reserve(packed->entries.size());
  publications.reserve(packed->entries.size());
  for (const auto &entry : packed->entries) {
    const auto &source = entries[entry.reqIndex];
    // Preserve business time, CRC and tags; the input remains immutable until all outputs finish.
    KeyRecord next = source.originalRecord;
    next.locations = {entry.buildLocation(packed->chunkUuid)};
    next.chunkChainTableId = config_.chunk_chain_table_id().toUnderType();
    next.chunkChainTableVersion = writeVersion_.toUnderType();
    serialized.push_back(serde::serialize(next));
    const auto &bytes = serialized.back();
    publications.push_back({.chunkId = makeMetaChunkId(table_, source.key),
                            .data = {reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()},
                            .expectedTag = source.expectedTag});
  }
  {
    monitor::ScopedLatencyWriter latency(publicationLatency, "key_publish");
    CO_RETURN_ON_ERROR(running());
    // Never retry old data with a fresh ETag. Each key's CAS succeeds or loses independently.
    CO_RETURN_ON_ERROR(co_await keys_.batchWrite(table_, publications, user_, publicationDeadline));
  }
  // A moved entry's old location is an entry of its source that no KeyRecord references now or later: this CAS is the
  // evidence a RemoveRef would carry. Retire them in each source's Candidate directly (retireSources); RemoveRef
  // hints are the fallback.
  folly::F14FastMap<Uuid, SourceMoves> moves;
  std::vector<PendingRecord> hints;
  const auto removeRefHint = [&](size_t keyWrite) -> std::optional<PendingRecord> {
    const CompactionEntry &source = entries[packed->entries[keyWrite].reqIndex];
    std::optional<PendingRecord> hint =
        captureRemoveRef(publications[keyWrite].chunkId, KeyRecord(source.originalRecord), config_);
    if (hint) hint->createTimestampUs = now;
    return hint;
  };
  // Compaction never retries with a fresh ETag, so a conflict leaves the output entry unreferenced now and later
  // (an unrecognized replay included, README §Write flow).
  std::vector<Publication> publication(reqs.size(), Publication::kUncertain);
  for (size_t i = 0; i < publications.size(); ++i) {
    const auto &op = publications[i];
    const auto reqIndex = packed->entries[i].reqIndex;
    if (op.result.isOK()) {
      publication[reqIndex] = Publication::kPublished;
      ++result.keysMoved;
      const auto &source = entries[reqIndex];
      result.bytesMoved += source.data.size();
      // Multipart values are never relocated: a moved value has one location, in its source.
      if (const std::vector<Location> &locations = source.originalRecord.locations; locations.size() == 1) {
        SourceMoves &sourceMoves = moves[source.sourceChunkUuid];
        sourceMoves.oldLocations.push_back({.offset = locations.front().offset, .size = locations.front().size});
        sourceMoves.keyWrites.push_back(i);
      } else if (std::optional<PendingRecord> hint = removeRefHint(i)) {
        hints.push_back(std::move(*hint));
      }
    } else if (KeyStore::isWriteConflict(op.result)) {
      publication[reqIndex] = Publication::kUnpublished;
      ++result.conflicts;
    } else {
      ++result.errors;
      recordMaintenanceIssue(table_, metricWork(), op.result);
      XLOGF_EVERY_MS(WARN, kLogIntervalMs, "Compaction publication failed: table={} error={}", table_, op.result);
    }
  }
  std::vector<Uuid> unretiredSources;
  {
    monitor::ScopedLatencyWriter latency(publicationLatency, "source_retire");
    unretiredSources = co_await retireSources(moves, result, publicationDeadline);
  }
  for (const Uuid &source : unretiredSources) {
    result.movedFallback += moves[source].keyWrites.size();
    for (const size_t keyWrite : moves[source].keyWrites) {
      if (std::optional<PendingRecord> hint = removeRefHint(keyWrite)) hints.push_back(std::move(*hint));
    }
  }
  {
    monitor::ScopedLatencyWriter latency(publicationLatency, "remove_ref");
    co_await writeRemoveRefHints(keys_, table_, std::move(hints), user_, publicationDeadline);
  }
  // Close the output's Allocation like a writer does; maintenance registers it if it is small or partly published.
  // Maintenance has no writer config: lengths go up to their cap.
  if (auto outcome = group.buildOutcome(publication, kMaxAllocationEntryLengths)) {
    monitor::ScopedLatencyWriter latency(publicationLatency, "allocation_close");
    auto closed = pending;
    closed.outcome = std::move(outcome);
    const auto closedBytes = serde::serialize(closed);
    KeyStore::WriteOp close{.chunkId = std::move(allocation.chunkId),
                            .data = {reinterpret_cast<const uint8_t *>(closedBytes.data()), closedBytes.size()},
                            .expectedTag = std::move(allocation.resultEtag)};
    auto written = co_await keys_.batchWrite(table_, {&close, 1}, user_, publicationDeadline);
    if (!written || !close.result.isOK()) {
      ++result.errors;
      recordMaintenanceIssue(table_, metricWork(), written ? close.result : written.error());
    }
  }
  recordMaintenanceProgress(table_, metricWork());
  co_return Void{};
}

CoTask<std::vector<Uuid>> CompactionPass::retireSources(folly::F14FastMap<Uuid, SourceMoves> &moves,
                                                        CompactionResult &result,
                                                        Deadline deadline) {
  std::vector<ChunkRetirement> retirements;
  retirements.reserve(moves.size());
  for (auto &[source, sourceMoves] : moves) {
    retirements.push_back({.chunk = source, .ranges = std::move(sourceMoves.oldLocations)});
  }
  std::vector<Uuid> unretired;
  if (retirements.empty()) co_return unretired;
  folly::Try<Result<std::vector<RetirementOutcome>>> retired = co_await folly::coro::co_awaitTry(
      retireInCandidates(keys_,
                         table_,
                         config_,
                         retirements,
                         user_,
                         deadline,
                         stop_,
                         options_.collectReclaimHints ? &result.reclaimHints : nullptr));
  for (size_t i = 0; i < retirements.size(); ++i) {
    const ChunkRetirement &retirement = retirements[i];
    // A failed or cancelled batch falls back as a whole: the KeyRecords are published already.
    const RetirementOutcome outcome = !retired.hasValue() ? RetirementOutcome(makeError(StatusCode::kInterrupted))
                                      : !*retired         ? RetirementOutcome(makeError(retired->error()))
                                                          : std::move((**retired)[i]);
    if (outcome && outcome->has_value()) {
      result.movedRetired += **outcome;
      if (**outcome) ++result.candidatesUpdated;
      // As consuming a RemoveRef counts: each moved value is a key and its bytes gone from the source.
      for (const RetiredRange &oldLocation : retirement.ranges) {
        --result.statsDelta.liveKeys;
        result.statsDelta.logicalBytes -= static_cast<int64_t>(oldLocation.size);
      }
      continue;
    }
    if (!outcome && outcome.error().code() != StatusCode::kInterrupted) {
      recordMaintenanceIssue(table_, metricWork(), outcome.error());
      XLOGF_EVERY_MS(WARN,
                     kLogIntervalMs,
                     "Compaction source retirement failed, writing RemoveRefs: table={} chunk={} error={}",
                     table_,
                     retirement.chunk,
                     outcome.error());
    }
    unretired.push_back(retirement.chunk);
  }
  co_return unretired;
}

CoTryTask<void> CompactionPass::scan(flat::ChainId chain,
                                     ChainScanCursor &cursor,
                                     CompactionBatch &window,
                                     CompactionResult &result) {
  const auto [begin, tableEnd] =
      options_.scansHdd() ? blobIdRangeForTable(table_) : candidateChunkRangeForTable(table_);
  CO_RETURN_ON_ERROR(cursor.validateRange(begin, tableEnd));
  auto end = cursor.end;
  bool limited = false;
  for (uint32_t pages = 0; !limited && !failed_.load(std::memory_order_relaxed) &&
                           (!options_.scan.pagesPerChain || pages < options_.scan.pagesPerChain);
       ++pages) {
    CO_RETURN_ON_ERROR(running());
    if (options_.maxSourceChunks && selected_.load(std::memory_order_relaxed) >= options_.maxSourceChunks) break;
    storage::ListChunksResult page;
    if (options_.scansHdd()) {
      auto listed = co_await chunks_.listTableBlobs(table_, chain, end, options_.scan.pageSize, user_, deadline_);
      CO_RETURN_ON_ERROR(listed);
      page = std::move(*listed);
    } else {
      KeyStore::ListOp op{.chainId = chain,
                          .chunkIdBegin = begin,
                          .chunkIdEnd = end.value_or(tableEnd),
                          .maxResults = options_.scan.pageSize};
      CO_RETURN_ON_ERROR(co_await keys_.listChunks({&op, 1}, user_, deadline_));
      if (!op.status.isOK()) co_return makeError(std::move(op.status));
      page.chunkMetaVec = std::move(op.results);
      page.moreChunksInRange = op.moreChunksInRange;
    }
    for (size_t offset = 0; offset < page.chunkMetaVec.size() && !limited; offset += sourceReadBatchSize_) {
      const auto batch = std::span(page.chunkMetaVec)
                             .subspan(offset, std::min(sourceReadBatchSize_, page.chunkMetaVec.size() - offset));
      std::vector<CompactionResult> readResults(batch.size());
      const auto readSource = [&](size_t index) -> CoTryTask<CompactionBatch> {
        if (tailSources_.contains(batch[index].chunkId)) co_return CompactionBatch{};
        co_return co_await load(batch[index], chain, readResults[index]);
      };
      std::vector<CoTryTask<CompactionBatch>> tasks;
      tasks.reserve(batch.size());
      for (size_t i = 0; i < batch.size(); ++i) tasks.push_back(readSource(i));
      // Drain before touching the packing window or releasing this page, including on exceptions.
      auto sources = co_await folly::coro::collectAllTryWindowed(std::move(tasks), batch.size());
      for (const auto &part : readResults) result += part;
      for (size_t i = 0; i < batch.size(); ++i) {
        const auto &meta = batch[i];
        ++result.scanned;
        XLOGF_EVERY_MS(
            INFO,
            kLogIntervalMs,
            "Compaction progress: table={} selected={} worker_scanned={} worker_keys_moved={} worker_bytes_moved={} "
            "worker_candidates_updated={}",
            table_,
            selected_.load(std::memory_order_relaxed),
            result.scanned,
            result.keysMoved,
            result.bytesMoved,
            result.candidatesUpdated);
        if (tailSources_.contains(meta.chunkId)) continue;
        auto &source = sources[i].value();
        if (!source) {
          CO_RETURN_ON_ERROR(running());
          ++result.errors;
          recordMaintenanceIssue(table_, metricWork(), source.error());
          XLOGF_EVERY_MS(WARN,
                         kLogIntervalMs,
                         "Compaction source failed: table={} id={} error={}",
                         table_,
                         meta.chunkId,
                         source.error());
          continue;
        }
        if (source->entries.empty()) {
          ++result.skipped;
          continue;
        }
        if (!tryReserveSourceChunk()) {
          limited = true;
          break;
        }
        ++result.selected;
        CO_RETURN_ON_ERROR(co_await appendToPackingWindow(std::move(*source), window, result));
      }
    }
    if (limited) break;
    // Checkpoint only after the page is processed; an interrupted page may be read again.
    recordMaintenanceProgress(table_, metricWork());
    if (!page.moreChunksInRange) {
      cursor.done = true;
      break;
    }
    end = page.chunkMetaVec.back().chunkId;
    cursor.end = end;
  }
  co_return Void{};
}

CoTryTask<CompactionResult> CompactionPass::run(std::span<ChainScanCursor> cursors) {
  monitor::ScopedLatencyWriter totalLatency(passLatency, "total");
  const auto routing = chunks_.mgmtdClient().getRoutingInfo();
  if (!routing || !routing->raw()) co_return makeError(StorageClientCode::kRoutingError);
  const auto it = routing->raw()->chainTables.find(config_.chunk_chain_table_id());
  if (it == routing->raw()->chainTables.end()) co_return makeError(StorageClientCode::kRoutingError);
  for (const auto &[tableVersion, route] : it->second) {
    chainsByTableVersion_.emplace(tableVersion.toUnderType(), route.chains);
  }
  std::vector<flat::ChainId> chains = keys_.chains();
  if (options_.scansHdd()) {
    auto retained = ChunkStore::allVersionChains(routing->raw().get(), config_.chunk_chain_table_id());
    CO_RETURN_ON_ERROR(retained);
    chains = std::move(*retained);
  }
  if (chains.empty()) co_return makeError(StorageClientCode::kRoutingError, "No compaction chains");
  const bool sliced = !cursors.empty();
  // HDD cursors follow ChunkStore::allVersionChains; a chain table version added since then changes the count.
  if (sliced && cursors.size() != chains.size())
    co_return makeError(StatusCode::kInvalidArg, "Scan cursors do not match the compaction chains");
  std::vector<ChainScanCursor> local(sliced ? 0 : chains.size());
  if (!sliced) cursors = local;
  const auto active = selectScanChains(cursors, options_.scan, std::identity{});
  // Keep bounded work ready on each chain; the shared semaphore, not the initial chain count,
  // limits IO. This lets slower chains use slots released by chains that finish or skip sources.
  sourceReadBatchSize_ = std::min(kMaxSourceReadBatch, size_t(options_.scan.chainConcurrency));
  const std::vector<ChunkId> carried(tailSources_.begin(), tailSources_.end());
  std::vector<uint8_t> handled(carried.size(), false);
  const auto [begin, end] = candidateChunkRangeForTable(table_);
  for (const auto &id : carried) {
    if (id <= begin || id >= end) co_return makeError(StatusCode::kInvalidArg, "Invalid compaction tail source");
  }
  // Workers claim previous tail sources first, then chains, feeding the same packing window.
  // Tail reloads share these workers and this call's deadline; no value buffers survive across calls.
  std::atomic<size_t> nextWork{0};
  std::vector<CompactionBatch> windows(
      std::min<size_t>(active.size() + carried.size(), options_.scan.chainConcurrency));
  std::vector<CompactionResult> results(windows.size());
  const auto worker = [&](size_t index) -> CoTryTask<void> {
    auto &window = windows[index];
    auto &result = results[index];
    while (!failed_.load(std::memory_order_relaxed)) {
      if (options_.maxSourceChunks && selected_.load(std::memory_order_relaxed) >= options_.maxSourceChunks) break;
      const auto slot = nextWork.fetch_add(1, std::memory_order_relaxed);
      if (slot >= carried.size() + active.size()) break;
      if (slot < carried.size()) {
        storage::ChunkMeta meta;
        meta.chunkId = carried[slot];
        auto source = co_await load(meta, {}, result);
        handled[slot] = true;
        if (!source) {
          ++result.errors;
          recordMaintenanceIssue(table_, metricWork(), source.error());
          XLOGF_EVERY_MS(WARN,
                         kLogIntervalMs,
                         "Compaction tail source failed: table={} id={} error={}",
                         table_,
                         meta.chunkId,
                         source.error());
          CO_RETURN_ON_ERROR(running());
          continue;  // The durable Candidate is rediscovered on a later sweep.
        }
        if (source->entries.empty()) continue;
        if (!tryReserveSourceChunk()) {
          handled[slot] = false;
          break;
        }
        ++result.selected;
        CO_RETURN_ON_ERROR(co_await appendToPackingWindow(std::move(*source), window, result));
        continue;
      }
      const auto chain = active[slot - carried.size()];
      auto scanned = co_await scan(chains[chain], cursors[chain], window, result);
      if (!scanned) {
        cursors[chain].retryLater();
        co_return makeError(std::move(scanned.error()));
      }
    }
    co_return Void{};
  };
  const auto runWorker = [&](size_t index) -> CoTryTask<void> {
    auto result = co_await worker(index);
    if (!result && !sliced) failed_.store(true, std::memory_order_relaxed);
    co_return result;
  };
  std::vector<CoTryTask<void>> tasks;
  for (size_t i = 0; i < windows.size(); ++i) tasks.push_back(runWorker(i));
  const auto workersStarted = SteadyClock::now();
  auto parts = co_await folly::coro::collectAllRange(std::move(tasks));
  for (auto &part : results) statsDelta_ += std::exchange(part.statsDelta, {});
  const auto workersElapsed = SteadyClock::now() - workersStarted;
  passLatency.addSample(workersElapsed, monitor::instanceTagSet("workers"));
  CompactionResult total;
  bool incomplete = false;
  for (const auto &part : parts) {
    if (part) continue;
    if (!sliced) co_return makeError(part.error());
    incomplete = true;
    ++total.errors;
    recordMaintenanceIssue(table_, metricWork(), part.error());
    XLOGF(WARN, "Compaction slice failed: table={} error={}", table_, part.error());
  }
  for (const auto &part : results) total += part;
  // Readers and publishers are drained. Only a completed sweep finalizes the last pack; page/slice
  // boundaries carry source IDs forward so the next call can re-read and combine them with new input.
  const auto tailStarted = SteadyClock::now();
  CompactionBatch tail = std::move(packingWindow_);
  for (auto &window : windows) tail.append(std::move(window));
  const bool sweepComplete = !sliced || scanComplete(cursors);
  if (!incomplete) {
    auto flushed = co_await flush(tail, sweepComplete, total);
    // Sources retired by the tail's publications, also when another of them failed.
    statsDelta_ += std::exchange(total.statsDelta, {});
    if (!flushed) {
      if (!sliced) co_return makeError(std::move(flushed.error()));
      ++total.errors;
      recordMaintenanceIssue(table_, metricWork(), flushed.error());
      XLOGF(WARN, "Compaction tail flush failed: table={} error={}", table_, flushed.error());
    }
  }
  // Even a partially published window can be retried by source ID. Its old
  // ETags may have been moved; never reuse those snapshots after an error.
  folly::F14FastSet<ChunkId> retained;
  for (size_t i = 0; i < carried.size(); ++i) {
    if (!handled[i]) retained.insert(carried[i]);
  }
  for (const auto &entry : tail.entries) {
    retained.insert(makeCandidateChunkId(table_, entry.sourceChunkUuid));
  }
  total.tailSources.assign(retained.begin(), retained.end());
  const auto tailElapsed = SteadyClock::now() - tailStarted;
  passLatency.addSample(tailElapsed, monitor::instanceTagSet("merged_tail"));
  XLOGF(INFO,
        "Compaction timing: table={} workers_ms={} merged_tail_ms={} total_ms={} source_read_batch={}",
        table_,
        std::chrono::duration_cast<std::chrono::milliseconds>(workersElapsed).count(),
        std::chrono::duration_cast<std::chrono::milliseconds>(tailElapsed).count(),
        std::chrono::duration_cast<std::chrono::milliseconds>(totalLatency.getElapsedTime()).count(),
        sourceReadBatchSize_);
  if (stop_.load(std::memory_order_relaxed)) co_return makeError(StatusCode::kInterrupted);
  if (!sliced) CO_RETURN_ON_ERROR(running());
  co_return total;
}

}  // namespace

Result<Void> CompactionOptions::validate(const TableConfig &config, size_t cursorCount, size_t chainCount) const {
  RETURN_ON_ERROR(scan.validate());
  RETURN_ON_ERROR(scan.validateCursors(cursorCount, chainCount));
  RETURN_ON_ERROR(validateReclaimGrace(reclaimGrace));
  if (inventoryOnly() && maxSourceChunks) {
    return makeError(StatusCode::kInvalidArg, "Inventory takes no relocation source limit");
  }
  if (retireUnreferencedAfter && (scansHdd() || *retireUnreferencedAfter < 0_s)) {
    return makeError(StatusCode::kInvalidArg,
                     "Retiring old sources' entries requires a Candidate scan and an age >= 0");
  }
  if (!(sourceUtilizationThreshold > 0 && sourceUtilizationThreshold <= 1)) {
    return makeError(StatusCode::kInvalidArg, "Compaction source utilization threshold must be in (0, 1]");
  }
  if (minChunkAge < 0_s) {
    return makeError(StatusCode::kInvalidArg, "Compaction minimum chunk age must not be negative");
  }
  if (windowBytes < config.chunk_size()) {
    return makeError(StatusCode::kInvalidArg, "Compaction window must hold at least one chunk");
  }
  if (scansHdd() && !tailSources.empty()) {
    return makeError(StatusCode::kInvalidArg, "HDD inventory does not support tail sources");
  }
  return Void{};
}

}  // namespace hf3fs::blob_kv::maintenance

namespace hf3fs::blob_kv {

CoTryTask<maintenance::CompactionResult> Client::compactTable(Uuid table,
                                                              const TableConfig &config,
                                                              const maintenance::CompactionOptions &options,
                                                              const std::atomic<bool> &stopRequested,
                                                              std::span<ChainScanCursor> cursors,
                                                              TableStatsDelta &statsDelta) {
  CO_RETURN_ON_ERROR(validateTableId(table));
  CO_RETURN_ON_ERROR(validateTableConfig(config));
  size_t chainCount = keyStore_->chains().size();
  if (options.scansHdd() && !cursors.empty()) {
    auto chains = chunkStore_->allVersionChains(config.chunk_chain_table_id());
    CO_RETURN_ON_ERROR(chains);
    chainCount = chains->size();
  }
  CO_RETURN_ON_ERROR(options.validate(config, cursors.size(), chainCount));
  const auto user = makeUserInfo();
  maintenance::CompactionPass pass(*keyStore_,
                                   *chunkStore_,
                                   *allocator_,
                                   table,
                                   config,
                                   config_,
                                   options,
                                   tableConfig_.chunk_chain_table_version(),
                                   user,
                                   stopRequested);
  auto result = co_await pass.run(cursors);
  const std::string_view work = options.inventoryOnly() ? "inventory" : "compaction";
  if (result)
    recordMaintenanceResult(table, work, *result);
  else
    recordMaintenanceIssue(table, work, result.error());
  statsDelta += pass.statsDelta();
  co_return result;
}

}  // namespace hf3fs::blob_kv
