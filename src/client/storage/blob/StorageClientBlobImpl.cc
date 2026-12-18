#include "client/storage/blob/StorageClientBlobImpl.h"

#include <folly/experimental/coro/BlockingWait.h>
#include <folly/logging/xlog.h>
#include <memory>

#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientTxn.h"
#include "client/storage/blob/DmaPoolAllocator.h"
#include "common/utils/Result.h"

namespace hf3fs::storage::client::blob {

#ifndef NDEBUG
bool ExecutionContextWrapper::injectDelay = false;
#endif

StorageClientBlobImpl::StorageClientBlobImpl(const ClientId &clientId,
                                             const Config &config,
                                             hf3fs::client::ICommonMgmtdClient &mgmtdClient)
    : StorageClient(clientId, config),
      allocator_(config.dma_pool()) {
  txnClient_ = std::make_unique<txn::StorageClientTxn>(clientId, config, mgmtdClient);
}

Result<Void> StorageClientBlobImpl::start(folly::Executor::KeepAlive<> executor) {
  XLOGF(INFO, "Starting blob client {}", clientId_);

#ifndef NDEBUG
  testExec_ = executor;
#endif

  RETURN_ON_ERROR(txnClient_->start(executor));
  folly::coro::blockingWait(allocator_.start(executor));

  // blob::atomic_concurrent_user_calls is statically zero-initialized; no per-method init needed.

  auto routingInfo = getCurrentRoutingInfo();
  updateCrEcMapping(routingInfo);
  bool addListenerOK = txnClient_->getMgmtdClient().addRoutingInfoListener(
      fmt::to_string(clientId_) + "updateCrEcMapping",
      [this](auto &&routingInfo) { updateCrEcMapping(routingInfo); });

  if (!addListenerOK) {
    XLOGF(CRITICAL, "Failed to add routing info listener with name {}", fmt::to_string(clientId_));
    return makeError(StorageClientCode::kRoutingError);
  }

  return Void{};
}

void StorageClientBlobImpl::stop() {
#ifndef NDEBUG
  testExec_ = {};
#endif

  if (txnClient_) {
    txnClient_->getMgmtdClient().removeRoutingInfoListener(fmt::to_string(clientId_) + "updateCrEcMapping");
    txnClient_->stop();
    txnClient_.reset();
  }
  folly::coro::blockingWait(allocator_.stop());
}

void StorageClientBlobImpl::updateCrEcMapping(std::shared_ptr<const hf3fs::client::RoutingInfo> routing) {
  auto mapping = crEcMapping_.load();
  if (!mapping || mapping->needUpdate(routing->raw())) {
    auto newMapping = CrEcMapping::create(routing->raw());
    if (newMapping) {
      crEcMapping_.store(std::move(*newMapping));
    } else {
      XLOGF(ERR, "failed to create ec cr mapping!");
      crEcMapping_.store({});
    }
  }
}

CoTryTask<std::unique_ptr<Allocation>> StorageClientBlobImpl::allocateDma(ExecutionContextWrapper &context,
                                                                          std::span<const uint32_t> sizes) {
  auto handle = allocator_.startAlloc(sizes, config_.dma_pool_alloc_timeout());
  CO_RETURN_ON_ERROR(handle);
  if (handle->ready()) {
    co_return std::make_unique<Allocation>(handle->take(), allocator_);
  }
  auto result = co_await context.wait(handle->wait());
  CO_RETURN_ON_ERROR(result);
  co_return std::make_unique<Allocation>(std::move(*result), allocator_);
}

CoTryTask<std::vector<Result<QueryChunkRsp>>> StorageClientBlobImpl::queryChunk(const QueryChunkReq &req) {
  co_return co_await txnClient_->queryChunk(req);
}

CoTryTask<ChunkMetaVector> StorageClientBlobImpl::getAllChunkMetadata(const ChainId &chainId,
                                                                      const TargetId &targetId,
                                                                      ChunkId begin,
                                                                      uint32_t batchSize,
                                                                      std::optional<ChunkId> *nextBegin) {
  return txnClient_->getAllChunkMetadata(chainId, targetId, std::move(begin), batchSize, nextBegin);
}

CoTryTask<SpaceInfoRsp> StorageClientBlobImpl::querySpaceInfo(NodeId nodeId) {
  co_return co_await txnClient_->querySpaceInfo(nodeId);
}

CoTryTask<CreateTargetRsp> StorageClientBlobImpl::createTarget(NodeId nodeId, const CreateTargetReq &req) {
  co_return co_await txnClient_->createTarget(nodeId, req);
}

CoTryTask<OfflineTargetRsp> StorageClientBlobImpl::offlineTarget(NodeId nodeId, const OfflineTargetReq &req) {
  co_return co_await txnClient_->offlineTarget(nodeId, req);
}

CoTryTask<RemoveTargetRsp> StorageClientBlobImpl::removeTarget(NodeId nodeId, const RemoveTargetReq &req) {
  co_return co_await txnClient_->removeTarget(nodeId, req);
}

CoTryTask<QueryTargetsRsp> StorageClientBlobImpl::queryTargets(NodeId nodeId, const QueryTargetsReq &req) {
  co_return co_await txnClient_->queryTargets(nodeId, req);
}

CoTryTask<EnableTargetRsp> StorageClientBlobImpl::enableTarget(NodeId nodeId, const EnableTargetReq &req) {
  co_return co_await txnClient_->enableTarget(nodeId, req);
}

}  // namespace hf3fs::storage::client::blob