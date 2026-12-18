#include "meta/components/BalancedChainAllocator.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <fmt/core.h>
#include <folly/Random.h>
#include <folly/dynamic.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/json.h>
#include <folly/logging/xlog.h>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "common/monitor/Recorder.h"
#include "common/monitor/Sample.h"
#include "common/serde/Serde.h"
#include "common/utils/MagicEnum.hpp"
#include "common/utils/Result.h"
#include "common/utils/Shuffle.h"
#include "common/utils/UtcTime.h"
#include "fbs/mgmtd/ChainRef.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fmt/format.h"

namespace hf3fs::meta::server {

monitor::CountRecorder num_allocated{"meta_server.balanced_chain_allocated", true};
monitor::CountRecorder num_fallback_allocated{"meta_server.fallback_allocated", true};

monitor::ValueRecorder bucket_used_percent{"meta_server.bucket_used_percent", std::nullopt, true};
monitor::ValueRecorder bucket_used_diff_percent{"meta_server.bucket_used_diff_percent", std::nullopt, true};

// Distinct targets actually removed this update, including cached entries purged
// this round. This is not the number of targets covered by the configured range.
monitor::ValueRecorder backup_targets_skipped{"meta_server.backup_targets_skipped", std::nullopt, true};

namespace {

// keep the legacy tag format for the default entry so existing dashboards are unaffected
std::string instanceTag(const std::string &name, size_t bucketIdx) {
  return name.empty() ? fmt::format("{}", bucketIdx) : fmt::format("{}:{}", name, bucketIdx);
}

}  // namespace

std::vector<BalancedChainAllocator::EntrySpec> BalancedChainAllocator::buildEntries(const Config &config) {
  std::vector<EntrySpec> entries;
  std::set<std::string> names;
  std::set<StateKey> keys;

  auto add = [&](EntrySpec entry) {
    if (!names.insert(entry.name).second) {
      XLOGF_EVERY_MS(CRITICAL, 30000, "BalancedChainAllocator: duplicated entry name {}, skip", entry.display());
      return;
    }
    if (!keys.insert(StateKey{entry.tableId, entry.stripeSize}).second) {
      XLOGF_EVERY_MS(CRITICAL,
                     30000,
                     "BalancedChainAllocator: entry {} has duplicated (table {}, stripe {}), skip",
                     entry.display(),
                     entry.tableId,
                     entry.stripeSize);
      return;
    }
    entries.push_back(std::move(entry));
  };

  if (config.chain_table() && config.bucket_size() && config.stripe_size()) {
    add(EntrySpec{.name = "",
                  .tableId = config.chain_table(),
                  .bucketSize = config.bucket_size(),
                  .stripeSize = config.stripe_size(),
                  .spaceMode = config.space_mode()});
  }

  for (size_t i = 0; i < config.extra_tables_length(); i++) {
    const auto &extra = config.extra_tables(i);
    if (extra.name().empty()) {
      XLOGF_EVERY_MS(CRITICAL, 30000, "BalancedChainAllocator: extra_tables[{}] has empty name, skip", i);
      continue;
    }
    if (!extra.chain_table() || !extra.bucket_size() || !extra.stripe_size()) {
      XLOGF_EVERY_MS(
          CRITICAL,
          30000,
          "BalancedChainAllocator: extra_tables[{}] ({}) invalid, table {}, bucket size {}, stripe size {}, skip",
          i,
          extra.name(),
          extra.chain_table(),
          extra.bucket_size(),
          extra.stripe_size());
      continue;
    }
    add(EntrySpec{.name = extra.name(),
                  .tableId = extra.chain_table(),
                  .bucketSize = extra.bucket_size(),
                  .stripeSize = extra.stripe_size(),
                  .spaceMode = extra.space_mode()});
  }

  return entries;
}

void BalancedChainAllocator::start(CPUExecutorGroup &exec) {
  bgRunner_ = std::make_unique<BackgroundRunner>(&exec.pickNext());
  bgRunner_->start(
      "balancedChainAllocator",
      [&]() -> CoTask<void> { co_await update(); },
      config_.query_disk_interval_getter());
}

void BalancedChainAllocator::stopAndJoin() {
  if (bgRunner_) {
    folly::coro::blockingWait(bgRunner_->stopAll());
    bgRunner_.reset();
  }
}

CoTask<std::unordered_map<flat::TargetId, BalancedChainAllocator::TargetSpace>> BalancedChainAllocator::querySpace(
    client::RoutingInfo &routingInfo) {
  std::vector<folly::SemiFuture<Result<storage::SpaceInfoRsp>>> reqs;
  auto nodes = routingInfo.getNodeBy(flat::selectNodeByType(flat::NodeType::STORAGE) && flat::selectActiveNode());
  for (auto &node : nodes) {
    auto req = storageClient_->querySpaceInfo(storage::NodeId(node.app.nodeId)).semi();
    reqs.push_back(std::move(req));
  }

  auto targetSpaceMap = std::unordered_map<flat::TargetId, TargetSpace>{};
  auto results = co_await folly::coro::collectAllRange(std::move(reqs));
  for (size_t i = 0; i < nodes.size(); i++) {
    const auto &node = nodes.at(i);
    const auto &result = results.at(i);
    if (result.hasError()) {
      XLOGF(ERR, "failed to querySpaceInfo of {}, error {}", node, result.error());
      continue;
    }

    for (auto &spaceInfo : result->spaceInfos) {
      if (spaceInfo.capacity < spaceInfo.free) {
        XLOGF(ERR, "node {} free > capacity {}", node.app.nodeId, serde::toJsonString(spaceInfo));
        continue;
      }

      for (auto &target : spaceInfo.targetIds) {
        targetSpaceMap[target] = {
            .target = target,
            .node = node.app.nodeId,
            .hostname = node.app.hostname,
            .pod = node.app.podname,
            .path = spaceInfo.path,
            .capacity = spaceInfo.capacity,
            .free = spaceInfo.free,
            .available = spaceInfo.available,
            .utctime = UtcClock::now(),
            .timestamp = SteadyClock::now(),
        };
      }
    }
  }

  co_return targetSpaceMap;
}

void BalancedChainAllocator::filterByDiskCapacity(std::unordered_map<flat::TargetId, TargetSpace> &targetSpaceMap,
                                                  uint64_t expectedCapacity) {
  auto minCap = expectedCapacity * 0.85;
  auto maxCap = expectedCapacity * 1.15;

  std::set<flat::TargetId> otherTargets;
  for (auto &[targetId, diskSpace] : targetSpaceMap) {
    if (diskSpace.capacity > maxCap || diskSpace.capacity < minCap) {
      XLOGF(WARN, "skip target {}, capacity {} != exepcted {}", targetId, diskSpace.capacity, expectedCapacity);
      otherTargets.insert(targetId);
    }
  }

  for (auto targetId : otherTargets) {
    targetSpaceMap.erase(targetId);
  }
}

std::map<flat::ChainId, BalancedChainAllocator::ChainSpace> BalancedChainAllocator::groupByChain(
    std::unordered_map<flat::TargetId, TargetSpace> &targetSpaceMap,
    flat::RoutingInfo &routingInfo,
    const Config &config) {
  std::map<flat::ChainId, ChainSpace> chainSpaceMap;
  for (auto &[targetId, targetSpace] : targetSpaceMap) {
    auto targetInfo = routingInfo.getTarget(targetId);
    if (!targetInfo) {
      XLOGF(ERR, "skip target {}, no target info", targetId);
      continue;
    }
    auto chainId = targetInfo->chainId;
    auto iter = chainSpaceMap.find(chainId);
    if (targetSpace.timestamp + config.ignore_chain_after() > SteadyClock::now()) {
      if (iter != chainSpaceMap.end()) {
        iter->second.add(targetId, targetSpace);
      } else {
        chainSpaceMap.insert({chainId, ChainSpace{chainId, targetSpace}});
      }
    }
  }

  return chainSpaceMap;
}

std::unique_ptr<BalancedChainAllocator::State> BalancedChainAllocator::createState(
    const EntrySpec &entry,
    const std::map<flat::ChainId, ChainSpace> &chainSpaceMap,
    const Config &config,
    flat::RoutingInfo &routingInfo,
    bool print) {
  auto tableId = entry.tableId;
  auto bucketSize = entry.bucketSize;
  auto stripeSize = entry.stripeSize;
  auto chainTable = routingInfo.getChainTable(tableId);
  if (!chainTable) {
    XLOGF(CRITICAL, "BalancedChainAllocator: entry {} ChainTable {} not found", entry.display(), tableId);
    return {};
  }

  auto tableVersion = chainTable->chainTableVersion;
  if (chainTable->chains.size() % bucketSize != 0 || bucketSize % stripeSize != 0 ||
      chainTable->chains.size() < bucketSize) {
    XLOGF(CRITICAL,
          "BalancedChainAllocator: entry {}, table {}, version {}, {} chains, bucket size {}, stripe size {}, check "
          "config please!!!",
          entry.display(),
          tableId,
          tableVersion,
          chainTable->chains.size(),
          bucketSize,
          stripeSize);
    return {};
  }

  // Build CR chain -> EC chains mapping for this CR chain table, following the same
  // computation as blob client's CrEcMapping::create: chain positions are taken from
  // the chain tables at the versions pinned in the mapping, then looked up by ChainId.
  std::unordered_map<flat::ChainId, std::vector<flat::ChainId>> crToEcChains;
  if (entry.useEc()) {
    const flat::CrEcMappingInfo *ecMapping = nullptr;
    for (auto &[id, mapping] : routingInfo.crEcMappings) {
      if (mapping.crChainTableId == tableId) {
        ecMapping = &mapping;
        break;
      }
    }
    if (!ecMapping) {
      XLOGF(WARN, "BalancedChainAllocator: no EC mapping found for CR table {}, fallback to CR only", tableId);
    } else {
      auto crChainTable = routingInfo.getChainTable(ecMapping->crChainTableId, ecMapping->crChainTableVersion);
      auto ecChainTable = routingInfo.getChainTable(ecMapping->ecChainTableId, ecMapping->ecChainTableVersion);
      auto ecGroupSize = ecMapping->getEcGroupSize();
      if (!crChainTable || !ecChainTable || ecMapping->crGroupSize == 0 || ecChainTable->chains.size() < ecGroupSize) {
        XLOGF(CRITICAL,
              "BalancedChainAllocator: invalid EC mapping {} for CR table {}: cr table {}@{} found {}, ec table {}@{} "
              "found {}, crGroupSize {}, ecGroupSize {}, fallback to CR only",
              ecMapping->crEcMappingId,
              tableId,
              ecMapping->crChainTableId,
              ecMapping->crChainTableVersion,
              crChainTable != nullptr,
              ecMapping->ecChainTableId,
              ecMapping->ecChainTableVersion,
              ecChainTable != nullptr,
              ecMapping->crGroupSize,
              ecGroupSize);
      } else {
        for (size_t crChainIdx = 0; crChainIdx < crChainTable->chains.size(); crChainIdx++) {
          auto groupIdx = crChainIdx / ecMapping->crGroupSize;
          auto ecChainStart = groupIdx * ecGroupSize;
          auto &ecChains = crToEcChains[crChainTable->chains[crChainIdx]];
          ecChains.reserve(ecGroupSize);
          for (uint32_t ecIdx = 0; ecIdx < ecGroupSize; ecIdx++) {
            ecChains.push_back(ecChainTable->chains[(ecChainStart + ecIdx) % ecChainTable->chains.size()]);
          }
        }
      }
    }
  }

  std::map<size_t, BucketStatus> origStatus;
  {
    auto guard = state_.lock();
    auto iter = guard->find(StateKey{tableId, stripeSize});
    if (iter != guard->end() && iter->second->tableVersion == tableVersion && iter->second->bucketSize == bucketSize) {
      for (auto &bucket : iter->second->buckets) {
        origStatus[bucket.id] = bucket.status;
      }
    }
  }

  size_t bucketCnt = chainTable->chains.size() / bucketSize;
  std::vector<Bucket> buckets;
  buckets.reserve(bucketCnt);
  for (size_t bucketIdx = 0; bucketIdx < bucketCnt; bucketIdx++) {
    auto chainStart = bucketIdx * bucketSize + 1;  // 1-based
    auto chainEnd = chainStart + bucketSize;
    auto crChainSpaces = std::vector<ChainSpace>{};
    auto ecChainSpaces = std::vector<ChainSpace>{};
    auto unmappedCrChainSpaces = std::vector<ChainSpace>{};
    size_t unmappedChains = 0;
    std::set<flat::ChainId> ecChainsSeen;

    for (size_t chainIdx = chainStart; chainIdx < chainEnd; chainIdx++) {
      XLOGF_IF(FATAL, chainIdx > chainTable->chains.size(), "BUG");
      auto chainId = chainTable->chains[chainIdx - 1];
      auto spaceIter = chainSpaceMap.find(chainId);
      if (spaceIter != chainSpaceMap.end()) {
        crChainSpaces.push_back(spaceIter->second);
      }

      // Collect EC chain spaces for this CR chain
      if (crToEcChains.empty()) {
        continue;
      }
      if (auto ecIter = crToEcChains.find(chainId); ecIter != crToEcChains.end()) {
        for (auto ecChainId : ecIter->second) {
          if (ecChainsSeen.insert(ecChainId).second && chainSpaceMap.contains(ecChainId)) {
            ecChainSpaces.push_back(chainSpaceMap.find(ecChainId)->second);
          }
        }
      } else {
        unmappedChains++;
        if (spaceIter != chainSpaceMap.end()) {
          unmappedCrChainSpaces.push_back(spaceIter->second);
        }
      }
    }
    if (unmappedChains) {
      XLOGF(WARN,
            "BalancedChainAllocator: entry {} bucket {}({}, chain {}-{}): {} CR chains not in EC mapping, count their "
            "CR space",
            entry.display(),
            bucketIdx,
            tableId,
            chainStart,
            chainEnd,
            unmappedChains);
    }

    // Compute EC-only used percent for display
    double ecUsedPercent = 0.0;
    if (!ecChainSpaces.empty()) {
      auto maxEcUsed = std::max_element(ecChainSpaces.begin(), ecChainSpaces.end(), [](auto &a, auto &b) {
        return a.minFreeTarget.usedPercent() < b.minFreeTarget.usedPercent();
      });
      ecUsedPercent = maxEcUsed->minFreeTarget.usedPercent();
    }

    // Select chain spaces based on space_mode
    auto &chainSpaces = [&]() -> std::vector<ChainSpace> & {
      if (!entry.useCr()) {
        // "ec_only" mode: data on CR chains without EC mapping stays on CR (blob client
        // falls back to CR write), so count their CR space as well.
        for (auto &cr : unmappedCrChainSpaces) {
          ecChainSpaces.push_back(cr);
        }
        if (!ecChainSpaces.empty()) {
          return ecChainSpaces;
        }
        return crChainSpaces;
      }
      if (entry.useEc()) {
        // "both" mode: merge CR and EC
        for (auto &ec : ecChainSpaces) {
          crChainSpaces.push_back(ec);
        }
      }
      return crChainSpaces;
    }();

    std::sort(chainSpaces.begin(), chainSpaces.end(), [](auto &a, auto &b) -> bool {
      return a.minFreeTarget.freePercent() < b.minFreeTarget.freePercent();
    });

    auto bucket =
        Bucket{bucketIdx, tableId, tableVersion, chainStart, bucketSize, stripeSize, 1.0, BucketStatus::Emergency};

    std::vector<std::string> chainSpaceInfos;
    double usedDiffPercent = 0.0;

    if (chainSpaces.empty()) {
      XLOGF(CRITICAL,
            "Failed to get entry {} bucket {}({}, chain {}-{}) space, set to EMERGENCY",
            entry.display(),
            bucketIdx,
            tableId,
            chainStart,
            chainEnd);
      bucket.status = BucketStatus::Emergency;
    } else {
      auto minFreeSpace = *chainSpaces.begin();
      auto maxFreeSpace = *chainSpaces.rbegin();
      bucket.usedPercent = minFreeSpace.minFreeTarget.usedPercent();
      usedDiffPercent = minFreeSpace.minFreeTarget.usedPercent() - maxFreeSpace.maxFreeTarget.usedPercent();

      auto emergencyThreshold = config.emergency_threshold();
      if (origStatus.contains(bucket.id) && origStatus[bucket.id] == BucketStatus::Emergency) {
        emergencyThreshold = std::min(emergencyThreshold, emergencyThreshold - config.recovery_margin());
      }
      auto lowThreshold = config.low_threshold();
      if (origStatus.contains(bucket.id) && origStatus[bucket.id] == BucketStatus::Low) {
        lowThreshold = std::min(lowThreshold, lowThreshold - config.recovery_margin());
      }

      if (bucket.usedPercent > emergencyThreshold) {
        bucket.status = BucketStatus::Emergency;
        XLOGF(WARN,
              "entry {} bucket {}({}, chain {}-{}) in Emergency state, chain {}, min space {}",
              entry.display(),
              bucketIdx,
              tableId,
              chainStart,
              chainEnd,
              minFreeSpace.chainId,
              minFreeSpace.minFreeTarget);
      } else if (bucket.usedPercent > lowThreshold) {
        bucket.status = BucketStatus::Low;
        XLOGF(WARN,
              "entry {} bucket {}({}, chain {}-{}) in Low state, chain {}, min space {}",
              entry.display(),
              bucketIdx,
              tableId,
              chainStart,
              chainEnd,
              minFreeSpace.chainId,
              minFreeSpace.minFreeTarget);
      } else {
        bucket.status = BucketStatus::Healthy;
        XLOGF(INFO,
              "entry {} bucket {}({}, chain {}-{}) in Healthy state, chain {}, min space {}",
              entry.display(),
              bucketIdx,
              tableId,
              chainStart,
              chainEnd,
              minFreeSpace.chainId,
              minFreeSpace.minFreeTarget);
      }
    }

    auto instance = instanceTag(entry.name, bucketIdx);
    bucket_used_percent.set(bucket.usedPercent * 10000,
                            {{monitor::TagKey::kInstance, instance},
                             {monitor::TagKey::kTag, std::string(magic_enum::enum_name(bucket.status))}});
    bucket_used_diff_percent.set(usedDiffPercent * 10000,
                                 {{monitor::TagKey::kInstance, instance},
                                  {monitor::TagKey::kTag, std::string(magic_enum::enum_name(bucket.status))}});
    buckets.push_back(std::move(bucket));

    if (print) {
      fmt::println("{},{},{},{},{},{}",
                   entry.display(),
                   bucketIdx,
                   magic_enum::enum_name(bucket.status),
                   bucket.usedPercent,
                   ecUsedPercent,
                   usedDiffPercent);
    }
  }

  std::vector<size_t> healthy, low, emergency;
  for (auto &bucket : buckets) {
    switch (bucket.status) {
      case BucketStatus::Healthy:
        healthy.push_back(bucket.id);
        break;
      case BucketStatus::Low:
        low.push_back(bucket.id);
        break;
      case BucketStatus::Emergency:
        emergency.push_back(bucket.id);
        break;
    }
  }

  auto state = State{.name = entry.name,
                     .tableId = tableId,
                     .tableVersion = tableVersion,
                     .bucketSize = bucketSize,
                     .stripeSize = stripeSize,
                     .buckets = std::move(buckets),
                     .healthy = {healthy},
                     .low = {low},
                     .emergency = {emergency}};
  return std::make_unique<State>(std::move(state));
}

CoTask<void> BalancedChainAllocator::update(bool print) {
  auto config = config_.clone();
  auto entries = buildEntries(config);
  if (entries.empty()) {
    XLOGF(INFO, "BalancedChainAllocator disabled, skip update");
    auto state = state_.lock();
    state->clear();
    attemptedKeys_.clear();
    backup_targets_skipped.set(0);
    co_return;
  }

  auto routingInfo = getRoutingInfo();
  auto targetSpace = co_await querySpace(*routingInfo);
  if (config.expected_disk_capacity()) {
    filterByDiskCapacity(targetSpace, config.expected_disk_capacity().toInt());
  }

  const auto backupRange = config.backupTargetIdRange();
  const bool backupRangeChanged = backupRange != lastBackupTargetIdRange_;
  std::set<flat::TargetId> skippedTargets;
  if (backupRange) {
    const auto minTargetId = backupRange->first;
    const auto maxTargetId = backupRange->second;
    auto isBackup = [&](const auto &entry) {
      const auto targetId = entry.first;
      if (targetId >= minTargetId && targetId < maxTargetId) {
        skippedTargets.insert(targetId);
        return true;
      }
      return false;
    };
    std::erase_if(targetSpace, isBackup);
    // Previously collected targets can remain cached when a disk stops reporting.
    std::erase_if(targetSpaceMap_, isBackup);
  }
  backup_targets_skipped.set(skippedTargets.size());
  lastBackupTargetIdRange_ = backupRange;

  // update target space map
  for (auto &[target, space] : targetSpace) {
    targetSpaceMap_[target] = space;
  }

  {
    // Rebuild immediately when filtering changes or entries were never attempted;
    // entries that failed to build retry at update_state_interval pace
    auto guard = state_.lock();
    auto allKnown = std::all_of(entries.begin(), entries.end(), [&](const EntrySpec &entry) {
      auto key = StateKey{entry.tableId, entry.stripeSize};
      return guard->contains(key) || attemptedKeys_.contains(key);
    });
    if (!backupRangeChanged && allKnown && lastUpdate_ + config.update_state_interval() > SteadyClock::now()) {
      co_return;
    }
  }

  lastUpdate_ = SteadyClock::now();
  auto chainSpaceMap = groupByChain(targetSpaceMap_, *routingInfo->raw(), config);

  if (print) {
    fmt::println("name,bucket,status,used,ec_used,used_diff");
  }

  StateMap newStates;
  attemptedKeys_.clear();
  for (auto &entry : entries) {
    auto key = StateKey{entry.tableId, entry.stripeSize};
    attemptedKeys_.insert(key);
    auto newState = createState(entry, chainSpaceMap, config, *routingInfo->raw(), print);
    if (newState) {
      newStates[key] = std::move(newState);
    }
  }

  auto sameItems = [](const RoundRobin &a, const RoundRobin &b) -> bool {
    if (a.items.size() != b.items.size()) return false;
    std::set<size_t> seta, setb;
    for (auto &item : a.items) seta.insert(item);
    for (auto &item : b.items) setb.insert(item);
    return seta == setb;
  };

  auto state = state_.lock();
  for (auto &[key, newState] : newStates) {
    auto iter = state->find(key);
    if (iter == state->end()) {
      continue;
    }
    auto &oldState = *iter->second;
    if (oldState.tableVersion != newState->tableVersion || oldState.bucketSize != newState->bucketSize) {
      continue;
    }
    XLOGF_IF(FATAL,
             newState->buckets.size() != oldState.buckets.size(),
             "BUG {} != {}",
             newState->buckets.size(),
             oldState.buckets.size());

    // restore round robin counter
    if (sameItems(newState->healthy, oldState.healthy)) {
      newState->healthy = oldState.healthy;
    }
    if (sameItems(newState->low, oldState.low)) {
      newState->low = oldState.low;
    }
    if (sameItems(newState->emergency, oldState.emergency)) {
      newState->emergency = oldState.emergency;
    }
    // restore round robin counter in bucket
    for (auto idx = 0u; idx < std::min(newState->buckets.size(), oldState.buckets.size()); idx++) {
      newState->buckets[idx].rr = oldState.buckets[idx].rr;
    }
  }
  *state = std::move(newStates);

  co_return;
}

bool BalancedChainAllocator::State::allocate(size_t &bucketIdx, size_t &chainStart, const Config &config) {
  if (allocateBucket(bucketIdx, config) || allocateEmergencyP2C(bucketIdx, config)) {
    chainStart = buckets[bucketIdx].allocate();
    return true;
  }
  return false;
}

bool BalancedChainAllocator::State::allocateBucket(size_t &bucketIdx, const Config &config) {
  if (config.p2c()) {
    return allocateBucketP2C(bucketIdx, config);
  } else {
    auto lowBucketWeight =
        (double)healthy.items.size() / (healthy.items.size() + low.items.size()) < config.weighted_min_healthy_ratio()
            ? config.weighted_low_bucket_boost_multiplier()
            : config.weighted_low_bucket_multiplier();
    return allocateBucketWeighted(bucketIdx, lowBucketWeight);
  }
}

bool BalancedChainAllocator::State::allocateBucketWeighted(size_t &bucketIdx, double lowBucketWeight) {
  if (lowBucketWeight && healthy.items.size() && low.items.size()) {
    // have HEALTHY or LOW buckets
    auto lowCnts = low.items.size();
    auto healthyCnts = healthy.items.size();
    auto lowWeight = lowCnts * lowBucketWeight;
    auto totalWeight = lowWeight + healthyCnts;
    if (folly::Random::randBool(lowWeight / totalWeight)) {
      // LOW bucket
      bucketIdx = low.next();
      return true;
    }
    bucketIdx = healthy.next();
    return true;
  }

  // HEALTHY
  if (healthy.items.size()) {
    bucketIdx = healthy.next();
    return true;
  }

  // LOW
  if (low.items.size()) {
    bucketIdx = low.next();
    return true;
  }

  return false;
}

bool BalancedChainAllocator::State::allocateBucketP2C(size_t &bucketIdx, const Config &config) {
  auto healthyOrLow = healthy.items.size() + low.items.size();
  if (!healthyOrLow) {
    return false;
  }

  auto randomBucket = [&]() -> Bucket & {
    auto idx = folly::Random::rand64(healthyOrLow);
    if (idx < healthy.items.size()) {
      return buckets[healthy.items[idx]];
    } else {
      return buckets[low.items[idx - healthy.items.size()]];
    }
  };

  auto &b1 = randomBucket();
  auto &b2 = randomBucket();
  if (b1.status == BucketStatus::Healthy && b2.status == BucketStatus::Healthy) {
    bucketIdx = folly::Random::oneIn(2) ? b1.id : b2.id;
    return true;
  }

  auto diff = b1.usedPercent - b2.usedPercent;
  if (std::abs(diff) < std::abs(config.p2c_usage_diff_threshold())) {
    bucketIdx = folly::Random::oneIn(2) ? b1.id : b2.id;
    return true;
  }

  if (diff < 0) {
    // prefer b1
    bucketIdx = folly::Random::randBool(config.p2c_preference_fraction()) ? b1.id : b2.id;
    return true;
  } else {
    // prefer b2
    bucketIdx = folly::Random::randBool(1 - config.p2c_preference_fraction()) ? b1.id : b2.id;
    return true;
  }
}

bool BalancedChainAllocator::State::allocateEmergencyP2C(size_t &bucketIdx, const Config &config) {
  const auto &items = emergency.items;
  if (items.empty()) return false;
  if (items.size() == 1) {
    bucketIdx = items.front();
    return true;
  }
  const auto first = folly::Random::rand64(items.size());
  const auto second = (first + 1 + folly::Random::rand64(items.size() - 1)) % items.size();
  const auto &b1 = buckets[items[first]];
  const auto &b2 = buckets[items[second]];
  const auto &better = b1.usedPercent <= b2.usedPercent ? b1 : b2;
  const auto &worse = &better == &b1 ? b2 : b1;
  // Near full, an absolute 0.5% tolerance would hide most remaining space; cap it at 5% of the free space.
  const auto tolerance =
      std::min(std::abs(config.p2c_usage_diff_threshold()), std::max(0.0, 1.0 - better.usedPercent) * 0.05);
  if (worse.usedPercent - better.usedPercent <= tolerance) {
    bucketIdx = folly::Random::oneIn(2) ? b1.id : b2.id;
  } else {
    bucketIdx = folly::Random::randBool(config.p2c_preference_fraction()) ? better.id : worse.id;
  }
  return true;
}

CoTryTask<void> BalancedChainAllocator::allocateChainsForLayout(Layout &layout) {
  CO_RETURN_ON_ERROR(co_await checkLayoutValid(layout));
  if (!layout.empty()) {
    co_return Void{};
  }

  auto config = config_.clone();

  if (config.enable()) {
    auto guard = state_.lock();
    auto iter = guard->find(StateKey{layout.tableId, layout.stripeSize});
    if (iter != guard->end()) {
      auto state = iter->second.get();
      if (layout.tableVersion == flat::ChainTableVersion{} || layout.tableVersion == state->tableVersion) {
        size_t bucket;
        size_t chainStart;
        if (state->allocate(bucket, chainStart, config)) {
          auto status = state->buckets[bucket].status;
          auto instance = instanceTag(state->name, bucket);
          layout.tableVersion = state->tableVersion;
          guard.unlock();

          // find safe shuffle seed
          auto seed = find_safe_seed(layout.stripeSize);
          if (!seed) co_return makeError(StatusCode::kInvalidArg);
          layout.chains = Layout::ChainRange(chainStart, Layout::ChainRange::STD_SHUFFLE_MT19937, *seed);

          // add metrics
          num_allocated.addSample(1,
                                  {{monitor::TagKey::kInstance, instance},
                                   {monitor::TagKey::kTag, std::string(magic_enum::enum_name(status))}});
          co_return Void{};
        }
      }
    }
  }

  // fallback to round robin allocator
  num_fallback_allocated.addSample(1);
  co_return co_await rrAllocator_.allocateChainsForLayout(layout);
}

}  // namespace hf3fs::meta::server