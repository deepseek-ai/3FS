#include <folly/experimental/coro/BlockingWait.h>
#include <folly/init/Init.h>
#include <gflags/gflags.h>
#include <thread>

#include "client/blob_kv/cli/CliSupport.h"
#include "client/blob_kv/maintenance/KeyChainMaintainers.h"
#include "client/blob_kv/maintenance/LeakSweeper.h"
#include "client/blob_kv/maintenance/MaintenanceLoop.h"
#include "client/blob_kv/maintenance/StatsJournal.h"
#include "client/blob_kv/maintenance/StatsScanner.h"
#include "client/blob_kv/maintenance/TableDirectory.h"
#include "client/blob_kv/maintenance/TablePurger.h"

DEFINE_string(config, "", "Service TOML path (references cluster_config)");

int main(int argc, char **argv) {
  gflags::SetUsageMessage("BlobKV maintenance service: --config=maintenance.toml");
  folly::init(&argc, &argv);
  using namespace hf3fs;
  using namespace hf3fs::blob_kv;
  using namespace hf3fs::blob_kv::maintenance;
  if (FLAGS_config.empty()) {
    fmt::print(stderr, "Require --config\n");
    return EXIT_FAILURE;
  }
  cli::installStopHandlers();
  std::atomic<bool> &stopRequested = cli::stopRequested();
  internal::Runtime runtime(FLAGS_config);
  const auto &config = runtime.maintenanceConfig();
  folly::CPUThreadPoolExecutor executor(config.threads(),
                                        std::make_shared<folly::NamedThreadFactory>("BlobKvMaintain"));
  // All four outlive the loops that use them.
  TableActivity activity;
  TableDirectory directory(stopRequested, activity);
  StatsJournalBuffer journal(catalogStatsMerge(runtime));
  ReclaimQueue reclaimQueue(kDefaultReclaimQueueCapacity);
  const MaintainerDeps deps{.runtime = runtime,
                            .activity = activity,
                            .journal = journal,
                            .stop = stopRequested,
                            .reclaimQueue = reclaimQueue};
  BackgroundRunner runner(&executor);
  runner.startOnce("Catalog", [&] { return directory.run(runtime); });
  runner.startOnce("StatsJournal", [&] { return journal.run(stopRequested); });
  runner.startOnce("FastReclaim",
                   [&] { return runFastReclaimLoop(runtime, directory, reclaimQueue, journal, stopRequested); });
  // Pending, Candidate, Reclaim and Compaction keep a cursor per key chain for each table.
  const size_t keyChains = runtime.client().keyStore().chains().size();
  const auto start = [&](MaintenanceLoop loop, MaintainerFactory newMaintainer) {
    runner.startOnce(std::string(loopSchedule(config, loop).name),
                     [&, loop, newMaintainer] { return runMaintenanceLoop(deps, directory, loop, newMaintainer); });
  };
  using enum MaintenanceLoop;
  start(kPending, [&] { return std::make_unique<PendingCollector>(deps, keyChains); });
  start(kCandidate, [&] { return std::make_unique<CandidateMaintainer>(deps, keyChains, kCandidate); });
  start(kReclaim, [&] { return std::make_unique<CandidateMaintainer>(deps, keyChains, kReclaim); });
  start(kCompaction, [&] { return std::make_unique<Compactor>(deps, keyChains); });
  start(kStats, [&] { return std::make_unique<StatsScanner>(deps); });
  start(kLeakSweep, [&] { return std::make_unique<LeakSweeper>(deps); });
  start(kPurge, [&] { return std::make_unique<TablePurger>(deps); });
  XLOGF(INFO, "BlobKV maintenance service started; online reclaim={}", config.reclaim());
  while (!stopRequested.load(std::memory_order_relaxed)) {
    recordMaintenanceProgress(Uuid{}, "service");
    std::this_thread::sleep_for(kScheduleInterval);
  }
  // Signal first, then drain all loops before destroying their executor or Runtime.
  folly::coro::blockingWait(runner.stopAll());
  // The loops have stopped adding changes: merge what they left once more.
  folly::coro::blockingWait(journal.mergeAtExit().scheduleOn(&executor));
  return EXIT_SUCCESS;
}
