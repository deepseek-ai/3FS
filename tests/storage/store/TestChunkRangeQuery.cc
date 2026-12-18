#include <folly/ScopeGuard.h>
#include <limits>
#include <memory>

#include "common/serde/Serde.h"
#include "storage/store/StorageTarget.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::storage::test {
namespace {

std::vector<ChunkId> rangeIds(const std::vector<std::pair<ChunkId, ChunkMetadata>> &chunks) {
  std::vector<ChunkId> ids;
  for (const auto &[id, metadata] : chunks) ids.push_back(id);
  return ids;
}

class TestEngineChunkRange : public ::testing::Test {
 protected:
  void SetUp() override {
    chunk_engine::EngineOption option{};
    option.create = true;
    option.prefix_len = sizeof(PrefixId);
    option.max_background_jobs = 2;
    std::string error;
    uint8_t kind = 0;
    engine_ = chunk_engine::create((path_.path() / "engine").string(), option, kind, error);
    ASSERT_TRUE(error.empty()) << error;
    ASSERT_NE(engine_, nullptr);

    target_ = StorageTarget::enable_shared_from_this::create(config_, 0, *engine_, "range-test-disk");
    PhysicalConfig physical;
    physical.path = path_.path() / "target";
    physical.allow_disk_without_uuid = true;
    physical.chain_id = 1;
    ASSERT_OK(target_->create(physical));
  }

  void TearDown() override {
    target_.reset();
    if (engine_) chunk_engine::release(rust::Box<chunk_engine::Engine>::from_raw(engine_));
  }

  Result<Void> put(const ChunkId &id) { return put(*engine_, target_->prefixId(), id); }

  Result<Void> put(chunk_engine::Engine &engine, PrefixId prefix, const ChunkId &id) {
    std::string key(reinterpret_cast<const char *>(&prefix), sizeof(prefix));
    key.append(id.data());
    const std::string payload = "range payload";
    chunk_engine::UpdateReq req{};
    req.inline_chunk = true;
    req.without_checksum = true;
    req.data = reinterpret_cast<uint64_t>(payload.data());
    req.length = payload.size();
    req.update_ver = 1;
    req.chain_ver = prefix;
    req.access_timestamp = (uint64_t{123} << 32) | 456;
    std::string error;
    auto writing = engine.update_raw_chunk(ChunkEngine::toSlice(key), req, error);
    if (!error.empty()) return makeError(StorageCode::kChunkWriteFailed, std::move(error));
    SCOPE_EXIT {
      if (writing) engine.release_writing_chunk(writing);
    };
    const chunk_engine::WritingChunk *ptr = writing;
    chunk_engine::RocksDBMetrics metrics{};
    engine.persist_raw_chunks(rust::Slice<const chunk_engine::WritingChunk *const>{&ptr, 1}, false, metrics, error);
    if (!error.empty()) return makeError(StorageCode::kChunkMetadataSetError, std::move(error));
    engine.commit_raw_chunk(writing, false, error);
    writing = nullptr;
    if (!error.empty()) return makeError(StorageCode::kChunkMetadataSetError, std::move(error));
    return Void{};
  }

  folly::test::TemporaryDirectory path_;
  StorageTarget::Config config_;
  chunk_engine::Engine *engine_ = nullptr;
  std::shared_ptr<StorageTarget> target_;
};

TEST_F(TestEngineChunkRange, OrderedPagesKeepPrefixKeysAndLegacyOrder) {
  const std::vector<ChunkId> ordered{
      ChunkId(std::string("\x80", 1)),
      ChunkId(std::string("\x80\0", 2)),
      ChunkId(std::string("\x80\0\xff", 3)),
      ChunkId(std::string("\x80\x7f", 2)),
      ChunkId(std::string("\x80\xff", 2)),
      ChunkId(std::string("\x81", 1)),
  };
  for (const auto &id : ordered) ASSERT_OK(put(id));
  ASSERT_OK(put(ChunkId(std::string("a"))));
  ASSERT_OK(put(ChunkId(std::string("b"))));

  ChunkIdRange range{ordered.front(), ChunkId(std::string("\x82", 1)), 2};
  std::vector<ChunkId> actual;
  for (size_t pageCount = 0;; ++pageCount) {
    ASSERT_LE(pageCount, ordered.size());
    auto page = target_->queryChunks(range);
    ASSERT_OK(page);
    auto ids = rangeIds(*page);
    actual.insert(actual.end(), ids.begin(), ids.end());
    if (page->size() < range.maxNumChunkIdsToProcess) break;
    range.advancePast(page->back().first);
  }
  EXPECT_EQ(actual, ordered);

  auto batch = target_->batchQueryChunks({{ChunkId{}, ordered.front(), 10},
                                          {ordered.front(), ChunkId(std::string("\x82", 1)), 10},
                                          {ordered[1], ordered[1].rangeEndForCurrentChunk(), 10}});
  ASSERT_OK(batch);
  ASSERT_EQ(batch->size(), 3);
  EXPECT_EQ(rangeIds((*batch)[0]), (std::vector<ChunkId>{ChunkId(std::string("b")), ChunkId(std::string("a"))}));
  EXPECT_EQ(rangeIds((*batch)[1]), ordered);
  EXPECT_EQ(rangeIds((*batch)[2]), std::vector<ChunkId>{ordered[1]});
}

TEST_F(TestEngineChunkRange, MetadataPageResumesAtFullLookaheadId) {
  const ChunkId ordered(std::string("\x80", 1));
  const ChunkId legacy(std::string("z"));
  const ChunkId extension(std::string("z\xff", 2));
  for (const auto &id : {ordered, legacy, extension}) ASSERT_OK(put(id));

  const auto prefixId = target_->prefixId();
  const std::string prefix(reinterpret_cast<const char *>(&prefixId), sizeof(prefixId));
  std::string error;
  bool invalidArg = true;
  auto first = engine_->query_raw_chunk_metadata_page(ChunkEngine::toSlice(prefix), {}, 2, invalidArg, error);
  ASSERT_TRUE(error.empty()) << error;
  ASSERT_FALSE(invalidArg);
  ASSERT_EQ(first->len(), 2u);
  const auto lookahead = first->chunk_id(1);
  EXPECT_EQ(std::string(lookahead.begin(), lookahead.end()), prefix + legacy.data());
  auto next = engine_->query_raw_chunk_metadata_page(ChunkEngine::toSlice(prefix), lookahead, 2, invalidArg, error);
  ASSERT_TRUE(error.empty()) << error;
  ASSERT_EQ(next->len(), 2u);
  const auto last = next->chunk_id(1);
  EXPECT_EQ(std::string(last.begin(), last.end()), prefix + extension.data());
  EXPECT_TRUE(next->chunk_inline_data(1).empty());

  auto invalid = engine_->query_raw_chunk_metadata_page(ChunkEngine::toSlice(prefix),
                                                        ChunkEngine::toSlice(legacy.data()),
                                                        1,
                                                        invalidArg,
                                                        error);
  EXPECT_TRUE(invalidArg);
  EXPECT_FALSE(error.empty());
  EXPECT_EQ(invalid->len(), 0u);

  ChunkMetaVector rows;
  ASSERT_OK(target_->getAllMetadata(rows, &legacy, 2));
  ASSERT_EQ(rows.size(), 2u);
  EXPECT_EQ(rows[0].chunkId, legacy);
  EXPECT_EQ(rows[1].chunkId, extension);

  ChunkMetaVector internalFull, adminFull;
  ASSERT_OK(target_->getAllMetadata(internalFull));
  ASSERT_OK(target_->getAllMetadata(adminFull, nullptr, std::numeric_limits<uint32_t>::max()));
  EXPECT_EQ(serde::serialize(adminFull), serde::serialize(internalFull));

  ASSERT_RESULT_EQ(std::optional(extension), target_->nextMetadataChunkId(legacy));
  const ChunkId missing(std::string("\x81", 1));
  ASSERT_RESULT_EQ(std::optional(legacy), target_->nextMetadataChunkId(missing));
  ASSERT_RESULT_EQ(std::optional<ChunkId>{}, target_->nextMetadataChunkId(extension));
}

TEST_F(TestEngineChunkRange, ClassicPointShortcutDoesNotHideOrderedPrefixKeys) {
  config_.set_point_query_strategy(PointQueryStrategy::CLASSIC);
  const ChunkId first(
      std::string("\x80"
                  "a",
                  2));
  const ChunkId extension(first.rangeEndForCurrentChunk());
  const ChunkId last(
      std::string("\x80"
                  "a\xff",
                  3));
  for (const auto &id : {first, extension, last}) ASSERT_OK(put(id));
  auto chunks = target_->queryChunks({first, first.incrementedAsBigEndian(), 10});
  ASSERT_OK(chunks);
  EXPECT_EQ(rangeIds(*chunks), (std::vector<ChunkId>{first, extension, last}));

  for (auto strategy : {PointQueryStrategy::CLASSIC, PointQueryStrategy::MODERN}) {
    config_.set_point_query_strategy(strategy);
    auto zero = target_->queryChunks({first, first.rangeEndForCurrentChunk(), 0});
    ASSERT_OK(zero);
    EXPECT_TRUE(zero->empty());
    auto empty = target_->queryChunks({first, first, 10});
    ASSERT_OK(empty);
    EXPECT_TRUE(empty->empty());
  }
}

TEST_F(TestEngineChunkRange, CrossRegionBoundsRemainInvalidArguments) {
  const ChunkId high(std::string("\x81", 1));
  const ChunkId low(std::string("a"));
  for (auto count : {0u, 1u}) {
    const ChunkIdRange invalid{low, high, count};
    ASSERT_ERROR(ChunkEngine::queryChunks(*engine_, invalid, target_->prefixId()), StatusCode::kInvalidArg);
    ASSERT_ERROR(ChunkEngine::batchQueryChunks(*engine_,
                                               {{low, low.rangeEndForCurrentChunk(), 1}, invalid},
                                               target_->prefixId()),
                 StatusCode::kInvalidArg);
    ASSERT_ERROR(target_->queryChunks(invalid), StatusCode::kInvalidArg);
    ASSERT_ERROR(target_->batchQueryChunks({invalid}), StatusCode::kInvalidArg);
  }
}

TEST_F(TestEngineChunkRange, MergeAcrossEnginesAndNamespacesPreservesOrderAndMetadata) {
  chunk_engine::EngineOption option{};
  option.create = true;
  option.prefix_len = sizeof(PrefixId);
  option.max_background_jobs = 2;
  std::string error;
  uint8_t kind = 0;
  auto second = chunk_engine::create((path_.path() / "second-engine").string(), option, kind, error);
  SCOPE_EXIT {
    if (second) chunk_engine::release(rust::Box<chunk_engine::Engine>::from_raw(second));
  };
  ASSERT_TRUE(error.empty()) << error;
  ASSERT_NE(second, nullptr);

  const auto id = [](std::string suffix) { return ChunkId(std::string("\x80", 1) + suffix); };
  const ChunkId end(std::string("\x81", 1));
  const std::vector<ChunkEngine::MergeQuerySource> sources{{*engine_, PrefixId{7}},
                                                           {*second, PrefixId{2}},
                                                           {*engine_, PrefixId{5}}};
  for (const auto &chunkId : {id(""), id("a"), id("c"), id(std::string("\xff", 1))}) {
    ASSERT_OK(put(*engine_, PrefixId{7}, chunkId));
  }
  for (const auto &chunkId : {id("a"), id("b"), end}) ASSERT_OK(put(*second, PrefixId{2}, chunkId));
  for (const auto &chunkId : {id(std::string("a\0", 2)), id("d")}) {
    ASSERT_OK(put(*engine_, PrefixId{5}, chunkId));
  }
  ASSERT_OK(put(*engine_, PrefixId{9}, id("")));
  ASSERT_OK(put(*engine_, PrefixId{7}, ChunkId(std::string("legacy"))));

  const std::vector<std::pair<PrefixId, ChunkId>> expected{
      {PrefixId{7}, id("")},
      {PrefixId{7}, id("a")},
      {PrefixId{2}, id("a")},
      {PrefixId{5}, id(std::string("a\0", 2))},
      {PrefixId{2}, id("b")},
      {PrefixId{7}, id("c")},
      {PrefixId{5}, id("d")},
      {PrefixId{7}, id(std::string("\xff", 1))},
  };
  for (auto limit : {2u, 3u, 100u}) {
    auto chunks = ChunkEngine::mergeQueryChunks(sources, {id(""), end, limit});
    ASSERT_OK(chunks);
    ASSERT_EQ(chunks->size(), std::min<size_t>(limit, expected.size()));
    for (size_t i = 0; i < chunks->size(); ++i) {
      const auto &chunk = (*chunks)[i];
      EXPECT_EQ(chunk.prefixId, expected[i].first);
      EXPECT_EQ(chunk.chunkId, expected[i].second);
      auto &engine = chunk.prefixId == PrefixId{2} ? *second : *engine_;
      auto original = ChunkEngine::queryChunk(engine, chunk.chunkId, chunk.prefixId);
      ASSERT_OK(original);
      original->fragmentChecksums.clear();
      EXPECT_EQ(chunk.metadata, *original);
      EXPECT_EQ(chunk.metadata.inlineData, "range payload");
      EXPECT_FALSE(chunk.metadata.etag.empty());
      EXPECT_EQ(chunk.metadata.accessTimestamp, AccessTimestamp{(uint64_t{123} << 32) | 456});
    }
  }

  auto exact = ChunkEngine::mergeQueryChunks(sources, {id("a"), id("a").rangeEndForCurrentChunk(), 10});
  ASSERT_OK(exact);
  ASSERT_EQ(exact->size(), 2);
  EXPECT_EQ((*exact)[0].prefixId, PrefixId{7});
  EXPECT_EQ((*exact)[1].prefixId, PrefixId{2});
  EXPECT_EQ((*exact)[0].chunkId, id("a"));
  EXPECT_EQ((*exact)[1].chunkId, id("a"));

  const std::vector<ChunkEngine::MergeQuerySource> repeated{{*engine_, PrefixId{7}}, {*engine_, PrefixId{7}}};
  auto duplicates = ChunkEngine::mergeQueryChunks(repeated, {id("a"), id("a").rangeEndForCurrentChunk(), 10});
  ASSERT_OK(duplicates);
  ASSERT_EQ(duplicates->size(), 2);
  EXPECT_EQ((*duplicates)[0].metadata, (*duplicates)[1].metadata);
}

TEST_F(TestEngineChunkRange, MergeValidatesBoundsBeforeEmptyResults) {
  const ChunkId begin(std::string("\x80", 1));
  const ChunkId end(std::string("\x81", 1));
  const ChunkId legacy(std::string("a"));
  const std::vector<ChunkEngine::MergeQuerySource> sources{{*engine_, target_->prefixId()}};
  for (auto limit : {0u, 10u}) {
    for (const auto &range : {ChunkIdRange{ChunkId{}, end, limit},
                              ChunkIdRange{begin, ChunkId{}, limit},
                              ChunkIdRange{legacy, end, limit},
                              ChunkIdRange{end, legacy, limit}}) {
      ASSERT_ERROR(ChunkEngine::mergeQueryChunks(sources, range), StatusCode::kInvalidArg);
      ASSERT_ERROR(ChunkEngine::mergeQueryChunks({}, range), StatusCode::kInvalidArg);
    }
  }
  for (const auto &range :
       {ChunkIdRange{begin, end, 0}, ChunkIdRange{end, begin, 10}, ChunkIdRange{begin, begin, 10}}) {
    auto chunks = ChunkEngine::mergeQueryChunks(sources, range);
    ASSERT_OK(chunks);
    EXPECT_TRUE(chunks->empty());
  }
  auto noSources = ChunkEngine::mergeQueryChunks({}, {begin, end, 10});
  ASSERT_OK(noSources);
  EXPECT_TRUE(noSources->empty());
}

TEST_F(TestEngineChunkRange, MergeChecksEnginePrefixLengthEvenWithZeroLimit) {
  chunk_engine::EngineOption option{};
  option.create = true;
  option.prefix_len = 1;
  option.max_background_jobs = 2;
  std::string error;
  uint8_t kind = 0;
  auto incompatible = chunk_engine::create((path_.path() / "incompatible-engine").string(), option, kind, error);
  SCOPE_EXIT {
    if (incompatible) chunk_engine::release(rust::Box<chunk_engine::Engine>::from_raw(incompatible));
  };
  ASSERT_TRUE(error.empty()) << error;
  ASSERT_NE(incompatible, nullptr);
  const std::vector<ChunkEngine::MergeQuerySource> sources{{*engine_, target_->prefixId()},
                                                           {*incompatible, PrefixId{2}}};
  const ChunkId begin(std::string("\x80", 1));
  const ChunkId end(std::string("\x81", 1));
  ASSERT_ERROR(ChunkEngine::mergeQueryChunks(sources, {begin, end, 0}), StorageCode::kChunkMetadataGetError);
}

}  // namespace
}  // namespace hf3fs::storage::test
