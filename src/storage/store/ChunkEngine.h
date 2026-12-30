#pragma once

#include <cstdint>
#include <limits>
#include <optional>
#include <rocksdb/statistics.h>
#include <set>
#include <string_view>

#include "chunk_engine/src/cxx.rs.h"
#include "common/monitor/Recorder.h"
#include "common/utils/ConfigBase.h"
#include "common/utils/UtcTime.h"
#include "fbs/storage/Common.h"
#include "storage/aio/BatchReadJob.h"
#include "storage/update/UpdateJob.h"

namespace hf3fs::storage {

// Keep values in sync with chunk_engine::ErrorKind in Rust. This sideband is
// used by legacy bridge calls that otherwise return only formatted text.
enum class ChunkEngineErrorKind : uint8_t {
  Other = 0,
  Io = 1,
  RocksDB = 2,
  ChecksumMismatch = 3,
};

enum class PointQueryStrategy {
  NONE,
  CLASSIC,
  MODERN,
};

struct ChunkEngine {
  class RocksDBConfig : public ConfigBase<RocksDBConfig> {
    CONFIG_HOT_UPDATED_ITEM(sync_when_write, true);
    CONFIG_ITEM(rocksdb_threads_num, 8u, ConfigCheckers::checkPositive);
    // The Rust binding has no stats level numbered 1.
    CONFIG_HOT_UPDATED_ITEM(rocksdb_stats_level,
                            rocksdb_internal::StatsLevel::kExceptTimers,
                            [](rocksdb_internal::StatsLevel level) {
                              return level != rocksdb_internal::StatsLevel::kExceptHistogramOrTimers;
                            });
    CONFIG_DEPRECATED(create_if_missing,
                      integrate_leveldb_log,
                      leveldb_block_cache_size,
                      leveldb_iterator_fill_cache,
                      leveldb_shared_block_cache,
                      leveldb_sst_file_size,
                      leveldb_write_buffer_size,
                      rocksdb_avoid_flush_during_recovery,
                      rocksdb_avoid_flush_during_shutdown,
                      rocksdb_avoid_unnecessary_blocking_io,
                      rocksdb_block_cache_size,
                      rocksdb_block_size,
                      rocksdb_bloom_filter_bits_per_key,
                      rocksdb_compression,
                      rocksdb_enable_bloom_filter,
                      rocksdb_enable_pipelined_write,
                      rocksdb_enable_prefix_transform,
                      rocksdb_keep_log_file_num,
                      rocksdb_level0_file_num_compaction_trigger,
                      rocksdb_lowest_used_cache_tier,
                      rocksdb_max_manifest_file_size,
                      rocksdb_num_levels,
                      rocksdb_prepopulate_block_cache,
                      rocksdb_readahead_size,
                      rocksdb_shared_block_cache,
                      rocksdb_stats_dump_period,
                      rocksdb_target_file_size_base,
                      rocksdb_target_file_size_multiplier,
                      rocksdb_unordered_write,
                      rocksdb_wal_recovery_mode,
                      rocksdb_write_buffer_size,
                      type);
  };

  class Config : public ConfigBase<Config> {
    CONFIG_OBJ(kv_store, RocksDBConfig);
    CONFIG_HOT_UPDATED_ITEM(use_buffer_io_for_read, false);
    CONFIG_HOT_UPDATED_ITEM(use_buffer_io_for_write, false);
    CONFIG_HOT_UPDATED_ITEM(point_query_strategy, PointQueryStrategy::NONE);
    CONFIG_HOT_UPDATED_ITEM(exact_chunk_size, false);
    CONFIG_HOT_UPDATED_ITEM(enable_append_optimization, false);
    CONFIG_HOT_UPDATED_ITEM(use_64kib_extents, false);
    CONFIG_DEPRECATED(cow_growth_ratio,
                      sync_on_persist,
                      file_store,
                      meta_store,
                      mutex_num,
                      kv_path,
                      migrate_kv_store,
                      force_persist);
  };

  // Must be destroyed before the engine referenced by the callbacks.
  struct RocksDBRecorders {
    RocksDBRecorders(const chunk_engine::Engine &engine,
                     uint32_t diskIndex,
                     std::string_view diskModel,
                     rocksdb_internal::StatsLevel rocksdbStatsLevel);

    monitor::CountAndMicrosRecorder dbGet;
    monitor::CountAndMicrosRecorder dbSeek;
    monitor::LambdaRecorder blockCacheHit;
    monitor::LambdaRecorder blockCacheMiss;
    monitor::LambdaRecorder dbWriteBytes;
    monitor::CountAndMicrosRecorder dbWrite;
    monitor::CountAndMicrosRecorder walSync;
    monitor::LambdaRecorder immutableMemtables;
    monitor::LambdaRecorder flush;
    monitor::LambdaRecorder level0Files;
    monitor::LambdaRecorder compaction;
    monitor::LambdaRecorder stallMicros;

    void setRocksdbStatsLevel(rocksdb_internal::StatsLevel rocksdbStatsLevel);

   private:
    RocksDBRecorders(const chunk_engine::Engine &engine,
                     const monitor::TagSet &diskTag,
                     uint64_t recorderId,
                     rocksdb_internal::StatsLevel rocksdbStatsLevel);

    // Referenced by the collection lambdas; must outlive this object.
    const chunk_engine::Engine &engine_;
  };

  static size_t compactGroups(const chunk_engine::Engine &engine,
                              Size maxReservedBytes,
                              bool ultraGroup,
                              uint32_t diskIndex,
                              std::string_view diskModel);

  static void copyMeta(const chunk_engine::RawMeta &in, uint32_t capacity, ChunkMetadata &out) {
    out.commitVer = ChunkVer{in.chunk_ver};
    out.updateVer = ChunkVer{in.chunk_ver};
    out.chainVer = ChainVer{in.chain_ver};
    out.size = in.len;
    out.chunkState = ChunkState::COMMIT;
    out.recycleState = RecycleState::NORMAL;
    out.checksumType = ChecksumType::CRC32C;
    out.checksumValue = ~in.checksum;
    out.innerFileId = ChunkFileId{std::max(capacity, 512u * 1024), 256};
    out.innerOffset = in.pos;
    out.timestamp = UtcTime::fromMicroseconds(in.timestamp);
    out.lastRequestId = RequestId{in.last_request_id};
    out.lastClientUuid = Uuid::from(in.last_client_low, in.last_client_high);
  }

  static std::string makeKey(const ChunkId &chunkId, PrefixId prefixId) {
    std::string key;
    key.reserve(sizeof(prefixId) + chunkId.data().size());
    key.append((const char *)&prefixId, sizeof(prefixId));
    key.append(chunkId.data());
    return key;
  }

  static rust::Slice<const uint8_t> toSlice(const std::string &key) {
    return rust::Slice<const uint8_t>{(const uint8_t *)key.data(), key.size()};
  }

  static rust::Slice<const uint8_t> toSlice(const std::string &key, size_t offset) {
    return rust::Slice<const uint8_t>{(const uint8_t *)key.data() + offset, key.size() - offset};
  }

  template <class T>
  static rust::Slice<T> toSlice(std::vector<T> &vec) {
    return rust::Slice<T>{vec.data(), vec.size()};
  }

  template <class T>
  static rust::Slice<const T> toConstSlice(std::vector<T> &vec) {
    return rust::Slice<const T>{vec.data(), vec.size()};
  }

  static void aioPrepareBatchRead(chunk_engine::Engine &engine,
                                  std::span<AioReadJob *> jobs,
                                  PrefixId prefixId,
                                  bool useBufferIO,
                                  bool readUncommitted,
                                  bool updateAccessTsPrimary = false,
                                  bool updateAccessTsSecondary = false);

  static Result<uint32_t> update(chunk_engine::Engine &engine, UpdateJob &job, PrefixId prefixId, const Config &config);

  // Each job receives a result per operation, including read locks.
  static void batchPersistAndCommit(chunk_engine::Engine &engine, std::span<UpdateJob *> jobs, bool sync);

  // Each page has a fresh coordinated committed/writing view. Boundaries exclude the engine prefix.
  static Result<SyncChunkPage> querySyncChunkPage(chunk_engine::Engine &engine,
                                                  PrefixId prefixId,
                                                  const SyncChunkBoundary &begin,
                                                  const SyncChunkBoundary &upperBound,
                                                  uint32_t maxCommitted);

  static Result<ChunkMetadata> queryChunk(chunk_engine::Engine &engine, const ChunkId &chunkId, PrefixId chainId) {
    std::string key;
    key.reserve(sizeof(chainId) + chunkId.data().size());
    key.append((const char *)&chainId, sizeof(chainId));
    key.append(chunkId.data());

    std::string error;
    auto chunk = engine.get_raw_chunk(toSlice(key), error);
    if (UNLIKELY(!error.empty())) {
      return makeError(StorageCode::kChunkMetadataGetError, std::move(error));
    }

    if (chunk == nullptr) {
      return makeError(StorageCode::kChunkMetadataNotFound);
    }

    ChunkMetadata out;
    copyMeta(chunk->raw_meta(), chunk->capacity(), out);
    auto etag = chunk->raw_etag();
    out.etag.assign(etag.begin(), etag.end());
    auto inlineData = chunk->raw_inline_data();
    out.inlineData.assign(inlineData.begin(), inlineData.end());
    auto fragmentChecksums = chunk->raw_fragment_checksums();
    out.fragmentChecksums.assign(fragmentChecksums.begin(), fragmentChecksums.end());
    out.accessTimestamp = chunk->raw_access_timestamp();
    out.accessCount = chunk->raw_access_count();
    engine.release_raw_chunk(chunk);
    return out;
  }

  static Result<std::vector<std::pair<ChunkId, ChunkMetadata>>> queryChunks(chunk_engine::Engine &engine,
                                                                            const ChunkIdRange &chunkIdRange,
                                                                            PrefixId chainId) {
    RETURN_ON_ERROR(validateChunkIdRangeEncoding(chunkIdRange));
    if (chunkIdRange.maxNumChunkIdsToProcess == 0 || chunkIdRange.begin >= chunkIdRange.end) {
      return std::vector<std::pair<ChunkId, ChunkMetadata>>{};
    }

    const auto &beginChunkId = chunkIdRange.begin;
    std::string beginKey;
    beginKey.reserve(sizeof(chainId) + beginChunkId.data().size());
    beginKey.append((const char *)&chainId, sizeof(chainId));
    beginKey.append(beginChunkId.data());

    const auto &endChunkId = chunkIdRange.end;
    std::string endKey;
    endKey.reserve(sizeof(chainId) + endChunkId.data().size());
    endKey.append((const char *)&chainId, sizeof(chainId));
    endKey.append(endChunkId.data());

    std::string error;
    auto chunks =
        engine.query_raw_chunks(toSlice(beginKey), toSlice(endKey), chunkIdRange.maxNumChunkIdsToProcess, error);
    if (UNLIKELY(!error.empty())) {
      return makeError(StorageCode::kChunkMetadataGetError, std::move(error));
    }

    auto len = chunks->len();
    std::vector<std::pair<ChunkId, ChunkMetadata>> out;
    out.reserve(len);
    for (size_t i = 0; i < len; ++i) {
      auto chunkId = chunks->chunk_id(i);
      auto &in = chunks->chunk_meta(i);
      auto etag = chunks->chunk_etag(i);
      auto inlineData = chunks->chunk_inline_data(i);
      out.emplace_back();
      out.back().first =
          ChunkId(std::string_view{(const char *)chunkId.data() + sizeof(chainId), chunkId.length() - sizeof(chainId)});
      copyMeta(in, chunks->chunk_capacity(i), out.back().second);
      out.back().second.etag.assign(etag.begin(), etag.end());
      out.back().second.inlineData.assign(inlineData.begin(), inlineData.end());
      out.back().second.accessTimestamp = chunks->chunk_access_timestamp(i);
      out.back().second.accessCount = chunks->chunk_access_count(i);
    }
    return out;
  }

  // Query ranges and exact points on one snapshot, including access timestamps and counts.
  // With any positive maxNumChunkIdsToProcess, end == begin.rangeEndForCurrentChunk() selects only begin.
  // A zero limit or missing point returns an empty row.
  // Rows follow input order. IDs beginning with >= 0x80 use ordinary ascending byte order;
  // lower IDs retain the legacy complemented-byte scan order. Each range stays within one encoding region.
  static Result<std::vector<std::vector<std::pair<ChunkId, ChunkMetadata>>>>
  batchQueryChunks(chunk_engine::Engine &engine, const std::vector<ChunkIdRange> &chunkIdRanges, PrefixId prefixId);

  struct MergeQuerySource {
    const chunk_engine::Engine &engine;
    PrefixId prefixId{};
  };

  struct MergeQueryChunk {
    PrefixId prefixId{};
    ChunkId chunkId{};
    ChunkMetadata metadata{};
  };

  // Merge ordered ranges across engines/namespaces, applying one global count limit.
  // Bounds exclude the namespace prefix. Equal IDs are retained in source order.
  // Each source has its own snapshot; the returned prefix identifies its storage target.
  static Result<std::vector<MergeQueryChunk>> mergeQueryChunks(std::span<const MergeQuerySource> sources,
                                                               const ChunkIdRange &chunkIdRange);

  static Result<std::vector<ChunkMeta>> queryChunksByTimestamp(chunk_engine::Engine &engine,
                                                               const TimestampRange &range,
                                                               uint32_t maxNumChunkIdsToProcess,
                                                               PrefixId chainId) {
    std::string lastChunkIdKey;
    if (!range.lastChunkId.data().empty()) {
      lastChunkIdKey.reserve(sizeof(chainId) + range.lastChunkId.data().size());
      lastChunkIdKey.append((const char *)&chainId, sizeof(chainId));
      lastChunkIdKey.append(range.lastChunkId.data());
    }

    std::string error;
    auto chunks = engine.query_raw_chunks_by_timestamp(
        rust::Slice<const uint8_t>{reinterpret_cast<const uint8_t *>(&chainId), sizeof(chainId)},
        range.begin.toMicroseconds(),
        range.end.toMicroseconds(),
        toSlice(lastChunkIdKey),
        maxNumChunkIdsToProcess,
        error);
    if (UNLIKELY(!error.empty())) {
      return makeError(StorageCode::kChunkMetadataGetError, std::move(error));
    }

    auto len = chunks->len();
    std::vector<ChunkMeta> out;
    out.reserve(len);
    for (size_t i = 0; i < len; ++i) {
      auto chunkId = chunks->chunk_id(i);
      auto &in = chunks->chunk_meta(i);
      auto etag = chunks->chunk_etag(i);
      auto inlineData = chunks->chunk_inline_data(i);
      out.emplace_back();
      auto &meta = out.back();

      meta.chunkId =
          ChunkId(std::string_view{(const char *)chunkId.data() + sizeof(chainId), chunkId.length() - sizeof(chainId)});
      meta.updateVer = meta.commitVer = ChunkVer{in.chunk_ver};
      meta.chainVer = ChainVer{in.chain_ver};
      meta.chunkState = ChunkState::COMMIT;
      meta.length = in.len;
      meta.checksum = ChecksumInfo{ChecksumType::CRC32C, ~in.checksum};
      meta.timestamp = UtcTime::fromMicroseconds(in.timestamp);
      meta.etag.assign(etag.begin(), etag.end());
      meta.inlineData.assign(inlineData.begin(), inlineData.end());
      meta.accessTimestamp = chunks->chunk_access_timestamp(i);
      meta.accessCount = chunks->chunk_access_count(i);
    }
    return out;
  }

  static Result<std::vector<ChunkId>> queryUncommittedChunks(chunk_engine::Engine &engine, PrefixId chainId) {
    rust::Slice<const uint8_t> prefix{(const uint8_t *)&chainId, sizeof(chainId)};

    std::string error;
    auto chunks = engine.query_uncommitted_raw_chunks(prefix, error);
    if (UNLIKELY(!error.empty())) {
      return makeError(StorageCode::kChunkMetadataGetError, std::move(error));
    }

    auto len = chunks->len();
    std::vector<ChunkId> out;
    out.reserve(len);
    for (size_t i = 0; i < len; ++i) {
      auto chunkId = chunks->chunk_id(i);
      out.push_back(ChunkId(
          std::string_view{(const char *)chunkId.data() + sizeof(chainId), chunkId.length() - sizeof(chainId)}));
    }
    return out;
  }

  // Identity of the request that prepared the pending write of this chunk, if there is one.
  static std::optional<MessageTag> pendingRequest(chunk_engine::Engine &engine,
                                                  const ChunkId &chunkId,
                                                  PrefixId prefixId) {
    chunk_engine::RawPendingRequest request{};
    if (LIKELY(!engine.raw_pending_request(toSlice(makeKey(chunkId, prefixId)), request))) {
      return std::nullopt;
    }
    return MessageTag{ClientId{Uuid::from(request.client_low, request.client_high)}, RequestId{request.request_id}};
  }

  // Chunks whose aborted writes were prepared by the same request as the one of this chunk.
  static std::set<ChunkId> pendingBatch(chunk_engine::Engine &engine, const ChunkId &chunkId, PrefixId prefixId) {
    auto chunks = engine.query_pending_raw_batch(toSlice(makeKey(chunkId, prefixId)));
    std::set<ChunkId> out;
    for (size_t i = 0; i < chunks->len(); ++i) {
      auto id = chunks->chunk_id(i);
      out.emplace(std::string_view{(const char *)id.data() + sizeof(prefixId), id.length() - sizeof(prefixId)});
    }
    return out;
  }

  // Take over the aborted write of a chunk whose exclusive lock is held. Releasing the holder without a commit
  // leaves the write pending.
  static Result<Void> reopenPending(chunk_engine::Engine &engine,
                                    const ChunkId &chunkId,
                                    PrefixId prefixId,
                                    ChunkHolder &holder) {
    std::string error;
    auto *chunk = engine.reopen_pending_raw_chunk(toSlice(makeKey(chunkId, prefixId)), error);
    if (UNLIKELY(!error.empty())) {
      return makeError(StorageCode::kChunkVersionMismatch, std::move(error));
    }
    if (UNLIKELY(chunk == nullptr)) {
      return makeError(StorageCode::kChunkMetadataNotFound, "chunk has no pending write");
    }
    holder.set(&engine, chunk);
    return Void{};
  }

  // The caller must quiesce foreground operations in this namespace until recovery finishes.
  static Result<Void> resetUncommittedChunks(chunk_engine::Engine &engine, PrefixId chainId, ChainVer chainVer) {
    rust::Slice<const uint8_t> prefix{(const uint8_t *)&chainId, sizeof(chainId)};

    std::string error;
    auto chunks = engine.handle_uncommitted_raw_chunks(prefix, chainVer, error);
    if (UNLIKELY(!error.empty())) {
      XLOGF(CRITICAL, "reset uncommitted chunks failed: {}, chain {}", error, chainId);
      return makeError(StorageCode::kChunkMetadataGetError, std::move(error));
    }

    auto len = chunks->len();
    XLOGF_IF(CRITICAL, len > 0, "reset uncommitted chunks succ, chain: {}, size: {}", chainId, len);
    for (size_t i = 0; i < len; ++i) {
      auto chunkId = chunks->chunk_id(i);
      auto id =
          ChunkId(std::string_view{(const char *)chunkId.data() + sizeof(chainId), chunkId.length() - sizeof(chainId)});
      auto &in = chunks->chunk_meta(i);
      auto etag = chunks->chunk_etag(i);
      auto inlineData = chunks->chunk_inline_data(i);
      ChunkMetadata meta{};
      copyMeta(in, chunks->chunk_capacity(i), meta);
      meta.etag.assign(etag.begin(), etag.end());
      meta.inlineData.assign(inlineData.begin(), inlineData.end());
      meta.accessTimestamp = chunks->chunk_access_timestamp(i);
      meta.accessCount = chunks->chunk_access_count(i);
      XLOGF(CRITICAL, "reset uncommitted chain {} chunk {} meta {}", chainId, id, meta);
    }

    return Void{};
  }

  static Result<Void> removeAllChunks(chunk_engine::Engine &engine, PrefixId chainId) {
    std::string prefixKey;
    prefixKey.reserve(sizeof(chainId));
    prefixKey.append((const char *)&chainId, sizeof(chainId));

    std::string error;
    engine.raw_batch_remove(toSlice(prefixKey), std::numeric_limits<uint64_t>::max(), error);
    if (UNLIKELY(!error.empty())) {
      return makeError(StorageCode::kChunkMetadataSetError, std::move(error));
    }
    return Void{};
  }

  static Result<Void> getAllMetadata(chunk_engine::Engine &engine,
                                     PrefixId chainId,
                                     ChunkMetaVector &metadataVec,
                                     const ChunkId *pageBegin = nullptr,
                                     std::optional<uint32_t> maxCount = std::nullopt) {
    rust::Slice<const uint8_t> prefix{(const uint8_t *)&chainId, sizeof(chainId)};
    std::string error;
    bool invalidArg = false;
    auto chunks = [&] {
      if (!maxCount) return engine.query_all_raw_chunks(prefix, error);
      // The storage RPC cursor is target-relative. The engine resumes at a full chunk ID.
      std::string beginKey(reinterpret_cast<const char *>(&chainId), sizeof(chainId));
      if (pageBegin) beginKey.append(pageBegin->data());
      return engine.query_raw_chunk_metadata_page(prefix, toSlice(beginKey), *maxCount, invalidArg, error);
    }();
    if (UNLIKELY(!error.empty())) {
      return makeError(invalidArg ? StatusCode::kInvalidArg : StorageCode::kChunkMetadataGetError, std::move(error));
    }

    auto len = chunks->len();
    metadataVec.reserve(len);
    for (size_t i = 0; i < len; ++i) {
      auto chunkId = chunks->chunk_id(i);
      auto &in = chunks->chunk_meta(i);
      auto etag = chunks->chunk_etag(i);

      metadataVec.emplace_back();
      auto &out = metadataVec.back();

      out.chunkId =
          ChunkId(std::string_view{(const char *)chunkId.data() + sizeof(chainId), chunkId.length() - sizeof(chainId)});
      out.updateVer = ChunkVer{in.chunk_ver};
      if (chunks->chunk_uncommitted(i)) {
        out.commitVer = ChunkVer{in.chunk_ver - 1};
        out.chunkState = ChunkState::CLEAN;
      } else {
        out.commitVer = ChunkVer{in.chunk_ver};
        out.chunkState = ChunkState::COMMIT;
      }
      out.chainVer = ChainVer{in.chain_ver};
      out.checksum = ChecksumInfo{ChecksumType::CRC32C, ~in.checksum};
      out.length = in.len;
      out.etag.assign(etag.begin(), etag.end());
      // for sync performance.
      // auto inlineData = chunks->chunk_inline_data(i);
      // out.inlineData.assign(inlineData.begin(), inlineData.end());
      out.timestamp = UtcTime::fromMicroseconds(in.timestamp);
      out.accessTimestamp = chunks->chunk_access_timestamp(i);
      out.accessCount = chunks->chunk_access_count(i);
    }
    if (!pageBegin) {
      std::sort(metadataVec.begin(), metadataVec.end(), [](auto &a, auto &b) { return a.chunkId > b.chunkId; });
    }
    return Void{};
  }

  static uint64_t chainUsedSize(chunk_engine::Engine &engine, PrefixId chainId) {
    rust::Slice<const uint8_t> slice{(const uint8_t *)&chainId, sizeof(chainId)};
    std::string error;
    auto size = engine.query_raw_used_size(slice, error);
    if (UNLIKELY(!error.empty())) {
      XLOGF(ERR, "query chunk engine chain used size error: chain {} error {}", chainId, error);
    }
    return size;
  }
};

}  // namespace hf3fs::storage
