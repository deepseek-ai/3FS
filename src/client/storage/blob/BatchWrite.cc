#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <folly/container/Enumerate.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/logging/xlog.h>

#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientImpl.h"
#include "client/storage/StorageClientTxn.h"
#include "client/storage/blob/Blob.h"
#include "client/storage/blob/Helper.h"
#include "client/storage/blob/Metrics.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/net/ib/RDMABuf.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "common/utils/UtcTime.h"
#include "common/utils/Uuid.h"
#include "fbs/storage/Common.h"
#include "fmt/format.h"

namespace hf3fs::storage::client::blob {

static Result<ChecksumInfo> copyDataAndGetCRC(const WriteIO &write,
                                              const BlobMeta &blobMeta,
                                              net::RDMABuf buffer,
                                              const ChecksumInfo checksum1,
                                              const ChecksumInfo checksum2,
                                              ChecksumInfo &writeChecksum) {
  // read part1
  auto checksum = checksum1;
#ifndef NDEBUG
  {
    auto actual =
        ChecksumInfo::create(ChecksumType::CRC32C, (uint8_t *)buffer.ptr(), std::min(blobMeta.length, write.offset));
    XLOGF_IF(FATAL, actual != checksum, "{} != {}", actual, checksum);
  }
#endif
  // optional zero
  if (write.offset > blobMeta.length) {
    auto zeroBytes = write.offset - blobMeta.length;
    auto ptr = buffer.ptr() + blobMeta.length;
    memset(ptr, 0, zeroBytes);
    auto result = checksum.combine(ChecksumInfo::create(ChecksumType::CRC32C, ptr, zeroBytes), zeroBytes);
    if (!result) {
      XLOGF(DFATAL, "Failed to combine checksum, error {}", result.error());
      RETURN_ERROR(result);
    }
  }
#ifndef NDEBUG
  {
    auto actual = ChecksumInfo::create(ChecksumType::CRC32C, (uint8_t *)buffer.ptr(), write.offset);
    XLOGF_IF(FATAL, actual != checksum, "{} != {}", actual, checksum);
  }
#endif

  XLOGF_IF(FATAL, write.length == 0, "BUG");
  auto ptr = buffer.ptr() + write.offset;
  memcpy(ptr, write.data, write.length);
  writeChecksum = ChecksumInfo::create(ChecksumType::CRC32C, ptr, write.length);
  auto result = checksum.combine(writeChecksum, write.length);
  if (!result) {
    XLOGF(DFATAL, "Failed to combine checksum, error {}", result.error());
    RETURN_ERROR(result);
  }

#ifndef NDEBUG
  {
    auto actual = ChecksumInfo::create(ChecksumType::CRC32C, (uint8_t *)buffer.ptr(), write.offset + write.length);
    XLOGF_IF(FATAL, actual != checksum, "{} != {}", actual, checksum);
  }
#endif

  // optional read part2
  if (write.length && write.offset + write.length < blobMeta.length) {
    auto result = checksum.combine(checksum2, blobMeta.length - (write.offset + write.length));
    if (!result) {
      XLOGF(DFATAL, "Failed to combine checksum, error {}", result.error());
      RETURN_ERROR(result);
    }
  }

#ifndef NDEBUG
  {
    auto actual = ChecksumInfo::create(ChecksumType::CRC32C, (uint8_t *)buffer.ptr(), buffer.size());
    XLOGF_IF(FATAL,
             actual != checksum,
             "{} != {}, {}, {}, {}, {}",
             actual,
             checksum,
             write.offset,
             write.length,
             blobMeta.length,
             buffer.size());
  }
#endif

  return checksum;
}

CoTask<IOResult> StorageClientBlobImpl::writeImpl(ExecutionContextWrapper &context, const WriteIO &write) {
  if (!isBlobId(write.chunkId)) {
    co_return makeError(StorageClientCode::kInvalidArg, "chunkId is not blobId");
  }
  if (!write.buffer || !write.buffer->contains(write.data, write.length)) {
    co_return makeError(StorageClientCode::kInvalidArg, "no buffer");
  }
  if ((write.flags & ~(UpdateFlags::PutChunk | UpdateFlags::FailIfExists)) != UpdateFlags{}) {
    co_return makeError(StorageClientCode::kInvalidArg,
                        fmt::format("unsupported update flags for blob write: {}", (int)write.flags));
  }
  // Blob etags are managed internally (e.g. the FailIfExists retry recognition relies on
  // the tag being exclusively ours); reject caller-supplied etags instead of silently
  // ignoring them.
  if (!write.expectedTag.empty() || !write.desiredTag.empty()) {
    co_return makeError(StorageClientCode::kInvalidArg, "custom etags are not supported for blob write");
  }

  // FailIfExists must observe the DataChunk: the direct-EC encode path only asserts the
  // MetaChunk is absent and would silently replace existing CR data, so creates always
  // take the CR path whose speculative batch checks both chunk types atomically.
  auto isCreate = (write.flags & UpdateFlags::FailIfExists) != UpdateFlags{};
  auto fullWrite = write.offset == 0 && write.length == write.chunkSize;
  if (!isCreate && fullWrite && config_.direct_write_ec() && write.length >= config_.direct_wirte_ec_threshould()) {
    co_return co_await directWriteECImpl(context, write);
  } else {
    co_return co_await writeCRImpl(context, write);
  }
}

CoTask<IOResult> StorageClientBlobImpl::directWriteECImpl(ExecutionContextWrapper &context, const WriteIO &write) {
  XLOGF_IF(FATAL, write.offset != 0 || write.length != write.chunkSize, "BUG");
  auto mapping = crEcMapping_.load();
  if (!mapping) {
    co_return co_await writeCRImpl(context, write);
  }
  auto iter = mapping->chainsMapping.find(write.chainId());
  if (iter == mapping->chainsMapping.end()) {
    co_return co_await writeCRImpl(context, write);
  }

  auto &ec = iter->second;
  auto fragmentLength = ALIGN_UPPER(write.length, ec.encodingArgs.dataFragments) / ec.encodingArgs.dataFragments;
  if (write.length % fragmentLength != 0) {
    co_return co_await writeCRImpl(context, write);
  }

  auto routing = getCurrentRoutingInfo();
  auto ecChainsAvailable = std::all_of(ec.chains.begin(), ec.chains.end(), [&](auto chain) {
    return chainAvailable(*routing->raw(), chain);
  });
  if (!ecChainsAvailable) {
    co_return co_await writeCRImpl(context, write);
  }

  auto testAction = EncodeTest::NOOP;
#ifndef NDEBUG
  testAction = (EncodeTest)write.testAction;
#endif

  // Optimistic fast path: assume no blob meta / gc info exists and encode directly,
  // skipping the readCR probe. Existing CR data does not need a check: a direct EC
  // write is always a full-chunk write, so the commit batch simply overwrites the blob
  // by removing whatever DataChunk exists. Conflicts surface from the insert-only
  // semantics of the encode-start batch (assert MetaChunk absent + insert GcChunk):
  //  - CR fallback (EncodeFallback::kWriteCR / kWriteCRMetaExists): nothing of this
  //    attempt is left on disk — switch to a CR write immediately, no read and no retry
  //    backoff needed (the MetaExists variant lets writeCRImpl skip its speculative
  //    write; writeCRImpl handles an existing MetaChunk itself);
  //  - kRetry returns to the transaction-level retry, whose next round goes read-first
  //    (encodeEtags non-empty): it cleans up and resumes an attempt interrupted after
  //    the start batch (own GcChunk/fragments on disk) and detects an own blob meta that
  //    committed despite a reported transient error.
  if (config_.direct_write_ec_optimistic() && context.encodeEtags.empty()) {
    auto emptyCRState = CRReadResult{};
    auto fallback = EncodeFallback::kRetry;
    auto result = co_await encodeWrite(context,
                                       write.chainId(),
                                       write.chunkId,
                                       emptyCRState,
                                       ec.encodingArgs,
                                       ec.ecTableId,
                                       ec.ecTableVersion,
                                       ec.ecChainStart,
                                       write.rdmabuf(),
                                       write.length,
                                       true,  // retryOnInterrupt
                                       testAction,
                                       &fallback);
    if (result.lengthInfo) {
      direct_write_ec_blobs.addSample(1);
      direct_write_ec_bytes.addSample(write.length);
      co_return result;
    }
    if (fallback != EncodeFallback::kRetry) {
      // Nothing of the attempt is left on disk: switch to a CR write right away, hinting
      // whether the blob meta already exists so writeCRImpl can skip its speculative write.
      direct_write_ec_conflicts.addSample(1, context.requestTagSet);
      co_return co_await writeCRImpl(context, write, {.metaExists = fallback == EncodeFallback::kWriteCRMetaExists});
    }
    auto code = result.lengthInfo.error().code();
    if (code == StorageClientCode::kChunkAlreadyExists || code == StorageClientCode::kTxnWaitAndRetry) {
      direct_write_ec_conflicts.addSample(1, context.requestTagSet);
    }
    co_return result;
  }

  auto crReadResult =
      co_await readCR(context, write.chainId(), write.chunkId, 0, 0, net::RDMABuf{}, READ_DATA | READ_META | READ_GC);
  CO_RETURN_ON_ERROR(crReadResult);

  if (crReadResult->blobMeta) {
    // If we wrote this blobMeta in the current transaction context, the previous encodeWrite
    // attempt succeeded on disk despite returning a transient error (e.g., fault-injected timeout).
    // Return success instead of falling back to writeCRImpl which would demote the EC blob to CR.
    if (context.encodeEtags.contains(crReadResult->blobMeta->etag)) {
      co_return crReadResult->blobMeta->createBlobIOResult(crReadResult->blobMeta->length,
                                                           crReadResult->blobMeta->checksum);
    }
    // We already have the meta content: let writeCRImpl skip both the doomed
    // speculative CR write and the readCR(META) reload.
    co_return co_await writeCRImpl(context, write, {.blobMeta = &*crReadResult->blobMeta});
  }
  if (crReadResult->gcInfo && !context.encodeEtags.contains(crReadResult->gcInfo->ecEtag)) {
    co_return co_await writeCRImpl(context, write);
  }
  if (crReadResult->dataResult) {
    if (crReadResult->dataResult->chunkTotalLen > write.length) {
      XLOGF(DFATAL,
            "chan {}, blob {}, orig cr data {}, write length {}, chunk size {}",
            write.chainId(),
            write.chunkId,
            *crReadResult->dataResult,
            write.length,
            write.chunkSize);
      co_return makeError(StorageClientCode::kFoundBug, "chunk size changed");
    }
  }

  auto fallback = EncodeFallback::kRetry;
  auto result = co_await encodeWrite(context,
                                     write.chainId(),
                                     write.chunkId,
                                     *crReadResult,
                                     ec.encodingArgs,
                                     ec.ecTableId,
                                     ec.ecTableVersion,
                                     ec.ecChainStart,
                                     write.rdmabuf(),
                                     write.length,
                                     true,  // retryOnInterrupt
                                     testAction,
                                     &fallback);
  if (result.lengthInfo) {
    direct_write_ec_blobs.addSample(1);
    direct_write_ec_bytes.addSample(write.length);
  } else if (fallback != EncodeFallback::kRetry) {
    // Nothing of the attempt is left on disk: switch to a CR write right away, hinting
    // whether the blob meta already exists so writeCRImpl can skip its speculative write.
    direct_write_ec_conflicts.addSample(1, context.requestTagSet);
    co_return co_await writeCRImpl(context, write, {.metaExists = fallback == EncodeFallback::kWriteCRMetaExists});
  }
  co_return result;
}

CoTask<IOResult> StorageClientBlobImpl::writeCRImpl(ExecutionContextWrapper &context,
                                                    const WriteIO &write,
                                                    WriteCRHint hint) {
  auto metaKnownExists = hint.metaExists || hint.blobMeta != nullptr;
  // Put semantics: the blob content is fully determined by this write — [0, offset) is
  // zero-filled, old data is neither read nor merged, and the blob may shrink.
  const auto isPut = (write.flags & UpdateFlags::PutChunk) != UpdateFlags{};
  // Create semantics (FailIfExists): the write succeeds only if the blob does not exist,
  // i.e. neither a DataChunk (CR state) nor a MetaChunk (EC state) is present. Conflicts
  // surface as kBlobAlreadyExists — kChunkAlreadyExists is reserved for internal
  // conflicts and would be remapped to a retryable error by toTransactionError.
  const auto isCreate = (write.flags & UpdateFlags::FailIfExists) != UpdateFlags{};

  if (isCreate && metaKnownExists) {
    co_return makeError(StorageClientCode::kBlobAlreadyExists,
                        fmt::format("blob {}@{} already exists", write.chunkId, write.chainId()));
  }

  // The DataChunk etag of a create must be stable across transaction retries so a retry
  // can recognize its own earlier write (see ExecutionContextWrapper::createEtag).
  // Caller-supplied etags are rejected in writeImpl, so an etag match on
  // kChunkAlreadyExists can only mean an earlier attempt of this transaction.
  ETag createTag;
  if (isCreate) {
    if (context.createEtag.empty()) {
      context.createEtag = Uuid::random().asString();
    }
    createTag = context.createEtag;
  }

  // Speculative CR write: only worth attempting when we don't already know a MetaChunk
  // exists. When the caller has seen the meta, the CheckNotExists(Meta) below would
  // abort the batch anyway, so skip straight to the restore-from-EC path.
  if (!metaKnownExists) {
    std::vector<UpdateOp> updates{};
    // write CR data
    updates.push_back(context.createWriteUpdate(write.chainId(),
                                                write.chunkId,
                                                ChunkType::DataChunk,
                                                write.offset,
                                                write.length,
                                                write.chunkSize,
                                                write.data,
                                                write.buffer,
                                                write.flags & (UpdateFlags::PutChunk | UpdateFlags::FailIfExists),
                                                "",
                                                isCreate ? createTag : ETag(Uuid::random().asString()),
                                                std::nullopt));
    updates.push_back(context.createCheckNotExists(write.chainId(), write.chunkId, ChunkType::MetaChunk));

    co_await context.multiUpdate({updates.begin(), updates.end()});

    if (updates[1].statusCode() != StorageClientCode::kChunkAlreadyExists) {
      if (isCreate && updates[0].statusCode() == StorageClientCode::kChunkAlreadyExists) {
        // A DataChunk already exists. The server returns its etag with the error: if it
        // carries our create tag, an earlier attempt of this transaction succeeded but
        // the response was lost — report success instead of a spurious conflict.
        if (updates[0].result.etag == createTag) {
          write.checksum = ChecksumInfo::create(ChecksumType::CRC32C, write.data, write.length);
          auto result = updates[0].result;
          result.lengthInfo = write.length;
          co_return result;
        }
        co_return makeError(StorageClientCode::kBlobAlreadyExists,
                            fmt::format("blob {}@{} already exists", write.chunkId, write.chainId()));
      }
      write.checksum = updates[0].checksum;
      co_return updates[0].result;
    }

    if (isCreate) {
      // MetaChunk exists — the blob exists in EC state. Our create never writes a
      // MetaChunk, so this cannot be a leftover of an earlier attempt.
      co_return makeError(StorageClientCode::kBlobAlreadyExists,
                          fmt::format("blob {}@{} already exists", write.chunkId, write.chainId()));
    }
  }

  // restore from EC and write CR
  LOCK_BLOB(write.chunkId);
  num_write_ec.addSample(1, context.requestTagSet);

  // Reuse the caller's meta when provided, otherwise read it. A hinted meta may be
  // stale (concurrent change after the caller's read); the etag-conditional MetaChunk
  // removal in writeCRAndRemoveEC turns any staleness into a retry, so this is safe.
  std::optional<BlobMeta> blobMetaStorage;
  if (hint.blobMeta) {
    blobMetaStorage = *hint.blobMeta;
  } else {
    // read meta
    auto crReadResult = co_await readCR(context, write.chainId(), write.chunkId, 0, 0, net::RDMABuf{}, READ_META);
    CO_RETURN_ON_ERROR(crReadResult);
    if (!crReadResult->blobMeta) {
      XLOGF(ERR, "Blob meta of {}@{} is removed, need retry", write.chunkId, write.chainId());
      co_return makeError(StorageClientCode::kTxnWaitAndRetry);
    }
    blobMetaStorage = std::move(crReadResult->blobMeta);
  }
  const auto &blobMeta = *blobMetaStorage;

  if (write.length == 0 && !isPut) {
    // Nothing changes: report the unchanged blob content's checksum, per the write-result
    // contract (checksum of the entire content after the write).
    co_return blobMeta.createBlobIOResult(0, blobMeta.checksum);
  }

  auto buffer = net::RDMABuf{};
  auto checksum = ChecksumInfo{};
  auto newLength = isPut ? write.offset + write.length : std::max(write.offset + write.length, blobMeta.length);
  // When readEC allocates buffers (rmdabuf was empty), we move the Allocation
  // out of ECReadResult to keep it alive past the else block — `buffer` aliases
  // into it and is used by writeCRAndRemoveEC below.
  std::unique_ptr<Allocation> readAlloc;
  // For put, the old blob content is irrelevant: skip the EC read entirely and let the
  // server zero-fill [0, offset). `checksum` here only guards the transferred buffer
  // (the server verifies it against the received payload); the checksum reported in the
  // result comes from the server and covers the full chunk content including the prefix.
  if (isPut || (write.offset == 0 && write.length >= blobMeta.length)) {
    // skip read
    buffer = write.rdmabuf();
    checksum = ChecksumInfo::create(ChecksumType::CRC32C, write.data, write.length);
    write.checksum = checksum;
  } else {
    write_ec_read_bytes.addSample(blobMeta.length, context.requestTagSet);
    // rdmabuf is empty, so readEC allocates DMA-pool buffers and sets `buffer`
    // to alias into them. We move ECReadResult::alloc to readAlloc below to
    // keep the backing memory alive past this else block (used by writeCRAndRemoveEC).
    auto ecReadResult = co_await readEC(context,
                                        write.chainId(),
                                        write.chunkId,
                                        blobMeta,
                                        0,
                                        blobMeta.length,
                                        write.offset,
                                        write.length,
                                        buffer);
    CO_RETURN_ON_ERROR(ecReadResult);
    // Take ownership of the allocated read buffers: `buffer` aliases into them,
    // and writeCRAndRemoveEC below uses buffer.first(newLength). readAlloc scoped
    // outside the if/else keeps the backing memory alive until we return.
    readAlloc = std::move(ecReadResult->alloc);
    XLOGF_IF(FATAL, !readAlloc, "expected alloc: rdmabuf was empty");

    auto crc =
        copyDataAndGetCRC(write, blobMeta, buffer, ecReadResult->checksum1, ecReadResult->checksum2, write.checksum);
    CO_RETURN_ON_ERROR(crc);
    checksum = *crc;
  }

  auto result = co_await writeCRAndRemoveEC(context,
                                            write.chainId(),
                                            write.chunkId,
                                            write.chunkSize,
                                            buffer.first(isPut ? write.length : newLength),
                                            checksum,
                                            blobMeta,
                                            /*offset=*/isPut ? write.offset : 0,
                                            /*extraFlags=*/isPut ? UpdateFlags::PutChunk : UpdateFlags{});
  CO_RETURN_ON_ERROR(result.lengthInfo);

  // Report the payload length (the server reports the length of the rewritten chunk),
  // but keep the server-returned checksum: like StorageClientImpl, a write result
  // carries the checksum of the entire chunk content after the write.
  result.lengthInfo = write.length;
  co_return result;
}

CoTryTask<void> StorageClientBlobImpl::batchWrite(std::span<WriteIO> writeIOs,
                                                  const flat::UserInfo &userInfo,
                                                  const WriteOptions &options,
                                                  std::vector<WriteIO *> *failedIOs) {
  co_await startTransactions(MethodType::batchWrite,
                             writeIOs,
                             &StorageClientBlobImpl::writeImpl,
                             userInfo,
                             options,
                             validateDataRange,
                             failedIOs);
  co_return Void{};
}

CoTryTask<void> StorageClientBlobImpl::write(WriteIO &writeIO,
                                             const flat::UserInfo &userInfo,
                                             const WriteOptions &options) {
  return batchWrite({&writeIO, 1}, userInfo, options);
}

}  // namespace hf3fs::storage::client::blob
