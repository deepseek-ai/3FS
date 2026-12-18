#include "storage/store/StorageTargets.h"

#include <algorithm>
#include <boost/filesystem/operations.hpp>
#include <folly/Random.h>
#include <folly/experimental/coro/BlockingWait.h>
#include <folly/experimental/coro/Collect.h>
#include <folly/experimental/coro/Task.h>
#include <memory>
#include <sys/stat.h>
#include <unordered_map>

#include "chunk_engine/src/cxx.rs.h"
#include "common/monitor/Sample.h"
#include "common/utils/BoostFileSystemWrappers.h"
#include "common/utils/CPUExecutorGroup.h"
#include "common/utils/Duration.h"
#include "common/utils/Result.h"
#include "common/utils/SysResource.h"
#include "storage/event/Event.h"
#include "storage/store/ChunkEngine.h"
#include "storage/worker/CheckWorker.h"

namespace hf3fs::storage {

Result<Void> StorageTargets::init(CPUExecutorGroup &executor) {
  auto diskInfoResult = SysResource::scanDiskInfo();
  RETURN_AND_LOG_ON_ERROR(diskInfoResult);
  std::unordered_map<uint32_t, SysResource::DiskInfo> deviceIdToDiskInfo;
  for (auto &info : *diskInfoResult) {
    deviceIdToDiskInfo[info.deviceId] = info;
  }

  targetPaths_ = config_.target_paths();
  if (targetPaths_.empty()) {
    return makeError(StorageCode::kStorageInitFailed, "List of target paths is empty");
  }
  for (auto &path : targetPaths_) {
    struct stat st;
    int succ = ::stat(path.c_str(), &st);
    if (succ != 0) {
      const auto errorNumber = errno;
      ImportantEvent::reportNoexcept(ImportantEvent::Type::DiskReadFailure,
                                     "storage_targets_init",
                                     [&](ImportantEvent &event) {
                                       event.addField("operation", "startup_stat")
                                           .addField("disk_path", path.string())
                                           .addField("errno", errorNumber)
                                           .addMetricTag(monitor::TagKey::kTag, "startup_stat");
                                     });
      auto msg = fmt::format("stat {} failed: {}", path, errorNumber);
      XLOG(ERR, msg);
      return makeError(StorageCode::kStorageStatFailed, std::move(msg));
    }
    diskInfos_.push_back(deviceIdToDiskInfo[st.st_dev]);
    auto &diskInfo = diskInfos_.back();
    if (diskInfo.manufacturer.empty()) {
      diskInfo.manufacturer = SysResource::blockDeviceModel(st.st_dev);
    }
    diskMediaTypes_.push_back(SysResource::blockDeviceMediaType(st.st_dev));
  }

  uint32_t i = 0;
  for (auto &path : targetPaths_) {
    pathToDiskIndex_[path] = i++;
  }

  const uint64_t meta_cache_max_size = std::max(1ul, config_.meta_cache_max_size() / targetPaths_.size());
  const auto metaRocksdbRoot = config_.meta_rocksdb_path();
  const auto rocksdbStatsLevel = config_.storage_target().kv_store().rocksdb_stats_level();
  std::vector<folly::coro::TaskWithExecutor<Result<rust::Box<chunk_engine::Engine>>>> tasks;
  for (auto &path : targetPaths_) {
    auto engine_path = path / "engine";
    bool create = !boost::filesystem::exists(engine_path);
    bool use_direct_io_for_wal = config_.use_direct_io_for_wal();
    bool use_direct_reads = config_.use_direct_reads();
    uint64_t block_cache_size =
        config_.block_cache_size() == 0 ? 0 : std::max(1ul, config_.block_cache_size() / targetPaths_.size());
    uint32_t rocksdb_threads_num = config_.storage_target().kv_store().rocksdb_threads_num();
    auto rocksdb_stats_level = static_cast<uint8_t>(rocksdbStatsLevel);
    std::string meta_rocksdb_path;
    if (!metaRocksdbRoot.empty()) {
      auto targetPath = path.string();
      std::replace(targetPath.begin(), targetPath.end(), '/', '_');
      meta_rocksdb_path = (metaRocksdbRoot / targetPath).string();
    }
    tasks.push_back(
        folly::coro::co_invoke([path,
                                engine_path,
                                create,
                                use_direct_io_for_wal,
                                use_direct_reads,
                                block_cache_size,
                                rocksdb_threads_num,
                                rocksdb_stats_level,
                                meta_cache_max_size,
                                meta_rocksdb_path]() -> CoTryTask<rust::Box<chunk_engine::Engine>> {
          std::string error;
          chunk_engine::EngineOption option;
          option.create = create;
          option.prefix_len = sizeof(ChainId);
          option.use_direct_io_for_wal = use_direct_io_for_wal;
          option.use_direct_reads = use_direct_reads;
          option.max_background_jobs = rocksdb_threads_num;
          option.block_cache_size = block_cache_size;
          option.meta_cache_max_size = meta_cache_max_size;
          option.meta_rocksdb_path = meta_rocksdb_path;
          option.stats_level = rocksdb_stats_level;
          uint8_t rawErrorKind = 0;
          auto rawEngine = chunk_engine::create(engine_path.c_str(), option, rawErrorKind, error);
          if (!error.empty()) {
            const auto errorKind = static_cast<ChunkEngineErrorKind>(rawErrorKind);
            if (errorKind == ChunkEngineErrorKind::RocksDB || errorKind == ChunkEngineErrorKind::Io) {
              const auto eventType = errorKind == ChunkEngineErrorKind::RocksDB ? ImportantEvent::Type::RocksDBFailure
                                     : create                                   ? ImportantEvent::Type::DiskWriteFailure
                                                                                : ImportantEvent::Type::DiskReadFailure;
              ImportantEvent::reportNoexcept(eventType, "storage_targets_init", [&](ImportantEvent &event) {
                event.addField("operation", "chunk_engine_open")
                    .addField("mode", create ? "create" : "load")
                    .addField("disk_path", path.string())
                    .addField("engine_path", engine_path.string())
                    .addField("error", error)
                    .addMetricTag(monitor::TagKey::kTag, "chunk_engine_open");
                if (errorKind == ChunkEngineErrorKind::RocksDB) {
                  event.addField("kv_path",
                                 meta_rocksdb_path.empty() ? (engine_path / "meta").string() : meta_rocksdb_path);
                }
              });
            }
            co_return makeError(StorageCode::kStorageStatFailed, std::move(error));
          }

          auto engine = rust::Box<chunk_engine::Engine>::from_raw(rawEngine);
          rawErrorKind = 0;
          engine->raw_check_dirty_chunks_on_load(false, rawErrorKind, error);
          if (!error.empty()) {
            const auto errorKind = static_cast<ChunkEngineErrorKind>(rawErrorKind);
            if (errorKind == ChunkEngineErrorKind::RocksDB || errorKind == ChunkEngineErrorKind::Io ||
                errorKind == ChunkEngineErrorKind::ChecksumMismatch) {
              const auto eventType = errorKind == ChunkEngineErrorKind::RocksDB ? ImportantEvent::Type::RocksDBFailure
                                     : errorKind == ChunkEngineErrorKind::ChecksumMismatch
                                         ? ImportantEvent::Type::ReadChecksumMismatch
                                         : ImportantEvent::Type::DiskReadFailure;
              ImportantEvent::reportNoexcept(eventType, "storage_targets_init", [&](ImportantEvent &event) {
                event.addField("operation", "dirty_chunk_recovery_check")
                    .addField("disk_path", path.string())
                    .addField("engine_path", engine_path.string())
                    .addField("error", error)
                    .addMetricTag(monitor::TagKey::kTag, "dirty_chunk_recovery_check");
                if (errorKind == ChunkEngineErrorKind::RocksDB) {
                  event.addField("kv_path",
                                 meta_rocksdb_path.empty() ? (engine_path / "meta").string() : meta_rocksdb_path);
                }
              });
            }
            co_return makeError(StorageCode::kStorageStatFailed, std::move(error));
          }

          co_return std::move(engine);
        }).scheduleOn(&executor.pickNext()));
  }

  auto results = folly::coro::blockingWait(folly::coro::collectAllRange(std::move(tasks)));
  for (auto &result : results) {
    RETURN_AND_LOG_ON_ERROR(result);
    engines_.push_back(std::move(result.value()));
    const auto diskIndex = engines_.size() - 1;
    engineRecorders_.push_back(std::make_unique<ChunkEngine::RocksDBRecorders>(*engines_.back(),
                                                                               diskIndex,
                                                                               diskInfos_[diskIndex].manufacturer,
                                                                               rocksdbStatsLevel));
  }

  onConfigUpdated_ = config_.addCallbackGuard([this]() {
    auto perEngineSize = std::max(1ul, config_.meta_cache_max_size() / engines_.size());
    const auto rocksdbStatsLevel = config_.storage_target().kv_store().rocksdb_stats_level();
    for (size_t i = 0; i < engines_.size(); ++i) {
      engines_[i]->set_meta_cache_max_size(perEngineSize);

      std::string error;
      if (!engines_[i]->set_rocksdb_stats_level_cxx(static_cast<uint8_t>(rocksdbStatsLevel), error)) {
        XLOGF(DFATAL, "set rocksdb stats level {} rejected: {}", static_cast<int>(rocksdbStatsLevel), error);
      } else {
        engineRecorders_[i]->setRocksdbStatsLevel(rocksdbStatsLevel);
      }
    }
  });

  return Void{};
}

Result<Void> StorageTargets::create(const CreateConfig &createConfig) {
  CPUExecutorGroup executor(1, "Creator");
  RETURN_AND_LOG_ON_ERROR(init(executor));
  auto targetNumPerPath = config_.target_num_per_path();
  const auto targetIds = createConfig.target_ids();
  if (targetNumPerPath == 0) {
    auto msg = fmt::format("Target num per path is 0!");
    XLOG(ERR, msg);
    return makeError(StorageCode::kStorageInitFailed, std::move(msg));
  }
  if (targetPaths_.size() * targetNumPerPath != targetIds.size()) {
    auto msg = fmt::format("Unable to arrange target. path size {}, target num per path {}, target id size {}",
                           targetPaths_.size(),
                           targetNumPerPath,
                           targetIds.size());
    XLOG(ERR, msg);
    return makeError(StorageCode::kStorageInitFailed, msg);
  }

  for (size_t idx = 0; idx < targetIds.size(); ++idx) {
    auto targetId = targetIds[idx];
    auto diskIndex = idx / targetNumPerPath;
    PhysicalConfig targetConfig;
    targetConfig.path = targetPaths_[diskIndex] / std::to_string(targetId);
    targetConfig.target_id = targetId;
    targetConfig.allow_disk_without_uuid = createConfig.allow_disk_without_uuid();
    RETURN_AND_LOG_ON_ERROR(createTarget(diskIndex, targetConfig, createConfig.allow_existing_targets()));
  }
  return Void{};
}

Result<Void> StorageTargets::create(const CreateTargetReq &req) {
  if (req.diskIndex >= targetPaths_.size()) {
    auto msg = fmt::format("disk index exceed {} >= {}", req.diskIndex, targetPaths_.size());
    XLOG(ERR, msg);
    return makeError(StorageCode::kStorageInitFailed, std::move(msg));
  }
  if (req.chainId == ChainId{}) {
    auto msg = fmt::format("target {} without chain id", req.targetId);
    XLOG(ERR, msg);
    return makeError(StorageCode::kStorageInitFailed, std::move(msg));
  }

  folly::coro::Baton baton;
  auto lock = targetLocks_.lock(baton, fmt::to_string(req.chainId));
  if (!lock.locked()) {
    folly::coro::blockingWait(lock.lock());
  }
  auto snapshot = targetMap_.snapshot();
  if (auto existingTarget = snapshot->getByChainId(VersionedChainId{req.chainId, {}}, true)) {
    auto existingTargetId = (*existingTarget)->targetId;
    if (existingTargetId != req.targetId) {
      auto msg = fmt::format("target {} is existing with same chain id {}, req target {}",
                             existingTargetId,
                             req.chainId,
                             req.targetId);
      XLOG(ERR, msg);
      return makeError(StorageCode::kStorageInitFailed, std::move(msg));
    }
    if (std::abs(req.maxDiskSpaceUsageRatio - (*existingTarget)->storageTarget->maxDiskSpaceUsageRatio()) >= 1e-6) {
      RETURN_AND_LOG_ON_ERROR((*existingTarget)->storageTarget->setMaxDiskSpaceUsageRatio(req.maxDiskSpaceUsageRatio));
    }
  } else if (req.addChunkSize) {
    // Legacy resize requests must never create a missing target.
    auto msg = fmt::format("target {} {} is not existing", req.chainId, req.targetId);
    XLOG(ERR, msg);
    return makeError(StorageCode::kStorageInitFailed, std::move(msg));
  }
  if (snapshot->getTarget(req.targetId)) {
    if (req.allowExistingTarget) {
      auto targetPath = targetPaths_[req.diskIndex] / std::to_string(req.targetId);
      if (!boost::filesystem::exists(targetPath)) {
        auto msg = fmt::format("target {} is existing in memory, but not found in disk", req.targetId);
        XLOG(ERR, msg);
        return makeError(StorageCode::kStorageInitFailed, std::move(msg));
      }
      XLOGF(INFO, "target {} is already existing, return succ", req.targetId);
      return Void{};
    } else {
      auto msg = fmt::format("target {} is already existing", req.targetId);
      XLOG(ERR, msg);
      return makeError(StorageCode::kStorageInitFailed, std::move(msg));
    }
  }

  PhysicalConfig targetConfig;
  targetConfig.path = targetPaths_[req.diskIndex] / std::to_string(req.targetId);
  targetConfig.target_id = req.targetId;
  targetConfig.chain_id = req.chainId;
  targetConfig.allow_disk_without_uuid = config_.allow_disk_without_uuid();
  targetConfig.max_disk_space_usage_ratio = req.maxDiskSpaceUsageRatio;
  targetConfig.engine_id = req.chainId;
  return createTarget(req.diskIndex, targetConfig, req.allowExistingTarget);
}

std::shared_ptr<StorageTarget> StorageTargets::makeTarget(uint32_t diskIndex) {
  return StorageTarget::enable_shared_from_this::create(config_.storage_target(),
                                                        diskIndex,
                                                        *engines_[diskIndex],
                                                        diskInfos_[diskIndex].manufacturer);
}

Result<Void> StorageTargets::createTarget(uint32_t diskIndex, PhysicalConfig &config, bool allowExisting) {
  // An existing target already owns a prefix, which may differ from the requested chain ID.
  if (allowExisting) {
    auto exists = boostFilesystemExists(config.path / kPhysicalConfigFileName);
    RETURN_AND_LOG_ON_ERROR(exists);
    if (*exists) {
      return loadTarget(config.path);
    }
  }
  auto storageTarget = makeTarget(diskIndex);
  initTargetEngineId(config);
  RETURN_AND_LOG_ON_ERROR(storageTarget->create(config));
  XLOGF(INFO, "Create storage target {} at {}", storageTarget->targetId(), config.path.string());
  return targetMap_.addStorageTarget(storageTarget);
}

Result<Void> StorageTargets::load(CPUExecutorGroup &executor) {
  RETURN_AND_LOG_ON_ERROR(init(executor));
  if (auto metaRocksdbRoot = config_.meta_rocksdb_path(); !metaRocksdbRoot.empty()) {
    auto writable = CheckWorker::checkWritable(metaRocksdbRoot);
    if (!writable) {
      auto suppressFatalEvent = ImportantEvent::reportAndSuppressFatalNoexcept(
          ImportantEvent::Type::RocksDBFailure,
          "storage_targets_load",
          [&](ImportantEvent &event) {
            event.addField("operation", "startup_writable_check")
                .addField("kv_path", metaRocksdbRoot.string())
                .addMetricTag(monitor::TagKey::kTag, "startup_writable_check");
          });
      XLOGF(DFATAL, "meta rocksdb path {} isn't writable", metaRocksdbRoot);
    }
  }
  std::vector<folly::coro::TaskWithExecutor<Result<Void>>> tasks;
  for (const auto &parentPath : targetPaths_) {
    auto writable = CheckWorker::checkWritable(parentPath);
    if (!writable) {
      auto suppressFatalEvent = ImportantEvent::reportAndSuppressFatalNoexcept(
          ImportantEvent::Type::DiskWriteFailure,
          "storage_targets_load",
          [&](ImportantEvent &event) {
            event.addField("operation", "startup_writable_check")
                .addField("disk_path", parentPath.string())
                .addMetricTag(monitor::TagKey::kTag, "startup_writable_check");
          });
      XLOGF(DFATAL, "path {} isn't writable, skip it", parentPath);
    }
    for (auto &targetPath : boost::filesystem::directory_iterator(parentPath)) {
      auto targetConfigPath = targetPath / kPhysicalConfigFileName;
      if (boost::filesystem::is_directory(targetPath) && boost::filesystem::is_regular_file(targetConfigPath)) {
        tasks.push_back(folly::coro::co_invoke([this, targetPath]() -> CoTryTask<Void> {
                          co_return loadTarget(targetPath);
                        }).scheduleOn(&executor.pickNext()));
      }
    }
  }
  auto results = folly::coro::blockingWait(folly::coro::collectAllRange(std::move(tasks)));
  for (auto &result : results) {
    RETURN_AND_LOG_ON_ERROR(result);
  }
  return Void{};
}

// load a target.
Result<Void> StorageTargets::loadTarget(const Path &targetPath) {
  auto diskPath = targetPath.parent_path();
  if (UNLIKELY(!pathToDiskIndex_.contains(diskPath))) {
    auto msg = fmt::format("Target path ({}) not belongs to any of disk paths", targetPath);
    XLOG(ERR, msg);
    return makeError(StorageCode::kStorageInitFailed, std::move(msg));
  }

  auto diskIndex = pathToDiskIndex_[diskPath];
  auto storageTarget = makeTarget(diskIndex);
  RETURN_AND_LOG_ON_ERROR(storageTarget->load(targetPath));
  XLOGF(INFO, "Load storage target {} at {}", storageTarget->targetId(), targetPath.string());
  auto targetId = storageTarget->targetId();
  if (UNLIKELY(targetPath.filename().string() != fmt::format("{}", targetId.toUnderType()))) {
    auto msg = fmt::format("Target id {} and path {} mismatch!", targetId, targetPath);
    XLOG(ERR, msg);
    return makeError(StorageCode::kStorageInitFailed, std::move(msg));
  }
  {
    auto prefixIds = prefixIds_.lock();
    auto [it, inserted] = prefixIds->emplace(storageTarget->prefixId(), targetPath);
    if (!inserted && it->second != targetPath) {
      auto msg =
          fmt::format("prefixId {} in path {} already exists {}!", storageTarget->prefixId(), targetPath, it->second);
      XLOG(ERR, msg);
      return makeError(StorageCode::kStorageInitFailed, std::move(msg));
    }
  }
  RETURN_AND_LOG_ON_ERROR(targetMap_.addStorageTarget(storageTarget));
  return Void{};
}

Result<std::vector<SpaceInfo>> StorageTargets::spaceInfos(bool force) {
  folly::coro::Baton baton;
  auto lock = targetLocks_.lock(baton, "spaceInfos");
  if (!lock.locked()) {
    folly::coro::blockingWait(lock.lock());
  }

  auto now = RelativeTime::now();
  auto elapsedTime = now - spaceInfoUpdatedTime_;
  if (elapsedTime < config_.space_info_cache_timeout() && !force) {
    return cachedSpaceInfos_;
  }

  std::unordered_map<std::string, std::vector<hf3fs::flat::TargetId>> pathToTargetIds;
  auto snapshot = targetMap_.snapshot();
  for (auto &[targetId, target] : snapshot->getTargets()) {
    pathToTargetIds[target.path.parent_path().string()].emplace_back(targetId);
  }

  std::vector<SpaceInfo> ret;
  for (uint32_t index = 0; index < targetPaths_.size(); ++index) {
    const auto &path = targetPaths_[index];
    SpaceInfo info;
    info.path = path.string();
    info.targetIds = pathToTargetIds[info.path];

    boost::system::error_code ec{};
    auto spaceInfo = boost::filesystem::space(path, ec);
    if (UNLIKELY(ec.failed())) {
      auto msg = fmt::format("get space info of directory {} failed: {}", path, ec.message());
      ImportantEvent::reportNoexcept(ImportantEvent::Type::DiskReadFailure,
                                     "storage_targets",
                                     [&](ImportantEvent &event) {
                                       event.addField("operation", "space_query")
                                           .addField("disk_index", index)
                                           .addField("disk_path", path.string())
                                           .addField("error_code", ec.value())
                                           .addField("error", msg)
                                           .addMetricTag(monitor::TagKey::kTag, "space_query");
                                     });
      XLOG(ERR, msg);
      return makeError(StorageCode::kChunkOpenFailed, std::move(msg));
    }
    auto usedSize = engines_[index]->raw_used_size();
    info.capacity = spaceInfo.capacity;
    info.free = spaceInfo.free + usedSize.reserved_size;
    info.available = spaceInfo.available;
    info.manufacturer = diskInfos_[index].manufacturer;
    info.firmware = diskInfos_[index].firmware;
    info.mediaType = diskMediaTypes_[index];
    ret.push_back(std::move(info));
  }
  cachedSpaceInfos_ = ret;
  spaceInfoUpdatedTime_ = RelativeTime::now();
  return ret;
}

Result<Void> StorageTargets::removeTarget(const Target &target) {
  if (target.chainId == ChainId{}) {
    auto msg = fmt::format("remove failed: chain id is empty! {}", target);
    XLOG(ERR, msg);
    return makeError(StorageCode::kTargetStateInvalid, std::move(msg));
  }
  auto result = ChunkEngine::removeAllChunks(*engines_[target.diskIndex], target.prefixId);
  if (UNLIKELY(!result)) {
    ImportantEvent::reportNoexcept(ImportantEvent::Type::RocksDBFailure, "storage_targets", [&](ImportantEvent &event) {
      event.addField("operation", "remove_target_metadata")
          .addField("target_id", fmt::format("{}", target.targetId))
          .addField("chain_id", target.chainId.toUnderType())
          .addField("disk_index", target.diskIndex)
          .addField("disk_path", target.path.parent_path().string())
          .addField("target_path", target.path.string())
          .addField("engine_path", (target.path.parent_path() / "engine").string())
          .addField("status_code", static_cast<int64_t>(result.error().code()))
          .addField("error", fmt::format("{}", result.error()))
          .addMetricTag(monitor::TagKey::kTag, "remove_target_metadata");
    });
  }
  RETURN_AND_LOG_ON_ERROR(result);

  boost::system::error_code ec{};
  boost::filesystem::remove_all(target.path, ec);
  if (ec.failed()) {
    auto msg = fmt::format("remove failed: remove path failed! {}, {}", target, ec.message());
    ImportantEvent::reportNoexcept(ImportantEvent::Type::DiskWriteFailure,
                                   "storage_targets",
                                   [&](ImportantEvent &event) {
                                     event.addField("operation", "remove_target_directory")
                                         .addField("target_id", fmt::format("{}", target.targetId))
                                         .addField("chain_id", target.chainId.toUnderType())
                                         .addField("disk_index", target.diskIndex)
                                         .addField("disk_path", target.path.parent_path().string())
                                         .addField("target_path", target.path.string())
                                         .addField("error_code", ec.value())
                                         .addField("error", msg)
                                         .addMetricTag(monitor::TagKey::kTag, "remove_target_directory");
                                   });
    XLOG(ERR, msg);
    return makeError(StorageCode::kTargetStateInvalid, std::move(msg));
  }

  {
    auto prefixIds = prefixIds_.lock();
    prefixIds->erase(target.prefixId);
  }

  return Void{};
}

void StorageTargets::initTargetEngineId(PhysicalConfig &targetConfig) {
  auto prefixIds = prefixIds_.lock();
  while (true) {
    if (targetConfig.engine_id != 0) {
      auto prefixId = PrefixId{targetConfig.engine_id};
      auto [it, inserted] = prefixIds->emplace(prefixId, targetConfig.path);
      if (inserted || it->second == targetConfig.path) {
        break;
      }
    }

    targetConfig.engine_id = folly::Random::rand32();
  }
}

}  // namespace hf3fs::storage
