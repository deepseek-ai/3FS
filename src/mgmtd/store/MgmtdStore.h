#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/kv/ITransaction.h"
#include "common/utils/Coroutine.h"
#include "common/utils/UtcTime.h"
#include "fbs/mgmtd/ChainInfo.h"
#include "fbs/mgmtd/ChainTable.h"
#include "fbs/mgmtd/ConfigInfo.h"
#include "fbs/mgmtd/CrEcMappingInfo.h"
#include "fbs/mgmtd/MgmtdLeaseInfo.h"
#include "fbs/mgmtd/PersistentNodeInfo.h"
#include "fbs/mgmtd/RoutingInfo.h"

namespace hf3fs::mgmtd {
class MgmtdStore {
 public:
  MgmtdStore() = default;

  // return current lease
  CoTryTask<flat::MgmtdLeaseInfo> extendLease(kv::IReadWriteTransaction &txn,
                                              const flat::PersistentNodeInfo &nodeInfo,
                                              std::chrono::microseconds leaseLength,
                                              UtcTime now,
                                              flat::ReleaseVersion rv = flat::ReleaseVersion::fromVersionInfo(),
                                              bool checkReleaseVersion = true);
  // With `leaseStart`, also requires the stored lease to be that same lease (not a later lease of
  // the same node).
  CoTryTask<void> ensureLeaseValid(kv::IReadOnlyTransaction &txn,
                                   flat::NodeId nodeId,
                                   UtcTime now,
                                   std::optional<UtcTime> leaseStart = std::nullopt);

  CoTryTask<void> storeNodeInfo(kv::IReadWriteTransaction &txn, const flat::PersistentNodeInfo &info);
  CoTryTask<void> clearNodeInfo(kv::IReadWriteTransaction &txn, flat::NodeId nodeId);
  CoTryTask<std::optional<flat::PersistentNodeInfo>> loadNodeInfo(kv::IReadOnlyTransaction &txn,
                                                                  flat::NodeId nodeId,
                                                                  bool snapshotLoad = false);

  CoTryTask<flat::RoutingInfoVersion> loadRoutingInfoVersion(kv::IReadOnlyTransaction &txn);
  CoTryTask<void> storeRoutingInfoVersion(kv::IReadWriteTransaction &txn, flat::RoutingInfoVersion version);

  CoTryTask<std::vector<flat::PersistentNodeInfo>> loadAllNodes(kv::IReadOnlyTransaction &txn);

  CoTryTask<std::optional<flat::MgmtdLeaseInfo>> loadMgmtdLeaseInfo(kv::IReadOnlyTransaction &txn);

  CoTryTask<flat::MgmtdLeaseInfo> storeMgmtdLeaseInfo(kv::IReadWriteTransaction &txn,
                                                      const flat::MgmtdLeaseInfo &leaseInfo);

  CoTryTask<void> storeConfig(kv::IReadWriteTransaction &txn, flat::NodeType nodeType, const flat::ConfigInfo &info);

  CoTryTask<std::vector<std::pair<flat::NodeType, flat::ConfigInfo>>> loadAllConfigs(kv::IReadOnlyTransaction &txn);

  CoTryTask<std::optional<flat::ConfigInfo>> loadLatestConfig(kv::IReadOnlyTransaction &txn, flat::NodeType type);

  CoTryTask<std::optional<flat::ConfigInfo>> loadConfig(kv::IReadOnlyTransaction &txn,
                                                        flat::NodeType type,
                                                        flat::ConfigVersion version);

  CoTryTask<void> storeChainTable(kv::IReadWriteTransaction &txn,
                                  const flat::ChainTable &chainTable,
                                  bool compress = false,
                                  uint64_t compressMinSize = 0);

  CoTryTask<std::vector<flat::ChainTable>> loadAllChainTables(kv::IReadOnlyTransaction &txn);

  CoTryTask<void> storeChainInfo(kv::IReadWriteTransaction &txn, const flat::ChainInfo &chainInfo);

  CoTryTask<void> clearChainInfo(kv::IReadWriteTransaction &txn, flat::ChainId chainId);

  CoTryTask<std::vector<flat::ChainInfo>> loadAllChains(kv::IReadOnlyTransaction &txn);

  // snapshot=false adds a read-conflict range so concurrent writers of the chain record
  // (e.g. UpdateChain) conflict with this transaction.
  CoTryTask<std::optional<flat::ChainInfo>> loadChainInfo(kv::IReadOnlyTransaction &txn,
                                                          flat::ChainId cid,
                                                          bool snapshot = true);

  // test only
  CoTryTask<void> storeRoutingInfo(kv::IReadWriteTransaction &txn, const flat::RoutingInfo &routingInfo);

  CoTryTask<void> storeUniversalTags(kv::IReadWriteTransaction &txn,
                                     std::string_view id,
                                     const std::vector<flat::TagPair> &tags);

  CoTryTask<std::vector<flat::TagPair>> loadUniversalTags(kv::IReadOnlyTransaction &txn, std::string_view id);

  CoTryTask<std::vector<std::pair<String, std::vector<flat::TagPair>>>> loadAllUniversalTags(
      kv::IReadOnlyTransaction &txn);

  CoTryTask<void> clearUniversalTags(kv::IReadWriteTransaction &txn, std::string_view id);

  CoTryTask<void> shutdownAllChains(kv::IReadWriteTransaction &txn);

  // snapshot=false adds a read-conflict range so concurrent writers of the target record
  // (e.g. UpdateChain REMOVE clearing it) conflict with this transaction.
  CoTryTask<std::optional<flat::TargetInfo>> loadTargetInfo(kv::IReadOnlyTransaction &txn,
                                                            flat::TargetId tid,
                                                            bool snapshot = true);

  CoTryTask<void> storeTargetInfo(kv::IReadWriteTransaction &txn, const flat::TargetInfo &ti);

  CoTryTask<void> clearTargetInfo(kv::IReadWriteTransaction &txn, flat::TargetId tid);

  CoTryTask<std::vector<flat::TargetInfo>> loadTargetsFrom(kv::IReadOnlyTransaction &txn, flat::TargetId tid);

  CoTryTask<void> storeCrEcMappingInfo(kv::IReadWriteTransaction &txn, const flat::CrEcMappingInfo &mi);

  CoTryTask<void> clearCrEcMappingInfo(kv::IReadWriteTransaction &txn, flat::CrEcMappingId mid);

  CoTryTask<std::optional<flat::CrEcMappingInfo>> loadCrEcMappingInfo(kv::IReadOnlyTransaction &txn,
                                                                      flat::CrEcMappingId mid);

  CoTryTask<std::vector<flat::CrEcMappingInfo>> loadAllCrEcMappingInfo(kv::IReadOnlyTransaction &txn);
};
}  // namespace hf3fs::mgmtd
