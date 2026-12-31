#include "ChunkEngine.h"

#include <atomic>
#include <cstring>

#include "chunk_engine/src/cxx.rs.h"
#include "fbs/storage/Common.h"
#include "storage/store/StorageTarget.h"
#include "storage/update/UpdateJob.h"

namespace hf3fs::storage {
namespace {

std::atomic<uint64_t> nextRocksDBRecorderId{1};

monitor::OperationRecorder storageUpdateRecorder{"storage.engine_update", std::nullopt, /*recordErrorCode=*/true};
monitor::OperationRecorder storageRemoveRecorder{"storage.engine_remove", std::nullopt, /*recordErrorCode=*/true};
monitor::OperationRecorder storageTruncateRecorder{"storage.engine_truncate", std::nullopt, /*recordErrorCode=*/true};
monitor::DistributionRecorder storageBatchUpdateSizeDist{"storage.engine_update.dist"};
monitor::DistributionRecorder storageBatchUpdateInlineSizeDist{"storage.engine_update.inline_dist"};
monitor::OperationRecorder storageBatchCommitRecorder{"storage.engine_batch_commit",
                                                      std::nullopt,
                                                      /*recordErrorCode=*/true};
monitor::DistributionRecorder storageBatchCommitSizeDist{"storage.engine_batch_commit.dist"};
monitor::DistributionRecorder storageBatchCommitWriteBatchSizeDist{"storage.engine_batch_commit.write_batch_size"};
monitor::OperationRecorder storageBatchCommitPrepareRecorder{"storage.engine_batch_commit.commit_prepare"};
monitor::OperationRecorder storageBatchCommitPersistPrepareRecorder{"storage.engine_batch_commit.persist_prepare"};
monitor::OperationRecorder storageBatchCommitRocksDBRecorder{"storage.engine_batch_commit.rocksdb_update"};
monitor::OperationRecorder storageBatchCommitFinishRecorder{"storage.engine_batch_commit.commit_finish"};
monitor::OperationRecorder storageBatchCommitPersistFinishRecorder{"storage.engine_batch_commit.persist_finish"};
monitor::OperationRecorder storageWriteRecord{"storage.pwrite"};
monitor::CountRecorder storageWriteBytes{"storage.pwrite.bytes"};
monitor::CountRecorder storageWriteBatchBytes{"storage.write_batch.bytes"};
// Approximate disk writes: chunk pwrite (including relocation), serialized RocksDB batches, flushes, and compactions.
monitor::CountRecorder storageDiskWriteBytes{"storage.disk_write.bytes"};
// Logical user payload accepted by successful WRITE updates, including inline chunks.
monitor::CountRecorder storageUserWriteBytes{"storage.user_write.bytes"};
monitor::OperationRecorder compactGroupsRecorder{"storage.compact_groups"};
monitor::OperationRecorder compactUltraGroupsRecorder{"storage.compact_ultra_groups"};
monitor::CountRecorder compactGroupsWriteBytes{"storage.compact_groups.write_bytes"};
monitor::CountRecorder compactUltraGroupsWriteBytes{"storage.compact_ultra_groups.write_bytes"};

// for chunk engine.
monitor::CountRecorder copy_on_write_times("storage.chunk_engine.copy_on_write_times");
monitor::CountRecorder copy_on_write_read_bytes("storage.chunk_engine.copy_on_write_read_bytes");
monitor::CountRecorder checksum_reuse("storage.chunk_engine.checksum_reuse");
monitor::CountRecorder checksum_combine("storage.chunk_engine.checksum_combine");
monitor::CountRecorder checksum_recalculate("storage.chunk_engine.checksum_recalculate");
monitor::CountRecorder safe_write_direct_append("storage.chunk_engine.safe_write_direct_append");
monitor::CountRecorder safe_write_indirect_append("storage.chunk_engine.safe_write_indirect_append");
monitor::CountRecorder safe_write_truncate_shorten("storage.chunk_engine.safe_write_truncate_shorten");
monitor::CountRecorder safe_write_truncate_extend("storage.chunk_engine.safe_write_truncate_extend");
monitor::CountRecorder safe_write_read_tail_times("storage.chunk_engine.safe_write_read_tail_times");
monitor::CountRecorder safe_write_read_tail_bytes("storage.chunk_engine.safe_write_read_tail_bytes");
monitor::CountRecorder allocate_times("storage.chunk_engine.allocate_times");
monitor::CountRecorder pwrite_times("storage.chunk_engine.pwrite_times");
monitor::CountRecorder get_access_timestamp_stall("storage.chunk_engine.get_access_timestamp_stall");
monitor::OperationRecorder allocate_chunk("storage.allocate_chunk");
monitor::OperationRecorder meta_lock("storage.engine_update.meta_lock");
monitor::OperationRecorder meta_lookup("storage.engine_update.meta_lookup");
monitor::OperationRecorder read_chunk("storage.engine_update.read");

monitor::TagSet diskMetricTag(uint32_t diskIndex, std::string_view diskModel) {
  return monitor::instanceTagSet(std::to_string(diskIndex)).newTagSet(monitor::TagKey::kTag, diskModel.substr(0, 16));
}

}  // namespace

ChunkEngine::RocksDBRecorders::RocksDBRecorders(const chunk_engine::Engine &engine,
                                                uint32_t diskIndex,
                                                std::string_view diskModel,
                                                rocksdb_internal::StatsLevel rocksdbStatsLevel)
    : RocksDBRecorders(engine,
                       diskMetricTag(diskIndex, diskModel),
                       nextRocksDBRecorderId.fetch_add(1, std::memory_order_relaxed),
                       rocksdbStatsLevel) {}

ChunkEngine::RocksDBRecorders::RocksDBRecorders(const chunk_engine::Engine &engine,
                                                const monitor::TagSet &diskTag,
                                                uint64_t recorderId,
                                                rocksdb_internal::StatsLevel rocksdbStatsLevel)
    : dbGet("storage.rocksdb.db.get", diskTag.newTagSet(monitor::TagKey::kThread, std::to_string(recorderId))),
      dbSeek("storage.rocksdb.db.seek", diskTag.newTagSet(monitor::TagKey::kThread, std::to_string(recorderId))),
      blockCacheHit("storage.rocksdb.block.cache.hit",
                    diskTag.newTagSet(monitor::TagKey::kThread, std::to_string(recorderId))),
      blockCacheMiss("storage.rocksdb.block.cache.miss",
                     diskTag.newTagSet(monitor::TagKey::kThread, std::to_string(recorderId))),
      dbWriteBytes("storage.rocksdb.db.write.bytes",
                   diskTag.newTagSet(monitor::TagKey::kThread, std::to_string(recorderId))),
      dbWrite("storage.rocksdb.db.write", diskTag.newTagSet(monitor::TagKey::kThread, std::to_string(recorderId))),
      walSync("storage.rocksdb.wal.file.sync", diskTag.newTagSet(monitor::TagKey::kThread, std::to_string(recorderId))),
      immutableMemtables("storage.rocksdb.memtable.immutable.count",
                         diskTag.newTagSet(monitor::TagKey::kThread, std::to_string(recorderId)),
                         /*reportZero=*/true),
      flush("storage.rocksdb.flush.bytes", diskTag.newTagSet(monitor::TagKey::kThread, std::to_string(recorderId))),
      level0Files("storage.rocksdb.level0.file.count",
                  diskTag.newTagSet(monitor::TagKey::kThread, std::to_string(recorderId)),
                  /*reportZero=*/true),
      compaction("storage.rocksdb.compaction.bytes",
                 diskTag.newTagSet(monitor::TagKey::kThread, std::to_string(recorderId))),
      stallMicros("storage.rocksdb.stall.micros",
                  diskTag.newTagSet(monitor::TagKey::kThread, std::to_string(recorderId)),
                  /*reportZero=*/true),
      engine_(engine) {
  // Each engine's recorders share one process-wide unique ID, including when engines are reopened.
  // The total uses only the disk index and model, without the recorder ID.
  dbGet.setLambda([this] {
    auto sample = engine_.take_raw_rocksdb_db_get_count_micros();
    return monitor::CountAndMicrosRecorder::Values{
        .count = static_cast<int64_t>(sample.count),
        .micros = static_cast<int64_t>(sample.total_us),
    };
  });
  dbSeek.setLambda([this] {
    auto sample = engine_.take_raw_rocksdb_db_seek_count_micros();
    return monitor::CountAndMicrosRecorder::Values{
        .count = static_cast<int64_t>(sample.count),
        .micros = static_cast<int64_t>(sample.total_us),
    };
  });
  blockCacheHit.setLambda(
      [this]() -> int64_t { return static_cast<int64_t>(engine_.take_raw_rocksdb_block_cache_hit_count()); });
  blockCacheMiss.setLambda(
      [this]() -> int64_t { return static_cast<int64_t>(engine_.take_raw_rocksdb_block_cache_miss_count()); });
  dbWriteBytes.setLambda(
      [this]() -> int64_t { return static_cast<int64_t>(engine_.take_raw_rocksdb_db_write_bytes()); });
  dbWrite.setLambda([this] {
    auto sample = engine_.take_raw_rocksdb_db_write_count_micros();
    return monitor::CountAndMicrosRecorder::Values{
        .count = static_cast<int64_t>(sample.count),
        .micros = static_cast<int64_t>(sample.total_us),
    };
  });
  walSync.setLambda([this] {
    auto sample = engine_.take_raw_rocksdb_wal_sync_count_micros();
    return monitor::CountAndMicrosRecorder::Values{
        .count = static_cast<int64_t>(sample.count),
        .micros = static_cast<int64_t>(sample.total_us),
    };
  });
  immutableMemtables.setLambda(
      [this]() -> int64_t { return static_cast<int64_t>(engine_.raw_rocksdb_immutable_memtable_count()); });
  flush.setLambda([this, tag = diskTag]() -> int64_t {
    auto bytes = engine_.take_raw_rocksdb_flush_write_bytes();
    storageDiskWriteBytes.addSample(bytes, tag);
    return bytes;
  });
  level0Files.setLambda([this]() -> int64_t { return static_cast<int64_t>(engine_.raw_rocksdb_level0_file_count()); });
  compaction.setLambda([this, tag = diskTag]() -> int64_t {
    auto bytes = engine_.take_raw_rocksdb_compaction_write_bytes();
    storageDiskWriteBytes.addSample(bytes, tag);
    return bytes;
  });
  setRocksdbStatsLevel(rocksdbStatsLevel);
}

void ChunkEngine::RocksDBRecorders::setRocksdbStatsLevel(rocksdb_internal::StatsLevel rocksdbStatsLevel) {
  if (rocksdbStatsLevel == rocksdb_internal::StatsLevel::kDisableAll) {
    stallMicros.reset();
  } else {
    stallMicros.setLambda(
        [this]() -> int64_t { return static_cast<int64_t>(engine_.take_raw_rocksdb_stall_micros()); });
  }
}

size_t ChunkEngine::compactGroups(const chunk_engine::Engine &engine,
                                  Size maxReservedBytes,
                                  bool ultraGroup,
                                  uint32_t diskIndex,
                                  std::string_view diskModel) {
  auto tag = diskMetricTag(diskIndex, diskModel);

  auto guard = (ultraGroup ? compactUltraGroupsRecorder : compactGroupsRecorder).record(tag);
  auto result = engine.compact_groups(maxReservedBytes, ultraGroup);
  if (result.compacted_groups > 0) {
    guard.succ();
  } else {
    guard.dismiss();
  }

  // The engine can issue chunk-file writes before a group scan fails.
  if (result.write_bytes > 0) {
    (ultraGroup ? compactUltraGroupsWriteBytes : compactGroupsWriteBytes).addSample(result.write_bytes, tag);
    storageDiskWriteBytes.addSample(result.write_bytes, tag);
  }
  return result.compacted_groups;
}

Result<SyncChunkPage> ChunkEngine::querySyncChunkPage(chunk_engine::Engine &engine,
                                                      PrefixId prefixId,
                                                      const SyncChunkBoundary &begin,
                                                      const SyncChunkBoundary &upperBound,
                                                      uint32_t maxCommitted) {
  if (!begin.valid() || !upperBound.valid() || upperBound < begin || maxCommitted == 0) {
    return makeError(StatusCode::kInvalidArg, "invalid sync chunk page range or limit");
  }

  auto toRawBoundary = [](const SyncChunkBoundary &boundary) {
    chunk_engine::RawSyncChunkBoundary raw;
    switch (boundary.kind) {
      case SyncChunkBoundaryKind::Start:
        raw.kind = chunk_engine::RawSyncChunkBoundaryKind::Start;
        break;
      case SyncChunkBoundaryKind::ChunkId:
        raw.kind = chunk_engine::RawSyncChunkBoundaryKind::ChunkId;
        raw.chunk_id.reserve(boundary.chunkId.size());
        for (auto byte : boundary.chunkId) {
          raw.chunk_id.push_back(static_cast<uint8_t>(byte));
        }
        break;
      case SyncChunkBoundaryKind::End:
        raw.kind = chunk_engine::RawSyncChunkBoundaryKind::End;
        break;
    }
    return raw;
  };
  auto rawBegin = toRawBoundary(begin);
  auto rawUpperBound = toRawBoundary(upperBound);
  rust::Slice<const uint8_t> prefix{reinterpret_cast<const uint8_t *>(&prefixId), sizeof(prefixId)};
  std::string error;
  auto rawPage = engine.query_raw_sync_chunk_page(prefix, rawBegin, rawUpperBound, maxCommitted, error);
  if (UNLIKELY(!error.empty())) {
    return makeError(StorageCode::kChunkMetadataGetError, std::move(error));
  }

  SyncChunkPage page;
  const auto rawEnd = rawPage->covered_end();
  switch (rawEnd.kind) {
    case chunk_engine::RawSyncChunkBoundaryKind::Start:
      page.coveredEnd = SyncChunkBoundary::start();
      break;
    case chunk_engine::RawSyncChunkBoundaryKind::ChunkId:
      page.coveredEnd = SyncChunkBoundary::fromChunkId(
          std::string_view(reinterpret_cast<const char *>(rawEnd.chunk_id.data()), rawEnd.chunk_id.size()));
      break;
    case chunk_engine::RawSyncChunkBoundaryKind::End:
      page.coveredEnd = SyncChunkBoundary::end();
      break;
    default:
      return makeError(StorageCode::kChunkMetadataGetError, "invalid sync chunk page boundary from engine");
  }
  page.reachedUpperBound = rawPage->reached_upper_bound();
  page.entries.reserve(rawPage->len());
  for (size_t i = 0; i < rawPage->len(); ++i) {
    const auto chunkId = rawPage->chunk_id(i);
    const auto meta = rawPage->chunk_meta(i);
    auto &entry = page.entries.emplace_back();
    entry.chunkId = ChunkId(std::string_view(reinterpret_cast<const char *>(chunkId.data()), chunkId.size()));
    entry.updateVer = ChunkVer{meta.chunk_ver};
    entry.commitVer = ChunkVer{meta.uncommitted ? meta.chunk_ver - 1 : meta.chunk_ver};
    entry.chainVer = ChainVer{meta.chain_ver};
    entry.chunkState = meta.uncommitted ? ChunkState::CLEAN : ChunkState::COMMIT;
    entry.checksum = ChecksumInfo{ChecksumType::CRC32C, ~meta.checksum};
  }
  return page;
}

void ChunkEngine::aioPrepareBatchRead(chunk_engine::Engine &engine,
                                      std::span<AioReadJob *> jobs,
                                      PrefixId prefixId,
                                      bool useBufferIO,
                                      bool readUncommitted,
                                      bool updateAccessTsPrimary,
                                      bool updateAccessTsSecondary) {
  // 1. reserve buf capacity.
  thread_local std::string buf;
  auto l = 0;
  for (auto job : jobs) {
    l += 1 + sizeof(ChainId) + job->readIO().key.chunkId.data().size();
  }
  buf.reserve(l);
  buf.clear();

  // 2. init reqs.
  thread_local std::vector<chunk_engine::GetReq> reqs;
  reqs.clear();

  for (auto job : jobs) {
    if (job->state().chunkHolder.has_chunk()) {
      continue;
    }

    reqs.emplace_back();
    auto &req = reqs.back();

    buf.push_back(0);
    auto offset = buf.size();

    const auto &key = job->readIO().key;
    buf.append((const char *)&prefixId, sizeof(prefixId));
    buf.append(key.chunkId.data());

    req.chunk_id = toSlice(buf, offset);
    req.chunk_ptr = nullptr;
    // Per-chunk access timestamp flags: merge ReadIO::flags with the request-level FeatureFlags.
    auto readFlags = static_cast<uint8_t>(job->readIO().flags);
    req.update_primary_ts =
        updateAccessTsPrimary || (readFlags & static_cast<uint8_t>(ReadFlags::UPDATE_ACCESS_TS_PRIMARY));
    req.update_secondary_ts =
        updateAccessTsSecondary || (readFlags & static_cast<uint8_t>(ReadFlags::UPDATE_ACCESS_TS_SECONDARY));
  }

  // 3. get chunks.
  if (reqs.empty()) {
    // already has all chunks.
  } else if (jobs.size() == reqs.size()) {
    // need query all chunks.
    std::string error;
    auto stalled = engine.get_raw_chunks(toSlice(reqs), readUncommitted, error);
    if (stalled) {
      get_access_timestamp_stall.addSample(1);
    }
    if (!error.empty()) {
      for (auto job : jobs) {
        job->state().preparedResult = makeError(StorageCode::kChunkMetadataGetError, error);
      }
      return;
    }

    for (auto idx = 0ul; idx < jobs.size(); ++idx) {
      auto job = jobs[idx];
      auto chunk = reqs[idx].chunk_ptr;

      if (chunk == nullptr) {
        job->state().preparedResult = makeError(StorageCode::kChunkMetadataNotFound);
        continue;
      }

      auto &state = job->state();
      state.chunkHolder.set(&engine, chunk);
      job->state().preparedResult = Void{};
    }
  } else {
    XLOGF(DFATAL, "invalid aioPrepareBatchRead");
    for (auto job : jobs) {
      job->state().preparedResult = makeError(StorageCode::kChunkMetadataGetError);
    }
    return;
  }

  for (auto &job : jobs) {
    auto &result = job->result();
    auto &state = job->state();
    auto chunk = state.chunkHolder.chunk();
    if (chunk == nullptr) {
      job->state().preparedResult = makeError(StorageCode::kChunkMetadataNotFound);
      continue;
    }

    auto &meta = chunk->raw_meta();
    auto etag = chunk->raw_etag();
    if (readUncommitted && chunk->uncommitted()) {
      result.commitVer = ChunkVer{meta.chunk_ver - 1};
    } else {
      result.commitVer = ChunkVer{meta.chunk_ver};
    }
    result.updateVer = ChunkVer{meta.chunk_ver};
    result.commitChainVer = ChainVer{meta.chain_ver};
    result.etag.assign(etag.begin(), etag.end());
    result.chunkTotalLen = meta.len;
    result.timestamp = UtcTime::fromMicroseconds(meta.timestamp);
    result.accessCount = chunk->raw_access_count();
    result.accessTimestamp = AccessTimestamp{chunk->raw_access_timestamp()};
    state.chunkLen = meta.len;
    state.chunkChecksum = ChecksumInfo{ChecksumType::CRC32C, ~meta.checksum};

    if (!chunk->raw_fragment_checksums().empty() && meta.len > chunk->raw_fragment_checksums().size() * kFragmentSize) {
      job->state().preparedResult = makeError(StorageCode::kChunkMetadataGetError, "invalid fragment checksums");
      continue;
    }

    job->updateReadLength();
    state.useBufferIO = useBufferIO;
  }
}

Result<uint32_t> ChunkEngine::update(chunk_engine::Engine &engine,
                                     UpdateJob &job,
                                     PrefixId prefixId,
                                     const Config &config) {
  // 1. prepare.
  const auto &updateIO = job.updateIO();
  const auto &chunkId = updateIO.key.chunkId;
  const auto &options = job.options();
  const auto &state = job.state();
  auto &result = job.result();

  const auto &tag = job.target()->writeTag();
  auto recordGuard = updateIO.isWrite()    ? storageUpdateRecorder.record(tag)
                     : updateIO.isRemove() ? storageRemoveRecorder.record(tag)
                                           : storageTruncateRecorder.record(tag);

  std::string key;
  key.reserve(sizeof(prefixId) + chunkId.data().size());
  key.append((const char *)&prefixId, sizeof(prefixId));
  key.append(chunkId.data());

  // 2. start update.
  chunk_engine::UpdateReq req{};
  if (updateIO.isTruncate()) {
    req.is_truncate = true;
  } else if (updateIO.isRemove()) {
    req.is_remove = true;
  } else if (updateIO.isExtend()) {
    req.is_truncate = true;
    req.is_extend = true;
  }
  req.is_syncing = options.isSyncing;
  req.update_ver = updateIO.updateVer;
  req.chain_ver = job.commitChainVer();
  if (req.is_truncate) {
    req.checksum = 0;
  } else if (updateIO.checksum.type == ChecksumType::CRC32C) {
    req.checksum = ~updateIO.checksum.value;
  } else if (state.data) {
    req.without_checksum = true;
  }
  if (updateIO.isWrite()) {
    req.length = updateIO.length;
    req.offset = updateIO.offset;
  } else {
    req.length = 0;
    req.offset = updateIO.length;
  }
  req.data = reinterpret_cast<uint64_t>(state.data);
  req.last_request_id = job.requestCtx().tag.requestId;
  auto clientId = job.requestCtx().tag.clientId.uuid.asStringView();
  req.last_client_low = *(const uint64_t *)clientId.data();
  req.last_client_high = *(const uint64_t *)(clientId.data() + 8);
  req.expected_tag = toSlice(updateIO.expectedTag);
  req.desired_tag = toSlice(updateIO.desiredTag);
  req.fail_if_exists = uint8_t(updateIO.flags) & uint8_t(UpdateFlags::FailIfExists);
  req.inline_chunk = uint8_t(updateIO.flags) & uint8_t(UpdateFlags::InlineChunk);
  req.is_put = uint8_t(updateIO.flags) & uint8_t(UpdateFlags::PutChunk);
  req.tag_match_or_create = uint8_t(updateIO.flags) & uint8_t(UpdateFlags::TagMatchOrCreate);
  req.use_normal_fd = config.use_buffer_io_for_write();
  req.exact_chunk_size = config.exact_chunk_size() || (uint8_t(updateIO.flags) & uint8_t(UpdateFlags::ExactChunkSize));
  req.disable_append_optimization = !config.enable_append_optimization();
  req.use_64kib_extents = config.use_64kib_extents();
  req.max_access_timestamp = updateIO.maxAccessTimestamp;
  req.access_timestamp = updateIO.accessTimestamp.raw();

  std::string error{};
  auto chunk = engine.update_raw_chunk(toSlice(key), req, error);
  switch (req.out_checksum_mismatch_source) {
    case static_cast<uint8_t>(UpdateChecksumMismatchSource::IncomingWrite):
      job.state().checksumMismatchSource = UpdateChecksumMismatchSource::IncomingWrite;
      break;
    case static_cast<uint8_t>(UpdateChecksumMismatchSource::StoredDataRead):
      job.state().checksumMismatchSource = UpdateChecksumMismatchSource::StoredDataRead;
      break;
    default:
      job.state().checksumMismatchSource = UpdateChecksumMismatchSource::Unknown;
      break;
  }
  if (job.state().checksumMismatchSource != UpdateChecksumMismatchSource::Unknown) {
    job.state().checksumMismatchExpected = ChecksumInfo{ChecksumType::CRC32C, ~req.out_checksum_mismatch_expected};
    job.state().checksumMismatchActual = ChecksumInfo{ChecksumType::CRC32C, ~req.out_checksum_mismatch_actual};
  }
  switch (req.out_io_error_source) {
    case static_cast<uint8_t>(UpdateIoErrorSource::Write):
      job.state().ioErrorSource = UpdateIoErrorSource::Write;
      break;
    case static_cast<uint8_t>(UpdateIoErrorSource::StoredDataRead):
      job.state().ioErrorSource = UpdateIoErrorSource::StoredDataRead;
      break;
    default:
      job.state().ioErrorSource = UpdateIoErrorSource::Unknown;
      break;
  }
  result.updateVer = ChunkVer{req.out_commit_ver};
  result.commitVer = ChunkVer{req.out_commit_ver - 1};
  result.commitChainVer = ChainVer{req.out_chain_ver};
  if (req.is_remove && req.out_non_existent) {
    result.checksum = ChecksumInfo{ChecksumType::NONE, 0};
  } else {
    result.checksum = ChecksumInfo{ChecksumType::CRC32C, ~req.out_checksum};
  }

  if (UNLIKELY(!error.empty())) {
    auto errorCode = req.out_error_code;
    if (errorCode == StorageCode::kChunkWriteFailed &&
        job.state().ioErrorSource == UpdateIoErrorSource::StoredDataRead) {
      errorCode = StorageCode::kChunkReadFailed;
    }
    if (errorCode == StorageCode::kChunkETagMismatch) {
      if (req.out_non_existent) {
        recordGuard.reportWithCode(StorageCode::kChunkMetadataNotFound);
        return makeError(StorageCode::kChunkMetadataNotFound);
      }
    }
    result.etag.assign((const char *)req.out_etag.data(), req.out_etag.size());
    recordGuard.reportWithCode(errorCode);
    return makeError(errorCode, std::move(error));
  }

  auto etag = chunk->raw_etag();
  result.etag.assign(etag.begin(), etag.end());
  result.timestamp = UtcTime::fromMicroseconds(chunk->raw_meta().timestamp);
  result.accessCount = chunk->raw_access_count();
  result.accessTimestamp = AccessTimestamp{chunk->raw_access_timestamp()};
  job.chunkHolder().set(&engine, chunk);

  // report metrics.
  if (updateIO.isWrite()) {
    if (req.inline_chunk) {
      storageBatchUpdateInlineSizeDist.addSample(req.length, tag);
    } else {
      storageBatchUpdateSizeDist.addSample(req.length, tag);
    }
  }
  copy_on_write_times.addSample(req.copy_on_write_times, tag);
  copy_on_write_read_bytes.addSample(req.copy_on_write_read_bytes, tag);
  checksum_reuse.addSample(req.checksum_reuse, tag);
  checksum_combine.addSample(req.checksum_combine, tag);
  checksum_recalculate.addSample(req.checksum_recalculate, tag);
  safe_write_direct_append.addSample(req.safe_write_direct_append, tag);
  safe_write_indirect_append.addSample(req.safe_write_indirect_append, tag);
  safe_write_truncate_shorten.addSample(req.safe_write_truncate_shorten, tag);
  safe_write_truncate_extend.addSample(req.safe_write_truncate_extend, tag);
  safe_write_read_tail_times.addSample(req.safe_write_read_tail_times, tag);
  safe_write_read_tail_bytes.addSample(req.safe_write_read_tail_bytes, tag);
  allocate_times.addSample(req.allocate_times, tag);
  pwrite_times.addSample(req.pwrite_times, tag);

  if (req.meta_lock_times != 0) {
    meta_lock.recordLatency(std::chrono::microseconds(req.meta_lock_latency), tag);
  }
  if (req.meta_lookup_times != 0) {
    meta_lookup.recordLatency(std::chrono::microseconds(req.meta_lookup_latency), tag);
  }
  if (req.pread_times != 0) {
    read_chunk.recordLatency(std::chrono::microseconds(req.pread_latency), tag);
  }
  auto length = updateIO.isWrite() && !req.inline_chunk ? req.length : 0;
  if (req.pwrite_times != 0) {
    storageWriteBytes.addSample(length, tag);
    storageWriteRecord.recordLatency(std::chrono::microseconds(req.pwrite_latency), tag);
    storageDiskWriteBytes.addSample(length, tag);
  }
  if (req.allocate_times != 0) {
    allocate_chunk.recordLatency(std::chrono::microseconds(req.allocate_latency), tag);
  }

  recordGuard.succ();
  if (updateIO.isWrite() && req.length != 0) {
    storageUserWriteBytes.addSample(req.length, tag);
  }
  if (updateIO.isTruncate() || updateIO.isExtend()) {
    return chunk->raw_meta().len;
  }
  return updateIO.length;
}

void ChunkEngine::batchPersistAndCommit(chunk_engine::Engine &engine, std::span<UpdateJob *> jobs, bool sync) {
  const monitor::TagSet emptyTag;
  const auto &tag = jobs.empty() ? emptyTag : jobs.front()->target()->writeTag();
  auto recordGuard = storageBatchCommitRecorder.record(tag);
  storageBatchCommitSizeDist.addSample(jobs.size(), tag);

  std::vector<chunk_engine::WritingChunk *> persistReqs;
  std::vector<chunk_engine::WritingChunk *> commitReqs;

  for (auto job : jobs) {
    const bool persist = job->metadataOp() == UpdateJob::MetadataOp::Persist;
    IOResult *resultTail = nullptr;
    LIST_FOREACH(item, job->commitCtx()) {
      IOResult result{};
      result.lengthInfo = 0;
      if (persist) {
        if (!item->isReadLock) {
          persistReqs.push_back(item->chunk.writing_chunk());
        }
      } else {
        result.commitChainVer = job->commitChainVer(*item);
        if (!item->isReadLock) {
          // Persist borrows a writing chunk. Commit transfers ownership to Rust.
          auto *chunk = item->chunk.releaseWritingChunk();
          chunk->set_chain_ver(result.commitChainVer);
          result.updateVer = result.commitVer = ChunkVer{chunk->raw_meta().chunk_ver};
          auto etag = chunk->raw_etag();
          result.etag.assign(etag.begin(), etag.end());
          result.chunkTotalLen = chunk->raw_meta().len;
          result.timestamp = UtcTime::fromMicroseconds(chunk->raw_meta().timestamp);
          result.accessCount = chunk->raw_access_count();
          result.accessTimestamp = AccessTimestamp{chunk->raw_access_timestamp()};
          commitReqs.push_back(chunk);
        }
      }
      list_concat(job->result(), resultTail, std::move(result));
    }
  }

  std::string error;
  hf3fs::chunk_engine::RocksDBMetrics metrics{};
  if (!persistReqs.empty() || !commitReqs.empty()) {
    engine.persist_and_commit_raw_chunks(
        rust::Slice<const chunk_engine::WritingChunk *const>{persistReqs.data(), persistReqs.size()},
        rust::Slice<chunk_engine::WritingChunk *const>{commitReqs.data(), commitReqs.size()},
        sync,
        metrics,
        error);
  }

  if (UNLIKELY(!error.empty())) {
    for (auto job : jobs) {
      job->result() = list_make_error(job->commitCtx(), makeError(StorageCode::kChunkMetadataSetError, error));
    }
    recordGuard.reportWithCode(StorageCode::kChunkMetadataSetError);
  } else {
    storageBatchCommitWriteBatchSizeDist.addSample(metrics.write_batch_len, tag);
    storageWriteBatchBytes.addSample(metrics.write_batch_bytes, tag);
    storageDiskWriteBytes.addSample(metrics.write_batch_bytes, tag);
    storageBatchCommitPrepareRecorder.recordLatency(std::chrono::microseconds(metrics.commit_prepare_latency), tag);
    storageBatchCommitPersistPrepareRecorder.recordLatency(std::chrono::microseconds(metrics.persist_prepare_latency),
                                                           tag);
    storageBatchCommitRocksDBRecorder.recordLatency(std::chrono::microseconds(metrics.update_latency), tag);
    storageBatchCommitFinishRecorder.recordLatency(std::chrono::microseconds(metrics.commit_finish_latency), tag);
    storageBatchCommitPersistFinishRecorder.recordLatency(std::chrono::microseconds(metrics.persist_finish_latency),
                                                          tag);
    recordGuard.succ();
  }
}

Result<std::vector<std::vector<std::pair<ChunkId, ChunkMetadata>>>> ChunkEngine::batchQueryChunks(
    chunk_engine::Engine &engine,
    const std::vector<ChunkIdRange> &chunkIdRanges,
    PrefixId prefixId) {
  for (const auto &chunkIdRange : chunkIdRanges) {
    RETURN_ON_ERROR(validateChunkIdRangeEncoding(chunkIdRange));
  }

  thread_local std::string buf;
  auto l = 0;
  for (auto &chunkIdRange : chunkIdRanges) {
    l += 1 + sizeof(ChainId) + chunkIdRange.begin.data().size();
    l += 1 + sizeof(ChainId) + chunkIdRange.end.data().size();
  }
  buf.reserve(l);
  buf.clear();

  thread_local std::vector<chunk_engine::BatchQueryRange> reqs;
  reqs.clear();

  for (auto &chunkIdRange : chunkIdRanges) {
    reqs.emplace_back();
    auto &req = reqs.back();
    req.max_count = chunkIdRange.maxNumChunkIdsToProcess;

    buf.push_back(0);
    auto offset = buf.size();
    buf.append((const char *)&prefixId, sizeof(prefixId));
    buf.append(chunkIdRange.begin.data());
    req.begin = toSlice(buf, offset);

    buf.push_back(0);
    offset = buf.size();
    buf.append((const char *)&prefixId, sizeof(prefixId));
    buf.append(chunkIdRange.end.data());
    req.end = toSlice(buf, offset);
  }

  std::string error;
  auto chunks = engine.batch_query_raw_chunks(toConstSlice(reqs), error);
  if (!error.empty()) {
    return makeError(StorageCode::kChunkMetadataGetError, std::move(error));
  }

  std::vector<std::vector<std::pair<ChunkId, ChunkMetadata>>> results;
  auto rows = chunks->range_count();
  for (auto r = 0ul; r < rows; ++r) {
    auto len = chunks->range_len(r);
    std::vector<std::pair<ChunkId, ChunkMetadata>> out;
    out.reserve(len);
    for (size_t i = 0; i < len; ++i) {
      auto chunkId = chunks->chunk_id(r, i);
      auto &in = chunks->chunk_meta(r, i);
      auto etag = chunks->chunk_etag(r, i);
      auto inlineData = chunks->chunk_inline_data(r, i);
      out.emplace_back();
      out.back().first =
          ChunkId(std::string_view{(const char *)chunkId.data() + sizeof(ChainId), chunkId.length() - sizeof(ChainId)});
      copyMeta(in, chunks->chunk_capacity(r, i), out.back().second);
      out.back().second.etag.assign(etag.begin(), etag.end());
      out.back().second.inlineData.assign(inlineData.begin(), inlineData.end());
      out.back().second.accessTimestamp = chunks->chunk_access_timestamp(r, i);
      out.back().second.accessCount = chunks->chunk_access_count(r, i);
    }
    results.push_back(std::move(out));
  }
  return results;
}

Result<std::vector<ChunkEngine::MergeQueryChunk>> ChunkEngine::mergeQueryChunks(
    std::span<const MergeQuerySource> sources,
    const ChunkIdRange &chunkIdRange) {
  RETURN_ON_ERROR(validateMergeQueryChunkRange(chunkIdRange));

  std::vector<chunk_engine::MergeQuerySource> rawSources;
  rawSources.reserve(sources.size());
  for (const auto &source : sources) {
    rawSources.push_back(
        {source.engine, {reinterpret_cast<const uint8_t *>(&source.prefixId), sizeof(source.prefixId)}});
  }

  std::string error;
  auto chunks = chunk_engine::merge_query_raw_chunks(toConstSlice(rawSources),
                                                     toSlice(chunkIdRange.begin.data()),
                                                     toSlice(chunkIdRange.end.data()),
                                                     chunkIdRange.maxNumChunkIdsToProcess,
                                                     error);
  if (!error.empty()) {
    return makeError(StorageCode::kChunkMetadataGetError, std::move(error));
  }

  std::vector<MergeQueryChunk> results;
  results.reserve(chunks->len());
  for (size_t i = 0; i < chunks->len(); ++i) {
    const auto id = chunks->chunk_id(i);
    if (id.size() < sizeof(PrefixId)) {
      return makeError(StorageCode::kChunkMetadataGetError, "invalid merged chunk ID from engine");
    }
    auto &result = results.emplace_back();
    std::memcpy(&result.prefixId, id.data(), sizeof(result.prefixId));
    result.chunkId = ChunkId(
        std::string_view(reinterpret_cast<const char *>(id.data()) + sizeof(PrefixId), id.size() - sizeof(PrefixId)));
    copyMeta(chunks->chunk_meta(i), chunks->chunk_capacity(i), result.metadata);
    const auto etag = chunks->chunk_etag(i);
    result.metadata.etag.assign(etag.begin(), etag.end());
    const auto inlineData = chunks->chunk_inline_data(i);
    result.metadata.inlineData.assign(inlineData.begin(), inlineData.end());
    result.metadata.accessTimestamp = chunks->chunk_access_timestamp(i);
    result.metadata.accessCount = chunks->chunk_access_count(i);
  }
  return results;
}

}  // namespace hf3fs::storage
