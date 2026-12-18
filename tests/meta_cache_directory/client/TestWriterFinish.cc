#include <array>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Sleep.h>
#include <gtest/gtest.h>
#include <map>
#include <stdexcept>

#include "common/kv/mem/MemKVEngine.h"
#include "common/kv/mem/MemTransaction.h"
#include "meta_cache_directory/client/Validator.h"
#include "meta_cache_directory/client/Writer.h"
#include "tests/GtestHelpers.h"
#include "tests/meta_cache_directory/common/ControlTestHelpers.h"
#include "tests/meta_cache_directory/common/MemoryDirectory.h"
#include "tests/meta_cache_directory/common/WriterTestHelpers.h"

namespace hf3fs::meta_cache_directory::test {
namespace {
using client::ControlView;
using client::Writer;

// Faults surround the production registration state machine. Gates run on the
// same executor as their test coroutine and expose foreground lifetime ordering.
class FinishDirectory final : public client::Directory {
 public:
  enum class BeginFailure { None, NotSent, Unknown, ShortReply };
  enum class FinishFailure { None, Error, Exception, ShortReply };

  CoTryTask<std::vector<client::BeginResult>> beginBatch(std::vector<client::Registration> requests) override {
    ++beginCalls;
    if (beginFailure == BeginFailure::NotSent) {
      std::vector<client::BeginResult> results;
      for (size_t i = 0; i < requests.size(); ++i) results.push_back({makeError(RPCCode::kTimeout), false});
      co_return results;
    }
    auto result = co_await memory.beginBatch(std::move(requests));
    if (beginFailure == BeginFailure::Unknown) co_return makeError(RPCCode::kTimeout);
    if (beginFailure == BeginFailure::ShortReply) co_return std::vector<client::BeginResult>{};
    co_return result;
  }
  CoTryTask<std::vector<Result<Void>>> finishBatch(std::vector<client::Completion> requests) override {
    calls.push_back(requests);
    firstEntered.post();
    if (holdFirst) co_await allowFirst;
    if (finishFailure == FinishFailure::Error) co_return makeError(RPCCode::kTimeout, "injected finish failure");
    if (finishFailure == FinishFailure::Exception) throw std::runtime_error("injected finish exception");
    if (finishFailure == FinishFailure::ShortReply) co_return std::vector<Result<Void>>{};
    co_return co_await memory.finishBatch(std::move(requests));
  }
  CoTask<void> readWords(std::span<const client::WordRead> reads, std::span<Result<uint64_t>> words) override {
    co_await memory.readWords(reads, words);
  }
  CoTryTask<std::vector<Result<Void>>> probeBatch(std::vector<ShardDescriptor> descriptors) override {
    co_return co_await memory.probeBatch(std::move(descriptors));
  }

  MemoryDirectory memory;
  BeginFailure beginFailure = BeginFailure::None;
  FinishFailure finishFailure = FinishFailure::None;
  size_t beginCalls = 0;
  bool holdFirst = false;
  folly::coro::Baton firstEntered, allowFirst;
  std::vector<std::vector<client::Completion>> calls;
};

class PartialDirectory final : public client::Directory {
 public:
  CoTryTask<std::vector<client::BeginResult>> beginBatch(std::vector<client::Registration> requests) override {
    if (throwDuringBegin) {
      const auto &request = requests.front();
      CO_RETURN_ON_ERROR(
          co_await memory.begin(request.descriptor, request.attempt, request.buckets, request.commitFence));
      throw std::runtime_error("injected begin exception");
    }
    if (!mixedBegin) co_return co_await memory.beginBatch(std::move(requests));
    std::vector<client::BeginResult> results;
    for (const auto &request : requests) {
      if (request.descriptor.shard == 0) {
        results.push_back({makeError(RPCCode::kTimeout), false});
      } else {
        auto begun = co_await memory.begin(request.descriptor, request.attempt, request.buckets, request.commitFence);
        CO_RETURN_ON_ERROR(begun);
        // This group's begin reached the directory, but its reply was lost.
        results.push_back({makeError(RPCCode::kTimeout), true});
      }
    }
    co_return results;
  }
  CoTryTask<std::vector<Result<Void>>> finishBatch(std::vector<client::Completion> requests) override {
    calls.push_back(requests);
    std::vector<Result<Void>> result;
    for (const auto &request : requests) {
      if (failSecondFinish && request.descriptor.shard == 1)
        result.push_back(makeError(RPCCode::kTimeout));
      else
        result.push_back(co_await memory.finish(request.descriptor, request.attempt, request.upperBound));
    }
    co_return result;
  }
  CoTask<void> readWords(std::span<const client::WordRead> reads, std::span<Result<uint64_t>> words) override {
    co_await memory.readWords(reads, words);
  }
  CoTryTask<std::vector<Result<Void>>> probeBatch(std::vector<ShardDescriptor> descriptors) override {
    co_return co_await memory.probeBatch(std::move(descriptors));
  }
  bool mixedBegin = false;
  bool throwDuringBegin = false;
  bool failSecondFinish = true;
  AllShardsDirectory memory;
  std::vector<std::vector<client::Completion>> calls;
};

class UnknownCommit final : public kv::MemTransaction {
 public:
  using MemTransaction::MemTransaction;
  CoTryTask<void> commit() override {
    CO_RETURN_ON_ERROR(co_await MemTransaction::commit());
    co_return makeError(TransactionCode::kMaybeCommitted);
  }
};

class RejectedCommit final : public kv::MemTransaction {
 public:
  using MemTransaction::MemTransaction;
  CoTryTask<void> commit() override { co_return makeError(TransactionCode::kConflict); }
};

class DelayedCommit final : public kv::MemTransaction {
 public:
  using MemTransaction::MemTransaction;
  CoTryTask<void> commit() override {
    entered.post();
    co_await proceed;
    co_return co_await MemTransaction::commit();
  }
  folly::coro::Baton entered, proceed;
};

class TestWriterFinish : public ::testing::Test {
 protected:
  kv::MemKVEngine engine_;
};

TEST_F(TestWriterFinish, OnlyReleasedQueueConfigIsAcceptedButNotDumped) {
  using namespace std::literals;
  Writer::Config config;
  constexpr auto oldConfig = R"(
    batch_size = 256
    interval = '5ms'
    max_age = '2min'
    max_pending = 65536
    stop_timeout = '30s'
  )"sv;
  ASSERT_OK(config.update(oldConfig, false));
  ASSERT_OK(config.update(oldConfig, true));
  for (auto key : {"batch_size", "interval", "max_age", "max_pending", "stop_timeout"})
    EXPECT_EQ(config.toString().find(key), String::npos);
  for (auto key : {"maintenance_concurrency", "max_retries", "max_background_tasks", "max_background_finishes"}) {
    const auto value = fmt::format("{} = 1", key);
    EXPECT_FALSE(config.update(std::string_view(value), false));
    EXPECT_FALSE(config.update(std::string_view(value), true));
  }
  EXPECT_FALSE(config.update("unknown_writer_option = 1"sv, false));
}

TEST_F(TestWriterFinish, ForegroundFinishMustCompleteBeforeCommitReturns) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(engine_, 100_ms, 200_ms);
    FinishDirectory directory;
    directory.holdFirst = true;
    CO_ASSERT_OK(co_await activate(store, directory.memory.descriptor));
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Writer writer(directory, view);
    std::array deps{inShard(Dependency::point("foreground"))};
    kv::MemTransaction txn(engine_.getKV());
    CO_ASSERT_OK(co_await txn.set(deps[0].key, "committed"));
    bool returned = false;
    auto commit = [&]() -> CoTask<CommitResult> {
      auto result = co_await commitWith(writer, txn, deps);
      returned = true;
      co_return result;
    };
    auto release = [&]() -> CoTask<void> {
      co_await directory.firstEntered;
      EXPECT_FALSE(returned);
      EXPECT_GT(txn.getCommittedVersion(), 0);
      EXPECT_EQ(directory.memory.word(deps[0].bucket()), kLocked);
      directory.allowFirst.post();
    };
    auto [result, ignored] = co_await folly::coro::collectAll(commit(), release());
    co_await writer.stop();
    EXPECT_EQ(result.outcome, CommitOutcome::Committed);
    CO_ASSERT_EQ(directory.calls.size(), 1);
    EXPECT_EQ(directory.memory.word(deps[0].bucket()), result.version);
  }());
}

TEST_F(TestWriterFinish, FailedForegroundHasNoRetriesAndServerRecoversCommittedWrite) {
  for (auto failure : {FinishDirectory::FinishFailure::Error,
                       FinishDirectory::FinishFailure::Exception,
                       FinishDirectory::FinishFailure::ShortReply}) {
    SCOPED_TRACE(int(failure));
    folly::coro::blockingWait([&]() -> CoTask<void> {
      kv::MemKVEngine engine;
      auto store = ControlStore::forTesting(engine, 100_ms, 200_ms);
      FinishDirectory directory;
      directory.finishFailure = failure;
      CO_ASSERT_OK(co_await activate(store, directory.memory.descriptor));
      ControlView view(store);
      CO_ASSERT_OK(co_await view.refresh());
      Writer writer(directory, view);
      std::array deps{inShard(Dependency::point("failed-foreground"))};
      kv::MemTransaction txn(engine.getKV());
      CO_ASSERT_OK(co_await txn.set(deps[0].key, "committed"));
      const auto result = co_await commitWith(writer, txn, deps);
      EXPECT_EQ(result.outcome, CommitOutcome::Committed);
      EXPECT_TRUE(result.commitStatus.isOK());
      CO_ASSERT_EQ(directory.calls.size(), 1);
      EXPECT_EQ(directory.calls.front().front().upperBound, result.version);
      EXPECT_EQ(directory.memory.word(deps[0].bucket()), kLocked);
      co_await folly::coro::sleep(std::chrono::milliseconds(10));
      co_await writer.stop();
      EXPECT_EQ(directory.calls.size(), 1);
      CO_ASSERT_OK(co_await directory.memory.recover(store));
      EXPECT_NE(directory.memory.word(deps[0].bucket()), kLocked);
      EXPECT_GE(directory.memory.word(deps[0].bucket()), *result.version);
      auto read = engine.createReadonlyTransaction();
      auto value = co_await read->get(deps[0].key);
      CO_ASSERT_OK(value);
      EXPECT_EQ(*value, std::optional<String>("committed"));
    }());
  }
}

TEST_F(TestWriterFinish, NoEffectFinishFailurePreservesBusinessErrorAndDoesNotRetry) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(engine_, 100_ms, 200_ms);
    FinishDirectory directory;
    directory.finishFailure = FinishDirectory::FinishFailure::Error;
    CO_ASSERT_OK(co_await activate(store, directory.memory.descriptor));
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Writer writer(directory, view);
    std::array deps{inShard(Dependency::point("rejected-commit"))};
    RejectedCommit txn(engine_.getKV());
    CO_ASSERT_OK(co_await txn.set(deps[0].key, "not committed"));
    const auto result = co_await commitWith(writer, txn, deps);
    co_await writer.stop();
    EXPECT_EQ(result.outcome, CommitOutcome::NoEffect);
    EXPECT_EQ(result.commitStatus.code(), TransactionCode::kConflict);
    CO_ASSERT_EQ(directory.calls.size(), 1);
    EXPECT_FALSE(directory.calls.front().front().upperBound);
    EXPECT_EQ(directory.memory.word(deps[0].bucket()), kLocked);
    CO_ASSERT_OK(co_await directory.memory.recover(store));
    EXPECT_NE(directory.memory.word(deps[0].bucket()), kLocked);
    auto read = engine_.createReadonlyTransaction();
    auto value = co_await read->get(deps[0].key);
    CO_ASSERT_OK(value);
    EXPECT_FALSE(value->has_value());
  }());
}

TEST_F(TestWriterFinish, CanceledStopWaitsForForegroundFinish) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(engine_, 100_ms, 200_ms);
    FinishDirectory directory;
    directory.holdFirst = true;
    CO_ASSERT_OK(co_await activate(store, directory.memory.descriptor));
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Writer writer(directory, view);
    std::array deps{inShard(Dependency::point("held-finish"))};
    kv::MemTransaction txn(engine_.getKV());
    CO_ASSERT_OK(co_await txn.set(deps[0].key, "committed"));
    bool stopped = false;
    folly::coro::Baton stopping;
    auto stop = [&]() -> CoTask<void> {
      co_await directory.firstEntered;
      stopping.post();
      folly::CancellationSource cancellation;
      cancellation.requestCancellation();
      co_await folly::coro::co_withCancellation(cancellation.getToken(), writer.stop());
      stopped = true;
    };
    auto release = [&]() -> CoTask<void> {
      co_await stopping;
      co_await folly::coro::sleep(std::chrono::milliseconds(10));
      EXPECT_FALSE(stopped);
      kv::MemTransaction late(engine_.getKV());
      CO_ASSERT_ERROR(co_await writer.prepare(late, deps), RPCCode::kRequestRefused);
      directory.allowFirst.post();
    };
    auto [committed, ignored, ignored2] =
        co_await folly::coro::collectAll(commitWith(writer, txn, deps), stop(), release());
    EXPECT_TRUE(stopped);
    EXPECT_EQ(committed.outcome, CommitOutcome::Committed);
    CO_ASSERT_EQ(directory.calls.size(), 1);
    EXPECT_EQ(directory.memory.word(deps[0].bucket()), committed.version);
  }());
}

TEST_F(TestWriterFinish, ConcurrentAttemptsNeverMergeTheirFinishRequests) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(engine_, 100_ms, 200_ms);
    FinishDirectory directory;
    directory.finishFailure = FinishDirectory::FinishFailure::Error;
    CO_ASSERT_OK(co_await activate(store, directory.memory.descriptor));
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Writer writer(directory, view);
    std::array firstDeps{inShard(Dependency::point("independent-first"))};
    std::array secondDeps{inShard(Dependency::point("independent-second"))};
    kv::MemTransaction first(engine_.getKV()), second(engine_.getKV());
    CO_ASSERT_OK(co_await first.set(firstDeps[0].key, "one"));
    CO_ASSERT_OK(co_await second.set(secondDeps[0].key, "two"));
    auto [one, two] =
        co_await folly::coro::collectAll(commitWith(writer, first, firstDeps), commitWith(writer, second, secondDeps));
    co_await writer.stop();
    EXPECT_EQ(one.outcome, CommitOutcome::Committed);
    EXPECT_EQ(two.outcome, CommitOutcome::Committed);
    EXPECT_EQ(directory.calls.size(), 2);
    std::map<uint64_t, size_t> attempts;
    for (const auto &call : directory.calls) {
      CO_ASSERT_EQ(call.size(), 1);
      ++attempts[call[0].attempt.sequence];
    }
    EXPECT_EQ(attempts.size(), 2);
    for (const auto &[id, calls] : attempts) EXPECT_EQ(calls, 1);
  }());
}

TEST_F(TestWriterFinish, PartialSuccessIsNotRetriedAndOnlyFailedShardNeedsRecovery) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(engine_, 100_ms, 200_ms);
    PartialDirectory directory;
    CO_ASSERT_OK(co_await activate(store, directory.memory.descriptorOf(0)));
    CO_ASSERT_OK(co_await activate(store, directory.memory.descriptorOf(1)));
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Writer writer(directory, view);
    std::array deps{inShard(Dependency::point("partial-zero"), 0), inShard(Dependency::point("partial-one"), 1)};
    kv::MemTransaction txn(engine_.getKV());
    for (const auto &dependency : deps) CO_ASSERT_OK(co_await txn.set(dependency.key, "committed"));
    auto result = co_await commitWith(writer, txn, deps);
    co_await writer.stop();
    EXPECT_EQ(result.outcome, CommitOutcome::Committed);
    CO_ASSERT_EQ(directory.calls.size(), 1);
    EXPECT_EQ(directory.calls.front().size(), 2);
    EXPECT_EQ(directory.memory.word(deps[0].bucket()), result.version);
    EXPECT_EQ(directory.memory.word(deps[1].bucket()), kLocked);
    CO_ASSERT_OK(co_await directory.memory.engine().recover(store, 1, 0_ns, 30_s, 256));
    EXPECT_EQ(directory.memory.word(deps[0].bucket()), result.version);
    EXPECT_NE(directory.memory.word(deps[1].bucket()), kLocked);
    EXPECT_GE(directory.memory.word(deps[1].bucket()), *result.version);
  }());
}

TEST_F(TestWriterFinish, DefinitelyUnsentBeginSkipsTheEntireFinishPath) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(engine_, 100_ms, 200_ms);
    FinishDirectory directory;
    directory.beginFailure = FinishDirectory::BeginFailure::NotSent;
    CO_ASSERT_OK(co_await activate(store, directory.memory.descriptor));
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Writer writer(directory, view);
    std::array deps{inShard(Dependency::point("unsent"))};
    kv::MemTransaction txn(engine_.getKV());
    CO_ASSERT_OK(co_await txn.set(deps[0].key, "not committed"));
    const auto result = co_await commitWith(writer, txn, deps);
    co_await writer.stop();
    EXPECT_EQ(result.outcome, CommitOutcome::NoEffect);
    EXPECT_EQ(result.commitStatus.code(), RPCCode::kTimeout);
    EXPECT_EQ(directory.beginCalls, 1);
    EXPECT_EQ(directory.memory.beginCalls, 0);
    EXPECT_TRUE(directory.calls.empty());
    EXPECT_NE(directory.memory.word(deps[0].bucket()), kLocked);
  }());
}

TEST_F(TestWriterFinish, MixedBeginOnlyFinishesThePossiblyRegisteredShard) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(engine_, 100_ms, 200_ms);
    PartialDirectory directory;
    directory.mixedBegin = true;
    directory.failSecondFinish = false;
    CO_ASSERT_OK(co_await activate(store, directory.memory.descriptorOf(0)));
    CO_ASSERT_OK(co_await activate(store, directory.memory.descriptorOf(1)));
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Writer writer(directory, view);
    std::array deps{inShard(Dependency::point("never-sent"), 0), inShard(Dependency::point("lost-ack"), 1)};
    kv::MemTransaction txn(engine_.getKV());
    const auto result = co_await commitWith(writer, txn, deps);
    co_await writer.stop();
    EXPECT_EQ(result.commitStatus.code(), RPCCode::kTimeout);
    EXPECT_EQ(directory.memory.beginCalls, 1);
    CO_ASSERT_EQ(directory.calls.size(), 1);
    CO_ASSERT_EQ(directory.calls.front().size(), 1);
    EXPECT_EQ(directory.calls.front().front().descriptor.shard, 1);
    EXPECT_FALSE(directory.calls.front().front().upperBound);
    for (const auto &dependency : deps) EXPECT_NE(directory.memory.word(dependency.bucket()), kLocked);
  }());
}

TEST_F(TestWriterFinish, UnknownOrMalformedBeginRepliesRemainConservativeWithoutRetryingBegin) {
  for (auto failure : {FinishDirectory::BeginFailure::Unknown, FinishDirectory::BeginFailure::ShortReply}) {
    SCOPED_TRACE(int(failure));
    folly::coro::blockingWait([&]() -> CoTask<void> {
      kv::MemKVEngine engine;
      auto store = ControlStore::forTesting(engine, 100_ms, 200_ms);
      FinishDirectory directory;
      directory.beginFailure = failure;
      CO_ASSERT_OK(co_await activate(store, directory.memory.descriptor));
      ControlView view(store);
      CO_ASSERT_OK(co_await view.refresh());
      Writer writer(directory, view);
      std::array deps{inShard(Dependency::point("uncertain-begin"))};
      kv::MemTransaction txn(engine.getKV());
      const auto result = co_await commitWith(writer, txn, deps);
      co_await writer.stop();
      EXPECT_EQ(result.outcome, CommitOutcome::NoEffect);
      EXPECT_EQ(result.commitStatus.code(),
                failure == FinishDirectory::BeginFailure::Unknown ? RPCCode::kTimeout : StatusCode::kDataCorruption);
      EXPECT_EQ(directory.beginCalls, 1);
      EXPECT_EQ(directory.memory.beginCalls, 1);
      CO_ASSERT_EQ(directory.calls.size(), 1);
      EXPECT_FALSE(directory.calls.front().front().upperBound);
      EXPECT_NE(directory.memory.word(deps[0].bucket()), kLocked);
    }());
  }
}

TEST_F(TestWriterFinish, BeginExceptionFinishesPotentialRegistrationsOnceAndPreservesTheException) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(engine_, 100_ms, 200_ms);
    PartialDirectory directory;
    directory.throwDuringBegin = true;
    directory.failSecondFinish = false;
    CO_ASSERT_OK(co_await activate(store, directory.memory.descriptorOf(0)));
    CO_ASSERT_OK(co_await activate(store, directory.memory.descriptorOf(1)));
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Writer writer(directory, view);
    std::array deps{inShard(Dependency::point("begun-before-throw"), 0),
                    inShard(Dependency::point("not-begun-before-throw"), 1)};
    kv::MemTransaction txn(engine_.getKV());
    CO_ASSERT_OK(co_await txn.set(deps[0].key, "not committed"));
    auto result = co_await folly::coro::co_awaitTry(commitWith(writer, txn, deps));
    EXPECT_TRUE(result.hasException<std::runtime_error>());
    if (result.hasException()) EXPECT_NE(result.exception().what().find("injected begin exception"), String::npos);
    co_await writer.stop();
    EXPECT_EQ(directory.memory.beginCalls, 1);
    CO_ASSERT_EQ(directory.calls.size(), 1);
    CO_ASSERT_EQ(directory.calls.front().size(), 2);
    for (const auto &completion : directory.calls.front()) EXPECT_FALSE(completion.upperBound);
    for (const auto &dependency : deps) EXPECT_NE(directory.memory.word(dependency.bucket()), kLocked);
    auto read = engine_.createReadonlyTransaction();
    auto value = co_await read->get(deps[0].key);
    CO_ASSERT_OK(value);
    EXPECT_FALSE(value->has_value());
    kv::MemTransaction late(engine_.getKV());
    CO_ASSERT_ERROR(co_await writer.prepare(late, deps), RPCCode::kRequestRefused);
  }());
}

TEST_F(TestWriterFinish, UnknownCommitIsLeftToServerFenceRecovery) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(engine_, 100_ms, 200_ms);
    FinishDirectory directory;
    CO_ASSERT_OK(co_await activate(store, directory.memory.descriptor));
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Writer writer(directory, view);
    std::array deps{inShard(Dependency::point("unknown"))};
    kv::MemTransaction late(engine_.getKV());
    CO_ASSERT_OK(co_await late.set("late-write", "must conflict"));
    UnknownCommit txn(engine_.getKV());
    CO_ASSERT_OK(co_await txn.set(deps[0].key, "committed"));
    auto result = co_await commitWith(writer, txn, deps);
    co_await writer.stop();
    EXPECT_EQ(result.outcome, CommitOutcome::Unknown);
    EXPECT_TRUE(directory.calls.empty());
    EXPECT_EQ(directory.memory.word(deps[0].bucket()), kLocked);
    CO_ASSERT_OK(co_await late.addReadConflict(ControlKeys::fence(directory.memory.lastCommitFence.value)));
    CO_ASSERT_OK(co_await directory.memory.recover(store));
    EXPECT_NE(directory.memory.word(deps[0].bucket()), kLocked);
    EXPECT_GE(directory.memory.word(deps[0].bucket()), uint64_t(txn.getCommittedVersion()));
    CO_ASSERT_ERROR(co_await late.commit(), TransactionCode::kConflict);
  }());
}

TEST_F(TestWriterFinish, UnknownVersionFencePublishesFutureBoundAndRejectsOlderCache) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(engine_, 100_ms, 200_ms);
    FinishDirectory directory;
    CO_ASSERT_OK(co_await activate(store, directory.memory.descriptor));
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Writer::Config config;
    config.set_max_write_transaction_life_versions(3);
    Writer writer(directory, view, config);
    std::array deps{inShard(Dependency::point("unknown-version"))};
    UnknownCommit txn(engine_.getKV());
    CO_ASSERT_OK(co_await txn.set(deps[0].key, "committed"));
    auto result = co_await commitWith(writer, txn, deps);
    co_await writer.stop();
    EXPECT_EQ(result.outcome, CommitOutcome::Unknown);
    EXPECT_TRUE(directory.calls.empty());
    const auto fence = directory.memory.lastCommitFence;
    EXPECT_TRUE(fence.isVersion());
    config.set_max_write_transaction_life_versions(0);
    const auto beforeRecovery = engine_.getKV().version();
    EXPECT_LT(uint64_t(beforeRecovery), fence.value);
    CO_ASSERT_OK(co_await directory.memory.recover(store));
    EXPECT_EQ(directory.memory.word(deps[0].bucket()), fence.value);
    EXPECT_EQ(engine_.getKV().version(), beforeRecovery);
    client::Validator validator(directory, view);
    EXPECT_EQ(co_await validator.validate({client::Probe{deps[0].bucket(), uint64_t(beforeRecovery)}}),
              (std::vector{client::Verdict::Stale}));

    while (uint64_t(engine_.getKV().version()) < fence.value) {
      auto advance = engine_.createReadWriteTransaction();
      CO_ASSERT_OK(co_await advance->set("advance", "version"));
      CO_ASSERT_OK(co_await advance->commit());
    }
    // A later snapshot can validate against the already-published bound;
    // no second recovery pass is required to unlock the bucket.
    EXPECT_EQ(co_await validator.validate({client::Probe{deps[0].bucket(), uint64_t(engine_.getKV().version())}}),
              (std::vector{client::Verdict::Valid}));
  }());
}

TEST_F(TestWriterFinish, DestroyedAttemptLeavesRegistrationForServerRecovery) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(engine_, 100_ms, 200_ms);
    FinishDirectory directory;
    CO_ASSERT_OK(co_await activate(store, directory.memory.descriptor));
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Writer writer(directory, view);
    std::array deps{inShard(Dependency::point("dropped-attempt"))};
    kv::MemTransaction txn(engine_.getKV());
    CO_ASSERT_OK(co_await txn.set(deps[0].key, "late"));
    {
      auto attempt = co_await writer.prepare(txn, deps);
      CO_ASSERT_OK(attempt);
    }
    co_await writer.stop();
    EXPECT_TRUE(directory.calls.empty());
    EXPECT_EQ(directory.memory.word(deps[0].bucket()), kLocked);
    CO_ASSERT_OK(co_await directory.memory.recover(store));
    EXPECT_NE(directory.memory.word(deps[0].bucket()), kLocked);
    CO_ASSERT_ERROR(co_await txn.commit(), TransactionCode::kConflict);
  }());
}

TEST_F(TestWriterFinish, CanceledStopStillWaitsForAcceptedBypassCommit) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(engine_, 100_ms, 200_ms);
    FinishDirectory directory;
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Writer writer(directory, view);
    std::array deps{inShard(Dependency::point("bypass"))};
    DelayedCommit txn(engine_.getKV());
    CO_ASSERT_OK(co_await txn.set(deps[0].key, "committed"));
    bool stopped = false;
    folly::coro::Baton stopping;
    auto stop = [&]() -> CoTask<void> {
      co_await txn.entered;
      stopping.post();
      folly::CancellationSource cancellation;
      cancellation.requestCancellation();
      co_await folly::coro::co_withCancellation(cancellation.getToken(), writer.stop());
      stopped = true;
    };
    auto release = [&]() -> CoTask<void> {
      co_await stopping;
      co_await folly::coro::sleep(std::chrono::milliseconds(10));
      EXPECT_FALSE(stopped);
      txn.proceed.post();
    };
    auto [committed, ignored, ignored2] =
        co_await folly::coro::collectAll(commitWith(writer, txn, deps), stop(), release());
    EXPECT_TRUE(stopped);
    EXPECT_EQ(committed.outcome, CommitOutcome::Committed);
    EXPECT_EQ(directory.memory.beginCalls, 0);
    EXPECT_TRUE(directory.calls.empty());
    kv::MemTransaction late(engine_.getKV());
    CO_ASSERT_ERROR(co_await writer.prepare(late, deps), RPCCode::kRequestRefused);
  }());
}

}  // namespace
}  // namespace hf3fs::meta_cache_directory::test
