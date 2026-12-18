#include "RemoveBackupEcTargets.h"

#include <algorithm>
#include <chrono>
#include <folly/Conv.h>
#include <iostream>
#include <set>

#include "AdminEnv.h"
#include "AdminUtils.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "common/utils/Size.h"
#include "common/utils/StringUtils.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/storage/Common.h"

namespace hf3fs::client::cli {
namespace {

auto getParser() {
  argparse::ArgumentParser parser("remove-backup-ec-targets");
  parser.add_argument("-t", "--table-id").scan<'u', uint32_t>().required().help("EC chain table id");
  parser.add_argument("-v", "--table-version").scan<'u', uint32_t>().required().help("EC chain table version");
  parser.add_argument("-n", "--node-id")
      .scan<'u', flat::NodeId::UnderlyingType>()
      .nargs(argparse::nargs_pattern::at_least_one)
      .required()
      .help("backup node id(s) hosting the backup targets");
  parser.add_argument("-i", "--disk-index")
      .scan<'u', uint32_t>()
      .nargs(argparse::nargs_pattern::at_least_one)
      .required()
      .help("backup disk index(es) on the backup nodes");
  parser.add_argument("-d", "--dry-run")
      .default_value(false)
      .implicit_value(true)
      .help("print what would be done without removing anything");
  parser.add_argument("-k", "--keep-target")
      .default_value(false)
      .implicit_value(true)
      .help(
          "offline the backup targets and remove them from their chains, but keep the targets and "
          "their data on the nodes");
  parser.add_argument("-y", "--yes").default_value(false).implicit_value(true).help("skip confirmation prompt");
  parser.add_argument("--used-size-diff-ratio")
      .scan<'g', double>()
      .default_value(0.0001)
      .help("max relative used size diff between a serving backup target and its serving non-backup target");
  // Deliberately no short option: this is a dangerous override, typing it out should be a conscious act.
  parser.add_argument("--ignore-resync-id-range")
      .default_value(false)
      .implicit_value(true)
      .help("skip the check that backup targets fall in the ec_resync target id range");
  parser.add_argument("--remove-timeout")
      .scan<'u', uint32_t>()
      .default_value(600u)
      .help("seconds to wait for a storage node to finish deleting a removed target's data");
  return parser;
}

// Backup targets of an EC chain are hosted on a fixed list of backup nodes and disk indexes.
bool isBackupTarget(const std::optional<flat::TargetInfo> &ti,
                    const std::set<flat::NodeId> &backupNodes,
                    const std::set<uint32_t> &diskIndexes) {
  return ti && ti->nodeId && backupNodes.contains(*ti->nodeId) && ti->diskIndex && diskIndexes.contains(*ti->diskIndex);
}

std::vector<flat::TargetId> getBackupTargetIds(const std::shared_ptr<RoutingInfo> &ri,
                                               const flat::ChainInfo &ci,
                                               const std::set<flat::NodeId> &backupNodes,
                                               const std::set<uint32_t> &diskIndexes) {
  std::vector<flat::TargetId> res;
  for (const auto &t : ci.targets) {
    if (isBackupTarget(ri->getTarget(t.targetId), backupNodes, diskIndexes)) {
      res.push_back(t.targetId);
    }
  }
  return res;
}

// Collect the chains of the table that currently have at least one backup target on the given nodes/disks.
// Chains missing from routing info abort candidate collection.
Result<std::vector<flat::ChainId>> collectChainsWithBackupTargets(const std::shared_ptr<RoutingInfo> &routingInfo,
                                                                  const std::vector<flat::ChainId> &tableChains,
                                                                  const std::set<flat::NodeId> &backupNodes,
                                                                  const std::set<uint32_t> &diskIndexes) {
  std::vector<flat::ChainId> chainIds;
  for (auto chainId : tableChains) {
    auto chainInfo = routingInfo->getChain(chainId);
    if (!chainInfo) {
      return makeError(StorageClientCode::kRoutingError,
                       fmt::format("chain {} not found in routing info", chainId.toUnderType()));
    }
    if (!getBackupTargetIds(routingInfo, *chainInfo, backupNodes, diskIndexes).empty()) {
      chainIds.push_back(chainId);
    }
  }
  return chainIds;
}

// At least one non-backup target must remain and be serving after cleanup.
bool hasServingTarget(const std::shared_ptr<RoutingInfo> &ri,
                      const flat::ChainInfo &ci,
                      const std::set<flat::NodeId> &backupNodes,
                      const std::set<uint32_t> &diskIndexes) {
  for (const auto &t : ci.targets) {
    const auto ti = ri->getTarget(t.targetId);
    if (!ti || !ti->nodeId || isBackupTarget(ti, backupNodes, diskIndexes)) continue;
    if (ti->publicState == flat::PublicTargetState::SERVING && ti->localState == flat::LocalTargetState::UPTODATE) {
      return true;
    }
  }
  return false;
}

// Before deleting a backup target's data, ensure a serving non-backup target holds (approximately) the same
// amount of data. Only meaningful while the backup target is serving: locally offline targets report usedSize 0.
bool usedSizeMatches(const std::shared_ptr<RoutingInfo> &ri,
                     const flat::ChainInfo &ci,
                     const flat::TargetInfo &backupTarget,
                     const std::set<flat::NodeId> &backupNodes,
                     const std::set<uint32_t> &diskIndexes,
                     double maxDiffRatio) {
  for (const auto &t : ci.targets) {
    const auto ti = ri->getTarget(t.targetId);
    if (!ti || !ti->nodeId || isBackupTarget(ti, backupNodes, diskIndexes)) continue;
    if (ti->publicState != flat::PublicTargetState::SERVING || ti->localState != flat::LocalTargetState::UPTODATE) {
      continue;
    }
    // compare with a serving non-backup target
    const auto maxSize = std::max(backupTarget.usedSize, ti->usedSize);
    const auto minSize = std::min(backupTarget.usedSize, ti->usedSize);
    const auto diff = maxSize - minSize;
    if (static_cast<double>(diff) <= maxDiffRatio * static_cast<double>(maxSize)) {
      return true;
    }
  }
  return false;
}

CoTryTask<void> waitTargetState(AdminEnv &env, flat::TargetId targetId, flat::PublicTargetState expected) {
  co_return co_await pollUntil(
      [&]() -> CoTryTask<bool> {
        CO_RETURN_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(/*force=*/false));
        const auto ti = env.mgmtdClientGetter()->getRoutingInfo()->getTarget(targetId);
        co_return ti && ti->publicState == expected;
      },
      fmt::format("target {} did not reach state {}", targetId.toUnderType(), toStringView(expected)));
}

CoTryTask<void> confirmChainRemoved(AdminEnv &env, flat::ChainId chainId, flat::TargetId targetId) {
  co_return co_await pollUntil(
      [&]() -> CoTryTask<bool> {
        CO_RETURN_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(/*force=*/false));
        const auto chain = env.mgmtdClientGetter()->getRoutingInfo()->getChain(chainId);
        co_return !chain || std::none_of(chain->targets.begin(), chain->targets.end(), [&](const auto &cti) {
          return cti.targetId == targetId;
        });
      },
      fmt::format("chain {} still contains target {}", chainId.toUnderType(), targetId.toUnderType()));
}

CoTryTask<void> confirmTargetRemoved(AdminEnv &env,
                                     flat::NodeId nodeId,
                                     flat::TargetId targetId,
                                     std::chrono::seconds timeout) {
  co_return co_await pollUntil(
      [&]() -> CoTryTask<bool> {
        storage::QueryTargetsReq req;
        auto res = co_await env.storageClientGetter()->queryTargets(nodeId, req);
        CO_RETURN_ON_ERROR(res);
        co_return std::none_of(res->targets.begin(), res->targets.end(), [&](const auto &t) {
          return t.targetId == targetId;
        });
      },
      fmt::format("target {} still exists on node {}", targetId.toUnderType(), nodeId.toUnderType()),
      timeout,
      std::chrono::seconds(5));
}

// The storage node evaluates safety checks (the "last online target" guard on offline, the "still in a chain"
// guard on remove) against its local, periodically refreshed routing view, which may lag behind the fresh mgmtd
// state this tool has already validated. Retry instead of forcing so the guards stay active as defense-in-depth
// while transient staleness is absorbed. `sendReq` is a coroutine so its request outlives the RPC.
template <typename Fn>
CoTryTask<void> retryOnTargetStateInvalid(Fn sendReq, std::chrono::seconds timeout = std::chrono::seconds(30)) {
  const std::chrono::seconds pollInterval = std::max(std::chrono::seconds(3), timeout / 5);
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (true) {
    auto res = co_await sendReq();
    if (res) {
      co_return Void{};
    }
    if (res.error().code() != StorageCode::kTargetStateInvalid || std::chrono::steady_clock::now() >= deadline) {
      co_return makeError(std::move(res.error()));
    }
    co_await folly::coro::sleep(pollInterval);
  }
}

CoTryTask<void> offlineTargetWithRetry(AdminEnv &env, flat::NodeId nodeId, flat::TargetId targetId) {
  co_return co_await retryOnTargetStateInvalid([&]() -> CoTryTask<storage::OfflineTargetRsp> {
    storage::OfflineTargetReq req;
    req.userInfo = env.userInfo;
    req.targetId = targetId;
    co_return co_await env.storageClientGetter()->offlineTarget(nodeId, req);
  });
}

// The storage node deletes all of the target's chunk metadata inside the removeTarget handler, which can outlast the
// RPC timeout for a large target. The node keeps going after the client gives up, so a timeout is not a failure:
// do not resend (a second request would delete the same prefix concurrently), let confirmTargetRemoved() wait.
CoTryTask<void> removeTargetWhenUnchained(AdminEnv &env, flat::NodeId nodeId, flat::TargetId targetId) {
  auto res = co_await retryOnTargetStateInvalid([&]() -> CoTryTask<storage::RemoveTargetRsp> {
    storage::RemoveTargetReq req;
    req.userInfo = env.userInfo;
    req.targetId = targetId;
    co_return co_await env.storageClientGetter()->removeTarget(nodeId, req);
  });
  if (!res && res.error().code() == RPCCode::kTimeout) {
    std::cout << fmt::format("    target {}: remove request timed out, waiting for node {} to finish deleting data\n",
                             targetId.toUnderType(),
                             nodeId.toUnderType());
    co_return Void{};
  }
  co_return res;
}

CoTryTask<Dispatcher::OutputTable> handleRemoveBackupEcTargets(IEnv &ienv,
                                                               const argparse::ArgumentParser &parser,
                                                               const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  ENSURE_USAGE(env.mgmtdClientGetter);
  ENSURE_USAGE(env.storageClientGetter);
  Dispatcher::OutputTable table;

  const auto tableId = flat::ChainTableId(parser.get<uint32_t>("-t"));
  const auto tableVer = flat::ChainTableVersion(parser.get<uint32_t>("-v"));
  const bool dryRun = parser.get<bool>("--dry-run");
  const bool keepTarget = parser.get<bool>("--keep-target");
  const bool skipConfirm = parser.get<bool>("--yes");
  const double usedSizeDiffRatio = parser.get<double>("--used-size-diff-ratio");
  const bool ignoreResyncIdRange = parser.get<bool>("--ignore-resync-id-range");
  const auto removeTimeout = std::chrono::seconds(parser.get<uint32_t>("--remove-timeout"));

  std::set<flat::NodeId> backupNodes;
  for (auto nodeId : parser.get<std::vector<flat::NodeId::UnderlyingType>>("node-id")) {
    backupNodes.insert(flat::NodeId(nodeId));
  }

  std::set<uint32_t> diskIndexes;
  for (auto diskIndex : parser.get<std::vector<uint32_t>>("disk-index")) {
    diskIndexes.insert(diskIndex);
  }

  CO_RETURN_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(/*force=*/false));
  auto routingInfo = env.mgmtdClientGetter()->getRoutingInfo();
  if (routingInfo == nullptr || routingInfo->raw() == nullptr) {
    co_return makeError(StorageClientCode::kRoutingError, "routing info is null");
  } else {
    std::cout << fmt::format("Routing info successfully retrieved: {}\n", routingInfo->raw()->routingInfoVersion);
  }

  bool tableIsEc = false;
  for (const auto &[_, mapping] : routingInfo->raw()->crEcMappings) {
    if (tableId == mapping.ecChainTableId && tableVer == mapping.ecChainTableVersion) {
      tableIsEc = true;
      break;
    }
  }
  if (!tableIsEc) {
    co_return makeError(StatusCode::kInvalidArg, "Not a EC table");
  }

  auto chainTable = routingInfo->raw()->getChainTable(tableId, tableVer);
  if (chainTable == nullptr) {
    co_return makeError(StatusCode::kInvalidArg,
                        fmt::format("EC chain table {}@{} not found", tableId.toUnderType(), tableVer.toUnderType()));
  }
  EcResyncIdRanges resyncIdRange;
  if (!ignoreResyncIdRange) {
    auto rangeRes = co_await fetchEcResyncIdRanges(env, routingInfo);
    if (rangeRes.hasError()) {
      co_return makeError(rangeRes.error().code(),
                          fmt::format("{}; use --ignore-resync-id-range to skip the backup target id check",
                                      rangeRes.error().message()));
    }
    resyncIdRange = *rangeRes;
  }

  const String dryRunPrefix = dryRun ? "DRY RUN " : "";
  if (dryRun) {
    std::cout << "DRY RUN: no changes will be made\n";
  }

  // Collect the chains that have a backup target on the given nodes/disks.
  auto chainIdsRes = collectChainsWithBackupTargets(routingInfo, chainTable->chains, backupNodes, diskIndexes);
  CO_RETURN_ON_ERROR(chainIdsRes);
  const auto chainIds = std::move(*chainIdsRes);

  // Process every candidate chain identically, stopping on the first error.
  bool userQuit = false;
  for (auto chainId : chainIds) {
    // Re-fetch before processing: the safety checks below must run against fresh state. force=false is
    // version-gated and cheap.
    CO_RETURN_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(/*force=*/false));
    routingInfo = env.mgmtdClientGetter()->getRoutingInfo();

    auto chainInfo = routingInfo->getChain(chainId);
    if (!chainInfo) {
      co_return makeError(StorageClientCode::kRoutingError,
                          fmt::format("chain {} not found in routing info", chainId.toUnderType()));
    }

    auto backupTargetIds = getBackupTargetIds(routingInfo, *chainInfo, backupNodes, diskIndexes);
    if (backupTargetIds.empty()) continue;  // backup targets gone since collection: nothing left to do

    // One summary line per chain: the planned removals or the skip reason, always with per-target states.
    const auto states = formatTargetStates(routingInfo, *chainInfo, [&](const auto &ti) {
      return isBackupTarget(ti, backupNodes, diskIndexes) ? "(backup)" : "";
    });
    const auto summaryPrefix = fmt::format("{}chain {} - targets: {}", dryRunPrefix, chainId.toUnderType(), states);

    // Check the id range first: an out-of-range candidate means the -n/-i selection itself is suspect, which
    // must be surfaced even for chains that the serving check would skip.
    std::vector<flat::TargetId> outOfRange;
    for (const auto &targetId : backupTargetIds) {
      if (!ignoreResyncIdRange &&
          (targetId.toUnderType() < resyncIdRange.minTargetId || targetId.toUnderType() >= resyncIdRange.maxTargetId)) {
        outOfRange.push_back(targetId);
      }
    }

    if (!outOfRange.empty()) {
      std::cout << summaryPrefix << "\n";
      co_return makeError(StatusCode::kInvalidArg,
                          fmt::format("chain {}: target(s) [{}] outside ec_resync target id range [{}, {})",
                                      chainId.toUnderType(),
                                      fmt::join(outOfRange, ", "),
                                      resyncIdRange.minTargetId,
                                      resyncIdRange.maxTargetId));
    }

    if (!hasServingTarget(routingInfo, *chainInfo, backupNodes, diskIndexes)) {
      std::cout << fmt::format("{} - SKIPPED, no serving non-backup target\n", summaryPrefix);
      continue;
    }

    std::vector<String> plans;
    for (const auto &targetId : backupTargetIds) {
      const auto ti = routingInfo->getTarget(targetId);  // isBackupTarget() guaranteed nodeId and diskIndex
      plans.push_back(fmt::format("target {} (node {}, disk {})",
                                  targetId.toUnderType(),
                                  ti->nodeId->toUnderType(),
                                  *ti->diskIndex));
    }
    std::cout << fmt::format("{} - remove {}\n", summaryPrefix, fmt::join(plans, ", "));

    if (dryRun) continue;

    for (const auto &targetId : backupTargetIds) {
      // Re-check the chain before each target: removing a backup target is only safe while a serving non-backup
      // target remains. Read the cached snapshot (no RPC): the polling helpers used on the previous target
      // refresh it every second, so it is at most one poll interval stale.
      routingInfo = env.mgmtdClientGetter()->getRoutingInfo();
      chainInfo = routingInfo->getChain(chainId);
      if (!chainInfo) {
        co_return makeError(StorageClientCode::kRoutingError,
                            fmt::format("chain {} disappeared from routing info", chainId.toUnderType()));
      }
      if (!hasServingTarget(routingInfo, *chainInfo, backupNodes, diskIndexes)) {
        std::cout << fmt::format("    chain {}: SKIPPED, no serving non-backup target\n", chainId.toUnderType());
        break;
      }

      auto targetInfo = routingInfo->getTarget(targetId);
      if (!targetInfo || !targetInfo->nodeId) {
        co_return makeError(StorageClientCode::kRoutingError,
                            fmt::format("chain {}: target {} has no routing info or node id",
                                        chainId.toUnderType(),
                                        targetId.toUnderType()));
      }
      auto nodeId = *targetInfo->nodeId;

      // A leftover backup target is either SERVING (normal) or OFFLINE (already offlined). Anything else is
      // suspicious: SYNCING means an in-flight recovery is using it, LASTSRV would be the chain's last copy.
      if (targetInfo->publicState != flat::PublicTargetState::SERVING &&
          targetInfo->publicState != flat::PublicTargetState::OFFLINE) {
        co_return makeError(StatusCode::kInvalidArg,
                            fmt::format("chain {}: target {} in unexpected state {}, expected SERVING or OFFLINE",
                                        chainId.toUnderType(),
                                        targetId.toUnderType(),
                                        toStringView(targetInfo->publicState)));
      }

      // A serving backup target must hold the same amount of data as a serving non-backup target before its
      // copy is deleted. Offline backup targets report usedSize 0, so the check is meaningless for them.
      if (targetInfo->publicState != flat::PublicTargetState::SERVING) {
        std::cout << fmt::format("    chain {}: target {} size check skipped, backup target offline\n",
                                 chainId.toUnderType(),
                                 targetId.toUnderType());
      } else if (!usedSizeMatches(routingInfo, *chainInfo, *targetInfo, backupNodes, diskIndexes, usedSizeDiffRatio)) {
        co_return makeError(
            StatusCode::kInvalidArg,
            fmt::format("chain {}: target {} used size {} ({}) differs from all serving non-backup targets by "
                        "more than ratio {}",
                        chainId.toUnderType(),
                        targetId.toUnderType(),
                        targetInfo->usedSize,
                        Size::around(targetInfo->usedSize),
                        usedSizeDiffRatio));
      }

      auto confirm = skipConfirm ? Confirm::kYes
                                 : askConfirm(fmt::format("    chain {}: remove target {} (node {})?",
                                                          chainId.toUnderType(),
                                                          targetId.toUnderType(),
                                                          nodeId.toUnderType()));
      if (confirm == Confirm::kNo) {
        std::cout << fmt::format("    chain {}: target {} skipped by user\n",
                                 chainId.toUnderType(),
                                 targetId.toUnderType());
        continue;
      }
      if (confirm == Confirm::kQuit) {
        userQuit = true;
        break;
      }

      std::cout << fmt::format("    chain {} offline target {}\n", chainId, targetId);
      auto offlineRes = co_await offlineTargetWithRetry(env, nodeId, targetId);
      if (!offlineRes) {
        co_return makeError(offlineRes.error().code(),
                            fmt::format("chain {}: target {} offline failed: {}",
                                        chainId.toUnderType(),
                                        targetId.toUnderType(),
                                        offlineRes.error().describe()));
      }

      auto waitRes = co_await waitTargetState(env, targetId, flat::PublicTargetState::OFFLINE);
      if (!waitRes) {
        co_return makeError(waitRes.error().code(),
                            fmt::format("chain {}: target {} did not go offline: {}",
                                        chainId.toUnderType(),
                                        targetId.toUnderType(),
                                        waitRes.error().describe()));
      }

      std::cout << fmt::format("    chain {} update chain {}\n", chainId, targetId);
      auto updateRes = co_await env.mgmtdClientGetter()->updateChain(env.userInfo,
                                                                     chainId,
                                                                     targetId,
                                                                     mgmtd::UpdateChainReq::Mode::REMOVE);
      if (!updateRes) {
        co_return makeError(
            updateRes.error().code(),
            fmt::format("chain {}: target {} update chain failed (target left offline, re-run to retry): {}",
                        chainId.toUnderType(),
                        targetId.toUnderType(),
                        updateRes.error().describe()));
      }

      auto chainRes = co_await confirmChainRemoved(env, chainId, targetId);
      if (!chainRes) {
        co_return makeError(chainRes.error().code(),
                            fmt::format("chain {}: target {} still in chain: {}",
                                        chainId.toUnderType(),
                                        targetId.toUnderType(),
                                        chainRes.error().describe()));
      }

      if (!keepTarget) {
        // The target has left its chain, so a re-run no longer finds it: point at the manual cleanup.
        const auto leftoverHint = fmt::format(
            "target left out of chain on node {}, check the node's log, then clean up with "
            "remove-target --node-id {} --target-id {}",
            nodeId.toUnderType(),
            nodeId.toUnderType(),
            targetId.toUnderType());

        std::cout << fmt::format("    chain {} remove target {}\n", chainId, targetId);
        auto removeRes = co_await removeTargetWhenUnchained(env, nodeId, targetId);
        if (!removeRes) {
          co_return makeError(removeRes.error().code(),
                              fmt::format("chain {}: target {} remove failed ({}): {}",
                                          chainId.toUnderType(),
                                          targetId.toUnderType(),
                                          leftoverHint,
                                          removeRes.error().describe()));
        }

        auto targetRemovedRes = co_await confirmTargetRemoved(env, nodeId, targetId, removeTimeout);
        if (!targetRemovedRes) {
          co_return makeError(targetRemovedRes.error().code(),
                              fmt::format("chain {}: target {} still on node {} ({}): {}",
                                          chainId.toUnderType(),
                                          targetId.toUnderType(),
                                          nodeId.toUnderType(),
                                          leftoverHint,
                                          targetRemovedRes.error().describe()));
        }
      }
    }
    if (userQuit) {
      std::cout << "quit by user\n";
      break;
    }
  }

  std::cout << "ALL SUCCESS\n";

  co_return table;
}

}  // namespace

CoTryTask<void> registerRemoveBackupEcTargetsHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handleRemoveBackupEcTargets);
}

}  // namespace hf3fs::client::cli
