#include "RemoveChain.h"

#include <folly/Conv.h>

#include "AdminEnv.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "common/utils/RapidCsv.h"
#include "common/utils/Result.h"

namespace hf3fs::client::cli {
namespace {

auto getParser() {
  argparse::ArgumentParser parser("remove-chain");
  parser.add_argument("--chain-id").scan<'u', flat::ChainId::UnderlyingType>().required();
  return parser;
}

CoTryTask<Dispatcher::OutputTable> removeChain(IEnv &ienv,
                                               const argparse::ArgumentParser &parser,
                                               const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  ENSURE_USAGE(env.mgmtdClientGetter);
  Dispatcher::OutputTable table;

  auto chainId = flat::ChainId(parser.get<flat::ChainId::UnderlyingType>("--chain-id"));

  CO_RETURN_AND_LOG_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(true));
  auto routingInfo = env.mgmtdClientGetter()->getRoutingInfo();
  if (routingInfo == nullptr || routingInfo->raw() == nullptr) {
    co_return makeError(StorageClientCode::kRoutingError, "routing info is null");
  }
  auto chainInfo = routingInfo->getChain(chainId);
  if (!chainInfo) {
    co_return makeError(StorageClientCode::kRoutingError, fmt::format("chain info for {} not found", chainId));
  }

  auto res = co_await env.mgmtdClientGetter()->removeChain(env.userInfo, chainId);
  CO_RETURN_ON_ERROR(res);

  table.push_back({fmt::format("Remove chain {} succeeded", chainId.toUnderType())});

  co_return table;
}

}  // namespace

CoTryTask<void> registerRemoveChainHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, removeChain);
}

}  // namespace hf3fs::client::cli