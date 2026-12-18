#include <folly/container/Enumerate.h>
#include <folly/logging/xlog.h>
#include <map>
#include <set>
#include <string_view>
#include <vector>

#include "client/kvcache/KvCacheBlobMeta.h"
#include "client/kvcache/KvCacheClient.h"
#include "client/kvcache/KvCacheKey.h"
#include "client/kvcache/Metrics.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "fbs/storage/Common.h"

namespace hf3fs::kvcache {

// ============================================================================
// removeECFragmentsForImplicitGroup — remove EC fragments by ecEtag
// ============================================================================

CoTryTask<bool> KvCacheClient::removeECFragmentsForImplicitGroup(KvExecutionContextWrapper &context,
                                                                 flat::ChainId crChainId,
                                                                 const ChunkId &blobId,
                                                                 const ETag &ecEtag,
                                                                 const ETag &ownGcEtag,
                                                                 const KvBlobKey &blobKey) {
  // Implicit path: synthesize the group from the live CrEcMapping, then resolve chains from it.
  // ecOffsetSeed defaults to 0 → ecOffset=0; removal is by ecEtag across all k+m chains, so rotation is irrelevant.
  auto g = buildImplicitEcGroup(crChainId);
  CO_RETURN_ON_ERROR(g);
  auto chains = resolveEcGroupChains(*g);
  CO_RETURN_ON_ERROR(chains);
  co_return co_await removeFragmentsOnChains(context, crChainId, blobId, *chains, ecEtag, ownGcEtag, blobKey);
}

CoTryTask<bool> KvCacheClient::removeECFragmentsForGroup(KvExecutionContextWrapper &context,
                                                         flat::ChainId crChainId,
                                                         const ChunkId &blobId,
                                                         const KvCacheEcGroup &gcGroup,
                                                         const ETag &ownGcEtag,
                                                         const KvBlobKey &blobKey) {
  // Explicit group: chains come from the group's own chain table.
  auto chains = resolveEcGroupChains(gcGroup);
  CO_RETURN_ON_ERROR(chains);
  co_return co_await removeFragmentsOnChains(context, crChainId, blobId, *chains, gcGroup.etag, ownGcEtag, blobKey);
}

CoTryTask<bool> KvCacheClient::removeFragmentsOnChains(KvExecutionContextWrapper &context,
                                                       flat::ChainId crChainId,
                                                       const ChunkId &blobId,
                                                       const ECChainsView &chains,
                                                       const ETag &ecEtag,
                                                       const ETag &ownGcEtag,
                                                       const KvBlobKey &blobKey) {
  XLOGF_IF(FATAL, !isKvBlobId(blobId), "BUG: not a kv blob id");

  num_gc_started.addSample(1);

  // Round 1: CAS-delete all fragments with ecEtag
  auto ecChunkId = getKvChunkId(blobId, KvECFragmentChunk);
  std::vector<UpdateOp> removes;
  removes.reserve(chains.size());
  for (size_t i = 0; i < chains.size(); i++) {
    removes.push_back(context.createRemoveUpdate(chains[i], ecChunkId, ecEtag));
  }

  co_await context.batchUpdate({removes.begin(), removes.end()}, true, context.ioTagCache.gc_removeFrags);

  // Analyze failures: collect ETagMismatch fragments for retry
  bool hasRetryable = false;
  struct FragmentRemoveState {
    ETag actualEtag;
    bool needsRetry = false;
  };
  std::vector<FragmentRemoveState> states(chains.size());

  int64_t numFragRemoveOk = 0;
  for (size_t idx = 0; idx < chains.size(); idx++) {
    auto ecChain = chains[idx];
    auto status = removes[idx].status();
    if (status || status.code() == StorageClientCode::kUpdateChunkNotFound ||
        status.code() == StorageClientCode::kChunkNotFound) {
      numFragRemoveOk++;
      continue;
    }
    if (status.code() == StorageClientCode::kChunkETagMismatch && !removes[idx].result.etag.empty()) {
      // ETag mismatch — fragment has a different etag than expected. Either a prior writeEC
      // tolerated failures leaving a stale fragment, or (with overlapping chains) this slot now
      // holds a newer committed version's fragment. Decide in round 2 via a Meta-reference check.
      XLOGF(WARN,
            "EC fragment {}@{} etag mismatch (expected={}, actual={}), checking meta to decide",
            idx,
            ecChain,
            ecEtag,
            removes[idx].result.etag);
      states[idx].actualEtag = removes[idx].result.etag;
      states[idx].needsRetry = true;
      hasRetryable = true;
      continue;
    }
    XLOGF(ERR, "Failed to remove kvcache blob {} EC fragment {}@{}, error {}", blobId, idx, ecChain, status);
    num_gc_frag_remove_failed.addSample(1);
    co_return makeError(status);
  }

  if (numFragRemoveOk > 0) {
    num_gc_frag_remove_ok.addSample(numFragRemoveOk);
  }

  if (!hasRetryable) {
    co_return true;
  }

  // Count how many fragments need retry
  {
    uint32_t retryCount = 0;
    for (const auto &s : states) {
      if (s.needsRetry) retryCount++;
    }
    num_gc_frag_etag_retry.addSample(retryCount);
  }

  // Before force-deleting mismatched fragments, read GcChunk (ownership) + MetaChunk (live version)
  // in one batch. The reference check is the key safety guarantee under chain overlap: a fragment
  // whose actual etag matches something still in use must NOT be deleted. etags are globally unique
  // and monotonic, so a fragment whose etag matches none of the protected etags is provably stale.
  // Two sources of protected etags:
  //   - the current committed (LIVE) version: MetaChunk.etag plus each per-blob ec_groups entry's own
  //     etag (a live fragment carries its group's etag, which need not equal MetaChunk.etag), shared
  //     via an overlapping chain with a newer committed version;
  //   - any in-progress writer's etag recorded in the GcChunk (pendingGroups, or an implicit write
  //     not yet started). Deleting such a fragment would corrupt an active write. In practice the GC
  //     owner does not race its own in-progress writes, but guarding against it is essentially free
  //     since the GcChunk is already read here for the ownership check.
  std::set<ETag> protectedEtags;
  {
    auto crResult = co_await readCR(context,
                                    crChainId,
                                    blobId,
                                    blobKey,
                                    kReadMeta | kReadGc,
                                    {},
                                    ReadFlags{},
                                    &context.ioTagCache.gc_ownershipCheck);
    CO_RETURN_ON_ERROR(crResult);

    // Ownership check: GcChunk must still be ours (gcEtag unchanged), else give up.
    if (!crResult->gcInfo) {
      XLOGF(WARN, "Blob {}@{} GcChunk not found during fragment removal retry, giving up", blobId, crChainId);
      co_return false;
    }
    auto &gcResult = *crResult->gcInfo;
    if (gcResult.gcEtag != ownGcEtag) {
      XLOGF(WARN,
            "Blob {}@{} GcChunk preempted during fragment removal retry (own gcEtag={}, current={})",
            blobId,
            crChainId,
            ownGcEtag,
            gcResult.gcEtag);
      co_return false;
    }
    // In-progress writers: their fragments must survive force-delete even though they are not the
    // committed version yet. A per-blob write records its group under pendingGroups; an implicit
    // write that has not yet started (!implicitStarted) is still being written.
    for (const auto &g : gcResult.pendingGroups) {
      if (!g.etag.empty()) protectedEtags.insert(g.etag);
    }
    if (gcResult.implicitWriteInProgress()) {
      protectedEtags.insert(gcResult.implicitEtag);
    }

    // Live version: protect the current committed version's fragment etags. For an implicit blob the
    // fragments carry MetaChunk.etag; for a per-blob blob each ec_groups entry carries its OWN etag
    // (falling back to MetaChunk.etag when empty — mirror KvCacheBlobMeta::toGcEcGroups), and a live
    // fragment is written with its group's etag, which need not equal MetaChunk.etag. So protect
    // MetaChunk.etag plus every non-empty per-group etag, else overlapping per-blob live fragments
    // could be force-deleted.
    if (crResult->meta) {
      auto &liveMeta = *crResult->meta;
      if (!liveMeta.etag.empty()) protectedEtags.insert(liveMeta.etag);
      for (const auto &g : liveMeta.ec_groups) {
        if (!g.etag.empty()) protectedEtags.insert(g.etag);
      }
    }
  }

  // Round 2: retry ETagMismatch fragments with their actual etag, skipping protected fragments.
  {
    std::vector<size_t> retryIndices;
    for (size_t i = 0; i < states.size(); i++) {
      if (!states[i].needsRetry) continue;
      if (protectedEtags.contains(states[i].actualEtag)) {
        // Fragment belongs to the live committed version or an in-progress writer (shared via an
        // overlapping chain) — keep it.
        XLOGF(DBG1, "Skip force-delete of protected EC fragment {}@{} (etag={})", i, chains[i], states[i].actualEtag);
        continue;
      }
      retryIndices.push_back(i);
    }

    if (retryIndices.empty()) {
      co_return true;
    }

    std::vector<UpdateOp> retryRemoves;
    retryRemoves.reserve(retryIndices.size());
    for (auto idx : retryIndices) {
      retryRemoves.push_back(context.createRemoveUpdate(chains[idx], ecChunkId, states[idx].actualEtag));
    }

    co_await context.batchUpdate({retryRemoves.begin(), retryRemoves.end()},
                                 true,
                                 context.ioTagCache.gc_removeFragsRetry);

    int64_t numRetryOk = 0;
    for (size_t i = 0; i < retryRemoves.size(); i++) {
      auto status = retryRemoves[i].status();
      if (status || status.code() == StorageClientCode::kUpdateChunkNotFound ||
          status.code() == StorageClientCode::kChunkNotFound) {
        numRetryOk++;
        continue;
      }
      if (numRetryOk > 0) {
        num_gc_frag_remove_ok.addSample(numRetryOk);
      }
      auto idx = retryIndices[i];
      if (status.code() == StorageClientCode::kChunkETagMismatch) {
        // The fragment's etag changed again between the round-1 read and this force-delete: a
        // concurrent writer rewrote the slot. The CAS failed, so we deleted nothing (no risk of
        // clobbering the new version) — treat as a lost race and leave the GcChunk for a later pass.
        XLOGF(WARN,
              "Blob {}@{} EC fragment {}@{} rewritten during round-2 removal, treating as preempted",
              blobId,
              crChainId,
              idx,
              chains[idx]);
        co_return false;
      }
      XLOGF(ERR,
            "Retry failed to remove kvcache blob {} EC fragment {}@{}, error {}",
            blobId,
            idx,
            chains[idx],
            status);
      num_gc_frag_remove_failed.addSample(1);
      co_return makeError(status);
    }
    if (numRetryOk > 0) {
      num_gc_frag_remove_ok.addSample(numRetryOk);
    }
  }

  co_return true;
}

// ============================================================================
// removeGC — remove GcChunk with CAS
// ============================================================================

CoTryTask<void> KvCacheClient::removeGC(KvExecutionContextWrapper &context,
                                        flat::ChainId chainId,
                                        const ChunkId &blobId,
                                        const KvCacheGcInfo &gcInfo,
                                        const KvBlobKey &blobKey) {
  XLOGF_IF(FATAL, !isKvBlobId(blobId), "BUG: not a kv blob id");
  auto removeOp = context.createRemoveUpdate(chainId, blobId, KvGcChunk, gcInfo.gcEtag);
  co_await context.multiUpdate({&removeOp, 1}, false, context.ioTagCache.gc_removeGC);
  if (!removeOp.status()) {
    if (removeOp.statusCode() == StorageClientCode::kChunkNotFound ||
        removeOp.statusCode() == StorageClientCode::kUpdateChunkNotFound) {
      // GcChunk already removed, treat as success
      num_gc_completed.addSample(1);
      co_return Void{};
    }
    XLOGF(ERR, "Failed to remove GcChunk of kvcache blob {}@{}, error {}", blobId, chainId, removeOp.status());
    co_return makeError(removeOp.status());
  }
  num_gc_completed.addSample(1);
  co_return Void{};
}

// ============================================================================
// processGcChunk — process a single GcChunk entry
// ============================================================================

CoTryTask<bool> KvCacheClient::processGcChunk(KvExecutionContextWrapper &context,
                                              flat::ChainId chainId,
                                              const ChunkId &blobId,
                                              const KvCacheGcInfo &gcInfo) {
  const auto &config = context.config;
  XLOGF_IF(FATAL, !isKvBlobId(blobId), "BUG: not a kv blob id");

  if (gcInfo.hasActiveWriterSuspect()) {
    // A writer may still be active (implicit group not started, or explicit groups still being
    // written). Honor the grace period before taking over.
    auto now = UtcClock::now();
    int64_t age = now.toMicroseconds() - gcInfo.timestamp.toMicroseconds();
    auto threshold = config.gc_mark_started_after;
    if (threshold.count() > 0 && age < threshold.asUs().count()) {
      XLOGF(DBG3,
            "GC skip: blob {}@{} active-writer suspect, age={}us < threshold={}us",
            blobId,
            chainId,
            age,
            threshold.asUs().count());
      co_return false;
    }

    // Writer has timed out. CAS GcChunk to a cleanable form: started: false→true,
    // and pendingGroups → removingGroups. This prevents the original writer from committing
    // (writeEC step 4 CAS-deletes/updates the GcChunk by its gcEtag).
    KvCacheGcInfo promoted = gcInfo.promotedForCleanup();

    auto casOpResult =
        context.createInlineWrite(chainId, blobId, KvGcChunk, promoted, UpdateFlags{}, gcInfo.gcEtag, promoted.gcEtag);
    CO_RETURN_ON_ERROR(casOpResult);
    auto casOp = std::move(*casOpResult);
    co_await context.multiUpdate({&casOp, 1}, false, context.ioTagCache.scanGC_markStarted);

    if (!casOp.status()) {
      if (casOp.statusCode() == StorageClientCode::kChunkNotFound ||
          casOp.statusCode() == StorageClientCode::kUpdateChunkNotFound ||
          casOp.statusCode() == StorageClientCode::kChunkETagMismatch ||
          casOp.statusCode() == StorageClientCode::kChunkAlreadyExists) {
        XLOGF(DBG3,
              "GC skip: blob {}@{} GcChunk CAS failed ({}), concurrent writer took over",
              blobId,
              chainId,
              casOp.status());
        co_return false;
      }
      co_return makeError(casOp.status());
    }

    co_return co_await cleanupGcChunk(context, chainId, blobId, promoted);
  }

  // No active-writer suspect: clean directly.
  co_return co_await cleanupGcChunk(context, chainId, blobId, gcInfo);
}

// ============================================================================
// cleanupGcChunk — delete implicit + explicit-group fragments, then remove GcChunk.
// Precondition (ENFORCED, see guard below): gcInfo has no active-writer suspect (implicit started or
// no implicit, and no pendingGroups). Callers must promote first (promotedForCleanup / forCleanup with existingGc).
// ============================================================================

CoTryTask<bool> KvCacheClient::cleanupGcChunk(KvExecutionContextWrapper &context,
                                              flat::ChainId chainId,
                                              const ChunkId &blobId,
                                              const KvCacheGcInfo &gcInfo) {
  XLOGF_IF(FATAL, !isKvBlobId(blobId), "BUG: not a kv blob id");

  // Enforce the precondition: this function only cleans the IMPLICIT slot when started and the
  // removingGroups — it never touches pendingGroups, and skips a not-started implicit. So an
  // active-writer-suspect gcInfo would have its in-progress fragments silently skipped and then the
  // GcChunk deleted by removeGC → permanent leak. Callers must promote first (promotedForCleanup /
  // forCleanup with existingGc). Refuse rather than leak (keep the GcChunk for a later, properly-promoted pass).
  if (gcInfo.hasActiveWriterSuspect()) {
    XLOGF(DFATAL,
          "cleanupGcChunk called with active-writer-suspect GcChunk {}@{} (must promote first)",
          blobId,
          chainId);
    co_return makeError(StorageClientCode::kInvalidArg, "cleanupGcChunk: active-writer-suspect GcChunk");
  }

  // Clean implicit (mapping-based) fragments if present.
  if (gcInfo.implicitCleanable()) {
    auto r = co_await removeECFragmentsForImplicitGroup(context, chainId, blobId, gcInfo.implicitEtag, gcInfo.gcEtag);
    CO_RETURN_ON_ERROR(r);
    if (!*r) {
      XLOGF(DBG3, "GC skip: blob {}@{} preempted during implicit fragment removal", blobId, chainId);
      co_return false;
    }
  }

  // Clean each explicit removing group.
  for (const auto &g : gcInfo.removingGroups) {
    auto r = co_await removeECFragmentsForGroup(context, chainId, blobId, g, gcInfo.gcEtag);
    CO_RETURN_ON_ERROR(r);
    if (!*r) {
      XLOGF(DBG3, "GC skip: blob {}@{} preempted during group fragment removal", blobId, chainId);
      co_return false;
    }
  }

  // Everything cleaned — remove the GcChunk.
  IGNORE_RESULT(co_await removeGC(context, chainId, blobId, gcInfo));
  // removeGC failures (e.g. GcChunk already removed) are treated as success.
  co_return true;
}

// ============================================================================
// listGcChunksImpl — list GcChunks on a chain (Phase 1 of scanAndGC)
// Design: analogous to listBlobsImpl but over GcChunk range
// ============================================================================

CoTryTask<KvCacheClient::GcListResult> KvCacheClient::listGcChunksImpl(KvExecutionContextWrapper &context,
                                                                       const std::string &table,
                                                                       flat::ChainId chainId,
                                                                       std::optional<GcScanCursor> cursor,
                                                                       uint32_t maxBlobs) {
  // Build table-scoped scan range for GcChunks.
  // GcChunk ID = 0x12 + physicalKey = 0x12 + table + ':' + logicalKey
  // Scan range: [0x12 + table + ':', 0x12 + table + ';')
  std::string beginStr;
  beginStr.push_back(static_cast<char>(KvGcChunk));
  beginStr.append(table);
  beginStr.push_back(':');
  ChunkId gcBegin(beginStr);

  std::string endStr;
  endStr.push_back(static_cast<char>(KvGcChunk));
  endStr.append(table);
  endStr.push_back(';');  // ':' + 1
  ChunkId gcEnd(endStr);

  if (cursor) {
    if (cursor->chunkIdEnd <= gcBegin || cursor->chunkIdEnd > gcEnd) {
      co_return makeError(StorageClientCode::kInvalidArg, "cursor chunkIdEnd out of table GcChunk range");
    }
  }

  ChunkId chunkIdEnd = cursor ? cursor->chunkIdEnd : gcEnd;

  auto op = context.createListChunksOp(chainId, gcBegin, chunkIdEnd, maxBlobs);
  co_await context.listChunks({&op, 1});

  if (!op.result.statusCode) {
    co_return makeError(op.result.statusCode.error());
  }

  GcListResult result;

  for (auto &chunkMeta : op.result.chunkMetaVec) {
    auto blobId = getKvBlobId(chunkMeta.chunkId);

    KvCacheGcInfo gcInfo;
    auto deserResult = gcInfo.deserializeFromChunkMeta(chainId, chunkMeta);
    if (!deserResult) {
      XLOGF(WARN,
            "listGcChunks: failed to deserialize GcChunk {}@{}: {}",
            chunkMeta.chunkId,
            chainId,
            deserResult.error());
      continue;
    }

    result.entries.push_back({blobId, std::move(gcInfo)});
  }

  // Pagination: listChunks returns back-to-front, last entry is the smallest.
  if (op.result.moreChunksInRange && !op.result.chunkMetaVec.empty()) {
    auto &smallest = op.result.chunkMetaVec.back();
    result.nextCursor = GcScanCursor{smallest.chunkId};
  }

  co_return result;
}

// ============================================================================
// scanAndGC — public entry point (Phase 1: list, Phase 2: parallel process)
// ============================================================================

CoTryTask<GcScanResult> KvCacheClient::scanAndGC(const std::string &table,
                                                 flat::ChainId chainId,
                                                 std::optional<GcScanCursor> cursor,
                                                 uint32_t maxBlobs,
                                                 uint32_t gcBatchSize,
                                                 std::optional<uint64_t> timeout_us) {
  auto configResult = validateAndGetConfig(table);
  CO_RETURN_ON_ERROR(configResult);
  auto &config = **configResult;

  const auto &opTagSet = config.ioTagCaches[static_cast<size_t>(KvApiType::kScanAndGC)].opTagSet;
  monitor::ScopedLatencyWriter overallLat(overall_latency, opTagSet);
  num_ops.addSample(1, opTagSet);

  // Phase 1: List GcChunks (single transaction).
  struct ListReq {
    flat::ChainId chainId;
    std::optional<GcScanCursor> cursor;
    uint32_t maxBlobs;
  };
  ListReq listReq{chainId, std::move(cursor), maxBlobs};

  auto listResults = co_await startTransactions<ListReq, GcListResult>(
      std::span<ListReq>{&listReq, 1},
      [this, &table](KvExecutionContextWrapper &context, ListReq &r) -> CoTask<Result<GcListResult>> {
        co_return co_await listGcChunksImpl(context, table, r.chainId, r.cursor, r.maxBlobs);
      },
      [](const ListReq &r) { return fmt::format("scanAndGC.list chain={}", r.chainId); },
      config,
      KvApiType::kScanAndGC,
      timeout_us);

  CO_RETURN_ON_ERROR(listResults[0]);
  auto gcList = std::move(*listResults[0]);

  GcScanResult scanResult;
  scanResult.nextCursor = gcList.nextCursor;

  if (gcList.entries.empty()) {
    co_return scanResult;
  }

  // Phase 2: Process GcChunks in batches (one transaction per GcChunk).
  auto &entries = gcList.entries;
  uint32_t effectiveBatch = (gcBatchSize > 0) ? gcBatchSize : static_cast<uint32_t>(entries.size());

  for (size_t start = 0; start < entries.size(); start += effectiveBatch) {
    size_t end = std::min(start + static_cast<size_t>(effectiveBatch), entries.size());
    auto batch = std::span<GcEntry>{entries.data() + start, end - start};

    auto processResults = co_await startTransactions<GcEntry, bool>(
        batch,
        [this, chainId](KvExecutionContextWrapper &context, GcEntry &entry) -> CoTask<Result<bool>> {
          auto r = co_await processGcChunk(context, chainId, entry.blobId, entry.gcInfo);
          if (!r) {
            // GC is best-effort: don't retry on failure, report as permanent error.
            co_return makeError(StorageClientCode::kTxnPermanentError, r.error().message());
          }
          co_return *r;
        },
        [chainId](const GcEntry &e) { return fmt::format("scanAndGC.gc {}@{}", e.blobId, chainId); },
        config,
        KvApiType::kScanAndGC,
        timeout_us);

    for (auto &r : processResults) {
      if (!r) {
        scanResult.failed++;
      } else if (*r) {
        scanResult.processed++;
      } else {
        scanResult.skipped++;
      }
    }
  }
  if (scanResult.failed > 0) num_gc_scan_failed.addSample(scanResult.failed, opTagSet);
  if (scanResult.processed > 0) num_gc_scan_processed.addSample(scanResult.processed, opTagSet);
  if (scanResult.skipped > 0) num_gc_scan_skipped.addSample(scanResult.skipped, opTagSet);

  co_return scanResult;
}

CoTryTask<GcScanResult> KvCacheClient::scanAndGCUnknownTables(flat::ChainId chainId,
                                                              std::optional<GcScanCursor> cursor,
                                                              uint32_t maxChunks,
                                                              uint32_t gcBatchSize,
                                                              std::optional<uint64_t> timeout_us) {
  auto page = co_await listUnknownTableChunks(
      KvGcChunk,
      chainId,
      cursor ? std::make_optional(ListCursor{cursor->chunkIdEnd, cursor->inclusive}) : std::nullopt,
      maxChunks,
      std::nullopt,
      timeout_us);
  CO_RETURN_ON_ERROR(page);

  // Validate the complete page before issuing any cleanup. Group only by physical
  // table name for transaction metrics; placement always comes from this chain and
  // the self-describing GC record, never from a configured table's mapping.
  std::map<std::string, std::vector<GcEntry>> tables;
  for (const auto &chunk : page->chunks) {
    const auto &id = chunk.chunkId.data();
    std::string_view physicalKey(id.data() + 1, id.size() - 1);
    const auto colon = physicalKey.find(':');
    KvCacheGcInfo gcInfo;
    CO_RETURN_ON_ERROR(gcInfo.deserializeFromChunkMeta(chainId, chunk));
    const auto validGroup = [](const KvCacheEcGroup &group) {
      return !group.etag.empty() && group.ecDataFragments > 0 && group.ecOffset < group.totalFragments();
    };
    if (gcInfo.gcEtag.empty() || !std::all_of(gcInfo.pendingGroups.begin(), gcInfo.pendingGroups.end(), validGroup) ||
        !std::all_of(gcInfo.removingGroups.begin(), gcInfo.removingGroups.end(), validGroup)) {
      co_return MAKE_ERROR_F(StorageClientCode::kDataCorruption,
                             "invalid KvCache GcChunk ownership or EC group {} on chain {}",
                             chunk.chunkId,
                             chainId);
    }
    auto blobId = getKvBlobId(chunk.chunkId);
    tables[std::string(physicalKey.substr(0, colon))].push_back({std::move(blobId), std::move(gcInfo)});
  }

  GcScanResult result;
  if (page->nextCursor) {
    result.nextCursor = GcScanCursor{std::move(page->nextCursor->chunkIdEnd), page->nextCursor->inclusive};
  }

  for (auto &[table, entries] : tables) {
    auto config = maintenanceConfig(*page->config, table, KvApiType::kScanAndGC);
    const auto &tags = config.ioTagCaches[static_cast<size_t>(KvApiType::kScanAndGC)].opTagSet;
    monitor::ScopedLatencyWriter overallLat(overall_latency, tags);
    num_ops.addSample(1, tags);
    const size_t effectiveBatch = gcBatchSize > 0 ? gcBatchSize : entries.size();
    for (size_t start = 0; start < entries.size(); start += effectiveBatch) {
      auto batch = std::span<GcEntry>{entries.data() + start, std::min(effectiveBatch, entries.size() - start)};
      auto results = co_await startTransactions<GcEntry, bool>(
          batch,
          [this, chainId](KvExecutionContextWrapper &context, GcEntry &entry) -> CoTask<Result<bool>> {
            auto cleaned = co_await processGcChunk(context, chainId, entry.blobId, entry.gcInfo);
            if (!cleaned) {
              co_return makeError(StorageClientCode::kTxnPermanentError, cleaned.error().message());
            }
            co_return *cleaned;
          },
          [chainId](const GcEntry &entry) {
            return fmt::format("scanAndGCUnknownTables.gc {}@{}", entry.blobId, chainId);
          },
          config,
          KvApiType::kScanAndGC,
          timeout_us,
          false /*resolveCrChains*/);
      for (const auto &cleaned : results) {
        if (!cleaned) {
          ++result.failed;
          num_gc_scan_failed.addSample(1, tags);
        } else if (*cleaned) {
          ++result.processed;
          num_gc_scan_processed.addSample(1, tags);
        } else {
          ++result.skipped;
          num_gc_scan_skipped.addSample(1, tags);
        }
      }
    }
  }
  co_return result;
}

}  // namespace hf3fs::kvcache
