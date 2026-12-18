#include <boost/core/ignore_unused.hpp>
#include <concepts>
#include <cstring>
#include <folly/Overload.h>
#include <folly/container/Enumerate.h>
#include <optional>
#include <variant>
#include <vector>

#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientImpl.h"
#include "client/storage/StorageClientTxn.h"
#include "client/storage/blob/Blob.h"
#include "client/storage/blob/Helper.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "fbs/storage/Common.h"
#include "fmt/core.h"

namespace hf3fs::storage::client::blob {

CoTask<IOResult> StorageClientBlobImpl::readImpl(ExecutionContextWrapper &context, const ReadIO &read) {
  // plain forwarding, not a coroutine: no extra frame per read
  return readImplInner(context, read, nullptr);
}

CoTask<IOResult> StorageClientBlobImpl::readImplInner(ExecutionContextWrapper &context,
                                                      const ReadIO &read,
                                                      const BlobMeta *metaHint) {
  if (!isBlobId(read.chunkId)) {
    co_return makeError(StorageClientCode::kInvalidArg, "chunkId is not blobId");
  }
  // Two buffer modes, matching the CR client: with an IOBuffer the payload lands in the
  // caller's registered memory; without one this is an inline read — the payload arrives
  // in allocatedBuf (CR form) or internal DMA staging (EC form) and is copied into `data`.
  net::RDMABuf rdmabuf;
  // Zero-length reads only probe CR/EC metadata, including when reached through
  // fast-read fallback. Do not inspect or construct a destination buffer for them.
  if (read.length != 0) {
    if (read.buffer != nullptr) {
      if (!read.buffer->contains(read.data, read.length)) {
        co_return makeError(StorageClientCode::kInvalidArg, "data is not in buffer");
      }
      rdmabuf = read.buffer->subrange(read.data - read.buffer->data(), read.length);
    } else if (read.data == nullptr) {
      co_return makeError(StorageClientCode::kInvalidArg, "no buffer");
    }
  }

  CRReadResult crReadResult;
  if (!metaHint) {
    auto readResult = co_await readCR(context, read.chainId(), read.chunkId, read.offset, read.length, rdmabuf);
    CO_RETURN_ON_ERROR(readResult);
    crReadResult = std::move(*readResult);
    if (!crReadResult.blobMeta) {
      auto result = crReadResult.dataResult.value_or(IOResult(StorageClientCode::kChunkNotFound));
      if (!rdmabuf && result.lengthInfo && *result.lengthInfo > 0) {
        // inline read of a CR-form blob: readCR left the payload in allocatedBuf
        const auto &payload = result.allocatedBuf.data;
        if (payload.size() != *result.lengthInfo) {
          XLOGF(DFATAL,
                "blob {} inline read returned {} bytes, length info {}",
                read.chunkId,
                payload.size(),
                *result.lengthInfo);
          co_return makeError(StorageClientCode::kFoundBug, "inline read payload size mismatch");
        }
        std::memcpy(read.data, payload.data(), payload.size());
      }
      co_return result;
    }
  }

  // With a hint the caller already read the blob meta (fast-path step 1), so the readCR
  // probe is skipped and the hint is used in place (no copy; metaHints outlives the
  // transactions). If the hint is stale, the fragment etag checks in readEC catch it and
  // the retry round runs without a hint (ExecutionContextWrapper::iteration != 0).
  const auto &blobMeta = metaHint ? *metaHint : *crReadResult.blobMeta;
  if (read.offset >= blobMeta.length) {
    auto checksum = ChecksumInfo::create(ChecksumType::CRC32C, (uint8_t *)nullptr, 0);
    co_return blobMeta.createBlobIOResult(0, checksum);
  } else if (read.length == 0) {
    auto checksum = ChecksumInfo::create(ChecksumType::CRC32C, (uint8_t *)nullptr, 0);
    co_return blobMeta.createBlobIOResult(0, checksum);
  }

  // need read EC
  auto newLength = std::min(blobMeta.length - read.offset, read.length);
  auto ecReadResult =
      co_await readEC(context, read.chainId(), read.chunkId, blobMeta, read.offset, newLength, 0, 0, rdmabuf);
  CO_RETURN_ON_ERROR(ecReadResult);
  if (read.buffer != nullptr) {
    // caller provided rdmabuf: readEC copied data directly into the user buffer
    XLOGF_IF(FATAL, ecReadResult->alloc, "unexpected alloc: rdmabuf was provided");
  } else {
    // inline read: rdmabuf now aliases readEC's DMA staging, kept alive by ecReadResult->alloc
    XLOGF_IF(FATAL,
             !rdmabuf || rdmabuf.size() < newLength,
             "blob {} inline EC read staging too small: {} < {}",
             read.chunkId,
             rdmabuf.size(),
             newLength);
    std::memcpy(read.data, rdmabuf.ptr(), newLength);
  }
  co_return blobMeta.createBlobIOResult(newLength, ecReadResult->checksum1);
}

CoTryTask<void> StorageClientBlobImpl::batchRead(std::span<ReadIO> readIOs,
                                                 const flat::UserInfo &userInfo,
                                                 const ReadOptions &options,
                                                 std::vector<ReadIO *> *failedIOs) {
  if (config_.read_fast_path()) {
    co_return co_await batchReadFastPath(readIOs, userInfo, options, failedIOs);
  }
  co_await startTransactions(MethodType::batchRead,
                             readIOs,
                             &StorageClientBlobImpl::readImpl,
                             userInfo,
                             options,
                             validateDataRange,
                             failedIOs);
  co_return Void{};
}

CoTryTask<void> StorageClientBlobImpl::read(ReadIO &readIO,
                                            const flat::UserInfo &userInfo,
                                            const ReadOptions &options) {
  return batchRead({&readIO, 1}, userInfo, options);
}

}  // namespace hf3fs::storage::client::blob
