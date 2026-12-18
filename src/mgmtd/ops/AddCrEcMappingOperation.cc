#include "AddCrEcMappingOperation.h"

#include "fbs/mgmtd/NodeConversion.h"
#include "mgmtd/service/helpers.h"

namespace hf3fs::mgmtd {
CoTryTask<AddCrEcMappingRsp> AddCrEcMappingOperation::handle(MgmtdState &state) {
  CO_RETURN_ON_ERROR(state.validateClusterId(*this, req.clusterId));
  CO_RETURN_ON_ERROR(co_await state.validateAdmin(*this, req.user));

  auto mappingInfo = req.crEcMapping;
  auto handler = [&]() -> CoTryTask<AddCrEcMappingRsp> {
    auto writerLock = co_await state.coScopedLock<"AddCrEcMapping">();
    {
      auto dataPtr = state.loadData();
      const auto &ri = dataPtr->routingInfo;
      if (ri.crEcMappings.contains(mappingInfo.crEcMappingId)) {
        CO_RETURN_AND_LOG_OP_ERR(*this, StatusCode::kInvalidArg, "Mapping id existed");
      }
      for (const auto &[_, existedMapping] : ri.crEcMappings) {
        if (mappingInfo.crChainTableId == existedMapping.crChainTableId ||
            mappingInfo.crChainTableId == existedMapping.ecChainTableId ||
            mappingInfo.ecChainTableId == existedMapping.crChainTableId ||
            mappingInfo.ecChainTableId == existedMapping.ecChainTableId) {
          CO_RETURN_AND_LOG_OP_ERR(*this,
                                   MgmtdCode::kInvalidChainTable,
                                   "CR/EC chain table already existed in cr ec mappings");
        }
      }
      auto crit = ri.chainTables.find(mappingInfo.crChainTableId);
      if (crit == ri.chainTables.end()) {
        CO_RETURN_AND_LOG_OP_ERR(*this,
                                 MgmtdCode::kInvalidChainTable,
                                 "cr chain table: {}",
                                 mappingInfo.crChainTableId.toUnderType());
      }
      auto crvit = crit->second.find(mappingInfo.crChainTableVersion);
      if (crvit == crit->second.end()) {
        CO_RETURN_AND_LOG_OP_ERR(*this,
                                 MgmtdCode::kInvalidChainTableVersion,
                                 "cr chain table: {}, version: {}",
                                 mappingInfo.crChainTableId.toUnderType(),
                                 mappingInfo.crChainTableVersion.toUnderType());
      }
      auto ecit = ri.chainTables.find(mappingInfo.ecChainTableId);
      if (ecit == ri.chainTables.end()) {
        CO_RETURN_AND_LOG_OP_ERR(*this,
                                 MgmtdCode::kInvalidChainTable,
                                 "ec chain table: {}",
                                 mappingInfo.ecChainTableId.toUnderType());
      }
      auto ecvit = ecit->second.find(mappingInfo.ecChainTableVersion);
      if (ecvit == ecit->second.end()) {
        CO_RETURN_AND_LOG_OP_ERR(*this,
                                 MgmtdCode::kInvalidChainTableVersion,
                                 "ec chain table: {}, version: {}",
                                 mappingInfo.ecChainTableId.toUnderType(),
                                 mappingInfo.ecChainTableVersion.toUnderType());
      }
      for (const auto &chain : ecvit->second.chains) {
        const auto &ci = ri.getChain(chain);
        if (ci.targets.size() != 1) {
          CO_RETURN_AND_LOG_OP_ERR(*this,
                                   MgmtdCode::kInvalidChainTableVersion,
                                   "ec chain {} on table {} has {} targets",
                                   ci.chainId,
                                   mappingInfo.crChainTableId,
                                   ci.targets.size());
        }
      }
      auto crSize = crvit->second.chains.size();
      auto ecSize = ecvit->second.chains.size();
      if (crSize == 0 || ecSize == 0) {
        CO_RETURN_AND_LOG_OP_ERR(*this, StatusCode::kInvalidArg, "group size is 0");
      }
      auto ecGroupSize = mappingInfo.getEcGroupSize();
      if (crSize % mappingInfo.crGroupSize != 0 || ecSize % ecGroupSize != 0 ||
          crSize / mappingInfo.crGroupSize != ecSize / ecGroupSize) {
        CO_RETURN_AND_LOG_OP_ERR(*this,
                                 MgmtdCode::kInvalidChainTable,
                                 "cr {} ({}/{}) / ec {} ({}/{}) chain table group not equal",
                                 mappingInfo.crChainTableId.toUnderType(),
                                 crSize,
                                 mappingInfo.crGroupSize,
                                 mappingInfo.ecChainTableId.toUnderType(),
                                 ecSize,
                                 ecGroupSize);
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

      for (auto chainId : crvit->second.chains) {
        if (alreadyMappedChains.contains(chainId)) {
          CO_RETURN_AND_LOG_OP_ERR(*this,
                                   MgmtdCode::kInvalidChainTable,
                                   "Cr chain {} already in other mappings",
                                   chainId.toUnderType());
        }
      }

      for (auto chainId : ecvit->second.chains) {
        if (alreadyMappedChains.contains(chainId)) {
          CO_RETURN_AND_LOG_OP_ERR(*this,
                                   MgmtdCode::kInvalidChainTable,
                                   "Ec chain {} already in other mappings",
                                   chainId.toUnderType());
        }
      }
    }

    auto persistRes =
        co_await logAndUpdateStoredRoutingInfo(state, *this, [&](kv::IReadWriteTransaction &txn) -> CoTryTask<void> {
          co_return co_await state.store_.storeCrEcMappingInfo(txn, mappingInfo);
        });
    CO_RETURN_ON_ERROR(persistRes);

    co_await updateMemoryRoutingInfo(state, *this, [&](RoutingInfo &ri) {
      ri.crEcMappings[mappingInfo.crEcMappingId] = mappingInfo;
    });

    co_return AddCrEcMappingRsp::create();
  };
  co_return co_await doAsPrimary(state, std::move(handler));
}

}  // namespace hf3fs::mgmtd
