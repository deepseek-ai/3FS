#include <algorithm>
#include <cassert>
#include <folly/container/Enumerate.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/experimental/symbolizer/DwarfUtil.h>
#include <folly/lang/Bits.h>
#include <folly/logging/xlog.h>
#include <iterator>
#include <memory>
#include <sys/syslog.h>
#include <utility>
#include <vector>

#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientTxn.h"
#include "client/storage/blob/Blob.h"
#include "client/storage/blob/Helper.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/utils/Result.h"
#include "common/utils/Status.h"
#include "common/utils/StatusCode.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/storage/Common.h"
#include "fmt/core.h"

#define LOG_RECONSTRUCT_ERROR(level, msg, ...)                      \
  XLOGF(level,                                                      \
        "Failed to reconstruct fragment {}@{} of blob {}@{}, " msg, \
        reconstruct.fragmentIdx.value_or(-1),                       \
        reconstruct.targetChainId,                                  \
        reconstruct.chunkId,                                        \
        reconstruct.chainId() __VA_OPT__(, ) __VA_ARGS__)
namespace hf3fs::storage::client::blob {

ReconstructIO StorageClientBlobImpl::createReconstructIO(ChainId chainId,
                                                         ChunkId chunkId,
                                                         BlobMeta blobMeta,
                                                         flat::ChainId originChainId,
                                                         flat::ChainId targetChainId,
                                                         uint8_t *data,
                                                         uint32_t length,
                                                         IOBuffer *buffer,
                                                         void *userCtx) {
  return ReconstructIO(nextRequestId(),
                       chainId,
                       std::move(chunkId),
                       std::move(blobMeta),
                       originChainId,
                       targetChainId,
                       data,
                       length,
                       buffer,
                       userCtx);
}

CoTask<IOResult> StorageClientBlobImpl::reconstructImpl(ExecutionContextWrapper &context,
                                                        const ReconstructIO &reconstruct) {
  if (!isBlobId(reconstruct.chunkId)) {
    co_return makeError(StorageClientCode::kInvalidArg);
  }
  // get fragment id
  auto ecChains = reconstruct.blobMeta.ecChains(getCurrentRoutingInfo());
  CO_RETURN_ON_ERROR(ecChains);
  auto iter = std::find(ecChains->begin(), ecChains->end(), reconstruct.originChainId);
  if (iter == ecChains->end()) {
    LOG_RECONSTRUCT_ERROR(ERR, "origin chain {} not in EC chains list", reconstruct.originChainId);
    co_return makeError(StorageClientCode::kInvalidArg);
  }
  reconstruct.fragmentIdx = std::distance(ecChains->begin(), iter);
  // check buffer length
  auto &blobMeta = reconstruct.blobMeta;
  auto fragmentLength = blobMeta.fragmentLength();
  if (fragmentLength * blobMeta.totalFragments() > reconstruct.length) {
    co_return MAKE_ERROR_F(StorageClientCode::kInvalidArg,
                           "No enough buffer for reconstruct, {}, {}, {}",
                           reconstruct.length,
                           fragmentLength,
                           blobMeta.totalFragments());
  }

  auto fragmentOffset = *reconstruct.fragmentIdx * fragmentLength;
  auto rdmabuf = reconstruct.rdmabuf();
  // rdmabuf is provided (from user ReconstructIO), so readEC copies data
  // directly into the user buffer and ECReadResult::alloc is always null.
  auto ecReadResult = co_await readEC(context,
                                      reconstruct.chainId(),
                                      reconstruct.chunkId,
                                      reconstruct.blobMeta,
                                      fragmentOffset,
                                      fragmentLength,
                                      0,
                                      0,
                                      rdmabuf,
                                      true /** reconstruct */);
  if (!ecReadResult) {
    switch (ecReadResult.error().code()) {
      case StorageClientCode::kChunkNotFound: {
        // chunk is removed or restore to CR state
        XLOGF(INFO, "Blob {} is removed or restore to CR state.", reconstruct.chunkId);
        auto crResult =
            co_await readCR(context, reconstruct.chainId(), reconstruct.chunkId, 0, 0, net::RDMABuf{}, READ_META);
        CO_RETURN_ON_ERROR(crResult);
        if (crResult->blobMeta) {
          XLOGF(FATAL,
                "Reconstruct {}@{}, read from EC fragments get ChunkNotFound, but blob meta exists {}, origin meta {}",
                reconstruct.chunkId,
                reconstruct.chainId(),
                *crResult->blobMeta,
                reconstruct.blobMeta);
        }
        co_return IOResult(0, ChunkVer{}, ChunkVer{});
      }
      case StorageClientCode::kChunkETagMismatch:
        // shouldn't happen
        LOG_RECONSTRUCT_ERROR(DFATAL, "EC etag changed during reconstruct, this shouldn't happen");
        co_return makeError(StorageClientCode::kChunkETagMismatch);
      default:
        LOG_RECONSTRUCT_ERROR(ERR, "read EC failed {}", ecReadResult.error());
        co_return makeError(ecReadResult.error());
    }
  }

  XLOGF_IF(FATAL, ecReadResult->alloc, "unexpected alloc: rdmabuf was provided");
  auto checksum = ecReadResult->checksum1;
  XLOGF_IF(FATAL, checksum.type == ChecksumType::NONE, "BUG");

  // write target chain
  auto update = context.createWriteUpdate(reconstruct.targetChainId,
                                          reconstruct.chunkId,
                                          ChunkType::ECFragmentChunk,
                                          0,
                                          fragmentLength,
                                          std::max(512u << 10, folly::nextPowTwo(fragmentLength)),
                                          reconstruct.data,
                                          reconstruct.buffer,
                                          UpdateFlags::FailIfExists,
                                          "",
                                          blobMeta.etag,
                                          checksum);
  co_await context.multiUpdate({&update, 1});
  if (update.status()) {
    if (update.result.checksum != checksum) {
      LOG_RECONSTRUCT_ERROR(FATAL,
                            "checksum {} != {}, {} {}",
                            update.result.checksum,
                            checksum,
                            ecReadResult->checksum1,
                            ecReadResult->checksum2);
    }
    co_return update.result;
  }

  switch (update.statusCode()) {
    case StorageClientCode::kChunkETagMismatch:
      // shouldn't happen
      XLOGF(DFATAL, "failed to write target fragment, etag mismatch!!!");
      co_return makeError(StorageClientCode::kChunkETagMismatch);
    case StorageClientCode::kChunkAlreadyExists: {
      // verify checksum
      auto read = context.createReadIO(reconstruct.targetChainId,
                                       reconstruct.chunkId,
                                       ChunkType::ECFragmentChunk,
                                       0,
                                       fragmentLength,
                                       reconstruct.data + fragmentOffset,
                                       reconstruct.buffer);
      co_await context.multiRead({&read, 1}, true);
      if (!read.status()) {
        XLOGF_IF(FATAL, read.statusCode() == StorageClientCode::kChunkNotFound, "BUG");
        LOG_RECONSTRUCT_ERROR(ERR, "read failed while checking existing EC chunk, {}", read.status());
        co_return makeError(read.status());
      }

      auto &result = read.result;
      auto etagMatch = result.etag == reconstruct.blobMeta.etag;
      auto checksumMatch = result.checksum == checksum;
      auto lengthMatch = result.chunkTotalLen == fragmentLength;
      if (!etagMatch || !checksumMatch || !lengthMatch) {
        LOG_RECONSTRUCT_ERROR(DFATAL,
                              "EC chunk already exists but not same, blob meta {}, EC chunk checksum, "
                              "existing chunk {}, etag {}, total len {}, checksum {}, reason {} {} {}",
                              reconstruct.blobMeta,
                              result,
                              result.etag,
                              result.chunkTotalLen,
                              result.checksum,
                              !etagMatch ? "etag mismatch" : (!checksumMatch ? "checksum mismatch" : "length not same"),
                              fragmentLength,
                              reconstruct.blobMeta.fragmentLength());
        co_return makeError(StorageClientCode::kFoundBug);
      }
      co_return result;
    }
    default:
      XLOGF(ERR,
            "Failed to reconsturct {}, write target chain {} failed {}",
            reconstruct.chunkId,
            reconstruct.targetChainId,
            update.status());
      co_return makeError(update.status());
  }
}

CoTryTask<void> StorageClientBlobImpl::batchReconstruct(std::span<ReconstructIO> reconstructIOs,
                                                        const flat::UserInfo &userInfo,
                                                        const txn::TransactionOptions &options,
                                                        std::vector<ReconstructIO *> *failedIOs) {
  co_await startTransactions(MethodType::batchReconstruct,
                             reconstructIOs,
                             &StorageClientBlobImpl::reconstructImpl,
                             userInfo,
                             options,
                             validateDataRange,
                             failedIOs);
  co_return Void{};
}

}  // namespace hf3fs::storage::client::blob