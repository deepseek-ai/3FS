#pragma once

#include "CommonMgmtdClient.h"
#include "IMgmtdClientForServer.h"

namespace hf3fs::client {
class MgmtdClientForServer : public CommonMgmtdClient<IMgmtdClientForServer> {
 public:
  struct Config : MgmtdClient::Config {
    Config() {
      set_enable_auto_refresh(true);
      set_enable_auto_heartbeat(true);
      set_enable_auto_extend_client_session(false);
      set_longest_heartbeat_free_interval(30_s);
    }
  };

  explicit MgmtdClientForServer(std::shared_ptr<MgmtdClient> client)
      : CommonMgmtdClient(std::move(client)) {}

  MgmtdClientForServer(String clusterId,
                       std::unique_ptr<MgmtdClient::MgmtdStubFactory> stubFactory,
                       const Config &config)
      : CommonMgmtdClient(std::make_shared<MgmtdClient>(std::move(clusterId), std::move(stubFactory), config)) {}

  CoTryTask<mgmtd::HeartbeatRsp> heartbeat() final { return client_->heartbeat(); }

  Result<Void> triggerHeartbeat() final { return client_->triggerHeartbeat(); }

  Result<Void> triggerRoutingInfoRefresh(std::string_view reason) final {
    return client_->triggerRoutingInfoRefresh(reason);
  }

  void setAppInfoForHeartbeat(flat::AppInfo info) final { client_->setAppInfoForHeartbeat(std::move(info)); }

  void setConfigListener(ConfigListener listener) final { client_->setServerConfigListener(std::move(listener)); }

  void setConfigStatusGetter(ConfigStatusGetter getter) final {
    client_->setServerConfigStatusGetter(std::move(getter));
  }

  void setHeartbeatFailureCallback(HeartbeatFailureCallback callback) final {
    client_->setHeartbeatFailureCallback(std::move(callback));
  }

  void updateHeartbeatPayload(HeartbeatPayload payload) final { client_->updateHeartbeatPayload(std::move(payload)); }

  CoTryTask<mgmtd::ValidateStorageAdminRsp> validateStorageAdmin(const flat::UserInfo &userInfo,
                                                                 Duration timeout) final {
    return client_->validateStorageAdmin(userInfo, timeout);
  }
};
}  // namespace hf3fs::client
