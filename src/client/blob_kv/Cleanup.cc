#include <algorithm>
#include <atomic>
#include <fmt/format.h>
#include <folly/experimental/coro/Collect.h>
#include <fstream>
#include <functional>
#include <mutex>

#include "client/blob_kv/BlobKVClient.h"

namespace hf3fs::blob_kv {
namespace {

class ProgressReporter {
 public:
  ProgressReporter(std::string path, Uuid table, bool execute)
      : path_(std::move(path)),
        table_(table.toHexString()),
        execute_(execute) {}

  void report(std::string_view stage, std::optional<flat::ChainId> chain, uint64_t scanned, uint64_t removed) const {
    std::lock_guard lock(mutex_);
    auto line = fmt::format("cleanup_progress table={} mode={} stage={} chain={} scanned={} removed={}",
                            table_,
                            execute_ ? "EXECUTE" : "DRY-RUN",
                            stage,
                            chain ? fmt::to_string(chain->toUnderType()) : "-",
                            scanned,
                            removed);
    fmt::print(stdout, "{}\n", line);
    fflush(stdout);
    if (!path_.empty()) {
      std::ofstream output(path_, std::ios::trunc);
      if (output) {
        output << line << '\n';
        output.flush();
      }
    }
  }

 private:
  std::string path_;
  std::string table_;
  bool execute_;
  mutable std::mutex mutex_;
};

struct SsdRangeResult {
  uint64_t found = 0;
  uint64_t removed = 0;
};

CoTryTask<SsdRangeResult> processSsdRange(KeyStore &keyStore,
                                          Uuid table,
                                          const std::pair<ChunkId, ChunkId> &range,
                                          uint32_t pageSize,
                                          uint32_t chainConcurrency,
                                          bool remove,
                                          const flat::UserInfo &userInfo,
                                          Deadline deadline,
                                          const std::function<void(flat::ChainId, const SsdRangeResult &)> &onPage) {
  const auto processChain = [&](flat::ChainId chainId) -> CoTryTask<SsdRangeResult> {
    SsdRangeResult result;
    auto end = range.second;
    while (true) {
      KeyStore::ListOp op{
          .chainId = chainId,
          .chunkIdBegin = range.first,
          .chunkIdEnd = end,
          .maxResults = pageSize,
      };
      CO_RETURN_ON_ERROR(co_await keyStore.listChunks({&op, 1}, userInfo, deadline));
      if (!op.status) co_return makeError(op.status);
      result.found += op.results.size();
      std::optional<ChunkId> nextEnd;
      if (op.moreChunksInRange) {
        nextEnd = op.results.back().chunkId;
      }
      if (remove && !op.results.empty()) {
        std::vector<KeyStore::RemoveOp> removeOps;
        removeOps.reserve(op.results.size());
        for (auto &meta : op.results) {
          removeOps.push_back({.chunkId = std::move(meta.chunkId), .result = Status::OK});
        }
        CO_RETURN_ON_ERROR(co_await keyStore.batchRemove(table, removeOps, userInfo, deadline));
        for (auto &removeOp : removeOps) {
          if (!removeOp.result) {
            co_return makeError(removeOp.result);
          }
          result.removed += removeOp.numRemoved;
        }
      }
      onPage(chainId, result);
      if (!op.moreChunksInRange) {
        break;
      }
      end = std::move(*nextEnd);
    }
    co_return result;
  };
  std::vector<CoTryTask<SsdRangeResult>> tasks;
  tasks.reserve(keyStore.chains().size());
  for (auto chainId : keyStore.chains()) tasks.push_back(processChain(chainId));
  auto results = co_await folly::coro::collectAllWindowed(std::move(tasks), chainConcurrency);
  SsdRangeResult result;
  for (auto &chainResult : results) {
    CO_RETURN_ON_ERROR(chainResult);
    result.found += chainResult->found;
    result.removed += chainResult->removed;
  }
  co_return result;
}

CoTryTask<Client::CleanupResult> processHddChain(ChunkStore &chunkStore,
                                                 Uuid table,
                                                 flat::ChainId chainId,
                                                 uint32_t pageSize,
                                                 bool execute,
                                                 const flat::UserInfo &userInfo,
                                                 Deadline deadline,
                                                 const ProgressReporter &progress) {
  Client::CleanupResult result;
  if (execute) {
    while (true) {
      auto page = co_await chunkStore.removeTableBlobs(table, chainId, pageSize, userInfo, deadline);
      CO_RETURN_ON_ERROR(page);
      result.hddBlobsScanned += page->numRemoved;
      result.hddBlobsRemoved += page->numRemoved;
      progress.report("hdd-remove", chainId, result.hddBlobsScanned, result.hddBlobsRemoved);
      if (!page->more) break;
      if (page->numRemoved == 0) {
        co_return makeError(StatusCode::kUnknown, "HDD remove reported more blobs without removing one");
      }
    }
    co_return result;
  }

  auto count = co_await chunkStore.countTableBlobs(table, chainId, pageSize, userInfo, deadline);
  CO_RETURN_ON_ERROR(count);
  result.hddBlobsScanned = *count;
  progress.report("hdd-scan", chainId, result.hddBlobsScanned, result.hddBlobsRemoved);
  co_return result;
}

constexpr uint64_t kCleanupRpcTimeoutUs = 30'000'000;

Result<Deadline> nextDeadline(Deadline deadline, const std::atomic<bool> &stopRequested) {
  if (stopRequested.load(std::memory_order_relaxed)) {
    return makeError(StatusCode::kInterrupted, "Table cleanup stopped");
  }
  if (deadline.expired()) return makeError(deadlineExceeded("table cleanup"));
  const auto remaining = deadline.remaining();
  return Deadline::fromTimeout(remaining
                                   ? std::min(kCleanupRpcTimeoutUs, static_cast<uint64_t>(remaining->asUs().count()))
                                   : kCleanupRpcTimeoutUs);
}

std::pair<ChunkId, ChunkId> keyBounds(Uuid table, TableCleanup::Kind kind) {
  switch (kind) {
    case TableCleanup::Kind::kPending:
      return pendingChunkRangeForTable(table);
    case TableCleanup::Kind::kMeta:
      return metaChunkRangeForTable(table);
    case TableCleanup::Kind::kCandidate:
      return maintenance::candidateChunkRangeForTable(table);
    case TableCleanup::Kind::kHdd:
      break;
  }
  XLOG(FATAL, "Not an SSD cleanup range");
}

}  // namespace

Result<Void> Client::CleanupOptions::validate() const {
  if (pageSize == 0) {
    return makeError(StatusCode::kInvalidArg, "cleanup pageSize must be positive");
  }
  if (chainConcurrency == 0) {
    return makeError(StatusCode::kInvalidArg, "cleanup chainConcurrency must be positive");
  }
  if (execute && scope == Scope::kSsd && !confirmHddComplete) {
    return makeError(StatusCode::kInvalidArg, "SSD-only cleanup requires confirmHddComplete");
  }
  return Void{};
}

CoTryTask<Client::CleanupResult> Client::cleanupTable(Uuid table, const CleanupOptions &options) {
  CO_RETURN_ON_ERROR(validateTableId(table));
  CO_RETURN_ON_ERROR(options.validate());
  const auto userInfo = makeUserInfo();
  const auto deadline = Deadline::fromTimeout(options.timeoutUs);
  CleanupResult result;
  ProgressReporter progress(options.progressFile, table, options.execute);
  progress.report("start", std::nullopt, 0, 0);

  if (options.scope != CleanupOptions::Scope::kSsd) {
    std::vector<CoTryTask<CleanupResult>> chainTasks;
    // Refresh HDD routing first so chain table versions added after startup are not missed.
    CO_RETURN_ON_ERROR(co_await chunkStore_->mgmtdClient().refreshRoutingInfo(/*force=*/false, "blob_kv_cleanup"));
    const auto chains = chunkStore_->allVersionChains(tableConfig_.chunk_chain_table_id());
    CO_RETURN_ON_ERROR(chains);
    chainTasks.reserve(chains->size());
    for (auto chainId : *chains) {
      chainTasks.push_back(processHddChain(*chunkStore_,
                                           table,
                                           chainId,
                                           options.pageSize,
                                           options.execute,
                                           userInfo,
                                           deadline,
                                           progress));
    }

    auto chainResults = co_await folly::coro::collectAllWindowed(std::move(chainTasks), options.chainConcurrency);
    for (auto &chainResult : chainResults) {
      CO_RETURN_ON_ERROR(chainResult);
      result.hddBlobsScanned += chainResult->hddBlobsScanned;
      result.hddBlobsRemoved += chainResult->hddBlobsRemoved;
    }
  }

  if (options.scope != CleanupOptions::Scope::kHdd) {
    struct SsdRange {
      std::pair<ChunkId, ChunkId> bounds;
      std::string_view stage;
      uint64_t &count;
    };
    const SsdRange ranges[] = {
        {pendingChunkRangeForTable(table),
         options.execute ? "ssd-pending-remove" : "ssd-pending-scan",
         result.ssdPendingChunks},
        {metaChunkRangeForTable(table), options.execute ? "ssd-meta-remove" : "ssd-meta-scan", result.ssdMetaChunks},
        {maintenance::candidateChunkRangeForTable(table), "candidate", result.ssdCandidateChunks}};
    for (const auto &range : ranges) {
      auto scan = co_await processSsdRange(
          *keyStore_,
          table,
          range.bounds,
          options.pageSize,
          options.chainConcurrency,
          options.execute,
          userInfo,
          deadline,
          [&](auto chainId, const auto &part) { progress.report(range.stage, chainId, part.found, part.removed); });
      CO_RETURN_ON_ERROR(scan);
      range.count = scan->found;
      result.ssdChunksRemoved += scan->removed;
    }
  }

  progress.report("complete", std::nullopt, result.hddBlobsScanned, result.hddBlobsRemoved);
  co_return result;
}

CoTryTask<bool> Client::cleanupTable(Uuid table,
                                     const TableConfig &config,
                                     TableScanOptions options,
                                     const std::atomic<bool> &stopRequested,
                                     TableCleanup &progress) {
  CO_RETURN_ON_ERROR(validateTableId(table));
  CO_RETURN_ON_ERROR(validateTableConfig(config));
  CO_RETURN_ON_ERROR(options.validate());
  if (options.pagesPerChain == 0) {
    co_return makeError(StatusCode::kInvalidArg, "Sliced table cleanup requires positive pagesPerChain");
  }
  if (progress.table.is_nil()) {
    progress.table = table;
  } else if (progress.table != table) {
    co_return makeError(StatusCode::kInvalidArg, "Cleanup progress belongs to another table");
  }
  using Phase = TableCleanup::Phase;
  using Kind = TableCleanup::Kind;
  if (progress.phase == Phase::kDone) {
    co_return true;
  }
  const auto deadline = Deadline::fromTimeout(options.timeoutUs);
  const auto user = makeUserInfo();
  CO_RETURN_ON_ERROR(nextDeadline(deadline, stopRequested));

  if (progress.ranges.empty()) {
    if (progress.phase == Phase::kRemoveHdd || progress.phase == Phase::kVerifyEmpty) {
      // Refresh HDD routing before building remove/verify ranges so expanded chain table versions cannot be missed.
      CO_RETURN_ON_ERROR(co_await chunkStore_->mgmtdClient().refreshRoutingInfo(/*force=*/false, "blob_kv_cleanup"));
      auto chains = chunkStore_->allVersionChains(config.chunk_chain_table_id());
      CO_RETURN_ON_ERROR(chains);
      for (auto chain : *chains) {
        progress.ranges.push_back({.chain = chain, .kind = Kind::kHdd});
      }
    }
    if (progress.phase == Phase::kRemoveSsd || progress.phase == Phase::kVerifyEmpty) {
      for (auto kind : {Kind::kPending, Kind::kMeta, Kind::kCandidate}) {
        for (auto chain : keyStore_->chains()) {
          progress.ranges.push_back({.chain = chain, .kind = kind});
        }
      }
    }
    if (progress.phase == Phase::kVerifyEmpty) {
      progress.remainingHddBlobs = 0;
      progress.remainingSsdChunks = 0;
    }
  }

  struct SsdPageResult {
    uint64_t found = 0;
    uint64_t removed = 0;
    std::optional<ChunkId> nextEnd{};
  };
  struct RangeCounts {
    uint64_t hddRemoved = 0;
    uint64_t ssdRemoved = 0;
    uint64_t remainingHdd = 0;
    uint64_t remainingSsd = 0;
  };
  const auto scanSsdPage =
      [&](flat::ChainId chain, const ChunkId &begin, const ChunkId &end, bool remove) -> CoTryTask<SsdPageResult> {
    auto listDeadline = nextDeadline(deadline, stopRequested);
    CO_RETURN_ON_ERROR(listDeadline);
    KeyStore::ListOp op{.chainId = chain, .chunkIdBegin = begin, .chunkIdEnd = end, .maxResults = options.pageSize};
    CO_RETURN_ON_ERROR(co_await keyStore_->listChunks({&op, 1}, user, *listDeadline));
    if (!op.status) {
      co_return makeError(std::move(op.status));
    }
    CO_RETURN_ON_ERROR(validateScanPage(op.results, op.moreChunksInRange, begin, end));
    SsdPageResult out{.found = op.results.size()};
    if (op.moreChunksInRange) {
      out.nextEnd = op.results.back().chunkId;
    }
    if (remove && !op.results.empty()) {
      auto removeDeadline = nextDeadline(deadline, stopRequested);
      CO_RETURN_ON_ERROR(removeDeadline);
      std::vector<KeyStore::RemoveOp> removeOps;
      removeOps.reserve(op.results.size());
      for (auto &meta : op.results) {
        removeOps.push_back({.chunkId = std::move(meta.chunkId), .result = Status::OK});
      }
      CO_RETURN_ON_ERROR(co_await keyStore_->batchRemove(table, removeOps, user, *removeDeadline));
      for (auto &rm : removeOps) {
        if (!rm.result) {
          co_return makeError(std::move(rm.result));
        }
        out.removed += rm.numRemoved;
      }
    }
    co_return out;
  };

  const auto processRange = [&](TableCleanup::Range &range, RangeCounts &counts) -> CoTryTask<void> {
    if (progress.phase == Phase::kRemoveHdd) {
      for (uint32_t pages = 0; pages < options.pagesPerChain; ++pages) {
        auto rpcDeadline = nextDeadline(deadline, stopRequested);
        CO_RETURN_ON_ERROR(rpcDeadline);
        auto page = co_await chunkStore_->removeTableBlobs(table, range.chain, options.pageSize, user, *rpcDeadline);
        CO_RETURN_ON_ERROR(page);
        if (page->more && page->numRemoved == 0) {
          co_return makeError(StatusCode::kUnknown, "HDD remove reported more blobs without removing one");
        }
        counts.hddRemoved += page->numRemoved;
        recordPurgeItems(table, page->numRemoved, 0);
        recordMaintenanceProgress(table, kPurgeWork);
        if (!page->more) {
          range.cursor.done = true;
          break;
        }
      }
      co_return Void{};
    }

    if (progress.phase == Phase::kRemoveSsd) {
      const auto [begin, tableEnd] = keyBounds(table, range.kind);
      for (uint32_t pages = 0; pages < options.pagesPerChain; ++pages) {
        CO_RETURN_ON_ERROR(range.cursor.validateRange(begin, tableEnd));
        auto page = co_await scanSsdPage(range.chain, begin, range.cursor.end.value_or(tableEnd), /*remove=*/true);
        CO_RETURN_ON_ERROR(page);
        counts.ssdRemoved += page->removed;
        range.cursor.done = !page->nextEnd;
        range.cursor.end = std::move(page->nextEnd);
        recordPurgeItems(table, 0, page->removed);
        recordMaintenanceProgress(table, kPurgeWork);
        if (range.cursor.done) {
          break;
        }
      }
      co_return Void{};
    }

    if (range.kind == Kind::kHdd) {
      auto rpcDeadline = nextDeadline(deadline, stopRequested);
      CO_RETURN_ON_ERROR(rpcDeadline);
      auto page =
          co_await chunkStore_->listTableBlobs(table, range.chain, std::nullopt, options.pageSize, user, *rpcDeadline);
      CO_RETURN_ON_ERROR(page);
      counts.remainingHdd = page->chunkMetaVec.size();
    } else {
      const auto [begin, tableEnd] = keyBounds(table, range.kind);
      auto page = co_await scanSsdPage(range.chain, begin, tableEnd, /*remove=*/false);
      CO_RETURN_ON_ERROR(page);
      counts.remainingSsd = page->found;
    }
    range.cursor.done = true;
    recordMaintenanceProgress(table, kPurgeWork);
    co_return Void{};
  };

  const auto runRange = [&](TableCleanup::Range &range, RangeCounts &counts) -> CoTryTask<void> {
    auto result = co_await processRange(range, counts);
    if (!result) {
      recordMaintenanceIssue(table, kPurgeWork, result.error());
      range.cursor.retryLater();
    }
    CO_RETURN_ON_ERROR_MSG_WRAP(result, "{} chain {}", range.kind == Kind::kHdd ? "HDD" : "SSD", range.chain);
    co_return Void{};
  };

  const auto selected = selectScanChains(progress.ranges, options, &TableCleanup::Range::cursor);
  std::vector<RangeCounts> counts(selected.size());
  std::vector<CoTryTask<void>> tasks;
  tasks.reserve(selected.size());
  for (size_t i = 0; i < selected.size(); ++i) {
    tasks.push_back(runRange(progress.ranges[selected[i]], counts[i]));
  }
  auto parts = co_await folly::coro::collectAllWindowed(std::move(tasks), options.chainConcurrency);
  for (const auto &partCounts : counts) {
    progress.hddBlobsRemoved += partCounts.hddRemoved;
    progress.ssdChunksRemoved += partCounts.ssdRemoved;
    progress.remainingHddBlobs += partCounts.remainingHdd;
    progress.remainingSsdChunks += partCounts.remainingSsd;
  }
  for (const auto &part : parts) {
    CO_RETURN_ON_ERROR(part);
  }
  if (stopRequested.load(std::memory_order_relaxed)) {
    co_return makeError(StatusCode::kInterrupted);
  }
  if (std::all_of(progress.ranges.begin(), progress.ranges.end(), [](const auto &r) { return r.cursor.done; })) {
    progress.ranges.clear();
    progress.phase = progress.phase == Phase::kRemoveHdd   ? Phase::kRemoveSsd
                     : progress.phase == Phase::kRemoveSsd ? Phase::kVerifyEmpty
                                                           : Phase::kDone;
  }
  co_return progress.phase == Phase::kDone;
}

}  // namespace hf3fs::blob_kv
