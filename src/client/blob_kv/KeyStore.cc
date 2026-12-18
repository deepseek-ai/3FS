#include "client/blob_kv/KeyStore.h"

#include <folly/logging/xlog.h>

#include "client/blob_kv/Metrics.h"
#include "client/blob_kv/RetryOptions.h"
#include "client/blob_kv/TableScan.h"
#include "common/utils/Duration.h"
#include "common/utils/Uuid.h"

namespace hf3fs::blob_kv {

using hf3fs::storage::client::MultiUpdateIO;
using hf3fs::storage::client::ReadIO;
using hf3fs::storage::client::UpdateOp;
using hf3fs::storage::client::WriteIO;

KeyStore::KeyStore(const ClientId &clientId,
                   const TableConfig &tableConfig,
                   const StorageClient::Config &storageConfig,
                   hf3fs::client::ICommonMgmtdClient &mgmtdClient)
    : tableConfig_(tableConfig),
      storageConfig_(storageConfig) {
  txnClient_ = std::make_unique<txn::StorageClientTxn>(clientId, storageConfig, mgmtdClient);
}

Result<Void> KeyStore::start(folly::Executor::KeepAlive<> executor) {
  // Fast check: version 0 means "latest" in RoutingInfo::getChainTable — a moving
  // pointer, not a snapshot. Persisted records (KeyRecord/PendingRecord) store this
  // config value, so a floating version would silently break reads after a chain
  // table expansion. Require an explicitly pinned version.
  if (tableConfig_.key_chain_table_version() == 0) {
    return makeError(StatusCode::kInvalidConfig,
                     "key_chain_table_version must be an explicit non-zero version (0 = \"latest\" is not allowed)");
  }

  auto mapper = createChainMapper(tableConfig_.key_chain_mapper());
  RETURN_ON_ERROR(mapper);
  chainMapper_ = std::move(*mapper);

  RETURN_ON_ERROR(txnClient_->start(executor));

  // Cache the chain table — (chain_table_id, chain_table_version) are immutable,
  // so the chain ID list never changes. Hot path skips routing lookup entirely.
  auto routing = txnClient_->getCurrentRoutingInfo();
  if (!routing) {
    return makeError(StorageClientCode::kRoutingError, "SSD routing info not available at start");
  }
  auto *chainTable =
      routing->raw()->getChainTable(tableConfig_.key_chain_table_id(), tableConfig_.key_chain_table_version());
  if (!chainTable || chainTable->chains.empty()) {
    return makeError(StorageClientCode::kRoutingError,
                     fmt::format("SSD chain table not found at start: id={} ver={}",
                                 tableConfig_.key_chain_table_id(),
                                 tableConfig_.key_chain_table_version()));
  }
  chains_ = chainTable->chains;

  return Void{};
}

void KeyStore::stop() {
  if (txnClient_) {
    txnClient_->stop();
  }
}

// ═══════════════════════════════════════════════════════════════════════════════
// Batch write — each op independently specifies CAS semantics.
//
// UpdateFlags mapping:
//   - InlineChunk if the value fits the inline threshold (kInlineValueMaxSize);
//     larger values use a regular on-disk chunk written with PutChunk.
//   - If op.failIfExists → also set FailIfExists.
//
// ETag semantics (mirroring the ChunkEngine behavior):
//   - expectedTag="" + no FailIfExists → unconditional write (upsert)
//   - expectedTag="" + FailIfExists    → put-if-absent; returns kChunkAlreadyExists if chunk exists
//   - expectedTag=<etag>              → CAS; returns kChunkETagMismatch if current etag differs
//
// On failure, resultEtag = current chunk's etag (like atomic CAS writing back old value).
// On success, resultEtag = the UUID supplied as desiredTag.
// ═══════════════════════════════════════════════════════════════════════════════

CoTryTask<void> KeyStore::batchWrite(Uuid table,
                                     std::span<WriteOp> ops,
                                     const flat::UserInfo &userInfo,
                                     Deadline deadline) {
  if (ops.empty()) {
    co_return Void{};
  }
  auto options =
      makeRetryOptionsForDispatch<WriteOptions>(deadline, storageConfig_.retry(), "SSD batch write dispatch");
  CO_RETURN_ON_ERROR(options);
  std::vector<UpdateOp> writeOps;
  std::vector<size_t> ioToOp;  // writeOps[j] corresponds to ops[ioToOp[j]]
  writeOps.reserve(ops.size());
  ioToOp.reserve(ops.size());

  uint32_t maxChunkSize = tableConfig_.key_max_meta_chunk_size();

  // Record categories share the same KeyStore IO path.
  static const auto metaTag = monitor::TagSet::create(monitor::TagKey::kInstance, "meta");
  static const auto pendingTag = monitor::TagSet::create(monitor::TagKey::kInstance, "pending");
  static const auto candidateTag = monitor::TagSet::create(monitor::TagKey::kInstance, "candidate");
  auto recordTag = [&](const ChunkId &chunkId) -> const monitor::TagSet & {
    const auto &id = chunkId.data();
    if (id.starts_with(static_cast<char>(storage::ChunkIdPrefix::BlobKvCandidate))) return candidateTag;
    if (id.starts_with(static_cast<char>(storage::ChunkIdPrefix::BlobKvPending))) return pendingTag;
    return metaTag;
  };

  for (size_t i = 0; i < ops.size(); i++) {
    size_t size = ops[i].data.size();
    if (size > maxChunkSize) {
      ops[i].result =
          Status(StorageClientCode::kInvalidArg,
                 fmt::format("KeyStore value ({} bytes) exceeds key_max_meta_chunk_size ({})", size, maxChunkSize));
      continue;
    }

    const auto &tag = recordTag(ops[i].chunkId);
    keystore_value_bytes.addSample(size, tag);

    auto chainId = chains_[chainMapper_->mapToIndex(table, ops[i].chunkId, chains_.size())];

    // FromBlobClient: storage servers with reject_non_blob_client enabled only
    // accept updates carrying this flag; blob_kv is a blob-semantics client.
    auto flags = storage::UpdateFlags::FromBlobClient;
    if (size <= kInlineValueMaxSize) {
      // InlineChunk → ChunkEngine stores data in RocksDB value (inline_data),
      // sized by the actual data length (chunkSize is ignored on this path).
      flags = flags | storage::UpdateFlags::InlineChunk;
    } else {
      // PutChunk replaces the whole record, including an inline or longer version.
      keystore_value_non_inline.addSample(1, tag);
      flags = flags | storage::UpdateFlags::PutChunk;
    }
    if (ops[i].failIfExists) {
      flags = flags | storage::UpdateFlags::FailIfExists;
    }

    // buffer=nullptr → inlineXmit (data sent via RPC, no RDMA registration needed).
    // chunkSize=maxChunkSize bounds writes and matches the blind-read length.
    // The engine chooses external allocation size from the actual write length.
    // Give each write a revision independent of its contents and LWW timestamp.
    // The UpdateOp retains this UUID across storage retries.
    writeOps.push_back(txnClient_->createWriteUpdate(chainId,
                                                     ops[i].chunkId,
                                                     /*offset=*/0,
                                                     /*length=*/size,
                                                     /*chunkSize=*/maxChunkSize,
                                                     /*data=*/const_cast<uint8_t *>(ops[i].data.data()),
                                                     /*buffer=*/nullptr,
                                                     flags,
                                                     /*expectedTag=*/ops[i].expectedTag,
                                                     /*desiredTag=*/Uuid::random().asString()));
    ioToOp.push_back(i);
  }

  // Each key is an independent update/retry unit. The WriteIO batch path stops
  // a node's remaining sends on the first conflict, spending their deadline in
  // storage backoff before LWW can even inspect them.
  std::vector<MultiUpdateIO> multiUpdates;
  multiUpdates.reserve(writeOps.size());
  for (auto &op : writeOps) {
    multiUpdates.push_back(txnClient_->createMultiUpdateIO(std::span<UpdateOp>(&op, 1)));
  }
  co_await txnClient_->batchMultiUpdate(multiUpdates, userInfo, *options);
  if (testAfterStorageWrite_) [[unlikely]]
    testAfterStorageWrite_(writeOps);

  // Populate per-op results.
  // result.etag is always set by the engine:
  //   - on success: the supplied UUID
  //   - on kChunkAlreadyExists / kChunkETagMismatch: the existing chunk's current etag
  //   - on kChunkNotFound (shouldn't happen for write): empty
  for (size_t j = 0; j < writeOps.size(); j++) {
    auto &op = ops[ioToOp[j]];
    auto &write = writeOps[j];
    op.resultEtag = std::move(write.result.etag);
    op.result = write.status();
    // A storage retry can re-execute a write whose response was lost; it then conflicts with the
    // write's own revision. Only the reported current revision counts: once another writer has
    // replaced it, the conflict stands.
    if (isWriteConflict(op.result) && op.resultEtag == write.desiredTag) {
      keystore_replayed_commit.addSample(1, recordTag(op.chunkId));
      op.result = Status::OK;
    }
  }

  co_return Void{};
}

CoTryTask<std::vector<KeyStore::ReadResult>> KeyStore::batchRead(Uuid table,
                                                                 std::span<const ChunkId> chunkIds,
                                                                 const flat::UserInfo &userInfo,
                                                                 Deadline deadline) {
  std::vector<ReadResult> results(chunkIds.size());
  if (chunkIds.empty()) {
    co_return results;
  }
  auto options = makeRetryOptionsForDispatch<ReadOptions>(deadline, storageConfig_.retry(), "SSD batch read dispatch");
  CO_RETURN_ON_ERROR(options);
  std::vector<ReadIO> readIOs;
  readIOs.reserve(chunkIds.size());

  for (size_t i = 0; i < chunkIds.size(); i++) {
    auto chainId = chains_[chainMapper_->mapToIndex(table, chunkIds[i], chains_.size())];

    // data=nullptr, buffer=nullptr → inline read. Response data stays in
    // result.allocatedBuf (no memcpy into a pre-allocated buffer). We move
    // allocatedBuf.data out below for zero-copy.
    readIOs.push_back(txnClient_->createReadIO(chainId,
                                               chunkIds[i],
                                               /*offset=*/0,
                                               /*length=*/tableConfig_.key_max_meta_chunk_size(),
                                               /*data=*/nullptr,
                                               /*buffer=*/nullptr));
  }

  // Dispatch all reads in one batch via StorageClientImpl::batchRead.
  std::vector<ReadIO *> failedIOs;
  if (testBeforeBatchRead_) [[unlikely]]
    testBeforeBatchRead_(chunkIds);
  co_await txnClient_->batchRead(std::span<ReadIO>(readIOs), userInfo, *options, &failedIOs);

  // Populate results from IO outcomes — zero-copy move from allocatedBuf.
  for (size_t i = 0; i < readIOs.size(); i++) {
    if (testBatchReadError_) [[unlikely]] {
      results[i].status = *testBatchReadError_;
      continue;
    }
    results[i].etag = std::move(readIOs[i].result.etag);
    results[i].timestamp = readIOs[i].result.timestamp;
    if (readIOs[i].result.lengthInfo) {
      results[i].found = true;
      results[i].data = std::move(readIOs[i].result.allocatedBuf.data);
    } else {
      results[i].status = std::move(readIOs[i].result.lengthInfo.error());
    }
  }

  co_return results;
}

CoTryTask<void> KeyStore::batchRemove(Uuid table,
                                      std::span<RemoveOp> ops,
                                      const flat::UserInfo &userInfo,
                                      Deadline deadline) {
  if (ops.empty()) {
    co_return Void{};
  }
  auto options =
      makeRetryOptionsForDispatch<WriteOptions>(deadline, storageConfig_.retry(), "SSD batch remove dispatch");
  CO_RETURN_ON_ERROR(options);

  // The range-remove API cannot carry FromBlobClient. Keep each exact remove as
  // an independent retry unit; batchMultiUpdate may merge them when configured.
  std::vector<UpdateOp> removeOps;
  // MultiUpdateIO spans below borrow elements from this vector.
  removeOps.reserve(ops.size());
  for (auto &op : ops) {
    auto chainId = chains_[chainMapper_->mapToIndex(table, op.chunkId, chains_.size())];
    removeOps.push_back(
        txnClient_->createRemoveUpdate(chainId, op.chunkId, storage::UpdateFlags::FromBlobClient, op.expectedTag));
  }

  std::vector<MultiUpdateIO> multiUpdates;
  multiUpdates.reserve(removeOps.size());
  for (auto &removeOp : removeOps) {
    multiUpdates.push_back(txnClient_->createMultiUpdateIO(std::span<UpdateOp>(&removeOp, 1)));
  }

  co_await txnClient_->batchMultiUpdate(std::span<MultiUpdateIO>(multiUpdates), userInfo, *options);

  // ChunkEngine returns NONE checksum only when the removed chunk was absent.
  for (size_t i = 0; i < ops.size(); i++) {
    if (removeOps[i].success()) {
      ops[i].result = Status::OK;
      ops[i].numRemoved = removeOps[i].result.checksum.type != ChecksumType::NONE ? 1 : 0;
    } else {
      ops[i].result = removeOps[i].status();
      ops[i].numRemoved = 0;
    }
  }

  co_return Void{};
}

CoTryTask<void> KeyStore::listChunks(std::span<ListOp> ops, const flat::UserInfo &userInfo, Deadline deadline) {
  if (ops.empty()) {
    co_return Void{};
  }
  if (testListChunksError_) [[unlikely]] {
    for (auto &op : ops) {
      op.status = *testListChunksError_;
    }
    co_return Void{};
  }
  auto options = makeRetryOptionsForDispatch<ReadOptions>(deadline, storageConfig_.retry(), "SSD list chunks dispatch");
  CO_RETURN_ON_ERROR(options);

  using ListChunksOp = hf3fs::storage::client::ListChunksOp;
  std::vector<ListChunksOp> listOps;
  listOps.reserve(ops.size());

  for (auto &op : ops) {
    listOps.push_back(txnClient_->createListChunksOp(op.chainId, op.chunkIdBegin, op.chunkIdEnd, op.maxResults));
  }

  co_await txnClient_->listChunks(std::span<ListChunksOp>(listOps), userInfo, *options);

  // Populate per-op results.
  for (size_t i = 0; i < ops.size(); i++) {
    ops[i].moreChunksInRange = listOps[i].result.moreChunksInRange;
    if (listOps[i].result.statusCode) {
      ops[i].status = Status::OK;
      ops[i].results = std::move(listOps[i].result.chunkMetaVec);
    } else {
      ops[i].status = std::move(listOps[i].result.statusCode.error());
    }
  }
  if (testAfterListChunks_) [[unlikely]]
    testAfterListChunks_(ops);
  for (auto &op : ops) {
    if (!op.status.isOK()) continue;
    auto valid = validateScanPage(op.results, op.moreChunksInRange, op.chunkIdBegin, op.chunkIdEnd);
    if (!valid) op.status = std::move(valid.error());
  }

  co_return Void{};
}

}  // namespace hf3fs::blob_kv
