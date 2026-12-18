#pragma once

#include <cstddef>
#include <cstdint>
#include <fmt/core.h>
#include <folly/Random.h>
#include <folly/Synchronized.h>
#include <folly/logging/xlog.h>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "client/mgmtd/ICommonMgmtdClient.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "common/utils/Shuffle.h"
#include "fbs/meta/Schema.h"
#include "fbs/mgmtd/MgmtdTypes.h"
namespace hf3fs::meta::server {

using ICommonMgmtdClient = hf3fs::client::ICommonMgmtdClient;
using RoutingInfo = hf3fs::client::RoutingInfo;

class IChainAllocator {
 public:
  IChainAllocator(std::shared_ptr<ICommonMgmtdClient> mgmtdClient)
      : mgmtdClient_(mgmtdClient) {}
  virtual ~IChainAllocator() = default;

  virtual CoTryTask<void> checkLayoutValid(const Layout &layout) {
    CO_RETURN_ON_ERROR(layout.valid(true));

    if (!layout.empty()) {
      auto routing = getRoutingInfo();

      const auto &chains = layout.getChainIndexList();
      for (auto index : chains) {
        auto ref = flat::ChainRef{layout.tableId, layout.tableVersion, index};
        if (auto chain = routing->getChain(ref); !chain) {
          XLOGF(ERR, "Layout contains a not found ChainRef {}", ref);
          co_return makeError(MetaCode::kInvalidFileLayout, fmt::format("{} not found", ref));
        } else if (chain->targets.empty()) {
          XLOGF(ERR, "Chain {} has no target", chain->chainId);
          co_return makeError(MetaCode::kInvalidFileLayout, fmt::format("Chain {} has no target", chain->chainId));
        }
      }
    }
    co_return Void{};
  }

  virtual CoTryTask<void> allocateChainsForLayout(Layout &layout) = 0;

 protected:
  std::shared_ptr<RoutingInfo> getRoutingInfo() { return mgmtdClient_->getRoutingInfo(); }

  std::shared_ptr<ICommonMgmtdClient> mgmtdClient_;
};

class RoundRobinChainAllocator : public IChainAllocator {
 public:
  RoundRobinChainAllocator(std::shared_ptr<ICommonMgmtdClient> mgmtdClient)
      : IChainAllocator(std::move(mgmtdClient)) {}

  CoTryTask<void> allocateChainsForLayout(Layout &layout) final {
    co_return co_await allocateChainsForLayout(layout, [&](size_t chainCnt) {
      auto tableId = layout.tableId;
      auto stripeSize = layout.stripeSize;
      auto key = RoundRobinKey(tableId, stripeSize);
      auto guard = roundRobin_.lock();
      auto iter = guard->find(key);
      if (iter == guard->end()) {
        // start with random value
        auto initial = folly::Random::rand32(chainCnt) / stripeSize * stripeSize;
        iter = guard->insert({key, initial}).first;
      }
      auto res = (iter->second % chainCnt) + 1;
      iter->second = (iter->second + stripeSize) % chainCnt;
      return res;
    });
  }

  CoTryTask<void> allocateChainsForLayout(Layout &layout, auto &&roundRobin) {
    CO_RETURN_ON_ERROR(co_await checkLayoutValid(layout));
    if (!layout.empty()) {
      co_return Void{};
    }

    auto tableId = layout.tableId;
    auto tableVersion = layout.tableVersion;

    auto routing = getRoutingInfo();
    const auto *table = routing->raw()->getChainTable(tableId, tableVersion);
    if (!table) {
      XLOGF(ERR, "Failed to find ChainTable with {} and {}", tableId, tableVersion);
      co_return makeError(MetaCode::kInvalidFileLayout,
                          fmt::format("ChainTable with {} and {} not found", tableId, tableVersion));
    } else if (!table->chainTableVersion) {
      XLOGF(ERR, "Invalid table {} version {}", tableId, tableVersion);
      co_return makeError(MetaCode::kInvalidFileLayout,
                          fmt::format("Invalid chain table {} version {}", tableId, tableVersion));
    }
    auto chainCnt = table->chains.size();
    if (chainCnt < layout.stripeSize || chainCnt == 0) {
      XLOGF(ERR,
            "Failed to allocate for layout {}, chain table {} have only {} chains.",
            layout,
            tableId.toUnderType(),
            chainCnt);
      co_return makeError(
          MetaCode::kInvalidFileLayout,
          fmt::format("try to allocate {} chains from {}, found {}", layout.stripeSize, tableId, chainCnt));
    }
    auto chainBegin = roundRobin(chainCnt);
    // pick a shuffle seed
    auto seed = find_safe_seed(layout.stripeSize);
    if (!seed) {
      co_return makeError(MetaCode::kBusy, "Failed to find safe shuffle seed");
    }
    layout.tableVersion = table->chainTableVersion;
    layout.chains = Layout::ChainRange(chainBegin, Layout::ChainRange::STD_SHUFFLE_MT19937, *seed);
    if (auto valid = layout.valid(false); valid.hasError()) {
      XLOGF(DFATAL, "Layout is not valid after alloc {}, error {}", layout, valid.error());
      CO_RETURN_ERROR(valid);
    }

    co_return Void{};
  }

 private:
  using RoundRobinKey = std::pair<flat::ChainTableId, size_t>;
  folly::Synchronized<std::map<RoundRobinKey, uint32_t>, std::mutex> roundRobin_;
};

}  // namespace hf3fs::meta::server
