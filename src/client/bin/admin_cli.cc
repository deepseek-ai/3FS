#include <boost/algorithm/string.hpp>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/executors/thread_factory/NamedThreadFactory.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/init/Init.h>
#include <folly/logging/xlog.h>
#include <iostream>

#include "client/cli/admin/AclProbe.h"
#include "client/cli/admin/AdminEnv.h"
#include "client/cli/admin/registerAdminCommands.h"
#include "client/cli/common/Utils.h"
#include "client/kvcache/KvCacheClient.h"
#include "client/meta/MetaClientImpl.h"
#include "client/mgmtd/MgmtdClientForAdmin.h"
#include "common/logging/LogInit.h"
#include "common/net/Client.h"
#include "common/net/ib/IBDevice.h"
#include "common/utils/ConfigBase.h"
#include "fdb/FDBContext.h"
#include "fdb/FDBKVEngine.h"
#include "stubs/MetaService/MetaServiceStub.h"
#include "stubs/common/RealStubFactory.h"
#include "stubs/core/CoreServiceStub.h"
#include "stubs/mgmtd/MgmtdServiceStub.h"

DECLARE_bool(release_version);

using namespace hf3fs;
using namespace hf3fs::client;
using namespace hf3fs::client::cli;
using namespace hf3fs::stubs;
using hf3fs::client::CoreClient;
using hf3fs::meta::client::MetaClient;
using hf3fs::meta::client::MetaClientImpl;
using hf3fs::storage::client::StorageClient;

namespace {
class UserConfig : public ConfigBase<UserConfig> {
  CONFIG_ITEM(uid, int64_t{-1});
  CONFIG_ITEM(gid, int64_t{-1});
  CONFIG_ITEM(gids, std::vector<uint32_t>{});
  CONFIG_ITEM(token, "");
};

class Config : public ConfigBase<Config> {
  CONFIG_OBJ(client, net::Client::Config);
  CONFIG_OBJ(ib_devices, net::IBDevice::Config);
  CONFIG_ITEM(cluster_id, "");
  CONFIG_OBJ(user_info, UserConfig);
  CONFIG_ITEM(log, "DBG:normal; normal=file:path=cli.log,async=true,sync_level=ERR", ConfigCheckers::checkNotEmpty);
  CONFIG_ITEM(num_timeout_ms, 1000L);
  CONFIG_ITEM(verbose, false);
  CONFIG_ITEM(profile, false);
  CONFIG_ITEM(break_multi_line_command_on_failure, false);
  CONFIG_OBJ(fdb, kv::fdb::FDBConfig);
  CONFIG_OBJ(mgmtd_client, MgmtdClientForAdmin::Config, [&](auto &c) {
    c.set_enable_auto_refresh(true);
    c.set_auto_refresh_interval(1_s);
    c.set_enable_auto_heartbeat(false);
    c.set_enable_auto_extend_client_session(false);
  });
  CONFIG_OBJ(meta_client, MetaClientImpl::Config);
  CONFIG_OBJ(storage_client, StorageClient::Config);
  CONFIG_OBJ(kvcache, kvcache::KvCacheClientConfig);
  CONFIG_OBJ(monitor, hf3fs::monitor::Monitor::Config, [](hf3fs::monitor::Monitor::Config &c) {
    c.set_reporters_length(1);
    c.reporters(0).set_type("monitor_collector");
    c.reporters(0).monitor_collector().set_remote_ip("127.0.0.1:10000");
  });
};

flat::UserInfo generateUserInfo(const UserConfig &cfg) {
  auto uid = cfg.uid() != -1 ? cfg.uid() : static_cast<int64_t>(geteuid());
  auto gid = cfg.gid() != -1 ? cfg.gid() : static_cast<int64_t>(getegid());
  std::vector<flat::Gid> groups;
  if (cfg.gids().empty()) {
    auto n = getgroups(0, nullptr);
    std::vector<gid_t> gs(n);
    if (getgroups(n, gs.data()) < 0) {
      XLOGF(ERR, "failed to get supplementary groups for uid {}, going with egid {} only", uid, gid);
    }
    for (auto g : gs) groups.emplace_back(g);
  } else {
    for (auto g : cfg.gids()) groups.emplace_back(g);
  }
  return flat::UserInfo(flat::Uid(uid), flat::Gid(gid), std::move(groups), cfg.token());
}
}  // namespace

int main(int argc, char **argv) {
  hf3fs::kv::fdb::FDBNetworkGuard fdbNetwork;
  // Standalone diagnostics must work without cluster config, monitoring or IB
  // initialization for plain TCP. Keep their arguments out of global gflags.
  if (argc > 1 && std::string_view(argv[1]) == "acl-probe") {
    folly::init(&argc, &argv, folly::InitOptions{}.useGFlags(false));
    // These categories log normal connection/thread-pool shutdown at WARN.
    // Probe failures are reported explicitly; retain ACL and configuration logs.
    logging::initOrDie("WARN,src.common.net.ThreadPoolGroup:=ERR,src.common.net.Transport:=ERR");
    SCOPE_EXIT { net::IBManager::stop(); };
    return runAclProbe(argc - 1, argv + 1);
  }
  Config config;
  auto initResult = config.init(&argc, &argv);
  XLOGF_IF(FATAL, !initResult, "Load config from flags failed with {}", initResult.error().describe());

  if (FLAGS_release_version) {
    fmt::print("{}\n{}\n", VersionInfo::full(), VersionInfo::commitHashFull());
    return 0;
  }

  logging::initOrDie(config.log());
  hf3fs::SysResource::increaseProcessFDLimit(524288);

  std::shared_ptr<net::Client> client;
  std::shared_ptr<kv::fdb::FDBContext> fdbContext;
  std::shared_ptr<kv::IKVEngine> kvEngine;
  std::shared_ptr<kv::IKVEngine> controlKvEngine;
  std::shared_ptr<MgmtdClientForAdmin> mgmtdClient;
  std::shared_ptr<MetaClient> metaClient;
  std::shared_ptr<StorageClient> storageClient;
  std::shared_ptr<CoreClient> coreClient;
  std::shared_ptr<kvcache::KvCacheClient> kvCacheClient;
  auto clientId = ClientId::random();

  auto ensureIbInited = [&] {
    [[maybe_unused]] static bool inited = [&] {
      auto ibResult = hf3fs::net::IBManager::start(config.ib_devices());
      XLOGF_IF(FATAL, !ibResult, "Failed to start IBManager: {}.", ibResult.error().describe());
      return true;
    }();
  };
  SCOPE_EXIT { hf3fs::net::IBManager::stop(); };

  auto monitorResult = hf3fs::monitor::Monitor::start(config.monitor());
  XLOGF_IF(CRITICAL, !monitorResult, "Start monitor failed: {}", monitorResult.error().describe());
  SCOPE_EXIT { hf3fs::monitor::Monitor::stop(); };

  auto ensureClient = [&] {
    [[maybe_unused]] static bool inited = [&] {
      ensureIbInited();
      client = std::make_shared<net::Client>(config.client());
      if (auto started = client->start(); !started) {
        fmt::print(stderr, "Failed to start network client: {}\n", started.error());
        client.reset();
        std::fflush(nullptr);
        // A lazy getter may run with FDB contexts and workers still live in the active command.
        std::_Exit(EXIT_FAILURE);
      }
      return true;
    }();
  };

  auto ensureMgmtdClient = [&] {
    [[maybe_unused]] static bool inited = [&] {
      ensureClient();
      mgmtdClient = std::make_shared<MgmtdClientForAdmin>(
          config.cluster_id(),
          std::make_unique<RealStubFactory<mgmtd::MgmtdServiceStub>>(
              [&client](net::AddressList addr) { return client->serdeCtx(std::move(addr)); }),
          config.mgmtd_client());

      folly::coro::blockingWait(mgmtdClient->start(&client->tpg().bgThreadPool().randomPick()));
      folly::coro::blockingWait(mgmtdClient->refreshRoutingInfo(/*force=*/false));
      return true;
    }();
  };

  AdminEnv env;
  env.clusterId = config.cluster_id();
  env.userInfo = generateUserInfo(config.user_info());
  env.kvEngineGetter = [&] {
    [[maybe_unused]] static bool inited = [&] {
      fdbContext = kv::fdb::FDBContext::create(config.fdb());
      kvEngine = std::make_unique<kv::FDBKVEngine>(fdbContext->getDB());
      return true;
    }();
    return kvEngine;
  };

  env.controlKvEngineGetter = [&] {
    env.kvEngineGetter();
    if (!controlKvEngine) controlKvEngine = std::make_shared<kv::FDBKVEngine>(fdbContext->getControlDB());
    return controlKvEngine;
  };

  env.clientGetter = [&] {
    ensureClient();
    return client;
  };

  env.mgmtdClientGetter = [&] {
    ensureMgmtdClient();
    if (auto ri = mgmtdClient->getRoutingInfo(); !ri || !ri->raw())
      throw StatusException(Status(MgmtdClientCode::kRoutingInfoNotReady));
    return mgmtdClient;
  };

  env.unsafeMgmtdClientGetter = [&] {
    ensureMgmtdClient();
    return mgmtdClient;
  };

  env.storageClientGetter = [&] {
    [[maybe_unused]] static bool inited = [&] {
      ensureMgmtdClient();

      storageClient = StorageClient::create(clientId,
                                            config.storage_client(),
                                            *mgmtdClient,
                                            &client->tpg().bgThreadPool().randomPick());
      return true;
    }();
    if (auto ri = mgmtdClient->getRoutingInfo(); !ri || !ri->raw())
      throw StatusException(Status(MgmtdClientCode::kRoutingInfoNotReady));
    return storageClient;
  };

  env.metaClientGetter = [&] {
    [[maybe_unused]] static bool inited = [&] {
      ensureMgmtdClient();

      auto metaResult =
          MetaClientImpl::create(clientId, config.meta_client(), mgmtdClient, env.storageClientGetter(), false);
      if (!metaResult) throw StatusException(metaResult.error());
      metaClient = std::move(*metaResult);
      return true;
    }();
    if (auto ri = mgmtdClient->getRoutingInfo(); !ri || !ri->raw())
      throw StatusException(Status(MgmtdClientCode::kRoutingInfoNotReady));
    return metaClient;
  };

  env.coreClientGetter = [&] {
    [[maybe_unused]] static bool inited = [&] {
      ensureClient();
      coreClient = std::make_shared<CoreClient>(std::make_unique<RealStubFactory<core::CoreServiceStub>>(
          [&client](net::AddressList addr) { return client->serdeCtx(std::move(addr)); }));
      return true;
    }();
    return coreClient;
  };

  env.storageConfigGetter = [&]() -> const StorageClient::Config & { return config.storage_client(); };
  env.kvCacheConfigGetter = [&]() -> const kvcache::KvCacheClientConfig & { return config.kvcache(); };

  // Main-scope (not static): the 4 worker threads execute kvcache transaction coroutines and so
  // carry a folly::RequestContext thread-local. A static local would only destruct (and join its
  // threads) during the static-destructor phase after main returns — by then folly's RequestContext
  // singleton is already gone, and the workers' thread-local cleanup crashes. Keeping it as a
  // main-scope local makes the threads join here, while folly's singletons are still alive.
  auto kvAdminThreadFactory = std::make_shared<folly::NamedThreadFactory>("KvAdmin");
  auto kvAdminExecutor = std::make_unique<folly::CPUThreadPoolExecutor>(std::make_pair(4u, 4u), kvAdminThreadFactory);
  // Main-scope executor for kvcache-dump. Same rationale as kvAdminExecutor above: the dump's
  // parallel tasks carry a folly::RequestContext thread-local, so this executor must also be a
  // main-scope local — its threads join here, while folly's singletons are still alive, instead of
  // being torn down inside a command handler right before the storage messenger threads exit.
  auto kvDumpThreadFactory = std::make_shared<folly::NamedThreadFactory>("KvDump");
  auto kvDumpExecutor = std::make_unique<folly::CPUThreadPoolExecutor>(std::make_pair(16u, 16u), kvDumpThreadFactory);
  env.kvDumpExecutorGetter = [&] { return kvDumpExecutor.get(); };
  env.kvCacheClientGetter = [&] {
    [[maybe_unused]] static bool inited = [&] {
      ensureMgmtdClient();
      kvCacheClient = std::make_shared<kvcache::KvCacheClient>(config.kvcache(), config.storage_client(), *mgmtdClient);
      auto startResult = kvCacheClient->start(kvAdminExecutor->weakRef());
      XLOGF_IF(FATAL, !startResult, "Failed to start KvCacheClient: {}", startResult.error().describe());
      return true;
    }();
    return kvCacheClient;
  };

  std::string cmd = argc > 1 ? fmt::format("{}", fmt::join(&argv[1], &argv[argc], " ")) : "";
  XLOGF(INFO, "cli start cmd = \"{}\" verbose = {} profile = {}", cmd, config.verbose(), config.profile());

  Dispatcher dispatcher;

  auto result = folly::coro::blockingWait([&]() -> CoTryTask<void> {
    auto res = co_await registerAdminCommands(dispatcher);
    if (res.hasError()) {
      fmt::print("Register commands failed: {}", res.error());
      CO_RETURN_ERROR(res);
    }
    co_return co_await dispatcher.run(
        env,
        [&env] { return env.currentDir; },
        cmd,
        config.verbose(),
        config.profile(),
        config.break_multi_line_command_on_failure());
  }());

  // Stop the kvcache client first: it releases the kvAdminExecutor keep-alive and detaches its
  // routing listener before mgmtd goes away, so the executor's threads are idle before it is
  // joined below.
  if (kvCacheClient) {
    kvCacheClient->stop();
  }

  if (metaClient) {
    metaClient->stop();
  }

  if (mgmtdClient) {
    folly::coro::blockingWait(mgmtdClient->stop());
  }

  if (storageClient) {
    storageClient->stop();
  }

  if (client) {
    client->stopAndJoin();
  }

  return result.hasError();
}
