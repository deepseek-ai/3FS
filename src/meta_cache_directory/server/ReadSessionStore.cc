#include "meta_cache_directory/server/ReadSessionStore.h"

#include <chrono>

#include "common/monitor/Recorder.h"

namespace hf3fs::meta_cache_directory::server {
namespace {
monitor::CountRecorder reportedInodes("meta_cache_directory.server.read_session_reported");
monitor::CountRecorder queriedInodes("meta_cache_directory.server.read_session_queried");
monitor::CountRecorder notReady("meta_cache_directory.server.read_session_not_ready");
monitor::ValueRecorder entries("meta_cache_directory.server.read_session_entries", std::nullopt, false, true);
monitor::ValueRecorder allocatedBytes("meta_cache_directory.server.read_session_allocated_bytes",
                                      std::nullopt,
                                      false,
                                      true);

int64_t ceilSeconds(BootTime time) { return std::chrono::ceil<std::chrono::seconds>(time.time_since_epoch()).count(); }
int64_t floorSeconds(BootTime time) {
  return std::chrono::floor<std::chrono::seconds>(time.time_since_epoch()).count();
}
// Whole BootClock seconds, rounded up so protection never ends early.
uint32_t receiptStamp(BootTime now) { return static_cast<uint32_t>(ceilSeconds(now)); }
}  // namespace

ReadSessionStore::ReadSessionStore(std::vector<uint32_t> shards, Duration ttl)
    : ttlSeconds_(static_cast<uint32_t>(std::chrono::ceil<std::chrono::seconds>(ttl).count())) {
  for (auto shard : shards) shards_.emplace(shard, std::make_unique<Shard>());
}

Result<ReadSessionStore::Shard *> ReadSessionStore::find(uint32_t shard) {
  auto it = shards_.find(shard);
  if (it == shards_.end()) return makeError(RPCCode::kRequestRefused, "read-session shard is not hosted on this node");
  return it->second.get();
}

Result<Void> ReadSessionStore::validate(uint32_t shard, std::span<const uint64_t> inodes) {
  for (auto inode : inodes) {
    if (inode > ReadSessionLayout::kMaxId || ReadSessionLayout::shardOf(inode) != shard)
      return makeError(StatusCode::kInvalidArg, "read-session inode does not belong to the shard");
  }
  return Void{};
}

void ReadSessionStore::observe(Shard &shard, const Uuid &instance, BootTime now) {
  if (shard.instance != instance) {
    shard.instance = instance;
    shard.since = now;
  }
  if (!shard.table) shard.table = std::make_unique<ReadSessionTable>(ttlSeconds_);
}

Result<Void> ReadSessionStore::report(uint32_t shardId,
                                      const Uuid &instance,
                                      std::span<const uint64_t> inodes,
                                      BootTime now) {
  auto shard = find(shardId);
  RETURN_ON_ERROR(shard);
  RETURN_ON_ERROR(validate(shardId, inodes));
  ReadSessionTable *table = nullptr;
  {
    std::lock_guard lock((*shard)->mutex);
    observe(**shard, instance, now);
    table = (*shard)->table.get();
  }
  // The table lives as long as this store; its stripes serialize the updates.
  table->record(inodes, receiptStamp(now));
  reportedInodes.addSample(inodes.size());
  return Void{};
}

bool ReadSessionStore::held(uint32_t stamp, BootTime now) const {
  return now < BootTime(std::chrono::seconds(int64_t(stamp) + ttlSeconds_));
}

Result<ReadSessionReply> ReadSessionStore::query(uint32_t shardId,
                                                 const Uuid &instance,
                                                 std::span<const uint64_t> inodes,
                                                 BootTime now) {
  auto shard = find(shardId);
  RETURN_ON_ERROR(shard);
  RETURN_ON_ERROR(validate(shardId, inodes));
  ReadSessionTable *table = nullptr;
  {
    std::lock_guard lock((*shard)->mutex);
    observe(**shard, instance, now);
    if (now < (*shard)->since + std::chrono::seconds(ttlSeconds_)) {
      notReady.addSample(1);
      return makeError(MetaCode::kReadSessionNotReady, "read-session collection window is incomplete");
    }
    table = (*shard)->table.get();
  }
  ReadSessionReply reply;
  reply.ttlSeconds = ttlSeconds_;
  reply.states.reserve(inodes.size());
  for (auto inode : inodes) {
    auto stamp = table->find(inode);
    reply.states.push_back(stamp && held(*stamp, now) ? ReadSessionState::kHeld : ReadSessionState::kIdle);
  }
  queriedInodes.addSample(inodes.size());
  return reply;
}

ReadSessionTable::Usage ReadSessionStore::sweep(BootTime now) {
  const auto stamp = static_cast<uint32_t>(floorSeconds(now));
  ReadSessionTable::Usage total;
  for (auto &[id, shard] : shards_) {
    ReadSessionTable *table = nullptr;
    {
      std::lock_guard lock(shard->mutex);
      table = shard->table.get();
    }
    if (!table) continue;
    auto usage = table->sweep(stamp);
    total.entries += usage.entries;
    total.bytes += usage.bytes;
  }
  // Shards and stripes are swept one at a time; this is not a simultaneous snapshot.
  entries.set(total.entries);
  allocatedBytes.set(total.bytes);
  return total;
}

}  // namespace hf3fs::meta_cache_directory::server
