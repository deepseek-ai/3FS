#include <folly/Conv.h>
#include <folly/dynamic.h>
#include <folly/json.h>
#include <fstream>

#include "AdminEnv.h"
#include "ListChains.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/utils/Result.h"

namespace hf3fs::client::cli {
namespace {

auto getParser() {
  argparse::ArgumentParser parser("list-cr-ec-mapping");
  parser.add_argument("--dump");
  return parser;
}

CoTryTask<Dispatcher::OutputTable> handleListCrEcMapping(IEnv &ienv,
                                                         const argparse::ArgumentParser &parser,
                                                         const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  Dispatcher::OutputTable table;

  CO_RETURN_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(/*force=*/true));
  auto routingInfo = env.mgmtdClientGetter()->getRoutingInfo();

  table.push_back({"id", "mapping"});
  for (const auto &[mid, mapping] : routingInfo->raw()->crEcMappings) {
    auto midStr = std::to_string(mid.toUnderType());
    auto mappingStr = fmt::format("CR Table: {} @ Version: {} (group size: {}) -> EC Table: {} @ Version: {} ({} + {})",
                                  mapping.crChainTableId,
                                  mapping.crChainTableVersion,
                                  mapping.crGroupSize,
                                  mapping.ecChainTableId,
                                  mapping.ecChainTableVersion,
                                  mapping.encodingArgs.dataFragments,
                                  mapping.encodingArgs.parityFragments);
    table.push_back({midStr, mappingStr});
  }

  if (auto dump = parser.present("dump"); dump) {
    auto mapping = storage::client::blob::StorageClientBlobImpl::CrEcMapping::create(routingInfo->raw());
    CO_RETURN_ON_ERROR(mapping);
    auto file = std::ofstream(*dump);
    for (auto &[crChain, mapping] : mapping->get()->chainsMapping) {
      folly::dynamic line = folly::dynamic::object();
      line["cr_chain"] = crChain;
      std::vector<folly::dynamic> ecChains;
      ecChains.reserve(mapping.chains.size());
      for (auto chain : mapping.chains) {
        ecChains.push_back(chain);
      }
      line["ec_chains"] = folly::dynamic::array(ecChains);
      file << folly::toJson(line) << std::endl;
    }
  }

  co_return table;
}
}  // namespace
CoTryTask<void> registerListCrEcMappingHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handleListCrEcMapping);
}
}  // namespace hf3fs::client::cli
