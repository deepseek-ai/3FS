#include "RemoveOrphanTargets.h"

#include <algorithm>
#include <folly/Conv.h>
#include <set>

#include "AdminEnv.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "common/utils/Result.h"

namespace hf3fs::client::cli {
namespace {

auto getParser() {
  argparse::ArgumentParser parser("remove-orphan-targets");
  parser.add_argument("--target-ids").scan<'u', flat::TargetId::UnderlyingType>().nargs(argparse::nargs_pattern::any);
  parser.add_argument("--force").default_value(false).implicit_value(true);
  parser.add_argument("--dry-run").default_value(false).implicit_value(true);
  return parser;
}

CoTryTask<Dispatcher::OutputTable> removeOrphanTargets(IEnv &ienv,
                                                       const argparse::ArgumentParser &parser,
                                                       const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  ENSURE_USAGE(env.mgmtdClientGetter);
  Dispatcher::OutputTable table;

  const auto force = parser.get<bool>("--force");
  const auto dryRun = parser.get<bool>("--dry-run");
  const auto targetIdValues = parser.present<std::vector<flat::TargetId::UnderlyingType>>("--target-ids");

  // Build a filter set if specific target IDs were provided.
  robin_hood::unordered_set<flat::TargetId> filterSet;
  if (targetIdValues.has_value()) {
    for (auto id : *targetIdValues) {
      filterSet.insert(flat::TargetId(id));
    }
  }

  // List orphan targets from mgmtd.
  auto rsp = co_await env.mgmtdClientGetter()->listOrphanTargets();
  CO_RETURN_ON_ERROR(rsp);
  auto orphanTargets = rsp->targets;

  // A force-removed target stays in mgmtd's target map (detached from any chain) until the next
  // primary transition, showing up in neither the chain view nor the orphan list. Merge such
  // chain-detached targets in so they can be removed here as well.
  CO_RETURN_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(/*force=*/true));
  auto routingInfo = env.mgmtdClientGetter()->getRoutingInfo();
  std::set<flat::TargetId> listed;
  for (const auto &ti : orphanTargets) {
    listed.insert(ti.targetId);
  }
  std::set<flat::TargetId> inChain;
  for (const auto &[_, ci] : routingInfo->raw()->chains) {
    for (const auto &cti : ci.targets) {
      inChain.insert(cti.targetId);
    }
  }
  for (const auto &[tid, ti] : routingInfo->raw()->targets) {
    if (!inChain.count(tid) && !listed.count(tid)) {
      orphanTargets.push_back(ti);
    }
  }
  std::sort(orphanTargets.begin(), orphanTargets.end(), [](const auto &a, const auto &b) {
    return a.targetId < b.targetId;
  });

  if (orphanTargets.empty()) {
    table.push_back({"No orphan targets found."});
    co_return table;
  }

  table.push_back({"TargetId", "NodeId", "Status"});

  for (const auto &ti : orphanTargets) {
    // Apply filter if target IDs were specified.
    if (!filterSet.empty() && !filterSet.contains(ti.targetId)) {
      continue;
    }

    if (!ti.nodeId.has_value()) {
      table.push_back({std::to_string(ti.targetId), "N/A", "SKIPPED: unknown node"});
      continue;
    }

    auto nodeId = *ti.nodeId;

    if (dryRun) {
      table.push_back({std::to_string(ti.targetId), std::to_string(nodeId), "DRY-RUN: would remove"});
      continue;
    }

    // Step 1: Offline the target on the storage node.
    storage::OfflineTargetReq offlineReq;
    offlineReq.userInfo = env.userInfo;
    offlineReq.targetId = ti.targetId;
    offlineReq.force = force;
    auto offlineRes = co_await env.storageClientGetter()->offlineTarget(nodeId, offlineReq);
    if (offlineRes.hasError()) {
      table.push_back({std::to_string(ti.targetId),
                       std::to_string(nodeId),
                       fmt::format("FAILED offline: {}", offlineRes.error().message())});
      continue;
    }

    // Step 2: Remove the target on the storage node.
    storage::RemoveTargetReq removeReq;
    removeReq.userInfo = env.userInfo;
    removeReq.targetId = ti.targetId;
    removeReq.force = force;
    auto removeRes = co_await env.storageClientGetter()->removeTarget(nodeId, removeReq);
    if (removeRes.hasError()) {
      table.push_back({std::to_string(ti.targetId),
                       std::to_string(nodeId),
                       fmt::format("FAILED remove: {}", removeRes.error().message())});
      continue;
    }

    table.push_back({std::to_string(ti.targetId), std::to_string(nodeId), "OK"});
  }

  co_return table;
}

}  // namespace

CoTryTask<void> registerRemoveOrphanTargetsHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, removeOrphanTargets);
}

}  // namespace hf3fs::client::cli
