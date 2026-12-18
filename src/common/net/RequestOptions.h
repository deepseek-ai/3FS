#pragma once

#include <utility>

#include "common/serde/Serde.h"
#include "common/utils/Duration.h"
#include "common/utils/Size.h"

namespace hf3fs::net {

constexpr Duration kClientRequestDefaultTimeout = 1000_ms;
constexpr Duration kClientRequestLogLongRunningThreshold = 0_ms;
constexpr uint32_t kDefaultMaxRetryTimes = 1;

struct CompressionOptions {
  operator bool() const noexcept { return level; }
  bool enable(size_t size) const noexcept { return level && size >= threshold; }
  SERDE_STRUCT_FIELD(level, 0u);
  SERDE_STRUCT_FIELD(threshold, 0_B);
  // Compress only the message payload (the serialized request/response object) instead of the whole
  // MessagePacket. On the client this asks the server to send payload-compressed responses (see
  // serde::EssentialFlags::CompressPayload), which lets the server cache the compressed payload bytes
  // instead of compressing each per-request packet. Old servers ignore the flag and fall back to
  // whole-packet compression, so enabling this is always safe.
  SERDE_STRUCT_FIELD(payloadOnly, false);
};

struct UserRequestOptions {
  SERDE_STRUCT_FIELD(timeout, std::optional<Duration>{});
  SERDE_STRUCT_FIELD(sendRetryTimes, std::optional<uint32_t>{});
  SERDE_STRUCT_FIELD(compression, std::optional<CompressionOptions>{});
  SERDE_STRUCT_FIELD(logLongRunningThreshold, std::optional<Duration>{});
  SERDE_STRUCT_FIELD(reportMetrics, std::optional<bool>{});
  SERDE_STRUCT_FIELD(largeObjectSerialization, std::optional<bool>{});
  SERDE_STRUCT_FIELD(closeTransportOnTimeout, std::optional<bool>{});

 public:
  // Local-only observation for asynchronous ClientContext::call(). False means
  // the request was never handed to a transport; true is deliberately
  // conservative, including send failures and lost replies. The pointed-to
  // value must outlive the call. It is not serialized or retained by WriteItem.
  bool *mayHaveBeenSent = nullptr;
};

struct CoreRequestOptions {
  void merge(const UserRequestOptions &o) {
    if (o.timeout) {
      timeout = o.timeout.value();
    }
    if (o.sendRetryTimes) {
      sendRetryTimes = o.sendRetryTimes.value();
    }
    if (o.compression) {
      compression = o.compression.value();
    }
    if (o.logLongRunningThreshold) {
      logLongRunningThreshold = o.logLongRunningThreshold.value();
    }
    if (o.reportMetrics) {
      reportMetrics = o.reportMetrics.value();
    }
    if (o.largeObjectSerialization) {
      largeObjectSerialization = o.largeObjectSerialization.value();
    }
    if (o.closeTransportOnTimeout) {
      closeTransportOnTimeout = o.closeTransportOnTimeout.value();
    }
  }

  SERDE_STRUCT_FIELD(timeout, kClientRequestDefaultTimeout);
  SERDE_STRUCT_FIELD(sendRetryTimes, kDefaultMaxRetryTimes);
  SERDE_STRUCT_FIELD(compression, CompressionOptions{});
  SERDE_STRUCT_FIELD(enableRDMAControl, false);
  SERDE_STRUCT_FIELD(logLongRunningThreshold, kClientRequestLogLongRunningThreshold);
  SERDE_STRUCT_FIELD(reportMetrics, false);
  // When enabled, the serialization buffer is pre-allocated with the exact size required so that
  // serializing a large object avoids reallocation and the extra memory copies it incurs.
  SERDE_STRUCT_FIELD(largeObjectSerialization, false);
  // Whether a request timeout closes the underlying transport (IB QP). Legacy one-sided
  // RDMA needs this fence before client buffers can be reused. It can be disabled for
  // two-sided RPCs, or protocols with their own buffer protection (RDMA pull and storage
  // write/update with CHECK_RDMA_BUFFER). Late responses are dropped by the waiter, avoiding
  // reconnect storms. StorageMessenger derives and overrides this option per request,
  // including pure-message/inline exemptions; see its timeout policy and rollback switch.
  // Keeping the transport also skips timeout-driven address failure marking, but
  // checkConnections() still verifies liveness on every timeout.
  SERDE_STRUCT_FIELD(closeTransportOnTimeout, true);
};

}  // namespace hf3fs::net
