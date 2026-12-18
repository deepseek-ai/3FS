#include "common/serde/CallContext.h"

#include "common/monitor/Recorder.h"
#include "common/serde/ClientContext.h"

namespace hf3fs::serde {
namespace {

monitor::CountRecorder deserilizeFails{"common.rpc.deserilize.fails"};
// Requests refused because the client-side timeout elapsed before the method was invoked.
monitor::CountRecorder expiredCount{"common.rpc.expired"};
monitor::OperationRecorder applyRDMATransmission{"common.apply_rdma_transmission"};
monitor::CountRecorder applyRDMATransmissionTimeout{"common.apply_rdma_transmission.timeout"};

}  // namespace

CoTask<void> CallContext::RDMATransmission::applyTransmission(Duration timeout) {
  auto recordGuard = applyRDMATransmission.record();
  net::UserRequestOptions options{timeout};
  net::RDMATransmissionReq req{ctx_.packet().uuid, batch_.totalBytes()};
  serde::ClientContext clientCtx(ctx_.transport());
  auto applyResult = co_await net::RDMAControl<>::apply(clientCtx, req, &options);
  if (UNLIKELY(!applyResult)) {
    XLOGF(DBG, "apply transmission error: {}", applyResult.error());
    applyRDMATransmissionTimeout.addSample(1);
  }
  recordGuard.succ();
}

void CallContext::onDeserializeFailed() {
  packet_.payload = std::string_view{};
  XLOGF(ERR, "deserialize request failed: {}, peer: {}", packet_, peer());
  deserilizeFails.addSample(1);
  onError(makeError(RPCCode::kVerifyRequestFailed));
}

void CallContext::onExpired() {
  expiredCount.addSample(1);
  auto msg = fmt::format("Request {}:{} expired before processing: elapsed {} >= timeout {}, peer: {}",
                         packet_.serviceId,
                         packet_.methodId,
                         elapsedSinceReceived(),
                         Duration(std::chrono::microseconds(packet_.timestamp->timeout)),
                         peer());
  // Rate-limited: when a server is overloaded this fires for a large fraction of incoming
  // requests and logging becomes a hot path.
  XLOGF_EVERY_MS(WARN, 1000, "{}", msg);
  onError(makeError(RPCCode::kRequestExpired, std::move(msg)));
}

}  // namespace hf3fs::serde
