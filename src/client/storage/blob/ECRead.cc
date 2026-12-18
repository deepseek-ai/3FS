#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <folly/Varint.h>
#include <folly/logging/xlog.h>
#include <memory>
#include <random>
#include <set>
#include <span>
#include <vector>

#include "client/mgmtd/RoutingInfo.h"
#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientImpl.h"
#include "client/storage/blob/Blob.h"
#include "client/storage/blob/ECReadInternal.h"
#include "client/storage/blob/Metrics.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/net/ib/RDMABuf.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/mgmtd/RoutingInfo.h"
#include "fbs/storage/Common.h"
#include "fmt/core.h"

namespace hf3fs::storage::client::blob {

static std::map<uint32_t, std::vector<IORange>> mergeReadRanges(
    const std::set<uint32_t> &unavailable,
    const std::map<uint32_t, std::vector<IORange>> &ecRanges,
    const std::map<uint32_t, std::vector<IORange>> &reconstructReadRanges) {
  if (ecRanges.empty()) return reconstructReadRanges;
  if (reconstructReadRanges.empty()) return ecRanges;

  auto res = std::map<uint32_t, std::vector<IORange>>();
  for (auto &[fragmentIdx, ranges] : ecRanges) {
    if (!unavailable.contains(fragmentIdx)) {
      res[fragmentIdx] = ranges;
    }
  }
  for (auto &[fragmentIdx, ranges2] : reconstructReadRanges) {
    XLOGF_IF(FATAL, unavailable.contains(fragmentIdx), "BUG");
    auto &ranges = res[fragmentIdx];
    ranges.insert(ranges.end(), ranges2.begin(), ranges2.end());
    IORange::merge(ranges);
    XLOGF_IF(FATAL, ranges.empty(), "BUG");
  }

  return res;
}

static Result<Void> getECReconstructReadRanges(const ECRead &ecRead,
                                               const std::shared_ptr<const hf3fs::client::RoutingInfo> &routingInfo,
                                               const std::map<uint32_t, std::vector<IORange>> &dataRanges,
                                               std::map<uint32_t, std::vector<IORange>> &reconstructReadRanges,
                                               std::set<uint32_t> &unavailable) {
  const auto &ec = ecRead.ec;
  const auto &ecChains = ecRead.ecChains;

  std::set<uint32_t> reconstructFragments;
  std::set<uint32_t> includeFragments;
  std::vector<IORange> reconstructRanges;
  for (auto &[fragmentIdx, ranges] : dataRanges) {
    auto &chainId = ecChains.at(fragmentIdx);
    if (!checkChainAvailable(*routingInfo->raw(), chainId, ecRead.injectErrorChain)) {
      unavailable.insert(fragmentIdx);
      reconstructFragments.insert(fragmentIdx);
      for (auto &r : ranges) {
        reconstructRanges.push_back(r.align(ec.alignSize));
      }
    } else {
      includeFragments.insert(fragmentIdx);
    }
  }

  if (reconstructFragments.empty()) return Void{};

  std::set<uint32_t> unavailableFragments;
  for (uint32_t fragmentIdx = 0; fragmentIdx < ecRead.blobMeta.totalFragments(); fragmentIdx++) {
    auto &chainId = ecChains.at(fragmentIdx);
    if (!checkChainAvailable(*routingInfo->raw(), chainId, ecRead.injectErrorChain)) {
      unavailableFragments.insert(fragmentIdx);
    }
  }

  auto fragmentsNeeded = ec.instance->fragmentsNeeded(reconstructFragments, includeFragments, unavailableFragments);
  if (!fragmentsNeeded) {
    return makeError(StorageClientCode::kNotAvailable, "too many unavailable fragments, can't reconstruct");
  }

  IORange::merge(reconstructRanges);
  for (auto fragmentIdx : *fragmentsNeeded) {
    reconstructReadRanges[fragmentIdx] = reconstructRanges;
  }

  return Void{};
}

static Result<Void> createReads(ExecutionContextWrapper &context,
                                ECRead &ecRead,
                                const std::map<uint32_t, std::vector<IORange>> &readRanges,
                                std::map<uint32_t, std::span<ReadIO>> &reads,
                                std::vector<ReadIO> &flatReads,
                                std::vector<IOBuffer> &iobufs,
                                net::RDMABuf dataBuffer,
                                net::RDMABuf extraBuffer,
                                std::vector<net::RDMABuf> allocBufs,
                                size_t inlineReadSize) {
  const auto &ecChains = ecRead.ecChains;
  auto fragChunkId = getChunkId(ecRead.blobId, ChunkType::ECFragmentChunk);

  size_t totalReads = 0;
  for (auto &[fragmentIdx, ranges] : readRanges) totalReads += ranges.size();
  // Exact reserves: the per-fragment spans below alias into flatReads and the ReadIOs
  // hold IOBuffer pointers into iobufs, so neither may reallocate.
  flatReads.reserve(totalReads);
  iobufs.reserve(totalReads);

  size_t allocIdx = 0;
  for (auto &[fragmentIdx, ranges] : readRanges) {
    auto fragmentOffset = fragmentIdx * ecRead.ec.fragmentLength;
    auto fragmentBegin = flatReads.size();
    for (auto range : ranges) {
      net::RDMABuf buf;
      if (ecRead.dataRange.contains(IORange(fragmentOffset + range.offset, range.length))) {
        buf = dataBuffer.subrange(fragmentOffset + range.offset - ecRead.dataRange.offset, range.length);
        XLOGF_IF(FATAL, !buf, "BUG");
      } else if (range.length > inlineReadSize) {
        buf = extraBuffer.takeFirst(range.length);
        if (!buf) {
          XLOGF_IF(FATAL, allocIdx >= allocBufs.size(), "BUG: ran out of allocated buffers");
          buf = allocBufs[allocIdx++];
        }
        XLOGF_IF(FATAL, !buf, "BUG");
      }
      if (buf) {
        iobufs.emplace_back(buf);
      }
      flatReads.push_back(context.client.createReadIO(ecChains.at(fragmentIdx),
                                                      fragChunkId,
                                                      range.offset,
                                                      range.length,
                                                      buf ? buf.ptr() : nullptr,
                                                      buf ? &iobufs.back() : nullptr));
    }
    reads[fragmentIdx] = std::span<ReadIO>(flatReads.data() + fragmentBegin, ranges.size());
  }

  return Void{};
}

static Result<ChecksumInfo> finishRead(const ECRead &ecRead,
                                       uint32_t fragmentIdx,
                                       const IORange &range,
                                       const std::map<uint32_t, std::span<ReadIO>> &reads,
                                       net::RDMABuf dataBuffer,
                                       ChecksumType checksumType) {
  const auto &ec = ecRead.ec;

  auto fragmentOffset = fragmentIdx * ec.fragmentLength;
  auto offset = range.offset + fragmentOffset;
  auto buffer = dataBuffer.subrange(offset - ecRead.dataRange.offset, range.length);
  XLOGF_IF(FATAL, !buffer, "No RDMA buffer");

  auto fragmentIter = reads.find(fragmentIdx);
  if (fragmentIter != reads.end()) {
    for (const auto &read : fragmentIter->second) {
      auto readRange = IORange(read.offset, read.length);
      if (readRange.contains(range)) {
        uint8_t *src = nullptr;
        if (read.data) {
          src = read.data + range.offset - readRange.offset;
        } else {
          XLOGF_IF(FATAL, read.result.allocatedBuf.data.size() != read.length, "BUG");
          src = (uint8_t *)read.result.allocatedBuf.data.data() + range.offset - readRange.offset;
        }
        if (src != buffer.ptr()) {
          memcpy(buffer.ptr(), src, range.length);
        }
        return ChecksumInfo::create(checksumType, src, range.length);
      }
    }
  }

  auto reconstructRange = range.align(ec.alignSize);
  std::vector<erasure_coding::FragmentRef> availableFragments;
  for (const auto &[fragmentIdx, readFragment] : reads) {
    for (const auto &read : readFragment) {
      auto readRange = IORange(read.offset, read.length);
      if (readRange.contains(reconstructRange)) {
        uint8_t *src = nullptr;
        if (read.data) {
          src = read.data + reconstructRange.offset - readRange.offset;
        } else {
          XLOGF_IF(FATAL, read.result.allocatedBuf.data.size() != read.length, "BUG");
          src = (uint8_t *)read.result.allocatedBuf.data.data() + reconstructRange.offset - readRange.offset;
        }
        availableFragments.push_back({{fragmentIdx, reconstructRange.length, ecRead.blobMeta.encodingArgs()},
                                      {src, src + reconstructRange.length}});
      }
    }
  }

  auto result = ec.instance->reconstruct(fragmentIdx, {availableFragments.begin(), availableFragments.end()});
  if (!result) {
    XLOGF(FATAL,
          "Failed to reconstruct fragment {} of blob {}@{} error: {}",
          fragmentIdx,
          ecRead.blobId,
          ecRead.chainId,
          result.error());
    return makeError(StorageClientCode::kFoundBug, "Failed to reconstruct fragment");
  }

  auto src = result.value()->getRef().data.data() + range.offset - reconstructRange.offset;
  memcpy(buffer.ptr(), src, range.length);
  return ChecksumInfo::create(checksumType, src, range.length);
}

// Verify reconstructed data against the blob checksum stored in BlobMeta.
//
// BlobMeta.checksum is the CRC of the original blob data. Encoding is systematic, so
// with the zero padding appended it equals the in-order combination of all data
// fragment CRCs (same equation as verifyFragmentChecksums in Encode.cc). During
// reconstruct we hold full copies of the fragments read for decoding plus the
// reconstructed fragment itself, so any data fragment that was not read can be
// recomputed locally from the fragments at hand -- no extra IO is needed.
static Result<Void> verifyBlobChecksumForReconstruct(const ECRead &ecRead,
                                                     const std::map<uint32_t, std::span<ReadIO>> &reads,
                                                     net::RDMABuf dataBuffer) {
  const auto &blobMeta = ecRead.blobMeta;
  auto checksumType = blobMeta.checksum.type;
  if (checksumType == ChecksumType::NONE) return Void{};

  const auto &ec = ecRead.ec;
  const auto fragmentLength = ec.fragmentLength;

  // full fragments held in memory: the fragments read for decoding ...
  std::map<uint32_t, uint8_t *> fragments;
  for (const auto &[fragmentIdx, readFragment] : reads) {
    for (const auto &read : readFragment) {
      if (read.offset != 0 || read.length != fragmentLength) continue;
      if (read.data) {
        fragments[fragmentIdx] = read.data;
      } else {
        XLOGF_IF(FATAL, read.result.allocatedBuf.data.size() != read.length, "BUG");
        fragments[fragmentIdx] = (uint8_t *)read.result.allocatedBuf.data.data();
      }
    }
  }
  // ... plus the reconstructed target fragment sitting in the caller's buffer
  // (readEC rejects reconstruct with overwrite, so dataBuffer has no overwrite hole)
  if (ecRead.readRange.length == fragmentLength && ecRead.readRange.offset % fragmentLength == 0) {
    fragments[ecRead.readRange.offset / fragmentLength] =
        dataBuffer.ptr() + (ecRead.readRange.offset - ecRead.dataRange.offset);
  }

  if (fragments.size() < blobMeta.dataFragments) {
    // not enough fragments in hand to recompute the missing data fragments, e.g. the
    // target fragment was read directly because its origin chain is available again
    XLOGF(INFO,
          "Skip blob {}@{} checksum verification on reconstruct, only {} fragments in hand, need {}",
          ecRead.blobId,
          ecRead.chainId,
          fragments.size(),
          blobMeta.dataFragments);
    return Void{};
  }

  std::vector<erasure_coding::FragmentRef> availableFragments;
  for (auto &[fragmentIdx, data] : fragments) {
    availableFragments.push_back(
        {{fragmentIdx, fragmentLength, blobMeta.encodingArgs()}, {data, data + fragmentLength}});
  }

  auto combined = ChecksumInfo::create(checksumType, (uint8_t *)nullptr, 0);
  for (uint32_t fragmentIdx = 0; fragmentIdx < blobMeta.dataFragments; fragmentIdx++) {
    ChecksumInfo crc;
    if (auto iter = fragments.find(fragmentIdx); iter != fragments.end()) {
      crc = ChecksumInfo::create(checksumType, iter->second, fragmentLength);
    } else {
      auto result = ec.instance->reconstruct(fragmentIdx, {availableFragments.begin(), availableFragments.end()});
      if (!result) {
        XLOGF(DFATAL,
              "Failed to recompute data fragment {} of blob {}@{} for checksum verification, error: {}",
              fragmentIdx,
              ecRead.blobId,
              ecRead.chainId,
              result.error());
        return makeError(StorageClientCode::kFoundBug, "failed to recompute data fragment");
      }
      auto ref = result.value()->getRef();
      XLOGF_IF(FATAL, ref.data.size() != fragmentLength, "BUG");
      crc = ChecksumInfo::create(checksumType, ref.data.data(), fragmentLength);
    }
    RETURN_ON_ERROR(combined.combine(crc, fragmentLength));
  }

  // extend the blob checksum with the zero padding CRC so both sides cover
  // dataFragments * fragmentLength bytes, same as verifyFragmentChecksums
  auto expected = blobMeta.checksum;
  uint32_t paddingZeros = fragmentLength * blobMeta.dataFragments - blobMeta.length;
  if (paddingZeros > 0) {
    // paddingZeros < dataFragments <= 255 since fragmentLength = ALIGN_UPPER(length, dataFragments) / dataFragments
    static constexpr std::array<uint8_t, 255> kZeros{};
    XLOGF_IF(FATAL, paddingZeros > kZeros.size(), "BUG");
    auto paddingCRC = ChecksumInfo::create(checksumType, kZeros.data(), paddingZeros);
    RETURN_ON_ERROR(expected.combine(paddingCRC, paddingZeros));
  }

  if (combined != expected) {
    XLOGF(DFATAL,
          "Blob {}@{} reconstruct checksum mismatch, combined data fragment checksum {} != {}, meta {}",
          ecRead.blobId,
          ecRead.chainId,
          combined,
          expected,
          blobMeta);
    return makeError(StorageClientCode::kChecksumMismatch, "blob checksum mismatch on reconstruct");
  }
  return Void{};
}

CoTryTask<ECReadResult> StorageClientBlobImpl::readEC(ExecutionContextWrapper &context,
                                                      flat::ChainId chainId,
                                                      const ChunkId &blobId,
                                                      const BlobMeta &blobMeta,
                                                      uint32_t readOffset,
                                                      uint32_t readLength,
                                                      uint32_t overwriteOffset,
                                                      uint32_t overwriteLength,
                                                      net::RDMABuf &rdmabuf,
                                                      bool reconstruct) {
  num_read_ec.addSample(1, context.requestTagSet);

  if (!reconstruct && context.unexpectedEtags.contains(blobMeta.etag)) {
    XLOGF(DFATAL, "blob {}@{} etag is still {} after retry, {}", blobId, chainId, blobMeta.etag, blobMeta);
    co_return makeError(StorageClientCode::kFoundBug);
  }
  // Reconstruct reads the on-disk fragment as-is; an overwrite hole makes no sense here
  // and would break verifyBlobChecksumForReconstruct, which assumes dataBuffer holds
  // exactly the on-disk target fragment.
  if (reconstruct && overwriteLength != 0) {
    XLOGF(DFATAL, "reconstruct blob {}@{} with overwrite {}+{}", blobId, chainId, overwriteOffset, overwriteLength);
    co_return makeError(StorageClientCode::kInvalidArg, "reconstruct with overwrite");
  }

  auto fullRead = readOffset == 0 && readLength == blobMeta.length && overwriteLength == 0;
  // Holds DMA-pool buffers allocated during this call. Lifetime:
  //   - caller provided rdmabuf: freed before return (data already copied to user buffer)
  //   - caller did NOT provide rdmabuf: returned via ECReadResult, kept alive by caller
  //     while it uses `rdmabuf` (which aliases into the first allocated block).
  std::unique_ptr<Allocation> allocHolder;
  // Saved before rdmabuf may be overwritten to alias into allocHolder.
  bool callerProvidedBuf = static_cast<bool>(rdmabuf);
  if (readLength == 0) {
    if (overwriteLength != 0 && !rdmabuf) {
      // Allocate a single contiguous buffer spanning [overwriteOffset, overwriteOffset+overwriteLength).
      // Lifetime: allocHolder → ECReadResult.alloc; rdmabuf aliases into allocHolder.
      auto allocResult = co_await allocateDma(context, {{overwriteOffset + overwriteLength}});
      CO_RETURN_ON_ERROR(allocResult);
      allocHolder = std::move(*allocResult);
      rdmabuf = allocHolder->bufs()[0];
    }
    auto checksum1 = ChecksumInfo::create(ChecksumType::CRC32C, (uint8_t *)nullptr, 0);
    auto checksum2 = ChecksumInfo::create(ChecksumType::CRC32C, (uint8_t *)nullptr, 0);
    co_return ECReadResult{checksum1, checksum2, std::move(allocHolder)};
  }

  auto readRange = IORange(readOffset, readLength);
  auto overwriteRange = IORange(overwriteOffset, overwriteLength);
  auto dataRange = readRange.merge(overwriteRange);
  if (!isBlobId(blobId)) {
    co_return makeError(StorageClientCode::kInvalidArg, "not valid blob id");
  }
  if (rdmabuf && rdmabuf.size() < readLength) {
    co_return makeError(StorageClientCode::kInvalidArg, "buffer too small");
  }

  auto dataBuffer = rdmabuf.first(dataRange.length);
  auto extraBuffer = net::RDMABuf{};
  if (rdmabuf.size() > dataRange.length) {
    extraBuffer = rdmabuf.subrange(dataRange.length, rdmabuf.size() - dataRange.length);
  }
  auto ecRead = ECRead{chainId, blobId, blobMeta, readRange, overwriteRange, dataRange, {}, {}, {}};
  {
    auto ec = blobMeta.getErasureCode();
    CO_RETURN_ON_ERROR(ec);
    ecRead.ec = std::move(*ec);
  }

  const auto routing = getCurrentRoutingInfo();
  {
    auto ecChains = blobMeta.ecChains(routing);
    CO_RETURN_ON_ERROR(ecChains);
    ecRead.ecChains = std::move(*ecChains);
  }

#ifndef NDEBUG
  if (config_.fault_injection_ec_read()) {
    auto unavailableChains = 0;
    for (auto &chainId : ecRead.ecChains) {
      if (!checkChainAvailable(*routing->raw(), chainId, {})) {
        unavailableChains++;
      }
    }
    if (unavailableChains < ecRead.blobMeta.parityFragments) {
      auto chains = ecRead.ecChains;
      auto rng = std::mt19937_64(context.randomSeed);
      std::shuffle(chains.begin(), chains.end(), rng);
      auto numInjection = ecRead.blobMeta.parityFragments - unavailableChains;
      for (auto i = 0; i < numInjection; i++) {
        ecRead.injectErrorChain.insert(chains[i]);
      }
    }
  }
#endif

  // TODO(perf): these per-fragment range maps (plus the `reads` span map below) allocate
  // one tree node per fragment and one inner vector per fragment on every read. All fill
  // sites insert in ascending fragment order and the inner vectors hold at most 2 ranges
  // outside reconstruct, so folly::sorted_vector_map<uint32_t, folly::small_vector<IORange, 2>>
  // would cut this to ~2 allocations per read. Needs care in the reconstruct paths
  // (mergeReadRanges / getECReconstructReadRanges / finishRead).
  std::map<uint32_t, std::vector<IORange>> ecRanges;
  CO_RETURN_ON_ERROR(getECRanges(ecRead, ecRanges));

  std::map<uint32_t, std::vector<IORange>> reconstructReadRanges;
  std::set<uint32_t> unavailable;
  auto getReconstructRes = getECReconstructReadRanges(ecRead, routing, ecRanges, reconstructReadRanges, unavailable);
  if (!getReconstructRes) {
    num_ec_cannot_reconstruct.addSample(1, context.requestTagSet);
    CO_RETURN_ERROR(getReconstructRes);
  }
  // fast path: no reconstruction, use ecRanges directly without copying the map
  std::map<uint32_t, std::vector<IORange>> mergedReadRanges;
  if (!reconstructReadRanges.empty()) {
    mergedReadRanges = mergeReadRanges(unavailable, ecRanges, reconstructReadRanges);
  }
  const auto &readRanges = reconstructReadRanges.empty() ? ecRanges : mergedReadRanges;
  if (!reconstructReadRanges.empty()) {
    num_ec_reconstruct.addSample(1, context.requestTagSet);
    auto totalReadSize = 0ull;
    auto overheadChunks = 0ull;
    for (auto &[fragmentIdx, ranges] : readRanges) {
      auto fragmentLength = ecRead.ec.fragmentLength;
      auto fragmentRange = IORange(fragmentIdx * fragmentLength, fragmentLength);
      if (!readRange.intersect(fragmentRange)) {
        overheadChunks += 1;
      }
      for (auto &range : ranges) {
        totalReadSize += range.length;
      }
    }
    auto overheadBytes = totalReadSize > (dataRange.length - overwriteRange.length)
                             ? totalReadSize - (dataRange.length - overwriteRange.length)
                             : 0;
    ec_reconstruct_read_bytes.addSample(dataRange.length - overwriteRange.length, context.requestTagSet);
    ec_reconstruct_read_overhead_bytes.addSample(overheadBytes, context.requestTagSet);
    ec_reconstruct_read_chunks.addSample(readRanges.size(), context.requestTagSet);
    ec_reconstruct_read_overhead_chunks.addSample(overheadChunks, context.requestTagSet);
  }
  // Enumerate per-fragment buffers needed for ranges > inlineReadSize, after
  // exhausting extraBuffer. Allocate each as a separate block (non-contiguous).
  //
  // Lifetime of allocated buffers:
  //   - dataBuffer (if !rdmabuf):  aliased by `rdmabuf`, returned via ECReadResult,
  //     caller must keep ECReadResult alive while using the rdmabuf reference.
  //   - per-fragment bufs (allocBufs): consumed in createReads(), data copied to
  //     dataBuffer by finishRead(); freed before return if caller provided rdmabuf,
  //     otherwise returned via ECReadResult.
  auto inlineReadSize = config_.ec_inline_read_size();
  std::vector<uint32_t> sizes;
  if (!dataBuffer) sizes.push_back(dataRange.length);
  uint32_t extraRemaining = extraBuffer.size();
  for (auto &[fragmentIdx, ranges] : readRanges) {
    for (auto &range : ranges) {
      if (!ecRead.dataRange.contains(IORange(fragmentIdx * ecRead.ec.fragmentLength + range.offset, range.length)) &&
          range.length > inlineReadSize) {
        if (extraRemaining >= range.length) {
          extraRemaining -= range.length;
        } else {
          sizes.push_back(range.length);
        }
      }
    }
  }
  std::vector<net::RDMABuf> allocBufs;
  if (!sizes.empty()) {
    auto allocResult = co_await allocateDma(context, sizes);
    CO_RETURN_ON_ERROR(allocResult);
    allocHolder = std::move(*allocResult);
    auto &bufs = allocHolder->bufs();
    size_t bi = 0;
    if (!dataBuffer) {
      // Caller did not provide rdmabuf: the first allocated block becomes the
      // dataBuffer and rdmabuf aliases into allocHolder. Caller must keep
      // allocHolder alive while using rdmabuf.
      dataBuffer = bufs[bi++];
      rdmabuf = dataBuffer;
    }
    while (bi < bufs.size()) {
      allocBufs.push_back(bufs[bi++]);
    }
  }

  // create reads
  std::vector<IOBuffer> iobufs;
  std::vector<ReadIO> flatReads;
  std::map<uint32_t, std::span<ReadIO>> reads;
  CO_RETURN_ON_ERROR(createReads(context,
                                 ecRead,
                                 readRanges,
                                 reads,
                                 flatReads,
                                 iobufs,
                                 dataBuffer,
                                 extraBuffer,
                                 std::move(allocBufs),
                                 inlineReadSize));

  // Single span submission for all fragments (one suspend/resume of this transaction
  // instead of one per fragment); fault injection and delay are applied inside batchRead.
  co_await context.batchRead({flatReads.begin(), flatReads.end()}, true);

  for (auto &[fragmentIdx, readFragment] : reads) {
    if (readFragment.empty()) {
      continue;
    }
    for (auto &read : readFragment) {
      auto status = read.status();
      if (!status) {
        if (status.code() == StorageClientCode::kChunkNotFound) {
          XLOGF(ERR,
                "Failed to read blob {}@{} fragment {}@{}, chunk not found, need retry",
                blobId,
                chainId,
                fragmentIdx,
                read.chainId());
          if (reconstruct) {
            co_return makeError(StorageClientCode::kChunkNotFound);
          }
          context.unexpectedEtags.insert(blobMeta.etag);
          co_return makeError(StorageClientCode::kTxnWaitAndRetry);
        }
        XLOGF(ERR,
              "Failed to read blob {}@{} fragment {}@{}, error {}",
              blobId,
              chainId,
              fragmentIdx,
              read.chainId(),
              status);
        co_return makeError(status);
      }

      if (read.result.etag != blobMeta.etag) {
        XLOGF(ERR,
              "Blob {}@{} fragment {} on chain {}, etag {} != {}, need retry",
              blobId,
              chainId,
              fragmentIdx,
              read.chainId(),
              read.result.etag,
              blobMeta.etag);
        if (reconstruct) {
          // shouldn't happen
          XLOGF(DFATAL,
                "reconstruct {}@{} fragment {}@{}, etag {} != {}, meta {}",
                blobId,
                chainId,
                fragmentIdx,
                read.chainId(),
                read.result.etag,
                blobMeta.etag,
                blobMeta);
          co_return makeError(StorageClientCode::kChunkETagMismatch);
        }
        context.unexpectedEtags.insert(blobMeta.etag);
        co_return makeError(StorageClientCode::kTxnWaitAndRetry);
      }

      if (read.length != *read.result.lengthInfo) {
        XLOGF(DFATAL,
              "Blob {}@{} fragment {} on chain {}, read length {} != {}",
              blobId,
              chainId,
              fragmentIdx,
              read.chainId(),
              read.length,
              *read.result.lengthInfo);
        co_return makeError(StorageClientCode::kFoundBug);
      }
    }
  }

  auto fragmentLength = ecRead.ec.fragmentLength;
  auto checksum1 = ChecksumInfo::create(ChecksumType::CRC32C, (uint8_t *)nullptr, 0);
  auto checksum2 = ChecksumInfo::create(ChecksumType::CRC32C, (uint8_t *)nullptr, 0);

  size_t bytes = 0;
  for (auto &[fragmentIdx, ranges] : ecRanges) {
    for (auto &range : ranges) {
      bytes += range.length;
      auto result = finishRead(ecRead, fragmentIdx, range, reads, dataBuffer, ChecksumType::CRC32C);
      CO_RETURN_ON_ERROR(result);
      if (ecRead.overwriteRange &&
          range.offset + fragmentIdx * fragmentLength >= ecRead.overwriteRange.offset + ecRead.overwriteRange.length) {
        CO_RETURN_ON_ERROR(checksum2.combine(*result, range.length));
      } else {
        CO_RETURN_ON_ERROR(checksum1.combine(*result, range.length));
      }
    }
  }

  read_ec_bytes.addSample(bytes, context.requestTagSet);
  if (fullRead && checksum1 != blobMeta.checksum) {
    XLOGF(DFATAL, "Blob {}@{} checksum {} != {}", ecRead.blobId, ecRead.chainId, checksum1, blobMeta.checksum);
    co_return makeError(StorageClientCode::kChecksumMismatch);
  }
  if (reconstruct && config_.verify_blob_checksum_on_reconstruct()) {
    CO_RETURN_ON_ERROR(verifyBlobChecksumForReconstruct(ecRead, reads, dataBuffer));
  }

  // If the caller provided rdmabuf, all data has been copied to the user buffer
  // by finishRead() above and the allocated buffers are no longer needed.
  // If the caller did NOT provide rdmabuf, allocHolder must outlive the caller's
  // use of `rdmabuf` (which aliases into it), so we return it via ECReadResult.
  if (callerProvidedBuf) {
    allocHolder.reset();
  }
  co_return ECReadResult{checksum1, checksum2, std::move(allocHolder)};
}

}  // namespace hf3fs::storage::client::blob