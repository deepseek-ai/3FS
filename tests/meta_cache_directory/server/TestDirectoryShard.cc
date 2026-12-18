#include <atomic>
#include <folly/ScopeGuard.h>
#include <folly/executors/ManualExecutor.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/CurrentExecutor.h>
#include <folly/experimental/coro/Sleep.h>
#include <gtest/gtest.h>
#include <thread>

#include "common/kv/mem/MemKVEngine.h"
#include "meta_cache_directory/server/DirectoryShard.h"
#include "meta_cache_directory/server/MetaCacheDirectoryService.h"
#include "tests/GtestHelpers.h"
#include "tests/common/kv/fdb/FDBTestBase.h"
#include "tests/meta_cache_directory/common/ControlFaults.h"
#include "tests/meta_cache_directory/common/ControlTestHelpers.h"
#include "tests/meta_cache_directory/common/ShardMemory.h"

namespace hf3fs::meta_cache_directory::test {
namespace {

// A DirectoryShard over a sparse test table. Single-shard cases use shard 0
// implicitly; multi-shard cases name the shard they finish.
struct Shard {
  explicit Shard(std::vector<uint32_t> shards = {0}, size_t maxRegistrations = 1000000, size_t maxClients = 65536)
      : directory(std::make_shared<server::DirectoryShard>(memory.descriptorsFor(shards),
                                                           memory.words(),
                                                           maxRegistrations,
                                                           maxClients)) {}
  Result<Void> begin(const AttemptId &attempt,
                     std::vector<uint64_t> buckets,
                     CommitFence commitFence = CommitFence::token(0)) {
    const auto shard = buckets.empty() ? 0 : Layout::shardFor(buckets.front());
    return directory->begin(shard, instance(), attempt, std::move(buckets), commitFence);
  }
  Result<Void> finish(const AttemptId &attempt, std::optional<uint64_t> upperBound, uint32_t shard = 0) {
    return directory->finish(instance(), shard, attempt, upperBound);
  }
  uint64_t read(uint64_t bucket) const { return memory.read(bucket); }
  const Uuid &instance() const { return memory.descriptor.instanceId; }
  ShardDescriptor descriptor(uint32_t shard = 0) const { return directory->descriptor(shard); }

  ShardMemory memory;
  std::shared_ptr<server::DirectoryShard> directory;
};

constexpr std::optional<uint64_t> kNotCommitted = std::nullopt;

// Lexicographic UUID order is explicit, independent of host integer endianness.
Uuid cleanupClient(uint8_t firstByte) {
  auto id = Uuid::zero();
  id.data[0] = firstByte;
  return id;
}

TEST(TestDirectoryShard, OverlappingWritersPublishMaximumVersionAfterLastFinish) {
  Shard shard;
  const auto client = Uuid::random();
  const AttemptId first{client, 1}, second{client, 2};
  ASSERT_OK(shard.begin(first, {3, 1, 3}));
  ASSERT_OK(shard.begin(first, {1, 3}));
  ASSERT_OK(shard.begin(second, {3, 4}));
  EXPECT_EQ(shard.read(1), kLocked);
  EXPECT_EQ(shard.read(3), kLocked);
  ASSERT_OK(shard.finish(first, 200));
  EXPECT_EQ(shard.read(1), 200);
  EXPECT_EQ(shard.read(3), kLocked);
  ASSERT_OK(shard.finish(first, 200));
  EXPECT_EQ(shard.read(3), kLocked);
  ASSERT_OK(shard.finish(second, 100));
  EXPECT_EQ(shard.read(3), 200);
  EXPECT_EQ(shard.read(4), 100);

  // Private bucket state is reclaimed; a later writer must retain its history.
  const AttemptId third{client, 3};
  ASSERT_OK(shard.begin(third, {3}));
  ASSERT_OK(shard.finish(third, kNotCommitted));
  EXPECT_EQ(shard.read(3), 200);
}

TEST(TestDirectoryShard, EqualCommitVersionsRejectBothCandidatesRegardlessOfFinishOrder) {
  for (const bool reverse : {false, true}) {
    Shard shard;
    const auto client = Uuid::random();
    const AttemptId first{client, 1}, second{client, 2}, third{client, 3};
    ASSERT_OK(shard.begin(first, {1}));
    ASSERT_OK(shard.begin(second, {1}));
    ASSERT_OK(shard.begin(third, {1}));
    const auto &earlier = reverse ? second : first;
    const auto &later = reverse ? first : second;
    ASSERT_OK(shard.finish(earlier, 100));
    EXPECT_EQ(shard.read(1), kLocked);
    // A duplicate must not count as another same-version transaction.
    ASSERT_OK(shard.finish(earlier, 100));
    EXPECT_EQ(shard.read(1), kLocked);
    ASSERT_OK(shard.finish(later, 100));
    EXPECT_EQ(shard.read(1), kLocked);
    ASSERT_OK(shard.finish(third, kNotCommitted));
    EXPECT_EQ(shard.read(1), 101);
    ASSERT_OK(shard.finish(earlier, 100));
    ASSERT_OK(shard.finish(later, 100));
    EXPECT_EQ(shard.read(1), 101);
  }
}

TEST(TestDirectoryShard, EqualVersionsAcrossIdlePeriodsRetainTheConflictWatermark) {
  Shard shard;
  const auto client = Uuid::random();
  const AttemptId first{client, 1}, second{client, 2}, third{client, 3}, fourth{client, 4};
  ASSERT_OK(shard.begin(first, {1}));
  ASSERT_OK(shard.finish(first, 100));
  EXPECT_EQ(shard.read(1), 100);
  // The idle bucket's private state has gone, but the public word retains U.
  ASSERT_OK(shard.begin(second, {1}));
  ASSERT_OK(shard.finish(second, 100));
  EXPECT_EQ(shard.read(1), 101);
  ASSERT_OK(shard.begin(third, {1}));
  ASSERT_OK(shard.finish(third, 100));
  EXPECT_EQ(shard.read(1), 101);
  ASSERT_OK(shard.begin(fourth, {1}));
  ASSERT_OK(shard.finish(fourth, 200));
  EXPECT_EQ(shard.read(1), 200);
}

TEST(TestDirectoryShard, HigherVersionFinishingFirstDominatesOlderDuplicateVersions) {
  Shard shard;
  const auto client = Uuid::random();
  const AttemptId older{client, 1}, newer{client, 2}, otherOlder{client, 3};
  ASSERT_OK(shard.begin(older, {1}));
  ASSERT_OK(shard.begin(newer, {1}));
  ASSERT_OK(shard.begin(otherOlder, {1}));
  ASSERT_OK(shard.finish(newer, 200));
  ASSERT_OK(shard.finish(older, 100));
  EXPECT_EQ(shard.read(1), kLocked);
  ASSERT_OK(shard.finish(otherOlder, 100));
  EXPECT_EQ(shard.read(1), 200);
}

TEST(TestDirectoryShard, LargestVersionSaturatesAndAcceptsLaterRegistrations) {
  Shard shard;
  const auto client = Uuid::random();
  const auto largest = kVersionLimit - 1;
  for (uint64_t sequence = 1; sequence <= 3; ++sequence) {
    const AttemptId attempt{client, sequence};
    ASSERT_OK(shard.begin(attempt, {1}));
    EXPECT_EQ(shard.read(1), kLocked);
    ASSERT_OK(shard.finish(attempt, largest));
    EXPECT_EQ(shard.read(1), largest);
    EXPECT_TRUE(Word::decode(shard.read(1)));
  }
  // Saturation stays a valid version, not an orphaned LOCKED word. A genuine
  // snapshot at INT64_MAX is safe; direct mutation candidates forbid that C.
  const AttemptId aborted{client, 4};
  ASSERT_OK(shard.begin(aborted, {1}));
  ASSERT_OK(shard.finish(aborted, kNotCommitted));
  EXPECT_EQ(shard.read(1), largest);
}

TEST(TestDirectoryShard, RecoveryUsesTheSameEqualBoundRuleAsDefiniteFinishes) {
  Shard shard;
  kv::MemKVEngine engine;
  auto store = ControlStore::forTesting(engine, 0_ns, 0_ns);
  const auto client = Uuid::random();
  const AttemptId definite{client, 1}, recovering{client, 2}, again{client, 3}, last{client, 4};
  ASSERT_OK(shard.begin(definite, {1}));
  ASSERT_OK(shard.begin(recovering, {1}, CommitFence::version(100)));
  ASSERT_OK(shard.finish(definite, 100));
  EXPECT_EQ(shard.read(1), kLocked);
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 0_ns, 30_s, 256)));
  EXPECT_EQ(shard.read(1), 101);
  ASSERT_OK(shard.finish(recovering, 100));
  EXPECT_EQ(shard.read(1), 101);

  ASSERT_OK(shard.begin(again, {2}, CommitFence::version(200)));
  ASSERT_OK(shard.begin(last, {2}, CommitFence::version(200)));
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 0_ns, 30_s, 256)));
  EXPECT_EQ(shard.read(2), 201);
}

TEST(TestDirectoryShard, ClosedAttemptsRejectLateBeginsWithoutDiscardingActiveAttempts) {
  Shard shard;
  const auto client = Uuid::random();
  const AttemptId first{client, 1}, unseen{client, 2}, later{client, 3};
  ASSERT_OK(shard.begin(first, {1}));
  // A finish may overtake its begin; the closed attempt must stay closed.
  ASSERT_OK(shard.finish(later, kNotCommitted));
  ASSERT_ERROR(shard.begin(later, {2}), RPCCode::kRequestRefused);
  // Out-of-order delivery alone is not a reason to reject a begin.
  ASSERT_OK(shard.begin(unseen, {2}));
  ASSERT_OK(shard.finish(unseen, kNotCommitted));
  ASSERT_OK(shard.begin(AttemptId{client, 4}, {2}));
  ASSERT_OK(shard.finish(AttemptId{client, 4}, kNotCommitted));
  ASSERT_OK(shard.begin(first, {1}));
  ASSERT_ERROR(shard.begin(first, {2}), StatusCode::kInvalidArg);
  ASSERT_OK(shard.finish(first, 120));
  ASSERT_ERROR(shard.begin(first, {1}), RPCCode::kRequestRefused);
  EXPECT_EQ(shard.read(1), 120);
  EXPECT_EQ(shard.read(2), 0);
}

TEST(TestDirectoryShard, DelayedScansRetainAWholeGenerationAcrossShards) {
  kv::MemKVEngine engine;
  auto store = ControlStore::forTesting(engine);
  Shard shard({0, 1});
  const auto client = Uuid::random();
  const AttemptId older{client, 100}, fresh{client, 1};
  const auto otherBucket = Layout::bucketsPerShard() + 3;
  ASSERT_OK(shard.finish(older, kNotCommitted, 1));
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  ASSERT_OK(shard.finish(fresh, kNotCommitted, 0));

  // A delayed scan must rotate only once, even after several missed periods:
  // the current generation can contain a closure from immediately before it.
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 1_h, 100_ms, 256)));
  ASSERT_ERROR(shard.begin(older, {otherBucket}), RPCCode::kRequestRefused);
  ASSERT_ERROR(shard.begin(fresh, {3}), RPCCode::kRequestRefused);
  // Sibling shards share the rotation clock, so their scans cannot immediately
  // discard the generation just sealed by the first shard.
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 1, 1_h, 100_ms, 256)));
  ASSERT_ERROR(shard.begin(older, {otherBucket}), RPCCode::kRequestRefused);
  ASSERT_ERROR(shard.begin(fresh, {3}), RPCCode::kRequestRefused);

  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 1, 1_h, 100_ms, 256)));
  ASSERT_OK(shard.begin(older, {otherBucket}));
  ASSERT_OK(shard.begin(fresh, {3}));
}

TEST(TestDirectoryShard, DuplicateFinishDoesNotRenewGenerationAndRetentionCanIncrease) {
  kv::MemKVEngine engine;
  auto store = ControlStore::forTesting(engine);
  Shard shard;
  const AttemptId attempt{Uuid::random(), 7};
  ASSERT_OK(shard.finish(attempt, kNotCommitted));
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 1_h, 0_ns, 256)));
  ASSERT_ERROR(shard.begin(attempt, {1}), RPCCode::kRequestRefused);
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  ASSERT_OK(shard.finish(attempt, kNotCommitted));

  // A larger current retention applies to a previously sealed generation.
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 1_h, 1_h, 256)));
  ASSERT_ERROR(shard.begin(attempt, {1}), RPCCode::kRequestRefused);
  // The duplicate neither moves the key to the new generation nor renews the
  // rotation clock. Restoring a shorter interval releases the original key.
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 1_h, 75_ms, 256)));
  ASSERT_OK(shard.begin(attempt, {1}));
  ASSERT_OK(shard.finish(attempt, 100));
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 1_h, 0_ns, 256)));
  ASSERT_ERROR(shard.begin(attempt, {1}), RPCCode::kRequestRefused);
  EXPECT_EQ(shard.read(1), 100);
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 1_h, 0_ns, 256)));
  ASSERT_OK(shard.begin(attempt, {1}));
}

TEST(TestDirectoryShard, CleanupRotatesEveryClientAndPreservesActiveWriters) {
  kv::MemKVEngine engine;
  auto store = ControlStore::forTesting(engine);
  Shard shard;
  std::vector<AttemptId> closed;
  for (uint64_t i = 1; i <= 3; ++i) {
    const auto client = Uuid::from(0, i);
    closed.push_back({client, 1});
    ASSERT_OK(shard.finish(closed.back(), kNotCommitted));
    ASSERT_OK(shard.begin({client, 2}, {i}));
  }

  // Registration batches and client-cleanup batches are independent. A full
  // cleanup pass still seals every client's current tombstones.
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 1_h, 0_ns, 1, 1)));
  for (size_t i = 0; i < closed.size(); ++i) {
    ASSERT_ERROR(shard.begin(closed[i], {i + 10}), RPCCode::kRequestRefused);
    EXPECT_EQ(shard.read(i + 1), kLocked);
  }
  // The second rotation drops all old generations without releasing writers.
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 1_h, 0_ns, 1, 1)));
  for (size_t i = 0; i < closed.size(); ++i) {
    ASSERT_OK(shard.begin(closed[i], {i + 10}));
    EXPECT_EQ(shard.read(i + 1), kLocked);
  }
}

TEST(TestDirectoryShard, CleanupReleasesClientQuotaAndAllowsWritesBetweenBatches) {
  kv::MemKVEngine engine;
  auto store = ControlStore::forTesting(engine);
  Shard shard({0}, 100, 5);
  for (uint8_t index = 1; index <= 5; ++index) ASSERT_OK(shard.finish({cleanupClient(index), 1}, kNotCommitted));
  // Seal all current tombstones before the measured pass discards them.
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 1_h, 0_ns, 1, 1, 0_ns, nullptr, 2)));

  folly::ManualExecutor executor;
  auto cleanup = shard.directory->recover(store, 0, 1_h, 0_ns, 1, 1, 0_ns, nullptr, 2).scheduleOn(&executor).start();
  SCOPE_EXIT { executor.drain(); };
  ASSERT_EQ(executor.step(), 1);
  ASSERT_FALSE(cleanup.isReady());
  // Exactly two client slots were released. These RPCs run while the cleanup
  // coroutine is suspended, so its state lock must already have been released.
  const AttemptId first{cleanupClient(100), 1}, second{cleanupClient(110), 1};
  ASSERT_OK(shard.begin(first, {100}));
  ASSERT_OK(shard.begin(second, {110}));
  ASSERT_ERROR(shard.begin({cleanupClient(120), 1}, {120}), StatusCode::kTooManyTokens);
  ASSERT_OK(shard.finish(first, 700));
  ASSERT_OK(shard.begin({first.clientId, 2}, {100}));
  ASSERT_OK(shard.finish({first.clientId, 2}, 750));
  EXPECT_EQ(shard.read(100), 750);

  ASSERT_EQ(executor.step(), 1);
  ASSERT_FALSE(cleanup.isReady());
  ASSERT_OK(shard.begin({cleanupClient(120), 1}, {120}));
  ASSERT_OK(shard.begin({cleanupClient(130), 1}, {130}));
  ASSERT_ERROR(shard.begin({cleanupClient(140), 1}, {140}), StatusCode::kTooManyTokens);

  ASSERT_EQ(executor.step(), 1);
  ASSERT_OK(shard.begin({cleanupClient(140), 1}, {140}));
  ASSERT_ERROR(shard.begin({cleanupClient(150), 1}, {150}), StatusCode::kTooManyTokens);
  executor.drain();
  ASSERT_TRUE(cleanup.isReady());
  ASSERT_OK(std::move(cleanup).get());
  // The clients inserted during the pass are retained even if the cursor visits
  // them: the pass keeps its original cutoffs and never expires fresh state.
  ASSERT_ERROR(shard.begin(first, {100}), RPCCode::kRequestRefused);
  EXPECT_EQ(shard.read(110), kLocked);
  EXPECT_EQ(shard.read(100), 750);
}

TEST(TestDirectoryShard, CleanupBoundsExaminedClientsEvenWhenNothingExpires) {
  kv::MemKVEngine engine;
  auto store = ControlStore::forTesting(engine);
  Shard shard;
  for (uint8_t index = 1; index <= 5; ++index) ASSERT_OK(shard.begin({cleanupClient(index), 1}, {index}));

  folly::ManualExecutor executor;
  auto cleanup = shard.directory->recover(store, 0, 1_h, 1_h, 1, 1, 1_h, nullptr, 2).scheduleOn(&executor).start();
  SCOPE_EXIT { executor.drain(); };
  ASSERT_EQ(executor.step(), 1);
  EXPECT_FALSE(cleanup.isReady());
  ASSERT_EQ(executor.step(), 1);
  EXPECT_FALSE(cleanup.isReady());
  executor.drain();
  ASSERT_TRUE(cleanup.isReady());
  ASSERT_OK(std::move(cleanup).get());
  for (uint8_t index = 1; index <= 5; ++index) EXPECT_EQ(shard.read(index), kLocked);
}

TEST(TestDirectoryShard, CleanupResumesAfterErasedCursorAndRetainsClientsInsertedAroundIt) {
  kv::MemKVEngine engine;
  auto store = ControlStore::forTesting(engine);
  Shard shard({0}, 100, 5);
  for (uint8_t id : {20, 40, 60, 80, 100}) ASSERT_OK(shard.finish({cleanupClient(id), 1}, kNotCommitted));
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 1_h, 0_ns, 1, 1, 0_ns, nullptr, 2)));

  folly::ManualExecutor executor;
  auto cleanup = shard.directory->recover(store, 0, 1_h, 0_ns, 1, 1, 0_ns, nullptr, 2).scheduleOn(&executor).start();
  SCOPE_EXIT { executor.drain(); };
  ASSERT_EQ(executor.step(), 1);
  ASSERT_FALSE(cleanup.isReady());
  // The saved key (40) was deleted. A new key behind it belongs to a later
  // pass; a new key in front may be visited but must not use a newer cutoff.
  const AttemptId before{cleanupClient(10), 1}, after{cleanupClient(50), 1};
  ASSERT_OK(shard.finish(before, kNotCommitted));
  ASSERT_OK(shard.finish(after, kNotCommitted));

  ASSERT_EQ(executor.step(), 1);
  ASSERT_FALSE(cleanup.isReady());
  // Checking the fresh key 50 counts against the batch limit. Only old key 60
  // was removed in this batch; keys 80 and 100 still consume their slots.
  ASSERT_OK(shard.begin({cleanupClient(120), 1}, {120}));
  ASSERT_ERROR(shard.begin({cleanupClient(130), 1}, {130}), StatusCode::kTooManyTokens);
  ASSERT_EQ(executor.step(), 1);
  ASSERT_OK(shard.begin({cleanupClient(140), 1}, {140}));
  ASSERT_OK(shard.begin({cleanupClient(150), 1}, {150}));
  ASSERT_ERROR(shard.begin({cleanupClient(160), 1}, {160}), StatusCode::kTooManyTokens);
  executor.drain();
  ASSERT_TRUE(cleanup.isReady());
  ASSERT_OK(std::move(cleanup).get());

  // Neither fresh client was rotated early, including the one visited ahead
  // of the cursor. They need a sealing pass and then a retirement pass.
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 1_h, 0_ns, 1, 1, 0_ns, nullptr, 2)));
  ASSERT_ERROR(shard.begin(before, {10}), RPCCode::kRequestRefused);
  ASSERT_ERROR(shard.begin(after, {50}), RPCCode::kRequestRefused);
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 1_h, 0_ns, 1, 1, 0_ns, nullptr, 2)));
  ASSERT_OK(shard.begin(before, {10}));
  ASSERT_OK(shard.begin(after, {50}));
}

TEST(TestDirectoryShard, CleanupStopsBetweenBatchesAndNextPassFinishesRemainingClients) {
  kv::MemKVEngine engine;
  auto store = ControlStore::forTesting(engine);
  Shard shard;
  for (uint8_t index = 1; index <= 5; ++index) ASSERT_OK(shard.finish({cleanupClient(index), 1}, kNotCommitted));
  std::atomic<bool> stopping = false;
  folly::ManualExecutor executor;
  auto cleanup = shard.directory->recover(store, 0, 1_h, 0_ns, 1, 1, 0_ns, &stopping, 2).scheduleOn(&executor).start();
  SCOPE_EXIT { executor.drain(); };
  ASSERT_EQ(executor.step(), 1);
  ASSERT_FALSE(cleanup.isReady());
  stopping.store(true, std::memory_order_relaxed);
  executor.drain();
  ASSERT_TRUE(cleanup.isReady());
  ASSERT_ERROR(std::move(cleanup).get(), StatusCode::kInterrupted);

  // Only the first two clients were sealed. A later pass discards those old
  // generations while sealing the three clients that shutdown left untouched.
  stopping.store(false, std::memory_order_relaxed);
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 1_h, 0_ns, 1, 1, 0_ns, &stopping, 2)));
  for (uint8_t index = 1; index <= 2; ++index) ASSERT_OK(shard.begin({cleanupClient(index), 1}, {index}));
  for (uint8_t index = 3; index <= 5; ++index)
    ASSERT_ERROR(shard.begin({cleanupClient(index), 1}, {index}), RPCCode::kRequestRefused);
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 1_h, 0_ns, 1, 1, 0_ns, &stopping, 2)));
  for (uint8_t index = 3; index <= 5; ++index) ASSERT_OK(shard.begin({cleanupClient(index), 1}, {index}));
}

TEST(TestDirectoryShard, SharedShardCleanupPassesCanEraseEachOthersNextClients) {
  kv::MemKVEngine engine;
  auto store = ControlStore::forTesting(engine);
  Shard shard({0, 1}, 100, 9);
  for (uint8_t index = 1; index <= 8; ++index) ASSERT_OK(shard.finish({cleanupClient(index), 1}, kNotCommitted));
  const auto activeClient = cleanupClient(20);
  const AttemptId first{activeClient, 1}, second{activeClient, 2};
  const auto siblingBucket = Layout::bucketsPerShard() + 1;
  ASSERT_OK(shard.begin(first, {1}));
  ASSERT_OK(shard.begin(second, {siblingBucket}));
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 1_h, 0_ns, 1, 1, 0_ns, nullptr, 2)));

  folly::ManualExecutor executor;
  auto firstPass = shard.directory->recover(store, 0, 1_h, 0_ns, 1, 1, 0_ns, nullptr, 2).scheduleOn(&executor).start();
  SCOPE_EXIT { executor.drain(); };
  ASSERT_EQ(executor.step(), 1);
  ASSERT_FALSE(firstPass.isReady());
  auto secondPass = shard.directory->recover(store, 1, 1_h, 0_ns, 1, 1, 0_ns, nullptr, 2).scheduleOn(&executor).start();
  executor.drain();
  ASSERT_TRUE(firstPass.isReady());
  ASSERT_TRUE(secondPass.isReady());
  ASSERT_OK(std::move(firstPass).get());
  ASSERT_OK(std::move(secondPass).get());
  // Every idle identity was reclaimed despite the interleaved cursors.
  for (uint8_t index = 40; index < 48; ++index) ASSERT_OK(shard.begin({cleanupClient(index), 1}, {index}));
  ASSERT_ERROR(shard.begin({cleanupClient(48), 1}, {48}), StatusCode::kTooManyTokens);
  EXPECT_EQ(shard.read(1), kLocked);
  ASSERT_OK(shard.finish(first, 100));
  EXPECT_EQ(shard.read(1), kLocked);
  ASSERT_OK(shard.finish(second, 200, 1));
  EXPECT_EQ(shard.read(1), 200);
}

TEST(TestDirectoryShard, StoppingBeforeRecoveryLeavesRegistrationsQueued) {
  kv::MemKVEngine engine;
  auto store = ControlStore::forTesting(engine);
  Shard shard;
  const auto client = Uuid::random();
  for (uint64_t sequence = 1; sequence <= 3; ++sequence) ASSERT_OK(shard.begin({client, sequence}, {sequence}));
  std::atomic<bool> stopping = true;
  ASSERT_ERROR(folly::coro::blockingWait(shard.directory->recover(store, 0, 0_ns, 30_s, 1, 2, 5_min, &stopping)),
               StatusCode::kInterrupted);
  for (uint64_t bucket = 1; bucket <= 3; ++bucket) EXPECT_EQ(shard.read(bucket), kLocked);
  stopping.store(false, std::memory_order_relaxed);
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 0_ns, 30_s, 1, 2, 5_min, &stopping)));
  for (uint64_t bucket = 1; bucket <= 3; ++bucket) EXPECT_NE(shard.read(bucket), kLocked);
}

TEST(TestDirectoryShard, AnyUpperBoundMergesBeforeReleasingOnlyItsOwnCount) {
  Shard shard;
  const auto client = Uuid::random();
  const AttemptId first{client, 1}, second{client, 2}, third{client, 3};
  ASSERT_OK(shard.begin(first, {1}));
  ASSERT_OK(shard.begin(second, {1}));
  ASSERT_OK(shard.begin(third, {1}));
  ASSERT_OK(shard.finish(first, 100));
  EXPECT_EQ(shard.read(1), kLocked);
  ASSERT_OK(shard.finish(second, 120));
  EXPECT_EQ(shard.read(1), kLocked);
  ASSERT_OK(shard.finish(second, 120));
  ASSERT_OK(shard.finish(third, kNotCommitted));
  EXPECT_EQ(shard.read(1), 120);
}

TEST(TestDirectoryShard, InvalidRequestsNeverChangePublicState) {
  Shard shard;
  const AttemptId attempt{Uuid::random(), 1};
  ASSERT_ERROR(shard.directory->begin(0, Uuid::random(), attempt, {1}, CommitFence::token(0)),
               RPCCode::kRequestRefused);
  ASSERT_ERROR(shard.begin(AttemptId{}, {1}), StatusCode::kInvalidArg);
  ASSERT_ERROR(shard.begin(attempt, {}), StatusCode::kInvalidArg);
  ASSERT_ERROR(shard.begin(attempt, {1, Layout::bucketsPerShard()}), StatusCode::kInvalidArg);
  ASSERT_ERROR(shard.directory->begin(0, shard.instance(), attempt, {Layout::bucketCount()}, CommitFence::token(0)),
               StatusCode::kInvalidArg);
  ASSERT_ERROR(shard.directory->begin(Layout::shardCount(), shard.instance(), attempt, {1}, CommitFence::token(0)),
               StatusCode::kInvalidArg);
  EXPECT_EQ(shard.read(1), 0);
  ASSERT_OK(shard.begin(attempt, {1}));
  ASSERT_ERROR(shard.finish(attempt, kLocked), StatusCode::kInvalidArg);
  ASSERT_ERROR(shard.finish(attempt, kVersionLimit), StatusCode::kInvalidArg);
  EXPECT_EQ(shard.read(1), kLocked);
  ASSERT_OK(shard.finish(attempt, kVersionLimit - 1));
  EXPECT_EQ(shard.read(1), kVersionLimit - 1);
}

TEST(TestDirectoryShard, CommitFenceIsValidatedAndBoundToTheAttempt) {
  Shard shard;
  const AttemptId attempt{Uuid::random(), 1};
  auto unknown = CommitFence::token(0);
  unknown.kind = static_cast<CommitFence::Kind>(255);
  for (const auto &fence :
       {CommitFence{}, unknown, CommitFence::token(kFenceTokenCount), CommitFence::version(kVersionLimit)}) {
    ASSERT_ERROR(shard.begin(attempt, {1, 2}, fence), StatusCode::kInvalidArg);
    EXPECT_EQ(shard.read(1), 0);
    EXPECT_EQ(shard.read(2), 0);
  }
  const auto fence = CommitFence::token(17);
  ASSERT_OK(shard.begin(attempt, {2, 1}, fence));
  ASSERT_OK(shard.begin(attempt, {1, 2, 1}, fence));
  ASSERT_ERROR(shard.begin(attempt, {1, 2}, CommitFence::token(18)), StatusCode::kInvalidArg);
  ASSERT_ERROR(shard.begin(attempt, {1, 2}, CommitFence::version(100)), StatusCode::kInvalidArg);
  ASSERT_OK(shard.finish(attempt, 90));
  EXPECT_EQ(shard.read(1), 90);
  EXPECT_EQ(shard.read(2), 90);

  const AttemptId versionAttempt{attempt.clientId, 2};
  ASSERT_OK(shard.begin(versionAttempt, {1}, CommitFence::version(100)));
  ASSERT_OK(shard.begin(versionAttempt, {1}, CommitFence::version(100)));
  ASSERT_ERROR(shard.begin(versionAttempt, {1}, CommitFence::version(101)), StatusCode::kInvalidArg);
  ASSERT_OK(shard.finish(versionAttempt, 95));
  EXPECT_EQ(shard.read(1), 95);
}

TEST(TestDirectoryShard, InvalidPublicWordCannotCreateAPartialRegistration) {
  Shard shard;
  const auto client = Uuid::random();
  uint64_t sequence = 0;
  for (const auto invalid : {kLocked, kVersionLimit}) {
    const AttemptId attempt{client, ++sequence};
    shard.memory.write(1, invalid);
    ASSERT_ERROR(shard.begin(attempt, {1, 2}), StatusCode::kDataCorruption);
    EXPECT_EQ(shard.read(1), invalid);
    EXPECT_EQ(shard.read(2), 0);
    // The rejected batch never bound the identity or added a writer count.
    ASSERT_OK(shard.begin(attempt, {2}));
    ASSERT_OK(shard.finish(attempt, kNotCommitted));
    EXPECT_EQ(shard.read(2), 0);
  }
}

TEST(TestDirectoryShard, CapacityBoundsActiveRegistrationsAndClientIdentities) {
  Shard shard({0}, 1, 1);
  const auto client = Uuid::random();
  const AttemptId first{client, 1}, second{client, 2};
  ASSERT_OK(shard.begin(first, {1}));
  ASSERT_ERROR(shard.begin(second, {2}), RPCCode::kRequestRefused);
  ASSERT_OK(shard.finish(first, kNotCommitted));
  EXPECT_EQ(shard.read(1), 0);
  for (uint64_t sequence = 3; sequence < 100; ++sequence) {
    AttemptId attempt{client, sequence};
    ASSERT_OK(shard.begin(attempt, {2}));
    ASSERT_OK(shard.finish(attempt, sequence));
  }
  EXPECT_EQ(shard.read(2), 99);
  ASSERT_ERROR(shard.begin(AttemptId{Uuid::random(), 1}, {1}), StatusCode::kTooManyTokens);
  ASSERT_ERROR(shard.begin(first, {1}), RPCCode::kRequestRefused);
}

TEST(TestDirectoryShard, ConcurrentIndependentWritersRetainMaximumCommittedVersion) {
  Shard shard;
  std::vector<std::thread> writers;
  for (uint64_t writer = 0; writer < 8; ++writer) {
    writers.emplace_back([&, writer] {
      auto client = Uuid::random();
      for (uint64_t sequence = 1; sequence <= 100; ++sequence) {
        AttemptId attempt{client, sequence};
        ASSERT_OK(shard.begin(attempt, {1, 2}));
        ASSERT_OK(shard.finish(attempt, writer * 100 + sequence));
      }
    });
  }
  for (auto &writer : writers) writer.join();
  EXPECT_EQ(shard.read(1), 800);
  EXPECT_EQ(shard.read(2), 800);
}

TEST(TestDirectoryShard, ServedShardsShareWriterCountsAndUpperBounds) {
  Shard shard({0, 1});
  const auto client = Uuid::random();
  // Same local bucket in two served shards means one shared word and one shared
  // private bucket entry.
  const auto local = uint64_t{5};
  const auto first = local;
  const auto second = Layout::bucketsPerShard() + local;
  ASSERT_EQ(Layout::shardFor(first), 0);
  ASSERT_EQ(Layout::shardFor(second), 1);
  ASSERT_EQ(Layout::localBucket(first), local);
  ASSERT_EQ(Layout::localBucket(second), local);
  const AttemptId a{client, 1}, b{client, 2};
  ASSERT_OK(shard.begin(a, {first}));
  ASSERT_OK(shard.begin(b, {second}));
  EXPECT_EQ(shard.read(local), kLocked);
  ASSERT_OK(shard.finish(a, 100, 0));
  // The sibling registration still holds the shared word.
  EXPECT_EQ(shard.read(local), kLocked);
  ASSERT_OK(shard.finish(b, 200, 1));
  // The published bound is the maximum over every served shard.
  EXPECT_EQ(shard.read(local), 200);
}

TEST(TestDirectoryShard, RegistrationCannotSpanServedShardsOrUseUnservedOnes) {
  Shard shard({0, 1});
  const auto attempt = AttemptId{Uuid::random(), 1};
  const auto local = uint64_t{1};
  ASSERT_ERROR(shard.begin(attempt, {local, Layout::bucketsPerShard() + local}), StatusCode::kInvalidArg);
  EXPECT_EQ(shard.read(local), 0);
  ASSERT_ERROR(shard.begin(attempt, {Layout::bucketsPerShard() * 2 + local}), StatusCode::kInvalidArg);
  // A retry with a valid single-shard batch is still admitted.
  ASSERT_OK(shard.begin(attempt, {local}));
  // The same attempt may hold one registration per shard: a transaction that
  // touches several shards of one instance registers separately for each.
  ASSERT_OK(shard.begin(attempt, {Layout::bucketsPerShard() + local}));
  ASSERT_OK(shard.finish(attempt, kNotCommitted, 0));
  // That completion covers shard 0 only: shard 1's registration still holds the
  // shared local bucket, and releases it with its own finish.
  EXPECT_EQ(shard.read(local), kLocked);
  ASSERT_OK(shard.finish(attempt, kNotCommitted, 1));
  EXPECT_EQ(shard.read(local), 0);
}

TEST(TestDirectoryShard, RearmingOneShardPreservesSharedTableAndOtherShardIdentity) {
  Shard shard({0, 1});
  const auto old = shard.descriptor(0);
  const auto sibling = shard.descriptor(1);
  const auto client = Uuid::random();
  const AttemptId retired{client, 1}, other{client, 2}, fresh{client, 3};
  const auto local = uint64_t{7};
  shard.memory.words()[8] = 123;
  ASSERT_OK(shard.begin(retired, {local}, CommitFence::version(100)));
  ASSERT_OK(shard.begin(other, {Layout::bucketsPerShard() + local}, CommitFence::version(200)));

  const auto next = shard.directory->rearm(0);
  EXPECT_NE(next.instanceId, old.instanceId);
  EXPECT_EQ(next.memory, old.memory);
  EXPECT_EQ(next.addresses, old.addresses);
  EXPECT_EQ(shard.descriptor(1), sibling);
  EXPECT_EQ(shard.read(8), 123);
  EXPECT_EQ(shard.read(local), kLocked);
  ASSERT_ERROR(shard.directory->begin(old.shard, old.instanceId, fresh, {local}, CommitFence::version(300)),
               RPCCode::kRequestRefused);
  ASSERT_ERROR(shard.directory->finish(old.instanceId, 0, retired, kNotCommitted), RPCCode::kRequestRefused);
  ASSERT_OK(shard.directory->begin(next.shard, next.instanceId, fresh, {local}, CommitFence::version(300)));
  ASSERT_OK(shard.directory->finish(sibling.instanceId, 1, other, 200));
  EXPECT_EQ(shard.read(local), kLocked);

  kv::MemKVEngine engine;
  ControlStore store(engine);
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 0_ns, 30_s, 256)));
  EXPECT_EQ(shard.read(local), 300);
  ASSERT_ERROR(shard.directory->begin(next.shard, next.instanceId, retired, {local}, CommitFence::version(100)),
               RPCCode::kRequestRefused);
}

TEST(TestDirectoryShard, LimitsCanChangeWithoutEvictingExistingClientsOrRegistrations) {
  Shard shard({0}, 3, 2);
  const AttemptId first{Uuid::random(), 1}, second{Uuid::random(), 1}, third{Uuid::random(), 1};
  const AttemptId next{first.clientId, 2};
  ASSERT_OK(shard.begin(first, {1}));
  ASSERT_OK(shard.begin(second, {1}));
  shard.directory->setLimits(1, 1);
  ASSERT_OK(shard.begin(first, {1}));
  ASSERT_ERROR(shard.begin(next, {2}), RPCCode::kRequestRefused);
  ASSERT_ERROR(shard.begin(third, {3}), StatusCode::kTooManyTokens);
  ASSERT_OK(shard.finish(first, 100));
  EXPECT_EQ(shard.read(1), kLocked);
  ASSERT_ERROR(shard.begin(next, {2}), RPCCode::kRequestRefused);
  ASSERT_OK(shard.finish(second, 200));
  EXPECT_EQ(shard.read(1), 200);
  ASSERT_OK(shard.begin(next, {2}));
  ASSERT_ERROR(shard.begin(third, {3}), StatusCode::kTooManyTokens);
  shard.directory->setLimits(2, 3);
  ASSERT_OK(shard.begin(third, {3}));
  ASSERT_OK(shard.finish(next, 300));
  ASSERT_OK(shard.finish(third, 400));
  EXPECT_EQ(shard.read(2), 300);
  EXPECT_EQ(shard.read(3), 400);
}

class TestDirectoryRecovery : public CacheFDBTestBase {};

TEST_F(TestDirectoryRecovery, IdleClientQuotaIsReclaimedOnlyAfterActiveAndClosedAttemptsAreGone) {
  Shard shard({0}, 16, 1);
  const AttemptId closed{Uuid::random(), 1};
  const AttemptId active{closed.clientId, 2};
  const AttemptId anotherClient{Uuid::random(), 1};
  auto store = ControlStore::forTesting(db_);
  ASSERT_OK(shard.begin(closed, {1}));
  ASSERT_OK(shard.begin(active, {2}));
  // Reaching the client quota does not prevent existing clients from writing.
  ASSERT_OK(shard.finish(closed, 200));
  ASSERT_OK(shard.finish(closed, 200));

  // Unexpired tombstones must still reject late begins.
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 1_h, 1_h, 256, 4, 0_ns)));
  ASSERT_ERROR(shard.begin(closed, {1}), RPCCode::kRequestRefused);
  ASSERT_ERROR(shard.begin(anotherClient, {1}), StatusCode::kTooManyTokens);

  // Even zero retention needs one pass to seal and another to retire a generation.
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 1_h, 0_ns, 256, 4, 0_ns)));
  ASSERT_ERROR(shard.begin(closed, {1}), RPCCode::kRequestRefused);
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 1_h, 0_ns, 256, 4, 0_ns)));
  ASSERT_ERROR(shard.begin(anotherClient, {1}), StatusCode::kTooManyTokens);
  EXPECT_EQ(shard.read(2), kLocked);
  ASSERT_OK(shard.finish(active, kNotCommitted));

  // With no active writers, the remaining tombstone still protects the identity.
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 1_h, 1_h, 256, 4, 0_ns)));
  ASSERT_ERROR(shard.begin(active, {2}), RPCCode::kRequestRefused);
  ASSERT_ERROR(shard.begin(anotherClient, {1}), StatusCode::kTooManyTokens);
  // Expire both generations; the default five-minute idle window still retains the UUID.
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 1_h, 0_ns, 256)));
  ASSERT_ERROR(shard.begin(active, {2}), RPCCode::kRequestRefused);
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 1_h, 0_ns, 256)));
  ASSERT_ERROR(shard.begin(anotherClient, {1}), StatusCode::kTooManyTokens);
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 1_h, 0_ns, 256, 4, 0_ns)));
  ASSERT_OK(shard.begin(anotherClient, {1}));
  ASSERT_OK(shard.finish(anotherClient, kNotCommitted));
  EXPECT_EQ(shard.read(1), 200);

  // Reclaim repeatedly, and allow a previously reclaimed UUID to return.
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 1_h, 0_ns, 256, 4, 0_ns)));
  ASSERT_ERROR(shard.begin(AttemptId{closed.clientId, 3}, {1}), StatusCode::kTooManyTokens);
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 1_h, 0_ns, 256, 4, 0_ns)));
  ASSERT_OK(shard.begin(AttemptId{closed.clientId, 3}, {1}));
  ASSERT_OK(shard.finish(AttemptId{closed.clientId, 3}, kNotCommitted));
  EXPECT_EQ(shard.read(1), 200);
}

TEST_F(TestDirectoryRecovery, BarrierReclaimsStaleAttemptsAndRejectsTheirLateCommit) {
  Shard shard;
  const auto client = Uuid::random();
  const AttemptId old{client, 1}, next{client, 2};
  auto store = ControlStore::forTesting(db_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_OK(co_await publishWriteOnly(store, shard.descriptor(0)));
    kv::FDBTransaction pending{kv::fdb::Transaction(db_)};
    CO_ASSERT_OK(co_await pending.getReadVersion());
    CO_ASSERT_OK(co_await pending.addReadConflict(ControlKeys::fence(0)));
    CO_ASSERT_OK(co_await pending.set(String(kControlPrefix) + "value", "late"));
    CO_ASSERT_OK(shard.begin(old, {1, 2}));
    CO_ASSERT_OK(co_await shard.directory->recover(store, 0, 0_ns, 30_s, 256));
    auto version = shard.read(1);
    EXPECT_GT(version, 0);
    EXPECT_NE(version, kLocked);
    EXPECT_EQ(shard.read(2), version);
    CO_ASSERT_ERROR(co_await pending.commit(), TransactionCode::kConflict);
    // Reclaimed attempts are closed: a late begin is rejected, a late finish is
    // idempotent and cannot release the next writer.
    CO_ASSERT_ERROR(shard.begin(old, {1, 2}), RPCCode::kRequestRefused);
    CO_ASSERT_OK(shard.begin(next, {1}));
    CO_ASSERT_OK(shard.finish(old, kNotCommitted));
    EXPECT_EQ(shard.read(1), kLocked);
    CO_ASSERT_OK(shard.finish(next, kNotCommitted));
    EXPECT_EQ(shard.read(1), version);
  }());
}

TEST_F(TestDirectoryRecovery, FailedBarrierKeepsRegistrationsUntilASucceedingRound) {
  Shard shard;
  const auto client = Uuid::random();
  const AttemptId old{client, 1}, next{client, 2};
  test::ControlFaults faults;
  auto store = ControlStore::forTesting(db_, 0_ns, 0_ns, faults.factory(db_));
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_OK(shard.begin(old, {1}));
    // A failing barrier proves no bound: the registration stays LOCKED and the
    // next round reclaims it.
    faults.unavailable = true;
    CO_ASSERT_ERROR(co_await shard.directory->recover(store, 0, 0_ns, 30_s, 256), TransactionCode::kNetworkError);
    EXPECT_EQ(shard.read(1), kLocked);
    faults.unavailable = false;
    CO_ASSERT_OK(shard.begin(next, {1}));
    CO_ASSERT_OK(co_await publishWriteOnly(store, shard.descriptor(0)));
    CO_ASSERT_OK(co_await shard.directory->recover(store, 0, 0_ns, 30_s, 256));
    EXPECT_NE(shard.read(1), kLocked);
    CO_ASSERT_OK(shard.finish(old, kNotCommitted));
    CO_ASSERT_OK(shard.finish(next, kNotCommitted));
  }());
}

TEST_F(TestDirectoryRecovery, FreshBoundaryEntriesStayLockedAndReturnToTheTimeIndex) {
  Shard shard;
  const auto client = Uuid::random();
  const AttemptId stale{client, 1}, fresh{client, 2};
  auto store = ControlStore::forTesting(db_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_OK(co_await publishWriteOnly(store, shard.descriptor(0)));
    CO_ASSERT_OK(shard.begin(stale, {1}));
    co_await folly::coro::sleep(std::chrono::milliseconds(100));
    CO_ASSERT_OK(shard.begin(fresh, {1, 3}));
    // Only attempts older than staleFor are reclaimed; the fresh writer keeps
    // its own counts on both buckets and bucket 1 stays LOCKED.
    CO_ASSERT_OK(co_await shard.directory->recover(store, 0, 30_ms, 30_s, 256));
    EXPECT_EQ(shard.read(1), kLocked);
    EXPECT_EQ(shard.read(3), kLocked);
    CO_ASSERT_ERROR(shard.begin(stale, {1}), RPCCode::kRequestRefused);
    // A boundary second may include fresh entries. They must remain indexed
    // after the first round so a later round can recover them normally.
    CO_ASSERT_OK(co_await shard.directory->recover(store, 0, 0_ns, 30_s, 256));
    const auto barrier = shard.read(1);
    EXPECT_GT(barrier, 0);
    EXPECT_NE(barrier, kLocked);
    EXPECT_EQ(shard.read(3), barrier);
    CO_ASSERT_OK(shard.finish(fresh, kNotCommitted));
    EXPECT_EQ(shard.read(1), barrier);
  }());
}

TEST_F(TestDirectoryRecovery, ReclaimsOnlyTheRequestedServedShard) {
  Shard shard({0, 1});
  const auto client = Uuid::random();
  const auto local = uint64_t{7};
  const auto first = local;                               // shard 0
  const auto second = Layout::bucketsPerShard() + local;  // shard 1, same word
  const AttemptId a{client, 1}, b{client, 2};
  auto store = ControlStore::forTesting(db_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_OK(co_await publishWriteOnly(store, shard.descriptor(0)));
    CO_ASSERT_OK(co_await publishWriteOnly(store, shard.descriptor(1)));
    CO_ASSERT_OK(shard.begin(a, {first}));
    CO_ASSERT_OK(shard.begin(b, {second}));
    // Shards share the table and may use the same recovery token: only the
    // requested shard's registrations may be reclaimed in this scan.
    CO_ASSERT_OK(co_await shard.directory->recover(store, 0, 0_ns, 30_s, 256));
    EXPECT_EQ(shard.read(local), kLocked);
    CO_ASSERT_ERROR(shard.begin(a, {first}), RPCCode::kRequestRefused);
    CO_ASSERT_OK(co_await shard.directory->recover(store, 1, 0_ns, 30_s, 256));
    const auto version = shard.read(local);
    EXPECT_GT(version, 0);
    EXPECT_NE(version, kLocked);
    CO_ASSERT_ERROR(shard.begin(b, {second}), RPCCode::kRequestRefused);
  }());
}

TEST_F(TestDirectoryRecovery, VersionFencesPublishTheirBoundsWithoutAccessingDatabase) {
  Shard shard;
  const AttemptId attempt{Uuid::random(), 1};
  ControlFaults faults;
  faults.unavailable = true;
  auto store = ControlStore::forTesting(db_, 0_ns, 0_ns, faults.factory(db_));
  ASSERT_OK(shard.begin(attempt, {1}, CommitFence::version(kVersionLimit - 1)));
  ASSERT_OK(folly::coro::blockingWait(shard.directory->recover(store, 0, 0_ns, 30_s, 1)));
  EXPECT_EQ(shard.read(1), kVersionLimit - 1);
  EXPECT_EQ(faults.readVersions, 0);
  EXPECT_EQ(faults.commits, 0);
  // A late definite finish cannot lower the already published safe upper bound.
  ASSERT_OK(shard.finish(attempt, 100));
  EXPECT_EQ(shard.read(1), kVersionLimit - 1);
}

TEST_F(TestDirectoryRecovery, TokenBarrierFailureDoesNotPreventLocalVersionRecovery) {
  Shard shard;
  const auto client = Uuid::random();
  const AttemptId future{client, 1}, token{client, 2}, bounded{client, 3};
  ControlFaults faults;
  auto store = ControlStore::forTesting(db_, 0_ns, 0_ns, faults.factory(db_));
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_OK(shard.begin(future, {1}, CommitFence::version(kVersionLimit - 1)));
    CO_ASSERT_OK(shard.begin(token, {2}, CommitFence::token(53)));
    CO_ASSERT_OK(shard.begin(bounded, {3}, CommitFence::version(100)));
    faults.unavailable = true;
    CO_ASSERT_ERROR(co_await shard.directory->recover(store, 0, 0_ns, 30_s, 256), TransactionCode::kNetworkError);
    EXPECT_EQ(shard.read(1), kVersionLimit - 1);
    EXPECT_EQ(shard.read(2), kLocked);
    EXPECT_EQ(shard.read(3), 100);
    EXPECT_EQ(faults.commits, 0);

    // Only the still-active token registration is requeued after the failed round.
    faults.unavailable = false;
    CO_ASSERT_OK(co_await shard.directory->recover(store, 0, 0_ns, 30_s, 256));
    EXPECT_EQ(faults.commits, 1);
    EXPECT_NE(shard.read(2), kLocked);
    CO_ASSERT_ERROR(shard.begin(token, {2}, CommitFence::token(53)), RPCCode::kRequestRefused);
    CO_ASSERT_ERROR(shard.begin(bounded, {3}, CommitFence::version(100)), RPCCode::kRequestRefused);
  }());
}

TEST_F(TestDirectoryRecovery, DetachedBucketsRecoverEveryExpiredRegistrationInBatches) {
  Shard shard;
  const auto client = Uuid::random();
  const AttemptId future{client, 1}, token{client, 2}, other{client, 3};
  ControlFaults faults;
  auto store = ControlStore::forTesting(db_, 0_ns, 0_ns, faults.factory(db_));
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_OK(co_await publishWriteOnly(store, shard.descriptor()));
    CO_ASSERT_OK(shard.begin(future, {1}, CommitFence::version(kVersionLimit - 1)));
    CO_ASSERT_OK(shard.begin(token, {2}, CommitFence::token(79)));
    CO_ASSERT_OK(shard.begin(other, {3}, CommitFence::token(80)));
    // The fixed candidate set is processed in batches. Version fences are
    // completed locally; each token below needs one barrier with batch=1.
    faults.commits = 0;
    CO_ASSERT_OK(co_await shard.directory->recover(store, 0, 0_ns, 30_s, 1));
    EXPECT_EQ(faults.commits, 2);
    EXPECT_EQ(shard.read(1), kVersionLimit - 1);
    EXPECT_GT(shard.read(2), 0);
    EXPECT_NE(shard.read(2), kLocked);
    EXPECT_GT(shard.read(3), 0);
    EXPECT_NE(shard.read(3), kLocked);
    // Finished registrations were removed from the time index. An empty
    // follow-up round performs no FDB work, even while the database is unavailable.
    faults.unavailable = true;
    faults.commits = faults.readVersions = 0;
    CO_ASSERT_OK(co_await shard.directory->recover(store, 0, 0_ns, 30_s, 1));
    EXPECT_EQ(faults.commits, 0);
    EXPECT_EQ(faults.readVersions, 0);
    EXPECT_EQ(shard.read(1), kVersionLimit - 1);
    CO_ASSERT_OK(shard.finish(future, kNotCommitted));
  }());
}

// A gate on one token models a slow fence transaction without slowing unrelated
// batches. Factory lifetime counters detect escaped or unbounded worker tasks.
struct RecoveryFaults {
  String blockedKey, failedKey;
  folly::coro::Baton entered, release;
  std::atomic<size_t> live = 0, peak = 0;
};

class RecoveryTransaction final : public kv::FDBTransaction {
 public:
  RecoveryTransaction(kv::fdb::Transaction transaction, RecoveryFaults &faults)
      : kv::FDBTransaction(std::move(transaction)),
        faults_(faults) {
    const auto live = ++faults_.live;
    auto peak = faults_.peak.load();
    while (peak < live && !faults_.peak.compare_exchange_weak(peak, live)) {
    }
  }
  ~RecoveryTransaction() override { --faults_.live; }

  CoTryTask<void> addWriteConflictRange(std::string_view begin, std::string_view end) override {
    CO_RETURN_ON_ERROR(co_await kv::FDBTransaction::addWriteConflictRange(begin, end));
    if (begin == faults_.blockedKey) {
      faults_.entered.post();
      co_await faults_.release;
    }
    if (begin == faults_.failedKey) co_return makeError(TransactionCode::kNetworkError);
    co_return Void{};
  }

 private:
  RecoveryFaults &faults_;
};

TEST_F(TestDirectoryRecovery, SlowBatchDoesNotBlockLaterBatchesOrNewWriters) {
  Shard shard({0}, 6);
  const auto client = Uuid::random();
  RecoveryFaults faults;
  faults.blockedKey = ControlKeys::fence(101);
  auto store = ControlStore::forTesting(db_, 0_ns, 0_ns, [&] {
    return std::make_unique<RecoveryTransaction>(kv::fdb::Transaction(db_), faults);
  });
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (uint64_t sequence = 1; sequence <= 6; ++sequence)
      CO_ASSERT_OK(shard.begin({client, sequence}, {sequence}, CommitFence::token(100 + sequence)));
    CO_ASSERT_ERROR(shard.begin({client, 7}, {7}), RPCCode::kRequestRefused);
    auto unblock = [&]() -> CoTask<void> {
      co_await faults.entered;
      const auto deadline = SteadyClock::now() + std::chrono::seconds(2);
      while (shard.read(6) == kLocked && SteadyClock::now() < deadline)
        co_await folly::coro::sleep(std::chrono::milliseconds(1));
      // A collectAll wave of two batches would stop after batch 2. An
      // independent worker drains 2..6 while batch 1 is still held at its fence.
      EXPECT_EQ(shard.read(1), kLocked);
      for (uint64_t bucket = 2; bucket <= 6; ++bucket) EXPECT_NE(shard.read(bucket), kLocked);
      EXPECT_TRUE(shard.begin({client, 7}, {7}));
      EXPECT_TRUE(shard.finish({client, 7}, kNotCommitted));
      faults.release.post();
    };
    auto [result, ignored] =
        co_await folly::coro::collectAll(shard.directory->recover(store, 0, 0_ns, 30_s, 1, 2), unblock());
    CO_ASSERT_OK(result);
    EXPECT_NE(shard.read(1), kLocked);
    EXPECT_LE(faults.peak.load(), 2);
    EXPECT_EQ(faults.live.load(), 0);
  }());
}

TEST_F(TestDirectoryRecovery, FailedFirstBatchDoesNotStarveRemainingRegistrations) {
  Shard shard;
  const auto client = Uuid::random();
  RecoveryFaults faults;
  faults.failedKey = ControlKeys::fence(101);
  auto store = ControlStore::forTesting(db_, 0_ns, 0_ns, [&] {
    return std::make_unique<RecoveryTransaction>(kv::fdb::Transaction(db_), faults);
  });
  folly::coro::blockingWait([&]() -> CoTask<void> {
    for (uint64_t sequence = 1; sequence <= 4; ++sequence)
      CO_ASSERT_OK(shard.begin({client, sequence}, {sequence}, CommitFence::token(100 + sequence)));
    // Even one worker must continue after an individual failed fence.
    CO_ASSERT_ERROR(co_await shard.directory->recover(store, 0, 0_ns, 30_s, 1, 1), TransactionCode::kNetworkError);
    EXPECT_EQ(shard.read(1), kLocked);
    for (uint64_t bucket = 2; bucket <= 4; ++bucket) EXPECT_NE(shard.read(bucket), kLocked);
    CO_ASSERT_OK(shard.begin({client, 5}, {5}, CommitFence::token(105)));
    CO_ASSERT_ERROR(co_await shard.directory->recover(store, 0, 0_ns, 30_s, 1, 2), TransactionCode::kNetworkError);
    EXPECT_NE(shard.read(5), kLocked);
    faults.failedKey.clear();
    CO_ASSERT_OK(co_await shard.directory->recover(store, 0, 0_ns, 30_s, 1, 2));
    EXPECT_NE(shard.read(1), kLocked);
    EXPECT_EQ(faults.live.load(), 0);
  }());
}

TEST_F(TestDirectoryRecovery, StopWaitsForInflightFenceAndDoesNotStartAnotherBatch) {
  for (bool failFence : {false, true}) {
    Shard shard;
    const auto client = Uuid::random();
    RecoveryFaults faults;
    faults.blockedKey = ControlKeys::fence(101);
    if (failFence) faults.failedKey = faults.blockedKey;
    auto store = ControlStore::forTesting(db_, 0_ns, 0_ns, [&] {
      return std::make_unique<RecoveryTransaction>(kv::fdb::Transaction(db_), faults);
    });
    folly::coro::blockingWait([&]() -> CoTask<void> {
      for (uint64_t sequence = 1; sequence <= 3; ++sequence)
        CO_ASSERT_OK(shard.begin({client, sequence}, {sequence}, CommitFence::token(100 + sequence)));
      std::atomic<bool> stopping = false;
      bool returned = false;
      auto recover = [&]() -> CoTryTask<void> {
        auto result = co_await shard.directory->recover(store, 0, 0_ns, 30_s, 1, 1, 5_min, &stopping);
        returned = true;
        co_return result;
      };
      auto stop = [&]() -> CoTask<void> {
        co_await faults.entered;
        stopping.store(true, std::memory_order_relaxed);
        co_await folly::coro::co_reschedule_on_current_executor;
        EXPECT_FALSE(returned);
        EXPECT_GT(faults.live.load(), 0);
        faults.release.post();
      };
      auto [result, ignored] = co_await folly::coro::collectAll(recover(), stop());
      CO_ASSERT_ERROR(result, StatusCode::kInterrupted);
      EXPECT_TRUE(returned);
      EXPECT_EQ(faults.live.load(), 0);
      // A successful in-flight barrier still finishes its registration; a failed
      // one cannot unlock it. Neither outcome authorizes claiming another batch.
      if (failFence)
        EXPECT_EQ(shard.read(1), kLocked);
      else
        EXPECT_NE(shard.read(1), kLocked);
      for (uint64_t bucket = 2; bucket <= 3; ++bucket) EXPECT_EQ(shard.read(bucket), kLocked);
      faults.blockedKey.clear();
      faults.failedKey.clear();
      // Failed and unstarted candidates return to the time index and can all
      // be recovered by the next round, without another cursor sweep.
      CO_ASSERT_OK(co_await shard.directory->recover(store, 0, 0_ns, 30_s, 1, 2));
      for (uint64_t bucket = 1; bucket <= 3; ++bucket) EXPECT_NE(shard.read(bucket), kLocked);
    }());
  }
}

TEST_F(TestDirectoryRecovery, RecoveryReclaimsRegistrationsAtCapacity) {
  Shard shard({0}, 1);
  const AttemptId attempt{Uuid::random(), 1};
  auto store = ControlStore::forTesting(db_);
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_OK(shard.begin(attempt, {1}));
    CO_ASSERT_OK(co_await shard.directory->recover(store, 0, 0_ns, 30_s, 1));
    EXPECT_NE(shard.read(1), kLocked);
  }());
}

TEST_F(TestDirectoryRecovery, ForegroundFinishBeforeItsBatchSkipsDatabaseAndKeepsNewRegistrationQueued) {
  Shard shard;
  const auto client = Uuid::random();
  const AttemptId first{client, 1}, expired{client, 2}, next{client, 3};
  ControlFaults faults;
  auto store = ControlStore::forTesting(db_, 0_ns, 0_ns, faults.factory(db_));
  ASSERT_OK(shard.begin(first, {2}, CommitFence::token(40)));
  ASSERT_OK(shard.begin(expired, {1}, CommitFence::token(41)));
  folly::coro::blockingWait([&]() -> CoTask<void> {
    // One worker processes one identity per FDB batch. While the first batch
    // is in flight, finish the next candidate and create a different writer.
    faults.afterFenceWrite = [&]() -> CoTask<void> {
      CO_ASSERT_OK(shard.finish(expired, 100));
      CO_ASSERT_OK(shard.begin(next, {1}, CommitFence::version(kVersionLimit - 1)));
      faults.unavailable = true;
    };
    CO_ASSERT_OK(co_await shard.directory->recover(store, 0, 0_ns, 30_s, 1, 1));
    EXPECT_EQ(faults.readVersions, 1);
    EXPECT_EQ(faults.commits, 1);
    EXPECT_NE(shard.read(2), kLocked);
    EXPECT_EQ(shard.read(1), kLocked);
    // The completed second candidate needs no barrier. The new registration
    // was not part of the detached snapshot and stays indexed for the next round.
    CO_ASSERT_OK(co_await shard.directory->recover(store, 0, 0_ns, 30_s, 1, 1));
    EXPECT_EQ(shard.read(1), kVersionLimit - 1);
    EXPECT_EQ(faults.readVersions, 1);
    EXPECT_EQ(faults.commits, 1);
  }());
}

TEST_F(TestDirectoryRecovery, ConcurrentFinishCannotReleaseANewerWriter) {
  Shard shard;
  const auto client = Uuid::random();
  const AttemptId stale{client, 1}, next{client, 2}, queued{client, 3};
  ControlFaults faults;
  auto store = ControlStore::forTesting(db_, 0_ns, 0_ns, faults.factory(db_));
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_OK(co_await publishWriteOnly(store, shard.descriptor()));
    CO_ASSERT_OK(shard.begin(stale, {1}, CommitFence::token(41)));
    // Recovery already captured the stale registration, but has not finished
    // obtaining its bound when the client's definite finish arrives.
    faults.afterFenceWrite = [&]() -> CoTask<void> {
      CO_ASSERT_OK(shard.finish(stale, 100));
      CO_ASSERT_OK(shard.begin(next, {1}, CommitFence::token(42)));
      CO_ASSERT_OK(shard.begin(queued, {2}, CommitFence::token(43)));
    };
    CO_ASSERT_OK(co_await shard.directory->recover(store, 0, 0_ns, 30_s, 256));
    EXPECT_EQ(shard.read(1), kLocked);
    EXPECT_EQ(shard.read(2), kLocked);
    CO_ASSERT_OK(shard.finish(stale, kNotCommitted));
    EXPECT_EQ(shard.read(1), kLocked);
    CO_ASSERT_OK(shard.finish(next, kNotCommitted));
    EXPECT_EQ(shard.read(1), 100);
    // New registrations belong to a later snapshot, even when begin recreates
    // the same second's bucket after the first round detached it.
    faults.commits = 0;
    CO_ASSERT_OK(co_await shard.directory->recover(store, 0, 0_ns, 30_s, 256));
    EXPECT_EQ(faults.commits, 1);
    EXPECT_NE(shard.read(2), kLocked);
  }());
}

TEST_F(TestDirectoryRecovery, RecoveryAcrossRearmKeepsNewGenerationWriterLocked) {
  Shard shard;
  const auto old = shard.descriptor();
  const auto client = Uuid::random();
  const AttemptId stale{client, 1}, fresh{client, 2};
  ControlFaults faults;
  auto store = ControlStore::forTesting(db_, 0_ns, 0_ns, faults.factory(db_));
  folly::coro::blockingWait([&]() -> CoTask<void> {
    CO_ASSERT_OK(shard.begin(stale, {1}, CommitFence::token(41)));
    ShardDescriptor next;
    faults.afterFenceWrite = [&]() -> CoTask<void> {
      next = shard.directory->rearm(0);
      CO_ASSERT_OK(shard.directory->begin(next.shard, next.instanceId, fresh, {1}, CommitFence::token(42)));
      CO_ASSERT_ERROR(shard.directory->finish(old.instanceId, 0, stale, kNotCommitted), RPCCode::kRequestRefused);
    };
    CO_ASSERT_OK(co_await shard.directory->recover(store, 0, 0_ns, 30_s, 256));
    EXPECT_EQ(shard.read(1), kLocked);
    CO_ASSERT_OK(shard.directory->finish(next.instanceId, 0, fresh, kNotCommitted));
    EXPECT_NE(shard.read(1), kLocked);
    EXPECT_GT(shard.read(1), 0);
    CO_ASSERT_ERROR(shard.directory->begin(next.shard, next.instanceId, stale, {1}, CommitFence::token(41)),
                    RPCCode::kRequestRefused);
  }());
}

TEST(TestDirectoryShard, ServiceChecksLogicalShardAndRejectsOldGenerationRequests) {
  Shard shard({0, 1});
  server::MetaCacheDirectoryService service({{0, shard.directory}, {1, shard.directory}});
  serde::MessagePacket<> packet;
  serde::CallContext::ServiceWrapper wrapper;
  serde::CallContext context(packet, {}, wrapper);
  const auto old = shard.descriptor(0);
  const auto sibling = shard.descriptor(1);
  const auto client = Uuid::random();
  BeginItem wrongShard;
  wrongShard.shard = 0;
  wrongShard.instanceId = old.instanceId;
  wrongShard.attempt = AttemptId{client, 1};
  wrongShard.buckets = {Layout::bucketsPerShard() + 1};
  wrongShard.commitFence = CommitFence::version(100);
  auto response = folly::coro::blockingWait(service.begin(context, BeginReq{{wrongShard}}));
  ASSERT_OK(response);
  ASSERT_ERROR(response->results.front(), StatusCode::kInvalidArg);
  EXPECT_EQ(shard.read(1), 0);

  auto outOfRange = wrongShard;
  outOfRange.buckets = {Layout::bucketCount()};
  response = folly::coro::blockingWait(service.begin(context, BeginReq{{outOfRange}}));
  ASSERT_OK(response);
  ASSERT_ERROR(response->results.front(), StatusCode::kInvalidArg);
  EXPECT_EQ(shard.read(1), 0);

  ASSERT_OK(shard.begin({client, 2}, {1}, CommitFence::version(100)));
  const auto next = shard.directory->rearm(0);
  auto stale = wrongShard;
  stale.buckets = {1};
  response = folly::coro::blockingWait(service.begin(context, BeginReq{{stale}}));
  ASSERT_OK(response);
  ASSERT_ERROR(response->results.front(), RPCCode::kRequestRefused);
  FinishItem late;
  late.instanceId = old.instanceId;
  late.attempt = AttemptId{client, 2};
  auto finished = folly::coro::blockingWait(service.finish(context, FinishReq{{late}}));
  ASSERT_OK(finished);
  ASSERT_ERROR(finished->results.front(), RPCCode::kRequestRefused);
  EXPECT_EQ(shard.read(1), kLocked);

  ProbeBatchReq probes;
  probes.items = {{0, old.instanceId}, {0, next.instanceId}, {1, sibling.instanceId}};
  auto probed = folly::coro::blockingWait(service.probeBatch(context, probes));
  ASSERT_OK(probed);
  ASSERT_EQ(probed->results.size(), 3);
  ASSERT_ERROR(probed->results[0], StatusCode::kInvalidArg);
  ASSERT_OK(probed->results[1]);
  ASSERT_OK(probed->results[2]);
}

TEST(TestDirectoryShard, ServiceForwardsCommitFencesAndReportsInvalidItemsIndependently) {
  Shard shard;
  server::MetaCacheDirectoryService service({{0, shard.directory}});
  serde::MessagePacket<> packet;
  serde::CallContext::ServiceWrapper wrapper;
  serde::CallContext context(packet, {}, wrapper);
  BeginReq request;
  const auto client = Uuid::random();
  for (uint64_t sequence = 1; sequence <= 2; ++sequence) {
    BeginItem item;
    item.instanceId = shard.instance();
    item.attempt = AttemptId{client, sequence};
    item.buckets = {sequence};
    if (sequence == 1) item.commitFence = CommitFence::version(100);
    request.items.push_back(item);
  }
  auto response = folly::coro::blockingWait(service.begin(context, request));
  ASSERT_OK(response);
  ASSERT_EQ(response->results.size(), 2);
  ASSERT_OK(response->results[0]);
  ASSERT_ERROR(response->results[1], StatusCode::kInvalidArg);
  EXPECT_EQ(shard.read(1), kLocked);
  EXPECT_EQ(shard.read(2), 0);
  ASSERT_OK(shard.begin(request.items[0].attempt, {1}, CommitFence::version(100)));
  ASSERT_ERROR(shard.begin(request.items[0].attempt, {1}, CommitFence::token(0)), StatusCode::kInvalidArg);
  ASSERT_OK(shard.finish(request.items[0].attempt, 90));
  EXPECT_EQ(shard.read(1), 90);
}

TEST(TestDirectoryShard, ServiceAcceptsLegacyFinishBatchAcrossTransactions) {
  Shard shard;
  server::MetaCacheDirectoryService service({{0, shard.directory}});
  serde::MessagePacket<> packet;
  serde::CallContext::ServiceWrapper wrapper;
  serde::CallContext context(packet, {}, wrapper);
  FinishReq request;
  ASSERT_ERROR(folly::coro::blockingWait(service.finish(context, request)), StatusCode::kInvalidArg);

  // The older Writer defaults to 256 completions per maintenance batch, which
  // can all target one shard. A new server must accept that unchanged protocol.
  constexpr uint64_t batchSize = 256;
  const auto client = Uuid::random();
  for (uint64_t sequence = 1; sequence <= batchSize; ++sequence) {
    const AttemptId attempt{client, sequence};
    ASSERT_OK(shard.begin(attempt, {1}));
    FinishItem item;
    item.instanceId = shard.instance();
    item.attempt = attempt;
    item.upperBound = sequence;
    request.items.push_back(item);
  }
  EXPECT_EQ(shard.read(1), kLocked);
  auto response = folly::coro::blockingWait(service.finish(context, request));
  ASSERT_OK(response);
  ASSERT_EQ(response->results.size(), batchSize);
  for (const auto &result : response->results) ASSERT_OK(result);
  EXPECT_EQ(shard.read(1), batchSize);
}

}  // namespace
}  // namespace hf3fs::meta_cache_directory::test
