#include <gtest/gtest.h>
#include <set>
#include <tuple>

#include "client/blob_kv/LWW.h"

namespace hf3fs::testing {
namespace {

using namespace blob_kv;

constexpr uint32_t kChainTable = 1;  // Any HDD chain table; routes differ by version in these tests.

// A hint as captureRemoveRef builds it: one key, its old location(s) as refs.
PendingRecord hint(const std::string &key,
                   const std::vector<std::pair<char, uint64_t>> &locations,
                   uint64_t timestampUs,
                   uint32_t version) {
  PendingRecord record;
  record.kind = PendingKind::kRemoveRef;
  record.checkMode = PendingCheckMode::kHintKeysFirst;
  record.createTimestampUs = timestampUs;
  record.keys = {key};
  record.chunkChainTableId = kChainTable;
  record.chunkChainTableVersion = version;
  for (const auto &[chunk, offset] : locations) {
    record.chunkUuids.push_back(std::string(16, chunk));
    record.refs.push_back(
        {.chunkIndex = Varint32(record.chunkUuids.size() - 1), .keyIndex = Varint32(0), .offset = offset, .size = 100});
  }
  return record;
}

// The (key, chunk, offset) triples a set of records retires.
std::multiset<std::tuple<std::string, std::string, uint64_t>> retired(std::span<const PendingRecord> records) {
  std::multiset<std::tuple<std::string, std::string, uint64_t>> refs;
  for (const auto &record : records) {
    for (const auto &ref : record.refs) {
      refs.emplace(record.keys[ref.keyIndex], record.chunkUuids[ref.chunkIndex], uint64_t(ref.offset));
    }
  }
  return refs;
}

TEST(BlobKvRemoveRefHints, MergeByRouteKeepingEveryRef) {
  std::vector<PendingRecord> hints{
      hint("a", {{'x', 0}}, 10, 7),
      hint("b", {{'y', 0}}, 30, 7),
      hint("c", {{'x', 100}}, 20, 7),
      hint("d", {{'x', 200}, {'z', 0}}, 5, 7),  // A value in two chunks.
      hint("e", {{'x', 300}}, 40, 8),           // Another route version.
  };
  const auto merged = mergeRemoveRefHints(hints);
  ASSERT_EQ(merged.size(), 2u);
  for (const auto &record : merged) {
    ASSERT_TRUE(validatePendingRecord(record).hasValue());
  }
  EXPECT_EQ(retired(merged), retired(hints));
  const auto &same = merged[0].chunkChainTableVersion == 7 ? merged[0] : merged[1];
  EXPECT_EQ(same.keys.size(), 4u);
  EXPECT_EQ(same.chunkUuids.size(), 3u);  // Chunk x once.
  EXPECT_EQ(same.createTimestampUs, 30u);
  EXPECT_EQ(same.kind, PendingKind::kRemoveRef);
  EXPECT_EQ(same.checkMode, PendingCheckMode::kHintKeysFirst);
}

TEST(BlobKvRemoveRefHints, SplitOnRepeatedKeyAndSize) {
  // A key twice in one request cannot share a record: keys are distinct, and each counts as a live key gone.
  std::vector<PendingRecord> repeated{hint("a", {{'x', 0}}, 1, 7), hint("a", {{'y', 0}}, 2, 7)};
  EXPECT_EQ(mergeRemoveRefHints(repeated).size(), 2u);

  std::vector<PendingRecord> many;
  for (uint64_t i = 0; i < 1000; ++i)
    many.push_back(hint(std::string(100, 'k') + std::to_string(i), {{'x', i * 100}}, i, 7));
  const auto merged = mergeRemoveRefHints(many);
  EXPECT_GT(merged.size(), 1u);
  EXPECT_LT(merged.size(), many.size() / 10);
  for (const auto &record : merged) {
    ASSERT_TRUE(validatePendingRecord(record).hasValue());
    EXPECT_LE(serde::serialize(record).size(), kInlineValueMaxSize);
  }
  EXPECT_EQ(retired(merged), retired(many));
}

TEST(BlobKvRemoveRefHints, RecordsStayInlineWhateverTheHints) {
  // Short keys and values in several chunks: many small parts, where per-part framing weighs most.
  std::vector<PendingRecord> hints;
  for (uint64_t i = 0; i < 2000; ++i) {
    const auto chunk = static_cast<char>('a' + i % 50);
    hints.push_back(hint(std::to_string(i), {{chunk, i * 100}, {static_cast<char>(chunk + 50), i * 100}}, i, 7));
  }
  const auto merged = mergeRemoveRefHints(hints);
  EXPECT_LT(merged.size(), hints.size() / 10);
  for (const auto &record : merged) {
    ASSERT_TRUE(validatePendingRecord(record).hasValue());
    EXPECT_LE(serde::serialize(record).size(), kInlineValueMaxSize);
  }
  EXPECT_EQ(retired(merged), retired(hints));
}

TEST(BlobKvRemoveRefHints, HintsWithoutRefsStayAlone) {
  auto legacy = hint("a", {{'x', 0}}, 1, 7);
  legacy.refs.clear();
  std::vector<PendingRecord> hints{legacy, hint("b", {{'x', 100}}, 2, 7), hint("c", {{'x', 200}}, 3, 7)};
  const auto merged = mergeRemoveRefHints(hints);
  ASSERT_EQ(merged.size(), 2u);
  size_t withoutRefs = 0;
  for (const auto &record : merged) {
    if (record.refs.empty()) {
      ++withoutRefs;
      EXPECT_EQ(record.keys, std::vector<std::string>{"a"});
    } else {
      EXPECT_EQ(record.keys.size(), 2u);
    }
  }
  EXPECT_EQ(withoutRefs, 1u);
  EXPECT_TRUE(mergeRemoveRefHints({}).empty());
}

TEST(BlobKvRemoveRefHints, LongKeysUpTo1024StayInlineAndValid) {
  std::vector<PendingRecord> hints;
  for (uint64_t i = 0; i < 20; ++i) {
    std::string key = fmt::format("bucket/prefix/{:04d}/", i);
    key.resize(kMaxConfigurableKeyLen, 'a');
    hints.push_back(hint(key, {{'x', i * 100}}, i + 1, 7));
  }
  const auto merged = mergeRemoveRefHints(hints);
  EXPECT_GT(merged.size(), 1u);
  EXPECT_LT(merged.size(), hints.size());
  for (const auto &record : merged) {
    ASSERT_TRUE(validatePendingRecord(record).hasValue());
    EXPECT_LE(serde::serialize(record).size(), kInlineValueMaxSize);
  }
  EXPECT_EQ(retired(merged), retired(hints));
}

}  // namespace
}  // namespace hf3fs::testing
