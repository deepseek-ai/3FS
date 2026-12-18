#include "UpdateCrEcMappingOperation.h"

#include "fbs/mgmtd/CrEcMappingInfo.h"
#include "fbs/mgmtd/NodeConversion.h"
#include "mgmtd/service/helpers.h"

namespace hf3fs::mgmtd {
CoTryTask<UpdateCrEcMappingRsp> UpdateCrEcMappingOperation::handle(MgmtdState &state) {
  CO_RETURN_ON_ERROR(state.validateClusterId(*this, req.clusterId));
  CO_RETURN_ON_ERROR(co_await state.validateAdmin(*this, req.user));

  auto handler = [&]() -> CoTryTask<UpdateCrEcMappingRsp> {
    auto writerLock = co_await state.coScopedLock<"UpdateCrEcMapping">();
    flat::CrEcMappingInfo newMappingInfo;
    {
      auto dataPtr = state.loadData();
      const auto &ri = dataPtr->routingInfo;
      if (!ri.crEcMappings.contains(req.mappingId)) {
        CO_RETURN_AND_LOG_OP_ERR(*this, StatusCode::kInvalidArg, "Mapping id not exist");
      }
      const auto &mappingInfo = ri.crEcMappings.at(req.mappingId);

      auto crit = ri.chainTables.find(mappingInfo.crChainTableId);
      if (crit == ri.chainTables.end()) {
        CO_RETURN_AND_LOG_OP_ERR(*this,
                                 MgmtdCode::kInvalidChainTable,
                                 "cr chain table: {}",
                                 mappingInfo.crChainTableId.toUnderType());
      }
      auto oldCrvit = crit->second.find(mappingInfo.crChainTableVersion);
      if (oldCrvit == crit->second.end()) {
        CO_RETURN_AND_LOG_OP_ERR(*this,
                                 MgmtdCode::kInvalidChainTableVersion,
                                 "cr chain table: {}, version: {}",
                                 mappingInfo.crChainTableId.toUnderType(),
                                 mappingInfo.crChainTableVersion.toUnderType());
      }
      auto newCrvit = crit->second.find(req.crChainTableVersion);
      if (newCrvit == crit->second.end()) {
        CO_RETURN_AND_LOG_OP_ERR(*this,
                                 MgmtdCode::kInvalidChainTableVersion,
                                 "cr chain table: {}, version: {}",
                                 mappingInfo.crChainTableId.toUnderType(),
                                 req.crChainTableVersion.toUnderType());
      }

      auto ecit = ri.chainTables.find(mappingInfo.ecChainTableId);
      if (ecit == ri.chainTables.end()) {
        CO_RETURN_AND_LOG_OP_ERR(*this,
                                 MgmtdCode::kInvalidChainTable,
                                 "ec chain table: {}",
                                 mappingInfo.ecChainTableId.toUnderType());
      }
      auto oldEcvit = ecit->second.find(mappingInfo.ecChainTableVersion);
      if (oldEcvit == ecit->second.end()) {
        CO_RETURN_AND_LOG_OP_ERR(*this,
                                 MgmtdCode::kInvalidChainTableVersion,
                                 "ec chain table: {}, version: {}",
                                 mappingInfo.ecChainTableId.toUnderType(),
                                 mappingInfo.ecChainTableVersion.toUnderType());
      }
      auto newEcvit = ecit->second.find(req.ecChainTableVersion);
      if (newEcvit == ecit->second.end()) {
        CO_RETURN_AND_LOG_OP_ERR(*this,
                                 MgmtdCode::kInvalidChainTableVersion,
                                 "ec chain table: {}, version: {}",
                                 mappingInfo.ecChainTableId.toUnderType(),
                                 req.ecChainTableVersion.toUnderType());
      }

      auto newCrSize = newCrvit->second.chains.size(), oldCrSize = oldCrvit->second.chains.size();
      auto newEcSize = newEcvit->second.chains.size(), oldEcSize = oldEcvit->second.chains.size();
      auto ecGroupSize = mappingInfo.getEcGroupSize();
      if (newCrSize % mappingInfo.crGroupSize != 0 || newEcSize % ecGroupSize != 0 ||
          newCrSize / mappingInfo.crGroupSize != newEcSize / ecGroupSize) {
        CO_RETURN_AND_LOG_OP_ERR(*this,
                                 MgmtdCode::kInvalidChainTable,
                                 "cr {} ({}/{}) / ec {} ({}/{}) chain table group not equal",
                                 mappingInfo.crChainTableId.toUnderType(),
                                 newCrSize,
                                 mappingInfo.crGroupSize,
                                 mappingInfo.ecChainTableId.toUnderType(),
                                 newEcSize,
                                 ecGroupSize);
      }

      if (newCrSize <= oldCrSize) {
        CO_RETURN_AND_LOG_OP_ERR(*this,
                                 MgmtdCode::kInvalidChainTable,
                                 "CR chain table is not expanding {} -> {}",
                                 newCrSize,
                                 oldCrSize);
      }
      if (newEcSize <= oldEcSize) {
        CO_RETURN_AND_LOG_OP_ERR(*this,
                                 MgmtdCode::kInvalidChainTable,
                                 "EC chain table is not expanding {} -> {}",
                                 newEcSize,
                                 oldEcSize);
      }

      for (size_t i = 0; i < oldCrSize; i++) {
        if (newCrvit->second.chains[i] != oldCrvit->second.chains[i]) {
          CO_RETURN_AND_LOG_OP_ERR(*this,
                                   MgmtdCode::kInvalidChainTable,
                                   "CR chain table not match (id: {}) chain {} != {}",
                                   i,
                                   oldCrvit->second.chains[i],
                                   newCrvit->second.chains[i]);
        }
      }

      for (size_t i = 0; i < oldEcSize; i++) {
        if (newEcvit->second.chains[i] != oldEcvit->second.chains[i]) {
          CO_RETURN_AND_LOG_OP_ERR(*this,
                                   MgmtdCode::kInvalidChainTable,
                                   "EC chain table not match (id: {}) chain {} != {}",
                                   i,
                                   oldEcvit->second.chains[i],
                                   newEcvit->second.chains[i]);
        }
      }

      robin_hood::unordered_set<flat::ChainId> alreadyMappedChains;
      for (const auto &[_, existedMapping] : ri.crEcMappings) {
        auto existedCrit = ri.chainTables.find(existedMapping.crChainTableId);
        auto existedCrvit = existedCrit->second.find(existedMapping.crChainTableVersion);
        for (auto chainId : existedCrvit->second.chains) {
          alreadyMappedChains.insert(chainId);
        }

        auto existedEcit = ri.chainTables.find(existedMapping.ecChainTableId);
        auto existedEcvit = existedEcit->second.find(existedMapping.ecChainTableVersion);
        for (auto chainId : existedEcvit->second.chains) {
          alreadyMappedChains.insert(chainId);
        }
      }

      for (size_t i = oldCrSize; i < newCrvit->second.chains.size(); i++) {
        auto chainId = newCrvit->second.chains[i];
        if (alreadyMappedChains.contains(chainId)) {
          CO_RETURN_AND_LOG_OP_ERR(*this,
                                   MgmtdCode::kInvalidChainTable,
                                   "Cr chain {} already in other mappings",
                                   chainId.toUnderType());
        }
      }

      for (size_t i = oldEcSize; i < newEcvit->second.chains.size(); i++) {
        auto chainId = newEcvit->second.chains[i];
        if (alreadyMappedChains.contains(chainId)) {
          CO_RETURN_AND_LOG_OP_ERR(*this,
                                   MgmtdCode::kInvalidChainTable,
                                   "Ec chain {} already in other mappings",
                                   chainId.toUnderType());
        }
      }

      newMappingInfo = mappingInfo;
      newMappingInfo.crChainTableVersion = req.crChainTableVersion;
      newMappingInfo.ecChainTableVersion = req.ecChainTableVersion;
    }

    auto persistRes =
        co_await logAndUpdateStoredRoutingInfo(state, *this, [&](kv::IReadWriteTransaction &txn) -> CoTryTask<void> {
          co_return co_await state.store_.storeCrEcMappingInfo(txn, newMappingInfo);
        });
    CO_RETURN_ON_ERROR(persistRes);

    co_await updateMemoryRoutingInfo(state, *this, [&](RoutingInfo &ri) {
      ri.crEcMappings[req.mappingId] = newMappingInfo;
    });

    co_return UpdateCrEcMappingRsp::create();
  };
  co_return co_await doAsPrimary(state, std::move(handler));
}
}  // namespace hf3fs::mgmtd