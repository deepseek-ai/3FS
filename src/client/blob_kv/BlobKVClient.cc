#include "client/blob_kv/BlobKVClient.h"

#include <algorithm>
#include <folly/container/F14Map.h>
#include <folly/hash/Hash.h>
#include <folly/logging/xlog.h>
#include <unistd.h>
#include <utility>

#include "client/blob_kv/LWW.h"
#include "client/blob_kv/Metrics.h"
#include "client/blob_kv/PackEngine.h"
#include "client/blob_kv/ReadPlanner.h"
#include "client/blob_kv/ReadRound.h"
#include "client/mgmtd/RoutingInfo.h"
#include "common/serde/Serde.h"
#include "common/utils/Crc32c.h"
#include "common/utils/Uuid.h"

namespace hf3fs::blob_kv {

Client::Client(const ClientId &keyClientId,
               const ClientId &chunkClientId,
               const TableConfig &tableConfig,
               const ClientConfig &config,
               const StorageClient::Config &keyStoreConfig,
               hf3fs::client::ICommonMgmtdClient &keyMgmtdClient,
               const StorageClient::Config &chunkStoreConfig,
               hf3fs::client::ICommonMgmtdClient &chunkMgmtdClient)
    : tableConfig_(tableConfig),
      config_(config),
      storeClientIdsDistinct_(keyClientId != chunkClientId) {
  allocator_ = std::make_shared<ChunkBufAllocator>(tableConfig_.chunk_size(), config_.chunk_buf_total());
  keyStore_ = std::make_unique<KeyStore>(keyClientId, tableConfig_, keyStoreConfig, keyMgmtdClient);
  chunkStore_ = std::make_unique<ChunkStore>(chunkClientId,
                                             tableConfig_.chunkStoreRoute(),
                                             config_.placement(),
                                             chunkStoreConfig,
                                             chunkMgmtdClient);
}

Client::~Client() { stop(); }

Result<Void> Client::start(folly::Executor::KeepAlive<> executor) {
  if (!storeClientIdsDistinct_) {
    return makeError(StatusCode::kInvalidArg, "key and chunk stores must use distinct ClientIds");
  }
  RETURN_ON_ERROR(validateConfig(tableConfig_, config_));

  // Both stores start on the same caller executor; their underlying
  // storage clients manage dedicated I/O threads internally.
  RETURN_ON_ERROR(keyStore_->start(executor));
  RETURN_ON_ERROR(chunkStore_->start(executor));

  return Void{};
}

void Client::stop() {
  if (keyStore_) {
    keyStore_->stop();
  }
  if (chunkStore_) {
    chunkStore_->stop();
  }
}

flat::UserInfo Client::makeUserInfo() {
  // Same identity StorageClientImpl falls back to for uid=gid=0, but the blob
  // layer tags its metrics before that fallback, so pass it explicitly.
  static const flat::UserInfo userInfo{flat::Uid(::getuid()), flat::Gid(::getgid())};
  return userInfo;
}

Result<Void> Client::validateTableConfig(const TableConfig &config) const {
  RETURN_ON_ERROR(config.validate());
  if (config.key_chain_table_id() != tableConfig_.key_chain_table_id() ||
      config.key_chain_table_version() != tableConfig_.key_chain_table_version() ||
      config.key_chain_mapper() != tableConfig_.key_chain_mapper() ||
      config.chunk_chain_table_id() != tableConfig_.chunk_chain_table_id() ||
      config.chunk_chain_mapper() != tableConfig_.chunk_chain_mapper() ||
      config.chunk_size() != tableConfig_.chunk_size()) {
    return makeError(StatusCode::kInvalidConfig, "Table placement or chunk size differs from the runtime");
  }
  return Void{};
}

// ═══════════════════════════════════════════════════════════════════════════
// Shared batch-API helpers
//
// batchPut / batchGet / batchDelete share table-prefix validation and the same
// failed-blob tail counter; put/get additionally share count/byte-limit
// machinery. The helpers below factor that boilerplate out; each API keeps its
// own metrics prologue and body.
// ═══════════════════════════════════════════════════════════════════════════

namespace {

/// Fill every result slot with the same terminal status (whole-batch failure).
template <typename ResultT>
void failBatch(std::vector<Result<ResultT>> &results, Status status) {
  for (auto &r : results) {
    r = makeError(status);
  }
}

/// Batch-wide precondition shared by every API: valid table prefix and request
/// count within `maxReqCount` (nullopt = unlimited). On failure fills `results`
/// with the terminal error and returns it; returns nullopt when the batch may
/// proceed.
template <typename ResultT>
std::optional<Status> rejectInvalidBatch(std::vector<Result<ResultT>> &results,
                                         Uuid table,
                                         size_t reqCount,
                                         std::optional<uint64_t> maxReqCount) {
  if (auto v = validateTableId(table); v.hasError()) {
    failBatch(results, v.error());
    return v.error();
  }
  if (maxReqCount && reqCount > *maxReqCount) {
    auto status =
        Status(StatusCode::kInvalidArg, fmt::format("request count {} exceeds limit {}", reqCount, *maxReqCount));
    failBatch(results, status);
    return status;
  }
  return std::nullopt;
}

/// Accumulate `count` sizes from `sizeOf(i)` (checked for overflow) and return
/// the batch total. If it would exceed `maxBytes`, fills `results` with the
/// terminal error and returns std::nullopt so the caller can co_return — the
/// whole batch fails, so only the total matters, not which request overflows.
template <typename ResultT, typename SizeFn>
std::optional<uint64_t> batchBytesWithinLimit(std::vector<Result<ResultT>> &results,
                                              std::string_view apiName,
                                              uint64_t maxBytes,
                                              uint64_t count,
                                              SizeFn sizeOf) {
  uint64_t total = 0;
  for (uint64_t i = 0; i < count; ++i) {
    uint64_t next;
    if (__builtin_add_overflow(total, sizeOf(i), &next)) {
      total = ~uint64_t{0};  // overflow ⇒ certainly over the limit
      break;
    }
    total = next;
  }
  if (total <= maxBytes) {
    return total;
  }
  failBatch(results,
            Status(StatusCode::kInvalidArg, fmt::format("{} logical bytes exceed limit {}", apiName, maxBytes)));
  return std::nullopt;
}

/// Sample num_failed_blobs for every errored request slot.
template <typename ResultT>
void countFailedBlobs(const std::vector<Result<ResultT>> &results, const monitor::TagSet &apiTag) {
  for (const auto &r : results) {
    if (r.hasError()) {
      num_failed_blobs.addSample(
          1,
          apiTag.newTagSet(monitor::TagKey::kStatusCode, StatusCode::toString(r.error().code())));
    }
  }
}

struct KeyRecordBuildContext {
  std::span<const PutReq> reqs;
  flat::ChainTableId tableId;
  flat::ChainTableVersion tableVersion;
  uint64_t batchUs;
};

/// One request's KeyRecord, built once its value is on HDD: all chunks of its write group, or none for an empty
/// value. LWW arbitration then decides whether it is published.
struct KeyRecordToPublish {
  size_t reqIndex;
  std::string bytes;  // The serialized KeyRecord; LWWWriteEntry::data points here, so it must not change.
};

/// Where one write group is in batchPut. Groups advance independently; a failure at any step abandons the group.
enum class WriteGroupStage : uint8_t {
  kPlanned,    // Nothing written yet.
  kAllocated,  // The Allocation is on SSD; chunks are being written to HDD.
  kWritten,    // Every chunk is on HDD: its KeyRecords can be published.
  kAbandoned,  // A step failed: nothing is published, and a stored Allocation closes as wholly unpublished.
};

/// The Allocation as stored on SSD: the record its creation wrote and the revision it got. The closure CASes on it.
struct StoredAllocation {
  PendingRecord record;
  ETag etag;
};

/// A chunk on HDD, for building KeyRecords: where each entry landed and its CRC.
struct WrittenChunk {
  Uuid chunkUuid;
  std::vector<PackEntry> entries;
};

/// One write group's progress through batchPut: its Allocation goes to SSD, its chunks to HDD in plan order, its
/// KeyRecords are published, and its Allocation is closed.
struct WriteGroupRuntime {
  const WriteGroupPlan *plan;
  WriteGroupStage stage = WriteGroupStage::kPlanned;
  std::optional<StoredAllocation> allocation;  // Set once it is on SSD; kept when the group is abandoned later.
  std::vector<WrittenChunk> written;           // Chunks on HDD, in plan order.

  explicit WriteGroupRuntime(const WriteGroupPlan &group)
      : plan(&group) {
    written.reserve(group.chunks.size());
  }

  // Records the next chunk on HDD; the last one makes the group written.
  void addWritten(PackedChunk &&chunk) {
    assert(stage == WriteGroupStage::kAllocated && written.size() < plan->chunks.size());
    written.push_back({.chunkUuid = chunk.chunkUuid, .entries = std::move(chunk.entries)});
    if (written.size() == plan->chunks.size()) stage = WriteGroupStage::kWritten;
  }

  /// Appends the KeyRecords this written group publishes: one per packed entry, or one for a multipart value.
  void appendKeyRecordsToPublish(const KeyRecordBuildContext &ctx, std::vector<KeyRecordToPublish> &out) const {
    // TODO(blob_kv): Validate invariants before access with [[unlikely]] error
    // branches returning kFoundBug; reject the group and retain its Pending.
    assert(stage == WriteGroupStage::kWritten);
    if (plan->shape == WriteGroupShape::kPacked) {
      assert(written.size() == 1);
      const auto &chunk = written[0];
      for (const auto &entry : chunk.entries) {
        auto record = entry.buildSingleLocationKeyRecord(chunk.chunkUuid,
                                                         ctx.reqs[entry.reqIndex].tags,
                                                         ctx.tableId,
                                                         ctx.tableVersion,
                                                         ctx.batchUs);
        out.push_back({.reqIndex = entry.reqIndex, .bytes = serde::serialize(record)});
      }
      return;
    }

    const size_t partCount = written.size();
    std::vector<uint32_t> partCrcs(partCount);
    // planPack emits nonempty multipart groups with one entry per chunk, all for
    // the same request; a written group has every planned chunk.
    assert(!written.empty());
    assert(written.front().entries.size() == 1);
    const auto reqIndex = written.front().entries.front().reqIndex;
    for (const auto &chunk : written) {
      assert(chunk.entries.size() == 1);
      const auto &entry = chunk.entries[0];
      assert(entry.partCount == partCount && entry.partIndex < partCount);
      assert(entry.reqIndex == reqIndex);
      assert(entry.offset == 0 && entry.size == plan->chunks[entry.partIndex].dataBytes);
      assert(chunk.chunkUuid == plan->chunks[entry.partIndex].chunkUuid);
      partCrcs[entry.partIndex] = entry.crc32c;
    }
    KeyRecord record =
        plan->buildMultipartKeyRecord(partCrcs, ctx.reqs[reqIndex].tags, ctx.tableId, ctx.tableVersion, ctx.batchUs);
    out.push_back({.reqIndex = reqIndex, .bytes = serde::serialize(record)});
  }
};

struct WriteChunkJob {
  size_t groupIndex;
  size_t chunkIndexInGroup;
};

// Abandons the group at its first failure, which all its requests report.
void abandonWriteGroup(WriteGroupRuntime &state, const Status &status, std::vector<Result<PutRsp>> &results) {
  if (state.stage == WriteGroupStage::kAbandoned) return;
  state.stage = WriteGroupStage::kAbandoned;
  for (const auto &chunk : state.plan->chunks) {
    for (const auto &entry : chunk.entries) results[entry.reqIndex] = makeError(status);
  }
}

std::vector<WriteChunkJob> flattenWriteChunkJobs(const std::vector<WriteGroupRuntime> &states) {
  size_t total = 0;
  for (const auto &state : states) {
    if (state.stage == WriteGroupStage::kAllocated) total += state.plan->chunks.size();
  }
  std::vector<WriteChunkJob> jobs;
  jobs.reserve(total);
  for (size_t g = 0; g < states.size(); ++g) {
    if (states[g].stage != WriteGroupStage::kAllocated) continue;
    for (size_t c = 0; c < states[g].plan->chunks.size(); ++c) {
      jobs.push_back({.groupIndex = g, .chunkIndexInGroup = c});
    }
  }
  return jobs;
}

// Publishes KeyRecords by LWW at the batch time. Results follow `toPublish`: an outcome is certain, an error leaves
// the write uncertain.
CoTask<std::vector<Result<LWWOutcome>>> publishKeyRecords(KeyStore &keyStore,
                                                          Uuid table,
                                                          const TableConfig &tableConfig,
                                                          std::span<const PutReq> reqs,
                                                          std::span<const KeyRecordToPublish> toPublish,
                                                          bool overwrite,
                                                          uint64_t batchUs,
                                                          const flat::UserInfo &userInfo,
                                                          Deadline deadline,
                                                          RemoveRefHints &hints) {
  std::vector<LWWWriteEntry> entries;
  entries.reserve(toPublish.size());
  for (const auto &record : toPublish) {
    entries.push_back({.chunkId = makeMetaChunkId(table, reqs[record.reqIndex].key),
                       .data = {reinterpret_cast<const uint8_t *>(record.bytes.data()), record.bytes.size()},
                       .timestampUs = batchUs});
  }
  monitor::ScopedLatencyWriter lat(step_latency, tagCache().stepTag(BlobKvStepType::kPublish));
  co_return co_await executeLWWProtocol(keyStore,
                                        table,
                                        tableConfig,
                                        entries,
                                        putLWWPolicy(overwrite),
                                        userInfo,
                                        deadline,
                                        hints);
}

// Sets the PUT results of published KeyRecords: rejections and errors fail the request, writes and skips succeed.
void settlePutResults(std::span<const KeyRecordToPublish> toPublish,
                      std::vector<Result<LWWOutcome>> &published,
                      std::vector<Result<PutRsp>> &results) {
  StatusCodeCounts failures;
  for (size_t i = 0; i < toPublish.size(); ++i) {
    auto status = published[i] ? lwwStatus(*published[i]) : std::move(published[i].error());
    auto &result = results[toPublish[i].reqIndex];
    if (status.isOK()) {
      result = PutRsp{};
      continue;
    }
    failures.add(status.code());
    result = makeError(std::move(status));
  }
  failures.record(publication_failed);
}

// Best-effort closure of the groups' stored Allocations, by CAS on their ETags. A group with an uncertain request stays
// unclosed. Maintenance deletes the Allocations.
CoTask<void> closeAllocations(KeyStore &keyStore,
                              Uuid table,
                              std::span<WriteGroupRuntime> states,
                              std::span<const Publication> publication,
                              uint32_t maxEntryLengths,
                              const flat::UserInfo &userInfo,
                              Deadline deadline) {
  std::vector<size_t> closed;
  std::vector<std::string> bytes;
  closed.reserve(states.size());
  bytes.reserve(states.size());
  uint64_t uncertain = 0;
  for (size_t g = 0; g < states.size(); ++g) {
    auto &state = states[g];
    if (!state.allocation) continue;
    auto outcome = state.plan->buildOutcome(publication, maxEntryLengths);
    if (!outcome) {
      ++uncertain;
      continue;
    }
    state.allocation->record.outcome = std::move(outcome);
    closed.push_back(g);
    bytes.push_back(serde::serialize(state.allocation->record));
  }
  if (uncertain) allocation_unclosed.addSample(uncertain);
  if (closed.empty()) co_return;
  std::vector<KeyStore::WriteOp> ops;
  ops.reserve(closed.size());
  for (size_t i = 0; i < closed.size(); ++i) {
    const auto &state = states[closed[i]];
    ops.push_back({.chunkId = makePendingChunkId(table, state.plan->pendingGroupId),
                   .data = {reinterpret_cast<const uint8_t *>(bytes[i].data()), bytes[i].size()},
                   .expectedTag = state.allocation->etag});
  }

  monitor::ScopedLatencyWriter lat(step_latency, tagCache().stepTag(BlobKvStepType::kClose));
  auto written = co_await keyStore.batchWrite(table, ops, userInfo, deadline);
  if (written.hasError()) {
    allocation_unclosed.addSample(ops.size());
    XLOGF(WARN,
          "Allocation closure was not dispatched: table={} groups={} error={}",
          table,
          ops.size(),
          written.error());
    co_return;
  }
  uint64_t failed = 0;
  for (size_t i = 0; i < ops.size(); ++i) {
    if (ops[i].result.isOK()) continue;
    ++failed;
    XLOGF(WARN,
          "Allocation closure failed: table={} group={} error={}",
          table,
          states[closed[i]].plan->pendingGroupId,
          ops[i].result);
  }
  if (failed) allocation_unclosed.addSample(failed);
}

// Persist one Allocation PendingRecord (PendingChunk) per write group to SSD KeyStore
// before any HDD chunk IO, so background maintenance can reclaim orphan HDD chunks if
// the client crashes mid-put.
CoTask<void> allocatePendingGroups(KeyStore &keyStore,
                                   Uuid table,
                                   const KeyRecordBuildContext &ctx,
                                   std::span<const WriteGroupPlan> groups,
                                   const flat::UserInfo &userInfo,
                                   Deadline deadline,
                                   std::vector<WriteGroupRuntime> *states,
                                   std::vector<Result<PutRsp>> *results) {
  auto &tc = tagCache();
  std::vector<PendingRecord> records;
  std::vector<std::string> bytes;
  records.reserve(groups.size());
  bytes.reserve(groups.size());
  for (const auto &group : groups) {
    records.push_back(group.buildPendingRecord(ctx.batchUs, ctx.tableId, ctx.tableVersion));
    bytes.push_back(serde::serialize(records.back()));
  }
  std::vector<KeyStore::WriteOp> ops;
  ops.reserve(states->size());
  for (size_t g = 0; g < states->size(); ++g) {
    ops.push_back({.chunkId = makePendingChunkId(table, groups[g].pendingGroupId),
                   .data = {reinterpret_cast<const uint8_t *>(bytes[g].data()), bytes[g].size()},
                   .failIfExists = true});
  }
  monitor::ScopedLatencyWriter lat(step_latency, tc.stepTag(BlobKvStepType::kPending));
  auto created = co_await keyStore.batchWrite(table, ops, userInfo, deadline);
  StatusCodeCounts failures;
  for (size_t g = 0; g < states->size(); ++g) {
    Status status = created ? std::move(ops[g].result) : created.error();
    if (status.isOK() && ops[g].resultEtag.empty()) {
      status = Status(StatusCode::kDataCorruption, "Allocation write returned no ETag");
    }
    if (status.isOK()) {
      (*states)[g].allocation = StoredAllocation{.record = std::move(records[g]), .etag = std::move(ops[g].resultEtag)};
      (*states)[g].stage = WriteGroupStage::kAllocated;
    } else {
      failures.add(status.code());
      abandonWriteGroup((*states)[g], status, *results);
    }
  }
  failures.record(pending_write_failed);
}

template <typename WriteChunksFn>
CoTask<void> writeHddGroupChunks(ChunkBufAllocator &allocator,
                                 Uuid table,
                                 const KeyRecordBuildContext &ctx,
                                 std::span<const WriteGroupPlan> groups,
                                 const TableConfig &tableConfig,
                                 Deadline deadline,
                                 WriteChunksFn &&writeChunks,
                                 std::vector<WriteGroupRuntime> *states,
                                 std::vector<Result<PutRsp>> *results) {
  auto &tc = tagCache();
  const PackEngine packEngine(tableConfig);
  auto failGroup = [&](size_t groupIndex, const Status &status) {
    abandonWriteGroup((*states)[groupIndex], status, *results);
  };

  // BufferRounds is the only physical-chunk scheduler. It greedily consumes
  // whatever buffers are available and advances over the single flattened job
  // sequence; packed jobs come first because planPack orders their groups first.
  auto jobs = flattenWriteChunkJobs(*states);
  size_t chunksProduced = 0;
  auto rounds = co_await runBufferedRounds(
      allocator,
      deadline,
      jobs.size(),
      [&](size_t cursor, uint32_t round, std::vector<net::RDMABuf> bufs) -> CoTask<DispatchResult> {
        std::vector<PackedChunk> chunks;
        std::vector<WriteChunkJob> chunkJobs;
        chunks.reserve(bufs.size());
        chunkJobs.reserve(bufs.size());

        for (size_t i = 0; i < bufs.size(); ++i) {
          const auto job = jobs[cursor + i];
          const auto &group = groups[job.groupIndex];
          const auto &chunkPlan = group.chunks[job.chunkIndexInGroup];
          batch_buf_rounds.addSample(round);
          if ((*states)[job.groupIndex].stage == WriteGroupStage::kAbandoned) {
            continue;
          }

          auto filled = packEngine.fillChunk(table, ctx.reqs, chunkPlan, ctx.batchUs, std::move(bufs[i]));
          if (filled.hasError()) {
            failGroup(job.groupIndex, filled.error());
            continue;
          }
          chunk_data_bytes.addSample(filled->usedDataBytes);
          chunk_num_blobs.addSample(filled->entries.size());
          chunks.push_back(std::move(*filled));
          chunkJobs.push_back(job);
        }

        if (!chunks.empty()) {
          chunksProduced += chunks.size();
          std::vector<Status> statuses;
          {
            monitor::ScopedLatencyWriter lat(step_latency, tc.stepTag(BlobKvStepType::kHddWrite));
            statuses = co_await writeChunks(chunks);
          }
          StatusCodeCounts failures;
          for (size_t i = 0; i < chunks.size(); ++i) {
            const auto job = chunkJobs[i];
            if (!statuses[i].isOK()) {
              failures.add(statuses[i].code());
              failGroup(job.groupIndex, statuses[i]);
              continue;
            }
            auto &state = (*states)[job.groupIndex];
            if (state.stage == WriteGroupStage::kAbandoned) {
              continue;
            }
            assert(state.written.size() == job.chunkIndexInGroup);
            state.addWritten(std::move(chunks[i]));
          }
          failures.record(hdd_write_failed);
        }
        co_return DispatchResult::resolved();
      });
  XLOGF_IF(FATAL, rounds.notDispatchedError.has_value(), "write-group round cannot be not-dispatched");
  num_chunks_per_batch.addSample(chunksProduced);

  for (size_t j = rounds.resolvedPrefix; j < jobs.size(); ++j) {
    failGroup(jobs[j].groupIndex, deadlineExceeded("batchPut buffer allocation"));
  }
  const size_t numTimedOut = jobs.size() - rounds.resolvedPrefix;
  if (numTimedOut > 0) {
    batch_buf_exhausted.addSample(numTimedOut);
  }
}

std::string encodeInlineMetaChunk(const PutReq &req, uint64_t batchUs) {
  KeyRecord record;
  record.tags = req.tags;
  record.createTimestampUs = batchUs;
  record.inlineSize = Varint32(static_cast<uint32_t>(req.size));
  return encodeMetaChunk(std::move(record), std::span<const uint8_t>(req.data, req.size), /*computeCrc32c=*/true);
}

std::string_view readPayloadModeMetricName(ReadPayloadMode mode) {
  return mode == ReadPayloadMode::kFullValues ? std::string_view("get") : std::string_view("get_meta");
}

std::vector<Result<std::optional<GetRsp>>> finalizeBatchGet(Uuid tableId,
                                                            ReadPayloadMode mode,
                                                            SteadyClock::time_point startTime,
                                                            bool recordDataBytes,
                                                            std::vector<Result<std::optional<GetRsp>>> &&results) {
  const auto getTag = tableMetricTag(tableId, readPayloadModeMetricName(mode));
  if (recordDataBytes) {
    data_bytes.addSample(returnedValueBytes(results), getTag);
  }
  // Recorded here, so a prepared batch dropped without finishing reports no latency or failures.
  countFailedBlobs(results, getTag);
  overall_latency.addSample(SteadyClock::now() - startTime, getTag);
  return std::move(results);
}

}  // namespace

// ═══════════════════════════════════════════════════════════════════════════════
// batchPut — outer: plan once, then execute the plan incrementally with a
// cursor. Each round waits for one buffer, greedily takes more available
// buffers, and fills/writes that prefix before continuing with the suffix.
// ═══════════════════════════════════════════════════════════════════════════════

CoTask<std::vector<Result<PutRsp>>> Client::batchPut(Uuid table,
                                                     std::span<const PutReq> reqs,
                                                     bool overwrite,
                                                     std::optional<uint64_t> timeout_us) {
  return batchPut(table, reqs, overwrite, timeout_us, tableConfig_);
}

CoTask<std::vector<Result<PutRsp>>> Client::batchPut(Uuid table,
                                                     std::span<const PutReq> reqs,
                                                     bool overwrite,
                                                     std::optional<uint64_t> timeout_us,
                                                     const TableConfig &tableConfig) {
  auto &tc = tagCache();
  const auto putTag = tableMetricTag(table, "put");
  monitor::ScopedLatencyWriter latTotal(overall_latency, putTag);
  num_ops.addSample(1, putTag);
  batch_size.addSample(reqs.size(), putTag);
  num_blobs.addSample(reqs.size(), putTag);

  auto deadline = Deadline::fromTimeout(config_.resolveTimeout(timeout_us));
  std::vector<Result<PutRsp>> results(reqs.size(), makeError(StatusCode::kNotImplemented));

  if (rejectInvalidBatch(results, table, reqs.size(), config_.max_batch_put_count())) {
    countFailedBlobs(results, putTag);
    co_return results;
  }
  if (reqs.empty()) {
    co_return results;
  }

  const auto maxBatchPutBytes = config_.max_batch_put_bytes();
  auto totalDataBytes = batchBytesWithinLimit(results, "batchPut", maxBatchPutBytes, reqs.size(), [&](uint64_t i) {
    return reqs[i].size;
  });
  if (!totalDataBytes) {
    countFailedBlobs(results, putTag);
    co_return results;
  }

  const auto batchTimestamp = UtcTime(UtcClock::now());

  // Record per-blob data sizes
  for (const auto &req : reqs) {
    blob_data_size.addSample(req.size);
  }
  // Plan once (pure CPU, no buffers). planPack is the single authority for
  // validation and the zero/large/normal split: rejected requests get their
  // terminal error immediately, while zero-size and large values are routed to
  // their dedicated buckets rather than treated as errors.
  PackPlan plan = [&] {
    monitor::ScopedLatencyWriter lat(step_latency, tc.stepTag(BlobKvStepType::kPack));
    PackPlan packed = PackEngine(tableConfig).planPack(table, reqs, config_.adaptive_chunk_size());
    chunkStore_->assignChunkUuids(table, packed.writeGroups);
    return packed;
  }();
  for (auto &rej : plan.rejected) {
    results[rej.reqIndex] = makeError(std::move(rej.status));
  }
  plan.rejected.clear();

  RemoveRefHints hints;
  co_await executeWriteGroups(table,
                              reqs,
                              plan.writeGroups,
                              plan.inlineIndices,
                              overwrite,
                              results,
                              batchTimestamp,
                              deadline,
                              hints,
                              tableConfig);

  co_await writeRemoveRefHints(*keyStore_, table, std::move(hints.records), makeUserInfo(), deadline);

  // Earlier occurrences share the last occurrence's success or failure; only the latter was written.
  for (const auto &[earlier, last] : plan.superseded) {
    results[earlier] = results[last];
  }

  countFailedBlobs(results, putTag);

  co_return results;
}

// ═══════════════════════════════════════════════════════════════════════════════
// executeWriteGroups — one pipeline for packed and multipart write groups
// ═══════════════════════════════════════════════════════════════════════════════

CoTask<void> Client::executeWriteGroups(Uuid table,
                                        std::span<const PutReq> reqs,
                                        std::span<const WriteGroupPlan> groups,
                                        std::span<const size_t> inlineIndices,
                                        bool overwrite,
                                        std::vector<Result<PutRsp>> &results,
                                        UtcTime batchTimestamp,
                                        Deadline deadline,
                                        RemoveRefHints &hints,
                                        const TableConfig &tableConfig) {
  if (groups.empty() && inlineIndices.empty()) {
    num_chunks_per_batch.addSample(0);
    co_return;
  }

  const auto userInfo = makeUserInfo();
  // Match ChunkStore's actual write route, not the table's creation version.
  const KeyRecordBuildContext keyRecordContext{
      .reqs = reqs,
      .tableId = tableConfig_.chunk_chain_table_id(),
      .tableVersion = tableConfig_.chunk_chain_table_version(),
      .batchUs = static_cast<uint64_t>(batchTimestamp.toMicroseconds()),
  };

  std::vector<WriteGroupRuntime> states;
  states.reserve(groups.size());
  for (const auto &group : groups) {
    states.emplace_back(group);
  }

  if (states.empty()) {
    num_chunks_per_batch.addSample(0);
  } else {
    co_await allocatePendingGroups(*keyStore_, table, keyRecordContext, groups, userInfo, deadline, &states, &results);
    if (testAbortBeforeStep_ == BlobKvStepType::kHddWrite) [[unlikely]] {
      XLOGF(WARN, "executeWriteGroups: TEST abort before HDD write (simulated crash)");
      num_chunks_per_batch.addSample(0);
      co_return;
    }
    co_await writeHddGroupChunks(
        *allocator_,
        table,
        keyRecordContext,
        groups,
        tableConfig,
        deadline,
        [&](const std::vector<PackedChunk> &chunks) { return writeHddChunks(table, chunks, userInfo, deadline); },
        &states,
        &results);
  }

  if (testAbortBeforeStep_ == BlobKvStepType::kPublish) [[unlikely]] {
    XLOGF(WARN, "executeWriteGroups: TEST abort before publication (simulated crash)");
    co_return;
  }

  // An abandoned group publishes nothing. A written group's requests stay uncertain until LWW arbitration settles
  // their KeyRecords.
  std::vector<Publication> publication(reqs.size(), Publication::kUncertain);
  std::vector<KeyRecordToPublish> toPublish;
  toPublish.reserve(reqs.size());
  for (const auto &state : states) {
    if (state.stage == WriteGroupStage::kWritten) {
      state.appendKeyRecordsToPublish(keyRecordContext, toPublish);
      continue;
    }
    for (const auto &chunk : state.plan->chunks) {
      for (const auto &entry : chunk.entries) publication[entry.reqIndex] = Publication::kUnpublished;
    }
  }
  for (const size_t index : inlineIndices) {
    toPublish.push_back({.reqIndex = index, .bytes = encodeInlineMetaChunk(reqs[index], keyRecordContext.batchUs)});
  }
  if (!toPublish.empty()) {
    auto published = co_await publishKeyRecords(*keyStore_,
                                                table,
                                                tableConfig,
                                                reqs,
                                                toPublish,
                                                overwrite,
                                                keyRecordContext.batchUs,
                                                userInfo,
                                                deadline,
                                                hints);
    uint64_t publishedBytes = 0;
    for (size_t i = 0; i < toPublish.size(); ++i) {
      // Every outcome is certain: a skip or rejection leaves the value unpublished. An error leaves it uncertain.
      if (!published[i]) continue;
      const auto reqIndex = toPublish[i].reqIndex;
      const bool wrote = lwwWroteRecord(*published[i]);
      publication[reqIndex] = wrote ? Publication::kPublished : Publication::kUnpublished;
      if (wrote) publishedBytes += reqs[reqIndex].size;
    }
    if (!states.empty() || publishedBytes > 0) {
      data_bytes.addSample(publishedBytes, tableMetricTag(table, "put"));
    }
    settlePutResults(toPublish, published, results);
  }

  if (states.empty()) {
    co_return;
  }

  if (testAbortBeforeStep_ == BlobKvStepType::kClose) [[unlikely]] {
    XLOGF(WARN, "executeWriteGroups: TEST abort before closure (unclosed PENDING)");
    co_return;
  }

  co_await closeAllocations(*keyStore_,
                            table,
                            states,
                            publication,
                            config_.allocation_entry_lengths_max_entries(),
                            userInfo,
                            deadline);
}

// ═══════════════════════════════════════════════════════════════════════════════
// Step 4: Write sealed chunks to HDD at their planned lengths (per-chunk granularity)
// ═══════════════════════════════════════════════════════════════════════════════

CoTask<std::vector<Status>> Client::writeHddChunks(Uuid table,
                                                   std::span<const PackedChunk> chunks,
                                                   const flat::UserInfo &userInfo,
                                                   Deadline deadline) {
  std::vector<ChunkStore::WriteOp> ops;
  ops.reserve(chunks.size());
  for (auto &chunk : chunks) {
    // Physical length was decided at plan time and carried through the packed
    // artifact (PhysicalChunkPlan -> PackedChunk.chunkSize). Never re-read config here:
    // each Blob contains data + zero gap + TailRecord footer at its planned tail.
    uint32_t chunkSize = static_cast<uint32_t>(chunk.chunkSize);
    ops.push_back(ChunkStore::WriteOp{.chunkUuid = chunk.chunkUuid,
                                      .buf = chunk.buf,
                                      .dataLen = chunkSize,
                                      .chunkSize = chunkSize,
                                      .result = Status::OK});
  }

  auto batchResult = co_await chunkStore_->batchWrite(table, ops, userInfo, deadline);
  if (batchResult.hasError()) {
    co_return std::vector<Status>(ops.size(), batchResult.error());
  }

  // Return per-op Status directly from the underlying layer
  std::vector<Status> statuses;
  statuses.reserve(ops.size());
  for (auto &op : ops) {
    statuses.push_back(std::move(op.result));
  }

  co_return statuses;
}

// ═══════════════════════════════════════════════════════════════════════════════
// Per-key chain resolution for reads (online expansion support)
// ═══════════════════════════════════════════════════════════════════════════════

std::vector<Result<flat::ChainId>> Client::batchResolveChainIds(Uuid table, std::span<const ReadPartPlan> reads) const {
  size_t n = reads.size();
  std::vector<Result<flat::ChainId>> out(n, makeError(StatusCode::kNotImplemented));

  // Use the latest auto-refreshed snapshot: mgmtd chain table versions are
  // append-only and immutable, so it covers every version a writer could have
  // persisted, including ones added after this Client started. Held for the
  // whole call because groups borrow its chain vectors.
  const auto routing = chunkStore_->mgmtdClient().getRoutingInfo();
  if (!routing || !routing->raw()) {
    std::fill(out.begin(), out.end(), makeError(StorageClientCode::kRoutingError, "HDD routing info not available"));
    return out;
  }

  auto &mapper = chunkStore_->chainMapper();

  // Group reads by (tableId, tableVersion) so we look up each chain table once
  // and batch-hash all chunkIds that belong to it in a single mapToIndices call.
  // In steady state (no expansion in progress), all reads share one group.
  struct ChainTableKey {
    flat::ChainTableId tableId;
    flat::ChainTableVersion tableVer;
    bool operator==(const ChainTableKey &o) const = default;
  };
  struct ChainTableKeyHash {
    size_t operator()(const ChainTableKey &k) const { return folly::hash::hash_combine(k.tableId, k.tableVer); }
  };
  struct Group {
    const std::vector<flat::ChainId> *chains;
    std::vector<size_t> indices;
  };
  folly::F14FastMap<ChainTableKey, Group, ChainTableKeyHash> groups;

  for (size_t i = 0; i < n; i++) {
    ChainTableKey ctKey{reads[i].tableId, reads[i].tableVersion};

    auto it = groups.find(ctKey);
    if (it == groups.end()) {
      // Rejects version 0, which getChainTable would treat as "latest".
      const auto *chainTable =
          ChunkStore::findHistoricalChainTable(routing->raw().get(), ctKey.tableId, ctKey.tableVer);
      if (!chainTable) {
        out[i] = makeError(StorageClientCode::kRoutingError,
                           fmt::format("HDD chain table not found: id={} ver={}", ctKey.tableId, ctKey.tableVer));
        continue;
      }
      it = groups.emplace(ctKey, Group{&chainTable->chains, {}}).first;
    }
    it->second.indices.push_back(i);
  }

  // Batch mapToIndices per group.
  for (auto &[_, grp] : groups) {
    std::vector<ChunkId> groupChunkIds;
    groupChunkIds.reserve(grp.indices.size());
    for (auto idx : grp.indices) {
      groupChunkIds.push_back(reads[idx].dataChunkId);
    }
    std::vector<size_t> hashIndices(grp.indices.size());
    mapper->mapToIndices(table, groupChunkIds, grp.chains->size(), hashIndices);
    for (size_t j = 0; j < grp.indices.size(); j++) {
      out[grp.indices[j]] = (*grp.chains)[hashIndices[j]];
    }
  }

  return out;
}

// ═══════════════════════════════════════════════════════════════════════════════
// executeReadRound — materialize, dispatch, and commit one HDD scratch round
// ═══════════════════════════════════════════════════════════════════════════════

CoTask<void> Client::executeReadRound(Uuid table,
                                      std::span<const ReadPartPlan> readParts,
                                      std::span<const ReadBinPlan> binPlans,
                                      std::vector<net::RDMABuf> bufs,
                                      std::vector<ReadRequestRuntime> &requests,
                                      std::vector<Result<std::optional<GetRsp>>> &results,
                                      Deadline deadline) {
  auto roundResult = ReadRound::create(readParts, binPlans, std::move(bufs), requests, results);
  if (roundResult.hasError()) [[unlikely]] {
    XLOGF(CRITICAL, "failed to materialize BlobKV read round: {}", roundResult.error());
    failBatch(results, roundResult.error());
    co_return;
  }
  auto round = std::move(roundResult.value());
  if (round.empty()) {
    co_return;
  }

  // Execute batch read with RDMA buffers
  auto userInfo = makeUserInfo();
  auto batchResult = co_await chunkStore_->batchReadBuf(table, round.ops(), round.scratchBuffers(), userInfo, deadline);
  if (batchResult.isNotDispatched()) {
    const auto failed = round.failAll(readParts, batchResult.error(), results);
    hdd_read_failed.addSample(failed, statusCodeTag(batchResult.error().code()));
    co_return;
  }

  for (auto code : round.commit(readParts, requests, results)) {
    hdd_read_failed.addSample(1, statusCodeTag(code));
  }

  co_return;
}

// ═══════════════════════════════════════════════════════════════════════════════
// batchGet — read flow
// ═══════════════════════════════════════════════════════════════════════════════

void PreparedBatchGet::setOutputBuffer(size_t index, std::span<uint8_t> output) {
  const uint64_t expectedSize = valueSize(index);
  if (expectedSize == 0) {
    return;
  }
  if (output.size() != expectedSize) {
    readBatch_.requests[index].releaseOutput();
    results_[index] =
        makeError(StatusCode::kInvalidArg,
                  fmt::format("batchGet output buffer holds {} bytes, value has {}", output.size(), expectedSize));
    return;
  }
  readBatch_.requests[index].attachOutput(output);
}

void PreparedBatchGet::failOutputAllocation(size_t index) {
  if (valueSize(index) == 0) {
    return;
  }
  readBatch_.requests[index].releaseOutput();
  results_[index] = makeError(StorageClientCode::kMemoryError, "batchGet value buffer allocation failed");
}

CoTask<std::vector<Result<std::optional<GetRsp>>>> Client::batchGet(Uuid table,
                                                                    std::span<const GetReq> reqs,
                                                                    bool metaOnly,
                                                                    std::optional<uint64_t> timeout_us) {
  return batchGet(table, reqs, metaOnly, timeout_us, tableConfig_);
}

CoTask<std::vector<Result<std::optional<GetRsp>>>> Client::batchGet(Uuid table,
                                                                    std::span<const GetReq> reqs,
                                                                    bool metaOnly,
                                                                    std::optional<uint64_t> timeout_us,
                                                                    const TableConfig &tableConfig) {
  co_return co_await finishBatchGet(co_await prepareBatchGet(table, reqs, metaOnly, timeout_us, tableConfig));
}

CoTask<PreparedBatchGet> Client::prepareBatchGet(Uuid table,
                                                 std::span<const GetReq> reqs,
                                                 bool metaOnly,
                                                 std::optional<uint64_t> timeout_us,
                                                 const TableConfig &tableConfig) {
  return prepareBatchGetImpl(table,
                             reqs,
                             metaOnly ? ReadPayloadMode::kMetadataOnly : ReadPayloadMode::kFullValues,
                             timeout_us,
                             tableConfig);
}

CoTask<PreparedBatchGet> Client::prepareBatchGetImpl(Uuid table,
                                                     std::span<const GetReq> reqs,
                                                     ReadPayloadMode mode,
                                                     std::optional<uint64_t> timeout_us,
                                                     const TableConfig &tableConfig) {
  PreparedBatchGet prepared;
  prepared.tableId_ = table;
  prepared.mode_ = mode;
  prepared.startTime_ = SteadyClock::now();
  prepared.deadline_ = Deadline::fromTimeout(config_.resolveTimeout(timeout_us));

  const auto getTag = tableMetricTag(table, readPayloadModeMetricName(mode));
  num_ops.addSample(1, getTag);
  batch_size.addSample(reqs.size(), getTag);
  num_blobs.addSample(reqs.size(), getTag);

  if (reqs.empty()) {
    co_return prepared;
  }

  // Initialized as not exists, however, all elements should be filled
  // by logics below.
  prepared.results_.resize(reqs.size(), std::optional<GetRsp>(std::nullopt));

  const uint64_t maxCount =
      mode == ReadPayloadMode::kFullValues ? config_.max_batch_get_count() : config_.max_batch_get_meta_count();
  if (rejectInvalidBatch(prepared.results_, table, reqs.size(), maxCount)) {
    co_return prepared;
  }

  auto readBatch = co_await lookupKeyRecords(table,
                                             reqs,
                                             mode,
                                             tableConfig,
                                             config_.max_batch_get_bytes(),
                                             prepared.results_,
                                             prepared.deadline_);
  if (readBatch) {
    if (readBatch->numNotFound > 0) {
      num_not_found.addSample(readBatch->numNotFound, getTag);
    }
    prepared.readBatch_ = std::move(*readBatch);
    if (prepared.hasHddReads()) {
      prepared.tableConfig_ = &tableConfig;
      prepared.reqs_.assign(reqs.begin(), reqs.end());
    }
  }
  co_return prepared;
}

std::optional<std::vector<Result<std::optional<GetRsp>>>> Client::tryCompleteBatchGetLocally(
    PreparedBatchGet *prepared) {
  assert(prepared != nullptr);
  if (prepared->hasHddReads()) {
    return std::nullopt;
  }
  const bool materialized =
      prepared->readBatch_.materializeInlineValues(config_.verify_read_crc(), &prepared->results_);
  const bool recordDataBytes = prepared->mode_ == ReadPayloadMode::kFullValues && materialized;
  return finalizeBatchGet(prepared->tableId_,
                          prepared->mode_,
                          prepared->startTime_,
                          recordDataBytes,
                          std::move(prepared->results_));
}

CoTask<std::vector<Result<std::optional<GetRsp>>>> Client::finishBatchGet(PreparedBatchGet prepared) {
  if (auto local = tryCompleteBatchGetLocally(&prepared); local.has_value()) {
    co_return std::move(*local);
  }
  if (testBeforeGetHddRead_) [[unlikely]] {
    testBeforeGetHddRead_();
  }
  co_await fetchValues(prepared.tableId_, prepared.readBatch_, prepared.results_, prepared.deadline_);
  // A Blob reclaimed after its KeyRecord was read.
  if (auto missing = requestsToReread(prepared.readBatch_, prepared.results_); !missing.empty()) {
    assert(prepared.tableConfig_ != nullptr);
    co_await rereadRequests(prepared.tableId_,
                            prepared.reqs_,
                            missing,
                            prepared.readBatch_,
                            *prepared.tableConfig_,
                            prepared.results_,
                            prepared.deadline_);
  }
  co_return finalizeBatchGet(prepared.tableId_,
                             prepared.mode_,
                             prepared.startTime_,
                             /*recordDataBytes=*/true,
                             std::move(prepared.results_));
}

// ═══════════════════════════════════════════════════════════════════════════════
// lookupKeyRecords / fetchValues / rereadRequests — the steps of batchGet
// ═══════════════════════════════════════════════════════════════════════════════

CoTryTask<ReadBatchRuntime> Client::lookupKeyRecords(Uuid table,
                                                     std::span<const GetReq> reqs,
                                                     ReadPayloadMode mode,
                                                     const TableConfig &tableConfig,
                                                     uint64_t maxLogicalBytes,
                                                     std::vector<Result<std::optional<GetRsp>>> &results,
                                                     Deadline deadline) {
  // Only valid keys reach the SSD; invalid ones already hold their errors.
  auto metaBatch = MetaReadBatch::build(table, reqs, tableConfig.max_key_len(), results);
  std::vector<KeyStore::ReadResult> metaResults;
  if (!metaBatch.empty()) {
    monitor::ScopedLatencyWriter lat(step_latency, tagCache().stepTag(BlobKvStepType::kSsdRead));
    auto read = co_await keyStore_->batchRead(table, metaBatch.chunkIds(), makeUserInfo(), deadline);
    if (read.hasError()) {
      ssd_read_failed.addSample(metaBatch.size(), statusCodeTag(read.error().code()));
      for (size_t j = 0; j < metaBatch.size(); j++) {
        results[metaBatch.requestIndex(j)] = makeError(read.error());
      }
      co_return makeError(std::move(read.error()));
    }
    metaResults = std::move(*read);
  }
  auto prepared = prepareReadBatch(metaBatch, metaResults, table, mode, tableConfig, maxLogicalBytes, results);
  if (prepared.hasError()) {
    failBatch(results, prepared.error());
    co_return makeError(std::move(prepared.error()));
  }
  co_return std::move(*prepared);
}

CoTask<void> Client::readPhysicalParts(Uuid table,
                                       ReadBatchRuntime &batch,
                                       std::vector<Result<std::optional<GetRsp>>> &results,
                                       Deadline deadline) {
  auto &readParts = batch.parts;
  auto &requests = batch.requests;
  // A request that already holds an error keeps it: drop its parts before routing can overwrite the error.
  eraseFailedParts(readParts, results);

  // Resolve routing in place, then remove every physical part belonging to a
  // request that failed routing. This prevents dead slots from reaching bins.
  {
    auto chainIdResults = batchResolveChainIds(table, readParts);
    for (size_t i = 0; i < readParts.size(); ++i) {
      if (chainIdResults[i].hasError()) {
        results[readParts[i].requestIndex] = makeError(std::move(chainIdResults[i].error()));
      } else {
        readParts[i].chainId = *chainIdResults[i];
      }
    }
  }
  eraseFailedParts(readParts, results);
  if (readParts.empty()) {
    co_return;
  }

  sortReadPartsByLocality(readParts);

  std::vector<uint32_t> sortedLengths;
  sortedLengths.reserve(readParts.size());
  for (const auto &part : readParts) {
    sortedLengths.push_back(part.length);
  }
  auto bins = planReadBins(std::span<const uint32_t>(sortedLengths), allocator_->bufSize());

  // Covers the buffered HDD read rounds; a re-read records its own sample.
  monitor::ScopedLatencyWriter lat(step_latency, tagCache().stepTag(BlobKvStepType::kHddRead));
  auto roundResult = co_await runBufferedRounds(
      *allocator_,
      deadline,
      bins.size(),
      [&](size_t cursor, uint32_t round, std::vector<net::RDMABuf> bufs) -> CoTask<DispatchResult> {
        std::span<const ReadBinPlan> roundBins(bins.data() + cursor, bufs.size());
        for (size_t i = 0; i < roundBins.size(); ++i) {
          batch_buf_rounds.addSample(round);
        }
        co_await executeReadRound(table, readParts, roundBins, std::move(bufs), requests, results, deadline);
        co_return DispatchResult::resolved();
      });
  XLOGF_IF(FATAL, roundResult.notDispatchedError.has_value(), "batchGet round cannot be not-dispatched");

  // Preserve the first physical error for multipart requests. A later part that
  // never obtained a buffer must not overwrite an earlier HDD/routing error.
  for (size_t b = roundResult.resolvedPrefix; b < bins.size(); ++b) {
    for (const auto &slot : bins[b].slots) {
      const size_t requestIndex = readParts[slot.readIndex].requestIndex;
      if (results[requestIndex].hasError()) {
        continue;
      }
      results[requestIndex] = makeError(deadlineExceeded("batchGet buffer allocation"));
    }
  }
  const size_t numTimedOut = bins.size() - roundResult.resolvedPrefix;
  if (numTimedOut > 0) {
    batch_buf_exhausted.addSample(numTimedOut);
  }
}

CoTask<void> Client::fetchValues(Uuid table,
                                 ReadBatchRuntime &batch,
                                 std::vector<Result<std::optional<GetRsp>>> &results,
                                 Deadline deadline) {
  batch.materializeInlineValues(config_.verify_read_crc(), &results);
  if (!batch.parts.empty()) {
    co_await readPhysicalParts(table, batch, results, deadline);
  }

  auto &requests = batch.requests;
  for (size_t i = 0; i < requests.size(); ++i) {
    auto &request = requests[i];
    if (request.meta.locations.empty()) {
      continue;
    }
    if (!results[i].hasError() && config_.verify_read_crc()) {
      const auto actual = request.computeCombinedCrc32c();
      if (actual != request.meta.crc32) {
        results[i] = makeError(StatusCode::kDataCorruption,
                               fmt::format("BlobKV logical value CRC32C mismatch: actual={:08x}, expected={:08x}",
                                           actual,
                                           request.meta.crc32));
      }
    }
    if (results[i].hasError()) {
      request.releaseOutput();  // A failed value holds no memory, e.g. while a re-read reads its replacement.
      continue;
    }
    results[i] = std::optional<GetRsp>(std::move(request).intoResponse());
  }
}

// Re-read the KeyRecords of `indices` once and compare revisions with the first read.
CoTask<void> Client::rereadRequests(Uuid table,
                                    std::span<const GetReq> reqs,
                                    std::span<const size_t> indices,
                                    const ReadBatchRuntime &first,
                                    const TableConfig &tableConfig,
                                    std::vector<Result<std::optional<GetRsp>>> &results,
                                    Deadline deadline) {
  std::vector<GetReq> rereadReqs;
  rereadReqs.reserve(indices.size());
  for (const auto i : indices) {
    rereadReqs.push_back(reqs[i]);
  }

  // New values share the GET's byte limit with the values already read. A re-read that fails or does not fit as a
  // whole decides nothing: each request keeps its missing-Blob error.
  const uint64_t maxBytes = config_.max_batch_get_bytes(), returnedBytes = returnedValueBytes(results);
  std::vector<Result<std::optional<GetRsp>>> reread(indices.size(), std::optional<GetRsp>(std::nullopt));
  auto plan = co_await lookupKeyRecords(table,
                                        rereadReqs,
                                        ReadPayloadMode::kFullValues,
                                        tableConfig,
                                        maxBytes > returnedBytes ? maxBytes - returnedBytes : 0,
                                        reread,
                                        deadline);
  if (!plan) {
    co_return;
  }
  const auto getTag = tableMetricTag(table, "get");
  if (plan->numNotFound > 0) {
    num_not_found.addSample(plan->numNotFound, getTag);
  }

  size_t changed = 0, tombstones = 0, unchanged = 0;
  for (size_t k = 0; k < indices.size(); ++k) {
    const auto &before = first.requests[indices[k]];
    const auto &after = plan->requests[k];
    if (reread[k].hasError()) {
      reread[k] = results[indices[k]];  // This key's re-read failed: keep its missing-Blob error.
    } else if (!after.meta.locations.empty() && after.etag == before.etag) {
      ++unchanged;  // The current KeyRecord still points at the missing data.
      reread[k] = makeError(StatusCode::kDataCorruption, "BlobKV KeyRecord references a missing Blob");
    } else if (reread[k]->has_value() || after.hasPendingValue()) {
      ++changed;  // A new value: answered already (zero length) or materialized/read below.
    } else {
      ++tombstones;  // A tombstone or removed record: the key no longer exists.
    }
  }
  const std::pair<std::string_view, size_t> outcomes[] = {{"changed", changed},
                                                          {"tombstone", tombstones},
                                                          {"unchanged", unchanged}};
  for (const auto &[outcome, n] : outcomes) {
    if (n) {
      get_reread.addSample(n, getTag.newTagSet(monitor::TagKey::kIo, std::string(outcome)));
    }
  }
  // Read the new values once (fetchValues skips requests holding an error). A Blob missing again keeps its error.
  co_await fetchValues(table, *plan, reread, deadline);
  for (size_t k = 0; k < indices.size(); ++k) {
    results[indices[k]] = std::move(reread[k]);
  }
}

// ═══════════════════════════════════════════════════════════════════════════════
// batchDelete — timestamp LWW tombstone publication.
// HDD data remains for reference-based reclamation; the tombstone prevents
// older foreground PUTs from resurrecting the key.
// ═══════════════════════════════════════════════════════════════════════════════

CoTask<std::vector<Result<DeleteRsp>>> Client::batchDelete(Uuid table,
                                                           std::span<const DeleteReq> reqs,
                                                           std::optional<uint64_t> timeout_us) {
  return batchDelete(table, reqs, timeout_us, tableConfig_);
}

CoTask<std::vector<Result<DeleteRsp>>> Client::batchDelete(Uuid table,
                                                           std::span<const DeleteReq> reqs,
                                                           std::optional<uint64_t> timeout_us,
                                                           const TableConfig &tableConfig) {
  auto &tc = tagCache();
  const auto delTag = tableMetricTag(table, "delete");
  monitor::ScopedLatencyWriter latTotal(overall_latency, delTag);
  num_ops.addSample(1, delTag);
  batch_size.addSample(reqs.size(), delTag);
  num_blobs.addSample(reqs.size(), delTag);

  auto deadline = Deadline::fromTimeout(config_.resolveTimeout(timeout_us));

  if (reqs.empty()) {
    co_return std::vector<Result<DeleteRsp>>{};
  }

  std::vector<Result<DeleteRsp>> results(reqs.size(), DeleteRsp{});
  auto userInfo = makeUserInfo();

  if (rejectInvalidBatch(results, table, reqs.size(), std::nullopt)) {
    countFailedBlobs(results, delTag);
    co_return results;
  }

  const uint64_t deleteTimestampUs = UtcTime(UtcClock::now()).toMicroseconds();
  KeyRecord tombstone;
  tombstone.tombstone = true;
  tombstone.createTimestampUs = deleteTimestampUs;
  auto serialized = serde::serialize(tombstone);

  std::vector<LWWWriteEntry> entries;
  std::vector<size_t> entryToReq;
  entries.reserve(reqs.size());
  entryToReq.reserve(reqs.size());
  const uint32_t maxKeyLen = tableConfig.max_key_len();
  for (size_t i = 0; i < reqs.size(); i++) {
    if (auto v = validateKey(reqs[i].key, maxKeyLen); v.hasError()) [[unlikely]] {
      results[i] = makeError(std::move(v.error()));
      continue;
    }
    entries.push_back(LWWWriteEntry{
        .chunkId = makeMetaChunkId(table, reqs[i].key),
        .data = std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(serialized.data()), serialized.size()),
        .timestampUs = deleteTimestampUs,
    });
    entryToReq.push_back(i);
  }

  RemoveRefHints hints;
  {
    monitor::ScopedLatencyWriter lat(step_latency, tc.stepTag(BlobKvStepType::kDelete));
    auto deleted = co_await executeLWWProtocol(*keyStore_,
                                               table,
                                               tableConfig,
                                               entries,
                                               LWWWritePolicy::kDelete,
                                               userInfo,
                                               deadline,
                                               hints);
    for (size_t j = 0; j < entries.size(); ++j) {
      auto status = deleted[j] ? lwwStatus(*deleted[j]) : std::move(deleted[j].error());
      if (!status.isOK()) {
        results[entryToReq[j]] = makeError(std::move(status));
      } else {
        const bool found = *deleted[j] == LWWOutcome::kOverwrittenValue;
        (found ? num_deleted : num_delete_not_found).addSample(1, delTag);
        results[entryToReq[j]] = DeleteRsp{.found = found};
      }
    }
  }

  co_await writeRemoveRefHints(*keyStore_, table, std::move(hints.records), userInfo, deadline);

  // Count failed blobs
  countFailedBlobs(results, delTag);

  co_return results;
}

}  // namespace hf3fs::blob_kv
