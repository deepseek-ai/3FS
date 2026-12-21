#include <algorithm>
#include <cstring>
#include <fmt/format.h>
#include <folly/Random.h>
#include <folly/container/Enumerate.h>
#include <folly/lang/Bits.h>
#include <folly/logging/xlog.h>
#include <functional>
#include <set>
#include <vector>

#include "client/kvcache/KvCacheBlobMeta.h"
#include "client/kvcache/KvCacheChainMapping.h"
#include "client/kvcache/KvCacheClient.h"
#include "client/kvcache/KvCacheFragments.h"
#include "client/kvcache/KvCacheKey.h"
#include "client/kvcache/Metrics.h"
#include "client/storage/blob/Blob.h"
#include "client/storage/blob/ECEncode.h"
#include "common/net/ib/RDMABuf.h"
#include "common/serde/Serde.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "common/utils/Uuid.h"
#include "erasure_coding/IsalErasureCodeHelper.h"
#include "fbs/storage/Common.h"

namespace hf3fs::kvcache {

/// Find the root cause error from a multiUpdate batch.
/// Returns OK if all operations succeeded.
/// Otherwise returns the first non-kAbortedByBatch error (the root cause),
/// or the first kAbortedByBatch error if all errors are kAbortedByBatch.
static Result<Void> findBatchRootError(std::span<UpdateOp> updates) {
  Status firstAborted = Status(StatusCode::kOK);
  for (auto &update : updates) {
    auto updateStatusCode = update.statusCode();
    if (updateStatusCode == StatusCode::kOK) continue;
    if (updateStatusCode != StorageClientCode::kAbortedByBatch) {
      return makeError(update.status());
    }
    if (firstAborted.isOK()) {
      firstAborted = update.status();
    }
  }
  if (!firstAborted.isOK()) {
    return makeError(firstAborted);
  }
  return Void{};
}

/// Per-fragment write outcome, independent of the underlying IO status.
/// Some IO errors are logically successful (e.g., etagMatch, alreadyExistsOurs).
/// This enum captures the logical outcome, replacing needsRetry and nonRetryableFailures.
enum class FragWriteResult : uint8_t { kSuccess, kRetryable, kNonRetryable };

void pruneFullyCoveredGroups(std::vector<KvCacheEcGroup> &removing,
                             const detail::ECChainsView &newChains,
                             const std::function<Result<detail::ECChainsView>(const KvCacheEcGroup &)> &resolveChains) {
  auto fullyCovered = [&](const KvCacheEcGroup &g) -> bool {
    auto chains = resolveChains(g);
    if (!chains || chains->empty()) {
      // Cannot resolve (e.g. chain table/version gone after expansion) → conservatively keep it;
      // GC + the Meta-reference check will handle whatever is actually on those chains.
      return false;
    }
    for (size_t i = 0; i < chains->size(); i++) {
      if (!newChains.contains((*chains)[i])) {
        return false;  // a fragment chain is NOT overwritten by this write → still needs cleanup
      }
    }
    return true;  // every chain of this old group is overwritten in place by the new write
  };
  removing.erase(
      std::remove_if(removing.begin(), removing.end(), [&](const KvCacheEcGroup &g) { return fullyCovered(g); }),
      removing.end());
}

// ============================================================================
// write — batch write entry point
// Ref: blob batchWrite() in blob/BatchWrite.cc
// ============================================================================

CoTask<std::vector<Result<KvWriteRsp>>> KvCacheClient::write(const std::string &table,
                                                             std::span<KvBlobUpdate> blobs,
                                                             std::optional<uint64_t> timeout_us) {
  auto configResult = validateAndGetConfig(table);
  if (!configResult) {
    std::vector<Result<KvWriteRsp>> results(blobs.size(), makeError(configResult.error()));
    co_return results;
  }
  auto &config = **configResult;

  const auto &tableTagSet = config.ioTagCaches[static_cast<size_t>(KvApiType::kWrite)].opTagSet;
  monitor::ScopedLatencyWriter overallLat(overall_latency, tableTagSet);
  num_ops.addSample(1, tableTagSet);
  batch_size.addSample(blobs.size(), tableTagSet);
  // CR checksums are batched per context. EC obtains the logical checksum
  // from the fragment CRCs after choosing the actual coding group.
  std::unordered_map<net::CudaContext *, std::vector<size_t>> cudaWrites;
  std::vector<BlobWriteCtx> writeCtxs;
  writeCtxs.reserve(blobs.size());
  for (size_t i = 0; i < blobs.size(); ++i) {
    const auto &blob = blobs[i];
    blob_data_size.addSample(blob.dataLength, tableTagSet);
    writeCtxs.push_back({Uuid::random().asString(), folly::Random::rand32(), std::nullopt, std::nullopt});
    if (blob.buffer.isCuda() && blob.dataLength && blob.dataLength <= blob.buffer.size() &&
        blob.writesCR(config.direct_write_ec_threshold)) {
      cudaWrites[blob.buffer.cuda()].push_back(i);
    }
  }
  if (!cudaWrites.empty()) {
    co_await txnClient_->maybeOffloadToBgPool(true, [&] {
      for (const auto &[ctx, indices] : cudaWrites) {
        std::vector<net::RDMABuf> data;
        data.reserve(indices.size());
        for (auto i : indices) data.push_back(blobs[i].buffer.first(blobs[i].dataLength));
        auto crcs = ctx->checksums(data);
        for (size_t j = 0; j < indices.size(); ++j) {
          auto &state = writeCtxs[indices[j]];
          if (crcs)
            state.dataChecksum = ChecksumInfo{ChecksumType::CRC32C, (*crcs)[j]};
          else
            state.checksumError = crcs.error();
        }
      }
    });
  }

  auto results = co_await startTransactions<KvBlobUpdate, KvWriteRsp>(
      blobs,
      [this, &table, &writeCtxs, &blobs](KvExecutionContextWrapper &context,
                                         KvBlobUpdate &blob) -> CoTask<Result<KvWriteRsp>> {
        size_t idx = &blob - blobs.data();
        return writeImpl(context, table, blob, writeCtxs[idx]);
      },
      [](const KvBlobUpdate &b) { return fmt::format("write {} size={}", b.key, b.dataLength); },
      config,
      KvApiType::kWrite,
      timeout_us);

  num_blobs.addSample(blobs.size(), tableTagSet);
  int64_t totalDataBytes = 0;
  for (size_t i = 0; i < results.size(); i++) {
    if (!results[i]) {
      num_failed_blobs.addSample(1, errorTagSet(tableTagSet, results[i].error().code()));
    } else {
      totalDataBytes += blobs[i].dataLength;
    }
  }
  if (totalDataBytes > 0) {
    data_bytes.addSample(totalDataBytes, tableTagSet);
  }
  co_return results;
}

// ============================================================================
// writeImpl — single blob write
// ============================================================================

CoTask<Result<KvWriteRsp>> KvCacheClient::writeImpl(KvExecutionContextWrapper &context,
                                                    const std::string &table,
                                                    KvBlobUpdate &blob,
                                                    BlobWriteCtx &writeCtx) {
  const auto &config = context.config;
  CO_RETURN_ON_ERROR(blob.validate());
  if (writeCtx.checksumError) co_return makeError(*writeCtx.checksumError);
  if (blob.buffer.isCuda() && blob.dataLength) {
    const auto &transport = storageConfig_.create_net_client_for_updates() ? storageConfig_.net_client_for_updates()
                                                                           : storageConfig_.net_client();
    if (transport.force_use_tcp() || storageConfig_.chunk_checksum_type() != ChecksumType::CRC32C) {
      co_return makeError(StorageClientCode::kInvalidArg, "GDR writes require RDMA and CRC32C");
    }
  }

  auto physicalKey = makePhysicalKey(table, blob.key.key);

  auto crChainResult = getCRChain(table, blob.key, config, *context.crChains);
  CO_RETURN_ON_ERROR(crChainResult);
  auto crChainId = crChainResult->chainId;
  auto crChainIdx = crChainResult->index;
  auto blobId = blobKeyToChunkId(physicalKey);
  auto &newEtag = writeCtx.etag;

  // Only need meta + gc for write decision; skip data read.
  auto crResult = co_await readCR(context, crChainId, blobId, blob.key, kReadMeta | kReadGc);
  CO_RETURN_ON_ERROR(crResult);

  // Retry detection: check if a previous attempt already committed this blob.
  // newEtag is stable across transaction retries, so matching etag proves it's our own write.
  if (crResult->meta && crResult->meta->etag == newEtag) {
    if (!writeCtx.dataChecksum) {
      co_return makeError(StorageClientCode::kChecksumMismatch, "missing checksum for a committed write");
    }
    auto &checksum = *writeCtx.dataChecksum;
    if (crResult->meta->checksum == checksum.value && crResult->meta->length == blob.dataLength) {
      XLOGF(INFO,
            "writeImpl: blob key={} chain={} already committed with matching etag and checksum, skipping",
            blob.key,
            crChainId);
      co_return KvWriteRsp{.meta = std::move(*crResult->meta), .overwrittenMeta = std::nullopt};
    }
    // etag matches but checksum doesn't — data corruption, cannot recover by retrying
    XLOGF(DFATAL,
          "writeImpl: blob key={} chain={} etag={} matches but checksum mismatch (meta={}, data={})",
          blob.key,
          crChainId,
          newEtag,
          crResult->meta->checksum,
          checksum.value);
    co_return MAKE_ERROR_F(StorageClientCode::kChecksumMismatch,
                           "etag matches but checksum mismatch for blob key={} chain={}",
                           blob.key,
                           crChainId);
  }

  auto now = UtcClock::now();

  const bool isWriteCr = blob.writesCR(config.direct_write_ec_threshold);

  // Overwrite decision for in-progress write (GcChunk exists)
  if (crResult->gcInfo) {
    auto &gc = *crResult->gcInfo;
    // Detect preemption FIRST, before the active-writer / resume branching. A concurrent delete/GC or a
    // competing writer can take over our GcChunk (implicit promoted to implicitStarted, or our pending
    // group moved into removingGroups) while the GcChunk STILL has an active-writer suspect — namely the
    // preemptor's own in-progress write now sits in pendingGroups/implicit. In that state
    // hasActiveWriterSuspect() is true and writeInProgressBy(newEtag) is false, so without this up-front
    // check we'd wrongly fall into the takeover branch and re-attempt a write that was already preempted.
    if (gc.writePreempted(newEtag)) {
      co_return makeError(StorageClientCode::kTxnPermanentError,
                          "GcChunk preempted by concurrent delete/GC or competing write");
    }
    if (!gc.hasActiveWriterSuspect()) {
      // GcChunk has no active writer: committed cleanup pending (implicit started and/or
      // explicit removingGroups). Safe to proceed with overwrite — no age check needed.
    } else if (!gc.writeInProgressBy(newEtag)) {
      // Taking over another writer's in-progress write. The small overwrite_in_progress_after window is
      // safe ONLY when this write CAS-overwrites every one of the victim's fragment chains (full coverage
      // ⇒ no orphan). Coverage is a per-chain property that depends on this write's
      // resolved chains, only known inside the write path:
      //   - writeCR writes a CR DataChunk + MetaChunk and NO EC fragments → it covers none of an
      //     in-progress EC write's chains → always conservative. Gate it here.
      //   - writeEC needs its resolved ecChains to judge coverage → its gate lives in writeEC.
      if (isWriteCr) {
        int64_t age = now.toMicroseconds() - gc.timestamp.toMicroseconds();
        auto threshold = config.preempt_inprogress_write_after;
        if (threshold.count() > 0 && age < threshold.asUs().count()) {
          num_overwrite_skipped.addSample(1, context.ioTagCache.opTagSet);
          co_return makeError(StorageClientCode::kWriteConflict, "in-progress blob too recent to overwrite");
        }
      }
    }
    // writeInProgressBy(newEtag): our own previous attempt's Step 1, resume the write.
  }

  // Overwrite decision for existing blob (MetaChunk exists)
  if (crResult->meta) {
    // During rollback, allow immediate overwrite of committed per-blob data with an implicit version.
    // writeEC records the old fragments in GcChunk.removingGroups for garbage collection.
    bool rollbackPerBlob = config.per_blob_ec_rollback && crResult->meta->isPerBlobEc();
    if (!rollbackPerBlob) {
      int64_t age = now.toMicroseconds() - crResult->meta->createTime.toMicroseconds();
      auto threshold = config.overwrite_existing_after;
      if (threshold.count() > 0 && age < threshold.asUs().count()) {
        num_overwrite_skipped.addSample(1, context.ioTagCache.opTagSet);
        co_return makeError(StorageClientCode::kBlobAlreadyExists, "existing blob too recent to overwrite");
      }
    }
  }

  // Decide write path based on data size (isWriteCr above). GcChunk cleanup is handled inside
  // writeCR/writeEC.
  if (crResult->meta) num_overwrite.addSample(1, context.ioTagCache.opTagSet);
  if (isWriteCr) {
    num_write_cr.addSample(1, context.ioTagCache.opTagSet);
    co_return co_await writeCR(context,
                               crChainId,
                               blobId,
                               blob,
                               newEtag,
                               writeCtx.ensureChecksum(blob),
                               std::move(crResult->meta),
                               std::move(crResult->gcInfo));
  } else {
    num_write_ec.addSample(1, context.ioTagCache.opTagSet);
    co_return co_await writeEC(context,
                               crChainId,
                               crChainIdx,
                               blobId,
                               blob,
                               newEtag,
                               writeCtx,
                               std::move(crResult->meta),
                               std::move(crResult->gcInfo));
  }
}

// ============================================================================
// writeCR — small data write (DataChunk + MetaChunk)
// ============================================================================

CoTask<Result<KvWriteRsp>> KvCacheClient::writeCR(KvExecutionContextWrapper &context,
                                                  flat::ChainId chainId,
                                                  const ChunkId &blobId,
                                                  KvBlobUpdate &blob,
                                                  const ETag &newEtag,
                                                  const ChecksumInfo &dataChecksum,
                                                  std::optional<KvCacheBlobMeta> existingMeta,
                                                  std::optional<KvCacheGcInfo> existingGcInfo) {
  auto parentKeyStr = blob.parentKey ? blob.parentKey->key : std::string();
  auto meta = KvCacheBlobMeta::createCR(blob.dataLength,
                                        dataChecksum.value,
                                        blob.key.root,
                                        blob.key.depth,
                                        parentKeyStr,
                                        blob.userAttrs);

  // The UpdateOp references this buffer, so it must outlive the batch — keep it in the function
  // scope even though the zero-length branch below does not use it.
  auto iobuffer = IOBuffer(blob.buffer);

  // Build multiUpdate batch
  std::vector<UpdateOp> updates;

  // DataChunk: unconditional write (the MetaChunk CAS/FailIfExists detects concurrency).
  // Zero-length blob: there is no DataChunk by design (a CR blob has a DataChunk
  // iff meta.length > 0), so instead of a put we unconditionally remove any DataChunk left behind by
  // a previous non-empty version of this blob. Removing a chunk that does not exist is a successful
  // no-op in the storage engine, so this is also correct for a fresh zero-length blob. The remove
  // rides in the same multiUpdate batch as the MetaChunk CAS/FailIfExists, so batch atomicity keeps
  // it from clobbering a concurrent writer that wins the MetaChunk race.
  if (blob.dataLength == 0) {
    updates.push_back(context.createRemoveUpdate(chainId, blobId, KvDataChunk, ""));
  } else {
    updates.push_back(context.createPut(chainId,
                                        blobId,
                                        KvDataChunk,
                                        blob.dataLength,
                                        blob.dataLength,
                                        blob.buffer.address(),
                                        &iobuffer,
                                        UpdateFlags{},
                                        "",
                                        newEtag,
                                        dataChecksum));
  }

  // MetaChunk: CAS if existing, FailIfExists if new
  auto metaOp = context.createInlineWrite(chainId,
                                          blobId,
                                          KvMetaChunk,
                                          meta,
                                          existingMeta ? UpdateFlags{} : UpdateFlags::FailIfExists,
                                          existingMeta ? existingMeta->etag : "",
                                          newEtag);
  CO_RETURN_ON_ERROR(metaOp);
  updates.push_back(std::move(*metaOp));

  // GcChunk handling: record old EC fragments for cleanup when converting EC→CR or taking over
  // an in-progress writeEC. The GcChunk's implicit part (implicitEtag/implicitStarted=true) covers mapping-based
  // fragments; explicit groups go into removingGroups.
  // Case 1: EC→CR conversion (existingMeta is EC). Implicit meta → implicit part; meta with explicit
  //         ec_groups → removingGroups. A coexisting GcChunk may carry residual removingGroups.
  // Case 2: overwriting an in-progress writeEC (no meta, existingGcInfo exists) — take over by
  //         promoting it (blocks the original writer via a new gcEtag).
  std::optional<KvCacheGcInfo> gcInfo;
  if (existingMeta && existingMeta->storageType == StorageType::EC) {
    // Coexistence is only diagnosed (logged) by readCR, never enforced; the real safety net is the
    // fragment-delete Meta-reference check (see KvCacheRead.cc).
    gcInfo = KvCacheGcInfo::forCleanup(*existingMeta, existingGcInfo);
    auto flags = existingGcInfo ? UpdateFlags{} : UpdateFlags::FailIfExists;
    ETag expectedGc = existingGcInfo ? existingGcInfo->gcEtag : ETag();
    auto gcOp = context.createInlineWrite(chainId, blobId, KvGcChunk, *gcInfo, flags, expectedGc, gcInfo->gcEtag);
    CO_RETURN_ON_ERROR(gcOp);
    updates.push_back(std::move(*gcOp));
  } else if (existingGcInfo) {
    // In-progress writeEC: take over by promoting (implicitStarted: false→true, pending→removing,
    // removing, new gcEtag). The new gcEtag fails the original writer's ownership check.
    gcInfo = existingGcInfo->promotedForCleanup();
    auto gcOp = context.createInlineWrite(chainId,
                                          blobId,
                                          KvGcChunk,
                                          *gcInfo,
                                          UpdateFlags{},
                                          existingGcInfo->gcEtag,
                                          gcInfo->gcEtag);
    CO_RETURN_ON_ERROR(gcOp);
    updates.push_back(std::move(*gcOp));
  }

  co_await context.multiUpdate({updates.begin(), updates.end()}, false, context.ioTagCache.writeCR);

  CO_RETURN_ON_ERROR(findBatchRootError({updates.begin(), updates.end()}));

  // Best-effort cleanup of old EC fragments (implicit + explicit groups) + GcChunk.
  if (gcInfo) {
    IGNORE_RESULT(co_await cleanupGcChunk(context, chainId, blobId, *gcInfo));  // best-effort
  }

  meta.etag = newEtag;
  co_return KvWriteRsp{.meta = std::move(meta), .overwrittenMeta = std::move(existingMeta)};
}

// ============================================================================
// writeEC helpers — independent steps extracted from writeEC for readability/testing
// ============================================================================

Result<KvCacheClient::EcWriteDecision> KvCacheClient::decideEcWrite(const ResolvedTableConfig &config,
                                                                    const KvBlobUpdate &blob,
                                                                    flat::ChainId chainId,
                                                                    uint32_t crChainIdx,
                                                                    uint32_t ecOffsetSeed) {
  // Two-level gate (shouldUsePerBlobEc): root — hash(root) < root_ratio (whole tree gated together)
  // when gating is active (root_ratio < 1); key — hash(key) < ratio. Both levels are deterministic
  // on their inputs, so the choice is stable across retries AND across overwrites of the same blob.
  // Testing-only escape hatch: random_mode_select flips the per-write choice at random (50%) so a
  // test can exercise the same blob bouncing between implicit and per-blob modes across overwrites.
  bool usePerBlob = false;
  if (config.per_blob_ec_group.has_value()) {
    usePerBlob = config.per_blob_ec_group->random_mode_select ? folly::Random::oneIn(2)
                                                              : shouldUsePerBlobEc(blob.key.key,
                                                                                   blob.key.root,
                                                                                   config.per_blob_ec_group->root_ratio,
                                                                                   config.per_blob_ec_group->key_ratio);
  }
  // Construct the chosen group only (chains are resolved per-attempt by the caller, since routing
  // may refresh between retries). Both branches yield a KvCacheEcGroup.
  auto groupResult = usePerBlob ? allocatePerBlobEcGroup(config, blob.key.key, crChainIdx, ecOffsetSeed)
                                : buildImplicitEcGroup(chainId, /*meta=*/nullptr, ecOffsetSeed);
  RETURN_ON_ERROR(groupResult);
  return EcWriteDecision{usePerBlob, std::move(*groupResult)};
}

Result<Void> KvCacheClient::checkEcChainsAvailable(KvExecutionContextWrapper &context,
                                                   const ECChainsView &ecChains,
                                                   flat::ChainId chainId,
                                                   const KvBlobKey &key) {
  const auto &config = context.config;
  auto routing = txnClient_->getCurrentRoutingInfo();
  uint32_t unavailable = 0;
  std::vector<std::string> unavailableChains;
  for (size_t i = 0; i < ecChains.size(); i++) {
    auto ec = ecChains[i];
    if (!hf3fs::storage::client::blob::chainAvailable(*routing->raw(), ec)) {
      unavailable++;
      unavailableChains.push_back(fmt::format("{}", ec));
    }
  }
  if (unavailable > config.max_tolerated_failures) {
    num_chain_unavailable.addSample(1, context.ioTagCache.opTagSet);
    return MAKE_ERROR_F(StorageClientCode::kChainUnavailable,
                        "too many unavailable EC chains: {} > max_tolerated {}, unavailable=[{}], crChain={}, key={}",
                        unavailable,
                        config.max_tolerated_failures,
                        fmt::join(unavailableChains, ", "),
                        chainId,
                        key);
  }
  return Void{};
}

bool KvCacheClient::ecWriteCoversInProgressWriters(const KvCacheEcGroup &group,
                                                   const ECChainsView &ecChains,
                                                   flat::ChainId chainId,
                                                   uint32_t ecOffsetSeed,
                                                   bool usePerBlob,
                                                   const ETag &newEtag,
                                                   const KvCacheGcInfo &victim) {
  auto coveredByEcChains = [&](const auto &victimChains) {
    for (size_t i = 0; i < victimChains.size(); i++) {
      if (!ecChains.contains(victimChains[i])) return false;
    }
    return true;
  };
  // Victim's in-progress implicit write lives on the mapping chains. Whether our write covers them is a
  // per-chain question, NOT an implicit/per-blob category check: a per-blob group can resolve onto the
  // implicit mapping chains (e.g. expansion remap). sameEcGroup is the cheap "definitely covered"
  // shortcut; otherwise resolve the mapping chains and test coverage.
  if (victim.implicitWriteInProgress() && usePerBlob) {
    auto impl = resolveImplicitWriteEcGroup(chainId, ecOffsetSeed);
    if (!impl || (!impl->group.sameEcGroup(group) && !coveredByEcChains(impl->chains))) {
      return false;
    }
  }
  // Victim's in-progress per-blob groups (foreign pendingGroups) live on their own chains.
  for (const auto &g : victim.pendingGroups) {
    if (g.etag == newEtag) continue;     // our own resume group, not a victim
    if (g.sameEcGroup(group)) continue;  // same physical chain batch → fully covered, skip resolve
    auto gChains = resolveEcGroupChains(g);
    if (!gChains || !coveredByEcChains(*gChains)) {
      return false;
    }
  }
  return true;
}

std::vector<ETag> KvCacheClient::buildEcExpectedTags(const ECChainsView &ecChains,
                                                     const KvCacheEcGroup &group,
                                                     flat::ChainId chainId,
                                                     uint32_t ecOffsetSeed,
                                                     const std::optional<KvCacheBlobMeta> &existingMeta,
                                                     const std::optional<KvCacheGcInfo> &existingGcInfo) {
  std::vector<ETag> expectedTags(ecChains.size());  // default empty → fresh chain → FailIfExists
  auto assign = [&](const auto &chains, const ETag &etag, bool overwrite) {
    if (etag.empty()) return;
    for (size_t j = 0; j < chains.size(); j++) {
      auto c = chains[j];
      for (size_t i = 0; i < ecChains.size(); i++) {
        if (ecChains[i] == c && (overwrite || expectedTags[i].empty())) expectedTags[i] = etag;
      }
    }
  };
  // Assign an old explicit group's etag onto our target chains it occupies. Fast path: a group in the
  // SAME chain batch as our write group (sameEcGroup: same table/ver/k/m/groupId) resolves to exactly
  // our ecChains — assign to all of them without re-resolving. sameEcGroup has no false positive (same
  // batch ⇒ same physical chains); a false negative (different table that still overlaps) falls through to
  // the precise resolve, which catches the partial/full overlap.
  auto assignGroup = [&](const KvCacheEcGroup &g, const ETag &etag, bool overwrite) {
    if (etag.empty()) return;
    if (g.sameEcGroup(group)) {
      for (auto &t : expectedTags) {
        if (overwrite || t.empty()) t = etag;
      }
    } else if (auto ch = resolveEcGroupChains(g)) {
      assign(*ch, etag, overwrite);
    }
  };
  // Residual / in-progress sets (lower priority — may be partially written or already partly cleaned).
  if (existingGcInfo) {
    if (existingGcInfo->implicitExists()) {
      auto implicitChains = resolveImplicitWriteEcGroup(chainId, ecOffsetSeed);
      if (implicitChains) assign(implicitChains->chains, existingGcInfo->implicitEtag, /*overwrite=*/false);
    }
    for (const auto &g : existingGcInfo->removingGroups) assignGroup(g, g.etag, /*overwrite=*/false);
    for (const auto &g : existingGcInfo->pendingGroups) assignGroup(g, g.etag, /*overwrite=*/false);
  }
  // Committed live version occupies its own chains for certain → highest priority.
  if (existingMeta && existingMeta->storageType == StorageType::EC) {
    if (existingMeta->ec_groups.empty()) {
      if (auto implicitResolved = resolveReadEcGroup(chainId, *existingMeta))
        assign(implicitResolved->chains, existingMeta->etag, /*overwrite=*/true);
    } else {
      for (const auto &g : existingMeta->toGcEcGroups()) assignGroup(g, existingMeta->etag, /*overwrite=*/true);
    }
  }
  return expectedTags;
}

// ============================================================================
// writeEC — unified large data write (both new and overwrite)
// ============================================================================

CoTask<Result<KvWriteRsp>> KvCacheClient::writeEC(KvExecutionContextWrapper &context,
                                                  flat::ChainId chainId,
                                                  uint32_t crChainIdx,
                                                  const ChunkId &blobId,
                                                  KvBlobUpdate &blob,
                                                  const ETag &newEtag,
                                                  BlobWriteCtx &writeCtx,
                                                  std::optional<KvCacheBlobMeta> existingMeta,
                                                  std::optional<KvCacheGcInfo> existingGcInfo) {
  const auto &config = context.config;
  XLOGF_IF(FATAL, !isKvBlobId(blobId), "BUG: not a kv blob id");
  // writeImpl always sends zero-length blobs to writeCR. Guard that invariant here as well.
  if (!blob.buffer || blob.dataLength == 0 || blob.buffer.size() < blob.dataLength) {
    co_return makeError(StorageClientCode::kInvalidArg,
                        "EC write requires valid non-empty data with sufficient buffer");
  }

  // Decide per-blob vs implicit and the EC group ONCE, then persist in writeCtx so retries reuse
  // the exact same decision (deterministic on the key, so also stable across overwrites). The group
  // is cached too — its random ecGroupId/ecOffset MUST NOT drift across retries, or a retry would
  // write to different chains and orphan a prior attempt's fragments. See decideEcWrite.
  if (!writeCtx.ecDecision) {
    auto decision = decideEcWrite(config, blob, chainId, crChainIdx, writeCtx.ecOffsetSeed);
    CO_RETURN_ON_ERROR(decision);
    writeCtx.ecDecision = std::move(*decision);
  }
  bool usePerBlob = writeCtx.ecDecision->usePerBlob;
  const auto &group = writeCtx.ecDecision->group;
  // Recompute chains from the persisted group (routing may have refreshed between attempts).
  auto ecChainsResult = resolveEcGroupChains(group);
  CO_RETURN_ON_ERROR(ecChainsResult);
  auto &ecChains = *ecChainsResult;
  auto encodingArgs = group.encodingArgs();
  auto ecOffset = group.ecOffset;

  // Fail-fast: check EC chain availability before doing any work.
  CO_RETURN_ON_ERROR(checkEcChainsAvailable(context, ecChains, chainId, blob.key));

  // Meta(EC) + GcChunk same-chain coexistence is only diagnosed (logged) by readCR, never enforced;
  // the real safety net is the fragment-delete Meta-reference check.

  // Takeover gate: when overwriting another writer's in-progress write (not our own
  // resume), the small overwrite_in_progress_after window is safe only if THIS write's chains fully
  // cover every fragment chain of the victim's in-progress write — each victim fragment is then
  // CAS-overwritten in place, leaving no orphan. Partial / zero coverage requires the conservative
  // preempt_inprogress_write_after window. Coverage is judged per-chain against the now-resolved ecChains.
  if (existingGcInfo && existingGcInfo->hasActiveWriterSuspect() &&
      !existingGcInfo->writeInProgressBy(newEtag, usePerBlob, &group)) {
    bool fullyCovers = ecWriteCoversInProgressWriters(group,
                                                      ecChains,
                                                      chainId,
                                                      writeCtx.ecOffsetSeed,
                                                      usePerBlob,
                                                      newEtag,
                                                      *existingGcInfo);
    auto threshold = fullyCovers ? config.overwrite_in_progress_after : config.preempt_inprogress_write_after;
    int64_t age = UtcClock::now().toMicroseconds() - existingGcInfo->timestamp.toMicroseconds();
    if (threshold.count() > 0 && age < threshold.asUs().count()) {
      num_overwrite_skipped.addSample(1, context.ioTagCache.opTagSet);
      co_return makeError(StorageClientCode::kWriteConflict, "in-progress blob too recent to overwrite");
    }
  }

  // No metadata mutation until workspace allocation, encoding and checksums succeed.
  auto fragments = co_await ecEncode(context, blob.dataLength, encodingArgs, blob.buffer, &writeCtx.dataChecksum);
  CO_RETURN_ON_ERROR(fragments);
  const auto &dataChecksum = writeCtx.ensureChecksum(blob);

  // Step 1: Atomic operation — delete existing chunks + create GcChunk (skipped on resume).
  // Resume case: our own previous Step 1 already built & persisted this GcChunk (implicit
  // implicitEtag==newEtag, or per-blob pendingGroup tagged newEtag) and removed MetaChunk/DataChunk.
  // Reuse that GcChunk as-is and skip Step 1 — rebuilding via forEcWriteInProgress would only re-derive
  // the same thing from our own residual. Asserting our exact shape (usePerBlob + group) makes a
  // wrong-shape match an impossible-state DFATAL → resumeWrite=false → fresh write (etag uniqueness).
  bool resumeWrite = existingGcInfo && existingGcInfo->writeInProgressBy(newEtag, usePerBlob, &group);
  KvCacheGcInfo gcInfo;
  if (resumeWrite) {
    XLOGF(DBG,
          "writeEC: resuming previous attempt for blob key={} chain={}, reusing gcEtag={}",
          blob.key,
          chainId,
          existingGcInfo->gcEtag);
    gcInfo = *existingGcInfo;
  } else {
    // The GcChunk records both the in-progress new write (crash recovery / writer identity) and every
    // old fragment set to clean — see KvCacheGcInfo::forEcWriteInProgress.
    gcInfo = KvCacheGcInfo::forEcWriteInProgress(newEtag, group, usePerBlob, existingMeta, existingGcInfo);

    // forEcWriteInProgress only dropped old groups that share the new group's chain-batch tuple. Also
    // drop any old group whose RESOLVED chains are fully covered by this write's chains (ecChains) —
    // this catches cross-chain-table overlap (the common expansion case: a new chain table that still
    // maps a blob to the same chains), which the tuple check cannot see. Best-effort; correctness
    // rests on the GC Meta-reference check.
    pruneFullyCoveredGroups(gcInfo.removingGroups, ecChains, [this](const KvCacheEcGroup &g) {
      return resolveEcGroupChains(g);
    });

    std::vector<UpdateOp> updates;

    // Delete DataChunk if CR→EC conversion. A zero-length CR blob has no DataChunk, but removing a
    // non-existent chunk is a successful no-op, so no length check is needed here.
    if (existingMeta && existingMeta->storageType == StorageType::CR) {
      updates.push_back(context.createRemoveUpdate(chainId, blobId, KvDataChunk, ""));
    }

    // Delete MetaChunk if exists (CAS with old etag);
    // otherwise check it hasn't appeared (transaction conflict detection).
    if (existingMeta) {
      updates.push_back(context.createRemoveUpdate(chainId, blobId, KvMetaChunk, existingMeta->etag));
    } else {
      updates.push_back(context.createCheckNotExists(chainId, blobId, KvMetaChunk));
    }

    // GcChunk: CAS-update existing or FailIfExists create new
    if (existingGcInfo) {
      auto gcOp = context.createInlineWrite(chainId,
                                            blobId,
                                            KvGcChunk,
                                            gcInfo,
                                            UpdateFlags{},
                                            existingGcInfo->gcEtag,
                                            gcInfo.gcEtag);
      CO_RETURN_ON_ERROR(gcOp);
      updates.push_back(std::move(*gcOp));
    } else {
      auto gcOp =
          context.createInlineWrite(chainId, blobId, KvGcChunk, gcInfo, UpdateFlags::FailIfExists, "", gcInfo.gcEtag);
      CO_RETURN_ON_ERROR(gcOp);
      updates.push_back(std::move(*gcOp));
    }

    co_await context.multiUpdate({updates.begin(), updates.end()}, false, context.ioTagCache.writeEC_start);

    CO_RETURN_ON_ERROR(findBatchRootError({updates.begin(), updates.end()}));
  }
  // At this point blob is invisible (MetaChunk deleted or never existed)

  // Step 2: Write EC fragments (with retry logic).
  // expectedTags is PER-CHAIN: each target chain's best guess of the etag currently on
  // it, which differs across chains — an old implicit version, an old per-blob group, a crashed writer's
  // residual, our own resume's newEtag, or empty. It is NOT a per-blob / implicit category choice.
  // Non-empty → TagMatchOrCreate (CAS if present, create if empty); empty → FailIfExists. Built from the
  // known old/in-progress fragment sets; a chain whose actual etag differs is corrected per-chain in round 2.
  std::vector<ETag> expectedTags =
      buildEcExpectedTags(ecChains, group, chainId, writeCtx.ecOffsetSeed, existingMeta, existingGcInfo);
  auto writeResult = co_await writeECFragments(context,
                                               chainId,
                                               blobId,
                                               newEtag,
                                               std::move(*fragments),
                                               ecChains,
                                               std::move(expectedTags),
                                               gcInfo.gcEtag,
                                               blob.key);
  CO_RETURN_ON_ERROR(writeResult);

  // Step 3: Atomic commit — write MetaChunk + delete GcChunk
  {
    auto parentKeyStr = blob.parentKey ? blob.parentKey->key : std::string();
    auto meta = KvCacheBlobMeta::createEC(blob.dataLength,
                                          dataChecksum.value,
                                          encodingArgs,
                                          blob.key.root,
                                          blob.key.depth,
                                          parentKeyStr,
                                          blob.userAttrs,
                                          ecOffset);
    if (usePerBlob) {
      // Leave the committed group's etag empty: a fragment's etag equals its MetaChunk's etag, so the
      // read path falls back to meta.etag (see resolveReadEcGroup). The per-group etag is reserved for
      // a future blob whose groups diverge from meta.etag.
      meta.ec_groups = {group};
    }

    std::vector<UpdateOp> updates;
    auto metaOp = context.createInlineWrite(chainId, blobId, KvMetaChunk, meta, UpdateFlags::FailIfExists, "", newEtag);
    CO_RETURN_ON_ERROR(metaOp);
    updates.push_back(std::move(*metaOp));

    // Build the post-commit residual: the new group is now live (committed into meta.ec_groups), so
    // its tracking is dropped; only the OLD fragments to clean remain (see toEcWriteResidual).
    KvCacheGcInfo residual = gcInfo.toEcWriteResidual(usePerBlob);

    std::optional<KvCacheGcInfo> residualForCleanup;
    if (residual.isFullyCleaned()) {
      // Nothing else to clean — delete the GcChunk.
      updates.push_back(context.createRemoveUpdate(chainId, blobId, KvGcChunk, gcInfo.gcEtag));
    } else {
      // Old fragments (implicit E_old and/or explicit groups) still need deletion. Keep a residual
      // GcChunk; it has no active writer so it coexists with Meta(EC) (relaxed invariant).
      auto residualOp =
          context
              .createInlineWrite(chainId, blobId, KvGcChunk, residual, UpdateFlags{}, gcInfo.gcEtag, residual.gcEtag);
      CO_RETURN_ON_ERROR(residualOp);
      updates.push_back(std::move(*residualOp));
      residualForCleanup = std::move(residual);
    }

    co_await context.multiUpdate({updates.begin(), updates.end()}, false, context.ioTagCache.writeEC_commit);
    CO_RETURN_ON_ERROR(findBatchRootError({updates.begin(), updates.end()}));

    meta.etag = newEtag;

    if (residualForCleanup) {
      // Best-effort: try to clean old explicit groups inline. If successful, the residual
      // GcChunk is removed immediately (no async GC needed); if it fails, the GcChunk stays
      // and will be picked up by the next GC scan.
      IGNORE_RESULT(co_await cleanupGcChunk(context, chainId, blobId, *residualForCleanup));
    }

    co_return KvWriteRsp{.meta = std::move(meta), .overwrittenMeta = std::move(existingMeta)};
  }
}

// ============================================================================
// writeECFragments — write EC fragments to EC chains with retry logic
// ============================================================================

CoTryTask<void> KvCacheClient::writeECFragments(KvExecutionContextWrapper &context,
                                                flat::ChainId crChainId,
                                                const ChunkId &blobId,
                                                const ETag &desiredTag,
                                                std::vector<std::pair<net::RDMABuf, ChecksumInfo>> fragments,
                                                const ECChainsView &ecChains,
                                                std::vector<ETag> expectedTags,
                                                const ETag &ownGcEtag,
                                                const KvBlobKey &blobKey) {
  const auto &config = context.config;
  XLOGF_IF(FATAL, !isKvBlobId(blobId), "BUG: not a kv blob id");

  XLOGF_IF(FATAL,
           ecChains.size() != fragments.size(),
           "BUG: ecChains.size={} != fragments.size={}",
           ecChains.size(),
           fragments.size());
  XLOGF_IF(FATAL,
           !expectedTags.empty() && expectedTags.size() != ecChains.size(),
           "BUG: expectedTags.size={} != ecChains.size={}",
           expectedTags.size(),
           ecChains.size());

  // IMPORTANT: all IOBuffers must be fully allocated before creating UpdateOps
  // that reference them.
  std::vector<IOBuffer> iobuffers;
  iobuffers.reserve(fragments.size());
  for (auto &[rdmabuf, checksum] : fragments) {
    iobuffers.emplace_back(rdmabuf);
  }

  auto fragmentLen = (uint32_t)fragments[0].first.size();
  auto chunkSize = std::max(512u << 10, folly::nextPowTwo(fragmentLen));

  // Per-fragment state for retry logic
  struct FragmentWriteState {
    ETag currentExpectedTag;
    FragWriteResult result = FragWriteResult::kSuccess;
  };
  std::vector<FragmentWriteState> states(fragments.size());
  for (size_t i = 0; i < fragments.size(); i++) {
    states[i].currentExpectedTag = expectedTags.empty() ? ETag() : expectedTags[i];
  }
  auto countByResult = [&](FragWriteResult r) -> uint32_t {
    uint32_t n = 0;
    for (auto &s : states) {
      if (s.result == r) n++;
    }
    return n;
  };

  // Round 1: write all fragments
  auto ecChunkId = getKvChunkId(blobId, KvECFragmentChunk);
  {
    std::vector<UpdateOp> writes;
    writes.reserve(fragments.size());
    for (size_t idx = 0; idx < ecChains.size(); idx++) {
      auto ecChain = ecChains[idx];
      auto flags = states[idx].currentExpectedTag.empty() ? UpdateFlags::FailIfExists : UpdateFlags::TagMatchOrCreate;
      writes.push_back(context.createPut(ecChain,
                                         ecChunkId,
                                         fragmentLen,
                                         chunkSize,
                                         fragments[idx].first.address(),
                                         &iobuffers[idx],
                                         flags,
                                         states[idx].currentExpectedTag,
                                         desiredTag,
                                         fragments[idx].second));
    }

    co_await context.batchUpdate({writes.begin(), writes.end()}, true, context.ioTagCache.writeEC_frags);

    // Analyze failures for retry.
    // Some IO errors are logically successful (etagMatch, alreadyExistsOurs),
    // so we track nonRetryableFailures separately instead of relying on writes[idx].status().
    bool hasRetryable = false;
    auto fragLabel = [&](size_t idx) { return fmt::format("{}@{}", idx, ecChains[idx]); };
    std::vector<std::string> etagMismatchFrags;
    std::vector<std::string> etagMatchFrags;
    std::vector<std::string> alreadyExistsOursFrags;
    std::vector<std::string> alreadyExistsStaleFrags;

    for (size_t idx = 0; idx < ecChains.size(); idx++) {
      auto ecChain = ecChains[idx];
      auto &write = writes[idx];
      if (write.success()) {
        continue;  // success
      }

      auto code = write.statusCode();
      // kChunkNotFound/kUpdateChunkNotFound should never occur on the CAS path: non-empty expectedTag
      // uses TagMatchOrCreate, which creates the chunk if it doesn't exist. checkUpdateResult also asserts this.
      XLOGF_IF(FATAL,
               (code == StorageClientCode::kChunkNotFound || code == StorageClientCode::kUpdateChunkNotFound) &&
                   !states[idx].currentExpectedTag.empty(),
               "BUG: EC fragment {}@{} returned ChunkNotFound despite TagMatchOrCreate, key={}",
               idx,
               ecChain,
               blobKey);
      if (code == StorageClientCode::kChunkETagMismatch) {
        // ETag mismatch — check if the chunk on server already has our desiredTag.
        // This means our previous write succeeded but the response was lost.
        if (write.result.etag == desiredTag) {
          etagMatchFrags.push_back(fragLabel(idx));
        } else {
          // Stale fragment from a previous write (e.g., prior writeEC tolerated some fragment failures,
          // so those fragments kept the old etag while MetaChunk advanced to a new one).
          // Use the server-returned etag for CAS in Round 2 to overwrite the stale fragment.
          etagMismatchFrags.push_back(fragLabel(idx));
          states[idx].currentExpectedTag = write.result.etag;
          states[idx].result = FragWriteResult::kRetryable;
          hasRetryable = true;
        }
      } else if (code == StorageClientCode::kChunkAlreadyExists) {
        // FailIfExists failed — chunk already exists. Server always returns etag+checksum on kChunkAlreadyExists.
        auto serverEtag = write.result.etag;
        XLOGF_IF(FATAL, serverEtag.empty(), "BUG: kChunkAlreadyExists but server returned empty etag, key={}", blobKey);
        if (serverEtag == desiredTag) {
          // Already written by us — no retry needed
          alreadyExistsOursFrags.push_back(fragLabel(idx));
        } else {
          // Chunk exists but belongs to someone else (stale fragment from a previous blob version).
          // Use the server-returned etag for CAS in Round 2 to overwrite.
          alreadyExistsStaleFrags.push_back(fragLabel(idx));
          states[idx].currentExpectedTag = serverEtag;
          states[idx].result = FragWriteResult::kRetryable;
          hasRetryable = true;
        }
      } else {
        XLOGF(ERR, "Failed to write EC fragment {}@{}, key={}, error {}", idx, ecChain, blobKey, write.status());
        states[idx].result = FragWriteResult::kNonRetryable;
      }
    }

    // Emit batched summary log
    bool hasAnyResult = !etagMatchFrags.empty() || !etagMismatchFrags.empty() || !alreadyExistsOursFrags.empty() ||
                        !alreadyExistsStaleFrags.empty();
    XLOGF_IF(WARN,
             hasAnyResult,
             "EC fragment write results: key={}"
             "{}{}{}{}",
             blobKey,
             etagMatchFrags.empty() ? "" : fmt::format(", etagMatch(success)=[{}]", fmt::join(etagMatchFrags, ", ")),
             etagMismatchFrags.empty()
                 ? ""
                 : fmt::format(", etagMismatch(retry CAS)=[{}]", fmt::join(etagMismatchFrags, ", ")),
             alreadyExistsOursFrags.empty()
                 ? ""
                 : fmt::format(", alreadyExistsOurs(success)=[{}]", fmt::join(alreadyExistsOursFrags, ", ")),
             alreadyExistsStaleFrags.empty()
                 ? ""
                 : fmt::format(", alreadyExistsStale(retry CAS)=[{}]", fmt::join(alreadyExistsStaleFrags, ", ")));

    if (!hasRetryable) {
      // No retryable failures; count non-retryable from fragment states
      auto nonRetryableFailures = countByResult(FragWriteResult::kNonRetryable);
      if (nonRetryableFailures > config.max_tolerated_failures) {
        co_return MAKE_ERROR_F(StorageClientCode::kServerError,
                               "EC fragment write failures {} > max_tolerated {}",
                               nonRetryableFailures,
                               config.max_tolerated_failures);
      }
      if (nonRetryableFailures > 0) {
        num_tolerated_frag_failures.addSample(nonRetryableFailures, context.ioTagCache.opTagSet);
      }
      co_return Void{};
    }
  }

  // For etag mismatch / transient error cases, read meta/gc to decide if we can continue
  {
    auto crResult = co_await readCR(context, crChainId, blobId, blobKey, kReadMeta | kReadGc);
    CO_RETURN_ON_ERROR(crResult);

    if (crResult->meta) {
      // Someone committed a new blob — give up
      XLOGF(WARN,
            "Blob key={} chain={} meta exists during fragment retry, another writer committed, giving up",
            blobKey,
            crChainId);
      co_return makeError(StorageClientCode::kChunkETagMismatch, "another writer committed during EC fragment write");
    }
    // Check GcChunk: if it changed, we've been preempted
    if (!ownGcEtag.empty()) {
      if (!crResult->gcInfo || crResult->gcInfo->gcEtag != ownGcEtag) {
        XLOGF(WARN,
              "Blob key={} chain={} GcChunk preempted during fragment retry (own gcEtag={}, current={})",
              blobKey,
              crChainId,
              ownGcEtag,
              (crResult && crResult->gcInfo) ? crResult->gcInfo->gcEtag : "<none>");
        co_return makeError(StorageClientCode::kChunkETagMismatch, "GcChunk preempted during EC fragment write");
      }
    }
    // GcChunk still ours — proceed with Round 2 retry.
    // ETagMismatch/AlreadyExists handlers already set currentExpectedTag to the server-returned etag.
  }

  // Round 2: retry failed fragments
  {
    std::vector<size_t> retryIndices;
    for (size_t i = 0; i < states.size(); i++) {
      if (states[i].result == FragWriteResult::kRetryable) {
        retryIndices.push_back(i);
      }
    }

    std::vector<UpdateOp> retryWrites;
    retryWrites.reserve(retryIndices.size());
    for (auto idx : retryIndices) {
      // Round 2 only handles etagMismatch/alreadyExists cases — expectedTag is always non-empty (CAS).
      XLOGF_IF(FATAL, states[idx].currentExpectedTag.empty(), "BUG: Round 2 retry with empty expectedTag");
      retryWrites.push_back(context.createPut(ecChains[idx],
                                              ecChunkId,
                                              fragmentLen,
                                              chunkSize,
                                              fragments[idx].first.address(),
                                              &iobuffers[idx],
                                              UpdateFlags{},
                                              states[idx].currentExpectedTag,
                                              desiredTag,
                                              fragments[idx].second));
    }

    co_await context.batchUpdate({retryWrites.begin(), retryWrites.end()}, true, context.ioTagCache.writeEC_fragsRetry);

    // Count Round 2 failures
    uint32_t failures = 0;
    auto fragLabel = [&](size_t idx) { return fmt::format("{}@{}", idx, ecChains[idx]); };
    std::vector<std::string> retrySuccessFrags;
    std::vector<std::string> retryFailFrags;

    for (size_t i = 0; i < retryWrites.size(); i++) {
      if (retryWrites[i].failure()) {
        auto idx = retryIndices[i];
        auto retryCode = retryWrites[i].statusCode();
        // kChunkAlreadyExists or kChunkETagMismatch: check if server has our desiredTag,
        // meaning our previous write actually succeeded (write-ok-but-response-lost).
        auto serverEtag = retryWrites[i].result.etag;
        XLOGF_IF(FATAL,
                 retryCode == StorageClientCode::kChunkAlreadyExists && serverEtag.empty(),
                 "BUG: kChunkAlreadyExists but server returned empty etag, key={}",
                 blobKey);
        if ((retryCode == StorageClientCode::kChunkAlreadyExists ||
             retryCode == StorageClientCode::kChunkETagMismatch) &&
            serverEtag == desiredTag) {
          retrySuccessFrags.push_back(fragLabel(idx));
          continue;
        }
        retryFailFrags.push_back(fragLabel(idx));
        failures++;
      }
    }

    XLOGF_IF(WARN,
             !retrySuccessFrags.empty() || !retryFailFrags.empty(),
             "EC fragment retry results: key={}{}{}",
             blobKey,
             retrySuccessFrags.empty()
                 ? ""
                 : fmt::format(", previousWriteSucceeded=[{}]", fmt::join(retrySuccessFrags, ", ")),
             retryFailFrags.empty() ? "" : fmt::format(", failed=[{}]", fmt::join(retryFailFrags, ", ")));

    auto nonRetryableFailures = countByResult(FragWriteResult::kNonRetryable);
    if (failures + nonRetryableFailures > config.max_tolerated_failures) {
      co_return MAKE_ERROR_F(StorageClientCode::kServerError,
                             "EC fragment write failures after retry {} + {} non-retryable > max_tolerated {}",
                             failures,
                             nonRetryableFailures,
                             config.max_tolerated_failures);
    }
    auto totalFailures = failures + nonRetryableFailures;
    if (totalFailures > 0) {
      num_tolerated_frag_failures.addSample(totalFailures, context.ioTagCache.opTagSet);
    }
  }

  co_return Void{};
}

// ============================================================================
// ecEncode: shared by writes, migration and repair.
// ============================================================================

static Result<std::vector<std::pair<net::RDMABuf, ChecksumInfo>>> encodeCuda(uint64_t length,
                                                                             const EncodingArgs &args,
                                                                             const net::RDMABuf &buffer,
                                                                             std::optional<ChecksumInfo> *logicalCrc) {
  auto helper = erasure_coding::IsalErasureCodeHelper::getOrCreate(args);
  RETURN_ON_ERROR(helper);
  const auto k = args.dataFragments;
  const auto m = args.parityFragments;
  detail::ECBuffer layout(buffer, length, k, m);
  RETURN_ON_ERROR(layout.validate());
  RETURN_ON_ERROR(layout.prepare());
  RETURN_ON_ERROR(layout.copyTail(true));
  std::vector<net::RDMABuf> parts;
  parts.reserve(k + m);
  for (uint32_t i = 0; i < k + m; ++i) parts.push_back(layout.fragment(i));
  auto ranges = std::span(parts);
  RETURN_ON_ERROR(buffer.cuda()->transform(ranges.first(k), ranges.subspan(k), (*helper)->parityMatrix()));
  // For the partial data fragment, hash its valid prefix once. Append at
  // most k-1 zero bytes to the fragment CRC, not to the logical blob CRC.
  auto remainder = layout.tail();
  if (remainder) parts[layout.direct] = parts[layout.direct].first(remainder);
  auto crcs = buffer.cuda()->checksums(parts);
  RETURN_ON_ERROR(crcs);
  if (logicalCrc) {
    ChecksumInfo logical;
    for (uint32_t i = 0; i < layout.direct + (remainder != 0); ++i) {
      RETURN_ON_ERROR(logical.combine(ChecksumInfo{ChecksumType::CRC32C, (*crcs)[i]}, parts[i].size()));
    }
    if (*logicalCrc && **logicalCrc != logical) {
      return makeError(StorageClientCode::kChecksumMismatch, "CUDA source changed during EC retry");
    }
    *logicalCrc = logical;
  }
  if (remainder) {
    parts[layout.direct] = layout.fragment(layout.direct);
    constexpr uint8_t zeros[256]{};
    auto &crc = (*crcs)[layout.direct];
    crc = ~crc32c::extend(~crc, zeros, layout.fragmentLen - remainder);
  }
  std::vector<std::pair<net::RDMABuf, ChecksumInfo>> fragments;
  fragments.reserve(parts.size());
  for (size_t i = 0; i < parts.size(); ++i) {
    fragments.emplace_back(std::move(parts[i]), ChecksumInfo{ChecksumType::CRC32C, (*crcs)[i]});
  }
  return fragments;
}

CoTryTask<KvCacheClient::Fragments> KvCacheClient::ecEncode(KvExecutionContextWrapper &context,
                                                            uint64_t length,
                                                            const EncodingArgs &encodingArgs,
                                                            net::RDMABuf buffer,
                                                            std::optional<ChecksumInfo> *logicalCrc) {
  if (buffer.isCuda()) {
    Result<Fragments> result = makeError(StatusCode::kUnknown);
    co_await context.onGpu([&] { result = encodeCuda(length, encodingArgs, buffer, logicalCrc); });
    co_return result;
  }
  auto parityBufs = storage::client::blob::tailParityBufs(encodingArgs, length, buffer);
  CO_RETURN_ON_ERROR(parityBufs);
  co_return storage::client::blob::encodeFragments(encodingArgs,
                                                   length,
                                                   buffer,
                                                   std::move(*parityBufs),
                                                   ChecksumType::CRC32C);
}

// ============================================================================
// injectGcChunkForTest — test-only helper to inject GcChunk state
// Bypasses writeEC's fail-fast chain availability check, allowing tests to set up
// GcChunk residual state directly without depending on real EC write failures.
// When deleteMetaChunk=true, atomically deletes MetaChunk + creates GcChunk,
// simulating remove step 1 without EC cleanup (no stop/restart needed).
// ============================================================================

CoTryTask<void> KvCacheClient::injectGcChunkForTest(const std::string &table,
                                                    const KvBlobKey &key,
                                                    bool started,
                                                    bool deleteMetaChunk) {
  auto configResult = validateAndGetConfig(table);
  CO_RETURN_ON_ERROR(configResult);
  auto &config = **configResult;

  auto physicalKey = makePhysicalKey(table, key.key);
  auto routing = txnClient_->getCurrentRoutingInfo();
  auto chainTable = routing->raw()->getChainTable(config.cr_chain_table_id, config.cr_chain_table_version);
  if (!chainTable) {
    co_return MAKE_ERROR_F(StorageClientCode::kRoutingError,
                           "CR chain table not found, tableId={} version={}",
                           config.cr_chain_table_id,
                           config.cr_chain_table_version);
  }
  auto crChainResult = getCRChain(table, key, config, chainTable->chains);
  CO_RETURN_ON_ERROR(crChainResult);
  auto crChainId = crChainResult->chainId;
  auto blobId = blobKeyToChunkId(physicalKey);

  struct Req {
    flat::ChainId chainId;
    ChunkId blobId;
    bool started;
    bool deleteMetaChunk;
  };
  Req req{crChainId, blobId, started, deleteMetaChunk};

  auto results = co_await startTransactions<Req, Void>(
      std::span<Req>{&req, 1},
      [this, &key](KvExecutionContextWrapper &context, Req &r) -> CoTask<Result<Void>> {
        if (r.deleteMetaChunk) {
          // Read MetaChunk to get its etag.
          auto crResult = co_await readCR(context, r.chainId, r.blobId, key, kReadMeta);
          CO_RETURN_ON_ERROR(crResult);
          if (!crResult->meta) {
            co_return makeError(StorageClientCode::kChunkNotFound, "MetaChunk not found");
          }
          auto &meta = *crResult->meta;

          // Atomic: delete MetaChunk + create GcChunk.
          auto gcInfo = KvCacheGcInfo::create(meta.etag, r.started);
          std::vector<UpdateOp> updates;
          updates.reserve(2);
          updates.push_back(context.createRemoveUpdate(r.chainId, r.blobId, KvMetaChunk, meta.etag));
          auto gcOp = context.createInlineWrite(r.chainId,
                                                r.blobId,
                                                KvGcChunk,
                                                gcInfo,
                                                UpdateFlags::FailIfExists,
                                                "",
                                                gcInfo.gcEtag);
          CO_RETURN_ON_ERROR(gcOp);
          updates.push_back(std::move(*gcOp));

          co_await context.multiUpdate({updates.begin(), updates.end()},
                                       false,
                                       context.ioTagCache.injectGcChunk_delMeta);
          if (updates[0].failure()) {
            co_return makeError(updates[0].status());
          }
        } else {
          // Just create GcChunk (no MetaChunk deletion).
          auto gcInfo = KvCacheGcInfo::create(Uuid::random().asString(), r.started);
          auto writeOpResult = context.createInlineWrite(r.chainId,
                                                         r.blobId,
                                                         KvGcChunk,
                                                         gcInfo,
                                                         UpdateFlags::FailIfExists,
                                                         "",
                                                         gcInfo.gcEtag);
          CO_RETURN_ON_ERROR(writeOpResult);
          auto writeOp = std::move(*writeOpResult);
          co_await context.multiUpdate({&writeOp, 1}, false, context.ioTagCache.injectGcChunk);
          if (writeOp.failure()) {
            co_return makeError(writeOp.status());
          }
        }
        co_return Void{};
      },
      [](const Req &r) { return fmt::format("injectGcChunk {}@{}", r.blobId, r.chainId); },
      config,
      KvApiType::kInjectGcChunkForTest,
      /*timeout_us=*/std::nullopt);

  CO_RETURN_ON_ERROR(results[0]);
  co_return Void{};
}

}  // namespace hf3fs::kvcache
