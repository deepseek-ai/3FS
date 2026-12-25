#include "StorageClientInMem.h"

#include <algorithm>
#include <boost/core/ignore_unused.hpp>
#include <boost/range/adaptor/reversed.hpp>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <folly/Likely.h>
#include <folly/Random.h>
#include <folly/experimental/coro/Sleep.h>
#include <folly/logging/xlog.h>
#include <iterator>
#include <random>
#include <ranges>
#include <unordered_set>
#include <vector>

#include "MergeQueryChunks.h"
#include "TargetSelection.h"
#include "client/storage/StorageClient.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Crc32c.h"
#include "common/utils/ExponentialBackoffRetry.h"
#include "common/utils/FaultInjection.h"
#include "common/utils/Result.h"
#include "fbs/mgmtd/TargetInfo.h"
#include "fbs/storage/Common.h"
#include "src/common/logging/LogInit.h"

#define GET_CHAIN(chainId)                                                     \
  auto [chain, guard] = co_await getChain(chainId);                            \
  if (chain->error.hasError()) {                                               \
    XLOGF(WARN, "Inject error {} on chain {}", chain->error.error(), chainId); \
    co_return makeError(chain->error.error().code(), "fault injection");       \
  }

namespace hf3fs::storage::client {

template <typename T>
static std::vector<T *> randomShuffle(std::span<T> span) {
  std::vector<T *> vec;
  vec.reserve(span.size());
  for (auto &t : span) {
    vec.push_back(&t);
  }

  std::shuffle(vec.begin(), vec.end(), std::mt19937(std::random_device()()));
  return vec;
}

StorageClientInMem::StorageClientInMem(ClientId clientId,
                                       const Config &config,
                                       hf3fs::client::ICommonMgmtdClient &mgmtdClient)
    : StorageClient(clientId, config),
      mgmtdClient_(mgmtdClient) {}

CoTryTask<void> StorageClientInMem::batchRead(std::span<ReadIO> readIOs,
                                              const flat::UserInfo &userInfo,
                                              const ReadOptions &options,
                                              std::vector<ReadIO *> *failedIOs) {
  boost::ignore_unused(userInfo, options);

  XLOGF(DBG, "reads {}", readIOs.size());

  for (auto &readIO : readIOs) {
    if (readIO.cuda()) {
      readIO.result = StorageClientCode::kInvalidArg;
      if (failedIOs) failedIOs->push_back(&readIO);
      continue;
    }
    XLOGF(DBG, "to read from chunk off {} bytes {}", readIO.offset, readIO.length);

    GET_CHAIN(readIO.routingTarget.chainId);
    auto key = readIO.chunkId;
    if (chain->chunks.count(key) == 0) {
      readIO.result = StorageClientCode::kChunkNotFound;
      if (failedIOs) failedIOs->push_back(&readIO);
      XLOGF(DBG, "chunk not found");
      continue;
    }

    auto &chunkData = chain->chunks[key];
    auto readSize = chunkData.content.size() < readIO.offset
                        ? 0
                        : std::min(readIO.length, (uint32_t)chunkData.content.size() - readIO.offset);
    readIO.result = IOResult{readSize, ChunkVer(chunkData.version), ChunkVer(chunkData.version)};
    readIO.result.etag = chunkData.etag;  // the engine returns the chunk's current etag with every read
    readIO.result.chunkTotalLen = uint32_t(chunkData.content.size());  // real backends report this on reads
    if (readSize > 0) {
      if (readIO.data) {
        std::memcpy(readIO.data, chunkData.content.data() + readIO.offset, readSize);
      } else {
        readIO.result.allocatedBuf.data.assign(chunkData.content.data() + readIO.offset,
                                               chunkData.content.data() + readIO.offset + readSize);
      }
    }

    XLOGF(DBG, "read size {}", readSize);
  }

  co_return Void{};
}

CoTryTask<void> StorageClientInMem::batchWrite(std::span<WriteIO> writeIOs,
                                               const flat::UserInfo &userInfo,
                                               const WriteOptions &options,
                                               std::vector<WriteIO *> *failedIOs) {
  boost::ignore_unused(userInfo, options);

  for (auto writeIO : randomShuffle(writeIOs)) {
    co_await write(*writeIO, userInfo, options);
    if (failedIOs != nullptr && !writeIO->result.lengthInfo) {
      failedIOs->push_back(writeIO);
    }
  }

  co_return Void{};
}

CoTryTask<void> StorageClientInMem::read(ReadIO &readIO, const flat::UserInfo &userInfo, const ReadOptions &options) {
  return batchRead(std::span(&readIO, 1), userInfo, options, nullptr);
}

CoTryTask<void> StorageClientInMem::write(WriteIO &writeIO,
                                          const flat::UserInfo &userInfo,
                                          const WriteOptions &options) {
  boost::ignore_unused(userInfo, options);

  if (writeIO.cuda() || writeIO.offset > writeIO.chunkSize || writeIO.length > writeIO.chunkSize - writeIO.offset) {
    writeIO.result = StorageClientCode::kInvalidArg;
    co_return Void{};
  }

  GET_CHAIN(writeIO.routingTarget.chainId);

  auto key = writeIO.chunkId;
  auto existing = chain->chunks.find(key);
  const bool newChunk = existing == chain->chunks.end();

  // Engine conditional semantics (core/engine.rs): fail_if_exists is evaluated before the
  // etag check; on a conditional rejection the engine reports the chunk's current etag
  // with the per-IO result, which the caller uses to CAS-retry without an extra read.
  if (!newChunk && (writeIO.flags & UpdateFlags::FailIfExists) != UpdateFlags{}) {
    writeIO.result = StorageClientCode::kChunkAlreadyExists;
    writeIO.result.etag = existing->second.etag;
    co_return Void{};
  }

  if (!writeIO.expectedTag.empty()) {
    // A non-empty expectedTag must equal the chunk's current etag; only a non-existent
    // chunk under TagMatchOrCreate bypasses the check and proceeds as a creation.
    const bool matches = !newChunk && existing->second.etag == writeIO.expectedTag;
    const bool tolerateMissing = newChunk && (writeIO.flags & UpdateFlags::TagMatchOrCreate) != UpdateFlags{};
    if (!matches && !tolerateMissing) {
      writeIO.result = newChunk ? StorageClientCode::kChunkNotFound : StorageClientCode::kChunkETagMismatch;
      if (!newChunk) writeIO.result.etag = existing->second.etag;
      co_return Void{};
    }
  }

  const bool inlineChunk = (writeIO.flags & UpdateFlags::InlineChunk) != UpdateFlags{};
  const bool putChunk = (writeIO.flags & UpdateFlags::PutChunk) != UpdateFlags{};
  // Match chunk_engine::CHUNK_SIZE_INLINE and update_inline_chunk: inline writes are
  // nonempty whole-object replacements at offset 0, with a maximum length of 4 KiB.
  if (inlineChunk && (writeIO.offset != 0 || writeIO.length == 0 || writeIO.length > 4096)) {
    writeIO.result = StorageClientCode::kInvalidArg;
    co_return Void{};
  }
  if (!newChunk &&
      (existing->second.capacity != writeIO.chunkSize || (existing->second.inlineChunk && !inlineChunk && !putChunk))) {
    writeIO.result = StorageClientCode::kInvalidArg;
    co_return Void{};
  }

  auto &chunkData = chain->chunks[key];
  if (newChunk) {
    chunkData.capacity = writeIO.chunkSize;
  }
  chunkData.inlineChunk = inlineChunk;

  if (inlineChunk || putChunk) {
    // Replacement semantics: the chunk content is fully determined by this write —
    // [0, offset) is zero-filled and old data beyond offset + length is discarded.
    chunkData.content.assign(writeIO.offset + writeIO.length, 0);
  } else if (writeIO.offset + writeIO.length > chunkData.content.size()) {
    chunkData.content.resize(writeIO.offset + writeIO.length);
  }
  if (writeIO.length > 0) {
    std::memcpy(chunkData.content.data() + writeIO.offset, writeIO.data, writeIO.length);
  }
  // The engine sets a chunk's etag to a non-empty desiredTag on a successful write
  // (the blob-directory index chunk generation uuid). Writes without one leave the tag as
  // it was — plain data chunks keep the empty default, which no mock path decodes.
  if (!writeIO.desiredTag.empty()) {
    chunkData.etag = writeIO.desiredTag;
  }
  chunkData.version++;
  chunkData.crc32c = ~crc32c::checksum(chunkData.content.data(), chunkData.content.size());

  writeIO.result = IOResult{writeIO.length, ChunkVer(chunkData.version), ChunkVer(chunkData.version)};
  writeIO.result.etag = chunkData.etag;

  co_return Void{};
}

CoTryTask<std::vector<std::pair<ChunkId, StorageClientInMem::ChunkData>>> StorageClientInMem::doQuery(
    const ChainId &chainId,
    const ChunkIdRange &range) {
  GET_CHAIN(chainId);
  std::vector<std::pair<ChunkId, StorageClientInMem::ChunkData>> queryResult;

  if (range.begin.isOrdered()) {
    for (auto iter = chain->chunks.lower_bound(range.begin);
         iter != chain->chunks.end() && iter->first < range.end && queryResult.size() < range.maxNumChunkIdsToProcess;
         ++iter) {
      queryResult.push_back(*iter);
    }
    co_return queryResult;
  }

  for (auto iter = chain->chunks.crbegin();
       iter != chain->chunks.crend() && queryResult.size() < range.maxNumChunkIdsToProcess;
       iter++) {
    const auto &[chunkId, chunkData] = *iter;

    if (chunkId >= range.end) {  // [begin, end)
      continue;
    }

    if (chunkId < range.begin) {
      break;
    }

    queryResult.emplace_back(chunkId, chunkData);
  }

  co_return queryResult;
}

CoTryTask<uint32_t> StorageClientInMem::processQueryResults(const ChainId chainId,
                                                            const ChunkIdRange &range,
                                                            ChunkDataProcessor processor,
                                                            bool &moreChunksInRange) {
  CO_RETURN_ON_ERROR(StatusCodeConversion::convertToStorageClientCode(validateChunkIdRangeEncoding(range)));
  if (FAULT_INJECTION()) {
    XLOGF(WARN, "Inject fault on processQueryResults");
    co_return makeError(StorageClientCode::kCommError, "Inject fault");
  }

  const uint32_t numChunksToProcess =
      range.maxNumChunkIdsToProcess ? std::min(range.maxNumChunkIdsToProcess, UINT32_MAX - 1) : (UINT32_MAX - 1);
  const uint32_t maxNumResultsPerQuery = 3U;
  ChunkIdRange currentRange = {range.begin, range.end, 0};
  uint32_t numQueryResults = 0;
  Status status(StatusCode::kOK);

  moreChunksInRange = true;

  while (true) {
    currentRange.maxNumChunkIdsToProcess = std::min(numChunksToProcess - numQueryResults + 1, maxNumResultsPerQuery);

    auto queryResult = co_await doQuery(chainId, currentRange);

    if (UNLIKELY(queryResult.hasError())) {
      status = queryResult.error();
      goto exit;
    }

    for (const auto &[chunkId, chunkData] : *queryResult) {
      if (numQueryResults < numChunksToProcess) {
        auto result = co_await processor(chunkId, chunkData);

        if (UNLIKELY(result.hasError())) {
          status = result.error();
          goto exit;
        }
      }

      numQueryResults++;

      if (numQueryResults >= numChunksToProcess + 1) {
        goto exit;
      }
    }

    if (queryResult->size() < currentRange.maxNumChunkIdsToProcess) {
      goto exit;
    } else {
      // there could be more chunks in the range, update range for next query
      const auto &[chunkId, _] = *(queryResult->crbegin());
      currentRange.advancePast(chunkId);
    }
  }

exit:
  if (!status.isOK()) {
    XLOGF(ERR,
          "Failed to process chunk metadata in range: {}, error {}, {} chunks processed before failure",
          range,
          status,
          numQueryResults);
    co_return makeError(status);
  }

  moreChunksInRange = numQueryResults > numChunksToProcess;

  XLOGF(DBG3, "Processed metadata of {} chunks in range: {}", numQueryResults, range);
  co_return numQueryResults;
}

CoTryTask<void> StorageClientInMem::queryLastChunk(std::span<QueryLastChunkOp> ops,
                                                   const flat::UserInfo &userInfo,
                                                   const ReadOptions &options,
                                                   std::vector<QueryLastChunkOp *> *failedOps) {
  boost::ignore_unused(userInfo, options);

  FAULT_INJECTION_SET_FACTOR(ops.size());
  for (auto op : randomShuffle(ops)) {
    const auto &range = op->range;
    if (range.begin.isOrdered() && range.begin < range.end && range.end != range.begin.rangeEndForCurrentChunk()) {
      op->setErrorCode(
          Status(StatusCode::kInvalidArg, "queryLastChunk does not support ordered chunk ID ranges; use listChunks"));
      if (failedOps) failedOps->push_back(op);
      continue;
    }
    QueryLastChunkResult queryResult{
        Void{},
        ChunkId(), /*lastChunkId*/
        0 /*lastChunkLen*/,
        0 /*totalChunkLen*/,
        0 /*totalNumChunks*/,
        false /*moreChunksInRange*/,
    };

    auto processChunkData = [&queryResult](const ChunkId &chunkId, const ChunkData &chunkData) -> CoTryTask<void> {
      if (queryResult.lastChunkId.data().empty() || queryResult.lastChunkId < chunkId) {
        queryResult.lastChunkId = chunkId;
        queryResult.lastChunkLen = chunkData.content.size();
      }

      queryResult.totalChunkLen += chunkData.content.size();
      queryResult.totalNumChunks++;
      co_return Void{};
    };

    auto processResult = co_await processQueryResults(op->routingTarget.chainId,
                                                      op->chunkRange(),
                                                      processChunkData,
                                                      queryResult.moreChunksInRange);

    if (UNLIKELY(processResult.hasError())) {
      queryResult.statusCode = makeError(processResult.error());
    }

    op->result = queryResult;
  }

  co_return Void{};
}

CoTryTask<void> StorageClientInMem::removeChunks(std::span<RemoveChunksOp> ops,
                                                 const flat::UserInfo &userInfo,
                                                 const WriteOptions &options,
                                                 std::vector<RemoveChunksOp *> *failedOps) {
  boost::ignore_unused(userInfo, options, failedOps);

  FAULT_INJECTION_SET_FACTOR(ops.size());
  for (auto op : randomShuffle(ops)) {
    RemoveChunksResult removeRes{Void{}, 0 /*numChunksRemoved*/, false /*moreChunksInRange*/};

    auto processChunkData = [op, &removeRes, this](const ChunkId &chunkId,
                                                   const ChunkData & /*snapshot*/) -> CoTryTask<void> {
      GET_CHAIN(op->routingTarget.chainId);
      // The query phase handed us a snapshot; a concurrent write may have replaced the
      // chunk since. Judge the conditional remove against the CURRENT object under the
      // chain lock (the engine's semantics) — validating the snapshot's etag could erase
      // a version this remove never observed.
      auto it = chain->chunks.find(chunkId);
      if (it == chain->chunks.end()) {
        co_return Void{};  // a concurrent remove won: removed 0, idempotently fine
      }
      // Guarded delete (the blob-directory index remove): a non-empty
      // expectedEtag removes only a chunk whose etag matches; a mismatch leaves it in
      // place and fails the op, so the caller re-reads and retries the CAS round.
      if (!op->expectedEtag.empty() && it->second.etag != op->expectedEtag) {
        co_return makeError(StorageClientCode::kChunkETagMismatch);
      }
      chain->chunks.erase(it);
      removeRes.numChunksRemoved++;
      co_return Void{};
    };

    auto processResult = co_await processQueryResults(op->routingTarget.chainId,
                                                      op->chunkRange(),
                                                      processChunkData,
                                                      removeRes.moreChunksInRange);

    if (UNLIKELY(processResult.hasError())) {
      removeRes.statusCode = makeError(processResult.error());
    }

    op->result = removeRes;
  }

  co_return Void{};
}

CoTryTask<void> StorageClientInMem::truncateChunks(std::span<TruncateChunkOp> ops,
                                                   const flat::UserInfo &userInfo,
                                                   const WriteOptions &options,
                                                   std::vector<TruncateChunkOp *> *failedOps) {
  boost::ignore_unused(userInfo, options);

  for (auto op : randomShuffle(ops)) {
    if (op->chunkLen > op->chunkSize) {
      op->result = StorageClientCode::kInvalidArg;
      if (failedOps) failedOps->push_back(op);
      continue;
    }

    GET_CHAIN(op->routingTarget.chainId);
    auto key = op->chunkId;
    bool newChunk = chain->chunks.count(key) == 0;
    auto &chunkData = chain->chunks[key];

    if (newChunk) {
      chunkData.capacity = op->chunkSize;
    } else if (chunkData.capacity != op->chunkSize) {
      op->result = StorageClientCode::kInvalidArg;
      if (failedOps) failedOps->push_back(op);
      continue;
    }

    size_t contentSize = op->onlyExtendChunk && op->chunkLen <= chunkData.content.size()
                             ? contentSize = chunkData.content.size()
                             : op->chunkLen;
    chunkData.content.resize(contentSize);
    chunkData.version++;

    op->result = IOResult{chunkData.content.size(), ChunkVer(chunkData.version), ChunkVer(chunkData.version)};
  }

  co_return Void{};
}

CoTryTask<void> StorageClientInMem::listChunks(std::span<ListChunksOp> ops,
                                               const flat::UserInfo &userInfo,
                                               const ReadOptions &options,
                                               std::vector<ListChunksOp *> *failedOps) {
  boost::ignore_unused(userInfo, options);

  FAULT_INJECTION_SET_FACTOR(ops.size());
  for (auto op : randomShuffle(ops)) {
    ListChunksResult listResult{};
    auto processChunkData = [&listResult](const ChunkId &chunkId, const ChunkData &chunkData) -> CoTryTask<void> {
      ChunkMeta chunkMeta{chunkId,
                          ChunkVer{chunkData.version},
                          ChunkVer{chunkData.version},
                          ChainVer{},
                          ChunkState::CLEAN,
                          ChecksumInfo{ChecksumType::CRC32, chunkData.crc32c},
                          static_cast<uint32_t>(chunkData.content.size())};
      chunkMeta.etag = chunkData.etag;  // list carries the etag, like the engine's chunk_etag
      if (chunkData.inlineChunk) {      // the engine returns inline content with list results
        chunkMeta.inlineData.assign(chunkData.content.begin(), chunkData.content.end());
      }
      listResult.chunkMetaVec.push_back(chunkMeta);
      co_return Void{};
    };

    auto processResult = co_await processQueryResults(op->routingTarget.chainId,
                                                      op->chunkRange(),
                                                      processChunkData,
                                                      listResult.moreChunksInRange);
    if (UNLIKELY(processResult.hasError())) {
      listResult.statusCode = makeError(processResult.error());
    } else {
      listResult.statusCode = Void{};
    }

    op->result = listResult;
  }
  co_return Void{};
}

CoTryTask<MergeQueryChunksRsp> StorageClientInMem::mergeQueryChunks(std::span<const ChainId> chainIds,
                                                                    const ChunkIdRange &range,
                                                                    const flat::UserInfo &userInfo,
                                                                    const ReadOptions &options) {
  boost::ignore_unused(userInfo, options);
  CO_RETURN_ON_ERROR(StatusCodeConversion::convertToStorageClientCode(validateMergeQueryChunkRange(range)));
  std::unordered_set<ChainId> seen;
  for (auto chainId : chainIds) {
    if (!seen.insert(chainId).second) {
      co_return makeError(StorageClientCode::kInvalidArg, "merged range queries require distinct chain IDs");
    }
  }
  std::vector<ListChunksOp> ops;
  ops.reserve(chainIds.size());
  for (auto chainId : chainIds) {
    auto chunks = StatusCodeConversion::convertToStorageClientCode(co_await doQuery(chainId, range));
    CO_RETURN_ON_ERROR(chunks);
    ops.push_back(createListChunksOp(chainId, range.begin, range.end, range.maxNumChunkIdsToProcess));
    auto &result = ops.back().result;
    result.statusCode = Void{};
    for (const auto &[id, data] : *chunks) {
      ChunkMeta meta{id,
                     ChunkVer(data.version),
                     ChunkVer(data.version),
                     ChainVer{},
                     ChunkState::CLEAN,
                     ChecksumInfo{ChecksumType::CRC32, data.crc32c},
                     static_cast<uint32_t>(data.content.size())};
      meta.etag = data.etag;
      if (data.inlineChunk) meta.inlineData.assign(data.content.begin(), data.content.end());
      result.chunkMetaVec.push_back(std::move(meta));
    }
  }
  co_return detail::mergeQueryResults(ops, range.maxNumChunkIdsToProcess);
}

CoTryTask<void> StorageClientInMem::batchCopy(std::span<CopyIO> copyIOs,
                                              const flat::UserInfo &userInfo,
                                              const WriteOptions &options,
                                              std::vector<CopyIO *> *failedIOs) {
  boost::ignore_unused(userInfo, options);
  for (auto copyIO : randomShuffle(copyIOs)) {
    std::vector<uint8_t> data;
    data.resize(copyIO->length, 0);

    auto writeIO = createWriteIO(copyIO->routingTarget.chainId,
                                 copyIO->chunkId,
                                 0,
                                 copyIO->length,
                                 copyIO->chunkSize,
                                 data.data(),
                                 nullptr);

    auto offset = 0ull;
    for (auto &source : copyIO->sourceChunks) {
      auto readIO =
          createReadIO(source.chainId, source.chunkId, source.offset, source.length, data.data() + offset, nullptr);
      co_await read(readIO, userInfo);

      auto ver = ChunkVer{};
      switch (readIO.statusCode()) {
        case StatusCode::kOK:
          ver = readIO.result.commitVer;
          break;
        case StorageClientCode::kChunkNotFound:
          ver = ChunkVer{0};
          break;
        default:
          copyIO->result = readIO.result;
          goto err;
      }
      if (ver != source.chunkVer) {
        copyIO->result = makeError(StorageClientCode::kChunkVersionChanged);
        goto err;
      }
      offset += source.length;
    }

    if (offset == 0 || offset != copyIO->length) {
      copyIO->result = makeError(StorageClientCode::kInvalidArg);
      goto err;
    }

    co_await write(writeIO, userInfo);
    if (!writeIO.result.lengthInfo) {
      copyIO->result = writeIO.result;
      goto err;
    }

    copyIO->result = writeIO.result;
    continue;

  err:
    if (failedIOs != nullptr) {
      failedIOs->push_back(copyIO);
    }
  }

  co_return Void{};
}

CoTryTask<SpaceInfoRsp> StorageClientInMem::querySpaceInfo(NodeId node) {
  auto guard = spaceInfoRspMap_.rlock();
  auto iter = guard->find(node);
  if (iter != guard->end()) {
    co_return iter->second;
  }

  SpaceInfoRsp rsp;
  rsp.spaceInfos.push_back(
      SpaceInfo{"/disk1", 10ULL << 30, 2ULL << 30, 1ULL << 30, std::vector<flat::TargetId>{}, "intel"});
  rsp.spaceInfos.push_back(
      SpaceInfo{"/disk2", 10ULL << 30, 8ULL << 30, 8ULL << 30, std::vector<flat::TargetId>{}, "micron"});

  co_return rsp;
}

CoTryTask<CreateTargetRsp> StorageClientInMem::createTarget(NodeId nodeId, const CreateTargetReq &req) {
  co_return CreateTargetRsp{};
}

CoTryTask<OfflineTargetRsp> StorageClientInMem::offlineTarget(NodeId nodeId, const OfflineTargetReq &req) {
  co_return OfflineTargetRsp{};
}

CoTryTask<RemoveTargetRsp> StorageClientInMem::removeTarget(NodeId nodeId, const RemoveTargetReq &req) {
  co_return RemoveTargetRsp{};
}

CoTryTask<QueryTargetsRsp> StorageClientInMem::queryTargets(NodeId nodeId, const QueryTargetsReq &req) {
  co_return QueryTargetsRsp{};
}

CoTryTask<EnableTargetRsp> StorageClientInMem::enableTarget(NodeId nodeId, const EnableTargetReq &req) {
  co_return EnableTargetRsp{};
}

CoTryTask<std::vector<Result<QueryChunkRsp>>> StorageClientInMem::queryChunk(const QueryChunkReq &req) {
  co_return std::vector<Result<QueryChunkRsp>>{};
}

ChunkMeta StorageClientInMem::ChunkData::metadata(const ChunkId &id) const {
  auto meta = ChunkMeta{id,
                        ChunkVer{version},
                        ChunkVer{version},
                        ChainVer{},
                        ChunkState::COMMIT,
                        ChecksumInfo{},
                        static_cast<uint32_t>(content.size())};
  meta.etag = etag;
  return meta;
}

CoTryTask<ChunkMetaVector> StorageClientInMem::getAllChunkMetadata(const ChainId &chainId,
                                                                   const TargetId &,
                                                                   ChunkId begin,
                                                                   uint32_t batchSize,
                                                                   std::optional<ChunkId> *nextBegin) {
  if (batchSize > kMaxChunkMetadataPageSize) {
    co_return MAKE_ERROR_F(StorageClientCode::kInvalidArg,
                           "metadata batch size {} exceeds {}",
                           batchSize,
                           kMaxChunkMetadataPageSize);
  }
  auto [chain, guard] = co_await getChain(chainId);
  if (!batchSize && chain->chunks.size() > kMaxChunkMetadataPageSize) {
    co_return MAKE_ERROR_F(StatusCode::kInvalidArg,
                           "metadata scan exceeds {} chunk IDs; use pagination",
                           kMaxChunkMetadataPageSize);
  }
  if (batchSize && chain->error.hasError()) {
    XLOGF(WARN, "Inject error {} on chain {}", chain->error.error(), chainId);
    co_return makeError(chain->error.error().code(), "fault injection");
  }

  ChunkMetaVector metas;
  auto it = batchSize ? chain->chunks.lower_bound(begin) : chain->chunks.begin();
  for (; it != chain->chunks.end() && (!batchSize || metas.size() < batchSize); ++it) {
    metas.push_back(it->second.metadata(it->first));
  }
  if (nextBegin) {
    if (it == chain->chunks.end())
      nextBegin->reset();
    else
      *nextBegin = it->first;
  }
  co_return metas;
}

CoTask<void> StorageClientInMem::injectErrorOnChain(ChainId chainId, Result<Void> error) {
  auto [chain, guard] = co_await getChain(chainId);
  chain->error = error;
  co_return;
}

}  // namespace hf3fs::storage::client
