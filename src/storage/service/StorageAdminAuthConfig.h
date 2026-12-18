#pragma once

#include "common/utils/ConfigBase.h"

namespace hf3fs::storage {

class StorageAdminAuthConfig : public ConfigBase<StorageAdminAuthConfig> {
  // Enable after all mgmtd nodes and management callers support user authentication.
  // Registered storage peer IPs are trusted; other callers require a valid admin token.
  CONFIG_HOT_UPDATED_ITEM(enabled, false);
  CONFIG_HOT_UPDATED_ITEM(timeout, 5_s, [](Duration value) { return value > Duration::zero(); });
  CONFIG_HOT_UPDATED_ITEM(max_concurrency, 16u, [](uint32_t value) { return value > 0 && value <= 4096; });
};

}  // namespace hf3fs::storage
