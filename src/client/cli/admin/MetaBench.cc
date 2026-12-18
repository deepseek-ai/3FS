#include <array>
#include <bit>
#include <boost/iostreams/device/array.hpp>
#include <boost/iostreams/stream.hpp>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <fcntl.h>
#include <folly/Random.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/executors/GlobalExecutor.h>
#include <folly/experimental/coro/Baton.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Invoke.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/json.h>
#include <folly/logging/xlog.h>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "AdminEnv.h"
#include "client/cli/admin/Bench.h"
#include "client/cli/admin/FileWrapper.h"
#include "client/cli/admin/Layout.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "client/meta/MetaClient.h"
#include "client/storage/StorageClient.h"
#include "client/storage/TargetSelection.h"
#include "common/serde/Serde.h"
#include "common/utils/Duration.h"
#include "common/utils/MagicEnum.hpp"
#include "common/utils/OptionalUtils.h"
#include "common/utils/Result.h"
#include "fbs/core/user/User.h"
#include "fbs/meta/Common.h"
#include "fbs/storage/Common.h"
#include "fmt/core.h"

namespace hf3fs::client::cli {

enum Operation { Create, Stat, Remove, TestRpc, Truncate, Sync, Utimes, Open, List, CreateSyncClose };

auto getParser() {
  argparse::ArgumentParser parser("meta-bench");
  parser.add_argument("--path");
  parser.add_argument("--op");
  parser.add_argument("--threads").scan<'u', uint32_t>().default_value(32u);
  parser.add_argument("--coroutines").scan<'u', uint32_t>();
  parser.add_argument("--dirs").scan<'u', uint32_t>();
  parser.add_argument("--files").scan<'u', uint32_t>();
  parser.add_argument("--length").scan<'u', uint32_t>().default_value(0u);
  parser.add_argument("--repeat").default_value(false).implicit_value(true);
  parser.add_argument("--no-follow")
      .default_value(false)
      .implicit_value(true)
      .help("Do not follow the final symlink (Stat only; enables the metadata cache fast path)");
  parser.add_argument("--duration")
      .scan<'u', uint32_t>()
      .default_value(0u)
      .help("Timed Stat/TestRpc/CreateSyncClose measurement seconds; 0 keeps the original finite/repeat mode");
  parser.add_argument("--warmup")
      .scan<'u', uint32_t>()
      .default_value(10u)
      .help("Warmup seconds before a timed measurement");
  parser.add_argument("--start-at-ms")
      .scan<'u', uint64_t>()
      .default_value(uint64_t{0})
      .help("Optional Unix timestamp in milliseconds for the start of the timed measurement");
  parser.add_argument("--histogram-output")
      .default_value(std::string())
      .help("Timed only: write mergeable per-stage latency histograms and throughput time series as JSON");
  return parser;
}

#define META_BENCH_CHECK(result)          \
  do {                                    \
    auto &&_status = result;              \
    XLOGF_IF(FATAL,                       \
             (_status.hasError()),        \
             "{} {}:{} failed, error {}", \
             magic_enum::enum_name(op),   \
             parent,                      \
             OptionalFmt(name),           \
             _status.error());            \
  } while (0)

static uint64_t toNs(std::chrono::steady_clock::duration d) {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count());
}

struct TimedBench {
  // 32 subdivisions per power of two: upper bounds have at most 3.125% error.
  static constexpr size_t buckets = 2048;
  struct Histogram {
    uint64_t count = 0, sumNs = 0, maxNs = 0;
    std::array<uint64_t, buckets> bins{};
    void add(uint64_t ns) {
      const auto v = std::max<uint64_t>(ns, 1);  // 0ns shares the first bucket
      const auto exponent = std::bit_width(v) - 1;
      const auto base = uint64_t{1} << exponent;
      const auto fraction = exponent >= 5 ? (v - base) >> (exponent - 5) : (v - base) << (5 - exponent);
      ++count;
      sumNs += ns;
      maxNs = std::max(maxNs, ns);
      ++bins[std::min<size_t>(exponent * 32 + fraction, buckets - 1)];
    }
    static double upper(size_t b) { return std::ldexp(1.0 + double(b % 32 + 1) / 32, b / 32); }
    void merge(const Histogram &o) {
      count += o.count;
      sumNs += o.sumNs;
      maxNs = std::max(maxNs, o.maxNs);
      for (size_t b = 0; b < buckets; ++b) bins[b] += o.bins[b];
    }
    double meanUs() const { return count ? double(sumNs) / count / 1000 : 0; }
    double percentileUs(double f) const {
      const auto target = uint64_t(std::ceil(count * f));
      uint64_t n = 0;
      for (size_t b = 0; count && b < buckets; ++b) {
        n += bins[b];
        if (n >= target) return upper(b) / 1000;
      }
      return 0;
    }
    folly::dynamic toJson() const {
      return folly::dynamic::object("count", count)("sum_ns", sumNs)("max_ns", maxNs)(
          "bins",
          folly::dynamic(bins.begin(), bins.end()));
    }
  };
  // stages[0] is the whole operation; CreateSyncClose adds its create, sync and close calls.
  static constexpr size_t kStages = 4;
  struct alignas(64) Stats {
    uint64_t completed = 0;
    std::vector<Histogram> stages;
    // Allocated only for --histogram-output.
    std::vector<uint64_t> perSecond;
    std::vector<Histogram> perMinute;

    void init(size_t stageCount, uint32_t seriesSeconds) {
      stages.resize(stageCount);
      perSecond.resize(seriesSeconds);
      perMinute.resize((seriesSeconds + 59) / 60);
    }
    void merge(const Stats &o) {
      completed += o.completed;
      for (size_t k = 0; k < stages.size(); ++k) stages[k].merge(o.stages[k]);
      for (size_t j = 0; j < perSecond.size(); ++j) perSecond[j] += o.perSecond[j];
      for (size_t j = 0; j < perMinute.size(); ++j) perMinute[j].merge(o.perMinute[j]);
    }
  };
  folly::coro::Baton ready;
  std::chrono::steady_clock::time_point measureBegin, end;
  uint64_t startMs = 0;
  std::vector<Stats> stats;

  size_t secondOf(std::chrono::steady_clock::time_point t) const {
    return std::chrono::duration_cast<std::chrono::seconds>(t - measureBegin).count();
  }
};

CoTask<void> worker(AdminEnv &env,
                    size_t i,
                    meta::client::MetaClient &meta,
                    Operation op,
                    std::vector<std::pair<meta::InodeId, std::optional<Path>>> paths,
                    size_t length,
                    bool repeat,
                    bool noFollow,
                    TimedBench *timed) {
  SCOPE_EXIT { XLOGF(INFO, "Worker {} exit!", i); };
  auto user = env.userInfo;
  // Fresh names per run: rerunning against the same --path must not hit O_EXCL.
  const auto nonce = folly::Random::rand64();
  uint64_t sequence = 0;
  if (timed) co_await timed->ready;
bench:
  for (const auto &[parent, name] : paths) {
    const auto begin = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (timed && begin >= timed->end) co_return;
    std::array<uint64_t, TimedBench::kStages - 1> stageNs{};
    XLOGF(DBG, "{} {}:{}", magic_enum::enum_name(op), parent, OptionalFmt(name));

    switch (op) {
      case CreateSyncClose: {
        XLOGF_IF(FATAL, !name, "name not found");
        auto unique = Path(fmt::format("{}-{:016x}-{}", name->string(), nonce, sequence++));
        auto t0 = std::chrono::steady_clock::now();
        auto opened = co_await meta.createV2(user,
                                             parent,
                                             unique,
                                             flat::Permission(0644),
                                             O_CREAT | O_EXCL | O_WRONLY,
                                             UtcClock::now());
        META_BENCH_CHECK(opened);
        XLOGF_IF(FATAL, !opened->lease || opened->needTruncate, "Expected fresh writable create");
        auto t1 = std::chrono::steady_clock::now();
        auto hint = meta::VersionedLength{length, opened->inode.asFile().truncateVer};
        auto synced = co_await meta.sync(user,
                                         opened->inode.id,
                                         meta::client::SyncFlags::kUpdateLength,
                                         std::nullopt,
                                         UtcClock::now(),
                                         hint);
        META_BENCH_CHECK(synced);
        auto t2 = std::chrono::steady_clock::now();
        // Full sync committed the length and write time. FUSE release now only ends the lease.
        auto closed = co_await meta.closeV2(user, std::move(opened->lease), false, std::nullopt, std::nullopt, hint);
        META_BENCH_CHECK(closed);
        auto t3 = std::chrono::steady_clock::now();
        stageNs = {toNs(t1 - t0), toNs(t2 - t1), toNs(t3 - t2)};
        break;
      }
      case Create:
        XLOGF_IF(FATAL, !name, "name not found");
        META_BENCH_CHECK(
            co_await meta.create(user, parent, *name, std::nullopt, meta::Permission(0777), O_CREAT | O_RDONLY));
        break;
      case Stat:
        META_BENCH_CHECK(co_await meta.stat(user, parent, name, !noFollow));
        break;
      case Remove:
        META_BENCH_CHECK(co_await meta.remove(user, parent, name, true));
        break;
      case TestRpc:
        META_BENCH_CHECK(co_await meta.testRpc());
        break;
      case Truncate: {
        auto stat = co_await meta.stat(user, parent, name, true);
        META_BENCH_CHECK(stat);
        META_BENCH_CHECK(co_await meta.truncate(user, stat->id, length));
        break;
      }
      case Sync: {
        auto stat = co_await meta.stat(user, parent, name, true);
        META_BENCH_CHECK(stat);
        META_BENCH_CHECK(co_await meta.sync(user, stat->id, true, true, std::nullopt));
        break;
      }
      case Utimes:
        META_BENCH_CHECK(co_await meta.utimes(user, parent, name, true, SETATTR_TIME_NOW, std::nullopt));
        break;
      case Open: {
        XLOGF_IF(FATAL, !name, "name not found");
        auto session = meta::client::SessionId::random();
        auto open = co_await meta.create(user, parent, *name, session, flat::Permission(0755), O_CREAT | O_RDWR);
        META_BENCH_CHECK(open);
        META_BENCH_CHECK(co_await meta.close(user, open->id, session, true, false));
        break;
      }
      case List: {
        size_t batchSize = 128;
        std::vector<meta::InodeId> inodes;
        std::string prev;
        while (true) {
          auto list = co_await meta.list(user, parent, name, prev, batchSize, false);
          META_BENCH_CHECK(list);
          for (const auto &entry : list->entries) {
            inodes.push_back(entry.id);
            prev = entry.name;
          }
          if (!list->more) {
            break;
          }
        }
        for (size_t i = 0; i < inodes.size(); i += batchSize) {
          auto batch = std::vector<meta::InodeId>();
          batch.reserve(batchSize);
          for (size_t j = 0; j < batchSize && i + j < inodes.size(); j++) {
            batch.push_back(inodes[i + j]);
          }
          auto stats = co_await meta.batchStat(user, batch);
          META_BENCH_CHECK(stats);
          for (auto &stat : *stats) {
            XLOGF_IF(FATAL, !stat, "List some inodes not found");
          }
        }
        break;
      }
    }
    if (timed) {
      const auto finish = std::chrono::steady_clock::now();
      auto &stats = timed->stats[i];
      // Throughput counts completions inside the window.
      if (finish >= timed->measureBegin && finish < timed->end) {
        ++stats.completed;
        if (!stats.perSecond.empty()) ++stats.perSecond[timed->secondOf(finish)];
      }
      // Latency covers every operation started inside the window, including the drain after its end.
      if (begin >= timed->measureBegin) {
        const auto ns = toNs(finish - begin);
        stats.stages[0].add(ns);
        if (op == CreateSyncClose)
          for (size_t k = 0; k < stageNs.size(); ++k) stats.stages[k + 1].add(stageNs[k]);
        if (!stats.perMinute.empty()) stats.perMinute[timed->secondOf(begin) / 60].add(ns);
      }
    }
  }
  if (repeat || timed) goto bench;
}

CoTryTask<Dispatcher::OutputTable> handleMetaBench(IEnv &ienv,
                                                   const argparse::ArgumentParser &parser,
                                                   const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  Dispatcher::OutputTable table;

  auto path = parser.get<std::string>("--path");
  auto op = magic_enum::enum_cast<Operation>(parser.get<std::string>("--op"));
  auto threads = parser.get<uint32_t>("--threads");
  auto coroutines = parser.get<uint32_t>("--coroutines");
  auto dirs = parser.get<uint32_t>("--dirs");
  auto files = parser.get<uint32_t>("--files");
  auto length = parser.get<uint32_t>("--length");
  auto repeat = parser.get<bool>("--repeat");
  auto noFollow = parser.get<bool>("--no-follow");
  auto duration = parser.get<uint32_t>("--duration");
  auto warmup = parser.get<uint32_t>("--warmup");
  auto startAtMs = parser.get<uint64_t>("--start-at-ms");
  auto histogramOutput = parser.get<std::string>("--histogram-output");
  ENSURE_USAGE(op, "Op not found");
  ENSURE_USAGE(!noFollow || *op == Operation::Stat, "--no-follow requires --op Stat");
  ENSURE_USAGE(threads > 0 && coroutines > 0 && dirs > 0 && files > 0);
  ENSURE_USAGE(!duration || *op == Operation::Stat || *op == Operation::TestRpc || *op == Operation::CreateSyncClose,
               "--duration requires --op Stat, TestRpc or CreateSyncClose");
  ENSURE_USAGE(!startAtMs || duration, "--start-at-ms requires --duration");
  ENSURE_USAGE(histogramOutput.empty() || duration, "--histogram-output requires --duration");
  // Open before running, so that a bad path does not waste the benchmark.
  std::ofstream histogramFile;
  if (!histogramOutput.empty()) {
    histogramFile.open(histogramOutput);
    if (!histogramFile)
      co_return makeError(StatusCode::kIOError, fmt::format("Cannot open histogram output {}", histogramOutput));
  }
  TimedBench timed;
  // Only CreateSyncClose has per-call stages; only the JSON output needs the time series.
  const size_t stageCount = *op == Operation::CreateSyncClose ? TimedBench::kStages : 1;
  const uint32_t seriesSeconds = histogramFile.is_open() ? duration : 0;
  if (duration) {
    timed.stats.resize(coroutines);
    for (auto &stats : timed.stats) stats.init(stageCount, seriesSeconds);
  }

  auto exec = std::make_unique<folly::CPUThreadPoolExecutor>(threads);
  std::vector<folly::SemiFuture<Void>> tasks;
  for (size_t i = 0; i < coroutines; i++) {
    std::vector<std::pair<meta::InodeId, std::optional<Path>>> paths;
    paths.reserve(dirs * files);
    for (size_t dirId = dirs * i; dirId < dirs * (i + 1); dirId++) {
      if (op == Operation::TestRpc) {
        for (size_t fileId = 0; fileId < files; fileId++) {
          paths.emplace_back(meta::InodeId::root(), std::nullopt);
        }
        continue;
      }
      auto dirPath = Path(fmt::format("{}/dir-{:08d}", path, dirId));
      auto result = co_await env.metaClientGetter()->mkdirs(env.userInfo,
                                                            meta::InodeId::root(),
                                                            dirPath,
                                                            flat::Permission(0755),
                                                            true);
      XLOGF_IF(FATAL,
               !result && result.error().code() != MetaCode::kExists,
               "Failed to mkdir {}, error {}",
               dirPath,
               result.error());
      result = co_await env.metaClientGetter()->stat(env.userInfo, meta::InodeId::root(), dirPath, true);
      XLOGF_IF(FATAL, !result, "Failed to stat {}, error {}", dirPath, result.error());
      if (op == Operation::List) {
        paths.emplace_back(result->id, std::nullopt);
      } else {
        for (size_t fileId = 0; fileId < files; fileId++) {
          auto fname = fmt::format("file-{:08d}", fileId);
          paths.emplace_back(result->id, fname);
        }
      }
    }

    tasks.push_back(worker(env,
                           i,
                           *env.metaClientGetter(),
                           *op,
                           std::move(paths),
                           length,
                           repeat,
                           noFollow,
                           duration ? &timed : nullptr)
                        .scheduleOn(exec.get())
                        .start());
  }

  if (duration) {
    const auto wallNow = std::chrono::system_clock::now();
    const auto steadyNow = std::chrono::steady_clock::now();
    auto delay = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::seconds(warmup));
    if (startAtMs) {
      const auto requested = std::chrono::system_clock::time_point(std::chrono::milliseconds(startAtMs));
      delay = std::max(delay, std::chrono::duration_cast<std::chrono::milliseconds>(requested - wallNow));
    }
    timed.measureBegin = steadyNow + delay;
    timed.end = timed.measureBegin + std::chrono::seconds(duration);
    timed.startMs = std::chrono::duration_cast<std::chrono::milliseconds>((wallNow + delay).time_since_epoch()).count();
    XLOGF(INFO,
          "Timed benchmark measurement_start_ms={} duration_seconds={} workers={}",
          timed.startMs,
          duration,
          coroutines);
    // Do not let an early client saturate Meta while peers still resolve their
    // input directories. All clients start warmup at the same absolute time.
    const auto warmupBegin = timed.measureBegin - std::chrono::seconds(warmup);
    const auto wait = warmupBegin - std::chrono::steady_clock::now();
    if (wait > std::chrono::steady_clock::duration::zero())
      co_await folly::coro::sleep(std::chrono::ceil<std::chrono::microseconds>(wait));
    timed.ready.post();
  }
  co_await folly::coro::collectAllRange(std::move(tasks));
  if (duration) {
    TimedBench::Stats total;
    total.init(stageCount, seriesSeconds);
    for (const auto &stats : timed.stats) total.merge(stats);
    if (histogramFile.is_open()) {
      auto stages = folly::dynamic::array();
      for (const auto &h : total.stages) stages.push_back(h.toJson());
      auto perMinute = folly::dynamic::array();
      for (const auto &h : total.perMinute) perMinute.push_back(h.toJson());
      folly::dynamic json = folly::dynamic::object;
      json["completed"] = total.completed;
      json["seconds"] = duration;
      json["start_ms"] = timed.startMs;
      json["stages"] = std::move(stages);
      json["per_second"] = folly::dynamic(total.perSecond.begin(), total.perSecond.end());
      json["per_minute"] = std::move(perMinute);
      histogramFile << folly::toJson(json) << '\n';
      histogramFile.close();
      if (!histogramFile)
        co_return makeError(StatusCode::kIOError, fmt::format("Cannot write histogram output {}", histogramOutput));
    }
    const auto &latency = total.stages[0];
    table.push_back({"completed", "seconds", "IOPS", "mean_us", "p50_upper_us", "p95_upper_us", "p99_upper_us"});
    table.push_back({fmt::format("{}", total.completed),
                     fmt::format("{}", duration),
                     fmt::format("{:.2f}", double(total.completed) / duration),
                     fmt::format("{:.2f}", latency.meanUs()),
                     fmt::format("{:.2f}", latency.percentileUs(0.50)),
                     fmt::format("{:.2f}", latency.percentileUs(0.95)),
                     fmt::format("{:.2f}", latency.percentileUs(0.99))});
  }
  co_return table;
}

CoTryTask<void> registerMetaBenchHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handleMetaBench);
}

}  // namespace hf3fs::client::cli