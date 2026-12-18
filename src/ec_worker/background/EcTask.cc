#include "EcTask.h"

#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientInMem.h"
#include "client/storage/blob/ErasureCode.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "ec_worker/service/EcWorkerOperatorImpl.h"

namespace hf3fs::ec_worker::server {

EcTask::EcTask(EcWorkerOperatorImpl *impl,
               net::RDMABufPool *rdmabufPool,
               flat::UserInfo userInfo,
               JobInfo job,
               erasure_coding::EncodingArgs args)
    : impl_(impl),
      rdmabufPool_(rdmabufPool),
      userInfo_(userInfo),
      future_(folly::SemiFuture<Result<Void>>::makeEmpty()),
      job_(job),
      args_(args) {}

CoTryTask<Void> EcTask::run() {
  bool success = false;
  SCOPE_EXIT {
    if (completionCallback_) {
      completionCallback_(success);
    }
  };
  auto storageClient =
      reinterpret_cast<storage::client::blob::StorageClientBlobImpl *>(impl_->getStorageClient().get());
  auto rdmabuf = co_await rdmabufPool_->allocate();
  auto readBuffer = storage::client::IOBuffer{rdmabuf};
  impl_->appendTraceLog(EcWorkerEventTrace{
      .nodeId = impl_->getNodeId(),
      .eventType = EventType::Encode,
      .chainId = job_.chainId,
      .blobId = job_.chunkId,
  });
  auto encodeIo = storageClient->createEncodeIO(job_.chainId,
                                                job_.chunkId,
                                                readBuffer.data(),
                                                readBuffer.size(),
                                                &readBuffer,
                                                args_,
                                                job_.ecTableId,
                                                job_.ecTableVersion,
                                                job_.ecChainStart);
  std::span<storage::client::blob::EncodeIO> encodeReq(&encodeIo, 1);
  auto res = co_await storageClient->batchEncode(encodeReq, userInfo_);
  CO_RETURN_AND_LOG_ON_ERROR(res);
  if (encodeIo.failure()) {
    XLOGF(ERR, "Chunk {} from chain {} encode failed {}", job_.chunkId, job_.chainId, encodeIo.status());
    success = false;
    co_return makeError(encodeIo.status());
  }
  success = true;
  co_return Void{};
}

Result<Void> EcTask::start(folly::Executor &executor, CancellationToken stopToken) {
  future_ =
      co_withCancellation(std::move(stopToken), run()).scheduleOn(folly::Executor::getKeepAliveToken(executor)).start();
  // XLOGF(INFO, "Scheduled task {} of job: {}", fmt::ptr(this), job_);
  return Void{};
}

Result<Void> EcTask::join() {
  // XLOGF(INFO, "Waiting task {} of job: {}", fmt::ptr(this), job_);
  if (future_.valid()) future_.wait();
  // XLOGF(INFO, "Finished task {} of job: {}", fmt::ptr(this), job_);
  return Void{};
}

void EcTask::setCompletionCallback(std::function<void(bool)> cb) { completionCallback_ = std::move(cb); }

}  // namespace hf3fs::ec_worker::server