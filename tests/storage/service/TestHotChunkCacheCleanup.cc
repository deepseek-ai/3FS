#include <array>
#include <folly/ScopeGuard.h>
#include <memory>
#include <unistd.h>

#include "common/utils/Duration.h"
#include "common/utils/Size.h"
#include "storage/service/HotChunkCache.h"
#include "storage/store/ChunkEngine.h"
#include "storage/store/ChunkHolder.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::storage {
namespace {

class TestHotChunkCacheCleanup : public ::testing::Test {
 protected:
  void SetUp() override {
    chunk_engine::EngineOption option{};
    option.create = true;
    option.prefix_len = sizeof(PrefixId);
    option.max_background_jobs = 2;
    option.meta_cache_max_size = 1024;
    std::string error;
    uint8_t kind = 0;
    engine_ = chunk_engine::create(path_.path().string(), option, kind, error);
    ASSERT_TRUE(error.empty()) << error;
    ASSERT_NE(engine_, nullptr);

    config_.set_enable(true);
    config_.set_capacity(1_MB);
    config_.set_shards(1);
  }

  void TearDown() override {
    // Each test's cache and readers are locals, destroyed before the engine.
    if (engine_) chunk_engine::release(rust::Box<chunk_engine::Engine>::from_raw(engine_));
  }

  static std::string engineKey(std::string_view id) {
    const PrefixId prefix{1};
    std::string key(reinterpret_cast<const char *>(&prefix), sizeof(prefix));
    key.append(id);
    return key;
  }

  Result<Void> put(std::string_view id, const std::string &data) {
    const auto key = engineKey(id);
    chunk_engine::UpdateReq req{};
    req.is_put = true;
    req.without_checksum = true;
    req.use_normal_fd = true;
    req.exact_chunk_size = true;
    req.data = reinterpret_cast<uint64_t>(data.data());
    req.length = data.size();
    req.chain_ver = 1;
    std::string error;
    auto writing = engine_->update_raw_chunk(ChunkEngine::toSlice(key), req, error);
    if (!error.empty()) return makeError(StorageCode::kChunkWriteFailed, std::move(error));
    SCOPE_EXIT {
      if (writing) engine_->release_writing_chunk(writing);
    };
    const chunk_engine::WritingChunk *ptr = writing;
    chunk_engine::RocksDBMetrics metrics{};
    engine_->persist_raw_chunks(rust::Slice<const chunk_engine::WritingChunk *const>{&ptr, 1}, false, metrics, error);
    if (!error.empty()) return makeError(StorageCode::kChunkMetadataSetError, std::move(error));
    engine_->commit_raw_chunk(writing, false, error);
    writing = nullptr;
    if (!error.empty()) return makeError(StorageCode::kChunkMetadataSetError, std::move(error));
    return Void{};
  }

  ChunkHolder get(std::string_view id) {
    const auto key = engineKey(id);
    std::string error;
    auto chunk = engine_->get_raw_chunk(ChunkEngine::toSlice(key), error);
    EXPECT_TRUE(error.empty()) << error;
    EXPECT_NE(chunk, nullptr);
    ChunkHolder holder;
    holder.set(engine_, chunk);
    return holder;
  }

  HotChunkCache::EntryPtr makeEntry(std::string_view id, const std::string &data) {
    auto identity = get(id).downgrade();
    if (!identity) return nullptr;
    return std::make_shared<HotChunkCacheEntry>(data, std::move(*identity));
  }

  HotChunkCache::EntryPtr lookupCurrent(HotChunkCache &cache, const std::string &id) {
    auto reader = get(id);
    return reader.chunk() ? cache.lookup(id, *reader.chunk()) : nullptr;
  }

  folly::test::TemporaryDirectory path_;
  chunk_engine::Engine *engine_ = nullptr;
  HotChunkCache::Config config_;
  const std::string payload_ = std::string(4_KB, 'a');
  const std::string replacement_ = std::string(4_KB, 'b');
};

class TestHotChunkCacheLru : public TestHotChunkCacheCleanup {};

TEST_F(TestHotChunkCacheLru, InsertLookupAndPointerCheck) {
  HotChunkCache cache(config_);
  ASSERT_OK(put("k1", payload_));
  auto reader = get("k1");
  ASSERT_NE(reader.chunk(), nullptr);
  cache.insert("k1", makeEntry("k1", payload_));

  auto entry = cache.lookup("k1", *reader.chunk());
  ASSERT_NE(entry, nullptr);
  EXPECT_EQ(entry->data, payload_);
  EXPECT_EQ(cache.hitCount(), 1);
  EXPECT_EQ(cache.lookup("missing", *reader.chunk()), nullptr);
  EXPECT_EQ(cache.missCount(), 1);

  // An old populate can finish after a concurrent update has invalidated the cache.
  ASSERT_OK(put("k1", replacement_));
  cache.invalidate("k1");
  cache.insert("k1", entry);
  auto current = get("k1");
  ASSERT_NE(current.chunk(), nullptr);
  EXPECT_EQ(cache.lookup("k1", *current.chunk()), nullptr);
  EXPECT_EQ(cache.staleCount(), 1);
  EXPECT_EQ(cache.totalEntries(), 0);
}

TEST_F(TestHotChunkCacheLru, LruEvictionIsGlobal) {
  config_.set_capacity(2600);  // Fits two 1,000-byte payloads with key and entry overhead.
  HotChunkCache cache(config_);
  const std::string data(1000, 'a');
  const std::string large(4000, 'b');
  ASSERT_OK(put("k1", data));
  ASSERT_OK(put("k2", data));
  ASSERT_OK(put("k3", data));
  ASSERT_OK(put("k4", large));

  cache.insert("k1", makeEntry("k1", data));
  cache.insert("k2", makeEntry("k2", data));
  ASSERT_EQ(cache.totalEntries(), 2);
  auto first = get("k1");
  ASSERT_NE(first.chunk(), nullptr);
  ASSERT_NE(cache.lookup("k1", *first.chunk()), nullptr);
  cache.insert("k3", makeEntry("k3", data));
  ASSERT_EQ(cache.totalEntries(), 2);
  EXPECT_NE(cache.lookup("k1", *first.chunk()), nullptr);
  EXPECT_EQ(lookupCurrent(cache, "k2"), nullptr);
  EXPECT_NE(lookupCurrent(cache, "k3"), nullptr);

  cache.insert("k4", makeEntry("k4", large));
  EXPECT_EQ(lookupCurrent(cache, "k4"), nullptr);

  const std::string replacement(1000, 'c');
  ASSERT_OK(put("k1", replacement));
  cache.insert("k1", makeEntry("k1", replacement));
  ASSERT_EQ(cache.totalEntries(), 2);
  EXPECT_EQ(cache.lookup("k1", *first.chunk()), nullptr);
  cache.insert("k1", makeEntry("k1", replacement));
  auto current = get("k1");
  ASSERT_NE(current.chunk(), nullptr);
  auto entry = cache.lookup("k1", *current.chunk());
  ASSERT_NE(entry, nullptr);
  EXPECT_EQ(entry->data, replacement);
  cache.invalidate("k1");
  EXPECT_EQ(cache.lookup("k1", *current.chunk()), nullptr);
  cache.clear();
  EXPECT_EQ(cache.totalEntries(), 0);
  EXPECT_EQ(cache.totalBytes(), 0);
}

TEST_F(TestHotChunkCacheLru, PopulateDedup) {
  config_.set_max_concurrent_populates(2);
  HotChunkCache cache(config_);

  constexpr uint32_t chunkSize = 4_KB;
  ASSERT_TRUE(cache.tryBeginPopulate("k1", chunkSize));
  ASSERT_FALSE(cache.tryBeginPopulate("k1", chunkSize));  // deduplicated.
  ASSERT_TRUE(cache.tryBeginPopulate("k2", chunkSize));
  ASSERT_FALSE(cache.tryBeginPopulate("k3", chunkSize));  // over max_concurrent_populates.
  cache.finishPopulate("k1");
  ASSERT_TRUE(cache.tryBeginPopulate("k3", chunkSize));
  cache.finishPopulate("k2");
  cache.finishPopulate("k3");
  ASSERT_TRUE(cache.tryBeginPopulate("k1", chunkSize));
  cache.finishPopulate("k1");
}

TEST_F(TestHotChunkCacheLru, PopulateLimitsEntryToShardCapacity) {
  config_.set_capacity(1000);
  config_.set_shards(2);
  config_.set_max_concurrent_populates(1);
  HotChunkCache cache(config_);

  // The 2-byte key and 128 bytes of overhead leave 370 bytes for the chunk.
  ASSERT_FALSE(cache.tryBeginPopulate("k1", 371));
  ASSERT_TRUE(cache.tryBeginPopulate("k1", 370));
  config_.set_capacity(998);
  EXPECT_FALSE(cache.canStore("k1", 370));
  cache.finishPopulate("k1");
}

TEST_F(TestHotChunkCacheCleanup, RetainsMetadataAndIndependentReaders) {
  HotChunkCache cache(config_);
  ASSERT_OK(put("chunk", payload_));
  auto oldReader = get("chunk");
  ASSERT_NE(oldReader.chunk(), nullptr);
  const auto strongCount = engine_->raw_chunk_strong_count(oldReader.chunk());
  cache.insert("chunk", makeEntry("chunk", payload_));
  const auto bytes = cache.totalBytes();

  // Downgrading and copying the cache entry add no Rust strong owner.
  auto hit = cache.lookup("chunk", *oldReader.chunk());
  ASSERT_NE(hit, nullptr);
  EXPECT_EQ(engine_->raw_chunk_strong_count(oldReader.chunk()), strongCount);
  EXPECT_EQ(cache.evictUnreferenced(), 0);
  ASSERT_OK(put("chunk", replacement_));
  EXPECT_EQ(engine_->raw_chunk_strong_count(oldReader.chunk()), 1);
  EXPECT_FALSE(hit->identity->expired());
  EXPECT_EQ(cache.evictUnreferenced(), 0);
  EXPECT_EQ(cache.totalBytes(), bytes);

  oldReader.reset();
  EXPECT_TRUE(hit->identity->expired());
  EXPECT_EQ(cache.evictUnreferenced(), 1);
  EXPECT_EQ(cache.totalEntries(), 0);
  EXPECT_EQ(cache.totalBytes(), 0);
  EXPECT_EQ(cache.evictUnreferenced(), 0);
}

TEST_F(TestHotChunkCacheCleanup, CachedBytesOutliveReleasedPhysicalChunk) {
  HotChunkCache cache(config_);
  ASSERT_OK(put("chunk", payload_));
  auto diskReader = get("chunk");
  ASSERT_NE(diskReader.chunk(), nullptr);
  cache.insert("chunk", makeEntry("chunk", payload_));
  auto cachedBytes = cache.lookup("chunk", *diskReader.chunk());
  ASSERT_NE(cachedBytes, nullptr);

  ASSERT_OK(put("chunk", replacement_));
  auto current = get("chunk");
  ASSERT_NE(current.chunk(), nullptr);
  ASSERT_NE(current.chunk()->raw_meta().pos, diskReader.chunk()->raw_meta().pos);
  // Only the outstanding real disk reader guarantees the old FD/offset is valid.
  const auto fd = diskReader.chunk()->fd_and_offset();
  std::string diskData(payload_.size(), '\0');
  ASSERT_EQ(::pread(fd.normal_fd, diskData.data(), diskData.size(), fd.offset), ssize_t(diskData.size()));
  EXPECT_EQ(diskData, payload_);

  const auto before = engine_->raw_used_size();
  const auto capacity = diskReader.chunk()->capacity();
  diskReader.reset();
  const auto after = engine_->raw_used_size();
  EXPECT_EQ(after.position_count + 1, before.position_count);
  EXPECT_EQ(after.allocated_size - after.reserved_size + capacity, before.allocated_size - before.reserved_size);
  EXPECT_EQ(cache.totalEntries(), 1);
  EXPECT_TRUE(cachedBytes->identity->expired());
  EXPECT_EQ(cachedBytes->data, payload_);
  EXPECT_EQ(cache.evictUnreferenced(), 1);
  EXPECT_EQ(cache.totalBytes(), 0);
  EXPECT_EQ(cachedBytes->data, payload_);
}

TEST_F(TestHotChunkCacheCleanup, PrunesAcrossShardsAndPreservesAccounting) {
  config_.set_shards(4);
  HotChunkCache cache(config_);
  std::array<std::string, 32> keys;
  for (size_t i = 0; i < keys.size(); ++i) {
    keys[i] = fmt::format("chunk-{:02}", i);
    ASSERT_OK(put(keys[i], payload_));
    cache.insert(keys[i], makeEntry(keys[i], payload_));
  }
  const auto bytes = cache.totalBytes();
  ASSERT_EQ(cache.totalEntries(), keys.size());
  for (size_t i = 0; i < keys.size(); i += 2) {
    ASSERT_OK(put(keys[i], replacement_));
  }

  EXPECT_EQ(cache.evictUnreferenced(), keys.size() / 2);
  EXPECT_EQ(cache.totalEntries(), keys.size() / 2);
  EXPECT_EQ(cache.totalBytes(), bytes / 2);
  for (size_t i = 0; i < keys.size(); ++i) {
    auto current = get(keys[i]);
    ASSERT_NE(current.chunk(), nullptr);
    EXPECT_EQ(cache.lookup(keys[i], *current.chunk()) != nullptr, i % 2 == 1);
  }
  EXPECT_EQ(cache.evictUnreferenced(), 0);
  cache.clear();
  EXPECT_EQ(cache.totalEntries(), 0);
  EXPECT_EQ(cache.totalBytes(), 0);
}

TEST_F(TestHotChunkCacheCleanup, CleanupPreservesLruOrder) {
  HotChunkCache cache(config_);
  ASSERT_OK(put("k1", payload_));
  ASSERT_OK(put("k2", payload_));
  ASSERT_OK(put("k3", payload_));
  auto first = makeEntry("k1", payload_);
  auto second = makeEntry("k2", payload_);
  auto third = makeEntry("k3", payload_);
  cache.insert("k1", first);
  config_.set_capacity(cache.totalBytes() * 2);
  cache.insert("k2", second);
  ASSERT_NE(lookupCurrent(cache, "k1"), nullptr);

  EXPECT_EQ(cache.evictUnreferenced(), 0);
  cache.insert("k3", third);
  EXPECT_EQ(cache.totalEntries(), 2);
  EXPECT_EQ(lookupCurrent(cache, "k2"), nullptr);
  EXPECT_NE(lookupCurrent(cache, "k1"), nullptr);
  EXPECT_NE(lookupCurrent(cache, "k3"), nullptr);
}

TEST_F(TestHotChunkCacheCleanup, BoundedSweepContinuesAfterCursorEntryChanges) {
  config_.set_capacity(4_MB);
  HotChunkCache cache(config_);
  ASSERT_OK(put("live", payload_));
  ASSERT_OK(put("expired", payload_));
  auto live = get("live");
  ASSERT_NE(live.chunk(), nullptr);
  auto liveEntry = makeEntry("live", payload_);
  auto expiredEntry = makeEntry("expired", payload_);
  ASSERT_NE(liveEntry, nullptr);
  ASSERT_NE(expiredEntry, nullptr);
  ASSERT_OK(put("expired", replacement_));
  ASSERT_TRUE(expiredEntry->identity->expired());

  // The first batch checks the 256 newest entries. The sweep then starts at
  // "promote", followed by entries that will be invalidated and replaced.
  constexpr size_t recentEntries = 256;
  cache.insert("expired", expiredEntry);
  cache.insert("replace", liveEntry);
  cache.insert("invalidate", liveEntry);
  cache.insert("promote", liveEntry);
  for (size_t i = 0; i < recentEntries; ++i) {
    cache.insert(fmt::format("recent-{}", i), liveEntry);
  }
  ASSERT_EQ(cache.totalEntries(), recentEntries + 4);
  ASSERT_EQ(cache.evictUnreferenced(), 0);
  ASSERT_EQ(cache.lookup("promote", *live.chunk()), liveEntry);
  cache.invalidate("invalidate");
  cache.insert("replace", liveEntry);
  EXPECT_EQ(cache.evictUnreferenced(), 1);
  EXPECT_EQ(cache.totalEntries(), recentEntries + 2);

  // Clearing between batches discards the cursor along with the old map.
  EXPECT_EQ(cache.evictUnreferenced(), 0);
  cache.clear();
  cache.insert("expired", expiredEntry);
  EXPECT_EQ(cache.evictUnreferenced(), 1);
  EXPECT_EQ(cache.totalBytes(), 0);
}

TEST_F(TestHotChunkCacheCleanup, DisabledAndStoppedCachesSkipCleanup) {
  config_.set_cleanup_interval(0_s);
  HotChunkCache cache(config_);
  ASSERT_OK(put("chunk", payload_));
  cache.insert("chunk", makeEntry("chunk", payload_));
  ASSERT_OK(put("chunk", replacement_));
  const auto bytes = cache.totalBytes();

  config_.set_capacity(0);
  EXPECT_EQ(cache.evictUnreferenced(), 0);
  EXPECT_EQ(cache.totalEntries(), 1);
  EXPECT_EQ(cache.totalBytes(), bytes);

  config_.set_capacity(1_MB);
  // A zero interval disables scheduling, not an explicit cleanup request.
  EXPECT_EQ(cache.evictUnreferenced(), 1);
  EXPECT_EQ(cache.totalBytes(), 0);
  cache.insert("chunk", makeEntry("chunk", replacement_));
  ASSERT_OK(put("chunk", payload_));
  ASSERT_OK(cache.stopAndJoin());
  EXPECT_EQ(cache.evictUnreferenced(), 0);
  EXPECT_EQ(cache.totalEntries(), 0);
  EXPECT_EQ(cache.totalBytes(), 0);
  EXPECT_FALSE(cache.enabled());
}

TEST_F(TestHotChunkCacheCleanup, OnlyOwningReadHoldersCanDowngrade) {
  ChunkHolder empty;
  EXPECT_FALSE(empty.downgrade());
  ASSERT_OK(put("read", payload_));
  auto owner = get("read");
  ASSERT_NE(owner.ownedReadChunk(), nullptr);
  EXPECT_TRUE(owner.downgrade());
  ChunkHolder nonOwning;
  nonOwning.set(nullptr, owner.chunk());
  EXPECT_EQ(nonOwning.ownedReadChunk(), nullptr);
  EXPECT_FALSE(nonOwning.downgrade());

  const auto key = engineKey("writing");
  chunk_engine::UpdateReq req{};
  req.inline_chunk = true;
  req.without_checksum = true;
  req.data = reinterpret_cast<uint64_t>(payload_.data());
  req.length = payload_.size();
  std::string error;
  auto writing = engine_->update_raw_chunk(ChunkEngine::toSlice(key), req, error);
  ASSERT_TRUE(error.empty()) << error;
  ASSERT_NE(writing, nullptr);
  ChunkHolder holder;
  holder.set(engine_, writing);
  ASSERT_NE(holder.chunk(), nullptr);
  EXPECT_EQ(holder.ownedReadChunk(), nullptr);
  EXPECT_FALSE(holder.downgrade());
}

}  // namespace
}  // namespace hf3fs::storage
