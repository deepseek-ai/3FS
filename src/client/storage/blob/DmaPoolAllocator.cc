#include "client/storage/blob/DmaPoolAllocator.h"

#include <algorithm>
#include <folly/CancellationToken.h>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Result.h>
#include <folly/experimental/coro/Timeout.h>
#include <folly/logging/xlog.h>
#include <limits>

#include "client/storage/StorageClient.h"

namespace hf3fs::storage::client::blob {

bool DmaPoolAllocator::sTestMode_ = false;

namespace {
// State metrics — sampled periodically in tick()
monitor::ValueRecorder dma_live_bytes{"blob_client.dma_pool.live_bytes"};
monitor::ValueRecorder dma_mapped_bytes{"blob_client.dma_pool.mapped_bytes"};
monitor::ValueRecorder dma_pool_utilization_pct{"blob_client.dma_pool.pool_utilization_pct"};
monitor::ValueRecorder dma_bloat_factor_pct{"blob_client.dma_pool.bloat_factor_pct"};
monitor::ValueRecorder dma_waiters{"blob_client.dma_pool.waiters"};
monitor::ValueRecorder dma_wait_head_seconds{"blob_client.dma_pool.wait_head_seconds"};

// Event counters
monitor::CountRecorder dma_alloc_requests{"blob_client.dma_pool.alloc_requests", true};
monitor::CountRecorder dma_alloc_timeout{"blob_client.dma_pool.alloc_timeout", true};
monitor::CountRecorder dma_alloc_failed{"blob_client.dma_pool.alloc_failed", true};  // chunk materialization failed

// Latency
monitor::LatencyRecorder dma_alloc_latency{"blob_client.dma_pool.alloc_latency"};
monitor::DistributionRecorder dma_alloc_size{"blob_client.dma_pool.alloc_size"};
}  // namespace

// Internal-corruption assert: aborts in debug builds, logs in release builds.
// Unit tests silence it (setTestMode) to exercise these paths without dying.
#define DMA_DFATAL(...)                          \
  do {                                           \
    if (!sTestMode_) XLOGF(DFATAL, __VA_ARGS__); \
  } while (0)

storage::client::IOBuffer DmaBlock::asIOBuffer() const { return storage::client::IOBuffer(buf_); }

DmaPoolAllocator::DmaPoolAllocator(const DmaPoolAllocatorConfig &config)
    : config_(config),
      chunkBytes_(static_cast<uint32_t>(config_.chunk_bytes())) {
  XLOGF_IF(FATAL,
           config_.chunk_bytes() != chunkBytes_,
           "chunk_bytes {} does not fit in uint32_t (truncated to {})",
           config_.chunk_bytes(),
           chunkBytes_);
  refreshGeometryLocked();  // seed effectiveCapBytes_/admitCapBytes_; safe before any concurrent use
}

DmaPoolAllocator::~DmaPoolAllocator() { folly::coro::blockingWait(stop()); }

CoTryTask<void> DmaPoolAllocator::start(folly::Executor::KeepAlive<> executor) {
  // Runs before any concurrent use of the allocator; no locking needed here.
  if (config_.chunk_bytes() == 0 || config_.chunk_bytes() > std::numeric_limits<uint32_t>::max()) {
    co_return MAKE_ERROR_F(StatusCode::kInvalidConfig,
                           "dma_pool: chunk_bytes {} must be positive and fit in uint32_t",
                           config_.chunk_bytes());
  }
  if (executor) {
    bgRunner_ = std::make_unique<BackgroundRunner>(executor);
    bgRunner_->start(
        "DmaPoolTick",
        [this]() -> CoTask<void> {
          tick();
          co_return;
        },
        config_.tick_interval_getter());
  }
  co_return Void{};
}

CoTask<void> DmaPoolAllocator::stop() {
  // Contract (see header): no alloc()/free() in flight and no live blocks by now.
  // Waiters found here are a caller bug; wake them so they fail fast instead of hanging.
  {
    std::lock_guard lock(mu_);
    stopping_ = true;
    if (!waitQ_.empty()) DMA_DFATAL("dma_pool: stop called with {} waiters still queued", waitQ_.size());
    if (allocBytes_ > 0) DMA_DFATAL("dma_pool: stop called with {} alloc bytes still live", allocBytes_);
    while (!waitQ_.empty()) {
      auto &w = waitQ_.front();
      waitQ_.pop_front();
      w.baton.post();
    }
  }
  if (bgRunner_) {
    co_await bgRunner_->stopAll();
    bgRunner_.reset();
  }
}

// coalesceSizes: two-pass. Pass 1 emits large entries (> 2*coalesce_bytes)
// directly and pools the rest. Pass 2 greedily batches the pooled small entries
// into groups of ≥ coalesce_bytes.
//
// Returns {merged, groupOf}. groupOf[i] is the index into `merged` that the
// i-th original size was assigned to, so the result builder can splice placements
// back into per-size DmaBlocks without reconstructing the mapping.
DmaPoolAllocator::CoalescedSizes DmaPoolAllocator::coalesceSizes(std::span<const uint32_t> sizes,
                                                                 uint32_t coalesce_bytes) {
  if (coalesce_bytes == 0) {
    CoalescedSizes r;
    r.merged.assign(sizes.begin(), sizes.end());
    r.groupOf.resize(sizes.size());
    for (size_t i = 0; i < r.groupOf.size(); ++i) r.groupOf[i] = static_cast<uint32_t>(i);
    return r;
  }
  const uint32_t largeThreshold = 2 * coalesce_bytes;

  // Pass 1: emit large entries, collect small ones with their original positions.
  CoalescedSizes r;
  r.groupOf.resize(sizes.size());
  struct SmallEntry {
    uint32_t origIdx;
    uint32_t size;
  };
  std::vector<SmallEntry> smalls;
  for (size_t i = 0; i < sizes.size(); ++i) {
    uint32_t s = sizes[i];
    if (s > largeThreshold) {
      r.groupOf[i] = static_cast<uint32_t>(r.merged.size());
      r.merged.push_back(s);
    } else {
      smalls.push_back({static_cast<uint32_t>(i), s});
    }
  }

  // Pass 2: batch small entries greedily. Emit a group only when acc reaches
  // coalesce_bytes; defer the trailing remainder to avoid small tail fragments.
  uint32_t acc = 0;
  size_t batchStart = 0;
  for (size_t j = 0; j < smalls.size(); ++j) {
    acc += smalls[j].size;
    if (acc >= coalesce_bytes) {
      uint32_t groupIdx = static_cast<uint32_t>(r.merged.size());
      r.merged.push_back(acc);
      for (size_t k = batchStart; k <= j; ++k) {
        r.groupOf[smalls[k].origIdx] = groupIdx;
      }
      acc = 0;
      batchStart = j + 1;
    }
  }

  // Trailing remainder: if it can fold into the previous group without exceeding
  // 2*coalesce_bytes (the "small" threshold from Pass 1), merge it in to avoid a
  // tiny lone group. Otherwise emit as a new group.
  if (acc > 0) {
    if (!r.merged.empty() && r.merged.back() + acc <= 2 * coalesce_bytes) {
      r.merged.back() += acc;
      uint32_t tailGroupIdx = static_cast<uint32_t>(r.merged.size() - 1);
      for (size_t k = batchStart; k < smalls.size(); ++k) {
        r.groupOf[smalls[k].origIdx] = tailGroupIdx;
      }
    } else {
      uint32_t groupIdx = static_cast<uint32_t>(r.merged.size());
      r.merged.push_back(acc);
      for (size_t k = batchStart; k < smalls.size(); ++k) {
        r.groupOf[smalls[k].origIdx] = groupIdx;
      }
    }
  }
  return r;
}

// Continuation state of a pending startAlloc(): everything finishAlloc needs
// after the synchronous admission phase. Heap-allocated behind AllocHandle so
// the intrusive Waiter address stays stable while the handle moves around.
struct DmaPoolAllocator::PendingState {
  std::vector<uint32_t> sizes;  // owned copy of the caller's sizes
  CoalescedSizes cs;
  std::optional<Duration> timeout;
  SteadyClock::time_point allocBegin;
  Reservation rsv;               // filled iff admitted directly in startAlloc
  std::optional<Waiter> waiter;  // engaged iff queued in startAlloc
};

// startAlloc (Phase 1): admission under one lock acquisition, no suspension.
// mu_ is never held across anything slow; the fast path builds the result
// lock-free like alloc() always did.
Result<DmaPoolAllocator::AllocHandle> DmaPoolAllocator::startAlloc(std::span<const uint32_t> sizes,
                                                                   std::optional<Duration> timeout) {
  if (sizes.empty()) {
    return makeError(StatusCode::kInvalidArg);
  }
  uint64_t total = 0;
  for (uint32_t s : sizes) {
    if (s == 0) {
      return makeError(StatusCode::kInvalidArg);
    }
    total += s;
  }
  // A single request must fit within one chunk's worth of bytes. This bounds the
  // whole request to chunk_bytes, which (since both caps are clamped to ≥
  // chunk_bytes) guarantees an empty pool can always satisfy it in one fresh
  // chunk — both on quota and placement. So there is no "never satisfiable"
  // outcome to reject up front, and the wait-queue head always converges.
  if (total > chunkBytes_) {
    XLOGF(ERR, "dma_pool: requested total {} bytes exceeds chunk_bytes {}", total, chunkBytes_);
    return MAKE_ERROR_F(StatusCode::kInvalidArg, "total {} bytes > chunk_bytes {}", total, chunkBytes_);
  }
  const auto totalBytes = total;

  auto st = std::make_unique<PendingState>();
  st->allocBegin = SteadyClock::now();
  st->timeout = timeout;
  st->sizes.assign(sizes.begin(), sizes.end());
  // Coalesce small entries: internally batch into fewer extent allocations.
  // tryAdmit sees `merged`; the result builder later slices placements back to
  // per-size DmaBlocks using `groupOf` to map each original size to its placement.
  st->cs = coalesceSizes(st->sizes, config_.coalesce_bytes());

  {
    std::lock_guard g(mu_);
    if (stopping_) {
      dma_alloc_latency.addSample(SteadyClock::now() - st->allocBegin);
      return makeError(StorageClientCode::kMemoryError, "allocator is stopping");
    }
    if (!waitQ_.empty() || !tryAdmit(st->cs.merged, st->rsv)) {
      if (allocBytes_ == 0) {
        DMA_DFATAL(
            "pool is completely free but tryAdmit failed for {} blocks ({} bytes) — request is geometrically "
            "impossible",
            st->cs.merged.size(),
            totalBytes);
        dma_alloc_latency.addSample(SteadyClock::now() - st->allocBegin);
        return MAKE_ERROR_F(StorageClientCode::kMemoryError,
                            "dma_pool: {} blocks ({} bytes) unsatisfiable despite empty pool",
                            st->cs.merged.size(),
                            totalBytes);
      }
      auto &w = st->waiter.emplace(st->cs.merged);  // copy: cs.merged is still needed by the result builder
      w.enqueueTime = SteadyClock::now();
      waitQ_.push_back(w);
      return AllocHandle(std::move(st), *this);
    }
    // Admitted directly. Ready only if no chunk work remains: spawned
    // placeholders need slow materialization and kCreating placements suspend
    // on another request's baton — both continue in finishAlloc.
    bool needsChunkWork = !st->rsv.spawned.empty();
    for (auto &p : st->rsv.placements) {
      if (needsChunkWork) break;
      needsChunkWork = p.chunk->state.load() != Chunk::State::kActive;
    }
    if (needsChunkWork) {
      return AllocHandle(std::move(st), *this);
    }
  }

  auto result = buildResult(st->sizes, st->cs, st->rsv);
  dma_alloc_requests.addSample(1);
  dma_alloc_latency.addSample(SteadyClock::now() - st->allocBegin);
  return AllocHandle(std::move(result), *this);
}

// finishAlloc (Phases 2-3): continuation for a pending handle. mu_ is never
// held across co_await — every suspension point is guarded by explicit
// unlock/relock so no coroutine can deadlock on its own thread.
CoTryTask<DmaAllocResult> DmaPoolAllocator::finishAlloc(std::unique_ptr<PendingState> st) {
  SCOPE_EXIT { dma_alloc_latency.addSample(SteadyClock::now() - st->allocBegin); };

  if (st->waiter) {
    auto &waiter = *st->waiter;
    co_await waitForGrant(waiter, st->timeout);
    if (!waiter.granted.load()) {
      std::lock_guard g(mu_);
      // Defensive, pairs with the DFATAL in waitForGrant: if an unexpected
      // exception path returned while we are still linked, unlink here; and if
      // a racing drain() granted us in the meantime, return the reservation
      // instead of leaking it.
      if (waiter.hook.is_linked()) {
        waitQ_.erase(waitQ_.iterator_to(waiter));
      }
      if (waiter.granted.load()) {
        rollbackAll(waiter.rsv);
      }
      drain();
      if (stopping_) {
        co_return makeError(StorageClientCode::kMemoryError, "allocator is stopping");
      }
      dma_alloc_timeout.addSample(1);
      co_return makeError(StorageClientCode::kTimeout, "dma_pool: alloc wait timed out");
    }
    st->rsv = std::move(waiter.rsv);  // rsv filled by drain() before baton.post(), visible without lock
  }
  auto &rsv = st->rsv;

  // --- Phase 2: materialize own placeholder chunks ---
  for (auto *c : rsv.spawned) {
    auto result = c->materialize();  // slow, lock-free
    if (!result) {
      std::lock_guard g(mu_);
      c->state.store(Chunk::State::kFailed);
      rollbackAll(rsv);
      dma_alloc_failed.addSample(1);
      co_return makeError(result.error());
    }
    {
      std::lock_guard g(mu_);
      // Our own extents are still held — freeBytes can never be chunk_bytes.
      XLOGF_IF(FATAL,
               c->freeBytes == chunkBytes_,
               "chunk {} fully free at materialize time — our extents should still be held",
               c->id);
      // Publish c->buf for lock-free reads in Phase 3.
      c->state.store(Chunk::State::kActive);
    }
    c->materializeBaton.post();  // waiters blocked on the baton get ordering from post/await
  }

  // --- Phase 3: wait for chunks other requests are responsible for ---
  for (auto &p : rsv.placements) {
    auto *c = p.chunk;
    // Check materialization outcome published by Phase 2 / rollbackAll.
    if (c->state.load() == Chunk::State::kCreating) {
      co_await c->materializeBaton;  // baton post happens after state is finalized
      auto s = c->state.load();
      XLOGF_IF(FATAL,
               s != Chunk::State::kActive && s != Chunk::State::kFailed,
               "chunk {} state is {} after materializeBaton — expected kActive or kFailed",
               c->id,
               (int)s);
    }
    if (c->state.load() == Chunk::State::kFailed) {
      std::lock_guard g(mu_);
      rollbackAll(rsv);
      dma_alloc_failed.addSample(1);
      co_return MAKE_ERROR_F(StorageClientCode::kMemoryError, "chunk {} materialization failed", c->id);
    }
  }

  auto allocResult = buildResult(st->sizes, st->cs, rsv);
  dma_alloc_requests.addSample(1);
  co_return allocResult;
}

// buildResult: slice a fully-materialized reservation into the caller-visible
// blocks.
// bufs: one RDMABuf per original size (sliced from coalesced placements).
// freeHandle: one DmaBlock per merged placement — the actual extents to free.
// The caller gets N bufs (one per size) and frees all at once via freeHandle.
DmaAllocResult DmaPoolAllocator::buildResult(std::span<const uint32_t> sizes,
                                             const CoalescedSizes &cs,
                                             const Reservation &rsv) {
  auto &merged = cs.merged;
  auto &groupOf = cs.groupOf;
  const size_t nGroups = merged.size();
  std::vector<uint32_t> groupOff(nGroups, 0);
  std::vector<size_t> lastInGroup(nGroups, 0);
  for (size_t i = 0; i < sizes.size(); ++i) lastInGroup[groupOf[i]] = i;

  DmaAllocResult allocResult;
  allocResult.bufs.reserve(sizes.size());
  allocResult.freeHandle.reserve(nGroups);

  for (size_t i = 0; i < sizes.size(); ++i) {
    uint32_t g = groupOf[i];
    XLOGF_IF(FATAL, g >= nGroups, "groupOf[{}]={} out of range ({})", i, g, nGroups);
    auto &p = rsv.placements[g];
    uint32_t sz = sizes[i];
    if (i == lastInGroup[g]) sz += p.bytes - merged[g];  // fold absorbed slack into last buf
    allocResult.bufs.push_back(p.chunk->buf.subrange(p.offset + groupOff[g], sz));
    groupOff[g] += sizes[i];
    dma_alloc_size.addSample(sz);
  }

  // Build freeHandle from placements: one block per merged group.
  for (auto &p : rsv.placements) {
    DmaBlock blk;
    blk.buf_ = p.chunk->buf.subrange(p.offset, p.bytes);
    blk.addr = blk.buf_.ptr();
    blk.bytes = p.bytes;
    blk.chunkId = p.chunk->id;
    blk.byteOff = p.offset;
    allocResult.freeHandle.push_back(std::move(blk));
  }
  return allocResult;
}

// cancelPending: roll back a pending allocation whose handle was dropped
// without awaiting wait(). Mirrors the timeout cleanup in finishAlloc: unlink
// the waiter if still queued, otherwise return the (possibly just-granted)
// reservation.
void DmaPoolAllocator::cancelPending(std::unique_ptr<PendingState> st) {
  std::lock_guard g(mu_);
  if (st->waiter) {
    if (st->waiter->hook.is_linked()) {
      waitQ_.erase(waitQ_.iterator_to(*st->waiter));
    }
    if (st->waiter->granted.load()) {
      rollbackAll(st->waiter->rsv);
    }
  } else {
    rollbackAll(st->rsv);
  }
  drain();
}

// alloc: allocate one block per entry in `sizes`, all or nothing.
CoTryTask<DmaAllocResult> DmaPoolAllocator::alloc(std::span<const uint32_t> sizes, std::optional<Duration> timeout) {
  auto handle = startAlloc(sizes, timeout);
  CO_RETURN_ON_ERROR(handle);
  if (handle->ready()) {
    co_return handle->take();
  }
  co_return co_await handle->wait();
}

// tryAdmit: quota + placement, all-or-nothing. Any shortfall undoes the
// partial reservation exactly; no side effects escape a failed attempt.
// Since alloc() bounds a request's total to chunk_bytes and both caps are clamped
// to ≥ chunk_bytes, this is guaranteed to succeed against a completely empty pool,
// so the wait-queue head always converges.
bool DmaPoolAllocator::tryAdmit(std::span<const uint32_t> sizes, Reservation &rsv) {
  const uint64_t total = totalBytes(sizes);
  if (allocBytes_ + total > admitCapBytes()) {
    return false;
  }

  const uint32_t minExt = config_.min_extent_bytes();
  Chunk *c = nullptr;
  uint64_t actualTotal = 0;
  for (uint32_t bytes : sizes) {
    // Reuse the last chunk while it can still fit `bytes`, avoiding a full
    // pickChunk scan (O(num_chunks)) for every block.
    if (!c || c->largestRun < bytes) {
      c = pickChunk(bytes);
    }
    if (!c) {
      if (mappedBytes() + chunkBytes_ > effectiveCapBytes()) {
        undoReservation(rsv);
        return false;
      }
      c = createPlaceholderChunk();
      rsv.spawned.push_back(c);
    }
    auto [off, actual] = c->alloc(bytes, minExt);
    rsv.placements.push_back({c, off, actual});
    actualTotal += actual;
  }

  allocBytes_ += actualTotal;
  return true;
}

// undoReservation: exact rollback of a partial tryAdmit (quota was not charged yet).
void DmaPoolAllocator::undoReservation(Reservation &rsv) {
  for (auto &p : rsv.placements) {
    releaseExtent(p.chunk, p.offset, p.bytes);
  }
  rsv.placements.clear();

  for (auto *c : rsv.spawned) {
    XLOGF_IF(FATAL, c->freeBytes != chunkBytes_, "spawned chunk {} not free on undo", c->id);
    chunks_.erase(c->id);
  }
  rsv.spawned.clear();
}

// rollbackAll: called AFTER quota has been charged by tryAdmit. Releases
// placements to the free index, marks spawned chunks Failed (waking any
// waiters blocked on their Baton), releases the quota, and calls drain() to
// wake the next waiter. Used by: alloc() after materialization failure or
// timeout/cancellation, and by stop() to clean up a waiter that was still
// queued after the caller violated the shutdown contract.
//
// undoReservation: called DURING tryAdmit when a partial reservation cannot
// be completed — quota has NOT been charged yet (allocBytes_ not incremented),
// so only placements and spawned chunks need to be cleaned up. No drain()
// needed because the global state is unchanged from the caller's perspective.
// rollbackAll: release all resources in a reservation and cascade wakeups.
// Computes the actual reserved bytes from placements (p.bytes may exceed the
// requested sizes due to min_extent_bytes absorption), so allocBytes_ stays
// accurate even when absorption occurred.
void DmaPoolAllocator::rollbackAll(Reservation &rsv) {
  // Own placeholder chunks: mark failed and wake reservers so they roll back.
  for (auto *c : rsv.spawned) {
    if (c->state.load() == Chunk::State::kCreating) c->state.store(Chunk::State::kFailed);
    if (c->state.load() == Chunk::State::kFailed) c->materializeBaton.post();
  }
  rsv.spawned.clear();

  uint64_t actualReserved = 0;
  for (auto &p : rsv.placements) {
    actualReserved += p.bytes;
    releaseExtent(p.chunk, p.offset, p.bytes);
  }
  rsv.placements.clear();

  XLOGF_IF(FATAL,
           actualReserved > allocBytes_,
           "rollbackAll: reserved {} bytes (actual) but allocBytes_ is only {}",
           actualReserved,
           allocBytes_);
  allocBytes_ -= actualReserved;
  drain();
}

// pickChunk: single-pass, priority Active (fullest first) > Creating
// (fullest first) > Empty (always lowest priority, newest first).
DmaPoolAllocator::Chunk *DmaPoolAllocator::pickChunk(uint32_t bytes) {
  Chunk *best = nullptr;
  for (auto &[_, c] : chunks_) {
    auto s = c->state.load();
    if (s == Chunk::State::kFailed) continue;
    if (c->largestRun < bytes) continue;
    if (!best) {
      best = c.get();
      continue;
    }
    auto bestState = best->state.load();
    auto prio = [](Chunk::State s) -> int {
      return s == Chunk::State::kActive ? 0 : s == Chunk::State::kCreating ? 1 : 2;
    };
    int pBest = prio(bestState), pCur = prio(s);
    if (pCur < pBest) {
      best = c.get();
    } else if (pCur == pBest) {
      if (s == Chunk::State::kEmpty) {
        if (c->emptySince > best->emptySince) best = c.get();  // newest first
      } else {
        if (c->freeBytes < best->freeBytes) best = c.get();  // fullest first
      }
    }
  }

  if (best && best->state.load() == Chunk::State::kEmpty) {
    XLOGF_IF(FATAL,
             best->largestRun < bytes,
             "pickChunk: empty chunk {} largestRun {} < {}",
             best->id,
             best->largestRun,
             bytes);
    best->state.store(Chunk::State::kActive);
    best->emptySince = SteadyClock::time_point{};
  }

  return best;
}

// ---- Chunk methods ----------------------------------------------------------

DmaPoolAllocator::Chunk::Chunk(uint64_t id_, uint32_t chunkBytes)
    : id(id_),
      capacity_(chunkBytes),
      freeBytes(chunkBytes),
      largestRun(chunkBytes) {
  freeByOffset[0] = chunkBytes;
  freeBySize.insert({chunkBytes, 0});
}

// Best-fit extent allocation from free lists. Returns {offset, actual_bytes}.
// With min_extent_bytes > 0, absorbs remainders smaller than min_extent_bytes.
std::pair<uint32_t, uint32_t> DmaPoolAllocator::Chunk::alloc(uint32_t bytes, uint32_t min_extent_bytes) {
  auto it = freeBySize.lower_bound({bytes, 0});
  XLOGF_IF(FATAL, it == freeBySize.end(), "no suitable extent in chunk {}", id);

  auto [length, offset] = *it;
  freeBySize.erase(it);
  auto erasedOffset = freeByOffset.erase(offset);
  XLOGF_IF(FATAL, erasedOffset != 1, "freeByOffset missing offset {} in chunk {}", offset, id);

  uint32_t actual = bytes;
  if (uint32_t remain = length - bytes; remain > 0) {
    if (min_extent_bytes > 0 && remain < min_extent_bytes) {
      actual = length;  // absorb the tiny remainder
    } else {
      uint32_t remOffset = offset + bytes;
      freeByOffset[remOffset] = remain;
      freeBySize.insert({remain, remOffset});
    }
  }

  freeBytes -= actual;
  largestRun = freeBySize.empty() ? 0 : freeBySize.rbegin()->first;

  return {offset, actual};
}

// Insert a freed extent, eagerly merging with adjacent free neighbors.
// Returns false (leaving the index untouched) when the extent is not currently
// live — a double free or an overlap with an existing free extent. Both checks
// read off the same neighbors we already need for coalescing, so detection adds
// no extra lookup.
bool DmaPoolAllocator::Chunk::mergeExtent(uint32_t byteOff, uint32_t bytes) {
  // rightIt: first free extent starting at or after byteOff.
  auto rightIt = freeByOffset.lower_bound(byteOff);

  // A live extent can never reach into a free extent. So rightIt (if any) must
  // start at or after byteOff+bytes: rightIt->first == byteOff is an exact double
  // free, and byteOff < rightIt->first < byteOff+bytes is an overlap.
  if (rightIt != freeByOffset.end() && rightIt->first < byteOff + bytes) {
    return false;
  }
  // The preceding free extent must end at or before byteOff; ending past it means
  // byteOff falls inside an already-free extent (double free).
  const bool hasLeft = rightIt != freeByOffset.begin();
  auto leftIt = hasLeft ? std::prev(rightIt) : freeByOffset.end();
  if (hasLeft && leftIt->first + leftIt->second > byteOff) {
    return false;
  }

  uint32_t mergedStart = byteOff;
  uint32_t mergedLen = bytes;

  // Coalesce the left neighbor if it abuts byteOff.
  if (hasLeft && leftIt->first + leftIt->second == byteOff) {
    mergedStart = leftIt->first;
    mergedLen += leftIt->second;
    auto n1 = freeBySize.erase({leftIt->second, leftIt->first});
    XLOGF_IF(FATAL, n1 != 1, "freeBySize erase failed for ({}, {}) in chunk {}", leftIt->second, leftIt->first, id);
    freeByOffset.erase(leftIt);  // does not invalidate rightIt
  }
  // Coalesce the right neighbor if it abuts byteOff+bytes.
  if (rightIt != freeByOffset.end() && byteOff + bytes == rightIt->first) {
    mergedLen += rightIt->second;
    auto n1 = freeBySize.erase({rightIt->second, rightIt->first});
    XLOGF_IF(FATAL, n1 != 1, "freeBySize erase failed for ({}, {}) in chunk {}", rightIt->second, rightIt->first, id);
    freeByOffset.erase(rightIt);
  }

  freeByOffset[mergedStart] = mergedLen;
  freeBySize.insert({mergedLen, mergedStart});
  largestRun = std::max(largestRun, mergedLen);
  return true;
}

// Slow (memalign + ibv_reg_mr) — call outside mu_.
Result<Void> DmaPoolAllocator::Chunk::materialize() {
  auto newBuf = net::RDMABuf::allocate(capacity_);
  if (!newBuf) {
    return MAKE_ERROR_F(StorageClientCode::kMemoryError, "RDMABuf::allocate failed for chunk {}", id);
  }
  buf = std::move(newBuf);
  return Void{};
}

// ---- allocator extent management --------------------------------------------

// Return one live extent to the free index; advance chunk lifecycle if fully free.
// `bytes` comes from the caller (DmaBlock handle / reservation); mergeExtent
// validates it against the free index and rejects a double free without mutating
// state, in which case we leave freeBytes untouched and report 0 freed.
uint32_t DmaPoolAllocator::releaseExtent(Chunk *c, uint32_t offset, uint32_t bytes) {
  if (!c->mergeExtent(offset, bytes)) {
    DMA_DFATAL("releaseExtent: offset {} ({} bytes) in chunk {} is not a live extent (double free?)",
               offset,
               bytes,
               c->id);
    return 0;
  }
  c->freeBytes += bytes;
  if (c->freeBytes == chunkBytes_) {
    onChunkFullyFree(c);
  }
  return bytes;
}

void DmaPoolAllocator::onChunkFullyFree(Chunk *c) {
  auto s = c->state.load();
  switch (s) {
    case Chunk::State::kActive:
      c->markEmpty();
      break;
    case Chunk::State::kFailed:
      chunks_.erase(c->id);
      break;
    case Chunk::State::kCreating:
      break;
    case Chunk::State::kEmpty:
      DMA_DFATAL("chunk {} released an extent while already EMPTY", c->id);
      break;
  }
}

// free: free an entire alloc() result, holding mu_ across the batch.
void DmaPoolAllocator::free(const DmaAllocResult &result) {
  std::lock_guard lock(mu_);
  freeBlocks(result.freeHandle);
}

// --- AllocHandle ---

DmaPoolAllocator::AllocHandle::AllocHandle(DmaAllocResult result, DmaPoolAllocator &pool)
    : pool_(&pool),
      result_(std::move(result)) {}

DmaPoolAllocator::AllocHandle::AllocHandle(std::unique_ptr<PendingState> st, DmaPoolAllocator &pool)
    : pool_(&pool),
      pending_(std::move(st)) {}

DmaPoolAllocator::AllocHandle::~AllocHandle() { reset(); }

DmaPoolAllocator::AllocHandle::AllocHandle(AllocHandle &&o) noexcept
    : pool_(std::exchange(o.pool_, nullptr)),
      result_(std::move(o.result_)),
      pending_(std::move(o.pending_)) {}

DmaPoolAllocator::AllocHandle &DmaPoolAllocator::AllocHandle::operator=(AllocHandle &&o) noexcept {
  if (this != &o) {
    reset();
    pool_ = std::exchange(o.pool_, nullptr);
    result_ = std::move(o.result_);
    pending_ = std::move(o.pending_);
  }
  return *this;
}

void DmaPoolAllocator::AllocHandle::reset() {
  if (!pool_) return;
  if (pending_) {
    pool_->cancelPending(std::move(pending_));
  } else if (!result_.freeHandle.empty()) {
    pool_->free(result_);
    result_ = DmaAllocResult{};
  }
}

DmaAllocResult DmaPoolAllocator::AllocHandle::take() {
  XLOGF_IF(FATAL, pending_ != nullptr, "AllocHandle::take called on a pending handle");
  return std::move(result_);
}

CoTryTask<DmaAllocResult> DmaPoolAllocator::AllocHandle::wait() {
  XLOGF_IF(FATAL, pending_ == nullptr, "AllocHandle::wait called on a ready or consumed handle");
  // Not a coroutine: the returned task owns the pending state, so the handle
  // may be destroyed before the task is awaited.
  return pool_->finishAlloc(std::move(pending_));
}

// freeBlocks: release a list of extents. Requires mu_ held. Called from free()
// and from white-box tests that construct DmaBlocks manually.
void DmaPoolAllocator::freeBlocks(std::span<const DmaBlock> blocks) {
  uint64_t freedBytes = 0;

  for (const auto &b : blocks) {
    auto it = chunks_.find(b.chunkId);
    if (it == chunks_.end()) {
      DMA_DFATAL("free: unknown chunk {} (offset {}, {} bytes)", b.chunkId, b.byteOff, b.bytes);
      continue;
    }
    freedBytes += releaseExtent(it->second.get(), b.byteOff, b.bytes);
  }

  XLOGF_IF(FATAL, freedBytes > allocBytes_, "free: freed {} bytes but allocBytes_ is only {}", freedBytes, allocBytes_);
  allocBytes_ -= freedBytes;
  drain();
}

// --- Allocation RAII wrapper ---

Allocation::Allocation(DmaAllocResult result, DmaPoolAllocator &pool)
    : result_(std::move(result)),
      pool_(&pool) {}

Allocation::~Allocation() { reset(); }

Allocation::Allocation(Allocation &&o) noexcept
    : result_(std::move(o.result_)),
      pool_(std::exchange(o.pool_, nullptr)) {}

Allocation &Allocation::operator=(Allocation &&o) noexcept {
  if (this != &o) {
    reset();
    result_ = std::move(o.result_);
    pool_ = std::exchange(o.pool_, nullptr);
  }
  return *this;
}

void Allocation::reset() {
  if (pool_ && !result_.freeHandle.empty()) {
    pool_->free(result_);
    pool_ = nullptr;
    result_ = DmaAllocResult{};
  }
}

// drain: grant-based FIFO wakeup. Stops at the first head that cannot
// be fully admitted — strict FIFO, large requests cannot starve.
void DmaPoolAllocator::drain() {
  while (!waitQ_.empty()) {
    auto &w = waitQ_.front();
    if (!tryAdmit(w.sizes, w.rsv)) {
      if (allocBytes_ == 0) {
        DMA_DFATAL("drain: pool is completely free but can't admit head waiter ({} blocks, {} bytes) — bug?",
                   w.sizes.size(),
                   totalBytes(w.sizes));
        waitQ_.pop_front();
        w.baton.post();
        continue;
      }
      break;
    }
    w.granted.store(true);
    waitQ_.pop_front();
    w.baton.post();
  }
}

// waitForGrant: wait for baton with timeout and cancellation support.
// Called with mu_ released; the cancellation callback acquires mu_ independently.
// Returns with mu_ still released; caller re-locks and checks w.granted.
//
// `timeout` covers only the queue-wait time, not the entire alloc() call.
// nullopt means wait indefinitely; 0 means try-once (immediate timeout).
CoTask<void> DmaPoolAllocator::waitForGrant(Waiter &w, std::optional<Duration> timeout) {
  auto waitImpl = [&]() -> CoTask<void> {
    const auto &ct = co_await folly::coro::co_current_cancellation_token;
    bool cancelled = false;
    {
      folly::CancellationCallback cb{ct, [&] {
                                       {
                                         std::lock_guard g(mu_);
                                         if (!w.hook.is_linked()) return;
                                         waitQ_.erase(waitQ_.iterator_to(w));
                                         cancelled = true;
                                       }
                                       w.baton.post();
                                     }};
      co_await w.baton;
    }
    if (cancelled) {
      co_yield folly::coro::co_cancelled;
    }
  };

  if (!timeout) {
    co_await waitImpl();
    co_return;
  }
  auto timeoutDur = std::chrono::duration_cast<std::chrono::microseconds>(*timeout);
  // co_awaitTry captures any exception from timeoutNoDiscard. After this,
  // w.granted tells us: true = granted by drain(), false = timeout/cancel.
  auto result = co_await folly::coro::co_awaitTry(folly::coro::timeoutNoDiscard(waitImpl(), timeoutDur));
  if (result.hasException()) {
    auto &exc = result.exception();
    if (!exc.is_compatible_with<folly::FutureTimeout>() && !exc.is_compatible_with<folly::OperationCancelled>()) {
      DMA_DFATAL("dma_pool: waitForGrant unexpected exception: {}", exc.what().toStdString());
    }
  }
}

// createPlaceholderChunk: insert a CREATING chunk whose space is
// immediately placeable.
DmaPoolAllocator::Chunk *DmaPoolAllocator::createPlaceholderChunk() {
  uint64_t id = nextChunkId_.fetch_add(1);
  auto c = Chunk::create(id, chunkBytes_);
  Chunk *ptr = c.get();
  chunks_[ptr->id] = std::move(c);
  return ptr;
}

// refreshGeometryLocked: snapshot cap_bytes / frag_headroom_pct into the
// tick-latched caps, mirroring the construction formula. Returns true if either
// value changed. Requires mu_ held; the constructor calls it before any
// concurrent use. Relaxed stores pair with the lock-free relaxed loads in the
// alloc() entry check — the value can be momentarily stale there, but the
// tick-time drain (on a geometry change) is the backstop, so a torn read is the
// only real hazard.
bool DmaPoolAllocator::refreshGeometryLocked() {
  const uint64_t newEff = std::max<uint64_t>(config_.cap_bytes(), chunkBytes_);
  const uint64_t newAdmit = std::max<uint64_t>(newEff * (100 - config_.frag_headroom_pct()) / 100, chunkBytes_);
  const bool changed = newEff != effectiveCapBytes_.load(std::memory_order_relaxed) ||
                       newAdmit != admitCapBytes_.load(std::memory_order_relaxed);
  effectiveCapBytes_.store(newEff, std::memory_order_relaxed);
  admitCapBytes_.store(newAdmit, std::memory_order_relaxed);
  return changed;
}

// tick: refresh tick-latched geometry, drain the wait queue on a geometry
// change, decay empty chunks, and sample metrics.
//
// Geometry: cap_bytes / frag_headroom_pct are latched here. On a change we
// drain the queue — a grow may newly admit quota-blocked waiters. A shrink can
// never strand a waiter: every request is bounded to chunk_bytes, and both caps
// are clamped to ≥ chunk_bytes, so any queued request stays satisfiable.
// Absent a geometry change, decay is capacity-neutral for placement (destroying
// an empty chunk frees exactly the headroom to create one back) and every other
// unblocking event already drains at its source (free / rollbackAll / timed-out
// waiter), so no unconditional drain is needed here.
//
// Decay at most one chunk per tick to avoid thrash — a burst of frees that
// empties many chunks should not immediately unmap them all, since they may be
// reused shortly.
void DmaPoolAllocator::tick() {
  std::unique_ptr<Chunk> victim;
  {
    std::lock_guard lock(mu_);

    if (refreshGeometryLocked() && !waitQ_.empty()) {
      drain();  // a cap grow may newly admit quota-blocked waiters
    }

    const auto keepEmpty = config_.resident_empty_chunks();
    auto decayDur = config_.decay_time();
    const auto now = SteadyClock::now();

    // Count empties and find the oldest one past decay.
    size_t emptyCnt = 0;
    Chunk *oldest = nullptr;
    for (auto &[_, c] : chunks_) {
      if (c->state.load() == Chunk::State::kEmpty) {
        ++emptyCnt;
        if (!oldest || c->emptySince < oldest->emptySince) oldest = c.get();
      }
    }

    if (emptyCnt > keepEmpty && oldest && now - oldest->emptySince >= decayDur) {
      auto node = chunks_.extract(oldest->id);
      victim = std::move(node.mapped());
    }

    // Report wait time of the head waiter.
    if (!waitQ_.empty()) {
      double sec = std::chrono::duration<double>(now - waitQ_.front().enqueueTime).count();
      dma_wait_head_seconds.set(sec);
    }

    sampleMetrics();
  }

  if (victim) {
    victim->destroy();
  }
}

// sampleMetrics: snapshot pool state for monitoring. Caller holds mu_.
void DmaPoolAllocator::sampleMetrics() {
  uint64_t liveBytes = 0;
  uint64_t mappedActive = 0;

  for (auto &[_, c] : chunks_) {
    if (c->state.load() != Chunk::State::kActive) continue;
    mappedActive += chunkBytes_;
    liveBytes += chunkBytes_ - c->freeBytes;
  }

  dma_live_bytes.set(liveBytes);
  dma_mapped_bytes.set(mappedBytes());
  dma_waiters.set(waitQ_.size());

  if (mappedActive > 0) {
    dma_pool_utilization_pct.set(100.0 * liveBytes / mappedActive);
  }
  if (liveBytes > 0) {
    dma_bloat_factor_pct.set(100.0 * mappedActive / liveBytes);
  }
}

// stats: consistent snapshot under the pool lock.
DmaPoolAllocator::Stats DmaPoolAllocator::stats() const {
  std::lock_guard lock(mu_);
  Stats s;
  s.mappedBytes = mappedBytes();
  s.allocBytes = allocBytes_;
  s.waiters = waitQ_.size();

  for (auto &[_, c] : chunks_) {
    s.freeBytes += c->freeBytes;
    switch (c->state.load()) {
      case Chunk::State::kActive:
        ++s.activeChunks;
        break;
      case Chunk::State::kEmpty:
        ++s.emptyChunks;
        break;
      case Chunk::State::kCreating:
        ++s.creatingChunks;
        break;
      case Chunk::State::kFailed:
        break;
    }
  }
  return s;
}

#undef DMA_DFATAL

}  // namespace hf3fs::storage::client::blob
