#include "client/kvcache/KvCacheClient.h"

#include <algorithm>
#include <fmt/format.h>
#include <folly/Random.h>
#include <folly/container/Enumerate.h>
#include <folly/logging/xlog.h>
#include <limits>

#include "client/kvcache/KvCacheBlobMeta.h"
#include "client/storage/blob/Blob.h"
#include "common/utils/Result.h"
#include "common/utils/StatusCode.h"
#include "erasure_coding/IsalErasureCodeHelper.h"
#include "fbs/mgmtd/RoutingInfo.h"
#include "fbs/storage/Common.h"

namespace hf3fs::kvcache {

// ============================================================================
// startTransactions machinery — non-templated helpers kept out of the template body
// ============================================================================

KvCacheClient::ApiTxnPolicy KvCacheClient::txnPolicyForApi(KvApiType apiType) const {
  ApiTxnPolicy policy;
  switch (apiType) {
    case KvApiType::kCheck:
      // metaOnly read: gentler check-specific read/txn retries.
      policy.readRetryOverride = std::cref(kvConfig_.check_read_retry());
      policy.txnRetryOverride = std::cref(kvConfig_.check_txn_retry());
      [[fallthrough]];
    case KvApiType::kRead:
      // Read-path side-effect writes (reconstruct-on-read, access-ts, cleanup) use a gentler retry.
      policy.writeRetryOverride = std::cref(kvConfig_.read_side_effect_write_retry());
      policy.resolveCrChains = true;
      break;
    case KvApiType::kWrite:
    case KvApiType::kRemoveForce:
    case KvApiType::kRemoveCond:
    case KvApiType::kMigrate:
    case KvApiType::kInspect:
      policy.resolveCrChains = true;  // key→chain paths; default retry profiles
      break;
    default:
      break;  // chain-explicit paths (list/GC/inject): no CR-chain resolution, default retries
  }
  return policy;
}

txn::TransactionOptions KvCacheClient::buildTxnOptions(const ApiTxnPolicy &policy,
                                                       bool enableChecksumOnRead,
                                                       std::optional<uint64_t> timeout_us) const {
  txn::TransactionOptions txnOptions;

  // Merge each retry profile's override (if any) over the KvCacheClientConfig default.
  auto txnRetry =
      policy.txnRetryOverride ? kvConfig_.txn_retry().mergeWith(policy.txnRetryOverride->get()) : kvConfig_.txn_retry();
  txnOptions.retry().set_init_wait_time(txnRetry.init_wait_time());
  txnOptions.retry().set_max_wait_time(txnRetry.max_wait_time());
  txnOptions.retry().set_max_retry_time(txnRetry.max_retry_time());
  auto readRetry = policy.readRetryOverride ? kvConfig_.read_retry().mergeWith(policy.readRetryOverride->get())
                                            : kvConfig_.read_retry();
  txnOptions.read().retry().set_init_wait_time(readRetry.init_wait_time());
  txnOptions.read().retry().set_max_wait_time(readRetry.max_wait_time());
  txnOptions.read().retry().set_max_retry_time(readRetry.max_retry_time());
  auto writeRetry = policy.writeRetryOverride ? kvConfig_.write_retry().mergeWith(policy.writeRetryOverride->get())
                                              : kvConfig_.write_retry();
  txnOptions.write().retry().set_init_wait_time(writeRetry.init_wait_time());
  txnOptions.write().retry().set_max_wait_time(writeRetry.max_wait_time());
  txnOptions.write().retry().set_max_retry_time(writeRetry.max_retry_time());

  // Per-call timeout_us is a hard cap on all max_retry_time values.
  if (timeout_us.has_value() && *timeout_us > 0) {
    auto cap = Duration(std::chrono::microseconds(*timeout_us));
    txnOptions.retry().set_max_retry_time(capRetryDuration(txnOptions.retry().max_retry_time(), cap));
    txnOptions.read().retry().set_max_retry_time(capRetryDuration(txnOptions.read().retry().max_retry_time(), cap));
    txnOptions.write().retry().set_max_retry_time(capRetryDuration(txnOptions.write().retry().max_retry_time(), cap));
  }

  txnOptions.read().set_enableChecksum(enableChecksumOnRead);
  txnOptions.write().set_enableChecksum(true);
  return txnOptions;
}

// ============================================================================
// createChainMapper — factory for KvChainMapper by name
// ============================================================================

Result<std::shared_ptr<KvChainMapper>> KvCacheClient::createChainMapper(const std::string &name) {
  if (name == "hash_v1") {
    return std::make_shared<HashV1ChainMapper>();
  }
  if (name == "hash_v2") {
    return std::make_shared<HashV2ChainMapper>();
  }
  if (name == "hash_v3") {
    return std::make_shared<HashV3ChainMapper>();
  }
  if (name == "file_layout_v1") {
    return std::make_shared<FileLayoutV1ChainMapper>();
  }
  return MAKE_ERROR_F(StorageClientCode::kInvalidArg, "unknown chain_mapper: {}", name);
}

// ============================================================================
// Constructor / Destructor
// ============================================================================

KvCacheClient::KvCacheClient(const KvCacheClientConfig &config,
                             const StorageClient::Config &storageConfig,
                             hf3fs::client::ICommonMgmtdClient &mgmtdClient)
    : mgmtdClient_(mgmtdClient),
      clientId_(ClientId::random()),
      kvConfig_(config),
      storageConfig_(storageConfig) {}

KvCacheClient::~KvCacheClient() = default;

Result<Void> KvCacheClient::start(folly::Executor::KeepAlive<> executor) {
  txnClient_ = std::make_unique<txn::StorageClientTxn>(clientId_, storageConfig_, mgmtdClient_);
  RETURN_ON_ERROR(txnClient_->start(executor));

  auto routingInfo = txnClient_->getCurrentRoutingInfo();
  updateCrEcMapping(routingInfo);

  auto configResult = rebuildResolvedTableConfigs();
  if (!configResult) {
    txnClient_->stop();
    txnClient_.reset();
    return makeError(configResult.error());
  }

  auto listenerName = fmt::to_string(clientId_) + "kvCacheUpdateCrEcMapping";
  bool ok = mgmtdClient_.addRoutingInfoListener(listenerName, [this](auto &&ri) {
    updateCrEcMapping(std::forward<decltype(ri)>(ri));
  });
  XLOGF_IF(FATAL, !ok, "Failed to add routing info listener {}", listenerName);

  onConfigUpdated_ = kvConfig_.addCallbackGuard([this]() {
    auto result = rebuildResolvedTableConfigs();
    if (!result) {
      XLOGF(DFATAL,
            "Rejected KvCache config update; keeping the previous effective table snapshot. "
            "Fix the invalid configuration before retrying: {}",
            result.error());
    }
  });

  return Void{};
}

void KvCacheClient::stop() {
  onConfigUpdated_.reset();
  effectiveConfig_.store(nullptr);
  if (txnClient_) {
    mgmtdClient_.removeRoutingInfoListener(fmt::to_string(clientId_) + "kvCacheUpdateCrEcMapping");
    txnClient_->stop();
    txnClient_.reset();
  }
}

// ============================================================================
// Chain mapping helpers
// Ref: blob CrEcMapping in blob/StorageClientBlobImpl.h
// ============================================================================

Result<CrChainSelection> KvCacheClient::getCRChain(const std::string &table,
                                                   const KvBlobKey &key,
                                                   const ResolvedTableConfig &config,
                                                   const std::vector<flat::ChainId> &crChains) {
  return config.chain_mapper->getCRChain(table, key, crChains, config.chains_per_tree);
}

Result<KvCacheClient::ECChainsView> KvCacheClient::resolveEcGroupChains(const KvCacheEcGroup &g) {
  auto total = static_cast<uint32_t>(g.ecDataFragments) + g.ecParityFragments;
  if (total == 0) {
    return makeError(StorageClientCode::kFoundBug, "EC group has zero fragments");
  }
  auto routing = txnClient_->getCurrentRoutingInfo();
  if (!routing) {
    return makeError(StorageClientCode::kRoutingError, "routing info not ready");
  }
  // ecChainStart = (k+m) * ecGroupId; no shuffle for kvcache. The k+m chains are the
  // contiguous slice [ecChainStart, ecChainStart+total) of the EC chain table.
  // Use 64-bit to guard against overflow of the uint32_t product.
  auto ecChainStart = static_cast<uint64_t>(total) * g.ecGroupId.value;
  if (ecChainStart > std::numeric_limits<uint32_t>::max()) {
    return makeError(StorageClientCode::kFoundBug, "EC group ecChainStart overflow");
  }
  auto raw = routing->raw();
  auto *chainTable =
      raw->getChainTable(flat::ChainTableId(g.ecChainTable.value), flat::ChainTableVersion(g.ecChainTableVer.value));
  if (!chainTable) {
    return MAKE_ERROR_F(StorageClientCode::kRoutingError,
                        "EC chain table {}@{} not found",
                        g.ecChainTable.value,
                        g.ecChainTableVer.value);
  }
  if (ecChainStart + total > chainTable->chains.size()) {
    return MAKE_ERROR_F(StorageClientCode::kFoundBug,
                        "EC group slice [{},{}) out of chain table {}@{} size {}",
                        ecChainStart,
                        ecChainStart + total,
                        g.ecChainTable.value,
                        g.ecChainTableVer.value,
                        chainTable->chains.size());
  }
  // Pre-rotate by ecOffset via the view's operator[] (no copy). GC path (etag-based CAS) is
  // unaffected by order; read/write rely on this.
  return ECChainsView{std::move(raw),
                      std::span<const flat::ChainId>(chainTable->chains.data() + ecChainStart, total),
                      g.ecOffset};
}

Result<KvCacheClient::ResolvedEcGroup> KvCacheClient::resolveEcGroup(KvCacheEcGroup group) {
  auto chains = resolveEcGroupChains(group);
  RETURN_ON_ERROR(chains);
  return ResolvedEcGroup{std::move(*chains), std::move(group)};
}

Result<KvCacheEcGroup> KvCacheClient::synthesizeImplicitEcGroup(const CrEcMapping::MappingInfo &info,
                                                                uint8_t dataFragments,
                                                                EncodingType encoding,
                                                                uint8_t ecOffset) {
  auto groupSize = info.encodingArgs.dataFragments + info.encodingArgs.parityFragments;
  if (groupSize == 0) {
    return makeError(StorageClientCode::kRoutingError, "implicit EC mapping has zero chains");
  }
  if (dataFragments > groupSize) {
    return MAKE_ERROR_F(StorageClientCode::kRoutingError,
                        "dataFragments({}) > mapping groupSize({})",
                        dataFragments,
                        groupSize);
  }
  KvCacheEcGroup g;
  g.ecChainTable = Varint32{info.ecTableId.toUnderType()};
  g.ecChainTableVer = Varint32{info.ecTableVersion.toUnderType()};
  g.ecDataFragments = dataFragments;
  g.ecParityFragments = static_cast<uint8_t>(groupSize - dataFragments);
  g.ecGroupId = Varint32{info.ecGroupId};
  g.ecOffset = ecOffset;
  g.ecEncoding = encoding;
  return g;
}

Result<KvCacheClient::ResolvedEcGroup> KvCacheClient::resolveReadEcGroup(flat::ChainId crChainId,
                                                                         const KvCacheBlobMeta &meta) {
  // Pick one EC group for read (load balancing). No cross-group fallback — a failed group falls
  // through to the existing full-scan / reconstruct path. An empty ec_groups means an implicit group,
  // synthesized from the global CrEcMapping; explicit ec_groups are indexed in place (no vector copy).
  KvCacheEcGroup g;
  if (meta.ec_groups.empty()) {
    if (meta.storageType != StorageType::EC) {
      return makeError(StorageClientCode::kInvalidArg, "blob is not EC, no EC groups to resolve");
    }
    auto synthesized = buildImplicitEcGroup(crChainId, &meta);
    RETURN_ON_ERROR(synthesized);
    g = std::move(*synthesized);
  } else {
    auto groupIdx = meta.ec_groups.size() > 1 ? folly::Random::rand32((uint32_t)meta.ec_groups.size()) : 0;
    g = meta.ec_groups[groupIdx];
  }
  // The synthesized implicit group has no etag of its own, and older committed groups may not carry
  // one; fall back to the blob's meta.etag so the read path always has the etag to verify fragments.
  if (g.etag.empty()) g.etag = meta.etag;
  return resolveEcGroup(std::move(g));
}

Result<KvCacheEcGroup> KvCacheClient::allocatePerBlobEcGroup(const ResolvedTableConfig &config,
                                                             const std::string &key,
                                                             uint32_t crChainIdx,
                                                             uint32_t ecOffsetSeed) {
  if (!config.per_blob_ec_group) {
    return makeError(StorageClientCode::kInvalidArg, "per_blob_ec_group allocator not configured");
  }
  const auto &pb = *config.per_blob_ec_group;
  auto chainTableId = pb.chain_table_id;
  auto chainTableVersion = pb.chain_table_version;
  auto k = pb.data_fragments;
  auto m = pb.parity_fragments;
  auto total = static_cast<uint32_t>(k) + m;
  if (total == 0) {
    return makeError(StorageClientCode::kInvalidArg, "data_fragments + parity_fragments == 0");
  }

  auto routing = txnClient_->getCurrentRoutingInfo();
  if (!routing) {
    return makeError(StorageClientCode::kRoutingError, "routing info not ready");
  }
  auto *chainTable = routing->raw()->getChainTable(chainTableId, chainTableVersion);
  if (!chainTable) {
    return MAKE_ERROR_F(StorageClientCode::kRoutingError,
                        "EC chain table not found, tableId={} version={}",
                        chainTableId,
                        chainTableVersion);
  }
  auto numGroups = static_cast<uint32_t>(chainTable->chains.size() / total);
  if (numGroups == 0) {
    return MAKE_ERROR_F(StorageClientCode::kRoutingError,
                        "EC chain table has {} chains, need at least {} for k={} m={}",
                        chainTable->chains.size(),
                        total,
                        k,
                        m);
  }

  // F=1 keeps the existing CR-group mapping. F>1 hashes the key within a fixed pool of
  // adjacent partitions, preserving the local group offset. Random selection is testing-only.
  uint32_t ecGroupId;
  if (pb.random_group_id) {
    ecGroupId = folly::Random::rand32(numGroups);
  } else {
    auto crGroupSize = pb.cr_group_size;  // validated > 0 at config time for deterministic mode
    if (crGroupSize == 0) {
      return makeError(StorageClientCode::kInvalidArg, "per_blob_ec_group cr_group_size must be > 0");
    }
    auto group = selectPerBlobEcGroup(config.table_name,
                                      key,
                                      crChainIdx,
                                      config.chains_per_tree,
                                      crGroupSize,
                                      pb.ec_spread_factor);
    RETURN_ON_ERROR(group);
    auto groupIdx = *group;
    if (groupIdx >= numGroups) {
      return MAKE_ERROR_F(StorageClientCode::kRoutingError,
                          "EC group index {} (crChainIdx={}, cr_group_size={}) >= per-blob EC table groups {} "
                          "(EC table too small for k={} m={})",
                          groupIdx,
                          crChainIdx,
                          crGroupSize,
                          numGroups,
                          k,
                          m);
    }
    ecGroupId = groupIdx;
  }

  return KvCacheEcGroup{
      .ecChainTable = Varint32{chainTableId.toUnderType()},
      .ecChainTableVer = Varint32{chainTableVersion.toUnderType()},
      .ecDataFragments = k,
      .ecParityFragments = m,
      .ecGroupId = Varint32{ecGroupId},
      .ecOffset = static_cast<uint8_t>(ecOffsetSeed % total),
      .ecEncoding = pb.encoding_type,
  };
}

Result<KvCacheEcGroup> KvCacheClient::buildImplicitEcGroup(flat::ChainId crChainId,
                                                           const KvCacheBlobMeta *meta,
                                                           uint32_t ecOffsetSeed) {
  auto mapping = crEcMapping_.load();
  if (!mapping) {
    return makeError(StorageClientCode::kRoutingError, "crEcMapping not initialized");
  }
  auto it = mapping->chainsMapping.find(crChainId);
  if (it == mapping->chainsMapping.end()) {
    return MAKE_ERROR_F(StorageClientCode::kRoutingError, "no EC mapping for CR chain {}", crChainId);
  }
  if (meta) {
    // Read: reproduce the exact layout the blob was written with (persisted in meta.implicit*).
    return synthesizeImplicitEcGroup(it->second,
                                     meta->implicitDataFragments,
                                     meta->implicitEncoding,
                                     meta->implicitEcOffset);
  }
  // Write/GC: derive k/encoding from the live mapping; ecOffset from the seed.
  const auto &ea = it->second.encodingArgs;
  auto totalFrags = static_cast<uint32_t>(ea.dataFragments) + ea.parityFragments;
  auto ecOffset = static_cast<uint8_t>(totalFrags > 0 ? ecOffsetSeed % totalFrags : 0);
  return synthesizeImplicitEcGroup(it->second, ea.dataFragments, ea.encodingType, ecOffset);
}

Result<KvCacheClient::ResolvedEcGroup> KvCacheClient::resolveImplicitWriteEcGroup(flat::ChainId crChainId,
                                                                                  uint32_t ecOffsetSeed) {
  auto g = buildImplicitEcGroup(crChainId, /*meta=*/nullptr, ecOffsetSeed);
  RETURN_ON_ERROR(g);
  return resolveEcGroup(std::move(*g));
}

void KvCacheClient::updateCrEcMapping(std::shared_ptr<const hf3fs::client::RoutingInfo> routing) {
  auto mapping = crEcMapping_.load();
  if (!mapping || mapping->needUpdate(routing->raw())) {
    auto newMapping = CrEcMapping::create(routing->raw());
    if (newMapping) {
      // Pre-create IsalErasureCodeHelper instances for all encoding args in the mapping.
      // This avoids first-use latency on the encode/reconstruct hot path.
      for (auto &[chainId, info] : (*newMapping)->chainsMapping) {
        auto helper = erasure_coding::IsalErasureCodeHelper::getOrCreate(info.encodingArgs);
        if (!helper) {
          XLOGF(WARN, "failed to pre-create ISA-L helper for chain {}: {}", chainId, helper.error());
        }
      }
      crEcMapping_.store(std::move(*newMapping));
    } else {
      XLOGF(CRITICAL, "failed to create kvcache cr ec mapping: {}", newMapping.error());
      crEcMapping_.store({});
    }
  }
}

// ============================================================================
// rebuildResolvedTableConfigs — rebuild cached table configs from kvConfig_
// ============================================================================

Result<Void> KvCacheClient::rebuildResolvedTableConfigs() {
  auto candidate = std::make_shared<EffectiveConfig>();
  candidate->gc_mark_started_after = kvConfig_.gc_mark_started_after();
  candidate->uid = kvConfig_.uid();
  candidate->max_meta_chunk_size = kvConfig_.max_meta_chunk_size();
  candidate->enable_checksum_on_read = kvConfig_.enable_checksum_on_read();
  const auto &tables = kvConfig_.table_configs();

  for (const auto &tc : tables) {
    const auto &tableName = tc.name();
    ResolvedTableConfig resolved;

    // Chain mapper
    auto mapper = createChainMapper(tc.chain_mapper());
    if (!mapper) {
      return MAKE_ERROR_F(StorageClientCode::kInvalidArg, "table '{}': {}", tableName, mapper.error());
    }
    resolved.chain_mapper = std::move(*mapper);
    resolved.table_name = tableName;
    resolved.chain_mapper_name = tc.chain_mapper();

    // Use the per-table layout validated by ConfigBase.
    resolved.chains_per_tree = tc.chains_per_tree();
    resolved.cr_chain_table_id = tc.cr_chain_table_id();
    resolved.cr_chain_table_version = tc.cr_chain_table_version();
    // Per-blob EC group allocator — populated only when the per-table allocator is enabled.
    // Disabled → nullopt → all writes implicit (decision short-circuits on has_value()).
    const auto &pb = tc.per_blob_ec_group();
    if (pb.enabled() && pb.ec_spread_factor() > 1) {
      auto routing = txnClient_->getCurrentRoutingInfo();
      if (!routing) return makeError(StorageClientCode::kRoutingError, "EC spread: routing info not ready");
      auto raw = routing->raw();
      auto crTable = raw->getChainTable(tc.cr_chain_table_id(), tc.cr_chain_table_version());
      auto ecTable = raw->getChainTable(pb.chain_table_id(), pb.chain_table_version());
      if (!crTable || !ecTable) {
        return MAKE_ERROR_F(StorageClientCode::kRoutingError, "table '{}': EC spread chain table not found", tableName);
      }
      auto count = crTable->chains.size();
      auto stripe = tc.chains_per_tree();
      if (stripe == 0 || pb.cr_group_size() == 0) {
        return makeError(StorageClientCode::kInvalidArg, "EC spread requires non-zero stripe and CR group sizes");
      }
      if (count == 0 || count > std::numeric_limits<uint32_t>::max() || count % stripe != 0 ||
          (count / stripe) % pb.ec_spread_factor() != 0) {
        return MAKE_ERROR_F(StorageClientCode::kInvalidArg,
                            "table '{}': CR chain count {} must be divisible by chains_per_tree {}, "
                            "and partition count must be divisible by ec_spread_factor {}",
                            tableName,
                            count,
                            stripe,
                            pb.ec_spread_factor());
      }
      auto totalFragments = uint32_t(pb.data_fragments()) + pb.parity_fragments();
      if (ecTable->chains.size() != count / pb.cr_group_size() * totalFragments) {
        return MAKE_ERROR_F(
            StorageClientCode::kInvalidArg,
            "table '{}': EC spread chain count {} != expected {} (CR count={}, stripe={}, R={}, k+m={})",
            tableName,
            ecTable->chains.size(),
            count / pb.cr_group_size() * totalFragments,
            count,
            stripe,
            pb.cr_group_size(),
            totalFragments);
      }
      bool mappingMatches = false;
      for (const auto &[id, mapping] : raw->crEcMappings) {
        if (mapping.crChainTableId != tc.cr_chain_table_id() || mapping.ecChainTableId != pb.chain_table_id() ||
            mapping.crGroupSize != pb.cr_group_size() || mapping.encodingArgs.dataFragments != pb.data_fragments() ||
            mapping.encodingArgs.parityFragments != pb.parity_fragments() ||
            mapping.encodingArgs.encodingType != pb.encoding_type())
          continue;
        // UpdateCrEcMapping expands tables without changing their existing prefixes.
        // A client pinned to the old versions remains valid after such an expansion.
        auto mappedCr = raw->getChainTable(mapping.crChainTableId, mapping.crChainTableVersion);
        auto mappedEc = raw->getChainTable(mapping.ecChainTableId, mapping.ecChainTableVersion);
        mappingMatches = mappedCr && mappedEc && mappedCr->chains.size() >= crTable->chains.size() &&
                         mappedEc->chains.size() >= ecTable->chains.size() &&
                         std::equal(crTable->chains.begin(), crTable->chains.end(), mappedCr->chains.begin()) &&
                         std::equal(ecTable->chains.begin(), ecTable->chains.end(), mappedEc->chains.begin());
        if (mappingMatches) break;
      }
      if (!mappingMatches) {
        return MAKE_ERROR_F(StorageClientCode::kInvalidArg,
                            "table '{}': EC spread must use the existing CR/EC mapping",
                            tableName);
      }
    }
    // Enabled but malformed → degrade to nullopt (implicit), don't silently allocate
    // into an invalid chain table or with a degenerate (k,m). chain_table_id/version
    // must be non-zero and k,m must each be > 1. Deterministic selection additionally
    // requires cr_group_size > 0 (random_group_id=true skips that requirement).
    bool pbValid = pb.enabled() && pb.chain_table_id() != flat::ChainTableId(0) &&
                   pb.chain_table_version() != flat::ChainTableVersion(0) && pb.data_fragments() > 1 &&
                   pb.parity_fragments() > 1 && (pb.random_group_id() || pb.cr_group_size() > 0);
    if (pb.enabled() && !pbValid) {
      XLOGF(WARN,
            "table '{}': per_blob_ec_group enabled but invalid "
            "(chain_table_id={}, chain_table_version={}, k={}, m={}, random_group_id={}, cr_group_size={}); "
            "falling back to implicit",
            tableName,
            pb.chain_table_id().toUnderType(),
            pb.chain_table_version().toUnderType(),
            pb.data_fragments(),
            pb.parity_fragments(),
            pb.random_group_id(),
            pb.cr_group_size());
    }
    if (pbValid) {
      resolved.per_blob_ec_group = ResolvedPerBlobEcGroup{
          .chain_table_id = pb.chain_table_id(),
          .chain_table_version = pb.chain_table_version(),
          .data_fragments = pb.data_fragments(),
          .parity_fragments = pb.parity_fragments(),
          .encoding_type = pb.encoding_type(),
          .root_ratio = pb.root_ratio(),
          .key_ratio = pb.key_ratio(),
          .random_group_id = pb.random_group_id(),
          .cr_group_size = pb.cr_group_size(),
          .random_mode_select = pb.random_mode_select(),
          .ec_spread_factor = pb.ec_spread_factor(),
      };
    } else {
      resolved.per_blob_ec_group = std::nullopt;
    }

    // During rollback, clearing the allocator forces decideEcWrite and migration to use implicit placement.
    // Read, check and write paths consult per_blob_ec_rollback when handling existing per-blob data.
    resolved.per_blob_ec_rollback = kvConfig_.per_blob_ec_rollback();
    if (resolved.per_blob_ec_rollback) {
      resolved.per_blob_ec_group = std::nullopt;
    }

    // Hot-reloadable table settings inherit global defaults unless overridden.
    resolved.direct_write_ec_threshold = tc.direct_write_ec_threshold().value_or(kvConfig_.direct_write_ec_threshold());
    resolved.max_tolerated_failures = tc.max_tolerated_failures().value_or(kvConfig_.max_tolerated_failures());
    resolved.overwrite_existing_after = tc.overwrite_existing_after().value_or(kvConfig_.overwrite_existing_after());
    resolved.overwrite_in_progress_after =
        tc.overwrite_in_progress_after().value_or(kvConfig_.overwrite_in_progress_after());
    resolved.preempt_inprogress_write_after =
        tc.preempt_inprogress_write_after().value_or(kvConfig_.preempt_inprogress_write_after());
    resolved.gc_mark_started_after = tc.gc_mark_started_after().value_or(candidate->gc_mark_started_after);
    resolved.enable_reconstruct_on_read =
        tc.enable_reconstruct_on_read().value_or(kvConfig_.enable_reconstruct_on_read());
    resolved.ec_read_prefer_data_fragments =
        tc.ec_read_prefer_data_fragments().value_or(kvConfig_.ec_read_prefer_data_fragments());
    resolved.ec_read_extra_fragments = tc.ec_read_extra_fragments().value_or(kvConfig_.ec_read_extra_fragments());
    resolved.ec_read_full_scan_fail_fast_if_chain_unavailable =
        kvConfig_.ec_read_full_scan_fail_fast_if_chain_unavailable();
    resolved.read_cr_buffer_size = tc.read_cr_buffer_size().value_or(kvConfig_.read_cr_buffer_size());
    resolved.max_meta_chunk_size = tc.max_meta_chunk_size().value_or(candidate->max_meta_chunk_size);
    // uid: per-table > global config > nullopt (caller will fall back to userInfo_.uid)
    resolved.uid = tc.uid().has_value() ? tc.uid() : candidate->uid;
    resolved.enable_checksum_on_read = tc.enable_checksum_on_read().value_or(candidate->enable_checksum_on_read);
    resolved.enable_check_fast_path = tc.enable_check_fast_path().value_or(kvConfig_.enable_check_fast_path());
    resolved.check_update_all_replicas_access_ts =
        tc.check_update_all_replicas_access_ts().value_or(kvConfig_.check_update_all_replicas_access_ts());
    resolved.read_update_all_replicas_access_ts =
        tc.read_update_all_replicas_access_ts().value_or(kvConfig_.read_update_all_replicas_access_ts());
    resolved.read_side_effect_skip_threshold =
        tc.read_side_effect_skip_threshold().value_or(kvConfig_.read_side_effect_skip_threshold());
    resolved.force_remove_min_access_age =
        tc.force_remove_min_access_age().value_or(kvConfig_.force_remove_min_access_age());

    // Pre-build IOTagCache for each API type — one-time cost at config load.
    for (size_t api = 0; api < static_cast<size_t>(KvApiType::kCount); api++) {
      auto opTagSet =
          monitor::instanceTagSet(std::string(kApiInstanceNames[api])).newTagSet(monitor::TagKey::kUid, tableName);
      resolved.ioTagCaches[api] = IOTagCache::create(opTagSet);
    }

    candidate->tables[tableName] = std::make_shared<ResolvedTableConfig>(std::move(resolved));
  }

  effectiveConfig_.store(std::move(candidate));
  return Void{};
}

// ============================================================================
// Table configuration — resolved registered tables and explicit-chain maintenance
// ============================================================================

ResolvedTableConfig KvCacheClient::maintenanceConfig(const EffectiveConfig &snapshot,
                                                     const std::string &table,
                                                     KvApiType apiType) const {
  // Explicit Duration initializers are required because its zero-argument
  // constructor is explicit. Every omitted member is value-initialized; no
  // logical layout or unrelated read/write behavior is enabled for maintenance.
  ResolvedTableConfig config{
      .overwrite_existing_after = Duration::zero(),
      .overwrite_in_progress_after = Duration::zero(),
      .preempt_inprogress_write_after = Duration::zero(),
      .gc_mark_started_after = snapshot.gc_mark_started_after,
      .read_side_effect_skip_threshold = Duration::zero(),
      .force_remove_min_access_age = Duration::zero(),
  };
  config.table_name = table;
  config.uid = snapshot.uid;
  config.max_meta_chunk_size = snapshot.max_meta_chunk_size;
  config.enable_checksum_on_read = snapshot.enable_checksum_on_read;
  const auto api = static_cast<size_t>(apiType);
  auto tags = monitor::instanceTagSet(std::string(kApiInstanceNames[api])).newTagSet(monitor::TagKey::kUid, table);
  config.ioTagCaches[api] = IOTagCache::create(tags);
  return config;
}

Result<std::shared_ptr<ResolvedTableConfig>> KvCacheClient::getTableConfig(const std::string &table) const {
  auto configs = getEffectiveConfig();
  if (!configs) {
    return makeError(StorageClientCode::kNotInitialized, "effective config not initialized");
  }
  auto it = configs->tables.find(table);
  if (it == configs->tables.end()) {
    return MAKE_ERROR_F(StorageClientCode::kInvalidArg, "unknown table: {}", table);
  }
  return it->second;
}

Result<std::shared_ptr<ResolvedTableConfig>> KvCacheClient::validateAndGetConfig(const std::string &table) const {
  RETURN_ON_ERROR(validateTableName(table));
  return getTableConfig(table);
}

// ============================================================================
// CrEcMapping
// Ref: blob CrEcMapping in blob/StorageClientBlobImpl.h
// ============================================================================

bool KvCacheClient::CrEcMapping::needUpdate(const std::shared_ptr<flat::RoutingInfo> routing) {
  if (routing->crEcMappings.size() != mappings.size()) {
    return true;
  }
  for (auto &[id, mapping] : routing->crEcMappings) {
    if (!mappings.contains(id) || mappings[id] != mapping) {
      return true;
    }
  }
  return false;
}

Result<std::shared_ptr<KvCacheClient::CrEcMapping>> KvCacheClient::CrEcMapping::create(
    std::shared_ptr<const flat::RoutingInfo> routing) {
  std::unordered_map<flat::CrEcMappingId, flat::CrEcMappingInfo> newMappings;
  std::unordered_map<flat::ChainId, MappingInfo> newChainsMapping;

  for (auto &[id, mapping] : routing->crEcMappings) {
    newMappings[id] = mapping;
    if (mapping.crChainTableVersion == flat::ChainTableVersion(0)) {
      XLOGF(DFATAL, "KvCache CR/EC mapping id {}, cr table version == 0", id);
      return makeError(StorageClientCode::kFoundBug, "invalid CR/EC mapping");
    }
    auto table = routing->getChainTable(mapping.crChainTableId, mapping.crChainTableVersion);
    if (!table) {
      XLOGF(DFATAL,
            "KvCache CR/EC mapping id {}, CR chain table not found, tableId={} version={}",
            id,
            mapping.crChainTableId,
            mapping.crChainTableVersion);
      return MAKE_ERROR_F(StorageClientCode::kRoutingError,
                          "CR chain table not found, tableId={} version={}",
                          mapping.crChainTableId,
                          mapping.crChainTableVersion);
    }
    for (auto [crChainIdx, crChain] : folly::enumerate(table->chains)) {
      auto groupIdx = static_cast<uint32_t>(crChainIdx / mapping.crGroupSize);
      MappingInfo info{mapping.ecChainTableId, mapping.ecChainTableVersion, groupIdx, mapping.encodingArgs};
      auto existing = newChainsMapping.find(crChain);
      if (existing != newChainsMapping.end() &&
          (existing->second.ecTableId != info.ecTableId || existing->second.ecTableVersion != info.ecTableVersion ||
           existing->second.ecGroupId != info.ecGroupId)) {
        XLOGF(DFATAL,
              "KvCache: invalid mapping, chain {}, ({},{},{}) != ({},{},{})",
              crChain,
              existing->second.ecTableId,
              existing->second.ecTableVersion,
              existing->second.ecGroupId,
              info.ecTableId,
              info.ecTableVersion,
              info.ecGroupId);
        return makeError(StorageClientCode::kFoundBug);
      }
      newChainsMapping[crChain] = info;
    }
  }
  return std::make_shared<CrEcMapping>(CrEcMapping{newMappings, newChainsMapping});
}

}  // namespace hf3fs::kvcache
