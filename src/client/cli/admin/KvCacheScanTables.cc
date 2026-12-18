#include "KvCacheScanTables.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <folly/String.h>
#include <folly/dynamic.h>
#include <folly/json.h>
#include <memory>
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
  argparse::ArgumentParser parser("kvcache-scan-tables");
  parser.add_argument("--all-chains")
      .default_value(false)
      .implicit_value(true)
      .help("scan every chain in the current routing information");
  parser.add_argument("--chain-id").scan<'u', flat::ChainId::UnderlyingType>().help("scan one chain");
  parser.add_argument("--batch")
      .default_value(uint32_t{1000})
      .scan<'u', uint32_t>()
      .help("maximum blobs per page (default 1000); the full scan has no result limit");
  parser.add_argument("--output").required().help("new JSONL output file, one unknown-table blob per line");
  parser.add_argument("--timeout")
      .default_value(uint64_t{0})
      .scan<'u', uint64_t>()
      .help("timeout per page in microseconds (0 uses the client default)");
  return parser;
}

folly::dynamic blobToJson(flat::ChainId chainId, const kvcache::KvUnknownTableBlobInfo &entry) {
  const auto &blob = entry.blob;
  const auto &meta = blob.meta;
  folly::dynamic obj = folly::dynamic::object();
  obj["chainId"] = chainId.toUnderType();
  obj["tableName"] = displayKey(entry.tableName);
  obj["tableNameHex"] = folly::hexlify(entry.tableName);
  obj["key"] = displayKey(blob.key.key);
  obj["keyHex"] = folly::hexlify(blob.key.key);
  obj["root"] = displayKey(blob.key.root);
  obj["rootHex"] = folly::hexlify(blob.key.root);
  obj["depth"] = blob.key.depth;
  obj["parentKey"] = displayKey(meta.parentKey);
  obj["parentKeyHex"] = folly::hexlify(meta.parentKey);
  obj["parentEtag"] = displayKey(meta.parentEtag);
  obj["parentEtagHex"] = folly::hexlify(meta.parentEtag);
  obj["storageType"] = meta.storageType == kvcache::StorageType::CR ? "CR" : "EC";
  obj["length"] = meta.length;
  obj["checksum"] = fmt::format("0x{:08x}", meta.checksum);
  obj["etag"] = fmt::format("{}", meta.etag);
  obj["createTime"] = fmt::format("{}", meta.createTime);
  obj["accessTimestamp"] = fmt::format("{}", meta.accessTimestamp);
  obj["accessCount"] = meta.accessCount;
  obj["implicitEncoding"] = encodingTypeName(meta.implicitEncoding);
  obj["implicitDataFragments"] = static_cast<uint32_t>(meta.implicitDataFragments);
  obj["implicitEcOffset"] = static_cast<uint32_t>(meta.implicitEcOffset);

  folly::dynamic groups = folly::dynamic::array();
  for (const auto &group : meta.ec_groups) {
    folly::dynamic g = folly::dynamic::object();
    g["ecChainTable"] = group.ecChainTable.value;
    g["ecChainTableVer"] = group.ecChainTableVer.value;
    g["ecGroupId"] = group.ecGroupId.value;
    g["dataFragments"] = static_cast<uint32_t>(group.ecDataFragments);
    g["parityFragments"] = static_cast<uint32_t>(group.ecParityFragments);
    g["ecOffset"] = static_cast<uint32_t>(group.ecOffset);
    g["encoding"] = encodingTypeName(group.ecEncoding);
    g["etag"] = fmt::format("{}", group.etag);
    groups.push_back(std::move(g));
  }
  obj["ecGroups"] = std::move(groups);

  folly::dynamic attrs = folly::dynamic::array();
  for (const auto &[key, value] : meta.userAttrs) {
    attrs.push_back(folly::dynamic::object("key", displayKey(key))("keyHex", folly::hexlify(key))(
        "value",
        displayKey(value))("valueHex", folly::hexlify(value)));
  }
  obj["userAttrs"] = std::move(attrs);
  return obj;
}

CoTryTask<Dispatcher::OutputTable> handle(IEnv &ienv,
                                          const argparse::ArgumentParser &parser,
                                          const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  const auto allChains = parser.get<bool>("--all-chains");
  const auto chainId = parser.present<flat::ChainId::UnderlyingType>("--chain-id");
  ENSURE_USAGE(allChains != chainId.has_value(), "specify exactly one of --all-chains and --chain-id");
  const auto batchSize = parser.get<uint32_t>("--batch");
  ENSURE_USAGE(batchSize > 0 && batchSize < UINT32_MAX, "--batch must be between 1 and UINT32_MAX - 1");
  const auto &outputPath = parser.get<std::string>("--output");
  ENSURE_USAGE(!outputPath.empty(), "--output must not be empty");
  const auto timeoutUs = parser.get<uint64_t>("--timeout");
  const std::optional<uint64_t> timeout = timeoutUs > 0 ? std::optional(timeoutUs) : std::nullopt;

  auto mgmtdClient = env.mgmtdClientGetter();
  CO_RETURN_ON_ERROR(co_await mgmtdClient->refreshRoutingInfo(/*force=*/true));
  auto routingInfo = mgmtdClient->getRoutingInfo();
  if (!routingInfo || !routingInfo->raw()) {
    co_return makeError(StorageClientCode::kRoutingError, "routing info not ready");
  }
  std::vector<flat::ChainId> chains;
  if (chainId) {
    if (!routingInfo->raw()->getChain(flat::ChainId(*chainId))) {
      co_return makeError(StatusCode::kInvalidArg, fmt::format("chain {} not found in routing info", *chainId));
    }
    chains.emplace_back(*chainId);
  } else {
    for (const auto &[id, info] : routingInfo->raw()->chains) chains.push_back(id);
    std::sort(chains.begin(), chains.end());
  }
  if (chains.empty()) {
    co_return makeError(StorageClientCode::kRoutingError, "routing info contains no chains to scan");
  }

  // The client excludes tables in its current configuration on every page.
  auto kvClient = env.kvCacheClientGetter();
  std::unique_ptr<FILE, decltype(&std::fclose)> output(std::fopen(outputPath.c_str(), "wx"), &std::fclose);
  if (!output) {
    co_return makeError(StatusCode::kIOError,
                        fmt::format("failed to create new output file {}: {}", outputPath, std::strerror(errno)));
  }

  uint64_t totalBlobs = 0;
  size_t completedChains = 0;
  for (auto id : chains) {
    std::optional<kvcache::ListCursor> cursor;
    do {
      auto result = co_await kvClient->listUnknownTableBlobs(id, cursor, batchSize, {}, timeout);
      if (!result) {
        co_return makeError(result.error().code(),
                            fmt::format("scan failed on chain {} after completing {}/{} chains; {} contains "
                                        "partial results: {}",
                                        id,
                                        completedChains,
                                        chains.size(),
                                        outputPath,
                                        result.error()));
      }
      for (const auto &entry : result->blobs) {
        auto line = folly::toJson(blobToJson(id, entry));
        line.push_back('\n');
        if (std::fwrite(line.data(), 1, line.size(), output.get()) != line.size()) {
          co_return makeError(
              StatusCode::kIOError,
              fmt::format("failed to write {}; output is incomplete: {}", outputPath, std::strerror(errno)));
        }
        ++totalBlobs;
      }
      // A page may contain no blobs and still have a continuation cursor.
      cursor = std::move(result->nextCursor);
    } while (cursor);
    ++completedChains;
  }
  if (std::fclose(output.release()) != 0) {
    co_return makeError(StatusCode::kIOError,
                        fmt::format("failed to finish {}; output is incomplete: {}", outputPath, std::strerror(errno)));
  }
  fmt::println(stderr,
               "Scanned all {} chains; wrote {} unknown-table blobs to {}.",
               completedChains,
               totalBlobs,
               outputPath);
  co_return Dispatcher::OutputTable{};
}

}  // namespace

CoTryTask<void> registerKvCacheScanTablesHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handle);
}

}  // namespace hf3fs::client::cli
