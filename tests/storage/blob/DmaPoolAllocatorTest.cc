#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <folly/ScopeGuard.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <gflags/gflags.h>
#include <gtest/gtest.h>
#include <random>
#include <set>
#include <thread>

#include "client/storage/StorageClient.h"
#include "client/storage/blob/DmaPoolAllocator.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::storage::client::blob {

// Helper: build a vector of `n` identical block-size entries for alloc().
static std::vector<uint32_t> uniform(uint32_t bytes, uint32_t n) { return std::vector<uint32_t>(n, bytes); }

// Fill `numChunks` chunks to capacity, one alloc per chunk. Returns one
// DmaAllocResult per alloc call.
static std::vector<DmaAllocResult> fillChunks(DmaPoolAllocator &pool,
                                              uint32_t blockBytes,
                                              uint32_t chunkBytes,
                                              uint64_t numChunks) {
  std::vector<DmaAllocResult> results;
  uint32_t perChunk = chunkBytes / blockBytes;
  for (uint64_t i = 0; i < numChunks; ++i) {
    auto r = folly::coro::blockingWait(pool.alloc(uniform(blockBytes, perChunk)));
    if (!r) break;
    results.push_back(std::move(*r));
  }
  return results;
}

class TestDmaPoolAllocator : public ::testing::Test {
 protected:
  static void SetUpTestSuite() {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    DmaPoolAllocator::setTestMode(true);
  }

  void SetUp() override {
    config_ = std::make_unique<DmaPoolAllocatorConfig>();
    config_->set_chunk_bytes(128_KB);
    config_->set_cap_bytes(1_MB);
    config_->set_frag_headroom_pct(0u);
    config_->set_resident_empty_chunks(0u);
    config_->set_coalesce_bytes(16_KB);
    config_->set_min_extent_bytes(4_KB);
    pool_ = std::make_unique<DmaPoolAllocator>(*config_);
  }

  template <typename F>
  static bool waitUntil(F &&pred, std::chrono::milliseconds limit = std::chrono::seconds(5)) {
    auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
      if (pred()) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return pred();
  }

  uint32_t chunkSize() const { return (uint32_t)config_->chunk_bytes(); }
  uint64_t capSize() const { return (uint64_t)config_->cap_bytes(); }
  uint64_t mappedBytes() const { return pool_->stats().mappedBytes; }

  std::unique_ptr<DmaPoolAllocatorConfig> config_;
  std::unique_ptr<DmaPoolAllocator> pool_;
};

// ############################################################################
//  Stress-test configuration (environment variables)
// ############################################################################
//
//  All stress tests in this file read their scale parameters from env vars.
//  Unset → sensible defaults.  Set DMA_STRESS_QUICK=1 for a fast smoke check.
//
//  ---- Core knobs (apply to most stress tests) ----
//  DMA_STRESS_QUICK=1           fast smoke mode, all parameters minimized
//  DMA_STRESS_ACTIONS=<N>       total action count / iterations (default 2000)
//  DMA_STRESS_DURATION_MS=<N>   run for N ms; converted to action count (@ ~0.5 ms/action)
//  DMA_STRESS_THREADS=<N>       concurrent coroutine workers (default 8)
//  DMA_STRESS_SEED=<N>          random seed for reproducibility (default 7777)
//  DMA_STRESS_TIMEOUT_MIN=<N>   alloc timeout lower bound, ms (default 5)
//  DMA_STRESS_TIMEOUT_MAX=<N>   alloc timeout upper bound, ms (default 150)
//
//  ---- Per-test overrides ----
//  HeavyConcurrentAllocFree:
//    DMA_STRESS_ALLOCATORS=<N>   allocator coroutines (default 10)
//    DMA_STRESS_FREERS=<N>      freer coroutines (default 4)
//    DMA_STRESS_ALLOC_ITER=<N>  iterations per allocator (default 50)
//
//  WaitQueueThunderingHerd:
//    DMA_STRESS_WAITERS=<N>      concurrent waiters (default 20)
//
//  TimeoutRaceStress:
//    DMA_STRESS_RACE_THREADS=<N> worker coroutines (default 8)
//    DMA_STRESS_RACE_ITER=<N>   iterations per worker (default 40)
//
//  ---- Usage examples (all flags prefixed with --dma_stress_) ----
//    # Fast smoke (~1s)
//    ./test_storage_blob_client --dma_stress_quick=1 \
//      --gtest_filter="*Fuzz*:*ConcurrentStress*:*Heavy*:*Thundering*:*TimeoutRace*"
//
//    # Default CI run
//    ./test_storage_blob_client
//
//    # Moderate soak (50k actions, 16 threads)
//    ./test_storage_blob_client --dma_stress_actions=50000 --dma_stress_threads=16
//
//    # Time-based soak (10 minutes)
//    ./test_storage_blob_client --dma_stress_duration_ms=600000
//
//    # Heavy concurrency soak
//    ./test_storage_blob_client --dma_stress_threads=32 --dma_stress_actions=100000
//
//    # Reproduce a failure from CI log (seed shown in test output)
//    ./test_storage_blob_client --dma_stress_seed=12345 --dma_stress_actions=10000
//
//    # TSan-assisted race detection
//    ./test_storage_blob_client --dma_stress_actions=5000 \
//      --gtest_filter="*ConcurrentFuzz*:*TimeoutRace*"
//
//    # ASan-assisted leak / use-after-free detection
//    ./test_storage_blob_client --dma_stress_duration_ms=60000 \
//      --gtest_filter="*Fuzz*:*ConcurrentFuzz*"
//
//    # Single-test tuning
//    ./test_storage_blob_client --dma_stress_waiters=64 --gtest_filter="*Thundering*"
//    ./test_storage_blob_client --dma_stress_race_threads=16 --dma_stress_race_iter=100 \
//      --gtest_filter="*TimeoutRace*"
//

// ---- Stress-test gflags (all prefixed with --dma_stress_) ----
DEFINE_int64(dma_stress_seed, 7777, "random seed for reproducibility");
DEFINE_bool(dma_stress_quick, false, "fast smoke mode (minimize all parameters)");
DEFINE_int64(dma_stress_actions, 2000, "total action count / iterations");
DEFINE_int64(dma_stress_duration_ms, 0, "run for N ms (overrides actions)");
DEFINE_int32(dma_stress_threads, 8, "concurrent coroutine workers");
DEFINE_int32(dma_stress_allocators, 10, "allocator coroutines (HeavyConcurrentAllocFree)");
DEFINE_int32(dma_stress_freers, 4, "freer coroutines (HeavyConcurrentAllocFree)");
DEFINE_int32(dma_stress_alloc_iter, 50, "iterations per allocator (HeavyConcurrentAllocFree)");
DEFINE_int32(dma_stress_waiters, 20, "concurrent waiters (WaitQueueThunderingHerd)");
DEFINE_int32(dma_stress_race_threads, 8, "worker coroutines (TimeoutRaceStress)");
DEFINE_int32(dma_stress_race_iter, 40, "iterations per worker (TimeoutRaceStress)");
DEFINE_int32(dma_stress_timeout_min, 5, "alloc timeout lower bound, ms");
DEFINE_int32(dma_stress_timeout_max, 150, "alloc timeout upper bound, ms");

struct StressConfig {
  static bool quick() { return FLAGS_dma_stress_quick; }

  static uint32_t seed() { return (uint32_t)FLAGS_dma_stress_seed; }

  // Core scale knobs
  static int64_t actionCount() {
    if (quick()) return 200;
    return FLAGS_dma_stress_actions;
  }

  static bool useDuration() { return FLAGS_dma_stress_duration_ms > 0; }

  static SteadyClock::time_point deadline() {
    return SteadyClock::now() + Duration(std::chrono::milliseconds(FLAGS_dma_stress_duration_ms));
  }

  static int threads() { return quick() ? 4 : FLAGS_dma_stress_threads; }

  // Per-test overrides (fall back to core knobs)
  static int64_t fuzzIterations() { return actionCount(); }
  static int64_t concurrentFuzzActions() { return actionCount(); }
  static int concurrentFuzzThreads() { return threads(); }

  static int heavyAllocators() { return quick() ? 4 : FLAGS_dma_stress_allocators; }
  static int heavyFreers() { return quick() ? 2 : FLAGS_dma_stress_freers; }
  static int heavyIterPerAlloc() { return quick() ? 10 : FLAGS_dma_stress_alloc_iter; }

  static int thunderingHerdWaiters() { return quick() ? 8 : FLAGS_dma_stress_waiters; }

  static int timeoutRaceWorkers() { return quick() ? 4 : FLAGS_dma_stress_race_threads; }
  static int timeoutRaceIter() { return quick() ? 10 : FLAGS_dma_stress_race_iter; }
  static int timeoutMinMs() { return FLAGS_dma_stress_timeout_min; }
  static int timeoutMaxMs() { return FLAGS_dma_stress_timeout_max; }
};

#define ACTIVE_CHUNK()                                   \
  do {                                                   \
    auto *_c = pool_->createPlaceholderChunk();          \
    _c->state = DmaPoolAllocator::Chunk::State::kActive; \
  } while (0)

#define EMPTY_CHUNK()                                   \
  do {                                                  \
    auto *_c = pool_->createPlaceholderChunk();         \
    _c->state = DmaPoolAllocator::Chunk::State::kEmpty; \
    _c->emptySince = SteadyClock::now();                \
  } while (0)

// ============================================================================
// Chunk / extent primitives (white-box)
// ============================================================================

TEST_F(TestDmaPoolAllocator, CreatePlaceholderChunk) {
  auto *c = pool_->createPlaceholderChunk();
  auto cs = chunkSize();

  EXPECT_EQ(c->state, DmaPoolAllocator::Chunk::State::kCreating);
  EXPECT_EQ(c->freeBytes, cs);
  EXPECT_EQ(c->largestRun, cs);
  EXPECT_EQ(c->freeByOffset.size(), 1);
  EXPECT_EQ(c->freeByOffset[0], cs);
  EXPECT_EQ(c->freeBySize.size(), 1);
}

TEST_F(TestDmaPoolAllocator, AllocFromChunkExactFit) {
  auto *c = pool_->createPlaceholderChunk();
  c->state = DmaPoolAllocator::Chunk::State::kActive;
  uint32_t total = c->freeBytes;

  uint32_t allocSz = 4 * 4096;
  auto [off, _] = c->alloc(allocSz);
  EXPECT_EQ(off, 0);
  EXPECT_EQ(c->freeBytes, total - allocSz);
  EXPECT_EQ(c->freeByOffset.size(), 1);
  EXPECT_EQ(c->freeByOffset[allocSz], total - allocSz);
  EXPECT_EQ(c->largestRun, total - allocSz);
}

TEST_F(TestDmaPoolAllocator, AllocFromChunkBestFit) {
  auto *c = pool_->createPlaceholderChunk();
  c->state = DmaPoolAllocator::Chunk::State::kActive;
  uint32_t total = c->freeBytes;
  c->freeByOffset.clear();
  c->freeBySize.clear();
  c->freeByOffset[0] = 3 * 4096;
  c->freeBySize.insert({3 * 4096, 0});
  c->freeByOffset[3 * 4096] = 2 * 4096;
  c->freeBySize.insert({2 * 4096, 3 * 4096});
  c->freeByOffset[5 * 4096] = total - 5 * 4096;
  c->freeBySize.insert({total - 5 * 4096, 5 * 4096});
  c->freeBytes = total;
  c->largestRun = total - 5 * 4096;

  auto [off, _] = c->alloc(2 * 4096);
  EXPECT_EQ(off, 3 * 4096);
  EXPECT_EQ(c->freeByOffset.count(3 * 4096), 0);
}

TEST_F(TestDmaPoolAllocator, MergeInsertNoNeighbors) {
  auto *c = pool_->createPlaceholderChunk();
  c->state = DmaPoolAllocator::Chunk::State::kActive;
  c->freeByOffset.clear();
  c->freeBySize.clear();
  c->freeByOffset[0] = 2 * 4096;
  c->freeBySize.insert({2 * 4096, 0});
  c->freeByOffset[6 * 4096] = 3 * 4096;
  c->freeBySize.insert({3 * 4096, 6 * 4096});
  c->largestRun = 3 * 4096;

  c->mergeExtent(3 * 4096, 2 * 4096);
  EXPECT_EQ(c->freeByOffset[3 * 4096], 2 * 4096);
  EXPECT_EQ(c->largestRun, 3 * 4096);
}

TEST_F(TestDmaPoolAllocator, MergeInsertLeft) {
  auto *c = pool_->createPlaceholderChunk();
  c->state = DmaPoolAllocator::Chunk::State::kActive;
  c->freeByOffset.clear();
  c->freeBySize.clear();
  c->freeByOffset[0] = 3 * 4096;
  c->freeBySize.insert({3 * 4096, 0});
  c->largestRun = 3 * 4096;

  c->mergeExtent(3 * 4096, 2 * 4096);
  EXPECT_EQ(c->freeByOffset.size(), 1);
  EXPECT_EQ(c->freeByOffset[0], 5 * 4096);
  EXPECT_EQ(c->largestRun, 5 * 4096);
}

TEST_F(TestDmaPoolAllocator, MergeInsertRight) {
  auto *c = pool_->createPlaceholderChunk();
  c->state = DmaPoolAllocator::Chunk::State::kActive;
  c->freeByOffset.clear();
  c->freeBySize.clear();
  c->freeByOffset[5 * 4096] = 2 * 4096;
  c->freeBySize.insert({2 * 4096, 5 * 4096});
  c->largestRun = 2 * 4096;

  c->mergeExtent(3 * 4096, 2 * 4096);
  EXPECT_EQ(c->freeByOffset.size(), 1);
  EXPECT_EQ(c->freeByOffset[3 * 4096], 4 * 4096);
  EXPECT_EQ(c->largestRun, 4 * 4096);
}

TEST_F(TestDmaPoolAllocator, MergeInsertBoth) {
  auto *c = pool_->createPlaceholderChunk();
  c->state = DmaPoolAllocator::Chunk::State::kActive;
  c->freeByOffset.clear();
  c->freeBySize.clear();
  c->freeByOffset[0] = 3 * 4096;
  c->freeBySize.insert({3 * 4096, 0});
  c->freeByOffset[5 * 4096] = 2 * 4096;
  c->freeBySize.insert({2 * 4096, 5 * 4096});
  c->largestRun = 3 * 4096;

  c->mergeExtent(3 * 4096, 2 * 4096);
  EXPECT_EQ(c->freeByOffset.size(), 1);
  EXPECT_EQ(c->freeByOffset[0], 7 * 4096);
  EXPECT_EQ(c->largestRun, 7 * 4096);
}

TEST_F(TestDmaPoolAllocator, PickChunkActiveFullest) {
  auto *c1 = pool_->createPlaceholderChunk();
  c1->state = DmaPoolAllocator::Chunk::State::kActive;
  auto *c2 = pool_->createPlaceholderChunk();
  c2->state = DmaPoolAllocator::Chunk::State::kActive;
  c1->freeBytes = 10 * 4096;
  c1->largestRun = 10 * 4096;
  c2->freeBytes = 5 * 4096;
  c2->largestRun = 5 * 4096;
  EXPECT_EQ(pool_->pickChunk(4 * 4096), c2);
}

TEST_F(TestDmaPoolAllocator, PickChunkEmptyLatest) {
  auto *c = pool_->createPlaceholderChunk();
  c->state = DmaPoolAllocator::Chunk::State::kEmpty;
  c->emptySince = SteadyClock::now();
  EXPECT_EQ(pool_->pickChunk(4 * 4096), c);
  EXPECT_EQ(c->state, DmaPoolAllocator::Chunk::State::kActive);
}

TEST_F(TestDmaPoolAllocator, PickChunkCreating) {
  auto *c = pool_->createPlaceholderChunk();
  EXPECT_EQ(pool_->pickChunk(4 * 4096), c);
}

// ============================================================================
// tryAdmit / undoReservation (white-box)
// ============================================================================

TEST_F(TestDmaPoolAllocator, TryAdmitSuccess) {
  ACTIVE_CHUNK();
  DmaPoolAllocator::Reservation rsv;
  EXPECT_TRUE(pool_->tryAdmit(uniform(2 * 4096, 3), rsv));
  EXPECT_EQ(pool_->allocBytes_, (uint64_t)3 * 2 * 4096);
  // Clean up: tryAdmit charges allocBytes_ but no real alloc() will free it.
  for (auto &[c, offset, sz] : rsv.placements) pool_->releaseExtent(c, offset, sz);
  pool_->allocBytes_ = 0;
}

TEST_F(TestDmaPoolAllocator, TryAdmitQuotaExceeded) {
  ACTIVE_CHUNK();
  uint64_t cap = pool_->admitCapBytes();
  pool_->allocBytes_ = cap - 5 * 4096 + 1;
  DmaPoolAllocator::Reservation rsv;
  EXPECT_FALSE(pool_->tryAdmit(uniform(2 * 4096, 3), rsv));
  EXPECT_EQ(pool_->allocBytes_, cap - 5 * 4096 + 1);
  pool_->allocBytes_ = 0;
}

TEST_F(TestDmaPoolAllocator, TryAdmitCapExceeded) {
  while (mappedBytes() + pool_->config_.chunk_bytes() <= (uint64_t)pool_->config_.cap_bytes()) {
    pool_->createPlaceholderChunk();
  }
  DmaPoolAllocator::Reservation rsv;
  // 100 blocks of 8*4096 bytes = 3276800 bytes > 8 chunks × 128KB = 1048576 bytes, no new chunk allowed
  EXPECT_FALSE(pool_->tryAdmit(uniform(8 * 4096, 100), rsv));
}

TEST_F(TestDmaPoolAllocator, TryAdmitUndoReservation) {
  // Fill all chunks so pickChunk finds nothing and can't create a new chunk (cap
  // exceeded), triggering undoReservation. Simply creating CREATING chunks isn't
  // enough — pickChunk also scans kCreating.
  while (mappedBytes() + config_->chunk_bytes() <= (uint64_t)config_->cap_bytes()) {
    auto *c = pool_->createPlaceholderChunk();
    c->state = DmaPoolAllocator::Chunk::State::kActive;
    for (uint32_t j = 0; j < chunkSize() / (2 * 4096); ++j) (void)c->alloc(2 * 4096);
  }
  DmaPoolAllocator::Reservation rsv;
  EXPECT_FALSE(pool_->tryAdmit(uniform(2 * 4096, 1), rsv));
  EXPECT_TRUE(rsv.placements.empty());
}

TEST_F(TestDmaPoolAllocator, UndoReservationClearsLive) {
  // c is the only chunk with free space; all others are full so pickChunk can't
  // find anything after c is exhausted, triggering undoReservation.
  auto *c = pool_->createPlaceholderChunk();
  c->state = DmaPoolAllocator::Chunk::State::kActive;
  while (mappedBytes() + config_->chunk_bytes() <= (uint64_t)config_->cap_bytes()) {
    auto *full = pool_->createPlaceholderChunk();
    full->state = DmaPoolAllocator::Chunk::State::kActive;
    for (uint32_t j = 0; j < chunkSize() / (2 * 4096); ++j) (void)full->alloc(2 * 4096);
  }

  DmaPoolAllocator::Reservation rsv;
  uint32_t n = chunkSize() / (2 * 4096) + 1;  // needs more than c can hold
  EXPECT_FALSE(pool_->tryAdmit(uniform(2 * 4096, n), rsv));
  EXPECT_TRUE(rsv.placements.empty());
  EXPECT_TRUE(rsv.spawned.empty());

  // Regression: undo must release all placements and fully restore the free index
  EXPECT_EQ(c->freeBytes, chunkSize());
  EXPECT_EQ(c->freeByOffset.size(), 1);
  EXPECT_EQ(c->freeByOffset[0], chunkSize());
  EXPECT_EQ(c->largestRun, chunkSize());
  EXPECT_EQ(c->state, DmaPoolAllocator::Chunk::State::kEmpty);
  EXPECT_EQ(pool_->allocBytes_, 0);
}

// ============================================================================
// free (white-box)
// ============================================================================

TEST_F(TestDmaPoolAllocator, FreeBasic) {
  auto *c = pool_->createPlaceholderChunk();
  c->state = DmaPoolAllocator::Chunk::State::kActive;
  uint32_t total = c->freeBytes;
  auto [off, _] = c->alloc(4 * 4096);

  DmaBlock b;
  b.addr = nullptr;
  b.bytes = 4 * 4096;
  b.chunkId = c->id;
  b.byteOff = off;
  // allocBytes_ was not charged (we bypassed tryAdmit), fix up before free().
  pool_->allocBytes_ = 4 * 4096;
  pool_->freeBlocks({&b, 1});

  EXPECT_EQ(c->freeBytes, total);
}

TEST_F(TestDmaPoolAllocator, FreeDoubleDetected) {
  auto *c = pool_->createPlaceholderChunk();
  c->state = DmaPoolAllocator::Chunk::State::kActive;
  uint32_t total = c->freeBytes;
  auto [off, _] = c->alloc(4 * 4096);

  DmaBlock b;
  b.addr = nullptr;
  b.bytes = 4 * 4096;
  b.chunkId = c->id;
  b.byteOff = off;
  pool_->allocBytes_ = 4 * 4096;
  pool_->freeBlocks({&b, 1});
  EXPECT_EQ(c->freeBytes, total);

  // Double free: must not crash, state unchanged
  pool_->freeBlocks({&b, 1});
  EXPECT_EQ(c->freeBytes, total);
}

TEST_F(TestDmaPoolAllocator, FreeUnknownChunkDetected) {
  DmaBlock b;
  b.chunkId = 999;
  // Must not crash
  pool_->freeBlocks({&b, 1});
}

TEST_F(TestDmaPoolAllocator, FreeEmptiesChunk) {
  auto *c = pool_->createPlaceholderChunk();
  c->state = DmaPoolAllocator::Chunk::State::kActive;
  auto [o1, _1] = c->alloc(4 * 4096);
  auto [o2, _2] = c->alloc(4 * 4096);

  DmaBlock b1{};
  b1.chunkId = c->id;
  b1.byteOff = o1;
  b1.bytes = 4 * 4096;
  pool_->allocBytes_ = 8 * 4096;
  pool_->freeBlocks({&b1, 1});
  EXPECT_EQ(c->state, DmaPoolAllocator::Chunk::State::kActive);

  DmaBlock b2{};
  b2.chunkId = c->id;
  b2.byteOff = o2;
  b2.bytes = 4 * 4096;
  pool_->freeBlocks({&b2, 1});
  EXPECT_EQ(c->state, DmaPoolAllocator::Chunk::State::kEmpty);
}

// ============================================================================
// drain (white-box)
// ============================================================================

TEST_F(TestDmaPoolAllocator, DrainGrantsMultiple) {
  ACTIVE_CHUNK();

  DmaPoolAllocator::Waiter w1(uniform(2 * 4096, 2));
  pool_->waitQ_.push_back(w1);

  DmaPoolAllocator::Waiter w2(uniform(1 * 4096, 3));
  pool_->waitQ_.push_back(w2);

  pool_->drain();
  EXPECT_TRUE(w1.granted);
  EXPECT_TRUE(w2.granted);

  // drain() carved extents via tryAdmit, release them before teardown.
  for (auto &[c, off, sz] : w1.rsv.placements) pool_->releaseExtent(c, off, sz);
  for (auto &[c, off, sz] : w2.rsv.placements) pool_->releaseExtent(c, off, sz);
  pool_->allocBytes_ = 0;
}

TEST_F(TestDmaPoolAllocator, DrainStopsAtHead) {
  // Fill capacity: 8 chunks × 128KB = 1MB total
  while (mappedBytes() + pool_->config_.chunk_bytes() <= (uint64_t)pool_->config_.cap_bytes()) {
    pool_->createPlaceholderChunk();
  }
  // Simulate the pool already heavily reserved so the head is admissible in
  // principle (within cap and packing bound) but cannot be granted right now.
  // A head that exceeds cap outright would instead trip drain's "impossible
  // head" escape hatch (allocBytes_ == 0), not demonstrate FIFO blocking.
  pool_->allocBytes_ = 768 * 1024;

  DmaPoolAllocator::Waiter w1(uniform(4 * 4096, 20));  // 320KB: 768KB + 320KB > 1MB quota
  pool_->waitQ_.push_back(w1);

  DmaPoolAllocator::Waiter w2(uniform(2 * 4096, 1));  // 8KB: would fit, but head blocks it
  pool_->waitQ_.push_back(w2);

  pool_->drain();
  EXPECT_FALSE(w1.granted);
  EXPECT_FALSE(w2.granted);  // strict FIFO: head blocks everything

  // Clean up: remove remaining waiters and the simulated reservation.
  while (!pool_->waitQ_.empty()) pool_->waitQ_.pop_front();
  pool_->allocBytes_ = 0;
}

// ============================================================================
// rollbackAll (white-box)
// ============================================================================

TEST_F(TestDmaPoolAllocator, RollbackAllReleasesResources) {
  auto *c = pool_->createPlaceholderChunk();
  c->state = DmaPoolAllocator::Chunk::State::kActive;
  uint32_t total = c->freeBytes;

  DmaPoolAllocator::Reservation rsv;
  pool_->tryAdmit(uniform(2 * 4096, 3), rsv);
  EXPECT_EQ(pool_->allocBytes_, (uint64_t)3 * 2 * 4096);

  pool_->rollbackAll(rsv);
  EXPECT_EQ(pool_->allocBytes_, 0);
  EXPECT_EQ(c->freeBytes, total);
}

TEST_F(TestDmaPoolAllocator, RollbackAllSpawnedChunkFailed) {
  auto *c = pool_->createPlaceholderChunk();
  c->state = DmaPoolAllocator::Chunk::State::kActive;
  uint32_t cFreeBefore = c->freeBytes;

  DmaPoolAllocator::Reservation rsv;

  auto [coff, _1] = c->alloc(4 * 4096);
  rsv.placements.push_back({c, coff, uint32_t(4 * 4096)});
  auto *sp = pool_->createPlaceholderChunk();
  uint32_t spId = sp->id;
  rsv.spawned.push_back(sp);
  auto [off, _2] = sp->alloc(4 * 4096);
  rsv.placements.push_back({sp, off, uint32_t(4 * 4096)});
  pool_->allocBytes_ += 8 * 4096;
  sp->state = DmaPoolAllocator::Chunk::State::kFailed;  // owner marks before rollback

  pool_->rollbackAll(rsv);
  EXPECT_EQ(pool_->allocBytes_, 0);
  EXPECT_EQ(c->freeBytes, cFreeBefore);  // returned our extent, back to original
  // sp (kFailed) is erased; c is now kEmpty, still occupies one chunk
  EXPECT_EQ(mappedBytes(), config_->chunk_bytes());
  {
    std::lock_guard<std::mutex> lk(pool_->mu_);
    EXPECT_EQ(pool_->chunks_.count(spId), 0);
    EXPECT_EQ(pool_->chunks_.count(c->id), 1);
    EXPECT_EQ(c->state, DmaPoolAllocator::Chunk::State::kEmpty);
  }
  // Clean up the kEmpty chunk so stop() doesn't DFATAL on allocBytes_ (already 0).
  // The EMPTY chunk is harmless but we erase it to keep the fixture clean.
  pool_->chunks_.erase(c->id);
}

TEST_F(TestDmaPoolAllocator, RollbackAllSpawnedChunkInUse) {
  auto *sp = pool_->createPlaceholderChunk();

  auto [otherOff, _1] = sp->alloc(3 * 4096);  // another request's placement

  DmaPoolAllocator::Reservation rsv;

  rsv.spawned.push_back(sp);
  auto [off, _2] = sp->alloc(4 * 4096);
  rsv.placements.push_back({sp, off, uint32_t(4 * 4096)});
  pool_->allocBytes_ = 7 * 4096;  // 4 ours + 3 theirs
  sp->state = DmaPoolAllocator::Chunk::State::kFailed;

  pool_->rollbackAll(rsv);
  EXPECT_EQ(pool_->allocBytes_, 3 * 4096);
  // Chunk in use by another reserver: stays alive, marked failed, baton posted
  {
    std::lock_guard<std::mutex> lk(pool_->mu_);
    EXPECT_EQ(pool_->chunks_.count(sp->id), 1);
  }
  EXPECT_EQ(sp->state, DmaPoolAllocator::Chunk::State::kFailed);
  EXPECT_TRUE(sp->materializeBaton.ready());
  EXPECT_EQ(mappedBytes(), (uint64_t)pool_->config_.chunk_bytes());  // not refunded yet
  EXPECT_EQ(sp->freeBytes, chunkSize() - 3 * 4096);                  // the other request's extent still held
  // Clean up: release the "other" extent so stop() doesn't DFATAL on allocBytes_.
  pool_->releaseExtent(sp, otherOff, 3 * 4096);
  pool_->allocBytes_ = 0;
}

TEST_F(TestDmaPoolAllocator, RollbackMarksSpawnedFailedAndWakes) {
  auto *sp = pool_->createPlaceholderChunk();  // kCreating
  auto [otherOff, _1] = sp->alloc(3 * 4096);

  DmaPoolAllocator::Reservation rsv;

  rsv.spawned.push_back(sp);
  auto [off, _2] = sp->alloc(4 * 4096);
  rsv.placements.push_back({sp, off, uint32_t(4 * 4096)});
  pool_->allocBytes_ = 7 * 4096;

  pool_->rollbackAll(rsv);
  EXPECT_EQ(sp->state, DmaPoolAllocator::Chunk::State::kFailed);
  EXPECT_TRUE(sp->materializeBaton.ready());
  EXPECT_EQ(sp->freeBytes, chunkSize() - 3 * 4096);
  EXPECT_EQ(pool_->allocBytes_, 3 * 4096);
  pool_->releaseExtent(sp, otherOff, 3 * 4096);
  pool_->allocBytes_ = 0;
}

TEST_F(TestDmaPoolAllocator, RollbackLastReserverErasesFailedChunk) {
  auto *sp = pool_->createPlaceholderChunk();
  uint32_t spId = sp->id;
  auto [otherOff, _1] = sp->alloc(3 * 4096);

  DmaPoolAllocator::Reservation ownerRsv;

  ownerRsv.spawned.push_back(sp);
  auto [off2, _2] = sp->alloc(4 * 4096);
  ownerRsv.placements.push_back({sp, off2, uint32_t(4 * 4096)});
  pool_->allocBytes_ = 7 * 4096;
  sp->state = DmaPoolAllocator::Chunk::State::kFailed;
  pool_->rollbackAll(ownerRsv);
  {
    std::lock_guard<std::mutex> lk(pool_->mu_);
    ASSERT_EQ(pool_->chunks_.count(spId), 1);  // reserver's extent still out
  }

  DmaPoolAllocator::Reservation reserverRsv;

  reserverRsv.placements.push_back({sp, otherOff, uint32_t(3 * 4096)});
  pool_->rollbackAll(reserverRsv);
  EXPECT_EQ(pool_->allocBytes_, 0);
  EXPECT_EQ(mappedBytes(), 0);
  {
    std::lock_guard<std::mutex> lk(pool_->mu_);
    EXPECT_EQ(pool_->chunks_.count(spId), 0);
  }
}

// ============================================================================
// stats / failure injection
// ============================================================================

TEST_F(TestDmaPoolAllocator, StatsSnapshot) {
  ACTIVE_CHUNK();
  EMPTY_CHUNK();
  ACTIVE_CHUNK();

  auto s = pool_->stats();
  EXPECT_EQ(s.activeChunks, 2);
  EXPECT_EQ(s.emptyChunks, 1);
  EXPECT_EQ(s.creatingChunks, 0);
}

TEST_F(TestDmaPoolAllocator, AllocRegFailureRollback) {
#ifndef NDEBUG
  bool old = net::RDMABuf::injectFailure;
  net::RDMABuf::injectFailure = true;
  SCOPE_EXIT { net::RDMABuf::injectFailure = old; };

  auto result = folly::coro::blockingWait(pool_->alloc(uniform(4096, 2), std::nullopt));
  EXPECT_FALSE(result.hasValue());
  EXPECT_EQ(pool_->allocBytes_, 0);
  EXPECT_EQ(mappedBytes(), 0);
#else
  GTEST_SKIP() << "RDMABuf::injectFailure only in debug builds";
#endif
}

// Regression: with min_extent_bytes > 0, absorption makes the actual allocated
// bytes larger than requested. rollbackAll must unwind using the actual (not
// requested) sizes so allocBytes_ doesn't leak the absorbed slack.
TEST_F(TestDmaPoolAllocator, AllocRegFailureRollbackWithAbsorption) {
#ifndef NDEBUG
  config_->set_min_extent_bytes(4_KB);
  pool_ = std::make_unique<DmaPoolAllocator>(*config_);

  bool old = net::RDMABuf::injectFailure;
  net::RDMABuf::injectFailure = true;
  SCOPE_EXIT { net::RDMABuf::injectFailure = old; };

  // Allocate one block that leaves a remainder < min_extent_bytes.
  // chunkBytes = 128KB, choose bytes = 126KB → remainder 2KB < 4KB → absorbed.
  // Without the fix, rollbackAll would subtract only 126KB (reservedBytes)
  // while tryAdmit charged 128KB (actual), leaking 2KB in allocBytes_.
  uint32_t nearChunkBytes = chunkSize() - 2_KB;
  auto result = folly::coro::blockingWait(pool_->alloc({&nearChunkBytes, 1}, std::nullopt));
  EXPECT_FALSE(result.hasValue());
  EXPECT_EQ(pool_->allocBytes_, 0);
  EXPECT_EQ(mappedBytes(), 0);
#else
  GTEST_SKIP() << "RDMABuf::injectFailure only in debug builds";
#endif
}

// ============================================================================
// Public API: success paths

// ============================================================================

TEST_F(TestDmaPoolAllocator, DecayUnmapsAfterTimeout) {
  config_->set_resident_empty_chunks(1u);
  config_->set_decay_time(100_ms);

  uint32_t ids[3];
  for (int i = 0; i < 3; ++i) {
    auto *c = pool_->createPlaceholderChunk();
    ASSERT_OK(c->materialize());
    c->state = DmaPoolAllocator::Chunk::State::kEmpty;
    ids[i] = c->id;
    auto now = SteadyClock::now();
    c->emptySince = now - std::chrono::seconds(10 - 4 * i);  // staggered: oldest first
  }

  // Decay reclaims at most one chunk per tick (anti-thrash); tick until the
  // empties settle to resident_empty_chunks (1).
  for (int i = 0; i < 3; ++i) pool_->tick();

  auto s = pool_->stats();
  EXPECT_EQ(s.emptyChunks, 1);
  EXPECT_EQ(s.mappedBytes, (uint64_t)config_->chunk_bytes());
  {
    std::lock_guard<std::mutex> lk(pool_->mu_);
    EXPECT_EQ(pool_->chunks_.size(), 1);
    EXPECT_EQ(pool_->chunks_.count(ids[2]), 1);
  }
}

TEST_F(TestDmaPoolAllocator, KeepEmptyRetained) {
  config_->set_resident_empty_chunks(2u);
  config_->set_decay_time(0_ms);

  for (int i = 0; i < 2; ++i) {
    auto *c = pool_->createPlaceholderChunk();
    c->state = DmaPoolAllocator::Chunk::State::kEmpty;
    c->emptySince = SteadyClock::now() - std::chrono::seconds(100);
  }

  pool_->tick();
  auto s = pool_->stats();
  EXPECT_EQ(s.emptyChunks, 2);
  EXPECT_EQ(s.mappedBytes, 2 * (uint64_t)config_->chunk_bytes());
}

// ============================================================================
// Dynamic cap_bytes (tick-latched geometry)
// ============================================================================

// Growing cap_bytes lets tick() admit a waiter that was blocked purely on quota.
TEST_F(TestDmaPoolAllocator, GeometryGrowDrainsBlockedWaiter) {
  ACTIVE_CHUNK();                  // placement room (128KB free)
  pool_->allocBytes_ = capSize();  // saturate quota at the current 1MB cap

  DmaPoolAllocator::Waiter w(uniform(4 * 4096, 1));  // 16KB — admissible once quota frees up
  pool_->waitQ_.push_back(w);

  pool_->tick();  // geometry unchanged → no drain
  EXPECT_FALSE(w.granted);

  config_->set_cap_bytes(2_MB);  // grow
  pool_->tick();                 // latches new cap → drains the now-admissible waiter
  EXPECT_TRUE(w.granted);
  EXPECT_TRUE(pool_->waitQ_.empty());

  for (auto &[c, off, sz] : w.rsv.placements) pool_->releaseExtent(c, off, sz);
  pool_->allocBytes_ = 0;
}

// ============================================================================
// Invariants and stress
// ============================================================================

TEST_F(TestDmaPoolAllocator, RandomizedInvariants) {
  std::mt19937 rng(42);
  std::vector<DmaAllocResult> outstanding;
  uint64_t outBytes = 0;
  constexpr uint64_t kStressLimit = 800 * 1024;  // 800KB limit for randomized test

  auto bytesOf = [](const DmaAllocResult &res) {
    uint64_t total = 0;
    for (auto &b : res.freeHandle) total += b.bytes;
    return total;
  };

  auto checkInvariants = [&] {
    std::lock_guard<std::mutex> lk(pool_->mu_);
    uint64_t totalLive = 0;
    for (auto &[id, c] : pool_->chunks_) {
      uint32_t cs = chunkSize();
      ASSERT_EQ(c->freeByOffset.size(), c->freeBySize.size());
      uint64_t freeSum = 0;
      uint32_t maxLen = 0;
      bool first = true;
      uint32_t prevEnd = 0;
      for (auto &[off, len] : c->freeByOffset) {
        ASSERT_GT(len, 0u);
        ASSERT_LE(off + len, cs);
        if (!first) ASSERT_GT(off, prevEnd) << "adjacent free extents not merged";
        first = false;
        prevEnd = off + len;
        ASSERT_EQ(c->freeBySize.count({len, off}), 1u);
        freeSum += len;
        maxLen = std::max(maxLen, len);
      }
      ASSERT_EQ(freeSum, c->freeBytes);
      ASSERT_EQ(maxLen, c->largestRun);
      totalLive += cs - freeSum;  // live extents are the complement of the free index
    }
    ASSERT_EQ(totalLive, pool_->allocBytes_);
  };

  for (int iter = 0; iter < 300; ++iter) {
    uint32_t n = 1 + rng() % 4;
    uint32_t maxPerBlock = config_->chunk_bytes() / n;
    if (maxPerBlock == 0) maxPerBlock = 1;
    uint32_t allocBytes = 1 + rng() % maxPerBlock;
    bool doAlloc = outstanding.empty() || (outBytes + (uint64_t)allocBytes * n <= kStressLimit && rng() % 2 == 0);
    if (doAlloc && outBytes + (uint64_t)allocBytes * n <= kStressLimit) {
      auto sizes = uniform(allocBytes, n);
      auto r = folly::coro::blockingWait(pool_->alloc(sizes, Duration(std::chrono::milliseconds(50))));
      if (r) {
        outBytes += bytesOf(*r);
        outstanding.push_back(std::move(*r));
      }
    } else if (!outstanding.empty()) {
      size_t i = rng() % outstanding.size();
      outBytes -= bytesOf(outstanding[i]);
      pool_->free(outstanding[i]);
      outstanding.erase(outstanding.begin() + i);
    }
    checkInvariants();
    if (::testing::Test::HasFatalFailure()) return;
  }

  for (auto &bs : outstanding) pool_->free(bs);
  checkInvariants();
  EXPECT_EQ(pool_->stats().allocBytes, 0);
}

// ============================================================================

TEST_F(TestDmaPoolAllocator, FuzzTest) {
  const bool useDuration = StressConfig::useDuration();
  const auto durationDeadline = useDuration ? StressConfig::deadline() : SteadyClock::time_point::max();
  int64_t kIterations = 0;
  if (!useDuration) kIterations = StressConfig::fuzzIterations();
  std::mt19937 rng(StressConfig::seed());

  std::vector<DmaAllocResult> outstanding;
  uint64_t outBytes = 0;
  uint32_t tickCount = 0;
  uint32_t configUpdateCount = 0;

  auto bytesOf = [](const DmaAllocResult &res) {
    uint64_t total = 0;
    for (auto &b : res.freeHandle) total += b.bytes;
    return total;
  };

  auto checkInvariants = [&]() {
    std::lock_guard<std::mutex> lk(pool_->mu_);
    uint64_t totalLive = 0;
    for (auto &[id, c] : pool_->chunks_) {
      uint32_t cs = chunkSize();
      ASSERT_EQ(c->freeByOffset.size(), c->freeBySize.size())
          << "freeByOffset/freeBySize size mismatch in chunk " << id;
      uint64_t freeSum = 0;
      uint32_t maxLen = 0;
      uint32_t prevEnd = 0;
      bool first = true;
      for (auto &[off, len] : c->freeByOffset) {
        ASSERT_GT(len, 0u);
        ASSERT_LE(off + len, cs);
        if (!first) {
          ASSERT_GT(off, prevEnd) << "adjacent free extents not merged in chunk " << id << " at offset " << off
                                  << " (prev end " << prevEnd << ")";
        }
        first = false;
        prevEnd = off + len;
        ASSERT_EQ(c->freeBySize.count({len, off}), 1u)
            << "freeBySize missing entry for chunk " << id << " offset " << off << " len " << len;
        freeSum += len;
        maxLen = std::max(maxLen, len);
      }
      ASSERT_EQ(freeSum, c->freeBytes) << "freeBytes mismatch in chunk " << id;
      ASSERT_EQ(maxLen, c->largestRun) << "largestRun mismatch in chunk " << id;
      totalLive += cs - freeSum;  // live extents are the complement of the free index
    }
    ASSERT_EQ(totalLive, pool_->allocBytes_) << "allocBytes_ " << pool_->allocBytes_ << " != total live " << totalLive;
  };

  for (int64_t iter = 0; (useDuration ? SteadyClock::now() < durationDeadline : iter < kIterations); ++iter) {
    int action = rng() % 100;

    if (action < 42 && outBytes < 750 * 1024) {
      // Alloc — 42% weight. Biased size distribution to create fragmentation.
      uint32_t sz;
      int szRoll = rng() % 100;
      if (szRoll < 25) {
        sz = 4096;  // 25% small
      } else if (szRoll < 55) {
        sz = 4096 * (2 + rng() % 6);  // 30% medium (8K~28K)
      } else if (szRoll < 82) {
        sz = 4096 * (8 + rng() % 8);  // 27% large (32K~60K)
      } else if (szRoll < 96) {
        sz = 4096 * (16 + rng() % 8);  // 14% x-large (64K~92K)
      } else {
        sz = 4096 * (24 + rng() % 8);  // 4% near-chunk (96K~124K)
      }
      if (sz > chunkSize()) sz = chunkSize();

      // Limit n so packing bound, quota, and chunk size are not trivially violated
      uint64_t quota = config_->cap_bytes();
      uint32_t maxByChunk = chunkSize() / sz;
      uint32_t maxByQuota = outBytes >= quota ? 0 : (quota - outBytes) / sz;
      uint32_t maxByPack = (chunkSize() / sz) * (quota / chunkSize());
      uint32_t nMax = std::min<uint32_t>(8, std::min({maxByChunk, maxByQuota, maxByPack}));
      if (nMax == 0) continue;
      uint32_t n = 1 + rng() % std::min<uint32_t>(4, nMax);

      // Short timeout: if blocked, fail fast and keep iterating
      auto timeout = Duration(std::chrono::milliseconds(10 + rng() % 100));
      auto sizes = uniform(sz, n);
      auto r = folly::coro::blockingWait(pool_->alloc(sizes, timeout));
      if (r) {
        uint64_t tb = bytesOf(*r);
        outBytes += tb;
        outstanding.push_back(std::move(*r));
      }
    } else if (action < 72 && !outstanding.empty()) {
      // Free one — 30% weight
      size_t idx = rng() % outstanding.size();
      outBytes -= bytesOf(outstanding[idx]);
      pool_->free(outstanding[idx]);
      outstanding.erase(outstanding.begin() + idx);
    } else if (action < 77 && !outstanding.empty()) {
      // Free all — 5% weight. Tests drain() with a large batch.
      for (auto &a : outstanding) pool_->free(a);
      outBytes = 0;
      outstanding.clear();
    } else if (action < 86) {
      // Tick — 9% weight. Exercises decay.
      pool_->tick();
      ++tickCount;
    } else if (action < 91) {
      // Config update — 5% weight. Only hot-updatable knobs (decay/resident);
      // admission geometry (cap/headroom/chunk) is static by design.
      if (rng() % 2 == 0) {
        config_->set_decay_time(Duration{std::chrono::milliseconds(1000 + rng() % 30000)});
      } else {
        config_->set_resident_empty_chunks(rng() % 4);
      }
      ++configUpdateCount;
    }
    // else: nop (~9% weight) — just check invariants

    checkInvariants();
    if (::testing::Test::HasFatalFailure()) return;
  }

  // Clean up
  for (auto &a : outstanding) pool_->free(a);
  outstanding.clear();
  outBytes = 0;

  checkInvariants();
  auto s = pool_->stats();
  EXPECT_EQ(s.allocBytes, 0);
  EXPECT_EQ(s.waiters, 0);
  EXPECT_GT(tickCount, 0) << "fuzz test should exercise tick()";
  EXPECT_GT(configUpdateCount, 0) << "fuzz test should exercise config updates";
}

// ============================================================================
// Concurrent fuzz test: pre-generate a deterministic action sequence, then
// dispatch it across multiple coroutines. The same seed always produces the
// same actions, but the concurrent interleaving varies each run.
// ============================================================================

TEST_F(TestDmaPoolAllocator, ConcurrentFuzzTest) {
  const bool useDuration = StressConfig::useDuration();
  const auto durationDeadline = useDuration ? StressConfig::deadline() : SteadyClock::time_point::max();
  const int64_t kNumActions = useDuration ? INT64_MAX : StressConfig::concurrentFuzzActions();
  const int kNumThreads = StressConfig::concurrentFuzzThreads();
  folly::CPUThreadPoolExecutor exec(kNumThreads);

  // Shared state between worker coroutines
  std::mutex outMutex;
  std::vector<DmaAllocResult> outstanding;

  std::atomic<int> allocOk{0};
  std::atomic<int> allocFail{0};
  std::atomic<int> freeOneCount{0};
  std::atomic<int> freeAllCount{0};
  std::atomic<int> tickCount{0};
  std::atomic<int> configCount{0};
  std::atomic<size_t> actionCount{0};
  std::atomic<bool> invariantOk{true};

  auto worker = [&](uint32_t workerSeed) -> CoTask<void> {
    std::mt19937 localRng(workerSeed);

    while (true) {
      size_t idx = actionCount.fetch_add(1, std::memory_order_relaxed);
      if (!useDuration && idx >= (size_t)kNumActions) break;
      if (useDuration && (idx & 63) == 0 && SteadyClock::now() >= durationDeadline) break;

      // Generate action on the fly with the same distribution as the pre-gen path.
      int roll = localRng() % 100;
      if (roll < 38) {
        // ALLOC — 38%. Biased size distribution for fragmentation stress.
        uint32_t sz;
        int szRoll = localRng() % 100;
        if (szRoll < 25) {
          sz = 4096;
        } else if (szRoll < 55) {
          sz = 4096 * (2 + localRng() % 6);
        } else if (szRoll < 82) {
          sz = 4096 * (8 + localRng() % 8);
        } else if (szRoll < 96) {
          sz = 4096 * (16 + localRng() % 8);
        } else {
          sz = 4096 * (24 + localRng() % 8);
        }
        if (sz > chunkSize()) sz = chunkSize();
        uint32_t maxN = chunkSize() / sz;
        if (maxN == 0) maxN = 1;
        uint32_t n = 1 + localRng() % std::min(4u, maxN);
        uint32_t timeoutMs = localRng() % 5 == 0 ? 400 + localRng() % 800 : 10 + localRng() % 100;
        auto sizes = uniform(sz, n);
        auto r = co_await pool_->alloc(sizes, Duration(std::chrono::milliseconds(timeoutMs)));
        if (r) {
          allocOk.fetch_add(1);
          for (auto &b : r->freeHandle) memset(b.addr, 0x7E, b.bytes);
          std::lock_guard lk(outMutex);
          outstanding.push_back(std::move(*r));
        } else {
          allocFail.fetch_add(1);
        }
      } else if (roll < 68) {
        // FREE_ONE — 30%
        DmaAllocResult batch;
        {
          std::lock_guard lk(outMutex);
          if (!outstanding.empty()) {
            size_t pick = localRng() % outstanding.size();
            batch = std::move(outstanding[pick]);
            outstanding.erase(outstanding.begin() + pick);
          }
        }
        if (!batch.freeHandle.empty()) {
          pool_->free(batch);
          freeOneCount.fetch_add(1);
        }
      } else if (roll < 73) {
        // FREE_ALL — 5%
        std::vector<DmaAllocResult> all;
        {
          std::lock_guard lk(outMutex);
          all.swap(outstanding);
        }
        for (auto &b : all) pool_->free(b);
        freeAllCount.fetch_add(1);
      } else if (roll < 83) {
        // TICK — 10%
        pool_->tick();
        tickCount.fetch_add(1);
      } else if (roll < 90) {
        // CONFIG_UPDATE — 7%. Only hot-updatable knobs (decay/resident).
        if (localRng() % 2 == 0) {
          config_->set_decay_time(Duration{std::chrono::milliseconds(1000 + localRng() % 30000)});
        } else {
          config_->set_resident_empty_chunks(localRng() % 4);
        }
        configCount.fetch_add(1);
      }
      // else: NOP (~10%) — injected idle gap, increases scheduling entropy

      if (idx % 3 == 0) co_await folly::coro::co_reschedule_on_current_executor;

      // Periodic invariant check
      if (idx % 200 == 0 && invariantOk.load(std::memory_order_relaxed)) {
        std::lock_guard<std::mutex> lk(pool_->mu_);
        uint64_t totalLive = 0;
        for (auto &[id, c] : pool_->chunks_) {
          uint64_t freeSum = 0;
          for (auto &[off, len] : c->freeByOffset) freeSum += len;
          if (freeSum != c->freeBytes) invariantOk.store(false, std::memory_order_relaxed);
          totalLive += chunkSize() - freeSum;
        }
        if (totalLive != pool_->allocBytes_) invariantOk.store(false, std::memory_order_relaxed);
      }
    }
  };

  std::vector<CoTask<void>> tasks;
  for (int t = 0; t < kNumThreads; ++t) tasks.push_back(worker(8000 + t));

  folly::coro::blockingWait(folly::coro::collectAllRange(std::move(tasks)).scheduleOn(&exec));

  ASSERT_TRUE(invariantOk.load()) << "periodic invariant check failed during concurrent fuzz";

  // Free whatever remains
  {
    std::lock_guard lk(outMutex);
    for (auto &a : outstanding) pool_->free(a);
    outstanding.clear();
  }

  // Full invariant check
  {
    std::lock_guard<std::mutex> lk(pool_->mu_);
    uint64_t totalLive = 0;
    for (auto &[id, c] : pool_->chunks_) {
      uint32_t cs = chunkSize();
      ASSERT_EQ(c->freeByOffset.size(), c->freeBySize.size());
      uint64_t freeSum = 0;
      uint32_t maxLen = 0;
      uint32_t prevEnd = 0;
      bool first = true;
      for (auto &[off, len] : c->freeByOffset) {
        ASSERT_GT(len, 0u);
        ASSERT_LE(off + len, cs);
        if (!first) ASSERT_GT(off, prevEnd);
        first = false;
        prevEnd = off + len;
        ASSERT_EQ(c->freeBySize.count({len, off}), 1u);
        freeSum += len;
        maxLen = std::max(maxLen, len);
      }
      ASSERT_EQ(freeSum, c->freeBytes);
      ASSERT_EQ(maxLen, c->largestRun);
      totalLive += cs - freeSum;  // live extents are the complement of the free index
    }
    ASSERT_EQ(totalLive, pool_->allocBytes_);
  }

  auto s = pool_->stats();
  EXPECT_EQ(s.allocBytes, 0);
  EXPECT_EQ(s.waiters, 0);

  // Verify that all action types were actually exercised
  EXPECT_GT(allocOk.load() + allocFail.load(), 0);
  EXPECT_GT(freeOneCount.load() + freeAllCount.load(), 0);
  EXPECT_GT(tickCount.load(), 0);
  EXPECT_GT(configCount.load(), 0);
}

// ============================================================================
// Black-box test fixture — only uses public API (alloc / free / stats).
// ============================================================================
class TestDmaPoolAllocatorApi : public ::testing::Test {
 protected:
  static void SetUpTestSuite() { DmaPoolAllocator::setTestMode(true); }

  void SetUp() override {
    config_ = std::make_unique<DmaPoolAllocatorConfig>();
    config_->set_chunk_bytes(128_KB);
    config_->set_cap_bytes(1_MB);
    config_->set_frag_headroom_pct(0u);
    config_->set_resident_empty_chunks(0u);
    config_->set_coalesce_bytes(16_KB);
    config_->set_min_extent_bytes(4_KB);
    pool_ = std::make_unique<DmaPoolAllocator>(*config_);
  }

  template <typename F>
  static bool waitUntil(F &&pred, std::chrono::milliseconds limit = std::chrono::seconds(5)) {
    auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
      if (pred()) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return pred();
  }

  uint32_t chunkSize() const { return (uint32_t)config_->chunk_bytes(); }
  uint64_t capSize() const { return (uint64_t)config_->cap_bytes(); }
  uint64_t mappedBytes() const { return pool_->stats().mappedBytes; }

  std::unique_ptr<DmaPoolAllocatorConfig> config_;
  std::unique_ptr<DmaPoolAllocator> pool_;
};

// ============================================================================

TEST_F(TestDmaPoolAllocatorApi, BasicAllocFree) {
  auto r = folly::coro::blockingWait(pool_->alloc(uniform(6000, 1)));
  ASSERT_OK(r);
  auto res = std::move(*r);
  ASSERT_EQ(res.bufs.size(), 1);
  ASSERT_NE(res.bufs[0].ptr(), nullptr);
  EXPECT_EQ(res.bufs[0].size(), 6000u);
  memset(res.bufs[0].ptr(), 0xAB, res.bufs[0].size());

  auto s = pool_->stats();
  EXPECT_EQ(s.allocBytes, 6000);
  EXPECT_EQ(s.activeChunks, 1);
  EXPECT_EQ(s.mappedBytes, (uint64_t)config_->chunk_bytes());

  pool_->free(res);
  s = pool_->stats();
  EXPECT_EQ(s.allocBytes, 0);
  EXPECT_EQ(s.activeChunks, 0);
  EXPECT_EQ(s.emptyChunks, 1);
}

TEST_F(TestDmaPoolAllocatorApi, MultiBlockAllocSpansChunks) {
  // A single request's total is bounded to chunk_bytes (128KB), but it can still
  // span multiple chunks when the pool is fragmented. Pre-fill chunk A to 96KB so
  // only 32KB free there; then a 64KB request (4 × 16KB) fills A's remaining 32KB
  // and spills the other 32KB into a fresh chunk B.
  auto prep = folly::coro::blockingWait(pool_->alloc(uniform(16 * 1024, 6)));
  ASSERT_OK(prep);
  auto prepRes = std::move(*prep);

  auto r = folly::coro::blockingWait(pool_->alloc(uniform(16 * 1024, 4)));
  ASSERT_OK(r);
  auto res = std::move(*r);
  ASSERT_EQ(res.bufs.size(), 4);

  std::set<uint64_t> chunkIds;
  for (auto &b : res.freeHandle) chunkIds.insert(b.chunkId);
  for (size_t i = 0; i < res.bufs.size(); ++i) {
    ASSERT_NE(res.bufs[i].ptr(), nullptr);
    EXPECT_EQ(res.bufs[i].size(), 16u * 1024);
    memset(res.bufs[i].ptr(), 0xCD, res.bufs[i].size());
  }
  EXPECT_GE(chunkIds.size(), 2u) << "the 64KB request should span at least 2 chunks";

  auto s = pool_->stats();
  EXPECT_EQ(s.allocBytes, (uint64_t)10 * 16 * 1024);
  EXPECT_GE(s.activeChunks, 2);

  pool_->free(res);
  pool_->free(prepRes);
  s = pool_->stats();
  EXPECT_EQ(s.allocBytes, 0);
  EXPECT_EQ(s.activeChunks, 0);
}

TEST_F(TestDmaPoolAllocatorApi, DmaBlockAccessors) {
  auto r = folly::coro::blockingWait(pool_->alloc(uniform(5000, 2)));
  ASSERT_OK(r);
  auto res = std::move(*r);
  ASSERT_EQ(res.bufs.size(), 2);

  for (auto &buf : res.bufs) {
    ASSERT_NE(buf.ptr(), nullptr);
    EXPECT_EQ(buf.size(), 5000u);
    memset(buf.ptr(), 0xEF, buf.size());
  }
  pool_->free(res);
}

// Mixed per-block sizes: the result is one block per requested size, in order,
// with result[i].bytes == sizes[i]. All extents are distinct and writable.
TEST_F(TestDmaPoolAllocatorApi, HeterogeneousAlloc) {
  std::vector<uint32_t> sizes{4096, 16 * 1024, 8192, 1234, 32 * 1024};
  uint64_t expectTotal = 0;
  for (auto s : sizes) expectTotal += s;

  auto r = folly::coro::blockingWait(pool_->alloc(sizes));
  ASSERT_OK(r);
  auto res = std::move(*r);
  ASSERT_EQ(res.bufs.size(), sizes.size());

  // bufs is one-per-size; freeHandle is one-per-coalesced-group (fewer), so it
  // cannot be indexed by size. Verify correctness on the bufs the caller gets:
  // each has the right size and occupies a distinct, non-overlapping region.
  std::vector<std::pair<uintptr_t, uintptr_t>> ivals;
  for (size_t i = 0; i < sizes.size(); ++i) {
    EXPECT_EQ(res.bufs[i].size(), sizes[i]) << "block " << i << " size mismatch (order not preserved?)";
    ASSERT_NE(res.bufs[i].ptr(), nullptr);
    memset(res.bufs[i].ptr(), 0x5A, res.bufs[i].size());
    auto base = reinterpret_cast<uintptr_t>(res.bufs[i].ptr());
    ivals.emplace_back(base, base + res.bufs[i].size());
  }
  std::sort(ivals.begin(), ivals.end());
  for (size_t i = 1; i < ivals.size(); ++i) {
    EXPECT_LE(ivals[i - 1].second, ivals[i].first) << "buffers " << (i - 1) << " and " << i << " overlap";
  }
  EXPECT_EQ(pool_->stats().allocBytes, expectTotal);

  pool_->free(res);
  EXPECT_EQ(pool_->stats().allocBytes, 0);
}

// ============================================================================
// Public API: bounds and config validation

// ============================================================================

TEST_F(TestDmaPoolAllocatorApi, AllocInvalidArgs) {
  ASSERT_ERROR(folly::coro::blockingWait(pool_->alloc(uniform(0, 1))), StatusCode::kInvalidArg);
  ASSERT_ERROR(folly::coro::blockingWait(pool_->alloc(uniform(4096, 0))), StatusCode::kInvalidArg);
  // > chunk_bytes (128KB)
  ASSERT_ERROR(folly::coro::blockingWait(pool_->alloc(uniform(129 * 1024, 1))), StatusCode::kInvalidArg);
}

// A request whose total exceeds chunk_bytes is rejected with kInvalidArg.
TEST_F(TestDmaPoolAllocatorApi, AllocTotalExceedsChunkBytes) {
  ASSERT_ERROR(folly::coro::blockingWait(pool_->alloc(uniform(32 * 1024, 5))), StatusCode::kInvalidArg);
  std::vector<uint32_t> sizes{64 * 1024, 65 * 1024};
  ASSERT_ERROR(folly::coro::blockingWait(pool_->alloc(sizes)), StatusCode::kInvalidArg);
}

TEST_F(TestDmaPoolAllocatorApi, InvalidConfigRejected) {
  {
    DmaPoolAllocatorConfig cfg;
    cfg.set_chunk_bytes(32_MB);  // was "chunk not multiple of page_size"
    cfg.set_cap_bytes(32_MB);
    // cap == chunk, this is valid now (was invalid before because of page alignment)
    DmaPoolAllocator p(cfg);
    // Valid: cap == chunk is fine
  }
  {
    DmaPoolAllocatorConfig cfg;
    cfg.set_chunk_bytes(64_MB);
    cfg.set_cap_bytes(32_MB);  // cap below chunk: effective cap clamps to chunk_bytes
    DmaPoolAllocator p(cfg);
    ASSERT_OK(folly::coro::blockingWait(p.start(nullptr)));
  }
  {
    DmaPoolAllocatorConfig cfg;
    cfg.set_chunk_bytes(0);  // zero chunk_bytes is nonsensical; start() rejects it
    // (values > uint32_max are already blocked by the CONFIG_ITEM checker, so the
    // only invalid chunk_bytes that reaches start() is 0.)
    DmaPoolAllocator p(cfg);
    ASSERT_ERROR(folly::coro::blockingWait(p.start(nullptr)), StatusCode::kInvalidConfig);
  }
}

// ============================================================================
// Waiting protocol

// ============================================================================

TEST_F(TestDmaPoolAllocatorApi, TimeoutNoLeakAndRetry) {
  // Fill the pool exactly to capacity with per-chunk allocs.
  auto fill = fillChunks(*pool_, 32 * 1024, chunkSize(), capSize() / chunkSize());
  EXPECT_EQ(pool_->stats().allocBytes, capSize());

  // Queue and time out
  auto r = folly::coro::blockingWait(pool_->alloc(uniform(4096, 1), Duration(std::chrono::milliseconds(50))));
  ASSERT_ERROR(r, StorageClientCode::kTimeout);

  auto s = pool_->stats();
  EXPECT_EQ(s.waiters, 0);
  EXPECT_EQ(s.allocBytes, capSize());

  for (auto &res : fill) pool_->free(res);
  EXPECT_EQ(pool_->stats().allocBytes, 0);

  auto r2 = folly::coro::blockingWait(pool_->alloc(uniform(4096, 1), Duration(std::chrono::seconds(1))));
  ASSERT_OK(r2);
  pool_->free(*r2);
}

TEST_F(TestDmaPoolAllocatorApi, FifoNoBargingAndBatchGrant) {
  folly::CPUThreadPoolExecutor exec(2);

  // Fill pool to capacity with individual 1-block allocs
  std::vector<DmaAllocResult> batches;
  for (int i = 0; i < 32; ++i) {
    auto r = folly::coro::blockingWait(pool_->alloc(uniform(32 * 1024, 1)));
    ASSERT_OK(r);
    batches.push_back(std::move(*r));
  }
  EXPECT_EQ(pool_->stats().allocBytes, (uint64_t)32 * 32 * 1024);

  // A (large, head) then B (small) queue up. Named locals keep span alive across async start.
  auto sizesA = uniform(32 * 1024, 4);
  auto sizesB = uniform(4096, 1);
  auto futA = pool_->alloc(sizesA, Duration(std::chrono::seconds(5))).scheduleOn(&exec).start();
  ASSERT_TRUE(waitUntil([&] { return pool_->stats().waiters == 1; }));
  auto futB = pool_->alloc(sizesB, Duration(std::chrono::seconds(5))).scheduleOn(&exec).start();
  ASSERT_TRUE(waitUntil([&] { return pool_->stats().waiters == 2; }));

  // Free one 32KB batch: enough for B alone, but the head A needs 128KB.
  // Strict FIFO: B must not barge past A.
  pool_->free(batches.back());
  batches.pop_back();
  for (int i = 0; i < 10; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    ASSERT_EQ(pool_->stats().waiters, 2);
  }

  // Free the rest: a single drain grants A then B
  for (auto &b : batches) pool_->free(b);
  batches.clear();
  auto ra = std::move(futA).get();
  ASSERT_OK(ra);
  auto rb = std::move(futB).get();
  ASSERT_OK(rb);

  pool_->free(*ra);
  pool_->free(*rb);
  EXPECT_EQ(pool_->stats().allocBytes, 0);
  EXPECT_EQ(pool_->stats().waiters, 0);
}

TEST_F(TestDmaPoolAllocatorApi, StopWakesWaitersAndJoins) {
  folly::CPUThreadPoolExecutor exec(2);

  [[maybe_unused]] auto fill = fillChunks(*pool_, 32 * 1024, chunkSize(), capSize() / chunkSize());
  ASSERT_EQ(pool_->stats().allocBytes, capSize());

  // Waiter with no timeout: only stop() can release it. Named local keeps span alive.
  auto sizes = uniform(4096, 1);
  auto fut = pool_->alloc(sizes).scheduleOn(&exec).start();
  ASSERT_TRUE(waitUntil([&] { return pool_->stats().waiters == 1; }));

  folly::coro::blockingWait(pool_->stop());

  auto r = std::move(fut).get();
  ASSERT_TRUE(r.hasError());
  EXPECT_EQ(r.error().code(), StorageClientCode::kMemoryError);

  // New allocations fail fast after stop
  auto r2 = folly::coro::blockingWait(pool_->alloc(uniform(4096, 1)));
  ASSERT_ERROR(r2, StorageClientCode::kMemoryError);
}

// ============================================================================
// startAlloc / AllocHandle: synchronous fast path + pending continuation

// Cold pool: the first allocation must spawn and materialize a chunk, so the
// handle is pending and wait() completes the allocation.
TEST_F(TestDmaPoolAllocatorApi, StartAllocPendingOnColdPool) {
  auto h = pool_->startAlloc(uniform(6000, 1));
  ASSERT_OK(h);
  EXPECT_FALSE(h->ready());

  auto r = folly::coro::blockingWait(h->wait());
  ASSERT_OK(r);
  ASSERT_EQ(r->bufs.size(), 1);
  ASSERT_NE(r->bufs[0].ptr(), nullptr);
  EXPECT_EQ(r->bufs[0].size(), 6000u);
  memset(r->bufs[0].ptr(), 0xAB, r->bufs[0].size());

  pool_->free(*r);
  EXPECT_EQ(pool_->stats().allocBytes, 0);
}

// Warm pool: quota fits and the placement lands on an already-materialized
// chunk, so the allocation completes synchronously and the handle stays inert
// after take().
TEST_F(TestDmaPoolAllocatorApi, StartAllocReadyOnWarmPool) {
  auto warm = folly::coro::blockingWait(pool_->alloc(uniform(4096, 1)));
  ASSERT_OK(warm);
  pool_->free(*warm);

  DmaAllocResult res;
  {
    auto h = pool_->startAlloc(uniform(6000, 1));
    ASSERT_OK(h);
    ASSERT_TRUE(h->ready());
    res = h->take();
  }  // destroying a taken handle must not free the result

  ASSERT_EQ(res.bufs.size(), 1);
  ASSERT_NE(res.bufs[0].ptr(), nullptr);
  EXPECT_EQ(res.bufs[0].size(), 6000u);
  memset(res.bufs[0].ptr(), 0xCD, res.bufs[0].size());
  EXPECT_EQ(pool_->stats().allocBytes, 6000);

  pool_->free(res);
  EXPECT_EQ(pool_->stats().allocBytes, 0);
}

// Quota exhausted: the handle queues a waiter; a free() grants it while the
// handle is idle, and the subsequent wait() returns immediately.
TEST_F(TestDmaPoolAllocatorApi, StartAllocGrantedBeforeWait) {
  auto fill = fillChunks(*pool_, 32 * 1024, chunkSize(), capSize() / chunkSize());
  ASSERT_EQ(pool_->stats().allocBytes, capSize());

  auto h = pool_->startAlloc(uniform(4096, 1), Duration(std::chrono::seconds(5)));
  ASSERT_OK(h);
  EXPECT_FALSE(h->ready());
  EXPECT_EQ(pool_->stats().waiters, 1);

  pool_->free(fill[0]);  // drain() grants the queued waiter
  EXPECT_EQ(pool_->stats().waiters, 0);

  auto r = folly::coro::blockingWait(h->wait());
  ASSERT_OK(r);
  pool_->free(*r);

  for (size_t i = 1; i < fill.size(); ++i) pool_->free(fill[i]);
  EXPECT_EQ(pool_->stats().allocBytes, 0);
}

// Dropping a pending handle whose waiter is still queued unlinks the waiter
// and leaves the pool untouched.
TEST_F(TestDmaPoolAllocatorApi, DropPendingQueuedHandleRollsBack) {
  auto fill = fillChunks(*pool_, 32 * 1024, chunkSize(), capSize() / chunkSize());
  ASSERT_EQ(pool_->stats().allocBytes, capSize());

  {
    auto h = pool_->startAlloc(uniform(4096, 1));
    ASSERT_OK(h);
    EXPECT_FALSE(h->ready());
    EXPECT_EQ(pool_->stats().waiters, 1);
  }
  EXPECT_EQ(pool_->stats().waiters, 0);
  EXPECT_EQ(pool_->stats().allocBytes, capSize());

  for (auto &res : fill) pool_->free(res);
  EXPECT_EQ(pool_->stats().allocBytes, 0);

  auto r = folly::coro::blockingWait(pool_->alloc(uniform(4096, 1)));
  ASSERT_OK(r);
  pool_->free(*r);
}

// Dropping a pending handle that was admitted directly (spawned placeholder
// chunk) releases the quota and erases the placeholder.
TEST_F(TestDmaPoolAllocatorApi, DropPendingGrantedHandleRollsBack) {
  {
    auto h = pool_->startAlloc(uniform(6000, 1));
    ASSERT_OK(h);
    EXPECT_FALSE(h->ready());
    auto s = pool_->stats();
    EXPECT_EQ(s.allocBytes, 6000);
    EXPECT_EQ(s.creatingChunks, 1);
  }
  auto s = pool_->stats();
  EXPECT_EQ(s.allocBytes, 0);
  EXPECT_EQ(s.mappedBytes, 0);

  auto r = folly::coro::blockingWait(pool_->alloc(uniform(6000, 1)));
  ASSERT_OK(r);
  pool_->free(*r);
  EXPECT_EQ(pool_->stats().allocBytes, 0);
}

// Dropping a ready handle without take() frees the allocation.
TEST_F(TestDmaPoolAllocatorApi, DropReadyHandleFreesResult) {
  auto warm = folly::coro::blockingWait(pool_->alloc(uniform(4096, 1)));
  ASSERT_OK(warm);
  pool_->free(*warm);

  {
    auto h = pool_->startAlloc(uniform(6000, 1));
    ASSERT_OK(h);
    ASSERT_TRUE(h->ready());
    EXPECT_EQ(pool_->stats().allocBytes, 6000);
  }
  EXPECT_EQ(pool_->stats().allocBytes, 0);
}

TEST_F(TestDmaPoolAllocatorApi, StartAllocInvalidArgs) {
  ASSERT_ERROR(pool_->startAlloc(uniform(0, 1)), StatusCode::kInvalidArg);
  ASSERT_ERROR(pool_->startAlloc(uniform(4096, 0)), StatusCode::kInvalidArg);
  ASSERT_ERROR(pool_->startAlloc(uniform(129 * 1024, 1)), StatusCode::kInvalidArg);
}

// A placement landing on another request's kCreating placeholder is not ready:
// wait() must suspend on the owner's materialize baton and resume once posted.
TEST_F(TestDmaPoolAllocator, StartAllocPendingOnCreatingChunk) {
  auto *c = pool_->createPlaceholderChunk();

  auto h = pool_->startAlloc(uniform(4096, 1));
  ASSERT_OK(h);
  EXPECT_FALSE(h->ready());

  // Simulate the owner finishing Phase 2.
  ASSERT_OK(c->materialize());
  c->state = DmaPoolAllocator::Chunk::State::kActive;
  c->materializeBaton.post();

  auto r = folly::coro::blockingWait(h->wait());
  ASSERT_OK(r);
  ASSERT_EQ(r->bufs.size(), 1);
  EXPECT_EQ(r->freeHandle[0].chunkId, c->id);

  pool_->free(*r);
  EXPECT_EQ(pool_->stats().allocBytes, 0);
}

// ============================================================================
// Decay / tick

TEST_F(TestDmaPoolAllocatorApi, ConcurrentStress) {
  folly::CPUThreadPoolExecutor exec(8);

  auto worker = [&](uint32_t seed) -> CoTask<void> {
    std::mt19937 rng(seed);
    for (int i = 0; i < 40; ++i) {
      uint32_t n = 1 + rng() % 4;
      uint32_t maxPerBlock = config_->chunk_bytes() / n;
      if (maxPerBlock == 0) maxPerBlock = 1;
      uint32_t allocBytes = 1 + rng() % maxPerBlock;
      auto sizes = uniform(allocBytes, n);
      auto r = co_await pool_->alloc(sizes, Duration(std::chrono::seconds(2)));
      if (r) {
        co_await folly::coro::co_reschedule_on_current_executor;
        pool_->free(*r);
      }
    }
  };

  std::vector<CoTask<void>> tasks;
  for (uint32_t t = 0; t < 8; ++t) tasks.push_back(worker(1000 + t));
  folly::coro::blockingWait(folly::coro::collectAllRange(std::move(tasks)).scheduleOn(&exec));

  auto s = pool_->stats();
  EXPECT_EQ(s.allocBytes, 0);
  EXPECT_EQ(s.waiters, 0);
}

// ============================================================================
// Heavy concurrent stress: sustained multi-coroutine alloc/free with
// overlapping lifetimes and cross-coroutine freeing.

// ============================================================================

TEST_F(TestDmaPoolAllocatorApi, HeavyConcurrentAllocFree) {
  const int kAllocators = StressConfig::heavyAllocators();
  const int kFreers = StressConfig::heavyFreers();
  const int kIterPerAlloc = StressConfig::heavyIterPerAlloc();
  folly::CPUThreadPoolExecutor exec(kAllocators + kFreers);

  struct Batch {
    DmaAllocResult result;
  };

  std::mutex sharedMutex;
  std::vector<Batch> sharedBatches;
  std::atomic<int64_t> netBytes{0};
  std::atomic<int> allocOk{0};
  std::atomic<int> allocFail{0};

  // Allocator: alloc and push to shared list. Uses long timeout so most
  // allocs succeed, creating sustained pressure on internal data structures.
  auto allocatorFn = [&](uint32_t seed) -> CoTask<void> {
    std::mt19937 rng(seed);
    for (int i = 0; i < kIterPerAlloc; ++i) {
      // Mix of block sizes: 4K, 8K, 16K, 32K, 64K; cap n so total ≤ chunkBytes
      uint32_t sz = 4096u << (rng() % 5);
      uint32_t maxN = config_->chunk_bytes() / sz;
      uint32_t n = 1 + rng() % std::min(4u, maxN);
      auto sizes = uniform(sz, n);
      auto r = co_await pool_->alloc(sizes, Duration(std::chrono::seconds(3)));
      if (r) {
        allocOk.fetch_add(1);
        uint64_t tb = 0;
        for (auto &b : r->freeHandle) {
          memset(b.addr, 0xA3, b.bytes);  // touch the memory
          tb += b.bytes;
        }
        netBytes.fetch_add((int64_t)tb);
        std::lock_guard lk(sharedMutex);
        sharedBatches.push_back({std::move(*r)});
      } else {
        allocFail.fetch_add(1);
      }
      if (i % 4 == 0) co_await folly::coro::co_reschedule_on_current_executor;
    }
  };

  // Freer: grab random batches from the shared list and free them.
  // Runs more iterations than allocators to drain the shared list.
  const int kIterPerFreer = (kAllocators * kIterPerAlloc * 3 / 2) / kFreers;
  auto freerFn = [&](uint32_t seed) -> CoTask<void> {
    std::mt19937 rng(seed);
    for (int i = 0; i < kIterPerFreer; ++i) {
      co_await folly::coro::co_reschedule_on_current_executor;
      Batch batch;
      {
        std::lock_guard lk(sharedMutex);
        if (sharedBatches.size() > 1 && rng() % 4 != 0) {
          size_t idx = rng() % sharedBatches.size();
          batch = std::move(sharedBatches[idx]);
          sharedBatches.erase(sharedBatches.begin() + idx);
        }
      }
      if (!batch.result.bufs.empty()) {
        uint64_t tb = 0;
        for (auto &b : batch.result.freeHandle) tb += b.bytes;
        netBytes.fetch_sub((int64_t)tb);
        pool_->free(batch.result);
      }
    }
  };

  std::vector<CoTask<void>> tasks;
  for (int t = 0; t < kAllocators; ++t) tasks.push_back(allocatorFn(1000 + t));
  for (int t = 0; t < kFreers; ++t) tasks.push_back(freerFn(2000 + t));

  folly::coro::blockingWait(folly::coro::collectAllRange(std::move(tasks)).scheduleOn(&exec));

  // Free whatever remains
  {
    std::lock_guard lk(sharedMutex);
    for (auto &batch : sharedBatches) {
      uint64_t tb = 0;
      for (auto &b : batch.result.freeHandle) tb += b.bytes;
      netBytes.fetch_sub((int64_t)tb);
      pool_->free(batch.result);
    }
    sharedBatches.clear();
  }

  auto s = pool_->stats();
  EXPECT_EQ(s.allocBytes, 0);
  EXPECT_EQ(s.waiters, 0);
  EXPECT_EQ(netBytes.load(), 0);
  // Most allocs should succeed with a 3s timeout
  EXPECT_GT(allocOk.load(), 0);
}

// ============================================================================
// Wait-queue thundering herd: saturate pool, queue many waiters, then free all
// at once — drain must grant every waiter correctly with no leaks.

// ============================================================================

TEST_F(TestDmaPoolAllocatorApi, WaitQueueThunderingHerd) {
  const int kWaiters = StressConfig::thunderingHerdWaiters();
  folly::CPUThreadPoolExecutor exec(std::min(8, kWaiters));

  // Fill pool to capacity (one alloc per chunk).
  auto fillResults = fillChunks(*pool_, 32 * 1024, chunkSize(), capSize() / chunkSize());
  EXPECT_EQ(pool_->stats().allocBytes, capSize());
  std::atomic<int> granted{0};
  std::atomic<int> failed{0};
  std::mutex outMutex;
  std::vector<DmaAllocResult> outstanding;

  auto waiterFn = [&](uint32_t seed) -> CoTask<void> {
    std::mt19937 rng(seed);
    uint32_t sz = 4096 * (1 + rng() % 6);
    uint32_t n = 1 + rng() % 2;
    auto r = co_await pool_->alloc(uniform(sz, n), Duration(std::chrono::seconds(5)));
    if (r) {
      granted.fetch_add(1);
      std::lock_guard lk(outMutex);
      outstanding.push_back(std::move(*r));
    } else {
      failed.fetch_add(1);
    }
  };

  std::vector<CoTask<void>> tasks;
  for (int t = 0; t < kWaiters; ++t) tasks.push_back(waiterFn(3000 + t));

  auto futures = folly::coro::collectAllRange(std::move(tasks)).scheduleOn(&exec).start();

  // Wait until all waiters are queued
  ASSERT_TRUE(waitUntil([&] { return pool_->stats().waiters == (uint64_t)kWaiters; }))
      << "timed out waiting for " << kWaiters << " waiters, got " << pool_->stats().waiters;

  // Free all fill results — drain must grant all kWaiters waiters
  for (auto &fill : fillResults) pool_->free(fill);

  std::move(futures).get();

  EXPECT_GT(granted.load(), 0) << "no waiters were granted";
  // With default/small waiter counts, all should be granted
  if (kWaiters <= 32) {
    EXPECT_EQ(failed.load(), 0);
  }

  // Free the granted blocks
  {
    std::lock_guard lk(outMutex);
    for (auto &batch : outstanding) pool_->free(batch);
  }

  auto s = pool_->stats();
  EXPECT_EQ(s.allocBytes, 0);
  EXPECT_EQ(s.waiters, 0);
}

// ============================================================================
// Timeout-race stress: tight timeouts race with drain() grants. Exercises the
// cancellation-callback-vs-drain race in waitForGrant.

// ============================================================================

TEST_F(TestDmaPoolAllocatorApi, TimeoutRaceStress) {
  const int kWorkers = StressConfig::timeoutRaceWorkers();
  const int kIterPerWorker = StressConfig::timeoutRaceIter();
  const int kTimeoutMin = StressConfig::timeoutMinMs();
  const int kTimeoutMax = StressConfig::timeoutMaxMs();
  folly::CPUThreadPoolExecutor exec(kWorkers + 1);

  // Partially fill pool (50%) — leaves room for direct admission
  uint32_t fillBlockBytes = 32 * 1024;
  uint32_t fillN = (config_->cap_bytes() / fillBlockBytes) / 2;
  std::vector<DmaAllocResult> fillBatches;
  for (uint32_t i = 0; i < fillN; ++i) {
    auto r = folly::coro::blockingWait(pool_->alloc(uniform(fillBlockBytes, 1)));
    ASSERT_OK(r);
    fillBatches.push_back(std::move(*r));
  }
  ASSERT_EQ(pool_->stats().allocBytes, (uint64_t)fillN * fillBlockBytes);

  std::atomic<int> granted{0};
  std::atomic<int> timedOut{0};
  std::mutex outMutex;
  std::vector<DmaAllocResult> outstanding;

  // Workers allocate with tight random timeouts
  auto worker = [&](uint32_t seed) -> CoTask<void> {
    std::mt19937 rng(seed);
    for (int i = 0; i < kIterPerWorker; ++i) {
      uint32_t sz = 4096 * (1 + rng() % 8);
      uint32_t n = 1 + rng() % 3;
      auto timeout = Duration(std::chrono::milliseconds(kTimeoutMin + rng() % (kTimeoutMax - kTimeoutMin + 1)));
      auto r = co_await pool_->alloc(uniform(sz, n), timeout);
      if (r) {
        granted.fetch_add(1);
        std::lock_guard lk(outMutex);
        outstanding.push_back(std::move(*r));
      } else {
        timedOut.fetch_add(1);
      }
      co_await folly::coro::co_reschedule_on_current_executor;
    }
  };

  // Disruptor: frees fill batches in random groups, each triggering drain()
  auto disruptor = [&](uint32_t seed) -> CoTask<void> {
    std::mt19937 rng(seed);
    std::shuffle(fillBatches.begin(), fillBatches.end(), rng);
    for (size_t i = 0; i < fillBatches.size();) {
      co_await folly::coro::co_reschedule_on_current_executor;
      size_t batchSize = 1 + rng() % 4;
      size_t end = std::min(i + batchSize, fillBatches.size());
      for (size_t j = i; j < end; ++j) pool_->free(fillBatches[j]);
      i = end;
    }
  };

  std::vector<CoTask<void>> tasks;
  for (int t = 0; t < kWorkers; ++t) tasks.push_back(worker(4000 + t));
  tasks.push_back(disruptor(9999));

  folly::coro::blockingWait(folly::coro::collectAllRange(std::move(tasks)).scheduleOn(&exec));

  // Free remaining granted blocks
  {
    std::lock_guard lk(outMutex);
    for (auto &batch : outstanding) pool_->free(batch);
  }

  auto s = pool_->stats();
  EXPECT_EQ(s.allocBytes, 0);
  EXPECT_EQ(s.waiters, 0);
  // Both granted and timed-out paths must have been exercised
  EXPECT_GT(granted.load(), 0);
  EXPECT_GT(timedOut.load(), 0);
}

// ============================================================================
// ============================================================================
// Performance benchmark — ~32K alloc/free throughput under configurable
// fragmentation pressure. Each alloc request asks for ~8 blocks of ~32K each
// (~256KB total), modelling typical EC-fragment workloads.
//
// Uses batch timing (not per-call) to avoid SteadyClock overhead dominating the
// measurement. Reports alloc calls/sec, blocks/sec, and bandwidth (GB/s).
//
// gflags (all prefixed with --dma_perf_):
//   --dma_perf_duration_ms=N   steady-state measurement window (default 2000)
//   --dma_perf_threads=N       concurrent coroutine workers (default 4)
//   --dma_perf_util_pct=N,N..  target utilization % to benchmark (default 0,25,50,75)
//   --dma_perf_quick=1         minimize all parameters for CI smoke

DEFINE_int32(dma_perf_duration_ms, 0, "perf measurement window (ms)");
DEFINE_int32(dma_perf_threads, 0, "concurrent workers");
DEFINE_string(dma_perf_util_pct, "", "comma-separated target utilizations");
DEFINE_bool(dma_perf_quick, false, "fast smoke mode");

TEST_F(TestDmaPoolAllocatorApi, Perf32KAllocFree) {
  const bool quick = FLAGS_dma_perf_quick;
  const int kDurationMs = FLAGS_dma_perf_duration_ms > 0 ? FLAGS_dma_perf_duration_ms : (quick ? 200 : 2000);
  const int kThreads = FLAGS_dma_perf_threads > 0 ? FLAGS_dma_perf_threads : (quick ? 1 : 4);
  const std::vector<int> kUtils = [] {
    std::vector<int> u;
    auto &s = FLAGS_dma_perf_util_pct;
    if (!s.empty()) {
      size_t pos = 0;
      while (pos < s.size()) {
        auto comma = s.find(',', pos);
        u.push_back(std::max(0, std::min(100, std::atoi(s.substr(pos, comma - pos).c_str()))));
        pos = (comma == std::string::npos) ? s.size() : comma + 1;
      }
    }
    if (u.empty()) u = {0, 25, 50, 75};
    return u;
  }();

  config_->set_chunk_bytes(128_MB);
  config_->set_cap_bytes(4_GB);
  config_->set_frag_headroom_pct(0u);

  // Block sizes around 32K, biased toward 32K itself.
  const uint32_t kSizes[] = {16384, 24576, 32768, 40960, 49152, 57344, 65536};
  const double kWeights[] = {0.10, 0.15, 0.35, 0.20, 0.10, 0.05, 0.05};
  const uint32_t kBlocksPerAlloc = 8;  // ~8 × 32K = 256KB per alloc
  const uint64_t kCap = (uint64_t)config_->cap_bytes() * (100 - config_->frag_headroom_pct()) / 100;

  fprintf(stderr,
          "=== Perf32KAllocFree: threads=%d duration=%dms blocks_per_alloc=%u cap=%luMB ===\n",
          kThreads,
          kDurationMs,
          kBlocksPerAlloc,
          kCap >> 20);

  for (int utilPct : kUtils) {
    pool_ = std::make_unique<DmaPoolAllocator>(*config_);
    std::mt19937 rng(7777);
    std::discrete_distribution<int> sd(std::begin(kWeights), std::end(kWeights));

    // ---- Prepare: fill pool with ~8-block allocs (same size as benchmark), then free to hit util ----
    std::vector<DmaAllocResult> prefill;
    size_t heldCount = 0;
    uint64_t heldBytes = 0;
    if (utilPct > 0) {
      const uint64_t kTargetBytes = kCap * utilPct / 100;
      // Fill until full with try-only semantics: timeout=0 means no queuing.
      while (true) {
        auto r = folly::coro::blockingWait(
            pool_->alloc(uniform(kSizes[sd(rng)], kBlocksPerAlloc), Duration(std::chrono::milliseconds(0))));
        if (!r) break;
        prefill.push_back(std::move(*r));
      }
      std::shuffle(prefill.begin(), prefill.end(), rng);
      while (pool_->stats().allocBytes > kTargetBytes && !prefill.empty()) {
        pool_->free(prefill.back());
        prefill.pop_back();
      }
      std::shuffle(prefill.begin(), prefill.end(), rng);
      heldCount = prefill.size();
      heldBytes = pool_->stats().allocBytes;
    }

    auto sBefore = pool_->stats();
    fprintf(stderr,
            "PERF_PREPARE: util=%d%% held=%zu heldMB=%lu chunks=%lu freeMB=%lu\n",
            utilPct,
            heldCount,
            heldBytes >> 20,
            sBefore.activeChunks + sBefore.emptyChunks,
            sBefore.freeBytes >> 20);

    // ---- Benchmark ----
    folly::CPUThreadPoolExecutor exec(kThreads);
    struct TStat {
      uint64_t allocs = 0;
      uint64_t blocks = 0;
      uint64_t bytes = 0;
    };
    std::vector<TStat> tstats(kThreads);

    // Clean-slate worker (utilPct == 0): alloc one batch, then free + re-alloc.
    auto workerClean = [&](int tid, uint32_t seed) -> CoTask<void> {
      auto &ts = tstats[tid];
      std::mt19937 localRng(seed);
      std::discrete_distribution<int> localSd(std::begin(kWeights), std::end(kWeights));
      auto deadline = SteadyClock::now() + Duration(std::chrono::milliseconds(kDurationMs));
      DmaAllocResult held;
      {
        uint32_t sz = kSizes[localSd(localRng)];
        uint32_t n = kBlocksPerAlloc + localRng() % 3;
        auto r = folly::coro::blockingWait(pool_->alloc(uniform(sz, n), Duration(std::chrono::seconds(5))));
        if (!r) co_return;
        held = std::move(*r);
        ++ts.allocs;
        ts.blocks += held.bufs.size();
        for (auto &b : held.freeHandle) ts.bytes += b.bytes;
      }
      while (SteadyClock::now() < deadline) {
        pool_->free(held);
        uint32_t sz = kSizes[localSd(localRng)];
        uint32_t n = kBlocksPerAlloc + localRng() % 3;
        auto r = folly::coro::blockingWait(pool_->alloc(uniform(sz, n), Duration(std::chrono::seconds(5))));
        if (!r) break;
        held = std::move(*r);
        ++ts.allocs;
        ts.blocks += held.bufs.size();
        for (auto &b : held.freeHandle) ts.bytes += b.bytes;
        co_await folly::coro::co_reschedule_on_current_executor;
      }
      pool_->free(held);
      co_return;
    };

    // Fragmented worker (utilPct > 0): swap one result for a fresh batch each iter.
    std::vector<std::vector<DmaAllocResult>> threadPrefill(kThreads);
    if (utilPct > 0 && !prefill.empty()) {
      size_t perThread = prefill.size() / kThreads;
      for (int t = 0; t < kThreads; ++t) {
        size_t begin = t * perThread;
        size_t end = (t == kThreads - 1) ? prefill.size() : begin + perThread;
        threadPrefill[t].assign(std::make_move_iterator(prefill.begin() + begin),
                                std::make_move_iterator(prefill.begin() + end));
      }
      prefill.clear();
    }

    auto workerFrag = [&](int tid, uint32_t seed) -> CoTask<void> {
      auto &ts = tstats[tid];
      auto &myResults = threadPrefill[tid];
      std::mt19937 localRng(seed);
      std::discrete_distribution<int> localSd(std::begin(kWeights), std::end(kWeights));
      auto deadline = SteadyClock::now() + Duration(std::chrono::milliseconds(kDurationMs));
      while (SteadyClock::now() < deadline) {
        // Pick a random result, free it, then alloc a fresh batch to replace it.
        size_t idx = localRng() % myResults.size();
        pool_->free(myResults[idx]);
        uint32_t sz = kSizes[localSd(localRng)];
        uint32_t n = kBlocksPerAlloc + localRng() % 3;
        auto r = folly::coro::blockingWait(pool_->alloc(uniform(sz, n), Duration(std::chrono::seconds(5))));
        if (!r) break;
        myResults[idx] = std::move(*r);
        ++ts.allocs;
        ts.blocks += myResults[idx].bufs.size();
        for (auto &b : myResults[idx].freeHandle) ts.bytes += b.bytes;
        co_await folly::coro::co_reschedule_on_current_executor;
      }
      co_return;
    };

    {
      std::vector<CoTask<void>> tasks;
      for (int t = 0; t < kThreads; ++t) {
        if (utilPct == 0)
          tasks.push_back(workerClean(t, 9000 + t));
        else
          tasks.push_back(workerFrag(t, 9000 + t));
      }
      folly::coro::blockingWait(folly::coro::collectAllRange(std::move(tasks)).scheduleOn(&exec));
    }

    // Drain
    for (auto &tv : threadPrefill)
      for (auto &res : tv) pool_->free(res);
    threadPrefill.clear();
    for (auto &res : prefill) pool_->free(res);
    prefill.clear();

    uint64_t totalAllocs = 0, totalBlocks = 0, totalBytes = 0;
    for (auto &ts : tstats) {
      totalAllocs += ts.allocs;
      totalBlocks += ts.blocks;
      totalBytes += ts.bytes;
    }
    double sec = kDurationMs / 1000.0;
    auto sAfter = pool_->stats();
    fprintf(stderr,
            "PERF: util=%d%% held=%zu allocs=%lu blocks=%lu alloc_ops/s=%.0f block_ops/s=%.0f bw=%.2fGB/s chunks=%lu\n",
            utilPct,
            heldCount,
            totalAllocs,
            totalBlocks,
            totalAllocs / sec,
            totalBlocks / sec,
            totalBytes / sec / 1e9,
            sAfter.activeChunks + sAfter.emptyChunks);
    EXPECT_EQ(sAfter.allocBytes, 0);
    EXPECT_EQ(sAfter.waiters, 0);
  }
}

// ============================================================================
// Coalesce tests
// ============================================================================

// Black-box: coalesce is transparent -- block count always equals sizes.size().
// Internally fewer extents are carved, but the result is sliced back.
TEST_F(TestDmaPoolAllocatorApi, AllocWithCoalesce) {
  // Two 4K entries, internally batched into one 8K extent → 1 freeHandle entry.
  std::vector<uint32_t> sizes{4096, 4096};
  auto r = folly::coro::blockingWait(pool_->alloc(sizes));
  ASSERT_OK(r);
  auto res = std::move(*r);
  ASSERT_EQ(res.bufs.size(), 2u);
  EXPECT_EQ(res.bufs[0].size(), 4096u);
  EXPECT_EQ(res.bufs[1].size(), 4096u);
  EXPECT_NE(res.bufs[0].ptr(), res.bufs[1].ptr());
  // Both slices come from one coalesced extent.
  ASSERT_EQ(res.freeHandle.size(), 1u);
  EXPECT_EQ(res.freeHandle[0].bytes, 8u * 1024);
  // Consecutive in the same extent.
  EXPECT_EQ(res.bufs[1].ptr() - res.bufs[0].ptr(), 4096);
  memset(res.bufs[0].ptr(), 0xCC, 4096);
  memset(res.bufs[1].ptr(), 0xDD, 4096);
  EXPECT_EQ(pool_->stats().allocBytes, 8u * 1024);
  pool_->free(res);
  EXPECT_EQ(pool_->stats().allocBytes, 0);
}

// Heterogeneous alloc with coalesce enabled: blocks are sliced from batched
// placements. Verify count, per-block sizes, and that data can be written/freed.
TEST_F(TestDmaPoolAllocatorApi, HeterogeneousAllocWithCoalesce) {
  // Mix of small entries that coalesce into fewer groups, plus a medium entry
  // that exceeds 2*coalesce (32K) and passes through alone. Total <= 128KB.
  std::vector<uint32_t> sizes{4096,
                              8192,
                              4096,        // batched: 16K -> group A
                              60u * 1024,  // > 32K -> large, alone
                              2048,
                              3072,
                              5120,
                              6144};  // batched: ~16K -> group B
  uint64_t expectTotal = 0;
  for (auto s : sizes) expectTotal += s;
  ASSERT_LE(expectTotal, chunkSize());

  auto r = folly::coro::blockingWait(pool_->alloc(sizes));
  ASSERT_OK(r);
  auto res = std::move(*r);
  ASSERT_EQ(res.bufs.size(), sizes.size());

  for (size_t i = 0; i < sizes.size(); ++i) {
    EXPECT_EQ(res.bufs[i].size(), sizes[i]) << "block " << i << " size mismatch";
    ASSERT_NE(res.bufs[i].ptr(), nullptr) << "block " << i << " has null ptr";
    memset(res.bufs[i].ptr(), uint8_t(0xA0 + i), res.bufs[i].size());
  }

  // First 3 blocks (4K, 8K, 4K) coalesced into one group: same chunk, consecutive.
  EXPECT_EQ(res.bufs[1].ptr(), res.bufs[0].ptr() + res.bufs[0].size());
  EXPECT_EQ(res.bufs[2].ptr(), res.bufs[1].ptr() + res.bufs[1].size());
  EXPECT_GE(res.bufs[0].ptr(), res.freeHandle[0].addr);

  // Blocks 4-7 (2K, 3K, 5K, 6K) coalesced into second group: same chunk, consecutive.
  EXPECT_GE(res.bufs[4].ptr(), res.freeHandle[2].addr);
  EXPECT_EQ(res.bufs[5].ptr(), res.bufs[4].ptr() + res.bufs[4].size());
  EXPECT_EQ(res.bufs[6].ptr(), res.bufs[5].ptr() + res.bufs[5].size());
  EXPECT_EQ(res.bufs[7].ptr(), res.bufs[6].ptr() + res.bufs[6].size());

  EXPECT_EQ(pool_->stats().allocBytes, expectTotal);
  pool_->free(res);
  EXPECT_EQ(pool_->stats().allocBytes, 0);
}

// Fuzz test with coalesce_bytes and min_extent_bytes enabled, exercising the
// full extent-carving + slack-absorption + group-slicing path. Random
// alloc/free/tick, verify allocBytes_ matches the free-index gap.
TEST_F(TestDmaPoolAllocator, FuzzWithCoalesce) {
  const bool useDuration = StressConfig::useDuration();
  const auto durationDeadline = useDuration ? StressConfig::deadline() : SteadyClock::time_point::max();
  int64_t kIterations = 0;
  if (!useDuration) kIterations = StressConfig::fuzzIterations();
  std::mt19937 rng(StressConfig::seed() + 1);

  struct Allocation {
    DmaAllocResult result;
    uint64_t totalBytes;
  };
  std::vector<Allocation> outstanding;
  uint64_t outBytes = 0;

  auto bytesOf = [](const DmaAllocResult &res) {
    uint64_t total = 0;
    for (auto &b : res.freeHandle) total += b.bytes;
    return total;
  };

  auto checkInvariants = [&]() {
    std::lock_guard<std::mutex> lk(pool_->mu_);
    uint64_t totalLive = 0;
    for (auto &[id, c] : pool_->chunks_) {
      uint32_t cs = chunkSize();
      ASSERT_EQ(c->freeByOffset.size(), c->freeBySize.size());
      uint64_t freeSum = 0;
      uint32_t maxLen = 0;
      uint32_t prevEnd = 0;
      bool first = true;
      for (auto &[off, len] : c->freeByOffset) {
        ASSERT_GT(len, 0u);
        ASSERT_LE(off + len, cs);
        if (!first) ASSERT_GT(off, prevEnd);
        first = false;
        prevEnd = off + len;
        ASSERT_EQ(c->freeBySize.count({len, off}), 1u);
        freeSum += len;
        maxLen = std::max(maxLen, len);
      }
      ASSERT_EQ(freeSum, c->freeBytes);
      ASSERT_EQ(maxLen, c->largestRun);
      totalLive += cs - freeSum;
    }
    ASSERT_EQ(totalLive, pool_->allocBytes_);
  };

  for (int64_t iter = 0; (useDuration ? SteadyClock::now() < durationDeadline : iter < kIterations); ++iter) {
    int action = rng() % 100;

    if (action < 45 && outBytes < 700 * 1024) {
      // Alloc: bias toward small sizes that coalesce, with occasional medium/large.
      std::vector<uint32_t> sizes;
      uint32_t n = 1 + rng() % 6;
      uint64_t groupTotal = 0;
      for (uint32_t j = 0; j < n; ++j) {
        int szRoll = rng() % 100;
        uint32_t sz;
        if (szRoll < 40) {
          sz = 512 + rng() % 4096;  // 40% tiny: 0.5K~4K (coalesce targets)
        } else if (szRoll < 75) {
          sz = 4096 + rng() % 8192;  // 35% small-medium: 4K~12K
        } else if (szRoll < 92) {
          sz = 16384 + rng() % 32768;  // 17% medium: 16K~48K
        } else {
          sz = 65536 + rng() % 65536;  // 8% large: 64K~128K (pass through)
        }
        groupTotal += sz;
        if (groupTotal > chunkSize()) break;
        sizes.push_back(sz);
      }
      if (sizes.empty()) continue;

      auto r = folly::coro::blockingWait(pool_->alloc(sizes, Duration(std::chrono::milliseconds(50))));
      if (r) {
        uint64_t tb = bytesOf(*r);
        outBytes += tb;
        outstanding.push_back({std::move(*r), tb});
        for (auto &b : outstanding.back().result.freeHandle) memset(b.addr, 0x7F, b.bytes);
      }
    } else if (action < 75 && !outstanding.empty()) {
      size_t idx = rng() % outstanding.size();
      outBytes -= outstanding[idx].totalBytes;
      pool_->free(outstanding[idx].result);
      outstanding.erase(outstanding.begin() + idx);
    } else if (action < 80) {
      pool_->tick();
    }
    checkInvariants();
    if (::testing::Test::HasFatalFailure()) return;
  }

  for (auto &a : outstanding) pool_->free(a.result);
  checkInvariants();
  EXPECT_EQ(pool_->stats().allocBytes, 0);
}

// Concurrent fuzz with coalesce: pre-generated action sequence dispatched across
// multiple coroutines. Validates allocBytes_ invariants under contention.
TEST_F(TestDmaPoolAllocator, ConcurrentFuzzWithCoalesce) {
  config_->set_cap_bytes(2_MB);  // more headroom for concurrent allocs
  pool_ = std::make_unique<DmaPoolAllocator>(*config_);

  const bool useDuration = StressConfig::useDuration();
  const auto durationDeadline = useDuration ? StressConfig::deadline() : SteadyClock::time_point::max();
  const int64_t kActions = useDuration ? INT64_MAX : StressConfig::concurrentFuzzActions();
  const int kThreads = StressConfig::concurrentFuzzThreads();
  folly::CPUThreadPoolExecutor exec(kThreads);

  struct Batch {
    DmaAllocResult result;
    uint64_t totalBytes;
  };
  std::mutex outMutex;
  std::vector<Batch> outstanding;
  std::atomic<size_t> actionCount{0};
  std::atomic<int> allocOk{0}, allocFail{0};
  std::atomic<bool> invariantOk{true};

  auto worker = [&](uint32_t seed) -> CoTask<void> {
    std::mt19937 localRng(seed);
    while (true) {
      size_t idx = actionCount.fetch_add(1, std::memory_order_relaxed);
      if (!useDuration && idx >= (size_t)kActions) break;
      if (useDuration && (idx & 63) == 0 && SteadyClock::now() >= durationDeadline) break;

      // Generate action on the fly.
      int roll = localRng() % 100;
      if (roll < 40) {
        // ALLOC — 40%. Multi-size request to exercise coalescing.
        std::vector<uint32_t> sizes;
        uint32_t n = 1 + localRng() % 5;
        uint64_t total = 0;
        for (uint32_t j = 0; j < n; ++j) {
          uint32_t sz = 512 + localRng() % (64 * 1024);
          total += sz;
          if (total > chunkSize()) break;
          sizes.push_back(sz);
        }
        if (sizes.empty()) continue;
        uint32_t to = localRng() % 5 == 0 ? 400 + localRng() % 800 : 10 + localRng() % 100;
        auto timeout = Duration(std::chrono::milliseconds(to));
        auto r = co_await pool_->alloc(sizes, timeout);
        if (r) {
          allocOk.fetch_add(1);
          uint64_t tb = 0;
          for (auto &b : r->freeHandle) {
            memset(b.addr, 0x5E, b.bytes);
            tb += b.bytes;
          }
          std::lock_guard lk(outMutex);
          outstanding.push_back({std::move(*r), tb});
        } else {
          allocFail.fetch_add(1);
        }
      } else if (roll < 70) {
        // FREE_ONE — 30%
        Batch batch;
        {
          std::lock_guard lk(outMutex);
          if (!outstanding.empty()) {
            size_t pick = localRng() % outstanding.size();
            batch = std::move(outstanding[pick]);
            outstanding.erase(outstanding.begin() + pick);
          }
        }
        if (!batch.result.bufs.empty()) pool_->free(batch.result);
      } else if (roll < 75) {
        // FREE_ALL — 5%
        std::vector<Batch> all;
        {
          std::lock_guard lk(outMutex);
          all.swap(outstanding);
        }
        for (auto &b : all) pool_->free(b.result);
      } else if (roll < 85) {
        // TICK — 10%
        pool_->tick();
      }
      // else: NOP (~15%)

      if (idx % 3 == 0) co_await folly::coro::co_reschedule_on_current_executor;

      if (idx % 200 == 0 && invariantOk.load(std::memory_order_relaxed)) {
        std::lock_guard<std::mutex> lk(pool_->mu_);
        uint64_t totalLive = 0;
        for (auto &[id, c] : pool_->chunks_) {
          uint64_t freeSum = 0;
          for (auto &[off, len] : c->freeByOffset) freeSum += len;
          if (freeSum != c->freeBytes) invariantOk.store(false, std::memory_order_relaxed);
          totalLive += chunkSize() - freeSum;
        }
        if (totalLive != pool_->allocBytes_) invariantOk.store(false, std::memory_order_relaxed);
      }
    }
  };

  std::vector<CoTask<void>> tasks;
  for (int t = 0; t < kThreads; ++t) tasks.push_back(worker(9000 + t));
  folly::coro::blockingWait(folly::coro::collectAllRange(std::move(tasks)).scheduleOn(&exec));

  ASSERT_TRUE(invariantOk.load()) << "periodic invariant check failed during concurrent fuzz";

  for (auto &b : outstanding) pool_->free(b.result);

  {
    std::lock_guard<std::mutex> lk(pool_->mu_);
    uint64_t totalLive = 0;
    for (auto &[id, c] : pool_->chunks_) {
      uint64_t freeSum = 0;
      for (auto &[off, len] : c->freeByOffset) freeSum += len;
      ASSERT_EQ(freeSum, c->freeBytes);
      totalLive += chunkSize() - freeSum;
    }
    ASSERT_EQ(totalLive, pool_->allocBytes_);
  }

  auto s = pool_->stats();
  EXPECT_EQ(s.allocBytes, 0);
  EXPECT_EQ(s.waiters, 0);
  EXPECT_GT(allocOk.load() + allocFail.load(), 0);
}

}  // namespace hf3fs::storage::client::blob