#pragma once

#include <algorithm>
#include <folly/Random.h>

#include "common/utils/Duration.h"

namespace hf3fs::client::detail {

// How long a failed follower attempt keeps auto refreshes away from followers (see
// MgmtdClient::Impl::refreshViaFollower). The point is that a failure costs little time and no
// longer: a fixed long cooldown moves every client that met a short disturbance (a failover, a
// primary refusing a round under load) back to the primary for that long, right when the primary is
// loaded. The value is therefore derived from what the failure cost, with a cap a failure that is
// not a broken world cannot exceed (MgmtdClientCooldown below), and jittered so that clients that
// failed together do not come back together.

// C_cap, the longest cooldown one failed attempt can start when the world is not broken (the
// fallback to the primary worked): the timeout of one attempt, but at least an auto refresh
// interval and at most 5 minutes. With the planned values (10s interval, 22s relay timeout) it
// is 22s, i.e. one attempt, instead of the 5 minutes a fixed cooldown moved a client away.
inline Duration relayCooldownCap(Duration shortBase, Duration legTimeout) {
  return std::max(shortBase, std::min(5_min, legTimeout));
}

// +-ratio, uniformly: the cooldown values of the clients that failed together are spread out.
inline Duration relayJitter(Duration value, double ratio) {
  if (value <= Duration::zero() || ratio <= 0.0) return value;
  return value * (1.0 - ratio + 2.0 * ratio * folly::Random::randDouble01());
}

// The world is broken (the fallback to the primary failed too) or the attempt was cheap (a quick
// refusal costs about nothing): wait one auto refresh interval, then try a follower again.
inline Duration relayShortCooldown(Duration shortBase, double jitterRatio) {
  return relayJitter(shortBase, jitterRatio);
}

// The attempt was slow but the primary answered: wait 30 times what the attempt took, at least one
// auto refresh interval and at most relayCooldownCap(). Below the cap a slow refusal therefore costs
// about 3% of the time (took / (took + 30 * took)). At the cap it costs more: an attempt that runs
// into the relay timeout waits only that timeout again, so a follower that keeps timing out takes
// about half of the time, which is the price of coming back to followers within one timeout instead
// of minutes. Evaluated as max(shortBase, min(30 * took, cap)) so that the order is defined even
// when a test sets cap below shortBase.
inline Duration relayCostCooldown(Duration took, Duration shortBase, Duration cap, double jitterRatio) {
  return relayJitter(std::max(shortBase, std::min(took * 30, cap)), jitterRatio);
}

// A follower answering a snapshot that is not newer (or nothing) is a bug in that follower, not a
// cost: leave followers alone for the longest time there is, like the fixed cooldown did.
inline Duration relayNotNewerCooldown() { return 5_min; }

}  // namespace hf3fs::client::detail
