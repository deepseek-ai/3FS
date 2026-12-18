#include "KvCacheHotspot.h"

#include <algorithm>
#include <folly/dynamic.h>
#include <folly/json.h>
#include <folly/logging/xlog.h>
#include <fstream>
#include <string>
#include <unordered_map>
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
  argparse::ArgumentParser parser("kvcache-hotspot");
  parser.add_argument("--table").required().help("table name");
  parser.add_argument("--chain-id").scan<'u', flat::ChainId::UnderlyingType>().help("specific chain ID (omit for all)");
  parser.add_argument("--top")
      .default_value(uint32_t{20})
      .scan<'u', uint32_t>()
      .help("top N roots to display (default 20)");
  parser.add_argument("--sample-size")
      .default_value(uint32_t{10000})
      .scan<'u', uint32_t>()
      .help("number of blobs to sample per chain (default 10000, 0 = full scan)");
  parser.add_argument("--per-chain")
      .default_value(false)
      .implicit_value(true)
      .help("show hotspot roots per chain (default: aggregate across all chains)");
  parser.add_argument("--json").default_value(false).implicit_value(true).help("output in JSON format");
  parser.add_argument("--jsonl").default_value(std::string{}).help("write per-chain JSONL to file");
  parser.add_argument("--timeout").default_value(uint64_t{0}).scan<'u', uint64_t>().help("timeout in microseconds");
  return parser;
}

void displayTopRoots(const std::unordered_map<std::string, uint64_t> &rootCounts,
                     uint64_t totalSampled,
                     uint32_t topN,
                     bool jsonMode,
                     std::optional<flat::ChainId> chainId = std::nullopt) {
  std::vector<std::pair<std::string, uint64_t>> rootVec(rootCounts.begin(), rootCounts.end());
  std::sort(rootVec.begin(), rootVec.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
  auto displayCount = std::min(static_cast<size_t>(topN), rootVec.size());

  if (!jsonMode) {
    if (chainId) {
      fmt::println("=== Chain {} ({} blobs, {} unique roots) ===",
                   chainId->toUnderType(),
                   totalSampled,
                   rootCounts.size());
    }

    size_t rootW = 4;
    for (size_t i = 0; i < displayCount; i++) {
      rootW = std::max(rootW, displayKey(rootVec[i].first).size());
    }

    auto indent = chainId ? "  " : "";
    fmt::println("{}{:<{}}  {:>10}  {:>6}", indent, "ROOT", rootW, "BLOB_COUNT", "PCT");
    for (size_t i = 0; i < displayCount; i++) {
      auto pct = 100.0 * rootVec[i].second / totalSampled;
      fmt::println("{}{:<{}}  {:>10}  {:>5.1f}%", indent, displayKey(rootVec[i].first), rootW, rootVec[i].second, pct);
    }
    fmt::println("");
  } else {
    for (size_t i = 0; i < displayCount; i++) {
      folly::dynamic obj = folly::dynamic::object();
      if (chainId) {
        obj["chainId"] = chainId->toUnderType();
      }
      obj["root"] = displayKey(rootVec[i].first);
      obj["blobCount"] = rootVec[i].second;
      obj["totalBlobs"] = totalSampled;
      obj["rank"] = i + 1;
      fmt::println("{}", folly::toJson(obj));
    }
  }
}

void writeChainJsonl(std::ofstream &out,
                     flat::ChainId chainId,
                     uint32_t chainSampled,
                     const std::unordered_map<std::string, uint64_t> &rootCounts) {
  folly::dynamic obj = folly::dynamic::object();
  obj["chainId"] = chainId.toUnderType();
  obj["totalBlobs"] = chainSampled;
  obj["uniqueRoots"] = rootCounts.size();

  folly::dynamic roots = folly::dynamic::array();
  std::vector<std::pair<std::string, uint64_t>> rootVec(rootCounts.begin(), rootCounts.end());
  std::sort(rootVec.begin(), rootVec.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
  for (auto &[root, count] : rootVec) {
    roots.push_back(folly::dynamic::object("root", displayKey(root))("blobCount", count));
  }
  obj["roots"] = std::move(roots);

  out << folly::toJson(obj) << "\n";
}

CoTryTask<Dispatcher::OutputTable> handle(IEnv &ienv,
                                          const argparse::ArgumentParser &parser,
                                          const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  Dispatcher::OutputTable table;

  const auto &tableName = parser.get<std::string>("--table");
  auto topN = parser.get<uint32_t>("--top");
  auto sampleSize = parser.get<uint32_t>("--sample-size");
  auto perChain = parser.get<bool>("--per-chain");
  auto jsonMode = parser.get<bool>("--json");
  auto jsonlPath = parser.get<std::string>("--jsonl");
  auto timeout_us = parser.get<uint64_t>("--timeout");
  std::optional<uint64_t> timeout = timeout_us > 0 ? std::optional(timeout_us) : std::nullopt;

  // Open JSONL output file if requested.
  std::ofstream jsonlFile;
  if (!jsonlPath.empty()) {
    jsonlFile.open(jsonlPath, std::ios::out | std::ios::trunc);
    if (!jsonlFile) {
      co_return makeError(StatusCode::kInvalidArg, fmt::format("failed to open jsonl file: {}", jsonlPath));
    }
  }

  // Create client.
  auto clientResult = createKvClient(env, tableName);
  CO_RETURN_AND_LOG_ON_ERROR(clientResult);
  auto &kvClient = *clientResult;

  // Determine chains to scan.
  std::optional<flat::ChainId> chainIdOpt;
  if (auto v = parser.present<flat::ChainId::UnderlyingType>("--chain-id"); v.has_value()) {
    chainIdOpt = flat::ChainId(*v);
  }
  auto chainsResult = resolveChains(*kvClient, tableName, chainIdOpt);
  CO_RETURN_AND_LOG_ON_ERROR(chainsResult);
  auto &chains = *chainsResult;

  uint64_t totalBlobs = 0;
  uint64_t totalChains = 0;
  std::unordered_map<std::string, uint64_t> globalRootCounts;

  for (auto chainId : chains) {
    std::unordered_map<std::string, uint64_t> chainRootCounts;
    uint32_t chainSampled = 0;
    std::optional<kvcache::ListCursor> cursor;
    while (true) {
      uint32_t batchLimit = 1000;
      if (sampleSize > 0) {
        auto remaining = sampleSize - chainSampled;
        if (remaining == 0) break;
        batchLimit = std::min(batchLimit, remaining);
      }
      auto listResult = co_await kvClient->listBlobs(tableName, chainId, cursor, batchLimit, {}, timeout);
      if (listResult.hasError()) {
        XLOGF(WARN, "listBlobs failed on chain {}: {}", chainId.toUnderType(), listResult.error());
        break;
      }
      auto &blobList = *listResult;
      for (auto &blob : blobList.blobs) {
        chainRootCounts[blob.key.root]++;
        chainSampled++;
      }
      if (blobList.nextCursor) {
        cursor = std::move(blobList.nextCursor);
      } else {
        break;
      }
    }

    if (chainSampled == 0) continue;

    totalBlobs += chainSampled;
    totalChains++;

    // Write JSONL (per-chain, all roots, independent of display mode).
    if (jsonlFile.is_open()) {
      writeChainJsonl(jsonlFile, chainId, chainSampled, chainRootCounts);
    }

    if (perChain) {
      displayTopRoots(chainRootCounts, chainSampled, topN, jsonMode, chainId);
    } else {
      for (auto &[root, count] : chainRootCounts) {
        globalRootCounts[root] += count;
      }
    }
  }

  if (!perChain) {
    displayTopRoots(globalRootCounts, totalBlobs, topN, jsonMode);
  }

  fmt::println("--- {} blobs sampled across {}/{} chains{} ---",
               totalBlobs,
               totalChains,
               chains.size(),
               sampleSize > 0 ? fmt::format(", sample-size={}/chain", sampleSize) : "");

  if (jsonlFile.is_open()) {
    jsonlFile.close();
    fmt::println("JSONL written to: {}", jsonlPath);
  }

  co_return table;
}

}  // namespace

CoTryTask<void> registerKvCacheHotspotHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handle);
}

}  // namespace hf3fs::client::cli
