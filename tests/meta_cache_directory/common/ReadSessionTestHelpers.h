#pragma once

#include <cstdint>
#include <vector>

#include "meta_cache_directory/common/ReadSessionLayout.h"

namespace hf3fs::meta_cache_directory::test {

// The first `count` real inode ids owned by `shard`, starting at the allocator's first id.
inline std::vector<uint64_t> readSessionIdsOf(uint32_t shard, size_t count) {
  std::vector<uint64_t> ids;
  for (uint64_t id = 0x1000; ids.size() < count; ++id) {
    if (ReadSessionLayout::shardOf(id) == shard) ids.push_back(id);
  }
  return ids;
}

}  // namespace hf3fs::meta_cache_directory::test
