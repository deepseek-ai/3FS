#include <gtest/gtest.h>

#include "client/cli/admin/KvCacheEcSummary.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::client::cli {
namespace {

TEST(KvCacheEcSummaryTest, HistoricalGroupsAreComparedOnlyToNewWritePolicy) {
  kvcache::ResolvedTableConfig config;
  config.table_name = "test";
  config.chains_per_tree = 1;
  config.per_blob_ec_group.emplace();
  auto &pb = *config.per_blob_ec_group;
  pb.chain_table_id = flat::ChainTableId(2);
  pb.chain_table_version = flat::ChainTableVersion(1);
  pb.data_fragments = 2;
  pb.parity_fragments = 2;
  pb.encoding_type = erasure_coding::EncodingType::ISA_L_RS_CAUCHY;
  pb.root_ratio = pb.key_ratio = 1.0;
  pb.cr_group_size = 1;
  pb.ec_spread_factor = 3;
  pb.random_group_id = pb.random_mode_select = false;
  kvcache::KvCacheBlobMeta meta;
  meta.storageType = kvcache::StorageType::EC;
  meta.root = "root";
  meta.ec_groups.emplace_back();
  auto &group = meta.ec_groups.front();
  group.ecChainTable.value = 2;
  group.ecChainTableVer.value = 1;
  group.ecDataFragments = group.ecParityFragments = 2;
  group.ecEncoding = pb.encoding_type;
  auto target = kvcache::selectPerBlobEcGroup("test", "key", 0, 1, 1, 3);
  ASSERT_OK(target);
  group.ecGroupId.value = (*target + 1) % 3;
  auto summary = summarizeBlobEc(config, "key", 0, meta);
  EXPECT_TRUE(summary.hasDeterministicGroup);
  EXPECT_EQ(summary.expectedGroupId, *target);
  EXPECT_EQ(summary.actualGroupId, group.ecGroupId.value);
  EXPECT_EQ(summary.match, KvBlobEcSummary::Match::No);
  EXPECT_TRUE(summary.placementError.empty());
  group.ecGroupId.value = *target;
  EXPECT_EQ(summarizeBlobEc(config, "key", 0, meta).match, KvBlobEcSummary::Match::Yes);

  // The same group and fragment counts do not imply the same encoding policy.
  group.ecEncoding = erasure_coding::EncodingType::ISA_L_RS_VAND;
  EXPECT_EQ(summarizeBlobEc(config, "key", 0, meta).match, KvBlobEcSummary::Match::No);
  group.ecEncoding = pb.encoding_type;
  EXPECT_EQ(summarizeBlobEc(config, "key", 0, meta).match, KvBlobEcSummary::Match::Yes);

  // Shrinking F leaves historical groups outside the new pool, still readable.
  pb.ec_spread_factor = 1;
  group.ecGroupId.value = 2;
  summary = summarizeBlobEc(config, "key", 0, meta);
  EXPECT_EQ(summary.expectedGroupId, 0);
  EXPECT_EQ(summary.actualGroupId, 2);
  EXPECT_TRUE(summary.placementError.empty());
}

TEST(KvCacheEcSummaryTest, SelectionErrorsAreNotRandomPlacementOrMatches) {
  kvcache::ResolvedTableConfig config;
  config.table_name = "test";
  config.chains_per_tree = 1;
  config.per_blob_ec_group.emplace();
  auto &pb = *config.per_blob_ec_group;
  pb.root_ratio = pb.key_ratio = 1.0;
  pb.random_group_id = pb.random_mode_select = false;
  pb.ec_spread_factor = 3;
  pb.cr_group_size = 0;
  kvcache::KvCacheBlobMeta meta;
  meta.storageType = kvcache::StorageType::EC;
  meta.root = "root";
  auto summary = summarizeBlobEc(config, "key", 0, meta);
  EXPECT_FALSE(summary.placementError.empty());
  EXPECT_FALSE(summary.hasDeterministicGroup);
  EXPECT_EQ(summary.matchLabel(), "ERR");
  EXPECT_EQ(summary.match, KvBlobEcSummary::Match::NotApplicable);
  pb.random_group_id = true;
  EXPECT_TRUE(summarizeBlobEc(config, "key", 0, meta).placementError.empty());
}

TEST(KvCacheEcSummaryTest, CrBlobsHaveNoEcPlacementDiagnostics) {
  kvcache::ResolvedTableConfig config;
  config.table_name = "test";
  config.chains_per_tree = 1;
  config.per_blob_ec_group.emplace();
  auto &pb = *config.per_blob_ec_group;
  pb.root_ratio = pb.key_ratio = 1.0;
  pb.random_group_id = pb.random_mode_select = false;
  pb.ec_spread_factor = 3;
  pb.cr_group_size = 0;  // An EC selection would fail, but CR has no EC placement.
  kvcache::KvCacheBlobMeta meta;
  meta.storageType = kvcache::StorageType::CR;
  auto summary = summarizeBlobEc(config, "key", 0, meta);
  EXPECT_FALSE(summary.hasExpected);
  EXPECT_FALSE(summary.hasDeterministicGroup);
  EXPECT_TRUE(summary.placementError.empty());
  EXPECT_EQ(summary.matchLabel(), "-");
}

}  // namespace
}  // namespace hf3fs::client::cli
