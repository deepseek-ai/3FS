#pragma once

#include <folly/Conv.h>
#include <limits>
#include <optional>

#include "client/cli/common/Utils.h"
#include "common/utils/ArgParse.h"
#include "fbs/meta/Schema.h"
#include "fbs/mgmtd/ChainRef.h"

namespace hf3fs::client::cli {

inline void addLayoutArguments(argparse::ArgumentParser &parser) {
  parser.add_argument("--chain-table-id").scan<'u', uint32_t>();
  parser.add_argument("--chain-table-ver").scan<'u', uint32_t>();
  parser.add_argument("--chain-list").help("Chain IDs separated by ',', eg: 1,2,3,4,5, can use with chain-table");
  parser.add_argument("--chunk-size");
  parser.add_argument("--stripe-size").scan<'u', uint32_t>();
  parser.add_argument("--stripe-quota-chunks")
      .scan<'u', uint32_t>()
      .help("Q: initial chunks per chain (1..254); (0,0) inherits defaults, (255,255) forces legacy layout");
  parser.add_argument("--stripe-growth-factor")
      .scan<'u', uint32_t>()
      .help("G: cumulative chain-width multiplier (2..254); specify together with Q");
  parser.add_argument("--force-disable-progressive-stripe")
      .default_value(false)
      .implicit_value(true)
      .help("Use legacy layout regardless of the filesystem default; equivalent to Q=G=255");
}

inline std::optional<meta::Layout> parseLayout(const argparse::ArgumentParser &parser,
                                               std::optional<meta::Layout> base = {}) {
  auto chainTableId = parser.present<uint32_t>("--chain-table-id");
  auto chainTableVersion = parser.present<uint32_t>("--chain-table-ver");
  auto chainList = parser.present<std::string>("--chain-list");
  std::optional<uint32_t> chunkSize;
  if (auto l = parser.present<std::string>("--chunk-size")) {
    auto size = Size::from(*l);
    ENSURE_USAGE(size.hasValue() && size->toInt() > 0 && size->toInt() <= std::numeric_limits<uint32_t>::max(),
                 "--chunk-size must be between 1 byte and UINT32_MAX bytes");
    chunkSize = size->toInt();
  }
  auto stripeSize = parser.present<uint32_t>("--stripe-size");
  auto quota = parser.present<uint32_t>("--stripe-quota-chunks");
  auto growth = parser.present<uint32_t>("--stripe-growth-factor");
  const auto forceDisable = parser.get<bool>("--force-disable-progressive-stripe");
  ENSURE_USAGE(!forceDisable || (!quota && !growth), "force-disable cannot be combined with explicit Q/G");
  if (forceDisable) quota = growth = meta::Layout::kDisableProgressiveStripe;
  ENSURE_USAGE(quota.has_value() == growth.has_value(), "stripe quota and growth must be specified together");
  if (quota) {
    ENSURE_USAGE(meta::Layout::validStripePolicy(*quota, *growth),
                 "stripe quota/growth must be (0,0), (255,255), or Q=1..254,G=2..254");
  }
  auto applyPolicy = [&](meta::Layout layout) {
    if (quota) {
      layout.stripeQuotaChunks = *quota;
      layout.stripeGrowthFactor = *growth;
    } else if (base) {
      layout.stripeQuotaChunks = base->stripeQuotaChunks;
      layout.stripeGrowthFactor = base->stripeGrowthFactor;
    }
    return layout;
  };
  size_t args = chainTableId.has_value() + chainTableVersion.has_value() + chainList.has_value() +
                chunkSize.has_value() + stripeSize.has_value() + quota.has_value();
  if (args == 0) {
    return std::nullopt;
  }
  if (base.has_value() && !chainList.has_value()) {
    if (chainTableId && base->tableId != flat::ChainTableId(*chainTableId)) {
      base->tableId = flat::ChainTableId(*chainTableId);
      // Chain indexes and versions belong to the old table. Allocate from the new
      // table, using its latest version unless explicitly specified.
      base->tableVersion = flat::ChainTableVersion(chainTableVersion.value_or(0));
      base->chains = meta::Layout::Empty{};
    } else if (chainTableVersion) {
      base->tableVersion = flat::ChainTableVersion(*chainTableVersion);
    }
    base->chunkSize = chunkSize.value_or(base->chunkSize);
    base->stripeSize = stripeSize.value_or(base->stripeSize);
    return applyPolicy(*base);
  }
  if (base && !chunkSize) chunkSize = base->chunkSize.u32();
  ENSURE_USAGE(chunkSize.has_value() && (stripeSize.has_value() || chainList.has_value()) &&
               (chainList.has_value() || chainTableId.has_value()));
  if (chainList.has_value()) {
    std::vector<std::string> idList;
    folly::split(',', *chainList, idList, true);
    ENSURE_USAGE(!idList.empty(), "chain-list is empty");
    ENSURE_USAGE(!stripeSize.has_value() || *stripeSize == idList.size(),
                 fmt::format("chain-list and stripe-size not match, len({}) == {}, stripe {}",
                             *chainList,
                             idList.size(),
                             *stripeSize));
    std::vector<uint32_t> chains;
    for (const auto &id : idList) {
      auto chain = folly::tryTo<uint32_t>(id);
      ENSURE_USAGE(chain.hasValue(), fmt::format("Failed to parse chain-list {}, element {}", *chainList, id));
      chains.push_back(*chain);
    }
    return applyPolicy(meta::Layout::newChainList(flat::ChainTableId(chainTableId.value_or(0)),
                                                  flat::ChainTableVersion(chainTableVersion.value_or(0)),
                                                  *chunkSize,
                                                  std::move(chains)));
  } else {
    return applyPolicy(meta::Layout::newEmpty(flat::ChainTableId(*chainTableId),
                                              flat::ChainTableVersion(chainTableVersion.value_or(0)),
                                              *chunkSize,
                                              *stripeSize));
  }
}

}  // namespace hf3fs::client::cli
