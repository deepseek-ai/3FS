#include "DirectoryShard.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/CurrentExecutor.h>
#include <limits>

#include "common/monitor/Recorder.h"

namespace hf3fs::meta_cache_directory::server {
namespace {
bool stopRequested(const std::atomic<bool> *stopping) { return stopping && stopping->load(std::memory_order_relaxed); }

BootTime expirySlot(BootTime time) {
  return BootTime(std::chrono::floor<std::chrono::seconds>(time.time_since_epoch()));
}

// Publication must be one lock-free store: a reader may sample the word at any
// time, and a non-lock-free atomic_ref would be a read-modify-write.
static_assert(std::atomic_ref<uint64_t>::is_always_lock_free,
              "cache directory public words must be published with a lock-free store");
static_assert(std::atomic_ref<uint64_t>::required_alignment == sizeof(uint64_t),
              "cache directory public words must be naturally aligned");

std::map<uint32_t, ShardDescriptor> indexDescriptors(std::vector<ShardDescriptor> descriptors) {
  std::map<uint32_t, ShardDescriptor> indexed;
  for (auto &descriptor : descriptors) indexed.emplace(descriptor.shard, std::move(descriptor));
  return indexed;
}

// Registration traffic of this table, and the stale registrations its recovery
// scan reclaimed from commit fences.
monitor::CountRecorder beginAccepted("meta_cache_directory.server.begin");
monitor::CountRecorder beginRejected("meta_cache_directory.server.begin_rejected");
monitor::CountRecorder finishAccepted("meta_cache_directory.server.finish");
monitor::CountRecorder finishRejected("meta_cache_directory.server.finish_rejected");
monitor::CountRecorder recoveredRegistrations("meta_cache_directory.server.recovered");
monitor::LatencyRecorder tombstoneCleanupLatency("meta_cache_directory.server.tombstone_cleanup_latency");
// Private state size, tagged by instance (the lowest served shard): active
// registrations, client identities and buckets with writers (LOCKED words).
// Reported until changed, including zero.
monitor::ValueRecorder activeRegistrationsGauge("meta_cache_directory.server.active_registrations",
                                                std::nullopt,
                                                /*resetWhenCollect=*/false,
                                                /*reportZero=*/true);
monitor::ValueRecorder clientsGauge("meta_cache_directory.server.clients",
                                    std::nullopt,
                                    /*resetWhenCollect=*/false,
                                    /*reportZero=*/true);
monitor::ValueRecorder activeBucketsGauge("meta_cache_directory.server.active_buckets",
                                          std::nullopt,
                                          /*resetWhenCollect=*/false,
                                          /*reportZero=*/true);

Result<Void> counted(monitor::CountRecorder &accepted, monitor::CountRecorder &rejected, Result<Void> result) {
  (result ? accepted : rejected).addSample(1);
  return result;
}

monitor::TagSet gaugeTagFor(const std::map<uint32_t, ShardDescriptor> &descriptors) {
  const auto lowest = descriptors.empty() ? 0u : descriptors.begin()->first;
  return monitor::TagSet{{monitor::TagKey::kInstance, std::to_string(lowest)}};
}
}  // namespace

Result<std::shared_ptr<DirectoryShard>> DirectoryShard::create(const net::AddressList &addresses,
                                                               std::vector<uint32_t> shards,
                                                               size_t maxRegistrations,
                                                               size_t maxClients) {
  std::sort(shards.begin(), shards.end());
  shards.erase(std::unique(shards.begin(), shards.end()), shards.end());

  // The served shards and listen addresses come from this process's own
  // configuration, so a bad value is a bug rather than a runtime condition.
  XLOGF_IF(FATAL, shards.empty() || addresses.empty(), "directory requires a valid shard and RDMA addresses");
  for (auto shard : shards) XLOGF_IF(FATAL, shard >= Layout::shardCount(), "cache shard {} is out of range", shard);
  for (const auto &address : addresses)
    XLOGF_IF(FATAL, !address.isRDMA(), "directory requires RDMA addresses, got {}", address);
  if (net::IBDevice::all().empty()) return makeError(RPCCode::kIBDeviceNotFound);

  net::RDMABuf table = net::RDMABuf::allocate(Layout::shardBytes(), net::RDMABuf::kRemoteReadFlags);
  if (!table) return makeError(StatusCode::kNotEnoughMemory, "cannot allocate cache directory table");
  // RDMABuf::allocate uses memalign, which does not zero memory; the public
  // words must start as version 0.
  std::memset(table.ptr(), 0, Layout::shardBytes());

  // Served shards share a table and start with the same identity. Each logical
  // shard can later change its identity without resetting the shared state.
  std::vector<ShardDescriptor> descriptors;
  const auto instance = Uuid::random();
  for (auto shard : shards) {
    ShardDescriptor descriptor;
    descriptor.instanceId = instance;
    descriptor.shard = shard;
    descriptor.addresses.assign(addresses.begin(), addresses.end());
    descriptor.memory = table.toRemoteBuf();
    descriptor.commitValueCache = true;
    descriptor.check();
    descriptors.push_back(std::move(descriptor));
  }

  // The constructor is private so tests must go through the public factories.
  return std::shared_ptr<DirectoryShard>(
      new DirectoryShard(std::move(table), std::move(descriptors), maxRegistrations, maxClients));
}

DirectoryShard::DirectoryShard(net::RDMABuf table,
                               std::vector<ShardDescriptor> descriptors,
                               size_t maxRegistrations,
                               size_t maxClients)
    : table_(std::move(table)),
      descriptors_(indexDescriptors(std::move(descriptors))),
      words_{reinterpret_cast<uint64_t *>(table_.ptr()), Layout::bucketsPerShard()},
      maxRegistrations_(maxRegistrations),
      maxClients_(maxClients),
      gaugeTag_(gaugeTagFor(descriptors_)) {
  reportState();
}

DirectoryShard::DirectoryShard(std::vector<ShardDescriptor> descriptors,
                               std::span<uint64_t> words,
                               size_t maxRegistrations,
                               size_t maxClients)
    : descriptors_(indexDescriptors(std::move(descriptors))),
      words_(words),
      maxRegistrations_(maxRegistrations),
      maxClients_(maxClients),
      gaugeTag_(gaugeTagFor(descriptors_)) {
  reportState();
}

void DirectoryShard::reportState() const {
  activeRegistrationsGauge.set(static_cast<int64_t>(activeRegistrations_), gaugeTag_);
  clientsGauge.set(static_cast<int64_t>(clients_.size()), gaugeTag_);
  activeBucketsGauge.set(static_cast<int64_t>(buckets_.size()), gaugeTag_);
}

ShardDescriptor DirectoryShard::descriptor(uint32_t shard) const {
  std::lock_guard lock(mutex_);
  auto it = descriptors_.find(shard);
  XLOGF_IF(FATAL, it == descriptors_.end(), "cache shard {} is not served by this directory instance", shard);
  return it->second;
}

bool DirectoryShard::serves(uint32_t shard) const {
  std::lock_guard lock(mutex_);
  return descriptors_.contains(shard);
}

Result<Void> DirectoryShard::checkInstance(uint32_t shard, const Uuid &instanceId) const {
  std::lock_guard lock(mutex_);
  auto it = descriptors_.find(shard);
  if (it == descriptors_.end() || it->second.instanceId != instanceId)
    return makeError(StatusCode::kInvalidArg, "cache directory instance mismatch");
  return Void{};
}

ShardDescriptor DirectoryShard::rearm(uint32_t shard) {
  std::lock_guard lock(mutex_);
  auto it = descriptors_.find(shard);
  XLOGF_IF(FATAL, it == descriptors_.end(), "cache shard {} is not served by this directory table", shard);
  it->second.instanceId = Uuid::random();
  return it->second;
}

void DirectoryShard::setLimits(size_t maxRegistrations, size_t maxClients) {
  XLOGF_IF(FATAL, !maxRegistrations || !maxClients, "directory limits must be positive");
  std::lock_guard lock(mutex_);
  maxRegistrations_ = maxRegistrations;
  maxClients_ = maxClients;
}

Result<Void> DirectoryShard::validateLocked(uint32_t shard, const Uuid &instanceId, const AttemptId &attempt) const {
  if (descriptors_.empty()) return makeError(StatusCode::kInvalidConfig, "invalid directory shard");
  auto descriptor = descriptors_.find(shard);
  if (descriptor == descriptors_.end()) return makeError(StatusCode::kInvalidArg, "bucket outside directory shard");
  if (descriptor->second.instanceId == Uuid::zero() || !words_.data() || words_.size() != Layout::bucketsPerShard() ||
      reinterpret_cast<uintptr_t>(words_.data()) % std::atomic_ref<uint64_t>::required_alignment ||
      !maxRegistrations_ || !maxClients_) {
    return makeError(StatusCode::kInvalidConfig, "invalid directory shard");
  }
  if (instanceId != descriptor->second.instanceId)
    return makeError(RPCCode::kRequestRefused, "directory instance mismatch");
  if (!attempt.valid()) return makeError(StatusCode::kInvalidArg, "invalid attempt identity");
  return Void{};
}

Result<DirectoryShard::Client *> DirectoryShard::admitClient(const Uuid &clientId) {
  auto it = clients_.find(clientId);
  if (it == clients_.end()) {
    if (clients_.size() >= maxClients_)
      return makeError(StatusCode::kTooManyTokens, "directory client identity capacity exhausted");
    it = clients_.emplace(clientId, Client{}).first;
    reportState();
  }
  it->second.lastActivity = BootClock::now();
  return &it->second;
}

void DirectoryShard::rememberClosed(Client &client, const AttemptKey &key) {
  // A duplicate finish must not move an old tombstone into the current generation.
  if (!client.oldClosed.contains(key)) client.closed.insert(key);
}

DirectoryShard::Bucket &DirectoryShard::state(uint64_t bucket) {
  // Private state is per local bucket: served shards alias the same word, so
  // they must also share one writer count and one upper bound.
  const auto local = Layout::localBucket(bucket);
  auto [it, inserted] = buckets_.try_emplace(local);
  if (inserted) {
    it->second.upperBound = std::atomic_ref<uint64_t>(words_[local]).load(std::memory_order_acquire);
  }
  return it->second;
}

void DirectoryShard::publish(uint64_t bucket, uint64_t value) {
  // Atomic aligned publication and the RPC response order are necessary. The
  // deployment must also guarantee CPU-store visibility and non-tearing RDMA
  // reads on its NIC/PCIe platform; the C++ memory model alone cannot prove it.
  std::atomic_ref<uint64_t>(words_[Layout::localBucket(bucket)]).store(value, std::memory_order_release);
}

void DirectoryShard::publish(uint64_t bucket) {
  const auto local = Layout::localBucket(bucket);
  const auto &current = buckets_.at(local);
  publish(bucket, current.writers ? kLocked : current.upperBound);
  if (!current.writers) buckets_.erase(local);
}

Result<Void> DirectoryShard::begin(uint32_t shard,
                                   const Uuid &instanceId,
                                   const AttemptId &attempt,
                                   std::vector<uint64_t> buckets,
                                   const CommitFence &commitFence) {
  return counted(beginAccepted, beginRejected, beginImpl(shard, instanceId, attempt, std::move(buckets), commitFence));
}

Result<Void> DirectoryShard::beginImpl(uint32_t shard,
                                       const Uuid &instanceId,
                                       const AttemptId &attempt,
                                       std::vector<uint64_t> buckets,
                                       const CommitFence &commitFence) {
  RETURN_ON_ERROR(commitFence.validate());
  if (buckets.empty()) return makeError(StatusCode::kInvalidArg, "empty registration");
  // Validate the requested logical shard, not just agreement among its buckets:
  // different shards may share the same table and initial instance identity.
  if (shard >= Layout::shardCount()) return makeError(StatusCode::kInvalidArg, "invalid directory shard");
  for (auto bucket : buckets)
    if (bucket >= Layout::bucketCount() || Layout::shardFor(bucket) != shard)
      return makeError(StatusCode::kInvalidArg, "bucket does not belong to requested shard");
  std::sort(buckets.begin(), buckets.end());
  buckets.erase(std::unique(buckets.begin(), buckets.end()), buckets.end());

  // One attempt may hold one registration per shard; a transaction that touches
  // several shards of this instance registers once for each of them.
  const AttemptKey key{attempt.sequence, shard};
  std::lock_guard lock(mutex_);
  RETURN_ON_ERROR(validateLocked(shard, instanceId, attempt));
  auto client = admitClient(attempt.clientId);
  RETURN_ON_ERROR(client);
  if (auto it = (*client)->active.find(key); it != (*client)->active.end()) {
    if (it->second.buckets != buckets || it->second.commitFence != commitFence)
      return makeError(StatusCode::kInvalidArg, "attempt already binds another registration");
    // A retried begin re-confirms LOCKED visibility without recounting.
    for (auto bucket : buckets) publish(bucket, kLocked);
    return Void{};
  }
  // Only attempts that were actually closed are rejected; a begin that merely
  // arrives out of order is still admitted.
  if ((*client)->isClosed(key)) return makeError(RPCCode::kRequestRefused, "attempt is already closed");
  if (activeRegistrations_ >= maxRegistrations_)
    return makeError(RPCCode::kRequestRefused, "directory registration capacity reached");

  // Validate and seed the complete batch before changing any writer count.
  // state() seeds a new bucket from the published word, so the bound is read
  // once. A rejected batch changes no writer count and no registration; the
  // private entries it seeded for otherwise idle buckets are dropped again so
  // that rejections cannot accumulate state.
  auto seeded = [&](Result<Void> error) {
    for (auto bucket : buckets) {
      auto it = buckets_.find(Layout::localBucket(bucket));
      if (it != buckets_.end() && it->second.writers == 0) buckets_.erase(it);
    }
    return error;
  };
  for (auto bucket : buckets) {
    auto &current = state(bucket);
    if (!isCacheVersion(current.upperBound))
      return seeded(makeError(StatusCode::kDataCorruption, "public bucket has no matching private state"));
    if (current.writers == std::numeric_limits<uint32_t>::max())
      return seeded(makeError(RPCCode::kRequestRefused, "bucket writer count exhausted"));
  }

  const auto &registration =
      (*client)->active.emplace(key, Registration{std::move(buckets), commitFence, BootClock::now()}).first->second;
  expiry_[shard][expirySlot(registration.startedAt)].emplace(attempt.clientId, key);
  ++activeRegistrations_;
  for (auto bucket : registration.buckets) {
    ++buckets_.at(Layout::localBucket(bucket)).writers;
    publish(bucket, kLocked);
  }
  reportState();
  return Void{};
}

void DirectoryShard::finishLocked(const Uuid &clientId,
                                  Client &client,
                                  std::map<AttemptKey, Registration>::iterator it,
                                  std::optional<uint64_t> upperBound) {
  // Merge the bound first, then release this attempt's single count.
  for (auto bucket : it->second.buckets) {
    auto &current = buckets_.at(Layout::localBucket(bucket));
    if (upperBound) {
      if (*upperBound > current.upperBound) {
        current.upperBound = *upperBound;
      } else if (*upperBound == current.upperBound && current.upperBound < kVersionLimit - 1) {
        // Different transactions can share one FDB commit version. Neither
        // mutation payload is a snapshot of their combined effects, so reject
        // candidates tagged with that version once both registrations finish.
        // Saturate at the largest legal word; direct commit-value candidates
        // at that version are forbidden, while real snapshots remain usable.
        ++current.upperBound;
      }
    }
    --current.writers;
    publish(bucket);
  }
  auto &index = expiry_[it->first.second];
  auto slot = index.find(expirySlot(it->second.startedAt));
  if (slot != index.end()) {
    slot->second.erase({clientId, it->first});
    if (slot->second.empty()) index.erase(slot);
  }
  // A detached bucket belongs to recover(); finish never touches that snapshot.
  rememberClosed(client, it->first);
  client.active.erase(it);
  --activeRegistrations_;
}

Result<Void> DirectoryShard::finish(const Uuid &instanceId,
                                    uint32_t shard,
                                    const AttemptId &attempt,
                                    std::optional<uint64_t> upperBound) {
  return counted(finishAccepted, finishRejected, finishImpl(instanceId, shard, attempt, upperBound));
}

Result<Void> DirectoryShard::finishImpl(const Uuid &instanceId,
                                        uint32_t shard,
                                        const AttemptId &attempt,
                                        std::optional<uint64_t> upperBound) {
  if (upperBound && !isCacheVersion(*upperBound))
    return makeError(StatusCode::kInvalidArg, "invalid version upper bound");
  const AttemptKey key{attempt.sequence, shard};
  std::lock_guard lock(mutex_);
  RETURN_ON_ERROR(validateLocked(shard, instanceId, attempt));
  auto client = admitClient(attempt.clientId);
  RETURN_ON_ERROR(client);
  auto it = (*client)->active.find(key);
  if (it == (*client)->active.end()) {
    // Unknown or already closed: close the attempt so a late begin cannot
    // reopen it, and answer idempotently. A finish may overtake its begin.
    rememberClosed(**client, key);
    return Void{};
  }
  finishLocked(attempt.clientId, **client, it, upperBound);
  reportState();
  return Void{};
}

CoTryTask<void> DirectoryShard::recover(ControlStore &store,
                                        uint32_t shard,
                                        Duration staleFor,
                                        Duration closedRetention,
                                        size_t batch,
                                        size_t concurrency,
                                        Duration clientIdleRetention,
                                        const std::atomic<bool> *stopping,
                                        size_t clientCleanupBatch) {
  if (staleFor < 0_ns || closedRetention < 0_ns || clientIdleRetention < 0_ns || !batch || !concurrency ||
      !clientCleanupBatch)
    co_return makeError(StatusCode::kInvalidArg);
  if (!serves(shard)) co_return makeError(StatusCode::kInvalidArg, "cache shard is not served by this directory table");

  if (stopRequested(stopping)) co_return makeError(StatusCode::kInterrupted);
  const auto now = BootClock::now();
  const auto cutoff = now - std::chrono::nanoseconds(staleFor);
  co_await cleanupClients(now - std::chrono::nanoseconds(closedRetention),
                          now - std::chrono::nanoseconds(clientIdleRetention),
                          clientCleanupBatch,
                          stopping);
  if (stopRequested(stopping)) co_return makeError(StatusCode::kInterrupted);

  auto expired = takeExpired(shard, cutoff);
  // Anything still active at exit (fresh, failed or stopped) remains recoverable.
  SCOPE_EXIT { requeueActive(expired, batch); };
  // The detached sets are immutable. Copy only identities, without the state
  // lock or an extra active lookup; recoverBatch owns classification and finish.
  size_t count = 0;
  for (const auto &[slot, entries] : expired) count += entries.size();
  std::vector<RegistrationKey> keys;
  keys.reserve(count);
  for (const auto &[slot, entries] : expired) keys.insert(keys.end(), entries.begin(), entries.end());
  co_return co_await recoverRegistrations(store, keys, cutoff, batch, concurrency, stopping);
}

CoTask<void> DirectoryShard::cleanupClients(BootTime closedCutoff,
                                            BootTime clientCutoff,
                                            size_t batch,
                                            const std::atomic<bool> *stopping) {
  const auto started = std::chrono::steady_clock::now();
  SCOPE_EXIT { tombstoneCleanupLatency.addSample(std::chrono::steady_clock::now() - started); };
  {
    std::lock_guard lock(mutex_);
    batch = std::min(batch, clients_.size());
  }
  if (!batch) co_return;
  // Allocate only one batch, outside the state lock. New clients may be visited
  // later in this pass but cannot be expired by its fixed cutoffs.
  std::vector<Client::Closed> retired;
  retired.reserve(batch);
  std::optional<Uuid> last;
  const auto executor = co_await folly::coro::co_current_executor;
  while (!stopRequested(stopping)) {
    bool more;
    {
      std::lock_guard lock(mutex_);
      auto client = last ? clients_.upper_bound(*last) : clients_.begin();
      bool clientsChanged = false;
      // Count every examined client, including active and not-yet-expired ones.
      for (size_t checked = 0; client != clients_.end() && checked < batch; ++checked) {
        last = client->first;
        auto &state = client->second;
        if (state.closedRotatedAt <= closedCutoff) {
          if (!state.oldClosed.empty()) {
            retired.emplace_back();
            retired.back().swap(state.oldClosed);
          }
          state.oldClosed.swap(state.closed);
          // Retain the sealed generation from its actual rotation, not the
          // beginning of a potentially slow multi-batch pass.
          state.closedRotatedAt = BootClock::now();
        }
        if (state.active.empty() && state.closed.empty() && state.oldClosed.empty() &&
            state.lastActivity <= clientCutoff) {
          client = clients_.erase(client);
          clientsChanged = true;
        } else {
          ++client;
        }
      }
      more = client != clients_.end();
      if (clientsChanged) reportState();
    }
    // Never carry a map iterator/reference across unlock. Destruction and the
    // scheduling handoff both happen outside the RPC state lock.
    retired.clear();
    if (!more) co_return;
    if (executor) co_await folly::coro::co_reschedule_on_current_executor;
  }
}

DirectoryShard::ExpiryBuckets DirectoryShard::takeExpired(uint32_t shard, BootTime cutoff) {
  std::lock_guard lock(mutex_);
  auto &index = expiry_[shard];
  ExpiryBuckets expired;
  while (!index.empty() && index.begin()->first <= cutoff) {
    expired.insert(index.extract(index.begin()));
  }
  return expired;
}

void DirectoryShard::requeueActive(const ExpiryBuckets &expired, size_t batch) {
  for (const auto &[slot, keys] : expired) {
    auto next = keys.begin();
    while (next != keys.end()) {
      std::lock_guard lock(mutex_);
      for (size_t count = 0; next != keys.end() && count < batch; ++next, ++count) {
        const auto &[clientId, attempt] = *next;
        auto client = clients_.find(clientId);
        if (client == clients_.end()) continue;
        auto it = client->second.active.find(attempt);
        if (it == client->second.active.end()) continue;
        // Set insertion is idempotent, including a finish/new begin racing the
        // detached snapshot. No pointer or iterator into a retired set is kept.
        expiry_[attempt.second][expirySlot(it->second.startedAt)].insert(*next);
      }
    }
  }
}

CoTryTask<void> DirectoryShard::recoverBatch(ControlStore &store,
                                             std::span<const RegistrationKey> keys,
                                             BootTime cutoff,
                                             const std::atomic<bool> *stopping) {
  // Only Token registrations need a snapshot across the FDB await.
  struct Pending {
    RegistrationKey key;
    CommitFence fence;
    BootTime startedAt;
  };
  std::vector<Pending> pending;
  std::vector<uint32_t> tokens;
  pending.reserve(keys.size());
  tokens.reserve(keys.size());
  if (stopRequested(stopping)) co_return makeError(StatusCode::kInterrupted);
  {
    std::lock_guard lock(mutex_);
    bool changed = false;
    for (const auto &key : keys) {
      const auto &[clientId, attempt] = key;
      auto client = clients_.find(clientId);
      if (client == clients_.end()) continue;
      auto it = client->second.active.find(attempt);
      if (it == client->second.active.end() || it->second.startedAt > cutoff) continue;
      const auto fence = it->second.commitFence;
      if (fence.isVersion()) {
        // A future U is already safe: caches with readVersion < U are rejected.
        finishLocked(clientId, client->second, it, fence.value);
        recoveredRegistrations.addSample(1);
        changed = true;
      } else {
        pending.push_back({key, fence, it->second.startedAt});
        tokens.push_back(static_cast<uint32_t>(fence.value));
      }
    }
    if (changed) reportState();
  }
  if (stopRequested(stopping)) co_return makeError(StatusCode::kInterrupted);
  if (pending.empty()) co_return Void{};
  auto bound = co_await store.fenceTokens(tokens);
  CO_RETURN_ON_ERROR(bound);

  // A successful in-flight barrier is applied even if stop was requested.
  std::lock_guard lock(mutex_);
  bool changed = false;
  for (const auto &entry : pending) {
    const auto &[clientId, attempt] = entry.key;
    auto client = clients_.find(clientId);
    if (client == clients_.end()) continue;
    auto it = client->second.active.find(attempt);
    if (it == client->second.active.end() || it->second.startedAt != entry.startedAt ||
        it->second.commitFence != entry.fence)
      continue;
    finishLocked(clientId, client->second, it, *bound);
    changed = true;
    recoveredRegistrations.addSample(1);
  }
  if (changed) reportState();
  co_return Void{};
}

CoTryTask<void> DirectoryShard::recoverRegistrations(ControlStore &store,
                                                     const std::vector<RegistrationKey> &keys,
                                                     BootTime cutoff,
                                                     size_t batch,
                                                     size_t concurrency,
                                                     const std::atomic<bool> *stopping) {
  if (stopRequested(stopping)) co_return makeError(StatusCode::kInterrupted);
  if (keys.empty()) co_return Void{};
  std::atomic<size_t> next = 0;
  auto worker = [&]() -> CoTryTask<void> {
    Status error = Status::OK;
    const auto executor = co_await folly::coro::co_current_executor;
    while (!stopRequested(stopping)) {
      const auto first = next.fetch_add(batch, std::memory_order_relaxed);
      if (first >= keys.size() || stopRequested(stopping)) break;
      const auto count = std::min(batch, keys.size() - first);
      auto recovered = co_await recoverBatch(store, std::span(keys).subspan(first, count), cutoff, stopping);
      if (!recovered) error = recovered.error();
      if (next.load(std::memory_order_relaxed) < keys.size() && executor)
        co_await folly::coro::co_reschedule_on_current_executor;
    }
    if (!error.isOK()) co_return makeError(error);
    co_return Void{};
  };

  std::vector<CoTryTask<void>> tasks;
  const auto workers = std::min(concurrency, (keys.size() - 1) / batch + 1);
  tasks.reserve(workers);
  for (size_t i = 0; i < workers; ++i) tasks.push_back(worker());
  auto results = co_await folly::coro::collectAllRange(std::move(tasks));
  if (stopRequested(stopping)) co_return makeError(StatusCode::kInterrupted);
  for (auto &result : results) CO_RETURN_ON_ERROR(result);
  co_return Void{};
}

}  // namespace hf3fs::meta_cache_directory::server
