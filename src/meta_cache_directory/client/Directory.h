#pragma once

#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "common/utils/ConfigBase.h"
#include "meta_cache_directory/client/ReadBufferPool.h"
#include "meta_cache_directory/common/Protocol.h"
#include "meta_cache_directory/common/SerdeService.h"

namespace hf3fs::net {
class Client;
}  // namespace hf3fs::net

namespace hf3fs::meta_cache_directory::client {

// One registration on a logical shard. Results align with individual items;
// several items may refer to the same shard and complete independently.
struct Registration {
  ShardDescriptor descriptor;
  AttemptId attempt;
  std::vector<uint64_t> buckets;
  CommitFence commitFence;
};
// A failed begin still needs conservative completion unless the transport can
// prove the request was never handed off. Default to unknown for test doubles
// and implementations that cannot make that guarantee.
struct BeginResult {
  Result<Void> status = Void{};
  bool mayHaveRegistered = true;
};
// upperBound: definite commit version or a bound obtained from commitFence;
// empty when the attempt definitely did not commit.
struct Completion {
  ShardDescriptor descriptor;
  AttemptId attempt;
  std::optional<uint64_t> upperBound;
};

// One published word to read. `bucket` must belong to `descriptor->shard`. The
// descriptor is borrowed: the caller keeps it alive until the read call
// completes (the Validator pins its control snapshot for that long).
struct WordRead {
  const ShardDescriptor *descriptor = nullptr;
  uint64_t bucket = 0;
};

// The read sessions of one shard, for the instance named by `descriptor`.
struct ReadSessionBatch {
  ShardDescriptor descriptor;
  std::vector<uint64_t> inodes;
};

// The directory as seen by the client library. Every method is a batch whose
// results are aligned with its requests; the production implementation groups
// items by server address and issues one transfer per group. RPC mutations are
// idempotent by (instance, attempt, shard); reads only observe the published
// table.
class Directory {
 public:
  virtual ~Directory() = default;
  // Results preserve each group's status and send observation. An outer error
  // from another implementation leaves all registration outcomes unknown.
  virtual CoTryTask<std::vector<BeginResult>> beginBatch(std::vector<Registration> requests) = 0;
  // Finish preserves successful groups and reports transport/protocol errors
  // on the affected items, so callers can account for server-side recovery.
  // An outer error from an implementation still leaves all outcomes unknown.
  virtual CoTryTask<std::vector<Result<Void>>> finishBatch(std::vector<Completion> requests) = 0;
  // Reads the published word of every `reads[i]` into `words[i]` (the spans
  // have equal sizes, and both must outlive the call). Every slot is assigned:
  // a raw word (a version or LOCKED; callers decode it) or that read's error.
  // Local kConnectRetryable/kRDMANoBuf mean busy: bypass without a remote
  // failure report. Reads have no side effect, so every failure is reported per
  // word (a bucket outside the shard, a failed transfer of its server group):
  // one bad shard or NIC does not discard the others. Positions are neither
  // sorted nor deduplicated, and there is no cross-bucket snapshot: a large
  // request is split into waves that observe different instants.
  virtual CoTask<void> readWords(std::span<const WordRead> reads, std::span<Result<uint64_t>> words) = 0;
  // Liveness probe over the RPC path: each shard must be hosted by the node its
  // descriptor names, with a matching instance. Probes are readonly, so failures
  // are reported per item. A successful probe is the only health signal the
  // controller uses; the RDMA path is exercised by real reads.
  virtual CoTryTask<std::vector<Result<Void>>> probeBatch(std::vector<ShardDescriptor> descriptors) = 0;
  // Read sessions; results align with the batches. Reports are idempotent, so a
  // failed item can simply be sent again. Directories without read sessions
  // report kNotImplemented.
  virtual CoTryTask<std::vector<Result<Void>>> reportReadSessions(std::vector<ReadSessionBatch> batches) {
    co_return std::vector<Result<Void>>(batches.size(), makeError(StatusCode::kNotImplemented));
  }
  virtual CoTryTask<std::vector<Result<ReadSessionReply>>> queryReadSessions(std::vector<ReadSessionBatch> batches) {
    co_return std::vector<Result<ReadSessionReply>>(batches.size(), makeError(StatusCode::kNotImplemented));
  }
};

// Writes use the RPC client; reads use the same client's RDMA connection pool
// (one non-waiting pool lookup per server group, all WRs of a wave in one post).
// A single-word read takes a dedicated path without grouping bookkeeping.
class RpcDirectory final : public Directory {
 public:
  struct Config : ConfigBase<Config> {
    // Shared begin/finish/probe budget for each phase: connection acquisition
    // and response wait. All three RPCs are sent once, without transport retries.
    CONFIG_HOT_UPDATED_ITEM(timeout, 1_s, [](Duration v) { return v > 0_ns; });
    // Per RDMA batch, including WR admission wait. Expiration forces QP error,
    // then awaits terminal completions before releasing buffers. Acquiring the
    // connection and read-buffer slots never waits.
    CONFIG_HOT_UPDATED_ITEM(rdma_read_timeout, 2_s, [](Duration v) { return v > 0_ns; });
    CONFIG_OBJ(read_buffer, ReadBufferPool::Config);
  };
  static const Config kDefaultConfig;

  // `config` must outlive this object.
  explicit RpcDirectory(net::Client &rpc, const Config &config = kDefaultConfig);
  CoTryTask<std::vector<BeginResult>> beginBatch(std::vector<Registration> requests) override;
  CoTryTask<std::vector<Result<Void>>> finishBatch(std::vector<Completion> requests) override;
  CoTask<void> readWords(std::span<const WordRead> reads, std::span<Result<uint64_t>> words) override;
  CoTryTask<std::vector<Result<Void>>> probeBatch(std::vector<ShardDescriptor> descriptors) override;
  CoTryTask<std::vector<Result<Void>>> reportReadSessions(std::vector<ReadSessionBatch> batches) override;
  CoTryTask<std::vector<Result<ReadSessionReply>>> queryReadSessions(std::vector<ReadSessionBatch> batches) override;

 private:
  CoTask<void> readOne(const WordRead &read, Result<uint64_t> &word);
  CoTask<void> readMany(std::span<const WordRead> reads, std::span<Result<uint64_t>> words);

  net::Client &rpc_;
  const Config &config_;
  // Bound per-post bookkeeping while keeping many small slots in one batch.
  static constexpr size_t kBatchWords = 1024;
  ReadBufferPool buffers_;
};

}  // namespace hf3fs::meta_cache_directory::client
