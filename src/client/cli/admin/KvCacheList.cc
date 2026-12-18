#include "KvCacheList.h"

#include <algorithm>
#include <folly/ScopeGuard.h>
#include <folly/dynamic.h>
#include <folly/json.h>
#include <folly/logging/xlog.h>
#include <random>
#include <string>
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
  argparse::ArgumentParser parser("kvcache-list");
  parser.add_argument("--table").required().help("table name");
  parser.add_argument("--chain-id").scan<'u', flat::ChainId::UnderlyingType>().help("specific chain ID (omit for all)");
  parser.add_argument("--prefix").default_value(std::string{}).help("filter keys by prefix");
  parser.add_argument("--limit").default_value(uint32_t{100}).scan<'u', uint32_t>().help("max results (default 100)");
  parser.add_argument("--json").default_value(false).implicit_value(true).help(
      "output in JSON format (one object per line)");
  parser.add_argument("--timeout").default_value(uint64_t{0}).scan<'u', uint64_t>().help("timeout in microseconds");
  return parser;
}

CoTryTask<Dispatcher::OutputTable> handle(IEnv &ienv,
                                          const argparse::ArgumentParser &parser,
                                          const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  Dispatcher::OutputTable table;

  auto tableName = parser.get<std::string>("--table");
  auto prefix = parser.get<std::string>("--prefix");
  auto limit = parser.get<uint32_t>("--limit");
  auto jsonMode = parser.get<bool>("--json");
  auto timeout_us = parser.get<uint64_t>("--timeout");
  std::optional<uint64_t> timeout = timeout_us > 0 ? std::optional(timeout_us) : std::nullopt;

  // Create client.
  auto clientResult = createKvClient(env, tableName);
  CO_RETURN_AND_LOG_ON_ERROR(clientResult);
  auto &kvClient = *clientResult;

  // Get table config for chain mapper.
  auto tcResult = kvClient->getTableConfig(tableName);
  CO_RETURN_AND_LOG_ON_ERROR(tcResult);
  auto &tc = **tcResult;

  // Get all CR chain IDs for expected-chain computation.
  auto allChainsResult = kvClient->getAllCRChainIds(tableName);
  CO_RETURN_AND_LOG_ON_ERROR(allChainsResult);
  auto &allCRChains = *allChainsResult;

  // Determine chains to scan.
  std::optional<flat::ChainId> chainIdOpt;
  if (auto v = parser.present<flat::ChainId::UnderlyingType>("--chain-id"); v.has_value()) {
    chainIdOpt = flat::ChainId(*v);
  }
  auto chainsResult = resolveChains(*kvClient, tableName, chainIdOpt);
  CO_RETURN_AND_LOG_ON_ERROR(chainsResult);
  auto &chains = *chainsResult;

  // Shuffle chain scan order to avoid bias toward low-ID chains when --limit is used.
  if (!chainIdOpt) {
    std::random_device rd;
    std::mt19937 g(rd());
    std::shuffle(chains.begin(), chains.end(), g);
  }

  uint32_t totalOutput = 0;

  if (!jsonMode) {
    // Collect entries for aligned output.
    struct DisplayEntry {
      std::string blobKey;
      std::string type;
      uint64_t length;
      uint64_t chainId;
      std::string match;    // "Y" when chains match, else expected chain ID
      std::string ecGroup;  // "-" / "impl" / "g{id}(k+m)[+]"
      std::string ecMatch;  // "Y" / new-write target group id / "N" / "-" / "ERR"
      uint64_t accessCount;
    };
    std::vector<DisplayEntry> entries;

    for (auto chainId : chains) {
      if (totalOutput >= limit) break;
      std::optional<kvcache::ListCursor> cursor;
      while (totalOutput < limit) {
        auto batchLimit = std::min(uint32_t{1000}, limit - totalOutput);
        auto listResult = co_await kvClient->listBlobs(tableName, chainId, cursor, batchLimit, {}, timeout);
        if (listResult.hasError()) {
          XLOGF(WARN, "listBlobs failed on chain {}: {}", chainId.toUnderType(), listResult.error());
          break;
        }
        auto &blobList = *listResult;
        for (auto &blob : blobList.blobs) {
          if (totalOutput >= limit) break;
          if (!prefix.empty() && !blob.key.key.starts_with(prefix)) continue;
          auto &meta = blob.meta;
          auto selResult = tc.chain_mapper->getCRChain(tableName, blob.key, allCRChains, tc.chains_per_tree);
          auto expChainId = selResult ? selResult->chainId.toUnderType() : 0;
          auto chainMatch = selResult && selResult->chainId == chainId;
          auto ec = summarizeBlobEc(tc, blob.key.key, selResult ? selResult->index : 0, meta);
          std::string ecMatchStr;
          if (!ec.placementError.empty()) {
            ecMatchStr = "ERR";
          } else if (ec.match == KvBlobEcSummary::Match::Yes) {
            ecMatchStr = "Y";
          } else if (ec.match == KvBlobEcSummary::Match::NotApplicable) {
            ecMatchStr = "-";
          } else {  // Match::No
            ecMatchStr = ec.hasDeterministicGroup ? fmt::format("{}", ec.expectedGroupId) : "N";
          }
          entries.push_back({
              .blobKey = fmt::format("{}", blob.key),
              .type = meta.storageType == kvcache::StorageType::CR ? "CR" : "EC",
              .length = meta.length,
              .chainId = chainId.toUnderType(),
              .match = chainMatch ? "Y" : fmt::format("{}", expChainId),
              .ecGroup = ec.actualLabel(),
              .ecMatch = ecMatchStr,
              .accessCount = meta.accessCount,
          });
          totalOutput++;
        }
        if (blobList.nextCursor) {
          cursor = std::move(blobList.nextCursor);
        } else {
          break;
        }
      }
    }

    fmt::println(
        "EC_NEW_WRITE compares current new-write policy only; historical placement may differ. A number is the "
        "different new-write target group. ERR means selection "
        "failed.");

    // Compute dynamic column width.
    size_t bkW = 8;  // header width: "BLOB_KEY"
    for (auto &e : entries) {
      bkW = std::max(bkW, e.blobKey.size());
    }

    fmt::println("{:<{}}  {:>4}  {:>10}  {:>12}  {:>8}  {:>10}  {:>12}  {:>8}",
                 "BLOB_KEY",
                 bkW,
                 "TYPE",
                 "LENGTH",
                 "CHAIN_ID",
                 "MATCH",
                 "EC_GROUP",
                 "EC_NEW_WRITE",
                 "ACCESS#");
    for (auto &e : entries) {
      fmt::println("{:<{}}  {:>4}  {:>10}  {:>12}  {:>8}  {:>10}  {:>12}  {:>8}",
                   e.blobKey,
                   bkW,
                   e.type,
                   e.length,
                   e.chainId,
                   e.match,
                   e.ecGroup,
                   e.ecMatch,
                   e.accessCount);
    }
  } else {
    for (auto chainId : chains) {
      if (totalOutput >= limit) break;
      std::optional<kvcache::ListCursor> cursor;
      while (totalOutput < limit) {
        auto batchLimit = std::min(uint32_t{1000}, limit - totalOutput);
        auto listResult = co_await kvClient->listBlobs(tableName, chainId, cursor, batchLimit, {}, timeout);
        if (listResult.hasError()) {
          XLOGF(WARN, "listBlobs failed on chain {}: {}", chainId.toUnderType(), listResult.error());
          break;
        }
        auto &blobList = *listResult;
        for (auto &blob : blobList.blobs) {
          if (totalOutput >= limit) break;
          if (!prefix.empty() && !blob.key.key.starts_with(prefix)) continue;
          auto &meta = blob.meta;
          auto selResult = tc.chain_mapper->getCRChain(tableName, blob.key, allCRChains, tc.chains_per_tree);
          auto ec = summarizeBlobEc(tc, blob.key.key, selResult ? selResult->index : 0, meta);
          folly::dynamic obj = folly::dynamic::object();
          obj["blobKey"] = fmt::format("{}", blob.key);
          obj["storageType"] = meta.storageType == kvcache::StorageType::CR ? "CR" : "EC";
          obj["length"] = meta.length;
          obj["checksum"] = fmt::format("0x{:08x}", meta.checksum);
          obj["etag"] = fmt::format("{}", meta.etag);
          obj["createTime"] = fmt::format("{}", meta.createTime);
          obj["accessTimestamp"] = fmt::format("{}", meta.accessTimestamp);
          obj["accessCount"] = meta.accessCount;
          obj["chainId"] = chainId.toUnderType();
          obj["expectedChainId"] = selResult ? selResult->chainId.toUnderType() : 0;
          obj["chainMatch"] = selResult && selResult->chainId == chainId;
          obj["ecMode"] = ec.mode == KvBlobEcSummary::Mode::CR         ? "cr"
                          : ec.mode == KvBlobEcSummary::Mode::Implicit ? "implicit"
                                                                       : "per-blob";
          if (ec.mode == KvBlobEcSummary::Mode::PerBlob) {
            folly::dynamic groups = folly::dynamic::array();
            for (auto &g : meta.ec_groups) {
              folly::dynamic go = folly::dynamic::object();
              go["ecChainTable"] = g.ecChainTable.value;
              go["ecChainTableVer"] = g.ecChainTableVer.value;
              go["ecGroupId"] = g.ecGroupId.value;
              go["dataFragments"] = static_cast<uint32_t>(g.ecDataFragments);
              go["parityFragments"] = static_cast<uint32_t>(g.ecParityFragments);
              go["ecOffset"] = static_cast<uint32_t>(g.ecOffset);
              go["encoding"] = encodingTypeName(g.ecEncoding);
              groups.push_back(std::move(go));
            }
            obj["ecGroups"] = std::move(groups);
          }
          if (!ec.placementError.empty()) obj["ecPlacementError"] = ec.placementError;
          if (ec.hasDeterministicGroup) {
            obj["newWriteEcGroupId"] = ec.expectedGroupId;
          }
          if (ec.match != KvBlobEcSummary::Match::NotApplicable) {
            obj["matchesNewWritePolicy"] = ec.match == KvBlobEcSummary::Match::Yes;
          }
          if (!meta.parentKey.empty()) {
            obj["parentKey"] = displayKey(meta.parentKey);
          }
          fmt::println("{}", folly::toJson(obj));
          totalOutput++;
        }
        if (blobList.nextCursor) {
          cursor = std::move(blobList.nextCursor);
        } else {
          break;
        }
      }
    }
  }

  fmt::println("\n--- {} blobs listed across {} chains ---", totalOutput, chains.size());

  co_return table;
}

}  // namespace

CoTryTask<void> registerKvCacheListHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handle);
}

}  // namespace hf3fs::client::cli
