#include "storage/sync/ResyncWorker.h"

#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/Collect.h>

#include "common/monitor/Recorder.h"
#include "common/utils/Duration.h"
#include "common/utils/Result.h"
#include "common/utils/ZSTD.h"
#include "fbs/storage/Common.h"
#include "storage/event/Event.h"
#include "storage/service/Components.h"
#include "storage/update/UpdateJob.h"

namespace hf3fs::storage {
namespace {

monitor::OperationRecorder resyncRecorder{"storage.resync", std::nullopt, /*recordErrorCode=*/true};
monitor::OperationRecorder resyncSyncStartRpcRecorder{"storage.resync.sync_start_rpc",
                                                      std::nullopt,
                                                      /*recordErrorCode=*/true};
monitor::OperationRecorder resyncRdmaPullFinishRecorder{"storage.resync.rdma_pull_finish",
                                                        std::nullopt,
                                                        /*recordErrorCode=*/true};
monitor::OperationRecorder resyncDecompressMetadataRecorder{"storage.resync.decompress_metadata",
                                                            std::nullopt,
                                                            /*recordErrorCode=*/true};
monitor::OperationRecorder resyncDeserializeMetadataRecorder{"storage.resync.deserialize_metadata",
                                                             std::nullopt,
                                                             /*recordErrorCode=*/true};
monitor::CountRecorder resyncRoutingVersionMismatch{"storage.resync.routing_version_mismatch"};
monitor::CountRecorder resyncRemotePages{"storage.resync.remote_pages"};
monitor::CountRecorder resyncLocalPages{"storage.resync.local_pages"};
monitor::OperationRecorder syncingWriteRecorder{"storage.syncing.write_count", std::nullopt, /*recordErrorCode=*/true};
monitor::OperationRecorder syncingRemoveRecorder{"storage.syncing.remove_count",
                                                 std::nullopt,
                                                 /*recordErrorCode=*/true};
monitor::CountRecorder syncingSkipCount{"storage.syncing.skip_count"};
monitor::CountRecorder syncingRemoteMissCount{"storage.syncing.remote_miss_count"};
monitor::CountRecorder syncingRemoteChainVersionLowCount{"storage.syncing.chain_version_low"};
monitor::CountRecorder syncingRemoteChainVersionHighCount{"storage.syncing.chain_version_high"};
monitor::CountRecorder syncingLocalUncommittedCount{"storage.syncing.local_uncommitted"};
monitor::CountRecorder syncingCommitVersionMismatchCount{"storage.syncing.commit_version_mismatch"};
monitor::CountRecorder syncingCurrentChainIsWritingCount{"storage.syncing.current_chain_is_writing"};
monitor::CountRecorder syncingRemoteUncommittedCount{"storage.syncing.remote_uncommitted"};
monitor::CountRecorder syncingRemoteFullSyncLightCount{"storage.syncing.full_sync_light"};
monitor::CountRecorder syncingRemoteFullSyncHeavyCount{"storage.syncing.full_sync_heavy"};
monitor::CountRecorder syncingLocalChunkInRecycleState{"storage.syncing.chunk_in_recycle_state"};
monitor::CountRecorder syncingSkipRemoveAfterUpdate{"storage.syncing.skip_remove_after_update"};
monitor::CountRecorder syncingSkipUpdateAfterRemove{"storage.syncing.skip_update_after_remove"};
monitor::ValueRecorder syncingRemainingTargetsCount{"storage.syncing.remaining_targets_count", std::nullopt, false};
monitor::ValueRecorder syncingRemainingChunksCount{"storage.syncing.remaining_chunks_count", std::nullopt, false};

struct SyncCompareStats {
  uint64_t remoteMissCount = 0;
  uint64_t remoteChainVersionLowCount = 0;
  uint64_t remoteChainVersionHighCount = 0;
  uint64_t remoteUncommittedCount = 0;
  uint64_t localUncommittedCount = 0;
  uint64_t commitVersionMismatchCount = 0;
  uint64_t currentChainIsWritingCount = 0;
  uint64_t remoteFullSyncHeavyCount = 0;
  uint64_t remoteFullSyncLightCount = 0;
  uint64_t skipCount = 0;

  void report(const monitor::TagSet &tag) const {
    syncingRemoteMissCount.addSample(remoteMissCount, tag);
    syncingRemoteChainVersionLowCount.addSample(remoteChainVersionLowCount, tag);
    syncingRemoteChainVersionHighCount.addSample(remoteChainVersionHighCount, tag);
    syncingRemoteUncommittedCount.addSample(remoteUncommittedCount, tag);
    syncingLocalUncommittedCount.addSample(localUncommittedCount, tag);
    syncingCommitVersionMismatchCount.addSample(commitVersionMismatchCount, tag);
    syncingCurrentChainIsWritingCount.addSample(currentChainIsWritingCount, tag);
    syncingRemoteFullSyncHeavyCount.addSample(remoteFullSyncHeavyCount, tag);
    syncingRemoteFullSyncLightCount.addSample(remoteFullSyncLightCount, tag);
    syncingSkipCount.addSample(skipCount, tag);
  }
};

enum class SyncDecision { Skip, Write, Recheck, Fatal };

template <typename Meta>
SyncDecision compareSyncChunks(const TargetPtr &target,
                               VersionedChainId vChainId,
                               const Meta &meta,
                               const Meta &remoteMeta,
                               bool heavyFullSync,
                               SyncCompareStats &stats) {
  bool needForward = true;
  if (meta.chainVer > remoteMeta.chainVer) {
    ++stats.remoteChainVersionLowCount;
  } else if (remoteMeta.updateVer != remoteMeta.commitVer || remoteMeta.chunkState != ChunkState::COMMIT) {
    XLOGF(WARNING, "chain {} remote uncommitted {}", vChainId.chainId, remoteMeta);
    ++stats.remoteUncommittedCount;
  } else if (meta.chainVer < remoteMeta.chainVer) {
    if (meta.chunkState == ChunkState::COMMIT) {
      ++stats.remoteChainVersionHighCount;
      XLOGF(DFATAL, "chain {} remote chain version high, local {}, remote {}", vChainId, meta, remoteMeta);
      return SyncDecision::Fatal;
    } else {
      needForward = false;
      ++stats.localUncommittedCount;
      XLOGF(CRITICAL, "chain {} local uncommitted, local {}, remote {}", vChainId, meta, remoteMeta);
    }
  } else if (meta.updateVer != remoteMeta.commitVer) {
    if (meta.chainVer != vChainId.chainVer && meta.chunkState == ChunkState::COMMIT) {
      ++stats.commitVersionMismatchCount;
      XLOGF(DFATAL, "chain {} commit version mismatch, local {}, remote {}", vChainId, meta, remoteMeta);
      return SyncDecision::Fatal;
    } else {
      needForward = false;
      ++stats.currentChainIsWritingCount;
      XLOGF(CRITICAL, "chain {} chain is writing, local {}, remote {}", vChainId, meta, remoteMeta);
    }
  } else if (heavyFullSync) {
    ++stats.remoteFullSyncHeavyCount;
  } else if (meta.checksum != remoteMeta.checksum) {
    if (meta.chainVer != vChainId.chainVer) {
      auto suppressFatalEvent = ImportantEvent::reportAndSuppressFatalNoexcept(
          ImportantEvent::Type::ReadChecksumMismatch,
          "resync_worker",
          [&](ImportantEvent &event) {
            event.addField("operation", "resync_metadata_compare")
                .addField("target_id", fmt::format("{}", target->targetId))
                .addField("successor_target_id", fmt::format("{}", target->successor->targetInfo.targetId))
                .addField("chain_id", vChainId.chainId.toUnderType())
                .addField("chain_version", vChainId.chainVer.toUnderType())
                .addField("chunk_id", fmt::format("{}", meta.chunkId))
                .addField("expected_checksum", fmt::format("{}", meta.checksum))
                .addField("actual_checksum", fmt::format("{}", remoteMeta.checksum))
                .addMetricTag(monitor::TagKey::kTag, "resync_metadata_compare");
          });
      XLOGF(DFATAL, "chain {} checksum not equal, local {}, remote {}", vChainId, meta, remoteMeta);
      ++stats.remoteFullSyncLightCount;
      return SyncDecision::Fatal;
    } else if (meta.chunkState == ChunkState::COMMIT && meta.updateVer == meta.commitVer) {
      // A remove and recreate between scans can reuse both the chunk ID and version.
      return SyncDecision::Recheck;
    } else {
      needForward = false;
      ++stats.currentChainIsWritingCount;
      XLOGF(CRITICAL,
            "chain {} checksum not equal because of writing, local {}, remote {}",
            vChainId,
            meta,
            remoteMeta);
    }
  } else {
    needForward = false;
  }
  return needForward ? SyncDecision::Write : SyncDecision::Skip;
}

bool beforeSyncBoundary(std::string_view chunkId, const SyncChunkBoundary &boundary) {
  return boundary.kind == SyncChunkBoundaryKind::End ||
         (boundary.kind == SyncChunkBoundaryKind::ChunkId && compareSyncChunkIds(chunkId, boundary.chunkId) < 0);
}

}  // namespace

ResyncWorker::ResyncWorker(const Config &config, Components &components)
    : config_(config),
      components_(components),
      executors_(std::make_pair(1, 1), std::make_shared<folly::NamedThreadFactory>("SyncLoop")),
      pool_(config_.pool(), "Sync"),
      updateChannelAllocator_(config_.num_channels()),
      metadataConcurrencyLimiter_(config_.metadata_concurrency_limiter()),
      forwardConcurrencyLimiter_(config_.batch_concurrency_limiter()) {}

Result<Void> ResyncWorker::start() {
  RETURN_AND_LOG_ON_ERROR(pool_.start());
  executors_.add([this] { loop(); });
  started_ = true;
  return Void{};
}

Result<Void> ResyncWorker::stopAndJoin() {
  stopping_ = true;
  cond_.notify_one();
  for (int i = 0; started_ && !stopped_; ++i) {
    XLOGF_IF(INFO, i % 5 == 0, "Waiting for ResyncWorker@{}::loop stop...", fmt::ptr(this));
    std::this_thread::sleep_for(100_ms);
  }
  pool_.stopAndJoin();
  return Void{};
}

monitor::OperationRecorder &ResyncWorker::getResyncRecorder() { return resyncRecorder; }

void ResyncWorker::setSyncingRemainingTargetsCount(size_t count) { syncingRemainingTargetsCount.set(count); }

// NOTE: always call set(val, tag) instead of caching the TagRef returned by
// getRecoderWithTag(): a cached ref becomes permanently detached from collection
// once the periodic cleaner erases the inactive sub-recorder (value is 0 for >5min).
void ResyncWorker::setSyncingRemainingChunksCount(size_t count, const monitor::TagSet &tag) {
  syncingRemainingChunksCount.set(count, tag);
}

void ResyncWorker::loop() {
  while (!stopping_) {
    auto lock = std::unique_lock(mutex_);
    if (cond_.wait_for(lock, 500_ms, [&] { return stopping_.load(); })) {
      break;
    }

    // only one worker is enabled.
    if (components_.config.verify_worker().enable_resync()) {
      continue;
    }

    auto syncingChains = components_.targetMap.snapshot()->syncingChains();
    syncingRemainingTargetsCount.set(syncingChains.size());
    std::shuffle(syncingChains.begin(), syncingChains.end(), std::mt19937{std::random_device{}()});
    for (auto &vChainId : syncingChains) {
      if (stopping_) {
        break;
      }
      bool succ = shards_.withLock(
          [vChainId](TaskStatusMap &syncingChainIds) {
            auto &status = syncingChainIds[vChainId.chainId];
            if (!status.isSyncing && RelativeTime::now() - status.lastSyncingTime > 30_s) {
              status.isSyncing = true;
              return true;
            } else {
              XLOGF(DBG, "chain id {} is syncing", vChainId.chainId);
              return false;
            }
          },
          vChainId.chainId);
      if (succ) {
        pool_.enqueue(startHandle(this, vChainId));
      }
    }
  }
  stopped_ = true;
  XLOGF(INFO, "ResyncWorker@{}::loop stopped", fmt::ptr(this));
}

CoTask<void> ResyncWorker::startHandle(ResyncWorker *self, VersionedChainId vChainId) {
  co_await self->handleSync(vChainId);
}

CoTryTask<void> ResyncWorker::handleSync(VersionedChainId vChainId) {
  // 1. Cancel the syncing state on exit.
  bool retryWithoutDelay = false;
  auto guard = folly::makeGuard([&] {
    shards_.withLock(
        [&](TaskStatusMap &syncingChainIds) {
          XLOGF(DBG9, "sync exit chain {}", vChainId);
          auto &status = syncingChainIds[vChainId.chainId];
          status.isSyncing = false;
          if (!retryWithoutDelay) {
            status.lastSyncingTime = RelativeTime::now();
          }
        },
        vChainId.chainId);
  });
  XLOGF(DBG9, "start sync chain {}", vChainId);

  if (config_.enable_paged_sync()) {
    auto result = co_await handlePagedSync(vChainId, retryWithoutDelay);
    if (result || result.error().code() != RPCCode::kInvalidMethodID) {
      co_return result;
    }
    XLOGF(INFO, "chain {} source or successor does not support paged sync, use syncStart", vChainId);
  }
  co_return co_await handleLegacySync(vChainId, retryWithoutDelay);
}

CoTryTask<void> ResyncWorker::handlePagedSync(VersionedChainId vChainId, bool &retryWithoutDelay) {
  const auto tag = monitor::instanceTagSet(fmt::format("{}-{}", vChainId.chainId, vChainId.chainVer));
  auto recordGuard = resyncRecorder.record(tag);
  SyncCompareStats stats;
  SCOPE_EXIT {
    stats.report(tag);
    setSyncingRemainingChunksCount(0, tag);
  };

  bool allowLegacyFallback = false;
  auto recheckMethod = RecheckMethod::SyncScan;
  auto run = [&]() -> CoTryTask<void> {
    auto targetResult = components_.targetMap.getByChainId(vChainId);
    CO_RETURN_ON_ERROR(targetResult);
    auto target = std::move(*targetResult);
    if (!target->successor || target->successor->targetInfo.publicState != flat::PublicTargetState::SYNCING) {
      co_return makeError(StorageCode::kSyncSendStartFailed, "paged sync requires a syncing successor");
    }
    const auto sourceId = target->targetId;
    const auto destinationId = target->successor->targetInfo.targetId;
    const auto sourceStorage = target->storageTarget;
    auto addressesResult = target->getSuccessorAddrs();
    CO_RETURN_ON_ERROR(addressesResult);
    auto addresses = std::move(*addressesResult);
    // A TargetPtr keeps its whole TargetMap snapshot alive, which pins every StorageTarget
    // of this node: an offline target cannot be reloaded until the snapshot is released.
    // A full resync can run for hours, so never hold it across waits or forwarding.
    target.reset();
    auto checkTarget = [&]() -> Result<TargetPtr> {
      if (stopping_) {
        return makeError(RPCCode::kRequestRefused, "resync worker is stopping");
      }
      CHECK_RESULT(current, components_.targetMap.getByChainId(vChainId));
      if (current->targetId != sourceId || current->storageTarget != sourceStorage || !current->successor ||
          current->successor->targetInfo.targetId != destinationId ||
          current->successor->targetInfo.publicState != flat::PublicTargetState::SYNCING) {
        return makeError(StorageClientCode::kRoutingVersionMismatch, "paged sync target changed");
      }
      return current;
    };

    ClientId clientId{};
    static_assert(sizeof(ClientId::uuid) == sizeof(VersionedChainId) + sizeof(TargetId));
    *reinterpret_cast<VersionedChainId *>(clientId.uuid.data) = vChainId;
    *reinterpret_cast<TargetId *>(clientId.uuid.data + sizeof(VersionedChainId)) = sourceId;
    const bool heavyFullSync =
        config_.full_sync_level() == FullSyncLevel::HEAVY &&
        (config_.full_sync_chains().empty() || config_.full_sync_chains().contains(vChainId.chainId));
    net::UserRequestOptions options;
    uint64_t writeCount = 0;
    uint64_t removeCount = 0;
    std::vector<std::pair<ChunkId, UpdateType>> pending;
    auto flush = [&]() -> CoTryTask<void> {
      // Report all repairs in the current metadata subpage, then count down as
      // forwarding batches finish. The full target's remaining work is not known yet.
      setSyncingRemainingChunksCount(pending.size(), tag);
      for (size_t batchStart = 0; batchStart < pending.size();) {
        auto currentResult = checkTarget();
        CO_RETURN_ON_ERROR(currentResult);
        auto current = std::move(*currentResult);
        const auto batchEnd = std::min(pending.size(), batchStart + config_.batch_size());
        std::vector<CoTryTask<void>> tasks;
        tasks.reserve(batchEnd - batchStart);
        for (auto idx = batchStart; idx < batchEnd; ++idx) {
          auto &[id, type] = pending[idx];
          tasks.push_back(forward(current, tag, clientId, std::move(id), type));
        }
        auto results = co_await folly::coro::collectAllRange(std::move(tasks));
        for (auto &result : results) {
          CO_RETURN_ON_ERROR(result);
        }
        batchStart = batchEnd;
        setSyncingRemainingChunksCount(pending.size() - batchStart, tag);
      }
      pending.clear();
      co_return Void{};
    };

    auto begin = SyncChunkBoundary::start();
    bool firstPage = true;
    bool firstLocalPage = true;
    while (begin != SyncChunkBoundary::end()) {
      // Retain one remote range and one local subpage. Forwarding applies backpressure
      // before advancing either cursor; pages and repairs never accumulate for the full target.
      auto metadataGuard = co_await metadataConcurrencyLimiter_.lock(0);
      CO_RETURN_ON_ERROR(checkTarget());
      options.timeout = config_.sync_start_timeout();
      SyncScanReq req;
      req.vChainId = vChainId;
      req.targetId = destinationId;
      req.begin = begin;
      req.upperBound = SyncChunkBoundary::end();
      req.maxCommitted = config_.metadata_page_size();
      auto remoteResult = co_await components_.syncMessenger.syncScan(addresses, req, &options);
      if (!remoteResult) {
        // Only an unsupported initial request permits the legacy fallback. An error
        // after partial repair fails this round and cannot be interpreted as EOF.
        if (!firstPage && remoteResult.error().code() == RPCCode::kInvalidMethodID) {
          co_return makeError(StorageCode::kSyncSendStartFailed, "syncScan disappeared during resync");
        }
        allowLegacyFallback = firstPage && remoteResult.error().code() == RPCCode::kInvalidMethodID;
        co_return makeError(std::move(remoteResult.error()));
      }
      firstPage = false;
      auto remote = std::move(*remoteResult);
      CO_RETURN_ON_ERROR(validateSyncChunkPage(remote, begin, req.upperBound));
      resyncRemotePages.addSample(1, tag);

      // A remote page defines a complete key interval, not a matching number of
      // source records. The source may need many pages, even when the remote is empty.
      auto localBegin = begin;
      size_t remoteIndex = 0;
      while (localBegin < remote.coveredEnd) {
        auto currentResult = checkTarget();
        CO_RETURN_ON_ERROR(currentResult);
        auto current = std::move(*currentResult);
        target = std::move(current);
        auto localResult =
            sourceStorage->querySyncChunkPage(localBegin, remote.coveredEnd, config_.metadata_page_size());
        if (!localResult && localResult.error().code() == RPCCode::kInvalidMethodID && !firstLocalPage) {
          co_return makeError(StorageCode::kSyncSendStartFailed, "source no longer supports paged sync");
        }
        if (!localResult && firstLocalPage && localResult.error().code() == RPCCode::kInvalidMethodID) {
          allowLegacyFallback = true;
        }
        CO_RETURN_ON_ERROR(localResult);
        firstLocalPage = false;
        auto local = std::move(*localResult);
        CO_RETURN_ON_ERROR(validateSyncChunkPage(local, localBegin, remote.coveredEnd));
        CO_RETURN_ON_ERROR(checkTarget());
        resyncLocalPages.addSample(1, tag);
        size_t remoteEnd = remoteIndex;
        while (remoteEnd < remote.entries.size() &&
               beforeSyncBoundary(remote.entries[remoteEnd].chunkId.data(), local.coveredEnd)) {
          ++remoteEnd;
        }

        size_t localIndex = 0;
        while (localIndex < local.entries.size() || remoteIndex < remoteEnd) {
          if (remoteIndex == remoteEnd || (localIndex < local.entries.size() &&
                                           compareSyncChunkIds(local.entries[localIndex].chunkId.data(),
                                                               remote.entries[remoteIndex].chunkId.data()) < 0)) {
            pending.emplace_back(std::move(local.entries[localIndex++].chunkId), UpdateType::WRITE);
            ++stats.remoteMissCount;
            ++writeCount;
          } else if (localIndex == local.entries.size() ||
                     compareSyncChunkIds(remote.entries[remoteIndex].chunkId.data(),
                                         local.entries[localIndex].chunkId.data()) < 0) {
            // Only declare a remote ID absent after the local page has covered it.
            pending.emplace_back(std::move(remote.entries[remoteIndex++].chunkId), UpdateType::REMOVE);
            ++removeCount;
          } else {
            auto &localMeta = local.entries[localIndex++];
            auto &remoteMeta = remote.entries[remoteIndex++];
            const auto decision = compareSyncChunks(target, vChainId, localMeta, remoteMeta, heavyFullSync, stats);
            if (decision == SyncDecision::Fatal) {
              CO_RETURN_ON_ERROR(checkTarget());
              OfflineTargetReq offlineReq;
              offlineReq.targetId = destinationId;
              offlineReq.force = true;
              CO_RETURN_ON_ERROR(co_await components_.syncMessenger.offlineTarget(addresses, offlineReq, &options));
              co_return makeError(StorageCode::kSyncSendStartFailed, "paged sync metadata comparison failed");
            }
            if (decision == SyncDecision::Recheck) {
              CO_RETURN_ON_ERROR(co_await recheckChunk(target, localMeta.chunkId, recheckMethod));
            }
            if (decision == SyncDecision::Write) {
              pending.emplace_back(std::move(localMeta.chunkId), UpdateType::WRITE);
              ++writeCount;
            } else {
              ++stats.skipCount;
            }
            localMeta = SyncChunkMeta{};
            remoteMeta = SyncChunkMeta{};
          }
        }
        target.reset();
        CO_RETURN_ON_ERROR(co_await flush());
        localBegin = std::move(local.coveredEnd);
      }
      if (remoteIndex != remote.entries.size()) {
        co_return makeError(StatusCode::kDataCorruption, "paged sync left remote records outside local coverage");
      }
      begin = std::move(remote.coveredEnd);
    }

    CO_RETURN_ON_ERROR(checkTarget());
    SyncDoneReq done;
    done.vChainId = vChainId;
    auto response = co_await components_.syncMessenger.syncDone(addresses, done);
    CO_RETURN_ON_ERROR(response);
    CO_RETURN_ON_ERROR(response->result.lengthInfo);
    XLOGF(INFO, "paged sync done chain {} target {} update {} remove {}", vChainId, sourceId, writeCount, removeCount);
    co_return Void{};
  };

  auto result = co_await run();
  if (!result && result.error().code() == RPCCode::kInvalidMethodID && !allowLegacyFallback) {
    result = makeError(StorageCode::kSyncSendStartFailed, "unsupported RPC after starting paged sync");
  }
  if (result) {
    recordGuard.succ();
  } else if (result.error().code() == RPCCode::kInvalidMethodID) {
    recordGuard.dismiss();
  } else if (result.error().code() == StorageClientCode::kRoutingVersionMismatch) {
    recordGuard.dismiss();
    resyncRoutingVersionMismatch.addSample(1);
  } else {
    if (result.error().code() == StorageClientCode::kResourceBusy) {
      retryWithoutDelay = true;
    }
    recordGuard.reportWithCode(result.error().code());
    XLOGF(ERR, "paged sync {} failed: {}", vChainId, result.error());
  }
  co_return result;
}

CoTryTask<void> ResyncWorker::handleLegacySync(VersionedChainId vChainId, bool &retryWithoutDelay) {
  auto fullSyncLevel = config_.full_sync_level();
  auto needFullSync = fullSyncLevel != FullSyncLevel::NONE &&
                      (config_.full_sync_chains().empty() || config_.full_sync_chains().contains(vChainId.chainId));
  bool heavyFullSync = needFullSync && fullSyncLevel == FullSyncLevel::HEAVY;

  // 2. find target and routing.
  auto targetResult = components_.targetMap.getByChainId(vChainId);
  if (UNLIKELY(!targetResult)) {
    auto msg = fmt::format("sync start {} get routing failed: {}", vChainId, targetResult.error());
    XLOG(ERR, msg);
    co_return makeError(StorageCode::kSyncSendStartFailed, std::move(msg));
  }
  auto target = std::move(*targetResult);
  auto targetId = target->targetId;

  ClientId clientId{};
  static_assert(sizeof(ClientId::uuid) == sizeof(VersionedChainId) + sizeof(TargetId));
  *reinterpret_cast<VersionedChainId *>(clientId.uuid.data) = vChainId;
  *reinterpret_cast<TargetId *>(clientId.uuid.data + sizeof(VersionedChainId)) = targetId;

  auto tag = monitor::instanceTagSet(fmt::format("{}-{}", vChainId.chainId, vChainId.chainVer));
  SyncCompareStats stats;
  auto recordGuard = resyncRecorder.record(tag);

  SCOPE_EXIT { setSyncingRemainingChunksCount(0, tag); };

  // 3. sync start.
  net::UserRequestOptions options;
  options.timeout = config_.sync_start_timeout();
  std::vector<ChunkId> writeList;
  std::vector<ChunkId> removeList;

  auto addrResult = target->getSuccessorAddrs();
  if (UNLIKELY(!addrResult)) {
    XLOGF(ERR, "sync start get successor addr error: {}", addrResult.error());
    recordGuard.reportWithCode(addrResult.error().code());
    co_return makeError(std::move(addrResult.error()));
  }
  // A single metadata phase holds complete snapshots from both replicas plus a lookup table. Keep its concurrency
  // independent from the much lighter forward phase so queued jobs do not multiply memory usage.
  auto metadataGuard = std::make_optional(co_await metadataConcurrencyLimiter_.lock(0));
  std::vector<ChunkMeta> remoteMetas;

  {
    net::RDMAPullReceiver::Ticket ticket;
    SyncStartReq syncStartReq;
    syncStartReq.vChainId = vChainId;
    if (config_.enable_rdma_pull()) {
      auto ticketResult = components_.syncMessenger.rdmaPullReceiver().prepare();
      if (UNLIKELY(!ticketResult)) {
        recordGuard.reportWithCode(ticketResult.error().code());
        co_return makeError(std::move(ticketResult.error()));
      }
      ticket = std::move(*ticketResult);
      syncStartReq.rdmaPull = ticket.request();
      syncStartReq.acceptCompressedRdmaPull = true;
    }

    auto syncStartRpcGuard = resyncSyncStartRpcRecorder.record();
    auto syncStartResult = co_await components_.syncMessenger.syncStart(*addrResult, syncStartReq, &options);
    if (UNLIKELY(!syncStartResult)) {
      syncStartRpcGuard.reportWithCode(syncStartResult.error().code());
      auto code = syncStartResult.error().code();
      if (code == StorageClientCode::kResourceBusy) {
        retryWithoutDelay = true;
        auto msg = fmt::format("sync start {} throttled by successor, retry without cooldown", vChainId);
        XLOG(WARN, msg);
        recordGuard.reportWithCode(code);
        co_return makeError(std::move(syncStartResult.error()));
      }
      if (code == StorageClientCode::kRoutingVersionMismatch) {
        recordGuard.dismiss();
        resyncRoutingVersionMismatch.addSample(1);
        auto msg = fmt::format("sync start {} request failed: {}", vChainId, syncStartResult.error());
        XLOG(DBG9, msg);
        co_return makeError(std::move(syncStartResult.error()));
      }
      // Endpoint failover is handled inside the net layer (per-address health).
      auto msg = fmt::format("sync start {} request failed: {}", vChainId, syncStartResult.error());
      XLOG(ERR, msg);
      recordGuard.reportWithCode(syncStartResult.error().code());
      co_return makeError(StorageCode::kSyncSendStartFailed, std::move(msg));
    }
    syncStartRpcGuard.succ();

    if (syncStartResult->rdmaPull.valid()) {
      auto finishGuard = resyncRdmaPullFinishRecorder.record();
      auto dataResult = ticket.finish(syncStartResult->rdmaPull);
      if (UNLIKELY(!dataResult)) {
        finishGuard.reportWithCode(dataResult.error().code());
        auto msg = fmt::format("sync start {} RDMA pull failed: {}", vChainId, dataResult.error());
        XLOG(ERR, msg);
        recordGuard.reportWithCode(dataResult.error().code());
        co_return makeError(StorageCode::kSyncSendStartFailed, std::move(msg));
      }
      finishGuard.succ();

      std::string decompressed;
      std::string_view serialized = dataResult->bytes;
      if (syncStartResult->rdmaPullCompression == SyncStartCompression::ZSTD) {
        auto decompressGuard = resyncDecompressMetadataRecorder.record();
        if (UNLIKELY(syncStartResult->rdmaPullUncompressedBytes > syncStartReq.rdmaPull.maxTotalBytes)) {
          decompressGuard.reportWithCode(StatusCode::kDataCorruption);
          auto msg = fmt::format("sync start {} decompressed metadata exceeds receiver limit", vChainId);
          XLOG(ERR, msg);
          recordGuard.reportWithCode(StatusCode::kDataCorruption);
          co_return makeError(StorageCode::kSyncSendStartFailed, std::move(msg));
        }
        decompressed.resize(syncStartResult->rdmaPullUncompressedBytes);
        auto size = ZSTD_decompress(decompressed.data(),
                                    decompressed.size(),
                                    dataResult->bytes.data(),
                                    dataResult->bytes.size());
        if (UNLIKELY(ZSTD_isError(size) || size != decompressed.size())) {
          decompressGuard.reportWithCode(StatusCode::kDataCorruption);
          auto msg = fmt::format("sync start {} metadata decompression failed: {}",
                                 vChainId,
                                 ZSTD_isError(size) ? ZSTD_getErrorName(size) : "size mismatch");
          XLOG(ERR, msg);
          recordGuard.reportWithCode(StatusCode::kDataCorruption);
          co_return makeError(StorageCode::kSyncSendStartFailed, std::move(msg));
        }
        decompressGuard.succ();
        serialized = decompressed;
        // Deserialization only needs the uncompressed bytes from this point on.
        std::string{}.swap(dataResult->bytes);
      } else if (UNLIKELY(syncStartResult->rdmaPullCompression != SyncStartCompression::NONE)) {
        auto msg = fmt::format("sync start {} returned unsupported compression", vChainId);
        XLOG(ERR, msg);
        recordGuard.reportWithCode(StatusCode::kDataCorruption);
        co_return makeError(StorageCode::kSyncSendStartFailed, std::move(msg));
      }

      auto deserializeGuard = resyncDeserializeMetadataRecorder.record();
      auto deserializeResult = serde::deserialize(remoteMetas, serialized);
      if (UNLIKELY(!deserializeResult)) {
        deserializeGuard.reportWithCode(deserializeResult.error().code());
        auto msg = fmt::format("sync start {} metadata deserialize failed: {}", vChainId, deserializeResult.error());
        XLOG(ERR, msg);
        recordGuard.reportWithCode(deserializeResult.error().code());
        co_return makeError(StorageCode::kSyncSendStartFailed, std::move(msg));
      }
      deserializeGuard.succ();
    } else {
      ticket.cancel();
      remoteMetas = std::move(syncStartResult->metas);
    }
  }

  // 3. syncing.
  ChunkMetaVector chunkMetaVector;
  auto result = target->storageTarget->getAllMetadata(chunkMetaVector);
  if (UNLIKELY(!result)) {
    XLOGF(ERR, "target invalid iterator {}, error {}", targetId, result.error());
    recordGuard.reportWithCode(result.error().code());
    co_return makeError(std::move(result.error()));
  }
  robin_hood::unordered_map<std::string_view, ChunkMeta &> localMetas;
  localMetas.reserve(chunkMetaVector.size());
  for (auto &chunkMeta : chunkMetaVector) {
    localMetas.insert({std::string_view{chunkMeta.chunkId.data()}, chunkMeta});
  }

  // re-check current chain version.
  {
    auto targetResult = components_.targetMap.getByChainId(vChainId);
    if (UNLIKELY(!targetResult)) {
      auto msg = fmt::format("sync re-check {} get routing failed: {}", vChainId, targetResult.error());
      XLOG(ERR, msg);
      recordGuard.reportWithCode(targetResult.error().code());
      co_return makeError(StorageCode::kSyncSendStartFailed, std::move(msg));
    }
  }
  auto recheckMethod = RecheckMethod::ProbeSyncScan;
  bool hasFatalEvents = false;
  for (auto &remoteMeta : remoteMetas) {
    // Release per-record strings as the scan advances. The vector storage remains, but dynamic ChunkId/ETag buffers
    // do not stay live while the action lists grow.
    SCOPE_EXIT { remoteMeta = ChunkMeta{}; };

    // 1. check exists.
    auto it = localMetas.find(remoteMeta.chunkId.data());
    if (it == localMetas.end()) {
      removeList.push_back(std::move(remoteMeta.chunkId));
      continue;
    }

    // 2. check recycle state.
    auto &meta = it->second;

    auto decision = compareSyncChunks(target, vChainId, meta, remoteMeta, heavyFullSync, stats);
    if (decision == SyncDecision::Fatal) {
      hasFatalEvents = true;
      break;
    }
    if (decision == SyncDecision::Recheck) {
      auto result = co_await recheckChunk(target, meta.chunkId, recheckMethod);
      if (UNLIKELY(!result)) {
        retryWithoutDelay = result.error().code() == StorageClientCode::kResourceBusy;
        recordGuard.reportWithCode(result.error().code());
        CO_RETURN_ERROR(result);
      }
    }
    localMetas.erase(it);
    if (decision == SyncDecision::Write) {
      writeList.emplace_back(std::move(meta.chunkId));
    } else {
      ++stats.skipCount;
    }
    meta = ChunkMeta{};
  }

  if (UNLIKELY(hasFatalEvents)) {
    auto msg = fmt::format("sync {} has fatal events", vChainId);
    XLOG(CRITICAL, msg);

    OfflineTargetReq req;
    req.targetId = target->successor->targetInfo.targetId;
    req.force = true;
    if (auto offlineResult = co_await components_.syncMessenger.offlineTarget(*addrResult, req, &options);
        UNLIKELY(offlineResult.hasError())) {
      XLOGF(ERR, "error: {}", offlineResult.error());
      recordGuard.reportWithCode(offlineResult.error().code());
      CO_RETURN_ERROR(offlineResult);
    }

    recordGuard.reportWithCode(StorageCode::kSyncSendStartFailed);
    co_return makeError(StorageCode::kSyncSendStartFailed, std::move(msg));
  }

  // Continue from erase()'s successor instead of rescanning the empty prefix with begin().
  for (auto it = localMetas.begin(); it != localMetas.end();) {
    auto &meta = it->second;
    it = localMetas.erase(it);
    writeList.emplace_back(std::move(meta.chunkId));
    meta = ChunkMeta{};
    ++stats.remoteMissCount;
  }

  stats.report(tag);

  decltype(localMetas){}.swap(localMetas);
  ChunkMetaVector{}.swap(chunkMetaVector);
  std::vector<ChunkMeta>{}.swap(remoteMetas);
  metadataGuard.reset();

  auto remainingCount = writeList.size() + removeList.size();
  const auto writeCount = writeList.size();
  const auto removeCount = removeList.size();
  setSyncingRemainingChunksCount(remainingCount, tag);
  for (size_t batchStart = 0; batchStart < removeList.size();) {
    auto batchEnd = std::min(removeList.size(), batchStart + config_.batch_size());
    auto targetResult = components_.targetMap.getByChainId(vChainId);
    if (UNLIKELY(!targetResult)) {
      auto msg = fmt::format("sync re-check {} get routing failed: {}", vChainId, targetResult.error());
      XLOG(ERR, msg);
      recordGuard.reportWithCode(targetResult.error().code());
      co_return makeError(StorageCode::kSyncSendStartFailed, std::move(msg));
    }
    target = std::move(*targetResult);
    std::vector<CoTryTask<void>> batch;
    batch.reserve(batchEnd - batchStart);
    for (auto idx = batchStart; idx < batchEnd; ++idx) {
      batch.push_back(forward(target, tag, clientId, std::move(removeList[idx]), UpdateType::REMOVE));
    }
    auto results = co_await folly::coro::collectAllRange(std::move(batch));
    for (auto &result : results) {
      if (UNLIKELY(!result)) {
        XLOGF(ERR, "target {} forward remove failed {}", targetId, result.error());
        recordGuard.reportWithCode(result.error().code());
        CO_RETURN_ERROR(result);
      }
    }
    remainingCount -= results.size();
    setSyncingRemainingChunksCount(remainingCount, tag);
    batchStart = batchEnd;
  }
  std::vector<ChunkId>{}.swap(removeList);
  for (size_t batchStart = 0; batchStart < writeList.size();) {
    auto batchEnd = std::min(writeList.size(), batchStart + config_.batch_size());
    auto targetResult = components_.targetMap.getByChainId(vChainId);
    if (UNLIKELY(!targetResult)) {
      auto msg = fmt::format("sync re-check {} get routing failed: {}", vChainId, targetResult.error());
      XLOG(ERR, msg);
      recordGuard.reportWithCode(targetResult.error().code());
      co_return makeError(StorageCode::kSyncSendStartFailed, std::move(msg));
    }
    target = std::move(*targetResult);
    std::vector<CoTryTask<void>> batch;
    batch.reserve(batchEnd - batchStart);
    for (auto idx = batchStart; idx < batchEnd; ++idx) {
      batch.push_back(forward(target, tag, clientId, std::move(writeList[idx]), UpdateType::WRITE));
    }
    auto results = co_await folly::coro::collectAllRange(std::move(batch));
    for (auto &result : results) {
      if (UNLIKELY(!result)) {
        XLOGF(ERR, "target {} forward write failed {}", targetId, result.error());
        recordGuard.reportWithCode(result.error().code());
        CO_RETURN_ERROR(result);
      }
    }
    remainingCount -= results.size();
    setSyncingRemainingChunksCount(remainingCount, tag);
    batchStart = batchEnd;
  }
  std::vector<ChunkId>{}.swap(writeList);

  // 4. sync done.
  {
    SyncDoneReq syncDoneReq;
    syncDoneReq.vChainId = vChainId;

    auto addrResult = target->getSuccessorAddrs();
    if (UNLIKELY(!addrResult)) {
      XLOGF(ERR, "sync start get successor addr error: {}", addrResult.error());
      recordGuard.reportWithCode(addrResult.error().code());
      co_return makeError(std::move(addrResult.error()));
    }
    auto syncDoneResult = co_await components_.syncMessenger.syncDone(*addrResult, syncDoneReq);
    if (UNLIKELY(!syncDoneResult)) {
      auto msg = fmt::format("sync done {} request failed: {}", vChainId, syncDoneResult.error());
      XLOG(ERR, msg);
      recordGuard.reportWithCode(syncDoneResult.error().code());
      co_return makeError(StorageCode::kSyncSendDoneFailed, std::move(msg));
    }
    if (UNLIKELY(!syncDoneResult->result.lengthInfo)) {
      auto msg = fmt::format("sync done {} request failed: {}", vChainId, syncDoneResult->result.lengthInfo.error());
      XLOG(ERR, msg);
      recordGuard.reportWithCode(syncDoneResult->result.lengthInfo.error().code());
      co_return makeError(StorageCode::kSyncSendDoneFailed, std::move(msg));
    }
  }

  recordGuard.succ();
  XLOGF(INFO, "sync done chain {} target {} update {} remove {}", vChainId, targetId, writeCount, removeCount);
  co_return Void{};
}

CoTryTask<void> ResyncWorker::forward(const TargetPtr &target,
                                      const monitor::TagSet &tag,
                                      const ClientId &clientId,
                                      ChunkId chunkId,
                                      UpdateType updateType) {
  // Charge each chunk rather than each caller batch. Acquire before the chunk lock and update channel so waiters do not
  // pin either resource while the forward path is saturated.
  auto concurrencyGuard = co_await forwardConcurrencyLimiter_.lock(0);
  auto recordGuard =
      updateType == UpdateType::REMOVE ? syncingRemoveRecorder.record(tag) : syncingWriteRecorder.record(tag);
  auto result = co_await components_.reliableForwarding.retryResyncChunk(*target, stopping_, [&] {
    return forwardOnce(target, clientId, chunkId, updateType);
  });
  recordGuard.reportWithCode(result ? StatusCode::kOK : result.error().code());
  co_return result;
}

CoTryTask<void> ResyncWorker::forwardOnce(const TargetPtr &target,
                                          const ClientId &clientId,
                                          ChunkId chunkId,
                                          UpdateType updateType) {
  folly::coro::Baton baton;
  auto lockGuard = target->storageTarget->lockChunk(baton, chunkId, "sync");
  if (!lockGuard.locked()) {
    XLOGF(WARNING, "target {} chunk {} wait lock, current tag: {}", *target, chunkId, lockGuard.currentTag());
    co_await lockGuard.lock();
  }

  auto chunkSize = 512_KB;
  auto chunkResult = target->storageTarget->queryChunk(chunkId);
  if (chunkResult) {
    // chunk exists.
    if (updateType == UpdateType::REMOVE && chunkResult->recycleState == RecycleState::NORMAL) {
      XLOGF(WARNING, "target {} chunk {} has been updated, skip remove", *target, chunkId);
      syncingSkipRemoveAfterUpdate.addSample(1);
      co_return Void{};
    }
    chunkSize = chunkResult->innerFileId.chunkSize;  // use latest chunk size.
  } else if (chunkResult.error().code() == StorageCode::kChunkMetadataNotFound) {
    // chunk does not exist.
    if (updateType == UpdateType::WRITE) {
      XLOGF(WARNING, "target {} chunk {} has been removed, skip updated", *target, chunkId);
      syncingSkipUpdateAfterRemove.addSample(1);
      co_return Void{};
    }
  } else {
    co_return makeError(std::move(chunkResult.error()));
  }

  UpdateChannel channel;
  if (UNLIKELY(!updateChannelAllocator_.allocate(channel))) {
    XLOGF(ERR, "no channel to forward sync write");
    co_return makeError(StorageClientCode::kResourceBusy);
  }
  auto channelGuard = folly::makeGuard([&] { updateChannelAllocator_.release(channel); });

  UpdateReq req;
  req.payload.updateType = updateType;
  req.payload.key.chunkId = chunkId;
  req.payload.key.vChainId = target->vChainId;
  req.payload.offset = 0;
  req.payload.chunkSize = chunkSize;
  req.payload.updateVer = ChunkVer{1};
  req.tag.clientId = clientId;
  req.payload.checksum.type = ChecksumType::CRC32C;
  req.tag.requestId = RequestId{++requestId_};
  req.tag.channel = channel;
  req.userInfo.uid = kResyncWorkerUid;
  req.options.fromClient = false;
  req.options.isSyncing = true;
  req.options.commitChainVer = target->vChainId.chainVer;
  req.options.fromResyncWorker = true;

  CommitContext commitCtx;
  TargetPtr t = target;
  ServiceRequestContext requestCtx{"resync"};
  auto forwardResult = co_await components_.reliableForwarding.forwardWithRetry(requestCtx, req, t, commitCtx, false);
  CO_RETURN_ON_ERROR(forwardResult.lengthInfo);

  co_return Void{};
}

CoTryTask<std::optional<SyncChunkMeta>> ResyncWorker::fetchRecheckMetadata(const Target &target,
                                                                           const ChunkId &chunkId,
                                                                           RecheckMethod &method) {
  auto addresses = target.getSuccessorAddrs();
  CO_RETURN_ON_ERROR(addresses);
  net::UserRequestOptions options;
  options.timeout = config_.sync_start_timeout();

  if (method != RecheckMethod::QueryChunk) {
    // Appending the smallest encoded byte gives the exclusive end of this one ID in sync scan order.
    auto endId = chunkId.data();
    endId.push_back(endId.empty() ? char(0x80) : chunkId.isOrdered() ? char(0) : char(0xff));
    SyncScanReq req{.vChainId = target.vChainId,
                    .targetId = target.successor->targetInfo.targetId,
                    .begin = SyncChunkBoundary::fromChunkId(chunkId.data()),
                    .upperBound = SyncChunkBoundary::fromChunkId(endId),
                    .maxCommitted = 1};

    auto page = co_await components_.syncMessenger.syncScan(*addresses, req, &options);
    if (page) {
      CO_RETURN_ON_ERROR(validateSyncChunkPage(*page, req.begin, req.upperBound));
      if (page->entries.empty()) co_return std::nullopt;
      co_return std::move(page->entries.front());
    }
    if (method != RecheckMethod::ProbeSyncScan || page.error().code() != RPCCode::kInvalidMethodID) {
      co_return makeError(std::move(page.error()));
    }
    method = RecheckMethod::QueryChunk;
  }

  // An empty ID asks legacy queryChunk for target information only.
  if (chunkId.data().empty()) {
    co_return makeError(StorageCode::kSyncSendStartFailed, "legacy queryChunk cannot recheck an empty chunk ID");
  }
  QueryChunkReq req{.chainId = target.vChainId.chainId, .chunkId = chunkId};
  auto response = co_await components_.syncMessenger.queryChunk(*addresses, req, &options);
  CO_RETURN_ON_ERROR(response);
  // This RPC routes by unversioned chain ID. Verify the identity in its response before interpreting a miss.
  const auto &peer = response->target;
  if (peer.targetId != target.successor->targetInfo.targetId || peer.vChainId != target.vChainId ||
      peer.publicState != flat::PublicTargetState::SYNCING || peer.localState != flat::LocalTargetState::ONLINE) {
    co_return makeError(StorageClientCode::kRoutingVersionMismatch, "checksum recheck successor changed");
  }
  const auto &meta = response->meta;
  if (!meta && meta.error().code() == StorageCode::kChunkMetadataNotFound) co_return std::nullopt;
  CO_RETURN_ON_ERROR(meta);
  co_return SyncChunkMeta{chunkId,
                          meta->updateVer,
                          meta->commitVer,
                          meta->chainVer,
                          meta->chunkState,
                          meta->checksum()};
}

CoTryTask<void> ResyncWorker::recheckChunk(TargetPtr &target, const ChunkId &chunkId, RecheckMethod &method) {
  // TargetPtr owns a whole routing snapshot. Replace the caller's pointer before waiting on each candidate.
  auto refreshTarget = [&]() -> Result<Void> {
    if (stopping_) {
      return makeError(RPCCode::kRequestRefused, "resync worker is stopping");
    }
    CHECK_RESULT(current, components_.targetMap.getByChainId(target->vChainId));
    if (current->targetId != target->targetId || current->storageTarget != target->storageTarget ||
        current->localState != target->localState || current->publicState != target->publicState ||
        !current->successor || !target->successor ||
        current->successor->targetInfo.targetId != target->successor->targetInfo.targetId ||
        current->successor->targetInfo.publicState != flat::PublicTargetState::SYNCING) {
      return makeError(StorageClientCode::kRoutingVersionMismatch, "checksum recheck target changed");
    }
    target = std::move(current);
    return Void{};
  };
  CO_RETURN_ON_ERROR(refreshTarget());

  folly::coro::Baton baton;
  auto lock = target->storageTarget->lockChunk(baton, chunkId, "resync checksum recheck");
  if (!lock.locked()) {
    co_await lock.lock();
  }
  CO_RETURN_ON_ERROR(refreshTarget());
  ChunkMetaVector local;
  CO_RETURN_ON_ERROR(target->storageTarget->getAllMetadata(local, &chunkId, 1));
  const auto *source = !local.empty() && local.front().chunkId == chunkId ? &local.front() : nullptr;

  auto remoteResult = co_await fetchRecheckMetadata(*target, chunkId, method);
  CO_RETURN_ON_ERROR(remoteResult);
  const auto &remote = *remoteResult;
  CO_RETURN_ON_ERROR(refreshTarget());

  if (!source && !remote) {
    co_return Void{};
  }
  auto committed = [](const auto &meta) {
    return meta.chunkState == ChunkState::COMMIT && meta.updateVer == meta.commitVer;
  };
  if (!source || !remote || !committed(*source) || !committed(*remote) || source->commitVer != remote->commitVer ||
      source->chainVer != remote->chainVer) {
    co_return MAKE_ERROR_F(StorageCode::kSyncSendStartFailed,
                           "chunk {} changed during checksum recheck on chain {}",
                           chunkId,
                           target->vChainId);
  }
  if (source->checksum == remote->checksum) {
    co_return Void{};
  }
  ImportantEvent::reportNoexcept(ImportantEvent::Type::ReadChecksumMismatch,
                                 "resync_worker",
                                 [&](ImportantEvent &event) {
                                   event.addField("operation", "resync_checksum_recheck")
                                       .addField("target_id", fmt::format("{}", target->targetId))
                                       .addField("successor_target_id",
                                                 fmt::format("{}", target->successor->targetInfo.targetId))
                                       .addField("chain_id", target->vChainId.chainId.toUnderType())
                                       .addField("chain_version", target->vChainId.chainVer.toUnderType())
                                       .addField("chunk_id", fmt::format("{}", chunkId))
                                       .addField("commit_version", source->commitVer.toUnderType())
                                       .addField("expected_checksum", fmt::format("{}", source->checksum))
                                       .addField("actual_checksum", fmt::format("{}", remote->checksum))
                                       .addMetricTag(monitor::TagKey::kTag, "resync_checksum_recheck");
                                 });
  auto msg = fmt::format("chain {} committed checksum mismatch under chunk lock, source {}, successor {}",
                         target->vChainId,
                         *source,
                         *remote);
  XLOG(CRITICAL, msg);
  co_return makeError(StorageCode::kChecksumMismatch, std::move(msg));
}

}  // namespace hf3fs::storage
