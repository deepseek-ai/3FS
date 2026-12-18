#include <boost/filesystem/operations.hpp>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <folly/ScopeGuard.h>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "common/monitor/Monitor.h"
#include "common/utils/CPUExecutorGroup.h"
#include "storage/store/StorageTargets.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::storage {
namespace {

std::unordered_map<std::string, int64_t> collectRocksdbSamples() {
  std::vector<monitor::Sample> samples;
  monitor::Monitor::getDefaultInstance().getCollector().collectAll(0, samples, false);
  std::unordered_map<std::string, int64_t> values;
  for (const auto &sample : samples) {
    auto instance = sample.tags.find("instance");
    if (!sample.name.starts_with("storage.rocksdb.") || instance == sample.tags.end() || instance->second != "0" ||
        !sample.isNumber()) {
      continue;
    }
    EXPECT_TRUE(values.emplace(sample.name, sample.number()).second) << "duplicate sample " << sample.name;
  }
  return values;
}

void writeTestChunk(const chunk_engine::Engine &engine, std::string_view suffix, bool sync) {
  const PrefixId prefix{1};
  std::string key(reinterpret_cast<const char *>(&prefix), sizeof(PrefixId));
  key.append(suffix);
  const std::vector<uint8_t> payload(16_KB, 0x37);
  chunk_engine::UpdateReq req{};
  req.without_checksum = true;
  req.use_64kib_extents = true;
  req.data = reinterpret_cast<uint64_t>(payload.data());
  req.length = payload.size();
  req.update_ver = 1;
  req.chain_ver = 1;
  std::string error;
  auto *writing = engine.update_raw_chunk(ChunkEngine::toSlice(key), req, error);
  ASSERT_NE(writing, nullptr) << error;
  SCOPE_EXIT {
    if (writing) engine.release_writing_chunk(writing);
  };
  const chunk_engine::WritingChunk *persist = writing;
  chunk_engine::RocksDBMetrics metrics{};
  engine.persist_raw_chunks({&persist, 1}, sync, metrics, error);
  ASSERT_TRUE(error.empty()) << error;
  engine.commit_raw_chunk(writing, sync, error);
  writing = nullptr;
  ASSERT_TRUE(error.empty()) << error;
}

TEST(TestChunkEngineWriteMetrics, GroupCompactionReportsPaddedDiskWrites) {
  folly::test::TemporaryDirectory tmpPath;
  CPUExecutorGroup executor(1, "EngineMetrics");
  StorageTargets::Config config;
  config.set_target_paths({tmpPath.path()});
  AtomicallyTargetMap targetMap;
  StorageTargets targets(config, targetMap);
  ASSERT_OK(targets.init(executor));
  auto &engine = *targets.engines().front();

  ASSERT_NO_FATAL_FAILURE(writeTestChunk(engine, "compact-me", false));

  constexpr uint32_t diskIndex = 42;
  constexpr std::string_view diskModel = "compaction-model-extra";
  constexpr int64_t expectedWriteBytes = 64_KB;
  const auto diskInstance = std::to_string(diskIndex);
  const auto reservedBytes = engine.raw_used_size().reserved_size;
  ASSERT_GT(reservedBytes, 0);
  EXPECT_EQ(ChunkEngine::compactGroups(engine, reservedBytes, false, diskIndex, diskModel), 0);
  ASSERT_EQ(ChunkEngine::compactGroups(engine, reservedBytes - 1, false, diskIndex, diskModel), 1);

  const std::set<std::string> expected{"storage.compact_groups.write_bytes", "storage.disk_write.bytes"};
  std::set<std::string> found;
  std::vector<monitor::Sample> samples;
  monitor::Monitor::getDefaultInstance().getCollector().collectAll(0, samples, false);
  for (const auto &sample : samples) {
    auto instance = sample.tags.find("instance");
    if (!expected.contains(sample.name) || instance == sample.tags.end() || instance->second != diskInstance) {
      continue;
    }
    SCOPED_TRACE(sample.name);
    EXPECT_TRUE(found.insert(sample.name).second);
    auto model = sample.tags.find("tag");
    ASSERT_NE(model, sample.tags.end());
    EXPECT_EQ(model->second, "compaction-model");
    ASSERT_TRUE(sample.isNumber());
    EXPECT_EQ(sample.number(), expectedWriteBytes);
  }
  EXPECT_EQ(found, expected);
}

TEST(TestChunkEngineWriteMetrics, DiskModelTagsRetainRecorderIdentity) {
  folly::test::TemporaryDirectory tmpPath;
  CPUExecutorGroup executor(1, "EngineMetrics");
  StorageTargets::Config config;
  config.set_target_paths({tmpPath.path()});
  AtomicallyTargetMap targetMap;
  StorageTargets targets(config, targetMap);
  ASSERT_OK(targets.init(executor));

  // Distinct values keep every emitted sample traceable to the recorder that produced it.
  constexpr int64_t dbGetCount = 2;
  constexpr int64_t dbGetMicros = 3;
  constexpr int64_t dbSeekCount = 4;
  constexpr int64_t dbSeekMicros = 5;
  constexpr int64_t blockCacheHitCount = 6;
  constexpr int64_t blockCacheMissCount = 7;

  auto makeRecorders = [&](std::string_view model) {
    auto recorders = std::make_unique<ChunkEngine::RocksDBRecorders>(*targets.engines().front(),
                                                                     0,
                                                                     model,
                                                                     rocksdb_internal::StatsLevel::kExceptTimers);
    // Exercise the real recorder tags without depending on background RocksDB activity.
    recorders->dbGet.setLambda([] {
      return monitor::CountAndMicrosRecorder::Values{
          .count = dbGetCount,
          .micros = dbGetMicros,
      };
    });
    recorders->dbSeek.setLambda([] {
      return monitor::CountAndMicrosRecorder::Values{
          .count = dbSeekCount,
          .micros = dbSeekMicros,
      };
    });
    recorders->blockCacheHit.setLambda([] { return blockCacheHitCount; });
    recorders->blockCacheMiss.setLambda([] { return blockCacheMissCount; });
    recorders->flush.setLambda([] { return 1; });
    recorders->compaction.setLambda([] { return 1; });
    return recorders;
  };

  std::set<std::string> recorderIds;
  auto checkRecorders = [&](auto &recorders, std::string_view modelTag) {
    std::string recorderId;
    auto checkSample = [&](const monitor::Sample &sample, const std::string &name, int64_t value) {
      SCOPED_TRACE(name);
      EXPECT_EQ(sample.name, name);
      ASSERT_TRUE(sample.isNumber());
      EXPECT_EQ(sample.number(), value);
      auto instance = sample.tags.find("instance");
      ASSERT_NE(instance, sample.tags.end());
      EXPECT_EQ(instance->second, "0");
      auto model = sample.tags.find("tag");
      ASSERT_NE(model, sample.tags.end());
      EXPECT_EQ(model->second, modelTag);
      auto identity = sample.tags.find("thread");
      ASSERT_NE(identity, sample.tags.end());
      if (recorderId.empty()) {
        recorderId = identity->second;
        EXPECT_FALSE(recorderId.empty());
        EXPECT_TRUE(recorderIds.insert(recorderId).second);
      } else {
        EXPECT_EQ(identity->second, recorderId);
      }
    };

    std::vector<monitor::Sample> samples;
    recorders->dbGet.collect(samples);
    recorders->dbSeek.collect(samples);
    recorders->blockCacheHit.collect(samples);
    recorders->blockCacheMiss.collect(samples);
    recorders->flush.collect(samples);
    recorders->compaction.collect(samples);

    ASSERT_EQ(samples.size(), 8);

    checkSample(samples[0], "storage.rocksdb.db.get.count", dbGetCount);
    checkSample(samples[1], "storage.rocksdb.db.get.micros", dbGetMicros);
    EXPECT_EQ(samples[0].timestamp, samples[1].timestamp);

    checkSample(samples[2], "storage.rocksdb.db.seek.count", dbSeekCount);
    checkSample(samples[3], "storage.rocksdb.db.seek.micros", dbSeekMicros);
    EXPECT_EQ(samples[2].timestamp, samples[3].timestamp);

    checkSample(samples[4], "storage.rocksdb.block.cache.hit", blockCacheHitCount);
    checkSample(samples[5], "storage.rocksdb.block.cache.miss", blockCacheMissCount);
    checkSample(samples[6], "storage.rocksdb.flush.bytes", 1);
    checkSample(samples[7], "storage.rocksdb.compaction.bytes", 1);
  };

  constexpr std::string_view longModel = "0123456789ABCDEF-extra";
  auto first = makeRecorders(longModel);
  auto second = makeRecorders(longModel);
  checkRecorders(first, "0123456789ABCDEF");
  checkRecorders(second, "0123456789ABCDEF");
  first.reset();
  first = makeRecorders(longModel);
  checkRecorders(first, "0123456789ABCDEF");
  for (std::string_view model : {"short-model", ""}) {
    auto recorders = makeRecorders(model);
    checkRecorders(recorders, model);
  }
}

TEST(TestChunkEngineWriteMetrics, IdleEngineReportsZeroStallMicros) {
  folly::test::TemporaryDirectory tmpPath;
  CPUExecutorGroup executor(1, "EngineMetrics");
  StorageTargets::Config config;
  config.set_target_paths({tmpPath.path()});
  AtomicallyTargetMap targetMap;
  StorageTargets targets(config, targetMap);
  ASSERT_OK(targets.init(executor));

  ChunkEngine::RocksDBRecorders recorders(*targets.engines().front(),
                                          0,
                                          "idle-model",
                                          rocksdb_internal::StatsLevel::kExceptTimers);
  // An idle engine has not stalled, so the first delta and an empty interval both stay visible as 0.
  for (int round = 0; round < 2; ++round) {
    std::vector<monitor::Sample> samples;
    recorders.stallMicros.collect(samples);
    ASSERT_EQ(samples.size(), 1);
    EXPECT_EQ(samples.front().name, "storage.rocksdb.stall.micros");
    EXPECT_EQ(samples.front().number(), 0);
  }
}

TEST(TestChunkEngineWriteMetrics, DisabledStatisticsReportNoStallMicros) {
  folly::test::TemporaryDirectory tmpPath;
  CPUExecutorGroup executor(1, "EngineMetrics");
  StorageTargets::Config config;
  config.set_target_paths({tmpPath.path()});
  AtomicallyTargetMap targetMap;
  StorageTargets targets(config, targetMap);
  ASSERT_OK(targets.init(executor));

  ChunkEngine::RocksDBRecorders recorders(*targets.engines().front(),
                                          0,
                                          "no-stats-model",
                                          rocksdb_internal::StatsLevel::kDisableAll);
  // A recorder told that tickers are disabled must stay unset, so the series is absent
  // instead of a constant zero.
  std::vector<monitor::Sample> samples;
  recorders.stallMicros.collect(samples);
  EXPECT_TRUE(samples.empty());
}

TEST(TestChunkEngineWriteMetrics, StatsLevelHotUpdateAppliesToOpenEngines) {
  folly::test::TemporaryDirectory tmpPath;
  CPUExecutorGroup executor(1, "EngineMetrics");
  StorageTargets::Config config;
  config.set_target_paths({tmpPath.path()});
  AtomicallyTargetMap targetMap;
  StorageTargets targets(config, targetMap);
  ASSERT_OK(targets.init(executor));
  auto &engine = *targets.engines().front();

  const auto setRocksdbStatsLevel = [&](std::string_view rocksdbStatsLevel) {
    const std::string configText =
        fmt::format("[storage_target.kv_store]\nrocksdb_stats_level = '{}'", rocksdbStatsLevel);
    return config.update(std::string_view{configText}, true);
  };

  (void)engine.take_raw_rocksdb_db_write_bytes();

  // The level at open is the default, which records tickers and bytes.
  ASSERT_NO_FATAL_FAILURE(writeTestChunk(engine, "a", true));
  EXPECT_GT(engine.take_raw_rocksdb_db_write_bytes(), 0);
  EXPECT_TRUE(collectRocksdbSamples().contains("storage.rocksdb.stall.micros"));

  ASSERT_OK(setRocksdbStatsLevel("kDisableAll"));
  ASSERT_NO_FATAL_FAILURE(writeTestChunk(engine, "b", true));
  EXPECT_EQ(engine.take_raw_rocksdb_db_write_bytes(), 0);
  EXPECT_FALSE(collectRocksdbSamples().contains("storage.rocksdb.stall.micros"));

  ASSERT_OK(setRocksdbStatsLevel("kExceptDetailedTimers"));
  ASSERT_NO_FATAL_FAILURE(writeTestChunk(engine, "c", true));
  EXPECT_GT(engine.take_raw_rocksdb_db_write_bytes(), 0);
  EXPECT_TRUE(collectRocksdbSamples().contains("storage.rocksdb.stall.micros"));

  // Config validation rejects levels the engine cannot open with, leaving the current level in effect.
  ASSERT_ERROR(setRocksdbStatsLevel("kExceptHistogramOrTimers"), StatusCode::kConfigValidateFailed);
  EXPECT_EQ(config.storage_target().kv_store().rocksdb_stats_level(),
            rocksdb_internal::StatsLevel::kExceptDetailedTimers);
  ASSERT_NO_FATAL_FAILURE(writeTestChunk(engine, "d", true));
  EXPECT_GT(engine.take_raw_rocksdb_db_write_bytes(), 0);

  // Direct bridge calls also reject unsupported levels without altering the active level.
  std::string bridgeError;
  EXPECT_FALSE(
      engine.set_rocksdb_stats_level_cxx(static_cast<uint8_t>(rocksdb_internal::StatsLevel::kExceptHistogramOrTimers),
                                         bridgeError));
  EXPECT_FALSE(bridgeError.empty());
  ASSERT_NO_FATAL_FAILURE(writeTestChunk(engine, "e", true));
  EXPECT_GT(engine.take_raw_rocksdb_db_write_bytes(), 0);
}

TEST(TestChunkEngineWriteMetrics, EngineReportsRocksDBMetrics) {
  folly::test::TemporaryDirectory tmpPath;
  CPUExecutorGroup executor(1, "EngineMetrics");
  const PrefixId prefix{1};
  std::string key(reinterpret_cast<const char *>(&prefix), sizeof(prefix));
  key.append("read-me");

  StorageTargets::Config config;
  config.set_target_paths({tmpPath.path()});
  config.set_use_direct_reads(false);
  config.storage_target().kv_store().set_rocksdb_stats_level(rocksdb_internal::StatsLevel::kExceptDetailedTimers);

  {
    AtomicallyTargetMap targetMap;
    StorageTargets targets(config, targetMap);
    ASSERT_OK(targets.init(executor));
    auto &engine = *targets.engines().front();

    ASSERT_NO_FATAL_FAILURE(writeTestChunk(engine, "read-me", true));

    auto writeSamples = collectRocksdbSamples();
    ASSERT_TRUE(writeSamples.contains("storage.rocksdb.db.write.count")) << "missing storage.rocksdb.db.write.count";
    EXPECT_GT(writeSamples["storage.rocksdb.db.write.count"], 0);
    ASSERT_TRUE(writeSamples.contains("storage.rocksdb.db.write.bytes")) << "missing storage.rocksdb.db.write.bytes";
    EXPECT_GT(writeSamples["storage.rocksdb.db.write.bytes"], 0);
    ASSERT_TRUE(writeSamples.contains("storage.rocksdb.wal.file.sync.count"))
        << "missing storage.rocksdb.wal.file.sync.count";
    EXPECT_GT(writeSamples["storage.rocksdb.wal.file.sync.count"], 0);
  }

  // Reopening leaves the chunk metadata in an SST block instead of a WAL-backed memtable,
  // so the lookups below read it through the block cache.
  AtomicallyTargetMap targetMap;
  StorageTargets targets(config, targetMap);
  ASSERT_OK(targets.init(executor));
  auto &engine = *targets.engines().front();

  // The first sample covers startup reads and recovery, so discard it.
  collectRocksdbSamples();

  std::string error;
  // A point lookup issues RocksDB gets, not keyed seeks.
  const auto *chunk = engine.get_raw_chunk(ChunkEngine::toSlice(key), error);
  ASSERT_NE(chunk, nullptr) << error;
  engine.release_raw_chunk(chunk);
  auto getSamples = collectRocksdbSamples();
  ASSERT_TRUE(getSamples.contains("storage.rocksdb.db.get.count")) << "missing storage.rocksdb.db.get.count";
  EXPECT_GT(getSamples["storage.rocksdb.db.get.count"], 0);
  EXPECT_FALSE(getSamples.contains("storage.rocksdb.db.seek.count"));
  EXPECT_TRUE(getSamples.contains("storage.rocksdb.block.cache.hit") ||
              getSamples.contains("storage.rocksdb.block.cache.miss"))
      << "missing storage.rocksdb.block.cache samples";

  // Range queries seek the metadata iterator. Appending a zero byte gives the smallest key
  // above `key`, so the half-open range below matches only that chunk.
  std::string endKey = key;
  endKey.push_back('\0');
  auto query = engine.query_raw_chunks(ChunkEngine::toSlice(key), ChunkEngine::toSlice(endKey), 10, error);
  ASSERT_TRUE(error.empty()) << error;
  ASSERT_EQ(query->len(), 1);
  auto querySamples = collectRocksdbSamples();
  ASSERT_TRUE(querySamples.contains("storage.rocksdb.db.seek.count")) << "missing storage.rocksdb.db.seek.count";
  EXPECT_GT(querySamples["storage.rocksdb.db.seek.count"], 0);
  EXPECT_TRUE(querySamples.contains("storage.rocksdb.block.cache.hit") ||
              querySamples.contains("storage.rocksdb.block.cache.miss"))
      << "missing storage.rocksdb.block.cache samples";
}

TEST(TestChunkEngineWriteMetrics, ConcurrentCollectionAcrossEngineReopen) {
  folly::test::TemporaryDirectory firstPath;
  folly::test::TemporaryDirectory secondPath;
  CPUExecutorGroup executor(1, "EngineMetrics");
  StorageTargets::Config firstConfig;
  firstConfig.set_target_paths({firstPath.path()});
  StorageTargets::Config secondConfig;
  secondConfig.set_target_paths({secondPath.path()});
  AtomicallyTargetMap firstMap;
  AtomicallyTargetMap secondMap;
  auto first = std::make_unique<StorageTargets>(firstConfig, firstMap);
  auto second = std::make_unique<StorageTargets>(secondConfig, secondMap);
  ASSERT_OK(first->init(executor));
  // Both owners have disk index 0, as with multiple storage servers in one process.
  ASSERT_OK(second->init(executor));
  ASSERT_EQ(first->engines().size(), 1);
  ASSERT_EQ(second->engines().size(), 1);

  auto &collector = monitor::Monitor::getDefaultInstance().getCollector();
  std::mutex collectionMutex;
  std::condition_variable collectionChanged;
  uint64_t collections = 0;
  std::jthread collecting([&](std::stop_token stop) {
    std::vector<monitor::Sample> samples;
    while (!stop.stop_requested()) {
      samples.clear();
      collector.collectAll(0, samples, false);
      {
        auto lock = std::lock_guard(collectionMutex);
        ++collections;
      }
      collectionChanged.notify_all();
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });
  auto waitForCollection = [&] {
    auto lock = std::unique_lock(collectionMutex);
    auto previous = collections;
    return collectionChanged.wait_for(lock, std::chrono::seconds(5), [&] { return collections != previous; });
  };

  for (size_t round = 0; round < 3; ++round) {
    SCOPED_TRACE(round);
    ASSERT_TRUE(waitForCollection());
    // Keep collecting while the recorder and engine are destroyed, and while the
    // reopened engine registers its replacement recorder.
    first.reset();
    ASSERT_TRUE(waitForCollection());
    first = std::make_unique<StorageTargets>(firstConfig, firstMap);
    ASSERT_OK(first->init(executor));
    ASSERT_TRUE(waitForCollection());
  }
  first.reset();
  second.reset();
  ASSERT_TRUE(waitForCollection());
}

TEST(TestChunkEngineWriteMetrics, PartialInitializationCanBeDestroyedAndReopened) {
  folly::test::TemporaryDirectory tmpPath;
  const auto goodPath = tmpPath.path() / "good";
  const auto badPath = tmpPath.path() / "bad";
  boost::filesystem::create_directories(goodPath);
  // An existing engine directory without a RocksDB cannot be opened in load mode.
  boost::filesystem::create_directories(badPath / "engine");
  CPUExecutorGroup executor(1, "EngineMetrics");
  StorageTargets::Config config;
  config.set_target_paths({goodPath, badPath});
  AtomicallyTargetMap targetMap;
  auto targets = std::make_unique<StorageTargets>(config, targetMap);
  ASSERT_ERROR(targets->init(executor), StorageCode::kStorageStatFailed);
  ASSERT_EQ(targets->engines().size(), 1);

  auto &collector = monitor::Monitor::getDefaultInstance().getCollector();
  std::vector<monitor::Sample> samples;
  collector.collectAll(0, samples, false);
  targets.reset();
  samples.clear();
  collector.collectAll(0, samples, false);

  config.set_target_paths({goodPath});
  targets = std::make_unique<StorageTargets>(config, targetMap);
  ASSERT_OK(targets->init(executor));
  ASSERT_EQ(targets->engines().size(), 1);
  samples.clear();
  collector.collectAll(0, samples, false);
}

}  // namespace
}  // namespace hf3fs::storage
