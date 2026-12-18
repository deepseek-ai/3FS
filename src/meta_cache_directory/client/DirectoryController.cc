#include "DirectoryController.h"

#include <folly/Random.h>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>

#include "common/monitor/Recorder.h"

namespace hf3fs::meta_cache_directory::client {
namespace {

monitor::CountRecorder drainSubmitted("meta_cache_directory.client.drain_submitted");
monitor::CountRecorder bypassCompleted("meta_cache_directory.client.bypass_completed");

}  // namespace

const DirectoryController::Config DirectoryController::kDefaultConfig;

DirectoryController::DirectoryController(ControlStore &store,
                                         Directory &directory,
                                         ControlView &view,
                                         const Config &config)
    : store_(store),
      directory_(directory),
      view_(view),
      config_(config) {
  XLOGF_IF(FATAL, !view.belongsTo(store), "DirectoryController's ControlView must observe its ControlStore");
}

DirectoryController::~DirectoryController() { folly::coro::blockingWait(stop()); }

bool DirectoryController::start(CPUExecutorGroup &executor) {
  if (runner_) return false;
  runner_ = std::make_unique<BackgroundRunner>(executor);
  return runner_->start(
      "CacheDirectoryController",
      [this]() -> CoTask<void> {
        auto result = co_await pollOnce();
        if (!result) XLOGF(WARN, "Cache directory control round failed: {}", result.error());
      },
      [this] {
        const auto interval = config_.poll_interval();
        return interval + interval * (folly::Random::rand32() % 25) * 0.01;
      });
}

CoTask<void> DirectoryController::stop() {
  if (runner_) {
    co_await runner_->stopAll();
    runner_.reset();
  }
}

void DirectoryController::backoff(uint32_t shard) {
  if (auto it = states_.find(shard); it != states_.end()) {
    const auto backoff = config_.retry_backoff();
    const auto jitter = std::chrono::nanoseconds(backoff.count() * (folly::Random::rand32() % 100) / 100);
    it->second.retryAt = BootClock::now() + std::chrono::nanoseconds(backoff) + jitter;
  }
}

void DirectoryController::prepare(uint32_t shard, std::vector<DueProbe> &probes, std::vector<Transition> &transitions) {
  // Shared with permit refresh: no extra kv read per shard per round. A shard
  // that was never observed never authorizes a transition.
  const auto observed = view_.observe(shard);
  if (!observed.valid) return;
  if (!observed.control || observed.control->mode == Control::Mode::Bypass) {
    if (states_.erase(shard)) refreshPending_ = true;
    return;
  }

  const auto &control = *observed.control;
  const auto descriptor = control.descriptor;
  auto &s = states_[shard];
  if (s.descriptor != descriptor) {
    s = State{};
    s.descriptor = descriptor;
  }
  const auto now = BootClock::now();
  if (now < s.retryAt) return;

  if (control.mode == Control::Mode::Drain || s.deactivation) {
    if (!s.deactivation) s.deactivation.emplace(descriptor);
    // The first step confirms DRAIN from FDB. Until its deadline, subsequent
    // rounds keep probing other shards instead of awaiting a safety sleep.
    if (s.deactivation->ready()) transitions.push_back(Transition{shard, descriptor, true});
  } else if (s.submitted) {
    // Unknown submissions must be reconciled even if networking has recovered.
    transitions.push_back(Transition{shard, descriptor, false});
  } else if (now >= s.nextProbe) {
    s.nextProbe = now + std::chrono::nanoseconds(config_.probe_interval());
    probes.push_back(DueProbe{shard, descriptor});
  }
}

void DirectoryController::applyProbes(const std::vector<DueProbe> &probes,
                                      const Result<std::vector<Result<Void>>> &rpc,
                                      std::vector<Transition> &transitions) {
  // A batch-level failure (transport, short response) fails every probed shard:
  // the batch is per server group, so that is exactly the node-level outcome.
  const bool rpcBatch = rpc && rpc->size() == probes.size();
  for (size_t index = 0; index < probes.size(); ++index) {
    const auto &probe = probes[index];
    const bool rpcOk = rpcBatch && (*rpc)[index];
    auto it = states_.find(probe.shard);
    if (it == states_.end()) continue;
    auto &s = it->second;
    if (s.descriptor != probe.descriptor) continue;
    if (rpcOk) {
      s.failedSince.reset();
    } else {
      if (!s.failedSince) s.failedSince = BootClock::now();
    }

    const bool submit =
        s.submitted || (s.failedSince && BootClock::now() - *s.failedSince >=
                                             std::chrono::nanoseconds(config_.retire_after_probe_failure()));
    if (submit) {
      s.submitted = true;
      transitions.push_back(Transition{probe.shard, probe.descriptor, false});
    }
  }
}

CoTryTask<bool> DirectoryController::runTransition(const Transition &transition) {
  if (transition.deactivate) {
    // The continuation retains its fresh DRAIN confirmation across rounds and
    // errors. No safety wait blocks this round.
    auto completed = co_await store_.tryDeactivate(*states_.at(transition.shard).deactivation);
    CO_RETURN_ON_ERROR(completed);
    if (!*completed) co_return false;
    bypassCompleted.addSample(1);
    co_return true;
  }

  // The submit is sticky before this coroutine is awaited, so an unknown response
  // is reconciled by a later round instead of being lost.
  auto changed = co_await store_.drain(transition.descriptor);
  CO_RETURN_ON_ERROR(changed);
  drainSubmitted.addSample(1);
  co_return changed->mode == Control::Mode::Bypass;
}

CoTryTask<void> DirectoryController::pollOnce() {
  if (polling_.test_and_set()) co_return makeError(RPCCode::kRequestRefused, "control round already running");
  SCOPE_EXIT { polling_.clear(); };

  Status error = Status::OK;
  std::vector<DueProbe> probes;
  std::vector<Transition> transitions;

  // Phase 1: advance every shard to its next I/O point. This only reads the
  // permit snapshot held in memory; no kv or network access happens here.
  for (uint32_t shard = 0; shard < Layout::shardCount(); ++shard) prepare(shard, probes, transitions);

  // Phase 2: one probe RPC per server for the whole round. The batch groups by
  // server address, so each node is contacted once instead of once per shard.
  if (!probes.empty()) {
    std::vector<ShardDescriptor> descriptors;
    descriptors.reserve(probes.size());
    for (const auto &probe : probes) descriptors.push_back(probe.descriptor);
    auto rpc = co_await directory_.probeBatch(std::move(descriptors));
    // Phase 3: a continuous failure window crossing becomes a DRAIN.
    applyProbes(probes, rpc, transitions);
  }

  // Phase 4: run every due shard's control I/O concurrently. Safety waits live
  // in per-shard continuations, so probes keep running while they elapse.
  auto recordResult = [&](uint32_t shard, const Result<bool> &result) {
    if (!result) {
      backoff(shard);
      error = result.error();
    } else if (*result) {
      states_.erase(shard);
      refreshPending_ = true;
    }
  };
  std::vector<CoTryTask<bool>> tasks;
  tasks.reserve(transitions.size());
  for (const auto &transition : transitions) tasks.push_back(runTransition(transition));
  auto results = co_await folly::coro::collectAllRange(std::move(tasks));
  for (size_t index = 0; index < results.size(); ++index) recordResult(transitions[index].shard, results[index]);

  if (refreshPending_) {
    // Refresh permits right away so blocked writers can re-route without
    // waiting for the periodic refresh. On failure the flag stays set and the
    // next round retries.
    CO_RETURN_ON_ERROR(co_await view_.refresh());
    refreshPending_ = false;
  }
  if (!error.isOK()) co_return makeError(error);
  co_return Void{};
}
}  // namespace hf3fs::meta_cache_directory::client
