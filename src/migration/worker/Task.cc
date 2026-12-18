#include "Task.h"

#include <boost/core/ignore_unused.hpp>

namespace hf3fs::migration {

Task::Task(meta::client::MetaClient &metaClient,
           storage::client::StorageClient &storageClient,
           const std::shared_ptr<flat::RoutingInfo> &routingInfo,
           const flat::UserInfo &userInfo,
           JobStore &jobStore,
           FileStore &fileStore,
           JobInfo &job)
    : metaClient_(metaClient),
      storageClient_(storageClient),
      routingInfo_(routingInfo),
      userInfo_(userInfo),
      jobStore_(jobStore),
      fileStore_(fileStore),
      job_(job),
      future_(folly::SemiFuture<Result<Void>>::makeEmpty()) {}

Result<Void> Task::start(folly::Executor &executor) {
  future_ =
      co_withCancellation(cancel_.getToken(), run()).scheduleOn(folly::Executor::getKeepAliveToken(executor)).start();
  XLOGF(INFO, "Scheduled task {} of job: {}", fmt::ptr(this), job_);
  co_return Void{};
}

Result<Void> Task::join() {
  XLOGF(INFO, "Waiting task {} of job: {}", fmt::ptr(this), job_);
  if (future_.valid()) future_.wait();
  XLOGF(INFO, "Finished task {} of job: {}", fmt::ptr(this), job_);
  return Void{};
}

Result<Void> Task::terminate() {
  XLOGF(WARN, "Stopping task {} of job: {}", fmt::ptr(this), job_);
  cancel_.requestCancellation();
  if (future_.valid()) future_.wait();
  XLOGF(WARN, "Canceled task {} of job: {}", fmt::ptr(this), job_);
  return Void{};
}

CoTryTask<ChunkMetaMap> Task::listChunks(const meta::Inode &inode, meta::LayoutType layoutType) {
  auto file = inode.asFile();
  const auto &layout = layoutType == meta::LayoutType::PRIMARY ? file.layout : *file.secondaryLayout;
  std::set<flat::ChainId> chainIds;
  std::vector<storage::ChunkId> chunkIds;

  for (uint64_t offset = 0; offset < file.length; offset += layout.chunkSize) {
    auto chainId = file.getChainId(inode, offset, *routingInfo_, layoutType);
    auto chunkId = file.getChunkId(inode.id, offset, layoutType);
    CO_RETURN_AND_LOG_ON_ERROR(chainId);
    CO_RETURN_AND_LOG_ON_ERROR(chunkId);
    chainIds.insert(*chainId);
    chunkIds.push_back(storage::ChunkId(chunkId->pack()));
  }

  const auto chunkRange = meta::ChunkId::range(inode.id, layout.version, 0);
  CO_RETURN_AND_LOG_ON_ERROR(chunkRange);
  const storage::ChunkId chunkIdBegin(chunkRange->first.pack());
  const storage::ChunkId chunkIdEnd(chunkRange->second.pack());
  std::vector<storage::client::ListChunksOp> listChunksOps;
  listChunksOps.reserve(chainIds.size());

  for (auto chainId : chainIds) {
    listChunksOps.push_back(storageClient_.createListChunksOp(chainId, chunkIdBegin, chunkIdEnd, chunkIds.size()));
  }

  auto listChunksRes = co_await storageClient_.listChunks(listChunksOps, userInfo_);
  CO_RETURN_AND_LOG_ON_ERROR(listChunksRes);

  // build a map of source chunks
  ChunkMetaMap chunkMetaMap;

  for (const auto &op : listChunksOps) {
    CO_RETURN_AND_LOG_ON_ERROR(op.result.statusCode);
    for (const auto &chunkMeta : op.result.chunkMetaVec) {
      chunkMetaMap[chunkMeta.chunkId] = chunkMeta;
    }
  }

  co_return chunkMetaMap;
}

storage::ChecksumInfo Task::computeChecksum(const ChunkMetaMap &chunks) {
  storage::ChecksumInfo checksum;
  size_t chunkIdx = 1;
  for (const auto &[id, meta] : chunks) {
    XLOGF(DBG5,
          "Chunk #{}/{} {}: version {}/{} {}, {:L} bytes, checksum {}",
          chunkIdx++,
          chunks.size(),
          id,
          meta.updateVer,
          meta.commitVer,
          meta.chunkState,
          meta.length,
          meta.checksum);
    checksum.combine(meta.checksum, meta.length);
  }
  return checksum;
}

}  // namespace hf3fs::migration
