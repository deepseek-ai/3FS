#include "storage/worker/CheckWorker.h"

#include <atomic>
#include <fcntl.h>
#include <fstream>
#include <thread>

#include "common/monitor/Recorder.h"
#include "common/utils/Duration.h"
#include "common/utils/FileUtils.h"
#include "common/utils/RobinHood.h"
#include "common/utils/UtcTime.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "folly/File.h"
#include "storage/event/Event.h"
#include "storage/service/Components.h"

namespace hf3fs::storage {
namespace {

monitor::ValueRecorder targetUsedSize{"storage.target.used_size", std::nullopt, false};
monitor::ValueRecorder chunkEngineTargetCount{"storage.chunk_engine.new", std::nullopt, false};
monitor::ValueRecorder chunk_count = monitor::ValueRecorder{"storage.chunk_engine.chunk_count", std::nullopt, false};
monitor::ValueRecorder allocated_size =
    monitor::ValueRecorder{"storage.chunk_engine.allocated_size", std::nullopt, false};
monitor::ValueRecorder reserved_size =
    monitor::ValueRecorder{"storage.chunk_engine.reserved_size", std::nullopt, false};
monitor::ValueRecorder full_groups = monitor::ValueRecorder{"storage.chunk_engine.full_groups", std::nullopt, false};
monitor::ValueRecorder active_groups =
    monitor::ValueRecorder{"storage.chunk_engine.active_groups", std::nullopt, false};
monitor::ValueRecorder empty_groups = monitor::ValueRecorder{"storage.chunk_engine.empty_groups", std::nullopt, false};
monitor::ValueRecorder chunk_engine_backfill_remain =
    monitor::ValueRecorder{"storage.chunk_engine.backfill_remain", std::nullopt, false};
monitor::ValueRecorder meta_cache_size =
    monitor::ValueRecorder{"storage.chunk_engine.meta_cache_size", std::nullopt, false};
monitor::ValueRecorder hotChunkCacheChunkCount{"storage.hot_chunk_cache.chunk_count",
                                               std::nullopt,
                                               /*resetWhenCollect=*/false,
                                               /*reportZero=*/true};
monitor::ValueRecorder hotChunkCacheMemoryBytes{"storage.hot_chunk_cache.memory_bytes",
                                                std::nullopt,
                                                /*resetWhenCollect=*/false,
                                                /*reportZero=*/true};

struct Recorders {
  monitor::ValueRecorder disk_capacity;
  monitor::ValueRecorder disk_readonly;
  monitor::ValueRecorder disk_available;
  monitor::ValueRecorder disk_free;
  monitor::OperationRecorder check_disk;
  monitor::ValueRecorder position_count;
  monitor::ValueRecorder position_rc;

  Recorders(const monitor::TagSet &tag)
      : disk_capacity("storage.disk_info.capacity", tag, false),
        disk_readonly("storage.disk_info.read_only", tag, false),
        disk_available("storage.disk_info.available", tag, false),
        disk_free("storage.disk_info.free", tag, false),
        check_disk("storage.check_disk", tag),
        position_count("storage.chunk_engine.position_count", tag, false),
        position_rc("storage.chunk_engine.position_rc", tag, false) {}
};

}  // namespace

CheckWorker::CheckWorker(const Config &config, Components &components)
    : config_(config),
      components_(components),
      executors_(std::make_pair(1u, 1u), std::make_shared<folly::NamedThreadFactory>("Check")) {}

// start check worker.
Result<Void> CheckWorker::start(const std::vector<Path> &targetPaths,
                                const std::vector<SysResource::DiskInfo> &diskInfos,
                                const Path &metaRocksdbPath) {
  writableFlags_.clear();
  lastWritableTimestamps_.clear();
  metaPathWritableFlag_ = nullptr;
  metaPathLastWritableTimestamp_ = nullptr;
  executors_.setNumThreads(1 + targetPaths.size() + !metaRocksdbPath.empty(), true);
  for (auto &targetPath : targetPaths) {
    auto writableFlag = std::make_shared<std::atomic<bool>>(true);
    auto lastWritableTimestamp = std::make_shared<std::atomic<RelativeTime>>(RelativeTime::now());
    executors_.add([this, targetPath, writableFlag, lastWritableTimestamp] {
      checkWritableLoop(targetPath, *writableFlag, *lastWritableTimestamp);
    });
    writableFlags_.push_back(std::move(writableFlag));
    lastWritableTimestamps_.push_back(std::move(lastWritableTimestamp));
  }

  if (!metaRocksdbPath.empty()) {
    metaPathWritableFlag_ = std::make_shared<std::atomic<bool>>(true);
    metaPathLastWritableTimestamp_ = std::make_shared<std::atomic<RelativeTime>>(RelativeTime::now());
    auto writableFlag = metaPathWritableFlag_;
    auto lastWritableTimestamp = metaPathLastWritableTimestamp_;
    executors_.add([this, metaRocksdbPath, writableFlag, lastWritableTimestamp] {
      checkWritableLoop(metaRocksdbPath, *writableFlag, *lastWritableTimestamp);
    });
  }

  executors_.add([this, targetPaths, diskInfos, metaRocksdbPath] { loop(targetPaths, diskInfos, metaRocksdbPath); });
  started_ = true;
  return Void{};
}

// stop check worker. End all tasks immediately.
Result<Void> CheckWorker::stopAndJoin() {
  stopping_ = true;
  cond_.notify_one();
  for (int i = 0; started_ && !stopped_; ++i) {
    XLOGF_IF(INFO, i % 5 == 0, "Waiting for CheckWorker@{}::loop stop...", fmt::ptr(this));
    std::this_thread::sleep_for(100_ms);
  }
  executors_.join();
  return Void{};
}

void CheckWorker::loop(const std::vector<Path> &targetPaths,
                       const std::vector<SysResource::DiskInfo> &diskInfos,
                       const Path &metaRocksdbPath) {
  // 0. initialize records.
  auto recorders = [&] {
    std::vector<std::unique_ptr<Recorders>> recorders;
    for (auto i = 0ul; i < targetPaths.size(); ++i) {
      auto tag = monitor::instanceTagSet(std::to_string(i), targetPaths[i].string() + ":" + diskInfos[i].manufacturer);
      recorders.push_back(std::make_unique<Recorders>(tag));
    }
    return recorders;
  }();
  std::vector<bool> lowSpaceVec(targetPaths.size(), false);
  std::vector<bool> rejectCreateChunkVec(targetPaths.size(), false);
  std::vector<bool> diskReadFailureReported(targetPaths.size(), false);
  std::vector<bool> diskWriteFailureReported(targetPaths.size(), false);
  bool metaPathFailureReported = false;

  RelativeTime lastCheckDiskStatusTime{};
  RelativeTime lastCleanUpExpiredClientsTime{};
  RelativeTime lastTriggerHeartbeatTime{};
  RelativeTime lastUpdateTargetUsedSizeTime = RelativeTime::now();
  RelativeTime lastDumpTopChunksTime = RelativeTime::now();
  RelativeTime lastReportBackfillTime = RelativeTime::now();
  RelativeTime lastHotChunkCacheCleanupTime = RelativeTime::now();
  auto &hotChunkCache = components_.hotChunkCache;
  while (!stopping_) {
    auto lock = std::unique_lock(mutex_);
    if (cond_.wait_for(lock, 100_ms, [&] { return stopping_.load(); })) {
      break;
    }

    // Reclaim cached bytes with expired chunk identities before disk checks.
    auto cleanupNow = RelativeTime::now();
    auto cleanupInterval = hotChunkCache.config().cleanup_interval();
    if (cleanupInterval > 0_s && cleanupNow - lastHotChunkCacheCleanupTime >= cleanupInterval) {
      lastHotChunkCacheCleanupTime = cleanupNow;
      hotChunkCache.evictUnreferenced();
    }
    hotChunkCacheChunkCount.set(hotChunkCache.totalEntries());
    hotChunkCacheMemoryBytes.set(hotChunkCache.totalBytes());

    // 1. reload offline targets.
    reloadOfflineTargets();

    // 2. check disk status.
    auto now = RelativeTime::now();
    auto diskLowSpaceThreshold = config_.disk_low_space_threshold();
    auto diskRejectCreateChunkThreshold = config_.disk_reject_create_chunk_threshold();
    if (now - lastCheckDiskStatusTime >= 3_s) {
      lastCheckDiskStatusTime = now;
      XLOGF(DBG9, "check disk status start");

      // check the standalone meta rocksdb path. all chunk engines depend on it,
      // so a failure here offlines the targets on all disks.
      bool metaPathBroken = false;
      if (metaPathWritableFlag_ != nullptr) {
        bool writable = metaPathWritableFlag_->load(std::memory_order_acquire);
        auto lastWritableTimestamp = metaPathLastWritableTimestamp_->load(std::memory_order_acquire);
        now = RelativeTime::now();
        if (!writable || lastWritableTimestamp + config_.check_disk_writable_timeout() <= now) {
          metaPathBroken = true;
          auto elapsed = now - lastWritableTimestamp;
          if (!metaPathFailureReported) {
            ImportantEvent::reportNoexcept(ImportantEvent::Type::RocksDBFailure,
                                           "disk_check",
                                           [&](ImportantEvent &event) {
                                             event.addField("operation", "meta_path_writable_check")
                                                 .addField("kv_path", metaRocksdbPath.string())
                                                 .addField("writable", writable)
                                                 .addField("elapsed_seconds", elapsed.asSec())
                                                 .addMetricTag(monitor::TagKey::kTag, "meta_path_writable_check");
                                           });
            metaPathFailureReported = true;
          }
          XLOGF(CRITICAL,
                "check meta rocksdb path failed {}, writable {}, last writable elapsed {}",
                metaRocksdbPath,
                writable,
                elapsed.asSec());
        } else {
          metaPathFailureReported = false;
        }
      }

      for (auto i = 0ul; i < targetPaths.size(); ++i) {
        auto &targetPath = targetPaths[i];
        auto &recorder = *recorders[i];
        boost::system::error_code ec{};
        auto spaceInfo = boost::filesystem::space(targetPath, ec);
        if (UNLIKELY(ec.failed())) {
          if (!diskReadFailureReported[i]) {
            ImportantEvent::reportNoexcept(ImportantEvent::Type::DiskReadFailure,
                                           "disk_check",
                                           [&](ImportantEvent &event) {
                                             event.addField("operation", "space_query")
                                                 .addField("disk_index", i)
                                                 .addField("disk_path", targetPath.string())
                                                 .addField("error_code", ec.value())
                                                 .addField("error", ec.message())
                                                 .addMetricTag(monitor::TagKey::kTag, "space_query");
                                           });
            diskReadFailureReported[i] = true;
          }
          XLOGF(CRITICAL, "check disk failed {}, errno: {}", targetPath, ec.message());
          components_.targetMap.offlineTargets(targetPath);
          continue;
        }

        recorder.disk_capacity.set(spaceInfo.capacity);
        recorder.disk_free.set(spaceInfo.available);
        const double diskUsage = 1.0 - static_cast<double>(spaceInfo.available) / std::max(1ul, spaceInfo.capacity);
        diskReadFailureReported[i] = false;

        auto recordGuard = recorder.check_disk.record();
        bool writable = writableFlags_[i]->load(std::memory_order_acquire);
        auto lastWritableTimestamp = lastWritableTimestamps_[i]->load(std::memory_order_acquire);
        now = RelativeTime::now();
        if (!writable || lastWritableTimestamp + config_.check_disk_writable_timeout() <= now) {
          recorder.disk_readonly.set(1);
          auto elapsed = now - lastWritableTimestamp;
          if (!diskWriteFailureReported[i]) {
            ImportantEvent::reportNoexcept(ImportantEvent::Type::DiskWriteFailure,
                                           "disk_check",
                                           [&](ImportantEvent &event) {
                                             event.addField("operation", "writable_probe")
                                                 .addField("disk_index", i)
                                                 .addField("disk_path", targetPath.string())
                                                 .addField("writable", writable)
                                                 .addField("elapsed_seconds", elapsed.asSec())
                                                 .addMetricTag(monitor::TagKey::kTag, "writable_probe");
                                           });
            diskWriteFailureReported[i] = true;
          }
          XLOGF(CRITICAL,
                "check disk failed {}, writable {}, last writable elapsed {}",
                targetPath,
                writable,
                elapsed.asSec());
          components_.targetMap.offlineTargets(targetPath);
          continue;
        }
        diskWriteFailureReported[i] = false;
        if (metaPathBroken) {
          recorder.disk_readonly.set(1);
          components_.targetMap.offlineTargets(targetPath, "rocksdb_failure");
          continue;
        }
        recordGuard.succ();

        lowSpaceVec[i] = diskUsage >= diskLowSpaceThreshold;
        rejectCreateChunkVec[i] = diskUsage >= diskRejectCreateChunkThreshold;
        components_.storageTargets.engines()[i]->set_allow_to_allocate(!rejectCreateChunkVec[i]);
      }
      XLOGF(DBG9, "check disk status finished");
    }

    // 3. clean up expired clients.
    now = RelativeTime::now();
    if (now - lastCleanUpExpiredClientsTime >= config_.clean_up_expired_clients_interval()) {
      lastCleanUpExpiredClientsTime = now;
      auto result = components_.getActiveClientsList();
      if (result) {
        components_.reliableUpdate.cleanUpExpiredClients(*result);
      } else if (result.error().code() != StorageClientCode::kRoutingError) {
        XLOGF(ERR, "get active clients list error: {}", result.error());
      }
    }

    // 4. update target used size.
    now = RelativeTime::now();
    if (now - lastUpdateTargetUsedSizeTime >= config_.update_target_size_interval()) {
      lastUpdateTargetUsedSizeTime = now;
      components_.targetMap.updateTargetUsedSize();

      std::vector<uint32_t> targetCounts(targetPaths.size());
      auto snapshot = components_.targetMap.snapshot();
      robin_hood::unordered_map<Path, std::pair<bool, bool>> targetDiskState;
      for (auto &[targetId, target] : snapshot->getTargets()) {
        if (!target.unrecoverableOffline() && target.localState != flat::LocalTargetState::OFFLINE &&
            target.storageTarget != nullptr) {
          ++targetCounts[target.diskIndex];
          const auto usedSize = target.storageTarget->usedSize();
          targetUsedSize.set(usedSize, target.storageTarget->targetTag());
          auto capacity = recorders[target.diskIndex]->disk_capacity.value();
          if (capacity) {
            const auto ratio = static_cast<double>(usedSize) / capacity;
            bool targetSizeExceed = ratio >= target.storageTarget->maxDiskSpaceUsageRatio();
            bool rejectCreateChunk = rejectCreateChunkVec[target.diskIndex] || targetSizeExceed;
            targetDiskState[target.path] = std::make_pair(lowSpaceVec[target.diskIndex], rejectCreateChunk);
          }
        }
      }
      components_.targetMap.batchUpdateDiskState(targetDiskState);
      for (auto i = 0ul; i < targetPaths.size(); ++i) {
        auto tag = monitor::instanceTagSet(std::to_string(i));
        chunkEngineTargetCount.set(targetCounts[i], tag);
        auto rawUsedSize = components_.storageTargets.engines()[i]->raw_used_size();
        auto &recorder = *recorders[i];
        recorder.disk_available.set(rawUsedSize.reserved_size + recorder.disk_free.value());
        recorder.position_count.set(rawUsedSize.position_count);
        recorder.position_rc.set(rawUsedSize.position_rc);

        std::vector<uint64_t> chunk_size_list{};
        std::vector<chunk_engine::RawUsedSize> used_size_list{};
        components_.storageTargets.engines()[i]->raw_count_chunk_sizes(chunk_size_list, used_size_list);

        for (auto j = 0ul; j < chunk_size_list.size(); ++j) {
          auto chunk_size = chunk_size_list[j];
          auto used_size = used_size_list[j];

          auto tag = monitor::instanceTagSet(std::to_string(i));
          tag.addTag(monitor::TagKey::kTag, Size::toString(chunk_size));
          chunk_count.set(used_size.position_count, tag);
          allocated_size.set(used_size.allocated_size, tag);
          reserved_size.set(used_size.reserved_size, tag);
          full_groups.set(used_size.full_groups, tag);
          active_groups.set(used_size.active_groups, tag);
          empty_groups.set(used_size.empty_groups, tag);
        }
      }
    }

    // 5. trigger heartbeat if need.
    if (now - lastTriggerHeartbeatTime >= config_.heartbeat_interval()) {
      lastTriggerHeartbeatTime = now;
      components_.triggerHeartbeatIfNeed();
    }

    // 6. dump top k chunks.
    if (now - lastDumpTopChunksTime >= components_.config.top_chunks().interval()) {
      lastDumpTopChunksTime = now;
      components_.topChunks.log(components_.config.top_chunks());
    }

    // 7. backfill count.
    if (now - lastReportBackfillTime >= 3_s) {
      auto enabled = config_.enable_fragment_checksums_backfill();
      auto do_switch = (enable_fragment_checksums_backfill_.exchange(enabled, std::memory_order_acq_rel) != enabled);

      auto totalRemain = 0ul;
      for (auto i = 0ul; i < targetPaths.size(); ++i) {
        auto &engine = components_.storageTargets.engines()[i];
        auto status = engine->raw_query_backfill_status();
        totalRemain += status->remaining();
        if (status->has_error()) {
          XLOGF(DFATAL, "{}", std::string{status->error()});
        }

        if (do_switch) {
          if (enabled) {
            engine->raw_start_backfill_worker();
          } else {
            engine->raw_stop_backfill_worker();
          }
        }
      }
      chunk_engine_backfill_remain.set(totalRemain);

      uint64_t totalMetaCacheSize = 0;
      for (auto &engine : components_.storageTargets.engines()) {
        totalMetaCacheSize += engine->raw_meta_cache_len();
      }
      meta_cache_size.set(totalMetaCacheSize);

      lastReportBackfillTime = now;
    }
  }
  stopped_ = true;
  XLOGF(INFO, "CheckWorker@{}::loop stopped", fmt::ptr(this));
}

void CheckWorker::checkWritableLoop(const Path &path,
                                    std::atomic<bool> &writableFlag,
                                    std::atomic<RelativeTime> &lastWritableTimestamp) {
  while (!stopping_) {
    bool writable = checkWritable(path);
    if (writable) {
      writableFlag.store(true, std::memory_order_release);
      lastWritableTimestamp.store(RelativeTime::now(), std::memory_order_release);
    } else {
      writableFlag.store(false, std::memory_order_release);
    }

    // sleep 3s.
    for (auto i = 0; !stopping_ && i < 30; ++i) {
      std::this_thread::sleep_for(100_ms);
    }
  }
}

bool CheckWorker::checkWritable(const Path &path) {
  auto file_path = path / ".hf3fs_check";
  auto content = fmt::format("{}", UtcClock::now());

  try {
    auto f = folly::File(file_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_SYNC);
    auto ret = ::write(f.fd(), content.data(), content.length());
    if (ret != (ssize_t)content.length()) {
      XLOGF(ERR, "write {} failed: {} != {}", file_path, ret, content.length());
      return false;
    }
  } catch (std::exception &e) {
    XLOGF(ERR, "write {} failed: {}", file_path, e.what());
    return false;
  }

  auto result = loadFile(file_path);
  if (result.hasError()) {
    XLOGF(ERR, "open {} failed: {}", file_path, result.error());
    return false;
  }
  return *result == content;
}

}  // namespace hf3fs::storage
