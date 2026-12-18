#include "storage/store/StorageTarget.h"

#include <atomic>
#include <boost/filesystem/operations.hpp>
#include <fstream>
#include <sys/stat.h>

#include "common/monitor/Recorder.h"
#include "common/serde/Serde.h"
#include "common/utils/BoostFileSystemWrappers.h"
#include "common/utils/Result.h"
#include "common/utils/SysResource.h"
#include "storage/aio/BatchReadJob.h"
#include "storage/event/Event.h"
#include "storage/store/ChunkEngine.h"

namespace hf3fs::storage {
namespace {

monitor::CountRecorder storageUpdateChecksumMismatch{"storage.chunk_update.checksum_mismatch"};
monitor::CountRecorder storageUpdateReplace{"storage.chunk_update.replace"};
monitor::CountRecorder storageUpdateCommitted{"storage.chunk_update.committed"};
monitor::CountRecorder storageUpdateMissing{"storage.chunk_update.missing"};
monitor::CountRecorder storageWriteTimes{"storage.chunk_write.times"};
monitor::CountRecorder storageRemoveTimes{"storage.chunk_remove.times"};
monitor::CountRecorder storageTruncateTimes{"storage.chunk_truncate.times"};

monitor::CountRecorder aioReadCountPerDisk{"storage.aio_read.count_per_disk"};
monitor::CountRecorder aioReadBytesPerDisk{"storage.aio_read.bytes_per_disk"};
monitor::CountRecorder aioReadSuccBytesPerDisk{"storage.aio_read.succ_bytes_per_disk"};
monitor::LatencyRecorder aioReadSuccLatencyPerDisk{"storage.aio_read.succ_latency_per_disk"};
monitor::CountRecorder aioReadSuccBytesPerTarget{"storage.aio_read.succ_bytes_per_target"};
monitor::OperationRecorder pointQueryRecorder{"storage.point_query"};
std::atomic<uint32_t> gGenerationId{};

void reportMetadataFailure(const StorageTarget &target, std::string_view operation, const Status &error) noexcept {
  if (error.code() == StatusCode::kInvalidArg || error.code() == StorageCode::kChunkMetadataNotFound) {
    return;
  }
  ImportantEvent::reportNoexcept(ImportantEvent::Type::RocksDBFailure, "storage_target", [&](ImportantEvent &event) {
    event.addField("operation", std::string(operation))
        .addField("target_id", fmt::format("{}", target.targetId()))
        .addField("chain_id", target.chainId().toUnderType())
        .addField("disk_index", target.diskIndex())
        .addField("target_path", target.path().string())
        .addField("status_code", static_cast<int64_t>(error.code()))
        .addField("error", fmt::format("{}", error))
        .addMetricTag(monitor::TagKey::kTag, operation);
  });
}

Result<std::string> getDeviceUUID(const Path &path) {
  struct stat st;
  int ret = ::stat(path.c_str(), &st);
  if (ret != 0) {
    const auto errorNumber = errno;
    auto msg = fmt::format("stat {} failed: {}", path.string(), errorNumber);
    ImportantEvent::reportNoexcept(ImportantEvent::Type::DiskReadFailure,
                                   "storage_target_config",
                                   [&](ImportantEvent &event) {
                                     event.addField("operation", "stat_device")
                                         .addField("target_path", path.string())
                                         .addField("errno", errorNumber)
                                         .addField("status_code", int64_t(StorageCode::kStorageStatFailed))
                                         .addField("error", msg)
                                         .addMetricTag(monitor::TagKey::kTag, "stat_device");
                                   });
    XLOG(ERR, msg);
    return makeError(StorageCode::kStorageStatFailed, std::move(msg));
  }

  auto getDeviceUUIDResult = SysResource::fileSystemUUID();
  RETURN_AND_LOG_ON_ERROR(getDeviceUUIDResult);
  if (!getDeviceUUIDResult->count(st.st_dev)) {
    auto msg = fmt::format("Not found UUID for path {} device {}", path.string(), st.st_dev);
    XLOG(ERR, msg);
    return makeError(StorageCode::kStorageUUIDMismatch, std::move(msg));
  }
  return getDeviceUUIDResult->at(st.st_dev);
}

Result<Void> saveTargetConfig(const PhysicalConfig &newTargetConfig, uint32_t diskIndex) {
  Path tempPath = newTargetConfig.path / fmt::format("{}.tmp", kPhysicalConfigFileName);
  errno = 0;
  std::ofstream targetConfigFile(tempPath, std::ios::out);
  if (!targetConfigFile) {
    const auto errorNumber = errno;
    auto msg = fmt::format("Open target config file {} failed", tempPath.string());
    ImportantEvent::reportNoexcept(ImportantEvent::Type::DiskWriteFailure,
                                   "storage_target_config",
                                   [&](ImportantEvent &event) {
                                     event.addField("operation", "open_target_config")
                                         .addField("target_id", fmt::format("{}", newTargetConfig.target_id))
                                         .addField("chain_id", static_cast<int64_t>(newTargetConfig.chain_id))
                                         .addField("disk_index", diskIndex)
                                         .addField("target_path", newTargetConfig.path.string())
                                         .addField("config_path", tempPath.string())
                                         .addField("errno", errorNumber)
                                         .addField("status_code", int64_t(StorageCode::kStorageInitFailed))
                                         .addField("error", msg)
                                         .addMetricTag(monitor::TagKey::kTag, "open_target_config");
                                   });
    XLOG(ERR, msg);
    return makeError(StorageCode::kStorageInitFailed, std::move(msg));
  }

  errno = 0;
  targetConfigFile << serde::toTomlString(newTargetConfig);
  targetConfigFile.close();
  if (!targetConfigFile) {
    const auto errorNumber = errno;
    auto msg = fmt::format("Write target config file {} failed", tempPath.string());
    ImportantEvent::reportNoexcept(ImportantEvent::Type::DiskWriteFailure,
                                   "storage_target_config",
                                   [&](ImportantEvent &event) {
                                     event.addField("operation", "write_target_config")
                                         .addField("target_id", fmt::format("{}", newTargetConfig.target_id))
                                         .addField("chain_id", static_cast<int64_t>(newTargetConfig.chain_id))
                                         .addField("disk_index", diskIndex)
                                         .addField("target_path", newTargetConfig.path.string())
                                         .addField("config_path", tempPath.string())
                                         .addField("errno", errorNumber)
                                         .addField("status_code", int64_t(StorageCode::kStorageInitFailed))
                                         .addField("error", msg)
                                         .addMetricTag(monitor::TagKey::kTag, "write_target_config");
                                   });
    XLOG(ERR, msg);
    return makeError(StorageCode::kStorageInitFailed, std::move(msg));
  }

  Path targetPath = newTargetConfig.path / kPhysicalConfigFileName;
  boost::system::error_code ec;
  boost::filesystem::rename(tempPath, targetPath, ec);
  if (UNLIKELY(ec.failed())) {
    auto msg = fmt::format("Re-write target config file {} failed, error: {}", targetPath.string(), ec.message());
    ImportantEvent::reportNoexcept(ImportantEvent::Type::DiskWriteFailure,
                                   "storage_target_config",
                                   [&](ImportantEvent &event) {
                                     event.addField("operation", "rename_target_config")
                                         .addField("target_id", fmt::format("{}", newTargetConfig.target_id))
                                         .addField("chain_id", static_cast<int64_t>(newTargetConfig.chain_id))
                                         .addField("disk_index", diskIndex)
                                         .addField("target_path", newTargetConfig.path.string())
                                         .addField("config_path", targetPath.string())
                                         .addField("source_path", tempPath.string())
                                         .addField("error_code", ec.value())
                                         .addField("status_code", int64_t(StorageCode::kStorageInitFailed))
                                         .addField("error", msg)
                                         .addMetricTag(monitor::TagKey::kTag, "rename_target_config");
                                   });
    XLOG(ERR, msg);
    return makeError(StorageCode::kStorageInitFailed, std::move(msg));
  }

  return Void{};
}

}  // namespace

StorageTarget::StorageTarget(const Config &config,
                             uint32_t diskIndex,
                             chunk_engine::Engine &engine,
                             std::string_view diskModel)
    : config_(config),
      diskIndex_(diskIndex),
      generationId_(++gGenerationId),
      engine_(engine),
      diskTag_(monitor::instanceTagSet(std::to_string(diskIndex))),
      writeTag_(diskTag_.newTagSet(monitor::TagKey::kTag, diskModel.substr(0, 16))),
      targetTag_(monitor::instanceTagSet(std::to_string(0))),
      syncingTargetTag_(monitor::instanceTagSet(std::to_string(0))) {}

void StorageTarget::initTargetTags() {
  targetTag_ = monitor::instanceTagSet(std::to_string(targetConfig_.target_id));
  syncingTargetTag_ = targetTag_.newTagSet(monitor::TagKey::kThread, "syncing");
}

Result<Void> StorageTarget::create(const PhysicalConfig &config) {
  const auto configPath = config.path / kPhysicalConfigFileName;
  auto exists = boostFilesystemExists(configPath);
  RETURN_AND_LOG_ON_ERROR(exists);
  if (*exists) {
    return makeError(StorageCode::kStorageInitFailed, fmt::format("Target config file {} already exists", configPath));
  }

  boost::system::error_code ec;
  targetConfig_ = config;
  targetConfig_.only_chunk_engine = true;
  boost::filesystem::create_directories(targetConfig_.path, ec);
  if (UNLIKELY(ec.failed())) {
    auto msg = fmt::format("target create directory {} failed: {}", targetConfig_.path.string(), ec.message());
    ImportantEvent::reportNoexcept(ImportantEvent::Type::DiskWriteFailure,
                                   "storage_target_config",
                                   [&](ImportantEvent &event) {
                                     event.addField("operation", "create_target_directory")
                                         .addField("target_id", fmt::format("{}", targetId()))
                                         .addField("chain_id", chainId().toUnderType())
                                         .addField("disk_index", diskIndex())
                                         .addField("target_path", targetConfig_.path.string())
                                         .addField("error_code", ec.value())
                                         .addField("status_code", int64_t(StorageCode::kChunkOpenFailed))
                                         .addField("error", msg)
                                         .addMetricTag(monitor::TagKey::kTag, "create_target_directory");
                                   });
    XLOG(ERR, msg);
    return makeError(StorageCode::kChunkOpenFailed, std::move(msg));
  }

  auto getDeviceUUIDResult = getDeviceUUID(targetConfig_.path);
  if (getDeviceUUIDResult) {
    targetConfig_.block_device_uuid = *getDeviceUUIDResult;
  } else if (targetConfig_.allow_disk_without_uuid) {
    targetConfig_.block_device_uuid = "";
  } else {
    RETURN_AND_LOG_ON_ERROR(getDeviceUUIDResult);
  }

  RETURN_AND_LOG_ON_ERROR(saveTargetConfig(targetConfig_, diskIndex()));
  initTargetTags();
  return Void{};
}

Result<Void> StorageTarget::load(const Path &path) {
  const auto targetConfigFilePath = path / kPhysicalConfigFileName;
  PhysicalConfig config;
  auto loadConfigResult = serde::fromTomlFile(config, targetConfigFilePath);
  if (UNLIKELY(!loadConfigResult)) {
    ImportantEvent::reportNoexcept(ImportantEvent::Type::DiskReadFailure,
                                   "storage_target_config",
                                   [&](ImportantEvent &event) {
                                     event.addField("operation", "load_target_config")
                                         .addField("disk_index", diskIndex())
                                         .addField("target_path", path.string())
                                         .addField("config_path", targetConfigFilePath.string())
                                         .addField("status_code", static_cast<int64_t>(loadConfigResult.error().code()))
                                         .addField("error", fmt::format("{}", loadConfigResult.error()))
                                         .addMetricTag(monitor::TagKey::kTag, "load_target_config");
                                   });
  }
  RETURN_AND_LOG_ON_ERROR(loadConfigResult);
  if (!config.only_chunk_engine) {
    auto msg =
        fmt::format("Cannot load {}: only_chunk_engine must be true. Migrate the legacy target before upgrading.",
                    targetConfigFilePath);
    XLOG(ERR, msg);
    return makeError(StorageCode::kStorageInitFailed, std::move(msg));
  }
  if (path != config.path) {
    auto msg = fmt::format("Path config mismatch {} != real {}", config.path, path);
    XLOG(ERR, msg);
    return makeError(StorageCode::kStorageInitFailed, std::move(msg));
  }

  auto getDeviceUUIDResult = getDeviceUUID(path);
  if (!getDeviceUUIDResult) {
    if (config.allow_disk_without_uuid) {
      getDeviceUUIDResult = "";
    } else {
      RETURN_AND_LOG_ON_ERROR(getDeviceUUIDResult);
    }
  }
  if (config.block_device_uuid != *getDeviceUUIDResult) {
    auto msg = fmt::format("UUID mismatch config {} != real {}", config.block_device_uuid, *getDeviceUUIDResult);
    XLOG(ERR, msg);
    return makeError(StorageCode::kStorageUUIDMismatch, std::move(msg));
  }

  // Keep the original namespace if an older target later moves to another chain.
  config.engine_id = config.prefix();
  targetConfig_ = std::move(config);
  initTargetTags();
  return Void{};
}

Result<Void> StorageTarget::setChainId(ChainId chainId, bool force /* = false */) {
  std::lock_guard lock(configMutex_);
  if (targetConfig_.chain_id != 0 && !force) {
    return Void{};
  }

  auto newTargetConfig = targetConfig_;
  newTargetConfig.chain_id = chainId;
  RETURN_AND_LOG_ON_ERROR(saveTargetConfig(newTargetConfig, diskIndex()));

  targetConfig_.chain_id = chainId;
  return Void{};
}

Result<Void> StorageTarget::setMaxDiskSpaceUsageRatio(double ratio) {
  std::lock_guard lock(configMutex_);

  auto newTargetConfig = targetConfig_;
  newTargetConfig.max_disk_space_usage_ratio = ratio;
  RETURN_AND_LOG_ON_ERROR(saveTargetConfig(newTargetConfig, diskIndex()));

  targetConfig_.max_disk_space_usage_ratio = ratio;
  return Void{};
}

void StorageTarget::aioPrepareBatchRead(std::span<AioReadJob *> jobs,
                                        bool readUncommitted /* = false */,
                                        bool updateAccessTsPrimary /* = false */,
                                        bool updateAccessTsSecondary /* = false */) {
  ChunkEngine::aioPrepareBatchRead(engine_,
                                   jobs,
                                   prefixId(),
                                   config_.use_buffer_io_for_read(),
                                   readUncommitted,
                                   updateAccessTsPrimary,
                                   updateAccessTsSecondary);

  auto length = 0ul;
  for (auto job : jobs) {
    length += job->alignedLength();
  }
  // NOTE: always call addSample(val, tag) instead of caching the TagRef returned by
  // getRecoderWithTag(): a cached ref becomes permanently detached from collection
  // once the periodic cleaner erases the inactive sub-recorder (idle for >5min).
  aioReadCountPerDisk.addSample(jobs.size(), diskTag_);
  aioReadBytesPerDisk.addSample(length, diskTag_);
}

void StorageTarget::updateChunk(UpdateJob &job) {
  auto result = ChunkEngine::update(engine_, job, prefixId(), config_);
  if (LIKELY(result.hasValue())) {
    if (job.options().isSyncing) {
      storageUpdateReplace.addSample(1);
    }
    if (job.updateIO().isWrite()) {
      storageWriteTimes.addSample(1);
    } else if (job.updateIO().isRemove()) {
      storageRemoveTimes.addSample(1);
    } else if (job.updateIO().isExtend()) {
      storageTruncateTimes.addSample(1);
    }
  } else {
    uint32_t code = result.error().code();
    switch (code) {
      case StorageCode::kChecksumMismatch:
        storageUpdateChecksumMismatch.addSample(1);
        if (!job.requestCtx().debugFlags.faultInjectionEnabled()) {
          const auto &updateIO = job.updateIO();
          const auto source = job.state().checksumMismatchSource;
          const bool storedDataRead = source == UpdateChecksumMismatchSource::StoredDataRead;
          const auto eventType =
              storedDataRead ? ImportantEvent::Type::ReadChecksumMismatch : ImportantEvent::Type::WriteChecksumMismatch;
          const std::string_view operation = storedDataRead ? "copy_on_write_read" : "client_write";
          const std::string_view sourceName = storedDataRead ? "stored_data_read"
                                              : source == UpdateChecksumMismatchSource::IncomingWrite ? "incoming_write"
                                                                                                      : "unknown";
          ImportantEvent::reportNoexcept(eventType, "chunk_engine_update", [&](ImportantEvent &event) {
            event.addField("operation", std::string(operation))
                .addField("checksum_source", std::string(sourceName))
                .addField("target_id", fmt::format("{}", targetId()))
                .addField("chain_id", updateIO.key.vChainId.chainId.toUnderType())
                .addField("disk_index", diskIndex())
                .addField("target_path", path().string())
                .addField("chunk_id", fmt::format("{}", updateIO.key.chunkId))
                .addField("offset", updateIO.offset)
                .addField("length", updateIO.length)
                .addField("expected_checksum", fmt::format("{}", job.state().checksumMismatchExpected))
                .addField("actual_checksum", fmt::format("{}", job.state().checksumMismatchActual))
                .addField("status_code", static_cast<int64_t>(result.error().code()))
                .addField("error", fmt::format("{}", result.error()))
                .addMetricTag(monitor::TagKey::kTag, operation);
          });
        }
        break;

      case StorageCode::kChunkCommittedUpdate:
        storageUpdateCommitted.addSample(1);
        break;

      case StorageCode::kChunkMissingUpdate:
        storageUpdateMissing.addSample(1);
        break;

      default:
        break;
    }
  }
  job.setResult(std::move(result));
}

void StorageTarget::discardChunks(UpdateJob &job) {
  std::vector<chunk_engine::WritingChunk *> chunks;
  chunks.reserve(list_length(job.commitCtx()));
  LIST_FOREACH(item, job.commitCtx()) {
    if (auto *chunk = item->chunk.releaseWritingChunk()) {
      chunks.push_back(chunk);
    }
  }

  std::string error;
  if (!chunks.empty()) {
    engine_.discard_raw_chunks({chunks.data(), chunks.size()}, error);
  }
  if (error.empty()) {
    job.setResult(0);
  } else {
    job.setResult(makeError(StorageCode::kChunkMetadataSetError, std::move(error)));
  }
}

// commit chunks.
void StorageTarget::commitChunks(std::span<UpdateJob *> jobs) {
  ChunkEngine::batchPersistAndCommit(engine_, jobs, config_.kv_store().sync_when_write());
  for (auto job : jobs) {
    job->wakeUp();
  }
}

Result<std::vector<std::pair<ChunkId, ChunkMetadata>>> StorageTarget::queryChunks(const ChunkIdRange &chunkIdRange) {
  RETURN_ON_ERROR(validateChunkIdRangeEncoding(chunkIdRange));
  if (chunkIdRange.maxNumChunkIdsToProcess == 0 || chunkIdRange.begin >= chunkIdRange.end) {
    return std::vector<std::pair<ChunkId, ChunkMetadata>>{};
  }

  auto pointQueryStrategy = config_.point_query_strategy();
  if ((pointQueryStrategy == PointQueryStrategy::CLASSIC && !chunkIdRange.begin.isOrdered() &&
       chunkIdRange.begin.incrementedAsBigEndian() == chunkIdRange.end) ||
      (pointQueryStrategy == PointQueryStrategy::MODERN &&
       chunkIdRange.begin.rangeEndForCurrentChunk() == chunkIdRange.end)) {
    auto reportGuard = pointQueryRecorder.record();
    auto result = queryChunk(chunkIdRange.begin);
    if (result.hasValue()) {
      reportGuard.succ();
      return std::vector<std::pair<ChunkId, ChunkMetadata>>(1, std::make_pair(chunkIdRange.begin, *result));
    } else if (result.error().code() == StorageCode::kChunkMetadataNotFound) {
      reportGuard.succ();
      return std::vector<std::pair<ChunkId, ChunkMetadata>>{};
    } else {
      return makeError(std::move(result.error()));
    }
  }
  auto result = ChunkEngine::queryChunks(engine_, chunkIdRange, prefixId());
  if (UNLIKELY(!result)) {
    reportMetadataFailure(*this, "query_chunks", result.error());
  }
  return result;
}

Result<std::vector<std::vector<std::pair<ChunkId, ChunkMetadata>>>> StorageTarget::batchQueryChunks(
    const std::vector<ChunkIdRange> &chunkIdRanges) {
  auto result = ChunkEngine::batchQueryChunks(engine_, chunkIdRanges, prefixId());
  if (UNLIKELY(!result)) {
    reportMetadataFailure(*this, "batch_query_chunks", result.error());
  }
  return result;
}

Result<std::vector<ChunkMeta>> StorageTarget::queryChunksByTimestamp(const TimestampRange &range, uint32_t maxCount) {
  auto result = ChunkEngine::queryChunksByTimestamp(engine_, range, maxCount, prefixId());
  if (UNLIKELY(!result)) {
    reportMetadataFailure(*this, "query_chunks_by_timestamp", result.error());
  }
  return result;
}

Result<ChunkMetadata> StorageTarget::queryChunk(const ChunkId &chunkId) {
  auto result = ChunkEngine::queryChunk(engine_, chunkId, prefixId());
  if (UNLIKELY(!result)) {
    reportMetadataFailure(*this, "query_chunk", result.error());
  }
  return result;
}

Result<Void> StorageTarget::getAllMetadata(ChunkMetaVector &metadataVec,
                                           const ChunkId *pageBegin,
                                           std::optional<uint32_t> maxCount) {
  auto result = ChunkEngine::getAllMetadata(engine_, prefixId(), metadataVec, pageBegin, maxCount);
  if (UNLIKELY(!result)) {
    reportMetadataFailure(*this, "get_all_metadata", result.error());
  }
  return result;
}

Result<std::optional<ChunkId>> StorageTarget::nextMetadataChunkId(const ChunkId &lastId) {
  ChunkMetaVector tail;
  RETURN_ON_ERROR(getAllMetadata(tail, &lastId, 2));
  // The seek is inclusive. If lastId was deleted, the first result already follows it.
  for (auto &meta : tail) {
    if (meta.chunkId != lastId) return std::optional(std::move(meta.chunkId));
  }
  return std::optional<ChunkId>{};
}

Result<SyncChunkPage> StorageTarget::querySyncChunkPage(const SyncChunkBoundary &begin,
                                                        const SyncChunkBoundary &upperBound,
                                                        uint32_t maxCommitted) {
  auto result = ChunkEngine::querySyncChunkPage(engine_, prefixId(), begin, upperBound, maxCommitted);
  if (UNLIKELY(!result)) {
    reportMetadataFailure(*this, "query_sync_chunk_page", result.error());
  }
  return result;
}

Result<Void> StorageTarget::resetUncommitted(ChainVer chainVer) {
  auto result = ChunkEngine::resetUncommittedChunks(engine_, prefixId(), chainVer);
  if (UNLIKELY(!result)) {
    reportMetadataFailure(*this, "reset_uncommitted", result.error());
  }
  return result;
}

void StorageTarget::recordRealRead(uint32_t bytes, Duration latency) const {
  aioReadSuccBytesPerDisk.addSample(bytes, diskTag_);
  aioReadSuccLatencyPerDisk.addSample(latency, diskTag_);
  aioReadSuccBytesPerTarget.addSample(bytes, targetTag_);
}

}  // namespace hf3fs::storage
