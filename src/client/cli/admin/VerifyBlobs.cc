#include "VerifyBlobs.h"

#include <cstdint>
#include <folly/Conv.h>
#include <folly/container/Enumerate.h>
#include <folly/dynamic.h>
#include <folly/json.h>
#include <fstream>
#include <memory>
#include <optional>
#include <string>

#include "AdminEnv.h"
#include "analytics/SerdeObjectWriter.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientImpl.h"
#include "client/storage/blob/Blob.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/net/ib/RDMABuf.h"
#include "common/serde/Serde.h"
#include "common/utils/FileUtils.h"
#include "common/utils/RapidCsv.h"
#include "common/utils/Result.h"
#include "fbs/meta/Schema.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/mgmtd/RoutingInfo.h"
#include "fbs/storage/Common.h"
#include "fmt/core.h"

namespace hf3fs::client::cli {
namespace {

auto getParser() {
  argparse::ArgumentParser parser("verify-blobs");
  parser.add_argument("--input");
  parser.add_argument("--output");
  return parser;
}

CoTryTask<Dispatcher::OutputTable> handleVerifyBlobs(IEnv &ienv,
                                                     const argparse::ArgumentParser &parser,
                                                     const Dispatcher::Args &args) {
  auto input = parser.get<std::string>("--input");
  auto output = parser.get<std::string>("--output");

  Dispatcher::OutputTable table;
  std::ifstream ifile(input);
  std::vector<std::pair<flat::ChainId, storage::ChunkId>> blobs;
  std::string line;
  while (ifile >> line) {
    auto d = folly::parseJson(line);
    auto chainId = flat::ChainId(d["chainId"].asInt());
    auto blobId = storage::ChunkId::fromString(d["blobId"].asString());
    CO_RETURN_ON_ERROR(blobId);
    blobs.push_back(std::pair<flat::ChainId, storage::ChunkId>(chainId, *blobId));
  }

  auto &env = dynamic_cast<AdminEnv &>(ienv);
  auto client = std::dynamic_pointer_cast<storage::client::blob::StorageClientBlobImpl>(env.storageClientGetter());
  if (!client) {
    co_return makeError(StatusCode::kInvalidArg, "not blob client");
  }

  constexpr size_t kBatchSize = 32;

  size_t numFailure = 0, numBroken = 0;
  std::ofstream ofile(output);
  for (size_t idx = 0; idx < blobs.size(); idx += kBatchSize) {
    std::vector<std::pair<flat::ChainId, storage::ChunkId>> batch;
    for (size_t j = idx; j < idx + kBatchSize && j < blobs.size(); j++) {
      batch.push_back(blobs[j]);
    }
    auto result = co_await client->verifyBlobs(batch);
    CO_RETURN_ON_ERROR(result);
    for (auto &r : *result) {
      ofile << serde::toJsonString(r) << std::endl;
      if (!r.error.empty()) numFailure++;
      if (!r.broken.empty()) numBroken++;
    }
  }

  fmt::println("{} blobs, {} failure, {} broken", blobs.size(), numFailure, numBroken);

  co_return table;
}

}  // namespace

CoTryTask<void> registerVerifyBlobsHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handleVerifyBlobs);
}

}  // namespace hf3fs::client::cli