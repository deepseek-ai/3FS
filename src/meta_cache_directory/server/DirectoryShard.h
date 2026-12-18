#pragma once

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <unordered_map>
#include <vector>

#include "common/monitor/Sample.h"
#include "meta_cache_directory/common/ControlStore.h"

namespace hf3fs::meta_cache_directory::server {

// One physical table and the CPU state machine that serializes updates to it.
// The table is registered read-only for peers on every local RDMA device, and
// the instance identity must never be reused after losing the private
// registrations. Tests attach an unregistered table instead.
//
// A table serves one or more logical shards (the multi-shard form is a test
// facility: it lets one 512 MiB table back every shard a node hosts). The served
// shards share this state machine, so their buckets alias: a word locked by a
// writer of one shard also locks the same local bucket of its siblings, and the
// published upper bound is the maximum over all of them. That is conservative
// (readers may wait longer and see a larger bound) but never unsafe. Shards of
// one table also share the registration and client-identity budgets. Each shard
// has its own serving identity and can rearm without resetting shared state.
class DirectoryShard {
 public:
  // Allocates the table, registers it, and builds the state machine. Every
  // served shard initially shares the instance, addresses and memory; later
  // rearming changes only that logical shard's instance identity.
  static Result<std::shared_ptr<DirectoryShard>> create(const net::AddressList &addresses,
                                                        std::vector<uint32_t> shards,
                                                        size_t maxRegistrations = 1000000,
                                                        size_t maxClients = 65536);
  // Attaches an externally owned table (tests); nothing is registered.
  DirectoryShard(std::vector<ShardDescriptor> descriptors,
                 std::span<uint64_t> words,
                 size_t maxRegistrations = 1000000,
                 size_t maxClients = 65536);

  // Immutable snapshots: rearming never changes descriptors already held by callers.
  ShardDescriptor descriptor(uint32_t shard) const;
  bool serves(uint32_t shard) const;
  Result<Void> checkInstance(uint32_t shard, const Uuid &instanceId) const;
  // The lifecycle must confirm the previous identity's safe retirement first.
  // Keep the MR, published words and all registrations, including in-flight recovery.
  ShardDescriptor rearm(uint32_t shard);
  // New admissions use the latest limits; reducing them never evicts existing state.
  void setLimits(size_t maxRegistrations, size_t maxClients);
  // The CPU-visible words; tests publish into them directly.
  std::span<uint64_t> words() { return words_; }

  Result<Void> begin(uint32_t shard,
                     const Uuid &instanceId,
                     const AttemptId &attempt,
                     std::vector<uint64_t> buckets,
                     const CommitFence &commitFence);
  // upperBound is a definite commit version or a bound obtained from the
  // registration's CommitFence; the caller guarantees its legality. Empty
  // means not committed. A completion names its shard because one attempt may
  // hold one registration per served shard. Distinct finishes with a bound
  // equal to the bucket's current upper bound raise it by one (saturating at
  // INT64_MAX); duplicate finishes are tombstones and never merge again.
  Result<Void> finish(const Uuid &instanceId,
                      uint32_t shard,
                      const AttemptId &attempt,
                      std::optional<uint64_t> upperBound);

  // Rotates tombstones, then detaches this shard's possibly expired one-second
  // buckets into a fixed list of identities. Each worker batch checks active,
  // completes Version fences locally and sends only Token fences to FDB.
  // `batch` bounds candidates per FDB batch and registrations per lock hold.
  // All workers are joined.
  // Entries still active at the end (fresh, failed or stopped) are requeued.
  // No active-table scan or persistent recovery cursor is needed.
  // Tombstone generations rotate at least closedRetention apart and are freed
  // outside the mutex. Client cleanup checks at most clientCleanupBatch clients
  // per lock hold and yields between batches. Empty clients are removed after
  // clientIdleRetention.
  // Stop prevents new work, joins in-flight fences and returns kInterrupted.
  // The optional stop flag must outlive this call. One caller per logical shard.
  CoTryTask<void> recover(ControlStore &store,
                          uint32_t shard,
                          Duration staleFor,
                          Duration closedRetention,
                          size_t batch,
                          size_t concurrency = 4,
                          Duration clientIdleRetention = 5_min,
                          const std::atomic<bool> *stopping = nullptr,
                          size_t clientCleanupBatch = 512);

 private:
  // Private state for a bucket with active writers, indexed by local bucket so
  // that served shards aliasing the same word share one entry. The published
  // word is overwritten with LOCKED by begin(), so the safe upper bound must be
  // kept here: seeded from the published word when the bucket becomes active,
  // merged with every finish, and written back when the last writer leaves.
  struct Bucket {
    uint64_t upperBound = 0;
    uint32_t writers = 0;
  };
  struct Registration {
    std::vector<uint64_t> buckets;  // global bucket ids
    CommitFence commitFence;
    BootTime startedAt{};
  };
  // One attempt may hold at most one registration per logical shard, and
  // closing it covers that shard only; within a client an attempt is its
  // sequence number.
  using AttemptKey = std::pair<uint64_t, uint32_t>;  // (sequence, shard)
  // Sequence numbers only have to be unique, never ordered. Tombstones in
  // either generation reject late begins; duplicate finishes do not renew them.
  struct Client {
    BootTime lastActivity = BootClock::now();
    std::map<AttemptKey, Registration> active;
    using Closed = std::set<AttemptKey>;
    Closed closed, oldClosed;
    // A rotation seals the current generation. Wait a full retention interval
    // from the actual rotation time before discarding it, even after scan delays.
    BootTime closedRotatedAt = lastActivity;

    bool isClosed(const AttemptKey &key) const { return closed.contains(key) || oldClosed.contains(key); }
  };
  using RegistrationKey = std::pair<Uuid, AttemptKey>;
  // Bucket keys are BootClock times rounded down to seconds. Sets contain
  // identities only; active remains the owner of registration state.
  using ExpiryBuckets = std::map<BootTime, std::set<RegistrationKey>>;
  CoTask<void> cleanupClients(BootTime closedCutoff,
                              BootTime clientCutoff,
                              size_t batch,
                              const std::atomic<bool> *stopping);
  ExpiryBuckets takeExpired(uint32_t shard, BootTime cutoff);
  void requeueActive(const ExpiryBuckets &expired, size_t batch);
  CoTryTask<void> recoverBatch(ControlStore &store,
                               std::span<const RegistrationKey> keys,
                               BootTime cutoff,
                               const std::atomic<bool> *stopping);
  CoTryTask<void> recoverRegistrations(ControlStore &store,
                                       const std::vector<RegistrationKey> &keys,
                                       BootTime cutoff,
                                       size_t batch,
                                       size_t concurrency,
                                       const std::atomic<bool> *stopping);

  DirectoryShard(net::RDMABuf table,
                 std::vector<ShardDescriptor> descriptors,
                 size_t maxRegistrations,
                 size_t maxClients);

  Result<Void> validateLocked(uint32_t shard, const Uuid &instanceId, const AttemptId &attempt) const;
  Result<Void> beginImpl(uint32_t shard,
                         const Uuid &instanceId,
                         const AttemptId &attempt,
                         std::vector<uint64_t> buckets,
                         const CommitFence &commitFence);
  Result<Void> finishImpl(const Uuid &instanceId,
                          uint32_t shard,
                          const AttemptId &attempt,
                          std::optional<uint64_t> upperBound);
  Result<Client *> admitClient(const Uuid &clientId);
  void rememberClosed(Client &client, const AttemptKey &key);
  void finishLocked(const Uuid &clientId,
                    Client &client,
                    std::map<AttemptKey, Registration>::iterator it,
                    std::optional<uint64_t> upperBound);
  Bucket &state(uint64_t bucket);
  void publish(uint64_t bucket);
  void publish(uint64_t bucket, uint64_t value);
  // Publishes the private state sizes as gauges; called under mutex_ whenever
  // a client, registration or bucket is added or removed.
  void reportState() const;

  // Owns the registered table; empty when the words are externally owned.
  net::RDMABuf table_;
  std::map<uint32_t, ShardDescriptor> descriptors_;
  const std::span<uint64_t> words_;
  size_t maxRegistrations_;
  size_t maxClients_;
  // Gauge tag of this table: instance = the lowest served shard.
  const monitor::TagSet gaugeTag_;
  mutable std::mutex mutex_;
  // Per-shard age index, updated together with active under mutex_.
  std::map<uint32_t, ExpiryBuckets> expiry_;
  // Client identities with active registrations, retained closed-attempt
  // tombstones or recent activity. maxClients_ limits new admissions; a lowered
  // limit does not evict existing clients. Empty identities are reclaimed after
  // their idle window.
  std::map<Uuid, Client> clients_;
  size_t activeRegistrations_ = 0;                // over all clients; maxRegistrations_ limits new admissions
  std::unordered_map<uint64_t, Bucket> buckets_;  // keyed by local bucket
};

}  // namespace hf3fs::meta_cache_directory::server
