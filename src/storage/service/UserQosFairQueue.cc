#include "UserQosFairQueue.h"

#include <algorithm>
#include <cassert>
#include <deque>
#include <folly/experimental/coro/Promise.h>
#include <folly/experimental/coro/Timeout.h>
#include <mutex>
#include <set>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace hf3fs::storage {

struct UserQosFairQueue::State {
  // A service tag accumulates 64-bit request costs. Relative ranks can be
  // negative when another disk has delayed a multi-disk request.
  using Tag = long double;
  struct Request {
    uint32_t uid;
    std::vector<Charge> charges;
    uint32_t depth;
    RelativeTime arrival;
    Duration maxWait;
    bool linked{};
    bool granted{};
    Tag rank{};
    uint64_t sequence{};
    std::optional<size_t> drainPivot{};
    bool drainAll{};
    bool expired() const { return maxWait > Duration::zero() && RelativeTime::now() - arrival >= maxWait; }
    folly::coro::Promise<void> wake{};
  };

  struct Flow {
    Tag finish{};
    std::deque<Request *> waiting;
  };

  struct Disk {
    uint64_t inFlight{};
    Tag clock{};
    std::unordered_map<uint32_t, Flow> flows;
    // One ordered entry per active uid, plus unspent service debt for idle uids.
    std::set<std::tuple<Tag, uint64_t, Request *>> heads;
    std::set<std::pair<Tag, uint32_t>> dormant;
    size_t multiPending{};
    bool blocked{};  // scratch for the atomic multi-disk pass
  };

  // A continuation may run inline and re-enter the scheduler. Declare these
  // before the lock so they signal only after unlocking. A detached promise
  // keeps its own state alive if the waiting coroutine concurrently times out.
  struct Wakeups {
    std::vector<folly::coro::Promise<void>> promises;
    ~Wakeups() {
      for (auto &promise : promises) {
        promise.setValue();
      }
    }
  };

  std::mutex mutex;
  std::unordered_map<uint32_t, Disk> disks;
  uint64_t nextSequence{};

  bool fits(const Request &req) const {
    return std::ranges::all_of(req.charges, [&](const Charge &charge) {
      return disks.at(charge.diskIndex).inFlight <= req.depth - charge.ios;
    });
  }

  // An idle uid retains the cost of service it already received. Once the disk
  // clock catches up, a returning uid would start at that clock anyway.
  static void pruneDormant(Disk &disk) {
    while (!disk.dormant.empty() && disk.dormant.begin()->first <= disk.clock) {
      disk.flows.erase(disk.dormant.begin()->second);
      disk.dormant.erase(disk.dormant.begin());
    }
  }

  void enqueue(Request &req) {
    req.sequence = nextSequence++;
    req.linked = true;
    for (const auto &charge : req.charges) {
      auto &disk = disks.at(charge.diskIndex);
      auto &flow = disk.flows[req.uid];
      if (flow.waiting.empty()) {
        disk.dormant.erase({flow.finish, req.uid});
        flow.finish = std::max(flow.finish, disk.clock);
        disk.heads.emplace(flow.finish, req.sequence, &req);
      }
      flow.waiting.push_back(&req);
      disk.multiPending += req.charges.size() > 1;
    }
  }

  void remove(Request &req, bool grant, Wakeups &wakeups) {
    for (const auto &charge : req.charges) {
      auto &disk = disks.at(charge.diskIndex);
      auto it = disk.flows.find(req.uid);
      auto &flow = it->second;
      bool head = flow.waiting.front() == &req;
      if (head) {
        auto nextClock = disk.clock;
        if (grant) {
          // Compare attained service before this IO; even a very expensive
          // first IO gets a turn. Advance virtual time by the portion of new
          // service earned by each backlogged uid. The uid pays its full cost.
          disk.inFlight += charge.ios;
          nextClock = std::max(disk.clock, flow.finish) + static_cast<Tag>(charge.cost) / disk.heads.size();
        }
        disk.heads.erase({flow.finish, req.sequence, &req});
        if (grant) {
          flow.finish += charge.cost;
        }
        flow.waiting.pop_front();
        if (!flow.waiting.empty()) {
          auto *next = flow.waiting.front();
          disk.heads.emplace(flow.finish, next->sequence, next);
        } else if (flow.finish > disk.clock) {
          disk.dormant.emplace(flow.finish, req.uid);
        } else {
          disk.flows.erase(it);
        }
        if (grant) {
          // A large grant must not place a newcomer far behind a small
          // backlogged tenant. Its next turn starts with the least-served head.
          if (!disk.heads.empty()) {
            nextClock = std::min(nextClock, std::get<0>(*disk.heads.begin()));
          }
          disk.clock = std::max(disk.clock, nextClock);
          pruneDormant(disk);
        }
      } else {
        assert(!grant);
        // Cancellation can remove a follower from the bounded per-uid FIFO.
        std::erase(flow.waiting, &req);
      }
      disk.multiPending -= req.charges.size() > 1;
    }
    req.linked = false;
    req.granted = grant;
    if (req.wake.valid()) {
      wakeups.promises.push_back(std::move(req.wake));
    }
  }

  // Independent disks need only the front of the ordered head set. A grant
  // updates one tenant in O(log(active uids)), even when many slots free up.
  void dispatchSingles(Disk &disk, Wakeups &wakeups) {
    while (!disk.heads.empty()) {
      auto *req = std::get<2>(*disk.heads.begin());
      bool grant = !req->expired();
      if (grant && !fits(*req)) {
        break;
      }
      remove(*req, grant, wakeups);
    }
  }

  // A batch must head its uid's FIFO on every participating disk. Among
  // competing heads use mean attained service relative to their disks, then
  // enqueue order. This gives crossing batches the same ordering on each disk.
  void dispatchMixed(Wakeups &wakeups) {
    std::vector<Request *> heads;
    for (;;) {
      heads.clear();
      for (auto &[index, disk] : disks) {
        disk.blocked = false;
        if (!disk.multiPending) {
          dispatchSingles(disk, wakeups);
          continue;
        }
        for (const auto &entry : disk.heads) {
          auto *req = std::get<2>(entry);
          if (req->charges.front().diskIndex != index) {
            continue;
          }
          Tag sum = 0;
          bool head = true;
          for (const auto &charge : req->charges) {
            const auto &other = disks.at(charge.diskIndex);
            const auto &tenant = other.flows.at(req->uid);
            if (tenant.waiting.front() != req) {
              head = false;
              break;
            }
            sum += tenant.finish - other.clock;
          }
          if (head) {
            req->rank = sum / req->charges.size();
            heads.push_back(req);
          }
        }
      }
      std::ranges::sort(heads, [](const Request *a, const Request *b) {
        return std::tie(a->rank, a->sequence) < std::tie(b->rank, b->sequence);
      });
      bool progress = false;
      for (auto *req : heads) {
        if (req->expired()) {
          remove(*req, false, wakeups);
          progress = true;
          continue;
        }
        if (std::ranges::any_of(req->charges, [&](const Charge &c) { return disks.at(c.diskIndex).blocked; })) {
          continue;
        }
        auto deficient = [&](const Charge &c) { return disks.at(c.diskIndex).inFlight > req->depth - c.ios; };
        auto full = std::ranges::find_if(req->charges, deficient);
        if (full == req->charges.end()) {
          for (const auto &charge : req->charges) {
            disks.at(charge.diskIndex).blocked = true;
          }
          remove(*req, true, wakeups);
          progress = true;
        } else {
          // Drain one deficient disk first. Other disks can continue to serve
          // any number of requests. Once that disk is ready, drain all the
          // participating disks so the batch cannot chase free slots forever.
          if (!req->drainPivot) {
            req->drainPivot = full - req->charges.begin();
          }
          const auto &pivot = req->charges[*req->drainPivot];
          req->drainAll |= !deficient(pivot);
          if (req->drainAll) {
            for (const auto &charge : req->charges) {
              disks.at(charge.diskIndex).blocked = true;
            }
          } else {
            disks.at(pivot.diskIndex).blocked = true;
          }
        }
      }
      if (!progress) {
        return;
      }
    }
  }

  void dispatch(const std::vector<Charge> &changed, Wakeups &wakeups) {
    if (std::ranges::any_of(changed, [&](const Charge &c) { return disks.at(c.diskIndex).multiPending; })) {
      dispatchMixed(wakeups);
    } else {
      for (const auto &charge : changed) {
        dispatchSingles(disks.at(charge.diskIndex), wakeups);
      }
    }
  }

  void release(const std::vector<Charge> &charges) {
    Wakeups wakeups;
    std::lock_guard lock(mutex);
    bool hasWaiters = false;
    for (const auto &charge : charges) {
      auto &disk = disks.at(charge.diskIndex);
      hasWaiters |= !disk.heads.empty();
      assert(disk.inFlight >= charge.ios);
      disk.inFlight -= charge.ios;
      if (disk.inFlight == 0 && disk.heads.empty()) {
        disk.dormant.clear();
        disk.flows.clear();
        disk.clock = 0;
      }
    }
    if (hasWaiters) {
      dispatch(charges, wakeups);
    }
  }
};

UserQosFairQueue::UserQosFairQueue()
    : state_(std::make_shared<State>()) {}

UserQosFairQueue::Permit::Permit(std::shared_ptr<State> state, std::vector<Charge> charges)
    : state_(std::move(state)),
      charges_(std::move(charges)) {}

UserQosFairQueue::Permit &UserQosFairQueue::Permit::operator=(Permit &&other) noexcept {
  if (this != &other) {
    if (state_) {
      state_->release(charges_);
    }
    state_ = std::move(other.state_);
    charges_ = std::move(other.charges_);
  }
  return *this;
}

UserQosFairQueue::Permit::~Permit() {
  if (state_) {
    state_->release(charges_);
  }
}

CoTask<std::optional<UserQosFairQueue::Permit>> UserQosFairQueue::acquire(uint32_t uid,
                                                                          std::vector<Charge> charges,
                                                                          uint32_t maxInFlight,
                                                                          uint32_t maxPendingPerUid,
                                                                          Duration maxWait,
                                                                          folly::Function<void() noexcept> onQueued) {
  if (maxInFlight == 0 || charges.empty()) {
    co_return Permit{};
  }
  const auto arrival = RelativeTime::now();
  const auto &cancel = co_await folly::coro::co_current_cancellation_token;
  if (cancel.isCancellationRequested()) {
    co_return std::nullopt;
  }
  // Callers aggregate physical IOs per disk. Reject duplicate disk entries
  // before altering any state. Clamp only the number of occupied slots, never
  // the service cost of an oversized batch.
  std::ranges::sort(charges, {}, &Charge::diskIndex);
  for (size_t i = 0; i < charges.size(); ++i) {
    auto &charge = charges[i];
    if ((i && charges[i - 1].diskIndex == charge.diskIndex) || charge.ios == 0) {
      co_return std::nullopt;
    }
    charge.ios = std::min<uint64_t>(maxInFlight, charge.ios);
    charge.cost = std::max<uint64_t>(1, charge.cost);
  }

  auto state = state_;
  State::Request req{.uid = uid,
                     .charges = std::move(charges),
                     .depth = maxInFlight,
                     .arrival = arrival,
                     .maxWait = maxWait};
  folly::coro::Future<void> future;
  {
    State::Wakeups wakeups;
    std::lock_guard lock(state->mutex);
    bool uncontended = true;
    for (const auto &c : req.charges) {
      auto &disk = state->disks[c.diskIndex];
      uncontended &= disk.heads.empty() && disk.inFlight <= maxInFlight - c.ios;
      auto it = disk.flows.find(uid);
      if (it != disk.flows.end() && !it->second.waiting.empty() && it->second.waiting.size() >= maxPendingPerUid) {
        co_return std::nullopt;
      }
    }
    if (req.expired()) {
      co_return std::nullopt;
    }
    if (uncontended) {
      for (const auto &c : req.charges) {
        auto &disk = state->disks.at(c.diskIndex);
        auto it = disk.flows.find(uid);
        if (it != disk.flows.end()) {
          disk.clock = std::max(disk.clock, it->second.finish);
        }
        disk.clock += c.cost;
        State::pruneDormant(disk);
        disk.inFlight += c.ios;
      }
      co_return Permit{state, std::move(req.charges)};
    }
    state->enqueue(req);
    if (state->fits(req)) {
      state->dispatch(req.charges, wakeups);
    }
    if (req.granted) {
      co_return Permit{state, std::move(req.charges)};
    }
    if (!req.linked) {
      co_return std::nullopt;  // elapsed deadline during dispatch
    }
    if (maxPendingPerUid == 0 || maxWait <= Duration::zero() || req.expired()) {
      state->remove(req, false, wakeups);
      state->dispatch(req.charges, wakeups);
      co_return std::nullopt;
    }
    auto pair = folly::coro::makePromiseContract<void>();
    req.wake = std::move(pair.first);
    future = std::move(pair.second);
  }
  if (onQueued) {
    onQueued();
  }

  // timeoutNoDiscard preserves a winning notification when its timer races
  // dispatch. If cancellation wins after a grant, the temporary permit below
  // still releases all slots.
  auto remaining = maxWait - (RelativeTime::now() - req.arrival);
  auto notified = co_await folly::coro::co_awaitTry(
      folly::coro::timeoutNoDiscard(std::move(future), std::max(remaining, Duration::zero()).asUs()));
  Permit permit;
  {
    State::Wakeups wakeups;
    std::lock_guard lock(state->mutex);
    if (req.linked) {
      state->remove(req, false, wakeups);
      state->dispatch(req.charges, wakeups);
    }
    if (req.granted) {
      permit = Permit{state, std::move(req.charges)};
    }
  }
  if (notified.hasException() || cancel.isCancellationRequested() || !req.granted) {
    co_return std::nullopt;
  }
  co_return std::move(permit);
}

}  // namespace hf3fs::storage
