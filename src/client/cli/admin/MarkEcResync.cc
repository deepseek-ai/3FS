#include "MarkEcResync.h"

#include <iostream>
#include <set>

#include "AdminEnv.h"
#include "AdminUtils.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "fbs/mgmtd/MgmtdTypes.h"

namespace hf3fs::client::cli {
namespace {

auto getParser() {
  argparse::ArgumentParser parser("mark-ec-resync");
  parser.add_argument("-c", "--chain-id")
      .scan<'u', flat::ChainId::UnderlyingType>()
      .nargs(argparse::nargs_pattern::at_least_one)
      .help("one or more EC chain ids to mark for resync");
  parser.add_argument("-n", "--node-id")
      .scan<'u', flat::NodeId::UnderlyingType>()
      .help("bulk mode: mark every EC chain that has a target on this node (requires --disk-index)");
  parser.add_argument("-i", "--disk-index").scan<'u', uint32_t>().help("bulk mode: disk index on --node-id");
  parser.add_argument("-d", "--dry-run")
      .default_value(false)
      .implicit_value(true)
      .help("print what would be done without writing any mark");
  parser.add_argument("-y", "--yes").default_value(false).implicit_value(true).help("skip confirmation prompt");
  return parser;
}

bool chainHasServingTarget(const flat::ChainInfo &ci) {
  return std::any_of(ci.targets.begin(), ci.targets.end(), [](const auto &t) {
    return t.publicState == flat::PublicTargetState::SERVING;
  });
}

// Dedup (and sort) the explicitly given chain ids and validate that every one is an EC chain.
Result<std::vector<flat::ChainId>> validateExplicitEcChains(const std::shared_ptr<RoutingInfo> &routingInfo,
                                                            const std::vector<flat::ChainId::UnderlyingType> &rawIds) {
  std::vector<flat::ChainId> chainIds;
  for (auto rawId : std::set<flat::ChainId::UnderlyingType>(rawIds.begin(), rawIds.end())) {
    auto ecRes = isEcChain(routingInfo, flat::ChainId(rawId));
    RETURN_ON_ERROR(ecRes);
    if (!*ecRes) {
      return makeError(StatusCode::kInvalidArg, fmt::format("chain {} is not an EC chain", rawId));
    }
    chainIds.push_back(flat::ChainId(rawId));
  }
  return chainIds;
}

// Scan the EC chain tables of all CR-EC mappings for chains that have a target on the backup disk (as decided
// by the predicate). Broken table/chain references abort candidate collection.
template <typename MatchesTargetFn>
Result<std::vector<flat::ChainId>> findEcChainsOnDisk(const std::shared_ptr<RoutingInfo> &routingInfo,
                                                      const MatchesTargetFn &matchesTarget) {
  std::vector<flat::ChainId> chainIds;
  for (const auto &[_, mapping] : routingInfo->raw()->crEcMappings) {
    const auto *table = routingInfo->raw()->getChainTable(mapping.ecChainTableId, mapping.ecChainTableVersion);
    if (table == nullptr) {
      return makeError(StorageClientCode::kRoutingError,
                       fmt::format("chain table {}@{} in CrEcMapping, but not found",
                                   mapping.ecChainTableId.toUnderType(),
                                   mapping.ecChainTableVersion.toUnderType()));
    }
    for (auto chainId : table->chains) {
      auto chainInfo = routingInfo->getChain(chainId);
      if (!chainInfo) {
        return makeError(StorageClientCode::kRoutingError,
                         fmt::format("chain {} not found in routing info", chainId.toUnderType()));
      }
      if (std::any_of(chainInfo->targets.begin(), chainInfo->targets.end(), [&](const auto &t) {
            return matchesTarget(routingInfo->getTarget(t.targetId));
          })) {
        chainIds.push_back(chainId);
      }
    }
  }
  return chainIds;
}

// Upsert the "ResyncMark<chainId>" universal tag with the chain's current version. The EC worker honors the
// mark only while the chain is non-serving and its version still equals the recorded one.
CoTryTask<void> markChain(AdminEnv &env, flat::ChainId chainId, flat::ChainVersion chainVersion) {
  const auto key = flat::resyncMarkTagKey(chainId);
  std::vector<flat::TagPair> tags{{"ChainVer", std::to_string(chainVersion)}};
  CO_RETURN_ON_ERROR(
      co_await env.mgmtdClientGetter()->setUniversalTags(env.userInfo, key, tags, flat::SetTagMode::UPSERT));
  co_return Void{};
}

CoTryTask<Dispatcher::OutputTable> handleMarkEcResync(IEnv &ienv,
                                                      const argparse::ArgumentParser &parser,
                                                      const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  ENSURE_USAGE(env.mgmtdClientGetter);
  Dispatcher::OutputTable table;

  const auto chainIdsOpt = parser.present<std::vector<flat::ChainId::UnderlyingType>>("--chain-id");
  const auto nodeIdOpt = parser.present<flat::NodeId::UnderlyingType>("--node-id");
  const auto diskIndexOpt = parser.present<uint32_t>("--disk-index");
  const bool dryRun = parser.get<bool>("--dry-run");
  const bool skipConfirm = parser.get<bool>("--yes");
  const String dryRunPrefix = dryRun ? "DRY RUN " : "";

  if (chainIdsOpt.has_value() == nodeIdOpt.has_value()) {
    co_return makeError(StatusCode::kInvalidArg, "exactly one of --chain-id and --node-id must be specified");
  }
  if (diskIndexOpt.has_value() != nodeIdOpt.has_value()) {
    co_return makeError(StatusCode::kInvalidArg, "--disk-index must be specified with and only with --node-id");
  }

  CO_RETURN_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(/*force=*/false));
  auto routingInfo = env.mgmtdClientGetter()->getRoutingInfo();
  if (routingInfo == nullptr || routingInfo->raw() == nullptr) {
    co_return makeError(StorageClientCode::kRoutingError, "routing info is null");
  } else {
    std::cout << fmt::format("Routing info successfully retrieved: {}\n", routingInfo->raw()->routingInfoVersion);
  }

  if (dryRun) {
    std::cout << "DRY RUN: no changes will be made\n";
  }

  // Whether the target sits on the backup disk given in bulk mode; never matches in explicit chain-id mode.
  auto matchesDisk = [&](const std::optional<flat::TargetInfo> &ti) {
    return nodeIdOpt.has_value() && ti && ti->nodeId == flat::NodeId(*nodeIdOpt) && ti->diskIndex == *diskIndexOpt;
  };

  // Collect the chains to mark. Explicit mode validates that every given chain is an EC chain (bulk chains come
  // from the EC chain tables, so their membership is structural); bulk mode scans the EC chain tables for chains
  // with a target on the given node and disk.
  std::vector<flat::ChainId> chainIds;
  if (chainIdsOpt.has_value()) {
    auto res = validateExplicitEcChains(routingInfo, *chainIdsOpt);
    CO_RETURN_ON_ERROR(res);
    chainIds = std::move(*res);
  } else {
    auto res = findEcChainsOnDisk(routingInfo, matchesDisk);
    CO_RETURN_ON_ERROR(res);
    chainIds = std::move(*res);
  }

  // Process every collected chain identically, stopping on the first error.
  bool userQuit = false;
  for (auto chainId : chainIds) {
    // Re-fetch before marking: the mark records the chain version and the EC worker requires an exact match,
    // so a mark written from a stale snapshot would be silently inert. force=false is version-gated and cheap.
    CO_RETURN_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(/*force=*/false));
    routingInfo = env.mgmtdClientGetter()->getRoutingInfo();

    auto chainInfo = routingInfo->getChain(chainId);
    if (!chainInfo) {
      co_return makeError(StorageClientCode::kRoutingError,
                          fmt::format("chain {} not found in routing info", chainId.toUnderType()));
    }

    const auto states =
        formatTargetStates(routingInfo, *chainInfo, [&](const auto &ti) { return matchesDisk(ti) ? "(matched)" : ""; });
    if (chainHasServingTarget(*chainInfo)) {
      std::cout << fmt::format("{}chain {} - targets: {} - SKIPPED, chain still has serving target\n",
                               dryRunPrefix,
                               chainId.toUnderType(),
                               states);
      continue;
    }

    std::cout << fmt::format("{}chain {} - targets: {} - mark ResyncMark ChainVer={}\n",
                             dryRunPrefix,
                             chainId.toUnderType(),
                             states,
                             chainInfo->chainVersion.toUnderType());
    if (dryRun) continue;

    auto confirm =
        skipConfirm ? Confirm::kYes : askConfirm(fmt::format("    chain {}: mark for resync?", chainId.toUnderType()));
    if (confirm == Confirm::kNo) {
      std::cout << fmt::format("    chain {}: skipped by user\n", chainId.toUnderType());
      continue;
    }
    if (confirm == Confirm::kQuit) {
      userQuit = true;
      break;
    }

    auto res = co_await markChain(env, chainId, chainInfo->chainVersion);
    if (!res) {
      co_return makeError(res.error().code(),
                          fmt::format("chain {}: mark failed: {}", chainId.toUnderType(), res.error().describe()));
    }
  }
  if (userQuit) {
    std::cout << "quit by user\n";
  }

  std::cout << "ALL SUCCESS\n";

  co_return table;
}

}  // namespace

CoTryTask<void> registerMarkEcResyncHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handleMarkEcResync);
}

}  // namespace hf3fs::client::cli
