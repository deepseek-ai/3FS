#include <folly/Conv.h>

#include "AdminEnv.h"
#include "RemoveTarget.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "common/serde/Serde.h"
#include "common/utils/RapidCsv.h"
#include "common/utils/Result.h"

namespace hf3fs::client::cli {
namespace {

auto getParser() {
  argparse::ArgumentParser parser("query-targets");
  parser.add_argument("--node-id").scan<'u', flat::NodeId::UnderlyingType>().required();
  return parser;
}

CoTryTask<Dispatcher::OutputTable> handleQueryTargets(IEnv &ienv,
                                                      const argparse::ArgumentParser &parser,
                                                      const Dispatcher::Args &args) {
  [[maybe_unused]] auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  Dispatcher::OutputTable table;

  storage::QueryTargetsReq req;

  flat::NodeId nodeId{};
  auto nodeIdResult = parser.present<flat::NodeId::UnderlyingType>("--node-id");
  if (nodeIdResult.has_value()) {
    nodeId = flat::NodeId{nodeIdResult.value()};
  } else {
    co_return makeError(StorageClientCode::kRoutingError, "node id is unknown");
  }

  auto client = env.storageClientGetter();
  auto res = co_await client->queryTargets(nodeId, req);
  CO_RETURN_ON_ERROR(res);
  fmt::println("{}", serde::toJsonString(*res, false, true));

  co_return table;
}

}  // namespace

CoTryTask<void> registerQueryTargetsHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handleQueryTargets);
}

}  // namespace hf3fs::client::cli
