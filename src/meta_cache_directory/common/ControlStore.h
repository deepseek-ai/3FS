#pragma once

#include <cstddef>
#include <folly/lang/Bits.h>
#include <folly/logging/xlog.h>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "common/kv/IKVEngine.h"
#include "common/kv/ITransaction.h"
#include "common/serde/Serde.h"
#include "common/utils/Duration.h"
#include "fdb/FDB.h"
#include "meta_cache_directory/common/Protocol.h"

namespace hf3fs::meta_cache_directory {

// The per-shard control record.
//
// Stored value layout (the key is ControlKeys::control(shard)):
//   [0, n)           serde binary encoding of mode and descriptor
//   [n, n + 8)       floorVersion, big-endian
//   [n + 8, n + 10)  zero; SET_VERSIONSTAMPED_VALUE replaces the trailing ten
//                    bytes with the versionstamp (8-byte commit version
//                    followed by the 2-byte transaction order)
// where n == value.size() - kVersionstampSize. Activation writes the record
// with SET_VERSIONSTAMPED_VALUE at offset n, so the new cache floor is the
// commit version of the write that fences the shard (FDB or MemKV). Every other transition
// writes with SET and preserves the floorVersion it observed.
//
// The descriptor's instance id identifies the serving instance; there is no
// separate generation counter because a retired instance id never serves again.
struct Control : serde::SerdeHelper<Control> {
  enum class Mode : uint8_t { Active = 0, Drain = 1, Bypass = 2, WriteOnly = 3 };
  SERDE_STRUCT_FIELD(mode, Mode::Bypass);
  SERDE_STRUCT_FIELD(descriptor, ShardDescriptor{});

 public:
  static constexpr size_t kVersionstampSize = 10;

  // The cache floor is a commit version, so it lives in the versionstamp
  // rather than in a serde field.
  uint64_t floorVersion = 0;

  // Value for SET; the trailing ten bytes are the versionstamp placeholder.
  String encode() const {
    String value = serde::serialize(*this);
    const auto floor = folly::Endian::big(floorVersion);
    value.append(reinterpret_cast<const char *>(&floor), sizeof(floor));
    value.append(kVersionstampSize - sizeof(floor), '\0');
    return value;
  }

  // The record stored under ControlKeys::control(shard). A record that cannot
  // be decoded or that contradicts its key is corruption of the shard's
  // lifecycle state; nothing can be served or retired safely from it.
  static Control decode(uint32_t shard, std::string_view value) {
    auto control = tryDecode(shard, value);
    XLOGF_IF(DFATAL, !control, "Corrupted cache control record for shard {}: {}", shard, control.error());
    return std::move(*control);
  }

 private:
  static Result<Control> tryDecode(uint32_t shard, std::string_view value) {
    if (value.size() < kVersionstampSize) {
      return makeError(StatusCode::kDataCorruption, "Truncated cache control versionstamp");
    }
    const auto fields = value.substr(0, value.size() - kVersionstampSize);
    Control control;
    RETURN_ON_ERROR(serde::deserialize(control, fields));
    // The versionstamp's first eight bytes are the commit version.
    control.floorVersion = folly::Endian::big(folly::loadUnaligned<uint64_t>(value.data() + fields.size()));
    if (control.descriptor.shard != shard) {
      return makeError(StatusCode::kDataCorruption, "Cache control shard does not match its key");
    }
    if (control.descriptor.instanceId != Uuid::zero()) {
      if (!control.descriptor.valid()) return makeError(StatusCode::kDataCorruption, "Invalid cache shard descriptor");
    } else if (control.mode != Mode::Bypass) {
      return makeError(StatusCode::kDataCorruption, "Non-BYPASS control has no serving instance");
    }
    // Activation writes the floor from the versionstamp, so it is always a
    // nonnegative int64.
    if (control.mode == Mode::Active && !isCacheVersion(control.floorVersion)) {
      return makeError(StatusCode::kDataCorruption, "ACTIVE control has an invalid floor version");
    }
    return control;
  }
};

// The control record store. Callers fall into three roles:
//   - client ControlView: permit snapshots (business read conflicts use ControlKeys);
//   - client controller (DirectoryController, on the Meta Server side): retires
//     the shard it owns after probe failures;
//   - directory server: shard lifecycle transitions and Token recovery barriers.
// Owns no RDMA resources. Failed/unknown transitions never authorize releasing
// them. All mutations are single attempts; callers decide when to retry.
class ControlStore final {
 public:
  // One creation boundary; every control transaction requires a fresh version. A kv
  // engine never fails to create a transaction: a creation problem surfaces as
  // the error of the first operation on it.
  using TransactionFactory = std::function<std::unique_ptr<kv::IReadWriteTransaction>()>;

  // Requires a control engine with safe, uncached read versions. Production
  // callers use HybridKvEngine::controlEngine(), whose FDB handle never enables
  // risky reads; MemKV shares the business store. The engine must support write
  // conflict ranges/versionstamps and must outlive this object.
  explicit ControlStore(kv::IKVEngine &controlEngine)
      : ControlStore(fromEngine(controlEngine), kPermitTTL, kTransitionWait) {}
  // Shorter timeouts and transaction faults only; no production overrides.
  static ControlStore forTesting(kv::IKVEngine &engine, Duration ttl = 0_ns, Duration wait = 0_ns) {
    return ControlStore(fromEngine(engine), ttl, wait);
  }
  static ControlStore forTesting(kv::fdb::DB &db,
                                 Duration ttl = 0_ns,
                                 Duration wait = 0_ns,
                                 TransactionFactory factory = {}) {
    return ControlStore(factory ? std::move(factory) : fromDatabase(db), ttl, wait);
  }
  // [write path] Permit lifetime used by ControlView.
  Duration permitTTL() const { return permitTTL_; }

  // Creates the transaction used for a control operation. Versions read from it
  // are native and unchecked: publishers must apply requireCacheVersion() before
  // encoding one into a bucket word.
  // Production control reads must not set an explicit read version or enable
  // risky reads/GRV caching on these transactions.
  // [write path] ControlView::refresh() takes its one-snapshot transaction here.
  std::unique_ptr<kv::IReadWriteTransaction> newTransaction() const { return factory_(); }

  // [write path] Read every shard's control record in one range scan. The result
  // is indexed by shard: an empty slot is an absent record (implicit BYPASS).
  // ControlView uses this to build one permit snapshot for all shards, and the
  // observed modes are reported as this node's view of the cache shards.
  // Production callers must pass a fresh newTransaction(), never a business
  // transaction. External transactions are accepted for test injection only.
  CoTryTask<std::vector<std::optional<Control>>> readAll(kv::IReadOnlyTransaction &txn);

  // [server] Read one shard's control record for idempotent transition
  // confirmation and for the transitions that need a fresh baseline.
  // The explicit-transaction overload has the same contract as readAll().
  CoTryTask<std::optional<Control>> read(kv::IReadWriteTransaction &txn, uint32_t shard);
  CoTryTask<std::optional<Control>> read(uint32_t shard);

  // One context per incarnation/shard. Retries never acquire a fresh baseline.
  struct Startup {
    explicit Startup(ShardDescriptor descriptor)
        : descriptor(std::move(descriptor)) {}
    ShardDescriptor descriptor;
    // The instance the record named when this candidate first read it (zero
    // for an absent record). Retired instances never serve again, so any other
    // instance in the record means another candidate installed since.
    std::optional<Uuid> baseInstance;
    bool retired = false;  // terminal: superseded, never re-arms with a new baseline
  };
  // [server] Installs WRITE_ONLY when the shard is BYPASS and still names the
  // baseline instance, and returns nullopt once this instance is installed (a
  // record that already names it is confirmed the same way while it serves).
  // Another instance's ACTIVE/WRITE_ONLY/DRAIN record is returned instead and
  // is preempted, not waited for: the caller drains and retires that instance
  // itself, then retries. The only wait is the transition wait that lets the
  // old instance's ACTIVE read permits expire; cache-read permits issued before
  // this install cannot be invalidated any other way. A record naming a third
  // instance retires this candidate, and so does a BYPASS record that names
  // this instance: a retired instance can never install again.
  CoTryTask<std::optional<Control>> tryInstall(Startup &startup);
  // Waiting convenience wrapper for tests/setup; lifecycle polling uses
  // tryActivate(). WRITE_ONLY -> ACTIVE after the full transition wait. The
  // control write is the shard's fence and floorVersion is its commit version.
  CoTryTask<Control> activate(ShardDescriptor descriptor);

  // A successful fresh WRITE_ONLY read starts the safety wait. Keep the same
  // continuation across retries and unknown outcomes; the instance never changes.
  class Activation {
   public:
    explicit Activation(ShardDescriptor descriptor)
        : descriptor_(std::move(descriptor)) {}
    bool ready() const { return !readyAt_ || BootClock::now() >= *readyAt_; }

   private:
    friend class ControlStore;
    ShardDescriptor descriptor_;
    std::optional<BootTime> readyAt_;
  };
  // Returns nullopt during the confirmed WRITE_ONLY safety wait; never sleeps.
  // The final transaction checks this instance again before writing ACTIVE.
  CoTryTask<std::optional<Control>> tryActivate(Activation &activation);

  // [server] Stop serving another instance before installing: ACTIVE becomes
  // DRAIN; WRITE_ONLY never issued cache-read permits and retires to BYPASS
  // in one step.
  // [client controller] DirectoryController calls this to stop its own instance
  // after repeated probe failures.
  CoTryTask<Control> drain(const ShardDescriptor &descriptor);
  // Waiting convenience wrapper for tests; controller/lifecycle polling uses
  // tryDeactivate()/tryRetire(). Completes retirement of `descriptor`: confirms its
  // DRAIN from a fresh read, waits the full transition wait (timed from that
  // confirmation), then writes BYPASS, which fences the shard.
  // Idempotent on BYPASS.
  CoTryTask<Control> deactivate(const ShardDescriptor &descriptor);

  // A retirement continuation bound to one descriptor. Only a successful fresh
  // DRAIN read can arm its deadline; callers cannot manufacture a confirmation.
  // Keep it across retries so the safety wait does not block polling or restart
  // when a later FDB operation fails.
  class Deactivation {
   public:
    explicit Deactivation(ShardDescriptor descriptor)
        : descriptor_(std::move(descriptor)) {}
    bool ready() const { return !readyAt_ || BootClock::now() >= *readyAt_; }

   private:
    friend class ControlStore;
    ShardDescriptor descriptor_;
    std::optional<BootTime> readyAt_;
  };
  // Returns nullopt while the confirmed DRAIN is still waiting; never sleeps.
  // An already-BYPASS record completes immediately. The final transaction
  // checks the descriptor and state again before publishing BYPASS.
  CoTryTask<std::optional<Control>> tryDeactivate(Deactivation &deactivation);
  // Waiting convenience wrapper for tests; lifecycle polling uses tryRetire().
  // Caller must stop issuing installs/activations for descriptor before
  // calling. Fences every earlier control attempt, including ones with unknown
  // results, then completes this instance's own retirement if it is still
  // serving.
  CoTryTask<void> retireUnconfirmed(const ShardDescriptor &descriptor);

  // Includes the barrier for unconfirmed control writes and the subsequent
  // retirement wait. The caller must stop issuing installs/activations for this
  // instance before the first call and retain the continuation across failures.
  class Retirement {
   public:
    explicit Retirement(ShardDescriptor descriptor)
        : descriptor_(std::move(descriptor)) {}

   private:
    friend class ControlStore;
    ShardDescriptor descriptor_;
    bool fenced_ = false;
    bool complete_ = false;
    std::optional<Deactivation> deactivation_;
  };
  // Returns false during the confirmed DRAIN safety wait; never sleeps. Success
  // also covers a missing/replaced record, after the barrier has been confirmed.
  CoTryTask<bool> tryRetire(Retirement &retirement);
  // Obtains one safe upper bound for all listed recovery tokens by committing
  // a shared write-conflict barrier. Tokens are deduplicated and must be nonempty.
  // The barrier is independent of shard lifecycle state. Errors leave the
  // affected registrations locked so callers can retry later.
  CoTryTask<uint64_t> fenceTokens(std::span<const uint32_t> tokens);

 private:
  static TransactionFactory fromDatabase(kv::fdb::DB &db);
  static TransactionFactory fromEngine(kv::IKVEngine &engine);
  ControlStore(TransactionFactory factory, Duration ttl, Duration wait)
      : permitTTL_(ttl),
        transitionWait_(wait),
        factory_(std::move(factory)) {
    const auto ttlNs = permitTTL_.count();
    const auto waitNs = transitionWait_.count();
    // wait >= ceil(3 * ttl / 2), without floating-point rounding or multiplication overflow.
    XLOGF_IF(FATAL,
             ttlNs < 0 || waitNs < ttlNs || waitNs - ttlNs < ttlNs / 2 + ttlNs % 2,
             "cache transition wait {} must cover 1.5 times the permit TTL {}",
             transitionWait_,
             permitTTL_);
  }

  // The transaction of one control attempt. Reads use `native` directly; the
  // writes go through write() and fenceKey() so that withTransaction() knows
  // whether there is anything to commit.
  struct Txn {
    kv::IReadWriteTransaction &native;
    bool dirty = false;
  };
  // The value type T of a body returning CoTryTask<T>.
  template <typename Body>
  using BodyValue = typename std::invoke_result_t<Body &, Txn &>::StorageType::value_type;

  // Runs one control operation inside one fresh transaction. The lambda is the
  // transaction boundary: everything it reads, writes and declares is one
  // attempt, and nothing retries implicitly. The attempt is committed only if
  // the body staged a write; the native committed version is then returned with
  // the body's value and is nullopt for a read-only attempt.
  template <typename Body>
  CoTryTask<std::pair<BodyValue<Body>, std::optional<int64_t>>> withTransaction(Body body) const {
    auto native = newTransaction();
    Txn txn{*native};
    auto value = co_await body(txn);
    CO_RETURN_ON_ERROR(value);
    std::optional<int64_t> version;
    if (txn.dirty) {
      CO_RETURN_ON_ERROR(co_await native->commit());
      auto committed = native->getCommittedVersionResult();
      CO_RETURN_ON_ERROR(committed);
      version = *committed;
    }
    co_return std::pair{std::move(*value), version};
  }
  // Stages the control record of `shard`. Writing the control key is the
  // shard's lifecycle fence: it conflicts with every business write that
  // declared its read conflict at an older version. The versionstamped form
  // lets the engine replace the floor with this attempt's commit version.
  static CoTryTask<void> write(Txn &txn, uint32_t shard, const Control &control, bool versionstamped = false);
  // Declares the exact-key write conflict that turns the commit of the attempt
  // into a barrier for `key`: every transaction that read it (or declared a
  // read conflict on it) at an older version is rejected after the barrier.
  static CoTryTask<void> fenceKey(Txn &txn, const String &key);
  static CoTryTask<Control> retireToBypass(Txn &txn, Control next, uint32_t shard);

  Duration permitTTL_;
  Duration transitionWait_;
  TransactionFactory factory_;
};

}  // namespace hf3fs::meta_cache_directory
