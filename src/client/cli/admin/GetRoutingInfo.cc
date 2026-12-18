#include "GetRoutingInfo.h"

#include <fstream>

#include "AdminEnv.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "common/serde/Serde.h"

namespace hf3fs::client::cli {
namespace {

auto getParser() {
  argparse::ArgumentParser parser("get-routing-info");
  parser.add_argument("json-file-path")
      .nargs(argparse::nargs_pattern::optional)
      .help("output JSON file path (overwritten if it exists); stdout if omitted");
  return parser;
}

CoTryTask<Dispatcher::OutputTable> handleGetRoutingInfo(IEnv &ienv,
                                                        const argparse::ArgumentParser &parser,
                                                        const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());

  auto jsonFilePath = parser.present<std::string>("json-file-path");
  ENSURE_USAGE(!jsonFilePath || !jsonFilePath->empty(), "json-file-path must not be empty");

  auto mgmtdClient = env.unsafeMgmtdClientGetter();
  CO_RETURN_ON_ERROR(co_await mgmtdClient->refreshRoutingInfo(/*force=*/true));
  auto routingInfo = mgmtdClient->getRoutingInfo();
  if (!routingInfo || !routingInfo->raw()) {
    co_return makeError(MgmtdClientCode::kRoutingInfoNotReady);
  }

  auto json = serde::toJsonString(*routingInfo->raw(), /*sortKeys=*/false, /*prettyFormatting=*/true);
  if (!jsonFilePath) {
    co_return Dispatcher::OutputTable{{std::move(json)}};
  }

  std::ofstream output(*jsonFilePath);
  if (!output) {
    co_return makeError(StatusCode::kIOError, fmt::format("failed to open output file {}", *jsonFilePath));
  }
  output << json << '\n';
  output.close();
  if (!output) {
    co_return makeError(StatusCode::kIOError, fmt::format("failed to write output file {}", *jsonFilePath));
  }
  co_return Dispatcher::OutputTable{{fmt::format("Exported routing info to {}", *jsonFilePath)}};
}
}  // namespace

CoTryTask<void> registerGetRoutingInfoHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handleGetRoutingInfo);
}
}  // namespace hf3fs::client::cli
