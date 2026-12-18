#pragma once

#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "meta_cache_directory/server/DirectoryShard.h"
#include "meta_cache_directory/server/ReadSessionStore.h"
#include "tests/meta_cache_directory/common/DirectoryTestHelpers.h"
#include "tests/meta_cache_directory/common/ShardMemory.h"

namespace hf3fs::meta_cache_directory::test {

// One in-process directory instance: the production CPU registration state
// machine over a sparse ShardMemory table, read and probed without RDMA. The
// served shards alias in the table (the multi-shard DirectoryShard form), which
// is conservative but never unsafe. begin/finish are left to the subclasses,
// which is where tests inject faults.
class ShardMemoryDirectory : public ItemwiseDirectory {
 public:
  ShardMemoryDirectory(std::span<const uint32_t> shards, size_t maxClients)
      : memory(shards.empty() ? 0 : shards.front()),
        descriptor(memory.descriptor),
        shards_(shards.begin(), shards.end()),
        engine_(std::make_unique<server::DirectoryShard>(memory.descriptorsFor(shards),
                                                         memory.words(),
                                                         1000000,
                                                         maxClients)),
        readSessions_(std::make_unique<server::ReadSessionStore>(shards_, 6_min)) {}
  ~ShardMemoryDirectory() override { engine_.reset(); }

  // Descriptor of a served shard; `descriptor` is the first one.
  ShardDescriptor descriptorOf(uint32_t shard) const { return engine_->descriptor(shard); }
  server::DirectoryShard &engine() { return *engine_; }

  CoTryTask<std::vector<uint64_t>> read(const ShardDescriptor &target, std::vector<uint64_t> buckets) override {
    if (unavailable || !engine_->checkInstance(target.shard, target.instanceId)) co_return makeError(RPCCode::kTimeout);
    ++reads;
    wordsRead += buckets.size();
    std::vector<uint64_t> values;
    values.reserve(buckets.size());
    for (auto bucket : buckets) {
      if (bucket >= Layout::bucketCount() || Layout::shardFor(bucket) != target.shard)
        co_return makeError(StatusCode::kInvalidArg, "cache directory bucket does not belong to the shard");
      values.push_back(memory.read(bucket));
    }
    co_return values;
  }
  CoTryTask<Void> probe(const ShardDescriptor &target) override {
    if (unavailable || !engine_->checkInstance(target.shard, target.instanceId)) co_return makeError(RPCCode::kTimeout);
    co_return Void{};
  }
  CoTryTask<void> recover(ControlStore &store) {
    co_return co_await engine_->recover(store, descriptor.shard, 0_ns, 30_s, 256);
  }

  // Read sessions as the RPC service serves them, on the injectable `clock`.
  CoTryTask<std::vector<Result<Void>>> reportReadSessions(std::vector<client::ReadSessionBatch> batches) override {
    co_return serveReadSessions<Void>(batches, &server::ReadSessionStore::report);
  }
  CoTryTask<std::vector<Result<ReadSessionReply>>> queryReadSessions(
      std::vector<client::ReadSessionBatch> batches) override {
    ++readSessionQueries;
    auto results = serveReadSessions<ReadSessionReply>(batches, &server::ReadSessionStore::query);
    if (results && corruptReadSessionStates) {
      for (auto &result : *results) {
        if (result) std::ranges::fill(result->states, static_cast<ReadSessionState>(2));
      }
    }
    co_return results;
  }
  // Replaces the read sessions with an empty store using `ttl`.
  void resetReadSessions(Duration ttl) { readSessions_ = std::make_unique<server::ReadSessionStore>(shards_, ttl); }

  uint64_t word(uint64_t bucket) const { return memory.read(bucket); }
  // Tests publish a version directly, as a write from another process would.
  void publish(uint64_t bucket, uint64_t value) { memory.write(bucket, value); }
  void setWord(uint64_t bucket, uint64_t value) { memory.write(bucket, value); }

  ShardMemory memory;
  const ShardDescriptor &descriptor;
  std::atomic<bool> unavailable = false;
  std::atomic<size_t> reads = 0;      // item-level read calls
  std::atomic<size_t> wordsRead = 0;  // words over all read calls
  std::atomic<size_t> readSessionQueries = 0;
  // Replies carry a state this release does not define, as a malformed peer would.
  std::atomic<bool> corruptReadSessionStates = false;
  std::function<BootTime()> clock = [] { return BootClock::now(); };

 protected:
  template <typename T, typename Op>
  Result<std::vector<Result<T>>> serveReadSessions(const std::vector<client::ReadSessionBatch> &batches, Op op) {
    if (unavailable) return makeError(RPCCode::kTimeout);
    std::vector<Result<T>> results;
    for (const auto &batch : batches) {
      auto checked = engine_->checkInstance(batch.descriptor.shard, batch.descriptor.instanceId);
      if (!checked) {
        results.push_back(makeError(checked.error()));
        continue;
      }
      results.push_back(
          (readSessions_.get()->*op)(batch.descriptor.shard, batch.descriptor.instanceId, batch.inodes, clock()));
    }
    return results;
  }

  std::vector<uint32_t> shards_;
  std::unique_ptr<server::DirectoryShard> engine_;
  std::unique_ptr<server::ReadSessionStore> readSessions_;
};

// A single shard with RPC fault injection around begin/finish.
class MemoryDirectory final : public ShardMemoryDirectory {
 public:
  explicit MemoryDirectory(uint32_t shard = 0, size_t maxClients = 65536)
      : ShardMemoryDirectory(std::vector{shard}, maxClients) {}

  CoTryTask<std::vector<uint64_t>> read(const ShardDescriptor &target, std::vector<uint64_t> buckets) override {
    auto result = co_await ShardMemoryDirectory::read(target, std::move(buckets));
    if (result && afterRead) {
      // Consume before invoking: a hook can issue another directory read.
      auto hook = std::exchange(afterRead, {});
      hook();
    }
    co_return result;
  }

  CoTryTask<Void> begin(const ShardDescriptor &target,
                        const AttemptId &attempt,
                        const std::vector<uint64_t> &buckets,
                        const CommitFence &commitFence) override {
    if (unavailable) co_return makeError(RPCCode::kTimeout);
    ++beginCalls;
    if (beforeBegin) beforeBegin();
    auto result = engine_->begin(target.shard, target.instanceId, attempt, buckets, commitFence);
    CO_RETURN_ON_ERROR(result);
    lastAttempt = attempt;
    lastCommitFence = commitFence;
    if (afterBegin) afterBegin();
    if (std::exchange(loseBeginReply, false)) co_return makeError(RPCCode::kTimeout, "begin ACK lost");
    co_return Void{};
  }
  CoTryTask<Void> finish(const ShardDescriptor &target,
                         const AttemptId &attempt,
                         std::optional<uint64_t> upperBound) override {
    if (unavailable) co_return makeError(RPCCode::kTimeout);
    ++finishCalls;
    if (beforeFinish) beforeFinish();
    auto result = engine_->finish(target.instanceId, target.shard, attempt, upperBound);
    CO_RETURN_ON_ERROR(result);
    lastUpperBound = upperBound;
    if (std::exchange(loseFinishReply, false)) co_return makeError(RPCCode::kTimeout, "finish ACK lost");
    co_return Void{};
  }

  bool loseBeginReply = false, loseFinishReply = false;
  size_t beginCalls = 0, finishCalls = 0;
  AttemptId lastAttempt;
  CommitFence lastCommitFence;
  std::optional<uint64_t> lastUpperBound;
  std::function<void()> beforeBegin, afterBegin, beforeFinish, afterRead;
};

// Every shard of the fixed layout on one instance, so a whole meta namespace
// can be cached in a test; safe for concurrent mock-cluster use.
class AllShardsDirectory final : public ShardMemoryDirectory {
 public:
  explicit AllShardsDirectory(size_t maxClients = 4096)
      : ShardMemoryDirectory(shardIds(), maxClients) {}

  CoTryTask<Void> begin(const ShardDescriptor &target,
                        const AttemptId &attempt,
                        const std::vector<uint64_t> &buckets,
                        const CommitFence &commitFence) override {
    if (unavailable) co_return makeError(RPCCode::kTimeout);
    ++beginCalls;
    co_return engine_->begin(target.shard, target.instanceId, attempt, buckets, commitFence);
  }
  CoTryTask<Void> finish(const ShardDescriptor &target,
                         const AttemptId &attempt,
                         std::optional<uint64_t> upperBound) override {
    if (unavailable) co_return makeError(RPCCode::kTimeout);
    ++finishCalls;
    // The instance serves every shard, so a finish must name its own.
    co_return engine_->finish(target.instanceId, target.shard, attempt, upperBound);
  }

  std::atomic<size_t> beginCalls = 0, finishCalls = 0;
};

}  // namespace hf3fs::meta_cache_directory::test
