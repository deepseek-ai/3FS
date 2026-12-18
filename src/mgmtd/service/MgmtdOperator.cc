#include "MgmtdOperator.h"

#include <folly/experimental/coro/BlockingWait.h>

#include "core/utils/runOp.h"
#include "mgmtd/ops/Include.h"

// Per-RPC "start execution"/"succeeded" traces are logged at DEBUG to avoid
// flooding the mgmtd log (GetRoutingInfo alone dominates the log volume).
// Failures are still logged at ERROR via CO_INVOKE_OP (XLOG_OP_ERR).
#define DEFINE_SERDE_SERVICE_METHOD_FULL(svc, method, Method, Id, Req, Rsp)  \
  CoTryTask<Rsp> svc##Operator::method(Req req, const net::PeerInfo &peer) { \
    Method##Operation op(std::move(req));                                    \
    CO_INVOKE_OP_DBG(op, peer.str, state_);                                  \
  }

namespace hf3fs::mgmtd {

MgmtdOperator::MgmtdOperator(std::shared_ptr<core::ServerEnv> env,
                             const MgmtdConfig &config,
                             SerdeCtxCreator ctxCreator)
    : state_(env, config),
      backgroundRunner_(state_, std::move(ctxCreator)) {}

void MgmtdOperator::start() { backgroundRunner_.start(); }

CoTask<void> MgmtdOperator::stop() { co_await backgroundRunner_.stop(); }

MgmtdOperator::~MgmtdOperator() { folly::coro::blockingWait(stop()); }

CoTryTask<core::ConfigAdminAuth::Identity> MgmtdOperator::authorizeConfigUpdate(uint32_t peerIP,
                                                                                const flat::UserInfo &user,
                                                                                Duration budget) {
  return mgmtd::authorizeConfigUpdate(state_, peerIP, user, budget);
}

#include "fbs/mgmtd/MgmtdServiceDef.h"
}  // namespace hf3fs::mgmtd
