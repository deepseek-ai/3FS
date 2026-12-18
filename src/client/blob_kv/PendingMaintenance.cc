#include "client/blob_kv/PendingMaintenance.h"

#include <algorithm>
#include <folly/container/F14Map.h>
#include <folly/container/F14Set.h>
#include <folly/experimental/Bits.h>
#include <folly/logging/xlog.h>
#include <folly/sorted_vector_types.h>

#include "client/blob_kv/BufferRounds.h"
#include "client/blob_kv/Metrics.h"
#include "client/blob_kv/ReadBinPacker.h"

namespace hf3fs::blob_kv::maintenance {

CoTryTask<PendingScanPage> scanPendingPage(KeyStore &keyStore,
                                           Uuid table,
                                           const PendingScanCursor &cursor,
                                           uint32_t pageSize,
                                           const flat::UserInfo &userInfo,
                                           Deadline deadline) {
  CO_RETURN_ON_ERROR(validateTableId(table));
  if (pageSize == 0 || cursor.chainIndex > keyStore.chains().size()) {
    co_return makeError(StatusCode::kInvalidArg, "invalid Pending page size or chain cursor");
  }
  if (deadline.expired()) co_return makeError(deadlineExceeded("Pending scan"));
  PendingScanPage page;
  page.next = cursor;
  if (cursor.chainIndex == keyStore.chains().size()) {
    page.done = true;
    co_return page;
  }
  auto [rangeBegin, rangeEnd] = pendingChunkRangeForTable(table);
  const auto end = cursor.end.value_or(rangeEnd);
  if (end < rangeBegin || rangeEnd < end) {
    co_return makeError(StatusCode::kInvalidArg, "Pending cursor is outside the table range");
  }
  KeyStore::ListOp listOp{.chainId = keyStore.chains()[cursor.chainIndex],
                          .chunkIdBegin = rangeBegin,
                          .chunkIdEnd = end,
                          .maxResults = pageSize};
  CO_RETURN_ON_ERROR(co_await keyStore.listChunks({&listOp, 1}, userInfo, deadline));
  if (!listOp.status.isOK()) co_return makeError(std::move(listOp.status));
  std::vector<ChunkId> pendingIds;
  for (const auto &meta : listOp.results) {
    pendingIds.push_back(meta.chunkId);
  }
  if (listOp.moreChunksInRange) {
    page.next.end = pendingIds.back();
  } else {
    ++page.next.chainIndex;
    page.next.end.reset();
  }
  page.done = page.next.chainIndex == keyStore.chains().size();
  auto &scan = page.records;
  scan.numDiscovered = pendingIds.size();
  if (pendingIds.empty()) co_return page;
  // Listing already carries the body and ETag of inline records; read back only the rest (non-inline, or an inline
  // body whose length disagrees with the listed length). readSlot[i] is record i's index in `reads`.
  std::vector<std::optional<size_t>> readSlot(pendingIds.size());
  std::vector<ChunkId> readIds;
  for (size_t i = 0; i < pendingIds.size(); ++i) {
    const auto &meta = listOp.results[i];
    if (meta.inlineData.empty() || meta.inlineData.size() != meta.length) {
      readSlot[i] = readIds.size();
      readIds.push_back(pendingIds[i]);
    }
  }
  std::vector<KeyStore::ReadResult> reads;
  if (!readIds.empty()) {
    auto read = co_await keyStore.batchRead(table, readIds, userInfo, deadline);
    CO_RETURN_ON_ERROR(read);
    reads = std::move(*read);
  }
  constexpr uint32_t kScanErrorLogIntervalMs = 10'000;
  for (size_t i = 0; i < pendingIds.size(); ++i) {
    std::string_view body = listOp.results[i].inlineData;
    ETag etag = std::move(listOp.results[i].etag);
    if (readSlot[i]) {
      auto &read = reads[*readSlot[i]];
      if (!read.found) {
        if (read.status.code() != StorageClientCode::kChunkNotFound) {
          ++scan.numReadFailed;
          recordMaintenanceIssue(table, "pending", read.status);
          XLOGF_EVERY_MS(WARN,
                         kScanErrorLogIntervalMs,
                         "Pending scan read failed: table={} id={} status={}",
                         table,
                         pendingIds[i],
                         read.status);
        }
        continue;
      }
      body = std::string_view(reinterpret_cast<const char *>(read.data.data()), read.data.size());
      etag = std::move(read.etag);
    }
    // A record without an ETag cannot be acknowledged, wherever the body came from.
    auto record = deserializePendingRecord(body);
    auto parsed = parsePendingChunkId(pendingIds[i]);
    if (record.hasError() || parsed.hasError() || parsed->first != table || etag.empty()) {
      ++scan.numInvalid;
      const auto status = record.hasError() ? record.error()
                          : parsed.hasError()
                              ? parsed.error()
                              : Status(StatusCode::kDataCorruption, "Pending table mismatch or empty ETag");
      recordMaintenanceIssue(table, "pending", status);
      XLOGF_EVERY_MS(WARN,
                     kScanErrorLogIntervalMs,
                     "Pending scan rejected record: table={} id={} status={}",
                     table,
                     pendingIds[i],
                     status);
      continue;
    }
    scan.items.push_back(PendingItem{.pendingChunkId = std::move(pendingIds[i]),
                                     .record = std::move(*record),
                                     .etag = std::move(etag),
                                     .storedAt = listOp.results[i].timestamp});
  }
  co_return page;
}

CoTryTask<PendingScanResult> scanAllPending(KeyStore &keyStore,
                                            Uuid table,
                                            uint32_t pageSize,
                                            const flat::UserInfo &userInfo,
                                            Deadline deadline) {
  PendingScanResult result;
  PendingScanCursor cursor;
  while (true) {
    auto page = co_await scanPendingPage(keyStore, table, cursor, pageSize, userInfo, deadline);
    CO_RETURN_ON_ERROR(page);
    result.numDiscovered += page->records.numDiscovered;
    result.numReadFailed += page->records.numReadFailed;
    result.numInvalid += page->records.numInvalid;
    for (auto &item : page->records.items) result.items.push_back(std::move(item));
    if (page->done) break;
    cursor = std::move(page->next);
  }
  co_return result;
}

// A larger historical footer budget still requires a caller-initiated retry.
CoTryTask<std::vector<ReadFooterResult>> batchReadFooters(ChunkStore &chunkStore,
                                                          ChunkBufAllocator &bufferAllocator,
                                                          Uuid table,
                                                          std::span<const ChunkId> chunkIds,
                                                          std::span<const flat::ChainId> chainIds,
                                                          std::span<const FooterReadLayout> layouts,
                                                          uint32_t chunkSize,
                                                          uint32_t footerReserved,
                                                          const flat::UserInfo &userInfo,
                                                          Deadline deadline) {
  CO_RETURN_ON_ERROR(validateTableId(table));
  if (chunkIds.size() != chainIds.size() || (!layouts.empty() && layouts.size() != chunkIds.size())) {
    co_return makeError(StatusCode::kFoundBug, "footer chunk IDs, chains and layouts have different sizes");
  }
  CO_RETURN_ON_ERROR_WRAP(ChunkFooter::validateBudget(chunkSize, footerReserved),
                          StatusCode::kFoundBug,
                          "invalid footer read layout");
  if (bufferAllocator.bufSize() < footerReserved || bufferAllocator.totalCount() == 0) {
    co_return makeError(StatusCode::kInvalidArg, "footer allocator has insufficient buffer capacity");
  }
  if (deadline.expired()) co_return makeError(deadlineExceeded("maintenance footer read dispatch"));
  std::vector<ReadFooterResult> results(chunkIds.size());
  if (chunkIds.empty()) co_return results;

  std::vector<FooterReadLayout> resolved(chunkIds.size());
  std::vector<bool> hinted(chunkIds.size(), false);
  std::vector<size_t> unknown;
  for (size_t i = 0; i < chunkIds.size(); ++i) {
    if (!layouts.empty() && layouts[i].valid(chunkSize, footerReserved)) {
      resolved[i] = layouts[i];
      hinted[i] = true;
    } else {
      unknown.push_back(i);
    }
  }
  // Both phases share buffer limits and the caller's deadline. Reserve one byte
  // per zero-length probe so even metadata-only IO has a valid, bounded buffer.
  auto readBatch = [&](std::span<const size_t> indices, bool probe) -> CoTryTask<void> {
    if (indices.empty()) co_return Void{};
    std::vector<uint32_t> readLengths;
    readLengths.reserve(indices.size());
    for (size_t i : indices) {
      if (probe) {
        readLengths.push_back(1);
      } else if (resolved[i].footerLength != 0) {
        readLengths.push_back(resolved[i].footerLength);
      } else {
        readLengths.push_back(std::min(resolved[i].blobLength, footerReserved));
      }
    }
    auto bins = planReadBins(readLengths, bufferAllocator.bufSize());
    auto rounds = co_await runBufferedRounds(
        bufferAllocator,
        deadline,
        bins.size(),
        [&](size_t cursor, uint32_t, std::vector<net::RDMABuf> bufs) -> CoTask<DispatchResult> {
          std::vector<IOBuffer> ioBuffers;
          std::vector<ChunkStore::ReadOpBuf> readOps;
          ioBuffers.reserve(bufs.size());
          for (auto &buf : bufs) ioBuffers.emplace_back(buf);
          for (size_t b = 0; b < bufs.size(); ++b) {
            for (const auto &slot : bins[cursor + b].slots) {
              const size_t i = indices[slot.readIndex];
              const uint32_t length = probe ? 0 : readLengths[slot.readIndex];
              readOps.push_back(ChunkStore::ReadOpBuf{.chunkId = chunkIds[i],
                                                      .offset = probe ? 0 : resolved[i].blobLength - length,
                                                      .length = length,
                                                      .data = ioBuffers[b].data() + slot.offsetInBuf,
                                                      .ioBufIndex = b,
                                                      .chainId = chainIds[i],
                                                      .result = Status::OK});
            }
          }
          auto dispatched = co_await chunkStore.batchReadBuf(table, readOps, ioBuffers, userInfo, deadline);
          if (dispatched.isNotDispatched()) co_return DispatchResult::notDispatched(dispatched.error());
          size_t opIndex = 0;
          for (size_t b = 0; b < bufs.size(); ++b) {
            for (const auto &slot : bins[cursor + b].slots) {
              const size_t i = indices[slot.readIndex];
              auto &result = results[i];
              auto &op = readOps[opIndex++];
              result = {};
              if (op.result.isOK()) {
                result.exists = true;
                result.blobLength = op.blobLength;
                if (op.blobLength <= ChunkFooter::TRAILER_SIZE || op.blobLength > chunkSize) {
                  result.status = Status(StatusCode::kDataCorruption, "invalid committed Blob length");
                  continue;
                }
                if (probe) {
                  resolved[i] = {.blobLength = op.blobLength, .footerLength = 0};
                  continue;
                }
                if (op.blobLength != resolved[i].blobLength) {
                  result.status = Status(StatusCode::kDataCorruption, "Blob length differs from Footer read layout");
                  continue;
                }
                auto footer = ChunkFooter::deserializeFromTail(op.data, op.length);
                if (footer.hasValue()) {
                  if (resolved[i].footerLength != 0 && footer->wireSize() != resolved[i].footerLength) {
                    result.status = Status(StatusCode::kDataCorruption, "Footer length differs from Allocation");
                  } else {
                    result.footer = std::move(*footer);
                  }
                } else {
                  result.footerParseFailed = true;
                  result.status = std::move(footer.error());
                }
              } else if (op.result.code() != StorageClientCode::kChunkNotFound) {
                result.status = std::move(op.result);
              }
            }
          }
          co_return DispatchResult::resolved();
        });
    if (rounds.notDispatchedError) co_return makeError(std::move(*rounds.notDispatchedError));
    if (rounds.resolvedPrefix < bins.size()) {
      co_return makeError(deadlineExceeded("maintenance footer buffer allocation"));
    }
    co_return Void{};
  };
  CO_RETURN_ON_ERROR(co_await readBatch(unknown, true));
  std::vector<size_t> toRead;
  for (size_t i = 0; i < chunkIds.size(); ++i) {
    if (hinted[i] || (results[i].exists && results[i].status.isOK())) toRead.push_back(i);
  }
  CO_RETURN_ON_ERROR(co_await readBatch(toRead, false));

  // A malformed hint must not become missing/unreferenced evidence. Retry once
  // using storage's length and the normal tail budget, without trusting the hint.
  std::vector<size_t> retry;
  for (size_t i : toRead) {
    if (hinted[i] && !results[i].status.isOK()) retry.push_back(i);
  }
  CO_RETURN_ON_ERROR(co_await readBatch(retry, true));
  std::erase_if(retry, [&](size_t i) { return !results[i].exists || !results[i].status.isOK(); });
  CO_RETURN_ON_ERROR(co_await readBatch(retry, false));
  co_return results;
}

Result<FooterDirectory> footerDirectory(const ReadFooterResult &read, Uuid table) {
  if (!read.status.isOK()) return makeError(read.status);
  if (read.isMissing()) return makeError(StorageClientCode::kChunkNotFound, "missing owner directory");
  if (read.footerParseFailed || read.footer.tablePrefix != table.asStringView() || read.footer.entries.empty()) {
    return makeError(StatusCode::kDataCorruption, "invalid owner directory");
  }
  const auto &footer = read.footer;
  RETURN_ON_ERROR(footer.validateUniqueKeys());
  const uint64_t footerSize = footer.wireSize();
  if (footerSize > read.blobLength) return makeError(StatusCode::kDataCorruption, "footer exceeds chunk size");
  const uint64_t dataEnd = read.blobLength - footerSize;
  FooterDirectory directory;
  std::vector<std::pair<uint64_t, uint64_t>> ranges;
  for (const auto &entry : footer.entries) {
    if (validateKey(entry.key, kMaxConfigurableKeyLen).hasError() || entry.size == 0 || entry.offset > dataEnd ||
        entry.size > dataEnd - entry.offset || entry.partCount == 0 || entry.partIndex >= entry.partCount) {
      return makeError(StatusCode::kDataCorruption, "invalid footer entry");
    }
    directory.keys.insert(entry.key);
    ranges.emplace_back(entry.offset, entry.offset + entry.size);
  }
  std::sort(ranges.begin(), ranges.end());
  uint64_t end = 0;
  bool contiguous = true;
  for (auto [begin, next] : ranges) {
    if (begin < end) {
      return makeError(StatusCode::kDataCorruption, "overlapping footer entries");
    }
    contiguous &= begin == end;
    directory.offsets.push_back(begin);
    end = next;
  }
  directory.offsets.push_back(end);
  if (!contiguous) directory.offsets.clear();
  return directory;
}

namespace {

Status validateKeyRecordForInspection(const KeyRecord &record, uint32_t chunkSize) {
  if (!record.locations.empty() && record.chunkChainTableVersion == 0) [[unlikely]] {
    return Status(StatusCode::kDataCorruption, "invalid owner value or route");
  }
  folly::F14FastSet<std::string_view> chunks;
  for (const auto &loc : record.locations) {
    if (loc.chunkUuid.size() != sizeof(Uuid) || loc.size == 0 || loc.offset > chunkSize ||
        loc.size > chunkSize - loc.offset || !chunks.insert(loc.chunkUuid).second) {
      return Status(StatusCode::kDataCorruption, "invalid owner locations");
    }
  }
  return Status::OK;
}

CoTryTask<std::vector<Result<ChunkInspection>>> inspectChunks(KeyStore &keyStore,
                                                              ChunkStore &chunkStore,
                                                              ChunkBufAllocator &bufferAllocator,
                                                              Uuid table,
                                                              std::span<const ChunkInspectionRequest> requests,
                                                              const flat::RoutingInfo *routing,
                                                              const TableConfig &config,
                                                              const flat::UserInfo &userInfo,
                                                              Deadline deadline) {
  if (deadline.expired()) co_return makeError(deadlineExceeded("Chunk inspection"));

  std::vector<Result<ChunkInspection>> result;
  std::vector<size_t> routedIndices;
  std::vector<size_t> hintIndices;
  for (const auto &request : requests) {
    if (request.tableId != config.chunk_chain_table_id()) {
      result.push_back(makeError(StorageClientCode::kRoutingError, "Chunk must use the expected chain table"));
      continue;
    }
    const auto *chainTable = ChunkStore::findHistoricalChainTable(routing, request.tableId, request.version);
    if (!chainTable) {
      result.push_back(makeError(StorageClientCode::kRoutingError, "Chunk historical route unavailable"));
      continue;
    }
    auto id = makeBlobId(table, request.uuid);
    const size_t index = chunkStore.chainMapper()->mapToIndex(table, id, chainTable->chains.size());
    result.push_back(ChunkInspection{.chunk = {.id = std::move(id), .chainId = chainTable->chains[index]}});
    routedIndices.push_back(result.size() - 1);
    if (request.checkMode == PendingCheckMode::kHintKeysFirst) hintIndices.push_back(result.size() - 1);
  }
  if (routedIndices.empty()) co_return result;

  // Views borrow records and footers for this batch. Reuse hint reads during
  // full inspection; ordered traversal keeps error selection deterministic.
  std::vector<folly::sorted_vector_set<std::string_view>> keysToCheck(result.size());
  for (const auto i : routedIndices) {
    keysToCheck[i] = folly::sorted_vector_set<std::string_view>(requests[i].keys.begin(), requests[i].keys.end());
  }
  struct KeyRecordRead {
    std::optional<KeyRecord> record;
    Status status = Status::OK;
  };
  folly::F14FastMap<std::string_view, KeyRecordRead> keyRecords;
  auto readKeyRecords = [&](std::span<const size_t> indices) -> CoTryTask<void> {
    std::vector<std::string_view> unread;
    for (const auto i : indices) {
      for (const auto key : keysToCheck[i]) {
        if (!keyRecords.contains(key)) unread.push_back(key);
      }
    }
    if (unread.empty()) co_return Void{};
    const folly::sorted_vector_set<std::string_view> keys(std::move(unread));
    std::vector<ChunkId> keyIds;
    for (const auto key : keys) keyIds.push_back(makeMetaChunkId(table, key));
    auto reads = co_await keyStore.batchRead(table, keyIds, userInfo, deadline);
    CO_RETURN_ON_ERROR(reads);
    auto key = keys.begin();
    for (auto &read : *reads) {
      KeyRecordRead &keyRead = keyRecords[*key++];
      if (!read.found) {
        if (read.status.code() != StorageClientCode::kChunkNotFound) keyRead.status = std::move(read.status);
        continue;
      }
      auto value =
          decodeMetaChunkRecord(std::string_view(reinterpret_cast<const char *>(read.data.data()), read.data.size()));
      if (value.hasError()) {
        keyRead.status = std::move(value.error());
      } else {
        keyRead.status = validateKeyRecordForInspection(*value, config.chunk_size());
        keyRead.record = std::move(*value);
      }
    }
    co_return Void{};
  };
  auto inspectChunkReferences = [&](size_t i, std::optional<uint64_t> dataEnd) {
    auto &inspection = *result[i];
    std::vector<std::pair<uint64_t, uint64_t>> ranges;
    auto &references = inspection.references;
    references.numKeysReferencingChunk = 0;
    references.numKeysChecked = keysToCheck[i].size();
    for (const auto &key : keysToCheck[i]) {
      // readKeyRecords() inserts every requested key, including missing/error results; dispatch failure returns early.
      const KeyRecordRead &keyRead = keyRecords.at(key);
      if (!keyRead.status.isOK()) inspection.status = keyRead.status;
      if (!keyRead.record) continue;
      bool keyReferences = false;
      for (const auto &loc : keyRead.record->locations) {
        if (loc.chunkUuid != requests[i].uuid.asStringView()) continue;
        keyReferences = true;
        const auto referenceVersion =
            flat::ChainTableVersion(static_cast<uint32_t>(keyRead.record->chunkChainTableVersion));
        const auto *referenceTable = ChunkStore::findHistoricalChainTable(
            routing,
            flat::ChainTableId(static_cast<uint32_t>(keyRead.record->chunkChainTableId)),
            referenceVersion);
        if (!referenceTable) {
          inspection.status = Status(StorageClientCode::kRoutingError, "current reference route is unavailable");
        } else if (referenceTable->chains[chunkStore.chainMapper()->mapToIndex(table,
                                                                               inspection.chunk.id,
                                                                               referenceTable->chains.size())] !=
                   inspection.chunk.chainId) {
          inspection.status = Status(StatusCode::kDataCorruption, "current reference resolves to a different chain");
        } else if (inspection.hddMissing) {
          inspection.referencedDataMissing = true;
          inspection.status = Status(StatusCode::kDataCorruption, "current reference points to a missing blob");
        }
        if (dataEnd && (loc.offset > *dataEnd || loc.size > *dataEnd - loc.offset)) {
          inspection.status = Status(StatusCode::kDataCorruption, "current reference overlaps the footer");
        }
        if (keyRead.status.isOK()) {
          ranges.emplace_back(static_cast<uint64_t>(loc.offset),
                              static_cast<uint64_t>(loc.offset) + static_cast<uint64_t>(loc.size));
        }
      }
      references.numKeysReferencingChunk += keyReferences;
    }
    std::sort(ranges.begin(), ranges.end());
    uint64_t previousEnd = 0;
    uint64_t liveBytes = 0;
    for (const auto &[begin, end] : ranges) {
      if (begin < previousEnd) {
        inspection.status = Status(StatusCode::kDataCorruption, "overlapping current references");
      }
      liveBytes += end - begin;
      previousEnd = end;
    }
    if (references.numKeysReferencingChunk != 0) {
      references.state = ReferenceState::kReferenced;
    } else if (inspection.footerOffsets && inspection.status.isOK()) {
      references.state = ReferenceState::kUnreferenced;
    }
    // Without a valid Footer or with any inspection error, leave liveBytes unknown, even if keys were read.
    if (inspection.footerOffsets && inspection.status.isOK()) {
      references.liveBytes = liveBytes;
      const auto &offsets = *inspection.footerOffsets;
      if (offsets.empty()) return;
      size_t liveIndex = 0;
      for (size_t entry = 0; entry + 1 < offsets.size(); ++entry) {
        if (liveIndex < ranges.size() && ranges[liveIndex].first == uint64_t(offsets[entry]) &&
            ranges[liveIndex].second == uint64_t(offsets[entry + 1])) {
          ++liveIndex;
          folly::Bits<uint64_t>::clear(references.unreferencedHintEntries.data(), entry);
        }
      }
      // Legacy hints can only become deletion bits when references match whole Footer entries.
      if (liveIndex != ranges.size()) references.unreferencedHintEntries.clear();
    }
  };

  CO_RETURN_ON_ERROR(co_await readKeyRecords(hintIndices));
  for (const auto i : hintIndices) inspectChunkReferences(i, std::nullopt);

  // HintKeysFirst can protect a Chunk without checking all its members: skip its Footer and leave liveBytes nullopt.
  // AllKeys bypasses this shortcut; unknown/error results still read the Footer.
  std::vector<ChunkId> ids;
  std::vector<flat::ChainId> chains;
  std::vector<size_t> footerIndices;
  std::vector<FooterReadLayout> layouts;
  for (const auto i : routedIndices) {
    const auto &inspection = *result[i];
    if (inspection.references.state == ReferenceState::kReferenced && inspection.status.isOK()) continue;
    ids.push_back(inspection.chunk.id);
    chains.push_back(inspection.chunk.chainId);
    footerIndices.push_back(i);
    layouts.push_back(requests[i].layout);
  }
  if (ids.empty()) co_return result;
  auto footers = co_await batchReadFooters(chunkStore,
                                           bufferAllocator,
                                           table,
                                           ids,
                                           chains,
                                           layouts,
                                           config.chunk_size(),
                                           config.footer_reserved(),
                                           userInfo,
                                           deadline);
  CO_RETURN_ON_ERROR(footers);
  std::vector<std::optional<uint64_t>> dataEnds(result.size());
  for (size_t j = 0; j < footerIndices.size(); ++j) {
    const auto i = footerIndices[j];
    auto &inspection = *result[i];
    const auto &read = (*footers)[j];
    inspection.hddMissing = read.isMissing();
    auto directory = footerDirectory(read, table);
    if (directory.hasError()) {
      if (!inspection.hddMissing) inspection.status = std::move(directory.error());
    } else {
      dataEnds[i] = read.blobLength - read.footer.wireSize();
      inspection.layout = {read.blobLength, static_cast<uint32_t>(read.footer.wireSize())};
      inspection.footerOffsets = std::move(directory->offsets);
      const auto &offsets = *inspection.footerOffsets;
      if (!offsets.empty()) {
        auto &unreferenced = inspection.references.unreferencedHintEntries;
        unreferenced.assign(folly::Bits<uint64_t>::blockCount(offsets.size() - 1), 0);
        // keysToCheck still contains only request hints; an unrelated absent owner is not a deletion hint.
        for (const auto &entry : read.footer.entries) {
          if (!requests[i].hintAllFooterKeys && !keysToCheck[i].contains(entry.key)) continue;
          const auto offset = std::lower_bound(offsets.begin(), offsets.end(), entry.offset);
          folly::Bits<uint64_t>::set(unreferenced.data(), offset - offsets.begin());
        }
      }
      keysToCheck[i].insert(directory->keys.begin(), directory->keys.end());
    }
  }
  CO_RETURN_ON_ERROR(co_await readKeyRecords(footerIndices));
  for (const auto i : footerIndices) inspectChunkReferences(i, dataEnds[i]);
  co_return result;
}

}  // namespace

CoTryTask<ChunkInspection> inspectChunk(KeyStore &keys,
                                        ChunkStore &chunks,
                                        ChunkBufAllocator &allocator,
                                        Uuid table,
                                        const ChunkInspectionRequest &request,
                                        const TableConfig &config,
                                        const flat::UserInfo &user,
                                        Deadline deadline) {
  CO_RETURN_ON_ERROR(validateTableId(table));
  CO_RETURN_ON_ERROR(ChunkFooter::validateBudget(config.chunk_size(), config.footer_reserved()));
  const auto routing = chunks.mgmtdClient().getRoutingInfo();
  auto result = co_await inspectChunks(keys,
                                       chunks,
                                       allocator,
                                       table,
                                       {&request, 1},
                                       routing ? routing->raw().get() : nullptr,
                                       config,
                                       user,
                                       deadline);
  CO_RETURN_ON_ERROR(result);
  co_return std::move(result->front());
}

}  // namespace hf3fs::blob_kv::maintenance
