#include "StorageClientTxn.h"

#include <array>
#include <optional>
#include <unordered_set>

#include "ClientRequestContext.h"
#include "StorageClientHelper.h"
#include "common/utils/SemaphoreGuard.h"
#include "fbs/storage/Common.h"
#include "fmt/core.h"
#include "fmt/format.h"

namespace hf3fs::storage::client::txn {

std::atomic_int64_t atomic_runnable_transactions;
std::atomic_int64_t atomic_suspended_transactions;
std::atomic_int64_t atomic_completed_transactions;
std::atomic_int64_t atomic_pending_raw_reads;
std::atomic_int64_t atomic_pending_multi_reads;
std::atomic_int64_t atomic_pending_multi_updates;

monitor::DistributionRecorder transaction_states{"txn_client.transaction_states"};
monitor::DistributionRecorder pending_io_works{"txn_client.pending_io_works"};
monitor::DistributionRecorder io_batch_size{"txn_client.io_batch_size"};
monitor::DistributionRecorder io_batch_bytes{"txn_client.io_batch_bytes"};
monitor::DistributionRecorder num_io_loops{"txn_client.num_io_loops"};

monitor::LatencyRecorder transaction_duration{"txn_client.transaction_duration"};
monitor::LatencyRecorder io_worker_duration{"txn_client.io_worker_duration"};

// Shared boilerplate for dispatching a batch of IOs with monitoring, latency, and metrics recording.
template <typename Container, typename DispatchFn>
CoTryTask<void> dispatchAndRecord(Container &ios,
                                  std::atomic_int64_t &atomicCounter,
                                  const char *ioType,
                                  const std::string &loopTag,
                                  uint64_t userCallId,
                                  size_t numLoops,
                                  DispatchFn dispatchFn) {
  if (ios.empty()) co_return Void{};
  auto tagSet = monitor::instanceTagSet(ioType, loopTag);
  monitor::ScopedCounterWriter counterWriter(pending_io_works, atomicCounter, ios.size(), tagSet);
  monitor::ScopedLatencyWriter latencyWriter(io_worker_duration,
                                             monitor::instanceTagSet(fmt::format("processIOs.{}", ioType), loopTag));

  co_await dispatchFn();
  XLOGF(DBG3, "[{}#{}] Done {} {}", userCallId, numLoops, ios.size(), ioType);

  auto totalBytes = std::accumulate(ios.begin(), ios.end(), 0ULL, [](size_t sum, const auto &elem) {
    if constexpr (std::is_pointer_v<std::decay_t<decltype(elem)>>)
      return sum + elem->resultLen();
    else
      return sum + elem.resultLen();
  });
  io_batch_size.addSample(ios.size(), tagSet);
  io_batch_bytes.addSample(totalBytes, tagSet);
  co_return Void{};
}

void IOWork::setError(Status status) {
  std::visit(
      [&status](auto &p) {
        using T = std::decay_t<decltype(p)>;
        if constexpr (std::is_same_v<T, MultiReadIO> || std::is_same_v<T, MultiUpdateIO>) {
          p.setResult(IOResult(status));
        } else if constexpr (std::is_same_v<T, std::span<ReadIO>> || std::is_same_v<T, std::span<UpdateOp>>) {
          for (auto &io : p) io.setErrorCode(status);
        }
      },
      payload);
}

void IOWork::complete(hf3fs::SteadyClock::time_point now) {
  auto elapsed = (now - startTime).count();
  switch (event) {
    case ExecutionEvent::BatchRead:
      from->batchReadLatency.fetch_add(elapsed, std::memory_order_relaxed);
      break;
    case ExecutionEvent::MultiRead:
      from->multiReadLatency.fetch_add(elapsed, std::memory_order_relaxed);
      break;
    case ExecutionEvent::BatchUpdate:
      from->batchUpdateLatency.fetch_add(elapsed, std::memory_order_relaxed);
      break;
    case ExecutionEvent::MultiUpdate:
      from->multiUpdateLatency.fetch_add(elapsed, std::memory_order_relaxed);
      break;
    default:
      break;
  }
  if (completed) completed->post();
}

CoTask<void> ExecutionContext::enqueueWork(IOWork work) {
  auto ok = enterStateOrFail(ExecutionState::Runnable, ExecutionState::Runnable);
  if (!ok) {
    work.setError(ok);
    co_return;
  }

  work.startTime = hf3fs::SteadyClock::now();
  folly::coro::Baton baton;
  work.completed = &baton;
  ioQueue->enqueue(std::move(work));
  co_await baton;
}

CoTask<void> ExecutionContext::multiRead(std::span<ReadIO> readIOs,
                                         bool failFastIfChainUnavailable,
                                         std::string_view callerInfo,
                                         void *userCtx,
                                         TargetSelectionMode targetSelectionMode) {
  for (auto &io : readIOs) io.callerInfo = callerInfo;
  auto multiReadIO = client->createMultiReadIO(readIOs, failFastIfChainUnavailable, userCtx);
  multiReadIO.callerInfo = callerInfo;
  return enqueueWork(IOWork(this, ExecutionEvent::MultiRead, std::move(multiReadIO), targetSelectionMode));
}

CoTask<void> ExecutionContext::multiUpdate(std::span<UpdateOp> updateOps,
                                           bool failFastIfChainUnavailable,
                                           std::string_view callerInfo,
                                           void *userCtx) {
  for (auto &op : updateOps) op.callerInfo = callerInfo;
  auto multiUpdateIO = client->createMultiUpdateIO(updateOps, failFastIfChainUnavailable, userCtx);
  multiUpdateIO.callerInfo = callerInfo;
  return enqueueWork(IOWork(this, ExecutionEvent::MultiUpdate, std::move(multiUpdateIO)));
}

CoTask<void> ExecutionContext::batchRead(std::span<ReadIO> readIOs,
                                         bool failFastIfChainUnavailable,
                                         std::string_view callerInfo,
                                         TargetSelectionMode targetSelectionMode) {
  for (auto &io : readIOs) {
    io.callerInfo = callerInfo;
    io.failFastIfChainUnavailable = failFastIfChainUnavailable;
  }
  return enqueueWork(IOWork(this, ExecutionEvent::BatchRead, readIOs, targetSelectionMode));
}

CoTask<void> ExecutionContext::batchUpdate(std::span<UpdateOp> updateOps,
                                           bool failFastIfChainUnavailable,
                                           std::string_view callerInfo) {
  for (auto &op : updateOps) {
    op.callerInfo = callerInfo;
    op.failFastIfChainUnavailable = failFastIfChainUnavailable;
  }
  return enqueueWork(IOWork(this, ExecutionEvent::BatchUpdate, updateOps));
}

ReadOptions DirectExecutionContext::readOptions(TargetSelectionMode targetSelectionMode) const {
  // Mirrors groupAndDispatchIO: the submission's target selection mode overrides the one
  // configured in options.read().
  auto opts = options_.read();
  opts.targetSelection().set_mode(targetSelectionMode);
  return opts;
}

CoTask<void> DirectExecutionContext::multiRead(std::span<ReadIO> readIOs,
                                               bool failFastIfChainUnavailable,
                                               std::string_view callerInfo,
                                               void *userCtx,
                                               TargetSelectionMode targetSelectionMode) {
  auto startTime = hf3fs::SteadyClock::now();
  for (auto &io : readIOs) io.callerInfo = callerInfo;
  auto multiReadIO = client->createMultiReadIO(readIOs, failFastIfChainUnavailable, userCtx);
  multiReadIO.callerInfo = callerInfo;
  auto readOpts = readOptions(targetSelectionMode);
  co_await client->batchMultiRead({&multiReadIO, 1}, userInfo_, readOpts);
  multiReadLatency.fetch_add((hf3fs::SteadyClock::now() - startTime).count(), std::memory_order_relaxed);
}

CoTask<void> DirectExecutionContext::multiUpdate(std::span<UpdateOp> updateOps,
                                                 bool failFastIfChainUnavailable,
                                                 std::string_view callerInfo,
                                                 void *userCtx) {
  auto startTime = hf3fs::SteadyClock::now();
  for (auto &op : updateOps) op.callerInfo = callerInfo;
  auto multiUpdateIO = client->createMultiUpdateIO(updateOps, failFastIfChainUnavailable, userCtx);
  multiUpdateIO.callerInfo = callerInfo;
  co_await client->batchMultiUpdate({&multiUpdateIO, 1}, userInfo_, options_.write());
  multiUpdateLatency.fetch_add((hf3fs::SteadyClock::now() - startTime).count(), std::memory_order_relaxed);
}

CoTask<void> DirectExecutionContext::batchRead(std::span<ReadIO> readIOs,
                                               bool failFastIfChainUnavailable,
                                               std::string_view callerInfo,
                                               TargetSelectionMode targetSelectionMode) {
  if (readIOs.empty()) co_return;
  auto startTime = hf3fs::SteadyClock::now();
  std::vector<ReadIO *> readIOPtrs;
  readIOPtrs.reserve(readIOs.size());
  for (auto &io : readIOs) {
    io.callerInfo = callerInfo;
    io.failFastIfChainUnavailable = failFastIfChainUnavailable;
    readIOPtrs.push_back(&io);
  }
  auto readOpts = readOptions(targetSelectionMode);
  co_await client->batchReadDirect(readIOPtrs, userInfo_, readOpts);
  batchReadLatency.fetch_add((hf3fs::SteadyClock::now() - startTime).count(), std::memory_order_relaxed);
}

CoTask<void> DirectExecutionContext::batchUpdate(std::span<UpdateOp> updateOps,
                                                 bool failFastIfChainUnavailable,
                                                 std::string_view callerInfo) {
  if (updateOps.empty()) co_return;
  auto startTime = hf3fs::SteadyClock::now();
  // Same shape as groupAndDispatchIO: each op in its own MultiUpdateIO, all dispatched in
  // one batchMultiUpdate call.
  std::vector<MultiUpdateIO> multiUpdates;
  multiUpdates.reserve(updateOps.size());
  for (auto &op : updateOps) {
    op.callerInfo = callerInfo;
    op.failFastIfChainUnavailable = failFastIfChainUnavailable;
    multiUpdates.push_back(client->createMultiUpdateIO({&op, 1}, failFastIfChainUnavailable));
  }
  co_await client->batchMultiUpdate(multiUpdates, userInfo_, options_.write());
  batchUpdateLatency.fetch_add((hf3fs::SteadyClock::now() - startTime).count(), std::memory_order_relaxed);
}

Transaction StorageClientTxn::createTransaction(TransactionUDF userFunc, std::string description) {
  RequestId requestId(nextRequestId_.fetch_add(1, std::memory_order_relaxed));
  return Transaction(requestId, std::move(userFunc), std::move(description));
}

CoTryTask<void> StorageClientTxn::batchTransaction(std::span<Transaction> transactions,
                                                   const flat::UserInfo &userInfo,
                                                   const TransactionOptions &options,
                                                   std::vector<Transaction *> *failedTransactions) {
  ClientRequestContext requestCtx(MethodType::batchTransaction,
                                  effectiveUserInfo(userInfo),
                                  &options.debug(),
                                  config_,
                                  transactions.size());

  auto sendOps = [this, &requestCtx, &userInfo, &options](const std::vector<Transaction *> &ops) -> auto {
    return batchTransactionWithoutRetry(requestCtx, ops, effectiveUserInfo(userInfo), options);
  };

  std::vector<Transaction *> transactionPtrs = createVectorOfPtrsFromOps(transactions);

  std::vector<Transaction *> failedTransactionVec;
  if (failedTransactions == nullptr) failedTransactions = &failedTransactionVec;

  co_await sendOpsWithRetry<Transaction>(requestCtx,
                                         transactionPtrs,
                                         sendOps,
                                         config_.retry().mergeWith(options.retry()));

  collectFailedOps(transactionPtrs, *failedTransactions, requestCtx);
  reportNumFailedOps(*failedTransactions, requestCtx);
  co_return Void{};
}

CoTryTask<void> StorageClientTxn::batchTransactionWithoutRetry(ClientRequestContext &requestCtx,
                                                               const std::vector<Transaction *> &transactions,
                                                               const flat::UserInfo &userInfo,
                                                               const TransactionOptions &options) {
  if (transactions.size() == 1 && config_.direct_single_transaction()) {
    // A single transaction has no siblings to batch IO with, so skip the collector
    // coroutine: IOs dispatch inline and nothing goes through the queue or batons.
    requestCtx.logWaitingTime(requestCtx.userTagSet);
    DirectExecutionContext context(transactions[0], this, userInfo, options);
    co_await transactions[0]->execute(&context);
    co_return Void{};
  }

  IOQueue ioQueue;
  std::vector<std::shared_ptr<ExecutionContext>> contexts;
  std::vector<CoTryTask<void>> tasks;

  contexts.reserve(transactions.size());
  for (auto transaction : transactions) {
    contexts.push_back(std::make_shared<ExecutionContext>(transaction, this, ioQueue));
  }

  tasks.reserve(transactions.size() + 1);

  // Transactions run inline on the calling thread — no scheduleOn, no executor hop.
  // Each runs until it suspends at co_await baton (inside enqueueWork), then the next starts.
  for (size_t tidx = 0; tidx < transactions.size(); tidx++) {
    tasks.push_back(transactions[tidx]->execute(contexts[tidx].get()));
  }

  // IO pump is last: by the time it starts, all transactions have enqueued their first IOWork.
  // co_reschedule_on_current_executor moves it to a worker thread (1 hop) so it runs concurrently.
  tasks.push_back(folly::coro::co_invoke([&]() -> CoTryTask<void> {
    co_await folly::coro::co_reschedule_on_current_executor;
    co_return co_await collectAndProcessIO(requestCtx, contexts, ioQueue, userInfo, options);
  }));

  co_await folly::coro::collectAllRange(std::move(tasks));

  co_return Void{};
}

CoTryTask<void> StorageClientTxn::collectAndProcessIO(ClientRequestContext &requestCtx,
                                                      const std::vector<std::shared_ptr<ExecutionContext>> &contexts,
                                                      IOQueue &ioQueue,
                                                      const flat::UserInfo &userInfo,
                                                      const TransactionOptions &options) {
  std::vector<IOWork> ioWorks;
  ioWorks.reserve(contexts.size());

  size_t numRunnable = contexts.size();
  size_t numCompleted = 0;
  ssize_t numSuspended = 0;
  ssize_t numLoops = 0;

  // log the waiting time before IO collection
  requestCtx.logWaitingTime(requestCtx.userTagSet);

  for (numLoops = 0;; numLoops++) {
    auto loopTag = fmt::format("loop {}", numLoops);

    {
      monitor::ScopedLatencyWriter w(io_worker_duration, monitor::instanceTagSet("collectIOs", loopTag));
      co_await collectIOWorks(requestCtx,
                              contexts,
                              ioQueue,
                              ioWorks,
                              numRunnable,
                              numSuspended,
                              numCompleted,
                              numLoops);
    }

    monitor::ScopedCounterWriter runnableCounterWriter(transaction_states,
                                                       atomic_runnable_transactions,
                                                       numRunnable,
                                                       monitor::instanceTagSet("runnable", loopTag));
    monitor::ScopedCounterWriter suspendedCounterWriter(transaction_states,
                                                        atomic_suspended_transactions,
                                                        numSuspended,
                                                        monitor::instanceTagSet("suspended", loopTag));
    monitor::ScopedCounterWriter completedCounterWriter(transaction_states,
                                                        atomic_completed_transactions,
                                                        numCompleted,
                                                        monitor::instanceTagSet("completed", loopTag));

    XLOGF(DBG3,
          "[{}#{}] Collected {} io works from {} execution contexts ({} runnable, {} suspended, {} completed)",
          requestCtx.userCallId,
          numLoops,
          ioWorks.size(),
          contexts.size(),
          numRunnable,
          numSuspended,
          numCompleted);

    XLOGF_IF(FATAL,
             numSuspended < 0,
             "[{}#{}] Num of suspended should not be negative",
             requestCtx.userCallId,
             numLoops);

    if (numCompleted == contexts.size()) break;

    {
      monitor::ScopedLatencyWriter w(io_worker_duration, monitor::instanceTagSet("processIOs", loopTag));
      CO_RETURN_ON_ERROR(co_await groupAndDispatchIO(requestCtx, ioWorks, userInfo, options, numLoops));
    }

    {
      monitor::ScopedLatencyWriter w(io_worker_duration, monitor::instanceTagSet("notifyCompletion", loopTag));
      auto completionTime = hf3fs::SteadyClock::now();
      for (auto &work : ioWorks) {
        XLOGF(DBG5,
              "[{}#{}] Send {} completion event to execution context {} via baton {}",
              requestCtx.userCallId,
              numLoops,
              magic_enum::enum_name(work.event),
              fmt::ptr(work.from),
              fmt::ptr(work.completed));
        work.complete(completionTime);
      }
      ioWorks.clear();
    }
  }

  num_io_loops.addSample(numLoops);

  co_return Void{};
}

CoTask<void> StorageClientTxn::collectIOWorks(ClientRequestContext &requestCtx,
                                              const std::vector<std::shared_ptr<ExecutionContext>> &contexts,
                                              IOQueue &ioQueue,
                                              std::vector<IOWork> &ioWorks,
                                              size_t &numRunnable,
                                              ssize_t &numSuspended,
                                              size_t &numCompleted,
                                              ssize_t numLoops) {
  auto loopTag = fmt::format("loop {}", numLoops);

  std::unordered_set<ExecutionContext *> runnableCtx;
  std::unordered_set<ExecutionContext *> suspendedCtx;
  std::unordered_set<ExecutionContext *> completedCtx;

  while (completedCtx.size() + numCompleted < contexts.size()) {
    XLOGF(DBG5,
          "[{}#{}] Waiting for io work ({}/{} runnable, {}/{} suspended, {}/{} completed)",
          requestCtx.userCallId,
          numLoops,
          runnableCtx.size(),
          numRunnable,
          suspendedCtx.size(),
          numSuspended,
          completedCtx.size(),
          numCompleted);

    std::optional<IOWork> work;
    if ((runnableCtx.empty() && ioWorks.empty()) ||
        (runnableCtx.size() + suspendedCtx.size() + completedCtx.size() < numRunnable)) {
      work.emplace(co_await ioQueue.dequeue());
    } else {
      auto maybeWork = ioQueue.try_dequeue();
      if (!maybeWork) break;
      work.emplace(std::move(*maybeWork));
    }

    /* execution state transition

                  +--+
                  |  |
                  |  v
      start ---> runnable <--> suspended
                  |
                  v
                  completed

    */

    auto from = work->from;
    auto event = work->event;

    switch (event) {
      case ExecutionEvent::BatchRead:
      case ExecutionEvent::MultiRead:
      case ExecutionEvent::BatchUpdate:
      case ExecutionEvent::MultiUpdate:
        runnableCtx.insert(from);
        ioWorks.push_back(std::move(*work));
        break;
      case ExecutionEvent::Resumed:
        suspendedCtx.erase(from);
        runnableCtx.insert(from);
        break;
      case ExecutionEvent::Blocked:
        runnableCtx.erase(from);
        suspendedCtx.insert(from);
        break;
      case ExecutionEvent::Exited:
        runnableCtx.erase(from);
        completedCtx.insert(from);
        break;
    };

    XLOGF(DBG5,
          "[{}#{}] Received {} request from execution context {}",
          requestCtx.userCallId,
          numLoops,
          magic_enum::enum_name(event),
          fmt::ptr(from));
  }

  // Recompute accumulated counts from this iteration's state sets.
  numRunnable = runnableCtx.size();
  numCompleted += completedCtx.size();
  numSuspended = (ssize_t)contexts.size() - numRunnable - numCompleted;
}

CoTryTask<void> StorageClientTxn::groupAndDispatchIO(ClientRequestContext &requestCtx,
                                                     std::vector<IOWork> &ioWorks,
                                                     const flat::UserInfo &userInfo,
                                                     const TransactionOptions &options,
                                                     ssize_t numLoops) {
  auto loopTag = fmt::format("loop {}", numLoops);

  // Group read IOs by TargetSelectionMode so reads with different target selection
  // strategies are dispatched separately, while writes use a single flat batch.
  std::array<ReadGroup, TargetSelectionMode::EndOfMode> readGroups;
  std::vector<MultiUpdateIO> multiUpdates;

  for (auto &work : ioWorks) {
    switch (work.event) {
      case ExecutionEvent::BatchRead: {
        auto &group = readGroups[work.targetSelectionMode];
        for (auto &io : std::get<std::span<ReadIO>>(work.payload)) group.rawReads.push_back(&io);
        break;
      }
      case ExecutionEvent::MultiRead: {
        auto &group = readGroups[work.targetSelectionMode];
        group.multiReads.push_back(std::get<MultiReadIO>(std::move(work.payload)));
        break;
      }
      case ExecutionEvent::BatchUpdate:
        for (auto &op : std::get<std::span<UpdateOp>>(work.payload)) {
          multiUpdates.push_back(createMultiUpdateIO({&op, 1}, op.failFastIfChainUnavailable));
        }
        break;
      case ExecutionEvent::MultiUpdate:
        multiUpdates.push_back(std::get<MultiUpdateIO>(std::move(work.payload)));
        break;
      default:
        break;
    }
  }

  // Build per-group ReadOptions with the overridden target selection mode.
  // Cache them so they outlive the dispatch coroutines.
  std::array<ReadOptions, TargetSelectionMode::EndOfMode> readOptsPerGroup;
  for (int m = 0; m < TargetSelectionMode::EndOfMode; m++) {
    if (readGroups[m].empty()) continue;
    readOptsPerGroup[m] = options.read();
    readOptsPerGroup[m].targetSelection().set_mode(static_cast<TargetSelectionMode>(m));
  }

  // Collect all dispatch coroutines and run them in parallel.
  std::vector<folly::coro::TaskWithExecutor<folly::Expected<folly::Unit, hf3fs::Status>>> dispatchTasks;
  const folly::Executor::KeepAlive<> dispatchExecutor = co_await folly::coro::co_current_executor;

  for (int m = 0; m < TargetSelectionMode::EndOfMode; m++) {
    auto &rg = readGroups[m];
    auto &readOpts = readOptsPerGroup[m];
    if (!rg.rawReads.empty()) {
      dispatchTasks.push_back(dispatchAndRecord(rg.rawReads,
                                                atomic_pending_raw_reads,
                                                "batchReads",
                                                loopTag,
                                                requestCtx.userCallId,
                                                numLoops,
                                                [&]() { return batchReadDirect(rg.rawReads, userInfo, readOpts); })
                                  .scheduleOn(dispatchExecutor));
    }
    if (!rg.multiReads.empty()) {
      dispatchTasks.push_back(dispatchAndRecord(rg.multiReads,
                                                atomic_pending_multi_reads,
                                                "multiReads",
                                                loopTag,
                                                requestCtx.userCallId,
                                                numLoops,
                                                [&]() { return batchMultiRead(rg.multiReads, userInfo, readOpts); })
                                  .scheduleOn(dispatchExecutor));
    }
  }

  if (!multiUpdates.empty()) {
    dispatchTasks.push_back(
        dispatchAndRecord(multiUpdates,
                          atomic_pending_multi_updates,
                          "multiUpdates",
                          loopTag,
                          requestCtx.userCallId,
                          numLoops,
                          [&]() { return batchMultiUpdate(multiUpdates, userInfo, options.write()); })
            .scheduleOn(dispatchExecutor));
  }

  // Dispatch all groups in parallel.
  if (!dispatchTasks.empty()) {
    auto results = co_await folly::coro::collectAllRange(std::move(dispatchTasks));
    for (auto &r : results) {
      CO_RETURN_ON_ERROR(r);
    }
  }

  co_return Void{};
}

CoTryTask<void> StorageClientTxn::batchReadDirect(const std::vector<ReadIO *> &readIOs,
                                                  const flat::UserInfo &userInfo,
                                                  const ReadOptions &options) {
  ClientRequestContext requestCtx(MethodType::batchRead, userInfo, &options.debug(), config_, readIOs.size());
  std::vector<ReadIO *> failedIOs;
  co_return co_await batchReadWithRetry(requestCtx, readIOs, userInfo, options, failedIOs);
}

}  // namespace hf3fs::storage::client::txn
