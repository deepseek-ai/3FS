#pragma once

#include <folly/io/async/EventBase.h>

#include "client/meta/MetaClient.h"
#include "client/mgmtd/IMgmtdClientForAdmin.h"
#include "client/storage/StorageClient.h"
#include "common/net/ib/RDMABuf.h"
#include "common/utils/BackgroundRunner.h"
#include "common/utils/RobinHood.h"
#include "ec_worker/background/EcTask.h"
#include "ec_worker/service/EcWorkerConfig.h"
#include "fbs/migration/SerdeService.h"

namespace hf3fs::ec_worker::server {

class EcExecutor : public folly::MoveOnly {
 public:
  EcExecutor(const EcConvertConfig &config, const flat::UserInfo &userInfo);

  CoTryTask<Void> submit(EcWorkerOperatorImpl *impl, std::shared_ptr<JobInfo> jobInfo);
  Result<Void> join();
  // Reject new submissions and cancel all in-flight tasks, without waiting for them.
  void requestStop();
  Result<Void> terminate();

 private:
  const EcConvertConfig &cfg_;
  flat::UserInfo userInfo_;
  folly::CPUThreadPoolExecutor cpuExecutor_;
  folly::Synchronized<robin_hood::unordered_map<JobInfo::JobId, std::unique_ptr<EcTask>>> working_;
  std::shared_ptr<net::RDMABufPool> rdmabufPool_;
  CancellationSource stopSource_;
};

}  // namespace hf3fs::ec_worker::server