#include "SetUniversalTags.h"

#include "AdminEnv.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"

namespace hf3fs::client::cli {
namespace {

const std::map<String, flat::SetTagMode> modeMap = {{"replace", flat::SetTagMode::REPLACE},
                                                    {"update", flat::SetTagMode::UPSERT},
                                                    {"remove", flat::SetTagMode::REMOVE}};

const auto modeChoices = [] {
  std::set<String> choices;
  for (const auto &[k, _] : modeMap) choices.insert(k);
  return choices;
}();

auto getParser() {
  argparse::ArgumentParser parser("set-universal-tags");
  parser.add_description(
      "set tags of an arbitrary universal id (e.g. a client hostname, or a ResyncMark<chainId> mark)");
  parser.add_argument("universal-id");
  parser.add_argument("mode")
      .help(fmt::format("choices: {}", fmt::join(modeChoices, " | ")))
      .action([](const String &mode) {
        ENSURE_USAGE(modeChoices.contains(mode), fmt::format("invalid mode: {}", mode));
        return mode;
      });
  parser.add_argument("tags").remaining().help("tags in k=v form; bare k sets an empty value");
  return parser;
}

CoTryTask<Dispatcher::OutputTable> handleSetUniversalTags(IEnv &ienv,
                                                          const argparse::ArgumentParser &parser,
                                                          const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  ENSURE_USAGE(env.mgmtdClientGetter);
  Dispatcher::OutputTable table;

  const auto universalId = parser.get<String>("universal-id");
  const auto mode = parser.get<String>("mode");
  const auto tagStrs = parser.get<std::vector<String>>("tags");

  std::vector<flat::TagPair> tags;
  for (const auto &s : tagStrs) {
    flat::TagPair tp;
    auto p = s.find('=');
    if (p == String::npos) {
      tp.key = s;
    } else {
      tp.key = s.substr(0, p);
      tp.value = s.substr(p + 1);
    }
    tags.push_back(std::move(tp));
  }

  auto res = co_await env.mgmtdClientGetter()->setUniversalTags(env.userInfo, universalId, tags, modeMap.at(mode));
  CO_RETURN_ON_ERROR(res);
  table.push_back({"UniversalId", universalId});
  table.push_back({"NewTags", fmt::format("[{}]", fmt::join(*res, ","))});
  co_return table;
}
}  // namespace

CoTryTask<void> registerSetUniversalTagsHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handleSetUniversalTags);
}
}  // namespace hf3fs::client::cli
