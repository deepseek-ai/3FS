#include "client/storage/blob/Metrics.h"

#include "common/monitor/Recorder.h"

namespace hf3fs::storage::client::blob {
std::array<client::PaddedAtomicInt64, client::kMethodTypeCount> atomic_concurrent_user_calls{};

monitor::DistributionRecorder concurrent_user_calls{"blob_client.concurrent_user_calls"};
monitor::DistributionRecorder ops_per_user_call{"blob_client.ops_per_user_call"};
monitor::DistributionRecorder request_bw{"blob_client.request_bw"};
monitor::DistributionRecorder bytes_per_operation{"blob_client.bytes_per_operation"};
monitor::DistributionRecorder bytes_per_user_call{"blob_client.bytes_per_user_call"};

monitor::LatencyRecorder overall_latency{"blob_client.overall_latency"};

monitor::CountRecorder num_processed_blobs{"blob_client.num_processed_blobs", true};
monitor::CountRecorder num_completed_ops{"blob_client.num_completed_ops", true};
monitor::CountRecorder num_failed_ops{"blob_client.num_failed_ops", true};
monitor::CountRecorder num_retried_ops{"blob_client.num_retried_ops", true};
monitor::CountRecorder num_error_codes{"blob_client.num_error_codes", true};
monitor::CountRecorder num_retry_codes{"blob_client.num_retry_codes", true};
monitor::CountRecorder num_running_ops{"num_running_ops", false};

monitor::CountRecorder data_payload_bytes{"blob_client.data_payload_bytes", true};
monitor::CountRecorder num_processed_blobs_per_user{"blob_client.num_processed_blobs_per_user", true};
monitor::CountRecorder num_completed_ops_per_user{"blob_client.num_completed_ops_per_user", true};
monitor::CountRecorder num_failed_ops_per_user{"blob_client.num_failed_ops_per_user", true};
monitor::CountRecorder num_retried_ops_per_user{"blob_client.num_retried_ops_per_user", true};
monitor::CountRecorder num_error_codes_per_user{"blob_client.num_error_codes_per_user", true};
monitor::CountRecorder data_payload_bytes_per_user{"blob_client.data_payload_bytes_per_user", true};

monitor::CountRecorder num_readed_chunks{"blob_client.num_readed_chunks", true};
monitor::CountRecorder num_readed_chunk_bytes{"blob_client.num_readed_chunk_bytes", true};
monitor::CountRecorder num_read_chunk_failed{"blob_client.num_read_chunk_failed", true};
monitor::CountRecorder num_read_chunk_exists{"blob_client.num_read_chunk_exists", true};
monitor::CountRecorder num_read_chunk_not_found{"blob_client.num_read_chunk_not_found", true};

monitor::CountRecorder num_updated_chunks{"blob_client.num_updated_chunks", true};
monitor::CountRecorder num_updated_chunk_bytes{"blob_client.num_updated_chunk_bytes", true};
monitor::CountRecorder num_update_chunk_failed{"blob_client.num_update_chunk_failed", true};

monitor::CountRecorder num_listed_chunks{"blob_client.num_listed_chunks", true};

monitor::CountRecorder num_read_cr{"blob_client.num_read_cr", true};
monitor::CountRecorder num_data_exists{"blob_client.num_data_exists", true};
monitor::CountRecorder num_meta_exists{"blob_client.num_meta_exists", true};
monitor::CountRecorder num_gc_exists{"blob_client.num_gc_exists", true};

monitor::CountRecorder num_read_ec{"blob_client.num_read_ec", true};
monitor::CountRecorder num_ec_reconstruct{"blob_client.num_ec_reconstruct", true};
monitor::CountRecorder num_ec_cannot_reconstruct{"blob_client.num_ec_cannot_reconstruct", true};
monitor::DistributionRecorder ec_reconstruct_read_bytes{"blob_client.ec_reconstruct_read_bytes"};
monitor::DistributionRecorder ec_reconstruct_read_overhead_bytes{"blob_client.ec_reconstruct_read_overhead_bytes"};
monitor::DistributionRecorder ec_reconstruct_read_chunks{"blob_client.ec_reconstruct_read_chunks"};
monitor::DistributionRecorder ec_reconstruct_read_overhead_chunks{"blob_client.ec_reconstruct_read_overhead_chunks"};

monitor::CountRecorder read_cr_bytes{"blob_client.read_cr_bytes", true};
monitor::CountRecorder read_ec_bytes{"blob_client.read_ec_bytes", true};

monitor::CountRecorder num_fast_read_ops{"blob_client.num_fast_read_ops", true};
monitor::CountRecorder num_fast_read_completed{"blob_client.num_fast_read_completed", true};
monitor::CountRecorder num_fast_read_fallback{"blob_client.num_fast_read_fallback", true};

monitor::CountRecorder num_write_ec{"blob_client.num_write_ec", true};
monitor::CountRecorder num_lock_blob_failed{"blb_client.num_lock_blob_failed", true};
monitor::CountRecorder write_ec_read_bytes{"blob_client.write_ec_read_bytes", true};

monitor::CountRecorder num_gc_started{"blob_client.num_gc_started", true};
monitor::CountRecorder num_remove_fragments_failed{"blob_client.num_remove_fragments_failed", true};

monitor::CountRecorder num_removed_cr_blobs{"blob_client.num_removed_cr_blobs", true};
monitor::CountRecorder num_removed_ec_blobs{"blob_client.num_removed_ec_blobs", true};
monitor::CountRecorder num_empty_removes{"blob_client.num_empty_removes", true};
monitor::CountRecorder num_remove_conflict_retry{"blob_client.num_remove_conflict_retry", true};
monitor::CountRecorder num_remove_blob_not_cleaned{"blob_client.num_remove_blob_not_cleaned", true};

monitor::CountRecorder encode_interrput{"blob_client.encode_interrput"};

monitor::CountRecorder direct_write_ec_bytes{"blob_client.direct_write_ec_bytes"};
monitor::CountRecorder direct_write_ec_blobs{"blob_client.direct_write_ec_chunks"};
monitor::CountRecorder direct_write_ec_conflicts{"blob_client.direct_write_ec_conflicts", true};

}  // namespace hf3fs::storage::client::blob