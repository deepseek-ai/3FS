#include "EcWorkerData.h"

#include "fbs/mgmtd/MgmtdTypes.h"

namespace hf3fs::ec_worker::server {

void EcWorkerChainData::clear() {
  state = ChainResyncState::NORMAL;
  reconstructRemainChains.clear();
}

void EcWorkerChainState::clear() {
  mutableData.clear();
  sharedData.store(std::make_shared<const EcWorkerChainData>(mutableData), std::memory_order_release);
}

std::shared_ptr<EcWorkerChainState> EcWorkerState::getChain(flat::ChainId chainId) const {
  auto it = chainStates.find(chainId);
  if (it != chainStates.end()) {
    return it->second;
  } else {
    return std::make_shared<EcWorkerChainState>();
  }
}

void EcWorkerState::ensureChainExist(flat::ChainId chainId) {
  auto it = chainStates.find(chainId);
  if (it == chainStates.end()) {
    chainStates.insert(chainId, std::make_shared<EcWorkerChainState>());
  }
}

void EcWorkerState::clearChain(flat::ChainId chainId) { chainStates.erase(chainId); }

EcWorkerChainState::EcWorkerChainState()
    : sharedData(std::make_shared<const EcWorkerChainData>()) {}

}  // namespace hf3fs::ec_worker::server