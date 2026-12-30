#pragma once

#include <atomic>
#include <folly/Function.h>

#include "client/storage/StorageMessenger.h"
#include "common/net/Client.h"
#include "common/net/ib/RDMABuf.h"
#include "common/utils/ConfigBase.h"
#include "fbs/storage/Common.h"
#include "storage/update/UpdateJob.h"

namespace hf3fs::storage {

struct Components;
struct Target;

class ReliableForwarding {
 public:
  struct Config : ConfigBase<Config> {
    CONFIG_HOT_UPDATED_ITEM(retry_first_wait, 100_ms);
    CONFIG_HOT_UPDATED_ITEM(retry_max_wait, 1000_ms);
    CONFIG_HOT_UPDATED_ITEM(retry_total_time, 60_s);
    CONFIG_HOT_UPDATED_ITEM(max_inline_forward_bytes, Size{});
    // Confirm each forwarded RPC is pending before successor updates, including inline writes and removes.
    // For RDMA writes, the check also validates the completed buffer copy. Inherited flags stay enabled.
    CONFIG_HOT_UPDATED_ITEM(enable_write_rdma_buffer_check, false);
  };

  ReliableForwarding(const Config &config, Components &components)
      : config_(config),
        components_(components) {}

  Result<Void> init();

  void beforeStop() { stopped_ = true; }

  Result<Void> stopAndJoin();

  static bool shouldDiscardWrites(uint32_t code) {
    return code == StorageCode::kChunkAccessTimestampMismatch || code == StorageClientCode::kNoSpace;
  }

  CoTask<IOResult> forwardWithRetry(ServiceRequestContext &requestCtx,
                                    const UpdateReq &req,
                                    TargetPtr &target,
                                    CommitContext &commitCtx,
                                    bool allowOutdatedChainVer = true,
                                    std::optional<Duration> totalTime = std::nullopt);

  CoTryTask<void> retryResyncChunk(const Target &target,
                                   const std::atomic<bool> &workerStopping,
                                   folly::Function<CoTryTask<void>()> attempt);

  CoTask<IOResult> forward(const UpdateReq &req,
                           uint32_t retryCount,
                           TargetPtr &target,
                           CommitContext &commitCtx,
                           std::chrono::milliseconds timeout);

  CoTask<IOResult> doForward(const UpdateReq &req,
                             uint32_t retryCount,
                             const Target &target,
                             CommitContext &commitCtx,
                             std::chrono::milliseconds timeout);

 private:
  ConstructLog<"storage::ReliableForwarding"> constructLog_;
  const Config &config_;
  Components &components_;
  std::atomic<bool> stopped_ = false;
};

}  // namespace hf3fs::storage
