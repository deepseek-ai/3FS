#include <cerrno>
#include <folly/executors/ManualExecutor.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/hash/Hash.h>
#include <gtest/gtest.h>
#include <thread>
#include <vector>

#include "common/monitor/Monitor.h"
#include "common/utils/Coroutine.h"
#include "fuse/MetadataRequestObserver.h"

namespace hf3fs::fuse::tests {
namespace {
using Op = MetadataRequestObserver::Op;
SteadyTime at(int milliseconds) { return SteadyTime{} + std::chrono::milliseconds(milliseconds); }

std::vector<monitor::Sample> collect() {
  std::vector<monitor::Sample> samples;
  monitor::Monitor::getDefaultInstance().getCollector().collectAll(0, samples, false);
  return samples;
}

int64_t count(const std::vector<monitor::Sample> &samples, const std::string &name, const monitor::TagSet &tags = {}) {
  int64_t total = 0;
  for (const auto &sample : samples) {
    if (sample.name != "fuse.metadata_observer." + name || !sample.isNumber()) continue;
    bool matches = true;
    for (const auto &[key, value] : tags) {
      auto it = sample.tags.find(key);
      if (it == sample.tags.end() || it->second != value) matches = false;
    }
    if (matches) total += sample.number();
  }
  return total;
}

TEST(MetadataRequestObserver, BucketBoundariesAndOutOfOrderArrival) {
  MetadataRequestObserver observer;
  auto check = [&](int ms, bool repeated, bool tracked = true) {
    auto ticket = observer.begin(Op::Lookup, 42, at(ms));
    EXPECT_EQ(ticket.tracked(), tracked);
    EXPECT_EQ(ticket.repeated(), repeated);
    ticket.finish(0, S_IFREG);
  };
  check(99, false);
  check(99, true);
  check(100, false);  // Fixed buckets, not a sliding 100ms gap.
  check(99, true);    // Concurrent callback sampled its arrival before descheduling.
  check(999, false);
  check(100, true);
  check(1000, false);  // Reuses the first slot, without remembering its old hash.
  check(99, false, false);
  check(1000, true);  // An expired callback must not clear a newer slot.
  auto otherOp = observer.begin(Op::Getattr, 42, at(1000));
  EXPECT_FALSE(otherOp.repeated());
  otherOp.finish(0, S_IFREG);
}

TEST(MetadataRequestObserver, CapacityLimitDoesNotForgetKnownKeys) {
  collect();
  MetadataRequestObserver observer(1);
  auto shard = [](uint64_t key) { return folly::hash::hash_combine(static_cast<int>(Op::Lookup), key) % 32; };
  uint64_t other = 2;
  while (shard(other) != shard(1)) ++other;
  auto first = observer.begin(Op::Lookup, 1, at(0));
  auto dropped = observer.begin(Op::Lookup, other, at(0));
  auto repeat = observer.begin(Op::Lookup, 1, at(0));
  EXPECT_TRUE(first.tracked());
  EXPECT_FALSE(dropped.tracked());
  EXPECT_TRUE(repeat.repeated());
  first.finish(ENOENT);
  dropped.finish(ENOENT);
  repeat.finish(ENOENT);
  auto nextBucket = observer.begin(Op::Lookup, other, at(100));
  EXPECT_TRUE(nextBucket.tracked());
  EXPECT_FALSE(nextBucket.repeated());
  nextBucket.finish(ENOENT);
  EXPECT_EQ(count(collect(), "untracked", {{monitor::TagKey::kTag, "capacity"}}), 1);
}

TEST(MetadataRequestObserver, CompletionClassifiesOwnResultExactlyOnce) {
  for (auto op : {Op::Lookup, Op::Getattr}) {
    for (int error : {0, ENOENT, EACCES}) {
      for (mode_t mode : {S_IFREG, S_IFDIR, S_IFLNK, S_IFIFO}) {
        collect();
        MetadataRequestObserver observer;
        auto first = observer.begin(op, 1, at(0));
        auto second = observer.begin(op, 1, at(1));
        first.finish(ENOENT);  // A's result does not determine B's classification.
        collect();
        second.finish(error, mode);
        second.finish(0, S_IFDIR);  // Duplicate completion must not emit again.
        const std::string type = error             ? "unknown"
                                 : mode == S_IFREG ? "file"
                                 : mode == S_IFDIR ? "dir"
                                 : mode == S_IFLNK ? "symlink"
                                                   : "other";
        const monitor::TagSet tags{{monitor::TagKey::kIo, op == Op::Lookup ? "lookup" : "getattr"},
                                   {monitor::TagKey::kTag, type},
                                   {monitor::TagKey::kStatusCode,
                                    error == 0        ? "success"
                                    : error == ENOENT ? "not_found"
                                                      : "error"}};
        const auto samples = collect();
        EXPECT_EQ(count(samples, "requests"), 1);
        EXPECT_EQ(count(samples, "repeated", tags), 1);
      }
    }
  }
}

TEST(MetadataRequestObserver, QueuedTicketSurvivesBucketRecyclingAndNestedCall) {
  collect();
  MetadataRequestObserver observer;
  folly::ManualExecutor executor;
  auto first = observer.begin(Op::Lookup, 1, at(0));
  auto second = observer.begin(Op::Lookup, 1, at(1));
  first.finish(0, S_IFREG);
  collect();
  auto nested = [](MetadataRequestObserver::Ticket *ticket) -> CoTask<void> {
    ticket->finish(0, S_IFDIR);
    co_return;
  };
  auto body = [&](MetadataRequestObserver::Ticket ticket) -> CoTask<void> { co_await nested(&ticket); };
  auto future = body(std::move(second)).scheduleOn(&executor).start();
  // The coroutine has not run; another arrival recycles the ticket's bucket.
  auto newer = observer.begin(Op::Lookup, 1, at(1000));
  newer.finish(ENOENT);
  collect();
  executor.drain();
  std::move(future).get();
  const auto samples = collect();
  EXPECT_EQ(count(samples, "requests"), 1);
  EXPECT_EQ(count(samples, "repeated", {{monitor::TagKey::kTag, "dir"}, {monitor::TagKey::kStatusCode, "success"}}), 1);
}

TEST(MetadataRequestObserver, ExplicitTicketsKeepSuspendedRepliesSeparate) {
  collect();
  MetadataRequestObserver observer;
  folly::ManualExecutor executor;
  folly::coro::Baton releaseLookup;
  folly::coro::Baton releaseGetattr;
  auto helper = [](MetadataRequestObserver::Ticket *ticket, folly::coro::Baton &release, int error) -> CoTask<void> {
    co_await release;
    ticket->finish(error, S_IFDIR);
  };
  auto handler = [&](MetadataRequestObserver::Ticket ticket, folly::coro::Baton &release, int error) -> CoTask<void> {
    co_await helper(&ticket, release, error);
  };
  auto lookup = handler(observer.begin(Op::Lookup, 1, at(0)), releaseLookup, 0).scheduleOn(&executor).start();
  auto getattr = handler(observer.begin(Op::Getattr, 1, at(0)), releaseGetattr, ENOENT).scheduleOn(&executor).start();
  executor.drain();
  releaseGetattr.post();
  executor.drain();
  std::move(getattr).get();
  auto samples = collect();
  EXPECT_EQ(count(samples, "requests"), 1);
  EXPECT_EQ(count(samples,
                  "requests",
                  {{monitor::TagKey::kIo, "getattr"},
                   {monitor::TagKey::kStatusCode, "not_found"},
                   {monitor::TagKey::kTag, "unknown"}}),
            1);
  releaseLookup.post();
  executor.drain();
  std::move(lookup).get();
  samples = collect();
  EXPECT_EQ(count(samples, "requests"), 1);
  EXPECT_EQ(count(samples,
                  "requests",
                  {{monitor::TagKey::kIo, "lookup"},
                   {monitor::TagKey::kStatusCode, "success"},
                   {monitor::TagKey::kTag, "dir"}}),
            1);
}

TEST(MetadataRequestObserver, MovedTicketCountsOnce) {
  collect();
  MetadataRequestObserver observer;
  {
    auto ticket = observer.begin(Op::Getattr, 1, at(0));
    auto moved = std::move(ticket);
    moved.finish(0, S_IFREG);
    ticket.finish(0, S_IFREG);  // Moved-from ticket is inert.
  }
  const auto samples = collect();
  EXPECT_EQ(count(samples, "requests"), 1);
}

TEST(MetadataRequestObserver, ExpiryReleasesStorageWithoutNewArrivals) {
  collect();
  MetadataRequestObserver observer;
  EXPECT_EQ(observer.expire(at(0)), 0);
  auto first = observer.begin(Op::Lookup, 1, at(0));
  auto repeated = observer.begin(Op::Lookup, 1, at(1));
  first.finish(0, S_IFREG);
  collect();
  const auto bytes = observer.expire(at(999));
  EXPECT_GT(bytes, 0);
  EXPECT_EQ(observer.expire(at(1000)), 0);  // No new arrival needed to free tables.
  EXPECT_EQ(observer.expire(at(2000)), 0);
  repeated.finish(0, S_IFREG);  // Ticket is independent of the freed storage.
  EXPECT_EQ(count(collect(), "repeated"), 1);
  auto stale = observer.begin(Op::Lookup, 1, at(0));
  EXPECT_FALSE(stale.tracked());  // Cannot resurrect a bucket the timer expired.
  stale.finish(ENOENT);
  EXPECT_EQ(observer.expire(at(2000)), 0);
  auto fresh = observer.begin(Op::Lookup, 1, at(2000));
  EXPECT_TRUE(fresh.tracked());
  EXPECT_FALSE(fresh.repeated());
  fresh.finish(0, S_IFDIR);
  EXPECT_GT(observer.expire(at(2000)), 0);
  EXPECT_EQ(observer.expire(at(3000)), 0);
}

TEST(MetadataRequestObserver, ConcurrentArrivals) {
  collect();
  MetadataRequestObserver observer;
  std::vector<std::thread> threads;
  for (int i = 0; i < 16; ++i) {
    threads.emplace_back([&] {
      for (int j = 0; j < 100; ++j) {
        auto ticket = observer.begin(Op::Getattr, 123, at(123));
        ticket.finish(0, S_IFREG);
      }
    });
  }
  for (auto &thread : threads) thread.join();
  const auto samples = collect();
  EXPECT_EQ(count(samples, "requests"), 1600);
  EXPECT_EQ(count(samples, "repeated"), 1599);
}
}  // namespace
}  // namespace hf3fs::fuse::tests
