#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "client/blob_kv/BlobKVClient.h"
#include "client/blob_kv/lib/BlobKvLib.h"

namespace hf3fs::blob_kv::internal {

/// In-tree entry points on a `lib::Table` that are not part of the SDK; never installed.
struct TableAccess {
  struct GetResult {
    lib::GetResult result;
    // The value was read into the buffer attached by `PreparedBatchGet::setOutputBuffer`; `result.data` is empty.
    bool readIntoOutputBuffer = false;
  };

  /// `Table::batchGet` in two steps, for callers that allocate value buffers on their own
  /// thread between the SSD lookup and the HDD read. See `Client::prepareBatchGet`.
  static PreparedBatchGet prepareBatchGet(const lib::Table &table,
                                          std::span<const lib::GetRequest> reqs,
                                          bool metaOnly,
                                          std::optional<uint64_t> timeoutUs);
  static std::vector<GetResult> finishBatchGet(const lib::Table &table, PreparedBatchGet prepared);
};

}  // namespace hf3fs::blob_kv::internal
