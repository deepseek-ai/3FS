#pragma once

#include <span>
#include <vector>

#include "client/blob_kv/ChunkStore.h"
#include "client/blob_kv/ReadBinPacker.h"
#include "client/blob_kv/ReadPlanner.h"
#include "common/utils/Result.h"

namespace hf3fs::blob_kv {

/// One buffer round of physical reads.
///
/// This is the ownership boundary between the two read buffer lifetimes:
/// - scratchBuffers_ owns the registered buffers only until HDD dispatch and
///   commit finish;
/// - ReadRequestRuntime owns logical outputs across all rounds.
///
/// partIndices_[i] maps ops_[i] back to the outer ReadPartPlan whose bytes are
/// committed into the logical output after a successful physical read.
class ReadRound {
 public:
  static Result<ReadRound> create(std::span<const ReadPartPlan> parts,
                                  std::span<const ReadBinPlan> bins,
                                  std::vector<net::RDMABuf> scratchBuffers,
                                  std::vector<ReadRequestRuntime> &requests,
                                  GetResults &results);

  std::span<ChunkStore::ReadOpBuf> ops() { return ops_; }
  std::span<storage::client::IOBuffer> scratchBuffers() { return scratchBuffers_; }
  bool empty() const { return ops_.empty(); }

  /// Resolve a top-level not-dispatched error into per-request failures.
  /// Returns the number of physical operations affected for metrics.
  size_t failAll(std::span<const ReadPartPlan> parts, const Status &status, GetResults &results) const;

  /// Commit successful scratch ranges into cross-round logical outputs and
  /// record per-request failures. Returns one status code per failed physical
  /// operation for the caller's metrics.
  std::vector<status_code_t> commit(std::span<const ReadPartPlan> parts,
                                    std::vector<ReadRequestRuntime> &requests,
                                    GetResults &results);

 private:
  std::vector<storage::client::IOBuffer> scratchBuffers_;
  std::vector<ChunkStore::ReadOpBuf> ops_;
  std::vector<size_t> partIndices_;
};

}  // namespace hf3fs::blob_kv
