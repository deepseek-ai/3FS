#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "AdminEnv.h"
#include "KvCacheEcSummary.h"
#include "client/kvcache/KvCacheClient.h"
#include "client/kvcache/KvCacheKey.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"

namespace hf3fs::client::cli {

using kvcache::displayKey;
using kvcache::parseDisplayKey;

/// Validate that the given table exists in the kvcache config from AdminEnv.
Result<Void> validateKvTable(const AdminEnv &env, const std::string &tableName);

/// Validate table and return shared KvCacheClient from AdminEnv.
Result<std::shared_ptr<kvcache::KvCacheClient>> createKvClient(AdminEnv &env, const std::string &tableName);

/// Get all CR chain IDs for a table: if chainIdOpt is set use that single chain,
/// otherwise query all chains from the client.
Result<std::vector<flat::ChainId>> resolveChains(kvcache::KvCacheClient &client,
                                                 const std::string &table,
                                                 std::optional<flat::ChainId> chainIdOpt);

/// Human-readable name for an EC encoding type (e.g. "ISA_L_RS_VAND").
std::string encodingTypeName(erasure_coding::EncodingType type);

/// Print a titled list of EC groups (one compact line per group) for kvcache-get. Used for a blob's
/// own ec_groups as well as a GcChunk's pendingGroups / removingGroups so all three render identically.
/// `meta` supplies the blob length needed to derive each group's fragment length.
void printEcGroupList(std::string_view title,
                      const std::vector<kvcache::KvCacheEcGroup> &groups,
                      const kvcache::KvCacheBlobMeta &meta);

}  // namespace hf3fs::client::cli
