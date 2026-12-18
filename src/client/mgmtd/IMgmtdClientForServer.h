#pragma once

#include <functional>

#include "ICommonMgmtdClient.h"
#include "common/utils/Duration.h"
#include "fbs/mgmtd/Rpc.h"

namespace hf3fs::client {
class IMgmtdClientForServer : public ICommonMgmtdClient {
 public:
  // manual calls
  virtual CoTryTask<mgmtd::HeartbeatRsp> heartbeat() = 0;

  virtual Result<Void> triggerHeartbeat() = 0;

  // must set before any manual or auto heartbeat
  virtual void setAppInfoForHeartbeat(flat::AppInfo info) = 0;

  // return whether this configuration change is succeeded
  using ConfigListener = std::function<hf3fs::Result<hf3fs::Void>(const String &, const String &)>;
  virtual void setConfigListener(ConfigListener listener) = 0;

  using ConfigStatusGetter = std::function<ConfigStatus()>;
  virtual void setConfigStatusGetter(ConfigStatusGetter getter) = 0;

  using HeartbeatPayload = flat::HeartbeatInfo::Payload;
  virtual void updateHeartbeatPayload(HeartbeatPayload payload) = 0;

  // Called synchronously before the client fail-stops after a prolonged period without a
  // successful heartbeat. The callback is invoked at most once until a heartbeat succeeds.
  // Keep new optional virtual methods at the end so existing method slots stay stable.
  using HeartbeatFailureCallback = std::function<void(Duration elapsed, Duration threshold)>;
  virtual void setHeartbeatFailureCallback(HeartbeatFailureCallback) {}

  virtual CoTryTask<mgmtd::ValidateStorageAdminRsp> validateStorageAdmin(const flat::UserInfo &, Duration) {
    co_return makeError(StatusCode::kNotImplemented, "Storage admin validation is not implemented");
  }

  // Schedule a conditional refresh and return immediately. Overlaps share the pending async refresh.
  virtual Result<Void> triggerRoutingInfoRefresh(std::string_view reason) = 0;
};
}  // namespace hf3fs::client
