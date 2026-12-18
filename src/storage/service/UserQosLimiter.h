#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <folly/String.h>
#include <folly/concurrency/AtomicSharedPtr.h>
#include <folly/hash/Hash.h>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/utils/ConfigBase.h"
#include "common/utils/Duration.h"
#include "common/utils/Size.h"
#include "common/utils/SysResource.h"
#include "common/utils/TokenBucketRateLimiter.h"

namespace hf3fs::storage {

// Classifies users and enforces per-disk bandwidth and IOPS budgets.
//
// Disk QoS targets IOPS/bandwidth-bound disks (HDD):
//
// Three priority classes (high > medium > low) share each disk's *total* budgets via
// cascaded token buckets. Each disk owns, per {read, write} x {bytes, IOs} dimension, one
// bucket per queueing class (medium and low), all filled at the disk's total budget rate:
//
//              medium bucket       low bucket
//   high    :  forceCharge         forceCharge      (never delayed nor rejected by disk budgets)
//   medium  :  reserveWithin  -->  forceCharge      (charge low only when admitted)
//   low     :                      reserveWithin
//
// Every class unconditionally charges the buckets of all lower classes, so each queueing
// class sees only the capacity left over by the classes above it: medium yields to high
// exactly as low yields to high + medium. forceCharge debt is clamped (maxDebtSeconds), so
// a lower class recovers within a bounded time after a higher-class burst ends.
//
// Queueing classes go through reserveWithin(): admitted after a bounded wait, or rejected
// without charging when the wait would exceed the class's max wait (the caller returns
// kBandwidthThrottled and the client backs off and retries).
//
// Guaranteed floors (medium/low_guaranteed_*) default to 0 for bytes and 10 for IOPS.
// A value of 0 disables that floor. Each dimension budgeted by the disk rule tries
// its cascaded bucket first, then the class's private floor bucket if configured.
// A dimension with no floor still needs admission from its cascaded bucket.
// Floors give queueing classes capacity under sustained higher-class saturation.
// The shared budget remains fully borrowable, so a lone class can reach the shared
// budget plus its own floor. Floor-admitted traffic still cascades into lower-class
// buckets. For each dimension, worst-case disk load is the shared budget plus the
// sum of the floors.
//
// An omitted rule budget disables that dimension. An operation with no configured rate
// skips disk admission and fair dispatch. Client writes check their per-UID rate cap before
// acquiring the write semaphore, chunk locks or RDMA buffers. With fair dispatch enabled,
// low-priority writes reserve the shared rate at local dispatch.
//
// max_user_bandwidth_ratio (default 0 = off) caps each medium- or low-priority uid's
// bandwidth and IOPS on each disk. High-priority users bypass these caps. Per-uid
// buckets are independent by disk and operation, or shared across operations when
// share_read_write_bucket is on.
//
// share_read_write_bucket (default off): when enabled, reads and writes charge the same
// buckets instead of independent ones. Each op still uses its own configured rate, and
// bucket debt is tracked in time units, so the combined constraint per class becomes
//   read_bytes / read_rate + write_bytes / write_rate <= 1   (per second)
// i.e. "the disk can do read_rate of reads OR write_rate of writes, or any linear mix" --
// which is how a single HDD spindle actually behaves (reads and writes compete for the
// same head). With independent buckets (default) the disk may be asked for read_rate +
// write_rate simultaneously. Toggling the flag at runtime is safe: the now-unused write
// buckets simply drain within the burst/debt bounds and stop being charged.
class UserQosLimiter {
  struct DiskRates;

 public:
  enum class Op { kRead, kWrite };
  enum class Priority : uint8_t { kHigh = 0, kMedium = 1, kLow = 2 };
  using DiskMediaType = SysResource::DiskMediaType;

  class DiskRuleConfig : public ConfigBase<DiskRuleConfig> {
    static bool validRate(std::optional<uint64_t> rate) {
      // Omission disables the limit. The signed bound rejects negative TOML integers.
      return !rate || (*rate > 0 && *rate <= uint64_t{std::numeric_limits<int64_t>::max()});
    }

    CONFIG_ITEM(model, std::optional<std::string>{});
    CONFIG_ITEM(model_prefix, std::optional<std::string>{});
    CONFIG_ITEM(media_type, std::optional<DiskMediaType>{});
    CONFIG_ITEM(read_bytes_per_disk, std::optional<Size>{}, validRate);
    CONFIG_ITEM(read_iops_per_disk, std::optional<uint64_t>{}, validRate);
    CONFIG_ITEM(write_bytes_per_disk, std::optional<Size>{}, validRate);
    CONFIG_ITEM(write_iops_per_disk, std::optional<uint64_t>{}, validRate);
    CONFIG_ITEM(share_read_write_bucket, false);
  };

  class Config : public ConfigBase<Config> {
    static bool validRatio(double value) { return value >= 0.0 && value <= 1.0; }

    static bool validDiskRules(const std::vector<DiskRuleConfig> &rules) {
      for (const auto &rule : rules) {
        const auto &model = rule.model();
        const auto &prefix = rule.model_prefix();
        if ((model && prefix) || (model && trimModel(model).empty()) || (prefix && trimModel(prefix).empty())) {
          return false;
        }
      }
      return true;
    }

    // Priority classification: high beats medium when a uid appears in both sets; all
    // other uids are low priority.
    CONFIG_HOT_UPDATED_ITEM(high_priority_uids, std::set<uint32_t>{});
    CONFIG_HOT_UPDATED_ITEM(medium_priority_uids, std::set<uint32_t>{});
    // Per-disk dispatch depth for low-priority UIDs, estimated as one slot per physical read
    // segment or write payload. 0 disables fair queueing. An oversized batch runs alone.
    CONFIG_ITEM(low_fair_queue_depth, uint32_t{0});
    // Maximum requests a single UID may leave waiting on a disk. 0 allows immediate grants only.
    CONFIG_ITEM(low_fair_queue_max_pending_per_uid, uint32_t{64});
    CONFIG_DEPRECATED(excluded_disk_indices,
                      read_bytes_per_disk,
                      read_iops_per_disk,
                      write_bytes_per_disk,
                      write_iops_per_disk,
                      share_read_write_bucket,
                      max_user_coroutine_ratio,
                      max_low_priority_coroutine_ratio,
                      high_max_concurrent_writes,
                      medium_max_concurrent_writes,
                      low_max_concurrent_writes);
    // The last matching rule supplies the whole disk policy. An empty list disables disk QoS.
    CONFIG_HOT_UPDATED_ITEM(disk_rules, std::vector<DiskRuleConfig>{}, validDiskRules);
    // Maximum fraction of each disk's byte/IOPS budgets available to one medium- or
    // low-priority uid. 0 disables the per-UID disk ratio.
    CONFIG_HOT_UPDATED_ITEM(max_user_bandwidth_ratio, 0.0, validRatio);
    // Bucket capacity = rate x burst_seconds. Smaller -> smoother; larger -> burstier.
    CONFIG_HOT_UPDATED_ITEM(burst_seconds, 0.5);
    // Debt cap for charging by higher classes: after a higher-class burst ends, a
    // queueing class recovers within this many seconds.
    CONFIG_HOT_UPDATED_ITEM(max_debt_seconds, 3.0);
    // Per-class queueing bounds: a request whose expected wait exceeds its class's bound
    // is rejected with kBandwidthThrottled instead of piling up on the server. For a
    // request carrying a timeout, the effective bound is additionally capped at 80% of
    // its remaining time.
    CONFIG_HOT_UPDATED_ITEM(medium_max_wait_time, 500_ms);
    CONFIG_HOT_UPDATED_ITEM(low_max_wait_time, 500_ms);
    // Guaranteed per-disk floors (0 = off): each enabled dimension falls back to its
    // own private floor bucket when the cascaded (leftover) bucket cannot admit it.
    // Floors are never borrowable by other classes. The rate applies to reads and writes
    // independently (or to the combined stream when share_read_write_bucket is on).
    // Worst-case disk load = budget + sum of floors.
    CONFIG_HOT_UPDATED_ITEM(medium_guaranteed_bytes_per_disk, 0_GB);
    CONFIG_HOT_UPDATED_ITEM(medium_guaranteed_iops_per_disk, uint64_t{10});
    CONFIG_HOT_UPDATED_ITEM(low_guaranteed_bytes_per_disk, 0_GB);
    CONFIG_HOT_UPDATED_ITEM(low_guaranteed_iops_per_disk, uint64_t{10});
  };

  // Per-call budget snapshot, read from hot-updatable config by the caller.
  struct Budget {
    uint64_t bytesPerSec{};       // 0 = bytes dimension disabled.
    uint64_t iops{};              // 0 = IOPS dimension disabled.
    double burstSeconds{};        // bucket capacity = rate x burstSeconds.
    double maxDebtSeconds{};      // debt cap for charging by higher classes.
    Duration maxWait{};           // queueing bound (unused for Priority::kHigh).
    bool shareReadWrite{false};   // route both ops to the shared (read) bucket set.
    uint64_t floorBytesPerSec{};  // guaranteed floor, 0 = off (unused for kHigh).
    uint64_t floorIops{};         // guaranteed floor, 0 = off (unused for kHigh).
    uint64_t userBytesPerSec{};   // hard per-uid bandwidth cap, 0 = off.
    double userIops{};            // hard per-uid IOPS cap, may be fractional, 0 = off.
    double userBandwidthRatio{};
  };

  using DiskRatesSnapshot = std::shared_ptr<const DiskRates>;

  // Initialize per-disk state. Safe to call once before any admit().
  void init(uint32_t numberOfDisks) { disks_ = std::vector<DiskBuckets>(numberOfDisks); }

  void init(const Config &config, std::vector<std::string> diskModels, std::vector<DiskMediaType> diskMediaTypes = {}) {
    init(diskModels.size());
    for (auto &model : diskModels) {
      model = folly::trimWhitespace(model).str();
    }
    diskModels_ = std::move(diskModels);
    diskMediaTypes.resize(diskModels_.size(), DiskMediaType::UNKNOWN);
    diskMediaTypes_ = std::move(diskMediaTypes);
    onDiskRatesUpdated_ = config.addCallbackGuard([this, &config] { refreshDiskRates(config); });
    refreshDiskRates(config);
  }

  DiskRatesSnapshot diskRatesSnapshot() const { return diskRates_.load(std::memory_order_acquire); }

  static bool rateEnabled(Op op, const DiskRatesSnapshot &rates) {
    return rates && rates->enabled[static_cast<size_t>(op)];
  }

  static bool rateEnabled(Op op, uint32_t diskIndex, const DiskRatesSnapshot &rates) {
    return rates && diskIndex < rates->disks.size() &&
           rates->disks[diskIndex].limits[static_cast<size_t>(op)].enabled();
  }

  static std::optional<uint32_t> matchedRuleIndex(uint32_t diskIndex, const DiskRatesSnapshot &rates) {
    if (!rates || diskIndex >= rates->disks.size()) {
      return std::nullopt;
    }
    return rates->disks[diskIndex].ruleIndex;
  }

  // Relative service cost in nanoseconds. A disabled rate uses a nominal HDD rate
  // for ordering only. Neither estimate enables a rate limit.
  static uint64_t fairCost(uint64_t bytes, uint64_t ios, const Budget &budget) {
    auto serviceNanos = [](uint64_t units, uint64_t perSecond) -> uint64_t {
      auto nanos = (static_cast<__uint128_t>(units) * 1'000'000'000 + perSecond - 1) / perSecond;
      return std::min<__uint128_t>(nanos, std::numeric_limits<uint64_t>::max());
    };
    return std::max(serviceNanos(bytes, budget.bytesPerSec ? budget.bytesPerSec : uint64_t{100_MB}),
                    serviceNanos(ios, budget.iops ? budget.iops : 100));
  }

  // Classify a uid into a priority class. High wins when a uid appears in both sets.
  static Priority classify(const Config &config, uint32_t uid) {
    if (config.high_priority_uids().contains(uid)) {
      return Priority::kHigh;
    }
    if (config.medium_priority_uids().contains(uid)) {
      return Priority::kMedium;
    }
    return Priority::kLow;
  }

  // Snapshot the common QoS settings for the given class. Apply disk limits separately.
  static Budget makeBudget(const Config &config,
                           Priority priority,
                           std::optional<Duration> remainingTime = std::nullopt) {
    auto maxWait = priority == Priority::kMedium ? config.medium_max_wait_time() : config.low_max_wait_time();
    if (remainingTime) {
      maxWait = std::min(maxWait, *remainingTime * 0.8);
    }
    Budget budget{
        .burstSeconds = config.burst_seconds(),
        .maxDebtSeconds = config.max_debt_seconds(),
        .maxWait = maxWait,
        .userBandwidthRatio = config.max_user_bandwidth_ratio(),
    };
    if (priority == Priority::kMedium) {
      budget.floorBytesPerSec = config.medium_guaranteed_bytes_per_disk();
      budget.floorIops = config.medium_guaranteed_iops_per_disk();
    } else if (priority == Priority::kLow) {
      budget.floorBytesPerSec = config.low_guaranteed_bytes_per_disk();
      budget.floorIops = config.low_guaranteed_iops_per_disk();
    }
    return budget;
  }

  static Budget budgetForDisk(const Budget &base, Op op, uint32_t diskIndex, const DiskRatesSnapshot &rates) {
    if (!rates || diskIndex >= rates->disks.size()) {
      return base;
    }
    const auto &disk = rates->disks[diskIndex];
    const auto &limits = disk.limits[static_cast<size_t>(op)];
    auto budget = base;
    budget.bytesPerSec = limits.bytesPerSec;
    budget.iops = limits.iops;
    budget.shareReadWrite = disk.shareReadWrite;
    budget.floorBytesPerSec = limits.bytesPerSec != 0 ? base.floorBytesPerSec : 0;
    budget.floorIops = limits.iops != 0 ? base.floorIops : 0;
    budget.userBytesPerSec =
        static_cast<uint64_t>(static_cast<long double>(budget.bytesPerSec) * budget.userBandwidthRatio);
    budget.userIops = budget.iops * budget.userBandwidthRatio;
    return budget;
  }

  // Admit `bytes` + `ios` of the given class on the given disk. Returns the wait required
  // before proceeding (always zero for kHigh), or std::nullopt when a queueing class would
  // wait longer than budget.maxWait for an enabled dimension on the cascaded path and
  // its configured floor, if any (nothing is charged to lower buckets in that case).
  //
  // Within one class the {bytes, IOs} dimensions are charged independently and the max of
  // the two waits is returned; if one dimension admits and the other rejects, the admitted
  // one is NOT rolled back: the slight over-charge is accepted for lock-free simplicity
  // and self-corrects as the bucket refills before the client retries.
  std::optional<Duration> admit(Op op,
                                Priority priority,
                                uint32_t diskIndex,
                                uint64_t bytes,
                                uint64_t ios,
                                const Budget &budget,
                                uint32_t uid = 0) {
    const auto userWait = priority == Priority::kHigh ? std::optional{Duration::zero()}
                                                      : admitUser(op, uid, diskIndex, bytes, ios, budget);
    if (!userWait) {
      return std::nullopt;
    }
    auto classWait = admitClass(op, priority, diskIndex, bytes, ios, budget);
    if (!classWait) {
      return std::nullopt;
    }
    return std::max(*userWait, *classWait);
  }

  // Fair admission waits for the UID's own hard cap before acquiring disk slots.
  // Only work selected for dispatch may reserve the shared class budget.
  std::optional<Duration> admitUser(Op op,
                                    uint32_t uid,
                                    uint32_t diskIndex,
                                    uint64_t bytes,
                                    uint64_t ios,
                                    const Budget &budget) {
    if (diskIndex >= disks_.size()) {
      return Duration::zero();
    }
    return reserveUser(budget.shareReadWrite ? Op::kRead : op, uid, diskIndex, bytes, ios, budget);
  }

  // Account for ordinary replication in both shared disk budgets without blocking it.
  void accountForwardedWrite(const Config &config, uint32_t diskIndex, uint64_t bytes, uint64_t ios) {
    accountForwardedWrite(config, diskIndex, bytes, ios, diskRatesSnapshot());
  }

  void accountForwardedWrite(const Config &config,
                             uint32_t diskIndex,
                             uint64_t bytes,
                             uint64_t ios,
                             const DiskRatesSnapshot &rates) {
    if (!rateEnabled(Op::kWrite, diskIndex, rates)) {
      return;
    }
    const auto budget = budgetForDisk(makeBudget(config, Priority::kHigh), Op::kWrite, diskIndex, rates);
    admitClass(Op::kWrite, Priority::kHigh, diskIndex, bytes, ios, budget);
  }

  std::optional<Duration> admitClass(Op op,
                                     Priority priority,
                                     uint32_t diskIndex,
                                     uint64_t bytes,
                                     uint64_t ios,
                                     const Budget &budget) {
    if (diskIndex >= disks_.size()) {
      return Duration::zero();  // fail open.
    }
    // In shared mode both ops charge the read bucket set, each at its own rate: bucket
    // debt is in time units, so mixed traffic satisfies the normalized-sum constraint.
    const auto effectiveOp = budget.shareReadWrite ? Op::kRead : op;
    auto &disk = disks_[diskIndex];
    std::optional<Duration> classWait;
    switch (priority) {
      case Priority::kHigh:
        chargeOn(bucketsOf(disk, effectiveOp, kMediumBucket), bytes, ios, budget);
        chargeOn(bucketsOf(disk, effectiveOp, kLowBucket), bytes, ios, budget);
        classWait = Duration::zero();
        break;
      case Priority::kMedium: {
        classWait = reserveQueueing(disk, effectiveOp, kMediumBucket, bytes, ios, budget);
        if (classWait) {
          // charge the lower class only when actually admitted: a rejected request never
          // runs, so it must not squeeze low-priority traffic.
          chargeOn(bucketsOf(disk, effectiveOp, kLowBucket), bytes, ios, budget);
        }
        break;
      }
      case Priority::kLow:
        classWait = reserveQueueing(disk, effectiveOp, kLowBucket, bytes, ios, budget);
        break;
    }
    return classWait;
  }

 private:
  struct RateLimits {
    uint64_t bytesPerSec{};
    uint64_t iops{};

    bool enabled() const { return bytesPerSec != 0 || iops != 0; }
  };

  struct DiskPolicy {
    std::array<RateLimits, 2> limits{};
    bool shareReadWrite{};
    std::optional<uint32_t> ruleIndex{};
  };

  struct DiskRule {
    std::string_view model{};
    std::string_view modelPrefix{};
    std::optional<DiskMediaType> mediaType{};
    DiskPolicy policy{};

    bool matches(std::string_view diskModel, DiskMediaType diskMedia) const {
      return (!mediaType || *mediaType == diskMedia) && (model.empty() || diskModel == model) &&
             (modelPrefix.empty() || diskModel.starts_with(modelPrefix));
    }
  };

  struct DiskRates {
    std::vector<DiskPolicy> disks;
    std::array<bool, 2> enabled{};
  };

  static std::string_view trimModel(const std::optional<std::string> &model) {
    return model ? std::string_view{folly::trimWhitespace(*model)} : std::string_view{};
  }

  void refreshDiskRates(const Config &config) {
    // Serialize initial publication with config callbacks that may run during startup.
    std::lock_guard lock(diskRatesUpdateMutex_);
    const auto &configuredRules = config.disk_rules();
    if (configuredRules.empty()) {
      diskRates_.store(nullptr, std::memory_order_release);
      return;
    }

    std::vector<DiskRule> rules;
    rules.reserve(configuredRules.size());
    for (const auto &rule : configuredRules) {
      rules.push_back(
          {.model = trimModel(rule.model()),
           .modelPrefix = trimModel(rule.model_prefix()),
           .mediaType = rule.media_type(),
           .policy = {.limits = {{
                          {rule.read_bytes_per_disk().value_or(Size{}), rule.read_iops_per_disk().value_or(0)},
                          {rule.write_bytes_per_disk().value_or(Size{}), rule.write_iops_per_disk().value_or(0)},
                      }},
                      .shareReadWrite = rule.share_read_write_bucket()}});
    }

    auto rates = std::make_shared<DiskRates>();
    rates->disks.resize(diskModels_.size());
    bool anyMatch = false;
    for (size_t i = 0; i < diskModels_.size(); ++i) {
      const auto rule = std::find_if(rules.rbegin(), rules.rend(), [&](const DiskRule &rule) {
        return rule.matches(diskModels_[i], diskMediaTypes_[i]);
      });
      if (rule == rules.rend()) {
        continue;
      }
      anyMatch = true;
      rates->disks[i] = rule->policy;
      rates->disks[i].ruleIndex = static_cast<uint32_t>(rules.rend() - rule - 1);
      for (size_t op = 0; op < rule->policy.limits.size(); ++op) {
        rates->enabled[op] |= rule->policy.limits[op].enabled();
      }
    }
    if (!anyMatch) {
      rates.reset();
    }
    diskRates_.store(std::move(rates), std::memory_order_release);
  }

  // One bucket per dimension.
  struct OpBuckets {
    TokenBucketRateLimiter bytes;
    TokenBucketRateLimiter ios;

    bool idleAt(RelativeTime now) const { return bytes.idleAt(now) && ios.idleAt(now); }
  };

  // Queueing-class bucket indexes: the medium bucket sees {high} consumption, the low
  // bucket sees {high, medium} consumption.
  static constexpr size_t kMediumBucket = 0;
  static constexpr size_t kLowBucket = 1;
  static constexpr size_t kNumQueueingClasses = 2;

  struct DiskBuckets {
    OpBuckets read[kNumQueueingClasses];
    OpBuckets write[kNumQueueingClasses];
    // Private guaranteed-floor buckets, one per queueing class (see the class comment).
    OpBuckets readFloor[kNumQueueingClasses];
    OpBuckets writeFloor[kNumQueueingClasses];
  };

  struct UserBuckets {
    OpBuckets read;
    OpBuckets write;
  };

  struct UserShard {
    std::mutex mutex;
    std::unordered_map<uint64_t, UserBuckets> entries;
    uint64_t accesses{};
  };

  static OpBuckets &bucketsOf(DiskBuckets &disk, Op op, size_t klass) {
    return op == Op::kRead ? disk.read[klass] : disk.write[klass];
  }

  static OpBuckets &floorOf(DiskBuckets &disk, Op op, size_t klass) {
    return op == Op::kRead ? disk.readFloor[klass] : disk.writeFloor[klass];
  }

  // Try the cascaded bucket and then the private floor separately for bytes and IOPS.
  std::optional<Duration> reserveQueueing(DiskBuckets &disk,
                                          Op effectiveOp,
                                          size_t klass,
                                          uint64_t bytes,
                                          uint64_t ios,
                                          const Budget &budget) {
    auto &shared = bucketsOf(disk, effectiveOp, klass);
    auto &floor = floorOf(disk, effectiveOp, klass);
    const auto reserveDimension = [&](TokenBucketRateLimiter &sharedBucket,
                                      TokenBucketRateLimiter &floorBucket,
                                      uint64_t units,
                                      uint64_t rate,
                                      uint64_t floorRate) -> std::optional<Duration> {
      if (rate == 0 || units == 0) {
        return Duration::zero();
      }
      auto wait = sharedBucket.reserveWithin(units, rate, budget.burstSeconds, budget.maxWait);
      if (wait || floorRate == 0) {
        return wait;
      }
      return floorBucket.reserveWithin(units, floorRate, budget.burstSeconds, budget.maxWait);
    };
    auto bytesWait = reserveDimension(shared.bytes, floor.bytes, bytes, budget.bytesPerSec, budget.floorBytesPerSec);
    if (!bytesWait) {
      return std::nullopt;
    }
    auto iopsWait = reserveDimension(shared.ios, floor.ios, ios, budget.iops, budget.floorIops);
    if (!iopsWait) {
      return std::nullopt;
    }
    return std::max(*bytesWait, *iopsWait);
  }

  static void chargeOn(OpBuckets &buckets, uint64_t bytes, uint64_t ios, const Budget &budget) {
    buckets.bytes.forceCharge(bytes, budget.bytesPerSec, budget.maxDebtSeconds);
    buckets.ios.forceCharge(ios, budget.iops, budget.maxDebtSeconds);
  }

  static std::optional<Duration> reserveOn(OpBuckets &buckets,
                                           uint64_t bytes,
                                           uint64_t ios,
                                           uint64_t bytesPerSec,
                                           auto iops,
                                           const Budget &budget) {
    auto wait = Duration::zero();
    if (bytesPerSec != 0 && bytes != 0) {
      auto w = buckets.bytes.reserveWithin(bytes, bytesPerSec, budget.burstSeconds, budget.maxWait);
      if (!w) {
        return std::nullopt;
      }
      wait = std::max(wait, *w);
    }
    if (iops != 0 && ios != 0) {
      auto w = buckets.ios.reserveWithin(ios, iops, budget.burstSeconds, budget.maxWait);
      if (!w) {
        return std::nullopt;
      }
      wait = std::max(wait, *w);
    }
    return wait;
  }

  std::optional<Duration> reserveUser(Op effectiveOp,
                                      uint32_t uid,
                                      uint32_t diskIndex,
                                      uint64_t bytes,
                                      uint64_t ios,
                                      const Budget &budget) {
    if ((budget.userBytesPerSec == 0 || bytes == 0) && (budget.userIops == 0 || ios == 0)) {
      return Duration::zero();
    }

    const uint64_t key = (static_cast<uint64_t>(diskIndex) << 32) | uid;
    auto &shard = userShards_[folly::hash::twang_mix64(key) % userShards_.size()];
    std::lock_guard lock(shard.mutex);
    // A single IO at a fractional rate can leave debt well beyond the burst and
    // queueing windows. Reclaim a uid's buckets only once both operations have refilled.
    if (++shard.accesses % 1024 == 0) {
      const auto now = RelativeTime::now();
      std::erase_if(shard.entries, [now](const auto &entry) {
        return entry.second.read.idleAt(now) && entry.second.write.idleAt(now);
      });
    }
    auto &buckets = shard.entries[key];
    auto &opBuckets = effectiveOp == Op::kRead ? buckets.read : buckets.write;
    return reserveOn(opBuckets, bytes, ios, budget.userBytesPerSec, budget.userIops, budget);
  }

  std::vector<DiskBuckets> disks_;
  static constexpr size_t kUserShardCount = 64;
  std::array<UserShard, kUserShardCount> userShards_;
  std::vector<std::string> diskModels_;
  std::vector<DiskMediaType> diskMediaTypes_;
  std::mutex diskRatesUpdateMutex_;
  folly::atomic_shared_ptr<const DiskRates> diskRates_;
  std::unique_ptr<ConfigCallbackGuard> onDiskRatesUpdated_;
};

}  // namespace hf3fs::storage
