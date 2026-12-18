#pragma once

#include <atomic>
#include <cstdint>
#include <folly/IntrusiveList.h>
#include <folly/Utility.h>
#include <folly/experimental/coro/Baton.h>
#include <gtest/gtest_prod.h>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <vector>

#include "common/net/ib/RDMABuf.h"
#include "common/utils/BackgroundRunner.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Duration.h"
#include "common/utils/Result.h"
#include "common/utils/Size.h"
#include "common/utils/UtcTime.h"

#define ALL_FRIEND_TESTS()                                                  \
  FRIEND_TEST(TestDmaPoolAllocator, CreatePlaceholderChunk);                \
  FRIEND_TEST(TestDmaPoolAllocator, AllocFromChunkExactFit);                \
  FRIEND_TEST(TestDmaPoolAllocator, AllocFromChunkBestFit);                 \
  FRIEND_TEST(TestDmaPoolAllocator, MergeInsertNoNeighbors);                \
  FRIEND_TEST(TestDmaPoolAllocator, MergeInsertLeft);                       \
  FRIEND_TEST(TestDmaPoolAllocator, MergeInsertRight);                      \
  FRIEND_TEST(TestDmaPoolAllocator, MergeInsertBoth);                       \
  FRIEND_TEST(TestDmaPoolAllocator, PickChunkActiveFullest);                \
  FRIEND_TEST(TestDmaPoolAllocator, PickChunkEmptyLatest);                  \
  FRIEND_TEST(TestDmaPoolAllocator, PickChunkCreating);                     \
  FRIEND_TEST(TestDmaPoolAllocator, TryAdmitSuccess);                       \
  FRIEND_TEST(TestDmaPoolAllocator, TryAdmitQuotaExceeded);                 \
  FRIEND_TEST(TestDmaPoolAllocator, TryAdmitCapExceeded);                   \
  FRIEND_TEST(TestDmaPoolAllocator, TryAdmitUndoReservation);               \
  FRIEND_TEST(TestDmaPoolAllocator, FreeBasic);                             \
  FRIEND_TEST(TestDmaPoolAllocator, FreeDoubleDetected);                    \
  FRIEND_TEST(TestDmaPoolAllocator, FreeUnknownChunkDetected);              \
  FRIEND_TEST(TestDmaPoolAllocator, FreeEmptiesChunk);                      \
  FRIEND_TEST(TestDmaPoolAllocator, DrainGrantsMultiple);                   \
  FRIEND_TEST(TestDmaPoolAllocator, DrainStopsAtHead);                      \
  FRIEND_TEST(TestDmaPoolAllocator, RollbackAllReleasesResources);          \
  FRIEND_TEST(TestDmaPoolAllocator, StatsSnapshot);                         \
  FRIEND_TEST(TestDmaPoolAllocator, AllocRegFailureRollback);               \
  FRIEND_TEST(TestDmaPoolAllocator, AllocRegFailureRollbackWithAbsorption); \
  FRIEND_TEST(TestDmaPoolAllocator, RollbackAllSpawnedChunkFailed);         \
  FRIEND_TEST(TestDmaPoolAllocator, RollbackAllSpawnedChunkInUse);          \
  FRIEND_TEST(TestDmaPoolAllocator, PreallocFailureCleanup);                \
  FRIEND_TEST(TestDmaPoolAllocator, UndoReservationClearsLive);             \
  FRIEND_TEST(TestDmaPoolAllocator, RollbackMarksSpawnedFailedAndWakes);    \
  FRIEND_TEST(TestDmaPoolAllocator, RollbackLastReserverErasesFailedChunk); \
  FRIEND_TEST(TestDmaPoolAllocator, DecayUnmapsAfterTimeout);               \
  FRIEND_TEST(TestDmaPoolAllocator, KeepEmptyRetained);                     \
  FRIEND_TEST(TestDmaPoolAllocator, GeometryGrowDrainsBlockedWaiter);       \
  FRIEND_TEST(TestDmaPoolAllocator, GeometryShrinkKeepsWaiterSatisfiable);  \
  FRIEND_TEST(TestDmaPoolAllocator, AllocWithMinExtentAbsorbs);             \
  FRIEND_TEST(TestDmaPoolAllocator, StartAllocPendingOnCreatingChunk);      \
  FRIEND_TEST(TestDmaPoolAllocator, RandomizedInvariants);                  \
  FRIEND_TEST(TestDmaPoolAllocator, FuzzTest);                              \
  FRIEND_TEST(TestDmaPoolAllocator, FuzzWithCoalesce);                      \
  FRIEND_TEST(TestDmaPoolAllocator, ConcurrentFuzzTest);                    \
  FRIEND_TEST(TestDmaPoolAllocator, ConcurrentFuzzWithCoalesce)

namespace hf3fs::storage::client {
class IOBuffer;
}

namespace hf3fs::storage::client::blob {

class DmaPoolAllocator;

// Internal: one allocated extent within a chunk. Used by the pool to track
// allocations and by freeHandle to release memory.
struct DmaBlock {
  uint8_t *addr = nullptr;
  uint32_t bytes = 0;
  uint64_t chunkId = 0;
  uint32_t byteOff = 0;

  net::RDMARemoteBuf toRemoteBuf() const { return buf_.toRemoteBuf(); }
  net::RDMABufMR getMR(int devId) const { return buf_.getMR(devId); }
  net::RDMABuf asRDMABuf() const { return buf_; }
  storage::client::IOBuffer asIOBuffer() const;

 private:
  friend class DmaPoolAllocator;
  net::RDMABuf buf_;
};

// Result of an alloc() call. `bufs[i]` is the RDMA buffer for `sizes[i]`; the
// caller reads/writes bufs[i].ptr() for bufs[i].size() bytes. The entire
// allocation must be freed together by passing this struct to free().
struct DmaAllocResult {
  std::vector<net::RDMABuf> bufs;    // bufs[i].size() >= sizes[i]
  std::vector<DmaBlock> freeHandle;  // internal; passed back to free() unchanged
};

class DmaPoolAllocator;

// RAII wrapper around DmaAllocResult: calls pool->free() on destruction.
// Move-only. An empty Allocation (default-constructed or moved-from) is a no-op.
class Allocation {
 public:
  Allocation() = default;
  Allocation(DmaAllocResult result, DmaPoolAllocator &pool);
  ~Allocation();

  Allocation(Allocation &&o) noexcept;
  Allocation &operator=(Allocation &&o) noexcept;

  explicit operator bool() const { return !result_.bufs.empty(); }
  std::vector<net::RDMABuf> &bufs() { return result_.bufs; }
  const std::vector<net::RDMABuf> &bufs() const { return result_.bufs; }
  net::RDMABuf &operator[](size_t i) { return result_.bufs[i]; }
  net::RDMABuf &buf() { return result_.bufs[0]; }  // single-block convenience
  size_t size() const { return result_.bufs.size(); }
  const DmaAllocResult &handle() const { return result_; }

  void reset();

 private:
  DmaAllocResult result_;
  DmaPoolAllocator *pool_ = nullptr;
};

class DmaPoolAllocatorConfig : public ConfigBase<DmaPoolAllocatorConfig> {
  // chunk_bytes is effectively static: it fixes the RDMA registration / decay
  // granularity and the size of every chunk already mapped, so the allocator
  // snapshots it at construction and never re-reads it.
  // cap_bytes / frag_headroom_pct are dynamic but "tick-latched": the allocator
  // snapshots them into effectiveCapBytes_/admitCapBytes_ only inside tick(),
  // never re-reading config on the hot path. Both caps are clamped to ≥
  // chunk_bytes and every request is bounded to chunk_bytes, so a shrink can
  // never strand a queued waiter; tick() just drains on a geometry change to
  // admit waiters a grow may have unblocked.
  CONFIG_HOT_UPDATED_ITEM(chunk_bytes, 128_MB, [](auto v) {
    return v < std::numeric_limits<uint32_t>::max();
  });  // RDMA registration / decay granularity; must fit in uint32_t
  CONFIG_HOT_UPDATED_ITEM(cap_bytes, 512_MB, [](auto v) {
    return v > 0 && v <= 1_TB;
  });  // hard cap on mapped memory; bounded to 1TB to prevent overflow in headroom calculation
  // Admission discount: quota = cap_bytes * (100 - pct) / 100. The slack keeps
  // placement satisfiable when the quota is sold out.
  CONFIG_HOT_UPDATED_ITEM(frag_headroom_pct, 5u, [](auto v) { return v <= 50; });

  CONFIG_HOT_UPDATED_ITEM(decay_time, 15_s);  // empty-chunk return delay
  CONFIG_HOT_UPDATED_ITEM(resident_empty_chunks, 1u);
  CONFIG_HOT_UPDATED_ITEM(tick_interval, 1_s);

  // --- allocation tuning ---
  // Coalesce consecutive small entries (≤ 2*coalesce_bytes) into groups of
  // ≥ coalesce_bytes, reducing extent-carving overhead when the caller passes
  // many tiny fragments (e.g. EC parity). 0 disables coalescing.
  CONFIG_HOT_UPDATED_ITEM(coalesce_bytes, 256_KB, [](auto v) {
    return v <= 1_MB;
  });  // bounded to 1MB to prevent overflow in 2*coalesce_bytes
  // When carving an extent, absorb the remainder if it is smaller than this
  // threshold instead of leaving a useless tiny free block. 0 disables absorption.
  CONFIG_HOT_UPDATED_ITEM(min_extent_bytes, 16_KB, [](auto v) {
    return v <= 1_MB;
  });  // bounded to 1MB, must be far below chunk_bytes
};

// DMA memory pool: an extent allocator over RDMA-registered chunks.
//
// - alloc() takes a list of per-block sizes and is all-or-nothing per request,
//   strict FIFO across requests: a single grant-based wait queue transfers the
//   whole reservation (quota + extents + placeholder chunks) to a waiter before
//   waking it. Returned blocks correspond one-to-one, in order, to the
//   requested sizes.
// - One mutex guards all metadata; slow operations (mmap, ibv_reg_mr/dereg_mr)
//   always run outside the lock.
// - Empty chunks decay back to the OS after decay_time via the background tick.
class DmaPoolAllocator {
  struct PendingState;  // continuation state of a pending startAlloc (defined in .cc)

 public:
  struct Stats {
    uint64_t mappedBytes = 0;
    uint64_t allocBytes = 0;
    uint64_t freeBytes = 0;
    uint64_t activeChunks = 0;
    uint64_t emptyChunks = 0;
    uint64_t creatingChunks = 0;
    uint64_t waiters = 0;
  };

  explicit DmaPoolAllocator(const DmaPoolAllocatorConfig &config);
  ~DmaPoolAllocator();

  CoTryTask<void> start(folly::Executor::KeepAlive<> executor);
  // Stops the background tick. Contract: callers must stop issuing alloc()/free()
  // and free every block BEFORE calling stop(). stop() does not join in-flight
  // alloc() calls; any waiter still queued (a contract violation, DFATAL'ed) is
  // woken with an error. The allocator must not be destroyed while any
  // alloc()/free() call may still be running.
  CoTask<void> stop();

  // Allocate one block per entry in `sizes` — all or nothing. The returned vector
  // has the same length and order as `sizes`; result[i].bytes >= sizes[i] (may be
  // larger due to min_extent_bytes slack absorption on the last block of a
  // coalesced group, see DmaPoolAllocatorConfig).
  //
  // Config-driven tuning (see DmaPoolAllocatorConfig):
  //   coalesce_bytes  — internally batches small entries into fewer extent
  //                     allocations, then slices the result back to per-size
  //                     DmaBlocks (transparent to the caller: block count and
  //                     per-block sizes always match `sizes`).
  //   min_extent_bytes — if a free-extent remainder after carving is < this
  //                     threshold, absorbs it instead of leaving a tiny free
  //                     block. The absorbed slack is assigned to the last block
  //                     of a coalesced group.
  //
  // timeout: nullopt = wait indefinitely; 0 = try-only; otherwise wait upper bound.
  // Errors: kInvalidArg (empty list, zero size, total > chunk_bytes),
  // kMemoryError (never satisfiable / stopping / chunk materialization failed),
  // kTimeout (deadline or cancellation).
  //
  // `sizes` is copied up front (in startAlloc), so it only needs to stay valid
  // until the first suspension point.
  //
  // Implemented as startAlloc() + AllocHandle::wait().
  CoTryTask<DmaAllocResult> alloc(std::span<const uint32_t> sizes, std::optional<Duration> timeout = std::nullopt);

  // Result of startAlloc(): either the allocation completed synchronously
  // (ready(), fetch it with take()) or it is pending (co_await wait() exactly
  // once). RAII: dropping a handle frees an untaken ready result and rolls back
  // a pending reservation (including unlinking a queued waiter). Move-only.
  class AllocHandle {
   public:
    ~AllocHandle();
    AllocHandle(AllocHandle &&o) noexcept;
    AllocHandle &operator=(AllocHandle &&o) noexcept;

    // True when startAlloc completed the allocation without any suspension point.
    bool ready() const { return pending_ == nullptr; }
    // Valid iff ready(): moves the result out; the handle becomes inert.
    DmaAllocResult take();
    // Valid iff !ready(): runs the slow path (queue wait, chunk materialization).
    // Consumes the handle state — call at most once and co_await the returned
    // task (dropping it unawaited leaks a queued waiter). Same errors as alloc().
    CoTryTask<DmaAllocResult> wait();

   private:
    friend class DmaPoolAllocator;
    AllocHandle(DmaAllocResult result, DmaPoolAllocator &pool);
    AllocHandle(std::unique_ptr<PendingState> st, DmaPoolAllocator &pool);
    void reset();

    DmaPoolAllocator *pool_ = nullptr;
    DmaAllocResult result_;
    std::unique_ptr<PendingState> pending_;
  };

  // Admission phase of alloc() — synchronous, one mutex acquisition, never
  // suspends. When the pool is warm (no queued waiters, quota fits and every
  // placement lands on an already-materialized chunk) the allocation completes
  // here and the returned handle is ready(); callers driven by a batch
  // collector can then skip the Blocked/Resumed round-trip entirely. Otherwise
  // the handle is pending and wait() continues where startAlloc left off.
  Result<AllocHandle> startAlloc(std::span<const uint32_t> sizes, std::optional<Duration> timeout = std::nullopt);

  // Free an allocation returned by alloc(). The DmaAllocResult must be passed
  // back unchanged — this guarantees that all blocks carved by the same alloc()
  // are freed atomically. Safe to call concurrently with alloc().
  void free(const DmaAllocResult &result);

  // Consistent snapshot under the pool lock.
  Stats stats() const;

  // Suppress DFATAL aborts during unit tests.
  static void setTestMode(bool v) { sTestMode_ = v; }

  // Sum of all requested block sizes. alloc() caps a request's total at
  // chunk_bytes, so the sum always fits in uint64_t (and in fact in uint32_t).
  static uint64_t totalBytes(std::span<const uint32_t> sizes) {
    uint64_t t = 0;
    for (uint32_t s : sizes) t += s;
    return t;
  }

  struct CoalescedSizes {
    std::vector<uint32_t> merged;   // sizes for tryAdmit (fewer than input if coalesced)
    std::vector<uint32_t> groupOf;  // groupOf[i] = index into merged for original sizes[i]
  };

  // Merge small entries (≤ 2*coalesce_bytes) into groups of ≥ coalesce_bytes.
  // Two-pass: large entries pass through individually, small entries are pooled
  // and greedily batched. Returns CoalescedSizes with the merged list and the
  // per-original-entry group assignment.
  // When coalesce_bytes is zero, merged == sizes and groupOf == [0,1,2,…].
  static CoalescedSizes coalesceSizes(std::span<const uint32_t> sizes, uint32_t coalesce_bytes);

 private:
  // One RDMA-registered region of chunk_bytes, carved into extents.
  //
  // Lifecycle: kCreating --materialize ok--> kActive / kEmpty (owner)
  //            kCreating --materialize fail--> kFailed --last extent returned--> erased
  //            kActive <-> kEmpty (first placement / last extent returned)
  //            kEmpty --decay timeout--> destroyed (tick)
  //
  // Invariants (under mu_):
  //  - freeByOffset and freeBySize mirror the same free-extent set; adjacent
  //    free extents are always merged eagerly (mergeInsert).
  //  - Free extents and live extents exactly partition [0, chunk_bytes).
  //  - freeBytes == sum of free extents; largestRun == longest free extent (0 if none).
  //  - buf is valid iff the chunk has materialized (kActive / kEmpty).
  class Chunk {
   public:
    enum class State { kCreating, kActive, kEmpty, kFailed };

    Chunk(uint64_t id, uint32_t chunkBytes);

    static std::unique_ptr<Chunk> create(uint64_t id, uint32_t chunkBytes) {
      return std::make_unique<Chunk>(id, chunkBytes);
    }

    // Returns {offset, actual_bytes}. With min_extent_bytes > 0, actual_bytes
    // may exceed `bytes` if the free-extent remainder was < min_extent_bytes
    // (absorbed to avoid a useless tiny free block).
    std::pair<uint32_t, uint32_t> alloc(uint32_t bytes, uint32_t min_extent_bytes = 0);
    // Returns false if [byteOff, byteOff+bytes) is not a currently-live extent
    // (double free / overlap), detected from the free-index neighbors without any
    // extra lookup; on false the index is left untouched.
    bool mergeExtent(uint32_t byteOff, uint32_t bytes);

    void markEmpty() {
      state.store(State::kEmpty);
      emptySince = SteadyClock::now();
    }

    Result<Void> materialize();

    void destroy() { buf = net::RDMABuf{}; }

   private:
    friend class DmaPoolAllocator;

    uint64_t id = 0;  // stable identifier, never reused
    uint32_t capacity_ = 0;
    net::RDMABuf buf;
    uint32_t freeBytes = 0;
    uint32_t largestRun = 0;
    // State writes happen under mu_. Lock-free reads in alloc() Phase 3 are
    // sequenced via Baton (post/await) — the store happens before the post,
    // so any reader that observed kActive/kFailed through the Baton sees the
    // final `buf`.
    std::atomic<State> state{State::kCreating};
    SteadyClock::time_point emptySince{};  // valid while kEmpty; cleared on transition to kActive
    folly::coro::Baton materializeBaton;   // posted once materialization succeeded or failed

    // Free extent index (out-of-band metadata)
    std::map<uint32_t, uint32_t> freeByOffset;           // offset -> length (bytes)
    std::set<std::pair<uint32_t, uint32_t>> freeBySize;  // (length, offset)

    ALL_FRIEND_TESTS();
  };

  // Resources reserved for one request by tryAdmit: when a Reservation is handed
  // over, the quota is already charged and all extents are already carved.
  struct Reservation {
    // One carved extent. Each placement carries its own size, since a single
    // request may mix block sizes (rollback releases each by its own length).
    struct Placement {
      Chunk *chunk = nullptr;
      uint32_t offset = 0;
      uint32_t bytes = 0;
    };
    std::vector<Placement> placements;
    std::vector<Chunk *> spawned;  // placeholder chunks owned by this request
  };

  // Wait-queue node living on the waiting alloc()'s coroutine frame.
  // Unlinked exactly once under mu_: by the granter (granted = true), by the
  // cancellation callback (timeout), or by stop().
  // Non-movable: once linked into the wait queue the address must remain stable.
  struct Waiter : folly::NonCopyableNonMovable {
    folly::coro::Baton baton;
    std::vector<uint32_t> sizes;  // per-block sizes (after coalescing); owned copy
    Reservation rsv;
    std::atomic<bool> granted{false};       // true after drain() transfers reservation; safe to read after baton
    SteadyClock::time_point enqueueTime{};  // set when linked into waitQ_
    folly::SafeIntrusiveListHook hook;

    explicit Waiter(std::vector<uint32_t> sizes)
        : sizes(std::move(sizes)) {}
  };

  // Total mapped bytes. Counts kCreating placeholders and kFailed chunks too —
  // conservative on purpose. Requires mu_ held (called only internally by
  // stats/tryAdmit/sampleMetrics).
  uint64_t mappedBytes() const { return chunks_.size() * (uint64_t)chunkBytes_; }

  // Effective cap clamped to at least chunk_bytes, so the pool always has room for one chunk.
  // Tick-latched snapshot of cap_bytes; refreshed only in tick().
  uint64_t effectiveCapBytes() const { return effectiveCapBytes_.load(std::memory_order_relaxed); }

  // Admission quota: cap minus fragmentation headroom, but never below
  // one chunk so that a single block of up to chunk_bytes stays admissible.
  // Tick-latched snapshot; refreshed only in tick().
  uint64_t admitCapBytes() const { return admitCapBytes_.load(std::memory_order_relaxed); }

  // All private methods below require mu_ held (no co_await inside them).
  // The co_await boundary is only in alloc() itself, which explicitly
  // unlocks/re-locks mu_ around every suspension point.

  // alloc() phases
  CoTask<void> waitForGrant(Waiter &w, std::optional<Duration> timeout);  // lock-free, called with mu_ released
  // Continuation of startAlloc for a pending handle: queue wait, chunk
  // materialization (Phase 2/3), result building.
  CoTryTask<DmaAllocResult> finishAlloc(std::unique_ptr<PendingState> st);
  // Roll back a pending allocation whose handle was dropped without wait().
  void cancelPending(std::unique_ptr<PendingState> st);
  // Build the caller-visible result from a fully-materialized reservation.
  // Lock-free: the reservation's live extents pin every referenced chunk, and
  // chunk buffers are immutable once active.
  static DmaAllocResult buildResult(std::span<const uint32_t> sizes, const CoalescedSizes &cs, const Reservation &rsv);

  // Admission & placement — all require mu_ held
  bool tryAdmit(std::span<const uint32_t> sizes, Reservation &rsv);
  Chunk *pickChunk(uint32_t bytes);
  void undoReservation(Reservation &rsv);
  void rollbackAll(Reservation &rsv);

  // Extent release & chunk state — require mu_ held
  uint32_t releaseExtent(Chunk *c, uint32_t offset, uint32_t bytes);
  void onChunkFullyFree(Chunk *c);
  void freeBlocks(std::span<const DmaBlock> blocks);  // requires mu_ held

  // Wait queue — require mu_ held
  void drain();

  // Tick-latched geometry — require mu_ held (constructor exempt: pre-concurrency)
  bool refreshGeometryLocked();  // snapshot caps from config; returns true if either changed

  // Chunk lifecycle — require mu_ held
  Chunk *createPlaceholderChunk();

  // Background decay & metrics sampling
  void tick();
  void sampleMetrics();

  const DmaPoolAllocatorConfig &config_;
  // Admission geometry. chunkBytes_ is frozen at construction; the two caps
  // are tick-latched snapshots of config, refreshed only in tick(). Atomic
  // because the alloc() entry check reads them lock-free while tick() writes them.
  uint32_t chunkBytes_ = 0;
  std::atomic<uint64_t> effectiveCapBytes_{0};
  std::atomic<uint64_t> admitCapBytes_{0};
  mutable std::mutex mu_;
  folly::CountedIntrusiveList<Waiter, &Waiter::hook> waitQ_;  // strict-FIFO wait queue
  std::map<uint64_t, std::unique_ptr<Chunk>> chunks_;

  uint64_t allocBytes_ = 0;               // admitted bytes (incl. granted-but-not-yet-woken)
  std::atomic<uint64_t> nextChunkId_{0};  // monotonically increasing chunk id, never reused
  std::atomic<bool> stopping_{false};

  std::unique_ptr<BackgroundRunner> bgRunner_;

  static bool sTestMode_;

  ALL_FRIEND_TESTS();
};

#undef ALL_FRIEND_TESTS

}  // namespace hf3fs::storage::client::blob
