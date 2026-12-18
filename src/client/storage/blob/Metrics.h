#pragma once
#include <array>
#include <atomic>

#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientMetrics.h"
#include "common/monitor/Recorder.h"
#include "common/monitor/ScopedMetricsWriter.h"

namespace hf3fs::storage::client::blob {

extern std::array<client::PaddedAtomicInt64, client::kMethodTypeCount> atomic_concurrent_user_calls;

extern monitor::DistributionRecorder concurrent_user_calls;
extern monitor::DistributionRecorder ops_per_user_call;
extern monitor::DistributionRecorder request_bw;
extern monitor::DistributionRecorder bytes_per_operation;
extern monitor::DistributionRecorder bytes_per_user_call;

extern monitor::LatencyRecorder overall_latency;

extern monitor::CountRecorder num_processed_blobs;
extern monitor::CountRecorder num_completed_ops;
extern monitor::CountRecorder num_failed_ops;
extern monitor::CountRecorder num_retried_ops;
extern monitor::CountRecorder num_error_codes;
extern monitor::CountRecorder num_retry_codes;
extern monitor::CountRecorder num_running_ops;

extern monitor::CountRecorder num_processed_blobs_per_user;
extern monitor::CountRecorder num_completed_ops_per_user;
extern monitor::CountRecorder num_failed_ops_per_user;
extern monitor::CountRecorder num_retried_ops_per_user;
extern monitor::CountRecorder num_error_codes_per_user;

extern monitor::CountRecorder data_payload_bytes;
extern monitor::CountRecorder data_payload_bytes_per_user;

extern monitor::CountRecorder num_readed_chunks;
extern monitor::CountRecorder num_readed_chunk_bytes;
extern monitor::CountRecorder num_read_chunk_failed;
extern monitor::CountRecorder num_read_chunk_exists;
extern monitor::CountRecorder num_read_chunk_not_found;

extern monitor::CountRecorder num_updated_chunks;
extern monitor::CountRecorder num_updated_chunk_bytes;
extern monitor::CountRecorder num_update_chunk_failed;

extern monitor::CountRecorder num_listed_chunks;

extern monitor::CountRecorder num_read_cr;
extern monitor::CountRecorder num_data_exists;
extern monitor::CountRecorder num_meta_exists;
extern monitor::CountRecorder num_gc_exists;

extern monitor::CountRecorder num_read_ec;
extern monitor::CountRecorder num_ec_reconstruct;
extern monitor::CountRecorder num_ec_cannot_reconstruct;
extern monitor::DistributionRecorder ec_reconstruct_read_bytes;
extern monitor::DistributionRecorder ec_reconstruct_read_overhead_bytes;
extern monitor::DistributionRecorder ec_reconstruct_read_chunks;
extern monitor::DistributionRecorder ec_reconstruct_read_overhead_chunks;

extern monitor::CountRecorder read_cr_bytes;
extern monitor::CountRecorder read_ec_bytes;

extern monitor::CountRecorder num_fast_read_ops;
extern monitor::CountRecorder num_fast_read_completed;
extern monitor::CountRecorder num_fast_read_fallback;

extern monitor::CountRecorder num_write_ec;
extern monitor::CountRecorder num_lock_blob_failed;
extern monitor::CountRecorder write_ec_read_bytes;

extern monitor::CountRecorder num_gc_started;
extern monitor::CountRecorder num_remove_fragments_failed;

extern monitor::CountRecorder num_removed_cr_blobs;
extern monitor::CountRecorder num_removed_ec_blobs;
extern monitor::CountRecorder num_empty_removes;
extern monitor::CountRecorder num_remove_conflict_retry;
extern monitor::CountRecorder num_remove_blob_not_cleaned;

extern monitor::CountRecorder encode_interrput;

extern monitor::CountRecorder direct_write_ec_bytes;
extern monitor::CountRecorder direct_write_ec_blobs;
extern monitor::CountRecorder direct_write_ec_conflicts;
}  // namespace hf3fs::storage::client::blob