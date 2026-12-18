#include "SetChainTableOperation.h"

#include "mgmtd/service/helpers.h"

namespace hf3fs::mgmtd {
namespace {
Result<Void> checkChains(core::ServiceOperation &ctx,
                         const RoutingInfo &ri,
                         const std::vector<flat::ChainId> &chains,
                         flat::ChainTableId chainTableId) {
  if (chains.empty()) {
    RETURN_AND_LOG_OP_ERR(ctx, MgmtdCode::kInvalidChainTable, "Empty chains");
  }

  bool checkTargetNum = true;
  for (const auto &[_, mapping] : ri.crEcMappings) {
    if (mapping.ecChainTableId == chainTableId) {
      checkTargetNum = false;
      break;
    }
  }

  size_t expectedTargets = 0;
  for (auto cid : chains) {
    auto *p = ri.chains().find(cid);
    if (!p) {
      RETURN_AND_LOG_OP_ERR(ctx, MgmtdCode::kChainNotFound, "{} not found", cid);
    }
    const auto &ci = *p;
    if (expectedTargets == 0) {
      expectedTargets = ci.targets.size();
    } else if (checkTargetNum && ci.targets.size() != expectedTargets) {
      RETURN_AND_LOG_OP_ERR(
          ctx,
          MgmtdCode::kInvalidChainTable,
          "Target count mismatch with first chain. chain id: {}. targets: {}. targets of first chain: {}.",
          cid.toUnderType(),
          ci.targets.size(),
          expectedTargets);
    }
  }
  return Void{};
}
}  // namespace

CoTryTask<SetChainTableRsp> SetChainTableOperation::handle(MgmtdState &state) {
  CO_RETURN_ON_ERROR(state.validateClusterId(*this, req.clusterId));
  CO_RETURN_ON_ERROR(co_await state.validateAdmin(*this, req.user));

  auto tableId = req.chainTableId;
  auto tableVersion = flat::ChainTableVersion(1);
  auto newChainTable = flat::ChainTable::create(tableId, tableVersion, std::move(req.chains), std::move(req.desc));

  auto handler = [&]() -> CoTryTask<SetChainTableRsp> {
    auto writerLock = co_await state.coScopedLock<"SetChainTable">();

    {
      auto dataPtr = state.loadData();

      CO_RETURN_ON_ERROR(checkChains(*this, dataPtr->routingInfo, newChainTable.chains, tableId));

      auto ctit = dataPtr->routingInfo.chainTables.find(tableId);
      if (ctit != dataPtr->routingInfo.chainTables.end()) {
        const auto &m = ctit->second;
        XLOGF_IF(FATAL, m.empty(), "{} has no versions", tableId);
        const auto &current = m.rbegin()->second;
        if (newChainTable.desc.empty()) {
          newChainTable.desc = current.desc;
        }
        if (newChainTable.chains != current.chains || newChainTable.desc != current.desc) {
          newChainTable.chainTableVersion = nextVersion(current.chainTableVersion);
        } else {
          // same as the latest version, do not add new version
          co_return SetChainTableRsp::create(current.chainTableVersion);
        }
      }
    }

    auto commitRes =
        co_await logAndUpdateStoredRoutingInfo(state, *this, [&](kv::IReadWriteTransaction &txn) -> CoTryTask<void> {
          co_return co_await state.store_.storeChainTable(txn,
                                                          newChainTable,
                                                          state.config_.compress_chain_table(),
                                                          state.config_.compress_chain_table_min_size());
        });
    CO_RETURN_ON_ERROR(commitRes);

    co_await updateMemoryRoutingInfo(state, *this, [&](RoutingInfo &ri) {
      XLOG_OP_INFO(*this,
                   "set ChainTable {} succeeded. new version: {}. new count: {}. desc: {}",
                   tableId.toUnderType(),
                   newChainTable.chainTableVersion.toUnderType(),
                   newChainTable.chains.size(),
                   newChainTable.desc);

      ri.chainTables[tableId][newChainTable.chainTableVersion] = newChainTable;
    });
    co_return SetChainTableRsp::create(newChainTable.chainTableVersion);
  };
  co_return co_await doAsPrimary(state, std::move(handler));
}
}  // namespace hf3fs::mgmtd
