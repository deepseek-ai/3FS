#pragma once

#include <folly/Utility.h>
#include <folly/logging/xlog.h>
#include <memory.h>
#include <memory>
#include <type_traits>
#include <utility>

#include "common/kv/IKVEngine.h"
#include "common/kv/ITransaction.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"

namespace hf3fs::kv {

template <typename RetryStrategy>
class WithTransaction : public folly::MoveOnly {
 public:
  WithTransaction(RetryStrategy strategy)
      : strategy_(std::move(strategy)) {}

  template <typename Handler>
  std::invoke_result_t<Handler, IReadOnlyTransaction &> run(std::unique_ptr<IReadOnlyTransaction> txn,
                                                            Handler &&handler) {
    co_return co_await run(*txn, std::forward<Handler>(handler));
  }

  template <typename Handler>
  std::invoke_result_t<Handler, IReadWriteTransaction &> run(std::unique_ptr<IReadWriteTransaction> txn,
                                                             Handler &&handler) {
    co_return co_await run(*txn, std::forward<Handler>(handler));
  }

  template <typename Handler>
  std::invoke_result_t<Handler, IReadOnlyTransaction &> run(IReadOnlyTransaction &txn, Handler &&handler) {
    auto result = strategy_.init(&txn);
    CO_RETURN_ON_ERROR(result);

    while (true) {
      auto result = co_await handler(txn);
      if (!result.hasError()) {
        co_return std::move(result);
      }
      auto retryResult = co_await strategy_.onError(&txn, std::move(result.error()));
      CO_RETURN_ON_ERROR(retryResult);
    }
  }

  template <typename Handler>
  std::invoke_result_t<Handler, IReadWriteTransaction &> run(IReadWriteTransaction &txn, Handler &&handler) {
    auto result = strategy_.init(&txn);
    CO_RETURN_ON_ERROR(result);

    while (true) {
      auto result = co_await runAndCommit(txn, std::forward<Handler>(handler));
      if (!result.hasError()) {
        co_return std::move(result);
      }
      auto retryResult = co_await strategy_.onError(&txn, std::move(result.error()));
      CO_RETURN_ON_ERROR(retryResult);
    }
  }

  RetryStrategy &getStrategy() { return strategy_; }

 private:
  template <typename Handler>
  std::invoke_result_t<Handler, IReadWriteTransaction &> runAndCommit(IReadWriteTransaction &txn, Handler &&handler) {
    auto result = co_await handler(txn);
    if (!result.hasError()) {
      auto commitResult = co_await txn.commit();
      CO_RETURN_ON_ERROR(commitResult);
    }
    co_return std::move(result);
  }

  RetryStrategy strategy_;
};

// Like TransactionHelper::listByPrefix, but splits the scan across multiple read-only
// transactions (each batch retried via the given strategy) so that listing a large range
// does not hit single-transaction limits (e.g. FDB 5s transaction_too_old).
// Note: there is no snapshot consistency across batches.
template <typename RetryStrategy>
CoTryTask<std::vector<IReadOnlyTransaction::KeyValue>> listByPrefixMultiTxn(
    IKVEngine &engine,
    std::string_view prefix,
    TransactionHelper::ListByPrefixOptions options,
    RetryStrategy strategy,
    size_t batchLimit = 8192) {
  assert(!prefix.empty() && prefix[0] != '\xff');
  assert(batchLimit > 0);
  String beginKey(prefix);
  String endKey = TransactionHelper::prefixListEndKey(prefix);
  bool inclusive = options.inclusive;
  std::vector<IReadOnlyTransaction::KeyValue> res;
  while (options.limit == 0 || res.size() < options.limit) {
    size_t limit = options.limit == 0 ? batchLimit : std::min(batchLimit, options.limit - res.size());
    auto batch = co_await WithTransaction(strategy).run(
        engine.createReadonlyTransaction(),
        [&](IReadOnlyTransaction &txn) -> CoTryTask<IReadOnlyTransaction::GetRangeResult> {
          IReadOnlyTransaction::KeySelector begin(beginKey, inclusive);
          IReadOnlyTransaction::KeySelector end(endKey, false);
          if (options.snapshot) {
            co_return co_await txn.snapshotGetRange(begin, end, static_cast<int32_t>(limit));
          }
          co_return co_await txn.getRange(begin, end, static_cast<int32_t>(limit));
        });
    CO_RETURN_ON_ERROR(batch);
    for (auto &kv : batch->kvs) {
      XLOGF_IF(FATAL, !kv.key.starts_with(prefix), "key {} not start with {}", kv.key, prefix);
      res.push_back(std::move(kv));
    }
    if (!batch->hasMore) {
      break;
    }
    assert(!batch->kvs.empty());
    beginKey = res.back().key;
    inclusive = false;
  }
  co_return res;
}

}  // namespace hf3fs::kv
