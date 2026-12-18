#pragma once

#include <folly/executors/CPUThreadPoolExecutor.h>

#include "client/meta/MetaClient.h"
#include "client/mgmtd/IMgmtdClientForAdmin.h"
#include "client/storage/StorageClient.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/net/ib/RDMABuf.h"
#include "erasure_coding/IErasureCode.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/migration/SerdeService.h"
#include "fbs/storage/Common.h"

namespace hf3fs::ec_worker::server {

struct EcWorkerOperatorImpl;

struct JobInfo {
  using JobId = std::pair<flat::ChainId, storage::ChunkId>;

  flat::ChainId chainId;
  storage::ChunkId chunkId;
  flat::ChainTableId ecTableId;
  flat::ChainTableVersion ecTableVersion;
  uint32_t ecChainStart;
  hf3fs::UtcTime timestamp;
  erasure_coding::EncodingArgs encodingArgs;
  bool success{false};

  JobId getId() { return std::make_pair(chainId, chunkId); }
};

class EcTask : public folly::MoveOnly {
 public:
  EcTask(EcWorkerOperatorImpl *impl,
         net::RDMABufPool *rdmabufPool,
         flat::UserInfo userInfo,
         JobInfo job,
         erasure_coding::EncodingArgs args);
  CoTryTask<Void> run();
  Result<Void> start(folly::Executor &executor, CancellationToken stopToken);
  Result<Void> join();
  void setCompletionCallback(std::function<void(bool)> cb);

 protected:
  EcWorkerOperatorImpl *impl_;
  net::RDMABufPool *rdmabufPool_;
  flat::UserInfo userInfo_;
  folly::SemiFuture<Result<Void>> future_;
  JobInfo job_;
  std::function<void(bool)> completionCallback_;
  erasure_coding::EncodingArgs args_;
};

}  // namespace hf3fs::ec_worker::server