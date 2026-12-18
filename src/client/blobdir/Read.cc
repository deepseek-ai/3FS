#include <algorithm>
#include <cstring>
#include <folly/experimental/coro/Collect.h>
#include <folly/logging/xlog.h>
#include <span>

#include "client/blobdir/Internal.h"
#include "client/blobdir/PutSession.h"
#include "client/storage/StorageClientImpl.h"
#include "common/monitor/Recorder.h"

// The read side of BlobDirectory: index-record reads, stat, pinned data reads and
// directory enumeration. Everything
// here is IO-read-only — no chunk is ever created, mutated or removed by this file.

namespace hf3fs::blobdir {

using detail::decodeBlobAttr;
using detail::layoutChains;

namespace {

// the read side's size distributions, sampled on success only
monitor::DistributionRecorder readBytes{"blob_dir.read.bytes"};
monitor::DistributionRecorder listEntries{"blob_dir.list.entries"};

}  // namespace

CoTryTask<std::optional<BlobDirectory::BlobAttr>> BlobDirectory::readIndexRecord(const flat::UserInfo &userInfo,
                                                                                 flat::ChainId chainId,
                                                                                 const storage::ChunkId &indexId) {
  // One exact-id read of the inline index chunk: the engine answers from its meta KV
  // (no data-disk IO) and the CR client serves buffer-less reads by inline transmission.
  // Read up to the inline cap: a newer writer's larger record must come back whole, or
  // it would misread as truncation-corruption below.
  auto io = indexStorage_->createReadIO(chainId, indexId, 0, kIndexChunkSize, nullptr, nullptr);
  auto read = co_await indexStorage_->read(io, userInfo);
  if (!read.hasError() && io.result.lengthInfo.hasError()) {
    read = makeError(io.result.lengthInfo.error());
  }
  if (read.hasError()) {
    if (isNotFound(read.error().code())) {
      co_return std::nullopt;
    }
    co_return makeError(read.error());
  }
  const auto &result = io.result;
  if (*result.lengthInfo != result.chunkTotalLen) {  // the whole (variable-length) record, nothing beyond
    auto msg = fmt::format("blob index chunk {} has unexpected length: total {} read {}",
                           indexId,
                           result.chunkTotalLen,
                           *result.lengthInfo);
    XLOGF(DFATAL, "{}", msg);
    co_return makeError(StatusCode::kDataCorruption, std::move(msg));
  }
  const std::string_view bytes(reinterpret_cast<const char *>(result.allocatedBuf.data.data()), *result.lengthInfo);
  auto attr = decodeBlobAttr(bytes, result.etag, indexId, result.timestamp);
  CO_RETURN_ON_ERROR(attr);
  co_return std::move(*attr);
}

CoTryTask<std::optional<BlobDirectory::BlobAttr>> BlobDirectory::statBlob(const flat::UserInfo &userInfo,
                                                                          meta::InodeId dirId,
                                                                          const meta::Layout &layout,
                                                                          std::string_view name) {
  auto guard = detail::recordOp("stat");
  auto index = resolveIndex(dirId, layout, name);
  if (index.hasError()) {
    guard.reportWithCode(getStatusCode(index));
    CO_RETURN_ERROR(index);
  }
  auto result = co_await readIndexRecord(userInfo, index->first, index->second);
  guard.reportWithCode(getStatusCode(result));
  co_return result;
}

CoTryTask<uint64_t> BlobDirectory::ReadSession::read(BlobDirectory &dir,
                                                     const flat::UserInfo &userInfo,
                                                     meta::InodeId dirId,
                                                     const meta::Layout &layout,
                                                     std::string_view name,
                                                     uint64_t offset,
                                                     uint8_t *data,
                                                     uint64_t length,
                                                     storage::client::IOBuffer *buffer,
                                                     ReadStat stat) {
  if (length == 0) co_return 0;
  auto lock = co_await mutex_.co_scoped_lock();
  if (pinned_) {
    const auto [attr, version] = *pinned_;
    lock.unlock();
    co_return co_await dir.readBlob(userInfo, dirId, layout, name, attr, offset, data, length, buffer, {}, version);
  }

  auto selection = versions_->select();
  const auto hint = hint_();
  auto candidate = hint.attr ? versions_->get(hint.attr->version()) : nullptr;
  std::optional<BlobAttr> observed;
  bool queried = false;
  auto query = [&]() -> CoTryTask<std::optional<BlobAttr>> {
    queried = true;
    auto current = stat ? co_await stat() : co_await dir.statBlob(userInfo, dirId, layout, name);
    CO_RETURN_ON_ERROR(current);
    observed = *current;
    co_return current;
  };
  Result<uint64_t> read = uint64_t{0};
  const bool mustQuery = !candidate || hint.needsRefresh || candidate->stale.load(std::memory_order_acquire);
  if (mustQuery) {
    auto current = co_await query();
    CO_RETURN_ON_ERROR(current);
    if (!*current) co_return makeError(StorageClientCode::kStaleVersion, "blob name disappeared during read");
  } else if (revalidateOnFirstRead_) {
    auto [current, initialRead] = co_await folly::coro::collectAll(
        query(),
        dir.readBlob(userInfo, dirId, layout, name, *hint.attr, offset, data, length, buffer, {}, candidate));
    CO_RETURN_ON_ERROR(current);
    if (!*current) co_return makeError(StorageClientCode::kStaleVersion, "blob name disappeared during read");
    read = std::move(initialRead);
  } else {
    // The diagnostic query supplies recovery attributes and publishes stale on
    // the attempted version, even when recovery later succeeds.
    read = co_await dir
               .readBlob(userInfo, dirId, layout, name, *hint.attr, offset, data, length, buffer, query, candidate);
  }
  // Another reader may publish stale between the hint check and data entry.
  // That is usable version evidence, but still needs one query to select anew.
  if (read.hasError() && read.error().code() == StorageClientCode::kStaleVersion && !queried && candidate &&
      candidate->stale.load(std::memory_order_acquire)) {
    auto current = co_await query();
    CO_RETURN_ON_ERROR(current);
  }
  if (read.hasError() && (read.error().code() != StorageClientCode::kStaleVersion || !observed)) {
    CO_RETURN_ERROR(read);
  }

  const auto attr = observed ? *observed : *hint.attr;
  pinned_.emplace(attr, versions_->get(attr.version()));
  const auto &version = pinned_->second;
  if (mustQuery || attr.version() != hint.attr->version()) {
    read = co_await dir.readBlob(userInfo, dirId, layout, name, attr, offset, data, length, buffer, {}, version);
  } else if (version->stale.load(std::memory_order_acquire)) {
    co_return makeError(StorageClientCode::kStaleVersion, "blob read version is stale");
  }
  CO_RETURN_ON_ERROR(read);
  co_return *read;
}

CoTryTask<uint64_t> BlobDirectory::readBlob(const flat::UserInfo &userInfo,
                                            meta::InodeId dirId,
                                            const meta::Layout &layout,
                                            std::string_view name,
                                            const BlobAttr &attr,
                                            uint64_t offset,
                                            uint8_t *data,
                                            uint64_t length,
                                            storage::client::IOBuffer *buffer,
                                            ReadStat stat,
                                            std::shared_ptr<ReadVersion> version) {
  auto guard = detail::recordOp("read");
  auto result = co_await readBlobImpl(userInfo,
                                      dirId,
                                      layout,
                                      name,
                                      attr,
                                      offset,
                                      data,
                                      length,
                                      buffer,
                                      std::move(stat),
                                      version);
  guard.reportWithCode(getStatusCode(result));
  if (!result.hasError()) {
    readBytes.addSample(*result);
  }
  co_return result;
}

CoTryTask<uint64_t> BlobDirectory::readBlobImpl(const flat::UserInfo &userInfo,
                                                meta::InodeId dirId,
                                                const meta::Layout &layout,
                                                std::string_view name,
                                                const BlobAttr &attr,
                                                uint64_t offset,
                                                uint8_t *data,
                                                uint64_t length,
                                                storage::client::IOBuffer *buffer,
                                                ReadStat stat,
                                                const std::shared_ptr<ReadVersion> &version) {
  if (length == 0) co_return 0;
  const auto id = attr.version();
  if (version) {
    if (version->id != id) {
      auto message = fmt::format("blob read version ({}, {}) does not match attribute version ({}, {})",
                                 version->id.uuid,
                                 version->id.seq,
                                 id.uuid,
                                 id.seq);
      XLOGF(ERR, "{}", message);
      co_return makeError(StorageClientCode::kFoundBug, std::move(message));
    }
    if (version->stale.load(std::memory_order_acquire)) {
      co_return makeError(StorageClientCode::kStaleVersion, "blob read version is stale");
    }
  }
  const auto &dataLayout = attr.dataLayoutOr(layout);
  CO_RETURN_ON_ERROR(layoutChains(dataLayout));  // div-by-zero gate before the geometry math
  const uint32_t chunkSize = dataLayout.chunkSize;
  if (offset >= attr.length) {
    co_return 0;
  }
  const uint64_t readLen = std::min(length, attr.length - offset);
  const uint64_t end = offset + readLen;
  const uint64_t firstChunk = offset / chunkSize;
  const uint64_t lastChunk = (end - 1) / chunkSize;
  if (lastChunk >= kMaxDataChunks) {  // a valid index can never promise more chunks
    auto msg = fmt::format("blob generation {} length {} exceeds the chunk index space",
                           attr.putUuid.toHexString(),
                           attr.length);
    XLOGF(DFATAL, "{}", msg);
    co_return makeError(StatusCode::kDataCorruption, std::move(msg));
  }

  // straight into the caller's registered buffer, one IO per touched chunk
  std::vector<storage::client::ReadIO> ios;
  ios.reserve(lastChunk - firstChunk + 1);
  for (uint64_t i = firstChunk; i <= lastChunk; i++) {
    auto chunk = resolveData(dirId, layout, attr.dataLayout, name, attr.putUuid, uint32_t(i));
    CO_RETURN_ON_ERROR(chunk);
    const uint64_t chunkStart = i * chunkSize;
    const uint64_t sliceBegin = std::max(offset, chunkStart);
    const uint64_t sliceEnd = std::min(end, chunkStart + chunkSize);
    ios.push_back(storage_->createReadIO(chunk->first,
                                         chunk->second,
                                         uint32_t(sliceBegin - chunkStart),
                                         uint32_t(sliceEnd - sliceBegin),
                                         data + (sliceBegin - offset),
                                         buffer));
  }

  CO_RETURN_ON_ERROR(co_await storage_->batchRead(ios, userInfo));
  uint64_t bytes = 0;
  std::optional<Status> dataError;
  for (const auto &io : ios) {
    if (io.result.lengthInfo.hasError()) {
      const auto &error = io.result.lengthInfo.error();
      // Only missing data may indicate a reclaimed generation. Other read errors
      // keep their original status instead of being reclassified by an index read.
      if (!isNotFound(error.code())) co_return makeError(error);
      dataError = error;
    } else {
      bytes += *io.result.lengthInfo;
      // An append can grow the physical tail beyond the pinned length. Validate the requested slice.
      if (*io.result.lengthInfo != io.length) {
        dataError =
            Status(StatusCode::kDataCorruption,
                   fmt::format("blob data chunk {} length {} != {}", io.chunkId, *io.result.lengthInfo, io.length));
      }
    }
  }
  if (!dataError) co_return readLen;

  // Index and data reads are not atomic. Recheck only after an anomaly, and never
  // switch versions here: the caller must observe a failed read, not mixed data.
  auto current = stat ? co_await stat() : co_await statBlob(userInfo, dirId, layout, name);
  CO_RETURN_ON_ERROR(current);
  if (!*current || (*current)->version() != id) {
    if (version) ReadVersions::invalidate(version);
    co_return makeError(StorageClientCode::kStaleVersion, "blob version changed or deleted during read");
  }
  auto message = fmt::format("blob {} version ({}, {}) is current but data is invalid: {} (read {}, expected {})",
                             name,
                             id.uuid,
                             id.seq,
                             dataError->describe(),
                             bytes,
                             readLen);
  XLOGF(ERR, "{}", message);
  co_return makeError(StorageClientCode::kFoundBug, std::move(message));
}

CoTryTask<uint64_t> BlobDirectory::PutSession::read(uint64_t offset,
                                                    uint8_t *data,
                                                    uint64_t length,
                                                    storage::client::IOBuffer *buffer) {
  if (closed_) {
    co_return makeError(StatusCode::kInvalidArg, "blob put session is closed");
  }
  if (offset >= length_ || length == 0) {
    co_return 0;
  }
  const uint64_t readLen = std::min(length, length_ - offset);
  const uint64_t end = offset + readLen;
  const uint32_t chunkSize = dataLayout().chunkSize;
  // Missing chunks and unwritten tails are holes before commit materializes them.
  // Only read extents that a successful write confirmed: a missing/short written
  // chunk remains an error, never silently turns into a hole.
  std::memset(data, 0, readLen);
  if (offset < chunk0Buf_.size()) {
    std::memcpy(data, chunk0Buf_.data() + offset, std::min(end, uint64_t(chunk0Buf_.size())) - offset);
  }
  std::vector<storage::client::ReadIO> ios;
  for (auto it = dataEnds_.lower_bound(std::max<uint64_t>(1, offset / chunkSize));
       it != dataEnds_.end() && uint64_t(it->first) * chunkSize < end;
       ++it) {
    const uint64_t chunkStart = uint64_t(it->first) * chunkSize;
    const uint64_t begin = std::max(offset, chunkStart);
    const uint64_t limit = std::min(end, chunkStart + it->second);
    if (begin >= limit) {
      continue;
    }
    auto chunk = resolveData(it->first);
    CO_RETURN_ON_ERROR(chunk);
    ios.push_back(dir_->storage_->createReadIO(chunk->first,
                                               chunk->second,
                                               uint32_t(begin - chunkStart),
                                               uint32_t(limit - begin),
                                               data + (begin - offset),
                                               buffer));
  }
  if (!ios.empty()) {
    CO_RETURN_ON_ERROR(co_await dir_->storage_->batchRead(std::span(ios.data(), ios.size()), userInfo_));
    for (const auto &io : ios) {
      CO_RETURN_ON_ERROR(io.result.lengthInfo);
      if (*io.result.lengthInfo != io.length) {
        co_return makeError(StatusCode::kDataCorruption, "short read of written blob data");
      }
    }
  }
  co_return readLen;
}

CoTryTask<std::vector<BlobDirectory::BlobEntry>> BlobDirectory::listBlobs(const flat::UserInfo &userInfo,
                                                                          meta::InodeId dirId,
                                                                          const meta::Layout &layout) {
  auto guard = detail::recordOp("list");
  auto result = co_await listBlobsImpl(userInfo, dirId, layout);
  guard.reportWithCode(getStatusCode(result));
  if (!result.hasError()) {
    listEntries.addSample(result->size());
  }
  co_return result;
}

CoTryTask<std::vector<BlobDirectory::BlobEntry>> BlobDirectory::listBlobsImpl(const flat::UserInfo &userInfo,
                                                                              meta::InodeId dirId,
                                                                              const meta::Layout &layout) {
  auto chains = allChains(layout);
  CO_RETURN_ON_ERROR(chains);

  const auto [begin, end] = indexNameRange(dirId);
  auto &client = storageFor(begin);  // the whole scan is in the index namespace

  // Per-chain cursor pagination (the list is descending, so the cursor is each page's
  // minimum id, becoming the next round's exclusive end). Every round batches all
  // still-unfinished chains into one listChunks call — the client groups the ops by node
  // internally, so the chains proceed concurrently instead of one after another.
  struct ChainCursor {
    flat::ChainId chainId;
    storage::ChunkId end;
  };
  std::vector<ChainCursor> pending;
  pending.reserve(chains->size());
  for (auto chainId : *chains) {
    pending.push_back(ChainCursor{chainId, end});
  }

  std::vector<BlobEntry> entries;
  while (!pending.empty()) {
    std::vector<storage::client::ListChunksOp> ops;
    ops.reserve(pending.size());
    const auto batchSize = listBatchSize_.load(std::memory_order_relaxed);
    for (const auto &cursor : pending) {
      ops.push_back(client.createListChunksOp(cursor.chainId, begin, cursor.end, batchSize));
    }
    CO_RETURN_ON_ERROR(co_await client.listChunks(std::span(ops.data(), ops.size()), userInfo));

    std::vector<ChainCursor> next;
    for (size_t i = 0; i < ops.size(); i++) {
      auto &listed = ops[i].result;
      CO_RETURN_ON_ERROR(listed.statusCode);
      const auto &metas = listed.chunkMetaVec;
      for (const auto &meta : metas) {
        // Validate even the final page before decoding or accumulating entries.
        // Every id in [begin, end) also makes the next page's minimum strictly
        // smaller than this page's exclusive end.
        if (meta.chunkId < begin || !(meta.chunkId < pending[i].end)) {
          XLOGF(ERR,
                "blob dir {} list on chain {} returned chunk {} outside [{}, {})",
                dirId,
                pending[i].chainId,
                meta.chunkId,
                begin,
                pending[i].end);
          co_return makeError(StorageClientCode::kFoundBug, "listBlobs returned chunk outside requested range");
        }
        const std::string_view id = meta.chunkId.data();
        // The scan already restricts the namespace and directory; only decode the name.
        if (id.size() <= kIndexIdOverhead || uint8_t(id[kIndexIdOverhead - 1]) != id.size() - kIndexIdOverhead) {
          XLOGF(DFATAL, "invalid blob index chunk id {}", meta.chunkId);
          co_return makeError(StatusCode::kDataCorruption, "invalid blob index name length");
        }
        if (meta.inlineData.empty()) {
          // Every index chunk is engine-inline and the list carries its record back
          // in inlineData — an empty record is a broken invariant, not a legal state
          XLOGF(DFATAL, "blob index chunk {} listed without inline data, skipped", meta.chunkId);
          continue;
        }
        auto attr = decodeBlobAttr(meta.inlineData, meta.etag, meta.chunkId, meta.timestamp);
        CO_RETURN_ON_ERROR(attr);
        entries.push_back(BlobEntry::fromAttr(std::string(id.substr(kIndexIdOverhead)), std::move(*attr)));
      }
      if (!listed.moreChunksInRange) {
        continue;
      }
      if (metas.empty()) {
        XLOGF(DFATAL,
              "BUG: blob dir {} list on chain {} reports more chunks but returned none",
              dirId,
              pending[i].chainId);
        co_return makeError(StorageClientCode::kFoundBug, "listBlobs made no progress");
      }
      auto cursor = std::min_element(metas.begin(), metas.end(), [](const auto &a, const auto &b) {
                      return a.chunkId < b.chunkId;
                    })->chunkId;
      next.push_back(ChainCursor{pending[i].chainId, std::move(cursor)});
    }
    pending = std::move(next);
  }
  co_return entries;
}

CoTryTask<bool> BlobDirectory::containsAnyBlob(const flat::UserInfo &userInfo,
                                               meta::InodeId dirId,
                                               const meta::Layout &layout) {
  auto guard = detail::recordOp("contains_any");
  auto result = co_await containsAnyBlobImpl(userInfo, dirId, layout);
  guard.reportWithCode(getStatusCode(result));
  co_return result;
}

CoTryTask<bool> BlobDirectory::containsAnyBlobImpl(const flat::UserInfo &userInfo,
                                                   meta::InodeId dirId,
                                                   const meta::Layout &layout) {
  auto chains = allChains(layout);
  CO_RETURN_ON_ERROR(chains);
  const auto [begin, end] = indexNameRange(dirId);
  auto &client = storageFor(begin);

  // one batched listChunks call: a limit-1 index-namespace probe per chain, concurrently
  std::vector<storage::client::ListChunksOp> ops;
  ops.reserve(chains->size());
  for (auto chainId : *chains) {
    ops.push_back(client.createListChunksOp(chainId, begin, end, 1));
  }
  CO_RETURN_ON_ERROR(co_await client.listChunks(std::span(ops.data(), ops.size()), userInfo));
  for (const auto &op : ops) {
    CO_RETURN_ON_ERROR(op.result.statusCode);
    if (!op.result.chunkMetaVec.empty()) {
      co_return true;
    }
  }
  co_return false;
}

}  // namespace hf3fs::blobdir
