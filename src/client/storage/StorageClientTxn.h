#pragma once
#include <folly/experimental/coro/UnboundedQueue.h>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

#include "StorageClient.h"
#include "StorageClientImpl.h"
#include "UpdateChannelAllocator.h"
#include "client/mgmtd/ICommonMgmtdClient.h"
#include "common/net/Client.h"
#include "common/utils/Address.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Coroutine.h"
#include "common/utils/CountDownLatch.h"
#include "common/utils/Result.h"
#include "common/utils/Semaphore.h"
#include "fbs/core/user/User.h"
#include "fbs/mgmtd/RoutingInfo.h"
#include "fbs/storage/Common.h"

namespace hf3fs::storage::client::txn {

extern monitor::LatencyRecorder transaction_duration;

/* Read/write transactions */

class ExecutionContext;

enum class ExecutionEvent {
  BatchRead,
  MultiRead,
  BatchUpdate,
  MultiUpdate,
  Resumed,
  Blocked,
  Exited,
};

enum class ExecutionState {
  Start,
  Runnable,
  Suspended,
  Completed,
};

class IOWork : folly::MoveOnly {
 public:
  using Payload = std::variant<MultiReadIO, MultiUpdateIO, std::span<ReadIO>, std::span<UpdateOp>, std::nullopt_t>;

  IOWork(ExecutionContext *from,
         ExecutionEvent event,
         Payload payload = std::nullopt,
         TargetSelectionMode targetSelectionMode = TargetSelectionMode::Default)
      : from(from),
        event(event),
        payload(payload),
        completed(nullptr),
        targetSelectionMode(targetSelectionMode) {}

 public:
  ExecutionContext *from;
  ExecutionEvent event;
  Payload payload;
  hf3fs::SteadyClock::time_point startTime;
  folly::coro::Baton *completed;
  TargetSelectionMode targetSelectionMode = TargetSelectionMode::Default;

  void complete(hf3fs::SteadyClock::time_point now);
  void setError(Status status);
};

using IOQueue = folly::coro::UnboundedQueue<IOWork>;

class Transaction;
class StorageClientTxn;

class ExecutionContext : public folly::NonCopyableNonMovable {
 public:
  ExecutionContext(const Transaction *transaction, StorageClientTxn *client, IOQueue &ioQueue)
      : transaction(transaction),
        ioQueue(&ioQueue),
        state(ExecutionState::Start),
        client(client) {}

  virtual ~ExecutionContext() = default;

  virtual CoTask<void> multiRead(std::span<ReadIO> readIOs,
                                 bool failFastIfChainUnavailable = false,
                                 std::string_view callerInfo = "",
                                 void *userCtx = nullptr,
                                 TargetSelectionMode targetSelectionMode = TargetSelectionMode::Default);

  virtual CoTask<void> multiUpdate(std::span<UpdateOp> updateOps,
                                   bool failFastIfChainUnavailable = false,
                                   std::string_view callerInfo = "",
                                   void *userCtx = nullptr);

  virtual CoTask<void> batchRead(std::span<ReadIO> readIOs,
                                 bool failFastIfChainUnavailable = false,
                                 std::string_view callerInfo = "",
                                 TargetSelectionMode targetSelectionMode = TargetSelectionMode::Default);

  virtual CoTask<void> batchUpdate(std::span<UpdateOp> updateOps,
                                   bool failFastIfChainUnavailable = false,
                                   std::string_view callerInfo = "");
  template <typename T>
  CoTask<T> wait(CoTask<T> task) {
    const static auto waitFuncTagSet = monitor::instanceTagSet("waitFunc");
    monitor::ScopedLatencyWriter latencyWriter(transaction_duration, waitFuncTagSet);

    if (!direct()) {
      auto ok = enterStateOrFail(ExecutionState::Runnable, ExecutionState::Suspended);
      if (ok) ioQueue->enqueue(IOWork(this, ExecutionEvent::Blocked));
    }

    auto guard = folly::makeGuard([this]() {
      if (direct()) return;
      auto ok = enterStateOrFail(ExecutionState::Suspended, ExecutionState::Runnable);
      if (ok) ioQueue->enqueue(IOWork(this, ExecutionEvent::Resumed));
    });

    if constexpr (std::is_void_v<T>) {
      co_await std::move(task);
      co_return;
    } else {
      co_return co_await std::move(task);
    }
  }

 private:
  Status enterStateOrFail(ExecutionState from, ExecutionState to) {
    bool ok = state.compare_exchange_strong(from, to);
    if (ok) {
      XLOGF(DBG5,
            "Execution context {} enters {} from {}",
            fmt::ptr(this),
            magic_enum::enum_name(to),
            magic_enum::enum_name(from));
      return Status::OK;
    }

    auto errorMsg = fmt::format("Execution context {} not in {} state: {}",
                                fmt::ptr(this),
                                magic_enum::enum_name(from),
                                magic_enum::enum_name(state.load()));
    XLOGF(DFATAL, errorMsg);
    return Status(StorageClientCode::kFoundBug, errorMsg);
  }

  CoTask<void> enqueueWork(IOWork work);

 protected:
  // True for DirectExecutionContext: IOs dispatch inline, so wait() and Transaction::execute
  // must not enqueue state events into the (unconsumed) IO queue.
  virtual bool direct() const { return false; }

  // For DirectExecutionContext only: no collector consumes a queue, so none is created and
  // ioQueue stays null. All code paths touching ioQueue are guarded by !direct().
  ExecutionContext(const Transaction *transaction, StorageClientTxn *client)
      : transaction(transaction),
        ioQueue(nullptr),
        state(ExecutionState::Start),
        client(client) {}

 private:
  friend class IOWork;
  friend class Transaction;
  friend class StorageClientTxn;
  const Transaction *transaction;
  IOQueue *ioQueue;
  std::atomic<ExecutionState> state;

 protected:
  StorageClientTxn *client;
  // Accumulated IO time per event type, reported by Transaction::execute. Atomic because a
  // transaction may submit IOs from concurrent sub-coroutines: the collector serializes its
  // additions in IOWork::complete, but DirectExecutionContext adds inline.
  std::atomic<hf3fs::SteadyClock::duration::rep> batchReadLatency{0};
  std::atomic<hf3fs::SteadyClock::duration::rep> multiReadLatency{0};
  std::atomic<hf3fs::SteadyClock::duration::rep> batchUpdateLatency{0};
  std::atomic<hf3fs::SteadyClock::duration::rep> multiUpdateLatency{0};
};

class TransactionOptions : public hf3fs::ConfigBase<TransactionOptions> {
  CONFIG_OBJ(debug, DebugOptions);
  CONFIG_OBJ(retry, RetryOptions);
  CONFIG_OBJ(read, ReadOptions);
  CONFIG_OBJ(write, WriteOptions);
};

// Used when a batch contains a single transaction: with no sibling transactions to batch IO
// with, the collector coroutine and queue/baton round-trips add pure overhead, so every
// submission dispatches inline and the transaction coroutine never suspends on a baton.
class DirectExecutionContext final : public ExecutionContext {
 public:
  DirectExecutionContext(const Transaction *transaction,
                         StorageClientTxn *client,
                         const flat::UserInfo &userInfo,
                         const TransactionOptions &options)
      : ExecutionContext(transaction, client),
        userInfo_(userInfo),
        options_(options) {}

  CoTask<void> multiRead(std::span<ReadIO> readIOs,
                         bool failFastIfChainUnavailable,
                         std::string_view callerInfo,
                         void *userCtx,
                         TargetSelectionMode targetSelectionMode) override;

  CoTask<void> multiUpdate(std::span<UpdateOp> updateOps,
                           bool failFastIfChainUnavailable,
                           std::string_view callerInfo,
                           void *userCtx) override;

  CoTask<void> batchRead(std::span<ReadIO> readIOs,
                         bool failFastIfChainUnavailable,
                         std::string_view callerInfo,
                         TargetSelectionMode targetSelectionMode) override;

  CoTask<void> batchUpdate(std::span<UpdateOp> updateOps,
                           bool failFastIfChainUnavailable,
                           std::string_view callerInfo) override;

 protected:
  bool direct() const override { return true; }

 private:
  ReadOptions readOptions(TargetSelectionMode targetSelectionMode) const;

  const flat::UserInfo &userInfo_;
  const TransactionOptions &options_;
};

using TransactionUDF = std::function<CoTryTask<void>(ExecutionContext &, Transaction &)>;

class Transaction : public OpBase<Result<Void>> {
 public:
  Transaction(const RequestId &requestId, TransactionUDF userFunc, std::string description = "")
      : OpBase<Result<Void>>(requestId, ChainId{0}, nullptr),
        userFunc_(std::move(userFunc)),
        description_(std::move(description)) {}

  ~Transaction() override = default;

  ChunkIdRange chunkRange() const override { return ChunkIdRange{}; };
  uint32_t numProcessedChunks() const override { return 0; };
  std::vector<ChunkId> chunkIds() const override { return {}; }
  size_t numChunkIds() const override { return 0; }

  std::string logContext() const override { return description_.empty() ? "Transaction" : description_; }

  virtual CoTryTask<void> execute(ExecutionContext *executionCtx) {
    const static auto overallTagSet = monitor::instanceTagSet("overall");
    monitor::ScopedLatencyWriter latencyWriter(transaction_duration, overallTagSet);

    XLOGF_IF(FATAL,
             executionCtx->transaction != this,
             "Execution context {} is created for {}, but this transaction is {}",
             fmt::ptr(executionCtx),
             fmt::ptr(executionCtx->transaction),
             fmt::ptr(this));

    auto ok = executionCtx->enterStateOrFail(ExecutionState::Start, ExecutionState::Runnable);
    if (!ok) co_return makeError(ok);

    auto guard = folly::makeGuard([executionCtx]() {
      auto ok = executionCtx->enterStateOrFail(ExecutionState::Runnable, ExecutionState::Completed);
      if (ok && !executionCtx->direct()) executionCtx->ioQueue->enqueue(IOWork(executionCtx, ExecutionEvent::Exited));
    });

    XLOGF(DBG3, "Transaction #{} started, execution context: {}", requestId, fmt::ptr(executionCtx));

    auto res = co_await userFunc_(*executionCtx, *this);
    setResult(res);

    const static auto ioLatencyTagSet = monitor::instanceTagSet("ioLatency");
    const static auto batchReadLatencyTagSet = monitor::instanceTagSet("ioLatency.batchRead");
    const static auto multiReadLatencyTagSet = monitor::instanceTagSet("ioLatency.multiRead");
    const static auto batchUpdateLatencyTagSet = monitor::instanceTagSet("ioLatency.batchUpdate");
    const static auto multiUpdateLatencyTagSet = monitor::instanceTagSet("ioLatency.multiUpdate");
    auto batchReadLatency =
        hf3fs::SteadyClock::duration(executionCtx->batchReadLatency.load(std::memory_order_relaxed));
    auto multiReadLatency =
        hf3fs::SteadyClock::duration(executionCtx->multiReadLatency.load(std::memory_order_relaxed));
    auto batchUpdateLatency =
        hf3fs::SteadyClock::duration(executionCtx->batchUpdateLatency.load(std::memory_order_relaxed));
    auto multiUpdateLatency =
        hf3fs::SteadyClock::duration(executionCtx->multiUpdateLatency.load(std::memory_order_relaxed));
    auto totalLatency = batchReadLatency + multiReadLatency + batchUpdateLatency + multiUpdateLatency;
    if (totalLatency.count() > 0) transaction_duration.addSample(totalLatency, ioLatencyTagSet);
    if (batchReadLatency.count() > 0) transaction_duration.addSample(batchReadLatency, batchReadLatencyTagSet);
    if (multiReadLatency.count() > 0) transaction_duration.addSample(multiReadLatency, multiReadLatencyTagSet);
    if (batchUpdateLatency.count() > 0) transaction_duration.addSample(batchUpdateLatency, batchUpdateLatencyTagSet);
    if (multiUpdateLatency.count() > 0) transaction_duration.addSample(multiUpdateLatency, multiUpdateLatencyTagSet);

    XLOGF(DBG3, "Transaction #{} finished, status: {}", requestId, status());
    co_return res;
  }

 private:
  TransactionUDF userFunc_;
  std::string description_;
};

class StorageClientTxn : public StorageClientImpl {
 public:
  StorageClientTxn(const ClientId &clientId, const Config &config, hf3fs::client::ICommonMgmtdClient &mgmtdClient)
      : StorageClientImpl(clientId, config, mgmtdClient) {}

  Transaction createTransaction(TransactionUDF userFunc, std::string description = "");

  CoTryTask<void> batchTransaction(std::span<Transaction> transactions,
                                   const flat::UserInfo &userInfo,
                                   const TransactionOptions &options = TransactionOptions{},
                                   std::vector<Transaction *> *failedTransactions = nullptr);

 private:
  friend class DirectExecutionContext;

  CoTryTask<void> batchTransactionWithoutRetry(ClientRequestContext &requestCtx,
                                               const std::vector<Transaction *> &transactions,
                                               const flat::UserInfo &userInfo,
                                               const TransactionOptions &options);

  CoTryTask<void> collectAndProcessIO(ClientRequestContext &requestCtx,
                                      const std::vector<std::shared_ptr<ExecutionContext>> &contexts,
                                      IOQueue &ioQueue,
                                      const flat::UserInfo &userInfo,
                                      const TransactionOptions &options);

  // ReadGroup groups read IOs by TargetSelectionMode for per-mode dispatch.
  struct ReadGroup {
    std::vector<ReadIO *> rawReads;
    std::vector<MultiReadIO> multiReads;
    bool empty() const { return rawReads.empty() && multiReads.empty(); }
    void clear() {
      rawReads.clear();
      multiReads.clear();
    }
  };

  /// Collect IO works from the queue, categorize events, and update counts.
  CoTask<void> collectIOWorks(ClientRequestContext &requestCtx,
                              const std::vector<std::shared_ptr<ExecutionContext>> &contexts,
                              IOQueue &ioQueue,
                              std::vector<IOWork> &ioWorks,
                              size_t &numRunnable,
                              ssize_t &numSuspended,
                              size_t &numCompleted,
                              ssize_t numLoops);

  /// Group IO works by type/mode, dispatch reads and writes in parallel, and return.
  CoTryTask<void> groupAndDispatchIO(ClientRequestContext &requestCtx,
                                     std::vector<IOWork> &ioWorks,
                                     const flat::UserInfo &userInfo,
                                     const TransactionOptions &options,
                                     ssize_t numLoops);

  /// Batch read from pre-collected ReadIO pointers (bypasses MultiReadIO wrapping).
  CoTryTask<void> batchReadDirect(const std::vector<ReadIO *> &readIOs,
                                  const flat::UserInfo &userInfo,
                                  const ReadOptions &options);
};

}  // namespace hf3fs::storage::client::txn
