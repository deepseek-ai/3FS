#pragma once

#include <array>

#include "client/storage/StorageClient.h"

namespace hf3fs::storage::client {

/** Performance metrics */

enum class XmitType : uint8_t { RDMA = 0, Inline = 1, Mixed = 2, COUNT = 3 };

inline constexpr size_t kMethodTypeCount = static_cast<size_t>(StorageClient::MethodType::METHOD_COUNT);
inline constexpr size_t kXmitTypeCount = static_cast<size_t>(XmitType::COUNT);

struct alignas(64) PaddedAtomicInt64 {
  std::atomic_int64_t value{0};
};

extern std::array<PaddedAtomicInt64, kMethodTypeCount> atomic_concurrent_user_calls;
extern std::array<PaddedAtomicInt64, kMethodTypeCount> atomic_num_pending_ops;
extern std::array<std::array<PaddedAtomicInt64, kXmitTypeCount>, kMethodTypeCount> atomic_inflight_requests;

extern monitor::DistributionRecorder concurrent_user_calls;
extern monitor::DistributionRecorder num_pending_ops;
extern monitor::DistributionRecorder inflight_requests;
extern monitor::DistributionRecorder accessed_servers_per_user_call;
extern monitor::DistributionRecorder requests_per_user_call;
extern monitor::DistributionRecorder requests_per_server;
extern monitor::DistributionRecorder bytes_per_operation;
extern monitor::DistributionRecorder bytes_per_request;
extern monitor::DistributionRecorder bytes_per_user_call;
extern monitor::DistributionRecorder ops_per_request;
extern monitor::DistributionRecorder ops_per_user_call;
extern monitor::DistributionRecorder user_call_bw;
extern monitor::DistributionRecorder request_bw;

extern monitor::LatencyRecorder overall_latency;
extern monitor::LatencyRecorder waiting_time;
extern monitor::LatencyRecorder routing_latency;
extern monitor::LatencyRecorder batching_latency;
extern monitor::LatencyRecorder batch_queue_latency;
extern monitor::LatencyRecorder semaphore_latency;
extern monitor::LatencyRecorder semaphore_latency_per_server;
extern monitor::LatencyRecorder request_latency;
extern monitor::LatencyRecorder inflight_time;
extern monitor::LatencyRecorder server_latency;
extern monitor::LatencyRecorder network_latency;

extern monitor::CountRecorder num_processed_chunks;
extern monitor::CountRecorder num_completed_ops;
extern monitor::CountRecorder num_failed_ops;
extern monitor::CountRecorder num_retried_ops;
extern monitor::CountRecorder data_payload_bytes;

extern monitor::CountRecorder num_processed_chunks_per_user;
extern monitor::CountRecorder num_completed_ops_per_user;
extern monitor::CountRecorder num_failed_ops_per_user;
extern monitor::CountRecorder num_retried_ops_per_user;
extern monitor::CountRecorder data_payload_bytes_per_user;

}  // namespace hf3fs::storage::client
