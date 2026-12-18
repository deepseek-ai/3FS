#include "common/utils/DynamicCoroutinesPool.h"

#include <algorithm>
#include <boost/intrusive/list.hpp>
#include <condition_variable>
#include <folly/CancellationToken.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Invoke.h>
#include <folly/small_vector.h>
#include <limits>
#include <list>
#include <map>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>

#include "common/monitor/Recorder.h"
#include "common/utils/NumaThreadFactory.h"

namespace hf3fs {
namespace {

monitor::ValueRecorder currentCoroutinesNum{"common.coroutines_num.current", std::nullopt, false};
monitor::ValueRecorder pendingKeyedRequests{"common.rpc.keyed_queue.pending", std::nullopt, false};

constexpr uint64_t kUidEnd = uint64_t{std::numeric_limits<uint32_t>::max()} + 1;
constexpr uint32_t kDenseUidLimit = 300000;
constexpr uint32_t kNoRule = std::numeric_limits<uint32_t>::max();

uint32_t slotsFor(double ratio, uint32_t capacity) {
  const auto slots = ratio * capacity;
  // Correct rounding at an integer boundary, such as 0.58 * 50 landing just below 29.
  return static_cast<uint32_t>(slots + slots * std::numeric_limits<double>::epsilon());
}

struct UidLimits {
  uint32_t maxActive;
  uint32_t maxPending;
  uint32_t reserved;
  bool disabled{};
};

using UidRules = std::vector<DynamicCoroutinesPool::UidRuleConfig>;

// Store the rule index at each interval boundary. Overlays count exactly which
// UIDs each rule still covers after later ranges and explicit UIDs replace it.
struct ResolvedUidRanges {
  explicit ResolvedUidRanges(const UidRules &rules) {
    for (size_t i = 0; i < rules.size(); ++i) {
      const auto &rule = rules[i];
      if (!rule.uid_range().empty()) {
        overlay(rule.uid_range()[0], rule.uid_range()[1], i);
      } else {
        for (auto uid : rule.uids()) {
          overlay(uid, uid + 1, i);
        }
      }
    }
  }

  void overlay(uint64_t begin, uint64_t end, uint32_t rule) {
    const auto after = std::prev(boundaries.upper_bound(end))->second;
    boundaries.erase(boundaries.lower_bound(begin), boundaries.lower_bound(end));
    boundaries.emplace(begin, rule);
    boundaries.try_emplace(end, after);
    lastEnd = std::max(lastEnd, end);
  }

  void forEachMatched(auto &&visit) const {
    for (auto it = boundaries.begin(); it->first < kUidEnd; ++it) {
      if (it->second != kNoRule) {
        visit(it->first, std::next(it)->first, it->second);
      }
    }
  }

  std::map<uint64_t, uint32_t> boundaries{{0, kNoRule}, {kUidEnd, kNoRule}};
  uint64_t lastEnd{};
};

struct UidQosPolicy {
  struct Rule {
    double coroutineRatio;
    double queueRatio;
    double reservedCoroutineRatio;
    struct Range {
      uint64_t begin;
      uint64_t end;
    };
    std::optional<Range> range;
    std::vector<uint32_t> uids;
    uint64_t matchedCount{};

    explicit Rule(const DynamicCoroutinesPool::UidRuleConfig &config)
        : coroutineRatio(config.coroutine_ratio()),
          queueRatio(config.queue_ratio()),
          reservedCoroutineRatio(config.reserved_coroutine_ratio()) {
      if (!config.uid_range().empty()) {
        range = Range{static_cast<uint64_t>(config.uid_range()[0]), static_cast<uint64_t>(config.uid_range()[1])};
      } else {
        uids.assign(config.uids().begin(), config.uids().end());
      }
    }

    bool matches(uint32_t uid) const {
      return range ? uid >= range->begin && uid < range->end : std::ranges::binary_search(uids, uid);
    }

    UidLimits limits(uint32_t coroutineCapacity, uint32_t queueCapacity) const {
      return {slotsFor(coroutineRatio, coroutineCapacity),
              slotsFor(queueRatio, queueCapacity),
              slotsFor(reservedCoroutineRatio, coroutineCapacity),
              coroutineRatio == 0.0};
    }
  };

  explicit UidQosPolicy(const UidRules &configuration) {
    rules.reserve(configuration.size());
    for (const auto &rule : configuration) {
      rules.emplace_back(rule);
    }
    const ResolvedUidRanges ranges(configuration);
    dense.resize(std::min<uint64_t>(ranges.lastEnd, kDenseUidLimit + 1), kNoRule);
    ranges.forEachMatched([&](uint64_t begin, uint64_t end, uint32_t index) {
      rules[index].matchedCount += end - begin;
      if (begin < dense.size()) {
        std::fill(dense.begin() + begin, dense.begin() + std::min<uint64_t>(end, dense.size()), index);
      }
    });
  }

  UidLimits limits(uint32_t uid, uint32_t coroutineCapacity, uint32_t queueCapacity) const {
    if (uid < dense.size()) {
      if (auto index = dense[uid]; index != kNoRule) {
        return rules[index].limits(coroutineCapacity, queueCapacity);
      }
    } else if (uid > kDenseUidLimit) {
      for (auto it = rules.rbegin(); it != rules.rend(); ++it) {
        if (it->matches(uid)) {
          return it->limits(coroutineCapacity, queueCapacity);
        }
      }
    }
    return {coroutineCapacity, queueCapacity, 0};
  }

  uint32_t reservedTotal(uint32_t capacity) const {
    uint64_t slots = 0;
    for (const auto &rule : rules) {
      slots += rule.matchedCount * slotsFor(rule.reservedCoroutineRatio, capacity);
    }
    return slots;
  }

  std::vector<Rule> rules;
  std::vector<uint32_t> dense;
};

}  // namespace

bool DynamicCoroutinesPool::UidQosConfig::validRules(const std::vector<UidRuleConfig> &rules) {
  if (rules.size() > kNoRule || !std::ranges::all_of(rules, [](const auto &rule) {
        const auto &range = rule.uid_range();
        const auto &uids = rule.uids();
        const auto validUid = [](int64_t uid) { return uid >= 0 && uid < static_cast<int64_t>(kUidEnd); };
        const bool validSelector = range.empty() ? !uids.empty() && std::ranges::all_of(uids, validUid)
                                                 : uids.empty() && range.size() == 2 && validUid(range[0]) &&
                                                       range[0] < range[1] && range[1] <= static_cast<int64_t>(kUidEnd);
        return validSelector && rule.reserved_coroutine_ratio() <= rule.coroutine_ratio();
      })) {
    return false;
  }
  const ResolvedUidRanges ranges(rules);
  long double reservedRatio = 0;
  ranges.forEachMatched([&](uint64_t begin, uint64_t end, uint32_t index) {
    reservedRatio += (end - begin) * static_cast<long double>(rules[index].reserved_coroutine_ratio());
  });
  // Tolerate rounding of decimal percentages parsed as doubles.
  return reservedRatio <= 1.0L + 1e-12L;
}

struct DynamicCoroutinesPool::KeyedQueue {
  struct Job : boost::intrusive::list_base_hook<> {
    explicit Job(CoTask<void> task, KeyedRequest request = {})
        : task(std::move(task)),
          request(std::move(request)) {}

    CoTask<void> task;
    KeyedRequest request;
  };

  // Owns the jobs linked into it. Linking a job never allocates.
  struct Jobs : boost::intrusive::list<Job> {
    Jobs() = default;
    Jobs(Jobs &&) = default;
    ~Jobs() { clear_and_dispose(std::default_delete<Job>()); }
  };

  // A flow stays cached while its UID is idle, so the address is stable for running jobs.
  struct Flow {
    Jobs pending;
    boost::intrusive::list_member_hook<> ready;
    boost::intrusive::list_member_hook<> readyReserved;
    UidLimits limits{};
    uint32_t active{};

    bool idle() const { return active == 0 && pending.empty(); }
  };
  template <auto Hook>
  using FlowList =
      boost::intrusive::list<Flow,
                             boost::intrusive::member_hook<Flow, boost::intrusive::list_member_hook<>, Hook>,
                             boost::intrusive::constant_time_size<false>>;

  struct ReadyJob {
    std::unique_ptr<Job> job;
    Flow *flow{};  // Null for unkeyed work.
    size_t executor{};
  };

  using ProducerWakeups = std::list<std::shared_ptr<folly::coro::Baton>>;

  // Work collected under the lock and carried out after releasing it.
  struct Batch {
    folly::small_vector<ReadyJob, 1> jobs;
    Jobs expired;
    ProducerWakeups wakeups;
  };

  struct PolicyDiscards {
    Jobs uidDisabled;
    Jobs uidFull;
  };

  explicit KeyedQueue(DynamicCoroutinesPool &pool, uint32_t reserveUnkeyed)
      : pool(pool),
        queueSize(pool.config_.queue_size()),
        reserveUnkeyed(reserveUnkeyed),
        keyedQueueSize(queueSize - std::min(reserveUnkeyed, queueSize > 0 ? queueSize - 1 : 0)),
        pendingRecorder(pendingKeyedRequests.getRecoderWithTag(monitor::instanceTagSet(pool.name_))),
        policy(std::make_unique<const UidQosPolicy>(pool.config_.uid_qos().rules())) {
    pendingRecorder->set(0);
  }

  Result<Void> startExpiryTimer() {
    if (expiryThread.joinable()) {
      return Void{};
    }
    try {
      expiryThread = std::thread([this] { expireJobs(); });
    } catch (const std::system_error &error) {
      return makeError(StatusCode::kOSError, fmt::format("Unable to start keyed queue expiry timer: {}", error.what()));
    }
    return Void{};
  }

  PolicyDiscards setCapacity(uint32_t value) {
    PolicyDiscards discarded;
    std::lock_guard lock(mutex);
    capacity = value;
    keyedCapacity = keyedCapacityFor(capacity);
    refreshActiveLimits(discarded, keyedCapacity);
    updateWorkerGauge();
    return discarded;
  }

  void updatePolicy(const UidQosConfig &config) {
    auto next = std::make_unique<const UidQosPolicy>(config.rules());
    PolicyDiscards discarded;
    {
      std::lock_guard lock(mutex);
      policy.swap(next);
      // A parent configuration update applies the rules before resizing the pool.
      const auto targetCapacity =
          pool.config_.threads_num() >= pool.executors_.size() ? pool.config_.coroutines_num() : capacity;
      refreshActiveLimits(discarded, keyedCapacityFor(targetCapacity));
    }
    scheduleDispatch(std::move(discarded));
  }

  void scheduleDispatch(PolicyDiscards discarded) {
    // Configuration callbacks hold their config lock. Waking producers and replying can run other code.
    pool.executors_.front()->add([queue = pool.keyedQueue_, discarded = std::move(discarded)]() mutable {
      queue->dispatch(!discarded.uidDisabled.empty() || !discarded.uidFull.empty());
      discard(discarded.uidDisabled, KeyedDiscardReason::kUidDisabled);
      discard(discarded.uidFull, KeyedDiscardReason::kUidFull);
    });
  }

  KeyedEnqueueResult push(CoTask<void> task, KeyedRequest request) {
    const auto uid = request.uid;
    const auto deadline = request.deadline;
    const auto *ownerStopped = request.ownerStopped;
    // Allocate and read the clock before taking the lock. A refused job is destroyed after releasing it.
    auto job = std::make_unique<Job>(std::move(task), std::move(request));
    const auto now = RelativeTime::now();
    Batch batch;
    {
      std::lock_guard lock(mutex);
      if (keyedClosed || (ownerStopped && ownerStopped->load(std::memory_order_acquire))) {
        return KeyedEnqueueResult::kStopped;
      }
      if (deadline && now >= *deadline) {
        return KeyedEnqueueResult::kExpired;
      }

      auto existing = flows.find(uid);
      auto *flow = existing == flows.end() ? nullptr : &existing->second;
      const auto limits = flow ? flow->limits : policy->limits(uid, keyedCapacity, keyedQueueSize);
      if (limits.maxActive == 0 && (capacity != 0 || limits.disabled)) {
        return limits.disabled ? KeyedEnqueueResult::kUidDisabled : KeyedEnqueueResult::kUidFull;
      }
      const auto pendingForUid = flow ? flow->pending.size() : 0;
      const auto activeForUid = flow ? flow->active : 0;
      // Direct admission does not overtake eligible work or earlier requests of this UID.
      if ((!canStartUnkeyed() || unkeyed.empty()) && pendingForUid == 0 && canStartKeyed() && !nextReadyFlow() &&
          activeForUid < limits.maxActive && (activeForUid < limits.reserved || hasSharedSlot())) {
        if (!flow) {
          flow = &addFlow(uid, limits);
        }
        batch.jobs.push_back(grant(std::move(job), *flow));
      } else {
        if (pendingForUid >= limits.maxPending) {
          return KeyedEnqueueResult::kUidFull;
        }
        if (full() || pendingKeyed >= keyedQueueSize) {
          return KeyedEnqueueResult::kPoolFull;
        }
        if (!flow) {
          flow = &addFlow(uid, limits);
        }
        if (deadline) {
          nextDeadline = std::min(nextDeadline, *deadline);
        }
        flow->pending.push_back(*job.release());
        pendingRecorder->set(++pendingKeyed);
        updateReady(*flow);
        drain(now, batch);
      }
    }
    finish(batch);
    return KeyedEnqueueResult::kEnqueued;
  }

  bool tryPushUnkeyed(CoTask<void> task) {
    auto job = std::make_unique<Job>(std::move(task));
    const auto now = RelativeTime::now();
    Batch batch;
    {
      std::lock_guard lock(mutex);
      if (stopping || full()) {
        return false;
      }
      unkeyed.push_back(*job.release());
      drain(now, batch);
    }
    finish(batch);
    return true;
  }

  void pushUnkeyed(CoTask<void> task) {
    auto job = std::make_unique<Job>(std::move(task));
    Batch batch;
    {
      std::unique_lock lock(mutex);
      ++waitingProducers;
      changed.wait(lock, [&] { return stopping || !full(); });
      --waitingProducers;
      if (stopping) {
        return;
      }
      unkeyed.push_back(*job.release());
      drain(RelativeTime::now(), batch);
    }
    finish(batch);
  }

  CoTask<void> coPushUnkeyed(CoTask<void> task) {
    auto job = std::make_unique<Job>(std::move(task));
    const auto &cancel = co_await folly::coro::co_current_cancellation_token;
    while (!cancel.isCancellationRequested()) {
      std::shared_ptr<folly::coro::Baton> wait;
      Batch batch;
      {
        std::lock_guard lock(mutex);
        if (stopping) {
          co_return;
        }
        if (!full()) {
          unkeyed.push_back(*job.release());
          drain(RelativeTime::now(), batch);
        } else {
          wait = producers.emplace_back(std::make_shared<folly::coro::Baton>());
        }
      }
      if (!wait) {
        finish(batch);
        co_return;
      }
      {
        folly::CancellationCallback cb(cancel, [wait] { wait->post(); });
        co_await *wait;
      }
      std::lock_guard lock(mutex);
      producers.remove(wait);
    }
    co_yield folly::coro::co_error(folly::OperationCancelled());
  }

  void stopAdmission(const std::atomic<bool> *ownerStopped = nullptr) {
    Batch batch;
    Jobs discarded;
    const auto now = RelativeTime::now();
    {
      std::lock_guard lock(mutex);
      if (!ownerStopped) {
        keyedClosed = true;
      }
      for (auto &[uid, flow] : flows) {
        for (auto job = flow.pending.begin(); job != flow.pending.end();) {
          auto current = job++;
          if (!ownerStopped || current->request.ownerStopped == ownerStopped) {
            discarded.splice(discarded.end(), flow.pending, current);
          }
        }
        updateReady(flow);
      }
      pendingKeyed -= discarded.size();
      pendingRecorder->set(pendingKeyed);
      if (ownerStopped) {
        wakeProducers(batch.wakeups);
      } else {
        // Closing keyed admission makes its idle reservations available to unkeyed work.
        drain(now, batch, true);
      }
    }
    finish(batch);
    discard(discarded, KeyedDiscardReason::kStopped);
  }

  void stopAndJoin() {
    Jobs neverStarted;
    {
      std::lock_guard lock(mutex);
      stopping = true;
      keyedClosed = true;
      if (capacity == 0) {
        neverStarted.splice(neverStarted.end(), unkeyed);
      }
      expiryWake.notify_one();
    }
    stopAdmission();
    {
      std::unique_lock lock(mutex);
      changed.wait(lock, [&] { return active == 0 && unkeyed.empty(); });
      capacity = 0;
      updateWorkerGauge();
    }
    if (expiryThread.joinable()) {
      expiryThread.join();
    }
  }

  uint32_t pending() const {
    std::lock_guard lock(mutex);
    return pendingKeyed;
  }

 private:
  static constexpr auto kExpiryInterval = std::chrono::milliseconds(10);
  static constexpr size_t kMinCachedFlows = 1024;
  static constexpr auto kNoDeadline = RelativeTime(std::chrono::nanoseconds::max());

  uint32_t keyedCapacityFor(uint32_t total) const {
    return total - std::min(reserveUnkeyed, total > 0 ? total - 1 : 0);
  }

  bool full() const { return unkeyed.size() + pendingKeyed >= queueSize; }

  bool canStartKeyed() const { return !keyedClosed && active < capacity && activeKeyed < keyedCapacity; }

  bool canStartUnkeyed() const {
    const auto activeUnkeyed = active - activeKeyed;
    const auto reservedUnkeyed = capacity - keyedCapacity;
    return active < capacity &&
           (keyedClosed || activeUnkeyed < reservedUnkeyed || uint64_t{active} + unusedReserved < capacity);
  }

  bool hasSharedSlot() const {
    return uint64_t{active} + unusedReserved < capacity && uint64_t{activeKeyed} + unusedReserved < keyedCapacity;
  }

  Flow *nextReadyFlow() {
    if (hasSharedSlot()) {
      return ready.empty() ? nullptr : &ready.front();
    }
    return readyReserved.empty() ? nullptr : &readyReserved.front();
  }

  Flow &addFlow(uint32_t uid, const UidLimits &limits) {
    if (flows.size() >= flowTrimSize) {
      std::erase_if(flows, [](const auto &entry) { return entry.second.idle(); });
      flowTrimSize = std::max(kMinCachedFlows, 2 * flows.size());
    }
    auto &flow = flows.try_emplace(uid).first->second;
    flow.limits = limits;
    return flow;
  }

  void refreshActiveLimits(PolicyDiscards &discarded, uint32_t targetKeyedCapacity) {
    unusedReserved = policy->reservedTotal(keyedCapacity);
    const bool growing = targetKeyedCapacity > keyedCapacity;
    for (auto it = flows.begin(); it != flows.end();) {
      auto &[uid, flow] = *it;
      flow.limits = policy->limits(uid, keyedCapacity, keyedQueueSize);
      unusedReserved -= std::min(flow.active, flow.limits.reserved);
      if (flow.limits.maxActive == 0 && !flow.pending.empty() &&
          (flow.limits.disabled ||
           (capacity != 0 && (!growing || policy->limits(uid, targetKeyedCapacity, keyedQueueSize).maxActive == 0)))) {
        pendingKeyed -= flow.pending.size();
        auto &jobs = flow.limits.disabled ? discarded.uidDisabled : discarded.uidFull;
        jobs.splice(jobs.end(), flow.pending);
      }
      updateReady(flow);
      if (flow.idle()) {
        it = flows.erase(it);
      } else {
        ++it;
      }
    }
    pendingRecorder->set(pendingKeyed);
  }

  static void link(auto &queue, const auto &hook, Flow &flow, bool shouldQueue) {
    if (shouldQueue == hook.is_linked()) {
      return;
    }
    if (shouldQueue) {
      queue.push_back(flow);
    } else {
      queue.erase(queue.iterator_to(flow));
    }
  }

  void updateReady(Flow &flow, bool dispatchable = true) {
    const bool eligible = dispatchable && !flow.pending.empty() && flow.active < flow.limits.maxActive;
    // When common capacity is exhausted, this second list finds reservation owners
    // with a usable slot without walking over requests that cannot start.
    link(ready, flow.ready, flow, eligible);
    link(readyReserved, flow.readyReserved, flow, eligible && flow.active < flow.limits.reserved);
  }

  ReadyJob grant(std::unique_ptr<Job> job, Flow &flow) {
    ++active;
    ++activeKeyed;
    if (flow.active < flow.limits.reserved) {
      --unusedReserved;
    }
    ++flow.active;
    updateReady(flow);
    return {std::move(job), &flow, nextExecutor++ % pool.executors_.size()};
  }

  std::optional<ReadyJob> takeReady(RelativeTime now, Jobs &expired) {
    if (active >= capacity) {
      return std::nullopt;
    }
    if (!unkeyed.empty() && canStartUnkeyed()) {
      std::unique_ptr<Job> job(&unkeyed.front());
      unkeyed.pop_front();
      ++active;
      return ReadyJob{std::move(job), nullptr, nextExecutor++ % pool.executors_.size()};
    }
    while (canStartKeyed()) {
      auto *flow = nextReadyFlow();
      if (!flow) {
        break;
      }
      auto &head = flow->pending.front();
      pendingRecorder->set(--pendingKeyed);
      if (head.request.deadline && *head.request.deadline <= now) {
        // The flow keeps its turn. The periodic sweep handles jobs behind the head.
        expired.splice(expired.end(), flow->pending, flow->pending.begin());
        updateReady(*flow);
        continue;
      }
      updateReady(*flow, false);
      flow->pending.pop_front();
      return grant(std::unique_ptr<Job>(&head), *flow);
    }
    return std::nullopt;
  }

  // Start everything that can run now. Every state change calls this in the same
  // critical section, so runnable work never waits for another event.
  void drain(RelativeTime now, Batch &batch, bool pendingRemoved = false) {
    while (auto job = takeReady(now, batch.expired)) {
      batch.jobs.push_back(std::move(*job));
    }
    if (pendingRemoved || !batch.jobs.empty() || !batch.expired.empty()) {
      wakeProducers(batch.wakeups);
    }
  }

  void wakeProducers(ProducerWakeups &wakeups) {
    if ((waitingProducers != 0 || !producers.empty()) && (stopping || !full())) {
      wakeups.splice(wakeups.end(), producers);
      changed.notify_all();
    }
  }

  static void discard(Jobs &discarded, KeyedDiscardReason reason) {
    discarded.clear_and_dispose([reason](Job *job) {
      std::unique_ptr<Job> owner(job);
      if (owner->request.onDiscard) {
        owner->request.onDiscard(reason);
      }
    });
  }

  void finish(Batch &batch, size_t firstJob = 0) {
    for (auto i = firstJob; i < batch.jobs.size(); ++i) {
      launch(std::move(batch.jobs[i]));
    }
    for (auto &wait : batch.wakeups) {
      wait->post();
    }
    discard(batch.expired, KeyedDiscardReason::kExpired);
  }

  void sweepExpired(RelativeTime now, Jobs &expired) {
    auto next = kNoDeadline;
    const auto alreadyExpired = expired.size();
    for (auto &[uid, flow] : flows) {
      const auto before = expired.size();
      for (auto job = flow.pending.begin(); job != flow.pending.end();) {
        auto current = job++;
        if (const auto &deadline = current->request.deadline; !deadline) {
          continue;
        } else if (*deadline <= now) {
          expired.splice(expired.end(), flow.pending, current);
        } else {
          next = std::min(next, *deadline);
        }
      }
      if (expired.size() != before) {
        updateReady(flow);
      }
    }
    nextDeadline = next;
    pendingKeyed -= expired.size() - alreadyExpired;
    pendingRecorder->set(pendingKeyed);
  }

  // Requests behind a stalled pool still get a timely reply. Enqueueing never wakes
  // this thread: it polls a lower bound of the pending deadlines.
  void expireJobs() {
    std::unique_lock lock(mutex);
    while (!stopping) {
      expiryWake.wait_for(lock, kExpiryInterval);
      const auto now = RelativeTime::now();
      if (stopping || now < nextDeadline) {
        continue;
      }
      Batch batch;
      sweepExpired(now, batch.expired);
      if (batch.expired.empty()) {
        continue;
      }
      wakeProducers(batch.wakeups);
      lock.unlock();
      finish(batch);
      lock.lock();
    }
  }

  void dispatch(bool pendingRemoved = false) {
    Batch batch;
    const auto now = RelativeTime::now();
    {
      std::lock_guard lock(mutex);
      drain(now, batch, pendingRemoved);
    }
    finish(batch);
  }

  void launch(ReadyJob job) {
    auto *executor = pool.executors_[job.executor].get();
    execute(std::move(job)).scheduleOn(executor).start([](auto &&) {});
  }

  // Runs a job, then keeps the worker for the next job its completion makes runnable.
  CoTask<void> execute(ReadyJob ready) {
    while (true) {
      auto *flow = ready.flow;
      {
        auto job = std::move(ready.job);
        job->request.onDiscard = nullptr;
        auto result = co_await folly::coro::co_awaitTry(std::move(job->task));
        if (UNLIKELY(result.hasException())) {
          XLOGF(FATAL, "DynamicCoroutinesPool has exception: {}", result.exception().what());
        }
      }
      auto next = complete(flow);
      if (!next) {
        co_return;
      }
      ready = std::move(*next);
    }
  }

  std::optional<ReadyJob> complete(Flow *flow) {
    Batch batch;
    const auto now = RelativeTime::now();
    {
      std::lock_guard lock(mutex);
      --active;
      if (flow) {
        --activeKeyed;
        --flow->active;
        if (flow->active < flow->limits.reserved) {
          ++unusedReserved;
        }
        updateReady(*flow);
      }
      const bool refreshGauge = active >= capacity || stopping;
      drain(now, batch);
      if (refreshGauge) {
        updateWorkerGauge();
      }
      if (stopping && active == 0) {
        changed.notify_all();
      }
    }
    std::optional<ReadyJob> next;
    if (!batch.jobs.empty()) {
      next = std::move(batch.jobs.front());
    }
    finish(batch, next ? 1 : 0);
    return next;
  }

  void updateWorkerGauge() { pool.coroutinesNumRecorder_->set(std::max(capacity, active)); }

  DynamicCoroutinesPool &pool;
  const uint32_t queueSize;
  const uint32_t reserveUnkeyed;
  const uint32_t keyedQueueSize;
  monitor::Recorder::TagRef<monitor::ValueRecorder> pendingRecorder;
  std::unique_ptr<const UidQosPolicy> policy;
  mutable std::mutex mutex;
  std::condition_variable changed;
  std::condition_variable expiryWake;
  std::thread expiryThread;
  std::unordered_map<uint32_t, Flow> flows;
  FlowList<&Flow::ready> ready;
  FlowList<&Flow::readyReserved> readyReserved;
  Jobs unkeyed;
  ProducerWakeups producers;
  // No pending job expires earlier. A dispatched job can leave it stale until the next sweep.
  RelativeTime nextDeadline{kNoDeadline};
  size_t flowTrimSize{kMinCachedFlows};
  size_t nextExecutor{};
  uint32_t capacity{};
  uint32_t keyedCapacity{};
  uint32_t active{};
  uint32_t activeKeyed{};
  uint32_t unusedReserved{};
  uint32_t pendingKeyed{};
  uint32_t waitingProducers{};
  bool keyedClosed{};
  bool stopping{};
};

DynamicCoroutinesPool::DynamicCoroutinesPool(const Config &config,
                                             std::string_view name,
                                             uint32_t executorShards,
                                             bool bindNuma,
                                             uint32_t reserveUnkeyed)
    : config_(config),
      queue_(config_.queue_size()),
      coroutinesNumRecorder_(currentCoroutinesNum.getRecoderWithTag(monitor::instanceTagSet(std::string{name}))),
      name_(name) {
  if (executorShards == 0 || executorShards > config.threads_num()) {
    throw StatusException(Status(StatusCode::kInvalidArg, "executor shards must be between 1 and threads_num"));
  }
  auto factories =
      bindNuma ? createNumaThreadFactories(name, executorShards) : std::vector<std::shared_ptr<folly::ThreadFactory>>{};
  executors_.reserve(executorShards);
  for (auto i = 0u; i < executorShards; ++i) {
    auto threads = config.threads_num() / executorShards + (i < config.threads_num() % executorShards);
    auto threadName = executorShards == 1 ? std::string(name) : fmt::format("{}-{}", name, i);
    executors_.push_back(std::make_unique<folly::CPUThreadPoolExecutor>(
        std::make_pair(threads, threads),
        bindNuma ? factories[i] : std::make_shared<folly::NamedThreadFactory>(threadName)));
  }
  if (config_.uid_qos().enabled()) {
    keyedQueue_ = std::make_shared<KeyedQueue>(*this, reserveUnkeyed);
    uidQosGuard_ = config_.uid_qos().addCallbackGuard([this] { keyedQueue_->updatePolicy(config_.uid_qos()); });
  }
  guard_ = config_.addCallbackGuard([this] { setCoroutinesNum(config_.coroutines_num()); });
}

DynamicCoroutinesPool::~DynamicCoroutinesPool() { stopAndJoin(); }

uint32_t DynamicCoroutinesPool::keyedPending() const { return keyedQueue_ ? keyedQueue_->pending() : 0; }

void DynamicCoroutinesPool::stopKeyedAdmission() {
  if (keyedQueue_) {
    keyedQueue_->stopAdmission();
  }
}

folly::Function<void()> DynamicCoroutinesPool::makeKeyedOwnerStopper(const std::atomic<bool> &ownerStopped) const {
  return [queue = std::weak_ptr<KeyedQueue>(keyedQueue_), &ownerStopped] {
    if (auto state = queue.lock()) {
      state->stopAdmission(&ownerStopped);
    }
  };
}

DynamicCoroutinesPool::KeyedEnqueueResult DynamicCoroutinesPool::tryEnqueueKeyed(CoTask<void> &&task,
                                                                                 KeyedRequest request) {
  return keyedQueue_ ? keyedQueue_->push(std::move(task), std::move(request)) : KeyedEnqueueResult::kStopped;
}

void DynamicCoroutinesPool::enqueue(CoTask<void> &&task) {
  if (keyedQueue_) {
    keyedQueue_->pushUnkeyed(std::move(task));
  } else {
    queue_.enqueue(std::make_unique<CoTask<void>>(std::move(task)));
  }
}

bool DynamicCoroutinesPool::tryEnqueue(CoTask<void> &&task) {
  return keyedQueue_ ? keyedQueue_->tryPushUnkeyed(std::move(task))
                     : queue_.try_enqueue(std::make_unique<CoTask<void>>(std::move(task)));
}

CoTask<void> DynamicCoroutinesPool::coEnqueue(CoTask<void> &&task) {
  if (auto queue = keyedQueue_) {
    co_await queue->coPushUnkeyed(std::move(task));
  } else {
    co_await queue_.co_enqueue(std::make_unique<CoTask<void>>(std::move(task)));
  }
}

Result<Void> DynamicCoroutinesPool::start() { return setCoroutinesNum(config_.coroutines_num()); }

Result<Void> DynamicCoroutinesPool::stopAndJoin() {
  if (stopped_.exchange(true)) {
    XLOGF(DBG, "coroutines pool {} is already stopped.", fmt::ptr(this));
    return Void{};
  }
  if (guard_) {
    guard_->dismiss();  // disable coroutines num hot updated.
  }
  if (uidQosGuard_) {
    uidQosGuard_->dismiss();
  }
  std::shared_ptr<KeyedQueue> queue;
  {
    std::lock_guard lock(mutex_);
    queue = keyedQueue_;
  }
  if (queue) {
    queue->stopAndJoin();
  } else {
    RETURN_AND_LOG_ON_ERROR(setCoroutinesNum(0));
    afterCoroutineStop();
    folly::coro::blockingWait(baton_);
  }
  for (auto &executor : executors_) {
    executor->join();
  }
  return Void{};
}

Result<Void> DynamicCoroutinesPool::setCoroutinesNum(uint32_t num) {
  auto lock = std::unique_lock(mutex_);
  if (num != 0 && stopped_.load()) {
    return makeError(StatusCode::kInvalidArg, "cannot resize a stopped coroutine pool");
  }
  auto threads = config_.threads_num();
  if (num != 0 && threads < executors_.size()) {
    return makeError(StatusCode::kInvalidArg, "threads_num must be at least the number of executor shards");
  }
  // Stopping must still drain workers if a rejected config update left an invalid thread count.
  if (num != 0) {
    for (auto i = 0ul; i < executors_.size(); ++i) {
      auto count = threads / executors_.size() + (i < threads % executors_.size());
      if (executors_[i]->numThreads() != count) {
        executors_[i]->setNumThreads(count, true);
      }
    }
  }

  if (keyedQueue_) {
    if (num != coroutinesNum_) {
      if (num != 0) {
        RETURN_ON_ERROR(keyedQueue_->startExpiryTimer());
      }
      coroutinesNum_ = num;
      auto discarded = keyedQueue_->setCapacity(num);
      lock.unlock();
      keyedQueue_->scheduleDispatch(std::move(discarded));
    }
    return Void{};
  }

  if (num == coroutinesNum_) {
    coroutinesNumRecorder_->set(*currentRunning_.lock());
    return Void{};
  }

  XLOGF(INFO, "pool {} coroutines num {} -> {}", fmt::ptr(this), coroutinesNum_, num);
  if (coroutinesNum_ < num) {
    // increase coroutines num.
    auto inc = num - coroutinesNum_;
    for (; coroutinesNum_ < num; ++coroutinesNum_) {
      run().scheduleOn(executors_[coroutinesNum_ % executors_.size()].get()).start();
    }
    auto guard = currentRunning_.lock();
    coroutinesNumRecorder_->set(*guard += inc);
  } else {
    // decrease coroutines num.
    for (; coroutinesNum_ > num; --coroutinesNum_) {
      queue_.enqueue(nullptr);
    }
  }
  return Void{};
}

CoTask<void> DynamicCoroutinesPool::run() {
  SCOPE_EXIT { afterCoroutineStop(); };

  while (true) {
    auto task = co_await queue_.co_dequeue();
    if (task == nullptr) {
      co_return;
    }

    auto result = co_await folly::coro::co_awaitTry(std::move(*task));
    if (UNLIKELY(result.hasException())) {
      XLOGF(FATAL, "DynamicCoroutinesPool has exception: {}", result.exception().what());
      co_return;
    }
  }
}

void DynamicCoroutinesPool::afterCoroutineStop() {
  auto guard = currentRunning_.lock();
  auto now = --*guard;
  coroutinesNumRecorder_->set(now);
  if (now == 0) {
    baton_.post();
  }
}

}  // namespace hf3fs
