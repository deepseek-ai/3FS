#include "KvCacheAdminUtils.h"

#include "client/kvcache/KvCacheChainMapping.h"
#include "fmt/core.h"

namespace hf3fs::client::cli {

Result<Void> validateKvTable(const AdminEnv &env, const std::string &tableName) {
  const auto &kvConfig = env.kvCacheConfigGetter();
  bool tableFound = false;
  const auto &tableConfigs = kvConfig.table_configs();
  for (const auto &tc : tableConfigs) {
    if (tc.name() == tableName) {
      tableFound = true;
      break;
    }
  }
  if (!tableFound) {
    return makeError(StatusCode::kInvalidArg, fmt::format("table '{}' not found in kvcache config", tableName));
  }
  return Void{};
}

Result<std::shared_ptr<kvcache::KvCacheClient>> createKvClient(AdminEnv &env, const std::string &tableName) {
  auto client = env.kvCacheClientGetter();
  RETURN_ON_ERROR(client->getTableConfig(tableName));
  return client;
}

Result<std::vector<flat::ChainId>> resolveChains(kvcache::KvCacheClient &client,
                                                 const std::string &table,
                                                 std::optional<flat::ChainId> chainIdOpt) {
  if (chainIdOpt) {
    return std::vector<flat::ChainId>{*chainIdOpt};
  }
  return client.getAllCRChainIds(table);
}

std::string encodingTypeName(erasure_coding::EncodingType type) {
  using erasure_coding::EncodingType;
  switch (type) {
    case EncodingType::JERASURE_RS_CAUCHY:
      return "JERASURE_RS_CAUCHY";
    case EncodingType::JERASURE_RS_VAND:
      return "JERASURE_RS_VAND";
    case EncodingType::ISA_L_RS_CAUCHY:
      return "ISA_L_RS_CAUCHY";
    case EncodingType::ISA_L_RS_VAND:
      return "ISA_L_RS_VAND";
    case EncodingType::LIBERASURECODE_RS_VAND:
      return "LIBERASURECODE_RS_VAND";
  }
  return fmt::format("UNKNOWN({})", static_cast<int>(type));
}

void printEcGroupList(std::string_view title,
                      const std::vector<kvcache::KvCacheEcGroup> &groups,
                      const kvcache::KvCacheBlobMeta &meta) {
  fmt::println("  {} ({}):", title, groups.size());
  for (size_t i = 0; i < groups.size(); i++) {
    const auto &g = groups[i];
    auto fragLen = g.ecDataFragments > 0 ? fmt::format("{}", meta.fragmentLength(g.ecDataFragments)) : std::string("-");
    fmt::println("    [{}] table={}(v{}) group={} k+m={}+{}(total {}) off={} enc={} fragLen={} etag={}",
                 i,
                 g.ecChainTable.value,
                 g.ecChainTableVer.value,
                 g.ecGroupId.value,
                 g.ecDataFragments,
                 g.ecParityFragments,
                 g.totalFragments(),
                 g.ecOffset,
                 encodingTypeName(g.ecEncoding),
                 fragLen,
                 g.etag.empty() ? std::string("(none/inherits blob etag)") : fmt::format("{}", g.etag));
  }
}

}  // namespace hf3fs::client::cli
