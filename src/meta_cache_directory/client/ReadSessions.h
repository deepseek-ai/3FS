#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "meta_cache_directory/client/ControlView.h"
#include "meta_cache_directory/client/Directory.h"
#include "meta_cache_directory/common/ReadSessionLayout.h"

namespace hf3fs::meta_cache_directory::client {

// Routes read-session reports and queries to the directory instance that owns
// each inode's shard (ReadSessionLayout), as named by one control snapshot.
//
// Reports skip shards without a directory (BYPASS): nothing could answer for
// them, and queries for those shards fail anyway. Any other shard failure fails
// the report so the client can try again. Queries never guess: an inode whose
// shard is unavailable, still collecting, answered with another TTL or sent a
// malformed reply has no answer. Ids must not exceed ReadSessionLayout::kMaxId.
class ReadSessionClient {
 public:
  ReadSessionClient(Directory &directory, ControlView &view)
      : directory_(directory),
        view_(view) {}

  CoTryTask<void> report(std::span<const uint64_t> inodes);

  struct Answers {
    // Aligned with the queried inodes; nullopt when the owner could not answer.
    std::vector<std::optional<ReadSessionState>> states;
    // The first failure, when some inode has no answer.
    std::optional<Status> firstError;
  };
  // `ttlSeconds` is the caller's TTL; replies with another TTL are rejected.
  CoTask<Answers> query(std::span<const uint64_t> inodes, uint32_t ttlSeconds);

 private:
  struct Group {
    ShardDescriptor descriptor;
    std::vector<uint64_t> inodes;
    std::vector<size_t> positions;
  };
  // Groups inodes by shard. Shards without a valid permit fail with `missing`;
  // BYPASS shards are collected in `bypassed`.
  std::vector<Group> group(std::span<const uint64_t> inodes,
                           std::vector<size_t> &missing,
                           std::vector<size_t> &bypassed) const;

  Directory &directory_;
  ControlView &view_;
};

}  // namespace hf3fs::meta_cache_directory::client
