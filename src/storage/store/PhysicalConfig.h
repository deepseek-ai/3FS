#pragma once

#include "common/serde/Serde.h"
#include "common/utils/Path.h"

namespace hf3fs::storage {

// Physical configuration of the storage target. Store in `target.toml`.
static inline constexpr auto kPhysicalConfigFileName = "target.toml";

class PhysicalConfig {
  SERDE_STRUCT_FIELD(path, Path{});
  SERDE_STRUCT_FIELD(target_id, uint64_t{});
  SERDE_STRUCT_FIELD(block_device_uuid, std::string{});
  SERDE_STRUCT_FIELD(allow_disk_without_uuid, false);

  SERDE_STRUCT_FIELD(chain_id, uint32_t{});
  // Missing on old file-backed targets. Only an explicit true permits loading.
  SERDE_STRUCT_FIELD(only_chunk_engine, false);
  SERDE_STRUCT_FIELD(engine_id, uint32_t{});
  SERDE_STRUCT_FIELD(max_disk_space_usage_ratio, 1.0);

 public:
  uint32_t prefix() const { return engine_id == 0 ? chain_id : engine_id; }
};

}  // namespace hf3fs::storage
