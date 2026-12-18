#include <cstdlib>
#include <fmt/chrono.h>
#include <folly/Conv.h>
#include <folly/logging/xlog.h>
#include <fstream>
#include <optional>

#include "AdminEnv.h"
#include "Stat.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "client/storage/StorageClient.h"
#include "common/utils/Result.h"
#include "common/utils/Status.h"
#include "common/utils/StringUtils.h"
#include "common/utils/Transform.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/FileOperation.h"
#include "fbs/meta/Schema.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fmt/core.h"
#include "scn/scan/scan.h"
#include "scn/tuple_return/tuple_return.h"

namespace hf3fs::client::cli {
namespace {
auto parseSync() {
  argparse::ArgumentParser parser("force-sync");
  parser.add_argument("path");
  parser.add_argument("-L", "--follow-link").default_value(false).implicit_value(true);
  parser.add_argument("--inode").default_value(false).implicit_value(true);
  parser.add_argument("--inodes").default_value(false).implicit_value(true);
  return parser;
}

CoTryTask<Dispatcher::OutputTable> handleSync(IEnv &ienv,
                                              const argparse::ArgumentParser &parser,
                                              const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  Dispatcher::OutputTable table;

  auto path = parser.get<std::string>("path");
  auto followLastSymlink = parser.get<bool>("-L");
  auto inode = parser.get<bool>("--inode");
  auto inodes = parser.get<bool>("--inodes");

  auto inodeIds = std::vector<meta::InodeId>();
  if (inode) {
    auto [r, v] = scn::scan_tuple<uint64_t>(path, "{:i}");
    if (!r) co_return makeError(StatusCode::kInvalidArg, fmt::format("invalid inodeid: {}", r.error().msg()));
    inodeIds.push_back(meta::InodeId(v));
  } else if (inodes) {
    std::ifstream file(path);
    std::string line;
    std::vector<std::string> lines;
    while (std::getline(file, line)) {
      lines.push_back(line);
      auto [r, v] = scn::scan_tuple<uint64_t>(line, "{:i}");
      if (!r) co_return makeError(StatusCode::kInvalidArg, fmt::format("invalid inodeid: {}", r.error().msg()));
      inodeIds.push_back(meta::InodeId(v));
    }
    file.close();
  } else {
    auto res = co_await env.metaClientGetter()->stat(env.userInfo, env.currentDirId, Path(path), followLastSymlink);
    CO_RETURN_ON_ERROR(res);
    inodeIds.push_back(res->id);
  }

  for (auto inodeId : inodeIds) {
    auto res =
        co_await env.metaClientGetter()->sync(env.userInfo, inodeId, true, std::nullopt, std::nullopt, std::nullopt);
    auto length = res ? res->asFile().length : -res.error().code();
    table.push_back({inodeId.toHexString(), folly::to<std::string>(length)});
  }

  co_return table;
}

}  // namespace
CoTryTask<void> registerSyncHandler(Dispatcher &dispatcher) {
  CO_RETURN_ON_ERROR(co_await dispatcher.registerHandler(parseSync, handleSync));
  co_return Void{};
}

}  // namespace hf3fs::client::cli