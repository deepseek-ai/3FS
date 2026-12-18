#include "SyncingDiskTracker.h"

namespace hf3fs::gc_worker::server {
namespace {
constexpr uint32_t kDiskKeyShift = 32;
}  // namespace

void SyncingDiskTracker::refresh(const std::shared_ptr<::hf3fs::client::MgmtdClient> &mgmtdClient) {
  if (!mgmtdClient) return;
  auto ri = mgmtdClient->getRoutingInfo()->raw();
  if (!ri) return;

  uint64_t currentVersion = ri->routingInfoVersion.toUnderType();
  if (currentVersion == lastRoutingVersion_.load(std::memory_order_acquire)) {
    return;
  }

  auto newSet = std::make_shared<SyncingDiskSet>();
  for (const auto &[cid, chainInfo] : ri->chains) {
    bool hasSyncing = false;
    for (const auto &cti : chainInfo.targets) {
      if (cti.publicState == flat::PublicTargetState::SYNCING) {
        hasSyncing = true;
        break;
      }
    }
    if (!hasSyncing) continue;
    for (const auto &cti : chainInfo.targets) {
      const auto *ti = ri->getTarget(cti.targetId);
      if (ti && ti->nodeId && ti->diskIndex) {
        newSet->insert((static_cast<uint64_t>(ti->nodeId->toUnderType()) << kDiskKeyShift) | *ti->diskIndex);
      }
    }
  }

  syncingDiskSet_.store(std::move(newSet));
  lastRoutingVersion_.store(currentVersion, std::memory_order_release);
}

}  // namespace hf3fs::gc_worker::server
