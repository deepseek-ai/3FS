#include "SetLayout.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <folly/ScopeGuard.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/BoundedQueue.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Sleep.h>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>

#include "AdminEnv.h"
#include "client/cli/admin/Layout.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"

namespace hf3fs::client::cli {
namespace {
auto getParser() {
  argparse::ArgumentParser parser("set-layout");
  parser.add_description("Update directory layouts; existing files keep their layouts.");
  parser.add_argument("path");
  parser.add_argument("-r", "--recursive")
      .default_value(false)
      .implicit_value(true)
      .help("Visit directories depth first, skipping symlinks and concurrently deleted directories");
  parser.add_argument("-t", "--threads")
      .default_value(uint32_t(16))
      .scan<'u', uint32_t>()
      .help("Worker threads (must be positive)");
  parser.add_argument("-c", "--concurrency")
      .default_value(uint32_t(16))
      .scan<'u', uint32_t>()
      .help("Maximum concurrent metadata requests, including directory enumeration (must be positive)");
  parser.add_argument("--max-depth")
      .scan<'u', uint32_t>()
      .help("Maximum depth with --recursive: 0 updates only the entry directory; omitted means unlimited");
  parser.add_argument("--max-pending")
      .default_value(uint32_t(4096))
      .scan<'u', uint32_t>()
      .help("Maximum queued updates; pause enumeration when full (must be positive)");
  parser.add_argument("-v", "--verbose")
      .default_value(false)
      .implicit_value(true)
      .help("Print progress and queue statistics to stderr every 5 seconds and at completion");
  parser.add_argument("--output").help("Stream successful paths to this local file (overwritten); default stdout");
  addLayoutArguments(parser);
  return parser;
}

class SetLayoutTask {
 public:
  SetLayoutTask(meta::client::MetaClient &client,
                const flat::UserInfo &user,
                const argparse::ArgumentParser &parser,
                meta::InodeId id,
                Path path,
                uint32_t threads,
                uint32_t concurrency,
                uint32_t maxDepth,
                bool recursive,
                uint32_t maxPending,
                bool verbose,
                std::ostream &output)
      : client_(client),
        user_(user),
        parser_(parser),
        concurrency_(concurrency),
        maxDepth_(maxDepth),
        recursive_(recursive),
        verbose_(verbose),
        output_(output),
        exec_(threads),
        rpcSlots_(concurrency),
        subtrees_(concurrency),
        updates_(maxPending) {
    subtrees_.try_enqueue(std::optional<Work>({id, std::move(path), 0}));
  }

  ~SetLayoutTask() { exec_.join(); }

  CoTryTask<Dispatcher::OutputTable> run() {
    {
      std::lock_guard lock(outputMutex_);
      output_ << "Modified directory\n";
      flushOutput();
    }
    if (!stopped_) co_await folly::coro::collectAll(runWorkers(), monitor());
    {
      std::lock_guard lock(outputMutex_);
      flushOutput();
    }
    if (verbose_) progress();
    if (fatal_) co_return makeError(*fatal_);
    if (failed_ != 0) {
      co_return makeError(
          firstError_,
          fmt::format("Updated {} directories; {} operations failed (details on stderr)", updated_, failed_));
    }
    // Output is already streamed. Never retain a list proportional to the tree size.
    co_return Dispatcher::OutputTable{};
  }

 private:
  struct Work {
    meta::InodeId id;
    Path path;
    uint32_t depth = 0;
  };

  // Called under outputMutex_. Consumers keep draining after a fatal output error,
  // releasing blocked producers; no further RPCs are started once stopped_.
  void abort(String message) {
    if (!fatal_) {
      fatal_.emplace(StatusCode::kIOError, std::move(message));
      std::cerr << "set-layout: " << fatal_->describe() << '\n';
    }
    stopped_ = true;
  }

  void flushOutput() {
    output_.flush();
    if (!output_) abort("Failed to write/flush successful paths; output may be incomplete");
  }

  void fail(const Work &work, const String &operation, const Status &status) {
    std::lock_guard lock(outputMutex_);
    if (recursive_ && status.code() == MetaCode::kNotFound) {
      ++skipped_;
      if (work.depth == 0)
        std::cerr << fmt::format("set-layout: entry directory disappeared, skipping {}\n", work.path);
      return;
    }
    if (failed_++ == 0) firstError_ = status.code();
    std::cerr << fmt::format("{} {}: {}\n", operation, work.path, status);
    if (!std::cerr) abort("Failed to write error details to stderr");
  }

  void success(const Work &work) {
    std::lock_guard lock(outputMutex_);
    ++updated_;
    if (fatal_) return;
    output_ << work.path.native() << '\n';
    if (!output_) abort("Failed to write successful paths; output may be incomplete");
  }

  void progress() {
    std::lock_guard lock(outputMutex_);
    const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_).count();
    std::cerr << fmt::format(
        "set-layout: updated={} skipped_ops={} skipped_blobdirs={} failed_ops={} listed_pages={} "
        "pending_updates={} peak_pending_updates={} pending_subtrees={} rate={:.1f}/s\n",
        updated_,
        skipped_,
        skippedBlobDirs_,
        failed_,
        listed_.load(),
        updates_.size(),
        peakPending_.load(),
        subtrees_.size(),
        updated_ / std::max(seconds, 0.001));
    if (!std::cerr) abort("Failed to write progress to stderr");
  }

  CoTask<void> monitor() {
    for (;;) {
      auto wait = co_await folly::coro::co_awaitTry(
          folly::coro::co_withCancellation(monitorStop_.getToken(), folly::coro::sleep(std::chrono::seconds(5))));
      if (wait.hasException()) co_return;
      {
        std::lock_guard lock(outputMutex_);
        flushOutput();
      }
      if (verbose_) progress();
    }
  }

  CoTask<void> runWorkers() {
    SCOPE_EXIT { monitorStop_.requestCancellation(); };
    co_await folly::coro::collectAll(produce(), consume());
  }

  CoTask<void> produce() {
    std::vector<folly::coro::TaskWithExecutor<void>> workers;
    for (uint32_t i = 0; i < concurrency_; ++i) workers.push_back(listWorker().scheduleOn(&exec_));
    co_await folly::coro::collectAllRange(std::move(workers));
    for (uint32_t i = 0; i < concurrency_; ++i) co_await updates_.enqueue(std::nullopt);
  }

  CoTask<void> consume() {
    std::vector<folly::coro::TaskWithExecutor<void>> workers;
    for (uint32_t i = 0; i < concurrency_; ++i) workers.push_back(updateWorker().scheduleOn(&exec_));
    co_await folly::coro::collectAllRange(std::move(workers));
  }

  CoTask<void> update(const Work &work) {
    co_await rpcSlots_.co_wait();
    SCOPE_EXIT { rpcSlots_.signal(); };
    if (stopped_) co_return;
    auto inode = co_await client_.stat(user_, work.id, std::nullopt, false);
    if (inode.hasError()) {
      fail(work, "stat", inode.error());
      co_return;
    }
    if (!inode->isDirectory()) {
      fail(work, "stat", Status(MetaCode::kNotDirectory));
      co_return;
    }
    if (inode->asDirectory().isBlobDir()) {
      std::lock_guard lock(outputMutex_);
      ++skipped_;
      ++skippedBlobDirs_;
      co_return;
    }
    auto layout = parseLayout(parser_, inode->asDirectory().layout);
    ENSURE_USAGE(layout.has_value(), "Specify at least one layout option");
    if (auto valid = layout->valid(true); valid.hasError()) {
      fail(work, "set-layout", valid.error());
      co_return;
    }
    if (stopped_) co_return;
    auto result = co_await client_.setLayout(user_, work.id, std::nullopt, *layout);
    if (result.hasError())
      fail(work, "set-layout", result.error());
    else
      success(work);
  }

  CoTask<void> updateWorker() {
    while (auto work = co_await updates_.dequeue()) {
      if (stopped_) continue;
      auto result = co_await folly::coro::co_awaitTry(update(*work));
      if (result.hasException())
        fail(*work, "set-layout", Status(StatusCode::kUnknown, result.exception().what().toStdString()));
    }
  }

  CoTryTask<meta::ListRsp> list(const Work &work, const String &prev) {
    co_await rpcSlots_.co_wait();
    SCOPE_EXIT { rpcSlots_.signal(); };
    if (stopped_) co_return meta::ListRsp{};
    auto result = co_await client_.list(user_, work.id, std::nullopt, prev, 128, false);
    ++listed_;
    co_return result;
  }

  CoTask<void> walk(Work root) {
    struct Frame {
      Work directory;
      String prev;
      std::vector<meta::DirEntry> entries;
      size_t next = 0;
      bool entered = false;
      bool more = true;
    };
    std::vector<Frame> stack;
    stack.push_back({std::move(root), {}, {}});
    while (!stack.empty() && !stopped_) {
      auto &frame = stack.back();
      if (!frame.entered) {
        // No RPC permit is held while waiting for queue space. Independent update
        // workers can always drain the queue, even with one executor thread.
        co_await updates_.enqueue(std::optional<Work>(frame.directory));
        auto peak = peakPending_.load();
        const auto size = updates_.size();
        while (peak < size && !peakPending_.compare_exchange_weak(peak, size)) {
        }
        frame.entered = true;
        if (frame.directory.depth == maxDepth_) {
          stack.pop_back();
          continue;
        }
      }
      if (frame.next == frame.entries.size()) {
        if (!frame.more) {
          stack.pop_back();
          continue;
        }
        auto result = co_await list(frame.directory, frame.prev);
        if (result.hasError()) {
          fail(frame.directory, "list", result.error());
          stack.pop_back();
          continue;
        }
        if (result->more && result->entries.empty()) {
          fail(frame.directory, "list", Status(StatusCode::kInvalidArg, "Empty non-final page"));
          stack.pop_back();
          continue;
        }
        frame.more = result->more;
        frame.entries = std::move(result->entries);
        frame.next = 0;
        if (!frame.entries.empty()) frame.prev = frame.entries.back().name;
        continue;
      }
      const auto &entry = frame.entries[frame.next++];
      if (!entry.isDirectory()) continue;
      std::optional<Work> child({entry.id, frame.directory.path / entry.name, frame.directory.depth + 1});
      // Share subtrees with idle traversal workers. If their bounded queue is full,
      // descend locally instead of blocking all producers on each other.
      if (concurrency_ > 1) {
        ++remainingSubtrees_;
        if (subtrees_.try_enqueue(std::move(child))) continue;
        --remainingSubtrees_;
      }
      stack.push_back({std::move(*child), {}, {}});
    }
  }

  CoTask<void> listWorker() {
    while (auto work = co_await subtrees_.dequeue()) {
      auto result = co_await folly::coro::co_awaitTry(walk(*work));
      if (result.hasException())
        fail(*work, "list", Status(StatusCode::kUnknown, result.exception().what().toStdString()));
      if (remainingSubtrees_.fetch_sub(1) == 1) {
        for (uint32_t i = 0; i < concurrency_; ++i) co_await subtrees_.enqueue(std::nullopt);
      }
    }
  }

  meta::client::MetaClient &client_;
  const flat::UserInfo &user_;
  const argparse::ArgumentParser &parser_;
  const uint32_t concurrency_;
  const uint32_t maxDepth_;
  const bool recursive_;
  const bool verbose_;
  std::ostream &output_;
  folly::CPUThreadPoolExecutor exec_;
  folly::fibers::Semaphore rpcSlots_;
  folly::coro::BoundedQueue<std::optional<Work>> subtrees_;
  folly::coro::BoundedQueue<std::optional<Work>> updates_;
  std::atomic<uint64_t> remainingSubtrees_{1};
  std::atomic<size_t> peakPending_{0};
  std::mutex outputMutex_;
  uint64_t updated_ = 0, skipped_ = 0, skippedBlobDirs_ = 0, failed_ = 0;
  status_code_t firstError_ = StatusCode::kOK;
  std::optional<Status> fatal_;
  std::atomic<bool> stopped_{false};
  std::atomic<uint64_t> listed_{0};
  CancellationSource monitorStop_;
  const std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
};

CoTryTask<Dispatcher::OutputTable> handleSetLayout(IEnv &ienv,
                                                   const argparse::ArgumentParser &parser,
                                                   const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  const auto recursive = parser.get<bool>("--recursive");
  auto threads = parser.get<uint32_t>("--threads");
  auto concurrency = parser.get<uint32_t>("--concurrency");
  const auto depth = parser.present<uint32_t>("--max-depth");
  const auto maxPending = parser.get<uint32_t>("--max-pending");
  const auto verbose = parser.get<bool>("--verbose");
  ENSURE_USAGE(threads > 0 && concurrency > 0 && maxPending > 0,
               "--threads, --concurrency and --max-pending must be positive");
  ENSURE_USAGE(recursive || !depth, "--max-depth requires --recursive");
  const auto maxDepth = recursive ? depth.value_or(std::numeric_limits<uint32_t>::max()) : 0;
  if (maxDepth == 0) threads = concurrency = 1;

  // Check argument syntax and explicit values independently of the entry layout.
  // Compatibility with an existing chain list is a per-directory failure.
  auto options = parseLayout(parser, meta::Layout::newEmpty(flat::ChainTableId(1), 1, 1));
  ENSURE_USAGE(options.has_value(), "Specify at least one layout option");
  ENSURE_USAGE(options->stripeSize > 0, "--stripe-size must be positive");
  if (parser.present<String>("--chain-list")) CO_RETURN_ON_ERROR(options->valid(true));

  const Path path(parser.get<std::string>("path"));
  auto client = env.metaClientGetter();
  auto inode = co_await client->stat(env.userInfo, env.currentDirId, path, true);
  CO_RETURN_ON_ERROR(inode);
  if (!inode->isDirectory()) co_return makeError(MetaCode::kNotDirectory, "set-layout only supports directories");
  std::array<char, 64 * 1024> buffer;
  std::ofstream file;
  if (auto output = parser.present<String>("--output")) {
    file.rdbuf()->pubsetbuf(buffer.data(), buffer.size());
    file.open(*output, std::ios::out | std::ios::trunc);
    if (!file) co_return makeError(StatusCode::kIOError, fmt::format("Cannot open output file {}", *output));
  }
  auto &output = file.is_open() ? static_cast<std::ostream &>(file) : std::cout;
  // Folly's executor and queues require extended alignment that the coroutine
  // frame allocator does not guarantee. Allocate the task with aligned new.
  auto task = std::make_unique<SetLayoutTask>(*client,
                                              env.userInfo,
                                              parser,
                                              inode->id,
                                              path,
                                              threads,
                                              concurrency,
                                              maxDepth,
                                              recursive,
                                              maxPending,
                                              verbose,
                                              output);
  co_return co_await task->run();
}

}  // namespace

CoTryTask<void> registerSetLayoutHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handleSetLayout);
}
}  // namespace hf3fs::client::cli
