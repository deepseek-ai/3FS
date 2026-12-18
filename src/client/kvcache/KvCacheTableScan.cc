#include <string_view>

#include "client/kvcache/KvCacheClient.h"

namespace hf3fs::kvcache {

Result<KvCacheClient::UnknownTableScanRange> KvCacheClient::unknownTableScanRange(const TableConfigs &tables,
                                                                                  KvChunkType chunkType,
                                                                                  std::optional<ChunkId> cursor) const {
  const ChunkId rangeBegin(std::string(1, static_cast<char>(chunkType)));
  const ChunkId rangeEnd(std::string(1, static_cast<char>(chunkType + 1)));
  const auto requestedEnd = cursor.value_or(rangeEnd);
  if (requestedEnd <= rangeBegin || requestedEnd > rangeEnd) {
    return makeError(StorageClientCode::kInvalidArg, "cursor outside requested KvCache chunk range");
  }

  // Configured ranges [type+table+':', type+table+';') are disjoint.
  // Seek to the nearest complement gap below the exclusive cursor. Neither
  // configured records nor the rest of the namespace need to be read first.
  UnknownTableScanRange range{rangeBegin, requestedEnd, std::nullopt};
  for (const auto &[table, config] : tables) {
    RETURN_ON_ERROR(validateTableName(table));
    auto prefix = rangeBegin.data() + table;
    ChunkId excludedBegin(prefix + ':');
    ChunkId excludedEnd(prefix + ';');
    if (excludedBegin < requestedEnd && requestedEnd <= excludedEnd) {
      range.end = std::move(excludedBegin);
    } else if (excludedEnd < requestedEnd && excludedEnd > range.begin) {
      range.begin = std::move(excludedEnd);
      range.nextRangeEnd = std::move(excludedBegin);
    }
  }
  return range;
}

CoTryTask<KvCacheClient::UnknownTableChunkList> KvCacheClient::listUnknownTableChunks(
    KvChunkType chunkType,
    flat::ChainId chainId,
    std::optional<ListCursor> cursor,
    uint32_t maxResults,
    std::optional<flat::TargetId> targetId,
    std::optional<uint64_t> timeout_us) {
  if (maxResults == 0 || maxResults == UINT32_MAX) {
    co_return makeError(StorageClientCode::kInvalidArg, "maxResults must be between 1 and UINT32_MAX - 1");
  }

  const auto validKey = [chunkType](const ChunkId &chunkId) {
    const auto &id = chunkId.data();
    if (id.empty() || static_cast<uint8_t>(id.front()) != chunkType) return false;
    std::string_view physicalKey(id.data() + 1, id.size() - 1);
    const auto colon = physicalKey.find(':');
    return colon != std::string_view::npos && colon > 0 && colon <= 16 && colon + 1 < physicalKey.size();
  };
  auto upperBound = cursor ? std::make_optional(cursor->chunkIdEnd) : std::nullopt;
  size_t maxReplayed = 0;
  if (cursor && cursor->inclusive) {
    if (!validKey(cursor->chunkIdEnd)) {
      co_return makeError(StorageClientCode::kInvalidArg, "invalid inclusive KvCache scan cursor");
    }
    // The legacy RPC skips an exclusive end's entire prefix subtree. Seek from
    // the successor of the next unread ID instead, preserving the carry's NULs.
    // If the ID ends in k FF bytes, this can replay at most k prefix ancestors.
    const auto &id = cursor->chunkIdEnd.data();
    for (auto it = id.rbegin(); it != id.rend() && static_cast<uint8_t>(*it) == 0xff; ++it) ++maxReplayed;
    upperBound = cursor->chunkIdEnd.incrementedAsBigEndian();
  }
  const uint64_t fetchLimit = uint64_t{maxResults} + maxReplayed + 1;
  if (fetchLimit > UINT32_MAX) {
    co_return makeError(StorageClientCode::kInvalidArg, "maxResults leaves no room for scan lookahead");
  }
  auto snapshot = getEffectiveConfig();
  if (!snapshot) co_return makeError(StorageClientCode::kNotInitialized, "effective config not initialized");
  auto range = unknownTableScanRange(snapshot->tables, chunkType, std::move(upperBound));
  CO_RETURN_ON_ERROR(range);
  const auto &[begin, end, nextRangeEnd] = *range;

  if (!txnClient_) {
    co_return makeError(StorageClientCode::kNotInitialized, "KvCacheClient is not started");
  }
  auto op = txnClient_->createListChunksOp(chainId, begin, end, static_cast<uint32_t>(fetchLimit));
  op.preferredTargetId = targetId;
  flat::UserInfo userInfo;
  if (snapshot->uid) {
    userInfo.uid = *snapshot->uid;
  }
  auto options = buildReadOptions(false, timeout_us);
  CO_RETURN_ON_ERROR(co_await txnClient_->listChunks({&op, 1}, userInfo, options));
  CO_RETURN_ON_ERROR(op.result.statusCode);

  auto &chunks = op.result.chunkMetaVec;
  const ChunkId *previous = nullptr;
  for (const auto &chunk : chunks) {
    if (chunk.chunkId < begin || chunk.chunkId >= end) {
      co_return MAKE_ERROR_F(StorageClientCode::kFoundBug,
                             "listChunks returned chunk {} outside [{}, {}) on chain {}",
                             chunk.chunkId,
                             begin,
                             end,
                             chainId);
    }
    if (previous && storage::compareSyncChunkIds(previous->data(), chunk.chunkId.data()) >= 0) {
      co_return MAKE_ERROR_F(StorageClientCode::kFoundBug,
                             "listChunks returned chunk {} after {} against native storage order on chain {}",
                             chunk.chunkId,
                             *previous,
                             chainId);
    }
    previous = &chunk.chunkId;
    if (!validKey(chunk.chunkId)) {
      co_return MAKE_ERROR_F(StorageClientCode::kDataCorruption,
                             "invalid KvCache chunk key {} on chain {}",
                             chunk.chunkId,
                             chainId);
    }
  }

  size_t replayed = 0;
  if (cursor && cursor->inclusive) {
    const std::string_view nextId = cursor->chunkIdEnd.data();
    while (replayed < chunks.size() && storage::compareSyncChunkIds(chunks[replayed].chunkId.data(), nextId) < 0) {
      if (replayed >= maxReplayed || !nextId.starts_with(chunks[replayed].chunkId.data())) {
        co_return MAKE_ERROR_F(StorageClientCode::kFoundBug,
                               "listChunks unexpectedly replayed {} before cursor {} on chain {}",
                               chunks[replayed].chunkId,
                               cursor->chunkIdEnd,
                               chainId);
      }
      ++replayed;
    }
  }
  chunks.erase(chunks.begin(), chunks.begin() + replayed);

  UnknownTableChunkList result;
  result.config = std::move(snapshot);
  if (chunks.size() > maxResults) {
    // The unread record is a stable logical position even if it is deleted
    // before the next call. No metadata is cached across pages.
    result.nextCursor = ListCursor{chunks[maxResults].chunkId, true};
    chunks.resize(maxResults);
  } else {
    if (op.result.moreChunksInRange) {
      co_return makeError(StorageClientCode::kFoundBug, "listChunks returned no lookahead with more chunks");
    }
    // There may be no records in this gap, but later gaps still need scanning.
    if (nextRangeEnd) result.nextCursor = ListCursor{*nextRangeEnd};
  }
  result.chunks = std::move(chunks);
  co_return result;
}

CoTryTask<KvUnknownTableBlobList> KvCacheClient::listUnknownTableBlobs(flat::ChainId chainId,
                                                                       std::optional<ListCursor> cursor,
                                                                       uint32_t maxResults,
                                                                       std::optional<flat::TargetId> targetId,
                                                                       std::optional<uint64_t> timeout_us) {
  auto page =
      co_await listUnknownTableChunks(KvMetaChunk, chainId, std::move(cursor), maxResults, targetId, timeout_us);
  CO_RETURN_ON_ERROR(page);
  KvUnknownTableBlobList result;
  result.blobs.reserve(page->chunks.size());
  for (const auto &chunk : page->chunks) {
    const auto &id = chunk.chunkId.data();
    std::string_view physicalKey(id.data() + 1, id.size() - 1);
    const auto colon = physicalKey.find(':');
    KvCacheBlobMeta meta;
    CO_RETURN_ON_ERROR(meta.deserializeFromChunkMeta(chainId, chunk));
    KvBlobKey key(std::string(physicalKey.substr(colon + 1)), meta.root, meta.depth);
    result.blobs.push_back(
        {std::string(physicalKey.substr(0, colon)), KvBlobInfo{std::move(key), std::move(meta), chainId}});
  }

  result.nextCursor = std::move(page->nextCursor);
  co_return result;
}

}  // namespace hf3fs::kvcache
