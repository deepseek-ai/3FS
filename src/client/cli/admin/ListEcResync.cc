#include "ListEcResync.h"

#include <folly/Conv.h>

#include "AdminEnv.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "common/utils/MagicEnum.hpp"
#include "ec_worker/utils/ResyncUtils.h"

namespace hf3fs::client::cli {
namespace {

auto getParser() {
  argparse::ArgumentParser parser("list-ec-resync");
  parser.add_argument("-f", "--fdb-cluster-file").default_value(std::string{"./fdb.cluster"});
  return parser;
}

CoTryTask<Dispatcher::OutputTable> handle(IEnv &ienv,
                                          const argparse::ArgumentParser &parser,
                                          const Dispatcher::Args &args) {
  [[maybe_unused]] auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  Dispatcher::OutputTable table;

  const auto &fdbClusterFile = parser.get<std::string>("fdb-cluster-file");

  ec_worker::server::ResyncUtils::Options options;
  options.fdbClusterFile = fdbClusterFile;
  auto resyncUtils = std::make_unique<ec_worker::server::ResyncUtils>(options);
  auto vec = co_await resyncUtils->listResync();
  CO_RETURN_AND_LOG_ON_ERROR(vec);

  for (auto &[targetId, status] : vec.value()) {
    std::vector<std::string> row{std::to_string(targetId.toUnderType()),
                                 String(magic_enum::enum_name(status.state)),
                                 status.lastServeTime.YmdHMS()};
    if (status.state == ec_worker::server::ChainResyncState::TARGET_CREATED ||
        status.state == ec_worker::server::ChainResyncState::RECONSTRUCTED) {
      row.push_back(std::to_string(status.backupChainId));
      row.push_back(std::to_string(status.backupTargetId));
      if (status.backupNodeId != 0) {
        row.push_back(std::to_string(status.backupNodeId.toUnderType()));
        row.push_back(std::to_string(status.backupDiskIndex));
      } else {
        // status written by an old version does not record the backup disk location.
        row.push_back("-");
        row.push_back("-");
      }
    }
    table.push_back(row);
  }

  co_return table;
}

}  // namespace
CoTryTask<void> registerListEcResyncHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handle);
}
}  // namespace hf3fs::client::cli