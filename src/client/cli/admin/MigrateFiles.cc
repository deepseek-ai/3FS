#include <algorithm>
#include <cstdint>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/CurrentExecutor.h>
#include <folly/experimental/coro/Invoke.h>
#include <folly/futures/Future.h>
#include <folly/logging/xlog.h>
#include <memory>
#include <utility>
#include <vector>

#include "AdminEnv.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/IEnv.h"
#include "client/cli/common/Utils.h"
#include "common/logging/LogHelper.h"
#include "common/utils/Result.h"
#include "migration/store/JobStore.h"
#include "migration/worker/JobExecutor.h"

namespace hf3fs::client::cli {
namespace {

auto getParser() {
  argparse::ArgumentParser parser("migrate-files");

  // shared parameters
  parser.add_argument("--config").default_value(std::string{"migration.toml"}).help("Path of migration config");
  parser.add_argument("-T", "--num_exec_threads")
      .default_value(uint32_t{0})
      .scan<'u', uint32_t>()
      .help("Number of work threads");
  parser.add_argument("-C", "--max_running_jobs")
      .default_value(uint32_t{0})
      .scan<'u', uint32_t>()
      .help("Max number of running jobs");

  // parameters for manual/test mode
  parser.add_argument("-p", "--paths").nargs(argparse::nargs_pattern::any).help("Migrate files in this path");
  parser.add_argument("-t", "--cutoff_time")
      .default_value(UtcClock::secondsSinceEpoch())
      .scan<'i', int64_t>()
      .help("Migrate files with modified time before this value (Unix epoch time in seconds)");
  parser.add_argument("-b", "--cutoff_size")
      .default_value(uint64_t{2_MB})
      .scan<'u', uint64_t>()
      .help("Migrate files with size greater than this value (bytes)");
  parser.add_argument("-d", "--dst_table_id")
      .default_value(uint32_t{1})
      .scan<'u', uint32_t>()
      .help("Migrate files to this chain table");
  parser.add_argument("-s", "--chunk_size")
      .default_value(uint64_t{2_MB})
      .scan<'u', uint64_t>()
      .help("Chunk size for migrated files");
  parser.add_argument("-S", "--stripe_size")
      .default_value(uint32_t{16})
      .scan<'u', uint32_t>()
      .help("Stripe size of migrated files");
  parser.add_argument("-I", "--transition_secs")
      .default_value(uint32_t{3600})
      .scan<'u', uint32_t>()
      .help("Remove the source chunks after waiting for this long (secs)");
  parser.add_argument("-E", "--continue_on_err")
      .default_value(false)
      .implicit_value(true)
      .help("Continue the migration even if there are IO errors");

  // parameters for loop forever mode
  parser.add_argument("-L", "--loop_forever")
      .default_value(false)
      .implicit_value(true)
      .help("Run in loop forever mode");

  return parser;
}

CoTryTask<Dispatcher::OutputTable> migrateFiles(IEnv &ienv,
                                                const argparse::ArgumentParser &parser,
                                                const Dispatcher::Args &args) {
  boost::ignore_unused(args);
  auto &env = dynamic_cast<AdminEnv &>(ienv);

  const auto &configPathStr = parser.get<std::string>("config");
  const auto numExecThreads = parser.get<uint32_t>("num_exec_threads");
  const auto maxRunningJobs = parser.get<uint32_t>("max_running_jobs");

  const auto paths = parser.get<std::vector<std::string>>("paths");
  const auto cutoffTime = parser.get<int64_t>("cutoff_time");
  const auto cutoffSize = parser.get<uint64_t>("cutoff_size");
  const auto dstTableId = parser.get<uint32_t>("dst_table_id");
  const auto chunkSize = parser.get<uint64_t>("chunk_size");
  const auto stripeSize = parser.get<uint32_t>("stripe_size");
  const auto transitionSecs = parser.get<uint32_t>("transition_secs");
  const auto continueOnErr = parser.get<bool>("continue_on_err");
  const auto loopForever = parser.get<bool>("loop_forever");

  auto mgmtdClient = env.mgmtdClientGetter();
  auto metaClient = env.metaClientGetter();
  auto storageClient = env.storageClientGetter();
  auto userInfo = env.userInfo;

  migration::JobExecutor::Config config;
  Path configPath(configPathStr);

  if (boost::filesystem::exists(configPath)) {
    auto configRes = config.atomicallyUpdate(Path(configPath), false /*isHotUpdate*/);
    CO_RETURN_ON_ERROR(configRes);
  }

  if (numExecThreads > 0) config.set_num_exec_threads(numExecThreads);
  if (maxRunningJobs > 0) config.set_max_running_jobs(maxRunningJobs);

  migration::JobExecutor executor(*mgmtdClient, *metaClient, *storageClient, userInfo, config);

  auto initRes = executor.initialize();
  CO_RETURN_ON_ERROR(initRes);

  Dispatcher::OutputTable table = {
      {"Id", "Path", "Cutoff Time", "Cutoff Size", "Chunk Size", "Stripe Size", "Transition Secs"}};

  for (const auto &path : paths) {
    XLOGF(INFO, "Migrating files in '{}' to chain table {}", path, dstTableId);
    migration::JobReq req = {
        .cmd = migration::Command::Start,
        .path = Path(path),
        .cutoffTime = UtcTime::from(std::chrono::seconds(cutoffTime)),
        .cutoffSize = cutoffSize,
        .priority = 0,
        .dstTableId = flat::ChainTableId(dstTableId),
        .chunkSize = chunkSize,
        .stripeSize = stripeSize,
        .transitionSecs = transitionSecs,
        .continueOnErr = continueOnErr,
    };
    migration::JobInfo job = {.req = req};
    auto rsp = executor.submit(job);
    CO_RETURN_ON_ERROR(rsp);
    table.push_back({fmt::to_string(rsp->id),
                     fmt::to_string(req.path),
                     fmt::to_string(req.cutoffTime),
                     fmt::to_string(req.cutoffSize),
                     fmt::to_string(req.chunkSize),
                     fmt::to_string(req.stripeSize),
                     fmt::to_string(req.transitionSecs)});
    XLOGF(INFO, "Started a new migration job: {}", rsp->id);
  }

  auto runRes = executor.run(loopForever);
  CO_RETURN_ON_ERROR(runRes);

  auto joinRes = executor.join();
  CO_RETURN_ON_ERROR(joinRes);

  co_return table;
}

}  // namespace

CoTryTask<void> registerMigrateFilesHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, migrateFiles);
}

}  // namespace hf3fs::client::cli