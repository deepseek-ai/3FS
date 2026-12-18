#pragma once

#include <algorithm>
#include <cstdint>
#include <folly/Utility.h>
#include <folly/dynamic.h>
#include <folly/hash/Checksum.h>
#include <folly/json.h>
#include <folly/logging/Logger.h>
#include <folly/logging/xlog.h>
#include <limits>
#include <string_view>
#include <utility>
#include <vector>

#include "common/serde/Serde.h"
#include "common/utils/MagicEnum.hpp"
#include "common/utils/Path.h"
#include "common/utils/UtcTime.h"
#include "common/utils/Uuid.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/mgmtd/NodeInfo.h"
#include "fbs/storage/Common.h"

namespace hf3fs::ec_worker::server {
enum class EventType {
  Encode,
  Reconstruct,
  GC,
};

struct EcWorkerEventTrace {
  SERDE_STRUCT_FIELD(nodeId, flat::NodeId{});
  SERDE_STRUCT_FIELD(eventType, EventType::Encode);
  SERDE_STRUCT_FIELD(chainId, flat::ChainId{});
  SERDE_STRUCT_FIELD(blobId, storage::ChunkId{});
};
}  // namespace hf3fs::ec_worker::server