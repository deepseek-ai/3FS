#pragma once

#include <folly/Synchronized.h>

#include "common/net/PeerInfo.h"
#include "ec_worker/service/EcWorkerConfig.h"
#include "fbs/ec_worker/SerdeService.h"

namespace hf3fs::ec_worker::server {
class EcWorkerServer;
struct EcWorkerOperatorImpl;
class EcWorkerOperator {
 public:
  EcWorkerOperator(EcWorkerServer &server, const EcWorkerConfig &config);
  ~EcWorkerOperator();

#define DEFINE_SERDE_SERVICE_METHOD_FULL(Service, method, Method, Id, Req, Rsp) \
  auto method(const Req &req, const net::PeerInfo &peer) -> CoTryTask<Rsp>;

#include "ec_worker/protocol/EcWorkerServiceDef.h"

#undef DEFINE_SERDE_SERVICE_METHOD_FULL

  CoTask<void> stop();

 private:
  std::unique_ptr<EcWorkerOperatorImpl> impl_;
};
}  // namespace hf3fs::ec_worker::server