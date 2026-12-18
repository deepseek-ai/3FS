#include "KvCacheGet.h"

#include <folly/ScopeGuard.h>
#include <folly/logging/xlog.h>
#include <string>

#include "AdminEnv.h"
#include "KvCacheAdminUtils.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "client/kvcache/KvCacheClient.h"
#include "common/net/ib/RDMABuf.h"
#include "common/serde/Serde.h"
#include "common/utils/Result.h"
#include "fmt/core.h"

namespace hf3fs::client::cli {
namespace {

auto getParser() {
  argparse::ArgumentParser parser("kvcache-get");
  parser.add_argument("--table").required().help("table name");
  parser.add_argument("--blob-key").help("blob key in key@root:depth format (from kvcache-list output)");
  parser.add_argument("--key").help("blob key (raw or b'hex')");
  parser.add_argument("--root").help("root key of the tree (defaults to --key)");
  parser.add_argument("--depth").default_value(uint32_t{0}).scan<'u', uint32_t>().help("tree depth (default 0)");
  parser.add_argument("--detail")
      .default_value(false)
      .implicit_value(true)
      .help("show chunk-level detail (DataChunk, GcChunk, EC fragments)");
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
  auto detail = parser.get<bool>("--detail");
  auto timeout_us = parser.get<uint64_t>("--timeout");
  std::optional<uint64_t> timeout = timeout_us > 0 ? std::optional(timeout_us) : std::nullopt;

  // Parse blob key: either --blob-key (key@root:depth) or --key [--root] [--depth].
  kvcache::KvBlobKey blobKey;
  if (auto bkStr = parser.present<std::string>("--blob-key"); bkStr.has_value()) {
    auto bkResult = kvcache::KvBlobKey::fromString(*bkStr);
    CO_RETURN_AND_LOG_ON_ERROR(bkResult);
    blobKey = std::move(*bkResult);
  } else if (auto keyStr = parser.present<std::string>("--key"); keyStr.has_value()) {
    auto keyResult = parseDisplayKey(*keyStr);
    CO_RETURN_AND_LOG_ON_ERROR(keyResult);
    auto rootStr = parser.present<std::string>("--root").value_or(*keyStr);
    auto rootResult = parseDisplayKey(rootStr);
    CO_RETURN_AND_LOG_ON_ERROR(rootResult);
    auto depth = parser.get<uint32_t>("--depth");
    blobKey = kvcache::KvBlobKey(std::move(*keyResult), std::move(*rootResult), depth);
  } else {
    co_return makeError(StatusCode::kInvalidArg, "must specify --blob-key or --key");
  }

  // Create client.
  auto clientResult = createKvClient(env, tableName);
  CO_RETURN_AND_LOG_ON_ERROR(clientResult);
  auto &kvClient = *clientResult;

  auto inspectResult = co_await kvClient->inspect(tableName, blobKey, detail, timeout);
  CO_RETURN_AND_LOG_ON_ERROR(inspectResult);
  auto &result = *inspectResult;

  if (!result.meta) {
    fmt::println("blob not found: {}", blobKey);
    co_return table;
  }

  auto &meta = *result.meta;
  auto storageTypeStr = meta.storageType == kvcache::StorageType::CR ? "CR" : "EC";

  fmt::println("=== Blob Metadata ===");
  fmt::println("  blobKey:         {}", blobKey);
  fmt::println("  storageType:     {}", storageTypeStr);
  fmt::println("  length:          {}", meta.length);
  fmt::println("  checksum:        0x{:08x}", meta.checksum);
  fmt::println("  etag:            {}", meta.etag);
  fmt::println("  createTime:      {}", meta.createTime);
  fmt::println("  accessTimestamp: {}", meta.accessTimestamp);
  fmt::println("  accessCount:     {}", meta.accessCount);
  fmt::println("  parentKey:       {}", meta.parentKey.empty() ? "(none)" : displayKey(meta.parentKey));
  fmt::println("  crChainId:       {}", result.crChainId.toUnderType());
  fmt::println("  serializedSize:  {}", serde::serializeBytes(meta).size());

  if (!meta.userAttrs.empty()) {
    fmt::println("  userAttrs:");
    for (auto &[k, v] : meta.userAttrs) {
      fmt::println("    {}={}", k, kvcache::displayKey(v));
    }
  }

  if (meta.storageType == kvcache::StorageType::EC) {
    fmt::println("");
    fmt::println("=== EC Placement ===");
    if (meta.ec_groups.empty()) {
      fmt::println("  mode:            implicit (mapping-based)");
      fmt::println("  encoding:        {}", encodingTypeName(meta.implicitEncoding));
      fmt::println("  dataFragments:   {}", meta.implicitDataFragments);
      fmt::println("  ecOffset:        {}", meta.implicitEcOffset);
      if (meta.implicitDataFragments > 0) {
        fmt::println("  fragmentLength:  {}", meta.fragmentLength(meta.implicitDataFragments));
      }
    } else {
      fmt::println("  mode:            per-blob ({} group{})",
                   meta.ec_groups.size(),
                   meta.ec_groups.size() > 1 ? "s" : "");
      printEcGroupList("ec_groups", meta.ec_groups, meta);
    }

    // Deterministic expectation: compare the blob's actual group against the group the
    // configured per-blob allocator would select for a new write of this key.
    auto tcResult = kvClient->getTableConfig(tableName);
    auto chainsResult = kvClient->getAllCRChainIds(tableName);
    if (tcResult.hasValue() && chainsResult.hasValue()) {
      auto &tc = **tcResult;
      auto sel = tc.chain_mapper->getCRChain(tableName, blobKey, *chainsResult, tc.chains_per_tree);
      if (sel.hasValue()) {
        auto ec = summarizeBlobEc(tc, blobKey.key, sel->index, meta);
        if (ec.hasExpected) {
          fmt::println("  crChainIdx:      {}", sel->index);
          if (ec.hasDeterministicGroup) {
            fmt::println("  newWriteGroupId: {} (cr_group_size={}, ec_spread_factor={})",
                         ec.expectedGroupId,
                         tc.per_blob_ec_group->cr_group_size,
                         tc.per_blob_ec_group->ec_spread_factor);
          } else if (!ec.placementError.empty()) {
            fmt::println("  newWriteGroupId: ERROR ({})", ec.placementError);
          } else {
            fmt::println("  newWriteGroupId: ? (random_group_id mode)");
          }
          fmt::println("  newWriteMatch:   {} (current policy only; historical placement may differ)", ec.matchLabel());
        } else {
          fmt::println("  newWriteGroupId: - (no expectation for this blob)");
        }
      }
    }
  }

  if (detail) {
    fmt::println("");

    if (meta.storageType == kvcache::StorageType::CR) {
      fmt::println("=== DataChunk (CR) ===");
      if (result.dataResult) {
        fmt::println("  exists:    true");
        fmt::println("  etag:      {}", result.dataResult->etag);
        fmt::println("  checksum:  {}", result.dataResult->checksum);
      } else {
        fmt::println("  exists:    false");
      }
    }

    fmt::println("=== GcChunk ===");
    if (result.gcInfo) {
      auto &gc = *result.gcInfo;
      fmt::println("  exists:         true");
      fmt::println("  gcEtag:         {}", gc.gcEtag);
      fmt::println("  implicitEtag:   {}",
                   gc.implicitEtag.empty() ? std::string("(none)") : fmt::format("{}", gc.implicitEtag));
      fmt::println("  implicitStarted:{}", gc.implicitStarted ? "true" : "false");
      fmt::println("  timestamp:      {}", gc.timestamp);
      printEcGroupList("pendingGroups", gc.pendingGroups, meta);
      printEcGroupList("removingGroups", gc.removingGroups, meta);
    } else {
      fmt::println("  exists:         false");
    }

    if (!result.ecFragments.empty()) {
      fmt::println("");
      fmt::println("=== EC Fragments ({} total) ===", result.ecFragments.size());
      fmt::println("  {:>4}  {:>12}  {:>6}  {:>32}  {:>5}", "IDX", "CHAIN_ID", "EXISTS", "ETAG", "MATCH");
      for (size_t i = 0; i < result.ecFragments.size(); i++) {
        auto &f = result.ecFragments[i];
        fmt::println("  {:>4}  {:>12}  {:>6}  {:>32}  {:>5}",
                     i,
                     f.chainId.toUnderType(),
                     f.exists ? "yes" : "no",
                     f.exists ? fmt::format("{}", f.etag) : std::string("-"),
                     f.exists ? (f.etagMatches ? "yes" : "NO") : "-");
      }
    }
  }

  // Verify data by reading the blob.
  fmt::println("");
  fmt::println("=== Data Verification ===");
  size_t readBufSize = meta.length;
  if (meta.storageType == kvcache::StorageType::EC) {
    readBufSize = meta.length * 2;  // enough for any EC stripe overhead
  }
  // A zero-length blob has no DataChunk and is read without a buffer (allocate(0) would fail).
  kvcache::KvBlobReadReq readReq(blobKey, readBufSize > 0 ? net::RDMABuf::allocate(readBufSize) : net::RDMABuf{});
  auto readResults = co_await kvClient->read(tableName, {&readReq, 1}, false, timeout);
  if (readResults.size() == 1 && readResults[0].hasValue() && readResults[0]->has_value()) {
    auto &rsp = **readResults[0];
    fmt::println("  VERIFY OK: length={}, checksum=0x{:08x}", rsp.dataLength, rsp.meta.checksum);
  } else if (readResults.size() == 1 && readResults[0].hasError()) {
    fmt::println("  VERIFY FAILED: {}", readResults[0].error());
  } else {
    fmt::println("  VERIFY FAILED: unexpected read result");
  }

  co_return table;
}

}  // namespace

CoTryTask<void> registerKvCacheGetHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handle);
}

}  // namespace hf3fs::client::cli
