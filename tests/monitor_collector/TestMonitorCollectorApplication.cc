#include <cstdlib>
#include <folly/experimental/coro/BlockingWait.h>
#include <unistd.h>

#include "common/app/OnePhaseApplication.h"
#include "common/net/Client.h"
#include "fbs/monitor_collector/MonitorCollectorService.h"
#include "monitor_collector/service/MonitorCollectorServer.h"
#include "tests/GtestHelpers.h"

DECLARE_bool(in_unittest_env);

namespace hf3fs::monitor {
namespace {

void checkTcpOnlyStartup() {
  alarm(15);
  FLAGS_cfg.clear();
  FLAGS_app_cfg.clear();
  FLAGS_dump_cfg = false;
  FLAGS_dump_default_cfg = false;
  FLAGS_dump_default_app_cfg = false;
  FLAGS_in_unittest_env = false;

  ASSERT_FALSE(net::IBManager::initialized());
  using Application = OnePhaseApplication<MonitorCollectorServer>;
  Application::AppConfig appConfig;
  Application::Config config;
  // Any accidental IB initialization must fail, even on a machine with RDMA devices.
  config.common().ib_devices().set_device_filter({"monitor-collector-no-such-device"});
  config.common().ib_devices().set_allow_no_usable_devices(false);
  config.common().monitor().set_reporters_length(0);

  auto category = logging::LogConfig::makeRootCategoryConfig();
  category.set_handlers({"normal"});
  auto handler = logging::LogConfig::makeNormalHandlerConfig();
  handler.set_writer_type(logging::LogHandlerConfig::WriterType::STREAM);
  handler.set_stream_type(logging::LogHandlerConfig::StreamType::STDERR);
  handler.set_async(false);
  config.common().log().set_categories({category});
  config.common().log().set_handlers({handler});

  auto &group = config.server().base().groups(0);
  ASSERT_EQ(group.network_type(), net::Address::TCP);
  // LOCAL selects loopback, but still serves binary RPC over a TCP socket.
  group.set_network_type(net::Address::LOCAL);
  group.listener().set_filter_list({"lo"});
  group.listener().set_listen_port(0);
  config.server().monitor_collector().reporter().set_type("log");
  config.server().monitor_collector().set_conn_threads(1);
  config.server().monitor_collector().set_batch_rows(1);

  Application app(appConfig, config);
  app.setOnlyUseTcp();
  ASSERT_OK(app.initApplication());
  ASSERT_FALSE(net::IBManager::initialized());
  ASSERT_EQ(app.info()->serviceGroups.size(), 1);
  ASSERT_FALSE(app.info()->serviceGroups.front().endpoints.empty());
  const auto address = app.info()->serviceGroups.front().endpoints.front();
  ASSERT_EQ(address.type, net::Address::TCP);

  net::Client::Config clientConfig;
  net::Client client(clientConfig);
  ASSERT_OK(client.start());
  auto ctx = client.serdeCtx(address);
  Sample sample;
  sample.name = "tcp_only_startup_probe";
  sample.timestamp = UtcClock::now();
  sample.value = int64_t{7};
  MonitorCollector<> stub;
  ASSERT_OK(folly::coro::blockingWait(stub.write(ctx, std::vector<Sample>{sample})));

  client.stopAndJoin();
  app.stop();
  ASSERT_FALSE(net::IBManager::initialized());
}

TEST(MonitorCollectorTcpDeathTest, StartsAndReportsWithoutInitializingRdma) {
  // Application startup changes process-wide logging, monitor and application state.
  ::testing::FLAGS_gtest_death_test_style = "threadsafe";
  ASSERT_EXIT(
      {
        checkTcpOnlyStartup();
        _exit(::testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      ::testing::ExitedWithCode(EXIT_SUCCESS),
      "tcp_only_startup_probe: 7");
}

TEST(MonitorCollectorTcpDeathTest, DumpDefaultCfgWorksWithoutCfgFlag) {
  ::testing::FLAGS_gtest_death_test_style = "threadsafe";
  ASSERT_EXIT(
      {
        FLAGS_cfg.clear();
        FLAGS_app_cfg.clear();
        FLAGS_dump_cfg = false;
        FLAGS_dump_default_cfg = true;
        FLAGS_dump_default_app_cfg = false;

        using Application = OnePhaseApplication<MonitorCollectorServer>;
        Application::AppConfig appConfig;
        Application::Config config;
        Application app(appConfig, config);
        app.setOnlyUseTcp();
        (void)app.initApplication();
        _exit(EXIT_FAILURE);
      },
      ::testing::ExitedWithCode(EXIT_SUCCESS),
      "");
}

}  // namespace
}  // namespace hf3fs::monitor
