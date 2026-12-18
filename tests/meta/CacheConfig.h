#pragma once

#include "meta/base/Config.h"

namespace hf3fs::meta::server {

// A small meta cache configuration: both caches get the same budget and
// shards. Listing blocks of at most three names by default make ordinary
// listings cross several blocks.
struct TestCacheConfig : MetaCacheConfig {
  static constexpr size_t kListPageSize = 3;
  explicit TestCacheConfig(size_t capacityBytes = 1 << 20, size_t shards = 4, size_t listPageSize = kListPageSize) {
    set_capacity_bytes(capacityBytes);
    set_shards(shards);
    set_list_capacity_bytes(capacityBytes);
    set_list_shards(shards);
    set_list_page_size(listPageSize);
  }
};

}  // namespace hf3fs::meta::server
