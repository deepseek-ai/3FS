#include "client/blob_kv/ChunkStore.h"

#include <folly/logging/xlog.h>
#include <folly/small_vector.h>

#include "client/blob_kv/Metrics.h"
#include "client/blob_kv/PackEngine.h"
#include "client/blob_kv/RetryOptions.h"
#include "client/blob_kv/TableScan.h"
#include "common/utils/Crc32c.h"

namespace hf3fs::blob_kv {

using hf3fs::storage::client::ReadIO;
using hf3fs::storage::client::WriteIO;

namespace {

Result<Void> validateChunkStoreTable(Uuid table, std::string_view op) {
  if (auto validation = validateTableId(table); validation.hasError()) {
    return makeError(StorageClientCode::kInvalidArg,
                     fmt::format("{} batch has invalid table '{}': {}", op, table, validation.error()));
  }
  return Void{};
}

Result<Void> validateBlobIdTable(storage::DataChunkSubtype subtype,
                                 Uuid tableId,
                                 const ChunkId &blobId,
                                 std::string_view op,
                                 size_t index) {
  auto parsed = parseChunkStoreBlobId(subtype, blobId);
  if (parsed.hasError()) {
    return makeError(StorageClientCode::kInvalidArg,
                     fmt::format("{} op {} has invalid ChunkStore blobId: {}", op, index, parsed.error()));
  }
  if (parsed->tableId != tableId) {
    return makeError(
        StorageClientCode::kInvalidArg,
        fmt::format("{} op {} blobId belongs to table '{}', batch table is '{}'", op, index, parsed->tableId, tableId));
  }
  return Void{};
}

void validateReadBatchTable(storage::DataChunkSubtype subtype, Uuid table, std::span<const ChunkStore::ReadOpBuf> ops) {
  auto tableValidation = validateChunkStoreTable(table, "HDD read");
  XLOGF_IF(FATAL, tableValidation.hasError(), "ChunkStore read batch has invalid table: {}", tableValidation.error());

  for (size_t i = 0; i < ops.size(); ++i) {
    auto validation = validateBlobIdTable(subtype, table, ops[i].chunkId, "HDD read", i);
    XLOGF_IF(FATAL, validation.hasError(), "ChunkStore read table invariant violated: {}", validation.error());
  }
}

// CRC32C of the bytes a successful read returned. StorageClient (CR and EC) has already checked the received buffer
// against `ChecksumInfo`, which holds the finalized CRC32C bit-inverted; reads without one (StorageClientInMem,
// non-CRC32C checksums) are checksummed here.
uint32_t verifiedReadCrc32c(const ReadIO &readIO, const uint8_t *data, uint32_t length) {
  const auto &checksum = readIO.result.checksum;
  return checksum.type == storage::ChecksumType::CRC32C ? ~checksum.value : crc32c::checksum(data, length);
}

}  // namespace

ChunkStore::ChunkStore(const ClientId &clientId,
                       Route route,
                       const PlacementConfig &placementConfig,
                       const StorageClient::Config &storageConfig,
                       hf3fs::client::ICommonMgmtdClient &mgmtdClient)
    : route_(std::move(route)),
      placementConfig_(placementConfig),
      storageConfig_(storageConfig),
      mgmtdClient_(mgmtdClient) {
  blobClient_ = std::make_unique<StorageClientBlobImpl>(clientId, storageConfig, mgmtdClient);
}

const flat::ChainTable *ChunkStore::findHistoricalChainTable(const flat::RoutingInfo *routing,
                                                             flat::ChainTableId tableId,
                                                             flat::ChainTableVersion version) {
  if (!routing || version == flat::ChainTableVersion(0)) return nullptr;
  const auto *table = routing->getChainTable(tableId, version);
  if (!table || table->chains.empty()) return nullptr;
  return table;
}

Result<std::vector<flat::ChainId>> ChunkStore::allVersionChains(const flat::RoutingInfo *routing,
                                                                flat::ChainTableId tableId) {
  if (!routing) return makeError(StorageClientCode::kRoutingError, "No HDD routing");
  const auto history = routing->chainTables.find(tableId);
  if (history == routing->chainTables.end())
    return makeError(StorageClientCode::kRoutingError, "HDD chain table missing");
  std::vector<flat::ChainId> chains;
  for (const auto &[version, route] : history->second)
    chains.insert(chains.end(), route.chains.begin(), route.chains.end());
  std::sort(chains.begin(), chains.end());
  chains.erase(std::unique(chains.begin(), chains.end()), chains.end());
  if (chains.empty()) return makeError(StorageClientCode::kRoutingError, "Empty HDD chain table");
  return chains;
}

Result<std::vector<flat::ChainId>> ChunkStore::allVersionChains(flat::ChainTableId tableId) const {
  const auto routing = mgmtdClient_.getRoutingInfo();
  return allVersionChains(routing ? routing->raw().get() : nullptr, tableId);
}

Result<Void> ChunkStore::start(folly::Executor::KeepAlive<> executor) {
  if (route_.chainTableId == 0) {
    return makeError(StatusCode::kInvalidConfig, "chunk_chain_table_id must be non-zero");
  }
  // Fast check: version 0 means "latest" in RoutingInfo::getChainTable — a moving
  // pointer, not a snapshot. KeyRecord.chunkChainTableVersion persists this config
  // value for per-key routing, so a floating version would silently break reads
  // after a chain table expansion. Require an explicitly pinned version.
  if (route_.chainTableVersion == 0) {
    return makeError(StatusCode::kInvalidConfig,
                     "chunk_chain_table_version must be an explicit non-zero version (0 = \"latest\" is not allowed)");
  }

  auto mapper = createChainMapper(route_.chainMapper);
  RETURN_ON_ERROR(mapper);
  chainMapper_ = std::move(*mapper);

  RETURN_ON_ERROR(blobClient_->start(executor));

  // Cache the chain table — (chain_table_id, chain_table_version) are immutable,
  // so the chain ID list never changes. Hot path skips routing lookup entirely.
  auto routing = mgmtdClient_.getRoutingInfo();
  if (!routing) {
    return makeError(StorageClientCode::kRoutingError, "HDD routing info not available at start");
  }
  auto *chainTable = routing->raw()->getChainTable(route_.chainTableId, route_.chainTableVersion);
  if (!chainTable || chainTable->chains.empty()) {
    return makeError(
        StorageClientCode::kRoutingError,
        fmt::format("HDD chain table not found at start: id={} ver={}", route_.chainTableId, route_.chainTableVersion));
  }
  chains_ = chainTable->chains;
  chunkPlacer_ = std::make_unique<ChunkPlacer>(placementConfig_,
                                               ChunkPlacer::Target{
                                                   .subtype = route_.subtype,
                                                   .chainMapper = chainMapper_,
                                                   .chunkChainTableId = route_.chainTableId,
                                                   .chains = chains_,
                                               },
                                               *blobClient_,
                                               mgmtdClient_,
                                               std::move(executor));

  return Void{};
}

void ChunkStore::stop() {
  // Stop background placement sampling before stopping blobClient_ since samples query space via blobClient_.
  if (chunkPlacer_ != nullptr) {
    chunkPlacer_->stop();
  }
  if (blobClient_) {
    blobClient_->stop();
  }
}

void ChunkStore::allocateChunkUuids(const Uuid &tableId, std::span<Uuid> chunkUuids) {
  assert(chunkPlacer_ != nullptr);
  chunkPlacer_->allocateChunkUuids(tableId, chunkUuids);
}

void ChunkStore::assignChunkUuids(const Uuid &tableId, std::span<WriteGroupPlan> writeGroups) {
  assert(chunkPlacer_ != nullptr);
  size_t totalChunks = 0;
  for (const WriteGroupPlan &group : writeGroups) {
    totalChunks += group.chunks.size();
  }
  if (totalChunks == 0) {
    return;
  }
  folly::small_vector<Uuid, 16> chunkUuids(totalChunks);
  allocateChunkUuids(tableId, chunkUuids);
  size_t offset = 0;
  for (WriteGroupPlan &group : writeGroups) {
    for (PhysicalChunkPlan &chunk : group.chunks) {
      chunk.chunkUuid = chunkUuids[offset++];
    }
  }
}

// ═══════════════════════════════════════════════════════════════════════════════
// Batch operations — uses StorageClientBlobImpl's batchWrite/batchRead.
//
// Resolves the HDD chain table once per batch, then hashes each ChunkId to
// select its target chain (ref: kvcache KvCacheWrite.cc entry pattern).
// ═══════════════════════════════════════════════════════════════════════════════

CoTryTask<void> ChunkStore::batchWrite(Uuid table,
                                       std::span<WriteOp> ops,
                                       const flat::UserInfo &userInfo,
                                       Deadline deadline) {
  CO_RETURN_ON_ERROR(validateChunkStoreTable(table, "HDD write"));
  if (ops.empty()) co_return Void{};
  auto options =
      makeRetryOptionsForDispatch<WriteOptions>(deadline, storageConfig_.retry(), "HDD batch write dispatch");
  CO_RETURN_ON_ERROR(options);
  // Wrap each op's pre-allocated RDMABuf as IOBuffer for RDMA zero-copy transfer.
  // No memcpy here — PackEngine already packed data directly into the RDMABuf.
  std::vector<IOBuffer> ioBuffers;
  ioBuffers.reserve(ops.size());
  for (size_t i = 0; i < ops.size(); i++) {
    ioBuffers.push_back(IOBuffer(ops[i].buf));
  }

  std::vector<WriteIO> writeIOs;
  std::vector<ChunkId> blobIds;
  writeIOs.reserve(ops.size());
  blobIds.reserve(ops.size());
  for (const auto &op : ops) {
    blobIds.push_back(makeBlobId(table, op.chunkUuid));
  }

  for (size_t i = 0; i < ops.size(); i++) {
    auto chainId = chainFor(table, ops[i].chunkUuid, chains_);

    writeIOs.push_back(blobClient_->createWriteIO(chainId,
                                                  blobIds[i],
                                                  /*offset=*/0,
                                                  /*length=*/ops[i].dataLen,
                                                  ops[i].chunkSize,
                                                  /*data=*/ioBuffers[i].data(),
                                                  /*buffer=*/&ioBuffers[i]));
  }

  // Execute batch write via StorageClientBlobImpl.
  std::vector<WriteIO *> failedIOs;
  co_await blobClient_->batchWrite(std::span<WriteIO>(writeIOs), userInfo, *options, &failedIOs);

  // Mark per-op results by checking individual IO lengthInfo
  for (size_t i = 0; i < ops.size(); i++) {
    if (writeIOs[i].result.lengthInfo) {
      ops[i].result = Status::OK;
    } else {
      ops[i].result = std::move(writeIOs[i].result.lengthInfo.error());
    }
  }

  co_return Void{};
}

CoTask<DispatchResult> ChunkStore::batchReadBuf(Uuid table,
                                                std::span<ReadOpBuf> ops,
                                                std::span<IOBuffer> ioBuffers,
                                                const flat::UserInfo &userInfo,
                                                Deadline deadline) {
  validateReadBatchTable(route_.subtype, table, ops);
  if (ops.empty()) co_return DispatchResult::resolved();

  for (size_t i = 0; i < ops.size(); ++i) {
    const auto &op = ops[i];
    if (op.length == 0 && op.data == nullptr) {
      continue;
    }
    if (op.ioBufIndex >= ioBuffers.size()) {
      co_return DispatchResult::notDispatched(
          Status(StatusCode::kInvalidArg,
                 fmt::format("read op {} references IOBuffer {}, but only {} buffers were provided",
                             i,
                             op.ioBufIndex,
                             ioBuffers.size())));
    }
    if (op.data == nullptr || !ioBuffers[op.ioBufIndex].contains(op.data, op.length)) {
      co_return DispatchResult::notDispatched(
          Status(StatusCode::kInvalidArg, fmt::format("read op {} range is outside IOBuffer {}", i, op.ioBufIndex)));
    }
  }
  auto options = makeRetryOptionsForDispatch<ReadOptions>(deadline, storageConfig_.retry(), "HDD batch read dispatch");
  if (options.hasError()) {
    co_return DispatchResult::notDispatched(std::move(options.error()));
  }
  options->set_enableChecksum(true);
  std::vector<ReadIO> readIOs;
  readIOs.reserve(ops.size());

  for (size_t i = 0; i < ops.size(); i++) {
    IOBuffer *ioBuf = (ops[i].length == 0 && ops[i].data == nullptr) ? nullptr : &ioBuffers[ops[i].ioBufIndex];
    readIOs.push_back(
        blobClient_->createReadIO(ops[i].chainId, ops[i].chunkId, ops[i].offset, ops[i].length, ops[i].data, ioBuf));
  }

  std::vector<ReadIO *> failedIOs;
  if (testBeforeBatchRead_) [[unlikely]] {
    testBeforeBatchRead_(ops);
  }
  co_await blobClient_->batchRead(std::span<ReadIO>(readIOs), userInfo, *options, &failedIOs);

  for (size_t i = 0; i < ops.size(); i++) {
    ops[i].blobLength = readIOs[i].result.chunkTotalLen;
    if (!readIOs[i].result.lengthInfo) {
      ops[i].result = std::move(readIOs[i].result.lengthInfo.error());
    } else if (*readIOs[i].result.lengthInfo != ops[i].length) {
      ops[i].result =
          Status(StatusCode::kDataCorruption,
                 fmt::format("read returned {} bytes, expected {}", *readIOs[i].result.lengthInfo, ops[i].length));
    } else {
      ops[i].result = Status::OK;
      ops[i].crc32c = verifiedReadCrc32c(readIOs[i], ops[i].data, ops[i].length);
    }
  }

  co_return DispatchResult::resolved();
}

CoTryTask<storage::ListChunksResult> ChunkStore::listTableBlobs(Uuid table,
                                                                flat::ChainId chainId,
                                                                const std::optional<ChunkId> &cursor,
                                                                uint32_t pageSize,
                                                                const flat::UserInfo &userInfo,
                                                                Deadline deadline) {
  CO_RETURN_ON_ERROR(validateChunkStoreTable(table, "HDD list"));
  if (pageSize == 0) co_return makeError(StatusCode::kInvalidArg, "HDD list page size must be positive");
  auto [begin, end] = blobIdRange(table);
  if (cursor) {
    if (*cursor <= begin || *cursor > end) {
      co_return makeError(StatusCode::kInvalidArg, "HDD list cursor outside table range");
    }
    end = *cursor;
  }
  auto options = makeRetryOptionsForDispatch<ReadOptions>(deadline, storageConfig_.retry(), "HDD list blobs dispatch");
  CO_RETURN_ON_ERROR(options);
  auto op = blobClient_->createListChunksOp(chainId, begin, end, pageSize);
  co_await blobClient_->listChunks({&op, 1}, userInfo, *options);
  if (!op.status()) co_return makeError(op.status());
  CO_RETURN_ON_ERROR(validateScanPage(op.result.chunkMetaVec, op.result.moreChunksInRange, begin, end));
  co_return std::move(op.result);
}

CoTryTask<uint64_t> ChunkStore::countTableBlobs(Uuid table,
                                                flat::ChainId chainId,
                                                uint32_t pageSize,
                                                const flat::UserInfo &userInfo,
                                                Deadline deadline) {
  std::optional<ChunkId> end;
  uint64_t count = 0;
  while (true) {
    auto page = co_await listTableBlobs(table, chainId, end, pageSize, userInfo, deadline);
    CO_RETURN_ON_ERROR(page);
    count += page->chunkMetaVec.size();
    if (testAfterCountPage_) testAfterCountPage_();
    if (!page->moreChunksInRange) break;
    end = page->chunkMetaVec.back().chunkId;
  }
  co_return count;
}

CoTryTask<void> ChunkStore::batchRemove(Uuid table,
                                        std::span<RemoveOp> ops,
                                        const flat::UserInfo &userInfo,
                                        Deadline deadline) {
  CO_RETURN_ON_ERROR(validateChunkStoreTable(table, "HDD remove"));
  for (size_t i = 0; i < ops.size(); ++i) {
    CO_RETURN_ON_ERROR(validateBlobIdTable(route_.subtype, table, ops[i].chunkId, "HDD remove", i));
  }
  if (ops.empty()) co_return Void{};
  auto options =
      makeRetryOptionsForDispatch<WriteOptions>(deadline, storageConfig_.retry(), "HDD exact remove dispatch");
  CO_RETURN_ON_ERROR(options);
  std::vector<storage::client::RemoveChunksOp> removes;
  removes.reserve(ops.size());
  for (const auto &op : ops) {
    removes.push_back(blobClient_->createRemoveOp(op.chainId, op.chunkId, op.chunkId.rangeEndForCurrentChunk(), 1));
  }
  co_await blobClient_->removeChunks(removes, userInfo, *options);
  for (size_t i = 0; i < ops.size(); ++i) {
    ops[i].result = removes[i].status();
    ops[i].numRemoved = ops[i].result.isOK() ? removes[i].result.numChunksRemoved : 0;
  }
  if (testAfterBatchRemove_) [[unlikely]]
    testAfterBatchRemove_(ops);
  co_return Void{};
}

CoTryTask<ChunkStore::RemoveResult> ChunkStore::removeTableBlobs(Uuid table,
                                                                 flat::ChainId chainId,
                                                                 uint32_t maxResults,
                                                                 const flat::UserInfo &userInfo,
                                                                 Deadline deadline) {
  CO_RETURN_ON_ERROR(validateChunkStoreTable(table, "HDD remove"));
  if (maxResults == 0) co_return makeError(StatusCode::kInvalidArg, "HDD remove page size must be positive");
  auto options =
      makeRetryOptionsForDispatch<WriteOptions>(deadline, storageConfig_.retry(), "HDD remove blobs dispatch");
  CO_RETURN_ON_ERROR(options);

  auto [begin, end] = blobIdRange(table);
  auto op = blobClient_->createRemoveOp(chainId, begin, end, maxResults);
  co_await blobClient_->removeChunks({&op, 1}, userInfo, *options);
  if (!op.status()) co_return makeError(op.status());
  co_return RemoveResult{.numRemoved = op.result.numChunksRemoved, .more = op.result.moreChunksInRange};
}

}  // namespace hf3fs::blob_kv
