#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

#include "common/utils/Duration.h"
#include "common/utils/Result.h"
#include "common/utils/UtcTime.h"
#include "common/utils/Uuid.h"
#include "meta_cache_directory/common/SerdeService.h"
#include "meta_cache_directory/server/ReadSessionTable.h"

namespace hf3fs::meta_cache_directory::server {

// Read sessions of the logical shards hosted by this process. A shard's table is
// allocated on its first request (report or query) and survives instance changes: entries carry
// their own receipt times, so older evidence only extends protection.
//
// Meta forwards reports to the instance named by the shard's control record.
// An instance therefore holds every report of the last TTL only after it has
// been named for a full TTL; until then queries return kReadSessionNotReady.
// The window opens when this process first sees a request for the instance,
// which is no earlier than the record naming it: never too early, possibly late.
//
// Callers check that the instance is the one this process serves.
class ReadSessionStore {
 public:
  ReadSessionStore(std::vector<uint32_t> shards, Duration ttl);

  Result<Void> report(uint32_t shard, const Uuid &instance, std::span<const uint64_t> inodes, BootTime now);
  Result<ReadSessionReply> query(uint32_t shard, const Uuid &instance, std::span<const uint64_t> inodes, BootTime now);
  ReadSessionTable::Usage sweep(BootTime now);

 private:
  struct Shard {
    std::mutex mutex;  // guards instance, since and table creation
    Uuid instance = Uuid::zero();
    BootTime since{};
    std::unique_ptr<ReadSessionTable> table;
  };

  Result<Shard *> find(uint32_t shard);
  static Result<Void> validate(uint32_t shard, std::span<const uint64_t> inodes);
  // Opens a new collection window when the instance changes.
  void observe(Shard &shard, const Uuid &instance, BootTime now);
  // Whether a report received at `stamp` still protects its inode at `now`.
  bool held(uint32_t stamp, BootTime now) const;

  const uint32_t ttlSeconds_;
  std::map<uint32_t, std::unique_ptr<Shard>> shards_;
};

}  // namespace hf3fs::meta_cache_directory::server
