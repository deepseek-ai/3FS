#include <folly/experimental/coro/BlockingWait.h>
#include <gtest/gtest.h>

#include "meta_cache_directory/client/Validator.h"
#include "tests/GtestHelpers.h"
#include "tests/meta_cache_directory/common/ControlTestHelpers.h"
#include "tests/meta_cache_directory/common/MemoryDirectory.h"

namespace hf3fs::meta_cache_directory::test {
using client::ControlView;
using client::Probe;
using client::Validator;
using client::Verdict;
namespace {

class TestValidator : public CacheFDBTestBase {};

// Fails the read of one bucket and leaves the other words of the call intact.
class FailOneWord final : public client::Directory {
 public:
  FailOneWord(client::Directory &inner, uint64_t bucket)
      : inner_(inner),
        bucket_(bucket) {}
  CoTryTask<std::vector<client::BeginResult>> beginBatch(std::vector<client::Registration> requests) override {
    return inner_.beginBatch(std::move(requests));
  }
  CoTryTask<std::vector<Result<Void>>> finishBatch(std::vector<client::Completion> requests) override {
    return inner_.finishBatch(std::move(requests));
  }
  CoTask<void> readWords(std::span<const client::WordRead> reads, std::span<Result<uint64_t>> words) override {
    co_await inner_.readWords(reads, words);
    for (size_t index = 0; index < reads.size(); ++index)
      if (reads[index].bucket == bucket_) words[index] = makeError(RPCCode::kTimeout);
  }
  CoTryTask<std::vector<Result<Void>>> probeBatch(std::vector<ShardDescriptor> descriptors) override {
    return inner_.probeBatch(std::move(descriptors));
  }

 private:
  client::Directory &inner_;
  uint64_t bucket_;
};

TEST_F(TestValidator, VerdictsFollowFloorLockAndVersion) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    MemoryDirectory directory;
    auto active = co_await activate(store, directory.descriptor);
    CO_ASSERT_OK(active);
    const auto floor = active->floorVersion;
    CO_ASSERT_GT(floor, 0);
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Validator validator(directory, view);
    EXPECT_TRUE(validator.readable(0));
    EXPECT_FALSE(validator.readable(1));  // no record: implicit BYPASS

    const auto a = inShard(Dependency::point("a")).bucket();
    const auto b = inShard(Dependency::point("b")).bucket();
    const auto other = inShard(Dependency::point("other"), 1).bucket();

    // A fresh table publishes 0: a value read at or after the floor is valid, an
    // older one is stale without a read, and an unreadable shard is unavailable.
    auto verdicts = co_await validator.validate({Probe{a, floor}, Probe{a, floor - 1}, Probe{other, floor}});
    EXPECT_EQ(verdicts, (std::vector{Verdict::Valid, Verdict::Stale, Verdict::Unavailable}));
    EXPECT_EQ(directory.reads, 1);  // one read for the whole shard-0 group

    directory.setWord(a, floor + 10);
    directory.setWord(b, kLocked);
    verdicts = co_await validator.validate({Probe{a, floor + 9}, Probe{a, floor + 10}, Probe{b, floor + 100}});
    EXPECT_EQ(verdicts, (std::vector{Verdict::Stale, Verdict::Valid, Verdict::Locked}));

    directory.setWord(b, kVersionLimit);  // neither a version nor LOCKED
    directory.unavailable = true;
    EXPECT_EQ(co_await validator.validate({Probe{a, floor + 10}}), (std::vector{Verdict::Unavailable}));
    directory.unavailable = false;
    EXPECT_EQ(co_await validator.validate({Probe{b, floor + 10}}), (std::vector{Verdict::Unavailable}));
    EXPECT_TRUE((co_await validator.validate({})).empty());
  }());
}

TEST_F(TestValidator, BatchReadsEachShardAndBucketOnce) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    AllShardsDirectory directory;
    auto first = co_await activate(store, directory.descriptorOf(0));
    CO_ASSERT_OK(first);
    auto second = co_await activate(store, directory.descriptorOf(1));
    CO_ASSERT_OK(second);
    const auto floor0 = first->floorVersion;
    const auto floor1 = second->floorVersion;
    CO_ASSERT_GT(floor0, 0);
    CO_ASSERT_GT(floor1, 0);
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Validator validator(directory, view);

    const auto a = inShard(Dependency::point("a")).bucket();
    const auto b = inShard(Dependency::point("b"), 1).bucket();
    const auto c = inShard(Dependency::point("c"), 1).bucket();
    const auto unreadable = inShard(Dependency::point("u"), 2).bucket();  // no control record
    CO_ASSERT_NE(b, c);
    directory.setWord(b, floor1 + 5);
    directory.setWord(c, kLocked);

    // Shards out of order, a bucket probed at several versions, a value below
    // its floor, an unreadable shard and a bucket outside the layout.
    auto verdicts = co_await validator.validate({Probe{c, floor1},
                                                 Probe{b, floor1 + 5},
                                                 Probe{a, floor0},
                                                 Probe{b, floor1 + 4},
                                                 Probe{unreadable, floor0},
                                                 Probe{a, floor0 - 1},
                                                 Probe{Layout::bucketCount(), floor0},
                                                 Probe{b, floor1 + 6}});
    EXPECT_EQ(verdicts,
              (std::vector{Verdict::Locked,
                           Verdict::Valid,
                           Verdict::Valid,
                           Verdict::Stale,
                           Verdict::Unavailable,
                           Verdict::Stale,
                           Verdict::Unavailable,
                           Verdict::Valid}));
    EXPECT_EQ(directory.reads, 2);      // one directory call; one item per readable shard
    EXPECT_EQ(directory.wordsRead, 3);  // a, b and c once each

    // Only probes below their floor skip the read; nothing to read, no call.
    EXPECT_EQ(co_await validator.validate({Probe{a, floor0 - 1}, Probe{unreadable, floor0}}),
              (std::vector{Verdict::Stale, Verdict::Unavailable}));
    EXPECT_EQ(directory.reads, 2);

    // A failed read makes every probe that depends on it unavailable.
    directory.unavailable = true;
    EXPECT_EQ(co_await validator.validate({Probe{a, floor0}, Probe{b, floor1 + 5}, Probe{a, floor0 - 1}}),
              (std::vector{Verdict::Unavailable, Verdict::Unavailable, Verdict::Stale}));
    directory.unavailable = false;

    // A point probe reads exactly one word.
    const auto words = directory.wordsRead.load();
    EXPECT_EQ(co_await validator.validateOne(Probe{b, floor1 + 5}), Verdict::Valid);
    EXPECT_EQ(co_await validator.validateOne(Probe{b, floor1 + 4}), Verdict::Stale);
    EXPECT_EQ(co_await validator.validateOne(Probe{a, floor0 - 1}), Verdict::Stale);
    EXPECT_EQ(co_await validator.validateOne(Probe{unreadable, floor0}), Verdict::Unavailable);
    EXPECT_EQ(directory.wordsRead, words + 2);
  }());
}

TEST_F(TestValidator, FailedReadFailsItsWholeShard) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    AllShardsDirectory memory;
    auto first = co_await activate(store, memory.descriptorOf(0));
    CO_ASSERT_OK(first);
    auto second = co_await activate(store, memory.descriptorOf(1));
    CO_ASSERT_OK(second);
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());

    const auto a = inShard(Dependency::point("a")).bucket();
    const auto b = inShard(Dependency::point("b"), 1).bucket();
    const auto c = inShard(Dependency::point("c"), 1).bucket();
    CO_ASSERT_NE(b, c);
    FailOneWord directory(memory, b);
    Validator validator(directory, view);
    const auto floor0 = first->floorVersion;
    const auto floor1 = second->floorVersion;

    // As one lookup per shard: b's failure also fails c, but not shard 0.
    EXPECT_EQ(co_await validator.validate({Probe{c, floor1}, Probe{a, floor0}, Probe{b, floor1}}),
              (std::vector{Verdict::Unavailable, Verdict::Valid, Verdict::Unavailable}));
    EXPECT_EQ(co_await validator.validateOne(Probe{c, floor1}), Verdict::Valid);
    EXPECT_EQ(co_await validator.validateOne(Probe{b, floor1}), Verdict::Unavailable);
  }());
}

TEST_F(TestValidator, NothingValidatesWithoutAnActiveRecord) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    MemoryDirectory directory;
    CO_ASSERT_OK(co_await publishWriteOnly(store, directory.descriptor));
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Validator validator(directory, view);
    EXPECT_FALSE(validator.readable(0));
    const auto bucket = inShard(Dependency::point("a")).bucket();
    EXPECT_EQ(co_await validator.validate({Probe{bucket, 1}}), (std::vector{Verdict::Unavailable}));
    EXPECT_EQ((co_await validator.observe(bucket)).verdict, Verdict::Unavailable);
    EXPECT_EQ(directory.reads, 0);
  }());
}

TEST_F(TestValidator, ObservationsUseFloorAndPublishedVersion) {
  folly::coro::blockingWait([&]() -> CoTask<void> {
    auto store = ControlStore::forTesting(db_, 5_s, 10_s);
    MemoryDirectory directory;
    auto active = co_await activate(store, directory.descriptor);
    CO_ASSERT_OK(active);
    const auto floor = active->floorVersion;
    CO_ASSERT_GT(floor, 0);
    ControlView view(store);
    CO_ASSERT_OK(co_await view.refresh());
    Validator validator(directory, view);
    const auto bucket = inShard(Dependency::prefix("directory")).bucket();

    // The empty table's zero word must not create a stamp below the floor.
    auto observed = co_await validator.observe(bucket);
    EXPECT_EQ(observed.verdict, Verdict::Valid);
    EXPECT_EQ(observed.cacheStamp, floor);
    EXPECT_EQ(directory.reads, 1);
    EXPECT_EQ(co_await validator.validate({Probe{bucket, observed.cacheStamp}}), (std::vector{Verdict::Valid}));

    directory.setWord(bucket, floor + 10);
    EXPECT_EQ(co_await validator.validate({Probe{bucket, observed.cacheStamp}}), (std::vector{Verdict::Stale}));
    observed = co_await validator.observe(bucket);
    EXPECT_EQ(observed.verdict, Verdict::Valid);
    EXPECT_EQ(observed.cacheStamp, floor + 10);
    EXPECT_EQ(co_await validator.validate({Probe{bucket, observed.cacheStamp}}), (std::vector{Verdict::Valid}));

    directory.setWord(bucket, kLocked);
    observed = co_await validator.observe(bucket);
    EXPECT_EQ(observed.verdict, Verdict::Locked);
    EXPECT_EQ(observed.cacheStamp, 0);

    directory.setWord(bucket, kVersionLimit);  // malformed public word
    observed = co_await validator.observe(bucket);
    EXPECT_EQ(observed.verdict, Verdict::Unavailable);
    EXPECT_EQ(observed.cacheStamp, 0);

    directory.unavailable = true;
    EXPECT_EQ((co_await validator.observe(bucket)).verdict, Verdict::Unavailable);
    directory.unavailable = false;

    const auto reads = directory.reads.load();
    const auto other = inShard(Dependency::prefix("other"), 1).bucket();
    EXPECT_EQ((co_await validator.observe(other)).verdict, Verdict::Unavailable);
    EXPECT_EQ((co_await validator.observe(Layout::bucketCount())).verdict, Verdict::Unavailable);
    EXPECT_EQ(directory.reads, reads);  // no ACTIVE permit, or invalid bucket
  }());
}

}  // namespace
}  // namespace hf3fs::meta_cache_directory::test
