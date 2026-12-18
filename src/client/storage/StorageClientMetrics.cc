#include "client/storage/StorageClientMetrics.h"

namespace hf3fs::storage::client {
std::array<PaddedAtomicInt64, kMethodTypeCount> atomic_concurrent_user_calls{};
std::array<PaddedAtomicInt64, kMethodTypeCount> atomic_num_pending_ops{};
std::array<std::array<PaddedAtomicInt64, kXmitTypeCount>, kMethodTypeCount> atomic_inflight_requests{};

monitor::DistributionRecorder concurrent_user_calls{"storage_client.concurrent_user_calls"};
monitor::DistributionRecorder num_pending_ops{"storage_client.num_pending_ops"};
monitor::DistributionRecorder inflight_requests{"storage_client.inflight_requests"};
monitor::DistributionRecorder accessed_servers_per_user_call{"storage_client.accessed_servers_per_user_call"};
monitor::DistributionRecorder requests_per_user_call{"storage_client.requests_per_user_call"};
monitor::DistributionRecorder requests_per_server{"storage_client.requests_per_server"};
monitor::DistributionRecorder bytes_per_operation{"storage_client.bytes_per_operation"};
monitor::DistributionRecorder bytes_per_request{"storage_client.bytes_per_request"};
monitor::DistributionRecorder bytes_per_user_call{"storage_client.bytes_per_user_call"};
monitor::DistributionRecorder ops_per_request{"storage_client.ops_per_request"};
monitor::DistributionRecorder ops_per_user_call{"storage_client.ops_per_user_call"};
monitor::DistributionRecorder user_call_bw{"storage_client.user_call_bw"};
monitor::DistributionRecorder request_bw{"storage_client.request_bw"};

monitor::LatencyRecorder overall_latency{"storage_client.overall_latency"};
monitor::LatencyRecorder waiting_time{"storage_client.waiting_time"};
monitor::LatencyRecorder routing_latency{"storage_client.routing_latency"};
monitor::LatencyRecorder batching_latency{"storage_client.batching_latency"};
monitor::LatencyRecorder batch_queue_latency{"storage_client.batch_queue_latency"};
monitor::LatencyRecorder semaphore_latency{"storage_client.semaphore_latency"};
monitor::LatencyRecorder semaphore_latency_per_server{"storage_client.semaphore_latency_per_server"};
monitor::LatencyRecorder request_latency{"storage_client.request_latency"};
monitor::LatencyRecorder inflight_time{"storage_client.inflight_time"};
monitor::LatencyRecorder server_latency{"storage_client.server_latency"};
monitor::LatencyRecorder network_latency{"storage_client.network_latency"};

monitor::CountRecorder num_processed_chunks{"storage_client.num_processed_chunks", true /*reset*/};
monitor::CountRecorder num_completed_ops{"storage_client.num_completed_ops", true /*reset*/};
monitor::CountRecorder num_failed_ops{"storage_client.num_failed_ops", true /*reset*/};
monitor::CountRecorder num_retried_ops{"storage_client.num_retried_ops", true /*reset*/};
monitor::CountRecorder data_payload_bytes{"storage_client.data_payload_bytes", true /*reset*/};

monitor::CountRecorder num_processed_chunks_per_user{"storage_client.num_processed_chunks_per_user", true /*reset*/};
monitor::CountRecorder num_completed_ops_per_user{"storage_client.num_completed_ops_per_user", true /*reset*/};
monitor::CountRecorder num_failed_ops_per_user{"storage_client.num_failed_ops_per_user", true /*reset*/};
monitor::CountRecorder num_retried_ops_per_user{"storage_client.num_retried_ops_per_user", true /*reset*/};
monitor::CountRecorder data_payload_bytes_per_user{"storage_client.data_payload_bytes_per_user", true /*reset*/};

}  // namespace hf3fs::storage::client
