#pragma once

#include <atomic>
#include <folly/experimental/coro/Mutex.h>
#include <memory>
#include <optional>
#include <string_view>

#include "common/utils/Coroutine.h"
#include "common/utils/Duration.h"
#include "common/utils/UtcTime.h"
#include "fbs/mgmtd/MgmtdLeaseInfo.h"
#include "fbs/mgmtd/RoutingInfo.h"

namespace hf3fs::mgmtd {
struct MgmtdState;

// Lets a follower answer GetRoutingInfo without holding any authority of its own (the scheme is
// Raft's ReadIndex). The follower keeps the last snapshot it fetched from the primary, and before
// answering a request it asks the primary, in a round started after that request arrived, a
// GetRoutingInfoForRelay (GetRoutingInfo answered by the primary only) with the snapshot's version:
// "no change" confirms that the primary was at that version at some moment within the request, a
// newer snapshot replaces the kept one. The answer is then what the primary would have answered at
// that moment, so it is never older than the primary was when the request was sent. A request whose
// round fails gets no answer from the follower.
//
// There is no clock, staleness bound or background task here, and nothing is read from MgmtdData:
// a snapshot is only served right after the primary confirmed it, so it does not matter how old it
// is or under which lease it was fetched.
//
// The lease only says whom to ask, never what may be answered: the primary answers the round only
// if it passes the same ensureSelfIsPrimary check, so picking a wrong or outdated target can only
// fail the round. The lease in memory is the first choice; when it exists and this node's clock no
// longer trusts it, a follower also reads the stored lease, so that it keeps asking a primary that
// extended its lease, and asks a new primary as soon as that one is ready, instead of waiting for
// its own ExtendLease task to learn it (which may be stuck). That read never writes the lease back:
// the lease slot has a single writer (the ExtendLease task).
class RoutingInfoRelay {
 public:
  using Snapshot = std::shared_ptr<flat::RoutingInfo>;

  // Returns the snapshot confirmed by a round started after this call, or null if that round
  // failed. Concurrent callers share rounds: a caller waits for at most the round in flight when
  // it arrived plus one more.
  CoTask<Snapshot> confirm(MgmtdState &state);

  // Requests inside confirm().
  int64_t waiters() const { return waiters_.load(); }

  // Counts how a follower answered a request it took: null, snapshot, round_failed, hint_ahead.
  static void recordAnswer(std::string_view result);

  // Test-only fault: also answer from a successful round that started before the request arrived,
  // which makes answers stale. Lets tests show that their freshness checks catch it.
  void acceptEarlierRoundForTest(bool accept) { acceptEarlierRound_ = accept; }

  // Test-only: how long a read of the stored lease is cached and the least time between two read
  // attempts after a failure; 0 disables both, so every round that needs a target reads. The cache
  // uses the state's clock (the one the trustworthiness check uses), so a test with a virtual clock
  // sets it to 0.
  void setLeaseReadCacheForTest(Duration ttl, Duration minInterval) {
    leaseCacheTtlForTest_ = ttl;
    leaseReadMinIntervalForTest_ = minInterval;
  }

  // Test-only: legacy behavior, i.e. never read the store when the local slot is no
  // longer trusted, so every such round fails with no_lease. The chaos test sets it for all nodes.
  void setFdbReadDisabledForTest(bool disable) { disableFdbReadForTest_ = disable; }

 private:
  struct StoredLease {
    bool failed = false;
    std::optional<flat::MgmtdLeaseInfo> lease;
  };

  // One confirmation by the primary. Called with mu_ held.
  CoTask<Snapshot> runRound(MgmtdState &state);

  // Reads the stored lease, bounded in time: the transaction is owned here so that a watchdog can
  // cancel it, and both the read and the watchdog are awaited before this returns.
  CoTask<StoredLease> readStoredLease(MgmtdState &state);
  // The same, cached for a short TTL and rate limited. Called with mu_ held.
  CoTask<StoredLease> readStoredLeaseCached(MgmtdState &state);

  std::atomic<uint64_t> started_{0};  // rounds started
  std::atomic<int64_t> waiters_{0};
  std::atomic<bool> acceptEarlierRound_{false};

  folly::coro::Mutex mu_;  // held by the round in flight; guards the fields below
  uint64_t done_ = 0;      // the latest finished round
  Snapshot last_;          // its result: relay_ as of its end, or null if it failed
  Snapshot relay_;         // the latest snapshot fetched from a primary; only moves to a higher version

  // The last read of the stored lease. Guarded by mu_ like the fields above; the clock is
  // state.utcNow(), the same one the trustworthiness check uses.
  UtcTime leaseValidUntil_{};      // the cached value (a lease or a failure) is valid before this
  UtcTime leaseReadRetryAfter_{};  // after a failed read: no read before this
  bool leaseReadFailed_ = false;
  std::optional<flat::MgmtdLeaseInfo> leaseValue_;
  std::optional<Duration> leaseCacheTtlForTest_;
  std::optional<Duration> leaseReadMinIntervalForTest_;
  bool disableFdbReadForTest_ = false;  // test-only, set before the node serves
};
}  // namespace hf3fs::mgmtd
