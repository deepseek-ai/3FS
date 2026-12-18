#include "FuseClients.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <folly/Random.h>
#include <folly/ScopeGuard.h>
#include <folly/executors/IOThreadPoolExecutor.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/ViaIfAsync.h>
#include <folly/functional/Partial.h>
#include <folly/logging/xlog.h>
#include <folly/system/ThreadName.h>
#include <memory>
#include <shared_mutex>
#include <thread>
#include <utility>

#include "common/app/ApplicationBase.h"
#include "common/monitor/Recorder.h"
#include "common/utils/BackgroundRunner.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Duration.h"
#include "common/utils/FileUtils.h"
#include "common/utils/IsolatedCancellation.h"
#include "common/utils/SysResource.h"
#include "fbs/meta/Common.h"
#include "fbs/mgmtd/Rpc.h"
#include "fuse/FuseNotify.h"
#include "fuse/virt/BlobDeleteNode.h"
#include "fuse/virt/BlobPutDirNode.h"
#include "fuse/virt/VirtTree.h"
#include "fuse_lowlevel.h"
#include "stubs/MetaService/MetaServiceStub.h"
#include "stubs/common/RealStubFactory.h"
#include "stubs/mgmtd/MgmtdServiceStub.h"

namespace hf3fs::fuse {
namespace {
monitor::ValueRecorder dirtyInodesCnt("fuse.dirty_inodes");
// The implementation is fixed at startup; keep reporting it on every collection.
monitor::ValueRecorder storageClientType("fuse.storage_client_type", std::nullopt, false);

Result<Void> establishClientSession(client::IMgmtdClientForClient &mgmtdClient) {
  return folly::coro::blockingWait([&]() -> CoTryTask<void> {
    auto retryInterval = std::chrono::milliseconds(10);
    constexpr auto maxRetryInterval = std::chrono::milliseconds(1000);
    Result<Void> res = Void{};
    for (int i = 0; i < 40; ++i) {
      res = co_await mgmtdClient.extendClientSession();
      if (res) break;
      XLOGF(CRITICAL, "Try to establish client session failed: {}\nretryCount: {}", res.error(), i);
      co_await folly::coro::sleep(retryInterval);
      retryInterval = std::min(2 * retryInterval, maxRetryInterval);
    }
    co_return res;
  }());
}
}  // namespace

FuseClients::FuseClients()
    : blobTable(64 * 1024, notify_inval_inode) {}

FuseClients::~FuseClients() { stop(); }

Result<Void> FuseClients::init(const flat::AppInfo &appInfo,
                               const String &mountPoint,
                               const String &tokenFile,
                               FuseConfig &fuseConfig) {
  config = &fuseConfig;
  RETURN_ON_ERROR(rootUserMapping.init());
  if (fuseConfig.metadata_observer().enable()) {
    metadataRequestObserver.emplace(fuseConfig.metadata_observer().max_keys_per_shard_bucket());
  } else {
    metadataRequestObserver.reset();
  }

  fuseMount = appInfo.clusterId;
  XLOGF_IF(FATAL,
           fuseMount.size() >= 32,
           "FUSE only support mount name shorter than 32 characters, but {} got.",
           fuseMount);

  fuseMountpoint = Path(mountPoint).lexically_normal();

  if (fuseConfig.remount_prefix()) {
    fuseRemountPref = Path(*fuseConfig.remount_prefix()).lexically_normal();
  }

  if (const char *env_p = std::getenv("HF3FS_FUSE_TOKEN")) {
    XLOGF(INFO, "Use token from env var");
    fuseToken = std::string(env_p);
  } else {
    XLOGF(INFO, "Use token from config");
    auto tokenRes = loadFile(tokenFile);
    RETURN_ON_ERROR(tokenRes);
    fuseToken = folly::trimWhitespace(*tokenRes);
  }
  // attrTimeout = fuseConfig.attr_timeout();
  // entryTimeout = fuseConfig.entry_timeout();
  // negativeTimeout = fuseConfig.negative_timeout();
  // symlinkTimeout = fuseConfig.symlink_timeout();
  //  enableReadCache = fuseConfig.enable_read_cache();
  enableWritebackCache = fuseConfig.enable_writeback_cache();
  enableParallelDirops = fuseConfig.enable_parallel_dirops();
  enableAtomicOTrunc = fuseConfig.enable_atomic_o_trunc();
  //  readonly = fuseConfig.readonly();
  memsetBeforeRead = fuseConfig.memset_before_read();
  maxIdleThreads = fuseConfig.max_idle_threads();
  cloneFd = fuseConfig.clone_fd();
  int logicalCores = std::thread::hardware_concurrency();
  if (logicalCores != 0) {
    maxThreads = std::min(fuseConfig.max_threads(), (logicalCores + 1) / 2);
  } else {
    maxThreads = fuseConfig.max_threads();
  }
  bufPool = net::RDMABufPool::create(fuseConfig.io_bufs().max_buf_size(), fuseConfig.sharedPoolSize());
  writeBufPool = net::RDMABufPool::create(fuseConfig.io_bufs().max_buf_size(), fuseConfig.io_bufs().write_pool_size());
  writePoolWaitLimit = std::make_unique<folly::fibers::Semaphore>(maxThreads / 2);

  iovs.init(fuseRemountPref.value_or(fuseMountpoint), fuseConfig.iov_limit());
  iors.init(fuseConfig.iov_limit());
  userConfig.init(fuseConfig);

  if (!client) {
    client = std::make_unique<net::Client>(fuseConfig.client(), "Cli", fuseConfig.async_fuse_executor_shards(), true);
    RETURN_ON_ERROR(client->start());
  }
  auto ctxCreator = [this](net::AddressList addr) { return client->serdeCtx(std::move(addr)); };
  if (!mgmtdClient) {
    mgmtdClient = std::make_shared<client::MgmtdClientForClient>(
        appInfo.clusterId,
        std::make_unique<stubs::RealStubFactory<mgmtd::MgmtdServiceStub>>(ctxCreator),
        fuseConfig.mgmtd());
  }

  auto physicalHostnameRes = SysResource::hostname(/*physicalMachineName=*/true);
  RETURN_ON_ERROR(physicalHostnameRes);

  auto containerHostnameRes = SysResource::hostname(/*physicalMachineName=*/false);
  RETURN_ON_ERROR(containerHostnameRes);

  auto clientId = ClientId::random(*physicalHostnameRes);

  mgmtdClient->setClientSessionPayload({clientId.uuid.toHexString(),
                                        flat::NodeType::FUSE,
                                        flat::ClientSessionData::create(
                                            /*universalId=*/*physicalHostnameRes,
                                            /*description=*/fmt::format("fuse: {}", *containerHostnameRes),
                                            appInfo.serviceGroups,
                                            appInfo.releaseVersion),
                                        // TODO: use real user info
                                        flat::UserInfo{}});

  mgmtdClient->setConfigListener(ApplicationBase::updateConfig);

  folly::coro::blockingWait(mgmtdClient->start(&client->tpg().bgThreadPool().randomPick()));
  folly::coro::blockingWait(mgmtdClient->refreshRoutingInfo(/*force=*/false, "fuse_startup"));
  RETURN_ON_ERROR(establishClientSession(*mgmtdClient));

  storageClient = storage::client::StorageClient::create(clientId,
                                                         fuseConfig.storage(),
                                                         *mgmtdClient,
                                                         &client->tpg().bgThreadPool().randomPick());

  if (storageClient) {
    storageClientType.set(
        1,
        monitor::TagSet{
            {monitor::TagKey::kTag, std::string(magic_enum::enum_name(fuseConfig.storage().implementation_type()))}});
  }

  // bufPool funds put commit staging.
  blobDir = std::make_shared<blobdir::BlobDirectory>(storageClient,
                                                     bufPool,
                                                     fuseConfig.blob_dir().remove_chunks_batch_size(),
                                                     fuseConfig.blob_dir().list_batch_size());

  auto metaClientResult =
      meta::client::MetaClientImpl::create(clientId,
                                           fuseConfig.meta(),
                                           mgmtdClient,
                                           storageClient,
                                           true /* dynStripe */,
                                           [this](const flat::UserInfo &user) { return userConfig.readonly(user); });
  RETURN_ON_ERROR(metaClientResult);
  metaClient = std::move(*metaClientResult);

  iojq = std::make_unique<BoundedQueue<IoRingJob>>(fuseConfig.io_jobq_size());

  jitter = fuseConfig.submit_wait_jitter();
  //  maxJobs = fuseConfig.max_jobs_per_ioring();

  auto &tp = client->tpg().bgThreadPool();
  auto coros = fuseConfig.batch_io_coros();
  ioWorkerFutures.reserve(coros);
  XLOGF(INFO,
        "Starting {} IO ring workers on {} client BG executors ({} threads)",
        coros,
        tp.size(),
        tp.getPoolStats().threadCount);
  for (int i = 0; i < coros; ++i) {
    auto exec = &tp.get(i % tp.size());
    ioWorkerFutures.push_back(
        co_withCancellation(cancelIos.getToken(), withIsolatedCancellation(ioRingWorker(i))).scheduleOn(exec).start());
  }

  RETURN_ON_ERROR(doorbells.init());
  ioWatches.emplace_back(folly::partial(&FuseClients::watch, this));
  ioWatches.emplace_back(folly::partial(&FuseClients::watchDoorbells, this));

  periodicSyncWorker = std::make_unique<CoroutinesPool<InodeId>>(config->periodic_sync().worker());
  periodicSyncWorker->start(folly::partial(&FuseClients::periodicSync, this), tp);

  periodicSyncRunner = std::make_unique<BackgroundRunner>(&tp.pickNextFree());
  periodicSyncRunner->start("PeriodSync", folly::partial(&FuseClients::periodicSyncScan, this), [&]() {
    return config->periodic_sync().interval() * folly::Random::randDouble(0.7, 1.3);
  });
  periodicSyncRunner->start("ReadSessions", folly::partial(&FuseClients::reportReadSessions, this), [this]() {
    // Capped so the longest gap at the largest interval stays within the protection budget.
    return std::min<Duration>(config->read_sessions().report_interval() * folly::Random::randDouble(0.7, 1.3), 2_min);
  });

  if (metadataRequestObserver) {
    periodicSyncRunner->start("MetadataObserverExpire",
                              folly::partial(&FuseClients::expireMetadataObservation, this),
                              [] { return 1_s; });
  }

  auto updateSuffixes = [this, &fuseConfig] {
    auto index = sessionlessSuffixes.wlock();
    *index = SessionlessSuffixes(fuseConfig.sessionless_write().suffixes());
  };
  onFuseConfigUpdated = fuseConfig.addCallbackGuard([&fuseConfig = fuseConfig, this, updateSuffixes] {
    updateSuffixes();
    // attrTimeout = fuseConfig.attr_timeout();
    // entryTimeout = fuseConfig.entry_timeout();
    // negativeTimeout = fuseConfig.negative_timeout();
    // symlinkTimeout = fuseConfig.symlink_timeout();
    //    readonly = fuseConfig.readonly();
    //    enableReadCache = fuseConfig.enable_read_cache();
    memsetBeforeRead = fuseConfig.memset_before_read();
    jitter = std::chrono::duration_cast<std::chrono::nanoseconds>(fuseConfig.submit_wait_jitter());
    blobDir->setBatchSizes(fuseConfig.blob_dir().remove_chunks_batch_size(), fuseConfig.blob_dir().list_batch_size());
    warnIfBlobDirInactive();
    //    maxJobs = fuseConfig.max_jobs_per_ioring();
  });

  updateSuffixes();
  notifier.start(fuseConfig.notify_inval_threads());

  return Void{};
}

void FuseClients::stopFuseNotifications() {
  if (periodicSyncRunner) {
    folly::coro::blockingWait(periodicSyncRunner->stopAll());
    periodicSyncRunner.reset();
  }
  if (periodicSyncWorker) {
    periodicSyncWorker->stopAndJoin();
    periodicSyncWorker.reset();
  }
  notifier.close();
}

void FuseClients::stop() {
  stopFuseNotifications();
  if (onFuseConfigUpdated) {
    onFuseConfigUpdated.reset();
  }
  userConfig.stop();

  XLOGF(INFO, "Stopping {} IO watcher threads", ioWatches.size());
  for (auto &t : ioWatches) {
    t.request_stop();
  }

  XLOGF(INFO, "Joining IO watcher threads");
  for (size_t i = 0; i < ioWatches.size(); ++i) {
    if (ioWatches[i].joinable()) {
      XLOGF(INFO, "Joining IO watcher thread #{}", i);
      ioWatches[i].join();
    }
  }

  ioWatches.clear();
  XLOGF(INFO, "IO watcher threads stopped");

  XLOGF(INFO, "Requesting cancellation for IO workers");
  cancelIos.requestCancellation();
  for (size_t i = 0; i < ioWorkerFutures.size(); ++i) {
    XLOGF(INFO, "Waiting for IO worker #{}", i);
    std::move(ioWorkerFutures[i]).wait();
  }

  ioWorkerFutures.clear();
  XLOGF(INFO, "IO workers stopped");

  // Clear all IOV and IoRing entries before tearing down clients.
  // The ShmBuf custom deleters reference function-local static monitor recorders
  // in IovTable::addIov(). If we let these tables be destroyed implicitly during
  // exit-time static destruction, those recorders may already be destroyed, causing
  // use-after-free. By clearing here, deleters run while recorders are still alive.
  // IoRings also hold shared_ptr<ShmBuf> (via IoRing::shm_), so they must be
  // cleared too.
  if (iors.ioRings) {
    auto n = iors.ioRings->slots.nextAvail.load();
    for (int i = 0; i < n; ++i) {
      iors.rmIoRing(i);
    }
  }
  if (iovs.iovs) {
    auto n = iovs.iovs->slots.nextAvail.load();
    for (int i = 0; i < n; ++i) {
      iovs.iovs->table[i].store(std::shared_ptr<lib::ShmBuf>());
    }
  }

  blobDir.reset();  // before the storage client it wraps

  if (metaClient) {
    metaClient->stop();
    metaClient.reset();
  }
  if (storageClient) {
    storageClient->stop();
    storageClient.reset();
  }
  if (mgmtdClient) {
    folly::coro::blockingWait(mgmtdClient->stop());
    mgmtdClient.reset();
  }
  if (client) {
    client->stopAndJoin();
    client.reset();
  }
}

CoTask<void> FuseClients::ioRingWorker(int i) {
  XLOGF(DBG, "io worker #{} started", i);

  IoRingProcessState processState;

  while (true) {
    auto res = co_await folly::coro::co_awaitTry([this, &processState]() -> CoTask<void> {
      auto job = co_await iojq->co_dequeue();

      XLOGF(DBG, "got io job {} spt {} to proc {}", (void *)job.ior.get(), job.sqeProcTail, job.size());

      static monitor::LatencyRecorder ioJobQueueLatency("fuse_io.job_queue_latency");
      ioJobQueueLatency.addSample(SteadyClock::now() - job.createTime);

      // for (int i = 0; i < 4; ++i) {
      //   XLOGF(DBG, "sqe #{} {}", i, ior->sqeSection[i]);
      // }

      while (true) {
        job.ior->startJob(job, config->io_job_extend_cap(), config->io_job_extend_max_bytes());
        if (config->io_job_merge_min_backlog() > 0 && job.ior->hasUnclaimedSqes()) {
          // the watcher may have held this ring while the job was queued, claim what wasn't folded in
          sem_post(iors.sem.get());
        }
        XLOGF(DBG, "to do io job {} spt {} to proc {}", (void *)job.ior.get(), job.sqeProcTail, job.size());
        auto lookupFiles = [this](std::vector<std::shared_ptr<RcInode>> &ins,
                                  const IoArgs *args,
                                  const IoSqe *sqes,
                                  int sqec) -> CoTask<void> {
          auto lastIid = 0ull;

          auto lock = co_await inodesMutex.co_scoped_lock_shared();
          for (int i = 0; i < sqec; ++i) {
            auto idn = args[sqes[i].index].fileIid;
            if (i && idn == lastIid) {
              ins.emplace_back(ins.back());
              continue;
            }

            lastIid = idn;
            auto iid = meta::InodeId(idn);
            auto it = inodes.find(iid);
            ins.push_back(it == inodes.end() ? (std::shared_ptr<RcInode>()) : it->second);
          }
        };
        auto lookupBufs =
            [this](std::vector<Result<lib::ShmBufForIO>> &bufs, const IoArgs *args, const IoSqe *sqe, int sqec) {
              XLOGF(DBG, "bufs size {} args {} sqec {}", bufs.size(), (void *)args, sqec);

              auto lastId = Uuid::zero();
              std::shared_ptr<lib::ShmBuf> lastShm;

              std::shared_lock lock(iovs.shmLock);
              for (int i = 0; i < sqec; ++i) {
                auto &arg = args[sqe[i].index];
                Uuid id;
                memcpy(id.data, arg.bufId, sizeof(id.data));

                std::shared_ptr<lib::ShmBuf> shm;
                if (i && id == lastId) {
                  shm = lastShm;
                  XLOGF(DBG,
                        "i {} id {} last id {} last shm {}",
                        i,
                        id.toHexString(),
                        lastId.toHexString(),
                        (void *)lastShm.get(),
                        (void *)shm.get());
                } else {
                  auto it = iovs.shmsById.find(id);
                  if (it == iovs.shmsById.end()) {
                    bufs.emplace_back(makeError(StatusCode::kInvalidArg, "buf id not found"));
                    XLOGF(DBG, "buf id not found");
                    continue;
                  }

                  auto iovd = it->second;
                  shm = iovs.iovs->table[iovd].load();
                  XLOGF(DBG, "id {} iovd {} shm ptr {}", id.toHexString(), iovd, (void *)shm.get());
                  if (!shm) {
                    bufs.emplace_back(makeError(StatusCode::kInvalidArg, "buf id not found"));
                    XLOGF(DBG, "buf id not found");
                    continue;
                  } else if (shm->size < arg.bufOff + arg.getIoLen()) {
                    bufs.emplace_back(makeError(StatusCode::kInvalidArg, "invalid buf off and/or io len"));
                    XLOGF(DBG, "invalid buf off and/or io len");
                    continue;
                  }

                  lastId = id;
                  lastShm = shm;

                  XLOGF(DBG, "last id {} last shm {}", lastId.toHexString(), (void *)lastShm.get());
                }

                XLOGF(DBG, "shm buf #{} ptr {} buf off {}", i, (void *)shm.get(), arg.bufOff);
                bufs.emplace_back(lib::ShmBufForIO(std::move(shm), arg.bufOff));
              }
            };

        co_await job.ior->process(job,
                                  processState,
                                  *storageClient,
                                  config->storage_io(),
                                  userConfig,
                                  std::move(lookupFiles),
                                  std::move(lookupBufs));

        if (iojq->full()) {
          sem_post(iors.sem.get());  // wake the watcher
        } else if (job.ior->hasUnclaimedSqes()) {
          auto jobs = job.ior->jobsToProc(1, 0, 0, shouldMergeJobs());
          if (!jobs.empty()) {
            job = std::move(jobs.front());
            if (!iojq->try_enqueue(std::move(job))) {
              XLOGF(DBG,
                    "failed to enqueue, loop again with job {} spt {} to proc {}",
                    (void *)job.ior.get(),
                    job.sqeProcTail,
                    job.size());
              continue;
            }
          }
        }

        break;
      }
    }());
    if (UNLIKELY(res.hasException())) {
      if (res.hasException<OperationCancelled>()) {
        XLOGF(INFO, "io worker #{} cancelled", i);
        break;
      } else {
        XLOGF(FATAL, "got exception in io worker #{}", i);
      }
    }
  }
}

bool FuseClients::scanIoRings() {
  auto found = false;
  auto gotJobs = false;
  do {
    gotJobs = false;

    auto n = iors.ioRings->slots.nextAvail.load();
    for (int i = 0; i < n; ++i) {
      auto ior = iors.ioRings->table[i].load();

      if (ior && ior->hasUnclaimedSqes()) {
        auto jobs = ior->jobsToProc(config->max_jobs_per_ioring(),
                                    config->io_ring_max_outstanding_jobs(),
                                    config->io_ring_min_claim_ios(),
                                    shouldMergeJobs());
        for (auto &&job : jobs) {
          XLOGF(DBG, "got io job {} spt {} to proc {}, enqueuing", (void *)ior.get(), job.sqeProcTail, job.size());
          gotJobs = true;
          iojq->enqueue(std::move(job));
        }
      }
    }
    found |= gotJobs;
  } while (gotJobs);  // loop till we found no more jobs and then block in the next iter
  return found;
}

// A second watcher for rings registered by fd, which ring their pipes instead
// of the submit semaphore; jobsToProc() already runs concurrently from the IO
// workers. A ring of a doorbell is worth what a post of the semaphore is, one
// scan round. Clients that ring faster than the rounds run thus keep this thread
// scanning, as they keep the semaphore watcher: with one round per wakeup it
// drained every doorbell before each round and slept whenever it found them
// silent, and the IOs submitted meanwhile waited for it. The rounds owed after
// a wakeup are capped so that a burst cannot keep the thread spinning long
// after it, as a backlog of semaphore posts does.
void FuseClients::watchDoorbells(std::stop_token stop) {
  static constexpr size_t kMaxRoundsPerWakeup = 1024;

  folly::setThreadName("IoDoorbell");
  std::stop_callback onStop(stop, [this] { doorbells.wake(); });
  while (!stop.stop_requested()) {
    auto rounds = std::min(doorbells.wait(-1), kMaxRoundsPerWakeup);
    for (; rounds > 0 && !stop.stop_requested(); --rounds) {
      scanIoRings();
    }
  }
}

void FuseClients::watch(std::stop_token stop) {
  folly::setThreadName("IoWatch");
  XLOGF(DBG, "io watch thread started");

  static monitor::CountRecorder spinGotJobs("fuse_io.spin_got_jobs");
  auto lastActive = std::chrono::steady_clock::now();
  while (!stop.stop_requested()) {
    auto spinUs = config->io_watch_spin_us();
    auto spinning = spinUs > 0 && std::chrono::steady_clock::now() - lastActive <= std::chrono::microseconds(spinUs);
    if (!spinning) {
      struct timespec ts;
      if (clock_gettime(CLOCK_REALTIME, &ts) < 0) {
        continue;
      }

      auto nsec = ts.tv_nsec + jitter.load().count();
      ts.tv_nsec = nsec % 1000000000;
      ts.tv_sec += nsec / 1000000000;
      if (sem_timedwait(iors.sem.get(), &ts) < 0 && errno == ETIMEDOUT) {
        continue;
      }
    }

    XLOGF(DBG, "to look for io jobs");

    auto found = scanIoRings();

    if (spinning) {
      // sqes found by polling are announced via the semaphore as usual; drain it so
      // the posts don't accumulate and cause redundant scan rounds once we go back
      // to blocking. a post consumed just before its sqe is visible only delays the
      // scan to the next poll round or, at worst, the submit_wait_jitter timeout.
      while (sem_trywait(iors.sem.get()) == 0) {
      }
      if (found) {
        spinGotJobs.addSample(1);
      }
    }
    if (found) {
      lastActive = std::chrono::steady_clock::now();
    }
  }
}

CoTask<void> FuseClients::expireMetadataObservation() {
  metadataObserverMemoryBytes.set(metadataRequestObserver->expire());
  co_return;
}

CoTask<void> FuseClients::reportReadSessions() {
  static const auto mountName = fuseRemountPref.value_or(fuseMountpoint).native();
  static monitor::ValueRecorder readSessionInodes("fuse.read_session_inodes",
                                                  monitor::TagSet{{monitor::TagKey::kMountName, mountName}},
                                                  false,
                                                  true);
  static monitor::ValueRecorder readSessionPeakInodes("fuse.read_session_peak_inodes",
                                                      monitor::TagSet{{monitor::TagKey::kMountName, mountName}},
                                                      false,
                                                      true);
  readSessionInodes.set(readSessions.openInodes());
  auto inodes = readSessions.snapshot(config->read_sessions().min_open_age());
  readSessionPeakInodes.set(readSessions.peakInodes());
  if (!config->read_sessions().enable()) co_return;

  // Recheck each batch against live handles after earlier batches have finished.
  // MetaClient keeps this new observation time unchanged throughout its retries.
  auto result = co_await metaClient->reportReadSessions(std::move(inodes),
                                                        [this](auto &batch) { return readSessions.resample(batch); });
  if (result.hasError()) {
    XLOGF_EVERY_MS(WARN, 5000, "Failed to report FUSE read sessions: {}", result.error());
  }
}

CoTask<void> FuseClients::periodicSyncScan() {
  // Failed closes are retried even with periodic sync disabled. In read-only mode, the worker
  // drops pending ownership without flushing data, so forgotten inodes can still be released.
  auto pending = *co_await pendingCommits.coLock();
  if (config->readonly() || !config->periodic_sync().enable()) {
    for (auto inode : pending) {
      co_await periodicSyncWorker->enqueue(inode);
    }
    co_return;
  }

  XLOGF(INFO, "periodicSyncScan run");
  std::set<InodeId> dirty;
  {
    auto guard = co_await dirtyInodes.coLock();
    auto limit = config->periodic_sync().limit();
    dirtyInodesCnt.set(guard->size());
    if (guard->size() <= limit) {
      dirty = std::exchange(*guard, {});
    } else {
      XLOGF(WARN, "dirty inodes {} > limit {}", guard->size(), limit);
      auto iter = guard->find(lastSynced);
      while (dirty.size() < limit) {
        if (iter == guard->end()) {
          iter = guard->begin();
          XLOGF_IF(FATAL, iter == guard->end(), "iter == guard->end() shouldn't happen");
        } else {
          auto inode = *iter;
          lastSynced = inode;
          iter = guard->erase(iter);
          dirty.insert(inode);
        }
      }
    }
  }

  dirty.insert(pending.begin(), pending.end());
  for (auto inode : dirty) {
    co_await periodicSyncWorker->enqueue(inode);
  }

  co_return;
}

void FuseClients::warnIfBlobDirInactive() const {
  if (!config || !config->blob_dir().enable() || !fuseCapabilitiesNegotiated.load(std::memory_order_acquire)) {
    return;
  }
  XLOGF_IF(WARN,
           !atomicOTruncEnabled.load(std::memory_order_relaxed),
           "blob_dir.enable is on but ATOMIC_O_TRUNC is unavailable; blob directory support stays off; "
           "remount with ATOMIC_O_TRUNC enabled");
  XLOGF_IF(WARN,
           writebackCacheEnabled.load(std::memory_order_relaxed),
           "blob_dir.enable is incompatible with negotiated writeback cache; blob directory support stays off; "
           "remount with enable_writeback_cache=false");
}

void FuseClients::updateBlobDirAcl(const meta::Inode &dir, SteadyTime requestedAt) {
  if (!dir.isBlobDir()) {
    return;
  }
  // Attr-only invalidation (offset=-1) takes no directory i_rwsem in Linux
  // 5.15. Private sessions keep their CREATE-time attributes and authority.
  auto &tree = virtTree();
  for (auto *node : {tree.blobAtomicPut.get(), tree.blobDelete.get()}) {
    auto *portal = static_cast<BlobPortalDirNode *>(node);
    if (portal->updateAcl(dir, requestedAt)) {
      notify_inval_inode(portal->vino(dir.id));
    }
  }
}

CoTryTask<std::optional<blobdir::BlobDirectory::BlobAttr>> FuseClients::statBlobAttrs(const flat::UserInfo &ui,
                                                                                      const BlobNameEntry &entry) {
  const auto before = blobTable.observation();
  auto attr = co_await blobDir->statBlob(ui, entry.dirId, entry.layout, entry.name);
  CO_RETURN_ON_ERROR(attr);
  blobTable.observe(entry.dirId, entry.name, *attr, before);
  co_return attr;
}

CoTryTask<BlobAttrs> FuseClients::getBlobAttrs(const BlobInode &inode, const flat::UserInfo &ui, bool revalidate) {
  auto attrs = blobTable.attrs(inode);
  // GETATTR relies on the kernel TTL. Open may reuse a positive hint, but an
  // absent hint must be checked again: another mount may have recreated the name
  // while the kernel still holds this vino, regardless of dentry notifications.
  if (attrs.publication == BlobInode::Publication::Normal && (revalidate || attrs.needsRefresh || !attrs.attr)) {
    auto observed = co_await statBlobAttrs(ui, *inode.entry);
    CO_RETURN_ON_ERROR(observed);
    if (!*observed) co_return makeError(MetaCode::kNotFound, "blob name deleted");
    attrs = blobTable.attrs(inode, *observed);
  }
  if (!attrs.attr) co_return makeError(MetaCode::kNotFound, "blob name deleted or private write revoked");
  co_return attrs;
}

CoTryTask<void> FuseClients::ensureBlobDirAlive(meta::InodeId dir, const flat::UserInfo &ui) {
  // Count checks that confirm a dead directory, not distinct directories.
  static monitor::CountRecorder dirDead("fuse.blob.dir_dead");

  // directory liveness, on demand: puts bypass meta, so a put session
  // starts and commits within a fresh confirmation window. A miss
  // re-stats by inode id: this checks existence, not the open-time ACL.
  // Errors only fail this operation; no session registry or broadcast.
  const auto maxAge = config->blob_dir().revalidate_interval();
  if (blobTable.dirFresh(dir, maxAge)) {
    co_return Void{};
  }
  const auto requestedAt = boottimeNow();
  const auto aclRequestedAt = SteadyClock::now();
  auto res = co_await metaClient->stat(ui, dir, std::nullopt, false);
  if (res.hasError()) {
    if (res.error().code() == MetaCode::kNotFound) {
      blobTable.invalidateDir(dir);
      dirDead.addSample(1);
      co_return makeError(MetaCode::kNotFound, "blob directory deleted");
    }
    co_return makeError(res.error());
  }
  updateBlobDirAcl(*res, aclRequestedAt);
  if (!blobTable.confirmDir(*res, requestedAt)) {
    dirDead.addSample(1);
    co_return makeError(MetaCode::kNotFound, "blob directory deleted or no longer a blob directory");
  }
  // A delayed success must not authorize a put with an already expired
  // observation. A zero interval disables cache reuse and forces each stat.
  if (maxAge > 0_s && boottimeNow() - requestedAt > maxAge) {
    co_return makeError(MetaCode::kOperationTimeout, "blob directory stat exceeded revalidation interval");
  }
  co_return Void{};
}

}  // namespace hf3fs::fuse
