#include "GetRoutingInfoOperation.h"

#include "common/monitor/Recorder.h"
#include "mgmtd/service/MgmtdState.h"
#include "mgmtd/service/helpers.h"

namespace hf3fs::mgmtd {
namespace {
// Distribution of the routing info versions held by requesting clients, sampled by the mgmtd that
// answers the request: the primary, or a follower for the requests it answers itself (one it refuses
// comes back to the primary). Version 0 (first fetch or forced refresh) carries no version
// information and is skipped.
void recordRequestVersion(flat::RoutingInfoVersion version) {
  static monitor::DistributionRecorder requestVersionDist("MgmtdService.GetRoutingInfoRequestVersion");
  if (version.toUnderType() != 0) requestVersionDist.addSample(static_cast<double>(version.toUnderType()));
}

// The answer of the primary to a requester holding `version`. `fromClient` is false for the round of a
// follower's RoutingInfoRelay, whose version is not one a client holds.
CoTryTask<GetRoutingInfoRsp> answerAsPrimary(MgmtdState &state,
                                             core::ServiceOperation &op,
                                             flat::RoutingInfoVersion version,
                                             bool fromClient) {
  // Acquire shared lock only for version check and cache lookup;
  // release it before the expensive deep copy into the response.
  std::shared_ptr<const flat::RoutingInfo> cachedInfo;
  {
    auto dataPtr = state.loadData();
    CO_RETURN_ON_ERROR(dataPtr->checkRoutingInfoVersion(op, version));
    if (fromClient) recordRequestVersion(version);
    cachedInfo = dataPtr->getRoutingInfo(version, state.config_, state.routingInfoCaches_, &state.hotData_);
  }
  // Lock released — cachedInfo is an immutable snapshot held by shared_ptr,
  // safe to deep-copy outside the lock.
  if (cachedInfo) {
    XLOG_OP_DBG(op, "return {}", cachedInfo->routingInfoVersion);
    co_return GetRoutingInfoRsp::create(std::const_pointer_cast<flat::RoutingInfo>(cachedInfo));
  } else {
    XLOG_OP_DBG(op, "return nullopt");
    co_return GetRoutingInfoRsp::create(nullptr);
  }
}
}  // namespace

CoTryTask<GetRoutingInfoRsp> GetRoutingInfoOperation::handle(MgmtdState &state) {
  CO_RETURN_ON_ERROR(state.validateClusterId(*this, req.clusterId));

  auto handler = [&]() -> CoTryTask<GetRoutingInfoRsp> {
    co_return co_await answerAsPrimary(state, *this, req.routingInfoVersion, /* fromClient = */ true);
  };

  // A follower answers only while that is enabled, and only requests that allow it and carry a
  // version: version 0 is a force refresh, whose bound on the age of the hot fields only the primary
  // can keep. Everything else is answered by the primary only, as before.
  if (state.config_.routing_info_relay_upstream_timeout() == 0_s || !req.allowFollower || req.routingInfoVersion == 0) {
    co_return co_await doAsPrimary(state, std::move(handler));
  }

  auto primary = co_await ensureSelfIsPrimary(state);
  if (primary.hasValue()) co_return co_await handler();
  // Not the primary: answer from the snapshot the primary confirmed after this request arrived, the
  // way the primary would. Without one, or when the requester is ahead of it, send the requester to
  // the primary.
  auto confirmed = co_await state.routingInfoRelay_.confirm(state);
  if (!confirmed || req.routingInfoVersion > confirmed->routingInfoVersion) {
    RoutingInfoRelay::recordAnswer(confirmed ? "hint_ahead" : "round_failed");
    CO_RETURN_ERROR(primary);
  }
  recordRequestVersion(req.routingInfoVersion);
  if (req.routingInfoVersion == confirmed->routingInfoVersion) {
    RoutingInfoRelay::recordAnswer("null");
    co_return GetRoutingInfoRsp::create(nullptr);
  }
  RoutingInfoRelay::recordAnswer("snapshot");
  co_return GetRoutingInfoRsp::create(std::move(confirmed));
}

CoTryTask<GetRoutingInfoRsp> GetRoutingInfoForRelayOperation::handle(MgmtdState &state) {
  CO_RETURN_ON_ERROR(state.validateClusterId(*this, req.clusterId));

  auto handler = [&]() -> CoTryTask<GetRoutingInfoRsp> {
    co_return co_await answerAsPrimary(state, *this, req.routingInfoVersion, /* fromClient = */ false);
  };
  co_return co_await doAsPrimary(state, std::move(handler));
}
}  // namespace hf3fs::mgmtd
