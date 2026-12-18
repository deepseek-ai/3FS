#include "DisableTarget.h"

#include <folly/Conv.h>

#include "AdminEnv.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "common/utils/RapidCsv.h"
#include "common/utils/Result.h"

namespace hf3fs::client::cli {
namespace {

auto getParser() {
  argparse::ArgumentParser parser("disable-target");
  parser.add_argument("--target-id").scan<'u', flat::TargetId::UnderlyingType>().required();
  return parser;
}

CoTryTask<Dispatcher::OutputTable> handleDisableTarget(IEnv &ienv,
                                                       const argparse::ArgumentParser &parser,
                                                       const Dispatcher::Args &args) {
  [[maybe_unused]] auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  Dispatcher::OutputTable table;

  auto targetId = flat::TargetId(parser.get<flat::TargetId::UnderlyingType>("--target-id"));
  CO_RETURN_ON_ERROR(co_await env.mgmtdClientGetter()->disableTarget(env.userInfo, targetId));
  table.push_back({fmt::format("target {} set disabled in routing info succeeded", targetId.toUnderType())});

  co_return table;
}

}  // namespace
CoTryTask<void> registerDisableTargetHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handleDisableTarget);
}
}  // namespace hf3fs::client::cli
