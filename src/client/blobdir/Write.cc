#include <algorithm>
#include <cstring>
#include <folly/Math.h>
#include <folly/logging/xlog.h>
#include <limits>
#include <span>
#include <vector>

#include "client/blobdir/Internal.h"
#include "client/blobdir/MutationGuard.h"
#include "client/blobdir/PutSession.h"
#include "client/storage/StorageClientImpl.h"
#include "common/monitor/Recorder.h"

// The write side of BlobDirectory: the put path (beginPut / PutSession) and
// its chunk-granular primitives (putDataChunk, extendChunks, putIndexRecord). Committed
// data is never touched. Writers remove their markers after confirmed success;
// data/index deletions live in Remove.cc.

namespace hf3fs::blobdir {
namespace {

// Protocol-health signals of the commit point:
// - cas_conflict: one conflicted index attempt — another
//   writer rebound the name between our CAS arm and the write; same-name churn rate.
// - lost_response: a conflict that turned out to be the echo of our own earlier attempt
//   landing with a lost response — committed idempotently; tracks storage-path retries.
// - uncertain: a commit sealed with unknown outcome (the scene left for the scrub
//   set-diff) — together with cleanup_failed the upper bound on garbage generation.
monitor::CountRecorder commitCasConflict{"blob_dir.commit.cas_conflict"};
monitor::CountRecorder commitLostResponse{"blob_dir.commit.lost_response"};
monitor::CountRecorder commitUncertain{"blob_dir.commit.uncertain"};
monitor::CountRecorder commitSuperseded{"blob_dir.commit.superseded"};

// Committed blob sizes, sampled on Published only.
monitor::DistributionRecorder commitBlobSize{"blob_dir.commit.blob_size"};

}  // namespace

CoTryTask<BlobDirectory::PutSession> BlobDirectory::beginPut(const flat::UserInfo &userInfo,
                                                             meta::InodeId dirId,
                                                             const meta::Layout &layout,
                                                             std::string_view name,
                                                             PutMode mode,
                                                             std::optional<BlobAttr> existingGeneration,
                                                             bool enableCommitMarker,
                                                             std::optional<meta::Layout> dataLayout) {
  if (existingGeneration && existingGeneration->versionedETag()) {
    if (mode == PutMode::kReplaceIfMatchOrCreate) {
      co_return makeError(StatusCode::kNotSupported, "cannot replace a blob with a versioned etag");
    }
    existingGeneration.reset();  // An unconditional put may have a stale hint. Check the actual index at commit.
  }
  if (mode == PutMode::kReplaceIfMatchOrCreate &&
      (!existingGeneration || existingGeneration->putUuid == Uuid::zero())) {
    co_return makeError(StatusCode::kInvalidArg, "conditional replacement requires an existing generation");
  }
  auto index = resolveIndex(dirId, layout, name);  // also validates the name and layout
  CO_RETURN_ON_ERROR(index);
  if (dataLayout && *dataLayout == layout) {
    dataLayout.reset();  // the index layout is never recorded
  }
  if (dataLayout) {
    CO_RETURN_ON_ERROR(detail::validateDataLayout(*dataLayout));
    // The record must fit the inline index chunk even at the largest blob length.
    const auto recordSize =
        serde::serializeBytes(detail::makeIndex(uint64_t(kMaxDataChunks) * dataLayout->chunkSize, dataLayout)).size();
    if (recordSize > kIndexChunkSize) {
      co_return makeError(StatusCode::kInvalidArg,
                          fmt::format("blob data layout record of {} bytes is too large", recordSize));
    }
  }
  // commit()'s data phase leases chunk 0's staging from the directory's pool — reject at
  // open instead of failing the eventual commit. Any buffer size works: a chunk 0 larger
  // than one buffer is written through it in pieces (commitDataPhase).
  if (!stagingPool_) {
    co_return makeError(StatusCode::kInvalidArg, "blob put requires a staging buffer pool");
  }
  co_return PutSession(*this,
                       userInfo,
                       dirId,
                       layout,
                       std::string(name),
                       mode,
                       std::move(existingGeneration),
                       enableCommitMarker,
                       std::move(dataLayout));
}

BlobDirectory::PutSession::PutSession(BlobDirectory &dir,
                                      flat::UserInfo userInfo,
                                      meta::InodeId dirId,
                                      meta::Layout layout,
                                      std::string name,
                                      PutMode mode,
                                      std::optional<BlobAttr> existingGeneration,
                                      bool enableCommitMarker,
                                      std::optional<meta::Layout> dataLayout)
    : dir_(&dir),
      userInfo_(std::move(userInfo)),
      dirId_(dirId),
      layout_(std::move(layout)),
      dataLayout_(std::move(dataLayout)),
      name_(std::move(name)),
      mode_(mode),
      existingGeneration_(std::move(existingGeneration)),
      enableCommitMarker_(enableCommitMarker) {}

void BlobDirectory::PutSession::seal() {
  closed_ = true;
  chunk0Buf_ = std::vector<uint8_t>{};  // clear() would retain capacity until RELEASE
}

CoTask<void> BlobDirectory::PutSession::closeAndCleanup() {
  // Guard the safety rule mechanically: every terminal state sets closed_
  // (committed, failed, aborted, uncertain commit), so cleaning up a closed session
  // could delete a live generation's data — refuse and report the bug.
  if (closed_) {
    XLOGF(DFATAL, "BUG: blob {}/{} cleanup requested on a closed put session", dirId_, name_);
    co_return;
  }
  seal();
  if (length_ == 0) {
    co_return;  // nothing was ever written: no data chunks can exist
  }
  co_await dir_->cleanupGeneration(userInfo_, dirId_, layout_, dataLayout_, name_, putUuid_, length_);
  co_return;
}

CoTryTask<void> BlobDirectory::PutSession::write(uint64_t offset,
                                                 uint8_t *data,
                                                 size_t size,
                                                 storage::client::IOBuffer *buffer) {
  auto guard = detail::recordOp("put_write");
  auto result = co_await writeImpl(offset, data, size, buffer);
  guard.reportWithCode(getStatusCode(result));
  co_return result;
}

CoTryTask<void> BlobDirectory::PutSession::writeImpl(uint64_t offset,
                                                     uint8_t *data,
                                                     size_t size,
                                                     storage::client::IOBuffer *buffer,
                                                     bool deferChunk0) {
  const uint32_t chunkSize = dataLayout().chunkSize;
  if (closed_) {
    co_return makeError(StatusCode::kInvalidArg, fmt::format("blob {}/{} put session is closed", dirId_, name_));
  }
  if (size == 0) {
    co_return Void{};
  }
  // Bound both operands without adding them: a small offset plus a near-SIZE_MAX
  // size can wrap just as a near-UINT64_MAX offset can. Reject before touching data.
  const uint64_t maxLength = uint64_t(kMaxDataChunks) * chunkSize;
  if (offset > maxLength || size > maxLength - offset) {
    co_return makeError(StatusCode::kInvalidArg,
                        fmt::format("blob {}/{} exceeds {} chunks", dirId_, name_, kMaxDataChunks));
  }
  length_ = std::max(length_, offset + size);

  // Split into per-chunk segments: the chunk 0 portion is a local memcpy into the
  // session buffer, every other segment becomes one WriteIO of a single concurrent batch
  // (the segments of one call always target distinct chunks; the storage client groups
  // the IOs by node internally, so they proceed in parallel).
  std::vector<storage::client::WriteIO> ios;
  std::vector<std::pair<uint32_t, uint32_t>> segEnds;  // chunk index → written end, one per IO
  uint64_t cur = offset;
  uint8_t *src = data;
  uint64_t remaining = size;
  while (remaining > 0) {
    const uint32_t index = uint32_t(cur / chunkSize);
    const uint64_t chunkStart = uint64_t(index) * chunkSize;
    const uint32_t chunkOffset = uint32_t(cur - chunkStart);
    const uint32_t segLen = uint32_t(std::min<uint64_t>(remaining, chunkStart + chunkSize - cur));
    // Chunk 0 never leaves write(): it coalesces here and commits together with the
    // index — one atomic batch when the client supports it, the blob backend's whole-
    // chunk direct-EC write otherwise (commit()). Either way the deferral is what makes
    // a single-chunk put a single storage round trip. commitWhole opts out when chunk 0
    // cannot join the index anyway.
    if (index == 0 && deferChunk0) {
      if (chunk0Buf_.size() < cur + segLen) {
        chunk0Buf_.resize(cur + segLen);  // value-initialized growth: holes commit as zeros
      }
      std::memcpy(chunk0Buf_.data() + cur, src, segLen);
    } else {
      auto chunk = resolveData(index);
      if (chunk.hasError()) {  // nothing of this batch went out yet, but earlier calls
                               // may have created chunks — the usual definite-failure
                               // cleanup (layer 1: the index was never attempted)
        co_await closeAndCleanup();
        co_return makeError(chunk.error());
      }
      auto valid = detail::validateMutationChunkId(chunk->second, detail::MutationChunkKind::Data, dirId_);
      if (valid.hasError()) {
        co_await closeAndCleanup();
        co_return makeError(valid.error());
      }
      ios.push_back(
          dir_->storage_->createWriteIO(chunk->first, chunk->second, chunkOffset, segLen, chunkSize, src, buffer));
      segEnds.emplace_back(index, chunkOffset + segLen);
    }
    cur += segLen;
    src += segLen;
    remaining -= segLen;
  }
  if (ios.empty()) {
    co_return Void{};
  }

  auto batch = co_await dir_->storage_->batchWrite(std::span(ios.data(), ios.size()), userInfo_);
  if (!batch.hasError()) {
    for (const auto &io : ios) {
      if (io.result.lengthInfo.hasError()) {
        batch = makeError(io.result.lengthInfo.error());
        break;
      }
    }
  }
  if (batch.hasError()) {
    // Cleanup before the commit point is always safe: the index was never attempted, so
    // this generation can never become visible (layer 1). A late-landing write of
    // this batch only recreates garbage that the scrub set-diff reclaims.
    co_await closeAndCleanup();
    co_return batch;
  }
  for (const auto &[index, end] : segEnds) {
    auto &recorded = dataEnds_[index];
    recorded = std::max(recorded, end);
  }
  co_return Void{};
}

CoTryTask<void> BlobDirectory::PutSession::completeDataChunks() {
  const uint32_t chunkSize = dataLayout().chunkSize;
  // Chunks >= 1: zero-extend to the exact slice length, materializing hole-only chunks,
  // so every chunk the index promises exists in full before the commit. Chunk 0 is
  // not written here — it commits together with the index (commit()). Data geometry per
  // Chunk i covers blob bytes [i·chunkSize, (i+1)·chunkSize).
  //
  // Batched: a sparse put can owe up to kMaxDataChunks − 1 extensions, and one RPC round
  // trip each would put hours on the commit path — ops go out through extendChunks in
  // groups (the client batches per node and runs them concurrently); the group size only
  // bounds the op vector, not the parallelism.
  constexpr size_t kExtendBatch = 4096;
  const uint64_t numChunks = folly::divCeil(length_, uint64_t(chunkSize));
  std::vector<storage::client::TruncateChunkOp> ops;
  for (uint64_t i = 1; i < numChunks; i++) {
    const auto slice = uint32_t(std::min<uint64_t>(chunkSize, length_ - i * chunkSize));
    auto it = dataEnds_.find(uint32_t(i));
    if (it != dataEnds_.end() && it->second >= slice) {
      continue;
    }
    auto chunk = resolveData(uint32_t(i));
    CO_RETURN_ON_ERROR(chunk);
    ops.push_back(
        dir_->storage_->createTruncateOp(chunk->first, chunk->second, slice, chunkSize, true /*onlyExtendChunk*/));
    if (ops.size() >= kExtendBatch) {
      CO_RETURN_ON_ERROR(co_await dir_->extendChunks(userInfo_, dirId_, ops));
      ops.clear();
    }
  }
  if (!ops.empty()) {
    CO_RETURN_ON_ERROR(co_await dir_->extendChunks(userInfo_, dirId_, ops));
  }
  co_return Void{};
}

CoTryTask<BlobDirectory::PutSession::CommitResult> BlobDirectory::PutSession::commit(PreIndexCheck preIndexCheck) {
  co_return co_await recordCommit(commitImpl(std::move(preIndexCheck), std::nullopt));
}

CoTryTask<BlobDirectory::PutSession::CommitResult> BlobDirectory::PutSession::commitWhole(
    uint8_t *data,
    size_t size,
    storage::client::IOBuffer *buffer,
    PreIndexCheck preIndexCheck) {
  co_return co_await recordCommit(commitWholeImpl(data, size, buffer, std::move(preIndexCheck)));
}

CoTryTask<BlobDirectory::PutSession::CommitResult> BlobDirectory::PutSession::recordCommit(
    CoTryTask<CommitResult> commit) {
  auto guard = detail::recordOp("commit");
  auto result = co_await std::move(commit);
  guard.reportWithCode(getStatusCode(result));
  if (!result.hasError() && std::holds_alternative<Published>(*result)) {
    commitBlobSize.addSample(length_);
  }
  co_return result;
}

CoTryTask<BlobDirectory::PutSession::CommitResult> BlobDirectory::PutSession::commitWholeImpl(
    uint8_t *data,
    size_t size,
    storage::client::IOBuffer *buffer,
    PreIndexCheck preIndexCheck) {
  if (closed_ || length_ != 0) {
    co_return makeError(StatusCode::kInvalidArg, fmt::format("blob {}/{} put session is not fresh", dirId_, name_));
  }
  std::optional<storage::client::IOBuffer> chunk0View;
  if (size > 0) {
    const uint32_t chunkSize = dataLayout().chunkSize;
    const auto len0 = uint32_t(std::min<uint64_t>(size, chunkSize));
    auto data0 = resolveData(0);
    CO_RETURN_ON_ERROR(data0);
    auto index = dir_->resolveIndex(dirId_, layout_, name_);
    CO_RETURN_ON_ERROR(index);
    if (data0->first == index->first && dir_->combinedCommitEligible(len0, chunkSize)) {
      // Chunk 0 joins the index batch straight from the caller's memory (one round trip
      // for a one-chunk blob); only the rest is written now.
      auto view = buffer->subrange(data - buffer->data(), len0);
      if (!view) {
        co_return makeError(StatusCode::kInvalidArg, "blob chunk 0 lies outside its buffer");
      }
      chunk0View.emplace(std::move(view));
      CO_RETURN_ON_ERROR(co_await writeImpl(len0, data + len0, size - len0, buffer));
      length_ = size;
    } else {
      // Chunk 0 cannot join the index: write it with the other chunks rather than in a
      // round trip of its own.
      CO_RETURN_ON_ERROR(co_await writeImpl(0, data, size, buffer, false /*deferChunk0*/));
    }
  }
  co_return co_await commitImpl(std::move(preIndexCheck), std::move(chunk0View));
}

CoTryTask<BlobDirectory::PutSession::CommitResult> BlobDirectory::PutSession::commitImpl(
    PreIndexCheck preIndexCheck,
    std::optional<storage::client::IOBuffer> chunk0View) {
  if (closed_) {
    co_return makeError(StatusCode::kInvalidArg, fmt::format("blob {}/{} put session is closed", dirId_, name_));
  }

  auto chunk0 = co_await commitDataPhase(std::move(chunk0View));
  CO_RETURN_ON_ERROR(chunk0);

  if (preIndexCheck) {
    // the caller's commit-point gate, after the (possibly long) data phase and before
    // anything conditional went out: a refusal here is a definite pre-index failure —
    // the generation can never become visible, cleanup is safe (layer 1)
    if (auto checked = co_await preIndexCheck(); checked.hasError()) {
      chunk0->reset();
      co_await closeAndCleanup();
      co_return makeError(std::move(checked.error()));
    }
  }

  auto committed = co_await commitIndex(*chunk0);
  CO_RETURN_ON_ERROR(committed);
  chunk0->reset();  // the index commit was the lease's last user (fused path);
                    // don't hold the pool slot through the displaced cleanup

  if (auto *published = std::get_if<Published>(&*committed);
      published && published->displaced && published->displaced->putUuid != putUuid_) {
    co_await dir_->cleanupGeneration(userInfo_,
                                     dirId_,
                                     layout_,
                                     published->displaced->dataLayout,
                                     name_,
                                     published->displaced->putUuid,
                                     published->displaced->length);
  }
  if (!std::holds_alternative<Published>(*committed) && length_ != 0) {
    // commitIndex sealed the session: nothing can publish this generation again.
    // The observed versions belong to their actual replacers/deleters to clean.
    co_await dir_->cleanupGeneration(userInfo_, dirId_, layout_, dataLayout_, name_, putUuid_, length_);
  }
  co_return std::move(*committed);
}

CoTryTask<std::optional<BlobDirectory::Chunk0Commit>> BlobDirectory::PutSession::commitDataPhase(
    std::optional<storage::client::IOBuffer> chunk0View) {
  const uint32_t chunkSize = dataLayout().chunkSize;
  auto dataDone = co_await completeDataChunks();
  if (dataDone.hasError()) {
    co_await closeAndCleanup();  // pre-commit: cleanup is safe
    co_return makeError(dataDone.error());
  }

  if (length_ == 0 || dataEnds_.contains(0)) {
    // An empty blob has no data phase — the commit is index-only, and the index record
    // rides the RPC inline: no staging lease at all. commitWhole may have written chunk 0
    // with the other chunks already.
    co_return std::nullopt;
  }

  const auto len0 = uint32_t(std::min<uint64_t>(length_, chunkSize));
  auto staging = std::move(chunk0View);
  if (!staging) {
    // One transient staging lease from the directory's pool for chunk 0's RDMA payload —
    // the only registered memory the session touches (the index record rides the RPC
    // inline).
    auto stagingBuf = co_await dir_->stagingPool_->allocate();
    if (!stagingBuf.valid()) {
      co_await closeAndCleanup();  // pre-commit and client-local: cleanup is safe
      co_return makeError(StorageClientCode::kMemoryError, "failed to allocate commit staging from the buffer pool");
    }
    staging.emplace(stagingBuf);
    // len0 ≥ chunk0Buf_.size(): the resize zero-fills unwritten holes and the tail.
    chunk0Buf_.resize(len0);
    const auto pieceSize = uint32_t(std::min<uint64_t>(stagingBuf.size(), len0));
    if (pieceSize < len0) {
      // Chunk 0 exceeds one staging buffer: write it out now, piece by piece through the
      // single lease (like the merge writes of chunks >= 1), before any index attempt.
      // The commit batch then carries only the index, and a full chunk 0 forgoes the
      // blob backend's direct-EC write (CR form, converted later by the ec_worker).
      for (uint32_t off = 0; off < len0; off += pieceSize) {
        const auto len = std::min(pieceSize, len0 - off);
        std::memcpy(staging->data(), chunk0Buf_.data() + off, len);
        // writeImpl closes and cleans this generation on failure (pre-index: safe).
        CO_RETURN_ON_ERROR(co_await writeImpl(off, staging->data(), len, &*staging, false /*deferChunk0*/));
      }
      co_return std::nullopt;
    }
    // Stage chunk 0 once (its content is generation-fixed; the index retry loop never
    // restages it).
    std::memcpy(staging->data(), chunk0Buf_.data(), len0);
  }
  auto resolved = resolveData(0);
  auto index = dir_->resolveIndex(dirId_, layout_, name_);
  if (resolved.hasError() || index.hasError()) {
    co_await closeAndCleanup();  // pre-commit and client-local: cleanup is safe
    co_return makeError(resolved.hasError() ? resolved.error() : index.error());
  }
  // The atomic batch is single-chain: a recorded data layout places chunk 0 by the uuid.
  if (resolved->first == index->first && dir_->combinedCommitEligible(len0, chunkSize)) {
    // Keep the staged payload alive until all index attempts have completed.
    co_return std::optional(Chunk0Commit{std::move(resolved->second), chunkSize, len0, std::move(*staging)});
  }

  // Write chunk 0 exactly once (a direct EC flush or another chain), before any index
  // attempt. Release staging when leaving this phase so a CAS retry cannot rewrite the
  // data through the raw client.
  auto flushed = co_await dir_->putDataChunk(userInfo_,
                                             dirId_,
                                             resolved->first,
                                             resolved->second,
                                             chunkSize,
                                             staging->data(),
                                             len0,
                                             &*staging);
  if (flushed.hasError()) {
    co_await closeAndCleanup();  // pre-commit: the index was never attempted
    co_return makeError(flushed.error());
  }
  co_return std::nullopt;
}

CoTryTask<BlobDirectory::PutSession::CommitResult> BlobDirectory::PutSession::commitIndex(
    std::optional<Chunk0Commit> &chunk0) {
  auto result = co_await commitIndexWithRetry(chunk0);
  if (result.hasError() && !closed_) {
    // Only definite failures reach cleanup; the retry loop seals uncertain outcomes.
    chunk0.reset();
    co_await closeAndCleanup();
  }
  seal();
  co_return result;
}

CoTryTask<BlobDirectory::PutSession::CommitResult> BlobDirectory::PutSession::commitIndexWithRetry(
    std::optional<Chunk0Commit> &chunk0) {
  auto index = dir_->resolveIndex(dirId_, layout_, name_);
  CO_RETURN_ON_ERROR(index);
  const auto &[indexChainId, indexId] = *index;

  // A caller's hint only seeds the CAS. A generation observed present DURING this
  // commit can additionally witness a concurrent mutation: if it changes, our
  // unconditional put can be ordered immediately before the change and omitted.
  // An absent -> present transition alone cannot witness this (the creator may be
  // O_EXCL). The normal etag-carrying path needs at most two index attempts.
  std::optional<BlobAttr> observedGeneration;  // UUID and length of the physical CAS predecessor
  std::optional<Uuid> observedDuringCommit;
  if (mode_ != PutMode::kFailIfExists && existingGeneration_) {
    observedGeneration = *existingGeneration_;
  }
  const auto ownTag = detail::generationTag(putUuid_);
  auto commitMarker = enableCommitMarker_ ? std::optional(commitMarkerChunkId(dirId_, putUuid_)) : std::nullopt;
  int64_t mtimeUs = std::max<int64_t>(1, UtcClock::now().toMicroseconds());
  for (uint32_t attempt = 0;; attempt++) {
    // Replays of one CAS arm carry the same timestamp. A definite rejection may
    // reveal a newer predecessor whose mtime the next replacement must advance.
    if (observedGeneration && observedGeneration->timestamp.toMicroseconds() >= mtimeUs) {
      const auto previous = observedGeneration->timestamp.toMicroseconds();
      if (previous == std::numeric_limits<int64_t>::max()) {
        co_return makeError(StatusCode::kInvalidArg, "cannot advance blob mtime beyond the timestamp range");
      }
      mtimeUs = previous + 1;
    }
    const auto expectedTag = observedGeneration ? detail::generationTag(observedGeneration->putUuid) : storage::ETag{};
    auto committed = co_await dir_->putIndexRecord(userInfo_,
                                                   dirId_,
                                                   indexChainId,
                                                   indexId,
                                                   putUuid_,
                                                   length_,
                                                   mtimeUs,
                                                   dataLayout_,
                                                   expectedTag,
                                                   chunk0 ? &*chunk0 : nullptr,
                                                   commitMarker);
    if (committed.hasError()) {
      // Transport/independent data errors and batch-abort echoes cannot prove that
      // an earlier storage attempt did not commit. Seal to prevent outer cleanup.
      commitUncertain.addSample(1);
      seal();
      co_return makeError(committed.error());
    }
    if (!committed->has_value()) {
      // A fresh commit and the marker's AlreadyExists have the same success semantics.
      // Only definite index rejections advance observedGeneration between attempts.
      seal();
      chunk0.reset();
      if (commitMarker) {
        co_await cleanupCommitMarker(indexChainId, *commitMarker);
      }
      publishedMtime_ = UtcTime::fromMicroseconds(mtimeUs);
      co_return CommitResult(Published{observedGeneration});
    }

    commitCasConflict.addSample(1);
    auto &winnerTag = **committed;
    // An echo of our UUID acknowledges this put, whether exact or extended with a
    // revision sequence appended to our generation after a lost response.
    if (winnerTag.inner.starts_with(ownTag.inner)) {
      commitLostResponse.addSample(1);
      publishedMtime_ = UtcTime::fromMicroseconds(mtimeUs);
      co_return CommitResult(Published{observedGeneration});
    }
    if (winnerTag.size() == detail::kVersionedETagSize && mode_ != PutMode::kFailIfExists) {
      co_return makeError(StatusCode::kNotSupported, "cannot replace a blob with a versioned etag");
    }
    if (mode_ != PutMode::kReplace) {
      co_return makeError(StorageClientCode::kChunkAlreadyExists, fmt::format("blob {} already exists", indexId));
    }
    if (winnerTag.size() != sizeof(Uuid::data)) {
      auto msg = fmt::format("blob {} invalid etag size {}", indexId, winnerTag.size());
      XLOGF(DFATAL, "{}", msg);
      co_return makeError(StatusCode::kDataCorruption, std::move(msg));
    }

    auto winner = detail::etagUuid(winnerTag);
    if (observedDuringCommit && winner != *observedDuringCommit) {
      commitSuperseded.addSample(1);
      co_return CommitResult(Superseded{*observedDuringCommit, winner});
    }
    if (attempt + 1 >= kMaxCasAttempts) {
      // Keep a defensive bound; exhaustion alone is not evidence of a successful overwrite.
      co_return makeError(StorageClientCode::kBlobCommitNotResolved,
                          fmt::format("blob {} commit unresolved after {} attempts", indexId, kMaxCasAttempts));
    }
    observedDuringCommit = winner;
    // A rejection identifies the current UUID but carries no blob length. Read the
    // inline index before arming a replacement CAS, so successful cleanup always has
    // the length belonging to that CAS predecessor. A read error follows a definite
    // rejection and may safely abandon our generation.
    auto current = co_await dir_->readIndexRecord(userInfo_, indexChainId, indexId);
    CO_RETURN_ON_ERROR(current);
    if (*current && (*current)->putUuid == putUuid_) {
      // Reads only supply cleanup geometry, not commit/supersession evidence.
      // Keep the previous CAS arm so an own-etag echo or receipt confirms success;
      // never turn our own UUID into a predecessor and republish it from a read.
      continue;
    }
    if (*current && (*current)->versionedETag()) {
      co_return makeError(StatusCode::kNotSupported, "cannot replace a blob with a versioned etag");
    }
    observedGeneration = std::move(*current);
  }
}

CoTask<void> BlobDirectory::PutSession::cleanupCommitMarker(flat::ChainId chainId, const storage::ChunkId &markerId) {
  if (detail::validateMutationChunkId(markerId, detail::MutationChunkKind::CommitMarker, dirId_).hasError()) {
    co_return;  // Never delete an invalid id, even during best-effort cleanup.
  }
  auto &client = *dir_->indexStorage_;
  auto remove = client.createRemoveUpdate(chainId, markerId, dir_->rawUpdateFlags());
  auto multiIO = client.createMultiUpdateIO(std::span(&remove, 1));
  auto removed = co_await client.batchMultiUpdate(std::span(&multiIO, 1), userInfo_);
  if (!removed.hasError() && multiIO.failure()) {
    removed = makeError(multiIO.status());
  }
  if (removed.hasError() && !isNotFound(removed.error().code())) {
    // Marker cleanup cannot turn an acknowledged commit into a failure.
    XLOGF(WARN, "blob {}/{} commit marker {} cleanup failed: {}", dirId_, name_, markerId, removed.error());
  }
  co_return;
}

CoTryTask<void> BlobDirectory::PutSession::abort() {
  if (closed_) {
    co_return Void{};  // committed / failed (already cleaned) / uncertain (must not clean)
  }
  if (dataEnds_.empty()) {  // a buffered chunk 0 lives only in local memory before the commit
    seal();
    co_return Void{};
  }
  co_await closeAndCleanup();
  co_return Void{};
}

/* Chunk-granular write primitives */

CoTryTask<std::optional<storage::ETag>> BlobDirectory::putIndexRecord(const flat::UserInfo &userInfo,
                                                                      meta::InodeId dirId,
                                                                      flat::ChainId chainId,
                                                                      const storage::ChunkId &indexId,
                                                                      const Uuid &putUuid,
                                                                      uint64_t blobLength,
                                                                      uint64_t mtimeUs,
                                                                      const std::optional<meta::Layout> &dataLayout,
                                                                      const storage::ETag &expectedTag,
                                                                      Chunk0Commit *chunk0,
                                                                      std::optional<storage::ChunkId> commitMarker) {
  // Validate the entire atomic batch before creating any storage operation.
  CO_RETURN_ON_ERROR(detail::validateMutationChunkId(indexId, detail::MutationChunkKind::Index, dirId));
  if (chunk0) {
    CO_RETURN_ON_ERROR(detail::validateMutationChunkId(chunk0->id, detail::MutationChunkKind::Data, dirId));
  }
  if (commitMarker) {
    CO_RETURN_ON_ERROR(detail::validateMutationChunkId(*commitMarker, detail::MutationChunkKind::CommitMarker, dirId));
  }
  auto &client = *indexStorage_;  // beginPut requires this capability

  // The index record travels op-inline (buffer = nullptr → the client copies `tempbuf`
  // into the RPC), so the whole batch needs registered memory only for chunk 0's RDMA payload.
  auto record = detail::encodeIndex(detail::makeIndex(blobLength, dataLayout, mtimeUs));
  std::vector<uint8_t> recordBytes(record.data(), record.data() + record.size());

  // The index is always inline; desiredTag = putUuid.
  // Empty expectedTag → FailIfExists (new name), else CAS +
  // TagMatchOrCreate (replace over the expected generation or create if absent).
  auto indexFlags = storage::UpdateFlags::PutChunk | storage::UpdateFlags::InlineChunk | rawUpdateFlags();
  if (expectedTag.empty()) {
    indexFlags = indexFlags | storage::UpdateFlags::FailIfExists;
  } else {
    indexFlags = indexFlags | storage::UpdateFlags::TagMatchOrCreate;
  }

  // [optional receipt, data 0, index] order, protected by the batch atomicity: even a torn
  // observation could only see data without index, never a committed name without data.
  // The data op is a plain whole-chunk put: the id is generation-fresh, so there is
  // nothing to guard against (conflicts are the index op's business).
  std::vector<storage::client::UpdateOp> ops;
  ops.reserve(commitMarker ? 3 : 2);
  if (commitMarker) {
    // Inline chunks cannot be empty; only the marker's existence matters.
    std::vector<uint8_t> markerBytes{0};
    ops.push_back(client.createWriteUpdate(chainId,
                                           *commitMarker,
                                           0,
                                           uint32_t(markerBytes.size()),
                                           kIndexChunkSize,
                                           markerBytes.data(),
                                           nullptr,
                                           storage::UpdateFlags::PutChunk | storage::UpdateFlags::InlineChunk |
                                               storage::UpdateFlags::FailIfExists | rawUpdateFlags(),
                                           {},
                                           {}));
    ops.back().tempbuf = std::move(markerBytes);
  }
  if (chunk0) {
    ops.push_back(client.createWriteUpdate(chainId,
                                           chunk0->id,
                                           0 /*offset*/,
                                           chunk0->length,
                                           chunk0->chunkSize,
                                           chunk0->buffer.data(),
                                           &chunk0->buffer,
                                           storage::UpdateFlags::PutChunk | rawUpdateFlags()));
  }
  ops.push_back(client.createWriteUpdate(chainId,
                                         indexId,
                                         0 /*offset*/,
                                         uint32_t(recordBytes.size()),
                                         kIndexChunkSize,
                                         recordBytes.data(),
                                         nullptr /*buffer: op-inline transmission*/,
                                         indexFlags,
                                         expectedTag,
                                         detail::generationTag(putUuid)));
  ops.back().tempbuf = std::move(recordBytes);  // keeps the record alive; data ptr stays valid

  auto multiIO = client.createMultiUpdateIO(std::span<storage::client::UpdateOp>(ops));
  auto batch = co_await client.batchMultiUpdate(std::span(&multiIO, 1), userInfo);
  CO_RETURN_ON_ERROR(batch);

  if (multiIO.success()) {
    co_return std::nullopt;
  }

  const auto isAbortedByBatch = [](uint32_t code) {
    return code == StorageClientCode::kAbortedByBatch || code == StorageCode::kAbortedByBatch;
  };
  if (commitMarker) {
    const auto &marker = ops.front().result.lengthInfo;
    XLOGF_IF(FATAL, !marker.hasError(), "blob {} commit marker succeeded in failed multi-update", indexId);
    if (isAlreadyExists(marker.error().code())) {
      // This generation already committed, regardless of the other update results.
      commitLostResponse.addSample(1);
      co_return std::nullopt;
    }
    if (!isAbortedByBatch(marker.error().code())) {
      co_return makeError(marker.error());
    }
  }

  // A data error must not be hidden by an index condition failure.
  if (chunk0) {
    const auto &result = ops[commitMarker ? 1 : 0].result.lengthInfo;
    if (result.hasError() && !isAbortedByBatch(result.error().code())) {
      co_return makeError(result.error());
    }
  }

  auto &index = ops.back().result;
  if (index.lengthInfo.hasError()) {
    const auto &error = index.lengthInfo.error();
    if (isAlreadyExists(error.code()) || isETagMismatch(error.code())) {
      XLOGF_IF(FATAL, index.etag.empty(), "blob {} index conflict returned an empty etag", indexId);
      co_return std::optional(std::move(index.etag));
    }
    co_return makeError(error);
  }
  co_return makeError(multiIO.status());
}

CoTryTask<void> BlobDirectory::putDataChunk(const flat::UserInfo &userInfo,
                                            meta::InodeId dirId,
                                            flat::ChainId chainId,
                                            const storage::ChunkId &id,
                                            uint32_t chunkSize,
                                            uint8_t *data,
                                            uint32_t length,
                                            storage::client::IOBuffer *buffer) {
  CO_RETURN_ON_ERROR(detail::validateMutationChunkId(id, detail::MutationChunkKind::Data, dirId));
  auto &client = *storage_;
  auto writeIO =
      client.createWriteIO(chainId, id, 0, length, chunkSize, data, buffer, storage::UpdateFlags::PutChunk, {}, {});
  CO_RETURN_ON_ERROR(co_await client.write(writeIO, userInfo));
  CO_RETURN_ON_ERROR(writeIO.result.lengthInfo);
  co_return Void{};
}

CoTryTask<void> BlobDirectory::extendChunks(const flat::UserInfo &userInfo,
                                            meta::InodeId dirId,
                                            std::span<storage::client::TruncateChunkOp> ops) {
  if (ops.empty()) {
    co_return Void{};
  }
  for (const auto &op : ops) {
    CO_RETURN_ON_ERROR(detail::validateMutationChunkId(op.chunkId, detail::MutationChunkKind::Data, dirId));
  }
  CO_RETURN_ON_ERROR(co_await storage_->truncateChunks(ops, userInfo));
  for (const auto &op : ops) {
    CO_RETURN_ON_ERROR(op.result.lengthInfo);
  }
  co_return Void{};
}

}  // namespace hf3fs::blobdir
