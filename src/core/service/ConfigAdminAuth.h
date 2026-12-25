#pragma once

#include <functional>
#include <memory>
#include <variant>

#include "common/app/NodeId.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Semaphore.h"
#include "core/service/RegisteredPeer.h"
#include "fbs/core/user/User.h"

namespace hf3fs::serde {
class CallContext;
}

namespace hf3fs::core {

struct HotUpdateConfigReq;
struct ShutdownReq;

class ConfigAdminAuth {
 public:
  using Identity = std::variant<flat::NodeId, flat::Uid>;
  using Validator = std::function<CoTryTask<Identity>(uint32_t peerIP, const flat::UserInfo &, Duration)>;

  explicit ConfigAdminAuth(Validator validate)
      : validate_(std::move(validate)) {}

  CoTryTask<void> authorize(const HotUpdateConfigReq &req, serde::CallContext &ctx);
  CoTryTask<void> authorize(const ShutdownReq &req, serde::CallContext &ctx);

 private:
  // runs the validator and returns a description of the caller for the audit log
  CoTryTask<std::string> authenticate(const flat::UserInfo &userInfo, serde::CallContext &ctx);

  Validator validate_;
  Semaphore slots_{16};
};

template <typename Client>
CoTryTask<ConfigAdminAuth::Identity> validateConfigAdmin(std::shared_ptr<Client> client,
                                                         uint32_t peerIP,
                                                         const flat::UserInfo &user,
                                                         Duration budget) {
  if (peerIP && client) {
    auto routing = client->getRoutingInfo();
    if (routing && routing->raw()) {
      if (auto nodeId = findRegisteredServicePeer(peerIP, *routing->raw()))
        co_return ConfigAdminAuth::Identity(*nodeId);
    }
  }
  if (user.token.empty()) {
    co_return makeError(StatusCode::kAuthenticationFail, "Hot config updates require an administrator token");
  }
  if (!client) co_return makeError(RPCCode::kConnectFailed, "Mgmtd client unavailable for config authentication");
  auto result = co_await client->validateStorageAdmin(user, budget);
  CO_RETURN_ON_ERROR(result);
  co_return ConfigAdminAuth::Identity(result->uid);
}

template <typename Client>
ConfigAdminAuth::Validator configAdminValidator(std::shared_ptr<Client> client) {
  return [client = std::move(client)](uint32_t peerIP, const flat::UserInfo &user, Duration budget) {
    return validateConfigAdmin(client, peerIP, user, budget);
  };
}

}  // namespace hf3fs::core
