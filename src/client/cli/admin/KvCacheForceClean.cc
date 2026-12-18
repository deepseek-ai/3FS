#include "KvCacheForceClean.h"

#include <atomic>
#include <folly/ScopeGuard.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <folly/executors/thread_factory/NamedThreadFactory.h>
#include <folly/futures/Future.h>
#include <folly/logging/xlog.h>
#include <string>
#include <thread>
#include <vector>

#include "AdminEnv.h"
#include "KvCacheAdminUtils.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "client/kvcache/KvCacheClient.h"
#include "common/utils/Result.h"
#include "fmt/core.h"

namespace hf3fs::client::cli {
namespace {

auto getParser() {
  argparse::ArgumentParser parser("kvcache-force-clean");
  parser.add_argument("--table").required().help("table name");
  parser.add_argument("--prefix").default_value(std::string{}).help("only delete keys with this prefix");
  parser.add_argument("--chain-id")
      .scan<'u', flat::ChainId::UnderlyingType>()
      .help("only clean this chain (omit for all)");
  parser.add_argument("--coroutines").default_value(uint32_t{1}).scan<'u', uint32_t>().help("concurrent coroutines");
  parser.add_argument("--threads").default_value(uint32_t{4}).scan<'u', uint32_t>().help("thread pool size");
  parser.add_argument("--timeout").default_value(uint64_t{0}).scan<'u', uint64_t>().help("timeout in microseconds");
  parser.add_argument("--dry-run").default_value(false).implicit_value(true).help("count blobs without deleting");
  parser.add_argument("--yes").default_value(false).implicit_value(true).help("skip confirmation prompt");
  return parser;
}

/// Process a single chain: list + remove blobs matching prefix.
CoTryTask<Void> cleanChain(kvcache::KvCacheClient &client,
                           ICommonMgmtdClient &mgmtdClient,
                           const std::string &tableName,
                           flat::ChainId chainId,
                           const std::string &prefix,
                           bool dryRun,
                           std::optional<uint64_t> timeout,
                           std::atomic<size_t> &failedChains,
                           std::atomic<size_t> &totalListed,
                           std::atomic<size_t> &conditionalDeleted,
                           std::atomic<size_t> &forceDeleted,
                           std::atomic<size_t> &totalFailed) {
  std::optional<kvcache::ListCursor> cursor;

  while (true) {
    // Re-read the background-refreshed snapshot on each page to follow serving target changes during long cleanups.
    auto routingInfo = mgmtdClient.getRoutingInfo();
    if (!routingInfo || !routingInfo->raw()) {
      co_return makeError(StorageClientCode::kRoutingError, "routing info not ready");
    }
    auto *chainInfo = routingInfo->raw()->getChain(chainId);
    if (!chainInfo) {
      XLOGF(WARN, "force-clean: chain {} not found in routing info", chainId);
      ++failedChains;
      co_return Void{};
    }
    std::vector<flat::TargetId> targetIds;
    for (const auto &target : chainInfo->targets) {
      if (target.publicState == flat::PublicTargetState::SERVING) {
        targetIds.push_back(target.targetId);
      }
    }
    if (targetIds.empty()) {
      XLOGF(WARN, "force-clean: chain {} has no serving targets", chainId);
      ++failedChains;
      co_return Void{};
    }

    // Listing all serving targets merges the maximum timestamp from successful responses,
    // reducing stale-timestamp rejections of conditional removal on a best-effort basis.
    // Conditional removal failures fall back to force removal.
    auto listResult = co_await client.listBlobs(tableName, chainId, cursor, 1000, std::move(targetIds), timeout);
    if (listResult.hasError()) {
      XLOGF(WARN, "force-clean: listBlobs failed on chain {}: {}", chainId.toUnderType(), listResult.error());
      ++failedChains;
      co_return Void{};
    }

    auto &blobList = *listResult;

    // Filter by prefix.
    std::vector<kvcache::KvBlobInfo> toRemove;
    toRemove.reserve(blobList.blobs.size());
    for (auto &blob : blobList.blobs) {
      if (prefix.empty() || blob.key.key.starts_with(prefix)) {
        toRemove.push_back(std::move(blob));
      }
    }
    totalListed += toRemove.size();

    if (!dryRun && !toRemove.empty()) {
      auto removeResults = co_await client.remove(tableName, std::span(toRemove), timeout);
      std::vector<kvcache::KvBlobKey> forceKeys;
      for (size_t i = 0; i < removeResults.size(); i++) {
        if (removeResults[i].hasError()) {
          forceKeys.push_back(toRemove[i].key);
        } else {
          conditionalDeleted++;
        }
      }
      if (!forceKeys.empty()) {
        // Conditional remove failed (stale version) — try force remove.
        auto forceResults = co_await client.remove(tableName, std::span(forceKeys), timeout);
        for (size_t i = 0; i < forceResults.size(); i++) {
          if (forceResults[i].hasError()) {
            XLOGF(WARN, "force-clean: failed to remove key={}: {}", forceKeys[i].key, forceResults[i].error());
            totalFailed++;
          } else {
            forceDeleted++;
          }
        }
      }
    }

    if (blobList.nextCursor) {
      cursor = std::move(blobList.nextCursor);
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

  auto tableName = parser.get<std::string>("--table");
  auto prefix = parser.get<std::string>("--prefix");
  auto coroutines = parser.get<uint32_t>("--coroutines");
  auto threads = parser.get<uint32_t>("--threads");
  auto timeout_us = parser.get<uint64_t>("--timeout");
  auto dryRun = parser.get<bool>("--dry-run");
  auto yes = parser.get<bool>("--yes");
  std::optional<uint64_t> timeout = timeout_us > 0 ? std::optional(timeout_us) : std::nullopt;

  if (coroutines == 0 || threads == 0) {
    co_return makeError(StatusCode::kInvalidArg, "--coroutines, --threads must be > 0");
  }

  // Create client.
  auto clientResult = createKvClient(env, tableName);
  CO_RETURN_AND_LOG_ON_ERROR(clientResult);
  auto &kvClient = *clientResult;

  auto mgmtdClient = env.mgmtdClientGetter();
  CO_RETURN_AND_LOG_ON_ERROR(co_await mgmtdClient->refreshRoutingInfo(/*force=*/true));

  // Determine chains to clean.
  std::optional<flat::ChainId> chainIdOpt;
  if (auto v = parser.present<flat::ChainId::UnderlyingType>("--chain-id"); v.has_value()) {
    chainIdOpt = flat::ChainId(*v);
  }
  auto chainsResult = resolveChains(*kvClient, tableName, chainIdOpt);
  CO_RETURN_AND_LOG_ON_ERROR(chainsResult);
  auto &chains = *chainsResult;

  fmt::println("kvcache-force-clean: table={}, prefix='{}', chains={}, coroutines={}, threads={}, dry_run={}",
               tableName,
               prefix,
               chains.size(),
               coroutines,
               threads,
               dryRun ? "true" : "false");

  if (!yes && !dryRun) {
    fmt::print("WARNING: This will permanently delete blobs from table '{}'. Type 'yes' to confirm: ", tableName);
    fflush(stdout);
    std::string confirm;
    std::getline(std::cin, confirm);
    if (confirm != "yes") {
      fmt::println("Aborted.");
      co_return table;
    }
  }

  std::atomic<size_t> failedChains{0};
  std::atomic<size_t> totalListed{0};
  std::atomic<size_t> conditionalDeleted{0};
  std::atomic<size_t> forceDeleted{0};
  std::atomic<size_t> totalFailed{0};

  // Create thread pool for concurrent work.
  auto threadFactory = std::make_shared<folly::NamedThreadFactory>("KvClean");
  auto executor =
      std::make_unique<folly::CPUThreadPoolExecutor>(std::make_pair(threads, threads), std::move(threadFactory));

  // Distribute chains across coroutines.
  std::vector<folly::SemiFuture<folly::Unit>> futures;
  std::vector<std::optional<Status>> workerErrors(coroutines);

  for (uint32_t w = 0; w < coroutines; ++w) {
    futures.push_back(folly::coro::co_invoke([&, w]() -> folly::coro::Task<void> {
                        auto result = co_await folly::coro::co_invoke([&, w]() -> CoTryTask<Void> {
                          for (size_t i = w; i < chains.size(); i += coroutines) {
                            CO_RETURN_AND_LOG_ON_ERROR(co_await cleanChain(*kvClient,
                                                                           *mgmtdClient,
                                                                           tableName,
                                                                           chains[i],
                                                                           prefix,
                                                                           dryRun,
                                                                           timeout,
                                                                           failedChains,
                                                                           totalListed,
                                                                           conditionalDeleted,
                                                                           forceDeleted,
                                                                           totalFailed));
                          }
                          co_return Void{};
                        });
                        if (result.hasError()) {
                          workerErrors[w] = result.error();
                        }
                      })
                          .scheduleOn(executor.get())
                          .start());
  }

  for (auto &f : futures) {
    std::move(f).get();
  }

  std::optional<Status> firstError;
  for (size_t i = 0; i < workerErrors.size(); ++i) {
    if (workerErrors[i].has_value()) {
      XLOGF(ERR, "worker #{} failed: {}", i, *workerErrors[i]);
      if (!firstError.has_value()) {
        firstError = std::move(*workerErrors[i]);
      }
    }
  }

  if (dryRun) {
    fmt::println("\n--- dry-run: {} failed chains, {} blobs would be deleted ---",
                 failedChains.load(),
                 totalListed.load());
  } else {
    const auto conditional = conditionalDeleted.load();
    const auto forced = forceDeleted.load();
    fmt::println("\n--- {} failed chains, {} listed, {} conditional deleted, {} force deleted, {} failed ---",
                 failedChains.load(),
                 totalListed.load(),
                 conditional,
                 forced,
                 totalFailed.load());
  }

  if (firstError.has_value()) {
    co_return makeError(std::move(*firstError));
  }

  co_return table;
}

}  // namespace

CoTryTask<void> registerKvCacheForceCleanHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handle);
}

}  // namespace hf3fs::client::cli
