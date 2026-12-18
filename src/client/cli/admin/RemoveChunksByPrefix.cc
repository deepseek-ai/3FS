#include <folly/logging/xlog.h>
#include <vector>

#include "AdminEnv.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/IEnv.h"
#include "client/cli/common/Utils.h"
#include "client/storage/StorageClient.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "scn/scn.h"

namespace hf3fs::client::cli {
namespace {

auto getParser() {
  argparse::ArgumentParser parser("remove-chunks-by-prefix");
  parser.add_argument("-c", "--chain-id").scan<'u', flat::ChainId::UnderlyingType>().required();
  parser.add_argument("-b", "--batch-size").default_value(uint32_t{256}).scan<'u', uint32_t>();
  parser.add_argument("--confirm-to-remove-all-chunks").default_value(false).implicit_value(true);
  parser.add_argument("--raw").default_value(false).implicit_value(true).help(
      "bypass the blob layer and remove raw chunks");
  return parser;
}

CoTryTask<Dispatcher::OutputTable> removeChunksByPrefix(IEnv &ienv,
                                                        const argparse::ArgumentParser &parser,
                                                        const Dispatcher::Args &args) {
  auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  ENSURE_USAGE(env.mgmtdClientGetter);
  Dispatcher::OutputTable table;

  auto chainId = flat::ChainId{parser.get<flat::ChainId::UnderlyingType>("-c")};
  auto batchSize = parser.get<uint32_t>("-b");
  auto removeAll = parser.get<bool>("--confirm-to-remove-all-chunks");

  std::string prefix{"\xff"};
  XLOGF_IF(FATAL, prefix.length() != 1, "bad prefix {}", prefix.length());
  XLOGF_IF(FATAL, uint8_t(prefix[0]) != 0xff, "bad prefix");
  if (removeAll) {
    fmt::println("Are you sure to delete ALL chunks in chain {}?", chainId);
    std::string userInput;
    if (scn::prompt("Type 'sure' to confirm: ", "{}", userInput) && userInput == "sure") {
      prefix = "";
    } else {
      XLOG(ERR, "invalid input");
      co_return table;
    }
  }

  // By default use the admin storage client as-is (blob layer). With --raw, bypass the blob layer
  // and remove chunks via the underlying storage client.
  auto baseClient = env.storageClientGetter();
  storage::client::StorageClient *client = baseClient.get();
  if (parser.get<bool>("--raw")) {
    if (auto *blob = dynamic_cast<storage::client::blob::StorageClientBlobImpl *>(baseClient.get())) {
      client = &blob->getRawClient();
    }
  } else {
    fmt::println(stderr,
                 "Note: running through blob layer (no --raw). Only blob-format chunks "
                 "(Data/Meta/GC/EC prefix) will be removed. Use --raw to operate on raw chunks directly.");
  }

  uint64_t cnt = 0;
  while (true) {
    auto removeOp = client->createRemoveOp(chainId,
                                           storage::ChunkId(std::string_view{prefix}),
                                           storage::ChunkId(std::string_view{prefix + "\xff\xff\xff\xff"}),
                                           batchSize);
    std::vector<storage::client::RemoveChunksOp> removeOps;
    removeOps.push_back(std::move(removeOp));
    co_await client->removeChunks(removeOps, flat::UserInfo{});

    auto &result = removeOps[0].result;
    CO_RETURN_AND_LOG_ON_ERROR(result.statusCode);

    cnt += result.numChunksRemoved;
    XLOGF(WARNING, "removed {} chunks", cnt);
    if (!result.moreChunksInRange) {
      break;
    }
  }

  co_return table;
}

}  // namespace

CoTryTask<void> registerRemoveChunksByPrefixHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, removeChunksByPrefix);
}

}  // namespace hf3fs::client::cli
