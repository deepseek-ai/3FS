#pragma once

#include "EcWorkerOperation.h"
#include "common/utils/CoroSynchronized.h"
#include "common/utils/RobinHoodUtils.h"
#include "common/utils/UtcTime.h"
#include "common/utils/Uuid.h"
#include "fbs/ec_worker/SerdeService.h"
#include "fbs/mgmtd/MgmtdTypes.h"

namespace hf3fs::ec_worker::server {

enum class ChainResyncState {
  NORMAL = 0,
  NEED_RESYNC = 1,
  TARGET_CREATED = 2,
  RECONSTRUCTED = 3,
};

DEFINE_SERDE_HELPER_STRUCT(ResyncChainStatus) {
  SERDE_STRUCT_FIELD(state, ChainResyncState::NORMAL);
  SERDE_STRUCT_FIELD(reconstructRemainChains, std::vector<flat::ChainId>{});
  SERDE_STRUCT_FIELD(backupTargetId, flat::TargetId{});
  SERDE_STRUCT_FIELD(backupChainId, flat::ChainId{});
  SERDE_STRUCT_FIELD(lastServeTime, UtcTime{});
  SERDE_STRUCT_FIELD(ecChainVersion, flat::ChainVersion{});
  // where the backup target was placed, recorded so reservation accounting does not depend on
  // the backup target being visible in a routing info snapshot. 0 = written by an old version.
  SERDE_STRUCT_FIELD(backupNodeId, flat::NodeId{});
  SERDE_STRUCT_FIELD(backupDiskIndex, uint32_t{0});
};

struct EcWorkerChainData {
  void clear();

  ChainResyncState state{ChainResyncState::NORMAL};
  std::vector<flat::ChainId> reconstructRemainChains;
  flat::TargetId backupTargetId;
  flat::ChainId backupChainId;
  flat::NodeId backupNodeId;
  uint32_t backupDiskIndex = 0;
  UtcTime lastServeTime;
  flat::ChainVersion ecChainVersion;
};

struct EcWorkerChainState {
  EcWorkerChainState();
  void clear();

  EcWorkerChainData mutableData;
  folly::atomic_shared_ptr<const EcWorkerChainData> sharedData;
};

struct EcWorkerState {
  folly::ConcurrentHashMap<flat::ChainId, std::shared_ptr<EcWorkerChainState>> chainStates;

  std::shared_ptr<EcWorkerChainState> getChain(flat::ChainId chainId) const;
  void ensureChainExist(flat::ChainId chainId);
  void clearChain(flat::ChainId chainId);
};

}  // namespace hf3fs::ec_worker::server