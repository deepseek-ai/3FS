#pragma once

#include "analytics/StructuredTraceLog.h"
#include "client/mgmtd/MgmtdClientForServer.h"
#include "client/storage/StorageClient.h"
#include "common/kv/TransactionRetry.h"
#include "common/logging/LogConfig.h"
#include "common/net/Client.h"
#include "common/net/Server.h"
#include "common/utils/ConfigBase.h"
#include "ec_worker/protocol/EventLog.h"
#include "erasure_coding/IErasureCode.h"
#include "fdb/HybridKvEngineConfig.h"

namespace hf3fs::ec_worker::server {
class UserConfig : public ConfigBase<UserConfig> {
  CONFIG_ITEM(uid, int64_t{-1});
  CONFIG_ITEM(gid, int64_t{-1});
  CONFIG_ITEM(gids, std::vector<uint32_t>{});
  CONFIG_ITEM(token, "");
};

class BackupDiskConfig : public ConfigBase<BackupDiskConfig> {
  CONFIG_ITEM(node_id, flat::NodeId());
  CONFIG_ITEM(disk_index, uint32_t{});
};

class EcConvertConfig : public hf3fs::ConfigBase<EcConvertConfig> {
 public:
  CONFIG_ITEM(convert_buffer_num, uint32_t{64});
  CONFIG_ITEM(convert_buffer_size, 16_MB);
  CONFIG_ITEM(num_exec_threads, uint32_t{32});
  CONFIG_HOT_UPDATED_ITEM(chunk_scan_interval, 300_s);
  CONFIG_HOT_UPDATED_ITEM(convert_older_than, 1_d);
  CONFIG_HOT_UPDATED_ITEM(gc_older_than, 3_h);
  // Age threshold for GC of entries whose GC is already started (interrupted/failed GC leftovers).
  CONFIG_HOT_UPDATED_ITEM(gc_started_older_than, 10_min);
  CONFIG_HOT_UPDATED_ITEM(queue_batch_size, 1000);
  CONFIG_HOT_UPDATED_ITEM(list_cr_chunks_batch_size, 1000);
  CONFIG_HOT_UPDATED_ITEM(gc_scan_interval, 300_s);
  CONFIG_HOT_UPDATED_ITEM(max_queue_per_chain, 50);
  CONFIG_HOT_UPDATED_ITEM(min_convert_size, 8_MB);
  CONFIG_HOT_UPDATED_ITEM(flow_control, false);
  CONFIG_HOT_UPDATED_ITEM(flow_control_scan, 10000);
  CONFIG_HOT_UPDATED_ITEM(flow_control_remain_coeff, 3.0f);
  CONFIG_HOT_UPDATED_ITEM(flow_control_new_coeff, 2.0f);
  // The EC scan progress is kept in memory only; this option has been removed.
  CONFIG_DEPRECATED(start_from_head);
  CONFIG_HOT_UPDATED_ITEM(enable_scan, true);
  // Whitelist of CR-EC mapping ids allowed to be converted to EC. Empty means no mapping is converted.
  CONFIG_HOT_UPDATED_ITEM(convert_mapping_ids, std::vector<uint32_t>{});
};

class EcResyncConfig : public hf3fs::ConfigBase<EcResyncConfig> {
 public:
  CONFIG_HOT_UPDATED_ITEM(resync_target_scan_interval, 10_min);
  CONFIG_HOT_UPDATED_ITEM(min_resync_chain_id, uint32_t(1));
  CONFIG_HOT_UPDATED_ITEM(max_resync_chain_id, uint32_t(1000000000));
  CONFIG_HOT_UPDATED_ITEM(min_resync_target_id, uint64_t(10000000000000ull));
  CONFIG_HOT_UPDATED_ITEM(max_resync_target_id, uint64_t(20000000000000ull));
  CONFIG_HOT_UPDATED_ITEM(resync_progress_wait_time, 30_s);
  CONFIG_HOT_UPDATED_ITEM(resync_health_record_time, 600_s);
  CONFIG_HOT_UPDATED_ITEM(max_resync_disks, 3);
  // space reserved on the selected backup disk until the recovery target's data lands.
  CONFIG_HOT_UPDATED_ITEM(resync_disk_reservation_size, 1_TB);
  CONFIG_HOT_UPDATED_ITEM(resync_offline_time, 1_d);
  CONFIG_ITEM(reconstruct_batch_size, 16u);
  CONFIG_ITEM(reconstruct_buffer_num, uint32_t{64});
  CONFIG_ITEM(reconstruct_buffer_size, 16_MB);
  CONFIG_HOT_UPDATED_ITEM(reconstruct_list_batch_size, 512u);
  // Total reconstruct bandwidth of this ec_worker, shared by all resync coordinators and
  // charged by blob length (the data fragments read from surviving chains). 0 = unlimited.
  CONFIG_HOT_UPDATED_ITEM(reconstruct_bytes_per_sec, 0_B);
  // Burst tolerance of the reconstruct limiter: bucket capacity = rate x burst seconds.
  // A batch larger than the bucket is still admitted after waiting for its own cost.
  CONFIG_HOT_UPDATED_ITEM(reconstruct_burst_seconds, 1.0);
};

class EcValidateConfig : public hf3fs::ConfigBase<EcValidateConfig> {
 public:
  CONFIG_HOT_UPDATED_ITEM(validate_interval, 24_h);
};

struct EcWorkerConfig : public ConfigBase<EcWorkerConfig> {
  CONFIG_OBJ(background_client, net::Client::Config);
  CONFIG_OBJ(mgmtd_client, ::hf3fs::client::MgmtdClientForServer::Config);
  CONFIG_OBJ(storage_client, storage::client::StorageClient::Config, [](storage::client::StorageClient::Config &c) {
    c.set_implementation_type(storage::client::StorageClient::ImplementationType::Blob);
  });

  CONFIG_OBJ(kv_engine, kv::HybridKvEngineConfig);
  CONFIG_OBJ(kv_transaction_retry, kv::TransactionRetry);

  CONFIG_OBJ(resync_coordinator_pool, DynamicCoroutinesPool::Config);
  CONFIG_OBJ(user_info, UserConfig);
  CONFIG_HOT_UPDATED_ITEM(backup_disks, std::vector<BackupDiskConfig>{});
  CONFIG_OBJ(ec_convert, EcConvertConfig);
  CONFIG_OBJ(ec_resync, EcResyncConfig);
  CONFIG_OBJ(ec_validate, EcValidateConfig);
  CONFIG_OBJ(event_trace_log, analytics::StructuredTraceLog<EcWorkerEventTrace>::Config);
};
}  // namespace hf3fs::ec_worker::server