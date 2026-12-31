#include "storage/sync/VerifyWorker.h"

#include <folly/ScopeGuard.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Sleep.h>

#include "common/monitor/Recorder.h"
#include "common/utils/Duration.h"
#include "common/utils/ExponentialBackoffRetry.h"
#include "common/utils/MagicEnum.hpp"
#include "common/utils/Result.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "fbs/storage/Common.h"
#include "storage/event/Event.h"
#include "storage/service/Components.h"
#include "storage/service/TargetMap.h"
#include "storage/sync/ResyncWorker.h"
#include "storage/update/UpdateJob.h"

namespace hf3fs::storage {
namespace {

monitor::OperationRecorder verifyRecorder{"storage.verify", std::nullopt, /*recordErrorCode=*/true};
monitor::OperationRecorder getAllChunkMetasRecorder{"storage.get_all_chunk_metas",
                                                    std::nullopt,
                                                    /*recordErrorCode=*/true};
monitor::OperationRecorder getChunkMetasRecorder{"storage.get_chunk_metas", std::nullopt, /*recordErrorCode=*/true};
monitor::OperationRecorder waitBatchForwardRecorder{"storage.wait_batch_forward",
                                                    std::nullopt,
                                                    /*recordErrorCode=*/true};
monitor::ValueRecorder verifyRemainingChunksCount{"storage.verify.remaining_chunks_count", std::nullopt, false};

inline bool chunkMetaLag(const VerifyWorker::Meta &remote, const VerifyWorker::Meta &local) {
  if (remote.hasChunk ^ local.hasChunk) {
    return true;
  }

  // chain version lag.
  if (remote.chainVer < local.chainVer) {
    return true;
  }

  // remote uncommitted.
  if (remote.updateVer != remote.commitVer) {
    return true;
  }

  return false;
}

inline bool chunkMetaEqExceptEtag(const VerifyWorker::Meta &remote, const VerifyWorker::Meta &local) {
  return refl::Helper::iterate<VerifyWorker::Meta>([&](auto type) {
    if constexpr (type.name == "etag") {
      return true;
    } else {
      return remote.*(type.getter) == local.*(type.getter);
    }
  });
}

}  // namespace

VerifyWorker::VerifyWorker(const Config &config, Components &components)
    : config_(config),
      components_(components),
      executors_(std::make_pair(1, 1), std::make_shared<folly::NamedThreadFactory>("VerifyLoop")),
      verifyPool_(config_.verify_pool(), "Verify"),
      resyncPool_(config_.resync_pool(), "Resync"),
      updateChannelAllocator_(config_.num_channels()),
      verifyConcurrencyLimiter_(config_.verify_concurrency_limiter()),
      resyncConcurrencyLimiter_(config_.resync_concurrency_limiter()),
      forwardConcurrencyLimiter_(config_.forward_concurrency_limiter()) {}

Result<Void> VerifyWorker::start() {
  verifyPool_.start();
  resyncPool_.start();
  executors_.add([this] { loop(); });
  started_ = true;
  return Void{};
}

Result<Void> VerifyWorker::stopAndJoin() {
  stopping_ = true;
  cond_.notify_one();
  for (int i = 0; started_ && !stopped_; ++i) {
    XLOGF_IF(INFO, i % 5 == 0, "Waiting for VerifyWorker@{}::loop stop...", fmt::ptr(this));
    std::this_thread::sleep_for(100_ms);
  }
  verifyPool_.stopAndJoin();
  resyncPool_.stopAndJoin();
  return Void{};
}

void VerifyWorker::loop() {
  while (!stopping_) {
    auto lock = std::unique_lock(mutex_);
    if (cond_.wait_for(lock, 500_ms, [&] { return stopping_.load(); })) {
      break;
    }

    auto snapshot = components_.targetMap.snapshot();
    robin_hood::unordered_map<ChainId, Job> jobs;

    if (config_.enable_verify()) {
      for (auto &[targetId, target] : snapshot->getTargets()) {
        if (target.upToDate() && target.isHead) {
          if (std::all_of(target.chainAddresses.begin(),
                          target.chainAddresses.end(),
                          [](auto &a) { return a.publicState != flat::PublicTargetState::SYNCING; }) ||
              config_.verify_syncing_chain()) {
            jobs[target.vChainId.chainId] = Job{.type = JobType::Verify, .vChainId = target.vChainId};
          }
        }
      }
    }

    if (config_.enable_resync()) {
      auto syncingChains = snapshot->syncingChains();
      ResyncWorker::setSyncingRemainingTargetsCount(syncingChains.size());
      for (auto &vChainId : syncingChains) {
        jobs[vChainId.chainId] = Job{.type = JobType::Resync, .vChainId = vChainId};
      }
    }

    for (auto &pair : jobs) {
      if (stopping_) {
        break;
      }
      auto verifyTaskInterval = config_.verify_task_interval();
      auto &job = pair.second;
      bool succ = shards_.withLock(
          [&job, verifyTaskInterval](TaskStatusMap &taskStatusMap) {
            auto &status = taskStatusMap[job.vChainId.chainId];
            if (job.isResync() ? status.inResyncProgress : status.inVerifyProgress) {
              XLOGF(DBG, "{} is in progress", job);
              return false;
            } else if (job.isResync() && RelativeTime::now() - status.lastResyncTime >= 30_s) {
              return status.inResyncProgress = true;
            } else if (job.isVerify() && RelativeTime::now() - status.lastVerifyTime >= 30_s &&
                       RelativeTime::now() - status.lastVerifySuccTime >= verifyTaskInterval) {
              return status.inVerifyProgress = true;
            }
            return false;
          },
          job.vChainId.chainId);
      if (succ) {
        auto chainId = job.vChainId.chainId;
        if (job.isVerify()) {
          if (!verifyPool_.tryEnqueue(startHandle(this, std::move(job)))) {
            shards_.withLock(
                [chainId](TaskStatusMap &taskStatusMap) {
                  auto &status = taskStatusMap[chainId];
                  status.inVerifyProgress = false;
                  status.lastVerifyTime = RelativeTime::now();
                },
                chainId);
          }
        } else {
          if (!resyncPool_.tryEnqueue(startHandle(this, std::move(job)))) {
            shards_.withLock(
                [chainId](TaskStatusMap &taskStatusMap) {
                  auto &status = taskStatusMap[chainId];
                  status.inResyncProgress = false;
                  status.lastResyncTime = RelativeTime::now();
                },
                chainId);
          }
        }
      }
    }
  }
  stopped_ = true;
  XLOGF(INFO, "VerifyWorker@{}::loop stopped", fmt::ptr(this));
}

CoTask<void> VerifyWorker::startHandle(VerifyWorker *self, Job job) {
  XLOGF(INFO, "{} started!", job);
  job.tag = monitor::instanceTagSet(fmt::format("{}-{}", job.vChainId.chainId, job.vChainId.chainVer),
                                    std::string{magic_enum::enum_name(job.type)});
  auto recordGuard = (job.isVerify() ? verifyRecorder : ResyncWorker::getResyncRecorder()).record(job.tag);
  auto result = co_await self->handleJob(job);
  recordGuard.reportWithCode(result.hasError() ? result.error().code() : StatusCode::kOK);
  if (result.hasValue()) {
    XLOGF(INFO, "{} finished!", job);
  } else {
    XLOGF(INFO, "{} failed: {}", job, result.error());
  }
}

CoTryTask<Void> VerifyWorker::handleJob(Job &job) {
  auto chainIdSyncGuard = folly::makeGuard([&] {
    shards_.withLock(
        [&](TaskStatusMap &syncingChainIds) {
          XLOGF(DBG9, "sync exit chain {}", job.vChainId);
          auto &status = syncingChainIds[job.vChainId.chainId];
          if (job.isResync()) {
            status.inResyncProgress = false;
            status.lastResyncTime = RelativeTime::now();
          } else {
            status.inVerifyProgress = false;
            status.lastVerifyTime = RelativeTime::now();
            if (job.scanCompleted) {
              status.lastVerifySuccTime = RelativeTime::now();
            }
          }
        },
        job.vChainId.chainId);
  });

  // 1. get all addresses.
  CO_RETURN_AND_LOG_ON_ERROR(getAllAddresses(job));

  // NOTE: always call set(val, tag) instead of caching the TagRef returned by
  // getRecoderWithTag(): a cached ref becomes permanently detached from collection
  // once the periodic cleaner erases the inactive sub-recorder (value is 0 for >5min).
  SCOPE_EXIT { verifyRemainingChunksCount.set(0, job.tag); };

  // 2. get all chunk ids.
  auto chunkIdsResult = co_await getAllChunkIds(job);
  CO_RETURN_AND_LOG_ON_ERROR(chunkIdsResult);
  auto chunkIds = std::move(chunkIdsResult.value());
  auto remainingChunksCount = chunkIds.size();
  verifyRemainingChunksCount.set(remainingChunksCount, job.tag);

  // 3. handle batch.
  const auto batchSize = job.isVerify() ? config_.verify_batch_size() : config_.resync_batch_size();
  std::set<ChunkId> batch{};
  for (auto &chunkId : chunkIds) {
    batch.insert(chunkId);
    if (batch.size() >= batchSize) {
      auto guard = co_await (job.isVerify() ? verifyConcurrencyLimiter_ : resyncConcurrencyLimiter_).lock(0);
      CO_RETURN_AND_LOG_ON_ERROR(co_await handleBatch(job, batch));
      verifyRemainingChunksCount.set(remainingChunksCount -= batch.size(), job.tag);
      batch.clear();
    }
  }
  if (!batch.empty()) {
    auto guard = co_await (job.isVerify() ? verifyConcurrencyLimiter_ : resyncConcurrencyLimiter_).lock(0);
    CO_RETURN_AND_LOG_ON_ERROR(co_await handleBatch(job, batch));
    verifyRemainingChunksCount.set(remainingChunksCount -= batch.size(), job.tag);
  }
  job.scanCompleted = true;

  // 4. post-processing.
  if (!job.checksumMismatched.empty()) {
    auto addEventDetails = [&](ImportantEvent &event) {
      event.addField("operation", job.isVerify() ? "verify" : "resync_verify")
          .addField("target_id", fmt::format("{}", job.targetId))
          .addField("chain_id", job.vChainId.chainId.toUnderType())
          .addField("chain_version", job.vChainId.chainVer.toUnderType())
          .addField("mismatch_count", static_cast<int64_t>(job.checksumMismatched.size()))
          .addField("first_chunk_id", fmt::format("{}", job.checksumMismatched.front().first))
          .addMetricTag(monitor::TagKey::kTag, job.isVerify() ? "verify" : "resync_verify");
    };
    if (config_.enable_fatal_log()) {
      auto suppressFatalEvent =
          ImportantEvent::reportAndSuppressFatalNoexcept(ImportantEvent::Type::ReadChecksumMismatch,
                                                         "verify_worker",
                                                         addEventDetails);
      XLOGF(DFATAL, "{} {} chunks checksum mismatched!", job, job.checksumMismatched.size());
    } else {
      ImportantEvent::reportNoexcept(ImportantEvent::Type::ReadChecksumMismatch, "verify_worker", addEventDetails);
      XLOGF(CRITICAL, "{} {} chunks checksum mismatched!", job, job.checksumMismatched.size());
    }
    std::set<size_t> corruptedTargetIndexes;
    std::map<ChunkId, size_t> corruptedReplicaCounts;
    for (auto &[chunkId, idx] : job.checksumMismatched) {
      XLOGF(ERR, "{} chunk id {} idx {}", job, chunkId, idx);
      corruptedTargetIndexes.insert(idx);
      if (++corruptedReplicaCounts[chunkId] == job.addresses.size()) {
        XLOGF(DFATAL, "{} all available replicas are corrupted! chunk id {}", job, chunkId);
      }
    }
    if (config_.offline_corrupted_target() && corruptedTargetIndexes.size() == job.addresses.size()) {
      // Offlining all targets would make the chain unavailable, even if each chunk has a good replica.
      XLOGF(CRITICAL, "{} every replica has corrupted chunks, not offlining any target", job);
    } else if (config_.offline_corrupted_target()) {
      for (auto corruptedIdx : corruptedTargetIndexes) {
        const auto &address = job.addresses[corruptedIdx];
        OfflineTargetReq req{.vChainId = job.vChainId};
        XLOGF(CRITICAL, "{} offline corrupted target {}!", job, address);
        auto result = co_await components_.syncMessenger.offlineTarget(address, req);
        if (result.hasError()) {
          XLOGF(ERR, "{} offline corrupted target {} failed: {}", job, address, result.error());
        }
      }
      co_return makeError(StorageCode::kChecksumMismatch);
    }
  }
  if (!job.etagMismatched.empty()) {
    XLOGF(DFATAL, "{} {} chunks etag mismatched!", job, job.etagMismatched.size());
    for (auto &chunkId : job.etagMismatched) {
      XLOGF(ERR, "{} {} etag mismatched!", job, chunkId);
    }
  }
  if (job.isVerify()) {
    if (!job.metaMismatchd.empty()) {
      auto msg = fmt::format("{} found {} meta mismatched!", job, job.metaMismatchd.size());
      XLOGF(DFATAL, msg);
      co_return makeError(StorageCode::kSyncSendStartFailed, std::move(msg));
    }
    CO_RETURN_ON_ERROR(components_.targetMap.completeVerification(job.targetId));
  } else {
    CO_RETURN_ON_ERROR(co_await handleForward(job));
  }

  co_return Void{};
}

CoTryTask<Void> VerifyWorker::handleForward(Job &job) {
  XLOGF(INFO,
        "{} start forward chunks: legal data lag {}, remote excess {}",
        job,
        job.legalDataLag.size(),
        job.remoteExcess.size());

  if (!job.illegalDataLag.empty()) {
    auto msg = fmt::format("{} found illegal data behind {}", job, job.illegalDataLag.size());
    co_return makeError(StorageCode::kSyncSendStartFailed, std::move(msg));
  }

  ClientId clientId{};
  static_assert(sizeof(ClientId::uuid) == sizeof(VersionedChainId) + sizeof(TargetId));
  *reinterpret_cast<VersionedChainId *>(clientId.uuid.data) = job.vChainId;
  *reinterpret_cast<TargetId *>(clientId.uuid.data + sizeof(VersionedChainId)) = job.targetId;

  SCOPE_EXIT { ResyncWorker::setSyncingRemainingChunksCount(0, job.tag); };
  auto remainingCount = job.legalDataLag.size() + job.remoteExcess.size();

  const auto batchSize = config_.forward_batch_size();
  std::vector<CoTryTask<void>> batch;
  batch.reserve(batchSize);
  auto targetResult = checkChainVer(job);
  CO_RETURN_ON_ERROR(targetResult);
  auto target = std::move(*targetResult);
  for (auto &chunkId : job.legalDataLag) {
    batch.push_back(forward(target, clientId, chunkId, UpdateType::WRITE));
    if (batch.size() >= batchSize) {
      auto guard = co_await forwardConcurrencyLimiter_.lock(0);
      auto waitResult = co_await waitBatchForward(job, batch);
      CO_RETURN_AND_LOG_ON_ERROR(waitResult);
      remainingCount -= batchSize;
      ResyncWorker::setSyncingRemainingChunksCount(remainingCount, job.tag);
      auto targetResult = checkChainVer(job);
      CO_RETURN_ON_ERROR(targetResult);
      target = std::move(*targetResult);
    }
  }
  for (auto &chunkId : job.remoteExcess) {
    batch.push_back(forward(target, clientId, chunkId, UpdateType::REMOVE));
    if (batch.size() >= batchSize) {
      auto guard = co_await forwardConcurrencyLimiter_.lock(0);
      auto waitResult = co_await waitBatchForward(job, batch);
      CO_RETURN_AND_LOG_ON_ERROR(waitResult);
      remainingCount -= batchSize;
      ResyncWorker::setSyncingRemainingChunksCount(remainingCount, job.tag);
      auto targetResult = checkChainVer(job);
      CO_RETURN_ON_ERROR(targetResult);
      target = std::move(*targetResult);
    }
  }
  if (!batch.empty()) {
    auto guard = co_await forwardConcurrencyLimiter_.lock(0);
    auto waitResult = co_await waitBatchForward(job, batch);
    CO_RETURN_AND_LOG_ON_ERROR(waitResult);
  }

  // sync done!
  auto result = co_await sendSyncDone(job);
  CO_RETURN_AND_LOG_ON_ERROR(result);

  co_return Void{};
}

CoTryTask<Void> VerifyWorker::handleBatch(Job &job, const std::set<ChunkId> &chunkIds) {
  // 1. get chunk metas of all replicas.
  std::vector<std::vector<Meta>> allChunkMetas;

  ExponentialBackoffRetry retry(config_.retry_first_wait().asMs(),
                                config_.retry_max_wait().asMs(),
                                config_.retry_total_time().asMs());
  while (!stopped_) {
    auto targetResult = checkChainVer(job);
    CO_RETURN_ON_ERROR(targetResult);
    auto waitTime = retry.getWaitTime();

    auto result = co_await getAllChunkMetas(job, *targetResult, chunkIds);
    if (LIKELY(result.hasValue())) {
      allChunkMetas = std::move(result.value());
      break;
    } else if ((result.error().code() != RPCCode::kTimeout && result.error().code() != RPCCode::kConnectTimeout) ||
               waitTime.count() == 0) {
      co_return makeError(std::move(result.error()));
    }

    constexpr auto checkInterval = 100_ms;
    for (auto elapsed = 0_ms; elapsed < waitTime && !stopped_; elapsed += checkInterval) {
      co_await folly::coro::sleep(std::min(checkInterval, Duration{waitTime - elapsed}));
    }
  }
  if (stopped_) {
    co_return makeError(StatusCode::kInterrupted, "verify_worker stopped");
  }

  // 2. compare meta info of all replicas.
  auto ignoreEtagMismatches = config_.ignore_etag_mismatches();
  auto i = 0ul;
  for (auto &chunkId : chunkIds) {
    auto &chunkMetas = allChunkMetas[i++];

    // verify checksum.
    auto j = 0ul;
    bool checksumMismatch = false;
    for (auto &chunkMeta : chunkMetas) {
      if (chunkMeta.checksumMismatched) {
        job.checksumMismatched.push_back(std::make_pair(chunkId, j));
        checksumMismatch = true;
      }
      ++j;
    }
    if (checksumMismatch) {
      continue;
    }

    // check chunk metas.
    auto &localMeta = chunkMetas.front();
    for (auto &chunkMeta : chunkMetas) {
      if (chunkMeta == localMeta) {
        continue;
      }
      if (ignoreEtagMismatches && chunkMetaEqExceptEtag(chunkMeta, localMeta)) {
        job.etagMismatched.push_back(chunkId);
        continue;
      }

      if (job.isVerify()) {
        job.metaMismatchd.push_back(chunkId);
      } else {
        if (UNLIKELY(!chunkMetaLag(chunkMeta, localMeta))) {
          XLOGF(DFATAL,
                "{} found illegal meta lag, chunkId: {}, local: {}, remote: {}",
                job,
                chunkId,
                localMeta,
                chunkMeta);
          job.illegalDataLag.push_back(chunkId);
        } else if (!localMeta.hasChunk && chunkMeta.hasChunk) {
          job.remoteExcess.push_back(chunkId);
        } else {
          job.legalDataLag.push_back(chunkId);
        }
      }
    }
  }

  co_return Void{};
}

Result<Void> VerifyWorker::getAllAddresses(Job &job) {
  auto targetResult = checkChainVer(job);
  RETURN_ON_ERROR(targetResult);
  auto target = std::move(*targetResult);
  job.targetId = target->targetId;

  if (job.isResync()) {
    auto addrResult = target->getSuccessorAddrs();
    if (UNLIKELY(!addrResult)) {
      XLOGF(ERR, "sync start get successor addr error: {}", addrResult.error());
      return makeError(std::move(addrResult.error()));
    }
    job.successorAddr = *addrResult;
  }

  std::vector<net::AddressList> addresses{};
  for (auto &ra : target->chainAddresses) {
    auto &targetId = ra.targetId;
    auto &state = ra.publicState;
    // All addresses of the replica's node; the net layer handles failover.
    auto address = ra.addresses.empty() ? net::AddressList(ra.address) : net::AddressList::from(ra.addresses);
    if (job.isVerify()) {
      if (state == flat::PublicTargetState::SERVING) {
        RETURN_ON_ERROR(checkAddress(job, targetId, address));
        addresses.push_back(address);
      }
    } else {
      if (state == flat::PublicTargetState::SERVING && targetId == target->targetId) {
        RETURN_ON_ERROR(checkAddress(job, targetId, address));
        addresses.push_back(address);
      } else if (state == flat::PublicTargetState::SYNCING) {
        if (addresses.size() == 1) {
          RETURN_ON_ERROR(checkAddress(job, targetId, address));
          addresses.push_back(address);
        }
        break;
      }
    }
  }

  if (job.isResync()) {
    if (addresses.size() != 2) {
      auto msg = fmt::format("{} invalid addresses length: [{}]", job, fmt::join(addresses, ", "));
      XLOG(ERR, msg);
      return makeError(StorageCode::kNoSuccessorAddr, std::move(msg));
    }
  }

  job.addresses = std::move(addresses);
  return Void{};
}

Result<Void> VerifyWorker::checkAddress(Job &job, TargetId targetId, const net::AddressList &addresses) {
  if (addresses.empty()) {
    auto msg = fmt::format("{} target {} address is empty", job, targetId);
    XLOG(ERR, msg);
    return makeError(StorageCode::kNoSuccessorAddr, std::move(msg));
  }
  return Void{};
}

CoTryTask<robin_hood::unordered_set<ChunkId>> VerifyWorker::getAllChunkIds(const Job &job) {
  constexpr auto MAX_RETRIES = 2;
  robin_hood::unordered_set<ChunkId> chunkIds;
  for (auto &address : job.addresses) {
    GetAllChunkMetadataReq req{.vChainId = job.vChainId, .ignoreTargetState = true};
    for (auto i = 1; i <= MAX_RETRIES; ++i) {
      net::UserRequestOptions options;
      options.timeout = config_.get_chunk_ids_timeout() * i;
      auto result = co_await components_.messenger.getAllChunkMetadata(address, req, &options);
      if (LIKELY(result.hasValue())) {
        for (auto &chunk : result->chunkMetaVec) {
          chunkIds.insert(chunk.chunkId);
        }
        break;
      } else {
        XLOGF(ERR, "{} get all chunk ids failed: {}, addr: {}, retry: {}", job, result.error(), address, i);
        if (i == MAX_RETRIES ||
            (result.error().code() != RPCCode::kTimeout && result.error().code() != RPCCode::kConnectTimeout)) {
          co_return makeError(std::move(result.error()));
        } else {
          co_await folly::coro::sleep(5_s);
        }
      }
    }
  }
  co_return chunkIds;
}

CoTryTask<std::vector<std::vector<VerifyWorker::Meta>>>
VerifyWorker::getAllChunkMetas(const Job &job, TargetPtr &target, const std::set<ChunkId> &chunkIds) {
  auto recordGuard = getAllChunkMetasRecorder.record(job.tag);

  // 1. lock all chunks.
  auto [baton, lockGuards] =
      co_await target->storageTarget->lockChunks(chunkIds, job.isVerify() ? "verify_get_meta" : "resync_get_meta");

  // 2. get meta info of all replicas.
  // this phase will block the update operation of the chunks.
  const auto batchSize = chunkIds.size();
  std::vector<std::vector<Meta>> allChunkMetas{batchSize};
  std::vector<CoTryTask<std::vector<Meta>>> batch;
  batch.reserve(job.addresses.size());
  for (auto &address : job.addresses) {
    batch.push_back(getChunkMetas(job, chunkIds, address));
  }
  auto results = co_await folly::coro::collectAllRange(std::move(batch));
  for (auto &chunkMetasResult : results) {
    if (UNLIKELY(chunkMetasResult.hasError())) {
      recordGuard.reportWithCode(chunkMetasResult.error().code());
      CO_RETURN_ERROR(chunkMetasResult);
    }
    auto i = 0ul;
    for (auto &chunkMeta : *chunkMetasResult) {
      allChunkMetas[i++].push_back(chunkMeta);
    }
  }

  recordGuard.succ();
  co_return allChunkMetas;
}

CoTryTask<std::vector<VerifyWorker::Meta>> VerifyWorker::getChunkMetas(const Job &job,
                                                                       const std::set<ChunkId> &chunkIds,
                                                                       net::AddressList address) {
  auto recordGuard = getChunkMetasRecorder.record(job.tag);

  std::vector<ReadIO> payloads;
  payloads.reserve(chunkIds.size());
  for (auto &chunkId : chunkIds) {
    payloads.emplace_back(ReadIO{0, 64_MB, GlobalKey{job.vChainId, chunkId}});
  }

  BatchReadReq req{.payloads = std::move(payloads)};
  req.userInfo.uid = kVerifyWorkerUid;
  BITFLAGS_SET(req.featureFlags, FeatureFlags::BYPASS_RDMAXMIT);
  if (job.isVerify()) {
    BITFLAGS_SET(req.featureFlags, FeatureFlags::FORCE_VERIFY_CHECKSUM);
  } else {
    BITFLAGS_SET(req.featureFlags, FeatureFlags::BYPASS_DISKIO);
    BITFLAGS_SET(req.featureFlags, FeatureFlags::IGNORE_TARGET_STATE);
  }
  req.checksumType = ChecksumType::CRC32C;

  auto batchReadResult = co_await components_.messenger.batchRead(address, req);
  if (UNLIKELY(batchReadResult.hasError())) {
    XLOGF(ERR, "{} get chunk metas {} failed: {}", job, address, batchReadResult.error());
    recordGuard.reportWithCode(batchReadResult.error().code());
    co_return makeError(std::move(batchReadResult.error()));
  }

  std::vector<Meta> metas;
  metas.reserve(chunkIds.size());
  for (auto &result : batchReadResult->results) {
    auto code = result.lengthInfo ? 0 : result.lengthInfo.error().code();
    if (code == 0) {
      metas.push_back(Meta{.hasChunk = true,
                           .checksumMismatched = false,
                           .chunkLen = result.chunkTotalLen,
                           .updateVer = result.updateVer,
                           .commitVer = result.commitVer,
                           .chainVer = result.commitChainVer,
                           .checksum = result.checksum,
                           .etag = result.etag});
    } else if (code == StorageCode::kChunkMetadataNotFound) {
      metas.emplace_back();
    } else if (code == StorageCode::kChecksumMismatch) {
      metas.push_back(Meta{.hasChunk = true, .checksumMismatched = true});
    } else {
      XLOGF(ERR, "{} get chunk metas {} failed: {}", job, address, result.lengthInfo.error());
      recordGuard.reportWithCode(result.lengthInfo.error().code());
      co_return result.lengthInfo;
    }
  }

  recordGuard.succ();
  co_return std::move(metas);
}

CoTryTask<Void> VerifyWorker::forward(const TargetPtr &target,
                                      const ClientId &clientId,
                                      ChunkId chunkId,
                                      UpdateType updateType) {
  co_return co_await components_.reliableForwarding.retryResyncChunk(*target, stopping_, [&] {
    return forwardOnce(target, clientId, chunkId, updateType);
  });
}

CoTryTask<void> VerifyWorker::forwardOnce(const TargetPtr &target,
                                          const ClientId &clientId,
                                          ChunkId chunkId,
                                          UpdateType updateType) {
  folly::coro::Baton baton;
  auto lockGuard = target->storageTarget->lockChunk(baton, chunkId, "sync");
  if (!lockGuard.locked()) {
    XLOGF(WARNING, "target {} chunk {} wait lock, current tag: {}", *target, chunkId, lockGuard.currentTag());
    co_await lockGuard.lock();
  }

  auto chunkResult = target->storageTarget->queryChunk(chunkId);
  auto chunkSize = 512_KB;
  if (chunkResult) {
    // chunk exists.
    if (updateType == UpdateType::REMOVE && chunkResult->recycleState == RecycleState::NORMAL) {
      XLOGF(WARNING, "target {} chunk {} has been updated, skip remove", *target, chunkId);
      co_return Void{};
    }
    chunkSize = chunkResult->innerFileId.chunkSize;  // use latest chunk size.
  } else if (chunkResult.error().code() == StorageCode::kChunkMetadataNotFound) {
    // chunk does not exist.
    if (updateType == UpdateType::WRITE) {
      XLOGF(WARNING, "target {} chunk {} has been removed, skip updated", *target, chunkId);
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

CoTryTask<Void> VerifyWorker::sendSyncDone(const Job &job) {
  SyncDoneReq syncDoneReq;
  syncDoneReq.vChainId = job.vChainId;

  auto syncDoneResult = co_await components_.syncMessenger.syncDone(job.successorAddr, syncDoneReq);
  if (UNLIKELY(!syncDoneResult)) {
    auto msg = fmt::format("{} sync done failed: {}", job, syncDoneResult.error());
    XLOG(ERR, msg);
    co_return makeError(StorageCode::kSyncSendDoneFailed, std::move(msg));
  }
  if (UNLIKELY(!syncDoneResult->result.lengthInfo)) {
    auto msg = fmt::format("{} sync done request failed: {}", job, syncDoneResult->result.lengthInfo.error());
    XLOG(ERR, msg);
    co_return makeError(StorageCode::kSyncSendDoneFailed, std::move(msg));
  }
  XLOGF(INFO, "{} send sync done {}", job, job.successorAddr);
  co_return Void{};
}

Result<TargetPtr> VerifyWorker::checkChainVer(const Job &job) {
  if (job.isVerify() && !config_.enable_verify()) {
    auto msg = fmt::format("{} is disabled by config!", job);
    XLOG(ERR, msg);
    return makeError(StatusCode::kInterrupted, std::move(msg));
  }
  auto targetResult = components_.targetMap.getByChainId(job.vChainId);
  if (UNLIKELY(!targetResult)) {
    auto msg = fmt::format("{} get target failed: {}", job, targetResult.error());
    XLOG(ERR, msg);
    return makeError(StorageClientCode::kRoutingVersionMismatch, std::move(msg));
  }
  return targetResult.value();
}

CoTryTask<Void> VerifyWorker::waitBatchForward(const Job &job, std::vector<CoTryTask<Void>> &batch) {
  auto recordGuard = waitBatchForwardRecorder.record(job.tag);
  SCOPE_EXIT { batch.clear(); };
  auto results = co_await folly::coro::collectAllRange(std::move(batch));
  for (auto &result : results) {
    if (UNLIKELY(!result)) {
      XLOGF(ERR, "{} forward write failed {}", job, result.error());
      recordGuard.reportWithCode(result.error().code());
      CO_RETURN_ERROR(result);
    }
  }
  recordGuard.succ();
  co_return Void{};
}

}  // namespace hf3fs::storage
