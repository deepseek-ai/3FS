#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "client/blob_kv/BlobKVConfig.h"
#include "client/blob_kv/BlobKVTypes.h"
#include "client/blob_kv/ChainMapper.h"
#include "client/blob_kv/Deadline.h"
#include "client/mgmtd/ICommonMgmtdClient.h"
#include "client/storage/StorageClient.h"
#include "client/storage/StorageClientTxn.h"
#include "common/app/ClientId.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "common/utils/UtcTime.h"
#include "fbs/core/user/User.h"
#include "fbs/storage/Common.h"

namespace hf3fs::blob_kv {

namespace txn = hf3fs::storage::client::txn;
using hf3fs::storage::ChainId;
using hf3fs::storage::ETag;
using hf3fs::storage::client::StorageClient;

// ============================================================================
// KeyStore — key-level storage operations (SSD cluster).
//
// Handles per-key metadata (MetaChunk) and pending records (GcChunk).
// Physically stored on SSD for low-latency random access.
// Uses StorageClientTxn for transactional metadata writes (small KV ops).
// Resolves chain routing via (chain_table_id, SpookyHash).
//
// Concurrency: all coroutine methods execute on the caller's Executor
// (typically the folly::Executor passed to Client::start). The underlying
// StorageClientTxn manages its own I/O queue and retries.
// ============================================================================

class KeyStore {
 public:
  KeyStore(const ClientId &clientId,
           const TableConfig &tableConfig,
           const StorageClient::Config &storageConfig,
           hf3fs::client::ICommonMgmtdClient &mgmtdClient);

  Result<Void> start(folly::Executor::KeepAlive<> executor);
  void stop();

  // ─── Batch operations ───

  struct WriteOp {
    // ─── Input ───
    ChunkId chunkId;
    std::span<const uint8_t> data;  // serialized record
    // Write condition, checked atomically with the write:
    //   neither set  → unconditional write (upsert)
    //   failIfExists → create only if the chunk does not exist; otherwise kChunkAlreadyExists
    //   expectedTag  → replace only if the current etag equals it (CAS); otherwise kChunkETagMismatch
    ETag expectedTag{};
    bool failIfExists = false;

    // ─── Output (set by batchWrite) ───
    // OK: the write committed, in this call or in an earlier execution whose response was lost
    // (a storage retry then conflicts with this write's own revision, which KeyStore recognizes).
    // kChunkAlreadyExists / kChunkETagMismatch: the condition failed; resultEtag is the current etag,
    // like std::atomic::compare_exchange writing back the current value. This does not prove the write never
    // committed: a re-executed commit that another writer already replaced fails its condition too.
    // Other errors: the write may or may not have committed.
    Status result = Status::OK;
    ETag resultEtag{};  // on success the etag this write installed; on a condition failure the current etag
  };

  // A conditional write lost to concurrent creation, replacement or removal.
  static bool isWriteConflict(const Status &status) {
    return status.code() == StorageClientCode::kChunkAlreadyExists ||
           status.code() == StorageClientCode::kChunkETagMismatch ||
           status.code() == StorageClientCode::kUpdateChunkNotFound;
  }

  /// Batch write with per-op CAS control.
  ///
  /// Each WriteOp independently specifies its concurrency semantics via expectedTag/failIfExists.
  /// table is the user table UUID or the Catalog's fixed UUID.
  /// On completion, check op.result for success/failure, and op.resultEtag for the chunk's etag.
  /// A top-level error means the batch was not dispatched; dispatched results are per-op.
  CoTryTask<void> batchWrite(Uuid table, std::span<WriteOp> ops, const flat::UserInfo &userInfo, Deadline deadline);

  struct ReadResult {
    std::vector<uint8_t> data;
    bool found = false;
    Status status = Status::OK;  // underlying IO error when !found
    ETag etag;                   // chunk's current etag (for CAS write after read)
    UtcTime timestamp;           // chunk's storage-layer write timestamp
  };
  /// The deadline gates SSD dispatch and caps this call's retry policy.
  /// A top-level error means the batch was not dispatched; dispatched results are per-item.
  CoTryTask<std::vector<ReadResult>> batchRead(Uuid table,
                                               std::span<const ChunkId> chunkIds,
                                               const flat::UserInfo &userInfo,
                                               Deadline deadline);

  struct RemoveOp {
    ChunkId chunkId;
    ETag expectedTag{};       // empty = unconditional; non-empty = remove only this exact version
    Status result;            // set after batchRemove completes
    uint32_t numRemoved = 0;  // number of chunks actually removed (0 = not found, 1 = deleted)
  };
  /// Returns per-op results. Check each op.result for success/failure.
  /// The deadline gates SSD dispatch and caps this call's retry policy.
  /// Implemented via StorageClientTxn::batchMultiUpdate, so concurrency is controlled by `traffic_control.write`.
  /// A top-level error means the batch was not dispatched.
  CoTryTask<void> batchRemove(Uuid table, std::span<RemoveOp> ops, const flat::UserInfo &userInfo, Deadline deadline);

  struct ListOp {
    // ─── Input ───
    flat::ChainId chainId;
    ChunkId chunkIdBegin;  // inclusive
    ChunkId chunkIdEnd;    // exclusive
    uint32_t maxResults = 1000;

    // ─── Output ───
    std::vector<hf3fs::storage::ChunkMeta> results{};
    bool moreChunksInRange = false;
    Status status = Status::OK;
  };
  /// Scan SSD chunks in [begin, end) on a single chain.
  /// A top-level error means the batch was not dispatched; dispatched results are per-op.
  CoTryTask<void> listChunks(std::span<ListOp> ops, const flat::UserInfo &userInfo, Deadline deadline);

  /// TEST ONLY: make subsequent listChunks calls fail before issuing IO.
  /// Not thread-safe; clear after the operation under test.
  void TEST_setListChunksError(std::optional<Status> error) { testListChunksError_ = std::move(error); }

  /// TEST ONLY: replace successful batchRead results with this per-item error.
  /// Not thread-safe; clear after the operation under test.
  void TEST_setBatchReadError(std::optional<Status> error) { testBatchReadError_ = std::move(error); }

  /// TEST ONLY: observe logical reads before dispatch. Set/reset while idle.
  void TEST_setBeforeBatchRead(std::function<void(std::span<const ChunkId>)> hook) {
    testBeforeBatchRead_ = std::move(hook);
  }

  /// TEST ONLY: inspect or replace list results after IO. Set/reset while idle.
  void TEST_setAfterListChunks(std::function<void(std::span<ListOp>)> hook) { testAfterListChunks_ = std::move(hook); }

  /// TEST ONLY: inspect or replace raw storage write results before batchWrite interprets them,
  /// e.g. to report a committed write as the conflict a re-executing storage retry returns.
  /// Set/reset while idle.
  void TEST_setAfterStorageWrite(std::function<void(std::span<hf3fs::storage::client::UpdateOp>)> hook) {
    testAfterStorageWrite_ = std::move(hook);
  }

  /// Expose cached chain list for callers to iterate.
  const std::vector<flat::ChainId> &chains() const { return chains_; }
  const TableConfig &tableConfig() const { return tableConfig_; }

 private:
  using ReadOptions = hf3fs::storage::client::ReadOptions;
  using WriteOptions = hf3fs::storage::client::WriteOptions;

  const TableConfig &tableConfig_;
  const StorageClient::Config &storageConfig_;
  std::unique_ptr<txn::StorageClientTxn> txnClient_;

  // Resolved once at start() — hot path skips routing lookup entirely.
  std::shared_ptr<ChainMapper> chainMapper_;
  std::vector<flat::ChainId> chains_;  // cached from getChainTable(id, ver)
  std::optional<Status> testListChunksError_;
  std::optional<Status> testBatchReadError_;
  std::function<void(std::span<const ChunkId>)> testBeforeBatchRead_;
  std::function<void(std::span<ListOp>)> testAfterListChunks_;
  std::function<void(std::span<hf3fs::storage::client::UpdateOp>)> testAfterStorageWrite_;
};

}  // namespace hf3fs::blob_kv
