#include "EnableTarget.h"

#include <iostream>
#include <set>

#include "AdminEnv.h"
#include "AdminUtils.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "common/utils/Result.h"
#include "fbs/mgmtd/MgmtdTypes.h"

namespace hf3fs::client::cli {
namespace {

argparse::ArgumentParser makeParser(const std::string &name) {
  argparse::ArgumentParser parser(name);
  parser.add_argument("-t", "--target-id")
      .scan<'u', flat::TargetId::UnderlyingType>()
      .nargs(argparse::nargs_pattern::at_least_one)
      .help("one or more target ids to enable");
  parser.add_argument("-n", "--node-id")
      .scan<'u', flat::NodeId::UnderlyingType>()
      .help(
          "node hosting the target: overrides routing info for a single --target-id, or selects the node "
          "for bulk mode with --disk-index");
  parser.add_argument("-i", "--disk-index")
      .scan<'u', uint32_t>()
      .help("bulk mode: enable every disabled/offline target on this disk of --node-id");
  // Deliberately no short option: this is a dangerous override, typing it out should be a conscious act.
  parser.add_argument("--ignore-ec-resync-mark")
      .default_value(false)
      .implicit_value(true)
      .help("enable even if the chain has a pending ResyncMark (see mark-ec-resync)");
  parser.add_argument("-d", "--dry-run")
      .default_value(false)
      .implicit_value(true)
      .help("print what would be done without enabling anything");
  parser.add_argument("-y", "--yes").default_value(false).implicit_value(true).help("skip confirmation prompt");
  return parser;
}

auto getParser() { return makeParser("enable-target"); }

auto getAliasParser() { return makeParser("enable-targets"); }

CoTryTask<void> enableTarget(AdminEnv &env, flat::NodeId nodeId, flat::TargetId targetId) {
  storage::EnableTargetReq req;
  req.userInfo = env.userInfo;
  req.targetId = targetId;
  auto client = env.storageClientGetter();
  CO_RETURN_ON_ERROR(co_await client->enableTarget(nodeId, req));
  co_return Void{};
}

CoTryTask<void> checkResyncMarkCleared(AdminEnv &env, flat::TargetId targetId, flat::ChainId chainId) {
  auto tagRes = co_await env.mgmtdClientGetter()->getUniversalTags(flat::resyncMarkTagKey(chainId));
  if (tagRes.hasError()) {
    // Fail closed: if we cannot determine the ResyncMark state, block enabling
    // rather than risk re-enabling a target whose EC resync is still pending.
    co_return makeError(StorageClientCode::kRoutingError,
                        fmt::format("Target {} chain {} ResyncMark check failed: {}. "
                                    "Use --ignore-ec-resync-mark to force enable.",
                                    targetId,
                                    chainId,
                                    tagRes.error()));
  }
  if (!tagRes->empty()) {
    co_return makeError(
        StorageClientCode::kRoutingError,
        fmt::format("Target {} belongs to chain {} which has a pending ResyncMark. "
                    "EC resync may not have completed yet. Use --ignore-ec-resync-mark to force enable.",
                    targetId,
                    chainId));
  }
  co_return Void{};
}

// A target needs enabling if it is disabled or offline in some view. A target that is none of these is already
// fully enabled: the enable RPC would be a pure no-op.
bool needsEnable(const flat::TargetInfo &ti) {
  return ti.disabled || ti.localState == flat::LocalTargetState::OFFLINE ||
         ti.publicState == flat::PublicTargetState::OFFLINE;
}

// When a node stops heartbeating, mgmtd shows all its targets as OFFLINE - but that is inferred state, not
// administrative state: the disabled/offlineUponUserRequest flags that enableTarget clears are not set, and the
// enable RPC cannot reach the node anyway. Only a heartbeating node's offline/disabled state is actionable.
Result<Void> checkNodeConnected(const std::shared_ptr<RoutingInfo> &ri, flat::NodeId nodeId) {
  const auto node = ri->getNode(nodeId);
  if (!node) {
    return makeError(StorageClientCode::kRoutingError,
                     fmt::format("node {} not found in routing info", nodeId.toUnderType()));
  }
  if (node->status != flat::NodeStatus::HEARTBEAT_CONNECTED) {
    return makeError(StatusCode::kInvalidArg,
                     fmt::format("node {} is not heartbeating (status {}); its targets appear offline but "
                                 "cannot be enabled",
                                 nodeId.toUnderType(),
                                 toStringView(node->status)));
  }
  return Void{};
}

// One target to enable: where it lives and, when known, which chain it belongs to.
struct EnableEntry {
  flat::TargetId targetId;
  flat::NodeId nodeId;
  flat::ChainId chainId{0};  // 0: unknown chain, skip the states line, the resync check and the enabled wait
};

// Dedup (and sort) the explicitly given target ids and resolve each to a node: the --node-id override wins,
// otherwise routing info must know the target's node (the enable RPC is addressed to a node). Every id is
// validated up front with hard errors; already enabled targets are skipped with a notice. A target unknown to
// routing info is only accepted with both --node-id (where to send the RPC) and --ignore-ec-resync-mark
// (acknowledging that no chain-level check is possible); it enters the loop with chain 0. A known target gets
// the full validation and chain-aware processing regardless of flags.
Result<std::vector<EnableEntry>> collectExplicitTargets(const std::shared_ptr<RoutingInfo> &routingInfo,
                                                        const std::vector<flat::TargetId::UnderlyingType> &rawIds,
                                                        std::optional<flat::NodeId::UnderlyingType> nodeIdOpt,
                                                        bool ignoreEcResyncMark) {
  std::vector<EnableEntry> entries;
  for (auto rawId : std::set<flat::TargetId::UnderlyingType>(rawIds.begin(), rawIds.end())) {
    const auto targetId = flat::TargetId(rawId);
    const auto targetInfo = routingInfo->getTarget(targetId);
    if (!targetInfo.has_value()) {
      if (nodeIdOpt.has_value() && ignoreEcResyncMark) {
        // Escape hatch: enable a target unknown to routing info, without validating it against routing info.
        entries.push_back({targetId, flat::NodeId(*nodeIdOpt), flat::ChainId(0)});
        continue;
      }
      return makeError(StorageClientCode::kRoutingError,
                       fmt::format("target {} not in routing info; pass both --node-id and "
                                   "--ignore-ec-resync-mark to force-enable it",
                                   rawId));
    }
    flat::NodeId nodeId{};
    if (nodeIdOpt.has_value()) {
      nodeId = flat::NodeId(*nodeIdOpt);
    } else if (targetInfo->nodeId.has_value()) {
      nodeId = targetInfo->nodeId.value();
    } else {
      return makeError(StorageClientCode::kRoutingError,
                       fmt::format("target {} has no node id in routing info; pass --node-id", rawId));
    }
    RETURN_ON_ERROR(checkNodeConnected(routingInfo, nodeId));
    if (!needsEnable(*targetInfo)) {
      std::cout << fmt::format("target {}: already enabled, skipping\n", rawId);
      continue;
    }
    entries.push_back({targetId, nodeId, targetInfo->chainId});
  }
  return entries;
}

// Scan routing info for enableable targets on the given node and disk.
Result<std::vector<EnableEntry>> collectTargetsOnDisk(const std::shared_ptr<RoutingInfo> &routingInfo,
                                                      flat::NodeId nodeId,
                                                      uint32_t diskIndex) {
  RETURN_ON_ERROR(checkNodeConnected(routingInfo, nodeId));
  std::vector<EnableEntry> entries;
  for (const auto &[_, ti] : routingInfo->raw()->targets) {
    if (ti.nodeId == nodeId && ti.diskIndex == diskIndex && needsEnable(ti)) {
      entries.push_back({ti.targetId, nodeId, ti.chainId});
    }
  }
  if (entries.empty()) {
    std::cout << fmt::format("no enableable target found on node {} disk {}\n", nodeId.toUnderType(), diskIndex);
  }
  return entries;
}

// The enableTarget RPC returns once the node's local state recovers; the public state transition additionally
// requires a heartbeat plus a mgmtd chain bump. Confirm mgmtd observed the enable before declaring success.
CoTryTask<void> waitTargetEnabled(AdminEnv &env, flat::TargetId targetId) {
  co_return co_await pollUntil(
      [&]() -> CoTryTask<bool> {
        CO_RETURN_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(/*force=*/false));
        const auto ti = env.mgmtdClientGetter()->getRoutingInfo()->getTarget(targetId);
        co_return ti && (ti->publicState == flat::PublicTargetState::WAITING ||
                         ti->publicState == flat::PublicTargetState::SYNCING ||
                         ti->publicState == flat::PublicTargetState::SERVING);
      },
      fmt::format("target {} public state still offline", targetId.toUnderType()),
      std::chrono::seconds(60));
}

CoTryTask<Dispatcher::OutputTable> handleEnableTarget(IEnv &ienv,
                                                      const argparse::ArgumentParser &parser,
                                                      const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  ENSURE_USAGE(env.mgmtdClientGetter);
  ENSURE_USAGE(env.storageClientGetter);
  Dispatcher::OutputTable table;

  const bool ignoreEcResyncMark = parser.get<bool>("--ignore-ec-resync-mark");
  const bool dryRun = parser.get<bool>("--dry-run");
  const bool skipConfirm = parser.get<bool>("--yes");
  const auto targetIdsOpt = parser.present<std::vector<flat::TargetId::UnderlyingType>>("--target-id");
  const auto nodeIdOpt = parser.present<flat::NodeId::UnderlyingType>("--node-id");
  const auto diskIndexOpt = parser.present<uint32_t>("--disk-index");
  const String dryRunPrefix = dryRun ? "DRY RUN " : "";
  const bool explicitMode = targetIdsOpt.has_value();

  if (!explicitMode && (!nodeIdOpt || !diskIndexOpt)) {
    co_return makeError(StatusCode::kInvalidArg, "either --target-id or both --node-id and --disk-index required");
  }
  if (explicitMode && diskIndexOpt) {
    co_return makeError(StatusCode::kInvalidArg, "--disk-index cannot be combined with --target-id");
  }
  if (explicitMode && nodeIdOpt && targetIdsOpt->size() != 1) {
    co_return makeError(StatusCode::kInvalidArg, "--node-id override requires exactly one --target-id");
  }

  if (dryRun) {
    std::cout << "DRY RUN: no changes will be made\n";
  }

  // Collect the targets to enable. Explicit mode validates every given id up front with hard errors; bulk mode
  // scans routing info for enableable targets on the given node and disk.
  CO_RETURN_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(/*force=*/false));
  auto routingInfo = env.mgmtdClientGetter()->getRoutingInfo();
  if (routingInfo == nullptr || routingInfo->raw() == nullptr) {
    co_return makeError(StorageClientCode::kRoutingError, "routing info is null");
  } else {
    std::cout << fmt::format("Routing info successfully retrieved: {}\n", routingInfo->raw()->routingInfoVersion);
  }

  auto res = explicitMode ? collectExplicitTargets(routingInfo, *targetIdsOpt, nodeIdOpt, ignoreEcResyncMark)
                          : collectTargetsOnDisk(routingInfo, flat::NodeId(*nodeIdOpt), *diskIndexOpt);
  CO_RETURN_ON_ERROR(res);
  auto entries = std::move(*res);

  // Process every collected target identically, stopping on the first error.
  bool userQuit = false;
  for (const auto &entry : entries) {
    // Re-fetch before each target so summary lines reflect the effects of earlier enables. force=false is
    // version-gated and cheap.
    CO_RETURN_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(/*force=*/false));
    routingInfo = env.mgmtdClientGetter()->getRoutingInfo();

    // One summary line per target, with its chain's target states for context when known.
    if (entry.chainId != flat::ChainId(0)) {
      const auto chainInfo = routingInfo->getChain(entry.chainId);
      const auto states =
          chainInfo ? formatTargetStates(routingInfo,
                                         *chainInfo,
                                         [](const auto &ti) { return ti && ti->disabled ? "(disabled)" : ""; })
                    : String("chain not found");
      std::cout << fmt::format("{}target {} (node {}, chain {}) - targets: {} - enable\n",
                               dryRunPrefix,
                               entry.targetId.toUnderType(),
                               entry.nodeId.toUnderType(),
                               entry.chainId.toUnderType(),
                               states);
    } else {
      std::cout << fmt::format("{}target {} (node {}) - enable\n",
                               dryRunPrefix,
                               entry.targetId.toUnderType(),
                               entry.nodeId.toUnderType());
    }

    if (!ignoreEcResyncMark && entry.chainId != flat::ChainId(0)) {
      // The ResyncMark protocol only applies to EC chains: skip the tag lookup for CR chains. Fail closed if
      // EC membership cannot be determined.
      auto ecRes = isEcChain(routingInfo, entry.chainId);
      if (ecRes.hasError()) {
        co_return makeError(ecRes.error().code(),
                            fmt::format("target {}: cannot determine whether chain {} is an EC chain: {}",
                                        entry.targetId.toUnderType(),
                                        entry.chainId.toUnderType(),
                                        ecRes.error().describe()));
      }
      if (*ecRes) {
        auto checkRes = co_await checkResyncMarkCleared(env, entry.targetId, entry.chainId);
        if (checkRes.hasError()) {
          std::cout << fmt::format("    target {}: SKIPPED, {}\n",
                                   entry.targetId.toUnderType(),
                                   checkRes.error().message());
          continue;
        }
      }
    }
    if (dryRun) continue;

    auto confirm =
        skipConfirm ? Confirm::kYes : askConfirm(fmt::format("    target {}: enable?", entry.targetId.toUnderType()));
    if (confirm == Confirm::kNo) {
      std::cout << fmt::format("    target {}: skipped by user\n", entry.targetId.toUnderType());
      continue;
    }
    if (confirm == Confirm::kQuit) {
      userQuit = true;
      break;
    }

    auto res = co_await enableTarget(env, entry.nodeId, entry.targetId);
    if (!res) {
      co_return makeError(
          res.error().code(),
          fmt::format("target {}: enable failed: {}", entry.targetId.toUnderType(), res.error().describe()));
    }

    if (entry.chainId != flat::ChainId(0)) {
      auto waitRes = co_await waitTargetEnabled(env, entry.targetId);
      if (!waitRes) {
        co_return makeError(waitRes.error().code(),
                            fmt::format("target {}: enabled but public state did not recover: {}",
                                        entry.targetId.toUnderType(),
                                        waitRes.error().describe()));
      }
      const auto ti = env.mgmtdClientGetter()->getRoutingInfo()->getTarget(entry.targetId);
      std::cout << fmt::format("    target {}: enabled, public state {}\n",
                               entry.targetId.toUnderType(),
                               ti ? toStringView(ti->publicState) : std::string_view("UNKNOWN"));
    } else {
      std::cout << fmt::format("    target {}: enabled\n", entry.targetId.toUnderType());
    }
  }
  if (userQuit) {
    std::cout << "quit by user\n";
  }

  std::cout << "ALL SUCCESS\n";

  co_return table;
}

}  // namespace
CoTryTask<void> registerEnableTargetHandler(Dispatcher &dispatcher) {
  // "enable-targets" is a backward-compatible alias with the identical implementation.
  CO_RETURN_ON_ERROR(co_await dispatcher.registerHandler(getParser, handleEnableTarget));
  co_return co_await dispatcher.registerHandler(getAliasParser, handleEnableTarget);
}
}  // namespace hf3fs::client::cli
