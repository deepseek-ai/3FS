#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "common/serde/Serde.h"
#include "common/utils/UtcTime.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/storage/Common.h"

namespace hf3fs::gc_worker::server {

enum class GcEventType {
  GC_DELETE,
};

struct GcWorkerEventTrace {
  SERDE_STRUCT_FIELD(nodeId, flat::NodeId{});
  SERDE_STRUCT_FIELD(eventType, GcEventType::GC_DELETE);
  SERDE_STRUCT_FIELD(chainId, flat::ChainId{});
  SERDE_STRUCT_FIELD(blobId, storage::ChunkId{});
  SERDE_STRUCT_FIELD(numDeleted, uint32_t{});
  // Metadata version used by the successful conditional remove. A late
  // GC_DELETE must not invalidate a new blob written under the same ID.
  SERDE_STRUCT_FIELD(etag, std::string{});

 public:
  // An ETag is opaque bytes, including embedded NUL and non-UTF-8 values.
  static std::vector<std::string> traceBinaryColumns() { return {"etag"}; }
};

}  // namespace hf3fs::gc_worker::server
