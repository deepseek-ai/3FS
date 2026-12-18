#include "KvCacheDump.h"

#include <algorithm>
#include <boost/filesystem.hpp>
#include <chrono>
#include <ctime>
#include <folly/Executor.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/logging/xlog.h>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "AdminEnv.h"
#include "DumpParquetOptions.h"
#include "KvCacheAdminUtils.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "client/kvcache/KvCacheClient.h"
#include "common/net/ib/RDMABuf.h"
#include "common/serde/Serde.h"
#include "common/utils/Path.h"
#include "common/utils/Result.h"
#include "common/utils/Size.h"
#include "common/utils/UtcTime.h"
#include "fmt/core.h"

namespace hf3fs::client::cli {
namespace {

std::string defaultOutputDir() {
  time_t now = ::time(nullptr);
  struct tm tmbuf;
  ::localtime_r(&now, &tmbuf);
  char buf[32] = {0};
  ::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tmbuf);
  return fmt::format("kvcache-dump-{}", buf);
}

auto getParser() {
  argparse::ArgumentParser parser("kvcache-dump");
  parser.add_argument("--table").required().help("table name");
  parser.add_argument("--chain-id")
      .scan<'u', flat::ChainId::UnderlyingType>()
      .help("specific chain ID (omit for all CR chains of the table)");
  parser.add_argument("--num-chains")
      .scan<'u', uint32_t>()
      .help(
          "randomly sample this many CR chains to dump (mutually exclusive with --chain-id; "
          "values >= the table's chain count dump all chains)");
  parser.add_argument("--per-chain-limit")
      .default_value(uint32_t{5000})
      .scan<'u', uint32_t>()
      .help("max blobs dumped per chain (default 5000)");
  parser.add_argument("--prefix").default_value(std::string{}).help("filter keys by prefix");
  parser.add_argument("--with-data")
      .default_value(false)
      .implicit_value(true)
      .help("read and dump blob data (default: metadata only)");
  parser.add_argument("--timeout").default_value(uint64_t{0}).scan<'u', uint64_t>().help("timeout in microseconds");
  parser.add_argument("-o", "--output-dir", "-m", "--kvcache-dump-dir")
      .default_value(defaultOutputDir())
      .help("output directory (default: kvcache-dump-<timestamp>)");
  parser.add_argument("-p", "--parallel")
      .default_value(uint32_t{16})
      .scan<'u', uint32_t>()
      .help("chain-level parallelism");
  return parser;
}

/// One parquet row per blob. All string columns that may carry non-UTF-8 bytes (keys, etags,
/// userAttrs, data) are written as BINARY via the stringAsBinary writer option below; readError
/// (an ASCII error message) stays STRING to demonstrate the per-column switch.
struct KvBlobDumpRow {
  SERDE_STRUCT_FIELD(chainId, uint32_t{0});
  SERDE_STRUCT_FIELD(blobKey, std::string{});
  SERDE_STRUCT_FIELD(root, std::string{});
  SERDE_STRUCT_FIELD(depth, uint32_t{0});
  SERDE_STRUCT_FIELD(parentKey, std::string{});
  SERDE_STRUCT_FIELD(storageType, kvcache::StorageType{});
  SERDE_STRUCT_FIELD(length, uint64_t{0});
  SERDE_STRUCT_FIELD(checksum, uint32_t{0});
  SERDE_STRUCT_FIELD(etag, std::string{});
  SERDE_STRUCT_FIELD(createTime, UtcTime{});
  SERDE_STRUCT_FIELD(accessPrimaryTs, uint32_t{0});    // seconds, last read
  SERDE_STRUCT_FIELD(accessSecondaryTs, uint32_t{0});  // seconds, last check
  SERDE_STRUCT_FIELD(accessCount, uint32_t{0});
  // ecMode: 0=CR, 1=implicit EC, 2=per-blob EC. The numeric EC columns below are meaningful
  // only for EC blobs: implicit uses meta.implicit*, per-blob uses ec_groups[0].
  SERDE_STRUCT_FIELD(ecMode, uint8_t{0});
  SERDE_STRUCT_FIELD(ecEncoding, int32_t{0});
  SERDE_STRUCT_FIELD(ecDataFragments, uint8_t{0});
  SERDE_STRUCT_FIELD(ecOffset, uint8_t{0});
  SERDE_STRUCT_FIELD(ecGroupId, uint32_t{0});
  SERDE_STRUCT_FIELD(ecNumGroups, uint32_t{0});
  SERDE_STRUCT_FIELD(parentEtag, std::string{});
  SERDE_STRUCT_FIELD(userAttrs, std::string{});  // JSON of the attr map
  SERDE_STRUCT_FIELD(
      data,
      std::string{});  // raw blob bytes (empty without --with-data or on read failure; not-found rows are skipped)
  SERDE_STRUCT_FIELD(readError, std::string{});  // empty on success
};

/// Fill every meta-derived column of a row from a listed blob. data/readError stay empty here;
/// they are filled from the batched read results in dumpChain.
void fillRowMeta(KvBlobDumpRow &row,
                 flat::ChainId chainId,
                 const kvcache::KvBlobKey &key,
                 const kvcache::KvCacheBlobMeta &meta) {
  row.chainId = chainId.toUnderType();
  row.blobKey = key.key;
  row.root = meta.root;
  row.depth = meta.depth;
  row.parentKey = meta.parentKey;
  row.etag = std::string(meta.etag);
  row.userAttrs = serde::toJsonString(meta.userAttrs);
  row.storageType = meta.storageType;
  row.length = meta.length;
  row.checksum = meta.checksum;
  row.accessPrimaryTs = meta.accessTimestamp.primaryTs();
  row.accessSecondaryTs = meta.accessTimestamp.secondaryTs();
  row.accessCount = meta.accessCount;
  row.parentEtag = meta.parentEtag;

  if (meta.storageType == kvcache::StorageType::CR) {
    row.ecMode = 0;
  } else if (meta.ec_groups.empty()) {
    row.ecMode = 1;  // implicit EC
    row.ecEncoding = int32_t(meta.implicitEncoding);
    row.ecDataFragments = meta.implicitDataFragments;
    row.ecOffset = meta.implicitEcOffset;
  } else {
    row.ecMode = 2;  // per-blob EC
    const auto &g = meta.ec_groups.front();
    row.ecEncoding = int32_t(g.ecEncoding);
    row.ecDataFragments = g.ecDataFragments;
    row.ecOffset = g.ecOffset;
    row.ecGroupId = g.ecGroupId.value;
    row.ecNumGroups = uint32_t(meta.ec_groups.size());
  }
}

struct ChainDumpResult {
  bool ok = false;
  flat::ChainId chainId;
  uint64_t rows = 0;
  uint64_t readFailures = 0;
  std::string error;
};

/// Dump up to perChainLimit blobs on one chain into <outputDir>/<chainId>.parquet.
///
/// Each chain pre-registers ONE large RDMA buffer (~100MB) and carves per-blob slices out of it
/// via subrange(): reads accumulate into a batch until the buffer is full (~100MB) or the batch
/// count caps, then the batch is issued with a single client.read() call. The same registered
/// memory is reused across the whole dump — no per-read allocation/registration. Blobs needing
/// more than the whole buffer (rare) have their data read skipped and a readError recorded.
///
/// A blob listed but already gone at read time (read returns nullopt) is benign: the row is
/// dropped rather than written with empty data. Only real IO errors populate readError.
CoTask<ChainDumpResult> dumpChain(kvcache::KvCacheClient &client,
                                  const std::string &table,
                                  flat::ChainId chainId,
                                  Path outputDir,
                                  analytics::SerdeWriterOptions writerOptions,
                                  bool withData,
                                  uint32_t perChainLimit,
                                  const std::string &prefix,
                                  std::optional<uint64_t> timeout) {
  ChainDumpResult result;
  result.chainId = chainId;

  auto filePath = outputDir / fmt::format("{}.parquet", chainId.toUnderType());
  auto writer = analytics::SerdeObjectWriter<KvBlobDumpRow>::open(filePath, writerOptions);
  if (!writer) {
    result.error = fmt::format("failed to open parquet writer for chain {}", chainId.toUnderType());
    co_return result;
  }

  uint64_t rows = 0;      // blobs actually written to the parquet file
  uint64_t accepted = 0;  // blobs committed to output (written or queued for a read); the per-chain guard
  bool aborted = false;

  // One pre-registered RDMA buffer per chain; per-blob slices are carved from it (subrange) and
  // the whole region is reused after each batch. A single read batch holds at most the whole
  // buffer (~100MB), capping in-flight buffer memory per chain. Only allocated when dumping blob
  // data: a metadata-only dump never issues a read, and unconditionally allocating 100MB per chain
  // piles up gigabytes of registered RDMA memory across the parallel chains.
  constexpr size_t kReadBufferBytes = static_cast<size_t>(100_MB);
  auto bigBuf = withData ? net::RDMABuf::allocate(kReadBufferBytes) : net::RDMABuf{};
  if (withData && !bigBuf) {
    result.error = fmt::format("failed to allocate RDMA read buffer for chain {}", chainId.toUnderType());
    co_return result;
  }
  const size_t bufTotal = bigBuf.size();
  constexpr size_t kMaxBatchReqs = 1000;  // bound batch size for many tiny blobs

  // Chain-scoped read batch: sub-buffer slices into bigBuf (readRows holds the matching rows).
  std::vector<kvcache::KvBlobReadReq> readReqs;
  std::vector<KvBlobDumpRow> readRows;
  size_t offset = 0;

  // Returns true when the row must be dropped: the read returned nullopt, i.e. the blob was
  // deleted between list and read. Such a row would carry no data anyway, so it is skipped
  // instead of being written with empty data.
  auto fillFromRead = [&](KvBlobDumpRow &row,
                          const Result<std::optional<kvcache::KvBlobReadRsp>> &rr,
                          const net::RDMABuf &buf) -> bool {
    if (rr.hasError()) {
      row.readError = fmt::format("{}", rr.error());
      result.readFailures++;
    } else if (rr->has_value()) {
      auto &rsp = **rr;
      // Defensive: never copy past the registered buffer even if the server reports more bytes.
      auto copyLen = std::min(rsp.dataLength, static_cast<uint64_t>(buf.size()));
      auto *data = reinterpret_cast<const char *>(buf.ptr());
      row.data.assign(data, data + copyLen);
    } else {
      // nullopt = blob deleted between list and read: drop the row.
      return true;
    }
    return false;
  };

  // Issue the accumulated batch read, fill its rows, write them, then reuse the buffer region
  // from offset 0 (the sub-buffer RDMABufs are destroyed here; bigBuf keeps them alive).
  auto flushBatch = [&]() -> CoTask<void> {
    if (readReqs.empty()) co_return;
    // Dump is a read-only tool: never bump access timestamps on the blobs it reads.
    auto readResults = co_await client.read(table, readReqs, false, timeout, /*skipUpdateAccessTs=*/true);
    for (size_t i = 0; i < readReqs.size(); i++) {
      if (fillFromRead(readRows[i], readResults[i], readReqs[i].buffer)) {
        accepted--;  // blob deleted between list and read: drop the row, release its quota.
        continue;
      }
      *writer << readRows[i];
      if (!writer->ok()) {
        result.error = fmt::format("failed writing parquet for chain {}", chainId.toUnderType());
        aborted = true;
        break;
      }
      rows++;
    }
    readReqs.clear();
    readRows.clear();
    offset = 0;  // the batch is done, the whole buffer region is reusable
  };

  std::optional<kvcache::ListCursor> cursor;
  while (accepted < perChainLimit && !aborted) {
    auto batchLimit = std::min(uint32_t{1000}, uint32_t(perChainLimit - accepted));
    auto listResult = co_await client.listBlobs(table, chainId, cursor, batchLimit, {}, timeout);
    if (listResult.hasError()) {
      result.error = fmt::format("listBlobs on chain {}: {}", chainId.toUnderType(), listResult.error());
      aborted = true;
      break;
    }
    auto &blobList = *listResult;

    // Blobs to write for this page, with their data-read requirements.
    struct PendingBlob {
      kvcache::KvBlobKey key;
      kvcache::KvCacheBlobMeta meta;
      size_t required;  // data buffer bytes needed (0 = no data read)
    };
    std::vector<PendingBlob> pending;
    for (auto &blob : blobList.blobs) {
      if (accepted + pending.size() >= perChainLimit) break;
      if (!prefix.empty() && !blob.key.key.starts_with(prefix)) continue;
      size_t required = 0;
      if (withData && blob.meta.length > 0) {
        required = blob.meta.length;
        if (blob.meta.storageType == kvcache::StorageType::EC) {
          required *= 2;  // enough for any EC stripe overhead (kvcache-get sizing)
        }
      }
      pending.push_back({std::move(blob.key), std::move(blob.meta), required});
    }

    for (size_t i = 0; i < pending.size(); i++) {
      KvBlobDumpRow row;
      fillRowMeta(row, chainId, pending[i].key, pending[i].meta);

      if (pending[i].required == 0) {
        *writer << row;
        if (!writer->ok()) {
          result.error = fmt::format("failed writing parquet for chain {}", chainId.toUnderType());
          aborted = true;
        }
        rows++;
        accepted++;
        if (aborted) break;
        continue;
      }

      if (pending[i].required > bufTotal) {
        // Blob larger than the whole buffer: skip the data read and record an error instead of
        // allocating a dedicated oversized buffer. The row is still written (with empty data).
        row.readError = fmt::format("blob length {} exceeds read buffer {}", pending[i].meta.length, bufTotal);
        result.readFailures++;
        *writer << row;
        if (!writer->ok()) {
          result.error = fmt::format("failed writing parquet for chain {}", chainId.toUnderType());
          aborted = true;
        }
        rows++;
        accepted++;
        if (aborted) break;
        continue;
      }

      // Carve a slice out of the big buffer; flush the accumulated batch when it is full.
      if (offset + pending[i].required > bufTotal || readReqs.size() >= kMaxBatchReqs) {
        co_await flushBatch();
        if (aborted) break;
      }
      auto slice = bigBuf.subrange(offset, pending[i].required);
      if (!slice) {
        row.readError = "failed to slice read buffer";
        result.readFailures++;
        *writer << row;
        rows++;
        accepted++;
        continue;
      }
      offset += pending[i].required;
      accepted++;  // counted here; released if the read later reports the blob gone.
      readReqs.emplace_back(pending[i].key, std::move(slice));
      readRows.push_back(std::move(row));
    }
    if (aborted) break;
    // Flush this page's queued reads now. Rows skipped as "deleted between list and read" release
    // their quota here (accepted--), so the loop can fetch another page and keep the per-chain
    // output near perChainLimit without ever exceeding it.
    co_await flushBatch();
    if (aborted) break;
    if (blobList.nextCursor) {
      cursor = std::move(blobList.nextCursor);
    } else {
      break;
    }
  }

  if (!writer->close()) {
    result.error = fmt::format("failed to close parquet writer for chain {}", chainId.toUnderType());
    aborted = true;
  }
  if (aborted) co_return result;

  result.rows = rows;
  result.ok = true;
  co_return result;
}

CoTryTask<Dispatcher::OutputTable> handle(IEnv &ienv,
                                          const argparse::ArgumentParser &parser,
                                          const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  Dispatcher::OutputTable table;

  auto tableName = parser.get<std::string>("--table");
  auto prefix = parser.get<std::string>("--prefix");
  auto perChainLimit = parser.get<uint32_t>("--per-chain-limit");
  auto withData = parser.get<bool>("--with-data");
  auto timeout_us = parser.get<uint64_t>("--timeout");
  auto outputDir = parser.get<std::string>("output-dir");
  auto parallel = std::max(parser.get<uint32_t>("parallel"), 1U);
  std::optional<uint64_t> timeout = timeout_us > 0 ? std::optional(timeout_us) : std::nullopt;

  if (boost::filesystem::exists(outputDir)) {
    co_return makeError(StatusCode::kInvalidArg, fmt::format("Output directory already exists: {}", outputDir));
  }
  boost::system::error_code err{};
  boost::filesystem::create_directories(outputDir, err);
  if (err.failed()) {
    XLOGF(ERR, "Failed to create directory {}, error: {}", outputDir, err.message());
    co_return makeError(StatusCode::kIOError);
  }

  auto clientResult = createKvClient(env, tableName);
  CO_RETURN_AND_LOG_ON_ERROR(clientResult);
  auto &kvClient = *clientResult;

  std::optional<flat::ChainId> chainIdOpt;
  if (auto v = parser.present<flat::ChainId::UnderlyingType>("--chain-id"); v.has_value()) {
    chainIdOpt = flat::ChainId(*v);
  }
  auto numChainsOpt = parser.present<uint32_t>("--num-chains");
  if (numChainsOpt && chainIdOpt) {
    co_return makeError(StatusCode::kInvalidArg, "--num-chains and --chain-id are mutually exclusive");
  }
  auto chainsResult = resolveChains(*kvClient, tableName, chainIdOpt);
  CO_RETURN_AND_LOG_ON_ERROR(chainsResult);
  auto &chains = *chainsResult;
  // Randomly sample a subset of the table's CR chains when --num-chains is given; otherwise all
  // chains are dumped. The sampling is uniform without replacement, then re-sorted for output.
  if (numChainsOpt && *numChainsOpt < chains.size()) {
    if (*numChainsOpt == 0) {
      co_return makeError(StatusCode::kInvalidArg, "--num-chains must be at least 1");
    }
    const size_t total = chains.size();
    std::mt19937 rng(std::random_device{}());
    std::shuffle(chains.begin(), chains.end(), rng);
    chains.resize(*numChainsOpt);
    std::string ids;
    for (const auto &c : chains) {
      ids += fmt::format("{}{}", ids.empty() ? "" : ",", c.toUnderType());
    }
    fmt::println("Randomly selected {} of {} CR chains of table {}: [{}]", *numChainsOpt, total, tableName, ids);
  }
  // Deterministic order.
  std::sort(chains.begin(), chains.end());

  // string columns that may contain non-UTF-8 bytes are written as parquet BINARY; readError
  // (an ASCII error message) stays STRING.
  auto writerOptions = dumpWriterOptions();
  writerOptions.stringAsBinary =
      analytics::includeColumns({"blobKey", "root", "parentKey", "etag", "parentEtag", "userAttrs", "data"});

  // Executor is owned in main() scope (env.kvDumpExecutorGetter) so its RequestContext-carrying
  // threads are joined while folly's singletons are still alive; a handler-scoped executor would
  // tear those threads down here, right before the storage messenger threads exit, triggering the
  // folly SingletonThreadLocal<RequestContext::StaticContext> shutdown crash. `parallel` still
  // controls the collectAllWindowed window.
  auto executor = env.kvDumpExecutorGetter();
  if (!executor) {
    co_return makeError(StatusCode::kFoundBug, "kvDumpExecutor is unavailable");
  }

  std::vector<folly::coro::TaskWithExecutor<ChainDumpResult>> tasks;
  tasks.reserve(chains.size());
  for (auto chainId : chains) {
    tasks.push_back(dumpChain(*kvClient,
                              tableName,
                              chainId,
                              Path(outputDir),
                              writerOptions,
                              withData,
                              perChainLimit,
                              prefix,
                              timeout)
                        .scheduleOn(folly::Executor::getKeepAliveToken(*executor)));
  }
  auto results = co_await folly::coro::collectAllWindowed(std::move(tasks), parallel);

  uint64_t totalRows = 0;
  uint64_t totalReadFailures = 0;
  uint64_t failed = 0;
  std::vector<std::string> failures;
  for (const auto &res : results) {
    if (res.ok) {
      totalRows += res.rows;
      totalReadFailures += res.readFailures;
    } else {
      failed++;
      failures.push_back(fmt::format("chain {}: {}", res.chainId.toUnderType(), res.error));
    }
  }

  fmt::println("Metadata of {} blobs saved to directory: {} ({} data reads failed)",
               totalRows,
               outputDir,
               totalReadFailures);
  if (failed > 0) {
    for (const auto &f : failures) {
      fmt::println("  FAILED {}", f);
    }
    co_return makeError(StatusCode::kIOError, fmt::format("{} of {} chains failed", failed, chains.size()));
  }

  co_return table;
}

}  // namespace

CoTryTask<void> registerKvCacheDumpHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handle);
}

}  // namespace hf3fs::client::cli
