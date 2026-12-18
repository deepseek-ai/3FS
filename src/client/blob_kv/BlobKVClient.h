#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "client/blob_kv/BlobKVConfig.h"
#include "client/blob_kv/BlobKVTypes.h"
#include "client/blob_kv/BlobReader.h"
#include "client/blob_kv/BlobWriter.h"
#include "client/blob_kv/BufferRounds.h"
#include "client/blob_kv/CandidateMaintenance.h"
#include "client/blob_kv/ChunkBufAllocator.h"
#include "client/blob_kv/ChunkStore.h"
#include "client/blob_kv/Compaction.h"
#include "client/blob_kv/Deadline.h"
#include "client/blob_kv/KeyStore.h"
#include "client/blob_kv/LWW.h"
#include "client/blob_kv/Metrics.h"
#include "client/blob_kv/PackEngine.h"
#include "client/blob_kv/ReadBinPacker.h"
#include "client/blob_kv/ReadPlanner.h"
#include "client/blob_kv/TableStats.h"
#include "client/mgmtd/ICommonMgmtdClient.h"
#include "client/storage/StorageClient.h"
#include "common/app/ClientId.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "fbs/core/user/User.h"
#include "fbs/mgmtd/RoutingInfo.h"

namespace hf3fs::blob_kv {

using hf3fs::storage::client::StorageClient;

// In-memory progress for bounded-step physical table cleanup: HDD blobs -> SSD records -> empty verification.
struct TableCleanup {
  enum class Phase { kRemoveHdd, kRemoveSsd, kVerifyEmpty, kDone };
  enum class Kind { kHdd, kPending, kMeta, kCandidate };

  struct Range {
    flat::ChainId chain{};
    Kind kind = Kind::kHdd;
    ChainScanCursor cursor{};
  };

  Uuid table{};
  Phase phase = Phase::kRemoveHdd;
  std::vector<Range> ranges{};
  uint64_t hddBlobsRemoved = 0;
  uint64_t ssdChunksRemoved = 0;
  uint64_t remainingHddBlobs = 0;
  uint64_t remainingSsdChunks = 0;

  bool hasReadyRange() const {
    return ranges.empty() ||
           std::any_of(ranges.begin(), ranges.end(), [](const auto &range) { return range.cursor.ready(); });
  }
};

// ============================================================================
// PreparedBatchGet — state between Client::prepareBatchGet (SSD KeyRecord
// lookup) and Client::finishBatchGet (HDD read).
//
// Between the two calls the caller may attach a destination buffer to each
// value with setOutputBuffer(); values left unattached are read into
// GetRsp::data.
// ============================================================================

class PreparedBatchGet {
 public:
  [[nodiscard]] size_t size() const noexcept { return results_.size(); }
  [[nodiscard]] bool hasHddReads() const noexcept {
    return mode_ == ReadPayloadMode::kFullValues && !readBatch_.parts.empty();
  }

  /// Logical size of the value `finishBatchGet` will read for `index`; 0 when nothing will be read (missing, empty,
  /// failed or meta-only).
  [[nodiscard]] uint64_t valueSize(size_t index) const noexcept {
    if (mode_ == ReadPayloadMode::kMetadataOnly || index >= readBatch_.requests.size() ||
        !readBatch_.requests[index].hasPendingValue() || results_[index].hasError()) {
      return 0;
    }
    return readBatch_.requests[index].logicalSize;
  }

  /// Read the value for `index` into `output`, which must hold exactly `valueSize(index)` bytes and stay valid until
  /// `finishBatchGet` returns; a size mismatch fails the item with `kInvalidArg`. The value then reports
  /// `GetRsp::readIntoOutputBuffer`, unless a missing-Blob re-read replaces it. No-op when `valueSize(index) == 0`.
  void setOutputBuffer(size_t index, std::span<uint8_t> output);

  /// Fail the item for `index` with `kMemoryError` because the caller could not allocate its buffer.
  void failOutputAllocation(size_t index);

 private:
  friend class Client;

  Uuid tableId_{};
  const TableConfig *tableConfig_ = nullptr;  // Set with `reqs_` only when HDD reads may need a re-read.
  std::vector<GetReq> reqs_;
  ReadBatchRuntime readBatch_;
  std::vector<Result<std::optional<GetRsp>>> results_;
  Deadline deadline_{Deadline::infinite()};
  SteadyClock::time_point startTime_{};
  ReadPayloadMode mode_ = ReadPayloadMode::kFullValues;
};

// ============================================================================
// Client — orchestration layer over KeyStore (SSD cluster) + ChunkStore (HDD cluster).
//
// KeyStore and ChunkStore operate on SEPARATE storage clusters, each with its
// own mgmtd client and storage client configuration.
//
// Concurrency: batchPut/batchGet/batchDelete are coroutines that run on the
// Executor passed to start(). Internal I/O is dispatched by the underlying
// StorageClientTxn (SSD) and StorageClientBlobImpl (HDD) thread pools.
// ============================================================================

class Client {
 public:
  /// Each store has its own storage-request identity. The owner must keep the
  /// matching mgmtd client session active in that store's backing cluster.
  /// SSD and HDD are separate stores — each needs its own config + mgmtdClient.
  /// All configs must outlive the client; hot updates use the same config objects.
  Client(const ClientId &keyClientId,
         const ClientId &chunkClientId,
         const TableConfig &tableConfig,
         const ClientConfig &config,
         const StorageClient::Config &keyStoreConfig,
         hf3fs::client::ICommonMgmtdClient &keyMgmtdClient,
         const StorageClient::Config &chunkStoreConfig,
         hf3fs::client::ICommonMgmtdClient &chunkMgmtdClient);
  ~Client();

  Result<Void> start(folly::Executor::KeepAlive<> executor);
  void stop();

  /// Identity attached to every storage request: the process uid/gid. Storage
  /// client metrics tag `uid` from it, so it must not be left as 0.
  static flat::UserInfo makeUserInfo();

  // Catalog shares the started SSD client and its route; no separate session.
  KeyStore &keyStore() { return *keyStore_; }
  // HDD inventory cursors follow ChunkStore::allVersionChains.
  ChunkStore &chunkStore() { return *chunkStore_; }

  /// Publish each complete value through timestamp LWW. overwrite=true replaces
  /// older records; false rejects live values but can replace an older tombstone.
  /// Equal timestamps preserve the existing record. No cross-key atomicity or
  /// ordering is promised. Repeated keys within one PUT batch use only the last occurrence.
  /// Returns per-request results. A positive timeout_us
  /// bounds external IO and resource waits; 0/nullopt use default_timeout_us.
  /// The effective timeout is capped by max_timeout_us.
  CoTask<std::vector<Result<PutRsp>>> batchPut(Uuid table,
                                               std::span<const PutReq> reqs,
                                               bool overwrite,
                                               std::optional<uint64_t> timeout_us);

  /// Read a batch of blobs. Returns per-request results (nullopt = NOT_FOUND).
  /// timeout_us has the same semantics as batchPut.
  CoTask<std::vector<Result<std::optional<GetRsp>>>> batchGet(Uuid table,
                                                              std::span<const GetReq> reqs,
                                                              bool metaOnly,
                                                              std::optional<uint64_t> timeout_us);

  // Named tables retain Footer, value, key-length, and inline limits and may predate the runtime's HDD
  // version. Validate once before use; keep config immutable and alive through calls.
  Result<Void> validateTableConfig(const TableConfig &config) const;
  CoTask<std::vector<Result<PutRsp>>> batchPut(Uuid table,
                                               std::span<const PutReq> reqs,
                                               bool overwrite,
                                               std::optional<uint64_t> timeout_us,
                                               const TableConfig &tableConfig);
  CoTask<std::vector<Result<std::optional<GetRsp>>>> batchGet(Uuid table,
                                                              std::span<const GetReq> reqs,
                                                              bool metaOnly,
                                                              std::optional<uint64_t> timeout_us,
                                                              const TableConfig &tableConfig);
  /// `batchGet` in two steps, so the caller can allocate value buffers between them on its own thread.
  /// `prepareBatchGet` looks up the KeyRecords on SSD; `tableConfig` must outlive `finishBatchGet`.
  CoTask<PreparedBatchGet> prepareBatchGet(Uuid table,
                                           std::span<const GetReq> reqs,
                                           bool metaOnly,
                                           std::optional<uint64_t> timeout_us,
                                           const TableConfig &tableConfig);
  /// Read the values from HDD into the attached buffers (`GetRsp::readIntoOutputBuffer`), or into `GetRsp::data` for
  /// unattached and re-read values.
  CoTask<std::vector<Result<std::optional<GetRsp>>>> finishBatchGet(PreparedBatchGet prepared);
  /// Complete a prepared batch locally on the caller's thread when no HDD I/O is required (materializes any
  /// SSD-inline values and records completion metrics). Returns `std::nullopt` without modifying `*prepared` when
  /// HDD reads remain, so the caller should fall back to `finishBatchGet`.
  std::optional<std::vector<Result<std::optional<GetRsp>>>> tryCompleteBatchGetLocally(PreparedBatchGet *prepared);

  /// [Experimental] Open a key for sequential or positional range reading without allocating a full-value buffer.
  /// Returns `std::nullopt` when the key does not exist (or holds a tombstone).
  CoTryTask<std::optional<BlobReader>> openBlob(Uuid table,
                                                std::string_view key,
                                                std::optional<uint64_t> timeout_us,
                                                const TableConfig &tableConfig);

  /// [Experimental] Open a key of known `totalSize` for forward-only sequential writing without buffering the full
  /// value in memory. Streams HDD chunks during `BlobWriter::write` and publishes SSD metadata on `BlobWriter::commit`.
  CoTryTask<BlobWriter> openWrite(Uuid table,
                                  std::string_view key,
                                  uint64_t totalSize,
                                  const BlobWriteOptions &options,
                                  std::optional<uint64_t> timeout_us,
                                  const TableConfig &tableConfig);

  /// Publish timestamped tombstones through LWW. HDD data is left for reclamation.
  /// found reports whether a live value was replaced; a newer value rejects deletion.
  /// timeout_us has the same semantics as batchPut.
  CoTask<std::vector<Result<DeleteRsp>>> batchDelete(Uuid table,
                                                     std::span<const DeleteReq> reqs,
                                                     std::optional<uint64_t> timeout_us);
  CoTask<std::vector<Result<DeleteRsp>>> batchDelete(Uuid table,
                                                     std::span<const DeleteReq> reqs,
                                                     std::optional<uint64_t> timeout_us,
                                                     const TableConfig &tableConfig);

  struct CleanupOptions {
    enum class Scope { kAll, kHdd, kSsd };

    bool execute = false;
    Scope scope = Scope::kAll;
    uint32_t pageSize = 4096;
    uint32_t chainConcurrency = 1;
    bool confirmHddComplete = false;
    std::optional<uint64_t> timeoutUs{};
    std::string progressFile{};

    Result<Void> validate() const;
  };

  struct CleanupResult {
    uint64_t hddBlobsScanned = 0;
    uint64_t hddBlobsRemoved = 0;
    uint64_t ssdMetaChunks = 0;
    uint64_t ssdPendingChunks = 0;
    uint64_t ssdCandidateChunks = 0;
    uint64_t ssdChunksRemoved = 0;
  };

  /// Scan one table's complete HDD and SSD footprint, on every version of the runtime's HDD chain table. Dry-run is the
  /// default.
  /// Execute mode removes HDD blobs first and only then removes SSD records.
  /// The table must be quiesced for the full operation.
  CoTryTask<CleanupResult> cleanupTable(Uuid table, const CleanupOptions &options);

  // Runs one bounded slice (`options.pagesPerChain > 0`) of physical cleanup for a purged table across all versions of
  // `config.chunk_chain_table_id()` and all SSD key chains: removes HDD blobs first, then SSD Pending/Meta/Candidate
  // records, then verifies zero records remain (`progress.remainingHddBlobs` / `progress.remainingSsdChunks`). Returns
  // true once verification completes.
  CoTryTask<bool> cleanupTable(Uuid table,
                               const TableConfig &config,
                               TableScanOptions options,
                               const std::atomic<bool> &stopRequested,
                               TableCleanup &progress);

  // Read-only, bounded page/chain scan. Stop admitting IO when requested and
  // drain dispatched IO before returning. Any error discards the partial totals.
  CoTryTask<TableStats> scanTableStats(Uuid table,
                                       const TableConfig &config,
                                       TableScanOptions options,
                                       const std::atomic<bool> &stopRequested);

  // A slice returns no snapshot until every range has completed successfully.
  CoTryTask<std::optional<TableStats>> scanTableStats(Uuid table,
                                                      const TableConfig &config,
                                                      TableScanOptions options,
                                                      const std::atomic<bool> &stopRequested,
                                                      TableStatsScan &progress);

  // Both maintenance entry points add the stats journal changes of their pass (Pendings removed, Blobs reclaimed) to
  // `statsDelta`, also when the pass fails: the records behind them are gone. They merge nothing; merging into the
  // table's statistics (TableCatalog::mergeStats) is the caller's.
  CoTryTask<maintenance::CandidatePassResult> maintainCandidates(Uuid table,
                                                                 const TableConfig &config,
                                                                 const maintenance::CandidatePassOptions &options,
                                                                 const std::atomic<bool> &stopRequested,
                                                                 std::span<ChainScanCursor> cursors,
                                                                 TableStatsDelta &statsDelta);

  // Reclaims a batch of specific Candidate IDs directly (without scanning KeyStore chains).
  CoTryTask<maintenance::CandidatePassResult> reclaimCandidates(Uuid table,
                                                                const TableConfig &config,
                                                                std::span<const ChunkId> candidateIds,
                                                                const maintenance::CandidatePassOptions &options,
                                                                const std::atomic<bool> &stopRequested,
                                                                TableStatsDelta &statsDelta);

  // Relocate single-part values with their original ETags and LWW timestamps.
  // Physical deletion is opt-in and requires a fresh reference check after the reader grace period.
  CoTryTask<maintenance::CompactionResult> compactTable(Uuid table,
                                                        const TableConfig &config,
                                                        const maintenance::CompactionOptions &options,
                                                        const std::atomic<bool> &stopRequested,
                                                        std::span<ChainScanCursor> cursors,
                                                        TableStatsDelta &statsDelta);

  /// TEST ONLY: simulate a client crash inside batchPut by returning early
  /// right before the given pipeline step, leaving authentic on-disk residue
  /// for tests/blob_kv_e2e/TestBlobKvPendingMaintenance.cc:
  ///   kHddWrite → PENDING only, kPublish → PENDING + HDD chunk,
  ///   kClose → fully published, unclosed PENDING.
  /// Aborted requests keep their kNotImplemented placeholder (never acked), except
  /// kClose which returns success — matching production semantics where
  /// closure is best-effort after the user-visible result is final.
  /// Not thread-safe: set/clear only while no batchPut is in flight.
  void TEST_setAbortBeforeStep(std::optional<BlobKvStepType> step) { testAbortBeforeStep_ = step; }

  /// TEST ONLY: runs inside batchGet after its KeyRecords are read and before its first HDD read, never before
  /// the re-read pass. Lets tests replace a value and delete its old Blob in between.
  /// Not thread-safe: set/clear only while no batchGet is in flight.
  void TEST_setBeforeGetHddRead(std::function<void()> hook) { testBeforeGetHddRead_ = std::move(hook); }

 private:
  friend class BlobReader;
  friend class BlobWriter;

  /// Execute packed and multipart groups plus SSD-only (empty/inline) values through one publication pipeline:
  /// PENDING → physical chunk rounds → unified KeyRecord publication → closure.
  CoTask<void> executeWriteGroups(Uuid table,
                                  std::span<const PutReq> reqs,
                                  std::span<const WriteGroupPlan> groups,
                                  std::span<const size_t> inlineIndices,
                                  bool overwrite,
                                  std::vector<Result<PutRsp>> &results,
                                  UtcTime batchTimestamp,
                                  Deadline deadline,
                                  RemoveRefHints &hints,
                                  const TableConfig &tableConfig);

  /// Materialize one set of bins into registered scratch, dispatch it, and
  /// commit successful ranges into the cross-round request outputs. All
  /// covered bins reach terminal results, so the caller advances its cursor.
  CoTask<void> executeReadRound(Uuid table,
                                std::span<const ReadPartPlan> readParts,
                                std::span<const ReadBinPlan> binPlans,
                                std::vector<net::RDMABuf> bufs,
                                std::vector<ReadRequestRuntime> &requests,
                                std::vector<Result<std::optional<GetRsp>>> &results,
                                Deadline deadline);

  /// Internal preparation entry shared by `prepareBatchGet` and `openBlob`.
  CoTask<PreparedBatchGet> prepareBatchGetImpl(Uuid table,
                                               std::span<const GetReq> reqs,
                                               ReadPayloadMode mode,
                                               std::optional<uint64_t> timeout_us,
                                               const TableConfig &tableConfig);

  /// GET step 1: look up the KeyRecords of reqs on SSD and plan their physical reads, within maxLogicalBytes.
  /// Per-request errors go to results; a batch-wide failure is also written to every affected result and returned.
  CoTryTask<ReadBatchRuntime> lookupKeyRecords(Uuid table,
                                               std::span<const GetReq> reqs,
                                               ReadPayloadMode mode,
                                               const TableConfig &tableConfig,
                                               uint64_t maxLogicalBytes,
                                               std::vector<Result<std::optional<GetRsp>>> &results,
                                               Deadline deadline);

  /// Route, bin, and read every physical part of `batch` from HDD into each request's `output` span.
  CoTask<void> readPhysicalParts(Uuid table,
                                 ReadBatchRuntime &batch,
                                 std::vector<Result<std::optional<GetRsp>>> &results,
                                 Deadline deadline);

  /// GET step 2: read physical parts from HDD, then verify whole-value CRC32C and assemble `GetRsp` into `results`.
  /// Requests that already hold an error are skipped; failed values free their buffers.
  CoTask<void> fetchValues(Uuid table,
                           ReadBatchRuntime &batch,
                           std::vector<Result<std::optional<GetRsp>>> &results,
                           Deadline deadline);

  /// GET step 3, for requestsToReread: look up their KeyRecords again and compare with `first`. Unchanged
  /// revision: kDataCorruption, the current record points at missing data. Tombstone or removed record: not found.
  /// Otherwise the new value is fetched once, within the GET's byte limit less the values already returned.
  /// Whatever the re-read cannot decide keeps its missing-Blob error.
  CoTask<void> rereadRequests(Uuid table,
                              std::span<const GetReq> reqs,
                              std::span<const size_t> indices,
                              const ReadBatchRuntime &first,
                              const TableConfig &tableConfig,
                              std::vector<Result<std::optional<GetRsp>>> &results,
                              Deadline deadline);

  /// Step 4: Write sealed chunks to HDD at their planned lengths.
  CoTask<std::vector<Status>> writeHddChunks(Uuid table,
                                             std::span<const PackedChunk> chunks,
                                             const flat::UserInfo &userInfo,
                                             Deadline deadline);

  /// Batch-resolve HDD chain IDs from per-key chain table metadata, using the
  /// latest routing snapshot so versions added after start() stay readable.
  ///
  /// Returns one Result<flat::ChainId> per read:
  ///   - Ok:    Resolved chain ID. Caller passes it as ReadOpBuf.chainId to ChunkStore.
  ///   - Error: Chain table not found in routing info. Caller should fail the read.
  std::vector<Result<flat::ChainId>> batchResolveChainIds(Uuid table, std::span<const ReadPartPlan> reads) const;

  // Both configs are borrowed and must outlive this Client.
  const TableConfig &tableConfig_;
  const ClientConfig &config_;
  const bool storeClientIdsDistinct_;
  std::shared_ptr<ChunkBufAllocator> allocator_;

  // SSD cluster: key-level ops (metadata, pending records).
  std::unique_ptr<KeyStore> keyStore_;
  // HDD cluster: chunk-level ops on packed data blobs.
  std::unique_ptr<ChunkStore> chunkStore_;

  // TEST ONLY — see TEST_setAbortBeforeStep.
  std::optional<BlobKvStepType> testAbortBeforeStep_;
  // TEST ONLY — see TEST_setBeforeGetHddRead.
  std::function<void()> testBeforeGetHddRead_;
};

}  // namespace hf3fs::blob_kv
