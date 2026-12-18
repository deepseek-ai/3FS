#include "CreateTarget.h"

#include <folly/Conv.h>

#include "AdminEnv.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "common/utils/RapidCsv.h"
#include "common/utils/Result.h"

namespace hf3fs::client::cli {
namespace {

auto getParser() {
  argparse::ArgumentParser parser("create-target");
  parser.add_argument("--node-id").scan<'u', flat::NodeId::UnderlyingType>().required();
  parser.add_argument("--disk-index").scan<'u', uint32_t>().required();
  parser.add_argument("--target-id").scan<'u', flat::TargetId::UnderlyingType>().required();
  parser.add_argument("--chain-id").scan<'u', flat::ChainId::UnderlyingType>().required();
  parser.add_argument("--chunk-size")
      .nargs(argparse::nargs_pattern::any)
      .help("Accepted for compatibility. The chunk engine allocates sizes on demand.");
  parser.add_argument("--use-new-chunk-engine")
      .default_value(true)
      .implicit_value(true)
      .help("Accepted for compatibility. All targets use the chunk engine.");
  parser.add_argument("--max-disk-space-usage-ratio").scan<'g', double>().default_value(1.0);
  return parser;
}

CoTryTask<Dispatcher::OutputTable> handleCreateTarget(IEnv &ienv,
                                                      const argparse::ArgumentParser &parser,
                                                      const Dispatcher::Args &args) {
  [[maybe_unused]] auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  Dispatcher::OutputTable table;

  auto nodeId = flat::NodeId(parser.get<flat::NodeId::UnderlyingType>("--node-id"));

  storage::CreateTargetReq req;
  req.userInfo = env.userInfo;
  req.targetId = flat::TargetId(parser.get<flat::TargetId::UnderlyingType>("--target-id"));
  req.chainId = flat::ChainId(parser.get<flat::ChainId::UnderlyingType>("--chain-id"));
  req.diskIndex = parser.get<uint32_t>("--disk-index");
  req.maxDiskSpaceUsageRatio = parser.get<double>("--max-disk-space-usage-ratio");

  CO_RETURN_AND_LOG_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(true));
  auto routingInfo = env.mgmtdClientGetter()->getRoutingInfo();
  if (routingInfo == nullptr || routingInfo->raw() == nullptr) {
    co_return makeError(StorageClientCode::kRoutingError, "routing info is null");
  }
  auto chainInfo = routingInfo->getChain(req.chainId);
  if (chainInfo && chainInfo->targets.size() > 1) {
    // chain info exists and the number of replicas is greater than one.
    for (auto target : chainInfo->targets) {
      if (target.targetId == req.targetId && target.publicState == flat::PublicTargetState::LASTSRV) {
        co_return makeError(StorageClientCode::kRoutingError,
                            fmt::format("creation of this target is prohibited {}", target));
      }
    }
  }

  auto client = env.storageClientGetter();
  auto res = co_await client->createTarget(nodeId, req);
  CO_RETURN_ON_ERROR(res);

  table.push_back({fmt::format("Create target {} on disk {} of {} succeeded",
                               req.targetId.toUnderType(),
                               req.diskIndex,
                               nodeId.toUnderType())});

  co_return table;
}

}  // namespace
CoTryTask<void> registerCreateTargetHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handleCreateTarget);
}
}  // namespace hf3fs::client::cli
