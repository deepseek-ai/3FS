#include <algorithm>
#include <array>
#include <cassert>
#include <folly/container/Enumerate.h>
#include <folly/lang/Bits.h>
#include <folly/logging/xlog.h>
#include <optional>
#include <set>
#include <vector>

#include "client/storage/ClientRequestContext.h"
#include "client/storage/StorageClient.h"
#include "client/storage/blob/Blob.h"
#include "client/storage/blob/Helper.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/utils/OptionalUtils.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "common/utils/Uuid.h"
#include "fbs/storage/Common.h"

namespace hf3fs::storage::client::blob {

CheckBlobsOp StorageClientBlobImpl::createCheckBlobsOp(ChainId chainId,
                                                       ChainId ecChainId,
                                                       ChunkId chunkIdBegin,
                                                       ChunkId chunkIdEnd,
                                                       uint32_t maxNumChunkIdsToProcess,
                                                       void *userCtx) {
  return CheckBlobsOp(chainId,
                      std::vector<flat::ChainId>{ecChainId},
                      ChunkIdRange{chunkIdBegin, chunkIdEnd, maxNumChunkIdsToProcess},
                      userCtx);
}

CheckBlobsOp StorageClientBlobImpl::createCheckBlobsOp(ChainId chainId,
                                                       std::vector<ChainId> ecChainIds,
                                                       ChunkId chunkIdBegin,
                                                       ChunkId chunkIdEnd,
                                                       uint32_t maxNumChunkIdsToProcess,
                                                       void *userCtx) {
  return CheckBlobsOp(chainId,
                      std::move(ecChainIds),
                      ChunkIdRange{chunkIdBegin, chunkIdEnd, maxNumChunkIdsToProcess},
                      userCtx);
}

namespace {

// One blob-level inconsistency discovered by checkBlobs, with a category used only for the
// corruption report message.
struct Suspect {
  std::string_view category;
  std::string detail;
};

// Recompute the encode-time invariant of verifyFragmentChecksums (Encode.cc) from listed
// fragment metadata alone: combine(data fragment CRCs) == meta.checksum ⊕ CRC(padding
// zeros). Returns the suspect, or nullopt when the check passes (or cannot apply because
// meta carries no checksum).
std::optional<Suspect> combinedFragmentCrcMismatch(const BlobMeta &meta,
                                                   const std::vector<const ChunkMeta *> &dataFragments) {
  if (meta.checksum.type == ChecksumType::NONE) {
    return std::nullopt;
  }

  auto fragmentLength = meta.fragmentLength();
  auto combined = ChecksumInfo::create(meta.checksum.type, (const uint8_t *)nullptr, 0);
  for (size_t idx = 0; idx < dataFragments.size(); idx++) {
    auto &fragment = *dataFragments[idx];
    if (fragment.checksum.type != meta.checksum.type) {
      // e.g. checksumming disabled on the storage side: the etag verdict stands, the CRC
      // invariant just cannot be checked.
      XLOGF(WARN,
            "checkBlobs skips crc check: data fragment #{} {} checksum type != meta checksum {}",
            idx,
            fragment,
            meta.checksum);
      return std::nullopt;
    }
    if (fragment.length != fragmentLength) {
      return Suspect{"length-mismatch",
                     fmt::format("data fragment #{} {} length {} != fragment length {}",
                                 idx,
                                 fragment,
                                 fragment.length,
                                 fragmentLength)};
    }
    auto result = combined.combine(fragment.checksum, fragmentLength);
    if (!result) {
      return Suspect{"crc-mismatch",
                     fmt::format("failed to combine crc of data fragment #{} {}: {}", idx, fragment, result.error())};
    }
  }

  // Every fragment of the blob was present with a matching etag, so the meta's data
  // fragment count must match what we collected; a mismatch is an internal inconsistency,
  // not a corruption report.
  if (dataFragments.size() != meta.dataFragments) {
    return Suspect{
        "length-mismatch",
        fmt::format("collected {} data fragments, meta expects {}", dataFragments.size(), (size_t)meta.dataFragments)};
  }

  // The last data fragment is zero padded up to fragmentLength, so extend the full data
  // CRC with the padding CRC before comparing. padding < dataFragments (uint8_t), so a
  // fixed zero block is enough.
  auto expected = meta.checksum;
  uint32_t padding = fragmentLength * meta.dataFragments - meta.length;
  if (padding > 0) {
    static constexpr std::array<uint8_t, 256> kZeros{};
    XLOGF_IF(FATAL, padding >= kZeros.size(), "padding {} >= {}", padding, kZeros.size());
    auto paddingCrc = ChecksumInfo::create(meta.checksum.type, kZeros.data(), padding);
    auto result = expected.combine(paddingCrc, padding);
    if (!result) {
      return Suspect{"crc-mismatch",
                     fmt::format("failed to combine padding crc, padding {}: {}", padding, result.error())};
    }
  }

  if (combined != expected) {
    return Suspect{"crc-mismatch",
                   fmt::format("combined data fragment crc {} != expected {} (meta checksum {}, padding {})",
                               combined,
                               expected,
                               meta.checksum,
                               padding)};
  }
  return std::nullopt;
}

// One page of blob metas listed from the CR chain's meta-chunk range.
struct BlobMetaPage {
  std::map<ChunkId, BlobMeta> blobs;
  // Set when more meta chunks remain in range: the `end` of the caller's next page
  // (listChunks iterates from large to small, so pagination shrinks the end).
  std::optional<ChunkId> nextEnd;
};

CoTryTask<BlobMetaPage> listBlobMetaPage(ExecutionContextWrapper &context,
                                         flat::ChainId crChain,
                                         const ChunkIdRange &range) {
  auto metaRange = getChunkIdRange(range, ChunkType::MetaChunk);
  auto list = context.createListChunksOp(crChain, metaRange.begin, metaRange.end, metaRange.maxNumChunkIdsToProcess);
  co_await context.listChunks({&list, 1});
  if (!list.status()) {
    co_return makeError(list.status());
  }

  BlobMetaPage page;
  for (auto &chunk : list.result.chunkMetaVec) {
    XLOGF_IF(FATAL, chunk.inlineData.empty(), "Blob Meta Chunk {} doesn't have inline data", chunk.chunkId);
    auto blobId = getBlobId(chunk.chunkId);
    auto blobMeta = BlobMeta{};
    CO_RETURN_ON_ERROR(blobMeta.deserialize(crChain, chunk));
    page.blobs[blobId] = blobMeta;
  }
  if (list.result.moreChunksInRange) {
    page.nextEnd = getBlobId(list.result.chunkMetaVec.back().chunkId);
  }
  co_return page;
}

// Fragment listings collected from the requested EC chains over one blob-id window. A
// failed chain keeps whatever entries it returned before failing: they stay usable as
// positive evidence (present + etag), only absence becomes unknown.
struct EcFragmentListing {
  std::map<flat::ChainId, std::map<ChunkId, ChunkMeta>> chunks;
  std::set<flat::ChainId> failedChains;
  std::optional<Status> firstError;  // set iff failedChains is non-empty

  const ChunkMeta *findFragment(flat::ChainId chain, const ChunkId &fragmentId) const {
    auto chainIt = chunks.find(chain);
    if (chainIt == chunks.end()) return nullptr;
    auto it = chainIt->second.find(fragmentId);
    return it == chainIt->second.end() ? nullptr : &it->second;
  }
};

// List the fragment id range on every requested EC chain. Chains paginate independently
// (listChunks iterates from large to small, so each round shrinks the end); one round
// issues a single batched listChunks for all unfinished chains. A chain whose listing
// fails is recorded in `failedChains` instead of failing the whole listing, so the other
// chains' verdicts survive a partial outage.
CoTask<EcFragmentListing> listEcFragments(ExecutionContextWrapper &context,
                                          const std::vector<flat::ChainId> &ecChains,
                                          ChunkId ecBegin,
                                          ChunkId ecEnd,
                                          uint32_t pageSize) {
  struct ChainCursor {
    flat::ChainId chain;
    ChunkId end;
    bool done = false;
    bool failed = false;
  };
  std::vector<ChainCursor> cursors;
  cursors.reserve(ecChains.size());
  for (auto &chain : ecChains) {
    cursors.push_back(ChainCursor{chain, ecEnd});
  }

  EcFragmentListing listing;
  auto markFailed = [&](ChainCursor &cursor, Status status) {
    cursor.failed = true;
    listing.failedChains.insert(cursor.chain);
    if (!listing.firstError) listing.firstError = std::move(status);
  };

  while (true) {
    std::vector<ListChunksOp> listOps;
    std::vector<size_t> cursorIdx;
    for (size_t idx = 0; idx < cursors.size(); idx++) {
      auto &cursor = cursors[idx];
      if (cursor.done || cursor.failed) continue;
      listOps.push_back(context.createListChunksOp(cursor.chain, ecBegin, cursor.end, pageSize));
      // Fail fast when this chain is unavailable: the listing error only degrades the
      // chain to `unverifiedBlobs` (its collected entries stay usable as positive
      // evidence), so retrying for the full retry budget would stall all chains in this
      // round for no benefit — the next scan round re-checks the chain anyway.
      listOps.back().failFastIfChainUnavailable = true;
      cursorIdx.push_back(idx);
    }
    if (listOps.empty()) break;

    co_await context.listChunks({listOps.data(), listOps.size()});
    for (size_t opIdx = 0; opIdx < listOps.size(); opIdx++) {
      auto &listEC = listOps[opIdx];
      auto &cursor = cursors[cursorIdx[opIdx]];
      if (!listEC.status()) {
        XLOGF(WARN, "checkBlobs failed to list EC chain {}: {}", cursor.chain, listEC.status());
        markFailed(cursor, listEC.status());
        continue;
      }
      auto &chainChunks = listing.chunks[cursor.chain];
      for (auto &chunk : listEC.result.chunkMetaVec) {
        chainChunks[chunk.chunkId] = chunk;
      }
      if (!listEC.result.moreChunksInRange) {
        cursor.done = true;
      } else if (listEC.result.chunkMetaVec.empty()) {
        // A page claiming more chunks but returning none cannot advance the cursor;
        // degrade the chain to failed instead of looping forever (or reading back()).
        XLOGF(DFATAL, "checkBlobs got empty page with moreChunksInRange from EC chain {}", cursor.chain);
        markFailed(cursor, Status(StorageClientCode::kFoundBug));
      } else {
        cursor.end = listEC.result.chunkMetaVec.back().chunkId;
      }
    }
  }
  co_return listing;
}

// Verdict on one blob after checking presence + etag of every fragment we can observe.
// `unknown` is set when a fragment's state cannot be determined this round (its chain is
// not in the caller's set, or its listing failed and the fragment wasn't among the
// collected entries). `bad` (checked first by the caller) is definite evidence from a
// chain we did observe, so it stands regardless of `unknown`.
struct FragmentCheck {
  std::optional<Suspect> bad;
  bool unknown = false;
  std::vector<const ChunkMeta *> dataFragments;
};

FragmentCheck checkFragments(const BlobMeta &meta,
                             const ChunkId &ecFragmentId,
                             const std::vector<flat::ChainId> &blobChains,
                             const std::set<flat::ChainId> &ecChainSet,
                             const EcFragmentListing &listing) {
  FragmentCheck check;
  check.dataFragments.reserve(meta.dataFragments);
  for (size_t idx = 0; idx < blobChains.size() && !check.bad; idx++) {
    auto chain = blobChains[idx];
    if (!ecChainSet.contains(chain)) {
      check.unknown = true;
      continue;
    }
    auto *fragment = listing.findFragment(chain, ecFragmentId);
    if (fragment == nullptr) {
      if (listing.failedChains.contains(chain)) {
        check.unknown = true;
      } else {
        check.bad = Suspect{"missing-fragment", fmt::format("fragment #{} on chain {} not found", idx, chain)};
      }
      continue;
    }
    if (fragment->etag != meta.etag) {
      check.bad = Suspect{"etag-mismatch", fmt::format("fragment #{} on chain {} is {}", idx, chain, *fragment)};
      continue;
    }
    if (idx < meta.dataFragments) {
      check.dataFragments.push_back(fragment);
    }
  }
  return check;
}

// Per-blob verdicts of one scan round.
struct BlobVerdicts {
  std::map<ChunkId, Suspect> suspects;  // definite inconsistencies, pending the meta re-read
  std::set<ChunkId> match;
  std::set<ChunkId> unverified;
  size_t unresolvedChainBlobs = 0;
  std::optional<Status> firstResolveError;
};

BlobVerdicts classifyBlobs(const std::map<ChunkId, BlobMeta> &blobs,
                           const std::set<flat::ChainId> &ecChainSet,
                           bool groupMode,
                           const EcFragmentListing &listing,
                           const std::shared_ptr<const hf3fs::client::RoutingInfo> &routing) {
  BlobVerdicts verdicts;
  for (auto &[blobId, meta] : blobs) {
    auto blobChains = meta.ecChains(routing);
    if (!blobChains) {
      // A blob whose EC chain set cannot be resolved (e.g. it was encoded against a
      // chain table version no longer in the routing info) must not fail the op:
      // pagination would then retry the same page forever and the whole CR chain would
      // never get scanned. Report it unverified and move on.
      verdicts.unresolvedChainBlobs++;
      if (!verdicts.firstResolveError) verdicts.firstResolveError = blobChains.error();
      verdicts.unverified.insert(blobId);
      continue;
    }

    bool anyCovered =
        std::any_of(blobChains->begin(), blobChains->end(), [&](auto chain) { return ecChainSet.contains(chain); });
    if (!anyCovered) {
      // Single-chain mode: a blob not referencing this EC chain belongs to another
      // (crChain, ecChain) pair's scan — skip silently, matching the historical
      // semantics. Group mode: the caller expects its set to cover every blob on the
      // CR chain, so a blob with no overlap at all cannot be verified this round —
      // report it unverified so the caller's completeness accounting sees it.
      if (groupMode) {
        verdicts.unverified.insert(blobId);
      }
      continue;
    }

    auto ecFragmentId = getChunkId(blobId, ChunkType::ECFragmentChunk);
    auto check = checkFragments(meta, ecFragmentId, *blobChains, ecChainSet, listing);
    if (check.bad) {
      verdicts.suspects[blobId] = std::move(*check.bad);
      continue;
    }
    if (!groupMode) {
      verdicts.match.insert(blobId);
      continue;
    }
    if (check.unknown) {
      verdicts.unverified.insert(blobId);
      continue;
    }
    // All fragments present with matching etags: they belong to the same encode as this
    // meta, so the CRC invariant must hold regardless of concurrent rewrites.
    if (auto mismatch = combinedFragmentCrcMismatch(meta, check.dataFragments)) {
      verdicts.suspects[blobId] = std::move(*mismatch);
    } else {
      verdicts.match.insert(blobId);
    }
  }
  return verdicts;
}

// Reload the meta chunk of each suspect to rule out concurrent modification: a blob
// removed (kChunkNotFound) or re-encoded (etag changed) in between is not corruption.
CoTryTask<std::vector<BlobList::CorruptBlobInfo>> confirmSuspects(ExecutionContextWrapper &context,
                                                                  flat::ChainId crChain,
                                                                  const std::map<ChunkId, BlobMeta> &blobs,
                                                                  const std::map<ChunkId, Suspect> &suspects) {
  std::vector<ReadIO> reads;
  reads.reserve(suspects.size());
  for (const auto &suspect : suspects) {
    reads.push_back(context.createReadIO(crChain, suspect.first, ChunkType::MetaChunk, 0, 0, nullptr, nullptr));
  }
  if (!reads.empty()) {
    co_await context.batchRead({reads.begin(), reads.end()}, false);
  }

  std::vector<BlobList::CorruptBlobInfo> corruptBlobs;
  for (auto &read : reads) {
    auto status = read.status();
    if (!status) {
      if (status.code() == StorageClientCode::kChunkNotFound) {
        continue;
      }
      co_return makeError(status);
    }
    auto blobId = getBlobId(read.chunkId);
    auto &meta = blobs.at(blobId);
    if (read.result.etag == meta.etag) {
      auto &suspect = suspects.at(blobId);
      auto msg = fmt::format("Blob {}@{} meta {}, {}: {}", blobId, crChain, meta, suspect.category, suspect.detail);
      XLOGF(CRITICAL, "{}", msg);
      corruptBlobs.push_back({blobId, meta, std::move(msg)});
    }
  }
  co_return corruptBlobs;
}

}  // namespace

CoTryTask<CheckBlobsResult> StorageClientBlobImpl::checkBlobsImpl(ExecutionContextWrapper &context,
                                                                  const CheckBlobsOp &checkBlobs) {
  std::set<flat::ChainId> ecChainSet(checkBlobs.ecChains.begin(), checkBlobs.ecChains.end());
  if (!inBlobIdRange(checkBlobs.range) || checkBlobs.range.end <= checkBlobs.range.begin ||
      checkBlobs.range.maxNumChunkIdsToProcess == 0 || checkBlobs.ecChains.empty() ||
      ecChainSet.size() != checkBlobs.ecChains.size()) {
    co_return makeError(StorageClientCode::kInvalidArg);
  }

  // Single-chain mode keeps the historical semantics: etag-only check against one EC
  // chain, matched blobs are reported in `blobs`. Group mode (the caller passed the CR
  // group's full EC chain set) additionally requires every fragment present and combines
  // the data fragment CRCs against meta.checksum; blobs whose fragments cannot all be
  // observed this round land in `unverifiedBlobs` instead.
  const bool groupMode = checkBlobs.ecChains.size() > 1;

  auto page = co_await listBlobMetaPage(context, checkBlobs.chainId(), checkBlobs.range);
  CO_RETURN_ON_ERROR(page);
  if (page->blobs.empty()) {
    co_return BlobList();
  }

  // incrementedAsBigEndian() here is the exclusive upper bound of the inclusive blob interval
  // [first, last] — a genuine multi-element range, not a point range like the remove sites that
  // must use rangeEndForCurrentChunk(). It is safe as is: (a) this goes through the listChunks
  // path (batchQueryChunks), which has no CLASSIC point-query rewrite even when the page holds a
  // single blob and end == begin.incrementedAsBigEndian(); (b) no valid 0x03-namespace id sorts
  // inside (ec(last), ec(last)+1) because blob ids cannot be prefixes of each other
  // (length-prefixed table + fixed-size uuid, or fixed 16-byte file-style ids). Caveat: (b) is an
  // encoding invariant, not a contract of incrementedAsBigEndian() — revisit if a
  // prefix-extensible blob id layout ever lands in this namespace.
  ChunkId ecBegin = getChunkId(getBlobId(page->blobs.begin()->first), ChunkType::ECFragmentChunk);
  ChunkId ecEnd =
      getChunkId(getBlobId(page->blobs.rbegin()->first).incrementedAsBigEndian(), ChunkType::ECFragmentChunk);
  auto listing =
      co_await listEcFragments(context, checkBlobs.ecChains, ecBegin, ecEnd, checkBlobs.range.maxNumChunkIdsToProcess);
  // The op fails only when every chain failed (which for single-chain mode matches the
  // historical behavior). A partial failure keeps the healthy chains' verdicts: definite
  // evidence (missing fragment / etag mismatch) observed there is still reported, only
  // blobs whose remaining fragments sit on the failed chains degrade to `unverifiedBlobs`.
  if (listing.failedChains.size() == checkBlobs.ecChains.size()) {
    co_return makeError(*listing.firstError);
  }

  auto verdicts = classifyBlobs(page->blobs, ecChainSet, groupMode, listing, getCurrentRoutingInfo());
  if (verdicts.unresolvedChainBlobs > 0) {
    XLOGF(WARN,
          "checkBlobs on {} could not resolve the EC chains of {} blobs, first error: {}",
          checkBlobs.chainId(),
          verdicts.unresolvedChainBlobs,
          *verdicts.firstResolveError);
  }

  auto corruptBlobs = co_await confirmSuspects(context, checkBlobs.chainId(), page->blobs, verdicts.suspects);
  CO_RETURN_ON_ERROR(corruptBlobs);

  BlobList blobList;
  if (page->nextEnd) {
    blobList.nextRange = checkBlobs.range;
    // listChunks iterates from large to small, so we advance pagination by shrinking the end (lower bound).
    blobList.nextRange->end = *page->nextEnd;
  }
  blobList.blobs.reserve(verdicts.match.size());
  for (auto &blobId : verdicts.match) {
    blobList.blobs.push_back({blobId, page->blobs.at(blobId)});
  }
  blobList.unverifiedBlobs.reserve(verdicts.unverified.size());
  for (auto &blobId : verdicts.unverified) {
    blobList.unverifiedBlobs.push_back({blobId, page->blobs.at(blobId)});
  }
  blobList.failedEcChains.assign(listing.failedChains.begin(), listing.failedChains.end());
  blobList.corruptBlobs = std::move(*corruptBlobs);
  co_return blobList;
}

CoTryTask<void> StorageClientBlobImpl::batchCheckBlobs(std::span<CheckBlobsOp> checkOps,
                                                       const flat::UserInfo &userInfo,
                                                       const txn::TransactionOptions &options,
                                                       std::vector<CheckBlobsOp *> *failedIOs) {
  co_await startTransactions(MethodType::batchCheckBlobs,
                             checkOps,
                             &StorageClientBlobImpl::checkBlobsImpl,
                             userInfo,
                             options,
                             validateChunkIdRange,
                             failedIOs);
  co_return Void{};
}

}  // namespace hf3fs::storage::client::blob
