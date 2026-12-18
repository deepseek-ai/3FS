#include "StorageClientImpl.h"
#include "StorageClientInMem.h"
#include "StorageClientTxn.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/monitor/ScopedMetricsWriter.h"
#include "common/net/ib/RDMABuf.h"
#include "fbs/storage/Common.h"

namespace hf3fs::storage::client {

static monitor::CountRecorder iobuf_reg_success_ops{"storage_client.iobuf_reg.success_ops"};
static monitor::CountRecorder iobuf_reg_failed_ops{"storage_client.iobuf_reg.failed_ops"};
static monitor::LatencyRecorder iobuf_reg_latency{"storage_client.iobuf_reg.latency"};
static monitor::DistributionRecorder iobuf_reg_size{"storage_client.iobuf_reg.size"};

const StorageClient::Config StorageClient::kDefaultConfig;

std::shared_ptr<StorageClient> StorageClient::create(ClientId clientId,
                                                     const Config &config,
                                                     hf3fs::client::ICommonMgmtdClient &mgmtdClient,
                                                     folly::Executor::KeepAlive<> executor) {
  std::shared_ptr<StorageClient> client;

  if (config.implementation_type() == ImplementationType::RPC) {
    client = std::make_shared<StorageClientImpl>(clientId, config, mgmtdClient);
  } else if (config.implementation_type() == ImplementationType::InMem) {
    client = std::make_shared<StorageClientInMem>(clientId, config, mgmtdClient);
  } else if (config.implementation_type() == ImplementationType::Blob) {
    client = std::make_shared<blob::StorageClientBlobImpl>(clientId, config, mgmtdClient);
  } else if (config.implementation_type() == ImplementationType::Txn) {
    client = std::make_shared<txn::StorageClientTxn>(clientId, config, mgmtdClient);
  }

  if (!client || !client->start(executor)) {
    XLOGF(CRITICAL,
          "Failed to create and start storage client of type {}",
          magic_enum::enum_name(config.implementation_type()));
    client.reset();
  }

  return client;
}

CoTryTask<MergeQueryChunksRsp> StorageClient::mergeQueryChunks(std::span<const ChainId>,
                                                               const ChunkIdRange &,
                                                               const flat::UserInfo &,
                                                               const ReadOptions &) {
  co_return makeError(StatusCode::kNotSupported, "merged range queries require the RPC, Txn or InMem client");
}

ReadIO StorageClient::createReadIO(ChainId chainId,
                                   const ChunkId &chunkId,
                                   uint32_t offset,
                                   uint32_t length,
                                   uint8_t *data,
                                   IOBuffer *buffer,
                                   void *userCtx) {
  return ReadIO{chainId, chunkId, offset, length, data, buffer, userCtx};
}

WriteIO StorageClient::createWriteIO(ChainId chainId,
                                     const ChunkId &chunkId,
                                     uint32_t offset,
                                     uint32_t length,
                                     uint32_t chunkSize,
                                     uint8_t *data,
                                     IOBuffer *buffer,
                                     void *userCtx) {
  RequestId requestId(nextRequestId_.fetch_add(1, std::memory_order_relaxed));
  return WriteIO{requestId, chainId, chunkId, offset, length, chunkSize, data, buffer, userCtx};
}

WriteIO StorageClient::createWriteIO(ChainId chainId,
                                     const ChunkId &chunkId,
                                     uint32_t offset,
                                     uint32_t length,
                                     uint32_t chunkSize,
                                     uint8_t *data,
                                     IOBuffer *buffer,
                                     UpdateFlags flags,
                                     const ETag &expectedTag,
                                     const ETag &desiredTag,
                                     void *userCtx) {
  RequestId requestId(nextRequestId_.fetch_add(1, std::memory_order_relaxed));
  return WriteIO{requestId,
                 chainId,
                 chunkId,
                 offset,
                 length,
                 chunkSize,
                 data,
                 buffer,
                 flags,
                 expectedTag,
                 desiredTag,
                 userCtx};
}

QueryLastChunkOp StorageClient::createQueryOp(ChainId chainId,
                                              ChunkId chunkIdBegin,
                                              ChunkId chunkIdEnd,
                                              uint32_t maxNumChunkIdsToProcess,
                                              void *userCtx) {
  return QueryLastChunkOp{chainId, {chunkIdBegin, chunkIdEnd, maxNumChunkIdsToProcess}, userCtx};
}

RemoveChunksOp StorageClient::createRemoveOp(ChainId chainId,
                                             ChunkId chunkIdBegin,
                                             ChunkId chunkIdEnd,
                                             uint32_t maxNumChunkIdsToProcess,
                                             void *userCtx) {
  RequestId requestId(nextRequestId_.fetch_add(1, std::memory_order_relaxed));
  return RemoveChunksOp{requestId, chainId, {chunkIdBegin, chunkIdEnd, maxNumChunkIdsToProcess}, userCtx};
}

RemoveChunksOp StorageClient::createRemoveOp(ChainId chainId,
                                             ChunkId chunkIdBegin,
                                             ChunkId chunkIdEnd,
                                             uint32_t maxNumChunkIdsToProcess,
                                             const ETag &expectedEtag,
                                             uint64_t maxAccessTimestamp,
                                             void *userCtx) {
  RequestId requestId(nextRequestId_.fetch_add(1, std::memory_order_relaxed));
  return RemoveChunksOp{requestId,
                        chainId,
                        {chunkIdBegin, chunkIdEnd, maxNumChunkIdsToProcess},
                        UpdateFlags{},
                        expectedEtag,
                        maxAccessTimestamp,
                        userCtx};
}

RemoveChunksOp StorageClient::createRemoveOp(ChainId chainId,
                                             ChunkId chunkIdBegin,
                                             ChunkId chunkIdEnd,
                                             uint32_t maxNumChunkIdsToProcess,
                                             UpdateFlags flags,
                                             const ETag &expectedEtag,
                                             uint64_t maxAccessTimestamp,
                                             void *userCtx) {
  RequestId requestId(nextRequestId_.fetch_add(1, std::memory_order_relaxed));
  return RemoveChunksOp{requestId,
                        chainId,
                        {chunkIdBegin, chunkIdEnd, maxNumChunkIdsToProcess},
                        flags,
                        expectedEtag,
                        maxAccessTimestamp,
                        userCtx};
}

TruncateChunkOp StorageClient::createTruncateOp(ChainId chainId,
                                                const ChunkId &chunkId,
                                                uint32_t chunkLen,
                                                uint32_t chunkSize,
                                                bool onlyExtendChunk,
                                                void *userCtx) {
  RequestId requestId(nextRequestId_.fetch_add(1, std::memory_order_relaxed));
  return TruncateChunkOp(requestId, chainId, chunkId, chunkLen, chunkSize, onlyExtendChunk, userCtx);
}

ListChunksOp StorageClient::createListChunksOp(ChainId chainId,
                                               ChunkId chunkIdBegin,
                                               ChunkId chunkIdEnd,
                                               uint32_t maxNumChunkIdsToProcess,
                                               void *userCtx) {
  return ListChunksOp(chainId, {chunkIdBegin, chunkIdEnd, maxNumChunkIdsToProcess}, userCtx);
}

ListChunksOp StorageClient::createListCRChunksByTimestampOp(ChainId chainId,
                                                            TimestampRange range,
                                                            uint32_t maxNumChunkIdsToProcess,
                                                            void *userCtx) {
  return ListChunksOp(chainId, range, maxNumChunkIdsToProcess, userCtx);
}

CopyIO StorageClient::createCopyIO(ChainId chainId,
                                   ChunkId chunkId,
                                   uint32_t chunkSize,
                                   std::vector<SourceChunk> sourceChunks,
                                   void *userCtx) {
  RequestId requestId(nextRequestId_.fetch_add(1, std::memory_order_relaxed));
  return CopyIO(requestId, chainId, chunkId, chunkSize, std::move(sourceChunks), userCtx);
}

Result<IOBuffer> StorageClient::registerIOBuffer(uint8_t *buf, size_t len) {
  monitor::ScopedLatencyWriter latencyWriter(iobuf_reg_latency);
  iobuf_reg_size.addSample(len);

  auto rdmabuf = hf3fs::net::RDMABuf::createFromUserBuffer(buf, len);

  if (rdmabuf.valid()) {
    iobuf_reg_success_ops.addSample(1);
    return IOBuffer{rdmabuf};
  } else {
    iobuf_reg_failed_ops.addSample(1);
    return makeError(StorageClientCode::kMemoryError);
  }
}

}  // namespace hf3fs::storage::client
