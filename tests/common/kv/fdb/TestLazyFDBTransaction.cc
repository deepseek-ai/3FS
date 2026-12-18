#include <atomic>
#include <boost/thread/barrier.hpp>
#include <folly/CancellationToken.h>
#include <folly/executors/ManualExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <thread>

#include "FDBTestBase.h"
#include "common/utils/Uuid.h"
#include "fdb/FDBKVEngine.h"
#include "fdb/FDBRetryStrategy.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::kv {
namespace {
class CountingExecutor : public folly::ManualExecutor {
 public:
  void add(folly::Func func) override {
    submissions_.fetch_add(1, std::memory_order_relaxed);
    folly::ManualExecutor::add(std::move(func));
  }

  size_t submissions() const { return submissions_.load(std::memory_order_relaxed); }

 private:
  std::atomic<size_t> submissions_{0};
};
}  // namespace

class TestLazyFDBTransaction : public FDBTestBase {
 protected:
  bool materialized(const FDBTransaction &txn) { return txn.tr_.has_value(); }
  std::unique_ptr<FDBTransaction> move(FDBTransaction &txn) {
    return std::unique_ptr<FDBTransaction>(new FDBTransaction(std::move(txn)));
  }
  std::shared_ptr<fdb::DB> takeDB() { return std::make_shared<fdb::DB>(std::move(db_)); }
};

TEST_F(TestLazyFDBTransaction, CacheHitSetupAndMoveDoNotCreateNativeTransaction) {
  auto engine = std::make_unique<FDBKVEngine>(std::move(db_));
  auto base = engine->createReadWriteTransaction();
  auto &txn = dynamic_cast<FDBTransaction &>(*base);
  FDBRetryStrategy retry;
  ASSERT_OK(retry.init(&txn));
  txn.reset();
  EXPECT_FALSE(materialized(txn));
  auto moved = move(txn);
  EXPECT_FALSE(materialized(*moved));
  // The lazy transaction owns the DB even after its creator is gone.
  base.reset();
  engine.reset();
  ASSERT_OK(folly::coro::blockingWait(moved->getReadVersion()));
  EXPECT_TRUE(materialized(*moved));
}

TEST_F(TestLazyFDBTransaction, MaxRetryDelayBeforeAndAfterFirstUse) {
  auto db = takeDB();
  FDBTransaction lazy(db);
  ASSERT_OK(lazy.setMaxRetryDelay(10_ms));
  EXPECT_FALSE(materialized(lazy));
  EXPECT_TRUE(folly::coro::blockingWait(lazy.onError(1020)));  // not_committed
  ASSERT_OK(folly::coro::blockingWait(lazy.getReadVersion()));
  ASSERT_OK(lazy.setMaxRetryDelay(20_ms));
  EXPECT_FALSE(folly::coro::blockingWait(lazy.onError(2000)));  // invalid_operation: not retryable

  FDBTransaction eager{fdb::Transaction(*db)};
  ASSERT_OK(eager.setMaxRetryDelay(10_ms));
  EXPECT_TRUE(folly::coro::blockingWait(eager.onError(1020)));
}

TEST_F(TestLazyFDBTransaction, CancelBeforeFirstUse) {
  auto db = takeDB();
  FDBTransaction txn(db);
  ASSERT_OK(folly::coro::blockingWait(txn.cancel()));
  auto result = folly::coro::blockingWait(txn.getReadVersion());
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().code(), TransactionCode::kCanceled);
  txn.reset();
  ASSERT_OK(folly::coro::blockingWait(txn.getReadVersion()));
}

TEST_F(TestLazyFDBTransaction, ReadVersionAfterPointAndRangeReadsNeedsNoExecutorSubmission) {
  auto db = takeDB();
  const auto key = "unittest.lazy.read-version." + Uuid::random().toHexString();
  for (bool rangeRead : {false, true}) {
    SCOPED_TRACE(rangeRead);
    FDBTransaction txn(db);
    txn.prefetchReadVersionOnRead();  // still lazy: applied on creation
    EXPECT_FALSE(materialized(txn));
    CountingExecutor executor;
    auto read = [&]() -> CoTask<void> {
      if (rangeRead) {
        auto value = co_await txn.snapshotGetRange({key, true}, {key, true}, 1);
        CO_ASSERT_OK(value);
        EXPECT_TRUE(value->kvs.empty());
      } else {
        auto value = co_await txn.snapshotGet(key);
        CO_ASSERT_OK(value);
        EXPECT_FALSE(value->has_value());
      }
      // Count inside the task, excluding start/finish and executor keep-alive
      // bookkeeping. The first version request must already be ready too.
      const auto before = executor.submissions();
      auto first = co_await txn.getReadVersion();
      CO_ASSERT_OK(first);
      EXPECT_EQ(executor.submissions(), before);
      for (size_t i = 0; i < 8; ++i) {
        auto again = co_await txn.getReadVersion();
        CO_ASSERT_OK(again);
        EXPECT_EQ(*again, *first);
        EXPECT_EQ(executor.submissions(), before);
      }
      auto moved = move(txn);
      auto afterMove = co_await moved->getReadVersion();
      CO_ASSERT_OK(afterMove);
      EXPECT_EQ(*afterMove, *first);
      EXPECT_EQ(executor.submissions(), before);
    };
    auto future = read().scheduleOn(&executor).start();
    while (!future.isReady()) executor.makeProgress();
    std::move(future).get();
  }
}

TEST_F(TestLazyFDBTransaction, ExplicitReadVersionKeepsTheRequestedSnapshot) {
  auto db = takeDB();
  const auto key = "unittest.lazy.read-version." + Uuid::random().toHexString();
  FDBTransaction old(db);
  auto version = folly::coro::blockingWait(old.getReadVersion());
  ASSERT_OK(version);

  FDBTransaction writer(db);
  ASSERT_OK(folly::coro::blockingWait(writer.set(key, "new")));
  ASSERT_OK(folly::coro::blockingWait(writer.commit()));
  FDBTransaction reader(db);
  reader.setReadVersion(*version);
  auto loaded = folly::coro::blockingWait(reader.snapshotGet(key));
  ASSERT_OK(loaded);
  EXPECT_FALSE(loaded->has_value());
  ASSERT_RESULT_EQ(*version, folly::coro::blockingWait(reader.getReadVersion()));

  FDBTransaction cleanup(db);
  ASSERT_OK(folly::coro::blockingWait(cleanup.clear(key)));
  ASSERT_OK(folly::coro::blockingWait(cleanup.commit()));
}

TEST_F(TestLazyFDBTransaction, ReadyReadVersionStillHonorsCancellation) {
  auto db = takeDB();
  FDBTransaction txn(db);
  ASSERT_OK(folly::coro::blockingWait(txn.snapshotGet("unittest.lazy.read-version.cancel")));
  auto version = folly::coro::blockingWait(txn.getReadVersion());
  ASSERT_OK(version);

  folly::CancellationSource cancellation;
  cancellation.requestCancellation();
  EXPECT_THROW(
      folly::coro::blockingWait(folly::coro::co_withCancellation(cancellation.getToken(), txn.getReadVersion())),
      folly::OperationCancelled);
  // Canceling one waiter must not cancel the transaction's shared prefetch.
  ASSERT_RESULT_EQ(*version, folly::coro::blockingWait(txn.getReadVersion()));

  ASSERT_OK(folly::coro::blockingWait(txn.cancel()));
  ASSERT_ERROR(folly::coro::blockingWait(txn.getReadVersion()), TransactionCode::kCanceled);
  txn.reset();
  ASSERT_OK(folly::coro::blockingWait(txn.getReadVersion()));
}

TEST_F(TestLazyFDBTransaction, ConcurrentFirstReadsAndWritesShareOneTransaction) {
  auto db = takeDB();
  FDBTransaction txn(db);
  constexpr size_t count = 16;
  boost::barrier start(count);
  std::vector<std::thread> workers;
  std::array<int64_t, count> versions{};
  for (size_t i = 0; i < count; ++i) {
    workers.emplace_back([&, i] {
      const auto key = "unittest.lazy.concurrent." + std::to_string(i);
      start.wait();
      if (i % 2 == 0) ASSERT_OK(folly::coro::blockingWait(txn.set(key, "value")));
      ASSERT_OK(folly::coro::blockingWait(txn.snapshotGet(key + "/absent")));
      auto version = folly::coro::blockingWait(txn.getReadVersion());
      ASSERT_OK(version);
      versions[i] = *version;
      if (i % 2 != 0) ASSERT_OK(folly::coro::blockingWait(txn.set(key, "value")));
    });
  }
  for (auto &worker : workers) worker.join();
  EXPECT_TRUE(materialized(txn));
  for (auto version : versions) EXPECT_EQ(version, versions[0]);
  for (size_t i = 0; i < count; ++i) {
    auto value = folly::coro::blockingWait(txn.get("unittest.lazy.concurrent." + std::to_string(i)));
    ASSERT_OK(value);
    ASSERT_TRUE(value->has_value());
    EXPECT_EQ(**value, "value");
  }
  ASSERT_OK(folly::coro::blockingWait(txn.commit()));
  FDBTransaction cleanup(db);
  ASSERT_OK(folly::coro::blockingWait(cleanup.clearRange("unittest.lazy.concurrent.", "unittest.lazy.concurrent/")));
  ASSERT_OK(folly::coro::blockingWait(cleanup.commit()));
}

TEST_F(TestLazyFDBTransaction, CreationErrorsSurfaceOnFirstUse) {
  auto db = takeDB();
  db->setTransactionOptions({static_cast<FDBTransactionOption>(-1)});
  FDBTransaction invalid(db);
  EXPECT_FALSE(materialized(invalid));
  auto failed = folly::coro::blockingWait(invalid.getReadVersion());
  ASSERT_FALSE(failed);
  EXPECT_NE(invalid.errcode(), 0);
  EXPECT_FALSE(invalid.setMaxRetryDelay(10_ms));
  invalid.reset();  // must not touch the broken native handle
  ASSERT_FALSE(folly::coro::blockingWait(invalid.getReadVersion()));
}

TEST_F(TestLazyFDBTransaction, ConflictOnlyBarrierHasAVersionAndRejectsAnOlderReader) {
  auto db = takeDB();
  const auto key = "unittest.fence." + Uuid::random().toHexString();
  auto end = key;
  end.push_back('\0');
  FDBTransaction reader(db), barrier(db);
  ASSERT_OK(folly::coro::blockingWait(reader.get(key)));
  ASSERT_OK(folly::coro::blockingWait(reader.set(key + "/write", "value")));
  EXPECT_FALSE(barrier.getCommittedVersionResult());
  ASSERT_ERROR(folly::coro::blockingWait(barrier.addWriteConflictRange(end, key)), StatusCode::kInvalidArg);
  ASSERT_OK(folly::coro::blockingWait(barrier.addWriteConflictRange(key, end)));
  ASSERT_OK(folly::coro::blockingWait(barrier.commit()));
  auto version = barrier.getCommittedVersionResult();
  ASSERT_OK(version);
  EXPECT_GE(*version, 0);
  ASSERT_ERROR(folly::coro::blockingWait(reader.commit()), TransactionCode::kConflict);
  barrier.reset();
  EXPECT_FALSE(barrier.getCommittedVersionResult());
}

}  // namespace hf3fs::kv
