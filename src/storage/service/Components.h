#pragma once

#include <folly/concurrency/AtomicSharedPtr.h>

#include "client/mgmtd/MgmtdClientForServer.h"
#include "client/storage/StorageClient.h"
#include "client/storage/StorageMessenger.h"
#include "common/net/RDMAPull.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/DynamicCoroutinesPool.h"
#include "common/utils/LockManager.h"
#include "common/utils/RobinHood.h"
#include "core/new_service/NewCoreService.h"
#include "fbs/storage/Service.h"
#include "storage/aio/AioReadWorker.h"
#include "storage/service/BufferPool.h"
#include "storage/service/HotChunkCache.h"
#include "storage/service/RemoteChunkReader.h"
#include "storage/service/StorageOperator.h"
#include "storage/service/TargetMap.h"
#include "storage/service/TopK.h"
#include "storage/store/StorageTargets.h"
#include "storage/sync/ResyncWorker.h"
#include "storage/sync/VerifyWorker.h"
#include "storage/worker/AllocateWorker.h"
#include "storage/worker/CheckWorker.h"
#include "storage/worker/DumpWorker.h"
#include "storage/worker/SyncMetaKvWorker.h"

namespace hf3fs::storage {

class ReliableForwarding;

struct Components {
  struct Config : public ConfigBase<Config> {
    CONFIG_OBJ(base, net::Server::Config, [](net::Server::Config &c) {
      c.set_groups_length(2);
      c.groups(0).listener().set_listen_port(8000);
      c.groups(0).set_network_type(net::Address::RDMA);
      c.groups(0).set_services({"StorageSerde"});

      c.groups(1).set_network_type(net::Address::TCP);
      c.groups(1).listener().set_listen_port(9000);
      c.groups(1).set_use_independent_thread_pool(true);
      c.groups(1).set_services({"Core"});

      c.thread_pool().set_num_io_threads(32);
      c.thread_pool().set_num_proc_threads(32);
    });

    CONFIG_OBJ(client, net::Client::Config);
    CONFIG_OBJ(mgmtd, hf3fs::client::MgmtdClientForServer::Config);
    CONFIG_OBJ(targets, StorageTargets::Config);
    CONFIG_OBJ(storage, StorageOperator::Config);
    CONFIG_OBJ(reliable_forwarding, ReliableForwarding::Config);
    CONFIG_OBJ(reliable_update, ReliableUpdate::Config);
    CONFIG_OBJ(buffer_pool, BufferPool::Config);
    CONFIG_OBJ(rdma_pull, net::RDMAPullConfig);
    CONFIG_OBJ(aio_read_worker, AioReadWorker::Config);
    CONFIG_OBJ(sync_worker, ResyncWorker::Config);
    CONFIG_OBJ(verify_worker, VerifyWorker::Config);
    CONFIG_OBJ(check_worker, CheckWorker::Config);
    CONFIG_OBJ(dump_worker, DumpWorker::Config);
    CONFIG_OBJ(allocate_worker, AllocateWorker::Config);
    CONFIG_OBJ(sync_meta_kv_worker, SyncMetaKvWorker::Config);
    CONFIG_OBJ(forward_client, net::Client::Config);
    CONFIG_OBJ(coroutines_pool_read, DynamicCoroutinesPool::Config);
    CONFIG_OBJ(coroutines_pool_update, DynamicCoroutinesPool::Config);
    CONFIG_OBJ(coroutines_pool_sync, DynamicCoroutinesPool::Config);
    CONFIG_OBJ(coroutines_pool_default, DynamicCoroutinesPool::Config);
    CONFIG_OBJ(remote_storage_client, client::StorageClient::Config);
    CONFIG_OBJ(top_chunks, TopK::Config);
    CONFIG_OBJ(hot_chunk_cache, HotChunkCache::Config);
    CONFIG_DEPRECATED(use_coroutines_pool_read, use_coroutines_pool_update);
    // Keep the transport on timeout for RPCs without one-sided RDMA data access.
    // Disabling this does not affect CHECK_RDMA_BUFFER or RDMA pull exemptions.
    CONFIG_HOT_UPDATED_ITEM(keep_transport_on_non_rdma_timeout, true);
    CONFIG_HOT_UPDATED_ITEM(speed_up_quit, true);
  };

  Components(const Config &config);

  Result<Void> start(const flat::AppInfo &appInfo, net::ThreadPoolGroup &tpg);
  Result<Void> startMgmtdClient(const flat::AppInfo &appInfo, folly::CPUThreadPoolExecutor &executor);
  Result<Void> waitRoutingInfo(const flat::AppInfo &appInfo);
  Result<Void> refreshRoutingInfo();
  Result<Void> stopAndJoin(CPUExecutorGroup &executor);
  Result<Void> stopMgmtdClient();
  const flat::AppInfo &getAppInfo() const { return appInfo; }

  Result<robin_hood::unordered_set<std::string>> getActiveClientsList();
  void triggerHeartbeatIfNeed();
  void triggerRoutingInfoRefresh(std::string_view reason);
  // A storage peer runs a newer version of a local chain. Install its routing if this node can
  // follow it, and schedule a refresh either way.
  void followChainRouting(const ChainRouting &routing, std::string_view refreshReason);

  inline DynamicCoroutinesPool &getCoroutinesPool(uint16_t methodId) {
    switch (methodId) {
      case StorageSerde<>::batchReadMethodId:
        return readPool;
      case StorageSerde<>::writeMethodId:
      case StorageSerde<>::updateMethodId:
        return writePool;
      case StorageSerde<>::syncStartMethodId:
      case StorageSerde<>::syncScanMethodId:
      case StorageSerde<>::getAllChunkMetadataMethodId:
        return syncPool;
      default:
        return defaultPool;
    }
  }

 protected:
  void updateHeartbeatPayload(const TargetMap &map, bool offline = false);

 public:
  ConstructLog<"storage::Components"> constructLog_;
  const Config &config;
  flat::AppInfo appInfo;
  std::unique_ptr<net::Client> netClient;
  folly::atomic_shared_ptr<hf3fs::client::IMgmtdClientForServer> mgmtdClient;
  BufferPool rdmabufPool;
  AtomicallyTargetMap targetMap;
  StorageTargets storageTargets;
  TopK topChunks;
  // note: declared after storageTargets so that it is destroyed first, releasing the pinned
  // chunk references before the chunk engines are destroyed.
  HotChunkCache hotChunkCache;
  AioReadWorker aioReadWorker;
  net::RDMAPullSender rdmaPullSender;
  client::StorageMessenger messenger;
  client::StorageMessenger syncMessenger;
  ResyncWorker resyncWorker;
  VerifyWorker verifyWorker;
  CheckWorker checkWorker;
  DumpWorker dumpWorker;
  AllocateWorker allocateWorker;
  SyncMetaKvWorker syncMetaKvWorker;
  ReliableForwarding reliableForwarding;
  DynamicCoroutinesPool readPool;
  DynamicCoroutinesPool writePool;
  DynamicCoroutinesPool syncPool;
  DynamicCoroutinesPool defaultPool;
  StorageOperator storageOperator;
  ReliableUpdate reliableUpdate;
  std::shared_ptr<client::StorageClient> remoteClient;  // only used to read remote chunks
  RemoteChunkReader remoteReader;
  std::atomic<uint32_t> triggerHeartbeatFlag{};
  std::atomic<uint32_t> refreshRoutingInfoFlag{};
  std::mutex lastHeartbeatPayloadMu_;
  std::vector<flat::LocalTargetInfo> lastHeartbeatPayload_;
  std::shared_ptr<core::NewCoreService> coreService{};
};

}  // namespace hf3fs::storage
