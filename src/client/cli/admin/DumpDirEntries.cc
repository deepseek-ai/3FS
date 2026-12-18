#include "DumpDirEntries.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <folly/ScopeGuard.h>
#include <folly/Synchronized.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Invoke.h>
#include <folly/futures/Future.h>
#include <folly/logging/xlog.h>
#include <fstream>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "AdminEnv.h"
#include "DumpParquetOptions.h"
#include "analytics/EscapeNonUtf8.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/IEnv.h"
#include "client/cli/common/Utils.h"
#include "common/serde/Serde.h"
#include "common/utils/Result.h"
#include "fbs/meta/Schema.h"
#include "fmt/core.h"
#include "meta/event/Scan.h"

namespace hf3fs::client::cli {
namespace {

std::string defaultOutputDir() {
  time_t now = ::time(nullptr);
  struct tm tmbuf;
  ::localtime_r(&now, &tmbuf);
  char buf[32] = {0};
  ::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tmbuf);
  return fmt::format("dentries-{}", buf);
}

uint64_t elapsedMs(std::chrono::steady_clock::time_point since) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - since).count();
}

struct FileDumpRecord {
  SERDE_STRUCT_FIELD(file, std::string{});
  SERDE_STRUCT_FIELD(fileBytes, uint64_t{});
  SERDE_STRUCT_FIELD(numEntries, uint64_t{});
  SERDE_STRUCT_FIELD(scanMs, uint64_t{});  // wall time awaiting FDB batches accumulated into this file
  SERDE_STRUCT_FIELD(writeParquetMs, uint64_t{});
  SERDE_STRUCT_FIELD(writeIoMs, uint64_t{});  // io share of writeParquetMs, the rest is cpu
};

struct ShardDumpRecord {
  SERDE_STRUCT_FIELD(shard, uint32_t{});
  SERDE_STRUCT_FIELD(worker, uint32_t{});
  SERDE_STRUCT_FIELD(scanned, uint64_t{});
  SERDE_STRUCT_FIELD(saved, uint64_t{});
  SERDE_STRUCT_FIELD(scanMs, uint64_t{});      // wall time awaiting cursor batches of this shard
  SERDE_STRUCT_FIELD(scanRounds, uint64_t{});  // successful FDB getRange rounds
  SERDE_STRUCT_FIELD(scanRetries, uint64_t{});
  SERDE_STRUCT_FIELD(truncated, bool{});  // stopped early by maxDentriesPerShard
};

struct WorkerDumpRecord {
  SERDE_STRUCT_FIELD(worker, uint32_t{});
  SERDE_STRUCT_FIELD(shards, uint32_t{});
  SERDE_STRUCT_FIELD(scanned, uint64_t{});
  SERDE_STRUCT_FIELD(saved, uint64_t{});
  SERDE_STRUCT_FIELD(scanMs, uint64_t{});
  SERDE_STRUCT_FIELD(writeParquetMs, uint64_t{});
  SERDE_STRUCT_FIELD(files, uint32_t{});
  SERDE_STRUCT_FIELD(fileBytes, uint64_t{});
};

struct DumpStatus {
  SERDE_STRUCT_FIELD(timestamp, std::time_t{});  // snapshot timestamp stamped on every row
  SERDE_STRUCT_FIELD(finishTimestamp, std::time_t{});
  SERDE_STRUCT_FIELD(fdbClusterFile, std::string{});
  SERDE_STRUCT_FIELD(numShards, uint32_t{});
  SERDE_STRUCT_FIELD(numEntriesPerFile, uint32_t{});
  SERDE_STRUCT_FIELD(threads, uint32_t{});
  SERDE_STRUCT_FIELD(maxDentriesPerShard, uint64_t{});  // > 0 means the dump is partial (testing only)
  SERDE_STRUCT_FIELD(totalSaved, uint64_t{});
  SERDE_STRUCT_FIELD(wallTimeMs, uint64_t{});
  SERDE_STRUCT_FIELD(sumScanMs, uint64_t{});  // wall time summed over workers awaiting FDB scan batches
  SERDE_STRUCT_FIELD(sumWriteParquetMs, uint64_t{});
  SERDE_STRUCT_FIELD(sumWriteIoMs, uint64_t{});  // io share of sumWriteParquetMs, the rest is cpu
  SERDE_STRUCT_FIELD(sumFileBytes, uint64_t{});
  SERDE_STRUCT_FIELD(files, std::vector<FileDumpRecord>{});
  SERDE_STRUCT_FIELD(workers, std::vector<WorkerDumpRecord>{});
  SERDE_STRUCT_FIELD(shards, std::vector<ShardDumpRecord>{});
  SERDE_STRUCT_FIELD(errors, std::vector<std::string>{});
  SERDE_STRUCT_FIELD(mode, std::string{"compact"});
};

struct DirEntryRow {
  SERDE_STRUCT_FIELD(timestamp, std::time_t{});
  SERDE_STRUCT_FIELD(entry, meta::DirEntry{});
};

bool writeDirEntriesParquet(const Path &filePath,
                            std::vector<meta::DirEntry> &entries,
                            const time_t timestamp,
                            uint64_t &writeParquetMs,
                            uint64_t &writeIoMs,
                            bool full) {
  auto options = dumpWriterOptions();
  if (!full) {
    options.columnFilter = analytics::excludeColumns({"entry_uuid"});
  }
  auto writer = analytics::SerdeObjectWriter<DirEntryRow>::open(filePath, options);
  if (!writer) return false;

  const auto writeBegin = std::chrono::steady_clock::now();

  DirEntryRow row;
  row.timestamp = timestamp;

  for (auto &entry : entries) {
    // escape non-utf8 names before moving into the row: parquet enforces valid utf8
    entry.name = analytics::escapeNonUtf8(std::move(entry.name));
    if (entry.gcInfo.has_value()) {
      entry.gcInfo->origPath = analytics::escapeNonUtf8(entry.gcInfo->origPath.native());
    }
    row.entry = std::move(entry);

    *writer << row;
    if (!writer->ok()) return false;
  }

  if (!writer->close()) return false;
  writeParquetMs += elapsedMs(writeBegin);
  writeIoMs = writer->stats().ioNanos / 1'000'000;

  return true;
}

auto getParser() {
  argparse::ArgumentParser parser("dump-dentries");
  parser.add_argument("-n", "--num-dentries-perfile").default_value(uint32_t{10'000'000}).scan<'u', uint32_t>();
  parser.add_argument("-f", "--fdb-cluster-file").default_value(std::string{"./fdb.cluster"});
  parser.add_argument("-o", "--output-dir", "-d", "--dentry-dir").default_value(defaultOutputDir());
  parser.add_argument("-t", "--threads").default_value(uint32_t(8)).scan<'u', uint32_t>();
  // for testing: take only the first N entries of each shard, the dump is partial
  parser.add_argument("--max-dentries-per-shard").default_value(uint64_t{0}).scan<'u', uint64_t>();
  parser.add_argument("--mode").default_value(std::string{"compact"});
  return parser;
}

CoTryTask<Dispatcher::OutputTable> dumpDirEntries(IEnv &ienv,
                                                  const argparse::ArgumentParser &parser,
                                                  const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  ENSURE_USAGE(env.mgmtdClientGetter);

  const auto &fdbClusterFile = parser.get<std::string>("fdb-cluster-file");
  const auto &numEntriesPerFile = parser.get<uint32_t>("num-dentries-perfile");
  const auto &outputDir = parser.get<std::string>("output-dir");
  const auto threads = parser.get<uint32_t>("threads");
  const auto maxDentriesPerShard = parser.get<uint64_t>("max-dentries-per-shard");
  const auto &mode = parser.get<std::string>("mode");
  ENSURE_USAGE(mode == "compact" || mode == "full", fmt::format("--mode must be 'compact' or 'full', got '{}'", mode));
  const bool full = mode == "full";

  ENSURE_USAGE(threads > 0);
  ENSURE_USAGE(!fdbClusterFile.empty());
  ENSURE_USAGE(boost::filesystem::exists(fdbClusterFile),
               fmt::format("fdb cluster file not found: {}", fdbClusterFile));
  ENSURE_USAGE(!outputDir.empty());
  ENSURE_USAGE(numEntriesPerFile > 0);

  if (boost::filesystem::exists(outputDir)) {
    XLOGF(CRITICAL, "Output directory for directory entries already exists: {}", outputDir);
    co_return makeError(StatusCode::kInvalidArg, fmt::format("output directory already exists: {}", outputDir));
  }

  auto dumpRes = co_await dumpDirEntriesFromFdb(fdbClusterFile,
                                                numEntriesPerFile,
                                                outputDir,
                                                std::max(uint32_t(1), threads),
                                                maxDentriesPerShard,
                                                full);
  if (!dumpRes) co_return makeError(dumpRes.error());

  Dispatcher::OutputTable table;
  table.push_back({fmt::format("Directory entries saved to directory: {}", outputDir)});
  table.push_back({fmt::format("Dump status saved to file: {}", (Path(outputDir) / "dump-status.json").string())});
  co_return table;
}
}  // namespace

CoTryTask<Void> dumpDirEntriesFromFdb(const std::string fdbClusterFile,
                                      const uint32_t numEntriesPerDir,
                                      const std::string dentryDir,
                                      const uint32_t threads,
                                      const uint64_t maxDentriesPerShard,
                                      const bool full) {
  const auto commandBegin = std::chrono::steady_clock::now();

  XLOGF_IF(CRITICAL,
           maxDentriesPerShard > 0,
           "Dumping at most {} entries per shard: the dump is PARTIAL and only good for testing, "
           "do not use it for orphaned chunk analysis",
           maxDentriesPerShard);

  boost::system::error_code err{};
  boost::filesystem::create_directories(dentryDir, err);

  if (UNLIKELY(err.failed())) {
    XLOGF(CRITICAL, "Failed to create directory {}, error: {}", dentryDir, err.message());
    co_return makeError(StatusCode::kIOError,
                        fmt::format("failed to create directory {}, error {}", dentryDir, err.message()));
  }

  XLOGF(CRITICAL, "Saving directory entries to directory: {}", dentryDir);

  meta::server::MetaScan::Options options;
  options.fdb_cluster_file = fdbClusterFile;
  auto scan = std::make_unique<meta::server::MetaScan>(options);
  auto exec = std::make_unique<folly::CPUThreadPoolExecutor>(threads);

  const time_t timestamp = UtcClock::secondsSinceEpoch();
  std::atomic<size_t> nextShard{0};
  std::atomic<uint64_t> numEntriesSaved{0};
  std::atomic<uint64_t> sumScanMs{0};
  std::atomic<uint64_t> sumWriteParquetMs{0};
  std::atomic<uint64_t> sumWriteIoMs{0};
  std::atomic<uint64_t> sumFileBytes{0};
  folly::Synchronized<std::vector<FileDumpRecord>, std::mutex> fileRecords;
  folly::Synchronized<std::vector<ShardDumpRecord>, std::mutex> shardRecords;
  folly::Synchronized<std::vector<WorkerDumpRecord>, std::mutex> workerRecords;

  auto worker = [&](size_t workerIdx) -> CoTryTask<Void> {
    size_t fileSeq = 0;
    WorkerDumpRecord workerRecord;
    workerRecord.worker = workerIdx;
    SCOPE_EXIT {
      sumScanMs += workerRecord.scanMs;
      workerRecord.files = fileSeq;
      workerRecords.lock()->push_back(workerRecord);
    };

    std::vector<meta::DirEntry> dentryBatch;
    dentryBatch.reserve(numEntriesPerDir);
    uint64_t batchScanMs = 0;

    auto flush = [&]() -> Result<Void> {
      auto fileName = fmt::format("{}-{}.parquet", workerIdx, fileSeq++);
      auto filePath = Path(dentryDir) / fileName;

      uint64_t writeParquetMs = 0, writeIoMs = 0;
      if (!writeDirEntriesParquet(filePath, dentryBatch, timestamp, writeParquetMs, writeIoMs, full)) {
        XLOGF(ERR, "Failed to save {} directory entries to file: {}", dentryBatch.size(), filePath);
        return makeError(StatusCode::kIOError, fmt::format("failed to write parquet file: {}", fileName));
      }

      boost::system::error_code sizeErr{};
      auto fileSize = boost::filesystem::file_size(filePath, sizeErr);
      uint64_t fileBytes = sizeErr.failed() ? 0 : fileSize;

      XLOGF(WARN,
            "{} directory entries saved to file: {} (scan {}ms, write {}ms, io {}ms)",
            dentryBatch.size(),
            filePath,
            batchScanMs,
            writeParquetMs,
            writeIoMs);
      fileRecords.lock()->push_back({fileName, fileBytes, dentryBatch.size(), batchScanMs, writeParquetMs, writeIoMs});
      numEntriesSaved += dentryBatch.size();
      sumWriteParquetMs += writeParquetMs;
      sumWriteIoMs += writeIoMs;
      sumFileBytes += fileBytes;
      workerRecord.writeParquetMs += writeParquetMs;
      workerRecord.fileBytes += fileBytes;

      dentryBatch.clear();
      batchScanMs = 0;
      return Void{};
    };

    while (true) {
      auto shard = nextShard.fetch_add(1);
      if (shard >= meta::server::MetaScan::kNumShards) break;

      ShardDumpRecord shardRecord;
      shardRecord.shard = shard;
      shardRecord.worker = workerIdx;

      auto cursor = scan->dirEntryCursor(shard);
      while (true) {
        auto scanBegin = std::chrono::steady_clock::now();
        auto entries = co_await cursor.next();
        auto scanElapsed = elapsedMs(scanBegin);
        shardRecord.scanMs += scanElapsed;
        batchScanMs += scanElapsed;
        CO_RETURN_ON_ERROR(entries);
        if (entries->empty()) break;

        if (maxDentriesPerShard > 0 && entries->size() > maxDentriesPerShard - shardRecord.scanned) {
          entries->resize(maxDentriesPerShard - shardRecord.scanned);
        }
        shardRecord.scanned += entries->size();
        shardRecord.saved += entries->size();
        for (auto &entry : *entries) {
          dentryBatch.push_back(std::move(entry));
        }
        if (dentryBatch.size() >= numEntriesPerDir) {
          CO_RETURN_ON_ERROR(flush());
        }
        if (maxDentriesPerShard > 0 && shardRecord.scanned >= maxDentriesPerShard) {
          shardRecord.truncated = true;
          break;
        }
      }

      shardRecord.scanRounds = cursor.stats().rounds;
      shardRecord.scanRetries = cursor.stats().retries;
      workerRecord.shards++;
      workerRecord.scanned += shardRecord.scanned;
      workerRecord.saved += shardRecord.saved;
      workerRecord.scanMs += shardRecord.scanMs;
      shardRecords.lock()->push_back(shardRecord);
    }

    if (!dentryBatch.empty()) {
      CO_RETURN_ON_ERROR(flush());
    }
    co_return Void{};
  };

  std::vector<folly::SemiFuture<Result<Void>>> workers;
  for (size_t workerIdx = 0; workerIdx < threads; workerIdx++) {
    workers.push_back(folly::coro::co_invoke(worker, workerIdx).scheduleOn(exec.get()).start());
  }

  auto results = co_await folly::coro::collectAllRange(std::move(workers));

  DumpStatus status;
  std::optional<Status> firstError;
  for (const auto &result : results) {
    if (result.hasError()) {
      status.errors.push_back(result.error().describe());
      if (!firstError) firstError = result.error();
    }
  }

  status.timestamp = timestamp;
  status.finishTimestamp = UtcClock::secondsSinceEpoch();
  status.fdbClusterFile = fdbClusterFile;
  status.numShards = meta::server::MetaScan::kNumShards;
  status.numEntriesPerFile = numEntriesPerDir;
  status.threads = threads;
  status.maxDentriesPerShard = maxDentriesPerShard;
  status.mode = full ? std::string{"full"} : std::string{"compact"};
  status.totalSaved = numEntriesSaved.load();
  status.wallTimeMs = elapsedMs(commandBegin);
  status.sumScanMs = sumScanMs.load();
  status.sumWriteParquetMs = sumWriteParquetMs.load();
  status.sumWriteIoMs = sumWriteIoMs.load();
  status.sumFileBytes = sumFileBytes.load();
  status.files = std::move(*fileRecords.lock());
  status.workers = std::move(*workerRecords.lock());
  status.shards = std::move(*shardRecords.lock());

  auto fileKey = [](const FileDumpRecord &record) {
    uint32_t worker = 0, seq = 0;
    std::sscanf(record.file.c_str(), "%u-%u", &worker, &seq);
    return std::make_pair(worker, seq);
  };
  std::sort(status.files.begin(), status.files.end(), [&](const auto &a, const auto &b) {
    return fileKey(a) < fileKey(b);
  });
  std::sort(status.workers.begin(), status.workers.end(), [](const auto &a, const auto &b) {
    return a.worker < b.worker;
  });
  std::sort(status.shards.begin(), status.shards.end(), [](const auto &a, const auto &b) { return a.shard < b.shard; });

  auto statusFilePath = Path(dentryDir) / "dump-status.json";
  std::ofstream statusFile{statusFilePath};
  if (statusFile) statusFile << serde::toJsonString(status, false /*sortKeys*/, true /*prettyFormatting*/);
  if (UNLIKELY(!statusFile)) {
    XLOGF(ERR, "Failed to write dump status file: {}", statusFilePath);
    if (!firstError) {
      co_return makeError(StatusCode::kIOError, fmt::format("failed to write dump status file: {}", statusFilePath));
    }
  }

  if (firstError) co_return makeError(std::move(*firstError));

  XLOGF(CRITICAL,
        "In total {} directory entries saved to directory: {} ({}ms), dump status saved to file: {}",
        numEntriesSaved.load(),
        dentryDir,
        status.wallTimeMs,
        statusFilePath);
  co_return Void{};
}

CoTryTask<void> registerDumpDirEntriesHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, dumpDirEntries);
}

}  // namespace hf3fs::client::cli
