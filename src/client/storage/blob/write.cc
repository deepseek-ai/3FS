#include <cassert>
#include <folly/container/Enumerate.h>
#include <folly/lang/Bits.h>
#include <folly/logging/xlog.h>
#include <map>
#include <string>

#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientImpl.h"
#include "client/storage/blob/Blob.h"
#include "client/storage/blob/Metrics.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/storage/Common.h"

namespace hf3fs::storage::client::blob {

CoTryTask<void> StorageClientBlobImpl::writeECFragments(ExecutionContextWrapper &context,
                                                        flat::ChainId chainId,
                                                        ChunkId blobId,
                                                        const BlobMeta &blobMeta,
                                                        std::vector<std::pair<net::RDMABuf, ChecksumInfo>> fragments) {
  XLOGF_IF(FATAL, !isBlobId(blobId), "BUG");
  XLOGF(DBG, "writeECFragments...");
  auto ecChains = blobMeta.ecChains(getCurrentRoutingInfo());
  CO_RETURN_ON_ERROR(ecChains);

  auto ec = blobMeta.getErasureCode();
  CO_RETURN_ON_ERROR(ec);

  std::vector<IOBuffer> iobuffers;
  iobuffers.reserve(fragments.size());
  for (auto &[rdmabuf, checksum] : fragments) {
    iobuffers.emplace_back(rdmabuf);
  }

  std::vector<UpdateOp> writes;
  writes.reserve(ecChains->size());
  for (auto [fragmentIdx, ecChain] : folly::enumerate(*ecChains)) {
    auto writeEC = context.createWriteUpdate(ecChain,
                                             blobId,
                                             ChunkType::ECFragmentChunk,
                                             0,
                                             ec->fragmentLength,
                                             std::max(512u << 10, folly::nextPowTwo(ec->fragmentLength)),
                                             fragments[fragmentIdx].first.ptr(),
                                             &iobuffers[fragmentIdx],
                                             UpdateFlags::FailIfExists,
                                             "",
                                             blobMeta.etag,
                                             fragments[fragmentIdx].second);
    writes.push_back(std::move(writeEC));
  }
  XLOGF(DBG, "batchUpdate...");
  co_await context.batchUpdate({writes.begin(), writes.end()}, true);
  XLOGF(DBG, "batchUpdate finished");

  for (auto [fragmentIdx, ecChain] : folly::enumerate(*ecChains)) {
    auto &writeEC = writes[fragmentIdx];
    if (!writeEC.status()) {
      XLOGF(ERR,
            "Failed to write blob {}@{} fragment {}@{}, error {}",
            blobId,
            chainId,
            fragmentIdx,
            ecChain,
            writeEC.status());
      co_return makeError(writeEC.status());
    }

    auto checksum = fragments[fragmentIdx].second;
    if (writeEC.result.checksum != checksum) {
      XLOGF(DFATAL,
            "Blob {}@{} fragment {}@{}, checksum {} != {}",
            blobId,
            chainId,
            fragmentIdx,
            ecChain,
            writeEC.result,
            checksum);
      co_return makeError(StorageClientCode::kChecksumMismatch);
    }
  }

  co_return Void{};
}

CoTryTask<void> StorageClientBlobImpl::removeECFragments(ExecutionContextWrapper &context,
                                                         flat::ChainId chainId,
                                                         ChunkId blobId,
                                                         const GcInfo &gcInfo) {
  XLOGF_IF(FATAL, !isBlobId(blobId) || !gcInfo.started, "BUG");
  auto ecChains = gcInfo.ecChains(getCurrentRoutingInfo());
  CO_RETURN_ON_ERROR(ecChains);

  std::vector<UpdateOp> removes;
  removes.reserve(ecChains->size());
  for (auto [fragmentIdx, ecChain] : folly::enumerate(*ecChains)) {
    removes.push_back(context.createRemoveUpdate(ecChain, blobId, ChunkType::ECFragmentChunk, gcInfo.ecEtag));
  }
  co_await context.batchUpdate({removes.begin(), removes.end()}, true);

  std::map<uint32_t, std::pair<flat::ChainId, ETag>> mismatches;

  for (auto [fragmentIdx, ecChain] : folly::enumerate(*ecChains)) {
    auto &remove = removes[fragmentIdx];
    auto status = remove.status();
    if (status || status.code() == StorageClientCode::kUpdateChunkNotFound) {
      continue;
    } else if (status.code() == StorageClientCode::kChunkETagMismatch) {
      XLOGF_IF(FATAL, remove.result.etag.empty() || remove.result.etag == remove.expectedTag, "BUG");
      XLOGF(ERR, "Failed to remove blob {}@{} fragment {}@{}, error {}", blobId, chainId, fragmentIdx, ecChain, status);
      mismatches[fragmentIdx] = {ecChain, remove.result.etag};
    } else {
      XLOGF(ERR, "Failed to remove blob {}@{} fragment {}@{}, error {}", blobId, chainId, fragmentIdx, ecChain, status);
      num_remove_fragments_failed.addSample(1, context.requestTagSet);
      co_return makeError(status);
    }
  }

  if (mismatches.empty()) {
    co_return Void{};
  } else {
    co_return co_await removeECFragmentsIfUnneed(context, chainId, blobId, mismatches);
  }
}

CoTryTask<void> StorageClientBlobImpl::removeECFragmentsIfUnneed(
    ExecutionContextWrapper &context,
    flat::ChainId chainId,
    ChunkId blobId,
    std::map<uint32_t, std::pair<flat::ChainId, ETag>> fragments) {
  // todo: how to trigger this in unittest?
  XLOGF_IF(FATAL, !isBlobId(blobId), "BUG");
  auto crResult = co_await readCR(context, chainId, blobId, 0, 0, net::RDMABuf{}, READ_META | READ_GC);
  CO_RETURN_ON_ERROR(crResult);

  if (crResult->blobMeta) {
    XLOGF(ERR, "blob {}@{} meta exists, can't remove fragments", blobId, chainId);
    co_return makeError(StorageClientCode::kTxnWaitAndRetry);
  }

  ETag currEtag;
  if (crResult->gcInfo && !crResult->gcInfo->started) {
    currEtag = crResult->gcInfo->ecEtag;
  }

  std::vector<UpdateOp> removes;
  for (auto [fragmentIdx, pair] : fragments) {
    auto [fragmentChain, fragmentEtag] = pair;
    if (fragmentEtag == currEtag) {
      // can't remove this fragment
      XLOGF(ERR, "Can't remove blob {}@{} fragment {}@{}, still needed", blobId, chainId, fragmentIdx, pair.first);
      num_remove_fragments_failed.addSample(1, context.requestTagSet);
      co_return makeError(StorageClientCode::kChunkETagMismatch);
    } else {
      XLOGF(WARN, "remove blob {}@{} unneed fragment {}@{}", blobId, chainId, fragmentIdx, pair.first);
      removes.push_back(context.createRemoveUpdate(pair.first, blobId, ChunkType::ECFragmentChunk, pair.second));
    }
  }

  co_await context.batchUpdate(removes, true);

  size_t idx = 0;
  for (auto [fragmentIdx, pair] : fragments) {
    auto status = removes[idx++].status();
    if (status || status.code() == StorageClientCode::kUpdateChunkNotFound) {
      continue;
    } else {
      XLOGF(ERR,
            "Failed to remove blob {}@{} fragment {}@{}, error {}",
            blobId,
            chainId,
            fragmentIdx,
            pair.first,
            status);
      num_remove_fragments_failed.addSample(1, context.requestTagSet);
      co_return makeError(status);
    }
  }

  co_return Void{};
}

CoTryTask<void> StorageClientBlobImpl::startGC(ExecutionContextWrapper &context,
                                               flat::ChainId chainId,
                                               ChunkId blobId,
                                               GcInfo &gcInfo) {
  num_gc_started.addSample(1, context.requestTagSet);
  XLOGF_IF(FATAL, !isBlobId(blobId) || gcInfo.started, "BUG");
  gcInfo.started = true;
  auto newGCEtag = Uuid::random().asString();
  auto update =
      context.createInlineWrite(chainId, blobId, ChunkType::GcChunk, gcInfo, UpdateFlags{}, gcInfo.gcEtag, newGCEtag);
  co_await context.multiUpdate({&update, 1});
  if (!update.status()) {
    XLOGF(WARN, "Failed to start GC {}@{}, error {}", blobId, chainId, update.status());
    gcInfo.started = false;
    co_return makeError(update.status());
  }
  gcInfo.gcEtag = newGCEtag;

  co_return Void{};
}

CoTryTask<void> StorageClientBlobImpl::removeGC(ExecutionContextWrapper &context,
                                                flat::ChainId chainId,
                                                ChunkId blobId,
                                                GcInfo &gcInfo) {
  XLOGF_IF(FATAL, !isBlobId(blobId) || !gcInfo.started, "BUG");
  auto removeGC = context.createRemoveUpdate(chainId, blobId, ChunkType::GcChunk, gcInfo.gcEtag);
  co_await context.multiUpdate({&removeGC, 1});
  if (!removeGC.status()) {
    XLOGF(ERR, "Failed to remove GcInfo of blob {}@{}, error {}", blobId, chainId, removeGC.status());
    co_return makeError(removeGC.status());
  }
  co_return Void{};
}

CoTask<IOResult> StorageClientBlobImpl::writeCRAndRemoveEC(ExecutionContextWrapper &context,
                                                           flat::ChainId chainId,
                                                           ChunkId blobId,
                                                           size_t chunkSize,
                                                           net::RDMABuf rdmabuf,
                                                           ChecksumInfo checksum,
                                                           const BlobMeta &blobMeta,
                                                           uint32_t offset,
                                                           UpdateFlags extraFlags) {
  XLOGF_IF(FATAL, !isBlobId(blobId), "BUG");
  XLOGF_IF(FATAL,
           offset != 0 && (extraFlags & UpdateFlags::PutChunk) == UpdateFlags{},
           "non-zero offset requires put semantics, blob {}@{}",
           blobId,
           chainId);

  auto gcInfo = GcInfo(blobMeta, true);
  auto iobuffer = IOBuffer(rdmabuf);
  auto updateCRs = std::vector<UpdateOp>{};
  // write CR data
  updateCRs.push_back(context.createWriteUpdate(chainId,
                                                blobId,
                                                ChunkType::DataChunk,
                                                offset,
                                                rdmabuf.size(),
                                                chunkSize,
                                                rdmabuf.ptr(),
                                                &iobuffer,
                                                UpdateFlags::FailIfExists | extraFlags,
                                                "",
                                                Uuid::random().asString(),
                                                checksum));

  // remove meta
  updateCRs.push_back(context.createRemoveUpdate(chainId, blobId, ChunkType::MetaChunk, blobMeta.etag));
  // write GC
  updateCRs.push_back(context.createInlineWrite(chainId,
                                                blobId,
                                                ChunkType::GcChunk,
                                                gcInfo,
                                                UpdateFlags::FailIfExists,
                                                "",
                                                gcInfo.gcEtag));
  co_await context.multiUpdate({updateCRs.begin(), updateCRs.end()});

  if (updateCRs[0].statusCode() == StorageClientCode::kChunkAlreadyExists ||
      updateCRs[1].statusCode() == StorageClientCode::kChunkETagMismatch ||
      updateCRs[2].statusCode() == StorageClientCode::kChunkAlreadyExists) {
    XLOGF(ERR,
          "Failed to write CR of blob {}@{} because of conflict, data {}, meta {}, GC {}",
          blobId,
          chainId,
          updateCRs[0].status(),
          updateCRs[1].status(),
          updateCRs[2].status());
    co_return makeError(StorageClientCode::kTxnWaitAndRetry);
  }
  CO_RETURN_ON_ERROR(checkUpdateResults(updateCRs));

  auto cleanFragments = co_await removeECFragments(context, chainId, blobId, gcInfo);
  if (cleanFragments) {
    co_await removeGC(context, chainId, blobId, gcInfo);
  }

  co_return updateCRs[0].result;
}

}  // namespace hf3fs::storage::client::blob