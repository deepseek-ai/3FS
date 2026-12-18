#include "client/cli/admin/IOBench.h"

#include <algorithm>
#include <boost/iostreams/device/array.hpp>
#include <boost/iostreams/stream.hpp>
#include <fmt/ranges.h>
#include <folly/Random.h>
#include <folly/ScopeGuard.h>
#include <folly/executors/thread_factory/InitThreadFactory.h>
#include <folly/executors/thread_factory/NamedThreadFactory.h>
#include <folly/futures/Future.h>
#include <folly/logging/xlog.h>
#include <fstream>
#include <mutex>
#include <numa.h>
#include <numeric>
#include <optional>
#include <random>
#include <sstream>
#include <thread>
#include <unordered_map>

#include "AdminEnv.h"
#include "client/cli/admin/FileWrapper.h"
#include "client/cli/admin/Layout.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "client/storage/StorageClient.h"
#include "client/storage/TargetSelection.h"
#include "common/serde/Serde.h"
#include "common/utils/CPUExecutorGroup.h"
#include "common/utils/Duration.h"
#include "common/utils/MagicEnum.hpp"
#include "common/utils/Result.h"
#include "fbs/meta/Common.h"
#include "fbs/storage/Common.h"

namespace hf3fs::client::cli {
namespace {

auto getParser() {
  argparse::ArgumentParser parser("io-bench");
  parser.add_argument("path");
  parser.add_argument("--threads").default_value(uint32_t{16}).scan<'u', uint32_t>();
  parser.add_argument("--coroutines").scan<'u', uint32_t>();
  parser.add_argument("--bind_numa").nargs(argparse::nargs_pattern::any).scan<'i', int>();
  parser.add_argument("--seconds").default_value(uint32_t{60}).scan<'u', uint32_t>();
  parser.add_argument("--rw").default_value(std::string{"randread"});
  parser.add_argument("--bs");
  parser.add_argument("--iodepth");
  parser.add_argument("--target_selection_mode");
  parser.add_argument("--bypass_disk_io").default_value(false).implicit_value(true);
  parser.add_argument("--bypass_rdma_xmit").default_value(false).implicit_value(true);
  parser.add_argument("--checksum").default_value(false).implicit_value(true);
  parser.add_argument("--prefix").default_value(std::string{"bench"});
  parser.add_argument("--seed").scan<'u', uint64_t>();
  parser.add_argument("--file_count").scan<'u', uint32_t>();
  parser.add_argument("--file_selection")
      .help("randread file selection: global (default, independent uniform file per IO) or partitioned");
  parser.add_argument("--file_size");
  parser.add_argument("--offset_align");
  parser.add_argument("--print_interval").default_value(uint32_t{1}).scan<'u', uint32_t>();
  parser.add_argument("--executor_strategy").default_value(std::string{"SHARED_QUEUE"});
  return parser;
}

// Recursively open all regular files under fullDirPath. At the root, relativePath names the
// directory relative to parentId; subdirectories are listed by inode id. fileLimit == 0 means
// unlimited; openedCount tracks how many files have been opened so traversal can stop early
// once --file_count is satisfied. Symlinks are skipped.
CoTryTask<void> openFilesRecursively(AdminEnv &env,
                                     std::vector<FileWrapper> &files,
                                     meta::InodeId parentId,
                                     const std::optional<Path> &relativePath,
                                     const Path &fullDirPath,
                                     uint32_t fileLimit,
                                     uint32_t &openedCount) {
  std::string prev;
  while (true) {
    auto res = co_await env.metaClientGetter()->list(env.userInfo, parentId, relativePath, prev, 0, false);
    CO_RETURN_AND_LOG_ON_ERROR(res);
    const auto &lsp = res.value();
    for (const auto &entry : lsp.entries) {
      if (fileLimit > 0 && openedCount >= fileLimit) {
        co_return Void{};
      }
      if (entry.isDirectory()) {
        auto result = co_await openFilesRecursively(env,
                                                    files,
                                                    entry.id,
                                                    std::nullopt,
                                                    fullDirPath / entry.name,
                                                    fileLimit,
                                                    openedCount);
        CO_RETURN_AND_LOG_ON_ERROR(result);
      } else if (entry.isFile()) {
        auto openResult = co_await FileWrapper::openOrCreateFile(env, fullDirPath / entry.name);
        CO_RETURN_AND_LOG_ON_ERROR(openResult);
        XLOGF(DBG1, "opened file {} with length {}", fullDirPath / entry.name, openResult->length());
        if (openResult->length() == 0) continue;
        files.push_back(std::move(*openResult));
        ++openedCount;
      }
    }
    if (lsp.more) {
      prev = lsp.entries.at(lsp.entries.size() - 1).name;
    } else {
      break;
    }
  }
  co_return Void{};
}

CoTryTask<Dispatcher::OutputTable> handle(IEnv &ienv,
                                          const argparse::ArgumentParser &parser,
                                          const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  Dispatcher::OutputTable table;

  // 1. parse arguments.
  Path path = parser.get<std::string>("path");
  auto threads = parser.get<uint32_t>("--threads");
  auto coroutines = parser.present<uint32_t>("--coroutines").value_or(threads);
  auto bindNumaIds = parser.get<std::vector<int>>("--bind_numa");
  auto deadline = RelativeTime::now() + 1_s * parser.get<uint32_t>("--seconds");
  auto target_selection_mode_str = parser.present<std::string>("--target_selection_mode").value_or("Default");
  auto target_selection_mode = magic_enum::enum_cast<storage::client::TargetSelectionMode>(target_selection_mode_str);
  auto rw = parser.get<std::string>("--rw");
  if (rw != "read" && rw != "write" && rw != "randread" && rw != "randwrite") {
    co_return makeError(StatusCode::kInvalidArg, "--rw must be 'read', 'write', 'randread', or 'randwrite'");
  }
  bool isWrite = (rw == "write" || rw == "randwrite");
  bool isSeq = (rw == "read" || rw == "write");
  auto fileSelection =
      parser.present<std::string>("--file_selection").value_or(rw == "randread" ? "global" : "partitioned");
  if (fileSelection != "global" && fileSelection != "partitioned") {
    co_return makeError(StatusCode::kInvalidArg, "--file_selection must be 'global' or 'partitioned'");
  }
  if (parser.present<std::string>("--file_selection") && rw != "randread") {
    co_return makeError(StatusCode::kInvalidArg, "--file_selection is only supported with --rw randread");
  }
  bool globalFiles = fileSelection == "global";
  auto bypass_disk_io = parser.get<bool>("--bypass_disk_io");
  auto bypass_rdma_xmit = parser.get<bool>("--bypass_rdma_xmit");
  auto enable_checksum = parser.get<bool>("--checksum");
  auto prefix = parser.get<std::string>("--prefix");
  auto seed = parser.present<uint64_t>("--seed").value_or(folly::Random::rand64());
  std::optional<size_t> fileSize;
  if (auto p = parser.present<std::string>("--file_size")) {
    auto result = Size::from(*p);
    CO_RETURN_AND_LOG_ON_ERROR(result);
    fileSize = *result;
  }
  if (isWrite && !fileSize) {
    co_return makeError(StatusCode::kInvalidArg, "--file_size is required when --rw is 'write' or 'randwrite'");
  }
  // file_count: for write mode defaults to threads; for read mode 0 means use all discovered files.
  uint32_t fileCount = parser.present<uint32_t>("--file_count").value_or(isWrite ? coroutines : 0);
  if (isWrite && fileCount == 0) {
    co_return makeError(StatusCode::kInvalidArg, "--file_count must be >= 1 for write mode");
  }
  if (!target_selection_mode) {
    co_return makeError(StorageClientCode::kRoutingError, "target_selection_mode is invalid");
  }
  size_t blockSize = 4_KB;
  if (auto p = parser.present<std::string>("--bs")) {
    auto result = Size::from(*p);
    CO_RETURN_AND_LOG_ON_ERROR(result);
    blockSize = *result;
  }
  size_t offsetAlign = blockSize;
  if (auto p = parser.present<std::string>("--offset_align")) {
    auto result = Size::from(*p);
    CO_RETURN_AND_LOG_ON_ERROR(result);
    offsetAlign = *result;
  }
  size_t iodepth = 1024;
  if (auto p = parser.present<std::string>("--iodepth")) {
    auto result = Size::from(*p);
    CO_RETURN_AND_LOG_ON_ERROR(result);
    iodepth = *result;
  }
  auto printInterval = parser.get<uint32_t>("--print_interval");
  auto execStrategyStr = parser.get<std::string>("--executor_strategy");
  auto execStrategy = magic_enum::enum_cast<CPUExecutorGroup::ExecutorStrategy>(execStrategyStr);
  if (!execStrategy) {
    co_return makeError(StatusCode::kInvalidArg,
                        fmt::format("invalid --executor_strategy: {}. Valid: {}",
                                    execStrategyStr,
                                    fmt::join(magic_enum::enum_names<CPUExecutorGroup::ExecutorStrategy>(), ", ")));
  }

  if (threads == 0 || coroutines == 0 || blockSize == 0 || offsetAlign == 0 || iodepth == 0 || printInterval == 0) {
    co_return makeError(StatusCode::kInvalidArg,
                        "threads, coroutines, bs, offset_align, iodepth and print_interval must be nonzero");
  }

  // 2. open files.
  std::vector<FileWrapper> files;
  if (isWrite) {
    // Write mode: create fileCount files and truncate each to the requested size.
    for (auto i = 0u; i < fileCount; ++i) {
      auto filename = fmt::format("{}_{:03d}", prefix, i);
      auto openResult = co_await FileWrapper::openOrCreateFile(env, path / filename, true);
      CO_RETURN_AND_LOG_ON_ERROR(openResult);
      auto truncResult = co_await openResult->truncate(*fileSize);
      CO_RETURN_AND_LOG_ON_ERROR(truncResult);
      // Re-open to get updated inode with correct length after truncate.
      auto reopenResult = co_await FileWrapper::openOrCreateFile(env, path / filename, false);
      CO_RETURN_AND_LOG_ON_ERROR(reopenResult);
      XLOGF(DBG1, "opened file {} with length {}", filename, reopenResult->length());
      files.push_back(std::move(*reopenResult));
    }
  } else {
    // Read mode: recursively discover and open all regular files under the path.
    uint32_t openedCount = 0;
    auto result = co_await openFilesRecursively(env,
                                                files,
                                                env.currentDirId,
                                                std::optional<Path>(path),
                                                path,
                                                fileCount,
                                                openedCount);
    CO_RETURN_AND_LOG_ON_ERROR(result);
    fileCount = files.size();
  }

  if (files.empty()) {
    co_return makeError(StatusCode::kInvalidArg, "no files available for benchmark");
  }
  if (!globalFiles && fileCount < coroutines) {
    co_return makeError(StatusCode::kInvalidArg,
                        fmt::format("file_count ({}) must be >= coroutines ({})", fileCount, coroutines));
  }
  XLOGF(INFO, "opened {} files for {} benchmark, file_selection={}, seed={}", fileCount, rw, fileSelection, seed);

  // 3. read/write benchmark.
  auto storageClient = env.storageClientGetter();
  std::atomic<size_t> totalBytes{};
  std::atomic<size_t> totalIOs{};
  // Per-worker latency sample buffers to avoid lock contention on the hot path.
  struct alignas(64) LatencyBuffer {
    std::mutex mu;
    std::vector<size_t> samples;
  };
  std::vector<LatencyBuffer> latencyBuffers(coroutines);
  co_await env.mgmtdClientGetter()->refreshRoutingInfo(true);

  const size_t rdmaBufSize = 64_MB;
  XLOGF_IF(FATAL,
           rdmaBufSize < blockSize,
           "RDMA buffer size {} must be at least as large as block size {}",
           rdmaBufSize,
           blockSize);
  size_t iosPerBuf = rdmaBufSize / blockSize;
  if (iosPerBuf == 0) iosPerBuf = 1;
  size_t bufsPerWorker = (iodepth + iosPerBuf - 1) / iosPerBuf;
  size_t totalBufs = coroutines * bufsPerWorker;
  auto rdmabufPool = net::RDMABufPool::create(rdmaBufSize, totalBufs);
  XLOGF(INFO, "allocated {} RDMA buffers of size {}", totalBufs, rdmaBufSize);

  // Validate NUMA node IDs using libnuma.
  bool bindNuma = !bindNumaIds.empty();
  if (bindNuma) {
    if (numa_available() < 0) {
      co_return makeError(StatusCode::kInvalidArg, "NUMA is not available on this system");
    }
    int numNumaNodes = numa_num_configured_nodes();
    for (auto id : bindNumaIds) {
      if (id < 0 || id >= numNumaNodes) {
        co_return makeError(StatusCode::kInvalidArg,
                            fmt::format("invalid NUMA node id: {} (system has {} nodes)", id, numNumaNodes));
      }
    }
    XLOGF(INFO, "bind threads to NUMA nodes: [{}]", fmt::join(bindNumaIds, ", "));
  }

  // Create one CPUExecutorGroup per NUMA node (or one shared group when no NUMA binding).
  // Each group manages internal CPUThreadPoolExecutors according to the chosen strategy.
  std::vector<std::unique_ptr<CPUExecutorGroup>> numaExecutorGroups;
  // Map from NUMA node id -> index in numaExecutorGroups.
  std::unordered_map<int, size_t> numaToExecutorIdx;

  if (bindNuma) {
    // Collect unique NUMA nodes and count threads per node (round-robin assignment).
    std::vector<int> uniqueNodes;
    for (auto id : bindNumaIds) {
      if (numaToExecutorIdx.find(id) == numaToExecutorIdx.end()) {
        numaToExecutorIdx[id] = uniqueNodes.size();
        uniqueNodes.push_back(id);
      }
    }

    // Count how many threads each NUMA node will get.
    std::vector<uint32_t> threadsPerNode(uniqueNodes.size(), 0);
    for (auto i = 0u; i < threads; ++i) {
      auto numaIdx = bindNumaIds[i % bindNumaIds.size()];
      threadsPerNode[numaToExecutorIdx[numaIdx]]++;
    }

    // Create one CPUExecutorGroup per unique NUMA node with an InitThreadFactory that binds CPU and memory.
    for (size_t ni = 0; ni < uniqueNodes.size(); ++ni) {
      auto numaId = uniqueNodes[ni];
      auto threadCount = threadsPerNode[ni];
      auto baseFactory = std::make_shared<folly::NamedThreadFactory>(fmt::format("IOBench-N{}", numaId));
      auto initFactory = std::make_shared<folly::InitThreadFactory>(std::move(baseFactory), [numaId]() {
        if (numa_run_on_node(numaId) != 0) {
          XLOGF(WARN, "failed to set CPU affinity to NUMA node {}: {}", numaId, strerror(errno));
        }
        struct bitmask *nodemask = numa_allocate_nodemask();
        numa_bitmask_setbit(nodemask, numaId);
        numa_set_membind(nodemask);
        numa_free_nodemask(nodemask);
        XLOGF(DBG1, "created thread bound to NUMA node {}\n", numaId);
      });
      numaExecutorGroups.push_back(std::make_unique<CPUExecutorGroup>(threadCount,
                                                                      fmt::format("IOBench-N{}", numaId),
                                                                      *execStrategy,
                                                                      std::move(initFactory)));
      XLOGF(INFO,
            "created CPUExecutorGroup for NUMA node {} with {} threads, strategy={}",
            numaId,
            threadCount,
            execStrategyStr);
    }
  } else {
    // No NUMA binding: single CPUExecutorGroup with all threads.
    auto threadFactory = std::make_shared<folly::NamedThreadFactory>("IOBench");
    numaExecutorGroups.push_back(
        std::make_unique<CPUExecutorGroup>(threads, "IOBench", *execStrategy, std::move(threadFactory)));
    XLOGF(INFO, "created single CPUExecutorGroup with {} threads, strategy={}", threads, execStrategyStr);
  }

  // Each coroutine runs its own IO loop, scheduled on the per-NUMA group's executor.
  std::vector<folly::SemiFuture<folly::Unit>> workerFutures;
  std::vector<std::optional<Status>> workerErrors(coroutines);
  workerFutures.reserve(coroutines);

  for (auto i = 0u; i < coroutines; ++i) {
    // Compute this coroutine's assigned file range: [myFileStart, myFileStart + myFileCount).
    auto baseCount = fileCount / coroutines;
    auto extraFiles = fileCount % coroutines;
    size_t myFileStart = globalFiles ? 0 : i * baseCount + std::min(i, extraFiles);
    size_t myFileCount = globalFiles ? fileCount : baseCount + (i < extraFiles ? 1 : 0);

    // Pick an executor from this coroutine's NUMA node group (round-robin across specified nodes).
    folly::CPUThreadPoolExecutor *executor;
    if (bindNuma) {
      auto numaIdx = bindNumaIds[i % bindNumaIds.size()];
      executor = &numaExecutorGroups[numaToExecutorIdx[numaIdx]]->pickNext();
    } else {
      executor = &numaExecutorGroups[0]->pickNext();
    }

    workerFutures.push_back(
        folly::coro::co_invoke([&, i, myFileStart, myFileCount]() -> folly::coro::Task<void> {
          auto result = co_await folly::coro::co_invoke([&, i, myFileStart, myFileCount]() -> CoTryTask<Void> {
            storage::client::ReadOptions readOptions;
            readOptions.set_enableChecksum(enable_checksum);
            readOptions.targetSelection().set_mode(*target_selection_mode);
            readOptions.debug().set_bypass_disk_io(bypass_disk_io);
            readOptions.debug().set_bypass_rdma_xmit(bypass_rdma_xmit);

            storage::client::WriteOptions writeOptions;
            writeOptions.set_enableChecksum(enable_checksum);
            writeOptions.targetSelection().set_mode(*target_selection_mode);
            writeOptions.debug().set_bypass_disk_io(bypass_disk_io);
            writeOptions.debug().set_bypass_rdma_xmit(bypass_rdma_xmit);

            std::vector<storage::client::ReadIO> readIOs;
            std::vector<storage::client::WriteIO> writeIOs;
            readIOs.reserve(iodepth);
            writeIOs.reserve(iodepth);

            // Per-file sequential offset tracking (one per assigned file).
            std::vector<size_t> seqOffsets(isSeq ? myFileCount : 0, 0);
            // Track which files have finished for sequential write mode.
            std::vector<bool> fileDone(isWrite && isSeq ? myFileCount : 0, false);

            // Pre-allocate RDMA buffers at the beginning and reuse them during benchmark.
            std::vector<net::RDMABuf> rdmaBufs;
            std::vector<storage::client::IOBuffer> ioBufs;
            rdmaBufs.reserve(bufsPerWorker);
            ioBufs.reserve(bufsPerWorker);

            for (size_t b = 0; b < bufsPerWorker; ++b) {
              auto buf = co_await rdmabufPool->allocate();
              if (UNLIKELY(!buf)) {
                XLOGF(FATAL, "allocate buffer failed");
              }
              rdmaBufs.push_back(buf);
              ioBufs.emplace_back(buf);
            }

            // Fill write buffers with random content once.
            if (isWrite) {
              for (auto &buf : rdmaBufs) {
                // Fill with a deterministic pattern based on seed.
                std::mt19937_64 rng(seed + i);
                auto *data = reinterpret_cast<uint64_t *>(buf.ptr());
                // Fill first 4KB with RNG, then replicate across the buffer.
                constexpr size_t kSeedBlockSize = 4096;
                size_t seedWords = kSeedBlockSize / sizeof(uint64_t);
                for (size_t w = 0; w < seedWords; ++w) {
                  data[w] = rng();
                }
                // Tile the seed block across the rest of the buffer.
                auto *dst = reinterpret_cast<char *>(buf.ptr());
                for (size_t off = kSeedBlockSize; off < buf.size(); off += kSeedBlockSize) {
                  auto len = std::min(kSeedBlockSize, buf.size() - off);
                  memcpy(dst + off, dst, len);
                }
              }
            }

            // Rotation index for round-robin file selection when iodepth < myFileCount.
            size_t fileRotation = 0;
            std::mt19937_64 readRng(seed + i);
            std::uniform_int_distribution<size_t> fileDistribution(0, myFileCount - 1);

            XLOGF(INFO,
                  "coroutine #{} started with files [{}, {}), align {}, bs {}, iodepth {}, rw {}, rdmabufs {}/{}",
                  i,
                  myFileStart,
                  myFileStart + myFileCount,
                  offsetAlign,
                  blockSize,
                  iodepth,
                  rw,
                  bufsPerWorker,
                  totalBufs);

            while (RelativeTime::now() <= deadline) {
              readIOs.clear();
              writeIOs.clear();

              // Reset buffer cursor to reuse pre-allocated buffers.
              size_t currBufIdx = 0;
              net::RDMABuf currBuf = rdmaBufs[0];

              auto routingInfo = env.mgmtdClientGetter()->getRoutingInfo()->raw();
              if (UNLIKELY(routingInfo == nullptr)) {
                co_return makeError(StorageClientCode::kRoutingError, "routing info is null");
              }

              // Determine how many files to use this batch (cap at iodepth when iodepth < myFileCount).
              // Global random reads choose a fresh file for every IO, including depth > file count.
              size_t filesToUse = globalFiles ? iodepth : std::min(iodepth, myFileCount);
              // Distribute iodepth IOs evenly across the files used this batch.
              size_t iosPerFile = iodepth / filesToUse;
              size_t extraIOs = iodepth % filesToUse;

              bool allFilesDone = true;

              for (size_t k = 0; k < filesToUse; ++k) {
                size_t localIdx = globalFiles ? fileDistribution(readRng) : (fileRotation + k) % myFileCount;
                size_t globalIdx = myFileStart + localIdx;
                auto &file = files[globalIdx];

                // Skip files that are done (sequential write) or empty.
                if (UNLIKELY(file.length() == 0 || (isWrite && isSeq && fileDone[localIdx]))) {
                  continue;
                }

                size_t numIOs = iosPerFile + (k < extraIOs ? 1 : 0);
                auto chunkSize = file.file().layout.chunkSize;

                for (size_t j = 0; j < numIOs; ++j) {
                  size_t offset;

                  if (isSeq) {
                    offset = seqOffsets[localIdx];
                    seqOffsets[localIdx] += offsetAlign;
                    if (seqOffsets[localIdx] >= file.length()) {
                      if (isWrite) {
                        fileDone[localIdx] = true;
                      } else {
                        // Wrap around for sequential read.
                        seqOffsets[localIdx] = 0;
                      }
                    }
                  } else if (!isWrite) {
                    std::uniform_int_distribution<size_t> offsets(0, (file.length() - 1) / offsetAlign);
                    offset = offsets(readRng) * offsetAlign;
                  } else {
                    offset = folly::Random::rand32((file.length() + offsetAlign - 1) / offsetAlign) * offsetAlign;
                  }

                  auto chainResult = file.file().getChainId(file.inode(), offset, *routingInfo);
                  CO_RETURN_AND_LOG_ON_ERROR(chainResult);
                  auto chunk = file.file().getChunkId(file.inode().id, offset).then([](auto chunk) {
                    return storage::ChunkId(chunk);
                  });
                  CO_RETURN_AND_LOG_ON_ERROR(chunk);

                  auto offsetInChunk = offset % chunkSize;
                  auto ioLen = std::min({file.file().length - offset, blockSize, chunkSize - offsetInChunk});
                  XLOGF_IF(FATAL,
                           ioLen == 0,
                           "calculated ioLen is 0, file length {}, offset {}, blockSize {}",
                           file.file().length,
                           offset,
                           blockSize);

                  if (currBuf.size() < ioLen) {
                    ++currBufIdx;
                    XLOGF_IF(FATAL,
                             currBufIdx >= rdmaBufs.size(),
                             "Not enough RDMA buffers allocated for the requested iodepth");
                    currBuf = rdmaBufs.at(currBufIdx);
                  }

                  XLOGF_IF(FATAL,
                           currBuf.ptr() == nullptr || currBuf.size() < ioLen,
                           "Current RDMA buffer is null or its size {} is smaller than ioLen {}",
                           currBuf.size(),
                           ioLen);

                  XLOGF(DBG5,
                        "coroutine {} file {}, current buffer: #{} {} {}, offset: {}, ioLen: {}, chunkSize: {}",
                        i,
                        globalIdx,
                        currBufIdx,
                        fmt::ptr(currBuf.ptr()),
                        currBuf.size(),
                        offset % chunkSize,
                        ioLen,
                        chunkSize);

                  if (isWrite) {
                    writeIOs.push_back(storageClient->createWriteIO(*chainResult,
                                                                    *chunk,
                                                                    offset % chunkSize,
                                                                    ioLen,
                                                                    chunkSize,
                                                                    currBuf.ptr(),
                                                                    &ioBufs[currBufIdx]));
                  } else {
                    readIOs.push_back(storageClient->createReadIO(*chainResult,
                                                                  *chunk,
                                                                  offset % chunkSize,
                                                                  ioLen,
                                                                  currBuf.ptr(),
                                                                  &ioBufs[currBufIdx]));
                  }

                  currBuf.advance(ioLen);

                  // For sequential write, stop generating IOs for this file once it's done.
                  if (isWrite && isSeq && fileDone[localIdx]) {
                    break;
                  }
                }
              }

              // Advance rotation for next batch iteration.
              fileRotation = (fileRotation + filesToUse) % myFileCount;

              // For sequential write: check if all assigned files are done.
              if (isWrite && isSeq) {
                allFilesDone = true;
                for (size_t f = 0; f < myFileCount; ++f) {
                  if (!fileDone[f]) {
                    allFilesDone = false;
                    break;
                  }
                }
              }

              XLOGF(DBG3, "Submitting batch IOs: {} read IOs, {} write IOs", readIOs.size(), writeIOs.size());

              if (readIOs.empty() && writeIOs.empty()) {
                if (isWrite && isSeq && allFilesDone) {
                  break;
                }
                continue;
              }

              auto batchStart = RelativeTime::now();
              if (isWrite) {
                auto writeResult = co_await storageClient->batchWrite(writeIOs, env.userInfo, writeOptions);
                CO_RETURN_AND_LOG_ON_ERROR(writeResult);
              } else {
                auto readResult = co_await storageClient->batchRead(readIOs, env.userInfo, readOptions);
                CO_RETURN_AND_LOG_ON_ERROR(readResult);
              }
              auto batchLatencyUs = static_cast<size_t>(
                  std::chrono::duration_cast<std::chrono::microseconds>(RelativeTime::now() - batchStart).count());
              {
                auto &buf = latencyBuffers[i];
                std::lock_guard<std::mutex> lock(buf.mu);
                buf.samples.push_back(batchLatencyUs);
              }

              size_t succBytes = 0;
              size_t succIOs = 0;

              for (auto &io : readIOs) {
                if (LIKELY(bool(io.result.lengthInfo))) {
                  succBytes += *io.result.lengthInfo;
                  ++succIOs;
                } else {
                  co_return makeError(io.result.lengthInfo.error());
                }
              }

              for (auto &io : writeIOs) {
                if (LIKELY(bool(io.result.lengthInfo))) {
                  succBytes += *io.result.lengthInfo;
                  ++succIOs;
                } else {
                  co_return makeError(io.result.lengthInfo.error());
                }
              }

              totalBytes += succBytes;
              totalIOs += succIOs;

              if (isWrite && isSeq && allFilesDone) {
                break;
              }
            }

            co_return Void{};
          });

          if (result.hasError()) {
            workerErrors[i] = result.error();
          }
        })
            .scheduleOn(executor)
            .start());
  }

  // Helper to format microseconds as "X.YYY ms".
  auto fmtUs = [](size_t us) { return fmt::format("{}.{:03d}", us / 1000, us % 1000); };

  // Helper to get the value at a given percentile from a sorted vector.
  auto percentile = [](const std::vector<size_t> &sorted, double p) -> size_t {
    if (sorted.empty()) return 0;
    auto idx = static_cast<size_t>(p / 100.0 * (sorted.size() - 1));
    return sorted[idx];
  };

  std::atomic<bool> stop = false;
  std::jthread t([&] {
    std::vector<size_t> samples;
    while (!stop) {
      std::this_thread::sleep_for(1_s * printInterval);
      auto bytes = totalBytes.exchange(0);
      auto ios = totalIOs.exchange(0);
      for (auto &buf : latencyBuffers) {
        std::lock_guard<std::mutex> lock(buf.mu);
        samples.insert(samples.end(), buf.samples.begin(), buf.samples.end());
        buf.samples.clear();
      }
      std::sort(samples.begin(), samples.end());
      auto avg = samples.empty() ? 0 : (std::accumulate(samples.begin(), samples.end(), size_t{0}) / samples.size());
      auto bytesPerSec = printInterval > 0 ? bytes / printInterval : bytes;
      auto iopsPerSec = printInterval > 0 ? ios / printInterval : ios;
      auto batchesPerSec = printInterval > 0 ? samples.size() / printInterval : samples.size();
      auto avgBatchSize = batchesPerSec > 0 ? iopsPerSec / batchesPerSec : 0;
      auto avgIoSize = iopsPerSec > 0 ? bytesPerSec / iopsPerSec : 0;
      fmt::print(stdout,
                 "{}/s, {} io/s, {} batches/s, batch size {}, io size {}, latency (ms) avg {} p50 {} p90 {} p95 {} p99 "
                 "{} max {}\n",
                 Size::around(bytesPerSec),
                 iopsPerSec,
                 batchesPerSec,
                 avgBatchSize,
                 Size::around(avgIoSize),
                 fmtUs(avg),
                 fmtUs(percentile(samples, 50)),
                 fmtUs(percentile(samples, 90)),
                 fmtUs(percentile(samples, 95)),
                 fmtUs(percentile(samples, 99)),
                 fmtUs(samples.empty() ? 0 : samples.back()));
      fflush(stdout);
      samples.clear();
    }
  });

  for (auto &f : workerFutures) {
    std::move(f).get();
  }
  stop = true;

  for (size_t i = 0; i < workerErrors.size(); ++i) {
    if (workerErrors[i].has_value()) {
      XLOGF(ERR, "coroutine #{} failed: {}", i, *workerErrors[i]);
      co_return makeError(std::move(*workerErrors[i]));
    }
  }

  co_return table;
}

}  // namespace

CoTryTask<void> registerIOBenchHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handle);
}

}  // namespace hf3fs::client::cli
