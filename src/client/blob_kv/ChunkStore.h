#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "client/blob_kv/BlobKVConfig.h"
#include "client/blob_kv/BlobKVTypes.h"
#include "client/blob_kv/ChainMapper.h"
#include "client/blob_kv/ChunkPlacement.h"
#include "client/blob_kv/Deadline.h"
#include "client/blob_kv/DispatchResult.h"
#include "client/mgmtd/ICommonMgmtdClient.h"
#include "client/storage/StorageClient.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/app/ClientId.h"
#include "common/net/ib/RDMABuf.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "fbs/core/user/User.h"

namespace hf3fs::blob_kv {

struct WriteGroupPlan;

using hf3fs::storage::ChainId;
using hf3fs::storage::client::IOBuffer;
using hf3fs::storage::client::StorageClient;
using hf3fs::storage::client::blob::StorageClientBlobImpl;

// ============================================================================
// ChunkStore — chunk-level storage operations (HDD cluster).
//
// Handles immutable packed data chunks (whole-Blob write, partial read).
// Physically stored on HDD for high-capacity bulk storage.
// Uses StorageClientBlobImpl for blob-level I/O (handles CR/EC internally).
// BlobIds carry their table identity. Write IDs are constructed here from the
// batch table + UUID; read IDs are validated against the declared table before
// dispatch. Resolves chain routing via the full blobId.
//
// Concurrency: all coroutine methods execute on the caller's Executor
// (typically the folly::Executor passed to Client::start). The underlying
// StorageClientBlobImpl manages its own I/O threads.
// ============================================================================

class ChunkStore {
 public:
  using Route = ChunkStoreRoute;

  ChunkStore(const ClientId &clientId,
             Route route,
             const PlacementConfig &placementConfig,
             const StorageClient::Config &storageConfig,
             hf3fs::client::ICommonMgmtdClient &mgmtdClient);

  Result<Void> start(folly::Executor::KeepAlive<> executor);
  void stop();

  /// Assigns headroom-weighted chunk UUIDs for `tableId`.
  void allocateChunkUuids(const Uuid &tableId, std::span<Uuid> chunkUuids);

  /// Assigns final chunk UUIDs across `writeGroups` in a single batch (PlacementConfig / ChunkPlacement.h).
  /// Writers call this before writing Pending records and keep those UUIDs on retries.
  void assignChunkUuids(const Uuid &tableId, std::span<WriteGroupPlan> writeGroups);

  const Route &route() const noexcept { return route_; }

  /// Maps `(tableId, chunkUuid)` onto `chains` using this store's `subtype` and `ChainMapper` (stack-encoded, zero
  /// heap allocation). Single source of truth shared by write, read, delete, and orphan routing.
  flat::ChainId chainFor(const Uuid &tableId, const Uuid &chunkUuid, std::span<const flat::ChainId> chains) const {
    const auto bytes = encodeChunkStoreBlobIdBytes(route_.subtype, tableId, chunkUuid);
    return chains[chainMapper_->mapBytesToIndex(tableId, std::string_view(bytes.data(), bytes.size()), chains.size())];
  }

  ChunkId makeBlobId(const Uuid &tableId, const Uuid &chunkUuid) const {
    return makeChunkStoreBlobId(route_.subtype, tableId, chunkUuid);
  }
  Result<ParsedChunkStoreBlobId> parseBlobId(const ChunkId &blobId) const {
    return parseChunkStoreBlobId(route_.subtype, blobId);
  }
  std::pair<ChunkId, ChunkId> blobIdRange(const Uuid &tableId) const {
    return chunkStoreBlobIdRange(route_.subtype, tableId);
  }

  // ─── Batch operations ───

  struct WriteOp {
    Uuid chunkUuid;      // ChunkStore combines this with the batch table
    net::RDMABuf buf;    // RDMA buffer (or subrange) containing payload data
    uint32_t dataLen;    // actual data length within buf
    uint32_t chunkSize;  // planned sealed Blob length, including padding and Footer
    Status result;       // set after batchWrite completes
  };
  /// Write packed chunks. ChunkStore constructs every blobId from `table` and
  /// WriteOp.chunkUuid, making a cross-table write unrepresentable.
  /// The deadline gates HDD dispatch and caps this Blob Client call's retry policy.
  /// A top-level error means the batch was not dispatched.
  CoTryTask<void> batchWrite(Uuid table, std::span<WriteOp> ops, const flat::UserInfo &userInfo, Deadline deadline);

  struct ReadOpBuf {
    ChunkId chunkId;
    uint32_t offset;  // offset within the chunk
    uint32_t length;
    uint8_t *data;          // points into RDMA buffer sub-region
    size_t ioBufIndex;      // which IOBuffer in the ioBuffers span
    flat::ChainId chainId;  // target chain (caller must resolve before calling)
    Status result;
    uint32_t blobLength = 0;  // Full committed Blob length, including on successful zero-length reads.
    uint32_t crc32c = 0;      // Finalized CRC32C of the read bytes when result is OK.
  };

  /// Read partial chunk data using pre-registered RDMA buffers (zero-copy receive).
  /// Every op blobId must belong to `table`; a mismatch is a fatal internal bug.
  /// Each non-empty op's `data` must point within `ioBuffers[op.ioBufIndex]`; zero-length probe reads may pass
  /// `length == 0` and `data == nullptr` without referencing `ioBuffers`.
  /// ChunkStore does not allocate or retain buffers; both spans must remain alive
  /// until the coroutine completes.
  ///
  /// Caller must set ReadOpBuf.chainId before calling (chain resolution is caller's responsibility).
  /// resolved() means every op has a terminal result in ReadOpBuf.result.
  /// notDispatched(error) means no op was submitted and describes why.
  /// Outcome-unknown execution is deliberately not representable by this API.
  CoTask<DispatchResult> batchReadBuf(Uuid table,
                                      std::span<ReadOpBuf> ops,
                                      std::span<IOBuffer> ioBuffers,
                                      const flat::UserInfo &userInfo,
                                      Deadline deadline);

  /// Count every logical blob in one table on one chain. Used by cleanup
  /// dry-run; pagination and the exact table range stay internal.
  CoTryTask<uint64_t> countTableBlobs(Uuid table,
                                      flat::ChainId chainId,
                                      uint32_t pageSize,
                                      const flat::UserInfo &userInfo,
                                      Deadline deadline);

  // Descending, end-exclusive page within this table's exact blob-id range.
  // An empty end starts from the table's upper bound.
  CoTryTask<storage::ListChunksResult> listTableBlobs(Uuid table,
                                                      flat::ChainId chainId,
                                                      const std::optional<ChunkId> &end,
                                                      uint32_t pageSize,
                                                      const flat::UserInfo &userInfo,
                                                      Deadline deadline);

  struct RemoveResult {
    uint32_t numRemoved = 0;
    bool more = false;
  };

  struct RemoveOp {
    ChunkId chunkId;
    flat::ChainId chainId;
    Status result = Status::OK;
    uint32_t numRemoved = 0;
  };

  /// Remove only these logical Blobs, preserving the storage CR/EC lifecycle.
  /// Caller must establish no current/future references and reader safety.
  /// Top-level errors mean not dispatched; inspect each op after dispatch.
  CoTryTask<void> batchRemove(Uuid table, std::span<RemoveOp> ops, const flat::UserInfo &userInfo, Deadline deadline);

  /// Remove one page from a table's complete blob-id range on one chain.
  /// Repeated calls with the same table/chain drain the range while `more`.
  CoTryTask<RemoveResult> removeTableBlobs(Uuid table,
                                           flat::ChainId chainId,
                                           uint32_t maxResults,
                                           const flat::UserInfo &userInfo,
                                           Deadline deadline);

  const std::shared_ptr<ChainMapper> &chainMapper() const { return chainMapper_; }
  const std::vector<flat::ChainId> &chains() const { return chains_; }
  hf3fs::client::ICommonMgmtdClient &mgmtdClient() const { return mgmtdClient_; }

  // Never resolves version 0 to "latest". Returns a nonempty table borrowed from routing, or nullptr.
  static const flat::ChainTable *findHistoricalChainTable(const flat::RoutingInfo *routing,
                                                          flat::ChainTableId tableId,
                                                          flat::ChainTableVersion version);
  // Every chain of every version of the table's HDD chain table, sorted, each once: where the table's Blobs can be,
  // since a Blob stays on the chain of the version it was written with and mgmtd never removes a version. Versions
  // share chains, and listing a chain returns the table's Blobs of every version on it, so each chain appears once.
  // HDD inventory scans these, in this order.
  static Result<std::vector<flat::ChainId>> allVersionChains(const flat::RoutingInfo *routing,
                                                             flat::ChainTableId tableId);
  // The same from the current routing. A version added later brings new chains.
  Result<std::vector<flat::ChainId>> allVersionChains(flat::ChainTableId tableId) const;

  // Test-only page boundary hook. Set/reset only when no countTableBlobs call is running.
  void TEST_setAfterCountPage(std::function<void()> hook) { testAfterCountPage_ = std::move(hook); }

  // Test-only logical read observer. Set/reset only while no reads are running.
  void TEST_setBeforeBatchRead(std::function<void(std::span<const ReadOpBuf>)> hook) {
    testBeforeBatchRead_ = std::move(hook);
  }
  // Test-only completion hook, including per-op failure injection. Set/reset while idle.
  void TEST_setAfterBatchRemove(std::function<void(std::span<RemoveOp>)> hook) {
    testAfterBatchRemove_ = std::move(hook);
  }
  // Test-only access to the placement component for deterministic refresh tests.
  ChunkPlacer *TEST_chunkPlacer() { return chunkPlacer_.get(); }

 private:
  using ReadOptions = hf3fs::storage::client::ReadOptions;
  using WriteOptions = hf3fs::storage::client::WriteOptions;

  const Route route_;
  const PlacementConfig &placementConfig_;
  const StorageClient::Config &storageConfig_;
  hf3fs::client::ICommonMgmtdClient &mgmtdClient_;
  std::unique_ptr<StorageClientBlobImpl> blobClient_;

  // Resolved once at start() — hot path skips routing lookup entirely.
  std::shared_ptr<ChainMapper> chainMapper_;
  std::vector<flat::ChainId> chains_;  // cached from getChainTable(id, ver)
  std::unique_ptr<ChunkPlacer> chunkPlacer_;
  std::function<void()> testAfterCountPage_;
  std::function<void(std::span<const ReadOpBuf>)> testBeforeBatchRead_;
  std::function<void(std::span<RemoveOp>)> testAfterBatchRemove_;
};

}  // namespace hf3fs::blob_kv
