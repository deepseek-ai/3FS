#include "QueryChunk.h"

#include <folly/Conv.h>
#include <folly/Random.h>

#include "AdminEnv.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/serde/Serde.h"
#include "common/utils/FileUtils.h"
#include "common/utils/RapidCsv.h"
#include "common/utils/Result.h"
#include "fbs/storage/Common.h"

namespace hf3fs::client::cli {
namespace {

auto getParser() {
  argparse::ArgumentParser parser("query-chunk");
  parser.add_argument("-c", "--chain-id").scan<'u', flat::ChainId::UnderlyingType>();
  parser.add_argument("--chunk")
      .default_value(std::string{})
      .help("chunk id: hex, or semantic (e.g. 'Data inode=0x... chunk=N', 'Kv:Data table=T key=K')");
  parser.add_argument("--read").default_value(false).implicit_value(true);
  parser.add_argument("--rewrite").default_value(false).implicit_value(true);
  parser.add_argument("--index").default_value(uint32_t{0}).scan<'u', uint32_t>();
  parser.add_argument("--touch").default_value(false).implicit_value(true);
  parser.add_argument("--remove").default_value(false).implicit_value(true);
  parser.add_argument("--update-access-ts-primary").default_value(false).implicit_value(true);
  parser.add_argument("--update-access-ts-secondary").default_value(false).implicit_value(true);
  parser.add_argument("-o", "--output");
  parser.add_argument("--raw").default_value(false).implicit_value(true).help(
      "bypass the blob layer and operate on raw chunks");
  return parser;
}

CoTryTask<Dispatcher::OutputTable> handleQueryChunk(IEnv &ienv,
                                                    const argparse::ArgumentParser &parser,
                                                    const Dispatcher::Args &args) {
  [[maybe_unused]] auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  Dispatcher::OutputTable table;

  auto chunkResult = storage::ChunkId::fromVerboseString(parser.get<std::string>("--chunk"));
  CO_RETURN_AND_LOG_ON_ERROR(chunkResult);
  auto chunk = *chunkResult;

  storage::QueryChunkReq req;
  req.chunkId = chunk;
  auto chainIdResult = parser.present<flat::ChainId::UnderlyingType>("-c");
  if (chainIdResult.has_value()) {
    req.chainId = flat::ChainId{chainIdResult.value()};
  } else {
    CO_RETURN_AND_LOG_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(true));
    auto routingInfo = env.mgmtdClientGetter()->getRoutingInfo()->raw();
    if (routingInfo == nullptr) {
      co_return makeError(StorageClientCode::kRoutingError, "routing info is null");
    }

    auto metaChunk = meta::ChunkId::unpack(chunk.data());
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
    req.chainId = *chainResult;
  }

  // By default use the admin storage client as-is. With --raw, bypass the blob layer and operate
  // on the underlying storage client directly.
  auto baseClient = env.storageClientGetter();
  storage::client::StorageClient *client = baseClient.get();
  if (parser.get<bool>("--raw")) {
    if (auto *blob = dynamic_cast<storage::client::blob::StorageClientBlobImpl *>(baseClient.get())) {
      client = &blob->getRawClient();
    }
  } else {
    fmt::println(stderr,
                 "Note: running through blob layer (no --raw). Only blob-format chunks "
                 "(Data/Meta/GC/EC prefix) are visible. Use --raw to query raw chunks directly.");
  }
  auto res = co_await client->queryChunk(req);
  CO_RETURN_AND_LOG_ON_ERROR(res);
  std::cout << serde::toJsonString(*res, false, true) << std::endl;

  auto chunkSize = 512_KB;
  storage::InlineData inlineData;
  for (auto &info : *res) {
    if (info.hasValue()) {
      chunkSize = info->meta->innerFileId.chunkSize;
      inlineData = info->meta->inlineData;
    }
  }

  auto doRead = parser.get<bool>("--read");
  auto doRewrite = parser.get<bool>("--rewrite");
  if (doRead || (doRewrite && inlineData.empty())) {
    auto index = parser.get<uint32_t>("--index");
    auto rdmabufPool = net::RDMABufPool::create(64_MB, 4);
    auto buffer = co_await rdmabufPool->allocate();
    if (UNLIKELY(!buffer)) {
      XLOGF(ERR, "allocate buffer failed");
      co_return makeError(RPCCode::kRDMANoBuf);
    }
    auto readBuffer = storage::client::IOBuffer{buffer};
    std::vector<storage::client::ReadIO> batch;
    storage::client::ReadOptions readOptions;
    readOptions.set_enableChecksum(true);
    readOptions.set_updateAccessTsPrimary(parser.get<bool>("--update-access-ts-primary"));
    readOptions.set_updateAccessTsSecondary(parser.get<bool>("--update-access-ts-secondary"));
    readOptions.targetSelection().set_mode(storage::client::TargetSelectionMode::ManualMode);
    readOptions.targetSelection().set_targetIndex(index);
    auto readIO = client->createReadIO(req.chainId, req.chunkId, 0, chunkSize, (uint8_t *)buffer.ptr(), &readBuffer);
    batch.push_back(std::move(readIO));
    auto result = co_await client->batchRead(batch, env.userInfo, readOptions);
    CO_RETURN_AND_LOG_ON_ERROR(result);
    fmt::println("result: {}", batch.front().result);
    CO_RETURN_AND_LOG_ON_ERROR(batch.front().result.lengthInfo);

    auto output = parser.present<std::string>("--output");
    if (output && !output->empty()) {
      std::string data{(const char *)buffer.ptr(), batch.front().result.lengthInfo.value()};
      CO_RETURN_AND_LOG_ON_ERROR(storeToFile(output.value(), data));
    }

    if (doRewrite && inlineData.empty()) {
      auto length = batch.front().result.lengthInfo.value();
      std::vector<storage::client::WriteIO> writeBatch;
      storage::client::WriteOptions writeOptions;
      auto writeIO =
          client->createWriteIO(req.chainId, req.chunkId, 0, length, chunkSize, (uint8_t *)buffer.ptr(), &readBuffer);
      writeBatch.push_back(std::move(writeIO));
      auto writeResult = co_await client->batchWrite(writeBatch, env.userInfo, writeOptions);
      CO_RETURN_AND_LOG_ON_ERROR(writeResult);
      fmt::println("rewrite result: {}", writeBatch.front().result);
    }
  }

  if (doRewrite && !inlineData.empty()) {
    auto length = static_cast<uint32_t>(inlineData.size());
    auto rdmabufPool = net::RDMABufPool::create(64_MB, 4);
    auto buffer = co_await rdmabufPool->allocate();
    if (UNLIKELY(!buffer)) {
      XLOGF(ERR, "allocate buffer failed");
      co_return makeError(RPCCode::kRDMANoBuf);
    }
    memcpy(buffer.ptr(), inlineData.data(), length);
    auto writeBuffer = storage::client::IOBuffer{buffer};
    std::vector<storage::client::WriteIO> writeBatch;
    storage::client::WriteOptions writeOptions;
    auto writeIO = client->createWriteIO(req.chainId,
                                         req.chunkId,
                                         0,
                                         length,
                                         chunkSize,
                                         (uint8_t *)buffer.ptr(),
                                         &writeBuffer,
                                         storage::UpdateFlags::InlineChunk,
                                         storage::ETag{},
                                         storage::ETag{});
    writeBatch.push_back(std::move(writeIO));
    auto writeResult = co_await client->batchWrite(writeBatch, env.userInfo, writeOptions);
    CO_RETURN_AND_LOG_ON_ERROR(writeResult);
    fmt::println("rewrite (inline) result: {}", writeBatch.front().result);
  }

  auto doTouch = parser.get<bool>("--touch");
  if (doTouch) {
    auto rdmabufPool = net::RDMABufPool::create(64_MB, 4);
    auto buffer = co_await rdmabufPool->allocate();
    if (UNLIKELY(!buffer)) {
      XLOGF(ERR, "allocate buffer failed");
      co_return makeError(RPCCode::kRDMANoBuf);
    }
    auto writeBuffer = storage::client::IOBuffer{buffer};
    std::vector<storage::client::WriteIO> batch;
    storage::client::WriteOptions writeOptions;
    auto writeIO =
        client->createWriteIO(req.chainId, req.chunkId, 0, 0, chunkSize, (uint8_t *)buffer.ptr(), &writeBuffer);
    batch.push_back(std::move(writeIO));
    auto result = co_await client->batchWrite(batch, env.userInfo, writeOptions);
    CO_RETURN_AND_LOG_ON_ERROR(result);
    fmt::println("result: {}", batch.front().result);
  }

  auto doRemove = parser.get<bool>("--remove");
  if (doRemove) {
    fmt::println("Are you sure to delete this chunks {}?", chunk);
    uint32_t expected = folly::Random::rand32() % 100;
    auto prompt = fmt::format("Type '{}' to confirm: ", expected);
    uint32_t input = 0;
    if (scn::prompt(prompt.data(), "{}", input) && expected == input) {
    } else {
      XLOG(ERR, "invalid input");
      co_return table;
    }

    std::vector<storage::client::RemoveChunksOp> batch;
    storage::client::WriteOptions writeOptions;
    // rangeEndForCurrentChunk() marks the op as "remove exactly req.chunkId": the storage client
    // sends it as an exact single-chunk remove through the update path.  incrementedAsBigEndian()
    // would instead be a range remove that also matches longer ids extending req.chunkId
    // (kvcache/blob_kv keys are variable-length), and the descending range scan would then remove
    // such an extension first.
    auto removeIO = client->createRemoveOp(req.chainId, req.chunkId, req.chunkId.rangeEndForCurrentChunk(), 1);
    batch.push_back(std::move(removeIO));
    auto result = co_await client->removeChunks(batch, env.userInfo, writeOptions);
    CO_RETURN_AND_LOG_ON_ERROR(result);
    fmt::println("result: {}", batch.front().result);
  }

  co_return table;
}

}  // namespace

CoTryTask<void> registerQueryChunkHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, handleQueryChunk);
}

}  // namespace hf3fs::client::cli
