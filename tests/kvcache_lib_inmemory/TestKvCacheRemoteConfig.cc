#include <algorithm>
#include <filesystem>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/ScopeExit.h>
#include <fstream>
#include <future>
#include <gtest/gtest.h>
#include <set>

#include "client/kvcache/lib/KvCacheLib.h"
#include "client/kvcache/lib/KvCacheLibConfig.h"
#include "client/mgmtd/MgmtdClientForClient.h"
#include "tests/GtestHelpers.h"
#include "tests/stubs/DummyMgmtdServiceStub.h"

namespace hf3fs::testing {
namespace {
using kvcache::lib::KvCacheLauncherConfig;
using kvcache::lib::KvCacheLibClient;
using kvcache::lib::KvCacheRuntimeConfig;
using kvcache::lib::RuntimeConfigType;
using kvcache::lib::RuntimeConfigUpdater;
using kvcache::lib::splitRuntimeConfig;

constexpr std::string_view kRuntimeConfig = R"(
[[kvcache.table_configs]]
name = 'test'
chains_per_tree = 4
cr_chain_table_id = 1
cr_chain_table_version = 1
)";

hf3fs::Result<hf3fs::Void> apply(KvCacheRuntimeConfig &config, std::string_view content, bool isHotUpdate) {
  return config.atomicallyUpdate(content, isHotUpdate);
}

class KvCacheRuntimeConfigTest : public ::testing::Test {
 protected:
  void SetUp() override { ASSERT_OK(apply(config_, kRuntimeConfig, /*isHotUpdate=*/false)); }

  KvCacheRuntimeConfig config_;
};

template <typename Config>
std::set<std::string> topLevelKeys() {
  std::set<std::string> keys;
  for (const auto &[key, _] : Config{}.toToml()) {
    keys.emplace(key.str());
  }
  return keys;
}

// Every top-level key of the create() config is a launcher or a runtime key of createFromMgmtd(), except the file
// polling interval. Only [client] and [mgmtd] are both: the launcher's build the bootstrap clients and are the base
// of the runtime's. Fails when a new key is added to neither side.
TEST(KvCacheLibConfigTest, LauncherAndRuntimeConfigsCoverLibConfig) {
  auto launcher = topLevelKeys<KvCacheLauncherConfig>();
  auto runtime = topLevelKeys<KvCacheRuntimeConfig>();
  std::set<std::string> both;
  std::set_intersection(launcher.begin(),
                        launcher.end(),
                        runtime.begin(),
                        runtime.end(),
                        std::inserter(both, both.end()));
  EXPECT_EQ(both, (std::set<std::string>{"client", "mgmtd"}));

  auto expected = launcher;
  expected.insert(runtime.begin(), runtime.end());
  expected.insert("check_config_interval");
  EXPECT_EQ(topLevelKeys<kvcache::lib::KvCacheLibConfig>(), expected);
}

TEST(KvCacheLauncherConfigTest, HoldsOnlyStartupSections) {
  KvCacheLauncherConfig config;
  ASSERT_OK(
      config.atomicallyUpdate(std::string_view("cluster_id = 'c'\n[mgmtd]\n[ib_devices]\n[client]\n[log]\n[monitor]\n"),
                              /*isHotUpdate=*/false));
  for (auto section :
       {"[kvcache]", "[storage]", "[numa_executor]", "bind_cpu_cores = true", "check_config_interval = '10s'"}) {
    SCOPED_TRACE(section);
    KvCacheLauncherConfig other;
    EXPECT_FALSE(other.atomicallyUpdate(std::string_view(section), /*isHotUpdate=*/false));
  }
}

TEST(KvCacheLauncherConfigTest, RequiresSessionRenewal) {
  for (auto mgmtd : {
           "[mgmtd]\nenable_auto_extend_client_session = false",
           "[mgmtd]\nauto_extend_client_session_interval = '0s'",
           "[mgmtd]\nenable_auto_heartbeat = true",
           "[mgmtd]\nlongest_heartbeat_free_interval = '1min'",
       }) {
    SCOPED_TRACE(mgmtd);
    KvCacheLauncherConfig launcher;
    EXPECT_FALSE(launcher.atomicallyUpdate(std::string_view(mgmtd), /*isHotUpdate=*/false));
    // A published version must not stop the renewals that deliver later versions either.
    KvCacheRuntimeConfig runtime;
    EXPECT_FALSE(runtime.atomicallyUpdate(std::string_view(mgmtd), /*isHotUpdate=*/false));
    EXPECT_FALSE(runtime.atomicallyUpdate(std::string_view(mgmtd), /*isHotUpdate=*/true));
  }
}

TEST(KvCacheLauncherConfigTest, CreateFromMgmtdRejectsInvalidLauncherFile) {
  auto path = std::filesystem::temp_directory_path() / fmt::format("kvcache-launcher-{}.toml", ::getpid());
  std::ofstream(path) << kRuntimeConfig;
  auto result = KvCacheLibClient::createFromMgmtd(path.string(), RuntimeConfigType::VECACHE, std::nullopt);
  std::filesystem::remove(path);
  EXPECT_FALSE(result);
}

TEST(KvCacheRuntimeConfigInitTest, InitialConfigSetsColdFields) {
  KvCacheRuntimeConfig config;
  EXPECT_FALSE(config.bind_cpu_cores());
  EXPECT_FALSE(kvcache::lib::KvCacheLibConfig{}.bind_cpu_cores());
  ASSERT_OK(
      apply(config,
            fmt::format("bind_cpu_cores = true\n{}[storage]\nwarmup_connections_on_startup = true\n", kRuntimeConfig),
            /*isHotUpdate=*/false));
  EXPECT_TRUE(config.bind_cpu_cores());
  EXPECT_TRUE(config.storage().warmup_connections_on_startup());
  EXPECT_EQ(config.kvcache().table_configs().size(), 1);

  // Republishing an unchanged cold field is fine; changing it requires a restart.
  ASSERT_OK(
      apply(config, "bind_cpu_cores = true\n[storage]\nwarmup_connections_on_startup = true", /*isHotUpdate=*/true));
  EXPECT_FALSE(apply(config, "bind_cpu_cores = false", /*isHotUpdate=*/true));
  EXPECT_FALSE(apply(config, "[storage]\nwarmup_connections_on_startup = false", /*isHotUpdate=*/true));
  EXPECT_TRUE(config.bind_cpu_cores());
  EXPECT_TRUE(config.storage().warmup_connections_on_startup());
}

TEST_F(KvCacheRuntimeConfigTest, UpdatesLiveConfigAndCallbacks) {
  auto *original = &config_.storage();
  auto *mgmtd = &config_.mgmtd();
  int callbacks = 0;
  auto guard = config_.storage().traffic_control().read().addCallbackGuard([&] { ++callbacks; });
  ASSERT_OK(apply(config_,
                  R"(
[client]
default_timeout = '3s'
[mgmtd]
auto_refresh_interval = '7s'
[kvcache]
enable_check_fast_path = false
[storage.traffic_control.read]
max_concurrent_requests = 17
)",
                  /*isHotUpdate=*/true));
  EXPECT_EQ(config_.client().default_timeout(), 3_s);
  EXPECT_EQ(config_.mgmtd().auto_refresh_interval(), 7_s);
  EXPECT_FALSE(config_.kvcache().enable_check_fast_path());
  EXPECT_EQ(config_.storage().traffic_control().read().max_concurrent_requests(), 17);
  EXPECT_EQ(&config_.storage(), original);
  EXPECT_EQ(&config_.mgmtd(), mgmtd);
  EXPECT_EQ(callbacks, 1);
}

TEST_F(KvCacheRuntimeConfigTest, RejectsInvalidUpdatesWithoutCallbacks) {
  auto before = config_.toString();
  int callbacks = 0;
  auto guard = config_.addCallbackGuard([&] { ++callbacks; });
  for (auto update : {
           "cluster_id = 'another-cluster'",
           "[mgmtd]\nenable_auto_extend_client_session = false",
           "[mgmtd]\nwork_queue_size = 7",
           "[ib_devices]\ndefault_traffic_class = 96",
           "[kvcache]\nunknown_option = true",
           "[kvcache]\nenable_check_fast_path = ",
           "[storage]\nwarmup_connections_on_startup = true",
       }) {
    SCOPED_TRACE(update);
    EXPECT_FALSE(apply(config_, update, /*isHotUpdate=*/true));
    EXPECT_EQ(config_.toString(), before);
    EXPECT_EQ(callbacks, 0);
  }
}

TEST_F(KvCacheRuntimeConfigTest, AddsTablesAndChangesPolicies) {
  ASSERT_OK(apply(config_,
                  R"(
[[kvcache.table_configs]]
name = 'test'
chains_per_tree = 4
cr_chain_table_id = 1
cr_chain_table_version = 1
enable_check_fast_path = false
[[kvcache.table_configs]]
name = 'new'
chains_per_tree = 8
cr_chain_table_id = 2
cr_chain_table_version = 1
)",
                  /*isHotUpdate=*/true));
  EXPECT_EQ(config_.kvcache().table_configs().size(), 2);
  EXPECT_EQ(config_.kvcache().table_configs()[0].enable_check_fast_path(), false);
}

TEST_F(KvCacheRuntimeConfigTest, FailedUpdateCanBeReplacedByValidConfig) {
  EXPECT_FALSE(apply(config_, "[kvcache]\nenable_check_fast_path = 'invalid'", /*isHotUpdate=*/true));
  ASSERT_OK(apply(config_, "[kvcache]\nenable_check_fast_path = false", /*isHotUpdate=*/true));
  ASSERT_OK(apply(config_, "[kvcache]\nenable_check_fast_path = true", /*isHotUpdate=*/true));
  EXPECT_TRUE(config_.kvcache().enable_check_fast_path());
}

TEST_F(KvCacheRuntimeConfigTest, InstancesKeepIndependentConfigs) {
  auto other = config_.clone();
  ASSERT_OK(apply(config_, "[kvcache]\nenable_check_fast_path = false", /*isHotUpdate=*/true));
  EXPECT_FALSE(config_.kvcache().enable_check_fast_path());
  EXPECT_TRUE(other.kvcache().enable_check_fast_path());
  EXPECT_FALSE(apply(other, "[kvcache]\nenable_check_fast_path = 'invalid'", /*isHotUpdate=*/true));
  EXPECT_FALSE(config_.kvcache().enable_check_fast_path());
}

TEST(SplitRuntimeConfigTest, ConfigWithoutAppPassesThrough) {
  auto split = splitRuntimeConfig(kRuntimeConfig);
  ASSERT_OK(split);
  EXPECT_EQ(split->runtime, kRuntimeConfig);
  EXPECT_EQ(split->app, "");
}

TEST(SplitRuntimeConfigTest, ExtractsNestedApp) {
  auto split = splitRuntimeConfig(fmt::format(R"({}
[app]
name = 'vecache'
[app.engine.store]
get_timeout_ms = 1000
size_classes_kib = [320, 480]
limits = {{ soft = 1, hard = 2 }}
[[app.engine.routes]]
name = 'a'
weight = 3
[[app.engine.routes]]
name = 'b'
weight = 5
)",
                                              kRuntimeConfig));
  ASSERT_OK(split);

  KvCacheRuntimeConfig config;
  ASSERT_OK(apply(config, split->runtime, /*isHotUpdate=*/false));
  EXPECT_EQ(config.kvcache().table_configs().size(), 1);

  // The application sees [app] with the `app.` prefix removed.
  auto app = toml::parse(split->app);
  EXPECT_FALSE(app.contains("app"));
  EXPECT_EQ(app["name"].value<std::string>(), "vecache");
  auto store = app["engine"]["store"];
  EXPECT_EQ(store["get_timeout_ms"].value<int64_t>(), 1000);
  EXPECT_EQ(store["size_classes_kib"][1].value<int64_t>(), 480);
  EXPECT_EQ(store["limits"]["hard"].value<int64_t>(), 2);
  auto *routes = app["engine"]["routes"].as_array();
  ASSERT_NE(routes, nullptr);
  ASSERT_EQ(routes->size(), 2);
  EXPECT_EQ(app["engine"]["routes"][1]["name"].value<std::string>(), "b");
  EXPECT_EQ(app["engine"]["routes"][1]["weight"].value<int64_t>(), 5);
}

TEST(SplitRuntimeConfigTest, AppContentDoesNotDependOnLayout) {
  // The same [app] content in different layouts: spread over the document, dotted keys, comments, other key order.
  auto spread = splitRuntimeConfig(R"(
[app.engine]
timeout_ms = 10  # comment
[kvcache]
enable_check_fast_path = false
[app]
name = 'vecache'
)");
  auto compact = splitRuntimeConfig(R"(
app.name = "vecache"
app.engine = { timeout_ms = 10 }
[kvcache]
enable_check_fast_path = false
)");
  auto inlineApp = splitRuntimeConfig(R"(
app = { name = "vecache", engine = { timeout_ms = 10 } }
[kvcache]
enable_check_fast_path = false
)");
  ASSERT_OK(spread);
  ASSERT_OK(compact);
  ASSERT_OK(inlineApp);
  EXPECT_EQ(toml::parse(spread->app), toml::parse(compact->app));
  EXPECT_EQ(toml::parse(spread->app), toml::parse(inlineApp->app));
  EXPECT_EQ(toml::parse(spread->app)["engine"]["timeout_ms"].value<int64_t>(), 10);

  // An empty inline [app] gives an empty document, not `{}`.
  auto emptyApp = splitRuntimeConfig("app = {}");
  ASSERT_OK(emptyApp);
  EXPECT_TRUE(toml::parse(emptyApp->app).empty());
}

TEST(SplitRuntimeConfigTest, RejectsInvalidApp) {
  for (auto content : {"app = 1", "[app\nx = 1", "[app]\nx = "}) {
    SCOPED_TRACE(content);
    EXPECT_FALSE(splitRuntimeConfig(content));
  }
}

std::optional<int64_t> appValue(const RuntimeConfigUpdater &updater, std::string_view key) {
  auto app = toml::parse(updater.appConfig());
  return app[key].value<int64_t>();
}

class RuntimeConfigUpdaterTest : public ::testing::Test {
 protected:
  RuntimeConfigUpdaterTest() { appInfo_.hostname = "host-1"; }

  flat::AppInfo appInfo_;
  KvCacheLauncherConfig launcher_;
  RuntimeConfigUpdater updater_{appInfo_, launcher_};
};

TEST(RuntimeConfigUpdaterBaseTest, ClientAndMgmtdStartFromLauncher) {
  flat::AppInfo appInfo;
  KvCacheLauncherConfig launcher;
  ASSERT_OK(launcher.atomicallyUpdate(std::string_view(R"(
[client]
default_timeout = '3s'
[mgmtd]
mgmtd_server_addresses = ['RDMA://10.0.0.1:8000']
work_queue_size = 7
auto_refresh_interval = '5s'
)"),
                                      /*isHotUpdate=*/false));
  RuntimeConfigUpdater updater(appInfo, launcher);
  // Both sections are copied whole, values the launcher left at their defaults included.
  EXPECT_EQ(updater.config().client().toToml(), launcher.client().toToml());
  EXPECT_EQ(updater.config().mgmtd().toToml(), launcher.mgmtd().toToml());

  // The published config overrides what it sets, cold fields included, and keeps the rest.
  ASSERT_OK(updater.apply(fmt::format("{}[mgmtd]\nwork_queue_size = 9\n", kRuntimeConfig), "v1"));
  EXPECT_EQ(updater.config().mgmtd().work_queue_size(), 9);
  EXPECT_EQ(updater.config().mgmtd().auto_refresh_interval(), 5_s);
  EXPECT_EQ(updater.config().mgmtd().mgmtd_server_addresses(), launcher.mgmtd().mgmtd_server_addresses());
  EXPECT_EQ(updater.config().client().default_timeout(), 3_s);

  // Later versions are hot.
  ASSERT_OK(updater.apply("[mgmtd]\nauto_refresh_interval = '7s'", "v2"));
  EXPECT_EQ(updater.config().mgmtd().auto_refresh_interval(), 7_s);
  EXPECT_FALSE(updater.apply("[mgmtd]\nwork_queue_size = 11", "v3"));
  EXPECT_EQ(updater.config().mgmtd().work_queue_size(), 9);
}

TEST_F(RuntimeConfigUpdaterTest, AppChangesOnlyWithAppliedVersions) {
  ASSERT_OK(updater_.apply(fmt::format("{}[app]\nalloc_wait_pct = 70\n", kRuntimeConfig), "v1"));
  EXPECT_EQ(appValue(updater_, "alloc_wait_pct"), 70);

  // A version that only changes [app] is applied.
  ASSERT_OK(updater_.apply("[app]\nalloc_wait_pct = 30", "v2"));
  EXPECT_EQ(appValue(updater_, "alloc_wait_pct"), 30);
  EXPECT_EQ(updater_.config().kvcache().table_configs().size(), 1);

  // A version whose runtime part fails keeps the previous [app] too.
  EXPECT_FALSE(updater_.apply("[kvcache]\nenable_check_fast_path = 'invalid'\n[app]\nalloc_wait_pct = 10", "v3"));
  EXPECT_EQ(appValue(updater_, "alloc_wait_pct"), 30);

  // [app] is rendered like the rest of the template.
  ASSERT_OK(updater_.apply("[app]\nhost = '{{ app.hostname }}'", "v4"));
  EXPECT_EQ(toml::parse(updater_.appConfig())["host"].value<std::string>(), "host-1");

  // Each version carries the whole [app]; a version without one clears it.
  ASSERT_OK(updater_.apply("[kvcache]\nenable_check_fast_path = false", "v5"));
  EXPECT_EQ(updater_.appConfig(), "");
}

TEST_F(RuntimeConfigUpdaterTest, IdenticalContentIsNotAppliedAgain) {
  auto v1 = fmt::format("{}[app]\nalloc_wait_pct = 70\n", kRuntimeConfig);
  ASSERT_OK(updater_.apply(v1, "v1"));
  int callbacks = 0;
  auto guard = updater_.config().addCallbackGuard([&] { ++callbacks; });

  // A new version with the same content succeeds, so it is acknowledged, without touching the config.
  ASSERT_OK(updater_.apply(v1, "v2"));
  EXPECT_EQ(callbacks, 0);
  EXPECT_EQ(appValue(updater_, "alloc_wait_pct"), 70);

  ASSERT_OK(updater_.apply("[app]\nalloc_wait_pct = 30", "v3"));
  EXPECT_EQ(callbacks, 1);

  // A failed version keeps the applied one, so republishing the applied content after it succeeds too.
  EXPECT_FALSE(updater_.apply("[kvcache]\nenable_check_fast_path = 'invalid'", "v4"));
  ASSERT_OK(updater_.apply("[app]\nalloc_wait_pct = 30", "v5"));
  EXPECT_EQ(callbacks, 1);
  EXPECT_EQ(appValue(updater_, "alloc_wait_pct"), 30);
}

struct SessionStubFactory : stubs::IStubFactory<mgmtd::IMgmtdServiceStub> {
  flat::ConfigInfo latest = flat::ConfigInfo::create(flat::ConfigVersion(2), String(kRuntimeConfig), "initial");
  std::vector<mgmtd::ExtendClientSessionReq> requests;

  std::unique_ptr<mgmtd::IMgmtdServiceStub> create(net::AddressList) override {
    auto stub = std::make_unique<mgmtd::DummyMgmtdServiceStub>();
    stub->set_getPrimaryMgmtdFunc([](const mgmtd::GetPrimaryMgmtdReq &) {
      flat::PersistentNodeInfo primary;
      primary.nodeId = flat::NodeId(1);
      flat::ServiceGroupInfo group;
      group.services.insert("Mgmtd");
      group.endpoints.push_back(net::Address::fromString("127.0.0.1:9999"));
      primary.serviceGroups.push_back(std::move(group));
      return mgmtd::GetPrimaryMgmtdRsp::create(std::move(primary));
    });
    stub->set_extendClientSessionFunc([this](const mgmtd::ExtendClientSessionReq &req) {
      requests.push_back(req);
      return mgmtd::ExtendClientSessionRsp::create(req.configVersion < latest.configVersion ? std::optional(latest)
                                                                                            : std::nullopt);
    });
    return stub;
  }
};

// MgmtdClient keeps a reference to its config, so callers must keep it alive.
void setMgmtdAddress(client::MgmtdClientForClient::Config &config) {
  config.set_mgmtd_server_addresses({net::Address::fromString("127.0.0.1:9999")});
}

client::IMgmtdClientForClient::ClientSessionPayload kvcachePayload() {
  return {
      .clientId = Uuid::random().toHexString(),
      .nodeType = flat::NodeType::KVCACHE,
      .data = {},
      .userInfo = {},
  };
}

// The client session of createFromMgmtd(): a renewal from version 0 gets the latest config, and only applied
// versions are acknowledged.
TEST(KvCacheMgmtdSessionTest, FirstRenewalDeliversConfigAndOnlyAppliedVersionsAreAcknowledged) {
  auto factory = std::make_unique<SessionStubFactory>();
  auto *stub = factory.get();
  client::MgmtdClientForClient::Config mgmtdConfig;
  setMgmtdAddress(mgmtdConfig);
  client::MgmtdClientForClient client("test", std::move(factory), mgmtdConfig);
  client.setClientSessionPayload(kvcachePayload());
  KvCacheRuntimeConfig config;
  bool applied = false;
  client.setConfigListener([&](const String &content, const String &) {
    auto result = apply(config, content, /*isHotUpdate=*/applied);
    applied = applied || result.hasValue();
    return result;
  });

  folly::coro::blockingWait([&]() -> CoTask<void> {
    co_await client.start(nullptr, /*startBackground=*/false);
    co_await folly::coro::co_scope_exit([&]() -> CoTask<void> { co_await client.stop(); });
    CO_AWAIT_ASSERT_OK(client.extendClientSession());
    CO_ASSERT_EQ(stub->requests.back().type, flat::NodeType::KVCACHE);
    CO_ASSERT_EQ(stub->requests.back().configVersion, flat::ConfigVersion(0));
    CO_ASSERT_TRUE(applied);
    CO_ASSERT_EQ(config.kvcache().table_configs().size(), 1);

    CO_AWAIT_ASSERT_OK(client.extendClientSession());
    CO_ASSERT_EQ(stub->requests.back().configVersion, flat::ConfigVersion(2));

    stub->latest = flat::ConfigInfo::create(flat::ConfigVersion(5), "[kvcache]\nenable_check_fast_path = false");
    CO_AWAIT_ASSERT_OK(client.extendClientSession());
    CO_ASSERT_FALSE(config.kvcache().enable_check_fast_path());
    CO_AWAIT_ASSERT_OK(client.extendClientSession());
    CO_ASSERT_EQ(stub->requests.back().configVersion, flat::ConfigVersion(5));

    stub->latest = flat::ConfigInfo::create(flat::ConfigVersion(6), "[kvcache]\nenable_check_fast_path = 'invalid'");
    CO_AWAIT_ASSERT_OK(client.extendClientSession());
    CO_AWAIT_ASSERT_OK(client.extendClientSession());
    CO_ASSERT_EQ(stub->requests.back().configVersion, flat::ConfigVersion(5));
    CO_ASSERT_FALSE(config.kvcache().enable_check_fast_path());

    stub->latest = flat::ConfigInfo::create(flat::ConfigVersion(7), String(kRuntimeConfig));
    CO_AWAIT_ASSERT_OK(client.extendClientSession());
    CO_AWAIT_ASSERT_OK(client.extendClientSession());
    CO_ASSERT_EQ(stub->requests.back().configVersion, flat::ConfigVersion(7));
  }());
}

TEST_F(KvCacheRuntimeConfigTest, StopDrainsConfigCallback) {
  folly::CPUThreadPoolExecutor executor(2);
  client::MgmtdClientForClient::Config mgmtdConfig;
  setMgmtdAddress(mgmtdConfig);
  client::MgmtdClientForClient client("test", std::make_unique<SessionStubFactory>(), mgmtdConfig);
  client.setClientSessionPayload(kvcachePayload());
  std::promise<void> callbackEntered;
  std::promise<void> releaseCallback;
  auto released = releaseCallback.get_future();
  int callbacks = 0;
  client.setConfigListener([&](const String &content, const String &) {
    ++callbacks;
    callbackEntered.set_value();
    released.wait();
    return apply(config_, content, /*isHotUpdate=*/true);
  });
  folly::coro::blockingWait(client.start(&executor, /*startBackground=*/false));
  auto renewal = client.extendClientSession().scheduleOn(&executor).start();
  auto entered = callbackEntered.get_future().wait_for(std::chrono::seconds(5));
  EXPECT_EQ(entered, std::future_status::ready);

  std::promise<void> stopEntered;
  auto stopped = std::async(std::launch::async, [&] {
    stopEntered.set_value();
    folly::coro::blockingWait(client.stop());
  });
  stopEntered.get_future().wait();
  EXPECT_EQ(stopped.wait_for(std::chrono::milliseconds(20)), std::future_status::timeout);
  releaseCallback.set_value();
  ASSERT_OK(std::move(renewal).get());
  stopped.get();
  EXPECT_EQ(callbacks, 1);
  EXPECT_FALSE(folly::coro::blockingWait(client.extendClientSession()));
  EXPECT_EQ(callbacks, 1);
}

}  // namespace
}  // namespace hf3fs::testing
