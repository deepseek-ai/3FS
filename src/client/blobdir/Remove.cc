#include <algorithm>
#include <array>
#include <folly/ScopeGuard.h>
#include <folly/logging/xlog.h>
#include <span>

#include "client/blobdir/BlobDirectory.h"
#include "client/blobdir/Internal.h"
#include "client/blobdir/MutationGuard.h"
#include "client/storage/StorageClientImpl.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/monitor/Recorder.h"

// The deletion side of BlobDirectory: single-blob removal, the GC prefix sweeps
// (removeDirChunks) and their chunk-granular primitives, plus the
// best-effort generation cleanup shared by the put path (PutSession in Write.cc) and
// removeBlob.

namespace hf3fs::blobdir {
namespace {

// Every generation-cleanup site is best-effort (the error is logged and swallowed —
// leftovers age into the scrub set-diff): this counter is the only signal
// that cleanups are failing and garbage is accumulating.
monitor::CountRecorder cleanupFailedCount{"blob_dir.cleanup_failed"};

// One guarded-delete round of removeBlob lost to a concurrent rebind of the same name
// (ETagMismatch) and re-ran the read → remove — the delete-side twin of
// blob_dir.commit.cas_conflict.
monitor::CountRecorder removeCasRetry{"blob_dir.remove.cas_retry"};

// Logical objects removed by generation cleanup and whole-directory prefix sweeps.
monitor::CountRecorder removedChunks{"blob_dir.removed_chunks"};
monitor::CountRecorder removedBlobs{"blob_dir.removed_blobs", monitor::instanceTagSet("remove")};
monitor::CountRecorder removedBlobBytes{"blob_dir.removed_blob_bytes", monitor::instanceTagSet("remove")};

// Successful whole-directory sweeps only; index and data paging rounds are separate.
monitor::DistributionRecorder removeDirRounds{"blob_dir.remove_dir.rounds"};
// All attempted rounds, including errors; includes listing, updates and client retries.
monitor::LatencyRecorder removeDirRoundLatency{"blob_dir.remove_dir.round_latency"};
const auto indexTag = monitor::instanceTagSet("index");
const auto dataTag = monitor::instanceTagSet("data");

}  // namespace

CoTask<void> BlobDirectory::cleanupGeneration(const flat::UserInfo &userInfo,
                                              meta::InodeId dirId,
                                              const meta::Layout &layout,
                                              const std::optional<meta::Layout> &dataLayout,
                                              std::string_view name,
                                              const Uuid &putUuid,
                                              uint64_t length) {
  auto cleanup = co_await removeGeneration(userInfo,
                                           dirId,
                                           layout,
                                           dataLayout,
                                           name,
                                           putUuid,
                                           length,
                                           removeBatchSize_.load(std::memory_order_relaxed));
  if (cleanup.hasError()) {
    cleanupFailedCount.addSample(1);
    XLOGF(WARN, "blob {}/{} generation {} cleanup failed: {}", dirId, name, putUuid.toHexString(), cleanup.error());
  }
  co_return;
}

CoTryTask<std::optional<Uuid>> BlobDirectory::removeBlob(const flat::UserInfo &userInfo,
                                                         meta::InodeId dirId,
                                                         const meta::Layout &layout,
                                                         std::string_view name) {
  auto guard = detail::recordOp("remove");
  auto result = co_await removeBlobImpl(userInfo, dirId, layout, name);
  guard.reportWithCode(getStatusCode(result));
  co_return result;
}

CoTryTask<std::optional<Uuid>> BlobDirectory::removeBlobImpl(const flat::UserInfo &userInfo,
                                                             meta::InodeId dirId,
                                                             const meta::Layout &layout,
                                                             std::string_view name) {
  auto index = resolveIndex(dirId, layout, name);
  CO_RETURN_ON_ERROR(index);
  const auto &[chainId, indexId] = *index;

  // Read → guarded-remove loop: the remove is conditional on the read
  // generation's etag, so whichever generation it deletes is exactly the one whose data
  // chunks we then clean — a concurrent rebind of the name (replace or delete+create)
  // can only make the CAS miss, never make us delete a generation we did not observe and
  // then clean a different one's data.
  for (uint32_t attempt = 0;; attempt++) {
    auto record = co_await readIndexRecord(userInfo, chainId, indexId);
    CO_RETURN_ON_ERROR(record);
    if (!record->has_value()) {
      co_return std::nullopt;  // the name does not exist (or a concurrent delete won)
    }
    if ((*record)->versionedETag()) {
      co_return makeError(StatusCode::kNotSupported, "cannot remove a blob with a versioned etag");
    }
    const Uuid generation = (*record)->putUuid;

    // Removing the index is the linearization point: the name disappears here.
    auto removed = co_await removeIndexRecord(userInfo, dirId, chainId, indexId, detail::generationTag(generation));
    if (removed.hasError()) {
      if (isNotFound(removed.error().code())) {
        // Another delete won after our read. Its caller owns generation cleanup.
        co_return std::nullopt;
      }
      if (isETagMismatch(removed.error().code())) {
        // The name was rebound between our read and our remove: retry against the new
        // generation (each round deletes whatever the name currently points at).
        removeCasRetry.addSample(1);
        if (attempt + 1 >= kMaxCasAttempts) {
          co_return makeError(StorageClientCode::kFoundBug,
                              fmt::format("blob {} delete lost the CAS {} times, giving up", indexId, kMaxCasAttempts));
        }
        continue;
      }
      co_return makeError(removed.error());
    }
    if (!*removed) {
      // A deduplicated deletion can report no index removed. Leave any remaining
      // generation data to the original deletion or scrub.
      co_return std::nullopt;
    }

    removedBlobs.addSample(1);
    removedBlobBytes.addSample((*record)->length);
    if ((*record)->length > 0) {  // best-effort; leftovers go to the scrub set-diff
      co_await cleanupGeneration(userInfo, dirId, layout, (*record)->dataLayout, name, generation, (*record)->length);
    }
    co_return generation;
  }
}

CoTryTask<uint64_t> BlobDirectory::removeDirChunks(const flat::UserInfo &userInfo,
                                                   meta::InodeId dirId,
                                                   const meta::Layout &layout,
                                                   uint32_t removeBatchSize,
                                                   std::span<const meta::Layout> dataLayouts) {
  auto guard = detail::recordOp("sweep_dir");
  uint64_t removed = 0;
  std::array<uint64_t, 2> rounds{};  // dirRanges orders index before data.
  const auto ranges = dirRanges(dirId);
  // Index objects live on the index layout only; data may be on any layout the
  // directory ever used for puts.
  std::array chains{allChains(layout), allChains(layout, dataLayouts)};
  // Validate both namespaces before the first sweep can change storage.
  for (size_t i = 0; i < ranges.size(); ++i) {
    auto valid = detail::validateMutationRange(ranges[i], dirId);
    if (!valid.hasError() && chains[i].hasError()) valid = makeError(chains[i].error());
    if (valid.hasError()) {
      guard.reportWithCode(getStatusCode(valid));
      CO_RETURN_ERROR(valid);
    }
  }
  for (size_t i = 0; i < ranges.size(); ++i) {
    auto swept =
        co_await removeRangeOnChains(userInfo, dirId, std::move(*chains[i]), ranges[i], removeBatchSize, &rounds[i]);
    if (swept.hasError()) {
      guard.reportWithCode(getStatusCode(swept));
      CO_RETURN_ERROR(swept);
    }
    removed += *swept;
  }
  guard.reportWithCode(StatusCode::kOK);
  removeDirRounds.addSample(rounds[0], indexTag);
  removeDirRounds.addSample(rounds[1], dataTag);
  if (removed > 0) {
    removedChunks.addSample(removed);
  }
  co_return removed;
}

CoTryTask<uint64_t> BlobDirectory::removeGeneration(const flat::UserInfo &userInfo,
                                                    meta::InodeId dirId,
                                                    const meta::Layout &layout,
                                                    const std::optional<meta::Layout> &dataLayout,
                                                    std::string_view name,
                                                    const Uuid &putUuid,
                                                    uint64_t length,
                                                    uint32_t removeBatchSize) {
  auto guard = detail::recordOp("sweep_generation");
  auto chains = generationChains(layout, dataLayout, name, putUuid, length);
  if (chains.hasError()) {
    guard.reportWithCode(getStatusCode(chains));
    CO_RETURN_ERROR(chains);
  }
  auto result = co_await removeRangeOnChains(userInfo,
                                             dirId,
                                             std::move(*chains),
                                             generationRange(dirId, putUuid),
                                             removeBatchSize);
  guard.reportWithCode(getStatusCode(result));
  if (!result.hasError() && *result > 0) {
    removedChunks.addSample(*result);
  }
  co_return result;
}

/* Chunk-granular removal primitives */

CoTryTask<bool> BlobDirectory::removeIndexRecord(const flat::UserInfo &userInfo,
                                                 meta::InodeId dirId,
                                                 flat::ChainId chainId,
                                                 const storage::ChunkId &id,
                                                 const storage::ETag &expectedTag) {
  CO_RETURN_ON_ERROR(detail::validateMutationChunkId(id, detail::MutationChunkKind::Index, dirId));
  // Index chunks use the same raw CR client as commit, never the blob backend's
  // logical remove state machine or the range-remove RPC.
  auto &client = *indexStorage_;
  auto op = client.createRemoveUpdate(chainId, id, rawUpdateFlags(), expectedTag);
  auto multiIO = client.createMultiUpdateIO(std::span(&op, 1));
  CO_RETURN_ON_ERROR(co_await client.batchMultiUpdate(std::span(&multiIO, 1), userInfo));
  CO_RETURN_ON_ERROR(op.result.lengthInfo);
  // A deduplicated deletion can return a NONE checksum. A missing index with a
  // nonempty expectedTag instead fails with NotFound, normalized by removeBlob.
  co_return op.result.checksum.type != storage::ChecksumType::NONE;
}

CoTryTask<uint64_t> BlobDirectory::removeRangeOnChains(const flat::UserInfo &userInfo,
                                                       meta::InodeId dirId,
                                                       std::vector<flat::ChainId> pending,
                                                       std::pair<storage::ChunkId, storage::ChunkId> range,
                                                       uint32_t batchSize,
                                                       uint64_t *dirRounds) {
  CO_RETURN_ON_ERROR(detail::validateMutationRange(range, dirId));
  // One batched range operation per round, one op per still-draining chain: the client
  // groups the ops by node internally, so the chains progress concurrently instead of
  // one full range at a time (same shape as FileOperation::removeChunks).
  uint64_t removed = 0;
  auto &client = storageFor(range.first);  // both endpoints are in one namespace
  const bool isIndex = detail::hasBlobDirPrefix(range.first.data(), storage::ChunkIdPrefix::BlobDirIndex);
  const auto &roundTag = isIndex ? indexTag : dataTag;
  // Blob data removal already uses transactional multiUpdate internally. Its raw CR
  // index client must also use updates: range removes use a separate, deliberately
  // small concurrency limit when the blob backend gives its channel budget to updates.
  if (blobStorage_ && isIndex) {
    while (!pending.empty()) {
      const auto roundStart = SteadyClock::now();
      const auto removedBeforeRound = removed;
      SCOPE_EXIT {
        if (dirRounds) {
          ++*dirRounds;
          removeDirRoundLatency.addSample(SteadyClock::now() - roundStart, roundTag);
        }
      };
      std::vector<storage::client::ListChunksOp> lists;
      lists.reserve(pending.size());
      for (auto chainId : pending) {
        lists.push_back(client.createListChunksOp(chainId, range.first, range.second, std::max(1u, batchSize)));
      }
      CO_RETURN_ON_ERROR(co_await client.listChunks(lists, userInfo));
      std::vector<storage::client::UpdateOp> updates;
      std::vector<flat::ChainId> next;
      for (size_t i = 0; i < lists.size(); ++i) {
        const auto &result = lists[i].result;
        CO_RETURN_ON_ERROR(result.statusCode);
        for (const auto &meta : result.chunkMetaVec) {
          if (meta.chunkId < range.first || !(meta.chunkId < range.second)) {
            co_return makeError(StorageClientCode::kFoundBug, "blob dir removal listed chunk outside requested range");
          }
          updates.push_back(indexStorage_->createRemoveUpdate(pending[i], meta.chunkId, rawUpdateFlags()));
        }
        if (result.moreChunksInRange) {
          if (result.chunkMetaVec.empty()) {
            co_return makeError(StorageClientCode::kFoundBug, "blob dir removal listed empty page with more chunks");
          }
          next.push_back(pending[i]);
        }
      }
      // Match the blob client's removal batch size, keeping each atomic update
      // within one chain. Build borrowing spans only after updates stops growing.
      if (!updates.empty()) {
        std::vector<storage::client::MultiUpdateIO> ios;
        ios.reserve(updates.size());
        const size_t updateBatchSize = std::max(1u, blobStorage_->getConfig().remove_batch_size());
        size_t offset = 0;
        for (const auto &list : lists) {
          const size_t end = offset + list.result.chunkMetaVec.size();
          while (offset < end) {
            const size_t count = std::min(updateBatchSize, end - offset);
            ios.push_back(indexStorage_->createMultiUpdateIO(std::span(updates).subspan(offset, count)));
            offset += count;
          }
        }
        CO_RETURN_ON_ERROR(co_await indexStorage_->batchMultiUpdate(ios, userInfo));
        for (const auto &update : updates) {
          CO_RETURN_ON_ERROR(update.result.lengthInfo);
          removed += update.result.checksum.type != storage::ChecksumType::NONE;
        }
      }
      if (!next.empty() && removed == removedBeforeRound) {
        co_return makeError(StorageClientCode::kFoundBug, "blob dir index removal made no progress with more chunks");
      }
      pending = std::move(next);
    }
    co_return removed;
  }
  // The blob client's data removal API requires unguarded ops and injects its own flag.
  const auto flags = isIndex ? rawUpdateFlags() : storage::UpdateFlags{};
  while (!pending.empty()) {
    const auto roundStart = SteadyClock::now();
    SCOPE_EXIT {
      if (dirRounds) {
        ++*dirRounds;
        removeDirRoundLatency.addSample(SteadyClock::now() - roundStart, roundTag);
      }
    };
    std::vector<storage::client::RemoveChunksOp> ops;
    ops.reserve(pending.size());
    for (auto chainId : pending) {
      ops.push_back(client.createRemoveOp(chainId, range.first, range.second, batchSize, flags, {}, 0));
    }
    CO_RETURN_ON_ERROR(co_await client.removeChunks(ops, userInfo));
    std::vector<flat::ChainId> next;
    for (size_t i = 0; i < ops.size(); i++) {
      const auto &result = ops[i].result;
      CO_RETURN_ON_ERROR(result.statusCode);
      removed += result.numChunksRemoved;
      if (result.moreChunksInRange) {
        if (result.numChunksRemoved == 0) {
          // more objects reported but none removed: bail out instead of spinning forever
          co_return makeError(
              StorageClientCode::kFoundBug,
              fmt::format("blob dir remove made no progress on chain {} after removing {}", pending[i], removed));
        }
        next.push_back(pending[i]);
      }
    }
    pending = std::move(next);
  }
  co_return removed;
}

}  // namespace hf3fs::blobdir
