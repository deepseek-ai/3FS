#include <folly/Conv.h>

#include "AdminEnv.h"
#include "QueryChunk.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "client/storage/blob/Blob.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/serde/Serde.h"
#include "common/utils/RapidCsv.h"
#include "common/utils/Result.h"
#include "fbs/storage/Common.h"

namespace hf3fs::client::cli {
namespace {

auto getParser() {
  argparse::ArgumentParser parser("query-chunks");
  parser.add_argument("-c", "--chain-id")
      .nargs(argparse::nargs_pattern::any)
      .scan<'u', flat::ChainId::UnderlyingType>()
      .default_value(std::vector<flat::ChainId::UnderlyingType>{})
      .help("one or more chain ids to scan (alternative to --table-id)");
  parser.add_argument("-t", "--table-id")
      .scan<'u', uint32_t>()
      .help("scan every chain in this chain table (alternative to --chain-id)");
  parser.add_argument("-v", "--version").scan<'u', uint32_t>().help("chain table version (default: latest)");
  parser.add_argument("--begin")
      .default_value(std::string{})
      .help(
          "begin chunk id: hex, or semantic (e.g. 'Data inode=0x... chunk=N'); default: range start (all blobs, "
          "or all chunks with --raw)");
  parser.add_argument("--end").help("end chunk id, exclusive (same formats as --begin); default: range end");
  parser.add_argument("-b", "--batch-size").default_value(uint32_t{16}).scan<'u', uint32_t>();
  parser.add_argument("--raw").default_value(false).implicit_value(true).help(
      "bypass the blob layer and list raw chunks");
  return parser;
}

CoTryTask<Dispatcher::OutputTable> handleQueryChunks(IEnv &ienv,
                                                     const argparse::ArgumentParser &parser,
                                                     const Dispatcher::Args &args) {
  [[maybe_unused]] auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  Dispatcher::OutputTable table;

  auto batchSize = parser.get<uint32_t>("-b");
  auto raw = parser.get<bool>("--raw");

  // Listing is [begin, end). The blob layer accepts [0x00, 0x01). Raw mode uses a finite
  // historical upper bound of 256 FF bytes, which does not cover arbitrary longer FF-prefixed IDs.
  // An explicit --begin without --end keeps the mode's upper bound.
  auto [begin, end] = storage::client::blob::blobIdRange();
  if (raw) {
    begin = storage::ChunkId{};
    end = storage::ChunkId{std::string(256, '\xff')};
  }
  if (auto beginStr = parser.get<std::string>("--begin"); !beginStr.empty()) {
    auto beginResult = storage::ChunkId::fromVerboseString(beginStr);
    CO_RETURN_AND_LOG_ON_ERROR(beginResult);
    begin = *beginResult;
  }
  if (auto endStr = parser.present<std::string>("--end"); endStr.has_value()) {
    auto endResult = storage::ChunkId::fromVerboseString(*endStr);
    CO_RETURN_AND_LOG_ON_ERROR(endResult);
    end = *endResult;
  }

  // Resolve the set of chains to scan: either an explicit --chain-id list, or every chain in the
  // chain table named by --table-id (at --version, default latest).
  std::vector<flat::ChainId::UnderlyingType> chainIds;
  auto tableId = parser.present<uint32_t>("-t");
  if (tableId.has_value()) {
    CO_RETURN_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(/*force=*/true));
    auto routingInfo = env.mgmtdClientGetter()->getRoutingInfo();
    if (!routingInfo || !routingInfo->raw()) {
      co_return makeError(StorageClientCode::kRoutingError, "routing info not ready");
    }
    auto tbid = flat::ChainTableId(*tableId);
    auto tbv = flat::ChainTableVersion(parser.present<uint32_t>("-v").value_or(0));
    auto *ct = routingInfo->raw()->getChainTable(tbid, tbv);
    if (!ct) co_return makeError(StatusCode::kInvalidArg, fmt::format("chain table {}@{} not found", tbid, tbv));
    for (auto cid : ct->chains) chainIds.push_back(cid.toUnderType());
  } else {
    chainIds = parser.get<std::vector<flat::ChainId::UnderlyingType>>("-c");
  }
  if (chainIds.empty()) {
    co_return makeError(StatusCode::kInvalidArg, "must specify --chain-id or --table-id");
  }

  // By default use the admin storage client as-is (blob layer). With --raw, bypass the blob layer
  // and list chunks via the underlying storage client.
  auto baseClient = env.storageClientGetter();
  storage::client::StorageClient *client = baseClient.get();
  if (raw) {
    if (auto *blob = dynamic_cast<storage::client::blob::StorageClientBlobImpl *>(baseClient.get())) {
      client = &blob->getRawClient();
    }
  } else {
    fmt::println(stderr,
                 "Note: running through blob layer (no --raw). Only blob-format chunks "
                 "(Data/Meta/GC/EC prefix) are visible. Use --raw to list raw chunks directly.");
  }

  // The engine rejects ranges spanning both encoding regions. Keep ordered IDs first,
  // matching committed-key scans, and share one output limit across both ranges per chain.
  const auto orderedBegin = storage::ChunkId{std::string(1, '\x80')};
  std::vector<std::pair<storage::ChunkId, storage::ChunkId>> ranges;
  if (raw && begin < orderedBegin && end > orderedBegin) {
    ranges.emplace_back(orderedBegin, end);
    ranges.emplace_back(begin, orderedBegin);
  } else {
    ranges.emplace_back(begin, end);
  }

  std::vector<storage::client::ListChunksOp> ops;
  ops.reserve(chainIds.size() * ranges.size());
  for (auto cid : chainIds) {
    for (const auto &[rangeBegin, rangeEnd] : ranges) {
      ops.push_back(client->createListChunksOp(flat::ChainId{cid}, rangeBegin, rangeEnd, batchSize));
    }
  }
  auto res =
      co_await client->listChunks(std::span<storage::client::ListChunksOp>{ops.data(), ops.size()}, flat::UserInfo{});
  CO_RETURN_AND_LOG_ON_ERROR(res);
  for (size_t i = 0; i < chainIds.size(); ++i) {
    auto chainOps = std::span(ops).subspan(i * ranges.size(), ranges.size());
    bool failed = false;
    for (const auto &op : chainOps) {
      if (!op.result.statusCode) {
        fmt::println("{} ERROR {}", chainIds[i], op.result.statusCode.error());
        failed = true;
      }
    }
    if (failed) continue;
    size_t printed = 0;
    bool more = false;
    for (const auto &op : chainOps) {
      more |= op.result.moreChunksInRange;
      for (const auto &meta : op.result.chunkMetaVec) {
        if (printed < batchSize) {
          fmt::println("{} {}", chainIds[i], meta.chunkId);
          ++printed;
        } else {
          more = true;
        }
      }
    }
    if (more) {
      fmt::println("{} ...", chainIds[i]);
    }
  }
  co_return table;
}

}  // namespace

CoTryTask<void> registerQueryChunksHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handleQueryChunks);
}

}  // namespace hf3fs::client::cli
