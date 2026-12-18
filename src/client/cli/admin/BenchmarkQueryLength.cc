#include "BenchmarkQueryLength.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <folly/Synchronized.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/fibers/Semaphore.h>
#include <folly/logging/xlog.h>
#include <vector>

#include "AdminEnv.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "client/storage/StorageClient.h"
#include "common/app/ClientId.h"
#include "common/utils/CPUExecutorGroup.h"
#include "common/utils/MagicEnum.hpp"
#include "common/utils/SysResource.h"
#include "fbs/meta/FileOperation.h"
#include "fbs/meta/Schema.h"

#define LOG_WITH_STDOUT(level, ...)      \
  do {                                   \
    auto msg = fmt::format(__VA_ARGS__); \
    XLOG(level, msg);                    \
    fmt::print("{}\n", msg);             \
  } while (0)

namespace hf3fs::client::cli {
namespace {

// Benchmarks the "query file length" path used by the meta server: FileOperation::queryChunks ->
// StorageClient::queryLastChunk -> (blob client) listChunks. It is read-only, so unlike
// benchmark-remove it needs no destructive-target guard and can re-query each file --repeat times.
auto getParser() {
  argparse::ArgumentParser parser("benchmark-query-length");
  parser.add_argument("path");
  parser.add_argument("-t", "--threads").default_value(uint32_t(16)).scan<'u', uint32_t>();
  parser.add_argument("-c", "--concurrency").default_value(uint32_t(2048)).scan<'u', uint32_t>();
  // Number of times each file's length is queried. >1 lets a small directory drive a long run.
  parser.add_argument("-r", "--repeat").default_value(uint32_t(1)).scan<'u', uint32_t>();
  // Number of dedicated StorageClient instances to create for the run, round-robined per file. 0
  // (default) reuses the shared admin storage client, matching the meta server's
  // num_gc_storage_clients == 0 behavior.
  parser.add_argument("--storage-clients").default_value(uint32_t(0)).scan<'u', uint32_t>();
  parser.add_argument("--strategy").default_value(std::string("SHARED_QUEUE"));
  // Also query the total chunk count / size (heavier); default only resolves the file length.
  parser.add_argument("--query-total").default_value(false).implicit_value(true);
  parser.add_argument("--dyn-stripe").default_value(false).implicit_value(true);
  parser.add_argument("--debug").default_value(false).implicit_value(true);
  return parser;
}

struct WorkArg {
  meta::Inode inode;
  Path path;
};

struct QueryStat {
  double ms;
  meta::InodeId id;
  Path path;
};

class BenchmarkQueryLengthTask {
 public:
  BenchmarkQueryLengthTask(AdminEnv &env,
                           Path path,
                           uint32_t threads,
                           uint32_t concurrency,
                           uint32_t repeat,
                           uint32_t numStorageClients,
                           CPUExecutorGroup::ExecutorStrategy strategy,
                           bool queryTotal,
                           bool dynStripe,
                           bool debug)
      : env_(env),
        path_(std::move(path)),
        repeat_(std::max(repeat, 1u)),
        queryTotal_(queryTotal),
        dynStripe_(dynStripe),
        debug_(debug),
        exec_(threads, "bench-query", strategy),
        fileSemaphore_(concurrency),
        ownsStorageClients_(numStorageClients > 0) {
    if (!ownsStorageClients_) {
      // Reuse the shared admin storage client (default, no extra clients).
      storageClients_.push_back(env_.storageClientGetter());
    } else {
      auto hostRes = SysResource::hostname(/*physicalMachineName=*/true);
      auto host = hostRes ? *hostRes : std::string{};
      for (uint32_t i = 0; i < numStorageClients; i++) {
        auto client = storage::client::StorageClient::create(ClientId::random(fmt::format("{}-query-{}", host, i)),
                                                             env_.storageConfigGetter(),
                                                             *env_.mgmtdClientGetter(),
                                                             &exec_.pickNext());
        XLOGF_IF(FATAL, !client, "Failed to create benchmark storage client {}", i);
        storageClients_.push_back(std::move(client));
      }
    }
    LOG_WITH_STDOUT(INFO, "benchmark-query-length using {} storage client(s)", storageClients_.size());
  }

  ~BenchmarkQueryLengthTask() {
    if (ownsStorageClients_) {
      for (auto &client : storageClients_) {
        if (client) {
          client->stop();
        }
      }
    }
    exec_.join();
  }

  CoTryTask<Dispatcher::OutputTable> run() {
    // hold routing alive for the whole run; FileOperation keeps a reference into it.
    routing_ = env_.mgmtdClientGetter()->getRoutingInfo();
    if (UNLIKELY(routing_ == nullptr || routing_->raw() == nullptr)) {
      co_return makeError(StorageClientCode::kRoutingError, "routing info is null");
    }
    rawRouting_ = routing_->raw();

    auto statRes = co_await env_.metaClientGetter()->stat(env_.userInfo, env_.currentDirId, path_, false);
    CO_RETURN_ON_ERROR(statRes);

    // ---- Phase 1: preload file inodes (NOT counted in benchmark timing) ----
    // Non-recursive: only files directly under the target directory are queried.
    auto loadStart = std::chrono::steady_clock::now();
    std::vector<WorkArg> files;
    if (statRes->isFile()) {
      files.push_back(WorkArg{.inode = *statRes, .path = path_});
    } else {
      auto metaClient = env_.metaClientGetter();
      String prev;
      while (true) {
        auto res = co_await metaClient->list(env_.userInfo, statRes->id, std::nullopt, prev, 0, true /* needStatus */);
        CO_RETURN_ON_ERROR(res);

        const auto &entries = res->entries;
        const auto &inodes = res->inodes;
        bool haveInodes = inodes.size() == entries.size();
        for (size_t i = 0; i < entries.size(); i++) {
          const auto &entry = entries[i];
          if (haveInodes && inodes[i].isFile()) {
            files.push_back(WorkArg{.inode = inodes[i], .path = path_ / entry.name});
          }
        }
        if (res->more) {
          prev = entries.empty() ? prev : entries.back().name;
        } else {
          break;
        }
      }
    }
    auto loadElapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - loadStart).count();
    LOG_WITH_STDOUT(INFO,
                    "Preloaded {} file inodes in {:.3f}s, querying each {}x, starting benchmark",
                    files.size(),
                    loadElapsed,
                    repeat_);

    // ---- Phase 2: benchmark length queries (timed) ----
    auto startTime = std::chrono::steady_clock::now();
    for (auto &wa : files) {
      ++fileTasks_;
      co_await fileSemaphore_.co_wait();
      queryFile(std::move(wa)).scheduleOn(&exec_.pickNext()).start();
    }

    uint64_t prevQueries = 0;
    auto prevTime = startTime;
    for (;;) {
      auto fileTasks = fileTasks_.load(std::memory_order_acquire);
      auto fileDone = fileDone_.load(std::memory_order_acquire);
      auto fileFailed = fileFailed_.load(std::memory_order_acquire);
      auto queries = queriesDone_.load(std::memory_order_acquire);

      if (fileTasks == fileDone + fileFailed) {
        break;
      }

      auto now = std::chrono::steady_clock::now();
      auto interval = std::chrono::duration<double>(now - prevTime).count();
      auto rate = interval > 0 ? (queries - prevQueries) / interval : 0.0;
      prevQueries = queries;
      prevTime = now;

      LOG_WITH_STDOUT(INFO,
                      "querying: files total={} done={} failed={}. queries={}, {:.0f} queries/s",
                      fileTasks,
                      fileDone,
                      fileFailed,
                      queries,
                      rate);

      co_await folly::coro::sleep(std::chrono::seconds(1));
    }

    auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - startTime).count();
    auto queries = queriesDone_.load();

    // Per-query latency distribution: a wide p50->p99->max spread means a few slow queries
    // (storage tail latency / retries) dominate, not a uniform slowdown. Log the slowest ones.
    auto stats = std::move(*queryStats_.wlock());
    std::sort(stats.begin(), stats.end(), [](const QueryStat &a, const QueryStat &b) { return a.ms < b.ms; });
    auto pct = [&](double p) -> double {
      if (stats.empty()) return 0.0;
      auto idx = std::min(stats.size() - 1, static_cast<size_t>(p * stats.size()));
      return stats[idx].ms;
    };
    auto p50 = pct(0.50);
    auto p99 = pct(0.99);
    auto maxMs = stats.empty() ? 0.0 : stats.back().ms;
    LOG_WITH_STDOUT(INFO,
                    "per-query latency(ms): p50={:.1f} p90={:.1f} p99={:.1f} max={:.1f}",
                    p50,
                    pct(0.90),
                    p99,
                    maxMs);
    auto topN = std::min<size_t>(10, stats.size());
    for (size_t i = 0; i < topN; ++i) {
      const auto &s = stats[stats.size() - 1 - i];
      LOG_WITH_STDOUT(INFO, "slowest #{}: {:.1f}ms inode={} {}", i + 1, s.ms, s.id, s.path);
    }

    Dispatcher::OutputTable table;
    table.push_back({"query_total",
                     "files",
                     "files_failed",
                     "load_s",
                     "queries",
                     "elapsed_s",
                     "queries_per_s",
                     "p50_ms",
                     "p90_ms",
                     "p99_ms",
                     "max_ms"});
    table.push_back({queryTotal_ ? "true" : "false",
                     std::to_string(fileDone_.load()),
                     std::to_string(fileFailed_.load()),
                     fmt::format("{:.3f}", loadElapsed),
                     std::to_string(queries),
                     fmt::format("{:.3f}", elapsed),
                     fmt::format("{:.0f}", elapsed > 0 ? queries / elapsed : 0.0),
                     fmt::format("{:.1f}", p50),
                     fmt::format("{:.1f}", pct(0.90)),
                     fmt::format("{:.1f}", p99),
                     fmt::format("{:.1f}", maxMs)});
    co_return table;
  }

 private:
  storage::client::StorageClient &pickStorageClient() {
    auto idx = storageClientCounter_.fetch_add(1, std::memory_order_relaxed) % storageClients_.size();
    return *storageClients_[idx];
  }

  CoTask<void> queryFile(WorkArg arg) {
    SCOPE_EXIT { fileSemaphore_.signal(); };
    if (debug_) {
      LOG_WITH_STDOUT(INFO, "Querying length of {} {}", arg.inode.id, arg.path);
    }
    auto &storage = pickStorageClient();
    meta::FileOperation fop(storage, *rawRouting_, env_.userInfo, arg.inode);

    for (uint32_t r = 0; r < repeat_; r++) {
      auto queryStart = std::chrono::steady_clock::now();
      auto res = co_await fop.queryChunks(queryTotal_, dynStripe_);
      auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - queryStart).count();
      if (res.hasError()) {
        LOG_WITH_STDOUT(CRITICAL, "Query length of {} {} failed, {}", arg.inode.id, arg.path, res.error());
        ++fileFailed_;
        co_return;
      }
      queryStats_.wlock()->push_back(QueryStat{ms, arg.inode.id, arg.path});
      ++queriesDone_;
      lengthSum_ += res->length;
    }
    ++fileDone_;
    co_return;
  }

  AdminEnv &env_;
  Path path_;
  uint32_t repeat_;
  bool queryTotal_;
  bool dynStripe_;
  bool debug_;

  std::shared_ptr<RoutingInfo> routing_;
  std::shared_ptr<flat::RoutingInfo> rawRouting_;

  CPUExecutorGroup exec_;
  folly::fibers::Semaphore fileSemaphore_;

  // Storage clients round-robined per file. Holds the shared admin client by default, or the
  // dedicated clients created by this task when --storage-clients > 0 (ownsStorageClients_).
  bool ownsStorageClients_;
  std::vector<std::shared_ptr<storage::client::StorageClient>> storageClients_;
  std::atomic<size_t> storageClientCounter_ = 0;

  std::atomic<int64_t> fileTasks_ = 0;
  std::atomic<int64_t> fileDone_ = 0;
  std::atomic<int64_t> fileFailed_ = 0;

  std::atomic<uint64_t> queriesDone_ = 0;
  std::atomic<uint64_t> lengthSum_ = 0;

  folly::Synchronized<std::vector<QueryStat>> queryStats_;
};

CoTryTask<Dispatcher::OutputTable> handleBenchmarkQueryLength(IEnv &ienv,
                                                              const argparse::ArgumentParser &parser,
                                                              const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  ENSURE_USAGE(env.mgmtdClientGetter);
  ENSURE_USAGE(env.metaClientGetter);
  ENSURE_USAGE(env.storageClientGetter);

  Path path{parser.get<std::string>("path")};
  auto threads = parser.get<uint32_t>("-t");
  auto concurrency = parser.get<uint32_t>("-c");
  auto repeat = parser.get<uint32_t>("-r");
  auto numStorageClients = parser.get<uint32_t>("--storage-clients");
  auto strategyStr = parser.get<std::string>("--strategy");
  auto queryTotal = parser.get<bool>("--query-total");
  auto dynStripe = parser.get<bool>("--dyn-stripe");
  auto debug = parser.get<bool>("--debug");

  if (numStorageClients > 0) {
    ENSURE_USAGE(env.storageConfigGetter);
  }

  auto strategy = magic_enum::enum_cast<CPUExecutorGroup::ExecutorStrategy>(strategyStr);
  if (!strategy) {
    co_return makeError(StatusCode::kInvalidArg,
                        fmt::format("invalid --strategy \"{}\", expected one of: {}",
                                    strategyStr,
                                    fmt::join(magic_enum::enum_names<CPUExecutorGroup::ExecutorStrategy>(), ", ")));
  }

  auto task = std::make_unique<BenchmarkQueryLengthTask>(env,
                                                         path,
                                                         threads,
                                                         concurrency,
                                                         repeat,
                                                         numStorageClients,
                                                         *strategy,
                                                         queryTotal,
                                                         dynStripe,
                                                         debug);
  co_return co_await task->run();
}

}  // namespace

CoTryTask<void> registerBenchmarkQueryLengthHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handleBenchmarkQueryLength);
}

}  // namespace hf3fs::client::cli
