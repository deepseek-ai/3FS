#include "CreateTargets.h"

#include <folly/Conv.h>

#include "AdminEnv.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "common/utils/RapidCsv.h"

namespace hf3fs::client::cli {
namespace {

auto getParser() {
  argparse::ArgumentParser parser("create-targets");
  parser.add_argument("--node-id").scan<'u', flat::NodeId::UnderlyingType>().required();
  parser.add_argument("--disk-index").scan<'u', uint32_t>().nargs(argparse::nargs_pattern::at_least_one);
  parser.add_argument("--allow-existing-target").default_value(false).implicit_value(true);
  parser.add_argument("--use-new-chunk-engine")
      .default_value(true)
      .implicit_value(true)
      .help("Accepted for compatibility. All targets use the chunk engine.");
  parser.add_argument("--max-disk-space-usage-ratio").scan<'g', double>().default_value(1.0);
  parser.add_argument("--force").default_value(false).implicit_value(true);
  return parser;
}

robin_hood::unordered_set<flat::TargetId> getEcTargets(std::shared_ptr<flat::RoutingInfo> ri) {
  robin_hood::unordered_set<flat::TargetId> res;
  for (auto &[_, mapping] : ri->crEcMappings) {
    auto chainTable = ri->getChainTable(mapping.ecChainTableId, mapping.ecChainTableVersion);
    for (auto chain : chainTable->chains) {
      auto ci = ri->getChain(chain);
      for (auto &ti : ci->targets) {
        res.insert(ti.targetId);
      }
    }
  }
  return res;
}

CoTryTask<Dispatcher::OutputTable> handleCreateTarget(IEnv &ienv,
                                                      const argparse::ArgumentParser &parser,
                                                      const Dispatcher::Args &args) {
  [[maybe_unused]] auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  Dispatcher::OutputTable table;

  auto nodeId = flat::NodeId(parser.get<flat::NodeId::UnderlyingType>("--node-id"));
  auto diskIndexes = parser.get<std::vector<uint32_t>>("--disk-index");
  auto diskIndexSet = std::set<uint32_t>(diskIndexes.begin(), diskIndexes.end());
  auto allowExistingTarget = parser.get<bool>("--allow-existing-target");
  auto maxDiskSpaceUsageRatio = parser.get<double>("--max-disk-space-usage-ratio");
  auto force = parser.get<bool>("--force");

  CO_RETURN_AND_LOG_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(true));
  auto routingInfo = env.mgmtdClientGetter()->getRoutingInfo();
  auto rawRoutingInfo = routingInfo->raw();
  if (routingInfo == nullptr || rawRoutingInfo == nullptr) {
    co_return makeError(StorageClientCode::kRoutingError, "routing info is null");
  }
  auto ecTargets = getEcTargets(rawRoutingInfo);
  auto maybeKvCache = env.clusterId.find("kvcache") != std::string::npos;
  for (auto &[targetId, targetInfo] : rawRoutingInfo->targets) {
    if (targetInfo.nodeId == nodeId && targetInfo.diskIndex && diskIndexSet.contains(*targetInfo.diskIndex)) {
      if (targetInfo.publicState == flat::PublicTargetState::LASTSRV) {
        auto chainInfo = routingInfo->getChain(targetInfo.chainId);
        if (chainInfo->targets.size() > 1 && !force) {
          std::cout << fmt::format("creation of this target is prohibited {}, skip\n", targetInfo);
          continue;
        }
      }

      if (ecTargets.contains(targetId)) {
        if (maybeKvCache) {
          std::cout << fmt::format("force creating ec target {} on kvcache cluster\n", targetId);
        } else if (!targetInfo.disabled) {
          std::cout << fmt::format("create ec target without disable is prohibited {}, skip\n", targetInfo);
          continue;
        }
      }

      storage::CreateTargetReq req;
      req.userInfo = env.userInfo;
      req.targetId = targetId;
      req.chainId = targetInfo.chainId;
      req.diskIndex = *targetInfo.diskIndex;
      req.allowExistingTarget = allowExistingTarget;
      req.maxDiskSpaceUsageRatio = maxDiskSpaceUsageRatio;
      auto client = env.storageClientGetter();
      auto res = co_await client->createTarget(nodeId, req);
      CO_RETURN_ON_ERROR(res);

      std::cout << fmt::format("Create target {} on disk {} of {} succeeded\n",
                               req.targetId.toUnderType(),
                               req.diskIndex,
                               nodeId.toUnderType());
    }
  }

  co_return table;
}

}  // namespace

CoTryTask<void> registerCreateTargetsHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handleCreateTarget);
}

}  // namespace hf3fs::client::cli
