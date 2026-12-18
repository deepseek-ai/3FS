#pragma once

#include <folly/Utility.h>
#include <vector>

#include "common/net/ib/RDMABuf.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/ConstructLog.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "fbs/storage/Common.h"

namespace hf3fs::storage {

struct Components;

class RemoteChunkReader {
 public:
  RemoteChunkReader(Components &components)
      : components_(components) {}

  Result<Void> init() { return Void{}; }

  void beforeStop() { stopped_ = true; }

  bool isStopped() const { return stopped_; }

  Result<Void> stopAndJoin() { return Void{}; }

  CoTryTask<ChecksumInfo> read(const net::RDMABuf &buf,
                               std::span<const SourceChunk> chunks,
                               ServiceRequestContext &requestCtx);

 private:
  ConstructLog<"storage::RemoteChunkReader"> constructLog_;
  Components &components_;
  std::atomic<bool> stopped_ = false;
};

}  // namespace hf3fs::storage