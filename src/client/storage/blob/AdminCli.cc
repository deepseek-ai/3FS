#include <boost/core/ignore_unused.hpp>
#include <concepts>
#include <cstdint>
#include <folly/Overload.h>
#include <folly/container/Enumerate.h>
#include <folly/logging/xlog.h>
#include <optional>
#include <ranges>
#include <variant>
#include <vector>

#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientImpl.h"
#include "client/storage/StorageClientTxn.h"
#include "client/storage/blob/Blob.h"
#include "client/storage/blob/Helper.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/monitor/Sample.h"
#include "common/utils/Coroutine.h"
#include "common/utils/LogCommands.h"
#include "common/utils/Result.h"
#include "common/utils/Status.h"
#include "common/utils/StatusCode.h"
#include "fbs/core/user/User.h"
#include "fbs/storage/Common.h"
#include "fmt/core.h"
#include "fmt/format.h"

namespace hf3fs::storage::client::blob {

CoTryTask<CRReadResult> StorageClientBlobImpl::readCR(flat::ChainId chainId,
                                                      ChunkId blobId,
                                                      uint32_t offset,
                                                      uint32_t length,
                                                      net::RDMABuf rdmabuf,
                                                      const flat::UserInfo &userInfo,
                                                      const txn::TransactionOptions &txnOptions) {
  if (!isBlobId(blobId)) {
    co_return makeError(StatusCode::kInvalidArg);
  }

  Result<CRReadResult> result = makeError(StorageClientCode::kNotInitialized);
  monitor::TagSet tagset;
  ChunkTagSets chunkTagSets{tagset};
  auto txn = txnClient_->createTransaction(
      [&, contextWrapper = ExecutionContextWrapper{*txnClient_, userInfo, txnOptions, tagset, chunkTagSets}](
          txn::ExecutionContext &context,
          txn::Transaction &) mutable -> CoTryTask<Void> {
        contextWrapper.ctx = &context;
        result =
            co_await readCR(contextWrapper, chainId, blobId, offset, length, rdmabuf, READ_DATA | READ_META | READ_GC);
        if (result) {
          co_return Void{};
        } else {
          co_return toTransactionError(result.error(), std::nullopt);
        }
      });
  co_await txnClient_->batchTransaction({&txn, 1}, userInfo, txnOptions);

  co_return result;
}

CoTryTask<StorageClientBlobImpl::AllBlobsList> StorageClientBlobImpl::listBlobs(
    flat::ChainId chainId,
    ChunkId blobIdBegin,
    ChunkId blobIdEnd,
    uint32_t maxNumChunkIdsToProcess,
    const flat::UserInfo &userInfo,
    const txn::TransactionOptions &txnOptions) {
  if (!inBlobIdRange({blobIdBegin, blobIdEnd, maxNumChunkIdsToProcess})) {
    co_return makeError(StorageClientCode::kInvalidArg);
  }
  if (blobIdBegin >= blobIdEnd) {
    co_return makeError(StatusCode::kInvalidArg);
  }

  Result<AllBlobsList> result = makeError(StorageClientCode::kNotInitialized);
  monitor::TagSet tagset;
  ChunkTagSets chunkTagSets{tagset};
  auto txn = txnClient_->createTransaction(
      [&, contextWrapper = ExecutionContextWrapper{*txnClient_, userInfo, txnOptions, tagset, chunkTagSets}](
          txn::ExecutionContext &context,
          txn::Transaction &) mutable -> CoTryTask<Void> {
        contextWrapper.ctx = &context;
        auto range = ChunkIdRange{blobIdBegin, blobIdEnd, maxNumChunkIdsToProcess};
        auto metaRange = getChunkIdRange(range, ChunkType::MetaChunk);
        auto gcRange = getChunkIdRange(range, ChunkType::GcChunk);
        std::vector<ListChunksOp> lists;
        lists.push_back(txnClient_->createListChunksOp(chainId, range.begin, range.end, range.maxNumChunkIdsToProcess));
        lists.push_back(
            txnClient_->createListChunksOp(chainId, metaRange.begin, metaRange.end, metaRange.maxNumChunkIdsToProcess));
        lists.push_back(
            txnClient_->createListChunksOp(chainId, gcRange.begin, gcRange.end, gcRange.maxNumChunkIdsToProcess));
        co_await contextWrapper.listChunks({lists.begin(), lists.end()});
        for (auto &list : lists) {
          if (!list.status()) {
            co_return makeError(list.status());
          }
        }

        std::map<ChunkId, AllBlobsList::BlobInfo> chunks;
        bool moreChunksInRange =
            lists[0].result.moreChunksInRange || lists[1].result.moreChunksInRange || lists[2].result.moreChunksInRange;

        auto noMoreBlobAfter = [&](auto &list, auto blobId) -> bool {
          XLOGF_IF(FATAL, !isBlobId(blobId), "BUG");
          return !list.result.moreChunksInRange ||
                 getBlobId(blobId) >= getBlobId(list.result.chunkMetaVec.back().chunkId);
        };

        for (size_t idx = 0; idx < lists.size(); idx++) {
          auto &list = lists[idx];
          for (auto &chunk : list.result.chunkMetaVec) {
            auto blobId = getBlobId(chunk.chunkId);
            bool add = true;
            for (size_t otherIdx = 0; otherIdx < lists.size(); otherIdx++) {
              if (idx == otherIdx) continue;
              if (!noMoreBlobAfter(lists[otherIdx], blobId)) {
                add = false;
              }
            }
            if (add) {
              auto &info = chunks[blobId];
              info.blobId = blobId;
              switch (idx) {
                case 0:
                  info.data = chunk;
                  break;
                case 1:
                  CO_RETURN_ON_ERROR(info.blobMeta.emplace().deserialize(chainId, chunk));
                  info.metaChunk = chunk;
                  break;
                case 2:
                  CO_RETURN_ON_ERROR(info.gcInfo.emplace().deserialize(chainId, chunk));
                  info.gcChunk = chunk;
                  break;
                default:
                  XLOGF(FATAL, "BUG");
              }
            } else {
              moreChunksInRange = true;
            }
          }
        }

        AllBlobsList list;
        for (auto iter = chunks.rbegin(); iter != chunks.rend(); iter++) {
          XLOGF_IF(FATAL, !isBlobId(iter->first) || iter->first != iter->second.blobId, "BUG");
          list.blobs.push_back(iter->second);
        }
        if (moreChunksInRange) {
          list.nextRange = range;
          list.nextRange->end = list.blobs.back().blobId;
        }
        result = list;
        co_return Void{};
      });
  co_await txnClient_->batchTransaction({&txn, 1}, userInfo, txnOptions);

  co_return result;
}

CoTryTask<std::vector<StorageClientBlobImpl::VerifyResult>> StorageClientBlobImpl::verifyBlobs(
    std::vector<std::pair<flat::ChainId, ChunkId>> blobs) {
  auto verify =
      [&](ExecutionContextWrapper &context, flat::ChainId chainId, ChunkId blobId) -> CoTryTask<VerifyResult> {
    if (!isBlobId(blobId)) {
      co_return makeError(StatusCode::kInvalidArg, "invalid args");
    }
    auto crResult = co_await readCR(context, chainId, blobId, 0, 0, {}, READ_DATA | READ_META | READ_GC);
    CO_RETURN_ON_ERROR(crResult);

    auto result = VerifyResult{};
    result.chainId = chainId;
    result.blobId = blobId;
    if (crResult->dataResult) {
      result.data = crResult->dataResult;
    }
    if (crResult->blobMeta) {
      result.blobMeta = crResult->blobMeta;
      result.metaChunk = crResult->blobMeta->ioresult;
    }
    if (crResult->gcInfo) {
      result.gcInfo = crResult->gcInfo;
      result.gcChunk = crResult->gcInfo->ioresult;
    }

    if (!crResult->blobMeta) {
      co_return result;
    }

    auto etag = crResult->blobMeta->etag;
    if (context.unexpectedEtags.contains(etag)) {
      result.broken.push_back(fmt::format("blob etag is still {} after retry", etag));
    }

    auto routing = getCurrentRoutingInfo();
    auto ecChains = crResult->blobMeta->ecChains(routing);
    CO_RETURN_ON_ERROR(ecChains);

    // crEcMapping_ may be null (never built or dropped after a routing update failure).
    auto crEcMapping = crEcMapping_.load();
    if (crEcMapping) {
      auto mapping = crEcMapping->chainsMapping.find(chainId);
      if (mapping != crEcMapping->chainsMapping.end()) {
        // Compare as sets: shuffle only reorders chains within the same group.
        auto sortedEcChains = *ecChains;
        auto sortedExpected = mapping->second.chains;
        std::sort(sortedEcChains.begin(), sortedEcChains.end());
        std::sort(sortedExpected.begin(), sortedExpected.end());
        if (sortedExpected != sortedEcChains) {
          auto msg = fmt::format("blob EC chains [{}] != expected [{}]",
                                 fmt::join(ecChains->begin(), ecChains->end(), ","),
                                 fmt::join(mapping->second.chains.begin(), mapping->second.chains.end(), ","));
          result.broken.push_back(msg);
        }
      }
    }

    std::vector<ReadIO> readFragments;
    for (auto ecChain : *ecChains) {
      readFragments.push_back(
          createReadIO(ecChain, getChunkId(blobId, ChunkType::ECFragmentChunk), 0, 0, nullptr, nullptr));
    }

    co_await context.batchRead(readFragments, true);

    result.fragments.resize(readFragments.size());
    for (auto [idx, read] : folly::enumerate(readFragments)) {
      auto status = read.status();

      if (!status) {
        if (status.code() == StorageClientCode::kChunkNotFound) {
          if (context.unexpectedEtags.contains(etag)) {
            continue;
          }
          context.unexpectedEtags.insert(etag);
          co_return makeError(StorageClientCode::kTxnWaitAndRetry);
        }
        if (status.code() == StorageClientCode::kChainUnavailable) {
          result.error.push_back(
              Status(status.code(), fmt::format("fragment {} chain {} unavailable", idx, read.chainId())));
        }
        co_return makeError(status);
      } else {
        result.fragments[idx] = read.result;
        if (read.result.etag != etag) {
          if (context.unexpectedEtags.contains(etag)) {
            continue;
          }
          context.unexpectedEtags.insert(etag);
          co_return makeError(StorageClientCode::kTxnWaitAndRetry);
        }
      }
    }

    co_return result;
  };

  flat::UserInfo userInfo;
  txn::TransactionOptions txnOptions;
  monitor::TagSet tagset;
  ChunkTagSets chunkTagSets{tagset};

  auto errorResult = VerifyResult{};
  errorResult.error.push_back(Status(StorageClientCode::kNotInitialized));

  std::vector<txn::Transaction> txns;
  std::vector<VerifyResult> results{blobs.size(), errorResult};
  for (size_t idx = 0; idx < blobs.size(); idx++) {
    auto chainId = blobs[idx].first;
    auto blobId = blobs[idx].second;
    txns.push_back(txnClient_->createTransaction(
        [&,
         contextWrapper = ExecutionContextWrapper{*txnClient_, userInfo, txnOptions, tagset, chunkTagSets},
         idx,
         chainId,
         blobId](txn::ExecutionContext &context, txn::Transaction &) mutable -> CoTryTask<void> {
          contextWrapper.ctx = &context;
          results[idx].chainId = chainId;
          results[idx].blobId = blobId;
          auto result = co_await verify(contextWrapper, chainId, blobId);
          if (!result) {
            results[idx].error = {result.error()};
            CO_RETURN_ERROR(result);
          }
          results[idx] = *result;
          co_return Void{};
        }));
  }

  co_await txnClient_->batchTransaction(txns, {}, createOptions(ReadOptions()));

  co_return results;
}

}  // namespace hf3fs::storage::client::blob