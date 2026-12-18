#include "RemoveOrphanChains.h"

#include <iostream>
#include <set>

#include "AdminEnv.h"
#include "AdminUtils.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "fbs/storage/Common.h"

namespace hf3fs::client::cli {
namespace {

auto getParser() {
  argparse::ArgumentParser parser("remove-orphan-chains");
  parser.add_argument("-c", "--chain-ids")
      .scan<'u', flat::ChainId::UnderlyingType>()
      .nargs(argparse::nargs_pattern::any)
      .help("backup chain ids left behind by failed EC resyncs; force removes their targets, then the chains");
  parser.add_argument("-g", "--gc-empty-chains")
      .default_value(false)
      .implicit_value(true)
      .help("remove every chain that has no targets and is referenced by no chain table");
  parser.add_argument("-d", "--dry-run")
      .default_value(false)
      .implicit_value(true)
      .help("print what would be done without removing anything");
  parser.add_argument("-y", "--yes").default_value(false).implicit_value(true).help("skip confirmation prompt");
  // Deliberately no short option: this is a dangerous override, typing it out should be a conscious act.
  parser.add_argument("--ignore-resync-id-range")
      .default_value(false)
      .implicit_value(true)
      .help("skip the check that chains fall in the ec_resync chain id range");
  return parser;
}

// Chains referenced by any version of any chain table. Those are real data chains: never remove them here,
// whatever their id says. mgmtd's removeChain only checks emptiness, so this is the only reference guard.
std::set<flat::ChainId> collectTableReferencedChains(const std::shared_ptr<RoutingInfo> &ri) {
  std::set<flat::ChainId> refs;
  for ([[maybe_unused]] const auto &[_, versions] : ri->raw()->chainTables) {
    for ([[maybe_unused]] const auto &[_v, table] : versions) {
      refs.insert(table.chains.begin(), table.chains.end());
    }
  }
  return refs;
}

// Force-clean every target of the chain: offline on the storage node, force remove from the chain in mgmtd,
// then remove the target on the node. Any failure aborts the chain (re-run to retry the rest).
CoTryTask<void> forceRemoveChainTargets(AdminEnv &env,
                                        const std::shared_ptr<RoutingInfo> &routingInfo,
                                        const flat::ChainInfo &chainInfo) {
  for (const auto &cti : chainInfo.targets) {
    const auto targetId = cti.targetId;
    const auto ti = routingInfo->getTarget(targetId);
    if (!ti || !ti->nodeId) {
      co_return makeError(StorageClientCode::kRoutingError,
                          fmt::format("target {} has no routing info or node id", targetId.toUnderType()));
    }
    const auto nodeId = *ti->nodeId;
    std::cout << fmt::format("    chain {} target {} node {}: offline, remove from chain, remove target\n",
                             chainInfo.chainId.toUnderType(),
                             targetId.toUnderType(),
                             nodeId.toUnderType());

    storage::OfflineTargetReq offlineReq;
    offlineReq.userInfo = env.userInfo;
    offlineReq.targetId = targetId;
    offlineReq.force = true;
    CO_RETURN_ON_ERROR(co_await env.storageClientGetter()->offlineTarget(nodeId, offlineReq));

    CO_RETURN_ON_ERROR(co_await env.mgmtdClientGetter()->updateChain(env.userInfo,
                                                                     chainInfo.chainId,
                                                                     targetId,
                                                                     mgmtd::UpdateChainReq::Mode::FORCE_REMOVE));

    storage::RemoveTargetReq removeReq;
    removeReq.userInfo = env.userInfo;
    removeReq.targetId = targetId;
    removeReq.force = true;
    CO_RETURN_ON_ERROR(co_await env.storageClientGetter()->removeTarget(nodeId, removeReq));
  }
  co_return Void{};
}

// mgmtd rejects removeChain unless the chain is empty; verify against fresh state before asking.
CoTryTask<void> removeEmptyChain(AdminEnv &env, flat::ChainId chainId) {
  CO_RETURN_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(/*force=*/true));
  const auto chainInfo = env.mgmtdClientGetter()->getRoutingInfo()->getChain(chainId);
  if (!chainInfo) {
    co_return Void{};  // already gone
  }
  if (!chainInfo->targets.empty()) {
    co_return makeError(
        StatusCode::kInvalidArg,
        fmt::format("chain {} still has {} target(s)", chainId.toUnderType(), chainInfo->targets.size()));
  }
  co_return co_await env.mgmtdClientGetter()->removeChain(env.userInfo, chainId);
}

CoTryTask<Dispatcher::OutputTable> removeOrphanChains(IEnv &ienv,
                                                      const argparse::ArgumentParser &parser,
                                                      const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  ENSURE_USAGE(env.mgmtdClientGetter);
  ENSURE_USAGE(env.storageClientGetter);
  Dispatcher::OutputTable table;

  std::set<flat::ChainId> chainIds;
  if (const auto rawIds = parser.present<std::vector<flat::ChainId::UnderlyingType>>("--chain-ids")) {
    for (auto rawId : *rawIds) {
      chainIds.insert(flat::ChainId(rawId));
    }
  }
  const bool gcEmptyChains = parser.get<bool>("--gc-empty-chains");
  const bool dryRun = parser.get<bool>("--dry-run");
  const bool skipConfirm = parser.get<bool>("--yes");
  const bool ignoreResyncIdRange = parser.get<bool>("--ignore-resync-id-range");
  const String dryRunPrefix = dryRun ? "DRY RUN " : "";

  if (chainIds.empty() && !gcEmptyChains) {
    co_return makeError(StatusCode::kInvalidArg, "nothing to do: specify --chain-ids and/or --gc-empty-chains");
  }

  CO_RETURN_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(/*force=*/true));
  auto routingInfo = env.mgmtdClientGetter()->getRoutingInfo();
  if (routingInfo == nullptr || routingInfo->raw() == nullptr) {
    co_return makeError(StorageClientCode::kRoutingError, "routing info is null");
  } else {
    std::cout << fmt::format("Routing info successfully retrieved: {}\n", routingInfo->raw()->routingInfoVersion);
  }

  EcResyncIdRanges resyncIdRanges;
  if (!ignoreResyncIdRange) {
    auto rangeRes = co_await fetchEcResyncIdRanges(env, routingInfo);
    if (rangeRes.hasError()) {
      co_return makeError(
          rangeRes.error().code(),
          fmt::format("{}; use --ignore-resync-id-range to skip the chain id check", rangeRes.error().message()));
    }
    resyncIdRanges = *rangeRes;
  }
  auto inResyncChainIdRange = [&](flat::ChainId chainId) {
    return ignoreResyncIdRange ||
           (chainId.toUnderType() >= resyncIdRanges.minChainId && chainId.toUnderType() < resyncIdRanges.maxChainId);
  };

  if (dryRun) {
    std::cout << "DRY RUN: no changes will be made\n";
  }

  bool userQuit = false;
  for (auto chainId : chainIds) {
    if (!inResyncChainIdRange(chainId)) {
      co_return makeError(StatusCode::kInvalidArg,
                          fmt::format("chain {} outside ec_resync chain id range [{}, {})",
                                      chainId.toUnderType(),
                                      resyncIdRanges.minChainId,
                                      resyncIdRanges.maxChainId));
    }
    // The reference check stays active even under --ignore-resync-id-range: a table-referenced chain is a real
    // data chain by definition.
    const auto tableRefs = collectTableReferencedChains(routingInfo);
    if (tableRefs.contains(chainId)) {
      co_return makeError(
          StatusCode::kInvalidArg,
          fmt::format("chain {} is referenced by a chain table, refusing to remove", chainId.toUnderType()));
    }

    auto chainInfo = routingInfo->getChain(chainId);
    if (!chainInfo) {
      std::cout << fmt::format("chain {} not found in routing info, nothing to do\n", chainId.toUnderType());
      continue;
    }

    std::cout << fmt::format("{}chain {} - targets: {} - remove {} target(s) and the chain\n",
                             dryRunPrefix,
                             chainId.toUnderType(),
                             formatTargetStates(routingInfo, *chainInfo),
                             chainInfo->targets.size());
    if (dryRun) continue;

    auto confirm =
        skipConfirm
            ? Confirm::kYes
            : askConfirm(fmt::format("    chain {}: force remove its targets and the chain?", chainId.toUnderType()));
    if (confirm == Confirm::kNo) {
      std::cout << fmt::format("    chain {}: skipped by user\n", chainId.toUnderType());
      continue;
    }
    if (confirm == Confirm::kQuit) {
      userQuit = true;
      break;
    }

    auto cleanRes = co_await forceRemoveChainTargets(env, routingInfo, *chainInfo);
    if (!cleanRes) {
      co_return makeError(cleanRes.error().code(),
                          fmt::format("chain {}: target cleanup failed (re-run to retry): {}",
                                      chainId.toUnderType(),
                                      cleanRes.error().describe()));
    }

    auto removeRes = co_await removeEmptyChain(env, chainId);
    if (!removeRes) {
      co_return makeError(
          removeRes.error().code(),
          fmt::format("chain {}: remove chain failed: {}", chainId.toUnderType(), removeRes.error().describe()));
    }
    std::cout << fmt::format("    chain {}: removed\n", chainId.toUnderType());

    // removeEmptyChain force-refreshed; reuse the fresh snapshot for the next iteration's checks.
    routingInfo = env.mgmtdClientGetter()->getRoutingInfo();
  }

  if (gcEmptyChains && !userQuit) {
    // Re-fetch so chains emptied above (or by a concurrent resync finishing) are observed.
    CO_RETURN_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(/*force=*/true));
    routingInfo = env.mgmtdClientGetter()->getRoutingInfo();
    const auto tableRefs = collectTableReferencedChains(routingInfo);

    std::set<flat::ChainId> candidates;
    for (const auto &[cid, chainInfo] : routingInfo->raw()->chains) {
      if (chainInfo.targets.empty() && !tableRefs.contains(cid)) {
        candidates.insert(cid);
      }
    }

    for (auto chainId : candidates) {
      if (!inResyncChainIdRange(chainId)) {
        std::cout << fmt::format("{}empty chain {} - SKIPPED, outside ec_resync chain id range [{}, {})\n",
                                 dryRunPrefix,
                                 chainId.toUnderType(),
                                 resyncIdRanges.minChainId,
                                 resyncIdRanges.maxChainId);
        continue;
      }
      std::cout << fmt::format("{}empty chain {} - remove\n", dryRunPrefix, chainId.toUnderType());
      if (dryRun) continue;

      auto confirm = skipConfirm ? Confirm::kYes
                                 : askConfirm(fmt::format("    chain {}: remove empty chain?", chainId.toUnderType()));
      if (confirm == Confirm::kNo) {
        std::cout << fmt::format("    chain {}: skipped by user\n", chainId.toUnderType());
        continue;
      }
      if (confirm == Confirm::kQuit) {
        userQuit = true;
        break;
      }

      auto removeRes = co_await removeEmptyChain(env, chainId);
      if (!removeRes) {
        co_return makeError(
            removeRes.error().code(),
            fmt::format("chain {}: remove chain failed: {}", chainId.toUnderType(), removeRes.error().describe()));
      }
      std::cout << fmt::format("    chain {}: removed\n", chainId.toUnderType());
    }
  }

  if (userQuit) {
    std::cout << "quit by user\n";
  }
  std::cout << "ALL SUCCESS\n";

  co_return table;
}

}  // namespace

CoTryTask<void> registerRemoveOrphanChainsHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, removeOrphanChains);
}

}  // namespace hf3fs::client::cli
