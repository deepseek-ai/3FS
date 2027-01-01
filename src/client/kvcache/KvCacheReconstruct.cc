#include <cstring>
#include <folly/container/Enumerate.h>
#include <folly/lang/Bits.h>
#include <folly/logging/xlog.h>
#include <vector>

#include "client/kvcache/KvCacheBlobMeta.h"
#include "client/kvcache/KvCacheClient.h"
#include "common/net/ib/RDMABuf.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "fbs/storage/Common.h"

namespace hf3fs::kvcache {

// ============================================================================
// reconstructOnRead — best-effort repair of EC fragments after successful read
//
// Safety: Before writing any fragment, re-read MetaChunk to confirm its etag
// still matches meta.etag. This prevents reverting fragments written by a
// concurrent overwrite:
//   1. A writes blob (E1), all fragments E1
//   2. B overwrites (E2), 1 fragment write fails (tolerated) → k+m-1 E2, 1 stale E1
//   3. C reads MetaChunk(E2), recovery decodes successfully, calls reconstructOnRead
//   4. reconstructOnRead re-reads MetaChunk → still E2 → safe to fix the stale E1 fragment
//
// If MetaChunk is gone or has a different etag, a concurrent write is in progress
// and we must skip reconstruction entirely.
// ============================================================================

CoTryTask<void> KvCacheClient::reconstructOnRead(KvExecutionContextWrapper &context,
                                                 flat::ChainId crChainId,
                                                 const ChunkId &blobId,
                                                 const KvBlobKey &blobKey,
                                                 const KvCacheBlobMeta &meta,
                                                 net::RDMABuf buffer,
                                                 const ResolvedEcGroup &ecGroup,
                                                 const std::vector<ECFragmentState> &fragmentStates) {
  auto &ecChains = ecGroup;

  auto k = ecGroup.group.ecDataFragments;
  auto m = ecGroup.group.ecParityFragments;
  auto total = (uint32_t)(k + m);
  auto fragmentLen = meta.fragmentLength(k);

  XLOGF_IF(FATAL,
           fragmentStates.size() != total,
           "BUG: fragmentStates.size={} != total={}",
           fragmentStates.size(),
           total);

  // Check if any fragment needs repair
  bool needsRepair = false;
  for (uint32_t i = 0; i < total; i++) {
    if (fragmentStates[i].status == detail::ECFragmentReadStatus::kDefinitiveFailure) {
      needsRepair = true;
      break;
    }
  }
  if (!needsRepair) {
    co_return Void{};
  }

  // Re-read MetaChunk to verify no concurrent write is in progress.
  // If MetaChunk is gone (deleted by writeEC step 1) or has a different etag,
  // a concurrent write is active and we must not touch any fragments.
  {
    auto crResult = co_await readCR(context,
                                    crChainId,
                                    blobId,
                                    blobKey,
                                    kReadMeta,
                                    {},
                                    ReadFlags{},
                                    &context.ioTagCache.reconstruct_readMeta);
    if (!crResult || !crResult->meta) {
      XLOGF(INFO,
            "reconstructOnRead: skip, MetaChunk read failed/missing for blob key={} chain={}",
            blobKey,
            crChainId);
      co_return Void{};
    }
    if (crResult->meta->etag != meta.etag) {
      XLOGF(INFO,
            "reconstructOnRead: skip, MetaChunk etag changed for blob key={} chain={}: {} -> {}",
            blobKey,
            crChainId,
            meta.etag,
            crResult->meta->etag);
      co_return Void{};
    }
  }

  // Re-encode the decoded data to get correct fragment content (data + parity).
  // The original logical bytes are contiguous on both host and CUDA.
  auto encodingArgs = ecGroup.encodingArgs();
  auto fragments = co_await ecEncode(context, meta.length, encodingArgs, buffer);
  if (!fragments) {
    XLOGF(WARN,
          "reconstructOnRead: ecEncode failed for blob key={} chain={}: {}",
          blobKey,
          crChainId,
          fragments.error());
    co_return Void{};
  }

  // CAS write each mismatched/missing fragment.
  // For missing fragments (empty etag): use FailIfExists.
  // For mismatched fragments (stale etag): use CAS with expectedTag=currentEtag.
  // Both are safe because we just verified MetaChunk still has meta.etag.
  // Fragments are written under the EC group's own etag (fragEtag); it equals meta.etag for the common
  // single-group blob but may diverge for a group written at a different time, so use the group's etag.
  // IMPORTANT: two-phase construction.
  const ETag &fragEtag = ecGroup.group.etag;
  std::vector<uint32_t> writeChainIndices;
  for (uint32_t i = 0; i < total; i++) {
    if (fragmentStates[i].status == detail::ECFragmentReadStatus::kDefinitiveFailure) {
      writeChainIndices.push_back(i);
    }
  }

  std::vector<IOBuffer> iobuffers;
  iobuffers.reserve(writeChainIndices.size());
  for (auto i : writeChainIndices) {
    auto &[rdmabuf, checksum] = (*fragments)[i];
    iobuffers.emplace_back(rdmabuf);
  }

  std::vector<UpdateOp> writes;
  writes.reserve(writeChainIndices.size());
  auto ecChunkId = getKvChunkId(blobId, KvECFragmentChunk);
  for (size_t j = 0; j < writeChainIndices.size(); j++) {
    auto i = writeChainIndices[j];
    auto &[rdmabuf, checksum] = (*fragments)[i];
    auto expectedTag = fragmentStates[i].currentEtag;
    auto flags = expectedTag.empty() ? UpdateFlags::FailIfExists : UpdateFlags{};
    writes.push_back(context.createPut(ecChains[i],
                                       ecChunkId,
                                       fragmentLen,
                                       std::max(512u << 10, folly::nextPowTwo(fragmentLen)),
                                       rdmabuf.address(),
                                       &iobuffers[j],
                                       flags,
                                       expectedTag,
                                       fragEtag,
                                       checksum));
  }

  if (writes.empty()) {
    co_return Void{};
  }

  co_await context.batchUpdate({writes.begin(), writes.end()}, true, context.ioTagCache.reconstruct_writeFrags);

  // Log failures but don't fail the operation
  for (auto [idx, write] : folly::enumerate(writes)) {
    if (!write.status()) {
      auto code = write.statusCode();
      auto serverEtag = write.result.etag;
      if ((code == StorageClientCode::kChunkAlreadyExists || code == StorageClientCode::kChunkETagMismatch) &&
          serverEtag == fragEtag) {
        XLOGF(INFO,
              "reconstructOnRead: fragment already has correct etag for blob key={} chain={}: code={}, etag={}",
              blobKey,
              crChainId,
              code,
              serverEtag);
      } else {
        XLOGF(INFO,
              "reconstructOnRead: best-effort write for blob key={} chain={} fragment failed: {}",
              blobKey,
              crChainId,
              write.status());
      }
    }
  }

  co_return Void{};
}

}  // namespace hf3fs::kvcache
