#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "client/blob_kv/ChunkBufAllocator.h"
#include "client/blob_kv/Deadline.h"
#include "client/blob_kv/DispatchResult.h"
#include "common/net/ib/RDMABuf.h"
#include "common/utils/Coroutine.h"
#include "common/utils/UtcTime.h"

namespace hf3fs::blob_kv {

struct BufferedRoundsResult {
  // Every plan in [0, resolvedPrefix) has a terminal per-plan result.
  size_t resolvedPrefix = 0;

  // Set only when the current round explicitly proved that none of its plans
  // were dispatched. If unset and resolvedPrefix < numPlans, buffer allocation
  // stopped before the next round, so the remaining suffix was also not dispatched.
  std::optional<Status> notDispatchedError{};
};

/// Multi-round buffer allocation loop shared by the put and get paths.
///
/// The caller holds a fixed sequence of `numPlans` buffer-sized plans (chunk
/// plans for put, read bins for get) with the suffix-reuse property:
/// plans[cursor..) stays a valid plan after plans[0..cursor) are executed.
///
/// Each round blocks on the pool for the first buffer (semaphore wait, woken
/// as soon as a buffer is released — capped by `deadline`), then greedily
/// tryAlloc()s more for the remaining plans, and invokes
///   exec(cursor, round, bufs)   // execute plans[cursor .. cursor + bufs.size())
/// exec must return one explicit outcome:
/// - resolved(): every covered plan has a terminal result (success or failure);
///   only then does this helper advance the resolved prefix.
/// - notDispatched(error): the callback proves no covered plan was dispatched;
///   this helper returns that top-level error without advancing the prefix or
///   allocating another buffer.
///
/// Outcome-unknown execution is deliberately not representable. A callback
/// whose lower layer may have dispatched work before returning an error must
/// first resolve that uncertainty into per-plan terminal results, or this
/// helper must gain an explicit unknown outcome before that callback is used.
/// Every resolved round makes progress (>= 1 plan), so the loop is bounded by
/// numPlans; the only wait is while holding zero buffers, so pool sharing cannot
/// deadlock.
///
/// Returns both the resolved prefix and an optional explicit not-dispatched
/// error. This preserves already-resolved rounds when a later round is not dispatched.
/// When notDispatchedError is unset, plans in [resolvedPrefix, numPlans) were
/// definitely not dispatched because the next buffer could not be obtained.
template <typename ExecFn>
CoTask<BufferedRoundsResult> runBufferedRounds(ChunkBufAllocator &allocator,
                                               Deadline deadline,
                                               size_t numPlans,
                                               ExecFn exec) {
  size_t resolvedPrefix = 0;
  uint32_t round = 0;

  while (resolvedPrefix < numPlans) {
    // Block for the first buffer of this round, up to the deadline.
    auto first = co_await allocator.alloc(deadline.timePoint());
    if (!first) {
      break;
    }

    std::vector<net::RDMABuf> bufs;
    bufs.reserve(numPlans - resolvedPrefix);
    bufs.push_back(std::move(*first));

    // Greedily grab buffers for the remaining plans (non-blocking).
    while (bufs.size() < numPlans - resolvedPrefix) {
      auto buf = allocator.tryAlloc();
      if (!buf) break;
      bufs.push_back(std::move(*buf));
    }

    size_t got = bufs.size();
    auto result = co_await exec(resolvedPrefix, round, std::move(bufs));
    if (result.isNotDispatched()) {
      co_return BufferedRoundsResult{.resolvedPrefix = resolvedPrefix, .notDispatchedError = result.error()};
    }
    resolvedPrefix += got;
    ++round;
  }

  co_return BufferedRoundsResult{.resolvedPrefix = resolvedPrefix};
}

}  // namespace hf3fs::blob_kv
