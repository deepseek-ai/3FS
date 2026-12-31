#include <atomic>
#include <cstdint>
#include <gtest/gtest.h>
#include <set>
#include <thread>

#include "common/utils/BoundedQueue.h"
#include "fuse/IoRing.h"

namespace hf3fs::fuse {
struct IoRingTestAccess {
  static void complete(IoRing &ring, const IoRingJob &job, ssize_t result = 4096) {
    ring.completeSqes(job.sqes, std::vector<ssize_t>(job.size(), result));
    ring.poll.publish();
  }
  static int outstanding(const IoRing &ring) { return ring.outstandingJobs_; }
  static int processing(const IoRing &ring) { return ring.processing_; }
  static int queued(const IoRing &ring) { return ring.queuedJobs_.load(); }
};
}  // namespace hf3fs::fuse

namespace hf3fs::test {
namespace {
using namespace hf3fs::fuse;

struct RingFixture {
  std::vector<uint8_t> memory;
  std::shared_ptr<IoRing> ring;

  explicit RingFixture(bool strict = false, int depth = 1, int capacity = 32)
      : memory(IoRing::bytesRequired(capacity)) {
    ring = std::make_shared<IoRing>(nullptr,
                                    "sq-reuse",
                                    meta::UserInfo{},
                                    true,
                                    memory.data(),
                                    memory.size(),
                                    depth,
                                    Duration::zero(),
                                    strict ? HF3FS_IOR_STRICT_BATCH : 0);
  }

  void add(uintptr_t cookie, int count = 1) {
    for (int i = 0; i < count; ++i) {
      auto idx = ring->slots.alloc();
      ASSERT_TRUE(idx.has_value());
      ring->ringSection[*idx].ioLen = 4096;
      ring->ringSection[*idx].fileOff = cookie + i;
      auto userdata = reinterpret_cast<void *>(cookie + i);
      if (ring->flags & HF3FS_IOR_STRICT_BATCH) {
        ASSERT_TRUE(ring->addSqeOnly(*idx, userdata, i));
      } else {
        ASSERT_TRUE(ring->addSqe(*idx, userdata));
      }
    }
    if (ring->flags & HF3FS_IOR_STRICT_BATCH) ring->submit(count);
  }

  void start(IoRingJob &job, int cap = 0, size_t bytes = 0) { ring->startJob(job, cap, bytes); }

  void harvest(const IoRingJob &job, ssize_t result = 4096) {
    ASSERT_GE(ring->cqeCount(), job.size());
    for (const auto &sqe : job.sqes) {
      auto tail = ring->cqeTail.load();
      auto cqe = ring->cqeSection[tail];
      EXPECT_EQ(cqe.index, sqe.index);
      EXPECT_EQ(cqe.userdata, sqe.userdata);
      EXPECT_EQ(cqe.result, result);
      ring->cqeTail.store((tail + 1) % ring->entries);
      ring->slots.dealloc(cqe.index);
    }
  }

  void finish(IoRingJob &job) {
    start(job);
    IoRingTestAccess::complete(*ring, job);
    harvest(job);
  }
};

TEST(TestIoRingSqReuse, ClaimConsumesSqBeforeAnyWorkerStarts) {
  for (bool strict : {false, true}) {
    RingFixture f(strict);
    f.add(1);
    f.add(2);
    auto jobs = f.ring->jobsToProc(2);
    ASSERT_EQ(jobs.size(), 2u);
    EXPECT_EQ(f.ring->sqeTail.load(), 2);
    EXPECT_FALSE(f.ring->hasUnclaimedSqes());
    EXPECT_EQ(IoRingTestAccess::queued(*f.ring), 2);
    EXPECT_EQ(IoRingTestAccess::processing(*f.ring), 2);
    // Reusing the transport cells must not change either queued request.
    f.ring->sqeSection[0] = {31, nullptr};
    f.ring->sqeSection[1] = {31, nullptr};
    EXPECT_EQ(jobs[0].sqes[0].userdata, reinterpret_cast<void *>(1));
    EXPECT_EQ(jobs[1].sqes[0].userdata, reinterpret_cast<void *>(2));
    f.finish(jobs[1]);
    f.finish(jobs[0]);
  }
}

TEST(TestIoRingSqReuse, UnstartedFirstJobDoesNotPinSubmissionSlots) {
  for (bool strict : {false, true}) {
    RingFixture f(strict);
    for (int i = 0; i < 32; ++i) f.add(i + 1);
    auto jobs = f.ring->jobsToProc(32);
    ASSERT_EQ(jobs.size(), 32u);
    EXPECT_FALSE(f.ring->slots.alloc().has_value());
    auto heldIndex = jobs[0].sqes[0].index;
    // Keep job zero queued, not just in flight, across hundreds of SQ wraps.
    for (int turn = 0; turn < 128; ++turn) {
      for (int i = 31; i >= 1; --i) {
        f.finish(jobs[i]);
        f.add(1000 + turn * 32 + i);
      }
      auto next = f.ring->jobsToProc(32);
      ASSERT_EQ(next.size(), 31u);
      for (int i = 1; i < 32; ++i) jobs[i] = std::move(next[i - 1]);
      ASSERT_EQ(IoRingTestAccess::outstanding(*f.ring), 32);
      ASSERT_EQ(IoRingTestAccess::processing(*f.ring), 32);
      ASSERT_EQ(IoRingTestAccess::queued(*f.ring), 32);
      ASSERT_EQ(jobs[0].sqes[0].index, heldIndex);
      ASSERT_EQ(jobs[0].sqes[0].userdata, reinterpret_cast<void *>(1));
      ASSERT_EQ(f.ring->ringSection[heldIndex].fileOff, 1u);
      ASSERT_FALSE(f.ring->slots.alloc().has_value());
    }
    for (auto &job : jobs) f.finish(job);
    EXPECT_EQ(IoRingTestAccess::outstanding(*f.ring), 0);
    EXPECT_EQ(IoRingTestAccess::processing(*f.ring), 0);
    EXPECT_EQ(IoRingTestAccess::queued(*f.ring), 0);
    EXPECT_EQ(f.ring->cqeCount(), 0);
  }
}

TEST(TestIoRingSqReuse, GateCountsQueuedAndRunningJobsAfterClaim) {
  RingFixture f(false, 0);
  f.add(1);
  auto jobs = f.ring->jobsToProc(32, 1);
  ASSERT_EQ(jobs.size(), 1u);
  f.add(2);
  EXPECT_TRUE(f.ring->jobsToProc(32, 1).empty());
  EXPECT_TRUE(f.ring->jobsToProc(32, 0, 0, true).empty());
  f.start(jobs[0]);
  EXPECT_EQ(IoRingTestAccess::queued(*f.ring), 0);
  EXPECT_TRUE(f.ring->jobsToProc(32, 1).empty());
  EXPECT_TRUE(f.ring->jobsToProc(32, 0, 2).empty());
  IoRingTestAccess::complete(*f.ring, jobs[0]);
  f.harvest(jobs[0]);
  jobs = f.ring->jobsToProc(32, 1, 2);
  ASSERT_EQ(jobs.size(), 1u);
  f.start(jobs[0]);
  IoRingTestAccess::complete(*f.ring, jobs[0], -StatusCode::kReadOnlyMode);
  f.harvest(jobs[0], -StatusCode::toErrno(StatusCode::kReadOnlyMode));
}

TEST(TestIoRingSqReuse, ConcurrentSubmittersLoseNoSqe) {
  constexpr int kThreads = 8, kIosPerThread = 20000;
  RingFixture f(false, 0, kThreads * kIosPerThread);
  // Start together: threads that run one after another never race.
  std::atomic<bool> go{false};
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&f, &go] {
      while (!go.load()) {
      }
      for (int i = 0; i < kIosPerThread; ++i) {
        auto idx = f.ring->slots.alloc();
        ASSERT_TRUE(idx.has_value());
        ASSERT_TRUE(f.ring->addSqe(*idx, reinterpret_cast<void *>(static_cast<uintptr_t>(*idx) + 1)));
      }
    });
  }
  go.store(true);
  for (auto &thread : threads) thread.join();

  ASSERT_EQ(f.ring->sqeHead.load(), kThreads * kIosPerThread);
  std::set<int> seen;
  for (int i = 0; i < kThreads * kIosPerThread; ++i) {
    const auto &sqe = f.ring->sqeSection[i];
    EXPECT_EQ(reinterpret_cast<uintptr_t>(sqe.userdata), static_cast<uintptr_t>(sqe.index) + 1);
    seen.insert(sqe.index);
  }
  EXPECT_EQ(seen.size(), static_cast<size_t>(kThreads * kIosPerThread));
}

TEST(TestIoRingSqReuse, ReadOnlyCompletionStillWakesPollWaiter) {
  RingFixture f;
  ASSERT_TRUE(f.ring->poll.attach());
  f.add(1);
  auto jobs = f.ring->jobsToProc(1);
  ASSERT_EQ(jobs.size(), 1u);
  f.start(jobs[0]);

  int wakeups = 0;
  EXPECT_EQ(f.ring->poll.poll(
                [&] {
                  ++wakeups;
                  return 0;
                },
                [] { return false; }),
            0);
  IoRingTestAccess::complete(*f.ring, jobs[0], -StatusCode::kReadOnlyMode);
  EXPECT_EQ(wakeups, 1);
  EXPECT_EQ(f.ring->poll.poll({}, [&] { return f.ring->cqeCount() > 0; }), POLLIN | POLLRDNORM);
  f.harvest(jobs[0], -StatusCode::toErrno(StatusCode::kReadOnlyMode));
}

TEST(TestIoRingSqReuse, ExtensionUsesOwnedSqesAndRespectsByteCap) {
  RingFixture f(false, 0);
  f.add(1);
  auto jobs = f.ring->jobsToProc(1);
  ASSERT_EQ(jobs.size(), 1u);
  f.ring->sqeSection[0] = {31, nullptr};
  f.ring->ringSection[31].ioLen = 1 << 20;
  f.add(2, 11);
  EXPECT_TRUE(f.ring->jobsToProc(1, 0, 0, true).empty());
  f.start(jobs[0], 8, 4 * 4096);
  ASSERT_EQ(jobs[0].size(), 4);
  EXPECT_EQ(f.ring->sqeTail.load(), 4);
  EXPECT_EQ(IoRingTestAccess::processing(*f.ring), 4);
  for (int i = 0; i < 4; ++i) EXPECT_EQ(jobs[0].sqes[i].userdata, reinterpret_cast<void *>(i + 1));
  auto rest = f.ring->jobsToProc(1);
  ASSERT_EQ(rest.size(), 1u);
  ASSERT_EQ(rest[0].size(), 8);
  f.finish(rest[0]);
  IoRingTestAccess::complete(*f.ring, jobs[0]);
  f.harvest(jobs[0]);
}

TEST(TestIoRingSqReuse, WrappedOffsetCannotMakeOldJobExtendable) {
  RingFixture f(false, 0, 4);
  f.add(1);
  auto held = f.ring->jobsToProc(1);
  ASSERT_EQ(held.size(), 1u);
  for (int i = 0; i < f.ring->entries; ++i) {
    f.add(i + 2);
    auto jobs = f.ring->jobsToProc(1);
    ASSERT_EQ(jobs.size(), 1u);
    f.finish(jobs[0]);
  }
  ASSERT_EQ(f.ring->sqeTail.load(), 1);
  f.add(99);
  f.start(held[0], 4);
  EXPECT_EQ(held[0].size(), 1);
  EXPECT_TRUE(f.ring->hasUnclaimedSqes());
  auto last = f.ring->jobsToProc(1);
  ASSERT_EQ(last.size(), 1u);
  EXPECT_EQ(last[0].sqes[0].userdata, reinterpret_cast<void *>(99));
  f.finish(last[0]);
  IoRingTestAccess::complete(*f.ring, held[0]);
  f.harvest(held[0]);
}

TEST(TestIoRingSqReuse, ClaimsAndExtensionsCopyAcrossWrap) {
  for (bool strict : {false, true}) {
    RingFixture f(strict, 0, 8);
    f.add(1, 7);
    auto warmup = f.ring->jobsToProc(1);
    ASSERT_EQ(warmup.size(), 1u);
    f.finish(warmup[0]);
    ASSERT_EQ(f.ring->sqeTail.load(), 7);
    f.add(20, strict ? 4 : 1);
    auto jobs = f.ring->jobsToProc(1);
    ASSERT_EQ(jobs.size(), 1u);
    if (!strict) f.add(21, 3);
    f.start(jobs[0], 4);
    ASSERT_EQ(jobs[0].size(), 4);
    EXPECT_EQ(f.ring->sqeTail.load(), 2);
    for (int i = 0; i < 4; ++i) EXPECT_EQ(jobs[0].sqes[i].userdata, reinterpret_cast<void *>(20 + i));
    IoRingTestAccess::complete(*f.ring, jobs[0]);
    f.harvest(jobs[0]);
  }
}

TEST(TestIoRingSqReuse, StrictAndFixedDepthKeepBatchBoundaries) {
  for (bool strict : {false, true}) {
    RingFixture f(strict, 2);
    f.add(1, 2);
    f.add(3, 2);
    auto first = f.ring->jobsToProc(1);
    ASSERT_EQ(first.size(), 1u);
    ASSERT_EQ(first[0].size(), 2);
    EXPECT_EQ(f.ring->sqeTail.load(), 2);
    f.start(first[0], 32);
    EXPECT_EQ(first[0].size(), 2);
    auto second = f.ring->jobsToProc(1);
    ASSERT_EQ(second.size(), 1u);
    ASSERT_EQ(second[0].size(), 2);
    EXPECT_EQ(f.ring->sqeTail.load(), 4);
    f.finish(second[0]);
    IoRingTestAccess::complete(*f.ring, first[0]);
    f.harvest(first[0]);
  }
}

TEST(TestIoRingSqReuse, ClaimDoesNotReleaseCompletionCreditsOrArgumentSlots) {
  for (bool strict : {false, true}) {
    RingFixture f(strict, 0, 4);
    f.add(1, 4);
    auto jobs = f.ring->jobsToProc(1);
    ASSERT_EQ(jobs.size(), 1u);
    EXPECT_EQ(f.ring->sqeTail.load(), 4);
    EXPECT_EQ(IoRingTestAccess::processing(*f.ring), 4);
    EXPECT_FALSE(f.ring->slots.alloc().has_value());
    // Populate SQ independently to check the daemon's CQ reservation guard.
    ASSERT_TRUE(f.ring->addSqe(0, reinterpret_cast<void *>(99)));
    f.ring->ringSection[0].setSubmit(true);
    EXPECT_TRUE(f.ring->jobsToProc(1).empty());
    f.start(jobs[0], 32);
    EXPECT_EQ(jobs[0].size(), 4);
    IoRingTestAccess::complete(*f.ring, jobs[0]);
    EXPECT_EQ(IoRingTestAccess::processing(*f.ring), 0);
    EXPECT_EQ(f.ring->cqeCount(), 4);
    EXPECT_TRUE(f.ring->jobsToProc(1).empty());
    EXPECT_FALSE(f.ring->slots.alloc().has_value());
    f.harvest(jobs[0]);
    ASSERT_EQ(f.ring->slots.alloc(), std::optional<int>(0));
    auto next = f.ring->jobsToProc(1);
    ASSERT_EQ(next.size(), 1u);
    EXPECT_EQ(next[0].size(), 1);
    f.finish(next[0]);
  }
}

// The client can write anything to the shared ring. The daemon must not index memory with it.
TEST(TestIoRingSqReuse, OutOfRangeMarkersClaimNothing) {
  for (bool strict : {false, true}) {
    RingFixture f(strict, 0, 4);
    f.add(1, 2);
    auto &ring = *f.ring;
    for (auto *marker : {&ring.sqeHead, &ring.sqeTail, &ring.cqeHead, &ring.cqeTail}) {
      auto good = marker->load();
      for (int32_t bad : {-1, ring.entries, 1 << 20, INT32_MIN, INT32_MAX}) {
        marker->store(bad);
        EXPECT_TRUE(ring.jobsToProc(1).empty());
      }
      marker->store(good);
    }
    EXPECT_EQ(IoRingTestAccess::processing(ring), 0);
    auto jobs = ring.jobsToProc(1);
    ASSERT_EQ(jobs.size(), 1u);
    EXPECT_EQ(jobs[0].size(), 2);
    f.finish(jobs[0]);
  }
}

TEST(TestIoRingSqReuse, OutOfRangeSqeIndexIsClaimedWithoutReadingArgs) {
  constexpr int32_t kBadIndex = 1 << 30;
  {
    // It ends its batch: the submit mark is in the args it does not have.
    RingFixture f(true, 0, 4);
    f.add(1, 2);
    f.ring->sqeSection[0].index = kBadIndex;
    auto jobs = f.ring->jobsToProc(4);
    ASSERT_EQ(jobs.size(), 2u);
    EXPECT_EQ(jobs[0].sqes[0].index, kBadIndex);
    EXPECT_EQ(jobs[1].sqes[0].userdata, reinterpret_cast<void *>(2));
  }
  {
    // Neither the claimed nor the added sqe has a length to count.
    RingFixture f(false, 0, 4);
    f.add(1);
    f.ring->sqeSection[0].index = kBadIndex;
    auto jobs = f.ring->jobsToProc(1);
    ASSERT_EQ(jobs.size(), 1u);
    f.add(2);
    f.ring->sqeSection[1].index = -1;
    f.start(jobs[0], 4, 4096);
    EXPECT_EQ(jobs[0].size(), 2);
  }
}

TEST(TestIoRingSqReuse, CompletionSurvivesMovedCqMarkers) {
  RingFixture f(false, 0, 4);
  auto &ring = *f.ring;
  // no free entry, then markers out of the ring
  for (auto [head, tail] : {std::pair{0, 1}, {1 << 20, 0}, {-1, 0}, {0, 1 << 20}}) {
    f.add(1);
    auto jobs = ring.jobsToProc(1);
    ASSERT_EQ(jobs.size(), 1u);
    f.start(jobs[0]);
    ring.cqeHead.store(head);
    ring.cqeTail.store(tail);
    IoRingTestAccess::complete(ring, jobs[0]);
    EXPECT_EQ(ring.cqeHead.load(), head);
    EXPECT_EQ(IoRingTestAccess::processing(ring), 0);
    EXPECT_EQ(IoRingTestAccess::outstanding(ring), 0);
    ring.cqeHead.store(0);
    ring.cqeTail.store(0);
    ring.slots.dealloc(jobs[0].sqes[0].index);
  }
}

TEST(TestIoRingSqReuse, QueueMovesSnapshotsAndPreservesFailedEnqueue) {
  static_assert(std::is_nothrow_move_constructible_v<IoRingJob>);
  RingFixture f(false, 0);
  BoundedQueue<IoRingJob> queue(1);
  f.add(1, 8);
  auto first = f.ring->jobsToProc(1);
  ASSERT_EQ(first.size(), 1u);
  ASSERT_TRUE(queue.try_enqueue(std::move(first[0])));
  f.add(9, 8);
  auto second = f.ring->jobsToProc(1);
  ASSERT_EQ(second.size(), 1u);
  EXPECT_FALSE(queue.try_enqueue(std::move(second[0])));
  EXPECT_EQ(second[0].size(), 8);
  auto popped = queue.try_dequeue();
  ASSERT_TRUE(popped.has_value());
  ASSERT_EQ(popped->size(), 8);
  EXPECT_EQ(popped->sqes[0].userdata, reinterpret_cast<void *>(1));
  f.finish(*popped);
  f.finish(second[0]);
}

TEST(TestIoRingSqReuse, ConcurrentClaimsAndCompletionsKeepUniqueRequests) {
  RingFixture f(false, 1);
  for (int round = 0; round < 32; ++round) {
    f.add(1 + round * 32, 32);
    BoundedQueue<IoRingJob> queue(32);
    auto worker = [&] {
      for (;;) {
        auto jobs = f.ring->jobsToProc(1);
        if (jobs.empty()) break;
        f.start(jobs[0]);
        queue.enqueue(std::move(jobs[0]));
      }
    };
    std::thread a(worker), b(worker), c(worker);
    a.join();
    b.join();
    c.join();
    ASSERT_EQ(queue.size(), 32u);
    std::vector<IoRingJob> jobs;
    while (auto job = queue.try_dequeue()) jobs.emplace_back(std::move(*job));
    auto complete = [&](int offset) {
      for (int i = offset; i < 32; i += 2) IoRingTestAccess::complete(*f.ring, jobs[i]);
    };
    std::thread d(complete, 0), e(complete, 1);
    d.join();
    e.join();
    ASSERT_EQ(f.ring->cqeCount(), 32);
    std::set<int> indices;
    std::set<uintptr_t> cookies;
    for (int i = 0; i < 32; ++i) {
      auto tail = f.ring->cqeTail.load();
      auto cqe = f.ring->cqeSection[tail];
      indices.insert(cqe.index);
      cookies.insert(reinterpret_cast<uintptr_t>(cqe.userdata));
      EXPECT_EQ(cqe.result, 4096);
      f.ring->cqeTail.store((tail + 1) % f.ring->entries);
      f.ring->slots.dealloc(cqe.index);
    }
    EXPECT_EQ(indices.size(), 32u);
    EXPECT_EQ(cookies.size(), 32u);
    EXPECT_EQ(*cookies.begin(), static_cast<uintptr_t>(1 + round * 32));
    EXPECT_EQ(*cookies.rbegin(), static_cast<uintptr_t>((round + 1) * 32));
    EXPECT_EQ(IoRingTestAccess::outstanding(*f.ring), 0);
    EXPECT_EQ(IoRingTestAccess::processing(*f.ring), 0);
    EXPECT_EQ(IoRingTestAccess::queued(*f.ring), 0);
  }
}
}  // namespace
}  // namespace hf3fs::test
