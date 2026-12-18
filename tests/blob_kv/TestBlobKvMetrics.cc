#include <gtest/gtest.h>

#include "client/blob_kv/CandidateMaintenance.h"
#include "client/blob_kv/Metrics.h"
#include "client/blob_kv/TableStats.h"

namespace hf3fs::blob_kv {
namespace {

TEST(BlobKvMetrics, TableStatsIncludeZeroAndKeepTablesSeparate) {
  const Uuid table = Uuid::random(), other = Uuid::random();
  for (uint64_t count : {7, 0}) {
    TableStatsRecord snapshot{.startedAtUs = 1'000'000, .completedAtUs = 2'000'000};
    snapshot.stats.liveKeys = count;
    recordTableStats(table, snapshot);
    snapshot.stats.liveKeys = 99;
    recordTableStats(other, snapshot);
    for (const auto &[id, expected] : {std::pair{table, count}, std::pair{other, uint64_t{99}}}) {
      std::vector<monitor::Sample> samples;
      table_stats.getRecoderWithTag(tableMetricTag(id, "live_keys"))->collect(samples);
      ASSERT_EQ(samples.size(), 1);
      ASSERT_TRUE(samples.front().isDistribution());
      EXPECT_EQ(samples.front().dist().cnt, 1);
      EXPECT_EQ(samples.front().dist().sum, expected);
    }
  }
}

TEST(BlobKvMetrics, TableInfoMapsUuidToName) {
  const Uuid table = Uuid::random();
  recordTableInfo(table, "orders");
  recordTableInfo(table, "orders");
  std::vector<monitor::Sample> samples;
  table_info.getRecoderWithTag({{monitor::TagKey::kTag, table.toHexString()}, {monitor::TagKey::kMountName, "orders"}})
      ->collect(samples);
  ASSERT_EQ(samples.size(), 1);
  EXPECT_EQ(samples.front().number(), 2);
}

TEST(BlobKvMetrics, ConflictsAndMissingHintsAreNotIOErrors) {
  const Uuid table = Uuid::random();
  const auto tags = tableMetricTag(table, "pending");
  for (const auto code : {StorageClientCode::kChunkETagMismatch, StatusCode::kIOError}) {
    recordMaintenanceIssue(table, "pending", Status(code));
    auto expected =
        tags.newTagSet(monitor::TagKey::kIo, code == StorageClientCode::kChunkETagMismatch ? "conflict" : "error");
    expected.addTag(monitor::TagKey::kStatusCode, StatusCode::toString(code));
    std::vector<monitor::Sample> samples;
    maintenance_issues.getRecoderWithTag(expected)->collect(samples);
    ASSERT_EQ(samples.size(), 1);
    EXPECT_EQ(samples.front().number(), 1);
  }
  recordMaintenanceResult(table, "pending", maintenance::CandidatePassResult{.missing = 3});
  std::vector<monitor::Sample> samples;
  maintenance_items.getRecoderWithTag(tags.newTagSet(monitor::TagKey::kIo, "missing"))->collect(samples);
  ASSERT_EQ(samples.size(), 1);
  EXPECT_EQ(samples.front().number(), 3);
}

}  // namespace
}  // namespace hf3fs::blob_kv
