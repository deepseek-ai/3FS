#include <folly/container/Enumerate.h>
#include <folly/logging/xlog.h>
#include <vector>

#include "client/storage/StorageClient.h"
#include "client/storage/blob/Blob.h"
#include "client/storage/blob/ECReadInternal.h"
#include "client/storage/blob/Helper.h"
#include "client/storage/blob/Metrics.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "fbs/storage/Common.h"

namespace hf3fs::storage::client::blob {

CoTryTask<CRReadResult> StorageClientBlobImpl::readCR(ExecutionContextWrapper &context,
                                                      flat::ChainId chainId,
                                                      const ChunkId &blobId,
                                                      uint32_t offset,
                                                      uint32_t length,
                                                      net::RDMABuf rdmabuf,
                                                      int mask) {
  if (!isBlobId(blobId)) {
    co_return makeError(StorageClientCode::kInvalidArg, "not valid blob id");
  }
  if (rdmabuf && rdmabuf.size() < length) {
    co_return makeError(StorageClientCode::kInvalidArg, "no enough memory");
  }
  num_read_cr.addSample(1, context.requestTagSet);
  std::vector<ReadIO> reads;
  reads.reserve(3);

  auto buffer = IOBuffer(rdmabuf);
  if (mask & READ_DATA) {
    reads.push_back(context.createReadIO(chainId,
                                         blobId,
                                         ChunkType::DataChunk,
                                         offset,
                                         length,
                                         buffer.data(),
                                         buffer.data() ? &buffer : nullptr));
  }
  if (mask & READ_META) {
    reads.push_back(context.createReadIO(chainId, blobId, ChunkType::MetaChunk, 0, 4096, nullptr, nullptr));
  }
  if (mask & READ_GC) {
    reads.push_back(context.createReadIO(chainId, blobId, ChunkType::GcChunk, 0, 4096, nullptr, nullptr));
  }
  if (!reads.empty()) {
    co_await context.multiRead({reads.begin(), reads.end()});
  }

  for (auto &read : reads) {
    auto status = read.status();
    if (!status && status.code() != StorageClientCode::kChunkNotFound) {
      co_return makeError(status);
    }
  }

  auto crResult = CRReadResult();
  size_t idx = 0;
  if (mask & READ_DATA) {
    auto &dataResult = reads[idx++].result;
    if (!dataResult.lengthInfo) {
      XLOGF_IF(FATAL, !isChunkNotFound(dataResult.lengthInfo), "BUG");
    } else {
      num_data_exists.addSample(1, context.requestTagSet);
      read_cr_bytes.addSample(*dataResult.lengthInfo, context.requestTagSet);
      crResult.dataResult = std::move(dataResult);
    }
  }

  if (mask & READ_META) {
    auto &metaResult = reads[idx++].result;
    if (!metaResult.lengthInfo) {
      XLOGF_IF(FATAL, !isChunkNotFound(metaResult.lengthInfo), "BUG");
      crResult.blobMeta = std::nullopt;
    } else {
      num_meta_exists.addSample(1, context.requestTagSet);
      CO_RETURN_ON_ERROR(crResult.blobMeta.emplace().deserialize(chainId, blobId, std::move(metaResult)));

      auto ec = crResult.blobMeta->getErasureCode();
      if (!ec) {
        XLOGF(DFATAL,
              "Failed to get ErasureCode of blob {}, meta {}, error {}",
              blobId,
              *crResult.blobMeta,
              ec.error());
        co_return makeError(StorageClientCode::kFoundBug, "failed to get ErasureCode");
      }

      if (crResult.dataResult) {
        XLOGF(DFATAL,
              "Blob {} meta chunk found and data chunk found, meta {}, data {}",
              blobId,
              *crResult.blobMeta,
              *crResult.dataResult);
        co_return makeError(StorageClientCode::kFoundBug, "both meta and data chunk exist");
      }
    }
  }

  if (mask & READ_GC) {
    auto &gcResult = reads[idx++].result;
    if (!gcResult.lengthInfo) {
      assert(isChunkNotFound(gcResult.lengthInfo));
      crResult.gcInfo = std::nullopt;
    } else {
      num_gc_exists.addSample(1, context.requestTagSet);
      // CR<->EC transitions flip meta/gc in a single multiUpdate batch, which the server
      // applies atomically w.r.t. readers, so meta and gc can never be observed together.
      XLOGF_IF(FATAL, crResult.blobMeta, "blob meta and gc exist");
      CO_RETURN_ON_ERROR(crResult.gcInfo.emplace().deserialize(chainId, blobId, std::move(gcResult)));
    }
  }

  co_return std::move(crResult);
}

}  // namespace hf3fs::storage::client::blob