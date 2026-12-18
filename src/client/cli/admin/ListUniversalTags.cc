#include "ListUniversalTags.h"

#include "AdminEnv.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"

namespace hf3fs::client::cli {
namespace {

auto getParser() {
  argparse::ArgumentParser parser("list-universal-tags");
  parser.add_description("list universal tags stored in mgmtd (e.g. ResyncMark<chainId> marks, client hostnames)");
  parser.add_argument("-p", "--prefix")
      .default_value(String{})
      .help("only list universal ids starting with this prefix; default lists everything");
  return parser;
}

CoTryTask<Dispatcher::OutputTable> handleListUniversalTags(IEnv &ienv,
                                                           const argparse::ArgumentParser &parser,
                                                           const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  ENSURE_USAGE(env.mgmtdClientGetter);
  Dispatcher::OutputTable table;

  const auto prefix = parser.get<String>("--prefix");

  auto res = co_await env.mgmtdClientGetter()->listUniversalTags(prefix);
  CO_RETURN_ON_ERROR(res);

  table.push_back({"UniversalId", "Tags"});
  for (const auto &entry : *res) {
    table.push_back({entry.universalId, fmt::format("[{}]", fmt::join(entry.tags, ","))});
  }
  co_return table;
}
}  // namespace

CoTryTask<void> registerListUniversalTagsHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handleListUniversalTags);
}
}  // namespace hf3fs::client::cli
