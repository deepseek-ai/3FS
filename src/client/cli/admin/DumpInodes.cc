#include "DumpInodes.h"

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
#include "meta/event/Scan.h"

namespace hf3fs::client::cli {
namespace {

std::string defaultOutputDir() {
  time_t now = ::time(nullptr);
  struct tm tmbuf;
  ::localtime_r(&now, &tmbuf);
  char buf[32] = {0};
  ::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tmbuf);
  return fmt::format("inodes-{}", buf);
}

uint64_t elapsedMs(std::chrono::steady_clock::time_point since) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - since).count();
}

struct FileDumpRecord {
  SERDE_STRUCT_FIELD(file, std::string{});
  SERDE_STRUCT_FIELD(fileBytes, uint64_t{});
  SERDE_STRUCT_FIELD(numInodes, uint64_t{});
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
  SERDE_STRUCT_FIELD(truncated, bool{});  // stopped early by maxInodesPerShard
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
  SERDE_STRUCT_FIELD(numInodesPerFile, uint32_t{});
  SERDE_STRUCT_FIELD(threads, uint32_t{});
  SERDE_STRUCT_FIELD(allInodes, bool{});
  SERDE_STRUCT_FIELD(maxInodesPerShard, uint64_t{});  // > 0 means the dump is partial (testing only)
  SERDE_STRUCT_FIELD(totalScanned, uint64_t{});       // all inodes seen, including filtered non-file inodes
  SERDE_STRUCT_FIELD(scannedFiles, uint64_t{});
  SERDE_STRUCT_FIELD(scannedDirectories, uint64_t{});
  SERDE_STRUCT_FIELD(scannedSymlinks, uint64_t{});
  SERDE_STRUCT_FIELD(scannedSpecials, uint64_t{});  // FIFOs and Unix domain sockets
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

struct InodeRow {
  SERDE_STRUCT_FIELD(timestamp, std::time_t{});
  SERDE_STRUCT_FIELD(inode, meta::Inode{});
};

bool writeInodesParquet(const Path &filePath,
                        std::vector<meta::Inode> &inodes,
                        const time_t timestamp,
                        uint64_t &writeParquetMs,
                        uint64_t &writeIoMs,
                        bool full) {
  auto options = dumpWriterOptions();
  if (!full) {
    options.columnFilter = analytics::excludeColumns(
        {"inode_typeFile_layout_chainsChainRange_seed", "inode_typeFile_layout_chainsChainRange_shuffle"});
  }
  auto writer = analytics::SerdeObjectWriter<InodeRow>::open(filePath, options);
  if (!writer) return false;

  const auto writeBegin = std::chrono::steady_clock::now();

  InodeRow row;
  row.timestamp = timestamp;

  for (auto &inode : inodes) {
    // escape non-utf8 names before moving into the row: parquet enforces valid utf8
    if (inode.isDirectory()) {
      auto &name = inode.asDirectory().name;
      name = analytics::escapeNonUtf8(std::move(name));
    } else if (inode.isSymlink()) {
      inode.asSymlink().target = analytics::escapeNonUtf8(inode.asSymlink().target.native());
    }
    if (!full) {
      inode.atime = inode.atime.castGranularity(Duration{std::chrono::seconds(1)});
      inode.ctime = inode.ctime.castGranularity(Duration{std::chrono::seconds(1)});
      inode.mtime = inode.mtime.castGranularity(Duration{std::chrono::seconds(1)});
    }
    row.inode = std::move(inode);

    *writer << row;
    if (!writer->ok()) return false;
  }

  if (!writer->close()) return false;
  writeParquetMs += elapsedMs(writeBegin);
  writeIoMs = writer->stats().ioNanos / 1'000'000;

  return true;
}

auto getParser() {
  argparse::ArgumentParser parser("dump-inodes");
  parser.add_argument("-n", "--num-inodes-perfile").default_value(uint32_t{10'000'000}).scan<'u', uint32_t>();
  parser.add_argument("-f", "--fdb-cluster-file").default_value(std::string{"./fdb.cluster"});
  parser.add_argument("-o", "--output-dir", "-i", "--inode-dir").default_value(defaultOutputDir());
  // deprecated no-op: parquet is the only output format now
  parser.add_argument("-q", "--parquet-format").default_value(false).implicit_value(true);
  parser.add_argument("-a", "--all-inodes").default_value(false).implicit_value(true);
  parser.add_argument("-t", "--threads").default_value(uint32_t(8)).scan<'u', uint32_t>();
  // for testing: take only the first N inodes of each shard, the dump is partial
  parser.add_argument("--max-inodes-per-shard").default_value(uint64_t{0}).scan<'u', uint64_t>();
  parser.add_argument("--mode").default_value(std::string{"compact"});
  return parser;
}

CoTryTask<Dispatcher::OutputTable> dumpInodes(IEnv &ienv,
                                              const argparse::ArgumentParser &parser,
                                              const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  ENSURE_USAGE(env.mgmtdClientGetter);

  const auto &fdbClusterFile = parser.get<std::string>("fdb-cluster-file");
  const auto &numInodesPerFile = parser.get<uint32_t>("num-inodes-perfile");
  const auto &outputDir = parser.get<std::string>("output-dir");
  const auto &allInodes = parser.get<bool>("all-inodes");
  const auto &threads = parser.get<uint32_t>("threads");
  const auto &maxInodesPerShard = parser.get<uint64_t>("max-inodes-per-shard");
  const auto &mode = parser.get<std::string>("mode");
  ENSURE_USAGE(mode == "compact" || mode == "full", fmt::format("--mode must be 'compact' or 'full', got '{}'", mode));
  const bool full = mode == "full";

  ENSURE_USAGE(threads > 0);
  ENSURE_USAGE(!fdbClusterFile.empty());
  ENSURE_USAGE(boost::filesystem::exists(fdbClusterFile),
               fmt::format("fdb cluster file not found: {}", fdbClusterFile));
  ENSURE_USAGE(!outputDir.empty());

  XLOGF_IF(WARN,
           parser.get<bool>("parquet-format"),
           "-q/--parquet-format is deprecated and ignored: parquet is the only output format now");

  if (boost::filesystem::exists(outputDir)) {
    XLOGF(CRITICAL, "Output directory for inodes already exists: {}", outputDir);
    co_return makeError(StatusCode::kInvalidArg, fmt::format("output directory already exists: {}", outputDir));
  }

  auto dumpRes = co_await dumpInodesFromFdb(fdbClusterFile,
                                            numInodesPerFile,
                                            outputDir,
                                            allInodes,
                                            std::max((uint32_t)1, threads),
                                            maxInodesPerShard,
                                            full);
  if (!dumpRes) co_return makeError(dumpRes.error());

  Dispatcher::OutputTable table;
  table.push_back({fmt::format("Inodes saved to directory: {}", outputDir)});
  table.push_back({fmt::format("Dump status saved to file: {}", (Path(outputDir) / "dump-status.json").string())});
  co_return table;
}

}  // namespace

CoTryTask<Void> dumpInodesFromFdb(const std::string fdbClusterFile,
                                  const uint32_t numInodesPerFile,
                                  const std::string inodeDir,
                                  const bool dumpAllInodes,
                                  const uint32_t threads,
                                  const uint64_t maxInodesPerShard,
                                  const bool full) {
  const auto commandBegin = std::chrono::steady_clock::now();

  XLOGF_IF(CRITICAL,
           maxInodesPerShard > 0,
           "Dumping at most {} inodes per shard: the dump is PARTIAL and only good for testing, "
           "do not use it for orphaned chunk analysis",
           maxInodesPerShard);

  boost::system::error_code err{};
  boost::filesystem::create_directories(inodeDir, err);

  if (UNLIKELY(err.failed())) {
    XLOGF(CRITICAL, "Failed to create directory {}, error: {}", inodeDir, err.message());
    co_return makeError(StatusCode::kIOError);
  }

  XLOGF(CRITICAL, "Saving inodes to directory: {}", inodeDir);

  meta::server::MetaScan::Options options;
  options.fdb_cluster_file = fdbClusterFile;
  auto scan = std::make_unique<meta::server::MetaScan>(options);
  auto exec = std::make_unique<folly::CPUThreadPoolExecutor>(threads);

  const time_t timestamp = UtcClock::secondsSinceEpoch();
  std::atomic<size_t> nextShard{0};
  std::atomic<uint64_t> totalScanned{0};
  std::atomic<uint64_t> scannedFiles{0};
  std::atomic<uint64_t> scannedDirectories{0};
  std::atomic<uint64_t> scannedSymlinks{0};
  std::atomic<uint64_t> scannedSpecials{0};
  std::atomic<uint64_t> numInodesSaved{0};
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

    std::vector<meta::Inode> inodeBatch;
    inodeBatch.reserve(numInodesPerFile);
    uint64_t batchScanMs = 0;

    auto flush = [&]() -> Result<Void> {
      auto fileName = fmt::format("{}-{}.parquet", workerIdx, fileSeq++);
      auto filePath = Path(inodeDir) / fileName;

      uint64_t writeParquetMs = 0, writeIoMs = 0;
      if (!writeInodesParquet(filePath, inodeBatch, timestamp, writeParquetMs, writeIoMs, full)) {
        XLOGF(ERR, "Failed to save {} inodes to file: {}", inodeBatch.size(), filePath);
        return makeError(StatusCode::kIOError, fmt::format("failed to write parquet file: {}", fileName));
      }

      boost::system::error_code sizeErr{};
      auto fileSize = boost::filesystem::file_size(filePath, sizeErr);
      uint64_t fileBytes = sizeErr.failed() ? 0 : fileSize;

      XLOGF(WARN,
            "{} inodes saved to file: {} (scan {}ms, write {}ms, io {}ms)",
            inodeBatch.size(),
            filePath,
            batchScanMs,
            writeParquetMs,
            writeIoMs);
      fileRecords.lock()->push_back({fileName, fileBytes, inodeBatch.size(), batchScanMs, writeParquetMs, writeIoMs});
      numInodesSaved += inodeBatch.size();
      sumWriteParquetMs += writeParquetMs;
      sumWriteIoMs += writeIoMs;
      sumFileBytes += fileBytes;
      workerRecord.writeParquetMs += writeParquetMs;
      workerRecord.fileBytes += fileBytes;

      inodeBatch.clear();
      batchScanMs = 0;
      return Void{};
    };

    while (true) {
      auto shard = nextShard.fetch_add(1);
      if (shard >= meta::server::MetaScan::kNumShards) break;

      ShardDumpRecord shardRecord;
      shardRecord.shard = shard;
      shardRecord.worker = workerIdx;

      auto cursor = scan->inodeCursor(shard);
      while (true) {
        auto scanBegin = std::chrono::steady_clock::now();
        auto inodes = co_await cursor.next();
        auto scanElapsed = elapsedMs(scanBegin);
        shardRecord.scanMs += scanElapsed;
        batchScanMs += scanElapsed;
        CO_RETURN_ON_ERROR(inodes);
        if (inodes->empty()) break;

        if (maxInodesPerShard > 0 && inodes->size() > maxInodesPerShard - shardRecord.scanned) {
          inodes->resize(maxInodesPerShard - shardRecord.scanned);
        }
        shardRecord.scanned += inodes->size();
        totalScanned += inodes->size();

        size_t batchFiles = 0, batchDirectories = 0, batchSymlinks = 0, batchSpecials = 0;
        for (auto &inode : *inodes) {
          if (inode.isFile()) {
            batchFiles++;
          } else if (inode.isDirectory()) {
            batchDirectories++;
          } else if (inode.isSymlink()) {
            batchSymlinks++;
          } else if (inode.isSpecial()) {
            batchSpecials++;
          }
          if (inode.isFile() || dumpAllInodes) {
            shardRecord.saved++;
            inodeBatch.push_back(std::move(inode));
          }
        }
        scannedFiles += batchFiles;
        scannedDirectories += batchDirectories;
        scannedSymlinks += batchSymlinks;
        scannedSpecials += batchSpecials;

        if (inodeBatch.size() >= numInodesPerFile) {
          CO_RETURN_ON_ERROR(flush());
        }
        if (maxInodesPerShard > 0 && shardRecord.scanned >= maxInodesPerShard) {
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

    if (!inodeBatch.empty()) {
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
  status.numInodesPerFile = numInodesPerFile;
  status.threads = threads;
  status.allInodes = dumpAllInodes;
  status.maxInodesPerShard = maxInodesPerShard;
  status.mode = full ? std::string{"full"} : std::string{"compact"};
  status.totalScanned = totalScanned.load();
  status.scannedFiles = scannedFiles.load();
  status.scannedDirectories = scannedDirectories.load();
  status.scannedSymlinks = scannedSymlinks.load();
  status.scannedSpecials = scannedSpecials.load();
  status.totalSaved = numInodesSaved.load();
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

  auto statusFilePath = Path(inodeDir) / "dump-status.json";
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
        "In total {} inodes saved to directory: {} ({}ms), dump status saved to file: {}",
        numInodesSaved.load(),
        inodeDir,
        status.wallTimeMs,
        statusFilePath);
  co_return Void{};
}

CoTryTask<void> registerDumpInodesHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, dumpInodes);
}

}  // namespace hf3fs::client::cli
