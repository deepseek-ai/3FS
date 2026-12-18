#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cstring>
#include <folly/Random.h>
#include <folly/ScopeGuard.h>
#include <folly/container/Enumerate.h>
#include <folly/experimental/coro/CurrentExecutor.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/lang/Bits.h>
#include <folly/logging/xlog.h>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientImpl.h"
#include "client/storage/blob/Blob.h"
#include "client/storage/blob/ECEncode.h"
#include "client/storage/blob/Helper.h"
#include "client/storage/blob/Metrics.h"
#include "client/storage/blob/RotationShuffle.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/net/ib/RDMABuf.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "common/utils/Shuffle.h"
#include "common/utils/Status.h"
#include "common/utils/StatusCode.h"
#include "common/utils/UtcTime.h"
#include "common/utils/Uuid.h"
#include "erasure_coding/IsalErasureCodeHelper.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/storage/Common.h"
#include "fmt/core.h"

namespace hf3fs::storage::client::blob {

#ifndef NDEBUG
bool EncodeTest_suppressChecksumMismatchDFatal = false;
#endif

EncodeIO StorageClientBlobImpl::createEncodeIO(ChainId chainId,
                                               ChunkId chunkId,
                                               uint8_t *data,
                                               uint32_t length,
                                               IOBuffer *buffer,
                                               GetEncodingArgs encoding,
                                               flat::ChainTableId ecTableId,
                                               flat::ChainTableVersion ecTableVersion,
                                               uint32_t ecChainStart,
                                               void *userCtx) {
  return EncodeIO(nextRequestId(),
                  chainId,
                  std::move(chunkId),
                  data,
                  length,
                  buffer,
                  std::move(encoding),
                  ecTableId,
                  ecTableVersion,
                  ecChainStart,
                  userCtx);
}

// Encodings without ISA-L support go through the liberasurecode instance kept by BlobMeta,
// which encodes into its own buffers: verify the data copy and copy the parity out into
// `parityBufs`. Same layout and contract as encodeFragments().
static Result<std::vector<std::pair<net::RDMABuf, ChecksumInfo>>> encodeWithLiberasurecode(
    const BlobMeta &blobMeta,
    const BlobMeta::ErasureCode &ec,
    net::RDMABuf &buffer,
    std::vector<net::RDMABuf> parityBufs,
    ChecksumType checksumType) {
  uint32_t k = blobMeta.dataFragments;
  uint32_t m = blobMeta.parityFragments;
  uint32_t fragmentLength = ec.fragmentLength;
  uint64_t dataSize = static_cast<uint64_t>(fragmentLength) * k;
  XLOGF_IF(FATAL, dataSize < blobMeta.length, "BUG");

  if (parityBufs.size() < m) {
    return makeError(StatusCode::kInvalidArg, "no enough parity buffers");
  }

  // data: buffer[0, k * fragmentLength), zero-padded past the blob length
  if (!buffer || buffer.size() < dataSize) {
    return makeError(StatusCode::kInvalidArg, "no enough buffer");
  }
  memset(buffer.ptr() + blobMeta.length, 0, dataSize - blobMeta.length);

  std::vector<std::pair<net::RDMABuf, ChecksumInfo>> fragments;
  fragments.reserve(k + m);
  for (uint32_t i = 0; i < k; i++) {
    auto fragmentBuf = buffer.subrange(static_cast<uint64_t>(i) * fragmentLength, fragmentLength);
    XLOGF_IF(FATAL, !fragmentBuf, "BUG");
    fragments.emplace_back(std::move(fragmentBuf), ChecksumInfo{});
  }
  for (uint32_t i = 0; i < m; i++) {
    auto &parityBuf = parityBufs[i];
    XLOGF_IF(FATAL, !parityBuf || parityBuf.size() < fragmentLength, "BUG");
    if (parityBuf.size() != fragmentLength) [[unlikely]] {
      // e.g. a DMA pool buffer rounded up: the fragment (and its checksum) is fragmentLength
      parityBuf = parityBuf.subrange(0, fragmentLength);
    }
    fragments.emplace_back(std::move(parityBuf), ChecksumInfo{});
  }

  auto encodeResult = ec.instance->encode({buffer.ptr(), buffer.ptr() + blobMeta.length});
  if (!encodeResult) {
    XLOGF(ERR, "Failed to encode ErasureCode, args {}, error {}", blobMeta.encodingArgs(), encodeResult.error());
    RETURN_ERROR(encodeResult);
  }

  for (uint32_t fragmentIdx = 0; fragmentIdx < fragments.size(); fragmentIdx++) {
    auto encodeRef = encodeResult.value()->getRef(fragmentIdx);
    XLOGF_IF(FATAL, encodeRef.data.size() != fragmentLength, "BUG");
    auto &[fragmentBuf, checksum] = fragments[fragmentIdx];
    if (fragmentIdx < k) {
      if (memcmp(fragmentBuf.ptr(), encodeRef.data.data(), fragmentLength) != 0) {
        XLOGF(DFATAL, "BUG, not same data after encode");
        return makeError(StorageClientCode::kFoundBug);
      }
    } else {
      memcpy(fragmentBuf.ptr(), encodeRef.data.data(), fragmentLength);
    }
    checksum = ChecksumInfo::create(checksumType, fragmentBuf.ptr(), fragmentLength);
  }
  return fragments;
}

// ISA-L encodings take the shared zero-copy encode, others the liberasurecode instance.
// Same layout and contract as encodeFragments().
static Result<std::vector<std::pair<net::RDMABuf, ChecksumInfo>>> encodeBlobFragments(
    const BlobMeta &blobMeta,
    const BlobMeta::ErasureCode &ec,
    net::RDMABuf &buffer,
    std::vector<net::RDMABuf> parityBufs,
    ChecksumType checksumType) {
  if (!erasure_coding::IsalErasureCodeHelper::supports(blobMeta.encoding)) {
    return encodeWithLiberasurecode(blobMeta, ec, buffer, std::move(parityBufs), checksumType);
  }
  return encodeFragments(blobMeta.encodingArgs(), blobMeta.length, buffer, std::move(parityBufs), checksumType);
}

// Verify that the data read by encode (data fragments) matches the checksum that will
// be stored in BlobMeta.checksum.
//
// Since encoding is systematic, data fragments are just the original buffer split into
// fixed-size blocks. Their CRC32C values, when combined via crc32c_combine in order,
// must equal the CRC32C of the full original data (i.e., BlobMeta.checksum). Parity
// fragments are derived from data fragments by the EC library -- no separate check is
// needed for them.
//
// This detects the case where the application modifies the buffer between the CRC
// computation and the encode call that reads the buffer.
//
// The encoders compute each fragment CRC on the full fragmentLength (including zero padding
// in the last data fragment). So we extend the full data CRC with the padding CRC first,
// then compare against the combined fragment CRCs.
static Result<Void> verifyFragmentChecksums(const BlobMeta &blobMeta,
                                            const ChecksumInfo &checksum,
                                            const std::vector<std::pair<net::RDMABuf, ChecksumInfo>> &fragments,
                                            uint32_t dataLength,
                                            const net::RDMABuf &buffer,
                                            ChecksumType checksumType) {
  auto expectedChecksum = checksum;
  auto paddingZeros = blobMeta.fragmentLength() * blobMeta.dataFragments - dataLength;
  if (paddingZeros > 0) {
    auto paddingCRC = ChecksumInfo::create(checksumType, buffer.ptr() + dataLength, paddingZeros);
    auto result = expectedChecksum.combine(paddingCRC, paddingZeros);
    if (!result) {
      XLOGF(DFATAL, "Failed to combine padding CRC, error {}", result.error());
      RETURN_ERROR(result);
    }
  }

  auto combined = ChecksumInfo::create(checksumType, (uint8_t *)nullptr, 0);
  for (uint32_t i = 0; i < blobMeta.dataFragments; i++) {
    auto result = combined.combine(fragments[i].second, blobMeta.fragmentLength());
    if (!result) {
      XLOGF(DFATAL, "Failed to combine fragment CRC, error {}", result.error());
      RETURN_ERROR(result);
    }
  }
  if (combined != expectedChecksum) {
#ifndef NDEBUG
    if (!EncodeTest_suppressChecksumMismatchDFatal)
#endif
      XLOGF(DFATAL, "Data fragment CRC mismatch: {} != {}", combined, expectedChecksum);
    return makeError(StorageClientCode::kChecksumMismatch, "buffer modified during encode");
  }
  return Void{};
}

CoTryTask<void> StorageClientBlobImpl::encodeStart(ExecutionContextWrapper &context,
                                                   flat::ChainId chainId,
                                                   const ChunkId &blobId,
                                                   std::optional<GcInfo> &oldGcInfo,
                                                   const GcInfo &gcInfo) {
  // if GC exists, should finish GC task before continue
  if (oldGcInfo) {
    XLOGF(INFO, "start GC {} before encode, gcInfo {}", blobId, *oldGcInfo);
    if (!oldGcInfo->started) {
      CO_RETURN_ON_ERROR(co_await startGC(context, chainId, blobId, *oldGcInfo));
    }
    CO_RETURN_ON_ERROR(co_await removeECFragments(context, chainId, blobId, *oldGcInfo));
  }

  // write GC, should check blob meta not exists
  XLOGF(DBG, "encodeStart writeGC...");
  std::vector<UpdateOp> updates;
  updates.push_back(context.createCheckNotExists(chainId, blobId, ChunkType::MetaChunk));
  updates.push_back(context.createInlineWrite(chainId,
                                              blobId,
                                              ChunkType::GcChunk,
                                              gcInfo,
                                              oldGcInfo ? UpdateFlags{} : UpdateFlags::FailIfExists,
                                              oldGcInfo ? oldGcInfo->gcEtag : "",
                                              gcInfo.gcEtag));
  co_await context.multiUpdate({updates.begin(), updates.end()});
  // The batch is all-or-nothing: on any failure below nothing was persisted here.
  if (updates[0].statusCode() == StorageClientCode::kChunkAlreadyExists) {
    // blob meta exists, need retry
    co_return makeError(StorageClientCode::kTxnWaitAndRetry);
  }
  if (!updates[1].status()) {
    XLOGF(ERR, "Failed to write GC chunk during encode {}@{}, err {}", blobId, chainId, updates[1].status());
    co_return makeError(updates[1].status());
  }
  co_return Void{};
}

CoTryTask<std::vector<std::pair<net::RDMABuf, ChecksumInfo>>> StorageClientBlobImpl::prepareFragments(
    ExecutionContextWrapper &context,
    const BlobMeta &blobMeta,
    const ChecksumInfo &checksum,
    net::RDMABuf buffer,
    uint32_t dataLength,
    std::unique_ptr<Allocation> &parityAlloc) {
  // Validate through the liberasurecode instance even on the ISA-L path: writeECFragments
  // and every EC read need it, so args it rejects (e.g. k + m > EC_MAX_FRAGMENTS) must fail
  // here, before acquiring parity buffers, while the encode can still roll back and fall back
  // to a CR write.
  auto ec = blobMeta.getErasureCode();
  CO_RETURN_ON_ERROR(ec);

  // Place parity at the tail of `buffer` when it has room (batchEncode passes an oversized
  // buffer), otherwise allocate it from the DMA pool into `parityAlloc`.
  auto checksumType = config_.chunk_checksum_type();
  auto fl = ec->fragmentLength;
  std::vector<net::RDMABuf> parityBufs;
  if (buffer.size() >= static_cast<uint64_t>(fl) * blobMeta.totalFragments()) {
    auto tailParity = tailParityBufs(blobMeta.encodingArgs(), blobMeta.length, buffer);
    CO_RETURN_ON_ERROR(tailParity);
    parityBufs = std::move(*tailParity);
  } else {
    std::vector<uint32_t> paritySizes(blobMeta.parityFragments, fl);
    auto allocResult = co_await allocateDma(context, paritySizes);
    CO_RETURN_ON_ERROR(allocResult);
    parityAlloc = std::move(*allocResult);
    parityBufs = parityAlloc->bufs();
  }
  auto fragments = encodeBlobFragments(blobMeta, *ec, buffer, std::move(parityBufs), checksumType);
  CO_RETURN_ON_ERROR(fragments);
  CO_RETURN_ON_ERROR(verifyFragmentChecksums(blobMeta, checksum, *fragments, dataLength, buffer, checksumType));
  co_return std::move(*fragments);
}

CoTask<IOResult> StorageClientBlobImpl::encodeWrite(ExecutionContextWrapper &context,
                                                    const flat::ChainId chainId,
                                                    const ChunkId &blobId,
                                                    CRReadResult &crReadResult,
                                                    const EncodingArgs &encodingArgs,
                                                    flat::ChainTableId ecTableId,
                                                    flat::ChainTableVersion ecTableVersion,
                                                    uint32_t ecChainStart,
                                                    net::RDMABuf buffer,
                                                    uint32_t dataLength,
                                                    bool retryOnInterrupt,
                                                    EncodeTest encodeTest,
                                                    EncodeFallback *fallback) {
  XLOGF_IF(FATAL, !isBlobId(blobId), "{} not blob", blobId);
  XLOGF_IF(FATAL, crReadResult.blobMeta, "{} blob meta already exsits", *crReadResult.blobMeta);
  XLOGF_IF(FATAL, buffer.size() < dataLength, "bug {} < {}", buffer.size(), dataLength);

#ifndef NDEBUG
  // Captures by value (RDMABuf is a refcounted view) so a detached run started via
  // co_invoke below cannot dangle when this frame is destroyed first.
  auto testAction = [this,
                     encodeTest,
                     chainId,
                     blobId,
                     dataLength,
                     ecTableId,
                     ecTableVersion,
                     ecChainStart,
                     encodingArgs,
                     buffer]() mutable -> CoTask<void> {
    switch (encodeTest) {
      case EncodeTest::TEST_INTERRUPT: {
        XLOGF(ERR, "inject interrupt");
        auto interrupt = createInterruptEncodeOp(chainId, blobId, blobId.incrementedAsBigEndian(), 1);
        co_await batchInterruptEncode({&interrupt, 1}, {});
        XLOGF_IF(ERR, interrupt.failure(), "test interrupt encode failed {}", interrupt.status());
        break;
      }
      case EncodeTest::TEST_CONCURRENT_ENCODE: {
        XLOGF(ERR, "inject concurrent encode");
        auto buf = net::RDMABuf::allocate(dataLength * 2);
        auto iobuf = IOBuffer(buf);
        auto encode = createEncodeIO(chainId,
                                     blobId,
                                     buf.ptr(),
                                     dataLength * 2,
                                     &iobuf,
                                     encodingArgs,
                                     ecTableId,
                                     ecTableVersion,
                                     ecChainStart,
                                     nullptr);
        co_await batchEncode({&encode, 1}, {});
        XLOGF_IF(ERR, encode.failure(), "test concurrent encode failed {}", encode.status());
        break;
      }
      case EncodeTest::TEST_CORRUPT_BUFFER: {
        XLOGF(ERR, "inject buffer corruption");
        for (size_t i = 0; i < std::min<size_t>(16, dataLength); i++) {
          buffer.ptr()[i]++;
        }
        break;
      }
      default:
        break;
    }
    co_return;
  };
  auto curTestPoint = 0u;
  auto maxTestPoint = 5u;
  auto testAt = encodeTest == EncodeTest::TEST_CORRUPT_BUFFER ? 0 : folly::Random::rand32(maxTestPoint);
  auto runTest = [&]() -> CoTask<void> {
    XLOGF_IF(DFATAL, curTestPoint >= maxTestPoint, "BUG {} {}", curTestPoint, maxTestPoint);
    if (curTestPoint == testAt) {
      if (folly::Random::oneIn(2)) {
        co_await testAction();
      } else {
        XLOGF_IF(FATAL, !testExec_, "BUG");
        // co_invoke copies the closure into the coroutine so the detached run
        // does not reference the local `testAction` object.
        folly::coro::co_invoke(testAction).scheduleOn(testExec_).start();
        co_await folly::coro::sleep(std::chrono::microseconds(folly::Random::rand32(5000)));
      }
    }
    curTestPoint++;
    co_return;
  };
#endif

  auto checksum = ChecksumInfo::create(config_.chunk_checksum_type(), buffer.ptr(), dataLength);
  if (crReadResult.dataResult && *crReadResult.dataResult->lengthInfo != 0 &&
      crReadResult.dataResult->checksum != checksum) {
    XLOGF(DFATAL, "{} != {}", crReadResult.dataResult->checksum, checksum);
    co_return makeError(StatusCode::kFoundBug, "checksum mismatch");
  }

  // Until dismissed, every failure exit reports a CR fallback to the caller: the attempt
  // leaves nothing durable on disk (the start batch is all-or-nothing and the GcChunk is
  // rolled back after local failures), so the caller may switch to a CR write
  // immediately. `fallbackReason` defaults to kWriteCR (meta absent) and is upgraded to
  // kWriteCRMetaExists at the encode-start exit that observes an existing blob meta. The
  // guard is dismissed right before the EC fragment writes, and on data-integrity
  // failures that must surface instead of being masked by a CR write.
  auto fallbackReason = EncodeFallback::kWriteCR;
  auto reportFallback = folly::makeGuard([fallback, &fallbackReason] {
    if (fallback) {
      *fallback = fallbackReason;
    }
  });

#ifndef NDEBUG
  co_await runTest();
#endif

  uint64_t shuffleSeed = 0;
  if (config_.shuffle_ec_chains()) {
    auto total = encodingArgs.dataFragments + encodingArgs.parityFragments;
    // Unsupported group sizes and disabled rotations use a random safe seed.
    if (config_.shuffle_ec_chains_rotation()) {
      if (auto rotationSeed = randomRotationShuffleSeed(total)) {
        shuffleSeed = *rotationSeed;
      }
    }
    if (shuffleSeed == 0) {
      auto seed = find_safe_seed(total);
      if (!seed) {
        co_return makeError(StorageClientCode::kTxnWaitAndRetry, "failed to find safe shuffle seed");
      }
      shuffleSeed = *seed;
    }
  }

  auto blobMeta = BlobMeta{.length = dataLength,
                           .encoding = encodingArgs.encodingType,
                           .dataFragments = (uint8_t)encodingArgs.dataFragments,
                           .parityFragments = (uint8_t)encodingArgs.parityFragments,
                           .ecTableId = ecTableId,
                           .ecTableVersion = ecTableVersion,
                           .ecChainStart = ecChainStart,
                           .checksum = checksum,
                           .shuffleSeed = shuffleSeed,
                           .etag = Uuid::random().asString(),
                           .ioresult = std::nullopt};
  context.encodeEtags.insert(blobMeta.etag);

  auto routing = getCurrentRoutingInfo();
  auto ecChains = blobMeta.ecChains(routing);
  CO_RETURN_ON_ERROR(ecChains);

  if (checkECChainsBeforeEncode) {
    // check availability on the chains just computed; resolving the chain table and
    // building the chain vector a second time would be pure waste
    auto available = std::all_of(ecChains->begin(), ecChains->end(), [&](auto chain) {
      return chainAvailable(*routing->raw(), chain);
    });
    if (!available) {
      co_return makeError(StorageClientCode::kChainUnavailable, "EC chain not available");
    }
  }

#ifndef NDEBUG
  co_await runTest();
#endif

  // start the encode: finish any leftover GC task, then insert our GcChunk while
  // asserting the blob meta does not exist
  XLOGF(DBG, "encodeWrite start...");
  auto gcInfo = GcInfo(blobMeta, false);
  auto startResult = co_await encodeStart(context, chainId, blobId, crReadResult.gcInfo, gcInfo);
  if (!startResult) {
    // Conflicts keep the guard armed: a CR write is the right next step. A pre-existing
    // blob meta (kTxnWaitAndRetry) lets writeCRImpl skip its speculative write; a
    // foreign GcChunk (kChunkAlreadyExists) means the meta is absent, so keep the
    // default kWriteCR. Transient failures have an unknown outcome — the batch may have
    // landed despite the error — so dismiss and let the transaction-level retry re-read
    // and resume the encode instead of demoting the blob to CR.
    auto code = startResult.error().code();
    if (code == StorageClientCode::kTxnWaitAndRetry) {
      fallbackReason = EncodeFallback::kWriteCRMetaExists;
    } else if (code != StorageClientCode::kChunkAlreadyExists) {
      reportFallback.dismiss();
    }
    CO_RETURN_ERROR(startResult);
  }

#ifndef NDEBUG
  co_await runTest();
#endif

  // The expensive local work (parity buffer acquisition, EC encode, fragment CRC
  // verification) runs after the start batch on purpose: a conflicting blob fails the
  // cheap start RPC before any encoding effort is spent. `parityAlloc` must stay alive
  // until the fragments are transmitted by writeECFragments below.
  std::unique_ptr<Allocation> parityAlloc;
  auto fragments = co_await prepareFragments(context, blobMeta, checksum, buffer, dataLength, parityAlloc);
  if (!fragments) {
    // Our GcChunk is the only thing this attempt put on disk: roll it back
    // (best-effort) so the abandoned encode leaves no state behind.
    XLOGF(WARN, "Rollback GC chunk of {}@{} after local encode failure: {}", blobId, chainId, fragments.error());
    auto remove = context.createRemoveUpdate(chainId, blobId, ChunkType::GcChunk, gcInfo.gcEtag);
    co_await context.multiUpdate({&remove, 1});
    XLOGF_IF(WARN, !remove.status(), "Failed to rollback GC chunk of {}@{}, err {}", blobId, chainId, remove.status());
    if (fragments.error().code() == StorageClientCode::kChecksumMismatch) {
      // the buffer was modified during the encode: surface the error, a CR write would
      // silently persist torn data
      reportFallback.dismiss();
    }
    CO_RETURN_ERROR(fragments);
  }

  // Fragments are about to be written: from here on the attempt has durable state and
  // failures follow the interrupt/retry protocol instead of the CR fallback.
  reportFallback.dismiss();

#ifndef NDEBUG
  co_await runTest();
#endif

  // write EC
  XLOGF(DBG, "encodeImpl writeEC...");
  auto writeFragments = co_await writeECFragments(context, chainId, blobId, blobMeta, *fragments);
  if (!writeFragments) {
    if (writeFragments.error().code() == StorageClientCode::kChunkAlreadyExists) {
      co_return makeError(StorageClientCode::kTxnWaitAndRetry);
    }
    CO_RETURN_ERROR(writeFragments);
  }

#ifndef NDEBUG
  co_await runTest();
#endif

  // remove data, write meta, remove GC
  {
    std::vector<UpdateOp> updates;
    updates.push_back(context.createRemoveUpdate(chainId,
                                                 blobId,
                                                 ChunkType::DataChunk,
                                                 crReadResult.dataResult ? crReadResult.dataResult->etag : ""));
    updates.push_back(context.createInlineWrite(chainId,
                                                blobId,
                                                ChunkType::MetaChunk,
                                                blobMeta,
                                                UpdateFlags::FailIfExists,
                                                "",
                                                blobMeta.etag));
    updates.push_back(context.createRemoveUpdate(chainId, blobId, ChunkType::GcChunk, gcInfo.gcEtag));
    co_await context.multiUpdate({updates.begin(), updates.end()});

    if (updates[0].statusCode() == StorageClientCode::kChunkETagMismatch ||
        updates[1].statusCode() == StorageClientCode::kChunkAlreadyExists ||
        updates[2].statusCode() == StorageClientCode::kChunkETagMismatch) {
      encode_interrput.addSample(1);
      auto errcode = retryOnInterrupt ? StorageClientCode::kTxnWaitAndRetry : StorageClientCode::kTxnPermanentError;
      co_return makeError(errcode, "encode interrupted");
    }
    CO_RETURN_ON_ERROR(checkUpdateResults(updates));
    // createBlobIOResult reads the chunk versions from ioresult, which is unset on this
    // locally-built meta: fill it from the just-committed MetaChunk write.
    blobMeta.ioresult = updates[1].result;
    co_return blobMeta.createBlobIOResult(blobMeta.length, blobMeta.checksum);
  }
}

CoTask<IOResult> StorageClientBlobImpl::encodeImpl(ExecutionContextWrapper &context, const EncodeIO &encode) {
  if (!isBlobId(encode.chunkId)) {
    co_return makeError(StorageClientCode::kInvalidArg, "chunkId is not blobId");
  }
  if (!encode.buffer || !encode.buffer->contains(encode.data, encode.length)) {
    co_return makeError(StorageClientCode::kInvalidArg, "no buffer");
  }

  XLOGF(DBG, "encodeImpl readCR...");
  // read CR
  auto crReadResult = co_await readCR(context,
                                      encode.chainId(),
                                      encode.chunkId,
                                      0,
                                      encode.length,
                                      encode.rdmabuf(),
                                      READ_DATA | READ_GC);
  CO_RETURN_ON_ERROR(crReadResult);
  if (!crReadResult->dataResult) {
    // mark as success
    co_return IOResult(0, ChunkVer{}, ChunkVer{});
  }
  XLOGF_IF(FATAL, crReadResult->blobMeta, "BUG");
  if (*crReadResult->dataResult->lengthInfo != crReadResult->dataResult->chunkTotalLen) {
    co_return makeError(StatusCode::kInvalidArg, "no enough memory to encode");
  }

  auto encodingArgs = encode.encoding(encode, *crReadResult->dataResult);
  if (!encodingArgs) {
    co_return IOResult(0, ChunkVer{}, ChunkVer{});
  }

  auto encodeTest = EncodeTest::NOOP;
#ifndef NDEBUG
  encodeTest = encode.testAction;
#endif

  co_return co_await encodeWrite(context,
                                 encode.chainId(),
                                 encode.chunkId,
                                 *crReadResult,
                                 *encodingArgs,
                                 encode.ecTableId,
                                 encode.ecTableVersion,
                                 encode.ecChainStart,
                                 encode.rdmabuf(),
                                 *crReadResult->dataResult->lengthInfo,
                                 false,  // retryOnInterrupt
                                 encodeTest,
                                 nullptr);  // fallback
}

CoTryTask<void> StorageClientBlobImpl::batchEncode(std::span<EncodeIO> encodeIOs,
                                                   const flat::UserInfo &userInfo,
                                                   const txn::TransactionOptions &options,
                                                   std::vector<EncodeIO *> *failedIOs) {
  co_await startTransactions(MethodType::batchEncode,
                             encodeIOs,
                             &StorageClientBlobImpl::encodeImpl,
                             userInfo,
                             options,
                             validateDataRange,
                             failedIOs);
  co_return Void{};
}

}  // namespace hf3fs::storage::client::blob
