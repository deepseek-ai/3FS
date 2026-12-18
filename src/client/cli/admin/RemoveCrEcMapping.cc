#include <folly/Conv.h>

#include "AdminEnv.h"
#include "RemoveChain.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "common/utils/RapidCsv.h"
#include "common/utils/Result.h"
#include "fbs/mgmtd/CrEcMappingInfo.h"

namespace hf3fs::client::cli {
namespace {

auto getParser() {
  argparse::ArgumentParser parser("remove-cr-ec-mapping");
  parser.add_argument("--mapping-id").scan<'u', flat::CrEcMappingId::UnderlyingType>().required();
  return parser;
}

CoTryTask<Dispatcher::OutputTable> removeCrEcMapping(IEnv &ienv,
                                                     const argparse::ArgumentParser &parser,
                                                     const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  ENSURE_USAGE(env.mgmtdClientGetter);
  Dispatcher::OutputTable table;

  auto mappingId = flat::CrEcMappingId(parser.get<flat::CrEcMappingId::UnderlyingType>("--mapping-id"));

  CO_RETURN_AND_LOG_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(true));
  auto routingInfo = env.mgmtdClientGetter()->getRoutingInfo();
  if (routingInfo == nullptr || routingInfo->raw() == nullptr) {
    co_return makeError(StorageClientCode::kRoutingError, "routing info is null");
  }
  auto mappingInfo = routingInfo->getCrEcMapping(mappingId);
  if (!mappingInfo) {
    co_return makeError(StorageClientCode::kRoutingError, fmt::format("mapping info for {} not found", mappingId));
  }

  auto res = co_await env.mgmtdClientGetter()->removeCrEcMapping(env.userInfo, mappingId);
  CO_RETURN_ON_ERROR(res);

  table.push_back({fmt::format("Remove CrEcMapping {} succeeded", mappingId.toUnderType())});

  co_return table;
}

}  // namespace

CoTryTask<void> registerRemoveCrEcMappingHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, removeCrEcMapping);
}

}  // namespace hf3fs::client::cli