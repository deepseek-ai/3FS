#include <gtest/gtest.h>
#include <initializer_list>
#include <limits>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "common/monitor/Recorder.h"
#include "meta/components/ListRangeCache.h"
#include "tests/meta/ListTestHelpers.h"
#include "tests/meta/MonitorSamples.h"

namespace hf3fs::meta::server {
namespace {

constexpr size_t kCapacity = 1 << 20;
constexpr InodeId kParent(100);

ListRangeCache::Range makeRange(String prev,
                                std::initializer_list<std::string_view> names,
                                uint64_t cacheStamp = 1,
                                bool eof = false,
                                std::string_view value = "opaque") {
  ListRangeCache::Range range{std::move(prev), eof, cacheStamp, cacheStamp + 1000, {}, {}};
  for (auto name : names) range.add(name, value);
  return range;
}

std::vector<String> namesOf(const ListRangeCache::Range &range) {
  std::vector<String> names;
  for (size_t index = 0; index < range.size(); ++index) names.emplace_back(range.name(index));
  return names;
}

TEST(TestListRangeCache, MetricsFollowBlocksThroughSplitsAndRemoval) {
  ListRangeCache::Metrics metrics("test");
  using Triple = std::tuple<int64_t, int64_t, int64_t>;
  const auto current = [] {
    const CollectedSamples samples;
    return Triple{samples.sum("test.list_bytes"), samples.sum("test.list_blocks"), samples.sum("test.list_entries")};
  };
  {
    ListRangeCache cache(kCapacity, 1, 2, &metrics);
    EXPECT_EQ(CollectedSamples().sum("test.list_capacity_bytes"), int64_t(kCapacity));
    {
      // Caches sharing the metrics add up their budgets.
      ListRangeCache other(kCapacity, 1, 2, &metrics);
      EXPECT_EQ(CollectedSamples().sum("test.list_capacity_bytes"), 2 * int64_t(kCapacity));
    }
    // Five names split into blocks of two.
    cache.put(kParent, makeRange("", {"a", "b", "c", "d", "e"}, 1, true));
    EXPECT_EQ(current(), (Triple{int64_t(cache.bytes()), 3, 5}));
    // A newer stamp retires every older block of the parent.
    cache.put(kParent, makeRange("", {"a"}, 2));
    EXPECT_EQ(current(), (Triple{int64_t(cache.bytes()), 1, 1}));
    cache.erase(kParent, cache.lookup(kParent, ""));
    EXPECT_EQ(current(), (Triple{0, 0, 0}));
    // An empty EOF block is a block without entries.
    cache.put(InodeId(200), makeRange("", {}, 1, true));
    EXPECT_EQ(current(), (Triple{int64_t(cache.bytes()), 1, 0}));
  }
  // A destroyed cache takes back what it held.
  EXPECT_EQ(current(), (Triple{0, 0, 0}));
  EXPECT_EQ(CollectedSamples().sum("test.list_capacity_bytes"), 0);
}

TEST(TestListRangeCache, ExistingAndAbsentInteriorCursorsShareTheRawBlock) {
  ListRangeCache cache(kCapacity, 1, 8);
  const String binary("\0\1\xff", 3);
  cache.put(kParent, makeRange("b", {"d", "h", "m"}, 7, false, binary));

  auto block = cache.lookup(kParent, "b");
  ASSERT_TRUE(block);
  EXPECT_EQ(block->prev, "b");
  EXPECT_EQ(block->cacheStamp, 7);
  EXPECT_EQ(block->readVersion, 1007);
  EXPECT_FALSE(block->eof);
  EXPECT_EQ(namesOf(*block), (std::vector<String>{"d", "h", "m"}));
  for (size_t index = 0; index < block->size(); ++index) EXPECT_EQ(block->value(index), binary);

  // Both real names and names between entries locate the same complete block.
  for (auto cursor : {"b", "c", "d", "e", "h", "l"}) EXPECT_EQ(cache.lookup(kParent, cursor), block) << cursor;
  for (auto cursor : {"", "a", "m", "z"}) EXPECT_FALSE(cache.lookup(kParent, cursor)) << cursor;

  // Hits keep the immutable payload in place rather than copying it.
  const auto *bytes = block->bytes.data();
  for (int repeat = 0; repeat < 20; ++repeat) {
    auto hit = cache.lookup(kParent, repeat % 2 ? "d" : "e");
    ASSERT_TRUE(hit);
    EXPECT_EQ(hit->bytes.data(), bytes);
  }
}

TEST(TestListRangeCache, EofCoversTrailingCursorsAndEmptyDirectories) {
  ListRangeCache cache(kCapacity, 1, 8);
  cache.put(kParent, makeRange("a", {"c", "f"}, 7, true));
  auto tail = cache.lookup(kParent, "a");
  ASSERT_TRUE(tail);
  EXPECT_TRUE(tail->eof);
  for (auto cursor : {"a", "c", "f", "g", "zz"}) EXPECT_EQ(cache.lookup(kParent, cursor), tail) << cursor;
  EXPECT_FALSE(cache.lookup(kParent, ""));

  const InodeId emptyParent(101);
  cache.put(emptyParent, makeRange("", {}, 8, true));
  auto empty = cache.lookup(emptyParent, "");
  ASSERT_TRUE(empty);
  EXPECT_TRUE(empty->eof);
  EXPECT_EQ(empty->size(), 0);
  EXPECT_EQ(cache.lookup(emptyParent, "not-a-file"), empty);

  const InodeId emptyTailParent(102);
  cache.put(emptyTailParent, makeRange("m", {}, 9, true));
  auto emptyTail = cache.lookup(emptyTailParent, "m");
  ASSERT_TRUE(emptyTail);
  EXPECT_EQ(emptyTail->size(), 0);
  EXPECT_EQ(cache.lookup(emptyTailParent, "z"), emptyTail);
  EXPECT_FALSE(cache.lookup(emptyTailParent, "l"));

  // An empty result without EOF certifies no interval and must change nothing.
  const auto bytes = cache.bytes();
  cache.put(kParent, makeRange("a", {}, 99));
  cache.put(InodeId(103), makeRange("", {}, 99));
  EXPECT_EQ(cache.bytes(), bytes);
  EXPECT_EQ(cache.lookup(kParent, "a"), tail);
  EXPECT_FALSE(cache.lookup(InodeId(103), ""));
}

TEST(TestListRangeCache, NaturalBlocksJoinAtTheLastReturnedName) {
  ListRangeCache cache(kCapacity, 1, 2);
  cache.put(kParent, makeRange("a", {"b", "d", "f", "h", "j"}, 11, true));

  auto first = cache.lookup(kParent, "a");
  auto second = cache.lookup(kParent, "d");
  auto last = cache.lookup(kParent, "h");
  ASSERT_TRUE(first);
  ASSERT_TRUE(second);
  ASSERT_TRUE(last);
  EXPECT_NE(first, second);
  EXPECT_NE(second, last);
  EXPECT_EQ(first->prev, "a");
  EXPECT_EQ(second->prev, "d");
  EXPECT_EQ(last->prev, "h");
  EXPECT_EQ(namesOf(*first), (std::vector<String>{"b", "d"}));
  EXPECT_EQ(namesOf(*second), (std::vector<String>{"f", "h"}));
  EXPECT_EQ(namesOf(*last), (std::vector<String>{"j"}));
  EXPECT_FALSE(first->eof);
  EXPECT_FALSE(second->eof);
  EXPECT_TRUE(last->eof);
  for (const auto &block : {first, second, last}) {
    EXPECT_EQ(block->cacheStamp, 11);
    EXPECT_EQ(block->readVersion, 1011);
  }
  EXPECT_EQ(cache.lookup(kParent, "c"), first);
  EXPECT_EQ(cache.lookup(kParent, "g"), second);
  EXPECT_EQ(cache.lookup(kParent, "j"), last);
  EXPECT_EQ(cache.lookup(kParent, "zz"), last);

  // A finite result has the same internal joins but does not claim EOF.
  const InodeId finiteParent(101);
  cache.put(finiteParent, makeRange("a", {"b", "d", "f", "h", "j"}, 11));
  EXPECT_TRUE(cache.lookup(finiteParent, "d"));
  EXPECT_TRUE(cache.lookup(finiteParent, "h"));
  EXPECT_FALSE(cache.lookup(finiteParent, "j"));
}

TEST(TestListRangeCache, ParentsRemainIsolatedInsideOneOrderedShard) {
  ListRangeCache cache(kCapacity, 1, 8);
  const InodeId other(102);
  cache.put(kParent, makeRange("a", {"b", "d"}, 3, false, "first"));
  cache.put(other, makeRange("a", {"b", "d"}, 5, true, "second"));

  auto first = cache.lookup(kParent, "a");
  auto second = cache.lookup(other, "a");
  ASSERT_TRUE(first);
  ASSERT_TRUE(second);
  EXPECT_EQ(first->value(0), "first");
  EXPECT_EQ(second->value(0), "second");
  EXPECT_FALSE(cache.lookup(kParent, "z"));
  EXPECT_EQ(cache.lookup(other, "z"), second);
  EXPECT_FALSE(cache.lookup(InodeId(99), "z"));
  EXPECT_FALSE(cache.lookup(InodeId(101), "z"));
  EXPECT_FALSE(cache.lookup(InodeId(103), ""));

  cache.erase(kParent, second);
  EXPECT_EQ(cache.lookup(kParent, "a"), first);
  EXPECT_EQ(cache.lookup(other, "a"), second);
}

TEST(TestListRangeCache, SameStampOverlapDropsWholeOldBlocksAndTheirTails) {
  ListRangeCache cache(kCapacity, 1, 8);
  cache.put(kParent, makeRange("a", {"b", "d"}, 10));
  cache.put(kParent, makeRange("d", {"f", "h"}, 10));
  cache.put(kParent, makeRange("h", {"j", "l"}, 10));
  cache.put(kParent, makeRange("l", {"n", "p"}, 10));
  auto untouched = cache.lookup(kParent, "l");
  ASSERT_TRUE(untouched);

  // Replaces three blocks, without preserving the old (a,c] and (j,l] tails.
  cache.put(kParent, makeRange("c", {"d", "f", "h", "j"}, 10));
  auto replacement = cache.lookup(kParent, "c");
  ASSERT_TRUE(replacement);
  EXPECT_EQ(replacement->cacheStamp, 10);
  EXPECT_EQ(namesOf(*replacement), (std::vector<String>{"d", "f", "h", "j"}));
  EXPECT_FALSE(cache.lookup(kParent, "a"));
  EXPECT_FALSE(cache.lookup(kParent, "b"));
  EXPECT_EQ(cache.lookup(kParent, "d"), replacement);
  EXPECT_EQ(cache.lookup(kParent, "h"), replacement);
  EXPECT_EQ(cache.lookup(kParent, "i"), replacement);
  EXPECT_FALSE(cache.lookup(kParent, "j"));
  EXPECT_EQ(cache.lookup(kParent, "l"), untouched);
}

TEST(TestListRangeCache, NewerStampReplacesTheEntireParentIncludingDisjointBlocks) {
  ListRangeCache cache(kCapacity, 1, 2);
  cache.put(kParent, makeRange("a", {"b", "d", "f", "h", "j", "l"}, 10));
  auto pinned = cache.lookup(kParent, "h");
  ASSERT_TRUE(pinned);
  const InodeId other(101);
  cache.put(other, makeRange("a", {"c", "f"}, 3, true));
  auto isolated = cache.lookup(other, "a");
  ASSERT_TRUE(isolated);

  // A new generation invalidates the whole old prefix even though this fill
  // is entirely beyond the old intervals.
  cache.put(kParent, makeRange("x", {"y", "z"}, 20));
  EXPECT_FALSE(cache.lookup(kParent, "a"));
  EXPECT_FALSE(cache.lookup(kParent, "d"));
  EXPECT_FALSE(cache.lookup(kParent, "h"));
  EXPECT_FALSE(cache.lookup(kParent, "z"));
  auto newer = cache.lookup(kParent, "x");
  ASSERT_TRUE(newer);
  EXPECT_EQ(newer->cacheStamp, 20);
  EXPECT_EQ(cache.lookup(other, "a"), isolated);
  EXPECT_EQ(pinned->cacheStamp, 10);
  EXPECT_FALSE(pinned->eof);

  const auto bytes = cache.bytes();
  // Delayed fills cannot reintroduce an older prefix, including after put()
  // splits it into several blocks with no overlap with the retained range.
  cache.put(kParent, makeRange("a", {"b", "d", "f", "h", "j", "l"}, 10));
  EXPECT_FALSE(cache.lookup(kParent, "a"));
  EXPECT_FALSE(cache.lookup(kParent, "d"));
  EXPECT_FALSE(cache.lookup(kParent, "h"));
  EXPECT_EQ(cache.lookup(kParent, "x"), newer);
  EXPECT_EQ(cache.bytes(), bytes);

  // An older EOF covering the whole directory is rejected as well.
  cache.put(kParent, makeRange("", {"b", "d"}, 19, true));
  EXPECT_FALSE(cache.lookup(kParent, ""));
  EXPECT_EQ(cache.lookup(kParent, "x"), newer);
  EXPECT_FALSE(cache.lookup(kParent, "z"));
  EXPECT_EQ(cache.bytes(), bytes);
}

TEST(TestListRangeCache, ObservationDiscardsOlderBlocksWithoutKeepingAnUnboundedWatermark) {
  ListRangeCache cache(kCapacity, 1, 2);
  cache.put(kParent, makeRange("a", {"b", "d", "f", "h"}, 10, true));
  auto first = cache.lookup(kParent, "a");
  auto tail = cache.lookup(kParent, "d");
  ASSERT_TRUE(first);
  ASSERT_TRUE(tail);
  const InodeId other(101);
  cache.put(other, makeRange("a", {"b"}, 1));
  auto isolated = cache.lookup(other, "a");
  ASSERT_TRUE(isolated);
  const auto bytes = cache.bytes();

  cache.discardOlder(kParent, 9);
  cache.discardOlder(kParent, 10);
  cache.discardOlder(InodeId(99), 100);
  EXPECT_EQ(cache.lookup(kParent, "a"), first);
  EXPECT_EQ(cache.lookup(kParent, "d"), tail);
  EXPECT_EQ(cache.bytes(), bytes);

  cache.discardOlder(kParent, 11);
  EXPECT_FALSE(cache.lookup(kParent, "a"));
  EXPECT_FALSE(cache.lookup(kParent, "d"));
  EXPECT_EQ(cache.lookup(other, "a"), isolated);
  EXPECT_LT(cache.bytes(), bytes);
  EXPECT_EQ(namesOf(*tail), (std::vector<String>{"f", "h"}));

  // No blocks means no retained generation. Admission and validation at the
  // caller still reject stale data if an older delayed fill arrives now.
  cache.put(kParent, makeRange("a", {"b"}, 10));
  auto reinserted = cache.lookup(kParent, "a");
  ASSERT_TRUE(reinserted);
  EXPECT_EQ(reinserted->cacheStamp, 10);
}

TEST(TestListRangeCache, ContainingBlockAtTheSameStampIsReused) {
  ListRangeCache cache(kCapacity, 1, 8);
  cache.put(kParent, makeRange("a", {"b", "d", "f", "h"}, 15));
  auto full = cache.lookup(kParent, "a");
  ASSERT_TRUE(full);
  const auto bytes = cache.bytes();

  cache.put(kParent, makeRange("c", {"d", "f"}, 15));
  EXPECT_EQ(cache.lookup(kParent, "a"), full);
  EXPECT_EQ(cache.lookup(kParent, "c"), full);
  EXPECT_EQ(cache.lookup(kParent, "g"), full);
  EXPECT_EQ(cache.bytes(), bytes);

  const InodeId eofParent(101);
  cache.put(eofParent, makeRange("a", {"b", "d"}, 15, true));
  auto eof = cache.lookup(eofParent, "a");
  ASSERT_TRUE(eof);
  const auto withEof = cache.bytes();
  cache.put(eofParent, makeRange("d", {}, 15, true));
  EXPECT_EQ(cache.lookup(eofParent, "d"), eof);
  EXPECT_EQ(cache.lookup(eofParent, "z"), eof);
  EXPECT_EQ(cache.bytes(), withEof);
}

TEST(TestListRangeCache, RefreshFloorReusesOnlyUsableContainingBlocks) {
  ListRangeCache cache(kCapacity, 1, 8);
  cache.put(kParent, makeRange("a", {"b", "d", "f", "h"}, 15));
  const auto full = cache.lookup(kParent, "a");
  ASSERT_TRUE(full);
  ASSERT_EQ(full->readVersion, 1015);
  const auto bytes = cache.bytes();

  auto incoming = makeRange("c", {"d", "f"}, 15);
  incoming.readVersion = 1030;
  // A still-valid containing block retains its wider coverage even though
  // this fill has a newer snapshot; equality with the floor is sufficient.
  cache.put(kParent, incoming, 1015);
  EXPECT_EQ(cache.lookup(kParent, "a"), full);
  EXPECT_EQ(cache.lookup(kParent, "c"), full);
  EXPECT_EQ(cache.lookup(kParent, "g"), full);
  EXPECT_EQ(cache.bytes(), bytes);

  // Only a raised floor revokes that coverage under the unchanged stamp.
  cache.put(kParent, std::move(incoming), 1016);
  const auto replacement = cache.lookup(kParent, "c");
  ASSERT_TRUE(replacement);
  EXPECT_NE(replacement, full);
  EXPECT_EQ(replacement->cacheStamp, 15);
  EXPECT_EQ(replacement->readVersion, 1030);
  EXPECT_EQ(namesOf(*replacement), (std::vector<String>{"d", "f"}));
  EXPECT_FALSE(cache.lookup(kParent, "a"));
  EXPECT_FALSE(cache.lookup(kParent, "g"));
}

TEST(TestListRangeCache, RefreshFloorRejectsOldFillsBeforeChangingCoverage) {
  ListRangeCache cache(kCapacity, 1, 2);
  auto initial = makeRange("a", {"b", "d"}, 10);
  initial.readVersion = 1100;
  cache.put(kParent, std::move(initial));
  const auto retained = cache.lookup(kParent, "a");
  ASSERT_TRUE(retained);
  const auto bytes = cache.bytes();

  // This candidate would split and retire the old stamp. Its older snapshot
  // must be rejected before either operation can alter the retained coverage.
  auto old = makeRange("a", {"b", "d", "f", "h", "j"}, 20, true);
  old.readVersion = 1099;
  cache.put(kParent, old, 1100);
  EXPECT_EQ(cache.lookup(kParent, "a"), retained);
  EXPECT_FALSE(cache.lookup(kParent, "d"));
  EXPECT_EQ(cache.bytes(), bytes);

  // The disabled/pending sentinel also rejects a fill without freeing memory.
  old.readVersion = 1200;
  cache.put(kParent, std::move(old), std::numeric_limits<uint64_t>::max());
  EXPECT_EQ(cache.lookup(kParent, "a"), retained);
  EXPECT_EQ(cache.bytes(), bytes);
}

TEST(TestListRangeCache, EraseMatchesTheHandleAndPinnedBlocksSurviveReplacement) {
  ListRangeCache cache(kCapacity, 1, 8);
  cache.put(kParent, makeRange("a", {"b", "d"}, 1, false, "old"));
  auto old = cache.lookup(kParent, "a");
  ASSERT_TRUE(old);
  cache.put(kParent, makeRange("a", {"b", "d"}, 2, false, "new"));
  auto replacement = cache.lookup(kParent, "a");
  ASSERT_TRUE(replacement);
  EXPECT_NE(old, replacement);

  cache.erase(kParent, old);
  cache.erase(kParent, {});
  EXPECT_EQ(cache.lookup(kParent, "a"), replacement);
  EXPECT_EQ(old->cacheStamp, 1);
  EXPECT_EQ(old->value(0), "old");
  EXPECT_EQ(replacement->value(0), "new");

  cache.erase(kParent, replacement);
  cache.erase(kParent, replacement);
  EXPECT_FALSE(cache.lookup(kParent, "a"));
  EXPECT_EQ(cache.bytes(), 0);
  EXPECT_EQ(old->value(1), "old");
  EXPECT_EQ(replacement->value(1), "new");
}

TEST(TestListRangeCache, LruEvictionLeavesAHoleAndPreservesRecentlyUsedBlocks) {
  const String payload(128, 'v');
  const auto firstRange = makeRange("a", {"b"}, 1, false, payload);
  ListRangeCache calibration(kCapacity, 1, 1);
  calibration.put(kParent, firstRange);
  const size_t blockBytes = calibration.bytes();
  ASSERT_GT(blockBytes, 0);
  // Identically sized names and values give three equal eviction units. The
  // budget follows public accounting rather than a guessed container overhead.
  const size_t budget = 3 * blockBytes;
  ListRangeCache cache(budget, 1, 1);
  cache.put(kParent, firstRange);
  auto pinned = cache.lookup(kParent, "a");
  ASSERT_TRUE(pinned);
  cache.put(kParent, makeRange("b", {"c"}, 1, false, payload));
  cache.put(kParent, makeRange("c", {"d"}, 1, false, payload));
  EXPECT_EQ(cache.bytes(), budget);

  // Reading (b,c] makes it newer than (c,d]. The untouched first block remains
  // the LRU victim even while its immutable payload is pinned by a caller.
  auto hot = cache.lookup(kParent, "b");
  ASSERT_TRUE(hot);
  cache.put(kParent, makeRange("d", {"e"}, 1, false, payload));
  EXPECT_FALSE(cache.lookup(kParent, "a"));
  EXPECT_EQ(pinned->value(0), payload);
  EXPECT_LE(cache.bytes(), budget);

  // The second eviction removes (c,d], leaving a hole between live blocks.
  // No extra lookup of (b,c] is needed to protect it from this eviction.
  cache.put(kParent, makeRange("e", {"f"}, 1, false, payload));
  EXPECT_EQ(cache.lookup(kParent, "b"), hot);
  EXPECT_FALSE(cache.lookup(kParent, "c"));
  EXPECT_TRUE(cache.lookup(kParent, "d"));
  EXPECT_TRUE(cache.lookup(kParent, "e"));
  EXPECT_LE(cache.bytes(), budget);
}

TEST(TestListRangeCache, ContainedSameStampFillAlsoPromotesTheExistingBlock) {
  const auto full = makeRange("a", {"b", "d"}, 7);
  ListRangeCache calibration(kCapacity, 1, 8);
  calibration.put(kParent, full);
  const auto blockBytes = calibration.bytes();
  ASSERT_GT(blockBytes, 0);

  ListRangeCache cache(2 * blockBytes, 1, 8);
  cache.put(kParent, full);
  auto retained = cache.lookup(kParent, "a");
  ASSERT_TRUE(retained);
  cache.put(InodeId(101), full);
  cache.put(kParent, makeRange("b", {"d"}, 7));
  // Do not lookup kParent before inserting the third block: it is the
  // redundant fill itself that must have refreshed the existing block.
  cache.put(InodeId(102), full);
  EXPECT_EQ(cache.lookup(kParent, "a"), retained);
  EXPECT_FALSE(cache.lookup(InodeId(101), "a"));
  EXPECT_TRUE(cache.lookup(InodeId(102), "a"));
  EXPECT_LE(cache.bytes(), 2 * blockBytes);
}

TEST(TestListRangeCache, OversizedFillDiscardsOnlyOlderGenerations) {
  const auto small = makeRange("a", {"b"}, 10, false, String(128, 'v'));
  ListRangeCache calibration(kCapacity, 1, 8);
  calibration.put(kParent, small);
  const size_t budget = calibration.bytes();
  ASSERT_GT(budget, 0);

  ListRangeCache cache(budget, 1, 8);
  cache.put(kParent, small);
  auto retained = cache.lookup(kParent, "a");
  ASSERT_TRUE(retained);
  EXPECT_EQ(cache.bytes(), budget);
  cache.put(kParent, makeRange("a", {"b"}, 9, false, String(budget + 1, 'x')));
  cache.put(kParent, makeRange("a", {"b"}, 10, false, String(budget + 1, 'x')));
  EXPECT_EQ(cache.lookup(kParent, "a"), retained);
  EXPECT_EQ(cache.bytes(), budget);

  // A fresh observation still invalidates stale data even if its replacement
  // cannot fit. It must not evict an unrelated parent's retained data.
  cache.put(InodeId(101), makeRange("a", {"b"}, 20, false, String(budget + 1, 'x')));
  EXPECT_EQ(cache.lookup(kParent, "a"), retained);
  cache.put(kParent, makeRange("x", {"z"}, 11, false, String(budget + 1, 'x')));
  EXPECT_FALSE(cache.lookup(kParent, "a"));
  EXPECT_FALSE(cache.lookup(kParent, "x"));
  EXPECT_EQ(cache.bytes(), 0);
  EXPECT_EQ(retained->cacheStamp, 10);

  ListRangeCache disabled(0, 4, 8);
  disabled.put(kParent, small);
  disabled.put(kParent, makeRange("", {}, 1, true));
  disabled.discardOlder(kParent, 2);
  EXPECT_FALSE(disabled.lookup(kParent, "a"));
  EXPECT_EQ(disabled.bytes(), 0);
}

TEST(TestListRangeCache, AccountingIncludesReservedRawStorage) {
  ListRangeCache cache(kCapacity, 1, 8);
  cache.put(kParent, makeRange("a", {"b"}));
  const auto compactBytes = cache.bytes();
  auto reserved = makeRange("a", {"b"}, 2);
  const size_t originalCapacity = reserved.bytes.capacity();
  reserved.bytes.reserve(originalCapacity + 4096);
  cache.put(kParent, std::move(reserved));
  EXPECT_GT(cache.bytes(), compactBytes);
  EXPECT_LE(cache.bytes(), kCapacity);
  auto block = cache.lookup(kParent, "a");
  ASSERT_TRUE(block);
  EXPECT_EQ(block->value(0), "opaque");
  EXPECT_GT(block->bytes.capacity(), originalCapacity);
}

}  // namespace
}  // namespace hf3fs::meta::server
