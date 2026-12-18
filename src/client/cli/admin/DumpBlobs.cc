#include "DumpBlobs.h"

#include <cstdint>
#include <folly/Conv.h>
#include <folly/container/Enumerate.h>
#include <folly/dynamic.h>
#include <folly/json.h>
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
  argparse::ArgumentParser parser("dump-blobs");
  parser.add_argument("-c", "--chain-id").scan<'u', flat::ChainId::UnderlyingType>();
  parser.add_argument("-i", "--inode").scan<'i', int64_t>();
  parser.add_argument("-p", "--path");
  parser.add_argument("--begin");
  parser.add_argument("--end");
  parser.add_argument("-o", "--output");
  parser.add_argument("--only-invalid").default_value(false).implicit_value(true);
  parser.add_argument("--abort-on-invalid").default_value(false).implicit_value(true);
  return parser;
}

CoTryTask<Dispatcher::OutputTable> hanedleDumpBlobs(IEnv &ienv,
                                                    const argparse::ArgumentParser &parser,
                                                    const Dispatcher::Args &args) {
  [[maybe_unused]] auto &env = dynamic_cast<AdminEnv &>(ienv);
  ENSURE_USAGE(args.empty());
  Dispatcher::OutputTable table;
  auto output = parser.get<std::string>("--output");
  auto onlyInvalid = parser.get<bool>("--only-invalid");
  auto abortOnInvalid = parser.get<bool>("--abort-on-invalid");

  std::vector<flat::ChainId> chains;
  if (auto chain = parser.present<flat::ChainId::UnderlyingType>("--chain-id"); chain.has_value()) {
    chains.push_back(flat::ChainId(chain.value()));
  }

  auto range = storage::client::blob::blobIdRange();

  if (auto begin = parser.present("--begin"); begin) {
    auto blobResult = storage::ChunkId::fromString(*begin);
    CO_RETURN_AND_LOG_ON_ERROR(blobResult);
    range.first = *blobResult;
  }
  if (auto end = parser.present("--end"); end) {
    auto blobResult = storage::ChunkId::fromString(*end);
    CO_RETURN_AND_LOG_ON_ERROR(blobResult);
    range.second = *blobResult;
  }

  auto inodeIdVal = parser.present<int64_t>("--inode");
  auto pathVal = parser.present<std::string>("--path");
  if (inodeIdVal || pathVal) {
    auto inodeId = meta::InodeId{};
    if (inodeIdVal) {
      inodeId = meta::InodeId(*inodeIdVal);
    } else {
      auto res = co_await env.metaClientGetter()->stat(env.userInfo, env.currentDirId, Path(*pathVal), true);
      CO_RETURN_ON_ERROR(res);
      inodeId = res->id;
    }

    // get all chains
    CO_RETURN_AND_LOG_ON_ERROR(co_await env.mgmtdClientGetter()->refreshRoutingInfo(true));
    auto routingInfo = env.mgmtdClientGetter()->getRoutingInfo()->raw();
    if (routingInfo == nullptr) {
      co_return makeError(StorageClientCode::kRoutingError, "routing info is null");
    }
    auto statResult = co_await env.metaClientGetter()->stat(env.userInfo, inodeId, std::nullopt, false);
    CO_RETURN_AND_LOG_ON_ERROR(statResult);
    if (chains.empty()) {
      meta::Inode &inode = *statResult;
      std::cout << fmt::format("stat: {}", serde::toJsonString(inode, false, true)) << std::endl;
      if (!inode.isFile()) {
        co_return makeError(StatusCode::kInvalidArg, "not a file");
      }
      auto chainIndexList = inode.asFile().layout.getChainIndexList();
      for (auto chainIndex : chainIndexList) {
        auto ref = flat::ChainRef(inode.asFile().layout.tableId, inode.asFile().layout.tableVersion, chainIndex);
        auto cid = routingInfo->getChainId(ref);
        if (!cid) {
          auto msg = fmt::format("Cannot find ChainId by {}", ref);
          XLOG(ERR, msg);
          co_return makeError(MgmtdClientCode::kRoutingInfoNotReady, msg);
        }
        chains.push_back(*cid);
      }
    }
    auto metaRange = meta::ChunkId::range(statResult->id, statResult->asFile().layout.version);
    range.first = storage::ChunkId(metaRange->first.pack());
    range.second = storage::ChunkId(metaRange->second.pack());
  }

  auto client = std::dynamic_pointer_cast<storage::client::blob::StorageClientBlobImpl>(env.storageClientGetter());
  if (!client) {
    co_return makeError(StatusCode::kInvalidArg, "not blob client");
  }

  std::optional<std::ofstream> json;
  std::optional<std::shared_ptr<
      analytics::SerdeObjectWriter<storage::client::blob::StorageClientBlobImpl::AllBlobsList::BlobInfo>>>
      parquet;
  if (output.ends_with(".parquet")) {
    parquet = analytics::SerdeObjectWriter<storage::client::blob::StorageClientBlobImpl::AllBlobsList::BlobInfo>::open(
        output);
    if (!parquet) {
      co_return makeError(StatusCode::kInvalidArg, "failed to open parquet");
    }
  } else {
    json = std::ofstream(output);
  }

  size_t totalCnt = 0;
  size_t invalidCnt = 0;
  size_t crCnt{0}, ecCnt{0}, gcCnt{0};
  size_t outputed = 0;
  for (auto chain : chains) {
    auto blobIdRange = storage::ChunkIdRange{storage::ChunkId(range.first), storage::ChunkId(range.second), 128};
    while (true) {
      auto blobs =
          co_await client->listBlobs(chain, blobIdRange.begin, blobIdRange.end, blobIdRange.maxNumChunkIdsToProcess);
      CO_RETURN_ON_ERROR(blobs);
      for (auto &blob : blobs->blobs) {
        folly::dynamic line = folly::dynamic::object();
        auto chunkId = meta::ChunkId::unpack(blob.blobId.data());
        line["blobId"] = blob.blobId.toString();
        // A chain-wide scan also includes blob-directory and other non-file ids.
        // Keep their raw id/info, but only file chunks have a meta chunk index.
        line["blobIdx"] = chunkId ? folly::dynamic(chunkId->chunk()) : folly::dynamic(nullptr);
        line["chainId"] = chain.toUnderType();
        line["info"] = folly::parseJson(serde::toJsonString(blob));
        auto invalid = (blob.data && blob.blobMeta) || (blob.blobMeta && blob.gcInfo);
        totalCnt++;
        if (blob.data) crCnt++;
        if (blob.blobMeta) ecCnt++;
        if (blob.gcInfo) gcCnt++;
        if (!onlyInvalid || invalid) {
          outputed++;
          if (json) {
            *json << folly::toJson(line) << std::endl;
          }
          if (parquet) {
            **parquet << blob;
            if (outputed % 1000000 == 1) {
              (**parquet).endRowGroup();
            }
          }
        }
        if (invalid) {
          invalidCnt++;
          XLOGF_IF(FATAL, abortOnInvalid, "found invalid blob {}", folly::toJson(line));
        }
      }
      if (blobs->nextRange) {
        blobIdRange = *blobs->nextRange;
      } else {
        break;
      }
    }
  }

  if (parquet) {
    (**parquet).endRowGroup();
  }

  fmt::println("{} blobs, {} invalid, EC {}, CR {}, GC {}", totalCnt, invalidCnt, ecCnt, crCnt, gcCnt);

  co_return table;
}

}  // namespace

CoTryTask<void> registerDumpBlobsHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler(getParser, hanedleDumpBlobs);
}

}  // namespace hf3fs::client::cli
