#pragma once

#include <memory>
#include <mutex>
#include <string_view>

#include "common/utils/Duration.h"
#include "common/utils/FdWrapper.h"
#include "common/utils/Path.h"

namespace hf3fs::net {

// One inbound bandwidth bucket per local RDMA port. Keep the file linked in a
// host-local directory scoped to the current boot (e.g. /dev/shm) while clients run.
class NodeSharedRDMABandwidth {
 public:
  static Result<std::unique_ptr<NodeSharedRDMABandwidth>> open(const Path &directory,
                                                               std::string_view deviceName,
                                                               uint8_t portNum,
                                                               uint64_t lineRateBytesPerSec,
                                                               double ratio,
                                                               double burstSeconds,
                                                               bool participate = true);
  ~NodeSharedRDMABandwidth();

  // Hot joins pin the published policy even when the requested settings differ.
  // False means the join succeeded with different settings. A leave returns true
  // and preserves all outstanding reservations.
  Result<bool> setParticipating(bool participate, double ratio, double burstSeconds);

  // On success the bytes are charged. Wait the indicated duration before admission.
  // On timeout the bucket is unchanged. Rate zero denotes unlimited bandwidth.
  // Call only for requests admitted to the shared path. They may finish reserving
  // on this mapping after the client switches to local admission.
  std::optional<Duration> reserve(uint64_t bytes, Duration maxWait) const;

  // Publish a change to all attachments. Concurrent clients applying the same change
  // converge; a conflicting update returns an error without changing the shared policy.
  Result<Void> updatePolicy(double oldRatio, double oldBurstSeconds, double newRatio, double newBurstSeconds);

 private:
  struct State;
  NodeSharedRDMABandwidth(FdWrapper fd, State *state, uint64_t lineRateBytesPerSec, bool participating)
      : fd_(std::move(fd)),
        state_(state),
        lineRateBytesPerSec_(lineRateBytesPerSec),
        participating_(participating) {}

  FdWrapper fd_;
  State *state_;
  uint64_t lineRateBytesPerSec_;
  std::mutex updateMutex_;
  bool participating_;
};

}  // namespace hf3fs::net
