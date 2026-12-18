#include <algorithm>
#include <folly/logging/xlog.h>
#include <vector>

#include "client/kvcache/KvCacheBlobMeta.h"
#include "client/kvcache/KvCacheClient.h"
#include "client/kvcache/KvCacheKey.h"
#include "client/kvcache/Metrics.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "fbs/storage/Common.h"

namespace hf3fs::kvcache {

// ============================================================================
// inspect — read all chunk-level status for diagnostics
// ============================================================================

CoTryTask<KvBlobInspectResult> KvCacheClient::inspect(const std::string &table,
                                                      const KvBlobKey &key,
                                                      bool includeECFragments,
                                                      std::optional<uint64_t> timeout_us) {
  auto configResult = validateAndGetConfig(table);
  CO_RETURN_ON_ERROR(configResult);
  CO_RETURN_ON_ERROR(key.validate());
  auto &config = **configResult;

  struct InspectReq {
    KvBlobKey key;
    bool includeECFragments;
  };
  InspectReq req{key, includeECFragments};

  auto results = co_await startTransactions<InspectReq, KvBlobInspectResult>(
      std::span<InspectReq>{&req, 1},
      [this, &table](KvExecutionContextWrapper &context, InspectReq &r) -> CoTask<Result<KvBlobInspectResult>> {
        co_return co_await inspectImpl(context, table, r.key, r.includeECFragments);
      },
      [](const InspectReq &r) { return fmt::format("inspect {}", r.key); },
      config,
      KvApiType::kInspect,
      timeout_us);

  CO_RETURN_ON_ERROR(results[0]);
  co_return std::move(*results[0]);
}

CoTryTask<KvBlobInspectResult> KvCacheClient::inspectImpl(KvExecutionContextWrapper &context,
                                                          const std::string &table,
                                                          const KvBlobKey &key,
                                                          bool includeECFragments) {
  const auto &config = context.config;
  auto physicalKey = makePhysicalKey(table, key.key);
  auto crChainResult = getCRChain(table, key, config, *context.crChains);
  CO_RETURN_ON_ERROR(crChainResult);
  auto crChainId = crChainResult->chainId;
  auto blobId = blobKeyToChunkId(physicalKey);

  // Read all CR-layer chunks: Meta + Data + GC.
  // direct_write_ec_threshold can be configured to 0, which would make allocate(0) fail and break
  // inspection of every blob; use a sane floor for the DataChunk probe buffer (the value is just a
  // fallback — any reasonable non-zero size works, a CR DataChunk larger than the buffer is not
  // expected when the threshold is 0). A zero-length blob simply reports dataResult == nullopt
  // (no DataChunk), which is the correct diagnostic.
  constexpr uint64_t kInspectMinDataProbeSize = 4096;
  auto dataBuf = net::RDMABuf::allocate(std::max<uint64_t>(config.direct_write_ec_threshold, kInspectMinDataProbeSize));
  auto crResult = co_await readCR(context, crChainId, blobId, key, kReadMeta | kReadData | kReadGc, dataBuf);
  CO_RETURN_ON_ERROR(crResult);

  KvBlobInspectResult result;
  result.crChainId = crChainId;
  result.meta = std::move(crResult->meta);
  result.dataResult = std::move(crResult->dataResult);
  result.gcInfo = std::move(crResult->gcInfo);

  // If blob exists, is EC, and caller wants fragment detail — probe each EC chain
  if (result.meta && result.meta->storageType == StorageType::EC && includeECFragments) {
    auto ecGroupResult = resolveReadEcGroup(crChainId, *result.meta);
    CO_RETURN_ON_ERROR(ecGroupResult);
    auto &ecGroup = *ecGroupResult;

    auto fragmentLen = result.meta->fragmentLength(ecGroup.group.ecDataFragments);

    // Read all EC fragments in parallel (no data buffer needed, just check existence)
    std::vector<ReadIO> reads;
    reads.reserve(ecGroup.size());
    for (size_t i = 0; i < ecGroup.size(); i++) {
      // Read with length=0 just to probe existence and get etag — use small inline read
      reads.push_back(context.createGet(ecGroup[i], blobId, KvECFragmentChunk, fragmentLen, nullptr, nullptr));
    }

    co_await context.batchRead({reads.begin(), reads.end()}, true, context.ioTagCache.inspectEC);

    result.ecFragments.reserve(ecGroup.size());
    for (size_t i = 0; i < ecGroup.size(); i++) {
      KvBlobInspectResult::ECFragmentStatus status;
      status.chainId = ecGroup[i];
      auto readStatus = reads[i].status();
      if (readStatus) {
        status.exists = true;
        status.etag = reads[i].result.etag;
        // Compare against the resolved group's etag (per-blob groups carry their own etag, falling
        // back to meta.etag when empty — see resolveReadEcGroup), not meta.etag directly.
        status.etagMatches = (reads[i].result.etag == ecGroup.group.etag);
      } else if (readStatus.code() == StorageClientCode::kChunkNotFound) {
        status.exists = false;
      } else {
        // IO error — mark as not exists but log
        XLOGF(WARN, "inspect: failed to read EC fragment key={} chain={}: {}", key, ecGroup[i], readStatus);
        status.exists = false;
      }
      result.ecFragments.push_back(std::move(status));
    }
  }

  co_return std::move(result);
}

// ============================================================================
// getAllCRChainIds — get all CR chain IDs for a table
// ============================================================================

Result<std::vector<flat::ChainId>> KvCacheClient::getAllCRChainIds(const std::string &table) {
  auto configResult = validateAndGetConfig(table);
  RETURN_ON_ERROR(configResult);
  auto &config = **configResult;

  auto routing = txnClient_->getCurrentRoutingInfo();
  auto chainTable = routing->raw()->getChainTable(config.cr_chain_table_id, config.cr_chain_table_version);
  if (!chainTable) {
    return MAKE_ERROR_F(StorageClientCode::kRoutingError,
                        "CR chain table not found, tableId={} version={}",
                        config.cr_chain_table_id,
                        config.cr_chain_table_version);
  }

  return chainTable->chains;
}

// ============================================================================
// getConfiguredTableNames — list all configured table names
// ============================================================================

std::vector<std::string> KvCacheClient::getConfiguredTableNames() const {
  auto configs = getEffectiveConfig();
  std::vector<std::string> names;
  if (configs) {
    names.reserve(configs->tables.size());
    for (auto &[name, _] : configs->tables) {
      names.push_back(name);
    }
  }
  return names;
}

}  // namespace hf3fs::kvcache
