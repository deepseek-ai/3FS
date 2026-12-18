#include <folly/Conv.h>

#include "AdminEnv.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "common/utils/RapidCsv.h"
#include "common/utils/Result.h"
#include "fbs/mgmtd/CrEcMappingInfo.h"
#include "fbs/mgmtd/MgmtdTypes.h"

namespace hf3fs::client::cli {
namespace {

auto getParser() {
  argparse::ArgumentParser parser("update-cr-ec-mapping");
  parser.add_argument("--mapping-id").scan<'u', flat::CrEcMappingId::UnderlyingType>().required();
  parser.add_argument("--cr-chain-table-version").scan<'u', uint32_t>().required();
  parser.add_argument("--ec-chain-table-version").scan<'u', uint32_t>().required();
  return parser;
}

CoTryTask<Dispatcher::OutputTable> updateCrEcMapping(IEnv &ienv,
                                                     const argparse::ArgumentParser &parser,
                                                     const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  ENSURE_USAGE(env.mgmtdClientGetter);
  Dispatcher::OutputTable table;

  auto mappingId = flat::CrEcMappingId(parser.get<flat::CrEcMappingId::UnderlyingType>("--mapping-id"));
  auto crChainTableVersion = flat::ChainTableVersion(parser.get<uint32_t>("--cr-chain-table-version"));
  auto ecChainTableVersion = flat::ChainTableVersion(parser.get<uint32_t>("--ec-chain-table-version"));

  CO_RETURN_AND_LOG_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(true));
  auto routingInfo = env.mgmtdClientGetter()->getRoutingInfo();
  if (routingInfo == nullptr || routingInfo->raw() == nullptr) {
    co_return makeError(StorageClientCode::kRoutingError, "routing info is null");
  }
  auto mappingInfo = routingInfo->getCrEcMapping(mappingId);
  if (!mappingInfo) {
    co_return makeError(StorageClientCode::kRoutingError, fmt::format("mapping info for {} not found", mappingId));
  }

  auto res = co_await env.mgmtdClientGetter()->updateCrEcMapping(env.userInfo,
                                                                 mappingId,
                                                                 crChainTableVersion,
                                                                 ecChainTableVersion);
  CO_RETURN_ON_ERROR(res);

  table.push_back({fmt::format("Update CrEcMapping {} succeeded", mappingId.toUnderType())});

  co_return table;
}

}  // namespace

CoTryTask<void> registerUpdateCrEcMappingHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, updateCrEcMapping);
}

}  // namespace hf3fs::client::cli