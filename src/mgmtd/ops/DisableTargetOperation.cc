#include "DisableTargetOperation.h"

#include "common/utils/StringUtils.h"
#include "fbs/mgmtd/NodeConversion.h"
#include "mgmtd/service/helpers.h"

namespace hf3fs::mgmtd {

CoTryTask<DisableTargetRsp> DisableTargetOperation::handle(MgmtdState &state) {
  CO_RETURN_ON_ERROR(state.validateClusterId(*this, req.clusterId));
  CO_RETURN_ON_ERROR(co_await state.validateAdmin(*this, req.user));

  auto targetId = req.targetId;
  auto timestamp = req.timestamp;
  if (timestamp == UtcTime{}) {
    timestamp = UtcTime::now();
  }

  auto handler = [&]() -> CoTryTask<DisableTargetRsp> {
    auto writerLock = co_await state.coScopedLock<"DisableTarget">();

    // Only update the in-memory target info; no version bump here.
    // MgmtdTargetInfoPersister persists it (disabledTimestamp !=
    // disabledPersistTimestamp) and MgmtdRoutingInfoVersionUpdater then does
    // the paired stored+memory version bump. The client waits for
    // disabledPersistTimestamp to catch up with its timestamp.
    Result<bool> result = makeError(StatusCode::kUnknown);
    state.rcuUpdateData([&](MgmtdData &data) { result = data.routingInfo.disableTarget(targetId, timestamp); });
    CO_RETURN_AND_LOG_ON_ERROR(result);
    XLOG_OP_INFO(*this, "{} disabled, timestamp {}", targetId, timestamp);

    co_return DisableTargetRsp{};
  };
  co_return co_await doAsPrimary(state, std::move(handler));
}
}  // namespace hf3fs::mgmtd
