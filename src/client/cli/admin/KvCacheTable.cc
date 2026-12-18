#include "KvCacheTable.h"

#include <folly/ScopeGuard.h>
#include <string>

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
  argparse::ArgumentParser parser("kvcache-table");
  parser.add_argument("--table").required().help("table name");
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

  // Create client.
  auto clientResult = createKvClient(env, tableName);
  CO_RETURN_AND_LOG_ON_ERROR(clientResult);
  auto &kvClient = *clientResult;

  // Get resolved table config.
  auto tcResult = kvClient->getTableConfig(tableName);
  CO_RETURN_AND_LOG_ON_ERROR(tcResult);
  auto &tc = **tcResult;

  // Get CR chains.
  auto chainsResult = kvClient->getAllCRChainIds(tableName);
  CO_RETURN_AND_LOG_ON_ERROR(chainsResult);
  auto &chains = *chainsResult;

  fmt::println("=== Table: {} ===", tableName);
  fmt::println("  chains_per_tree:                {}", tc.chains_per_tree);
  fmt::println("  cr_chain_table_id:              {}", tc.cr_chain_table_id.toUnderType());
  fmt::println("  cr_chain_table_version:         {}", tc.cr_chain_table_version.toUnderType());
  fmt::println("  chain_mapper:                   {}", tc.chain_mapper_name);
  fmt::println("  direct_write_ec_threshold:      {}", static_cast<uint64_t>(tc.direct_write_ec_threshold));
  fmt::println("  max_tolerated_failures:         {}", tc.max_tolerated_failures);
  fmt::println("  overwrite_existing_after:       {}", tc.overwrite_existing_after.toString());
  fmt::println("  overwrite_in_progress_after:    {}", tc.overwrite_in_progress_after.toString());
  fmt::println("  enable_reconstruct_on_read:     {}", tc.enable_reconstruct_on_read);
  fmt::println("  ec_read_prefer_data_fragments:  {}", tc.ec_read_prefer_data_fragments);
  fmt::println("  ec_read_extra_fragments:        {}", tc.ec_read_extra_fragments);
  fmt::println("  max_meta_chunk_size:            {}", static_cast<uint64_t>(tc.max_meta_chunk_size));

  fmt::println("  per_blob_ec_rollback:            {}", tc.per_blob_ec_rollback);
  fmt::println("  per_blob_ec_group.enabled:       {}", tc.per_blob_ec_group.has_value());
  if (tc.per_blob_ec_group) {
    const auto &pb = *tc.per_blob_ec_group;
    fmt::println("  per_blob_ec_group.chain_table:   {}@{}",
                 pb.chain_table_id.toUnderType(),
                 pb.chain_table_version.toUnderType());
    fmt::println("  per_blob_ec_group.k+m:           {}+{}", pb.data_fragments, pb.parity_fragments);
    fmt::println("  per_blob_ec_group.encoding_type:      {}", encodingTypeName(pb.encoding_type));
    fmt::println("  per_blob_ec_group.cr_group_size: {}", pb.cr_group_size);
    fmt::println("  per_blob_ec_group.ec_spread_factor: {}", pb.ec_spread_factor);
    fmt::println("  per_blob_ec_group.root_ratio:    {}", pb.root_ratio);
    fmt::println("  per_blob_ec_group.key_ratio:     {}", pb.key_ratio);
    fmt::println("  per_blob_ec_group.random_group_id:  {}", pb.random_group_id);
    fmt::println("  per_blob_ec_group.random_mode_select:   {}", pb.random_mode_select);
  }

  if (chains.empty()) {
    fmt::println("  CR chains:                      0");
  } else {
    fmt::println("  CR chains:                      {} ({} .. {})",
                 chains.size(),
                 chains.front().toUnderType(),
                 chains.back().toUnderType());
  }

  co_return table;
}

}  // namespace

CoTryTask<void> registerKvCacheTableHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handle);
}

}  // namespace hf3fs::client::cli
