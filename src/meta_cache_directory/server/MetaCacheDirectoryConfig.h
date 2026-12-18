#pragma once

#include <algorithm>
#include <set>
#include <vector>

#include "client/mgmtd/MgmtdClientForServer.h"
#include "common/net/Client.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/DynamicCoroutinesPool.h"
#include "fdb/FDBConfig.h"
#include "meta_cache_directory/common/Protocol.h"

namespace hf3fs::meta_cache_directory::server {

class MetaCacheDirectoryConfig : public ConfigBase<MetaCacheDirectoryConfig> {
 public:
  // Node IDs hosting directory shards, in round-robin order. Every cache node
  // must use the same list: node list[i] hosts shard s for every s % size == i.
  CONFIG_ITEM(cache_nodes, std::vector<uint32_t>{}, [](auto &nodes) {
    return std::set<uint32_t>(nodes.begin(), nodes.end()).size() == nodes.size();
  });
  // Logical shards sharing one table and state machine. 1 keeps one table per
  // shard (production); larger values are a test facility that trades shard
  // isolation for memory: served shards alias the same words and share the
  // registration and client-identity budgets.
  CONFIG_ITEM(shards_per_table, uint64_t{1}, ConfigCheckers::checkPositive);
  CONFIG_HOT_UPDATED_ITEM(max_registrations, uint64_t{1000000}, ConfigCheckers::checkPositive);
  CONFIG_HOT_UPDATED_ITEM(max_clients, uint64_t{65536}, ConfigCheckers::checkPositive);
  CONFIG_OBJ(background_client, net::Client::Config);
  CONFIG_OBJ(mgmtd_client, hf3fs::client::MgmtdClientForServer::Config);
  CONFIG_OBJ(fdb, kv::fdb::FDBConfig);
  // Back off failed control transitions while the same loop keeps checking health.
  CONFIG_HOT_UPDATED_ITEM(control_retry_interval, 1_s, [](Duration value) { return value > 0_s; });
  // One lifecycle loop checks health and drives installation, retirement and
  // reactivation. Configuration changes wake its current wait.
  CONFIG_HOT_UPDATED_ITEM(control_check_interval, 1_s, [](Duration value) { return value > 0_s; });
  // Allowed delay beyond the check cadence without a successful health observation.
  CONFIG_HOT_UPDATED_ITEM(health_timeout, 30_s, [](Duration value) { return value > 0_s; });
  // Wait after retirement before reinstalling; initial startup does not wait.
  // Changes apply to elapsed standby time without restarting the timer or
  // revoking an issued install.
  CONFIG_HOT_UPDATED_ITEM(reactivation_delay, 5_min, [](Duration value) { return value >= 0_s; });
  CONFIG_HOT_UPDATED_ITEM(scan_interval, 1_s, [](Duration value) { return value > 0_s; });
  // Clients checked per state-lock hold; cleanup releases the lock and yields
  // between batches without delaying registration recovery to another round.
  CONFIG_HOT_UPDATED_ITEM(client_cleanup_batch, uint64_t{512}, ConfigCheckers::checkPositive);
  // Each logical shard scans independently. Bound parallel fence transactions
  // within one shard; ready batches have no inter-batch sleep.
  CONFIG_HOT_UPDATED_ITEM(scan_concurrency, uint64_t{4}, ConfigCheckers::checkPositive);
  // Bounds expired candidates per FDB batch and registrations per local lock
  // hold, including requeue. Only Token entries issue a barrier.
  CONFIG_HOT_UPDATED_ITEM(scan_batch, uint64_t{1024}, ConfigCheckers::checkPositive);
  CONFIG_HOT_UPDATED_ITEM(scan_stale_for, 10_s, [](Duration value) { return value > 0_s; });
  // Minimum interval between tombstone generation rotations. Each tombstone
  // survives at least one full interval; keep it above the clients' directory
  // RPC timeout plus queueing.
  CONFIG_HOT_UPDATED_ITEM(closed_retention, 10_s, [](Duration value) { return value > 0_s; });
  // How long a read-session report protects an inode. Meta's read_sessions.ttl must
  // match: GC refuses answers with a different TTL. A new instance answers queries
  // only after collecting for one TTL.
  CONFIG_ITEM(read_session_ttl, 6_min, [](Duration value) { return value >= 6_min && value < 1_s * (1ull << 31); });
  // Sweeps only reclaim memory; queries judge expiry themselves.
  CONFIG_HOT_UPDATED_ITEM(read_session_sweep_interval, 1_min, [](Duration value) { return value > 0_s; });
  // Read-session reports and queries run in this pool, not on the RPC processor
  // threads, so their per-inode table work never delays begin/finish. A full queue
  // refuses them; reporters retry and GC treats the inodes as unanswered. Pooled
  // requests skip the processor's admission check but still count toward its
  // in-flight total, so queue_size + coroutines_num must stay below the
  // processor's max_processing_requests_num (4096 by default; the queue takes about
  // half, leaving the rest to begin/finish/probe). Threads form groups of 8 fixed at
  // startup; a hot update must keep threads_num at least the group count.
  CONFIG_OBJ(read_session_pool, DynamicCoroutinesPool::Config, [](DynamicCoroutinesPool::Config &config) {
    config.set_threads_num(16);
    config.set_coroutines_num(32);
    config.set_queue_size(2048);
  });

 public:
  // Round-robin shard ownership: the node at position i of `cache_nodes` hosts
  // shards i, i + N, ... Empty when the node is not in the list.
  std::vector<uint32_t> ownedShards(uint32_t nodeId) const {
    const auto &nodes = cache_nodes();
    auto it = std::find(nodes.begin(), nodes.end(), nodeId);
    if (it == nodes.end()) return {};
    std::vector<uint32_t> shards;
    for (auto shard = static_cast<size_t>(it - nodes.begin()); shard < Layout::shardCount(); shard += nodes.size()) {
      shards.push_back(static_cast<uint32_t>(shard));
    }
    return shards;
  }

  // Physical tables for this node: owned shards are grouped in order, at most
  // shards_per_table logical shards per table. Every group is served by one
  // DirectoryShard and therefore one 512 MiB table.
  std::vector<std::vector<uint32_t>> ownedShardTables(uint32_t nodeId) const {
    auto owned = ownedShards(nodeId);
    const auto perTable = static_cast<size_t>(std::max<uint64_t>(shards_per_table(), 1));
    std::vector<std::vector<uint32_t>> tables;
    for (size_t first = 0; first < owned.size(); first += perTable) {
      const auto last = std::min(first + perTable, owned.size());
      tables.emplace_back(owned.begin() + first, owned.begin() + last);
    }
    return tables;
  }
};

}  // namespace hf3fs::meta_cache_directory::server
