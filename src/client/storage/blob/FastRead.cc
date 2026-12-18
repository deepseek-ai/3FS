#include <array>
#include <cstring>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientImpl.h"
#include "client/storage/StorageClientTxn.h"
#include "client/storage/blob/Blob.h"
#include "client/storage/blob/ECReadInternal.h"
#include "client/storage/blob/FastReadOptions.h"
#include "client/storage/blob/Helper.h"
#include "client/storage/blob/Metrics.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/monitor/Sample.h"
#include "common/utils/Coroutine.h"
#include "common/utils/FaultInjection.h"
#include "common/utils/MagicEnum.hpp"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "fbs/storage/Common.h"

namespace hf3fs::storage::client::blob {

namespace {

// Why one IO could not be completed on the fast path and must fall back to the
// transaction path. The enumerator name IS the "tag" of num_fast_read_fallback (via
// magic_enum), hence the snake_case.
enum class FallbackReason : size_t {
  fault_injection = 0,
  cr_read_failed,
  meta_and_data,
  meta_corrupt,
  empty_etag,
  bad_encoding,
  routing,
  need_reconstruct,
  frag_not_found,
  frag_chain_unavailable,
  frag_read_failed,
  frag_etag_mismatch,
  frag_short_read,
  checksum,
};

// Per-reason variants of the request tag set for num_fast_read_fallback. Building a
// TagSet deep-copies the whole tag map, so the variants are created once and cached: the
// fast path serves only batchRead, hence requestTagSet has the same content on every call.
// Do NOT reuse this helper for another methodType or an enriched tag set — the static
// cache would silently keep serving the first caller's tags (the assert below catches it).
const monitor::TagSet &fallbackTagSet(const monitor::TagSet &requestTagSet, FallbackReason reason) {
  static const auto cachedRequestTagSet = requestTagSet;
  static const auto tagSets = [&requestTagSet] {
    std::array<monitor::TagSet, magic_enum::enum_count<FallbackReason>()> sets;
    for (auto r : magic_enum::enum_values<FallbackReason>()) {
      sets[static_cast<size_t>(r)] =
          requestTagSet.newTagSet(monitor::TagKey::kTag, std::string(magic_enum::enum_name(r)));
    }
    return sets;
  }();
  XLOGF_IF(DFATAL,
           requestTagSet != cachedRequestTagSet,
           "BUG: fallbackTagSet called with a tag set different from the cached one");
  return tagSets[static_cast<size_t>(reason)];
}

// Mirror of ExecutionContextWrapper::checkReadResult's metric recording, so the per-chunk
// read metrics (num_readed_chunks & co.) keep counting fast-path traffic instead of only
// the fallback's. The slow path's empty-etag FATAL is not replicated here: the fast path
// answers an empty etag by falling back (see classifyCrReadResult), and the transaction
// path enforces the invariant when it re-reads.
void recordChunkReadMetrics(std::span<ReadIO> reads,
                            const ChunkTagSets &chunkTags,
                            const monitor::TagSet &requestTagSet) {
  for (auto &read : reads) {
    const auto &tagset = chunkTags.of(read.chunkId);
    if (read.result.lengthInfo) {
      num_readed_chunks.addSample(1, tagset);
      num_readed_chunk_bytes.addSample(*read.result.lengthInfo, tagset);
      num_read_chunk_exists.addSample(1, tagset);
    } else if (read.statusCode() != StorageClientCode::kChunkNotFound) {
      num_read_chunk_failed.addSample(1, errorTagSet(requestTagSet, read.statusCode()));
    } else {
      num_read_chunk_not_found.addSample(1, tagset);
    }
  }
}

// Per-ReadIO state across the two fast-path rounds.
struct FastReadState {
  ReadIO *io = nullptr;
  std::optional<BlobMeta> blobMeta;
  uint32_t newLength = 0;
  // Round 2 (EC blobs only): the read covers fragments [firstFrag, lastFrag], one
  // contiguous range per fragment (no overwrite range on the fast path), recomputed on
  // the fly by fragmentRange(). fragBegin is the flat index of this IO's first fragment
  // read in the shared fragReads vector.
  std::vector<flat::ChainId> ecChains;
  uint32_t firstFrag = 0;
  uint32_t lastFrag = 0;
  size_t fragBegin = 0;
  bool needEC = false;
  bool done = false;
  std::optional<FallbackReason> fallbackReason;
  bool metaHintUsable = false;

  // The hint may only be reused by the fallback when the failure says nothing about the
  // meta being stale; not-found/etag-mismatch failures mean it IS stale.
  void failOver(FallbackReason reason, bool hintUsable = false) {
    fallbackReason = reason;
    metaHintUsable = hintUsable && blobMeta.has_value();
  }
};

// Fragment-local intersection of the blob range [offset, end) with fragment `frag`.
IORange fragmentRange(uint32_t frag, uint32_t offset, uint32_t end, uint32_t fragmentLength) {
  auto begin = std::max(offset, frag * fragmentLength);
  return IORange(begin - frag * fragmentLength, std::min(end, (frag + 1) * fragmentLength) - begin);
}

// Classify one IO from the round-1 single-RPC snapshot: complete it right away (CR data
// present / blob absent / empty read), stage it for the round-2 fragment read (EC blob,
// all chains available), or mark it for fallback. Returns the number of round-2 fragment
// reads the IO needs (0 unless staged).
size_t classifyCrReadResult(FastReadState &st,
                            ReadIO &dataRead,
                            ReadIO &metaRead,
                            const std::shared_ptr<const hf3fs::client::RoutingInfo> &routing,
                            const monitor::TagSet &requestTagSet) {
  auto &read = *st.io;

  if (FAULT_INJECTION()) {
    st.failOver(FallbackReason::fault_injection);
    return 0;
  }

  auto dataStatus = dataRead.status();
  auto metaStatus = metaRead.status();
  if ((!dataStatus && !isChunkNotFound(dataStatus)) || (!metaStatus && !isChunkNotFound(metaStatus))) {
    st.failOver(FallbackReason::cr_read_failed);
    return 0;
  }

  if (!metaStatus) {
    // No blob meta: the blob is stored as CR, or absent. Both outcomes are final — the
    // single-RPC snapshot cannot observe a CR<->EC transition halfway, and the
    // transaction path would return the same result without retrying.
    if (dataStatus) {
      if (dataRead.result.etag.empty()) {
        // The transaction path treats an empty etag on a successful read as a server bug
        // (checkReadResult FATALs) — same as the empty meta etag below, don't return it
        // silently; fall back and let the transaction path enforce the contract.
        st.failOver(FallbackReason::empty_etag);
        return 0;
      }
      num_data_exists.addSample(1, requestTagSet);
      read_cr_bytes.addSample(*dataRead.result.lengthInfo, requestTagSet);
      if (dataRead.data != read.data && dataRead.data != nullptr && *dataRead.result.lengthInfo > 0) {
        // inline transmission repointed the sub-read at its allocated buffer
        memcpy(read.data, dataRead.data, *dataRead.result.lengthInfo);
      }
      setResultOfOp(st.io, std::move(dataRead.result));
    } else {
      setResultOfOp(st.io, IOResult(StorageClientCode::kChunkNotFound));
    }
    st.done = true;
    return 0;
  }

  // blob meta exists
  if (dataStatus) {
    // Meta + data both present is kFoundBug territory; let the transaction path observe
    // and report it.
    st.failOver(FallbackReason::meta_and_data);
    return 0;
  }
  num_meta_exists.addSample(1, requestTagSet);
  auto &blobMeta = st.blobMeta.emplace();
  if (!blobMeta.deserialize(read.chainId(), read.chunkId, std::move(metaRead.result))) {
    st.blobMeta.reset();
    st.failOver(FallbackReason::meta_corrupt);
    return 0;
  }
  auto ec = blobMeta.getErasureCode();
  if (!ec) {
    st.blobMeta.reset();
    st.failOver(FallbackReason::bad_encoding);
    return 0;
  }
  if (blobMeta.etag.empty()) {
    // A server that returns no etag (e.g. an old version) voids the etag comparison that
    // protects the window between the two rounds — an empty fragment etag would "match"
    // an empty meta etag. The transaction path rejects empty etags on read.
    st.blobMeta.reset();
    st.failOver(FallbackReason::empty_etag);
    return 0;
  }

  if (read.offset >= blobMeta.length || read.length == 0) {
    auto checksum = ChecksumInfo::create(ChecksumType::CRC32C, (uint8_t *)nullptr, 0);
    setResultOfOp(st.io, blobMeta.createBlobIOResult(0, checksum));
    st.done = true;
    return 0;
  }

  st.newLength = std::min(blobMeta.length - read.offset, read.length);
  auto fragmentLength = ec->fragmentLength;
  st.firstFrag = read.offset / fragmentLength;
  st.lastFrag = (read.offset + st.newLength - 1) / fragmentLength;
  auto ecChains = blobMeta.ecChains(routing);
  if (!ecChains) {
    st.failOver(FallbackReason::routing, /*hintUsable=*/true);
    return 0;
  }
  st.ecChains = std::move(*ecChains);

  for (auto fragmentIdx = st.firstFrag; fragmentIdx <= st.lastFrag; fragmentIdx++) {
    if (!checkChainAvailable(*routing->raw(), st.ecChains.at(fragmentIdx), {})) {
      // Needs reconstruction; only the transaction path does that. The meta itself is
      // not suspect, so pass it along as a hint.
      st.failOver(FallbackReason::need_reconstruct, /*hintUsable=*/true);
      return 0;
    }
  }
  st.needEC = true;
  return st.lastFrag - st.firstFrag + 1;
}

// Verify one IO's round-2 fragment reads (status, etag against the round-1 meta, length,
// checksum) and complete it, or mark it for fallback. The data already sits in the user
// buffer; on fallback the transaction path simply overwrites it.
void finishEcRead(FastReadState &st, std::span<ReadIO> fragReads, const monitor::TagSet &requestTagSet) {
  auto &read = *st.io;
  const auto &blobMeta = *st.blobMeta;

  if (FAULT_INJECTION()) {
    st.failOver(FallbackReason::fault_injection, /*hintUsable=*/true);
    return;
  }

  std::optional<FallbackReason> reason;
  bool metaHintUsable = true;
  size_t bytes = 0;
  auto fragmentLength = blobMeta.fragmentLength();
  auto readEnd = read.offset + st.newLength;
  auto checksum = ChecksumInfo::create(ChecksumType::CRC32C, (uint8_t *)nullptr, 0);
  size_t idx = st.fragBegin;
  // Same loop shape as the round-2 build in fastReadAttempt, so idx walks exactly this
  // IO's reads.
  for (auto fragmentIdx = st.firstFrag; !reason && fragmentIdx <= st.lastFrag; fragmentIdx++) {
    auto range = fragmentRange(fragmentIdx, read.offset, readEnd, fragmentLength);
    auto &frag = fragReads[idx++];
    auto status = frag.status();
    if (!status) {
      if (isChunkNotFound(status)) {
        // The blob was rewritten/removed between the two rounds; the cached meta is
        // stale, so the fallback must re-read it.
        reason = FallbackReason::frag_not_found;
        metaHintUsable = false;
      } else if (status.code() == StorageClientCode::kChainUnavailable) {
        // Chain went down between the pre-check and the read (fail-fast, see the round-2
        // build loop). The meta is not suspect: the fallback reconstructs.
        reason = FallbackReason::frag_chain_unavailable;
      } else {
        reason = FallbackReason::frag_read_failed;
      }
      break;
    }
    if (frag.result.etag != blobMeta.etag) {
      reason = FallbackReason::frag_etag_mismatch;
      metaHintUsable = false;
      break;
    }
    if (*frag.result.lengthInfo != frag.length) {
      reason = FallbackReason::frag_short_read;
      break;
    }
    auto intended = read.data + fragmentIdx * fragmentLength + range.offset - read.offset;
    if (frag.data != intended && frag.data != nullptr) {
      // inline transmission repointed the sub-read at its allocated buffer
      memcpy(intended, frag.data, frag.length);
    }
    // Reuse the per-range checksum the server computed and the transport layer already
    // verified against the received bytes (verifyChecksum runs before this loop, and a
    // mismatch would have failed frag.status() above). Re-hashing the user buffer here
    // would be a second CRC32C pass over the same data. Fall back to computing locally
    // only if the server returned no usable CRC32C (e.g. checksum type is NONE).
    if (frag.result.checksum.type == ChecksumType::CRC32C) {
      if (!checksum.combine(frag.result.checksum, frag.length)) {
        reason = FallbackReason::checksum;
        break;
      }
    } else {
      auto crc = ChecksumInfo::create(ChecksumType::CRC32C, intended, frag.length);
      if (!checksum.combine(crc, frag.length)) {
        reason = FallbackReason::checksum;
        break;
      }
    }
    bytes += frag.length;
  }
  if (!reason) {
    // Guards the loop shape staying in sync with the round-2 build in fastReadAttempt
    // (exactly one read per fragment); a mismatch would silently consume other IOs' reads.
    XLOGF_IF(FATAL,
             idx != st.fragBegin + (st.lastFrag - st.firstFrag + 1),
             "BUG: fast read fragment loop out of sync: idx {} fragBegin {} frags [{}, {}]",
             idx,
             st.fragBegin,
             st.firstFrag,
             st.lastFrag);
    auto fullRead = read.offset == 0 && st.newLength == blobMeta.length;
    if (fullRead && checksum != blobMeta.checksum) {
      XLOGF(DFATAL,
            "Blob {}@{} fast read checksum {} != {}, meta {}",
            read.chunkId,
            read.chainId(),
            checksum,
            blobMeta.checksum,
            blobMeta);
      reason = FallbackReason::checksum;
      metaHintUsable = false;
    }
  }
  if (reason) {
    st.failOver(*reason, metaHintUsable);
    return;
  }

  read_ec_bytes.addSample(bytes, requestTagSet);
  setResultOfOp(st.io, blobMeta.createBlobIOResult(st.newLength, checksum));
  st.done = true;
}

}  // namespace

CoTask<void> StorageClientBlobImpl::fastReadAttempt(const std::vector<ReadIO *> &readIOs,
                                                    const flat::UserInfo &userInfo,
                                                    const ReadOptions &options,
                                                    const monitor::TagSet &requestTagSet,
                                                    std::vector<ReadIO *> &fallbackIOs,
                                                    std::unordered_map<const ReadIO *, BlobMeta> &metaHints) {
  if (readIOs.empty()) co_return;
  num_fast_read_ops.addSample(readIOs.size(), requestTagSet);

  thread_local FastReadOptionsCache optionsCache;
  auto readOptions = optionsCache.get(options, config_.read_fast_path_max_retry_time(), config_.retry());
  // Per-chunk-type metric tag sets, prebuilt once per user call like the transaction path
  // does (see ChunkTagSets).
  ChunkTagSets chunkTags{requestTagSet};

  // Round 1: read CR data + blob meta of every IO in one batchMultiRead. Each IO's two
  // sub-reads share one MultiReadIO, so they are served by a single RPC snapshot
  // (CR<->EC transitions flip data/meta atomically w.r.t. one RPC), same as readCR.
  std::vector<FastReadState> states;
  states.reserve(readIOs.size());
  // Two sub-reads per IO, flat: [2*i] = DataChunk (into the user buffer), [2*i+1] =
  // MetaChunk (inline).
  std::vector<ReadIO> crReads;
  crReads.reserve(2 * readIOs.size());
  for (auto io : readIOs) {
    states.emplace_back().io = io;
    // the blob id already is the DataChunk id
    // A metadata-only probe must not expose a caller's unused buffer to the CR client.
    crReads.push_back(txnClient_->createReadIO(io->chainId(),
                                               io->chunkId,
                                               io->offset,
                                               io->length,
                                               io->length ? io->data : nullptr,
                                               io->length ? io->buffer : nullptr));
    crReads.push_back(
        txnClient_
            ->createReadIO(io->chainId(), getChunkId(io->chunkId, ChunkType::MetaChunk), 0, 4096, nullptr, nullptr));
  }
  num_read_cr.addSample(states.size(), requestTagSet);

  std::vector<MultiReadIO> multiReads;
  multiReads.reserve(states.size());
  for (size_t i = 0; i < states.size(); i++) {
    // Fail fast on an unavailable chain: kChainUnavailable is not a permanent error, so
    // without this a single bad chain would hold the whole batch hostage for the full
    // retry budget before the fallback (the only path that can read around it) runs.
    multiReads.push_back(txnClient_->createMultiReadIO({&crReads[2 * i], 2}, /*failFastIfChainUnavailable=*/true));
  }
  co_await txnClient_->batchMultiRead({multiReads.data(), multiReads.size()}, userInfo, *readOptions);
  recordChunkReadMetrics({crReads.data(), crReads.size()}, chunkTags, requestTagSet);

  auto routing = getCurrentRoutingInfo();
  size_t totalFragReads = 0;
  for (size_t i = 0; i < states.size(); i++) {
    totalFragReads += classifyCrReadResult(states[i], crReads[2 * i], crReads[2 * i + 1], routing, requestTagSet);
  }

  // Round 2: read the EC fragments of all remaining IOs in one batchRead, straight into
  // the user buffers (with no overwrite range every fragment range lands inside the user
  // buffer, so no extra allocation and no copy are needed).
  std::vector<ReadIO> fragReads;
  fragReads.reserve(totalFragReads);
  for (auto &st : states) {
    if (!st.needEC) continue;
    auto &read = *st.io;
    auto fragmentLength = st.blobMeta->fragmentLength();
    auto readEnd = read.offset + st.newLength;
    auto fragChunkId = getChunkId(read.chunkId, ChunkType::ECFragmentChunk);
    st.fragBegin = fragReads.size();
    for (auto fragmentIdx = st.firstFrag; fragmentIdx <= st.lastFrag; fragmentIdx++) {
      auto range = fragmentRange(fragmentIdx, read.offset, readEnd, fragmentLength);
      auto dataOffset = fragmentIdx * fragmentLength + range.offset - read.offset;
      fragReads.push_back(txnClient_->createReadIO(st.ecChains.at(fragmentIdx),
                                                   fragChunkId,
                                                   range.offset,
                                                   range.length,
                                                   read.data + dataOffset,
                                                   read.buffer));
      // The chain availability pre-check in classifyCrReadResult races with chain state
      // changes; if a chain goes down in between, give up after one real attempt instead
      // of burning the whole retry budget — only the transaction path can reconstruct
      // around a dead chain.
      fragReads.back().failFastIfChainUnavailable = true;
    }
    num_read_ec.addSample(1, requestTagSet);
  }

  if (!fragReads.empty()) {
    co_await txnClient_->batchRead({fragReads.data(), fragReads.size()}, userInfo, *readOptions);
    recordChunkReadMetrics({fragReads.data(), fragReads.size()}, chunkTags, requestTagSet);
  }

  for (auto &st : states) {
    if (st.needEC) finishEcRead(st, {fragReads.data(), fragReads.size()}, requestTagSet);
  }

  // Hand over: completed IOs already carry their result; the rest go to the transaction
  // path, with the round-1 meta attached when it is known not to be stale.
  for (auto &st : states) {
    if (st.done) {
      num_fast_read_completed.addSample(1, requestTagSet);
      continue;
    }
    XLOGF_IF(FATAL, !st.fallbackReason, "BUG: fast read state neither done nor marked for fallback");
    num_fast_read_fallback.addSample(1, fallbackTagSet(requestTagSet, *st.fallbackReason));
    fallbackIOs.push_back(st.io);
    if (st.metaHintUsable) {
      metaHints.emplace(st.io, std::move(*st.blobMeta));
    }
  }
}

CoTryTask<void> StorageClientBlobImpl::batchReadFastPath(std::span<ReadIO> readIOs,
                                                         const flat::UserInfo &userInfo,
                                                         const ReadOptions &options,
                                                         std::vector<ReadIO *> *failedIOs) {
  constexpr auto methodType = MethodType::batchRead;
  auto startTime = hf3fs::SteadyClock::now();
  auto requestTagSet = monitor::instanceTagSet(std::string{magic_enum::enum_name(methodType)});
  auto userTagSet = requestTagSet.newTagSet(monitor::TagKey::kUid, fmt::to_string(userInfo.uid));
  monitor::ScopedLatencyWriter overallLatency(overall_latency, requestTagSet);
  monitor::ScopedCounterWriter userCalls(concurrent_user_calls,
                                         atomic_concurrent_user_calls[static_cast<size_t>(methodType)].value,
                                         1,
                                         requestTagSet);
  num_running_ops.addSample(1, requestTagSet);
  SCOPE_EXIT { num_running_ops.addSample(-1, requestTagSet); };

  std::vector<ReadIO *> ioPtrs = createVectorOfPtrsFromOps<ReadIO>(readIOs);
  std::vector<ReadIO *> failedIOVec;
  if (failedIOs == nullptr) failedIOs = &failedIOVec;

  auto validOps = validateDataRange<ReadIO>(ioPtrs);
  XLOGF_IF(ERR,
           validOps.empty(),
           "Empty list of IOs: all the {} {} IOs are invalid",
           readIOs.size(),
           magic_enum::enum_name(methodType));

  std::vector<ReadIO *> fastOps;
  fastOps.reserve(validOps.size());
  for (auto op : validOps) {
    if (!isBlobId(op->chunkId)) {
      setErrorCodeOfOp(op, Status(StorageClientCode::kInvalidArg, "chunkId is not blobId"));
      continue;
    }
    fastOps.push_back(op);
  }

  std::vector<ReadIO *> fallbackIOs;
  std::unordered_map<const ReadIO *, BlobMeta> metaHints;
  co_await fastReadAttempt(fastOps, userInfo, options, requestTagSet, fallbackIOs, metaHints);

  if (!fallbackIOs.empty()) {
    auto txnOptions = createOptions(options);
    // metaHints is only read (never mutated) by the concurrently running transactions.
    co_await runTransactions(
        methodType,
        fallbackIOs,
        [this, &metaHints](ExecutionContextWrapper &context, const ReadIO &read) -> CoTask<IOResult> {
          const BlobMeta *hint = nullptr;
          if (context.iteration == 0) {
            if (auto it = metaHints.find(&read); it != metaHints.end()) hint = &it->second;
          }
          co_return co_await readImplInner(context, read, hint);
        },
        userInfo,
        txnOptions,
        requestTagSet,
        userTagSet);
  }

  addMetrics(readIOs, requestTagSet, userTagSet, startTime);
  collectFailedOps(ioPtrs, *failedIOs, methodType, userInfo);
  reportNumFailedOps(*failedIOs, methodType, userInfo);
  co_return Void{};
}

}  // namespace hf3fs::storage::client::blob
