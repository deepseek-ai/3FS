#include "IoRing.h"

#include <algorithm>
#include <folly/experimental/coro/Collect.h>
#include <optional>
#include <type_traits>
#include <utility>

#include "PioV.h"
#include "common/utils/UtcTime.h"
#include "fbs/meta/Schema.h"
#include "fuse/BlobUsrbio.h"
#include "fuse/FuseClients.h"
#include "fuse/FuseOps.h"
#include "lib/api/hf3fs_fuse_io.h"

namespace hf3fs::fuse {
CoTask<void> IoRing::process(
    const IoRingJob &job,
    IoRingProcessState &state,
    storage::client::StorageClient &storageClient,
    const storage::client::IoOptions &storageIo,
    UserConfig &userConfig,
    std::function<CoTask<void>(std::vector<std::shared_ptr<RcInode>> &, const std::vector<IoArgs> &)> &&lookupFiles,
    std::function<void(std::vector<Result<lib::ShmBufForIO>> &, const std::vector<IoArgs> &)> &&lookupBufs) {
  static monitor::LatencyRecorder overallLatency("fuse_io.piov.overall",
                                                 monitor::TagSet{{monitor::TagKey::kMountName, mountName}});
  static monitor::LatencyRecorder prepareLatency("fuse_io.piov.prepare",
                                                 monitor::TagSet{{monitor::TagKey::kMountName, mountName}});
  static monitor::LatencyRecorder submitLatency("fuse_io.piov.submit",
                                                monitor::TagSet{{monitor::TagKey::kMountName, mountName}});
  static monitor::LatencyRecorder completeLatency("fuse_io.piov.complete",
                                                  monitor::TagSet{{monitor::TagKey::kMountName, mountName}});
  static monitor::DistributionRecorder ioSizeDist("fuse_io.piov.io_size",
                                                  monitor::TagSet{{monitor::TagKey::kMountName, mountName}});
  static monitor::DistributionRecorder ioDepthDist("fuse_io.piov.io_depth",
                                                   monitor::TagSet{{monitor::TagKey::kMountName, mountName}});
  static monitor::DistributionRecorder totalBytesDist("fuse_io.piov.total_bytes",
                                                      monitor::TagSet{{monitor::TagKey::kMountName, mountName}});
  static monitor::DistributionRecorder distinctFilesDist("fuse_io.piov.distinct_files",
                                                         monitor::TagSet{{monitor::TagKey::kMountName, mountName}});
  static monitor::DistributionRecorder distinctBufsDist("fuse_io.piov.distinct_bufs",
                                                        monitor::TagSet{{monitor::TagKey::kMountName, mountName}});
  static monitor::CountRecorder bwCount("fuse_io.piov.bw", monitor::TagSet{{monitor::TagKey::kMountName, mountName}});
  static monitor::CountRecorder unauthorizedCount("fuse_io.piov.unauthorized",
                                                  monitor::TagSet{{monitor::TagKey::kMountName, mountName}});

  auto start = SteadyClock::now(), overallStart = start;
  std::string ioType = forRead_ ? "read" : "write";
  auto uids = std::to_string(userInfo_.uid.toUnderType());
  const monitor::TagSet ioTags{{monitor::TagKey::kIo, ioType}, {monitor::TagKey::kUid, uids}};

  auto &config = userConfig.getConfig(userInfo_);

  auto clearState = state.clearOnExit();
  const auto &sqes = job.sqes;
  auto toProc = job.size();
  auto spt = job.sqeProcTail;
  auto &res = state.res;
#ifdef FUSE_READ_ONLY
  if (!forRead_) {
    res.assign(toProc, static_cast<ssize_t>(-StatusCode::kReadOnlyMode));
  } else
#endif
      if (!forRead_ && userConfig.readonly(userInfo_)) {
    // Poll-backed rings still publish these error completions below.
    res.assign(toProc, static_cast<ssize_t>(-StatusCode::kReadOnlyMode));
  } else {
    res.assign(toProc, 0);

    XLOGF(DBG, "got io job {}", (void *)this);

    size_t iod = 0, totalBytes = 0;

    // Check and use the same copy of the args.
    auto &ioArgs = state.ioArgs;
    ioArgs.resize(toProc);
    for (int i = 0; i < toProc; ++i) {
      if (inRing(sqes[i].index)) {
        ioArgs[i] = ringSection[sqes[i].index];
      } else {
        res[i] = -static_cast<ssize_t>(StatusCode::kInvalidArg);
      }
    }

    auto &inodes = state.inodes;
    inodes.reserve(toProc);
    co_await lookupFiles(inodes, ioArgs);

    auto &bufs = state.bufs;
    bufs.reserve(toProc);
    lookupBufs(bufs, ioArgs);

    // IOs without args have looked up inode 0, which is the root.
    for (int i = 0; i < toProc; ++i) {
      if (res[i] < 0) {
        XLOGF_EVERY_MS(ERR, 1000, "ioring {} sqe index {} out of range, entries {}", name, sqes[i].index, entries);
        inodes[i].reset();
      }
    }

    InodeIoGate::WriteLocks writeLocks;
    if (!forRead_) {
      InodeIoGate::Gates gates;
      for (size_t i = 0; i < inodes.size(); ++i) {
        if (!inodes[i]) continue;
        auto id = InodeId(ioArgs[i].fileIid);
        if (std::none_of(gates.begin(), gates.end(), [&](const auto &entry) { return entry.first == id; })) {
          gates.emplace_back(id, &inodes[i]->ioGate);
        }
      }
      writeLocks = co_await InodeIoGate::lockWrites(std::move(gates));
    }
    // A missing ticket means preparation failed before any write could be
    // submitted. Such failures must not discard the inode's existing length hint.
    auto &writeTickets = state.writeTickets;
    if (!forRead_) {
      writeTickets.resize(toProc);
    }
    // Direct reads are replied up to the length sampled before storage (DirectReadState).
    // HF3FS_IOR_FORBID_READ_HOLES callers get the raw storage result instead.
    const auto zerofill = forRead_ && config.read_hole_zerofill() && !(flags & HF3FS_IOR_FORBID_READ_HOLES);
    auto &readSamples = state.readSamples;
    auto &slowReads = state.slowReads;
    if (zerofill) {
      readSamples.resize(toProc);
    }

    auto &inodeWithTimes = state.inodeWithTimes;
    inodeWithTimes.resize(inodes.size());
    for (auto i = 0u; i < inodes.size(); i++) {
      if (inodes[i]) {
        inodeWithTimes[i] = inodes[i]->inode.load();
      }
    }

    auto &piovArgsVec = state.piovArgsVec;
    piovArgsVec.reserve(toProc);
    std::vector<BlobUsrbioIo> blobIos;  // SQEs on blob control files, served by processBlobUsrbio
    std::vector<size_t> blobIdx;
    for (int i = 0; i < toProc; ++i) {
      auto idx = (spt + i) % entries;

      XLOGF(DBG, "to proc idx {} proc tail {} sqe {}", idx, spt, sqes[i].index);

      if (res[i] < 0) {
        continue;
      }

      const auto &args = ioArgs[i];

      XLOGF(DBG, "args {} buf off {}", (void *)&args, args.bufOff);

      ++iod;
      totalBytes += args.getIoLen();
      Uuid id;
      memcpy(id.data, args.bufId, sizeof(id.data));
      state.addDistinctIds(args.fileIid, id);

      ioSizeDist.addSample(args.getIoLen(), ioTags);

      const auto isBlob = isBlobUsrbio(args.fileIid);
      if (!isBlob && !inodes[i]) {
        res[i] = -static_cast<ssize_t>(MetaCode::kNotFile);
        continue;
      }

      if (!bufs[i]) {
        res[i] = -static_cast<ssize_t>(bufs[i].error().code());
        continue;
      }

      // The ring names the file and the buffer by id, the kernel has checked neither: the ring's
      // user must hold the file open for this IO and have registered the buffer itself.
      // A blob control file stands for its directory: processBlobUsrbio checks the user's
      // opens of it and the directory ACL per record.
      auto opened = isBlob || inodes[i]->userOpens.allows(userInfo_.uid, forRead_);
      if (!opened || bufs[i]->user() != userInfo_.uid) {
        unauthorizedCount.addSample(1, ioTags);
        XLOGF_EVERY_MS(
            WARN,
            1000,
            "usrbio ring {} of uid {}: unauthorized {} of inode {}, file open for it: {}, buffer of uid {}{}",
            name,
            userInfo_.uid,
            ioType,
            InodeId(args.fileIid),
            opened,
            bufs[i]->user(),
            config.usrbio_enforce_access() ? "" : " (not enforced)");
        if (config.usrbio_enforce_access()) {
          res[i] = -static_cast<ssize_t>(MetaCode::kNoPermission);
          continue;
        }
      }

      auto memh = co_await bufs[i]->memh(args.getIoLen());
      if (!memh) {
        res[i] = -static_cast<ssize_t>(memh.error().code());
        continue;
      } else if (!bufs[i]->ptr() || !*memh) {
        XLOGF(ERR, "{} is null when doing fuse io", *memh ? "buf ptr" : "memh");
        res[i] = -static_cast<ssize_t>(ClientAgentCode::kIovShmFail);
        continue;
      }

      if (isBlob) {
        blobIos.push_back(BlobUsrbioIo{args.fileIid, args.fileOff, bufs[i]->ptr(), args.getIoLen(), *memh});
        blobIdx.push_back(i);
        continue;
      }

      if (!forRead_) {
        auto beginWrite = co_await inodes[i]->beginWrite(userInfo_,
                                                         *AsyncFuse::getFuseClientsInstance().metaClient,
                                                         args.fileOff,
                                                         args.getIoLen());
        if (beginWrite.hasError()) {
          res[i] = -static_cast<ssize_t>(beginWrite.error().code());
          continue;
        }
        writeTickets[i] = std::move(*beginWrite);
      }

      IoRingProcessState::PiovArgs piovArgs;
      piovArgs.idx = i;
      piovArgs.off = args.fileOff;
      piovArgs.len = args.getIoLen();
      piovArgs.memh = *memh;
      if (zerofill) {
        readSamples[i] = inodes[i]->directRead.sample();
        if (readSamples[i].truncateSeq & 1) {
          // This mount's truncate is in progress: read under the IO gate below.
          slowReads.push_back(piovArgs);
          continue;
        }
      }
      piovArgsVec.push_back(piovArgs);
    }

    auto [distinctFileCount, distinctBufCount] = state.distinctCounts();
    // Run the IOs of piovArgsVec, again for those whose layout changed.
    auto runIos = [&]() -> CoTask<void> {
      while (!piovArgsVec.empty()) {
        // indexed by the original io index (piovArgs.idx / userCtx), which ranges over [0, toProc),
        // so it must be sized by res.size() rather than piovArgsVec.size() (the latter can be
        // smaller when some ios failed early or on layout-refresh retries).
        auto &hasChunkNotFound = state.hasChunkNotFound;
        hasChunkNotFound.assign(res.size(), false);
        lib::agent::PioV ioExec(storageClient, config.chunk_size_limit(), res, &hasChunkNotFound);
        for (auto &piovArgs : piovArgsVec) {
          res[piovArgs.idx] = 0;
          auto addRes = forRead_ ? ioExec.addRead(piovArgs.idx,
                                                  inodeWithTimes[piovArgs.idx]->inode,
                                                  piovArgs.off,
                                                  piovArgs.len,
                                                  bufs[piovArgs.idx]->ptr(),
                                                  *piovArgs.memh)
                                 : ioExec.addWrite(piovArgs.idx,
                                                   inodeWithTimes[piovArgs.idx]->inode,
                                                   piovArgs.off,
                                                   piovArgs.len,
                                                   bufs[piovArgs.idx]->ptr(),
                                                   *piovArgs.memh);
          if (!addRes) {
            res[piovArgs.idx] = -static_cast<ssize_t>(addRes.error().code());
          }
        }

        auto now = SteadyClock::now();
        prepareLatency.addSample(now - start, ioTags);
        start = now;

        ioDepthDist.addSample(iod, ioTags);
        totalBytesDist.addSample(totalBytes, ioTags);
        distinctFilesDist.addSample(distinctFileCount, ioTags);
        distinctBufsDist.addSample(distinctBufCount, ioTags);

        XLOGF(DBG, "to exec ios for job {}", (void *)this);

        auto execRes =
            co_await (forRead_ ? ioExec.executeRead(userInfo_,
                                                    state.prepareReadOptions(storageIo.read(),
                                                                             flags & HF3FS_IOR_ALLOW_READ_UNCOMMITTED))
                               : ioExec.executeWrite(userInfo_, storageIo.write()));

        XLOGF(DBG, "io executed for job {}", (void *)this);

        now = SteadyClock::now();
        submitLatency.addSample(now - start, ioTags);
        start = now;

        if (!execRes) {
          for (auto &r : res) {
            if (r >= 0) {
              r = -static_cast<ssize_t>(execRes.error().code());
            }
          }
        } else {
          ioExec.finishIo(!(flags & HF3FS_IOR_FORBID_READ_HOLES));
        }

        auto &piovArgsRetry = state.piovArgsRetry;
        piovArgsRetry.clear();
        if (forRead_) {
          for (auto &piovArgs : piovArgsVec) {
            auto layoutTimeout = config.migration_layout_timeout();
            if (hasChunkNotFound[piovArgs.idx] && layoutTimeout &&
                SteadyClock::now() - inodeWithTimes[piovArgs.idx]->inodeUpdateTime > *layoutTimeout) {
              auto timestamp = SteadyClock::now();
              auto statRes =
                  co_await AsyncFuse::getFuseClientsInstance().metaClient->stat(userInfo_,
                                                                                inodeWithTimes[piovArgs.idx]->inode.id,
                                                                                std::nullopt,
                                                                                false);
              if (statRes.hasError()) {
                res[piovArgs.idx] = -static_cast<ssize_t>(statRes.error().code());
              } else {
                inodes[piovArgs.idx]->storeInodeSnapshot(statRes.value(), timestamp);
                if (statRes.value().asFile().layout != inodeWithTimes[piovArgs.idx]->inode.asFile().layout) {
                  // reload instead of caching our own snapshot: storeInodeSnapshot may have lost to a
                  // concurrent fresher store, and the retry should follow the freshest cached layout.
                  inodeWithTimes[piovArgs.idx] = inodes[piovArgs.idx]->inode.load();
                  piovArgsRetry.push_back(piovArgs);
                }
              }
            }
          }
        }
        piovArgsVec.swap(piovArgsRetry);
      }
    };

    auto fileIos = [&]() -> CoTask<void> {
      if (!zerofill) {
        co_await runIos();
      } else {
        static monitor::CountRecorder zerofillBytes("fuse_io.piov.hole_zerofill_bytes",
                                                    monitor::TagSet{{monitor::TagKey::kMountName, mountName}});
        auto reply = [&](const IoRingProcessState::PiovArgs &piovArgs, uint64_t writesStartedAfter) {
          auto i = piovArgs.idx;
          if (res[i] < 0) return;
          auto off = (uint64_t)piovArgs.off;
          auto dataEnd = off + res[i];
          auto end = directReadEnd(off, piovArgs.len, dataEnd, readSamples[i], writesStartedAfter);
          if (dataEnd < end) {
            memset(bufs[i]->ptr() + res[i], 0, end - dataEnd);
            zerofillBytes.addSample(end - dataEnd, monitor::TagSet{{monitor::TagKey::kUid, uids}});
          }
          res[i] = end - off;
        };
        auto &readArgs = state.readArgs;
        readArgs = piovArgsVec;
        co_await runIos();
        for (const auto &piovArgs : readArgs) {
          auto &directRead = inodes[piovArgs.idx]->directRead;
          auto writesStartedAfter = directRead.writesStarted.load(std::memory_order_acquire);
          if (directRead.truncateSeq.load(std::memory_order_acquire) != readSamples[piovArgs.idx].truncateSeq) {
            // Overlapped this mount's truncate: read again with the truncate kept out.
            slowReads.push_back(piovArgs);
          } else {
            reply(piovArgs, writesStartedAfter);
          }
        }
        if (!slowReads.empty()) {
          InodeIoGate::Gates gates;
          for (const auto &piovArgs : slowReads) {
            auto id = InodeId(ioArgs[piovArgs.idx].fileIid);
            if (std::none_of(gates.begin(), gates.end(), [&](const auto &entry) { return entry.first == id; })) {
              gates.emplace_back(id, &inodes[piovArgs.idx]->ioGate);
            }
          }
          auto readLocks = co_await InodeIoGate::lockWrites(std::move(gates));
          for (const auto &piovArgs : slowReads) {
            readSamples[piovArgs.idx] = inodes[piovArgs.idx]->directRead.sample();
          }
          piovArgsVec = slowReads;
          co_await runIos();
          for (const auto &piovArgs : slowReads) {
            reply(piovArgs, inodes[piovArgs.idx]->directRead.writesStarted.load(std::memory_order_acquire));
          }
        }
      }

      if (forRead_) {
        auto &clients = AsyncFuse::getFuseClientsInstance();
        const auto accessedAt = UtcClock::now();
        for (int i = 0; i < toProc; ++i) {
          // Include successful hole zero-fill, but not errors, EOF or zero-length IO.
          // Sharing the throttle across rings also coalesces repeated SQEs in this batch.
          if (inodes[i] && res[i] > 0) {
            if (auto claim = inodes[i]->recordReadAndTryReportAtime(res[i], *clients.config, accessedAt)) {
              if (!clients.metaClient->reportAtime(inodeWithTimes[i]->inode.id))
                inodes[i]->readAtime.cancelReport(*claim);
            }
          }
        }
      }

      if (!forRead_) {
        for (int i = 0; i < toProc; ++i) {
          auto &inode = inodes[i];
          if (!inode || !writeTickets[i]) {
            continue;
          }
          auto off = ioArgs[i].fileOff;
          auto r = res[i];
          // addWrite may enqueue a partial batch before failing, so once preparation
          // reaches it a failure still requires a storage length query.
          co_await inode->finishWrite(userInfo_, std::move(writeTickets[i]), off, r);
        }
      }
      writeLocks.clear();
    };
    if (blobIos.empty()) {
      co_await fileIos();
    } else {
      // Blob records take no IO gate: they run beside the file IO, which releases the gates
      // when it is done. One await for both, so neither outlives this frame (cancellation).
      co_await folly::coro::collectAll(fileIos(), processBlobUsrbio(userInfo_, forRead_, blobIos));
      // Last: a failed file IO batch overwrites every nonnegative result.
      for (size_t k = 0; k < blobIos.size(); ++k) {
        res[blobIdx[k]] = blobIos[k].result;
      }
    }
  }

  completeSqes(sqes, res);
  poll.publish();

  XLOGF(DBG, "io job {} notified caller", (void *)this);

  size_t doneBytes = 0;
  for (auto r : res) {
    if (r > 0) {
      doneBytes += r;
    }
  }
  bwCount.addSample(doneBytes, ioTags);

  auto now = SteadyClock::now();
  completeLatency.addSample(now - start, ioTags);
  overallLatency.addSample(now - overallStart, ioTags);
}
}  // namespace hf3fs::fuse
