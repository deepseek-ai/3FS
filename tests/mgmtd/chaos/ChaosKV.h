#pragma once

#include <atomic>
#include <folly/experimental/coro/Mutex.h>
#include <functional>
#include <memory>
#include <mutex>
#include <random>

#include "common/kv/IKVEngine.h"
#include "common/kv/ITransaction.h"
#include "common/kv/mem/MemKVEngine.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"

namespace hf3fs::mgmtd::chaos {

// Fault knobs of one mgmtd's view of the shared KV store, changed by the chaos scheduler between steps.
struct KVFaults {
  std::atomic<uint32_t> readErrorPermille{0};
  std::atomic<uint32_t> commitErrorPermille{0};
  // Commit is applied but the caller sees kMaybeCommitted (FDB commit_unknown_result).
  std::atomic<uint32_t> maybeCommittedPermille{0};
  // Every operation fails, as if this mgmtd lost its FDB connection.
  std::atomic<bool> partitioned{false};

  void clear() {
    readErrorPermille = 0;
    commitErrorPermille = 0;
    maybeCommittedPermille = 0;
    partitioned = false;
  }
};

// Seeded random source shared by the transactions of one engine.
class ChaosRng {
 public:
  explicit ChaosRng(uint64_t seed)
      : rng_(seed) {}

  bool hit(uint32_t permille) {
    if (permille == 0) return false;
    std::scoped_lock lock(mu_);
    return std::uniform_int_distribution<uint32_t>(0, 999)(rng_) < permille;
  }

  template <typename T>
  T pick(std::initializer_list<T> items) {
    std::scoped_lock lock(mu_);
    auto idx = std::uniform_int_distribution<size_t>(0, items.size() - 1)(rng_);
    return *(items.begin() + idx);
  }

 private:
  std::mutex mu_;
  std::mt19937_64 rng_;
};

struct ChaosKVStats {
  std::atomic<uint64_t> readErrors{0};
  std::atomic<uint64_t> commitErrors{0};
  std::atomic<uint64_t> maybeCommitted{0};
  std::atomic<uint64_t> partitionErrors{0};
  std::atomic<uint64_t> commits{0};
};

// Serializes every commit of the simulated cluster and lets the checker inspect the store right after
// each one, so it sees the exact sequence of committed states.
struct CommitHook {
  folly::coro::Mutex mu;
  std::function<CoTask<void>(uint32_t writer)> onCommit;
};

class ChaosTransaction : public kv::IReadWriteTransaction {
 public:
  ChaosTransaction(std::unique_ptr<kv::IReadWriteTransaction> inner,
                   KVFaults &faults,
                   ChaosRng &rng,
                   ChaosKVStats &stats,
                   uint32_t writer,
                   std::shared_ptr<CommitHook> hook)
      : inner_(std::move(inner)),
        faults_(faults),
        rng_(rng),
        stats_(stats),
        writer_(writer),
        hook_(std::move(hook)) {}

  void setReadVersion(int64_t version) override { inner_->setReadVersion(version); }
  CoTryTask<int64_t> getReadVersion() override {
    CO_RETURN_ON_ERROR(readFault());
    co_return co_await inner_->getReadVersion();
  }

  CoTryTask<std::optional<String>> snapshotGet(std::string_view key) override {
    CO_RETURN_ON_ERROR(readFault());
    co_return co_await inner_->snapshotGet(key);
  }
  CoTryTask<std::optional<String>> get(std::string_view key) override {
    CO_RETURN_ON_ERROR(readFault());
    co_return co_await inner_->get(key);
  }
  CoTryTask<GetRangeResult> snapshotGetRange(const KeySelector &begin, const KeySelector &end, int32_t limit) override {
    CO_RETURN_ON_ERROR(readFault());
    co_return co_await inner_->snapshotGetRange(begin, end, limit);
  }
  CoTryTask<GetRangeResult> getRange(const KeySelector &begin, const KeySelector &end, int32_t limit) override {
    CO_RETURN_ON_ERROR(readFault());
    co_return co_await inner_->getRange(begin, end, limit);
  }

  CoTryTask<void> cancel() override { co_return co_await inner_->cancel(); }
  void reset() override { inner_->reset(); }

  CoTryTask<void> addReadConflict(std::string_view key) override { co_return co_await inner_->addReadConflict(key); }
  CoTryTask<void> addReadConflictRange(std::string_view begin, std::string_view end) override {
    co_return co_await inner_->addReadConflictRange(begin, end);
  }
  CoTryTask<void> set(std::string_view key, std::string_view value) override {
    co_return co_await inner_->set(key, value);
  }
  CoTryTask<void> clear(std::string_view key) override { co_return co_await inner_->clear(key); }
  CoTryTask<void> addWriteConflictRange(std::string_view begin, std::string_view end) override {
    co_return co_await inner_->addWriteConflictRange(begin, end);
  }
  CoTryTask<void> setVersionstampedKey(std::string_view key, uint32_t offset, std::string_view value) override {
    co_return co_await inner_->setVersionstampedKey(key, offset, value);
  }
  CoTryTask<void> setVersionstampedValue(std::string_view key, std::string_view value, uint32_t offset) override {
    co_return co_await inner_->setVersionstampedValue(key, value, offset);
  }

  CoTryTask<void> commit() override {
    if (faults_.partitioned) {
      ++stats_.partitionErrors;
      co_return makeError(TransactionCode::kNetworkError, "chaos: kv partitioned");
    }
    if (rng_.hit(faults_.commitErrorPermille)) {
      ++stats_.commitErrors;
      auto code = rng_.pick({TransactionCode::kConflict, TransactionCode::kTooOld, TransactionCode::kThrottled});
      co_return makeError(code, "chaos: commit fault");
    }
    bool maybeCommitted = rng_.hit(faults_.maybeCommittedPermille);
    Result<Void> res = Void{};
    if (hook_) {
      auto lock = co_await hook_->mu.co_scoped_lock();
      res = co_await inner_->commit();
      if (res && hook_->onCommit) co_await hook_->onCommit(writer_);
    } else {
      res = co_await inner_->commit();
    }
    if (res && maybeCommitted) {
      ++stats_.maybeCommitted;
      co_return makeError(TransactionCode::kMaybeCommitted, "chaos: commit applied, result unknown");
    }
    if (res) ++stats_.commits;
    co_return res;
  }
  int64_t getCommittedVersion() override { return inner_->getCommittedVersion(); }

 private:
  Result<Void> readFault() {
    if (faults_.partitioned) {
      ++stats_.partitionErrors;
      return makeError(TransactionCode::kNetworkError, "chaos: kv partitioned");
    }
    if (rng_.hit(faults_.readErrorPermille)) {
      ++stats_.readErrors;
      return makeError(rng_.pick({TransactionCode::kThrottled, TransactionCode::kTooOld}), "chaos: read fault");
    }
    return Void{};
  }

  std::unique_ptr<kv::IReadWriteTransaction> inner_;
  KVFaults &faults_;
  ChaosRng &rng_;
  ChaosKVStats &stats_;
  uint32_t writer_;
  std::shared_ptr<CommitHook> hook_;
};

// One mgmtd's faulty view of the KV store shared by the whole simulated cluster.
class ChaosKVEngine : public kv::IKVEngine {
 public:
  ChaosKVEngine(std::shared_ptr<kv::MemKVEngine> shared,
                uint64_t seed,
                uint32_t writer = 0,
                std::shared_ptr<CommitHook> hook = nullptr)
      : shared_(std::move(shared)),
        rng_(seed),
        writer_(writer),
        hook_(std::move(hook)) {}

  std::unique_ptr<kv::IReadOnlyTransaction> createReadonlyTransaction() override {
    return createReadWriteTransaction();
  }
  std::unique_ptr<kv::IReadWriteTransaction> createReadWriteTransaction() override {
    return std::make_unique<ChaosTransaction>(shared_->createReadWriteTransaction(),
                                              faults_,
                                              rng_,
                                              stats_,
                                              writer_,
                                              hook_);
  }

  KVFaults &faults() { return faults_; }
  const ChaosKVStats &stats() const { return stats_; }

 private:
  std::shared_ptr<kv::MemKVEngine> shared_;
  KVFaults faults_;
  ChaosRng rng_;
  ChaosKVStats stats_;
  uint32_t writer_;
  std::shared_ptr<CommitHook> hook_;
};

}  // namespace hf3fs::mgmtd::chaos
