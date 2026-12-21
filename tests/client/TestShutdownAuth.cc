#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>

#include "common/app/ApplicationBase.h"
#include "common/serde/Services.h"
#include "common/utils/ConfigBase.h"
#include "core/new_service/NewCoreService.h"
#include "core/service/CoreService.h"
#include "fbs/core/service/Rpc.h"

namespace hf3fs::test {
namespace {

// A validator that refuses everybody: a shutdown request must never get past it.
// graceful = false makes an unprotected handler SIGKILL this process.
core::ConfigAdminAuth::Validator denyAll() {
  return [](uint32_t, const flat::UserInfo &, Duration) -> CoTryTask<core::ConfigAdminAuth::Identity> {
    co_return makeError(MetaCode::kNoPermission);
  };
}

// NewCoreService only needs an application that has a config.
struct FakeConfig : public ConfigBase<FakeConfig> {};

class FakeApp : public ApplicationBase {
 public:
  Result<Void> parseFlags(int *, char ***) override { return Void{}; }
  Result<Void> initApplication() override { return Void{}; }
  config::IConfig *getConfig() override { return &config_; }

 private:
  void stop() override {}
  FakeConfig config_;
};

template <typename Service>
void expectRefused(Service &service) {
  serde::Services services;
  ASSERT_FALSE(services.addService(std::make_shared<core::CoreService>(denyAll()), false).hasError());
  serde::MessagePacket<> packet;
  packet.serviceId = core::CoreServiceBase<>::kServiceID;
  serde::CallContext ctx(packet, nullptr, services.getServiceById(core::CoreServiceBase<>::kServiceID, false));
  core::ShutdownReq req;
  req.graceful = false;
  auto result = folly::coro::blockingWait(service.shutdown(ctx, req));
  ASSERT_TRUE(result.hasError());
  EXPECT_EQ(result.error().code(), MetaCode::kNoPermission);
}

TEST(TestShutdownAuth, CoreService) {
  core::CoreService service(denyAll());
  expectRefused(service);
}

TEST(TestShutdownAuth, NewCoreService) {
  FakeApp app;
  core::NewCoreService service(&app, denyAll());
  expectRefused(service);
}

}  // namespace
}  // namespace hf3fs::test
