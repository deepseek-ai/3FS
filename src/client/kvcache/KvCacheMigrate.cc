#include <algorithm>
#include <cstring>
#include <fmt/format.h>
#include <folly/Random.h>
#include <folly/logging/xlog.h>
#include <optional>
#include <unordered_set>
#include <vector>

#include "client/kvcache/KvCacheBlobMeta.h"
#include "client/kvcache/KvCacheChainMapping.h"
#include "client/kvcache/KvCacheClient.h"
#include "client/kvcache/KvCacheKey.h"
#include "client/kvcache/Metrics.h"
#include "client/storage/blob/Blob.h"
#include "common/net/ib/RDMABuf.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "common/utils/Uuid.h"
#include "fbs/storage/Common.h"

namespace hf3fs::kvcache {

// Local copy of writeEC's batch-error extraction (the original is file-static in KvCacheWrite.cc).
static Result<Void> migrateBatchRootError(std::span<UpdateOp> updates) {
  Status firstAborted = Status(StatusCode::kOK);
  for (auto &update : updates) {
    if (update.status().isOK()) continue;
    if (update.statusCode() != StorageClientCode::kAbortedByBatch) {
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

// ============================================================================
// migrate — batch migration entry point (converges each blob to its configured layout, either
// direction: implicit ↔ per-blob).
// ============================================================================

CoTask<std::vector<Result<KvMigrateRsp>>> KvCacheClient::migrate(const std::string &table,
                                                                 std::span<KvBlobMigrateReq> reqs,
                                                                 std::optional<uint64_t> timeout_us) {
  auto configResult = validateAndGetConfig(table);
  if (!configResult) {
    std::vector<Result<KvMigrateRsp>> results(reqs.size(), makeError(configResult.error()));
    co_return results;
  }
  auto &config = **configResult;

  // Migrate needs a STABLE, deterministic target per key (computed by the same gate the write path
  // uses, and reused unchanged across transaction retries). The testing-only non-determinism switches
  // break that premise: random_group_id randomizes per-blob group selection (a retry would target a
  // different group); random_mode_select randomizes the implicit/per-blob choice per call. Refuse.
  if (config.per_blob_ec_group &&
      (config.per_blob_ec_group->random_group_id || config.per_blob_ec_group->random_mode_select)) {
    std::vector<Result<KvMigrateRsp>> results(
        reqs.size(),
        MAKE_ERROR_F(StorageClientCode::kInvalidArg,
                     "migrate rejected: per_blob_ec_group has a testing-only non-determinism switch "
                     "on (random_group_id or random_mode_select), table {}",
                     table));
    co_return results;
  }

  const auto &tableTagSet = config.ioTagCaches[static_cast<size_t>(KvApiType::kMigrate)].opTagSet;
  monitor::ScopedLatencyWriter overallLat(overall_latency, tableTagSet);
  num_ops.addSample(1, tableTagSet);
  batch_size.addSample(reqs.size(), tableTagSet);

  // Stable per-key write contexts — persist the EC decision (target group + new etag) across
  // transaction retries so a retry reuses the exact same group/etag (same invariant as writeEC).
  std::vector<BlobWriteCtx> writeCtxs;
  writeCtxs.reserve(reqs.size());
  for (size_t i = 0; i < reqs.size(); i++) {
    writeCtxs.push_back({Uuid::random().asString(), folly::Random::rand32(), std::nullopt, std::nullopt});
  }

  auto results = co_await startTransactions<KvBlobMigrateReq, KvMigrateRsp>(
      reqs,
      [this, &table, &writeCtxs, &reqs](KvExecutionContextWrapper &context,
                                        KvBlobMigrateReq &req) -> CoTask<Result<KvMigrateRsp>> {
        size_t idx = &req - reqs.data();
        return migrateImpl(context, table, req.key, req.buffer, writeCtxs[idx]);
      },
      [](const KvBlobMigrateReq &r) { return fmt::format("migrate {}", r.key); },
      config,
      KvApiType::kMigrate,
      timeout_us);

  num_blobs.addSample(reqs.size(), tableTagSet);
  for (size_t i = 0; i < results.size(); i++) {
    if (!results[i]) {
      num_failed_blobs.addSample(1, errorTagSet(tableTagSet, results[i].error().code()));
    }
  }
  co_return results;
}

// ============================================================================
// migrateImpl — single blob migration (converges to targetUsePerBlob, either direction)
//
// Invariant exploited for simplicity: migration only relocates when the target chains
// are FULLY DISJOINT from the current chains. That lets us (a) never delete the MetaChunk — the blob
// stays readable on its live group (E_old) throughout, only flipping to the new layout / E_new at the
// atomic commit; and (b) write the new group's fragments with plain FailIfExists onto fresh chains (no
// in-place CAS / chain-overlap handling needed).
//
// Crash/abort safety (the reason a GcChunk IS written before fragments): GC only ever scans GcChunks,
// so any fragment not referenced by a GcChunk leaks forever. Step 2 therefore records the new group in
// an in-progress GcChunk (writer-active, grace-protected) BEFORE writing fragments — exactly how
// writeEC tracks its in-progress write (per-blob target → pendingGroups; implicit target → implicit
// slot, started=false). Because the live MetaChunk is NOT deleted, this GcChunk coexists with Meta(EC);
// the coexistence check only DFATALs on a GcChunk that claims the SAME chains as the live version, so an
// in-progress group on chains DISJOINT from the live version (C_new ∩ C_old = ∅, enforced above) is
// legal in BOTH directions (the implicit-write-in-progress DFATAL only fires when the LIVE version is
// itself implicit). On abort/crash the in-progress tracking is reclaimed by GC (or promoted to
// removingGroups by whoever preempts); only the new group is ever cleaned — E_old (live) is added to
// the residual only AT commit (Step 3, via forCleanup which reads the OLD meta's layout).
// ============================================================================

CoTask<Result<KvMigrateRsp>> KvCacheClient::migrateImpl(KvExecutionContextWrapper &context,
                                                        const std::string &table,
                                                        const KvBlobKey &key,
                                                        net::RDMABuf buffer,
                                                        BlobWriteCtx &writeCtx) {
  const auto &config = context.config;
  CO_RETURN_ON_ERROR(key.validate());

  // Target layout for this key — the same deterministic gate the write path uses (decideEcWrite).
  // No random_mode_select hatch here: migration must converge to a deterministic target.
  bool targetUsePerBlob =
      config.per_blob_ec_group.has_value() &&
      shouldUsePerBlobEc(key.key, key.root, config.per_blob_ec_group->root_ratio, config.per_blob_ec_group->key_ratio);

  auto physicalKey = makePhysicalKey(table, key.key);
  auto crChainResult = getCRChain(table, key, config, *context.crChains);
  CO_RETURN_ON_ERROR(crChainResult);
  auto crChainId = crChainResult->chainId;
  auto crChainIdx = crChainResult->index;
  auto blobId = blobKeyToChunkId(physicalKey);
  auto &newEtag = writeCtx.etag;

  // Step 0: read current state (meta + gc only).
  auto crResult = co_await readCR(context, crChainId, blobId, key, kReadMeta | kReadGc);
  CO_RETURN_ON_ERROR(crResult);
  auto &meta = crResult->meta;
  auto &gcInfo = crResult->gcInfo;

  // Precondition: a missing or non-EC blob has nothing to migrate.
  if (!meta || meta->storageType != StorageType::EC) {
    co_return KvMigrateRsp{KvMigrateRsp::Outcome::kSkippedNotEc, std::nullopt};
  }

  // Retry detection: our own previous attempt may have already committed (response lost). newEtag is a
  // fresh Uuid stable across this migrate()'s transaction retries, so a blob carrying it was committed
  // by us — it is already at the target group. Return success idempotently. (A pre-existing blob's etag
  // can never equal our freshly minted newEtag.)
  if (meta->etag == newEtag) {
    co_return KvMigrateRsp{KvMigrateRsp::Outcome::kMigrated, std::move(meta)};
  }

  bool resumeWrite = false;
  if (gcInfo) {
    // Resume only if the in-progress GcChunk is OUR own write in the EXACT shape we target: per-blob →
    // a pendingGroup tagged newEtag matching our persisted group's chain batch; implicit → the implicit
    // slot tagged newEtag. etag uniqueness makes a wrong-shape/wrong-group match impossible, so
    // writeInProgressBy DFATALs and returns false on it → we skip rather than resume on a bad GcChunk.
    const KvCacheEcGroup *expectedGroup = writeCtx.ecDecision ? &writeCtx.ecDecision->group : nullptr;
    if (gcInfo->writeInProgressBy(newEtag, targetUsePerBlob, expectedGroup)) {
      // Our own previous attempt's in-progress GcChunk (newEtag is stable across this migrate()'s
      // transaction retries). Resume: reuse its gcEtag, skip the Step 2 create, re-write fragments
      // idempotently (writeECFragments treats "already exists with our etag" as success). The prior
      // attempt must have persisted its decision into writeCtx.
      resumeWrite = true;
      XLOGF_IF(DFATAL, !writeCtx.ecDecision, "migrate resume without a persisted ecDecision, key={}", key);
    } else {
      // A foreign writer/migration is active, or a cleanup-pending residual is present. Don't migrate
      // now (keeps the flow simple); GC settles it and a later round retries this key. A leftover
      // in-progress GcChunk from a crashed prior migrate() call (different newEtag) lands here too —
      // its fragments are reclaimed by GC, then a later round re-migrates from a clean state.
      num_pbmigrate_skipped_active_writer.addSample(1, context.ioTagCache.opTagSet);
      co_return KvMigrateRsp{KvMigrateRsp::Outcome::kSkippedActiveWriter, std::nullopt};
    }
  }

  const ETag oldEtag = meta->etag;

  // Resolve the current chains (C_old) for the disjointness check (handles implicit & per-blob meta).
  auto oldGroupResult = resolveReadEcGroup(crChainId, *meta);
  CO_RETURN_ON_ERROR(oldGroupResult);
  auto &oldChains = oldGroupResult->chains;

  // Allocate the target group ONCE, persisted across retries (same as writeEC's ecDecision). per-blob
  // target → allocate from the per_blob_ec_group config; implicit target → synthesize from the live
  // CrEcMapping (k/encoding from the mapping, ecOffset from the seed), exactly like a fresh implicit
  // write (decideEcWrite).
  if (!writeCtx.ecDecision) {
    auto groupResult = targetUsePerBlob ? allocatePerBlobEcGroup(config, key.key, crChainIdx, writeCtx.ecOffsetSeed)
                                        : buildImplicitEcGroup(crChainId, /*meta=*/nullptr, writeCtx.ecOffsetSeed);
    CO_RETURN_ON_ERROR(groupResult);
    writeCtx.ecDecision = EcWriteDecision{targetUsePerBlob, std::move(*groupResult)};
  }
  const auto &newGroup = writeCtx.ecDecision->group;
  auto newChainsResult = resolveEcGroupChains(newGroup);
  CO_RETURN_ON_ERROR(newChainsResult);
  auto &newChains = *newChainsResult;

  // Consistency / disjointness check — compares the blob's CURRENT chains against the EXPECTED target
  // group's chains (this is how "is the blob already on the right group?" is answered, covering both
  // implicit↔per-blob direction changes AND per-blob→per-blob relocations to a re-configured group):
  //   identical set → already on the expected group, nothing to do (kSkippedIdentical);
  //   any overlap   → can't safely relocate in place, skip (counted);
  //   disjoint      → relocate. Set comparison ignores ecOffset (it only rotates fragment order within
  //   the same chains), so a differing offset on the same group is correctly treated as identical.
  std::unordered_set<flat::ChainId> oldSet;
  for (size_t i = 0; i < oldChains.size(); i++) oldSet.insert(oldChains[i]);
  size_t intersection = 0;
  for (size_t i = 0; i < newChains.size(); i++) {
    if (oldSet.count(newChains[i])) intersection++;
  }
  if (intersection == newChains.size() && newChains.size() == oldChains.size()) {
    co_return KvMigrateRsp{KvMigrateRsp::Outcome::kSkippedIdentical, std::move(meta)};
  }
  if (intersection > 0) {
    num_pbmigrate_skipped_overlap.addSample(1, context.ioTagCache.opTagSet);
    co_return KvMigrateRsp{KvMigrateRsp::Outcome::kSkippedOverlap, std::move(meta)};
  }

  // Fail-fast: ensure the target chains are available before doing read/encode work.
  CO_RETURN_ON_ERROR(checkEcChainsAvailable(context, newChains, crChainId, key));

  // The caller's single buffer serves BOTH the EC read of the current fragments AND the in-place
  // re-encode into the new layout, so it must hold the larger of the two fragment layouts. readEC
  // needs oldFragmentLen*(oldK+oldM); the new encode needs newFragmentLen*(newK+newM). We do NOT
  // allocate here — an undersized buffer is the caller's error.
  auto oldK = oldGroupResult->group.ecDataFragments;
  auto oldM = oldGroupResult->group.ecParityFragments;
  auto oldFragmentLen = meta->fragmentLength(oldK);
  auto newEncodingArgs = newGroup.encodingArgs();
  auto newK = newGroup.ecDataFragments;
  auto newM = newGroup.ecParityFragments;
  auto newFragmentLen = (uint32_t)(ALIGN_UPPER(meta->length, newK) / newK);
  uint64_t readNeed = (uint64_t)oldFragmentLen * (oldK + oldM);
  uint64_t writeNeed = (uint64_t)newFragmentLen * (newK + newM);
  uint64_t needed = std::max(readNeed, writeNeed);
  if (!buffer || buffer.size() < needed) {
    co_return makeError(
        StorageClientCode::kInvalidArg,
        fmt::format("migrate buffer too small for key {}: {} < {}", key, buffer ? buffer.size() : 0, needed));
  }

  // Step 0 (cont.): read + decode the original data via the existing EC read path. readEC lays the
  // decoded data out contiguously at buffer.ptr()[0, meta->length).
  CO_RETURN_ON_ERROR(co_await readEC(context, crChainId, blobId, key, *meta, buffer));

  // Step 1: re-encode the original data for the new group, IN PLACE in the same buffer — the decoded
  // data already sits at buffer.ptr()[0, meta->length), exactly where ecEncode expects it, so no copy
  // is needed. ecEncode zeroes the padding tail of the last data fragment.
  auto fragments = ecEncode(meta->length, newEncodingArgs, buffer);
  CO_RETURN_ON_ERROR(fragments);

  // Step 2: record the in-progress migration in a GcChunk BEFORE writing any fragment. GC only scans
  // GcChunks, so an untracked fragment leaks forever — this GcChunk is what makes the new group
  // reclaimable if we abort/crash before commit. Unlike writeEC we do NOT delete the MetaChunk: the
  // blob stays readable on its live group (E_old) throughout, so the GcChunk tracks ONLY the new group
  // (E_old is added to the residual at commit — see Step 3). The tracking shape mirrors the target
  // (per-blob → pendingGroups; implicit → implicit slot started=false) and, on takeover/abort, is
  // promoted to a removingGroup / implicit-cleanable and cleaned (never touching E_old).
  KvCacheGcInfo inProgressGc;
  if (resumeWrite) {
    // Our own prior Step 2 already created it (sanity-checked at the resume decision in Step 0) — adopt
    // the on-disk GcChunk as-is (its gcEtag is the live one we CAS against) and skip the create.
    inProgressGc = *gcInfo;
  } else {
    inProgressGc = KvCacheGcInfo::forMigrationInProgress(newEtag, newGroup, targetUsePerBlob);
    auto gcOp = context.createInlineWrite(crChainId,
                                          blobId,
                                          KvGcChunk,
                                          inProgressGc,
                                          UpdateFlags::FailIfExists,
                                          "",
                                          inProgressGc.gcEtag);
    CO_RETURN_ON_ERROR(gcOp);
    auto op = std::move(*gcOp);
    co_await context.multiUpdate({&op, 1}, false, context.ioTagCache.migrate_start);
    if (!op.status()) {
      // FailIfExists failed → a concurrent writer/migration created a GcChunk between our Step 0 read
      // and now. Return the error; the transaction retry re-reads and skips/resumes accordingly.
      num_pbmigrate_failed.addSample(1, context.ioTagCache.opTagSet);
      co_return makeError(op.status());
    }
  }

  // Step 2 (cont.): write the new group's fragments to the (fresh, disjoint) target chains with
  // FailIfExists. ownGcEtag ties the rare round-2 ownership check to our in-progress GcChunk.
  auto writeResult = co_await writeECFragments(context,
                                               crChainId,
                                               blobId,
                                               newEtag,
                                               std::move(*fragments),
                                               newChains,
                                               /*expectedTags=*/{},  // C_new disjoint from C_old → all fresh
                                               inProgressGc.gcEtag,
                                               key);
  if (!writeResult) {
    num_pbmigrate_failed.addSample(1, context.ioTagCache.opTagSet);
    co_return makeError(writeResult.error());
  }

  // Step 3: atomic commit — flip MetaChunk from E_old to the new layout / E_new (CAS on E_old) and CAS
  // the in-progress GcChunk into a residual that now marks the OLD fragments (E_old, just made stale)
  // for cleanup. forCleanup reads the OLD meta's layout, so it records the correct residual for either
  // direction (old implicit → implicit-cleanable slot; old per-blob → removingGroups). The residual has
  // no active writer, so it legally coexists with the committed Meta(EC). The new group's in-progress
  // tracking is dropped — it is now live in the committed meta.
  KvCacheBlobMeta newMeta = *meta;  // preserve length/checksum/parentKey/userAttrs/root/depth
  if (targetUsePerBlob) {
    // Leave the committed group's etag empty: reads fall back to meta.etag (= newEtag after commit),
    // which is exactly the etag the new fragments were written under. The per-group etag is reserved
    // for future divergence (see KvCacheEcGroup::etag).
    newMeta.ec_groups = {newGroup};
  } else {
    // Reverse: an implicit blob. Clear ec_groups and mirror the new implicit group's layout into the
    // implicit fields so reads can synthesize it from the CrEcMapping (see buildImplicitEcGroup(meta)).
    newMeta.ec_groups.clear();
    newMeta.implicitEncoding = newGroup.ecEncoding;
    newMeta.implicitDataFragments = newGroup.ecDataFragments;
    newMeta.implicitEcOffset = newGroup.ecOffset;
  }

  // forCleanup on the OLD meta → old implicit blob: create(E_old, started=true); old per-blob blob:
  // removingGroups(old groups). Either way a legal Meta(EC)+GcChunk residual with no active writer.
  KvCacheGcInfo commitGc = KvCacheGcInfo::forCleanup(*meta, std::nullopt);

  {
    std::vector<UpdateOp> updates;
    auto metaOp = context.createInlineWrite(crChainId, blobId, KvMetaChunk, newMeta, UpdateFlags{}, oldEtag, newEtag);
    CO_RETURN_ON_ERROR(metaOp);
    updates.push_back(std::move(*metaOp));

    auto gcOp = context.createInlineWrite(crChainId,
                                          blobId,
                                          KvGcChunk,
                                          commitGc,
                                          UpdateFlags{},
                                          inProgressGc.gcEtag,
                                          commitGc.gcEtag);
    CO_RETURN_ON_ERROR(gcOp);
    updates.push_back(std::move(*gcOp));

    co_await context.multiUpdate({updates.begin(), updates.end()}, false, context.ioTagCache.migrate_commit);
    auto commitErr = migrateBatchRootError({updates.begin(), updates.end()});
    if (!commitErr) {
      // Preempted by a concurrent overwrite/remove/migration (MetaChunk CAS or GcChunk CAS failed).
      // The multiUpdate is atomic, so our in-progress GcChunk (pendingGroup = new group) survives —
      // the new fragments stay tracked and are reclaimed by the GC scan after the grace period, OR
      // were already promoted to removingGroups by whoever preempted us. No orphan leak either way.
      num_pbmigrate_failed.addSample(1, context.ioTagCache.opTagSet);
      co_return makeError(commitErr.error());
    }
  }

  // Step 4: best-effort cleanup of the old fragments. Disjoint chains guarantee this never touches the
  // new group; failure leaves the residual GcChunk for the background GC scan.
  IGNORE_RESULT(co_await cleanupGcChunk(context, crChainId, blobId, commitGc));

  num_pbmigrate_done.addSample(1, context.ioTagCache.opTagSet);
  newMeta.etag = newEtag;
  co_return KvMigrateRsp{KvMigrateRsp::Outcome::kMigrated, std::move(newMeta)};
}

}  // namespace hf3fs::kvcache
