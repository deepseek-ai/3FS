#include <folly/experimental/coro/BlockingWait.h>

#include "common/net/Client.h"
#include "common/net/Server.h"
#include "common/net/ib/IBDevice.h"
#include "common/serde/Echo.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Result.h"

namespace hf3fs {
namespace {

class Config : public ConfigBase<Config> {
  CONFIG_ITEM(value, std::string{"hello"});
  CONFIG_ITEM(addr, net::Address{});
  CONFIG_ITEM(is_server, false);
  CONFIG_OBJ(client, net::Client::Config);
  CONFIG_OBJ(server, net::Server::Config);
  CONFIG_OBJ(ib, net::IBDevice::Config);
} config;

Result<Void> run(int argc, char *argv[]) {
  RETURN_AND_LOG_ON_ERROR(config.init(&argc, &argv));
  RETURN_AND_LOG_ON_ERROR(net::IBManager::start(config.ib()));

  if (config.is_server()) {
    net::Server server{config.server()};
    RETURN_AND_LOG_ON_ERROR(server.setup());
    RETURN_AND_LOG_ON_ERROR(server.start());
    while (true) {
      std::this_thread::sleep_for(1_s);
    }
  }

  net::Client client(config.client());
  RETURN_AND_LOG_ON_ERROR(client.start());

  auto ctx = client.serdeCtx(config.addr());

  serde::echo::Message req{config.value()};
  auto rsp = folly::coro::blockingWait(serde::echo::Service<>::echo(ctx, req));
  RETURN_AND_LOG_ON_ERROR(rsp);

  XLOGF(INFO, "rsp is {}", rsp);
  return Void{};
}

}  // namespace
}  // namespace hf3fs

int main(int argc, char *argv[]) {
  auto result = hf3fs::run(argc, argv);
  XLOGF_IF(ERR, !result, "Error: {}", result.error());
  return 0;
}
