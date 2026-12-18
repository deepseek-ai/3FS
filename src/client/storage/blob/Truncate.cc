#include <cstring>
#include <folly/logging/xlog.h>

#include "client/storage/StorageClient.h"
#include "client/storage/blob/Helper.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/net/ib/RDMABuf.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "fbs/storage/Common.h"

namespace hf3fs::storage::client::blob {

static std::vector<TruncateChunkOp *> validateChunkSize(const std::vector<TruncateChunkOp *> &ops) {
  std::vector<TruncateChunkOp *> validOps;
  validOps.reserve(ops.size());

  for (size_t opIndex = 0; opIndex < ops.size(); opIndex++) {
    auto op = ops[opIndex];
    if (op->chunkLen > op->chunkSize) {
      XLOGF(ERR,
            "#{}/{} Invalid chunk length/size: length {} > size {}",
            opIndex + 1,
            ops.size(),
            op->chunkLen,
            op->chunkSize);
      setErrorCodeOfOp(op, StorageClientCode::kInvalidArg);
    } else {
      validOps.push_back(op);
    }
  }

  return validOps;
}

CoTask<IOResult> StorageClientBlobImpl::truncateImpl(ExecutionContextWrapper &context,
                                                     const TruncateChunkOp &truncate) {
  if (!isBlobId(truncate.chunkId)) {
    co_return makeError(StorageClientCode::kInvalidArg, "chunkId is not blobId");
  }

  // truncate CR
  {
    std::vector<UpdateOp> updates{};
    // write CR data
    updates.push_back(context.createTruncateUpdate(truncate.chainId(),
                                                   truncate.chunkId,
                                                   truncate.chunkLen,
                                                   truncate.chunkSize,
                                                   truncate.onlyExtendChunk,
                                                   UpdateFlags{},
                                                   "",
                                                   Uuid::random().asString()));
    updates.push_back(context.createCheckNotExists(truncate.chainId(), truncate.chunkId, ChunkType::MetaChunk));

    co_await context.multiUpdate({updates.begin(), updates.end()});

    if (updates[1].statusCode() != StorageClientCode::kChunkAlreadyExists) {
      co_return updates[0].result;
    }
  }

  // read meta
  auto crReadResult = co_await readCR(context, truncate.chainId(), truncate.chunkId, 0, 0, net::RDMABuf{}, READ_META);
  CO_RETURN_ON_ERROR(crReadResult);
  if (!crReadResult->blobMeta) {
    XLOGF(ERR, "Blob meta of {}@{} is removed, need retry", truncate.chunkId, truncate.chainId());
    co_return makeError(StorageClientCode::kTxnWaitAndRetry);
  }
  const auto &blobMeta = *crReadResult->blobMeta;

  auto buffer = net::RDMABuf{};
  auto checksum = ChecksumInfo{};
  auto newLength = truncate.onlyExtendChunk ? std::max(truncate.chunkLen, blobMeta.length) : truncate.chunkLen;
  // When readEC allocates buffers (rmdabuf was empty), we move the Allocation
  // out of ECReadResult to keep it alive past the else block — `buffer` aliases
  // into it and is used by the memset and writeCRAndRemoveEC below.
  std::unique_ptr<Allocation> readAlloc;
  if (newLength == 0) {
    buffer = net::RDMABuf{};
    checksum = ChecksumInfo::create(ChecksumType::CRC32C, (uint8_t *)nullptr, 0);
  } else {
    auto readLength = std::min(newLength, blobMeta.length);
    // rdmabuf is empty, so readEC allocates DMA-pool buffers and sets `buffer`
    // to alias into them. We move ECReadResult::alloc to readAlloc below to
    // keep the backing memory alive past this else block (used by memset and
    // writeCRAndRemoveEC below).
    auto ecReadResult = co_await readEC(context,
                                        truncate.chainId(),
                                        truncate.chunkId,
                                        blobMeta,
                                        0,
                                        readLength,
                                        readLength,
                                        newLength > readLength ? newLength - readLength : 0,
                                        buffer);
    CO_RETURN_ON_ERROR(ecReadResult);
    // Take ownership of the allocated read buffers: `buffer` aliases into them,
    // and buffer.first(newLength) is used by writeCRAndRemoveEC below. readAlloc
    // scoped outside the if/else keeps the backing memory alive until we return.
    readAlloc = std::move(ecReadResult->alloc);
    XLOGF_IF(FATAL, !readAlloc, "expected alloc: rdmabuf was empty");

    XLOGF_IF(FATAL, buffer.size() < newLength, "BUG, {} {}", newLength, buffer.size());

    checksum = ecReadResult->checksum1;
    if (newLength > readLength) {
      auto zeroPtr = buffer.ptr() + readLength;
      auto zeroBytes = newLength - readLength;
      memset(zeroPtr, 0, zeroBytes);
      auto result = checksum.combine(ChecksumInfo::create(ChecksumType::CRC32C, zeroPtr, zeroBytes), zeroBytes);
      if (!result) {
        XLOGF(DFATAL, "Failed to combine checksum, error {}", result.error());
        CO_RETURN_ERROR(result);
      }
    }
  }

  XLOGF_IF(FATAL, newLength && !buffer.first(newLength), "BUG, {} {}", newLength, buffer.size());

  auto res = co_await writeCRAndRemoveEC(context,
                                         truncate.chainId(),
                                         truncate.chunkId,
                                         truncate.chunkSize,
                                         buffer.first(newLength),
                                         checksum,
                                         blobMeta);
  XLOGF_IF(FATAL, res.lengthInfo && *res.lengthInfo != newLength, "BUG");
  co_return res;
}

CoTryTask<void> StorageClientBlobImpl::truncateChunks(std::span<TruncateChunkOp> truncateOps,
                                                      const flat::UserInfo &userInfo,
                                                      const WriteOptions &options,
                                                      std::vector<TruncateChunkOp *> *failedOps) {
  co_await startTransactions(MethodType::truncateChunks,
                             truncateOps,
                             &StorageClientBlobImpl::truncateImpl,
                             userInfo,
                             options,
                             validateChunkSize,
                             failedOps);
  co_return Void{};
}

}  // namespace hf3fs::storage::client::blob