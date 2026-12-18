#pragma once

#include <folly/Executor.h>

#include "client/cli/common/IEnv.h"
#include "client/core/CoreClient.h"
#include "client/kvcache/KvCacheClient.h"
#include "client/meta/MetaClient.h"
#include "client/mgmtd/IMgmtdClientForAdmin.h"
#include "client/storage/StorageClient.h"
#include "common/kv/IKVEngine.h"
#include "fbs/core/user/User.h"

namespace hf3fs::client::cli {
struct AdminEnv : IEnv {
  String clusterId;
  flat::UserInfo userInfo{flat::Uid{0}, flat::Gid{0}, ""};
  meta::InodeId currentDirId = meta::InodeId::root();
  String currentDir = "/";

  std::function<std::shared_ptr<net::Client>()> clientGetter;
  std::function<std::shared_ptr<meta::client::MetaClient>()> metaClientGetter;
  std::function<std::shared_ptr<kv::IKVEngine>()> kvEngineGetter;
  // Separate FDB handle with fresh read versions for cache lifecycle fences.
  std::function<std::shared_ptr<kv::IKVEngine>()> controlKvEngineGetter;
  std::function<std::shared_ptr<IMgmtdClientForAdmin>()> mgmtdClientGetter;
  std::function<std::shared_ptr<IMgmtdClientForAdmin>()> unsafeMgmtdClientGetter;
  std::function<std::shared_ptr<storage::client::StorageClient>()> storageClientGetter;
  std::function<std::shared_ptr<CoreClient>()> coreClientGetter;

  // Config getter for KvCacheClient construction inside handlers.
  std::function<const storage::client::StorageClient::Config &()> storageConfigGetter;

  // KvCache config from root toml [kvcache] section.
  std::function<const kvcache::KvCacheClientConfig &()> kvCacheConfigGetter;

  // Lazily created shared KvCacheClient.
  std::function<std::shared_ptr<kvcache::KvCacheClient>()> kvCacheClientGetter;

  // Executor for long-running dump commands (kvcache-dump). Owned in main() scope so its worker
  // threads (which carry a folly::RequestContext thread-local) are joined while folly's singletons
  // are still alive — same rationale as the kvAdminExecutor in admin_cli.cc.
  std::function<folly::Executor *()> kvDumpExecutorGetter;
};
}  // namespace hf3fs::client::cli
