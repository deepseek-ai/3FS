#pragma once

#include <folly/executors/CPUThreadPoolExecutor.h>

#include "client/meta/MetaClient.h"
#include "client/mgmtd/IMgmtdClientForAdmin.h"
#include "client/storage/StorageClient.h"
#include "fbs/migration/SerdeService.h"
#include "migration/store/FileStore.h"
#include "migration/store/JobStore.h"

namespace hf3fs::migration {

using ChunkMetaMap = std::map<storage::ChunkId, storage::ChunkMeta>;

class Task : public folly::MoveOnly {
 public:
  Task(meta::client::MetaClient &metaClient,
       storage::client::StorageClient &storageClient,
       const std::shared_ptr<flat::RoutingInfo> &routingInfo,
       const flat::UserInfo &userInfo,
       JobStore &jobStore,
       FileStore &fileStore,
       JobInfo &job);

  virtual ~Task() = default;

  virtual CoTryTask<Void> run() = 0;

  virtual Result<Void> start(folly::Executor &executor);

  virtual Result<Void> join();

  virtual Result<Void> terminate();

  bool isReady() const { return future_.isReady(); }

  const JobInfo &job() { return job_; }

  CoTryTask<ChunkMetaMap> listChunks(const meta::Inode &inode, meta::LayoutType layoutType = meta::LayoutType::PRIMARY);

  storage::ChecksumInfo computeChecksum(const ChunkMetaMap &chunks);

 protected:
  meta::client::MetaClient &metaClient_;
  storage::client::StorageClient &storageClient_;
  std::shared_ptr<flat::RoutingInfo> routingInfo_;
  const flat::UserInfo userInfo_;
  JobStore &jobStore_;
  FileStore &fileStore_;
  JobInfo &job_;
  CancellationSource cancel_;
  folly::SemiFuture<Result<Void>> future_;
};

}  // namespace hf3fs::migration
