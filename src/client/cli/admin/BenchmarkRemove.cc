#include "BenchmarkRemove.h"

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

auto getParser() {
  argparse::ArgumentParser parser("benchmark-remove");
  parser.add_argument("path");
  parser.add_argument("-t", "--threads").default_value(uint32_t(16)).scan<'u', uint32_t>();
  parser.add_argument("-c", "--concurrency").default_value(uint32_t(2048)).scan<'u', uint32_t>();
  parser.add_argument("-b", "--batch-size").default_value(uint32_t(256)).scan<'u', uint32_t>();
  // Number of dedicated StorageClient instances to create for the run, round-robined per file. 0
  // (default) reuses the shared admin storage client, matching the meta server's
  // num_gc_storage_clients == 0 behavior.
  parser.add_argument("--storage-clients").default_value(uint32_t(0)).scan<'u', uint32_t>();
  parser.add_argument("--strategy").default_value(std::string("SHARED_QUEUE"));
  parser.add_argument("--dry-run").default_value(false).implicit_value(true);
  parser.add_argument("--debug").default_value(false).implicit_value(true);
  return parser;
}

struct WorkArg {
  meta::Inode inode;
  Path path;
};

struct FileStat {
  double ms;
  meta::InodeId id;
  Path path;
};

class BenchmarkRemoveTask {
 public:
  BenchmarkRemoveTask(AdminEnv &env,
                      Path path,
                      uint32_t threads,
                      uint32_t concurrency,
                      uint32_t batchSize,
                      uint32_t numStorageClients,
                      CPUExecutorGroup::ExecutorStrategy strategy,
                      bool dryRun,
                      bool debug)
      : env_(env),
        path_(std::move(path)),
        batchSize_(batchSize),
        dryRun_(dryRun),
        debug_(debug),
        exec_(threads, "bench-remove", strategy),
        fileSemaphore_(concurrency),
        ownsStorageClients_(numStorageClients > 0) {
    if (!ownsStorageClients_) {
      // Reuse the shared admin storage client (default, no extra clients).
      storageClients_.push_back(env_.storageClientGetter());
    } else {
      auto hostRes = SysResource::hostname(/*physicalMachineName=*/true);
      auto host = hostRes ? *hostRes : std::string{};
      for (uint32_t i = 0; i < numStorageClients; i++) {
        auto client = storage::client::StorageClient::create(ClientId::random(fmt::format("{}-gc-{}", host, i)),
                                                             env_.storageConfigGetter(),
                                                             *env_.mgmtdClientGetter(),
                                                             &exec_.pickNext());
        XLOGF_IF(FATAL, !client, "Failed to create benchmark storage client {}", i);
        storageClients_.push_back(std::move(client));
      }
    }
    LOG_WITH_STDOUT(INFO, "benchmark-remove using {} storage client(s)", storageClients_.size());
  }

  ~BenchmarkRemoveTask() {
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

    // Safety guard: benchmark-remove deletes file data irreversibly, so restrict
    // it to a directory whose name starts with "test" and that is owned by the
    // current user (root is exempt from the ownership check). This prevents
    // accidentally wiping production data.
    auto name = path_.filename().string();
    if (name == "." || name.empty()) {
      name = path_.parent_path().filename().string();
    }
    if (name.find("test") == std::string::npos) {
      co_return makeError(
          StatusCode::kInvalidArg,
          fmt::format("benchmark-remove only allows targets whose name contains \"test\", got \"{}\"", name));
    }
    if (!env_.userInfo.isRoot() && statRes->acl.uid != env_.userInfo.uid) {
      co_return makeError(MetaCode::kNoPermission,
                          fmt::format("benchmark-remove only allows targets owned by the current user (uid={}), "
                                      "but \"{}\" is owned by uid={}",
                                      env_.userInfo.uid.toUnderType(),
                                      name,
                                      statRes->acl.uid.toUnderType()));
    }

    // ---- Phase 1: preload file inodes (NOT counted in benchmark timing) ----
    // benchmark-remove is intentionally non-recursive: it only removes the files
    // directly under the target directory. If any subdirectory is present we abort
    // without removing anything, to avoid accidentally deleting a whole subtree.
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
          if (entry.isDirectory()) {
            co_return makeError(StatusCode::kInvalidArg,
                                fmt::format("benchmark-remove is non-recursive, but \"{}\" contains subdirectory "
                                            "\"{}\"; only flat directories are allowed to avoid accidental data loss",
                                            name,
                                            entry.name));
          }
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
    LOG_WITH_STDOUT(INFO, "Preloaded {} file inodes in {:.3f}s, starting benchmark", files.size(), loadElapsed);

    // ---- Phase 2: benchmark data removal (timed) ----
    auto startTime = std::chrono::steady_clock::now();
    for (auto &wa : files) {
      ++fileTasks_;
      co_await fileSemaphore_.co_wait();
      removeFile(std::move(wa)).scheduleOn(&exec_.pickNext()).start();
    }

    uint64_t prevChunks = 0;
    auto prevTime = startTime;
    for (;;) {
      auto fileTasks = fileTasks_.load(std::memory_order_acquire);
      auto fileDone = fileDone_.load(std::memory_order_acquire);
      auto fileFailed = fileFailed_.load(std::memory_order_acquire);
      auto chunks = chunksRemoved_.load(std::memory_order_acquire);

      if (fileTasks == fileDone + fileFailed) {
        break;
      }

      auto now = std::chrono::steady_clock::now();
      auto interval = std::chrono::duration<double>(now - prevTime).count();
      auto rate = interval > 0 ? (chunks - prevChunks) / interval : 0.0;
      prevChunks = chunks;
      prevTime = now;

      LOG_WITH_STDOUT(INFO,
                      "removing: files total={} done={} failed={}. chunks={}, {:.0f} chunks/s",
                      fileTasks,
                      fileDone,
                      fileFailed,
                      chunks,
                      rate);

      co_await folly::coro::sleep(std::chrono::seconds(1));
    }

    auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - startTime).count();
    auto chunks = chunksRemoved_.load();
    auto bytes = bytesRemoved_.load();

    // Per-file latency distribution: a wide p50→p99→max spread means a few slow
    // files (storage tail latency / retries) are dominating the run, not a uniform
    // slowdown. Log the slowest files so they can be inspected individually.
    auto stats = std::move(*fileStats_.wlock());
    std::sort(stats.begin(), stats.end(), [](const FileStat &a, const FileStat &b) { return a.ms < b.ms; });
    auto pct = [&](double p) -> double {
      if (stats.empty()) return 0.0;
      auto idx = std::min(stats.size() - 1, static_cast<size_t>(p * stats.size()));
      return stats[idx].ms;
    };
    auto p50 = pct(0.50);
    auto p99 = pct(0.99);
    auto maxMs = stats.empty() ? 0.0 : stats.back().ms;
    LOG_WITH_STDOUT(INFO,
                    "per-file latency(ms): p50={:.1f} p90={:.1f} p99={:.1f} max={:.1f}",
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
    table.push_back({"dry_run",
                     "files",
                     "files_failed",
                     "load_s",
                     "chunks",
                     "bytes",
                     "elapsed_s",
                     "chunks_per_s",
                     "MB_per_s",
                     "p50_ms",
                     "p99_ms",
                     "max_ms"});
    table.push_back({dryRun_ ? "true" : "false",
                     std::to_string(fileDone_.load()),
                     std::to_string(fileFailed_.load()),
                     fmt::format("{:.3f}", loadElapsed),
                     std::to_string(chunks),
                     std::to_string(bytes),
                     fmt::format("{:.3f}", elapsed),
                     fmt::format("{:.0f}", elapsed > 0 ? chunks / elapsed : 0.0),
                     fmt::format("{:.1f}", elapsed > 0 ? bytes / elapsed / 1e6 : 0.0),
                     fmt::format("{:.1f}", p50),
                     fmt::format("{:.1f}", p99),
                     fmt::format("{:.1f}", maxMs)});
    co_return table;
  }

 private:
  storage::client::StorageClient &pickStorageClient() {
    auto idx = storageClientCounter_.fetch_add(1, std::memory_order_relaxed) % storageClients_.size();
    return *storageClients_[idx];
  }

  CoTask<void> removeFile(WorkArg arg) {
    auto fileStart = std::chrono::steady_clock::now();
    bool done = false;
    SCOPE_EXIT {
      fileSemaphore_.signal();
      if (done) {
        auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - fileStart).count();
        fileStats_.wlock()->push_back(FileStat{ms, arg.inode.id, arg.path});
      }
    };
    if (debug_) {
      LOG_WITH_STDOUT(INFO, "Removing data of {} {}", arg.inode.id, arg.path);
    }
    auto &storage = pickStorageClient();
    meta::FileOperation fop(storage, *rawRouting_, env_.userInfo, arg.inode);

    if (dryRun_) {
      auto res = co_await fop.queryChunks(true /* queryTotalChunk */, false /* dynStripe */);
      if (res.hasError()) {
        LOG_WITH_STDOUT(CRITICAL, "Query chunks of {} {} failed, {}", arg.inode.id, arg.path, res.error());
        ++fileFailed_;
        co_return;
      }
      chunksRemoved_ += res->totalNumChunks;
      bytesRemoved_ += res->totalChunkLen;
      done = true;
      ++fileDone_;
      co_return;
    }

    storage::client::RetryOptions retry;
    uint64_t removed = 0;
    while (true) {
      auto res = co_await fop.removeChunks(0 /* targetLength */, batchSize_, false /* dynStripe */, retry);
      if (res.hasError()) {
        LOG_WITH_STDOUT(CRITICAL, "Remove chunks of {} {} failed, {}", arg.inode.id, arg.path, res.error());
        ++fileFailed_;
        co_return;
      }
      auto [n, more] = *res;
      removed += n;
      if (!more) {
        break;
      }
    }
    chunksRemoved_ += removed;
    bytesRemoved_ += removed * arg.inode.asFile().layout.chunkSize.u64();
    done = true;
    ++fileDone_;
    co_return;
  }

  AdminEnv &env_;
  Path path_;
  uint32_t batchSize_;
  bool dryRun_;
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

  std::atomic<uint64_t> chunksRemoved_ = 0;
  std::atomic<uint64_t> bytesRemoved_ = 0;

  folly::Synchronized<std::vector<FileStat>> fileStats_;
};

CoTryTask<Dispatcher::OutputTable> handleBenchmarkRemove(IEnv &ienv,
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
  auto batchSize = parser.get<uint32_t>("-b");
  auto numStorageClients = parser.get<uint32_t>("--storage-clients");
  auto strategyStr = parser.get<std::string>("--strategy");
  auto dryRun = parser.get<bool>("--dry-run");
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

  auto task = std::make_unique<BenchmarkRemoveTask>(env,
                                                    path,
                                                    threads,
                                                    concurrency,
                                                    batchSize,
                                                    numStorageClients,
                                                    *strategy,
                                                    dryRun,
                                                    debug);
  co_return co_await task->run();
}

}  // namespace

CoTryTask<void> registerBenchmarkRemoveHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handleBenchmarkRemove);
}

}  // namespace hf3fs::client::cli
