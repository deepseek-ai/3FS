#include "OfflineTargets.h"

#include <algorithm>
#include <folly/Conv.h>
#include <iostream>

#include "AdminEnv.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "common/utils/RapidCsv.h"
#include "common/utils/Result.h"

namespace hf3fs::client::cli {
namespace {

auto getParser() {
  argparse::ArgumentParser parser("offline-targets");
  parser.add_argument("--node-id").scan<'u', flat::NodeId::UnderlyingType>().required();
  parser.add_argument("--disk").scan<'u', uint32_t>();
  parser.add_argument("--force").default_value(false).implicit_value(true);
#ifdef HF3FS_ENABLE_OFFLINE_TARGETS_SKIP_CONFIRM
  parser.add_argument("--absolutely").default_value(false).implicit_value(true).help("skip confirmation prompt");
#endif
  return parser;
}

CoTryTask<Dispatcher::OutputTable> handleOfflineTargets(IEnv &ienv,
                                                        const argparse::ArgumentParser &parser,
                                                        const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  Dispatcher::OutputTable table;

  auto nodeId = flat::NodeId(parser.get<flat::NodeId::UnderlyingType>("--node-id"));
  auto diskOpt = parser.present<uint32_t>("--disk");
  auto force = parser.get<bool>("--force");
#ifdef HF3FS_ENABLE_OFFLINE_TARGETS_SKIP_CONFIRM
  const bool skipConfirm = parser.get<bool>("--absolutely");
#else
  const bool skipConfirm = false;
#endif

  CO_RETURN_AND_LOG_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(true));
  auto routingInfo = env.mgmtdClientGetter()->getRoutingInfo();
  if (routingInfo == nullptr || routingInfo->raw() == nullptr) {
    co_return makeError(StorageClientCode::kRoutingError, "routing info is null");
  }

  // Collect all targets that belong to the given node (and optionally disk).
  std::vector<flat::TargetId> targetsToOffline;
  for (const auto &[targetId, targetInfo] : routingInfo->raw()->targets) {
    if (!targetInfo.nodeId.has_value() || targetInfo.nodeId.value() != nodeId) {
      continue;
    }
    if (diskOpt.has_value()) {
      if (!targetInfo.diskIndex.has_value() || targetInfo.diskIndex.value() != diskOpt.value()) {
        continue;
      }
    }
    targetsToOffline.push_back(targetId);
  }

  std::sort(targetsToOffline.begin(), targetsToOffline.end());

  if (targetsToOffline.empty()) {
    if (diskOpt.has_value()) {
      co_return makeError(StorageClientCode::kRoutingError,
                          fmt::format("no target found on node {} disk {}", nodeId.toUnderType(), diskOpt.value()));
    }
    co_return makeError(StorageClientCode::kRoutingError,
                        fmt::format("no target found on node {}", nodeId.toUnderType()));
  }

  // Dangerous operation: require explicit confirmation from the user.
  fmt::print("WARNING: This will OFFLINE the following {} target(s) on node {}{}:\n",
             targetsToOffline.size(),
             nodeId.toUnderType(),
             diskOpt.has_value() ? fmt::format(" disk {}", diskOpt.value()) : "");
  for (const auto &targetId : targetsToOffline) {
    fmt::print("  {}\n", targetId.toUnderType());
  }
  if (!skipConfirm) {
    auto confirmStr = fmt::format("offline {} targets on node {}", targetsToOffline.size(), nodeId.toUnderType());
    fmt::print("This is a dangerous operation. To confirm, type exactly the following string and press enter:\n");
    fmt::print("  {}\n", confirmStr);
    fmt::print("> ");
    fflush(stdout);

    std::string confirm;
    std::getline(std::cin, confirm);
    if (confirm != confirmStr) {
      co_return makeError(StatusCode::kInvalidArg, "confirmation string did not match, aborted");
    }
  }

  auto client = env.storageClientGetter();
  size_t succeeded = 0;
  std::vector<std::string> failures;
  for (const auto &targetId : targetsToOffline) {
    storage::OfflineTargetReq req;
    req.userInfo = env.userInfo;
    req.targetId = targetId;
    req.force = force;

    auto res = co_await client->offlineTarget(nodeId, req);
    if (res.hasError()) {
      failures.push_back(fmt::format("target {}: {}", targetId.toUnderType(), res.error().describe()));
      table.push_back({fmt::format("Offline target {} of {} failed: {}",
                                   targetId.toUnderType(),
                                   nodeId.toUnderType(),
                                   res.error().describe())});
    } else {
      ++succeeded;
      table.push_back({fmt::format("Offline target {} of {} succeeded", targetId.toUnderType(), nodeId.toUnderType())});
    }
  }

  table.push_back({fmt::format("Done: {} succeeded, {} failed (out of {} targets)",
                               succeeded,
                               failures.size(),
                               targetsToOffline.size())});

  if (!failures.empty()) {
    co_return makeError(StorageClientCode::kRemoteIOError,
                        fmt::format("{} of {} targets failed to offline", failures.size(), targetsToOffline.size()));
  }

  co_return table;
}

}  // namespace
CoTryTask<void> registerOfflineTargetsHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handleOfflineTargets);
}
}  // namespace hf3fs::client::cli
