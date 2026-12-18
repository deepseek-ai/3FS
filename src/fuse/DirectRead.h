#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <folly/lang/Align.h>
#include <folly/logging/xlog.h>
#include <utility>

#include "fbs/meta/Schema.h"

namespace hf3fs::fuse {

// Newer truncate versions win; equal versions keep the longer length. Unlike VersionedLength::mergeHint, a newer
// version may discard a longer old length.
inline meta::VersionedLength joinVersionedLength(meta::VersionedLength a, meta::VersionedLength b) {
  if (a.truncateVer != b.truncateVer) {
    return a.truncateVer > b.truncateVer ? a : b;
  }
  a.length = std::max(a.length, b.length);
  return a;
}

// The length direct reads zero-fill holes up to: the metadata-confirmed length, raised by the end of the writes this
// mount acknowledged at the same truncate version. A failed write does not lower it.
inline uint64_t zeroFillBound(meta::VersionedLength confirmed, meta::VersionedLength acked) {
  return acked.truncateVer == confirmed.truncateVer ? std::max(confirmed.length, acked.length) : confirmed.length;
}

// Loaded before a direct read reaches storage, in member order.
struct DirectReadSample {
  uint64_t truncateSeq = 0;
  uint64_t writesFinished = 0;
  uint64_t writesStarted = 0;
  uint64_t bound = 0;
};

// Whether no local write was in flight from the sample until after the storage read.
inline bool localWritesQuiet(const DirectReadSample &before, uint64_t writesStartedAfter) {
  return before.writesStarted == before.writesFinished && writesStartedAfter == before.writesStarted;
}

// The end of the reply to a direct read of [off, off + size) whose storage data ends at dataEnd, holes inside it
// already zeroed: bytes from dataEnd up to the returned end are zero-filled, data beyond it is dropped. The reply
// stops at the bound sampled before the read. Storage data beyond it may be a local write still in flight, landed in
// any order; only when no local write was in flight across the read can it come from another mount alone, and is
// then replied.
inline uint64_t directReadEnd(uint64_t off,
                              uint64_t size,
                              uint64_t dataEnd,
                              const DirectReadSample &before,
                              uint64_t writesStartedAfter) {
  auto end = std::min(off + size, before.bound);
  if (localWritesQuiet(before, writesStartedAfter)) {
    end = std::max(end, dataEnd);
  }
  return std::max(end, off);
}

// Lock-free state of the direct reads of an inode (FOPEN_DIRECT_IO handles, O_DIRECT and USRBIO). Every write of
// the inode updates it, so it has a cache line of its own.
// - bound: zeroFillBound() of the inode, stored under the dynamicAttr exclusive lock; readers only load it.
// - truncateSeq: advanced only by truncate(), under the IO gate held exclusively. It is odd while storage or the
//   bound may change; a direct read that sees it odd or changed reads again holding the gate shared.
// - writesStarted, writesFinished: local writes, counted before their first storage IO and after their acknowledged
//   end is in the bound. Equal counts mean no local write is in flight.
// Writers increment before sending storage or meta RPCs, and readers load after observing their effect in storage.
// The order is assumed to carry over the RPCs: the increments are sequentially consistent, RDMA doorbells and
// completion polling are fenced, and the read coroutine resumes through a synchronizing executor.
struct alignas(folly::hardware_destructive_interference_size) DirectReadState {
  std::atomic<uint64_t> bound{0};
  std::atomic<uint64_t> truncateSeq{0};
  std::atomic<uint64_t> writesStarted{0};
  std::atomic<uint64_t> writesFinished{0};

  DirectReadSample sample() const {
    DirectReadSample s;
    s.truncateSeq = truncateSeq.load(std::memory_order_acquire);
    s.writesFinished = writesFinished.load(std::memory_order_acquire);
    s.writesStarted = writesStarted.load(std::memory_order_acquire);
    s.bound = bound.load(std::memory_order_acquire);
    return s;
  }

  // The caller holds the dynamicAttr exclusive lock.
  void publish(uint64_t value) {
    if (bound.load(std::memory_order_relaxed) != value) {
      bound.store(value, std::memory_order_release);
    }
  }

  void finishWrites(uint64_t n) {
    if (!n) return;
    auto finished = writesFinished.fetch_add(n, std::memory_order_acq_rel) + n;
    auto started = writesStarted.load(std::memory_order_acquire);
    XLOGF_IF(DFATAL, finished > started, "{} local writes finished, only {} started", finished, started);
  }
};

// Brackets the changes a truncate makes to storage and the bound. The truncate holds the IO gate exclusively from
// before the guard until after end(); end() runs on destruction if not called.
class TruncateGuard {
 public:
  explicit TruncateGuard(DirectReadState &state)
      : state_(&state) {
    state.truncateSeq.fetch_add(1, std::memory_order_seq_cst);
  }
  TruncateGuard(const TruncateGuard &) = delete;
  TruncateGuard &operator=(const TruncateGuard &) = delete;
  ~TruncateGuard() { end(); }

  // Call after the new length is published to the bound.
  void end() {
    if (state_) {
      std::exchange(state_, nullptr)->truncateSeq.fetch_add(1, std::memory_order_release);
    }
  }

 private:
  DirectReadState *state_;
};

// A local write counted as started. It counts as finished on finish() or destruction, so every exit of a write path
// keeps the counts balanced.
class WriteTicket {
 public:
  WriteTicket() = default;
  WriteTicket(WriteTicket &&o) noexcept
      : state_(std::exchange(o.state_, nullptr)),
        truncateVer_(o.truncateVer_) {}
  WriteTicket &operator=(WriteTicket &&o) noexcept {
    if (this != &o) {
      finish();
      state_ = std::exchange(o.state_, nullptr);
      truncateVer_ = o.truncateVer_;
    }
    return *this;
  }
  ~WriteTicket() { finish(); }

  // Counted before the write's first storage IO.
  static WriteTicket start(DirectReadState &state, uint64_t truncateVer) {
    state.writesStarted.fetch_add(1, std::memory_order_seq_cst);
    return WriteTicket(&state, truncateVer);
  }

  explicit operator bool() const { return state_ != nullptr; }
  // The truncate version the write started at.
  uint64_t truncateVer() const { return truncateVer_; }

  // Call only after the write's acknowledged end has been published to the bound.
  void finish() {
    if (state_) {
      std::exchange(state_, nullptr)->finishWrites(1);
    }
  }

  // Hand the finish over to the caller, who counts it with DirectReadState::finishWrites().
  void detach() { state_ = nullptr; }

 private:
  WriteTicket(DirectReadState *state, uint64_t truncateVer)
      : state_(state),
        truncateVer_(truncateVer) {}

  DirectReadState *state_ = nullptr;
  uint64_t truncateVer_ = 0;
};

}  // namespace hf3fs::fuse
