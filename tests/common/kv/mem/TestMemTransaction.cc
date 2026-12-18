#include <double-conversion/utils.h>
#include <folly/Conv.h>
#include <folly/Random.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/GtestHelpers.h>
#include <gtest/gtest.h>
#include <string>
#include <string_view>

#include "common/kv/IKVEngine.h"
#include "common/kv/ITransaction.h"
#include "common/kv/mem/MemKV.h"
#include "common/kv/mem/MemKVEngine.h"
#include "fmt/core.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::kv {

class TestMemTransaction : public ::testing::Test {
 protected:
  constexpr static auto testKey = "unittest.foo";
  constexpr static auto testKey2 = "unittest.foo1";
  constexpr static auto testKey3 = "unittest.foo2";
  constexpr static auto testValue = "unittest.bar";

  CoTryTask<void> setupTestKeys() {
    auto transaction = engine_.createReadWriteTransaction();
    auto result = co_await transaction->set(testKey, testValue);
    CO_RETURN_ON_ERROR(result);
    result = co_await transaction->set(testKey2, testValue);
    CO_RETURN_ON_ERROR(result);
    result = co_await transaction->set(testKey3, testValue);
    CO_RETURN_ON_ERROR(result);
    auto commit = co_await transaction->commit();
    CO_RETURN_ON_ERROR(commit);
    co_return Void();
  }

  void blockingSetupTestKeys() {
    folly::coro::blockingWait([&]() -> CoTask<void> {
      auto result = co_await setupTestKeys();
      EXPECT_TRUE(result.hasValue());
    }());
  }

  MemKVEngine engine_;
};

TEST_F(TestMemTransaction, SetValue) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto oldTransaction = engine_.createReadWriteTransaction();

    auto result = co_await setupTestKeys();
    EXPECT_TRUE(result.hasValue());

    auto readOldResult = co_await oldTransaction->get(testKey);
    EXPECT_TRUE(readOldResult.hasValue());
    EXPECT_FALSE(readOldResult.value().has_value());

    auto newTransaction = engine_.createReadWriteTransaction();
    auto readNewResult = co_await newTransaction->get(testKey);
    EXPECT_TRUE(readNewResult.hasValue());
    EXPECT_TRUE(readNewResult.value().has_value());
  }());
}

TEST_F(TestMemTransaction, SnapshotGet) {
  blockingSetupTestKeys();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto transaction = engine_.createReadonlyTransaction();
    auto result = co_await transaction->snapshotGet(testKey);
    EXPECT_TRUE(result.hasValue());
    EXPECT_TRUE(result.value().has_value());
    EXPECT_EQ(result.value().value(), testValue);
  }());
}

TEST_F(TestMemTransaction, GetRangeSnapshot) {
  blockingSetupTestKeys();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto transaction = engine_.createReadonlyTransaction();
    IReadOnlyTransaction::KeySelector begin(testKey, true);
    IReadOnlyTransaction::KeySelector end(testKey, true);
    auto result = co_await transaction->snapshotGetRange(begin, end, 100);
    EXPECT_TRUE(result.hasValue());

    auto value = std::move(result.value());
    EXPECT_EQ(value.kvs.size(), 1);
    EXPECT_EQ(value.kvs.front().key, testKey);
    EXPECT_FALSE(value.hasMore);
  }());
}

TEST_F(TestMemTransaction, GetRangeSnapshot2) {
  blockingSetupTestKeys();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto transaction = engine_.createReadonlyTransaction();
    IReadOnlyTransaction::KeySelector begin(testKey, false);
    IReadOnlyTransaction::KeySelector end(testKey3, false);
    auto result = co_await transaction->snapshotGetRange(begin, end, 100);
    EXPECT_TRUE(result.hasValue());

    auto value = std::move(result.value());
    EXPECT_EQ(value.kvs.size(), 1);
    EXPECT_EQ(value.kvs.front().key, testKey2);
    EXPECT_FALSE(value.hasMore);
  }());
}

TEST_F(TestMemTransaction, GetRangeSnapshot3) {
  blockingSetupTestKeys();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto transaction = engine_.createReadonlyTransaction();
    IReadOnlyTransaction::KeySelector begin(testKey, true);
    IReadOnlyTransaction::KeySelector end(testKey3, true);
    auto result = co_await transaction->snapshotGetRange(begin, end, 2);
    EXPECT_TRUE(result.hasValue());

    auto value = std::move(result.value());
    EXPECT_EQ(value.kvs.size(), 2);
    EXPECT_EQ(value.kvs.front().key, testKey);
    EXPECT_TRUE(value.hasMore);
  }());
}

TEST_F(TestMemTransaction, ExclusiveRangeReadsOwnWrites) {
  blockingSetupTestKeys();
  for (bool snapshot : {false, true}) {
    for (bool changeStartKey : {false, true}) {
      SCOPED_TRACE(fmt::format("snapshot={}, changeStartKey={}", snapshot, changeStartKey));
      folly::coro::blockingWait([&]() -> CoTask<void> {
        auto transaction = engine_.createReadWriteTransaction();
        auto read = [&]() -> CoTryTask<IReadOnlyTransaction::GetRangeResult> {
          IReadOnlyTransaction::KeySelector begin(testKey, false), end(testKey3, true);
          if (snapshot) co_return co_await transaction->snapshotGetRange(begin, end, 100);
          co_return co_await transaction->getRange(begin, end, 100);
        };
        // A mutation at the exclusive boundary must be excluded. When there is no such
        // mutation, the first change above the boundary must still be merged into the read.
        if (changeStartKey) CO_ASSERT_OK(co_await transaction->set(testKey, "excluded"));
        CO_ASSERT_OK(co_await transaction->set(testKey2, "updated"));
        auto updated = co_await read();
        CO_ASSERT_OK(updated);
        CO_ASSERT_EQ(updated->kvs.size(), 2);
        CO_ASSERT_EQ(updated->kvs[0].key, testKey2);
        CO_ASSERT_EQ(updated->kvs[0].value, "updated");
        CO_ASSERT_EQ(updated->kvs[1].key, testKey3);
        CO_ASSERT_FALSE(updated->hasMore);

        CO_ASSERT_OK(co_await transaction->clear(testKey2));
        auto cleared = co_await read();
        CO_ASSERT_OK(cleared);
        CO_ASSERT_EQ(cleared->kvs.size(), 1);
        CO_ASSERT_EQ(cleared->kvs[0].key, testKey3);
        CO_ASSERT_FALSE(cleared->hasMore);

        CO_ASSERT_OK(co_await transaction->set("unittest.foo0", "inserted"));
        auto inserted = co_await read();
        CO_ASSERT_OK(inserted);
        CO_ASSERT_EQ(inserted->kvs.size(), 2);
        CO_ASSERT_EQ(inserted->kvs[0].key, "unittest.foo0");
        CO_ASSERT_EQ(inserted->kvs[0].value, "inserted");
        CO_ASSERT_EQ(inserted->kvs[1].key, testKey3);
        CO_ASSERT_FALSE(inserted->hasMore);
      }());
    }
  }
}

TEST_F(TestMemTransaction, Get) {
  blockingSetupTestKeys();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto transaction = engine_.createReadWriteTransaction();
    auto result = co_await transaction->get(testKey);
    EXPECT_TRUE(result.hasValue());
    EXPECT_TRUE(result.value().has_value());
    EXPECT_EQ(result.value().value(), testValue);
  }());
}

TEST_F(TestMemTransaction, Clear) {
  blockingSetupTestKeys();
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto transaction = engine_.createReadWriteTransaction();
    auto result = co_await transaction->clear(testKey);
    EXPECT_TRUE(result.hasValue());
    result = co_await transaction->clear(testKey2);
    EXPECT_TRUE(result.hasValue());
    result = co_await transaction->clear(testKey3);
    EXPECT_TRUE(result.hasValue());
    auto commit = co_await transaction->commit();
    EXPECT_TRUE(commit.hasValue());
    auto cancel = co_await transaction->cancel();
    EXPECT_TRUE(cancel.hasValue());
  }());
}

TEST_F(TestMemTransaction, TransactionNoConflict) {
  constexpr auto M = 8;
  constexpr auto N = 10000;

  blockingSetupTestKeys();

  std::atomic<size_t> conflictTimes{0};
  folly::CPUThreadPoolExecutor executor(M);
  auto parallelSet = [&]() -> CoTask<void> {
    for (auto i = 0; i < M; ++i) {
      auto func = [&]() -> CoTask<void> {
        for (auto j = 0; j < N; ++j) {
          auto tr = engine_.createReadWriteTransaction();
          auto key = std::to_string(j % (N / 100));
          co_await tr->snapshotGet(key);
          co_await tr->set(key, key);
          auto result = co_await tr->commit();
          if (result.hasError()) {
            if (result.error().code() == TransactionCode::kConflict) {
              ++conflictTimes;
            }
          }
        }
        co_return;
      };
      folly::coro::co_invoke(func).scheduleOn(co_await folly::coro::co_current_executor).start();
    }
  };
  folly::coro::blockingWait(folly::coro::co_invoke(parallelSet).scheduleOn(&executor));
  executor.join();

  ASSERT_EQ(conflictTimes, 0);
}

TEST_F(TestMemTransaction, TransactionConflict) {
  constexpr auto M = 8;
  constexpr auto N = 10000;

  enum OP { GET, SNAPSHOT_GET, ADD_READ_CONFLICT };

  blockingSetupTestKeys();
  for (const auto op : {GET, SNAPSHOT_GET, ADD_READ_CONFLICT}) {
    std::atomic<size_t> conflictTimes{0};
    folly::CPUThreadPoolExecutor executor(M);
    auto parallelSet = [&]() -> CoTask<void> {
      for (auto i = 0; i < M; ++i) {
        auto func = [&]() -> CoTask<void> {
          for (auto j = 0; j < N; ++j) {
            auto tr = engine_.createReadWriteTransaction();
            auto key = std::to_string(j % (N / 100));
            switch (op) {
              case GET:
                co_await tr->get(key);
                break;
              case SNAPSHOT_GET:
                co_await tr->snapshotGet(key);
                break;
              case ADD_READ_CONFLICT:
              default:
                co_await tr->addReadConflict(key);
                break;
            }
            co_await tr->set(key, key);
            auto result = co_await tr->commit();
            if (result.hasError()) {
              if (result.error().code() == TransactionCode::kConflict) {
                ++conflictTimes;
              }
            }
          }
          co_return;
        };
        folly::coro::co_invoke(func).scheduleOn(co_await folly::coro::co_current_executor).start();
      }
    };

    folly::coro::blockingWait(folly::coro::co_invoke(parallelSet).scheduleOn(&executor));
    executor.join();

    fmt::print("Transaction conflict times: {}\n", conflictTimes.load());
    if (op != SNAPSHOT_GET) {
      ASSERT_NE(conflictTimes, 0);
    } else {
      ASSERT_EQ(conflictTimes, 0);
    }
  }
}

TEST_F(TestMemTransaction, VersionstampedKey) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    std::string_view prefix = "key";
    auto key = fmt::format("{}0000000000", prefix);
    for (size_t i = 0; i < 100; i++) {
      auto tr = engine_.createReadWriteTransaction();
      CO_ASSERT_OK(co_await tr->setVersionstampedKey(key, prefix.size(), folly::to<std::string>(i)));
      CO_ASSERT_OK(co_await tr->commit());
    }
    CO_ASSERT_EQ(prefix, "key");

    auto tr = engine_.createReadonlyTransaction();
    auto result = co_await tr->getRange({prefix, true}, {TransactionHelper::prefixListEndKey(prefix), false}, 120);
    CO_ASSERT_OK(result);
    CO_ASSERT_EQ(result->kvs.size(), 100);
    for (size_t i = 0; i < 100; i++) {
      auto [key, value] = result->kvs.at(i).pair();
      CO_ASSERT_EQ(key.substr(0, prefix.size()), prefix);
      CO_ASSERT_EQ(key.size(), prefix.size() + 10);
      CO_ASSERT_EQ(value, folly::to<std::string>(i));
    }
  }());
}

TEST_F(TestMemTransaction, VersionstampedValue) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    std::string key("key");
    std::string buffer(1024, 'a');
    std::string prev;
    for (size_t i = 0; i < 100; i++) {
      auto offset = folly::Random::rand32(1024 - 10);
      {
        auto tr = engine_.createReadWriteTransaction();
        CO_ASSERT_OK(co_await tr->setVersionstampedValue(key, buffer, offset));
        CO_ASSERT_OK(co_await tr->commit());
      }

      {
        auto tr = engine_.createReadonlyTransaction();
        auto value = co_await tr->get(key);
        CO_ASSERT_OK(value);
        CO_ASSERT_TRUE(value->has_value());
        auto str = **value;
        CO_ASSERT_EQ(str.substr(0, offset), buffer.substr(0, offset));
        CO_ASSERT_GE(str.substr(offset, 10), prev);
        CO_ASSERT_EQ(str.substr(offset + 10), buffer.substr(offset + 10));
        prev = str.substr(offset, 10);
      }
    }
  }());
}

TEST_F(TestMemTransaction, WriteConflictRangeFencesReadersWithoutMutating) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    blockingSetupTestKeys();
    // Readers that observed the range before the barrier, by point read,
    // declared read conflict or range read.
    auto pointReader = engine_.createReadWriteTransaction();
    auto declaredReader = engine_.createReadWriteTransaction();
    auto rangeReader = engine_.createReadWriteTransaction();
    auto outsideReader = engine_.createReadWriteTransaction();
    CO_ASSERT_OK(co_await pointReader->get(testKey2));
    CO_ASSERT_OK(co_await declaredReader->addReadConflict(testKey2));
    CO_ASSERT_OK(co_await rangeReader->getRange({testKey, true}, {testKey3, true}, 10));
    CO_ASSERT_OK(co_await outsideReader->get("unittest.other"));

    // A transaction with only a write conflict range still commits and has a
    // committed version, but writes nothing.
    auto barrier = engine_.createReadWriteTransaction();
    CO_ASSERT_ERROR(co_await barrier->addWriteConflictRange(testKey3, testKey2), StatusCode::kInvalidArg);
    CO_ASSERT_OK(co_await barrier->addWriteConflictRange(testKey2, testKey3));
    CO_ASSERT_OK(co_await barrier->commit());
    auto version = barrier->getCommittedVersionResult();
    CO_ASSERT_OK(version);
    CO_ASSERT_GT(*version, 0);
    {
      auto check = engine_.createReadonlyTransaction();
      auto value = co_await check->get(testKey2);
      CO_ASSERT_OK(value);
      CO_ASSERT_EQ(**value, testValue);
    }

    for (auto *reader : {&pointReader, &declaredReader, &rangeReader}) {
      CO_ASSERT_OK(co_await (*reader)->set("unittest.write", "x"));
      CO_ASSERT_ERROR(co_await (*reader)->commit(), TransactionCode::kConflict);
    }
    CO_ASSERT_OK(co_await outsideReader->set("unittest.write", "x"));
    CO_ASSERT_OK(co_await outsideReader->commit());

    // A reader that starts after the barrier is unaffected.
    auto later = engine_.createReadWriteTransaction();
    CO_ASSERT_OK(co_await later->get(testKey2));
    CO_ASSERT_OK(co_await later->set("unittest.write", "y"));
    CO_ASSERT_OK(co_await later->commit());

    // A transaction that neither writes nor fences has no committed version.
    auto empty = engine_.createReadWriteTransaction();
    CO_ASSERT_OK(co_await empty->get(testKey));
    CO_ASSERT_OK(co_await empty->commit());
    CO_ASSERT_FALSE(empty->getCommittedVersionResult());
  }());
}

// A commit ends the attempt, whatever its outcome and whether it wrote: until
// reset(), a successful onError() or cancel(), only the committed version may
// be queried.
TEST_F(TestMemTransaction, CommitEndsTheAttemptUntilReset) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    const String stamp(10, '\xff');
    const String stampedKey = String(testKey) + stamp;
    auto refusesEverything = [&](IReadWriteTransaction &txn) -> CoTask<void> {
      IReadOnlyTransaction::KeySelector begin(testKey, true), end(testKey3, true);
      CO_ASSERT_ERROR(co_await txn.get(testKey), StatusCode::kInvalidArg);
      CO_ASSERT_ERROR(co_await txn.snapshotGet(testKey), StatusCode::kInvalidArg);
      CO_ASSERT_ERROR(co_await txn.getRange(begin, end, 10), StatusCode::kInvalidArg);
      CO_ASSERT_ERROR(co_await txn.snapshotGetRange(begin, end, 10), StatusCode::kInvalidArg);
      CO_ASSERT_ERROR(co_await txn.getReadVersion(), StatusCode::kInvalidArg);
      CO_ASSERT_ERROR(co_await txn.addReadConflict(testKey), StatusCode::kInvalidArg);
      CO_ASSERT_ERROR(co_await txn.addReadConflictRange(testKey, testKey2), StatusCode::kInvalidArg);
      CO_ASSERT_ERROR(co_await txn.addWriteConflictRange(testKey, testKey2), StatusCode::kInvalidArg);
      CO_ASSERT_ERROR(co_await txn.set(testKey, testValue), StatusCode::kInvalidArg);
      CO_ASSERT_ERROR(co_await txn.clear(testKey), StatusCode::kInvalidArg);
      CO_ASSERT_ERROR(co_await txn.setVersionstampedKey(stampedKey, std::string_view(testKey).size(), testValue),
                      StatusCode::kInvalidArg);
      CO_ASSERT_ERROR(co_await txn.setVersionstampedValue(testKey, stamp, 0), StatusCode::kInvalidArg);
      CO_ASSERT_ERROR(co_await txn.commit(), StatusCode::kInvalidArg);
    };

    auto txn = engine_.createReadWriteTransaction();
    CO_ASSERT_OK(co_await txn->set(testKey, testValue));
    CO_ASSERT_OK(co_await txn->commit());
    const auto version = txn->getCommittedVersion();
    EXPECT_GT(version, 0);
    co_await refusesEverything(*txn);
    EXPECT_EQ(txn->getCommittedVersion(), version);
    CO_ASSERT_OK(txn->getCommittedVersionResult());
    txn->reset();
    auto value = co_await txn->get(testKey);
    CO_ASSERT_OK(value);
    EXPECT_EQ(*value, std::optional<String>(testValue));

    // A commit without writes ends the attempt as well.
    CO_ASSERT_OK(co_await txn->commit());
    co_await refusesEverything(*txn);
    txn->reset();

    // So does a failed commit, until the native retry starts the next attempt.
    CO_ASSERT_OK(co_await txn->get(testKey2));
    {
      auto other = engine_.createReadWriteTransaction();
      CO_ASSERT_OK(co_await other->set(testKey2, "unittest.newer"));
      CO_ASSERT_OK(co_await other->commit());
    }
    CO_ASSERT_OK(co_await txn->set(testKey2, testValue));
    CO_ASSERT_ERROR(co_await txn->commit(), TransactionCode::kConflict);
    co_await refusesEverything(*txn);
    txn->reset();
    CO_ASSERT_OK(co_await txn->get(testKey2));

    // A canceled transaction stays unusable until reset.
    CO_ASSERT_OK(co_await txn->commit());
    CO_ASSERT_OK(co_await txn->cancel());
    CO_ASSERT_TRUE((co_await txn->get(testKey)).hasError());
    txn->reset();
    CO_ASSERT_OK(co_await txn->get(testKey));
  }());
}

}  // namespace hf3fs::kv
