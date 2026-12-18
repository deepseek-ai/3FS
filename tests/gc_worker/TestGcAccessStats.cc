#include <algorithm>
#include <folly/json.h>
#include <gtest/gtest.h>

#include "gc_worker/service/GcAccessStats.h"

namespace hf3fs::gc_worker::server {
namespace {

using TableStatsMap = robin_hood::unordered_map<std::string, gc_worker::GcTableStats>;

storage::AccessTimestamp makeTimestamp(uint32_t primary, uint32_t secondary = 0) {
  return storage::AccessTimestamp((uint64_t{primary} << 32) | secondary);
}

BlobEntry makeBlob(const std::string &table, uint32_t accessTime, uint32_t accessCount, uint32_t createTime) {
  BlobEntry entry;
  entry.table = table;
  entry.physicalTable = table;
  entry.blobKey = kvcache::KvBlobKey("blob", "root", 0);
  entry.accessTimestamp = makeTimestamp(accessTime);
  entry.accessCount = accessCount;
  entry.createTime = UtcTime::fromSeconds(createTime);
  return entry;
}

void expectConstantDistribution(const gc_worker::Distribution &distribution, float expected) {
  EXPECT_FLOAT_EQ(distribution.min, expected);
  EXPECT_FLOAT_EQ(distribution.p25, expected);
  EXPECT_FLOAT_EQ(distribution.p50, expected);
  EXPECT_FLOAT_EQ(distribution.p75, expected);
  EXPECT_FLOAT_EQ(distribution.p90, expected);
  EXPECT_FLOAT_EQ(distribution.p99, expected);
  EXPECT_FLOAT_EQ(distribution.max, expected);
}

TEST(GcAccessStats, UsesMergedReplicaReadsAndPreservesListingMetadata) {
  auto reused = makeBlob("table", 100, 0, 50);
  reused.hotspotIndex = 0;
  reused.mergeAccessStats(makeTimestamp(150, 190), 3);
  reused.mergeAccessStats(makeTimestamp(140, 180), 2);
  EXPECT_EQ(reused.accessTimestamp.primaryTs(), 150u);
  EXPECT_EQ(reused.accessTimestamp.secondaryTs(), 190u);
  EXPECT_EQ(reused.accessCount, 3u);

  // A blob never read on any replica contributes to the access window, but
  // not to the reuse-age distribution or this selected hotspot.
  auto neverRead = makeBlob("table", 180, 0, 10);
  TableStatsMap stats;
  auto &table = stats["table"];
  table.table = "table";
  table.blobCount = 2;
  table.totalSize = 384;
  table.blobCountBySize[128] = 1;
  table.blobCountBySize[256] = 1;
  table.hotspots.resize(1);
  table.hotspots[0].root = "root";
  table.hotspots[0].user = "user";
  table.hotspots[0].blobCount = 1;
  table.hotspots[0].totalSize = 128;

  computeAccessStats({reused, neverRead}, UtcTime::fromSeconds(200), 20_s, stats);

  EXPECT_EQ(table.oldestAccessTime, UtcTime::fromSeconds(180));
  EXPECT_EQ(table.newestAccessTime, UtcTime::fromSeconds(190));
  expectConstantDistribution(table.reuseAgeDistribution, 140);
  expectConstantDistribution(table.hotspots[0].ageDistribution, 10);
  expectConstantDistribution(table.hotspots[0].accessCountDistribution, 3);
  // Never-read blobs stay in the table's access-count samples as count 0.
  EXPECT_FLOAT_EQ(table.accessCountDistribution.min, 0);
  EXPECT_FLOAT_EQ(table.accessCountDistribution.max, 3);
  EXPECT_FLOAT_EQ(table.zeroAccessCountRatio, 0.5);
  EXPECT_EQ(table.accessCountSamples, 2u);
  // The selected hotspot only contains the accessed blob.
  EXPECT_FLOAT_EQ(table.hotspots[0].zeroAccessCountRatio, 0);
  EXPECT_EQ(table.table, "table");
  EXPECT_EQ(table.blobCount, 2u);
  EXPECT_EQ(table.totalSize, 384u);
  EXPECT_EQ(table.blobCountBySize.size(), 2u);
  EXPECT_EQ(table.blobCountBySize.at(128), 1u);
  EXPECT_EQ(table.blobCountBySize.at(256), 1u);
  EXPECT_EQ(table.hotspots[0].root, "root");
  EXPECT_EQ(table.hotspots[0].user, "user");
  EXPECT_EQ(table.hotspots[0].blobCount, 1u);
  EXPECT_EQ(table.hotspots[0].totalSize, 128u);
}

TEST(GcAccessStats, UsesSecondaryValidityAfterIndependentReplicaMerges) {
  auto recent = makeBlob("recent", 200, 1, 50);
  recent.hotspotIndex = 0;
  recent.mergeAccessStats(makeTimestamp(100, 800), 4);
  auto expired = makeBlob("expired", 200, 1, 50);
  expired.hotspotIndex = 0;
  expired.mergeAccessStats(makeTimestamp(100, 799), 4);
  TableStatsMap stats;
  stats["recent"].hotspots.resize(1);
  stats["recent"].hotspots[0].blobCount = 1;
  stats["expired"].hotspots.resize(1);
  stats["expired"].hotspots[0].blobCount = 1;

  computeAccessStats({recent, expired}, UtcTime::fromSeconds(1000), 200_s, stats);

  const auto &recentStats = stats.at("recent");
  EXPECT_EQ(recentStats.oldestAccessTime, UtcTime::fromSeconds(800));
  EXPECT_EQ(recentStats.newestAccessTime, UtcTime::fromSeconds(800));
  expectConstantDistribution(recentStats.reuseAgeDistribution, 750);
  expectConstantDistribution(recentStats.hotspots[0].ageDistribution, 200);
  const auto &expiredStats = stats.at("expired");
  EXPECT_EQ(expiredStats.oldestAccessTime, UtcTime::fromSeconds(200));
  EXPECT_EQ(expiredStats.newestAccessTime, UtcTime::fromSeconds(200));
  expectConstantDistribution(expiredStats.reuseAgeDistribution, 150);
  expectConstantDistribution(expiredStats.hotspots[0].ageDistribution, 800);
}

TEST(GcAccessStats, StateReuseUsesMergedPrimaryAndIsExposedInTableStats) {
  auto state = makeBlob("table", 100, 0, 50);
  state.blobType = BlobType::STATE;
  state.mergeAccessStats(makeTimestamp(150, 950), 3);
  state.mergeAccessStats(makeTimestamp(140, 900), 2);
  TableStatsMap stats;
  stats["table"].table = "table";

  computeAccessStats({state}, UtcTime::fromSeconds(1000), 200_s, stats);

  const auto &table = stats.at("table");
  expectConstantDistribution(table.stateReuseAgeDistribution, 100);
  expectConstantDistribution(table.reuseAgeDistribution, 900);
  EXPECT_EQ(table.newestAccessTime, UtcTime::fromSeconds(950));

  gc_worker::GcChainSummary summary;
  summary.tableStats.push_back(table);
  auto json = folly::parseJson(serde::toJsonString(summary));
  EXPECT_EQ(json["tableStats"][0]["table"].asString(), "table");
  EXPECT_DOUBLE_EQ(json["tableStats"][0]["stateReuseAgeDistribution"]["p50"].asDouble(), 100);
}

TEST(GcAccessStats, StateReuseAggregatesEffectiveTableWithoutHotspotsAndExcludesOtherTypesAndUnreadBlobs) {
  auto first = makeBlob("virtual", 300, 1, 100);
  first.blobType = BlobType::STATE;
  first.physicalTable = "physicalA";
  auto second = makeBlob("virtual", 700, 1, 100);
  second.blobType = BlobType::STATE;
  second.physicalTable = "physicalB";
  auto block = makeBlob("virtual", 900, 1, 100);
  block.blobType = BlobType::BLOCK;
  auto unknown = makeBlob("virtual", 950, 1, 100);
  unknown.blobType = BlobType::UNKNOWN;
  auto unread = makeBlob("virtual", 999, 0, 1);
  unread.blobType = BlobType::STATE;
  TableStatsMap stats;
  stats["virtual"].table = "virtual";

  computeAccessStats({first, second, block, unknown, unread}, UtcTime::fromSeconds(1000), 200_s, stats);

  ASSERT_EQ(stats.size(), 1u);
  const auto &table = stats.at("virtual");
  EXPECT_TRUE(table.hotspots.empty());
  EXPECT_FLOAT_EQ(table.stateReuseAgeDistribution.min, 200);
  EXPECT_FLOAT_EQ(table.stateReuseAgeDistribution.max, 600);
  EXPECT_FLOAT_EQ(table.reuseAgeDistribution.min, 200);
  EXPECT_FLOAT_EQ(table.reuseAgeDistribution.max, 850);
}

TEST(GcAccessStats, StateReuseClampsMissingCreationTimeAndCreationAtOrAfterPrimary) {
  BlobEntries blobs{
      makeBlob("missing", 400, 1, 0),
      makeBlob("future", 500, 1, 600),
      makeBlob("equal", 600, 1, 600),
      makeBlob("zero", 0, 1, 100),
  };
  TableStatsMap stats;
  for (auto &blob : blobs) {
    blob.blobType = BlobType::STATE;
    blob.mergeAccessStats(makeTimestamp(0, 950), 1);
    stats[blob.table].table = blob.table;
  }

  computeAccessStats(blobs, UtcTime::fromSeconds(1000), 200_s, stats);

  for (const auto &[name, table] : stats) {
    SCOPED_TRACE(name);
    expectConstantDistribution(table.stateReuseAgeDistribution, 0);
  }
  expectConstantDistribution(stats.at("future").reuseAgeDistribution, 350);
  expectConstantDistribution(stats.at("zero").reuseAgeDistribution, 850);
}

TEST(GcAccessStats, StateReuseClearsPreviousDistributionWhenNoAccessedStateRemains) {
  auto reused = makeBlob("table", 500, 1, 100);
  reused.blobType = BlobType::STATE;
  TableStatsMap stats;
  stats["table"].table = "table";
  computeAccessStats({reused}, UtcTime::fromSeconds(1000), 200_s, stats);
  expectConstantDistribution(stats.at("table").stateReuseAgeDistribution, 400);

  reused.blobType = BlobType::BLOCK;
  auto unread = makeBlob("table", 900, 0, 100);
  unread.blobType = BlobType::STATE;
  computeAccessStats({reused, unread}, UtcTime::fromSeconds(1100), 200_s, stats);

  expectConstantDistribution(stats.at("table").stateReuseAgeDistribution, 0);
  expectConstantDistribution(stats.at("table").reuseAgeDistribution, 400);
}

TEST(GcAccessStats, ReuseWithoutHotspotsExcludesUnreadBlobsAndClampsInvalidCreationTimes) {
  BlobEntries blobs{
      makeBlob("table", 300, 1, 100),
      makeBlob("table", 400, 1, 0),
      makeBlob("table", 500, 1, 1200),
      makeBlob("table", 600, 1, 600),
      makeBlob("table", 900, 0, 100),
      makeBlob("unread", 800, 0, 100),
  };
  TableStatsMap stats;
  stats["table"].table = "table";
  stats["unread"].table = "unread";

  computeAccessStats(blobs, UtcTime::fromSeconds(1000), 200_s, stats);

  const auto &table = stats.at("table");
  EXPECT_TRUE(table.hotspots.empty());
  EXPECT_EQ(table.oldestAccessTime, UtcTime::fromSeconds(300));
  EXPECT_EQ(table.newestAccessTime, UtcTime::fromSeconds(900));
  EXPECT_FLOAT_EQ(table.reuseAgeDistribution.min, 0);
  EXPECT_FLOAT_EQ(table.reuseAgeDistribution.max, 200);
  expectConstantDistribution(stats.at("unread").reuseAgeDistribution, 0);
}

TEST(GcAccessStats, KeepsHotspotsSeparateForPhysicalTablesSharingVirtualTableAndRoot) {
  auto first = makeBlob("virtual", 100, 1, 50);
  first.physicalTable = "physicalA";
  first.hotspotIndex = 0;
  auto second = makeBlob("virtual", 700, 7, 100);
  second.physicalTable = "physicalB";
  second.hotspotIndex = 1;
  TableStatsMap stats;
  auto &table = stats["virtual"];
  table.table = "virtual";
  table.hotspots.resize(2);
  table.hotspots[0].root = first.blobKey.root;
  table.hotspots[0].blobCount = 1;
  table.hotspots[1].root = second.blobKey.root;
  table.hotspots[1].blobCount = 1;

  computeAccessStats({first, second}, UtcTime::fromSeconds(1000), 200_s, stats);

  EXPECT_EQ(table.oldestAccessTime, UtcTime::fromSeconds(100));
  EXPECT_EQ(table.newestAccessTime, UtcTime::fromSeconds(700));
  EXPECT_FLOAT_EQ(table.reuseAgeDistribution.min, 50);
  EXPECT_FLOAT_EQ(table.reuseAgeDistribution.max, 600);
  expectConstantDistribution(table.hotspots[0].ageDistribution, 900);
  expectConstantDistribution(table.hotspots[0].accessCountDistribution, 1);
  expectConstantDistribution(table.hotspots[1].ageDistribution, 300);
  expectConstantDistribution(table.hotspots[1].accessCountDistribution, 7);
}

TEST(GcAccessStats, FinalizesHotspotAfterAllMergedBlobSamples) {
  BlobEntries blobs;
  for (uint32_t i = 0; i < 3; ++i) {
    auto entry = makeBlob("table", 100 * (i + 1), i, 50);
    entry.blobKey = kvcache::KvBlobKey(std::to_string(i), "root", 0);
    entry.hotspotIndex = 0;
    entry.mergeAccessStats(makeTimestamp(900 - 100 * i), 4 + i);
    blobs.push_back(std::move(entry));
  }
  TableStatsMap stats;
  auto &table = stats["table"];
  table.table = "table";
  table.hotspots.resize(1);
  table.hotspots[0].root = "root";
  table.hotspots[0].blobCount = blobs.size();

  computeAccessStats(blobs, UtcTime::fromSeconds(1000), 200_s, stats);

  const auto &hotspot = table.hotspots[0];
  EXPECT_EQ(hotspot.blobCount, 3u);
  EXPECT_FLOAT_EQ(hotspot.ageDistribution.min, 100);
  EXPECT_FLOAT_EQ(hotspot.ageDistribution.p50, 200);
  EXPECT_FLOAT_EQ(hotspot.ageDistribution.max, 300);
  EXPECT_FLOAT_EQ(hotspot.accessCountDistribution.min, 4);
  EXPECT_FLOAT_EQ(hotspot.accessCountDistribution.p50, 5);
  EXPECT_FLOAT_EQ(hotspot.accessCountDistribution.max, 6);
  EXPECT_FLOAT_EQ(table.reuseAgeDistribution.min, 650);
  EXPECT_FLOAT_EQ(table.reuseAgeDistribution.p50, 750);
  EXPECT_FLOAT_EQ(table.reuseAgeDistribution.max, 850);
}

TEST(GcAccessStats, AccessCountDistributionCoversNeverReadBlobsWithExactZeroRatio) {
  BlobEntries blobs{
      makeBlob("table", 100, 0, 10),
      makeBlob("table", 200, 0, 20),
      makeBlob("table", 300, 3, 30),
      makeBlob("table", 400, 5, 40),
  };
  TableStatsMap stats;
  stats["table"].table = "table";

  computeAccessStats(blobs, UtcTime::fromSeconds(1000), 200_s, stats);

  const auto &table = stats.at("table");
  // All four scanned blobs are samples, so two zero counts keep the minimum at
  // zero; the exact never-read share is reported separately.
  EXPECT_FLOAT_EQ(table.accessCountDistribution.min, 0);
  EXPECT_FLOAT_EQ(table.accessCountDistribution.max, 5);
  EXPECT_FLOAT_EQ(table.zeroAccessCountRatio, 0.5);
  EXPECT_EQ(table.accessCountSamples, 4u);
  // Reuse age still excludes never-read blobs.
  EXPECT_FLOAT_EQ(table.reuseAgeDistribution.min, 270);
  EXPECT_FLOAT_EQ(table.reuseAgeDistribution.max, 360);

  gc_worker::GcChainSummary summary;
  summary.tableStats.push_back(table);
  auto json = folly::parseJson(serde::toJsonString(summary));
  EXPECT_DOUBLE_EQ(json["tableStats"][0]["accessCountDistribution"]["max"].asDouble(), 5);
  EXPECT_DOUBLE_EQ(json["tableStats"][0]["zeroAccessCountRatio"].asDouble(), 0.5);
}

TEST(GcAccessStats, AccessCountRatioIsZeroWhenTableHasNoScannedBlobs) {
  TableStatsMap stats;
  stats["empty"].table = "empty";

  computeAccessStats({}, UtcTime::fromSeconds(1000), 200_s, stats);

  expectConstantDistribution(stats.at("empty").accessCountDistribution, 0);
  EXPECT_FLOAT_EQ(stats.at("empty").zeroAccessCountRatio, 0);
  EXPECT_EQ(stats.at("empty").accessCountSamples, 0u);
}

TEST(GcAccessStats, HotspotAccessCountRatioCountsOnlyStagedMembers) {
  auto zero = makeBlob("table", 100, 0, 50);
  zero.hotspotIndex = 0;
  auto two = makeBlob("table", 200, 2, 100);
  two.hotspotIndex = 0;
  auto outside = makeBlob("table", 300, 0, 10);
  TableStatsMap stats;
  auto &table = stats["table"];
  table.table = "table";
  table.hotspots.resize(1);
  table.hotspots[0].root = "root";
  table.hotspots[0].blobCount = 2;

  computeAccessStats({zero, two, outside}, UtcTime::fromSeconds(1000), 200_s, stats);

  EXPECT_FLOAT_EQ(table.hotspots[0].accessCountDistribution.min, 0);
  EXPECT_FLOAT_EQ(table.hotspots[0].accessCountDistribution.max, 2);
  EXPECT_FLOAT_EQ(table.hotspots[0].zeroAccessCountRatio, 0.5);
  // The table-level ratio also counts the blob outside the hotspot.
  EXPECT_FLOAT_EQ(table.accessCountDistribution.min, 0);
  EXPECT_FLOAT_EQ(table.accessCountDistribution.max, 2);
  EXPECT_FLOAT_EQ(table.zeroAccessCountRatio, 2.0f / 3.0f);
  EXPECT_EQ(table.accessCountSamples, 3u);
}

TEST(GcAccessStats, ZeroTimestampRemainsOldestRegardlessOfListingOrder) {
  BlobEntries blobs{makeBlob("table", 0, 0, 0), makeBlob("table", 100, 0, 0)};
  for (int iteration = 0; iteration < 2; ++iteration) {
    TableStatsMap stats;
    stats["table"].table = "table";
    computeAccessStats(blobs, UtcTime::fromSeconds(1000), 200_s, stats);
    EXPECT_EQ(stats.at("table").oldestAccessTime, UtcTime{});
    EXPECT_EQ(stats.at("table").newestAccessTime, UtcTime::fromSeconds(100));
    std::reverse(blobs.begin(), blobs.end());
  }
}

}  // namespace
}  // namespace hf3fs::gc_worker::server
