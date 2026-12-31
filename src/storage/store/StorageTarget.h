#pragma once

#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string_view>

#include "chunk_engine/src/cxx.rs.h"
#include "common/monitor/Recorder.h"
#include "common/utils/CoLockManager.h"
#include "common/utils/Path.h"
#include "fbs/storage/Common.h"
#include "storage/aio/BatchReadJob.h"
#include "storage/store/ChunkEngine.h"
#include "storage/store/PhysicalConfig.h"
#include "storage/update/UpdateJob.h"

namespace hf3fs::storage {

class StorageTarget : public enable_shared_from_this<StorageTarget> {
 public:
  using Config = ChunkEngine::Config;

 protected:
  StorageTarget(const Config &config, uint32_t diskIndex, chunk_engine::Engine &engine, std::string_view diskModel);

 public:
  // create storage target.
  Result<Void> create(const PhysicalConfig &config);

  // load storage target.
  Result<Void> load(const Path &path);

  // get target id. [guaranteed loaded]
  TargetId targetId() const { return TargetId{targetConfig_.target_id}; }

  // get chain id. [guaranteed loaded]
  ChainId chainId() const { return ChainId{targetConfig_.chain_id}; }

  // get prefix for chunk engine. [guaranteed loaded]
  // for older versions of the target, use the chain ID as the prefix; for newer versions of the target, the assigned
  // engine ID will be used as the prefix.
  PrefixId prefixId() const { return PrefixId{targetConfig_.prefix()}; }

  // set chain id.
  Result<Void> setChainId(ChainId chainId, bool force = false);

  // set max disk space usage ratio.
  Result<Void> setMaxDiskSpaceUsageRatio(double ratio);

  // get disk index.
  uint32_t diskIndex() const { return diskIndex_; }

  // get target path. [guaranteed loaded]
  Path path() const { return targetConfig_.path; }

  // get max disk space usage ratio for current target.
  double maxDiskSpaceUsageRatio() const { return targetConfig_.max_disk_space_usage_ratio; }

  // A page starts at pageBegin (inclusive) in this target's metadata key order.
  // Administrative scans always supply a count. Internal full sync and dumps omit it.
  Result<Void> getAllMetadata(ChunkMetaVector &metadataVec,
                              const ChunkId *pageBegin = nullptr,
                              std::optional<uint32_t> maxCount = std::nullopt);
  Result<std::optional<ChunkId>> nextMetadataChunkId(const ChunkId &lastId);

  // Fresh per-call metadata view; writing entries may increase the page size beyond maxCommitted.
  Result<SyncChunkPage> querySyncChunkPage(const SyncChunkBoundary &begin,
                                           const SyncChunkBoundary &upperBound,
                                           uint32_t maxCommitted);

  // lock chunk.
  auto lockChunk(folly::coro::Baton &baton, const ChunkId &chunk, const std::string &tag) {
    return chunkLocks_.lock(baton, chunk.data(), tag);
  }

  // try lock chunk shared.
  auto tryLockChunkShared(folly::coro::Baton &baton, const ChunkId &chunk, const std::string &tag) {
    return chunkLocks_.tryLockShared(baton, chunk.data(), tag);
  }

  // lock a batch of chunks.
  CoTask<std::pair<std::unique_ptr<folly::coro::Baton[]>, std::vector<CoLockManager<>::Guard>>> lockChunks(
      const std::set<ChunkId> &chunkIds,
      const std::string &tag) {
    auto batons = std::make_unique<folly::coro::Baton[]>(chunkIds.size());
    std::vector<CoLockManager<>::Guard> lockGuards;
    lockGuards.reserve(chunkIds.size());
    auto i = 0ul;
    for (auto &chunkId : chunkIds) {
      auto lockGuard = chunkLocks_.lock(batons[i], chunkId.data(), tag);
      if (!lockGuard.locked()) {
        XLOGF(DBG1, "write wait lock on chunk {}, current owner: {}, req: {}", chunkId, lockGuard.currentTag(), tag);
        co_await lockGuard.lock();
      }
      lockGuards.push_back(std::move(lockGuard));
      ++i;
    }
    co_return std::make_pair(std::move(batons), std::move(lockGuards));
  }

  // Lock a sorted batch with true for shared reads and false for exclusive updates.
  CoTask<std::pair<std::unique_ptr<folly::coro::Baton[]>, std::vector<CoLockManager<>::Guard>>> lockChunks(
      const std::map<ChunkId, bool> &chunkModes,
      const std::string &tag) {
    auto batons = std::make_unique<folly::coro::Baton[]>(chunkModes.size());
    std::vector<CoLockManager<>::Guard> lockGuards;
    lockGuards.reserve(chunkModes.size());
    auto i = 0ul;
    for (const auto &[chunkId, shared] : chunkModes) {
      auto lockGuard = shared ? chunkLocks_.lockShared(batons[i], chunkId.data(), tag)
                              : chunkLocks_.lock(batons[i], chunkId.data(), tag);
      if (!lockGuard.locked()) {
        XLOGF(DBG1,
              "{} wait lock on chunk {}, current owner: {}, req: {}",
              shared ? "read" : "write",
              chunkId,
              lockGuard.currentTag(),
              tag);
        co_await lockGuard.lock();
      }
      lockGuards.push_back(std::move(lockGuard));
      ++i;
    }
    co_return std::make_pair(std::move(batons), std::move(lockGuards));
  }

  // try lock channel.
  auto tryLockChannel(folly::coro::Baton &baton, const std::string &key) { return channelLocks_.tryLock(baton, key); }

  // prepare aio batch read. These jobs must belong to the same chain.
  void aioPrepareBatchRead(std::span<AioReadJob *> jobs,
                           bool readUncommitted = false,
                           bool updateAccessTsPrimary = false,
                           bool updateAccessTsSecondary = false);

  // update chunk (write/remove/truncate).
  void updateChunk(UpdateJob &job);

  void discardChunks(UpdateJob &job);

  // Process a batch of persist and commit jobs from the same disk.
  void commitChunks(std::span<UpdateJob *> jobs);

  // Query one encoding region. The chunk engine returns IDs beginning with >= 0x80 in ascending byte order;
  // lower IDs retain the legacy complemented-byte scan order.
  Result<std::vector<std::pair<ChunkId, ChunkMetadata>>> queryChunks(const ChunkIdRange &chunkIdRange);

  // Batch query with the same per-range ordering and encoding restrictions as queryChunks.
  // With any positive maxNumChunkIdsToProcess, end == begin.rangeEndForCurrentChunk() selects an exact point.
  Result<std::vector<std::vector<std::pair<ChunkId, ChunkMetadata>>>> batchQueryChunks(
      const std::vector<ChunkIdRange> &chunkIdRanges);

  Result<std::vector<ChunkMeta>> queryChunksByTimestamp(const TimestampRange &range, uint32_t maxCount);

  // query chunk.
  Result<ChunkMetadata> queryChunk(const ChunkId &chunkId);

  uint64_t usedSize() const { return ChunkEngine::chainUsedSize(engine_, prefixId()); }

  Result<std::vector<ChunkId>> uncommitted() const { return ChunkEngine::queryUncommittedChunks(engine_, prefixId()); }

  // Pending writes left by updates that failed after being prepared, see ChunkEngine.
  std::optional<MessageTag> pendingRequest(const ChunkId &chunkId) const {
    return ChunkEngine::pendingRequest(engine_, chunkId, prefixId());
  }
  std::set<ChunkId> pendingBatch(const ChunkId &chunkId) const {
    return ChunkEngine::pendingBatch(engine_, chunkId, prefixId());
  }
  Result<Void> reopenPending(const ChunkId &chunkId, ChunkHolder &holder) const {
    return ChunkEngine::reopenPending(engine_, chunkId, prefixId(), holder);
  }

  // Commit pending writes when recovering the last serving replica.
  Result<Void> resetUncommitted(ChainVer chainVer);

  // record real read.
  void recordRealRead(uint32_t bytes, Duration latency) const;

  // disk monitor tag.
  auto &tag() const { return diskTag_; }

  // Disk write metrics, including the disk model prefix.
  auto &writeTag() const { return writeTag_; }

  // target tag.
  auto &targetTag() const { return targetTag_; }

  // target tag.
  auto &syncingTargetTag() const { return syncingTargetTag_; }

  // check alive or not.
  std::weak_ptr<bool> aliveWeakPtr() const { return alive_; }

  // global serial number.
  auto generationId() const { return generationId_; }

 private:
  void initTargetTags();

  const Config &config_;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>();
  uint32_t diskIndex_;
  uint32_t generationId_;
  chunk_engine::Engine &engine_;
  monitor::TagSet diskTag_;
  monitor::TagSet writeTag_;
  monitor::TagSet targetTag_;
  monitor::TagSet syncingTargetTag_;
  PhysicalConfig targetConfig_;
  std::mutex configMutex_;
  CoLockManager<> chunkLocks_;
  CoLockManager<> channelLocks_;
};

}  // namespace hf3fs::storage
