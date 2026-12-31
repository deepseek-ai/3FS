#include "client/cli/admin/KvCacheBench.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <folly/Random.h>
#include <folly/ScopeGuard.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/executors/thread_factory/InitThreadFactory.h>
#include <folly/executors/thread_factory/NamedThreadFactory.h>
#include <folly/futures/Future.h>
#include <folly/logging/xlog.h>
#include <limits>
#include <mutex>
#include <numa.h>
#include <numeric>
#include <random>
#include <thread>
#include <unordered_map>
#include <vector>

#include "AdminEnv.h"
#include "KvCacheAdminUtils.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "client/kvcache/KvCacheClient.h"
#include "client/kvcache/prefix/KvCachePrefixCheck.h"
#include "common/net/ib/RDMABuf.h"
#include "common/utils/Duration.h"
#include "common/utils/Result.h"
#include "common/utils/Size.h"
#include "fmt/core.h"

namespace hf3fs::client::cli {
namespace {

// ---------------------------------------------------------------------------
// Per-worker latency sample buffer to avoid lock contention on the hot path.
// Same pattern as IOBench.
// ---------------------------------------------------------------------------

struct alignas(64) LatencyBuffer {
  std::mutex mu;
  std::vector<size_t> samples;
};

// ---------------------------------------------------------------------------
// Shared context passed to every worker coroutine.
// ---------------------------------------------------------------------------

struct BenchContext {
  kvcache::KvCacheClient &client;
  const std::string &table;
  const std::string &prefix;
  const std::string &rw;
  size_t blobSize;
  size_t bufSizePerBlob;
  uint32_t batchSize;
  uint32_t numTrees;
  uint32_t treeDepth;
  bool verify;
  bool ignoreErrors;
  bool timedMode;
  bool skipUpdateAccessTs;
  bool metaOnly;
  std::optional<RelativeTime> deadline;
  std::optional<uint64_t> timeout;

  std::atomic<size_t> &totalBytes;
  std::atomic<size_t> &totalOps;
  std::atomic<size_t> &totalErrors;
  std::atomic<size_t> &totalExists;
  std::atomic<size_t> &totalOverwrites;
  std::atomic<size_t> &totalRemoved;
  std::atomic<size_t> &totalNotFound;
  kvcache::KvCachePrefixCheck *prefixChecker = nullptr;
  std::atomic<size_t> estimatedPrefixBlocks{};
};

// Check a per-blob Result. kBlobAlreadyExists is treated as success.
// Other errors: log, bump totalErrors, and return error if !ignoreErrors.
template <typename T>
CoTryTask<bool> checkResult(BenchContext &ctx, const Result<T> &r) {
  if (r.hasError()) {
    if (r.error().code() == StorageClientCode::kBlobAlreadyExists) {
      ctx.totalExists.fetch_add(1);
      co_return true;
    }
    XLOGF(WARN, "bench op error: {}", r.error());
    ctx.totalErrors.fetch_add(1);
    if (!ctx.ignoreErrors) {
      co_return makeError(r.error());
    }
    co_return false;
  }
  co_return true;
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

// Fill buffer with random data once, matching io-bench pattern.
// Generates 4KB of random data and tiles it across the entire buffer.
void fillRandomData(uint8_t *ptr, size_t len, uint64_t seed) {
  std::mt19937_64 rng(seed);
  auto *data = reinterpret_cast<uint64_t *>(ptr);
  constexpr size_t kSeedBlockSize = 4096;
  size_t seedWords = std::min(kSeedBlockSize, len) / sizeof(uint64_t);
  for (size_t w = 0; w < seedWords; ++w) {
    data[w] = rng();
  }
  for (size_t off = kSeedBlockSize; off < len; off += kSeedBlockSize) {
    auto n = std::min(kSeedBlockSize, len - off);
    memcpy(ptr + off, ptr, n);
  }
}

kvcache::KvBlobKey makeKey(const std::string &prefix, uint32_t keyIdx, uint32_t treeDepth) {
  // Single-chain tree: each tree has treeDepth nodes (depth 0..treeDepth-1).
  // Total keys = numTrees * treeDepth, keyIdx is a global index.
  auto treeIdx = keyIdx / treeDepth;
  auto depth = keyIdx % treeDepth;

  auto rootKey = fmt::format("{}-t{}-tree{:06d}", prefix, treeDepth, treeIdx);

  kvcache::KvBlobKey key;
  if (depth == 0) {
    key.key = rootKey;
  } else {
    key.key = fmt::format("{}-d{}", rootKey, depth);
  }
  key.root = rootKey;
  key.depth = depth;
  return key;
}

CoTryTask<Void> writeBatch(BenchContext &ctx,
                           net::RDMABuf &rdmaBuf,
                           uint32_t myKeyStart,
                           uint32_t myKeyCount,
                           uint32_t &keysProcessed,
                           uint32_t curBatch) {
  std::vector<kvcache::KvBlobUpdate> blobs;
  blobs.reserve(curBatch);

  for (uint32_t b = 0; b < curBatch; ++b) {
    uint32_t keyIdx = myKeyStart + (keysProcessed % myKeyCount);
    keysProcessed++;

    auto dataOffset = b * ctx.bufSizePerBlob;
    auto blobBuf = rdmaBuf.subrange(dataOffset, ctx.bufSizePerBlob);

    blobs.emplace_back(makeKey(ctx.prefix, keyIdx, ctx.treeDepth), blobBuf, ctx.blobSize);
  }

  auto results = co_await ctx.client.write(ctx.table, blobs, ctx.timeout);
  for (auto &r : results) {
    CO_RETURN_ON_ERROR(co_await checkResult(ctx, r));
    if (r.hasValue() && r->overwrittenMeta.has_value()) {
      ctx.totalOverwrites.fetch_add(1);
    }
  }

  co_return Void{};
}

CoTryTask<Void> verifyBatch(BenchContext &ctx,
                            net::RDMABuf &rdmaBuf,
                            uint32_t myKeyStart,
                            uint32_t myKeyCount,
                            uint32_t keysProcessed,
                            uint32_t curBatch) {
  std::vector<kvcache::KvBlobReadReq> reqs;
  reqs.reserve(curBatch);

  auto base = keysProcessed - curBatch;
  for (uint32_t b = 0; b < curBatch; ++b) {
    uint32_t keyIdx = myKeyStart + ((base + b) % myKeyCount);
    auto dataOffset = b * ctx.bufSizePerBlob;
    reqs.emplace_back(makeKey(ctx.prefix, keyIdx, ctx.treeDepth), rdmaBuf.subrange(dataOffset, ctx.bufSizePerBlob));
  }

  auto results = co_await ctx.client.read(ctx.table, reqs, false, ctx.timeout, ctx.skipUpdateAccessTs);
  for (size_t i = 0; i < results.size(); ++i) {
    auto ok = co_await checkResult(ctx, results[i]);
    CO_RETURN_ON_ERROR(ok);
    if (!*ok) continue;
    if (!results[i]->has_value()) {
      co_return makeError(StatusCode::kInvalidArg, fmt::format("verify failed: blob {} not found", reqs[i].key.key));
    }
    auto dataLen = results[i]->value().dataLength;
    if (dataLen != ctx.blobSize) {
      co_return makeError(
          StatusCode::kInvalidArg,
          fmt::format("verify failed: blob {} length mismatch {} vs {}", reqs[i].key.key, dataLen, ctx.blobSize));
    }
    // Verify data content: compare read-back data against pre-filled second half.
    auto *expected = reqs[i].buffer.ptr() + dataLen;
    if (memcmp(reqs[i].buffer.ptr(), expected, dataLen) != 0) {
      co_return makeError(StatusCode::kInvalidArg,
                          fmt::format("verify failed: blob {} data mismatch", reqs[i].key.key));
    }
  }
  co_return Void{};
}

CoTryTask<Void> removeBatch(BenchContext &ctx,
                            uint32_t myKeyStart,
                            uint32_t myKeyCount,
                            uint32_t &keysProcessed,
                            uint32_t curBatch) {
  std::vector<kvcache::KvBlobKey> keys;
  keys.reserve(curBatch);

  for (uint32_t b = 0; b < curBatch; ++b) {
    uint32_t keyIdx = myKeyStart + (keysProcessed % myKeyCount);
    keysProcessed++;
    keys.emplace_back(makeKey(ctx.prefix, keyIdx, ctx.treeDepth));
  }

  auto results = co_await ctx.client.remove(ctx.table, keys, ctx.timeout);
  for (auto &r : results) {
    CO_RETURN_ON_ERROR(co_await checkResult(ctx, r));
    if (r.hasValue() && r->removedMeta.has_value()) {
      ctx.totalRemoved.fetch_add(1);
    }
  }

  co_return Void{};
}

struct ReadBatchResult {
  size_t bytes = 0;
  size_t ops = 0;
};

CoTryTask<ReadBatchResult> readBatch(BenchContext &ctx,
                                     net::RDMABuf &rdmaBuf,
                                     uint32_t myKeyStart,
                                     uint32_t myKeyCount,
                                     uint32_t &keysProcessed,
                                     uint32_t curBatch,
                                     bool isRand) {
  if (ctx.prefixChecker && (isRand || curBatch != ctx.treeDepth || myKeyStart % ctx.treeDepth || myKeyCount == 0 ||
                            myKeyCount % ctx.treeDepth || keysProcessed % ctx.treeDepth)) {
    co_return makeError(StatusCode::kInvalidArg, "--prefix_check requires one complete root-to-leaf path per batch");
  }
  std::vector<kvcache::KvBlobReadReq> reqs;
  reqs.reserve(curBatch);

  if (isRand) {
    // Random read: pick a random tree, read all its nodes before moving on.
    // Only select multiple trees when treeDepth < curBatch.
    uint32_t b = 0;
    while (b < curBatch) {
      auto treeIdx = folly::Random::rand32() % ctx.numTrees;
      auto treeBaseIdx = treeIdx * ctx.treeDepth;
      auto nodesFromTree = std::min(static_cast<uint32_t>(ctx.treeDepth), curBatch - b);
      // When tree has more nodes than needed, pick a random starting depth.
      uint32_t startDepth = 0;
      if (ctx.treeDepth > nodesFromTree) {
        startDepth = folly::Random::rand32() % (ctx.treeDepth - nodesFromTree + 1);
      }
      for (uint32_t n = 0; n < nodesFromTree; ++n) {
        auto key = makeKey(ctx.prefix, treeBaseIdx + startDepth + n, ctx.treeDepth);
        if (ctx.metaOnly) {
          reqs.emplace_back(std::move(key), net::RDMABuf{});
        } else {
          auto dataOffset = b * ctx.bufSizePerBlob;
          reqs.emplace_back(std::move(key), rdmaBuf.subrange(dataOffset, ctx.bufSizePerBlob));
        }
        b++;
      }
    }
    keysProcessed += curBatch;
  } else {
    for (uint32_t b = 0; b < curBatch; ++b) {
      uint32_t keyIdx = myKeyStart + (keysProcessed % myKeyCount);
      keysProcessed++;

      auto key = makeKey(ctx.prefix, keyIdx, ctx.treeDepth);
      if (ctx.metaOnly) {
        reqs.emplace_back(std::move(key), net::RDMABuf{});
      } else {
        auto dataOffset = b * ctx.bufSizePerBlob;
        reqs.emplace_back(std::move(key), rdmaBuf.subrange(dataOffset, ctx.bufSizePerBlob));
      }
    }
  }

  if (ctx.prefixChecker) {
    // Wrap only at a tree boundary, even if a long timed run exceeds UINT32_MAX keys.
    if (ctx.timedMode && keysProcessed == myKeyCount) keysProcessed = 0;
    auto estimate = co_await ctx.prefixChecker->check(reqs, ctx.timeout);
    if (!estimate) {
      ctx.totalErrors.fetch_add(1);
      if (!ctx.ignoreErrors) co_return makeError(estimate.error());
      XLOGF(WARN, "prefix check error: {}", estimate.error());
      co_return ReadBatchResult{};
    }
    // A short prefix says nothing about the presence of individual later keys.
    ctx.estimatedPrefixBlocks.fetch_add(*estimate);
    co_return ReadBatchResult{.ops = 1};
  }

  auto results = co_await ctx.client.read(ctx.table, reqs, ctx.metaOnly, ctx.timeout, ctx.skipUpdateAccessTs);
  ReadBatchResult out;
  for (size_t i = 0; i < results.size(); ++i) {
    auto ok = co_await checkResult(ctx, results[i]);
    CO_RETURN_ON_ERROR(ok);
    if (!*ok) continue;
    if (results[i]->has_value()) {
      auto &rsp = results[i]->value();
      auto dataLen = rsp.dataLength;
      out.bytes += dataLen;
      out.ops++;
      if (ctx.verify && !ctx.metaOnly) {
        if (dataLen != ctx.blobSize) {
          co_return makeError(
              StatusCode::kInvalidArg,
              fmt::format("verify failed: blob {} length mismatch {} vs {}", reqs[i].key.key, dataLen, ctx.blobSize));
        }
        auto *ptr = reqs[i].buffer.ptr();
        if (memcmp(ptr, ptr + dataLen, dataLen) != 0) {
          co_return makeError(StatusCode::kInvalidArg,
                              fmt::format("verify failed: blob {} data mismatch", reqs[i].key.key));
        }
      }
    } else {
      ctx.totalNotFound.fetch_add(1);
    }
  }
  co_return out;
}

// ---------------------------------------------------------------------------
// Parser & handler
// ---------------------------------------------------------------------------

auto getParser() {
  argparse::ArgumentParser parser("kvcache-bench");
  parser.add_argument("--table");
  parser.add_argument("--prefix").default_value(std::string{"bench"});
  parser.add_argument("--trees")
      .help("number of trees (each tree is a single chain of tree_depth nodes)")
      .default_value(uint32_t{1000})
      .scan<'u', uint32_t>();
  parser.add_argument("--tree_depth")
      .help("depth of each tree (number of nodes per chain, 1 = root only)")
      .default_value(uint32_t{1})
      .scan<'u', uint32_t>();
  parser.add_argument("--rw").default_value(std::string{"write"});
  parser.add_argument("--bs").default_value(std::string{"4KB"});
  parser.add_argument("--batch").default_value(uint32_t{32}).scan<'u', uint32_t>();
  parser.add_argument("--coroutines").default_value(uint32_t{1}).scan<'u', uint32_t>();
  parser.add_argument("--threads").default_value(uint32_t{16}).scan<'u', uint32_t>();
  parser.add_argument("--bind_numa").nargs(argparse::nargs_pattern::any).scan<'i', int>();
  parser.add_argument("--seconds").scan<'u', uint32_t>();
  parser.add_argument("--print_interval").default_value(uint32_t{1}).scan<'u', uint32_t>();
  parser.add_argument("--verify").default_value(false).implicit_value(true);
  parser.add_argument("--ignore_errors")
      .help("continue running on errors instead of stopping")
      .default_value(false)
      .implicit_value(true);
  parser.add_argument("--timeout").default_value(uint64_t{0}).scan<'u', uint64_t>();
  parser.add_argument("--dangerous_allow_any_table")
      .help("allow any table name, not just test/bench prefixed ones")
      .default_value(false)
      .implicit_value(true);
  parser.add_argument("--skip_update_access_ts")
      .help("skip updating access timestamps on read")
      .default_value(false)
      .implicit_value(true);
  parser.add_argument("--meta_only")
      .help("read only blob metadata, skip data transfer")
      .default_value(false)
      .implicit_value(true);
  parser.add_argument("--prefix_check")
      .help(
          "estimate one contiguous prefix per batch for routing only. Requires --rw read --meta_only "
          "--skip_update_access_ts and --batch equal to --tree_depth")
      .default_value(false)
      .implicit_value(true);
  parser.add_argument("--gc_trace_dir").help("optional GC trace directory for --prefix_check");
  parser.add_argument("--check_fast_path")
      .help("override enable_check_fast_path (true/false) for --table")
      .default_value(std::string{""});
  return parser;
}

CoTryTask<Dispatcher::OutputTable> handle(IEnv &ienv,
                                          const argparse::ArgumentParser &parser,
                                          const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  Dispatcher::OutputTable table;

  // 1. Parse arguments.
  auto tableName = parser.get<std::string>("--table");
  auto allowAnyTable = parser.get<bool>("--dangerous_allow_any_table");
  if (!allowAnyTable && !tableName.starts_with("test") && !tableName.starts_with("bench")) {
    co_return makeError(
        StatusCode::kInvalidArg,
        fmt::format("table '{}' is not allowed: only tables starting with 'test' or 'bench' are permitted. "
                    "Use --dangerous_allow_any_table to override",
                    tableName));
  }
  auto prefix = parser.get<std::string>("--prefix");
  auto rw = parser.get<std::string>("--rw");
  if (rw != "write" && rw != "read" && rw != "randread" && rw != "remove") {
    co_return makeError(StatusCode::kInvalidArg, "--rw must be 'write', 'read', 'randread', or 'remove'");
  }

  size_t blobSize = 4_KB;
  {
    auto result = Size::from(parser.get<std::string>("--bs"));
    CO_RETURN_AND_LOG_ON_ERROR(result);
    blobSize = *result;
  }
  if (blobSize == 0) {
    co_return makeError(StatusCode::kInvalidArg, "--bs must be > 0");
  }

  auto numTrees = parser.get<uint32_t>("--trees");
  auto treeDepth = parser.get<uint32_t>("--tree_depth");
  auto numKeys = numTrees * treeDepth;
  auto batchSize = parser.get<uint32_t>("--batch");
  auto coroutines = parser.get<uint32_t>("--coroutines");
  auto threads = parser.get<uint32_t>("--threads");
  auto bindNumaIds = parser.get<std::vector<int>>("--bind_numa");
  auto seconds = parser.present<uint32_t>("--seconds");
  bool timedMode = seconds.has_value();
  std::optional<RelativeTime> deadline;
  if (timedMode) {
    deadline = RelativeTime::now() + 1_s * *seconds;
  }
  auto printInterval = parser.get<uint32_t>("--print_interval");
  auto verify = parser.get<bool>("--verify");
  auto ignoreErrors = parser.get<bool>("--ignore_errors");
  auto skipUpdateAccessTs = parser.get<bool>("--skip_update_access_ts");
  auto metaOnly = parser.get<bool>("--meta_only");
  auto prefixCheck = parser.get<bool>("--prefix_check");
  auto gcTraceDir = parser.present<std::string>("--gc_trace_dir");
  auto timeout_us = parser.get<uint64_t>("--timeout");
  std::optional<uint64_t> timeout = timeout_us > 0 ? std::optional(timeout_us) : std::nullopt;

  if (numTrees == 0 || treeDepth == 0 || batchSize == 0 || coroutines == 0 || threads == 0) {
    co_return makeError(StatusCode::kInvalidArg, "--trees, --tree_depth, --batch, --coroutines, --threads must be > 0");
  }
  if (metaOnly && rw != "read" && rw != "randread") {
    co_return makeError(StatusCode::kInvalidArg, "--meta_only can only be used with --rw read or randread");
  }
  if (metaOnly && verify) {
    co_return makeError(StatusCode::kInvalidArg, "--meta_only and --verify are mutually exclusive");
  }
  if (gcTraceDir && !prefixCheck) {
    co_return makeError(StatusCode::kInvalidArg, "--gc_trace_dir requires --prefix_check");
  }
  if (prefixCheck) {
    if (rw != "read" || !metaOnly || !skipUpdateAccessTs || batchSize != treeDepth) {
      co_return makeError(StatusCode::kInvalidArg,
                          "--prefix_check requires --rw read --meta_only --skip_update_access_ts "
                          "and --batch equal to --tree_depth");
    }
    if (coroutines > numTrees || numTrees > std::numeric_limits<uint32_t>::max() / treeDepth) {
      co_return makeError(StatusCode::kInvalidArg,
                          "--prefix_check requires at least one tree per coroutine and at most UINT32_MAX keys");
    }
  }

  // 2. Load KvCacheClientConfig from AdminEnv.
  auto validateResult = validateKvTable(env, tableName);
  CO_RETURN_AND_LOG_ON_ERROR(validateResult);

  auto &kvConfig = const_cast<kvcache::KvCacheClientConfig &>(env.kvCacheConfigGetter());
  auto mgmtdClient = env.mgmtdClientGetter();
  const auto &storageConfig = env.storageConfigGetter();

  // Apply check_fast_path override on the target table.
  auto checkFastPathStr = parser.get<std::string>("--check_fast_path");
  if (!checkFastPathStr.empty()) {
    if (checkFastPathStr != "true" && checkFastPathStr != "false") {
      co_return makeError(StatusCode::kInvalidArg, "--check_fast_path must be 'true' or 'false'");
    }
    bool found = false;
    auto tableConfigs = kvConfig.table_configs();
    for (auto &tc : tableConfigs) {
      if (tc.name() == tableName) {
        tc.set_enable_check_fast_path(std::optional<bool>(checkFastPathStr == "true"));
        found = true;
        break;
      }
    }
    if (found) {
      kvConfig.set_table_configs(tableConfigs);
    } else {
      co_return makeError(StatusCode::kInvalidArg, fmt::format("table '{}' not found in config", tableName));
    }
    fmt::print(stdout, "check_fast_path override for '{}': {}\n", tableName, checkFastPathStr);
  }

  auto kvClient = std::make_unique<kvcache::KvCacheClient>(kvConfig, storageConfig, *mgmtdClient);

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
    fmt::print(stdout, "bind threads to NUMA nodes: [{}]\n", fmt::join(bindNumaIds, ", "));
  }

  // Create one CPUThreadPoolExecutor per NUMA node (or one shared executor when no NUMA binding).
  std::vector<std::unique_ptr<folly::CPUThreadPoolExecutor>> numaExecutors;
  std::unordered_map<int, size_t> numaToExecutorIdx;

  if (bindNuma) {
    std::vector<int> uniqueNodes;
    for (auto id : bindNumaIds) {
      if (numaToExecutorIdx.find(id) == numaToExecutorIdx.end()) {
        numaToExecutorIdx[id] = uniqueNodes.size();
        uniqueNodes.push_back(id);
      }
    }

    std::vector<uint32_t> threadsPerNode(uniqueNodes.size(), 0);
    for (auto i = 0u; i < threads; ++i) {
      auto numaIdx = bindNumaIds[i % bindNumaIds.size()];
      threadsPerNode[numaToExecutorIdx[numaIdx]]++;
    }

    for (size_t ni = 0; ni < uniqueNodes.size(); ++ni) {
      auto numaId = uniqueNodes[ni];
      auto threadCount = threadsPerNode[ni];
      auto baseFactory = std::make_shared<folly::NamedThreadFactory>(fmt::format("KvBench-N{}", numaId));
      auto initFactory = std::make_shared<folly::InitThreadFactory>(std::move(baseFactory), [numaId]() {
        if (numa_run_on_node(numaId) != 0) {
          fmt::print(stderr, "warning: failed to set CPU affinity to NUMA node {}: {}\n", numaId, strerror(errno));
        }
        struct bitmask *nodemask = numa_allocate_nodemask();
        numa_bitmask_setbit(nodemask, numaId);
        numa_set_membind(nodemask);
        numa_free_nodemask(nodemask);
        XLOGF(DBG1, "created thread bound to NUMA node {}\n", numaId);
      });
      numaExecutors.push_back(std::make_unique<folly::CPUThreadPoolExecutor>(std::make_pair(threadCount, threadCount),
                                                                             std::move(initFactory)));
      fmt::print(stdout, "created executor for NUMA node {} with {} threads\n", numaId, threadCount);
    }
  } else {
    auto threadFactory = std::make_shared<folly::NamedThreadFactory>("KvBench");
    numaExecutors.push_back(
        std::make_unique<folly::CPUThreadPoolExecutor>(std::make_pair(threads, threads), std::move(threadFactory)));
    fmt::print(stdout, "created single executor with {} threads (no NUMA binding)\n", threads);
  }

  auto startResult = kvClient->start(numaExecutors[0]->weakRef());
  if (!startResult) {
    co_return makeError(startResult.error());
  }
  SCOPE_EXIT { kvClient->stop(); };
  std::unique_ptr<kvcache::KvCachePrefixCheck> checker;
  if (prefixCheck) {
    auto opened = kvcache::KvCachePrefixCheck::open(*kvClient, tableName, {.traceDir = gcTraceDir.value_or("")});
    CO_RETURN_AND_LOG_ON_ERROR(opened);
    checker = std::move(*opened);
    fmt::print(stdout,
               "prefix_check enabled. One op is a routing estimate for one tree. Validate full reads before reuse.\n");
  }

  // 3. Pre-allocate RDMA buffer pool (matching IOBench pattern).
  size_t bufSizePerBlob = metaOnly ? 0 : blobSize * 2;
  size_t rdmaBufSize = metaOnly ? 1 : bufSizePerBlob * batchSize;
  auto rdmabufPool = net::RDMABufPool::create(rdmaBufSize, coroutines);
  fmt::print(stdout, "allocated {} RDMA buffers of size {}\n", coroutines, Size::around(rdmaBufSize));

  fmt::print(stdout,
             "kvcache-bench: table={}, rw={}, bs={}, trees={}, tree_depth={}, total_keys={}, batch={}, coroutines={}, "
             "threads={}, meta_only={}\n",
             tableName,
             rw,
             Size::around(blobSize),
             numTrees,
             treeDepth,
             numKeys,
             batchSize,
             coroutines,
             threads,
             metaOnly);

  // 4. Counters and per-worker latency buffers (matching IOBench pattern).
  std::atomic<size_t> totalBytes{};
  std::atomic<size_t> totalOps{};
  std::atomic<size_t> totalErrors{};
  std::atomic<size_t> totalExists{};
  std::atomic<size_t> totalOverwrites{};
  std::atomic<size_t> totalRemoved{};
  std::atomic<size_t> totalNotFound{};
  std::vector<LatencyBuffer> latencyBuffers(coroutines);

  BenchContext ctx{*kvClient,          tableName,   prefix,          rw,           blobSize,     bufSizePerBlob,
                   batchSize,          numTrees,    treeDepth,       verify,       ignoreErrors, timedMode,
                   skipUpdateAccessTs, metaOnly,    deadline,        timeout,      totalBytes,   totalOps,
                   totalErrors,        totalExists, totalOverwrites, totalRemoved, totalNotFound};
  ctx.prefixChecker = checker.get();

  // 5. Launch worker coroutines (matching IOBench inline-lambda pattern).
  std::vector<folly::SemiFuture<folly::Unit>> workerFutures;
  std::vector<std::optional<Status>> workerErrors(coroutines);
  workerFutures.reserve(coroutines);

  // Assign whole trees to prefix workers, including when the division is uneven.
  const auto unitSize = prefixCheck ? treeDepth : 1u;
  const auto units = numKeys / unitSize;
  for (uint32_t w = 0; w < coroutines; ++w) {
    auto baseCount = units / coroutines;
    auto extra = units % coroutines;
    uint32_t myKeyStart = (w * baseCount + std::min(w, extra)) * unitSize;
    uint32_t myKeyCount = (baseCount + (w < extra ? 1 : 0)) * unitSize;

    folly::CPUThreadPoolExecutor *workerExecutor;
    if (bindNuma) {
      auto numaIdx = bindNumaIds[w % bindNumaIds.size()];
      workerExecutor = numaExecutors[numaToExecutorIdx[numaIdx]].get();
    } else {
      workerExecutor = numaExecutors[0].get();
    }

    workerFutures.push_back(
        folly::coro::co_invoke([&, w, myKeyStart, myKeyCount]() -> folly::coro::Task<void> {
          auto result = co_await folly::coro::co_invoke([&, w, myKeyStart, myKeyCount]() -> CoTryTask<Void> {
            // Pre-allocate RDMA buffer from pool.
            auto rdmaBuf = co_await rdmabufPool->allocate();
            if (UNLIKELY(!rdmaBuf)) {
              XLOGF(FATAL, "allocate RDMA buffer failed for worker {}", w);
            }

            // Fill buffer with random data once (matching io-bench pattern).
            // Skip when meta_only since the buffer is only 1 byte and not used for data.
            constexpr uint64_t kBenchDataSeed = 0x4b56436163686531ULL;  // "KVCache1"
            if (!ctx.metaOnly) {
              fillRandomData(rdmaBuf.ptr(), rdmaBuf.size(), kBenchDataSeed);
            }

            bool isWrite = (ctx.rw == "write");
            bool isRemove = (ctx.rw == "remove");
            bool isRand = (ctx.rw == "randread");
            uint32_t keysProcessed = 0;

            fmt::print(stdout,
                       "coroutine #{} started with keys [{}, {}), batch {}, rw {}\n",
                       w,
                       myKeyStart,
                       myKeyStart + myKeyCount,
                       ctx.batchSize,
                       ctx.rw);

            while (true) {
              if (ctx.timedMode) {
                if (RelativeTime::now() > *ctx.deadline) break;
              } else {
                if (keysProcessed >= myKeyCount) break;
              }

              uint32_t curBatch = ctx.batchSize;
              if (!ctx.timedMode) {
                curBatch = std::min(ctx.batchSize, myKeyCount - keysProcessed);
              }

              auto batchStart = RelativeTime::now();

              if (isRemove) {
                CO_RETURN_AND_LOG_ON_ERROR(co_await removeBatch(ctx, myKeyStart, myKeyCount, keysProcessed, curBatch));
                ctx.totalOps += curBatch;
              } else if (isWrite) {
                CO_RETURN_AND_LOG_ON_ERROR(
                    co_await writeBatch(ctx, rdmaBuf, myKeyStart, myKeyCount, keysProcessed, curBatch));
                ctx.totalOps += curBatch;
                ctx.totalBytes += curBatch * ctx.blobSize;

                if (ctx.verify) {
                  CO_RETURN_AND_LOG_ON_ERROR(
                      co_await verifyBatch(ctx, rdmaBuf, myKeyStart, myKeyCount, keysProcessed, curBatch));
                }
              } else {
                auto readResult =
                    co_await readBatch(ctx, rdmaBuf, myKeyStart, myKeyCount, keysProcessed, curBatch, isRand);
                CO_RETURN_AND_LOG_ON_ERROR(readResult);
                ctx.totalOps += readResult->ops;
                ctx.totalBytes += readResult->bytes;
              }

              auto batchLatencyUs = static_cast<size_t>(
                  std::chrono::duration_cast<std::chrono::microseconds>(RelativeTime::now() - batchStart).count());
              {
                auto &buf = latencyBuffers[w];
                std::lock_guard<std::mutex> lock(buf.mu);
                buf.samples.push_back(batchLatencyUs);
              }
            }

            co_return Void{};
          });

          if (result.hasError()) {
            workerErrors[w] = result.error();
          }
        })
            .scheduleOn(workerExecutor)
            .start());
  }

  // 6. Statistics printer thread (matching IOBench pattern).
  auto fmtUs = [](size_t us) { return fmt::format("{}.{:03d}", us / 1000, us % 1000); };

  auto percentile = [](const std::vector<size_t> &sorted, double p) -> size_t {
    if (sorted.empty()) return 0;
    auto idx = static_cast<size_t>(p / 100.0 * (sorted.size() - 1));
    return sorted[idx];
  };

  std::atomic<bool> stop = false;
  size_t cumOps = 0, cumNotFound = 0, cumErrors = 0, cumExists = 0, cumOverwrites = 0, cumRemoved = 0, cumBytes = 0;
  std::jthread statsThread([&] {
    std::vector<size_t> samples;
    while (!stop) {
      std::this_thread::sleep_for(1_s * printInterval);
      auto bytes = totalBytes.exchange(0);
      auto ops = totalOps.exchange(0);
      auto errors = totalErrors.exchange(0);
      auto exists = totalExists.exchange(0);
      auto overwrites = totalOverwrites.exchange(0);
      auto removed = totalRemoved.exchange(0);
      auto notFound = totalNotFound.exchange(0);
      cumBytes += bytes;
      cumOps += ops;
      cumErrors += errors;
      cumExists += exists;
      cumOverwrites += overwrites;
      cumRemoved += removed;
      cumNotFound += notFound;
      for (auto &buf : latencyBuffers) {
        std::lock_guard<std::mutex> lock(buf.mu);
        samples.insert(samples.end(), buf.samples.begin(), buf.samples.end());
        buf.samples.clear();
      }
      std::sort(samples.begin(), samples.end());
      auto avg = samples.empty() ? 0 : (std::accumulate(samples.begin(), samples.end(), size_t{0}) / samples.size());
      auto bytesPerSec = printInterval > 0 ? bytes / printInterval : bytes;
      auto opsPerSec = printInterval > 0 ? ops / printInterval : ops;
      auto batchesPerSec = printInterval > 0 ? samples.size() / printInterval : samples.size();
      auto avgBatchSize = batchesPerSec > 0 ? opsPerSec / batchesPerSec : 0;

      std::string suffix;
      if (overwrites > 0) suffix += fmt::format(", {} overwrites", overwrites);
      if (removed > 0) suffix += fmt::format(", {} removed", removed);
      if (exists > 0) suffix += fmt::format(", {} exists", exists);
      if (notFound > 0) suffix += fmt::format(", {} not_found", notFound);
      if (errors > 0) suffix += fmt::format(", {} errors", errors);

      fmt::print(stdout,
                 "{}/s, {} ops/s, {} batches/s, batch size {}, blob size {}, "
                 "latency (ms) avg {} p50 {} p90 {} p95 {} p99 {} max {}{}\n",
                 Size::around(bytesPerSec),
                 opsPerSec,
                 batchesPerSec,
                 avgBatchSize,
                 Size::around(blobSize),
                 fmtUs(avg),
                 fmtUs(percentile(samples, 50)),
                 fmtUs(percentile(samples, 90)),
                 fmtUs(percentile(samples, 95)),
                 fmtUs(percentile(samples, 99)),
                 fmtUs(samples.empty() ? 0 : samples.back()),
                 suffix);
      fflush(stdout);
      samples.clear();
    }
  });

  // 7. Wait for all workers.
  for (auto &f : workerFutures) {
    std::move(f).get();
  }
  stop = true;
  statsThread.join();  // Wait for stats thread to exit before printing summary.

  // Drain residual counters not yet collected by the stats thread.
  cumBytes += totalBytes.load();
  cumOps += totalOps.load();
  cumErrors += totalErrors.load();
  cumExists += totalExists.load();
  cumOverwrites += totalOverwrites.load();
  cumRemoved += totalRemoved.load();
  cumNotFound += totalNotFound.load();

  if (prefixCheck) {
    fmt::print(stdout,
               "--- prefix_check summary: {} paths, {} estimated contiguous blocks, {} errors",
               cumOps,
               ctx.estimatedPrefixBlocks.load(),
               cumErrors);
  } else {
    fmt::print(stdout,
               "--- summary: {} ops, {} not_found, {} exists, {} overwrites, {} removed, {} errors, {} total bytes",
               cumOps,
               cumNotFound,
               cumExists,
               cumOverwrites,
               cumRemoved,
               cumErrors,
               Size::around(cumBytes));
  }
  fmt::print(stdout, " ---\n");
  fflush(stdout);

  for (size_t i = 0; i < workerErrors.size(); ++i) {
    if (workerErrors[i].has_value()) {
      XLOGF(ERR, "coroutine #{} failed: {}", i, *workerErrors[i]);
      co_return makeError(std::move(*workerErrors[i]));
    }
  }

  co_return table;
}

}  // namespace

CoTryTask<void> registerKvCacheBenchHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handle);
}

}  // namespace hf3fs::client::cli
