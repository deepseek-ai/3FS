#include <algorithm>
#include <folly/ScopeGuard.h>

#include "storage/store/ChunkEngine.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::storage::test {
namespace {

std::vector<std::string> pageIds(const SyncChunkPage &page) {
  std::vector<std::string> ids;
  for (const auto &entry : page.entries) {
    ids.push_back(entry.chunkId.data());
  }
  return ids;
}

// Includes unsigned bytes and strict prefixes, which ordinary reverse lexicographic sorting gets wrong.
std::vector<std::string> legacyBinaryIds() {
  return {std::string("\x7f", 1), std::string("\x7f\0", 2), "b", "a", std::string("a\0", 2), std::string("\0", 1)};
}

std::vector<std::string> mixedBinaryIds() {
  std::vector<std::string> ids{std::string("\x80", 1),
                               std::string("\x80\0", 2),
                               std::string("\x80\xff", 2),
                               std::string("\x81", 1),
                               std::string("\xff", 1),
                               std::string("\xff\0", 2),
                               std::string("\xff\xff", 2)};
  const auto legacy = legacyBinaryIds();
  ids.insert(ids.end(), legacy.begin(), legacy.end());
  return ids;
}

template <typename Query>
void checkPages(Query query, const std::vector<std::string> &expected, uint32_t limit) {
  auto begin = SyncChunkBoundary::start();
  const auto end = SyncChunkBoundary::end();
  std::vector<std::string> ids;
  size_t pageCount = 0;
  for (;;) {
    ASSERT_LE(++pageCount, expected.size() + 1);
    auto page = query(begin, end, limit);
    ASSERT_OK(page);
    ASSERT_OK(validateSyncChunkPage(*page, begin, end));
    auto current = pageIds(*page);
    ids.insert(ids.end(), current.begin(), current.end());
    if (page->reachedUpperBound) break;
    begin = page->coveredEnd;
  }
  EXPECT_EQ(ids, expected);
}

class TestEngineSyncChunkPage : public ::testing::Test {
 protected:
  void SetUp() override {
    chunk_engine::EngineOption option{};
    option.create = true;
    option.prefix_len = sizeof(PrefixId);
    option.max_background_jobs = 2;
    std::string error;
    uint8_t kind = 0;
    engine_ = chunk_engine::create(path_.path().string(), option, kind, error);
    ASSERT_TRUE(error.empty()) << error;
    ASSERT_NE(engine_, nullptr);
  }

  void TearDown() override {
    if (engine_) chunk_engine::release(rust::Box<chunk_engine::Engine>::from_raw(engine_));
  }

  Result<Void> put(PrefixId prefix,
                   std::string_view id,
                   uint32_t version = 1,
                   bool committed = true,
                   bool remove = false) {
    std::string key(reinterpret_cast<const char *>(&prefix), sizeof(prefix));
    key.append(id);
    const std::string payload = "sync page payload";
    chunk_engine::UpdateReq req{};
    req.inline_chunk = true;
    req.without_checksum = true;
    req.is_remove = remove;
    req.data = reinterpret_cast<uint64_t>(payload.data());
    req.length = remove ? 0 : payload.size();
    req.update_ver = version;
    req.chain_ver = 7;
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
    if (committed) {
      engine_->commit_raw_chunk(writing, false, error);
      writing = nullptr;
      if (!error.empty()) return makeError(StorageCode::kChunkMetadataSetError, std::move(error));
    }
    // Uncommitted calls deliberately release their owner: the retained aborted write must remain visible.
    return Void{};
  }

  folly::test::TemporaryDirectory path_;
  chunk_engine::Engine *engine_ = nullptr;
};

TEST_F(TestEngineSyncChunkPage, BinaryOrderAndReplicaIndependentCursor) {
  const auto expected = mixedBinaryIds();
  for (const auto &id : expected) {
    ASSERT_OK(put(PrefixId{1}, id));
    ASSERT_OK(put(PrefixId{2}, id));
  }
  ASSERT_OK(put(PrefixId{3}, "foreign"));
  checkPages(
      [&](const auto &begin, const auto &end, auto limit) {
        return ChunkEngine::querySyncChunkPage(*engine_, PrefixId{1}, begin, end, limit);
      },
      expected,
      1);

  auto begin = SyncChunkBoundary::start();
  const auto end = SyncChunkBoundary::end();
  for (size_t i = 0; i < expected.size(); ++i) {
    auto remote = ChunkEngine::querySyncChunkPage(*engine_, PrefixId{1}, begin, end, 1);
    ASSERT_OK(remote);
    auto local = ChunkEngine::querySyncChunkPage(*engine_, PrefixId{2}, begin, remote->coveredEnd, 1);
    ASSERT_OK(local);
    ASSERT_OK(validateSyncChunkPage(*local, begin, remote->coveredEnd));
    EXPECT_EQ(pageIds(*local), pageIds(*remote));
    EXPECT_TRUE(local->reachedUpperBound);
    begin = remote->coveredEnd;
  }
  EXPECT_EQ(begin, end);
}

TEST_F(TestEngineSyncChunkPage, WritingOnlyOverlayAndPendingDelete) {
  const PrefixId prefix{1};
  ASSERT_OK(put(prefix, "z"));
  ASSERT_OK(put(prefix, "m"));
  ASSERT_OK(put(prefix, "a"));
  ASSERT_OK(put(prefix, "z", 2, false));
  ASSERT_OK(put(prefix, "t", 1, false));
  ASSERT_OK(put(prefix, "m", 2, false, true));
  ASSERT_OK(put(prefix, std::string("\0", 1), 1, false));
  const auto end = SyncChunkBoundary::end();

  auto first = ChunkEngine::querySyncChunkPage(*engine_, prefix, SyncChunkBoundary::start(), end, 1);
  ASSERT_OK(first);
  EXPECT_EQ(pageIds(*first), (std::vector<std::string>{"z", "t"}));
  EXPECT_EQ(first->coveredEnd, SyncChunkBoundary::fromChunkId("m"));
  ASSERT_EQ(first->entries.size(), 2);
  EXPECT_EQ(first->entries[0].updateVer, ChunkVer{2});
  EXPECT_EQ(first->entries[0].commitVer, ChunkVer{1});
  EXPECT_EQ(first->entries[0].chunkState, ChunkState::CLEAN);
  EXPECT_EQ(first->entries[1].commitVer, ChunkVer{0});

  auto pending =
      ChunkEngine::querySyncChunkPage(*engine_, prefix, first->coveredEnd, SyncChunkBoundary::fromChunkId("a"), 1);
  ASSERT_OK(pending);
  ASSERT_EQ(pending->entries.size(), 1);
  EXPECT_EQ(pending->entries[0].chunkId, ChunkId(std::string_view("m")));
  EXPECT_EQ(pending->entries[0].updateVer, ChunkVer{2});
  EXPECT_EQ(pending->entries[0].chunkState, ChunkState::CLEAN);

  auto tail = ChunkEngine::querySyncChunkPage(*engine_, prefix, SyncChunkBoundary::fromChunkId("a"), end, 1);
  ASSERT_OK(tail);
  EXPECT_EQ(pageIds(*tail), (std::vector<std::string>{"a", std::string("\0", 1)}));
  EXPECT_TRUE(tail->reachedUpperBound);

  ASSERT_OK(put(PrefixId{2}, "only-writing", 1, false));
  auto writingOnly = ChunkEngine::querySyncChunkPage(*engine_, PrefixId{2}, SyncChunkBoundary::start(), end, 1);
  ASSERT_OK(writingOnly);
  EXPECT_EQ(pageIds(*writingOnly), (std::vector<std::string>{"only-writing"}));
  EXPECT_TRUE(writingOnly->reachedUpperBound);
}

TEST_F(TestEngineSyncChunkPage, MixedEncodingWritingOverlayAndPendingDelete) {
  const PrefixId prefix{1};
  const std::string firstId(
      "\x80"
      "a",
      2);
  const std::string writingId(
      "\x80"
      "b",
      2);
  const std::string deletedId("\x80m", 2);
  const std::string nextMarker("\x81", 1);
  const std::string lastMarker("\xff", 1);
  for (const auto &id : {firstId, deletedId, nextMarker, std::string("b")}) {
    ASSERT_OK(put(prefix, id));
  }
  ASSERT_OK(put(prefix, firstId, 2, false));
  ASSERT_OK(put(prefix, writingId, 1, false));
  ASSERT_OK(put(prefix, deletedId, 2, false, true));
  ASSERT_OK(put(prefix, lastMarker, 1, false));
  ASSERT_OK(put(prefix, "a", 1, false));
  const auto start = SyncChunkBoundary::start();
  const auto end = SyncChunkBoundary::end();

  checkPages(
      [&](const auto &begin, const auto &upper, auto limit) {
        return ChunkEngine::querySyncChunkPage(*engine_, prefix, begin, upper, limit);
      },
      {firstId, writingId, deletedId, nextMarker, lastMarker, "b", "a"},
      1);

  auto first = ChunkEngine::querySyncChunkPage(*engine_, prefix, start, end, 1);
  ASSERT_OK(first);
  ASSERT_OK(validateSyncChunkPage(*first, start, end));
  EXPECT_EQ(pageIds(*first), (std::vector<std::string>{firstId, writingId}));
  EXPECT_EQ(first->coveredEnd, SyncChunkBoundary::fromChunkId(deletedId));
  ASSERT_EQ(first->entries.size(), 2);
  EXPECT_EQ(first->entries[0].updateVer, ChunkVer{2});
  EXPECT_EQ(first->entries[0].commitVer, ChunkVer{1});
  EXPECT_EQ(first->entries[0].chunkState, ChunkState::CLEAN);
  EXPECT_EQ(first->entries[1].commitVer, ChunkVer{0});

  const auto upper = SyncChunkBoundary::fromChunkId(nextMarker);
  auto pending = ChunkEngine::querySyncChunkPage(*engine_, prefix, first->coveredEnd, upper, 1);
  ASSERT_OK(pending);
  ASSERT_OK(validateSyncChunkPage(*pending, first->coveredEnd, upper));
  ASSERT_EQ(pending->entries.size(), 1);
  EXPECT_EQ(pending->entries[0].chunkId, ChunkId(deletedId));
  EXPECT_EQ(pending->entries[0].updateVer, ChunkVer{2});
  EXPECT_EQ(pending->entries[0].chunkState, ChunkState::CLEAN);

  // With no committed entries, pending IDs still use the same mixed order.
  for (const auto &id : {lastMarker, std::string("a"), firstId}) {
    ASSERT_OK(put(PrefixId{2}, id, 1, false));
  }
  auto writingOnly = ChunkEngine::querySyncChunkPage(*engine_, PrefixId{2}, start, end, 1);
  ASSERT_OK(writingOnly);
  ASSERT_OK(validateSyncChunkPage(*writingOnly, start, end));
  EXPECT_EQ(pageIds(*writingOnly), (std::vector<std::string>{firstId, lastMarker, "a"}));
  EXPECT_TRUE(writingOnly->reachedUpperBound);
}

TEST_F(TestEngineSyncChunkPage, MetadataMappingAndEmptyRanges) {
  const PrefixId prefix{1};
  ASSERT_OK(put(prefix, "a"));
  const auto start = SyncChunkBoundary::start();
  const auto end = SyncChunkBoundary::end();
  auto page = ChunkEngine::querySyncChunkPage(*engine_, prefix, start, end, 1);
  ASSERT_OK(page);
  ASSERT_EQ(page->entries.size(), 1);
  auto meta = ChunkEngine::queryChunk(*engine_, ChunkId(std::string_view("a")), prefix);
  ASSERT_OK(meta);
  EXPECT_EQ(page->entries[0].chainVer, meta->chainVer);
  EXPECT_EQ(page->entries[0].updateVer, meta->updateVer);
  EXPECT_EQ(page->entries[0].commitVer, meta->commitVer);
  EXPECT_EQ(page->entries[0].checksum, meta->checksum());
  EXPECT_EQ(page->entries[0].chunkState, ChunkState::COMMIT);

  auto empty = ChunkEngine::querySyncChunkPage(*engine_, PrefixId{2}, start, end, 1);
  ASSERT_OK(empty);
  EXPECT_TRUE(empty->entries.empty());
  EXPECT_TRUE(empty->reachedUpperBound);
  auto done = ChunkEngine::querySyncChunkPage(*engine_, prefix, end, end, 1);
  ASSERT_OK(done);
  EXPECT_TRUE(done->entries.empty());
  EXPECT_EQ(done->coveredEnd, end);
  EXPECT_TRUE(done->reachedUpperBound);
  EXPECT_EQ(ChunkEngine::querySyncChunkPage(*engine_, prefix, start, end, 0).error().code(), StatusCode::kInvalidArg);
  EXPECT_EQ(ChunkEngine::querySyncChunkPage(*engine_, prefix, end, start, 1).error().code(), StatusCode::kInvalidArg);
}

}  // namespace
}  // namespace hf3fs::storage::test
