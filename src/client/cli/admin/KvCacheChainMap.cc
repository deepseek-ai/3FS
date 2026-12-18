#include "KvCacheChainMap.h"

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
  argparse::ArgumentParser parser("kvcache-chain-map");
  parser.add_argument("--table").required().help("table name");
  parser.add_argument("--root").required().help("root key of the tree (raw or b'hex')");
  return parser;
}

CoTryTask<Dispatcher::OutputTable> handle(IEnv &ienv,
                                          const argparse::ArgumentParser &parser,
                                          const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  Dispatcher::OutputTable table;

  auto tableName = parser.get<std::string>("--table");
  auto rootStr = parser.get<std::string>("--root");
  auto rootResult = parseDisplayKey(rootStr);
  CO_RETURN_AND_LOG_ON_ERROR(rootResult);
  auto &root = *rootResult;

  // Create client.
  auto clientResult = createKvClient(env, tableName);
  CO_RETURN_AND_LOG_ON_ERROR(clientResult);
  auto &kvClient = *clientResult;

  // Get resolved config (contains chain_mapper + chains_per_tree).
  auto tcResult = kvClient->getTableConfig(tableName);
  CO_RETURN_AND_LOG_ON_ERROR(tcResult);
  auto &tc = **tcResult;

  // Get all CR chain IDs.
  auto chainsResult = kvClient->getAllCRChainIds(tableName);
  CO_RETURN_AND_LOG_ON_ERROR(chainsResult);
  auto &chains = *chainsResult;

  fmt::println("=== Chain Map for root={} table={} ===", displayKey(root), tableName);
  fmt::println("  chains_per_tree: {}", tc.chains_per_tree);
  fmt::println("  total CR chains: {}", chains.size());
  fmt::println("");
  fmt::println("  {:>5}  {:>12}", "DEPTH", "CHAIN_ID");

  for (uint32_t depth = 0; depth < tc.chains_per_tree; ++depth) {
    kvcache::KvBlobKey blobKey(root, root, depth);
    auto chainResult = tc.chain_mapper->getCRChain(tableName, blobKey, chains, tc.chains_per_tree);
    CO_RETURN_AND_LOG_ON_ERROR(chainResult);
    fmt::println("  {:>5}  {:>12}", depth, chainResult->chainId.toUnderType());
  }

  co_return table;
}

}  // namespace

CoTryTask<void> registerKvCacheChainMapHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handle);
}

}  // namespace hf3fs::client::cli
