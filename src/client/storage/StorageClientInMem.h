#pragma once

#include <folly/Synchronized.h>
#include <folly/Utility.h>
#include <folly/experimental/coro/Mutex.h>
#include <gtest/gtest_prod.h>
#include <map>
#include <mutex>
#include <span>
#include <unordered_map>
#include <vector>

#include "StorageClient.h"
#include "StorageMessenger.h"
#include "common/net/Client.h"
#include "common/utils/Address.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "fbs/storage/Common.h"

namespace hf3fs::storage::client {

class StorageClientInMem : public StorageClient {
 public:
  StorageClientInMem(ClientId clientId, const Config &config, hf3fs::client::ICommonMgmtdClient &mgmtdClient);

  ~StorageClientInMem() override = default;

  hf3fs::client::ICommonMgmtdClient &getMgmtdClient() override { return mgmtdClient_; }

  CoTryTask<void> batchRead(std::span<ReadIO> readIOs,
                            const flat::UserInfo &userInfo,
                            const ReadOptions &options = ReadOptions(),
                            std::vector<ReadIO *> *failedIOs = nullptr) override;

  CoTryTask<void> batchWrite(std::span<WriteIO> writeIOs,
                             const flat::UserInfo &userInfo,
                             const WriteOptions &options = WriteOptions(),
                             std::vector<WriteIO *> *failedIOs = nullptr) override;

  CoTryTask<void> read(ReadIO &readIO,
                       const flat::UserInfo &userInfo,
                       const ReadOptions &options = ReadOptions()) override;

  CoTryTask<void> write(WriteIO &writeIO,
                        const flat::UserInfo &userInfo,
                        const WriteOptions &options = WriteOptions()) override;

  CoTryTask<void> queryLastChunk(std::span<QueryLastChunkOp> ops,
                                 const flat::UserInfo &userInfo,
                                 const ReadOptions &options = ReadOptions(),
                                 std::vector<QueryLastChunkOp *> *failedOps = nullptr) override;

  CoTryTask<void> removeChunks(std::span<RemoveChunksOp> ops,
                               const flat::UserInfo &userInfo,
                               const WriteOptions &options = WriteOptions(),
                               std::vector<RemoveChunksOp *> *failedOps = nullptr) override;

  CoTryTask<void> truncateChunks(std::span<TruncateChunkOp> ops,
                                 const flat::UserInfo &userInfo,
                                 const WriteOptions &options = WriteOptions(),
                                 std::vector<TruncateChunkOp *> *failedOps = nullptr) override;

  CoTryTask<void> listChunks(std::span<ListChunksOp> ops,
                             const flat::UserInfo &userInfo,
                             const ReadOptions &options = ReadOptions(),
                             std::vector<ListChunksOp *> *failedOps = nullptr) override;

  CoTryTask<MergeQueryChunksRsp> mergeQueryChunks(std::span<const ChainId> chainIds,
                                                  const ChunkIdRange &range,
                                                  const flat::UserInfo &userInfo,
                                                  const ReadOptions &options = ReadOptions()) override;

  CoTryTask<void> batchCopy(std::span<CopyIO> copyIOs,
                            const flat::UserInfo &userInfo,
                            const WriteOptions &options = WriteOptions(),
                            std::vector<CopyIO *> *failedIOs = nullptr) override;

  CoTryTask<SpaceInfoRsp> querySpaceInfo(NodeId) override;

  CoTryTask<CreateTargetRsp> createTarget(NodeId nodeId, const CreateTargetReq &req) override;

  CoTryTask<OfflineTargetRsp> offlineTarget(NodeId nodeId, const OfflineTargetReq &req) override;

  CoTryTask<RemoveTargetRsp> removeTarget(NodeId nodeId, const RemoveTargetReq &req) override;

  CoTryTask<QueryTargetsRsp> queryTargets(NodeId nodeId, const QueryTargetsReq &req) override;

  CoTryTask<EnableTargetRsp> enableTarget(NodeId nodeId, const EnableTargetReq &req) override;

  CoTryTask<std::vector<Result<QueryChunkRsp>>> queryChunk(const QueryChunkReq &req) override;

  CoTryTask<ChunkMetaVector> getAllChunkMetadata(const ChainId &chainId,
                                                 const TargetId &targetId,
                                                 ChunkId begin = {},
                                                 uint32_t batchSize = 0,
                                                 std::optional<ChunkId> *nextBegin = nullptr) override;

  // for meta test
  CoTask<void> injectErrorOnChain(ChainId chainId, Result<Void> error);

  // for meta test
  folly::Synchronized<std::map<NodeId, Result<SpaceInfoRsp>>> spaceInfoRspMap_;

 private:
  struct ChunkData {
    std::vector<uint8_t> content;
    uint32_t capacity;
    uint32_t version;
    uint32_t crc32c;
    // written with UpdateFlags::InlineChunk: content lives in the (simulated) meta KV
    // and is carried back in ChunkMeta::inlineData by listChunks, like the chunk engine
    bool inlineChunk{false};
    // CAS tag of the chunk (engine chunk metadata etag). Only writes that carry a
    // non-empty desiredTag set it (the blob-directory index chunk generation uuid);
    // like the engine it is compared against a non-empty expectedTag on writes and a
    // conditional remove, and returned by read/list/query results. Plain data writes
    // leave it empty (the engine's checksum-derived default etag is not modeled — no
    // blob-directory mock path decodes the etag of a non-index chunk).
    ETag etag;

    ChunkMeta metadata(const ChunkId &id) const;
  };

  struct Chain {
    folly::coro::Mutex mutex;
    std::map<ChunkId, ChunkData> chunks;
    Result<Void> error = Void{};
  };

  CoTask<std::pair<Chain *, std::unique_lock<folly::coro::Mutex>>> getChain(ChainId chainId) {
    auto &chain = (*chains_.lock())[chainId];
    auto guard = co_await chain.mutex.co_scoped_lock();
    co_return std::make_pair(&chain, std::move(guard));
  }

  using ChunkDataProcessor = std::function<CoTryTask<void>(const ChunkId &, const ChunkData &)>;

  CoTryTask<std::vector<std::pair<ChunkId, ChunkData>>> doQuery(const ChainId &chainId, const ChunkIdRange &range);

  CoTryTask<uint32_t> processQueryResults(const ChainId chainId,
                                          const ChunkIdRange &range,
                                          ChunkDataProcessor processor,
                                          bool &moreChunksInRange);

  hf3fs::client::ICommonMgmtdClient &mgmtdClient_;
  folly::Synchronized<std::unordered_map<ChainId, Chain>, std::mutex> chains_;
};

}  // namespace hf3fs::storage::client
