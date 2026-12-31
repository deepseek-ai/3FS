#include "storage/service/TargetMap.h"

#include <algorithm>
#include <cstdio>
#include <folly/experimental/coro/Sleep.h>
#include <iterator>
#include <optional>

#include "common/monitor/Recorder.h"
#include "common/serde/Serde.h"
#include "common/utils/RobinHood.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "storage/event/Event.h"
#include "storage/service/Components.h"
#include "storage/service/StorageOperator.h"
#include "storage/worker/CheckWorker.h"

namespace hf3fs::storage {
namespace {

monitor::OperationRecorder updateRoutingRecorder{"storage.update_routing"};
monitor::OperationRecorder updateChainRoutingRecorder{"storage.update_chain_routing"};

// These transitions keep the local target in service. Routing changes that take it out of service or
// bring it back from LASTSRV require an mgmtd snapshot. On LASTSRV recovery, updateRouting calls resetUncommitted.
// For OFFLINE -> SYNCING, checkChainRouting separately checks local readiness and the confirmed OFFLINE version.
bool keepsTargetInService(flat::PublicTargetState from, flat::PublicTargetState to) {
  using PS = flat::PublicTargetState;
  return (from == to && (to == PS::SERVING || to == PS::SYNCING)) || (from == PS::SYNCING && to == PS::SERVING) ||
         (from == PS::WAITING && to == PS::SYNCING);
}

void appendTargetOfflineEvent(std::vector<TargetOfflineEvent> *events,
                              const Target &target,
                              std::string_view reason,
                              flat::LocalTargetState previousLocalState,
                              flat::PublicTargetState publicState) noexcept {
  if (events == nullptr) {
    return;
  }
  try {
    const auto activeChainId = target.vChainId.chainId != ChainId{} ? target.vChainId.chainId : target.chainId;
    events->push_back(TargetOfflineEvent{.reason = std::string(reason),
                                         .targetId = target.targetId,
                                         .chainId = activeChainId,
                                         .chainVersion = target.vChainId.chainVer,
                                         .diskIndex = target.diskIndex,
                                         .path = target.path,
                                         .previousLocalState = previousLocalState,
                                         .publicState = publicState});
  } catch (...) {
    std::fputs("target offline event capture failed\n", stderr);
  }
}

void reportTargetOffline(const TargetOfflineEvent &event) noexcept {
  ImportantEvent::reportNoexcept(ImportantEvent::Type::TargetOffline, "target_map", [&](ImportantEvent &report) {
    report.addField("reason", event.reason)
        .addField("target_id", fmt::format("{}", event.targetId))
        .addField("chain_id", event.chainId.toUnderType())
        .addField("chain_version", event.chainVersion.toUnderType())
        .addField("disk_index", event.diskIndex)
        .addField("target_path", event.path.string())
        .addField("disk_path", event.path.parent_path().string())
        .addField("previous_local_state", std::string(magic_enum::enum_name(event.previousLocalState)))
        .addField("public_state", std::string(magic_enum::enum_name(event.publicState)))
        .addMetricTag(monitor::TagKey::kTag, event.reason);
  });
}

void reportTargetOffline(const std::vector<TargetOfflineEvent> &events) noexcept {
  for (const auto &event : events) {
    reportTargetOffline(event);
  }
}

// A snapshot must list every chain member. Carried chain routing has no target table to check.
Result<std::vector<ReplicaAddress>> getReplicaAddresses(
    const flat::RoutingInfo *snapshot,
    const std::vector<flat::ChainTargetInfo> &targets,
    const robin_hood::unordered_map<TargetId, flat::NodeId> &targetNodeIds,
    const robin_hood::unordered_map<flat::NodeId, flat::NodeInfo> &nodeInfos) {
  std::vector<ReplicaAddress> addresses;
  for (auto &target : targets) {
    if (target.publicState != flat::PublicTargetState::SERVING &&
        target.publicState != flat::PublicTargetState::SYNCING) {
      continue;
    }

    auto targetId = target.targetId;
    if (UNLIKELY(snapshot && !snapshot->getTarget(targetId))) {
      auto msg = fmt::format("targetInfo id {} not found", targetId);
      XLOG(ERR, msg);
      return makeError(StorageClientCode::kRoutingError, std::move(msg));
    }

    addresses.emplace_back(ReplicaAddress{targetId, target.publicState});

    auto nodeId = targetNodeIds.find(targetId);
    if (nodeId == targetNodeIds.end()) {
      continue;
    }
    auto nodeInfo = nodeInfos.find(nodeId->second);
    if (nodeInfo == nodeInfos.end()) {
      continue;
    }

    auto &serviceGroups = nodeInfo->second.app.serviceGroups;
    if (UNLIKELY(serviceGroups.empty())) {
      continue;
    }

    auto &endpoints = serviceGroups.front().endpoints;
    if (UNLIKELY(endpoints.empty())) {
      continue;
    }

    addresses.back().address = endpoints.front();
    addresses.back().addresses = endpoints;
    addresses.back().nodeId = nodeInfo->second.app.nodeId;
  }
  return addresses;
}

}  // namespace

Result<net::AddressList> Target::getSuccessorAddrs() const {
  if (UNLIKELY(!successor.has_value())) {
    return makeError(StorageCode::kNoSuccessorTarget);
  }
  auto &serviceGroups = successor->nodeInfo.app.serviceGroups;
  if (UNLIKELY(serviceGroups.empty())) {
    auto msg = fmt::format("target {} successor service groups is empty", *this);
    XLOG(ERR, msg);
    return makeError(StorageCode::kNoSuccessorAddr, std::move(msg));
  }
  auto endpoints = net::AddressList::from(flat::extractAddressesByIndex(serviceGroups, 0));
  if (UNLIKELY(endpoints.empty())) {
    auto msg = fmt::format("target {} successor service endpoints is empty", *this);
    XLOG(ERR, msg);
    return makeError(StorageCode::kNoSuccessorAddr, std::move(msg));
  }
  return endpoints;
}

Result<TargetId> TargetMap::getTargetId(ChainId chainId) const {
  auto chainToTargetIt = chainToTarget_.find(chainId);
  if (UNLIKELY(chainToTargetIt == chainToTarget_.end())) {
    auto msg = fmt::format("chain {} not found", chainId);
    XLOG(ERR, msg);
    return makeError(StorageClientCode::kRoutingError, std::move(msg));
  }
  return chainToTargetIt->second;
}

std::optional<ChainVer> TargetMap::getChainVersion(ChainId chainId) const {
  auto it = chainToTarget_.find(chainId);
  if (it == chainToTarget_.end()) return std::nullopt;
  auto target = targets_.find(it->second);
  if (target == targets_.end()) return std::nullopt;
  return target->second.vChainId.chainVer;
}

Result<const Target *> TargetMap::getTarget(TargetId targetId) const {
  auto targetsIt = targets_.find(targetId);
  if (UNLIKELY(targetsIt == targets_.end())) {
    auto msg = fmt::format("target {} not found", targetId);
    XLOG(ERR, msg);
    return makeError(StorageClientCode::kRoutingError, std::move(msg));
  }
  return &targetsIt->second;
}

Result<const Target *> TargetMap::getByChainId(VersionedChainId vChainId,
                                               VersionCheck check,
                                               bool *needsRefresh) const {
  CHECK_RESULT(targetId, getTargetId(vChainId.chainId));
  CHECK_RESULT(target, getTarget(targetId));
  if (check != VersionCheck::Ignore && target->vChainId != vChainId) {
    const bool requestIsNewer = vChainId.chainVer > target->vChainId.chainVer;
    if (needsRefresh) *needsRefresh = requestIsNewer || check == VersionCheck::AllowOlderRequest;
    if (requestIsNewer || check == VersionCheck::Exact) {
      auto msg = fmt::format("chain {} version mismatch request {} != local {}",
                             vChainId.chainId,
                             vChainId.chainVer,
                             target->vChainId.chainVer);
      XLOG(ERR, msg);
      Status error(StorageClientCode::kRoutingVersionMismatch, std::move(msg));
      if (!requestIsNewer && target->chainRouting) {
        // Keep the routing of the snapshot that rejected the request, including after a chunk lock wait.
        error.setPayload(target->chainRouting);
      }
      return makeError(std::move(error));
    }
  }
  if (target->localState == flat::LocalTargetState::OFFLINE) {
    auto msg = fmt::format("chain {} target {} is offline", vChainId.chainId, target->targetId);
    XLOG(ERR, msg);
    return makeError(StorageCode::kTargetOffline, std::move(msg));
  }
  if (target->storageTarget == nullptr) {
    auto msg = fmt::format("chain {} target {} is offline", vChainId.chainId, target->targetId);
    XLOG(CRITICAL, msg);
    return makeError(StorageCode::kTargetOffline, std::move(msg));
  }
  if (target->publicState != flat::PublicTargetState::SERVING &&
      target->publicState != flat::PublicTargetState::SYNCING &&
      target->publicState != flat::PublicTargetState::WAITING) {
    return makeError(StorageCode::kTargetStateInvalid, fmt::format("target {} is not ready", *target));
  }
  return target;
}

Result<Void> TargetMap::addStorageTarget(const std::shared_ptr<StorageTarget> &storageTarget) {
  auto targetId = storageTarget->targetId();
  auto [disabled, disabledTimestamp] = disabledMap_[targetId];
  Target target;
  if (disabled) {
    target.storageTarget = nullptr;
    target.localState = flat::LocalTargetState::OFFLINE;
  } else {
    target.storageTarget = storageTarget;
    target.localState = flat::LocalTargetState::ONLINE;
  }
  target.disabled = disabled;
  target.disabledTimestamp = disabledTimestamp;
  target.targetId = targetId;
  target.chainId = storageTarget->chainId();
  target.path = storageTarget->path();
  target.prefixId = storageTarget->prefixId();
  target.diskIndex = storageTarget->diskIndex();
  target.useChunkEngine = true;
  auto [it, succ] = targets_.emplace(targetId, target);
  if (UNLIKELY(!succ)) {
    if (it->second.localState != flat::LocalTargetState::OFFLINE || it->second.storageTarget ||
        !it->second.weakStorageTarget.expired()) {
      auto msg = fmt::format("target {} already exists", targetId);
      XLOG(ERR, msg);
      return makeError(StorageCode::kTargetStateInvalid, std::move(msg));
    }

    target.publicState = it->second.publicState;
    target.offlineChainVersion = it->second.offlineChainVersion;
    if (auto moveToChainId = it->second.moveToChainId) {
      XLOGF(WARN, "move target {} to {}", target, *moveToChainId);
      if (target.chainId != *moveToChainId) {
        target.publicState = flat::PublicTargetState::OFFLINE;
        target.offlineChainVersion = {};
      }
      RETURN_AND_LOG_ON_ERROR(storageTarget->setChainId(*moveToChainId, true));
      target.chainId = *moveToChainId;
    }
    it->second = std::move(target);
  }
  XLOGF(INFO, "add storage target {}", it->second);
  return Void{};
}

Result<Target *> TargetMap::getMutableTarget(TargetId targetId) {
  auto targetsIt = targets_.find(targetId);
  if (UNLIKELY(targetsIt == targets_.end())) {
    auto msg = fmt::format("target {} not found", targetId);
    return makeError(StorageClientCode::kRoutingError, std::move(msg));
  }
  return &targetsIt->second;
}

Result<Void> TargetMap::syncReceiveDone(VersionedChainId chainId) {
  CHECK_RESULT(constTarget, getByChainId(chainId, false));
  auto targetId = constTarget->targetId;
  CHECK_RESULT(target, getMutableTarget(targetId));
  XLOGF(WARNING,
        "chain {} target {} sync receive done {} -> UPTODATE",
        chainId,
        targetId,
        magic_enum::enum_name(target->localState));
  target->localState = flat::LocalTargetState::UPTODATE;
  return Void{};
}

TargetMap::PreviousChainState TargetMap::resetChainState(Target &target) {
  PreviousChainState previous{std::move(target.chainRouting), target.publicState, target.isHead, target.isTail};
  target.chainRouting = nullptr;
  target.isHead = false;
  target.isTail = false;
  target.vChainId = VersionedChainId{};
  target.offlineChainVersion = {};
  target.successor = std::nullopt;
  target.chainAddresses = {};
  return previous;
}

Result<Void> TargetMap::updateChain(VersionedChainId vChainId,
                                    const std::vector<flat::ChainTargetInfo> &members,
                                    std::vector<flat::ChainTargetInfo>::const_iterator it,
                                    const flat::RoutingInfo *snapshot,
                                    const PreviousChainState &previous,
                                    bool log,
                                    std::vector<TargetOfflineEvent> *offlineEvents) {
  // A snapshot lists every target. Carried chain routing gives the public state of each member:
  // its placement is immutable and comes from the locations cached from earlier snapshots.
  auto targetInfoOf = [&](const flat::ChainTargetInfo &member) -> std::optional<flat::TargetInfo> {
    if (snapshot) {
      auto info = snapshot->getTarget(member.targetId);
      return info ? std::optional<flat::TargetInfo>(*info) : std::nullopt;
    }
    flat::TargetInfo info;
    info.targetId = member.targetId;
    info.publicState = member.publicState;
    info.chainId = vChainId.chainId;
    if (auto nodeId = targetNodeIds_.find(member.targetId); nodeId != targetNodeIds_.end()) {
      info.nodeId = nodeId->second;
    }
    return info;
  };

  // 4. find target info.
  auto targetId = it->targetId;
  auto targetInfo = targetInfoOf(*it);
  if (UNLIKELY(!targetInfo)) {
    auto msg = fmt::format("targetInfo id {} not found", targetId);
    XLOG(ERR, msg);
    return makeError(StorageClientCode::kRoutingError, std::move(msg));
  }

  // 5. update local target.
  CHECK_RESULT(target, getMutableTarget(targetId));
  bool targetIsServing = targetInfo->publicState == flat::PublicTargetState::SERVING ||
                         targetInfo->publicState == flat::PublicTargetState::SYNCING;
  auto previousLocalState = target->localState;
  auto previousPublicState = previous.publicState;
  target->isHead = (targetIsServing && it == members.begin());
  target->vChainId = vChainId;
  // A chain version identifies its membership: keep the routing while the version stays.
  target->chainRouting = previous.chainRouting && previous.chainRouting->vChainId == vChainId
                             ? previous.chainRouting
                             : std::make_shared<const ChainRouting>(ChainRouting{vChainId, members});
  if (target->storageTarget != nullptr) {
    if (target->storageTarget->chainId() == ChainId{}) {
      RETURN_AND_LOG_ON_ERROR(target->storageTarget->setChainId(vChainId.chainId));
    }
    if (target->storageTarget->chainId() != vChainId.chainId) {
      auto msg = fmt::format("target.chain != routing.chain, target {}, chain {}", *target, vChainId);
      XLOG(ERR, msg);
      return makeError(StorageClientCode::kRoutingError, std::move(msg));
    }
  }
  target->localState = updateLocalState(previousLocalState, targetInfo->publicState);
  if (previousLocalState == flat::LocalTargetState::ONLINE && previousPublicState == flat::PublicTargetState::SYNCING &&
      targetInfo->publicState == flat::PublicTargetState::OFFLINE) {
    target->localState = flat::LocalTargetState::OFFLINE;
  }
  if (previousLocalState != target->localState) {
    if (target->localState == flat::LocalTargetState::OFFLINE) {
      XLOGF(CRITICAL,
            "move to offline state, local target: {}, local state: {} -> OFFLINE, public state: {}",
            *target,
            magic_enum::enum_name(previousLocalState),
            magic_enum::enum_name(targetInfo->publicState));
      appendTargetOfflineEvent(offlineEvents, *target, "mgmtd_routing", previousLocalState, targetInfo->publicState);
    } else if (target->localState == flat::LocalTargetState::UPTODATE) {
      XLOGF(INFO,
            "move to up-to-date state, local target: {}, local state: {} -> UPTODATE, public state: {}",
            *target,
            magic_enum::enum_name(previousLocalState),
            magic_enum::enum_name(targetInfo->publicState));
    }
  } else if (previousPublicState == hf3fs::flat::PublicTargetState::SYNCING &&
             targetInfo->publicState == hf3fs::flat::PublicTargetState::WAITING &&
             target->localState == flat::LocalTargetState::ONLINE) {
    target->localState = flat::LocalTargetState::OFFLINE;
    XLOGF(CRITICAL,
          "move to offline state (syncing -> waiting), local target: {}, local state: ONLINE -> OFFLINE, public "
          "state: SYNCING -> WAITING",
          *target);
    appendTargetOfflineEvent(offlineEvents,
                             *target,
                             "mgmtd_syncing_to_waiting",
                             previousLocalState,
                             targetInfo->publicState);
  }

  target->publicState = targetInfo->publicState;
  if (snapshot && target->publicState == flat::PublicTargetState::OFFLINE) {
    target->offlineChainVersion = vChainId;
  }
  auto [chainToTargetIt, succ] = chainToTarget_.emplace(vChainId.chainId, targetId);
  if (!succ) {
    auto msg = fmt::format("chain {} map to 2 targets {}, {}", vChainId.chainId, chainToTargetIt->second, targetId);
    XLOG(ERR, msg);
    return makeError(StorageClientCode::kRoutingError, std::move(msg));
  }

  auto addressResult = getReplicaAddresses(snapshot, members, targetNodeIds_, nodeInfos_);
  RETURN_AND_LOG_ON_ERROR(addressResult);
  target->chainAddresses = std::move(addressResult.value());

  if (previousLocalState != flat::LocalTargetState::OFFLINE && target->localState == flat::LocalTargetState::OFFLINE) {
    target->weakStorageTarget = target->storageTarget->aliveWeakPtr();
    target->storageTarget = nullptr;
    return Void{};
  }

  // 6. update successor.
  while (targetIsServing && ++it != members.end()) {
    auto successorInfo = targetInfoOf(*it);
    if (UNLIKELY(!successorInfo)) {
      auto msg = fmt::format("successor {} not found", it->targetId);
      XLOG(ERR, msg);
      return makeError(StorageClientCode::kRoutingError, std::move(msg));
    }
    if (successorInfo->publicState == flat::PublicTargetState::SERVING) {
      target->successor = Successor{{}, *successorInfo};
    } else if (successorInfo->publicState == flat::PublicTargetState::SYNCING) {
      target->successor = Successor{{}, *successorInfo};
      syncingChains_.push_back(vChainId);
    }

    if (target->successor) {
      bool hasCurrentNodeInfo = false;
      if (snapshot && successorInfo->nodeId) {
        auto currentNode = snapshot->getNode(*successorInfo->nodeId);
        hasCurrentNodeInfo = currentNode && !flat::extractAddressesByIndex(currentNode->app.serviceGroups, 0).empty();
      }
      CHECK_RESULT(nodeInfo, getSuccessorNodeInfo(it->targetId));
      target->successor->nodeInfo = *nodeInfo;
      XLOGF_IF(WARNING, snapshot && !hasCurrentNodeInfo, "use cached node info for successor {}", it->targetId);
    }
    break;
  }
  target->isTail = (targetIsServing && !target->successor.has_value());

  if (previous.isHead ^ target->isHead) {
    if (target->isHead) {
      XLOGF_IF(WARNING, log, "target {} becomes head, {}", targetId, *target);
    } else {
      XLOGF_IF(WARNING, log, "target {} is no longer head, {}", targetId, *target);
    }
  }
  if (previous.isTail ^ target->isTail) {
    if (target->isTail) {
      XLOGF_IF(WARNING, log, "target {} becomes tail, {}", targetId, *target);
    } else {
      XLOGF_IF(WARNING, log, "target {} is no longer tail, {}", targetId, *target);
    }
  }
  return Void{};
}

Result<const flat::NodeInfo *> TargetMap::getSuccessorNodeInfo(TargetId targetId) const {
  auto location = targetNodeIds_.find(targetId);
  if (location == targetNodeIds_.end()) {
    return makeError(StorageClientCode::kRoutingError, fmt::format("successor {} node id not found", targetId));
  }
  auto node = nodeInfos_.find(location->second);
  if (node == nodeInfos_.end()) {
    return makeError(StorageClientCode::kRoutingError,
                     fmt::format("successor {} node {} not found", targetId, location->second));
  }
  return &node->second;
}

Result<size_t> TargetMap::checkChainRouting(const ChainRouting &routing) const {
  const auto vChainId = routing.vChainId;
  CHECK_RESULT(targetId, getTargetId(vChainId.chainId));
  CHECK_RESULT(target, getTarget(targetId));
  auto reject = [&](std::string_view reason) {
    return makeError(StorageClientCode::kRoutingError,
                     fmt::format("cannot follow chain routing {}: {}, local target {}", routing, reason, *target));
  };
  if (vChainId.chainVer <= target->vChainId.chainVer) {
    return reject("it is not newer");
  }
  auto it = std::find_if(routing.targets.begin(), routing.targets.end(), [&](const flat::ChainTargetInfo &member) {
    return member.targetId == targetId;
  });
  if (it == routing.targets.end()) {
    return reject("the local target is not a member");
  }
  if (target->publicState == flat::PublicTargetState::OFFLINE && it->publicState == flat::PublicTargetState::SYNCING) {
    if (target->localState != flat::LocalTargetState::ONLINE || !target->storageTarget ||
        target->unrecoverableOffline()) {
      return reject("the local target is not ready to sync");
    }
    // Reload resets the version reported in heartbeats. Compare with the OFFLINE decision that preceded it.
    const auto offline = target->offlineChainVersion;
    if (target->storageTarget->chainId() != vChainId.chainId || offline.chainId != vChainId.chainId ||
        offline.chainVer == ChainVer{} || vChainId.chainVer <= offline.chainVer) {
      return reject("no earlier OFFLINE version for this chain");
    }
  } else if (!keepsTargetInService(target->publicState, it->publicState)) {
    return reject("the local target changes service state");
  }

  const auto successor = std::next(it);
  if (successor != routing.targets.end() && (successor->publicState == flat::PublicTargetState::SERVING ||
                                             successor->publicState == flat::PublicTargetState::SYNCING)) {
    RETURN_ON_ERROR(getSuccessorNodeInfo(successor->targetId));
  }
  if (target->storageTarget && target->storageTarget->chainId() != ChainId{} &&
      target->storageTarget->chainId() != vChainId.chainId) {
    return reject("the local target belongs to another chain");
  }
  return static_cast<size_t>(it - routing.targets.begin());
}

Result<Void> TargetMap::installChainRouting(const ChainRouting &routing, size_t localIndex) {
  const auto vChainId = routing.vChainId;
  const auto it = routing.targets.begin() + localIndex;
  CHECK_RESULT(target, getMutableTarget(it->targetId));
  const auto previousVersion = target->vChainId;
  auto previous = resetChainState(*target);
  chainToTarget_.erase(vChainId.chainId);
  std::erase(syncingChains_, previousVersion);
  RETURN_ON_ERROR(updateChain(vChainId, routing.targets, it, nullptr, previous, true, nullptr));
  XLOGF(WARNING,
        "chain {} follows peer routing {} -> {}, {}",
        vChainId.chainId,
        previousVersion.chainVer,
        vChainId.chainVer,
        *target);
  carriedChains_.insert_or_assign(vChainId.chainId, target->chainRouting);
  return Void{};
}

Result<Void> TargetMap::updateRouting(std::shared_ptr<hf3fs::client::RoutingInfo> r, bool log) {
  return updateRouting(std::move(r), log, nullptr);
}

Result<Void> TargetMap::updateRouting(std::shared_ptr<hf3fs::client::RoutingInfo> r,
                                      bool log /* = true */,
                                      std::vector<TargetOfflineEvent> *offlineEvents /* = nullptr */) {
  auto recordGuard = updateRoutingRecorder.record();

  if (UNLIKELY(r == nullptr)) {
    XLOGF(ERR, "routing info is empty");
    return makeError(StorageClientCode::kRoutingError, "routing info is empty");
  }
  auto &routingInfo = r->raw();
  if (routingInfoVersion_ >= routingInfo->routingInfoVersion && routingInfoVersion_) {
    auto msg = fmt::format("routing info expired! {} >= {}", routingInfoVersion_, routingInfo->routingInfoVersion);
    XLOG(ERR, msg);
    return makeError(StorageClientCode::kRoutingError, std::move(msg));
  }
  XLOGF(INFO, "routing info updated, {} -> {}", routingInfoVersion_, routingInfo->routingInfoVersion);

  // 1. reset current state.
  routingInfoVersion_ = routingInfo->routingInfoVersion;
  chainToTarget_.clear();
  syncingChains_.clear();
  robin_hood::unordered_map<TargetId, PreviousChainState> previousStates;
  for (auto &[targetId, target] : targets_) {
    previousStates.emplace(targetId, resetChainState(target));
  }
  // Chain routing from a peer stays in effect until a snapshot reaches its chain version.
  for (auto it = carriedChains_.begin(); it != carriedChains_.end();) {
    auto chain = routingInfo->getChain(it->first);
    if (!chain || chain->chainVersion >= it->second->vChainId.chainVer) {
      it = carriedChains_.erase(it);
    } else {
      ++it;
    }
  }
  // 2. iterate routing info.
  for (auto &[id, chain] : routingInfo->chains) {
    // 3. find target in chain.
    auto carried = carriedChains_.find(chain.chainId);
    const bool useCarried = carried != carriedChains_.end();
    const auto &members = useCarried ? carried->second->targets : chain.targets;
    auto it = std::find_if(members.begin(), members.end(), [&](const flat::ChainTargetInfo &targetInfo) {
      return bool(getMutableTarget(targetInfo.targetId));
    });
    if (it == members.end()) {
      continue;
    }

    // Target placement and node addresses are immutable. Cache locations for chains hosted
    // locally so bootstrap snapshots can still publish state changes while locations are loading.
    for (const auto &chainTarget : members) {
      auto chainTargetInfo = routingInfo->getTarget(chainTarget.targetId);
      if (!chainTargetInfo || !chainTargetInfo->nodeId) {
        continue;
      }
      auto nodeId = *chainTargetInfo->nodeId;
      targetNodeIds_.insert_or_assign(chainTarget.targetId, nodeId);
      auto nodeInfo = routingInfo->getNode(nodeId);
      if (nodeInfo && !flat::extractAddressesByIndex(nodeInfo->app.serviceGroups, 0).empty()) {
        nodeInfos_.insert_or_assign(nodeId, *nodeInfo);
      }
    }

    const auto vChainId = useCarried ? carried->second->vChainId : VersionedChainId{chain.chainId, chain.chainVersion};
    RETURN_ON_ERROR(updateChain(vChainId,
                                members,
                                it,
                                useCarried ? nullptr : routingInfo.get(),
                                previousStates.at(it->targetId),
                                log,
                                offlineEvents));
  }

  for (auto &[targetId, targetInfo] : routingInfo->targets) {
    auto &pair = disabledMap_[targetId];
    if (pair.second < targetInfo.disabledTimestamp) {
      pair.first = targetInfo.disabled;
      pair.second = targetInfo.disabledTimestamp;
    }

    auto targetResult = getMutableTarget(targetId);
    if (!targetResult) {
      continue;
    }
    auto target = std::move(*targetResult);

    // An incomplete snapshot can still provide the offline recovery decision.
    if (target->vChainId.chainId == ChainId{} && (targetInfo.publicState == flat::PublicTargetState::OFFLINE ||
                                                  targetInfo.publicState == flat::PublicTargetState::LASTSRV)) {
      const auto previousLocalState = target->localState;
      target->localState = updateLocalState(previousLocalState, targetInfo.publicState);
      if (previousLocalState == flat::LocalTargetState::ONLINE &&
          target->publicState == flat::PublicTargetState::SYNCING) {
        target->localState = flat::LocalTargetState::OFFLINE;
      }
      target->publicState = targetInfo.publicState;
      if (previousLocalState != flat::LocalTargetState::OFFLINE &&
          target->localState == flat::LocalTargetState::OFFLINE) {
        appendTargetOfflineEvent(offlineEvents, *target, "mgmtd_routing", previousLocalState, targetInfo.publicState);
        target->weakStorageTarget = target->storageTarget->aliveWeakPtr();
        target->storageTarget = nullptr;
      }
    }

    target->disabledPersistTimestamp = targetInfo.disabledPersistTimestamp;
    if (target->disabledTimestamp < targetInfo.disabledTimestamp) {
      XLOGF(WARN, "fetch disable state from routing info: {} {}", *target, targetInfo);
      target->disabled = targetInfo.disabled;
      target->disabledTimestamp = targetInfo.disabledTimestamp;
    }
    if (target->disabled) {
      if (target->localState != flat::LocalTargetState::OFFLINE) {
        const auto previousLocalState = target->localState;
        XLOGF(CRITICAL,
              "move to offline state (disabled), local target: {}, local state: {} -> OFFLINE, public state: {}",
              *target,
              magic_enum::enum_name(target->localState),
              magic_enum::enum_name(targetInfo.publicState));
        target->localState = flat::LocalTargetState::OFFLINE;
        appendTargetOfflineEvent(offlineEvents, *target, "mgmtd_disabled", previousLocalState, targetInfo.publicState);
        target->weakStorageTarget = target->storageTarget->aliveWeakPtr();
        target->storageTarget = nullptr;
      }
    }
  }

  for (auto &[targetId, target] : targets_) {
    if (previousStates.at(targetId).publicState == flat::PublicTargetState::LASTSRV && target.storageTarget &&
        (target.publicState == flat::PublicTargetState::SERVING ||
         target.publicState == flat::PublicTargetState::SYNCING ||
         target.publicState == flat::PublicTargetState::WAITING)) {
      auto result = target.storageTarget->resetUncommitted(target.vChainId.chainVer);
      if (UNLIKELY(!result)) {
        XLOGF(ERR, "reset target {} uncommitted chunks failed: {}", targetId, result.error());
        return makeError(std::move(result.error()));
      }
    }
  }

  recordGuard.succ();
  return Void{};
}

Result<Void> TargetMap::removeTarget(TargetId targetId) {
  auto succ = targets_.erase(targetId);
  if (succ != 1) {
    auto msg = fmt::format("target {} not found", targetId);
    return makeError(StorageClientCode::kRoutingError, std::move(msg));
  }
  XLOGF(INFO, "remove target {}", targetId);
  return Void{};
}

Result<Void> TargetMap::offlineTarget(TargetId targetId) { return offlineTarget(targetId, nullptr); }

Result<Void> TargetMap::offlineTarget(TargetId targetId,
                                      std::vector<TargetOfflineEvent> *offlineEvents /* = nullptr */) {
  CHECK_RESULT(target, getMutableTarget(targetId));
  const auto previousLocalState = target->localState;
  const bool transitionedOffline = target->localState != flat::LocalTargetState::OFFLINE;
  target->offlineUponUserRequest = true;
  target->localState = flat::LocalTargetState::OFFLINE;
  if (target->storageTarget) {
    target->weakStorageTarget = target->storageTarget->aliveWeakPtr();
    target->storageTarget = nullptr;
  }
  XLOGF(INFO, "offline target {}", *target);
  if (transitionedOffline) {
    appendTargetOfflineEvent(offlineEvents, *target, "offline_rpc", previousLocalState, target->publicState);
  }
  return Void{};
}

Result<Void> TargetMap::offlineTargets(const Path &path) { return offlineTargets(path, "disk_error", nullptr); }

Result<Void> TargetMap::offlineTargets(const Path &path,
                                       std::string_view reason,
                                       std::vector<TargetOfflineEvent> *offlineEvents /* = nullptr */) {
  for (auto &[targetId, target] : targets_) {
    if (path.empty()) {
      target.offlineCausedByStop = true;
      target.localState = flat::LocalTargetState::OFFLINE;
      if (target.storageTarget) {
        target.weakStorageTarget = target.storageTarget->aliveWeakPtr();
        target.storageTarget = nullptr;
      }
      XLOGF(INFO, "offline target {} because of stop", target);
    } else if (path == target.path.parent_path() && !target.unrecoverableOffline()) {
      const auto previousLocalState = target.localState;
      target.diskError = true;
      target.localState = flat::LocalTargetState::OFFLINE;
      if (target.storageTarget) {
        target.weakStorageTarget = target.storageTarget->aliveWeakPtr();
        target.storageTarget = nullptr;
      }
      XLOGF(WARNING, "offline target {} because of {}", target.path, reason);
      if (previousLocalState != flat::LocalTargetState::OFFLINE) {
        appendTargetOfflineEvent(offlineEvents, target, reason, previousLocalState, target.publicState);
      }
    }
  }
  return Void{};
}

Result<Void> TargetMap::enableTarget(TargetId targetId, std::optional<ChainId> chainId) {
  CHECK_RESULT(target, getMutableTarget(targetId));
  if (target->disabled) {
    target->disabledTimestamp = UtcTime::now();
    disabledMap_[targetId] = std::make_pair(false, target->disabledTimestamp);
    target->disabled = false;
    if (chainId) {
      if (target->moveToChainId && target->moveToChainId != chainId) {
        return makeError(StorageCode::kTargetStateInvalid,
                         fmt::format("moveToChainId is already set: {}, expected: {}", target->moveToChainId, chainId));
      }
    }
    target->moveToChainId = chainId;
  } else {
    if (chainId) {
      if (target->moveToChainId && target->moveToChainId == chainId) {
      } else if (target->chainId == chainId) {
      } else {
        return makeError(StorageCode::kTargetStateInvalid,
                         fmt::format("target {} invalid move to chain {}", *target, chainId));
      }
    }
  }
  target->offlineUponUserRequest = false;
  XLOGF(INFO, "enable target {}", *target);
  return Void{};
}

Result<Void> TargetMap::updateDiskState(const Path &path, bool lowSpace, bool rejectCreateChunk) {
  for (auto &[targetId, target] : targets_) {
    if ((path == target.path.parent_path() || path == target.path) && !target.unrecoverableOffline()) {
      target.lowSpace = lowSpace;
      auto old = std::exchange(target.rejectCreateChunk, rejectCreateChunk);
      if (old != rejectCreateChunk) {
        XLOGF(WARNING, "target {} reject create chunk {} -> {}", target.path, old, rejectCreateChunk);
      }
    }
  }
  return Void{};
}

Result<Void> TargetMap::batchUpdateDiskState(const robin_hood::unordered_map<Path, std::pair<bool, bool>> &state) {
  for (auto &[targetId, target] : targets_) {
    auto it = state.find(target.path);
    if (it != state.end()) {
      auto [lowSpace, rejectCreateChunk] = it->second;
      target.lowSpace = lowSpace;
      auto old = std::exchange(target.rejectCreateChunk, rejectCreateChunk);
      if (old != rejectCreateChunk) {
        XLOGF(WARNING, "target {} reject create chunk {} -> {}", target.path, old, rejectCreateChunk);
      }
    }
  }
  return Void{};
}

Result<Void> TargetMap::completeVerification(TargetId targetId) {
  CHECK_RESULT(target, getMutableTarget(targetId));
  target->lastVerifyTimestamp = UtcTime::now();
  return Void{};
}

hf3fs::flat::LocalTargetState TargetMap::updateLocalState(hf3fs::flat::LocalTargetState localState,
                                                          hf3fs::flat::PublicTargetState publicState) {
  if (localState == hf3fs::flat::LocalTargetState::UPTODATE &&
      (publicState == hf3fs::flat::PublicTargetState::OFFLINE ||
       publicState == hf3fs::flat::PublicTargetState::LASTSRV ||
       publicState == hf3fs::flat::PublicTargetState::WAITING)) {
    return hf3fs::flat::LocalTargetState::OFFLINE;
  } else if (localState == hf3fs::flat::LocalTargetState::ONLINE &&
             publicState == hf3fs::flat::PublicTargetState::SERVING) {
    return hf3fs::flat::LocalTargetState::UPTODATE;
  }
  return localState;
}

Result<std::shared_ptr<const Target>> AtomicallyTargetMap::getByChainId(
    VersionedChainId vChainId,
    bool allowOutdatedChainVer /* = false */) const {
  auto map = snapshot();
  CHECK_RESULT(target, getByChainId(map, vChainId, allowOutdatedChainVer));
  return std::shared_ptr<const Target>(std::move(map), target);
}

Result<const Target *> AtomicallyTargetMap::getByChainId(const std::shared_ptr<const TargetMap> &map,
                                                         VersionedChainId vChainId,
                                                         bool allowOutdatedChainVer) const {
  bool localStale = false;
  auto result = map->getByChainId(vChainId, allowOutdatedChainVer, &localStale);
  if (UNLIKELY(localStale && onStaleRoutingInfo_)) {
    // The request's chain version exceeds the local target's version, meaning local
    // routing info is stale. Trigger an immediate refresh; the callback is responsible
    // for de-duplicating concurrent calls.
    onStaleRoutingInfo_();
  }
  return result;
}

Result<std::shared_ptr<const Target>> AtomicallyTargetMap::getByTargetId(TargetId targetId) const {
  auto map = snapshot();
  auto result = map->getTarget(targetId);
  RETURN_ON_ERROR(result);
  return std::shared_ptr<const Target>(std::move(map), *result);
}

CoTask<void> AtomicallyTargetMap::waitForChainVersionChange(VersionedChainId observed,
                                                            std::chrono::steady_clock::time_point deadline) {
  const auto parent = co_await folly::coro::co_current_cancellation_token;
  while (true) {
    folly::CancellationToken published;
    {
      std::lock_guard lock(publicationMutex_);
      // Subscribe before sampling the map so publication cannot be missed between the check and sleep.
      if (!publication_.canBeCancelled()) publication_ = folly::CancellationSource{};
      published = publication_.getToken();
    }
    const auto remaining = std::chrono::ceil<std::chrono::microseconds>(deadline - SteadyClock::now());
    if (remaining <= remaining.zero() || snapshot()->getChainVersion(observed.chainId) != observed.chainVer) co_return;
    co_await folly::coro::co_withCancellation(folly::CancellationToken::merge(parent, published),
                                              folly::coro::sleepReturnEarlyOnCancel(remaining));
    if (parent.isCancellationRequested()) co_yield folly::coro::co_cancelled;
  }
}

Result<Void> AtomicallyTargetMap::updateTargetMap(auto &&updateFunc, bool chainVersionsMayChange) {
  return updateTargetMapLocked(std::unique_lock(mutex_),
                               std::forward<decltype(updateFunc)>(updateFunc),
                               chainVersionsMayChange);
}

Result<Void> AtomicallyTargetMap::updateTargetMapLocked(std::unique_lock<std::mutex> lock,
                                                        auto &&updateFunc,
                                                        bool chainVersionsMayChange) {
  auto map = snapshot();
  while (true) {
    auto newMap = map->clone();
    RETURN_AND_LOG_ON_ERROR(updateFunc(newMap));
    if (targetMap_.compare_exchange_strong(map, std::move(newMap))) {
      break;
    }
  }
  updateCallback_(*snapshot());
  if (!chainVersionsMayChange) return Void{};
  lock.unlock();
  folly::CancellationSource published = folly::CancellationSource::invalid();
  {
    std::lock_guard publicationLock(publicationMutex_);
    published = std::move(publication_);
  }
  published.requestCancellation();
  return Void{};
};

Result<Void> AtomicallyTargetMap::addStorageTarget(std::shared_ptr<StorageTarget> storageTarget) {
  return updateTargetMap([&](std::shared_ptr<TargetMap> &newMap) { return newMap->addStorageTarget(storageTarget); },
                         true);
}

Result<Void> AtomicallyTargetMap::syncReceiveDone(VersionedChainId vChainId, const serde::CallContext *ctx) {
  return updateTargetMap([&](std::shared_ptr<TargetMap> &newMap) -> Result<Void> {
    if (ctx && ctx->isExpired()) return makeError(RPCCode::kRequestExpired, "syncDone expired before publication");
    return newMap->syncReceiveDone(vChainId);
  });
}

Result<Void> AtomicallyTargetMap::updateRouting(std::shared_ptr<hf3fs::client::RoutingInfo> r) {
  std::vector<TargetOfflineEvent> events;
  auto result = updateTargetMap(
      [&](std::shared_ptr<TargetMap> &newMap) {
        events.clear();
        return newMap->updateRouting(r, true, &events);
      },
      true);
  if (result) {
    reportTargetOffline(events);
  }
  return result;
}

Result<Void> AtomicallyTargetMap::updateChainRouting(const ChainRouting &routing) {
  auto lock = std::unique_lock(mutex_);
  // Concurrent requests carry the same routing. Only the first one installs it.
  auto current = snapshot();
  auto known = current->getChainVersion(routing.vChainId.chainId);
  if (known && *known >= routing.vChainId.chainVer) {
    return Void{};
  }
  auto recordGuard = updateChainRoutingRecorder.record();
  auto localIndex = current->checkChainRouting(routing);
  if (UNLIKELY(!localIndex)) {
    recordGuard.reportWithCode(localIndex.error().code());
    XLOGF(ERR, "cannot install peer chain routing: {}", localIndex.error());
    RETURN_ERROR(localIndex);
  }
  current.reset();
  auto result = updateTargetMapLocked(
      std::move(lock),
      [&](std::shared_ptr<TargetMap> &newMap) { return newMap->installChainRouting(routing, *localIndex); },
      true);
  if (result) {
    recordGuard.succ();
  } else {
    recordGuard.reportWithCode(result.error().code());
  }
  return result;
}

Result<Void> AtomicallyTargetMap::removeTarget(TargetId targetId) {
  return updateTargetMap([&](std::shared_ptr<TargetMap> &newMap) { return newMap->removeTarget(targetId); }, true);
}

Result<Void> AtomicallyTargetMap::offlineTarget(TargetId targetId, const serde::CallContext *ctx) {
  std::vector<TargetOfflineEvent> events;
  auto result = updateTargetMap([&](std::shared_ptr<TargetMap> &newMap) -> Result<Void> {
    if (ctx && ctx->isExpired()) return makeError(RPCCode::kRequestExpired, "offlineTarget expired before publication");
    events.clear();
    return newMap->offlineTarget(targetId, &events);
  });
  if (result) {
    reportTargetOffline(events);
  }
  return result;
}

Result<Void> AtomicallyTargetMap::offlineTargets(const Path &path) { return offlineTargets(path, "disk_error"); }

Result<Void> AtomicallyTargetMap::offlineTargets(const Path &path, std::string_view reason) {
  std::vector<TargetOfflineEvent> events;
  auto result = updateTargetMap([&](std::shared_ptr<TargetMap> &newMap) {
    events.clear();
    return newMap->offlineTargets(path, reason, &events);
  });
  if (result) {
    reportTargetOffline(events);
  }
  return result;
}

Result<Void> AtomicallyTargetMap::enableTarget(TargetId targetId, std::optional<ChainId> chainId) {
  return updateTargetMap([&](std::shared_ptr<TargetMap> &newMap) { return newMap->enableTarget(targetId, chainId); });
}

Result<Void> AtomicallyTargetMap::updateDiskState(const Path &path, bool lowSpace, bool rejectCreateChunk) {
  return updateTargetMap(
      [&](std::shared_ptr<TargetMap> &newMap) { return newMap->updateDiskState(path, lowSpace, rejectCreateChunk); });
}

Result<Void> AtomicallyTargetMap::batchUpdateDiskState(
    const robin_hood::unordered_map<Path, std::pair<bool, bool>> &state) {
  return updateTargetMap([&](std::shared_ptr<TargetMap> &newMap) { return newMap->batchUpdateDiskState(state); });
}

Result<Void> AtomicallyTargetMap::completeVerification(TargetId targetId) {
  return updateTargetMap([&](std::shared_ptr<TargetMap> &newMap) { return newMap->completeVerification(targetId); });
}

void AtomicallyTargetMap::updateTargetUsedSize() {
  auto lock = std::unique_lock(mutex_);
  updateCallback_(*snapshot());
}

void CheckWorker::reloadOfflineTargets() {
  auto snapshot = components_.targetMap.snapshot();
  for (auto &[targetId, target] : snapshot->getTargets()) {
    if (target.unrecoverableOffline()) {
      continue;
    }
    // An explicitly migrated target has already been disabled and may have left its old
    // chain while still marked SERVING. Reload applies the new chain after old requests drain.
    const bool movingToAnotherChain = target.moveToChainId && *target.moveToChainId != target.chainId;
    if (target.localState == flat::LocalTargetState::OFFLINE &&
        (target.publicState == flat::PublicTargetState::OFFLINE ||
         target.publicState == flat::PublicTargetState::LASTSRV || movingToAnotherChain)) {
      if (!target.storageTarget && target.weakStorageTarget.expired()) {
        auto result = components_.storageTargets.loadTarget(target.path);
        if (UNLIKELY(!result)) {
          XLOGF(ERR, "CheckWorker@{} reload target {} failed", fmt::ptr(this), target.path);
        } else {
          XLOGF(INFO, "CheckWorker@{} reload target {} succ", fmt::ptr(this), target.path);
          components_.refreshRoutingInfo();
        }
      } else {
        XLOGF(WARNING, "CheckWorker@{} offline target {} is still being used", fmt::ptr(this), target.path);
      }
    }
  }
}

CoTryTask<CreateTargetRsp> StorageOperator::createTarget(const CreateTargetReq &req) {
  auto createResult = components_.storageTargets.create(req);
  if (UNLIKELY(!createResult)) {
    XLOGF(ERR, "create target {} failed {}", req, createResult.error());
    co_return makeError(std::move(createResult.error()));
  }
  co_return CreateTargetRsp{};
}

CoTryTask<OfflineTargetRsp> StorageOperator::offlineTarget(const OfflineTargetReq &req, const serde::CallContext *ctx) {
  auto targetResult = req.vChainId.chainId != ChainId{} ? components_.targetMap.getByChainId(req.vChainId)
                                                        : components_.targetMap.getByTargetId(req.targetId);
  if (UNLIKELY(!targetResult)) {
    auto msg = fmt::format("offline target failed: {}, {}", req, targetResult.error());
    XLOG(ERR, msg);
    co_return makeError(std::move(targetResult.error()));
  }
  auto &target = **targetResult;

  if (target.isHead && target.isTail && !req.force) {
    auto msg = fmt::format("offline failed: target is the last online target! {}", target);
    XLOG(ERR, msg);
    co_return makeError(StorageCode::kTargetStateInvalid, std::move(msg));
  }

  CO_RETURN_AND_LOG_ON_ERROR(components_.targetMap.offlineTarget(target.targetId, ctx));

  XLOGF(WARN, "offline target succ: {}, target: {}", req, target);
  co_return OfflineTargetRsp{};
}

CoTryTask<RemoveTargetRsp> StorageOperator::removeTarget(const RemoveTargetReq &req) {
  // 1. get storage target.
  auto targetResult = components_.targetMap.getByTargetId(req.targetId);
  if (UNLIKELY(!targetResult)) {
    auto msg = fmt::format("remove target failed: {}, {}", req, targetResult.error());
    XLOG(ERR, msg);
    co_return makeError(std::move(targetResult.error()));
  }
  auto &target = **targetResult;

  // 2. check status.
  if (!target.unrecoverableOffline()) {
    auto msg = fmt::format("remove failed: target is not offline! {}", target);
    XLOG(ERR, msg);
    co_return makeError(StorageCode::kTargetStateInvalid, std::move(msg));
  }

  if (target.vChainId != VersionedChainId{} && !req.force) {
    auto msg = fmt::format("remove failed: target is still in a chain! {}", target);
    XLOG(ERR, msg);
    co_return makeError(StorageCode::kTargetStateInvalid, std::move(msg));
  }

  if (!target.weakStorageTarget.expired()) {
    auto msg = fmt::format("remove failed: target is still in use! {}", target);
    XLOG(ERR, msg);
    co_return makeError(StorageCode::kTargetStateInvalid, std::move(msg));
  }

  // 3. do remove.
  CO_RETURN_AND_LOG_ON_ERROR(components_.storageTargets.removeTarget(target));
  CO_RETURN_AND_LOG_ON_ERROR(components_.targetMap.removeTarget(req.targetId));

  XLOGF(WARN, "remove target succ: {}, target: {}", req, target);
  co_return RemoveTargetRsp{};
}

CoTryTask<QueryTargetsRsp> StorageOperator::queryTargets(const QueryTargetsReq &req) {
  auto snapshot = components_.targetMap.snapshot();
  std::vector<Target> targets;
  targets.reserve(snapshot->getTargets().size());
  for (auto &[targetId, target] : snapshot->getTargets()) {
    targets.push_back(target);
    targets.back().storageTarget = nullptr;
    targets.back().weakStorageTarget.reset();
  }
  QueryTargetsRsp rsp{.targets = std::move(targets)};
  co_return rsp;
}

CoTryTask<EnableTargetRsp> StorageOperator::enableTarget(const EnableTargetReq &req) {
  auto targetResult = components_.targetMap.getByTargetId(req.targetId);
  if (UNLIKELY(!targetResult)) {
    auto msg = fmt::format("enable target failed: {}, {}", req, targetResult.error());
    XLOG(ERR, msg);
    co_return makeError(std::move(targetResult.error()));
  }

  CO_RETURN_AND_LOG_ON_ERROR(components_.targetMap.enableTarget(req.targetId, req.moveToChainId));

  for (auto i = 0ul; i < 1000; ++i) {
    auto targetResult = components_.targetMap.getByTargetId(req.targetId);
    CO_RETURN_ON_ERROR(targetResult);
    auto &target = *targetResult;

    if ((target->localState == flat::LocalTargetState::ONLINE ||
         target->localState == flat::LocalTargetState::UPTODATE) &&
        (target->publicState == flat::PublicTargetState::SERVING ||
         target->publicState == flat::PublicTargetState::WAITING ||
         target->publicState == flat::PublicTargetState::SYNCING ||
         !config_.wait_for_public_state_in_enable_target()) &&
        target->disabledPersistTimestamp == target->disabledTimestamp) {
      if (req.moveToChainId) {
        if (target->chainId == req.moveToChainId) {
          XLOGF(INFO, "enable target {} finished", *target);
          co_return EnableTargetRsp{};
        } else {
          co_return makeError(StorageCode::kTargetStateInvalid,
                              fmt::format("target {} invalid moveToChain {}", *target, req.moveToChainId));
        }
      } else {
        XLOGF(INFO, "enable target {} finished", *target);
        co_return EnableTargetRsp{};
      }
    }

    co_await folly::coro::sleep(100_ms);
  }

  co_return makeError(RPCCode::kTimeout, fmt::format("enable target {} timeout", req));
}

}  // namespace hf3fs::storage
