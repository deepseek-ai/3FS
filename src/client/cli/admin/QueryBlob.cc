#include "QueryBlob.h"

#include <folly/Conv.h>
#include <folly/container/Enumerate.h>
#include <folly/dynamic.h>
#include <memory>

#include "AdminEnv.h"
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
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/mgmtd/RoutingInfo.h"
#include "fbs/storage/Common.h"
#include "fmt/core.h"

namespace hf3fs::client::cli {
namespace {

auto getParser() {
  argparse::ArgumentParser parser("query-blob");
  parser.add_argument("-c", "--chain-id").scan<'u', flat::ChainId::UnderlyingType>();
  parser.add_argument("--blob").default_value(std::string{});
  parser.add_argument("--read").default_value(false).implicit_value(true);
  // parser.add_argument("--index").default_value(int32_t{-1}).scan<'i', int32_t>();
  // parser.add_argument("--touch").default_value(false).implicit_value(true);
  // parser.add_argument("-o", "--output");
  return parser;
}

CoTryTask<Dispatcher::OutputTable> hanedleQueryBlob(IEnv &ienv,
                                                    const argparse::ArgumentParser &parser,
                                                    const Dispatcher::Args &args) {
  [[maybe_unused]] auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  Dispatcher::OutputTable table;

  auto blobResult = storage::ChunkId::fromString(parser.get<std::string>("--blob"));
  CO_RETURN_AND_LOG_ON_ERROR(blobResult);
  auto blobId = *blobResult;
  auto doRead = parser.get<bool>("--read");

  // get chain id of this blob
  auto chainId = flat::ChainId();
  auto chainIdResult = parser.present<flat::ChainId::UnderlyingType>("-c");
  if (chainIdResult.has_value()) {
    chainId = flat::ChainId{chainIdResult.value()};
  } else {
    CO_RETURN_AND_LOG_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(true));
    auto routingInfo = env.mgmtdClientGetter()->getRoutingInfo()->raw();
    if (routingInfo == nullptr) {
      co_return makeError(StorageClientCode::kRoutingError, "routing info is null");
    }

    auto metaChunk = meta::ChunkId::unpack(blobId.data());
    CO_RETURN_AND_LOG_ON_ERROR(metaChunk);
    auto statResult = co_await env.metaClientGetter()->stat(env.userInfo, metaChunk->inode(), std::nullopt, false);
    CO_RETURN_AND_LOG_ON_ERROR(statResult);
    meta::Inode &inode = *statResult;
    std::cout << fmt::format("stat: {}", serde::toJsonString(inode, false, true)) << std::endl;
    if (!inode.isFile()) {
      co_return makeError(StatusCode::kInvalidArg, "not a file");
    }

    const auto &file = inode.asFile();
    auto offset = metaChunk->chunk() * file.layout.chunkSize;
    auto chainResult = file.getChainId(inode, offset, *routingInfo);
    CO_RETURN_AND_LOG_ON_ERROR(chainResult);
    chainId = *chainResult;
  }

  auto client = std::dynamic_pointer_cast<storage::client::blob::StorageClientBlobImpl>(env.storageClientGetter());
  if (!client) {
    co_return makeError(StatusCode::kInvalidArg, "not blob client");
  }

  auto rdmabuf = net::RDMABuf::allocate(client->getConfig().traffic_control().read().max_batch_size());
  if (UNLIKELY(!rdmabuf)) {
    XLOGF(ERR, "allocate buffer failed");
    co_return makeError(RPCCode::kRDMANoBuf);
  }
  auto iobuf = storage::client::IOBuffer(rdmabuf);
  auto result = co_await client->readCR(chainId, blobId, 0, doRead ? rdmabuf.size() : 0, rdmabuf);
  CO_RETURN_ON_ERROR(result);

  if (result->dataResult) {
    std::cout << fmt::format("data@{}: {}", chainId, serde::toJsonString(result->dataResult, false, true)) << std::endl;
  }
  if (result->blobMeta) {
    std::cout << fmt::format("meta@{}: {}", chainId, serde::toJsonString(*result->blobMeta, false, true)) << std::endl;
  }
  if (result->gcInfo) {
    std::cout << fmt::format("gc@{}: {}", chainId, serde::toJsonString(*result->gcInfo, false, true)) << std::endl;
  }

  auto routingInfo = env.mgmtdClientGetter()->getRoutingInfo();
  if (routingInfo == nullptr) {
    co_return makeError(StorageClientCode::kRoutingError, "routing info is null");
  }

  // read fragments one by one
  std::vector<flat::ChainId> fragments;
  if (result->blobMeta) {
    auto chains = result->blobMeta->ecChains(routingInfo);
    CO_RETURN_ON_ERROR(chains);
    fragments = *chains;
  } else if (result->gcInfo) {
    auto chains = result->gcInfo->ecChains(routingInfo);
    CO_RETURN_ON_ERROR(chains);
    fragments = *chains;
  }
  for (auto [idx, chain] : folly::enumerate(fragments)) {
    auto readIO = client->getRawClient().createReadIO(
        chain,
        storage::client::blob::getChunkId(blobId, storage::client::blob::ChunkType::ECFragmentChunk),
        0,
        doRead ? rdmabuf.size() : 0,
        rdmabuf.ptr(),
        &iobuf);
    auto result = co_await client->getRawClient().read(readIO, env.userInfo);
    CO_RETURN_ON_ERROR(result);

    if (!readIO.status()) {
      if (readIO.statusCode() != StorageClientCode::kChunkNotFound) {
        co_return MAKE_ERROR_F(readIO.statusCode(),
                               "read fragment {}@{} failed, error {}",
                               idx,
                               chain,
                               readIO.status());
      }
    }
    std::cout << fmt::format("fragment {}@{}: {}", idx, chain, serde::toJsonString(readIO.result, false, true))
              << std::endl;
  }

  co_return table;
}

}  // namespace

CoTryTask<void> registerQueryBlobHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, hanedleQueryBlob);
}

}  // namespace hf3fs::client::cli