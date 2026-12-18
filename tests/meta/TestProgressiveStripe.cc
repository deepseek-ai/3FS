#include <algorithm>
#include <gtest/gtest.h>
#include <limits>
#include <numeric>

#include "common/serde/Serde.h"
#include "fbs/meta/Schema.h"
#include "fbs/meta/Service.h"
#include "meta/base/Config.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::meta {
namespace {

Layout layout(uint32_t width = 200, uint8_t quota = 8, uint8_t growth = 4) {
  auto result = Layout::newEmpty(ChainTableId(1), 512 * 1024, width);
  result.stripeQuotaChunks = quota;
  result.stripeGrowthFactor = growth;
  return result;
}

// The exact serialized fields before progressive layout / capability negotiation.
struct LegacyLayout {
  SERDE_STRUCT_FIELD(tableId, ChainTableId());
  SERDE_STRUCT_FIELD(tableVersion, ChainTableVersion());
  SERDE_STRUCT_FIELD(chunkSize, Layout::ChunkSize(0));
  SERDE_STRUCT_FIELD(stripeSize, uint32_t(0));
  SERDE_STRUCT_FIELD(chains, (std::variant<Layout::Empty, Layout::ChainRange, Layout::ChainList>{}));
  SERDE_STRUCT_FIELD(version, LayoutVersion(0));
};
struct LegacyReqBase {
  SERDE_STRUCT_FIELD(user, UserInfo{});
  SERDE_STRUCT_FIELD(client, ClientId{Uuid::zero()});
  SERDE_STRUCT_FIELD(forward, flat::NodeId(0));
  SERDE_STRUCT_FIELD(uuid, Uuid::zero());
  SERDE_STRUCT_FIELD(clientIp, std::string());
};

struct LegacyStatReq : LegacyReqBase {
  SERDE_STRUCT_FIELD(path, PathAt());
  SERDE_STRUCT_FIELD(flags, AtFlags());
};

TEST(ProgressiveStripe, BaseFieldDoesNotShiftDerivedWireFields) {
  LegacyStatReq old;
  old.path = PathAt(InodeId(1234));
  old.flags = AtFlags(AT_SYMLINK_FOLLOW);
  StatReq current;
  ASSERT_OK(serde::deserialize(current, serde::serialize(old)));
  EXPECT_EQ(current.clientFeatures, 0);
  EXPECT_EQ(current.path, old.path);
  current.clientFeatures = kSupportedClientFeatures;
  LegacyStatReq decoded;
  ASSERT_OK(serde::deserialize(decoded, serde::serialize(current)));
  EXPECT_EQ(decoded.path, old.path);
  EXPECT_EQ(decoded.flags, old.flags);
}

TEST(ProgressiveStripe, LegacyWireDefaultsAndRoundTrip) {
  static_assert(sizeof(ReqBase{}.clientFeatures) == 1);
  static_assert(sizeof(ClientFeature) == 1);
  LegacyLayout old;
  old.tableId = ChainTableId(1);
  old.chunkSize = Layout::ChunkSize(512 * 1024);
  old.stripeSize = 200;
  Layout decoded;
  ASSERT_OK(serde::deserialize(decoded, serde::serialize(old)));
  EXPECT_EQ(decoded.stripeQuotaChunks, 0);
  EXPECT_EQ(decoded.stripeGrowthFactor, 0);
  for (uint64_t j = 0; j < 2000; ++j) EXPECT_EQ(decoded.chainSlot(j), j % 200);
  ReqBase req;
  ASSERT_OK(serde::deserialize(req, serde::serialize(LegacyReqBase{})));
  EXPECT_EQ(req.clientFeatures, 0);
  auto current = layout();
  ASSERT_OK(serde::deserialize(decoded, serde::serialize(current)));
  EXPECT_EQ(decoded, current);
  req.clientFeatures = kSupportedClientFeatures;
  ReqBase req2;
  ASSERT_OK(serde::deserialize(req2, serde::serialize(req)));
  EXPECT_EQ(req2.clientFeatures, kSupportedClientFeatures);
}

TEST(ProgressiveStripe, ExactStageBoundaries) {
  const auto l = layout();
  const uint64_t c = l.chunkSize;
  struct Stage {
    uint32_t start, end, first, width;
  };
  for (auto s : {Stage{0, 8, 0, 1},
                 Stage{8, 32, 1, 3},
                 Stage{32, 128, 4, 12},
                 Stage{128, 512, 16, 48},
                 Stage{512, 1600, 64, 136}}) {
    for (uint64_t j = s.start; j < s.end; ++j) {
      EXPECT_EQ(l.chainSlot(j), s.first + (j - s.start) % s.width);
      EXPECT_LE(l.chainSlot(j) + 1, l.stripeForEndOffset(j * c + 1));
    }
    EXPECT_EQ(l.stripeForEndOffset(uint64_t(s.end) * c), s.first + s.width);
  }
  EXPECT_EQ(l.stripeForEndOffset(0), 1);
  for (uint64_t j = 1600; j < 2400; ++j) EXPECT_EQ(l.chainSlot(j), (j - 1600) % 200);
  EXPECT_EQ(l.chainSlot(std::numeric_limits<uint32_t>::max()),
            (uint64_t(std::numeric_limits<uint32_t>::max()) - 1600) % 200);
  EXPECT_EQ(l.stripeForEndOffset(std::numeric_limits<uint64_t>::max()), 200);
}

TEST(ProgressiveStripe, DenseBalanceAndArbitraryWidths) {
  for (uint32_t w : {1, 2, 3, 4, 5, 17, 64, 199, 200, 256}) {
    for (uint8_t g : {2, 3, 4, 254}) {
      for (uint8_t q : {1, 8, 254}) {
        auto l = layout(w, q, g);
        ASSERT_OK(l.valid(true));
        std::vector<uint32_t> counts(w);
        for (uint64_t j = 0; j < uint64_t(q) * w + 2 * w; ++j) {
          auto slot = l.chainSlot(j);
          ASSERT_LT(slot, w);
          ++counts[slot];
          if ((j + 1) % w == 0 || j + 1 == uint64_t(q) * w) {
            auto [lo, hi] = std::minmax_element(counts.begin(), counts.end());
            EXPECT_LE(*hi - *lo, j + 1 >= uint64_t(q) * w ? 1u : uint32_t(q));
          }
        }
      }
    }
  }
}

TEST(ProgressiveStripe, GrantsCoverSparseOffsetsAndStayIndependentOfMapping) {
  auto l = layout();
  for (uint32_t grant : {1, 4, 16, 64}) {
    auto bound = l.authorizedChunks(grant);
    EXPECT_EQ(bound, uint64_t(grant) * 8);
    EXPECT_EQ(l.stripeForEndOffset(bound * l.chunkSize), grant);
    EXPECT_GT(l.stripeForEndOffset(bound * l.chunkSize + 1), grant);
    for (uint64_t j = 0; j < bound; ++j) EXPECT_LT(l.chainSlot(j), grant);
  }
  EXPECT_EQ(l.authorizedChunks(0), std::numeric_limits<uint64_t>::max());
  EXPECT_EQ(l.authorizedChunks(200), std::numeric_limits<uint64_t>::max());
  EXPECT_EQ(l.stripeForEndOffset(uint64_t(1) << 40), 200);
  auto legacy = layout(200, 0, 0);
  EXPECT_EQ(legacy.authorizedChunks(8), 8);
  EXPECT_EQ(legacy.stripeForEndOffset(8 * legacy.chunkSize + 1), 9);
}

TEST(ProgressiveStripe, InvalidPairsRejected) {
  for (auto [q, g] : {std::pair{0, 4}, {8, 0}, {8, 1}, {0, 1}, {255, 0}, {0, 255}, {255, 4}, {8, 255}}) {
    EXPECT_FALSE(layout(200, q, g).valid(true));
  }
  EXPECT_TRUE(layout(200, 0, 0).valid(true));
  EXPECT_TRUE(layout(200, 255, 255).valid(true));
}

TEST(ProgressiveStripeDeathTest, InvalidPersistedPolicyFailsInsteadOfLooping) {
  const auto previous = ::testing::FLAGS_gtest_death_test_style;
  ::testing::FLAGS_gtest_death_test_style = "threadsafe";
  for (uint8_t growth : {0, 1}) {
    auto invalid = layout(200, 8, growth);
    EXPECT_DEATH(invalid.chainSlot(8), "Invalid stripe mapping");
    EXPECT_DEATH(invalid.roundStripe(4), "Invalid stripe mapping");
    EXPECT_DEATH(invalid.stripeForEndOffset(65536), "Invalid stripe mapping");
  }
  auto zeroChunk = layout();
  zeroChunk.chunkSize = Layout::ChunkSize(0);
  EXPECT_DEATH(zeroChunk.stripeForEndOffset(1), "chunkSize is zero");
  EXPECT_DEATH(layout(0).chainSlot(0), "Invalid stripe mapping");
  ::testing::FLAGS_gtest_death_test_style = previous;
}

TEST(ProgressiveStripe, FileValidationIncludesSecondaryLayout) {
  auto primary = Layout::newChainList(65536, {flat::ChainId(1), flat::ChainId(2)});
  File file(primary);
  ASSERT_TRUE(file.valid());
  file.secondaryLayout = primary;
  file.secondaryLayout->stripeQuotaChunks = 8;
  file.secondaryLayout->stripeGrowthFactor = 1;
  EXPECT_FALSE(file.valid());
  file.secondaryLayout->stripeGrowthFactor = 4;
  EXPECT_TRUE(file.valid());
  file.secondaryLayout->stripeQuotaChunks = file.secondaryLayout->stripeGrowthFactor = 255;
  EXPECT_FALSE(file.valid());
}

TEST(DynamicStripe, InitialBudgetBySuffix) {
  server::Config config;
  const auto ordinary = layout(200, 0, 0);  // 512 KiB chunks
  EXPECT_EQ(config.dynamicStripeInitial(ordinary, "sample.data"), 8);
  ASSERT_OK(config.atomicallyUpdate(
      std::string_view("dynamic_stripe_initial_file_size_by_suffix = { '.data' = '16MB', '.json' = '1MB' }"),
      true));
  EXPECT_EQ(config.dynamicStripeInitial(ordinary, "sample.data.JsOn"), 2);
  EXPECT_FALSE(config.set_dynamic_stripe_initial_file_size_by_suffix({{".json", 0_B}}));
  EXPECT_EQ(config.dynamicStripeInitial(ordinary, "sample.DATA"), 32);
  EXPECT_EQ(config.dynamicStripeInitial(ordinary, "sample.data.tmp"), 8);
  EXPECT_EQ(config.dynamicStripeInitial(ordinary, ".data"), 8);
  EXPECT_EQ(config.dynamicStripeInitial(layout(3, 0, 0), "sample.data"), 3);
  EXPECT_EQ(config.dynamicStripeInitial(layout(), "sample.data"), 1);
  config.set_dynamic_stripe_initial_file_size(0_B);
  EXPECT_EQ(config.dynamicStripeInitial(ordinary, "unknown"), config.dynamic_stripe_initial());
  EXPECT_EQ(config.dynamicStripeInitial(ordinary, "sample.data"), 32);
  ASSERT_OK(config.atomicallyUpdate(std::string_view("dynamic_stripe_initial_file_size_by_suffix = {}"), true));
  EXPECT_EQ(config.dynamicStripeInitial(ordinary, "sample.data"), config.dynamic_stripe_initial());
}

TEST(ProgressiveStripe, DefaultResolutionDoesNotChangeExplicitOrExistingLayouts) {
  server::Config config;
  auto inherited = layout(200, 0, 0);
  config.resolveProgressiveStripe(inherited);
  EXPECT_FALSE(inherited.progressiveStripe());
  config.set_progressive_stripe_default({8, 4});
  config.resolveProgressiveStripe(inherited);
  EXPECT_EQ(inherited.stripeQuotaChunks, 8);
  EXPECT_EQ(inherited.stripeGrowthFactor, 4);
  EXPECT_EQ(config.dynamicStripeInitial(inherited, "file"), 1);
  auto explicitPolicy = layout(200, 2, 3);
  config.resolveProgressiveStripe(explicitPolicy);
  EXPECT_EQ(explicitPolicy.stripeQuotaChunks, 2);
  EXPECT_EQ(explicitPolicy.stripeGrowthFactor, 3);
  config.set_progressive_stripe_default({0, 0});
  EXPECT_EQ(inherited.stripeQuotaChunks, 8);
}

TEST(ProgressiveStripe, ForcedDisableOverridesDefaultsAndIsResolvedBeforeFileStorage) {
  server::Config config;
  config.set_progressive_stripe_default({8, 4});
  auto disabled = layout(200, 255, 255);
  ASSERT_OK(disabled.valid(true));
  EXPECT_TRUE(disabled.progressiveStripeDisabled());
  EXPECT_FALSE(disabled.progressiveStripe());
  EXPECT_TRUE(ReqBase{}.checkLayoutFeatures(disabled));
  EXPECT_EQ(disabled.chainSlot(8), 8);
  auto resolved = disabled;
  config.resolveProgressiveStripe(resolved);
  EXPECT_EQ(resolved.stripeQuotaChunks, 0);
  EXPECT_EQ(resolved.stripeGrowthFactor, 0);
  EXPECT_TRUE(disabled.progressiveStripeDisabled());  // parent template is unchanged
  EXPECT_EQ(resolved.chainSlot(8), 8);
  auto allocated = Layout::newChainList(65536, {flat::ChainId(1), flat::ChainId(2)});
  allocated.stripeQuotaChunks = allocated.stripeGrowthFactor = 255;
  EXPECT_FALSE(File(allocated).valid());
  allocated.resolveProgressiveStripeDisable();
  EXPECT_TRUE(File(allocated).valid());
  config.set_progressive_stripe_default({255, 255});
  auto inherited = layout(200, 0, 0);
  config.resolveProgressiveStripe(inherited);
  EXPECT_EQ(inherited.stripeQuotaChunks, 0);
  EXPECT_EQ(inherited.stripeGrowthFactor, 0);
  EXPECT_FALSE(Layout::validStripePolicy(256, 4));
  EXPECT_FALSE(Layout::validStripePolicy(8, 256));
}

TEST(ProgressiveStripe, CapabilityChecksBothLayoutsAndAllResponseShapes) {
  ReqBase oldClient, newClient;
  newClient.clientFeatures = kSupportedClientFeatures;
  Inode inode;
  inode.type = File(layout());
  EXPECT_FALSE(oldClient.checkInodeFeatures(inode));
  EXPECT_TRUE(newClient.checkInodeFeatures(inode));
  EXPECT_FALSE(oldClient.checkResponseFeatures(StatRsp(inode)));
  EXPECT_FALSE(oldClient.checkResponseFeatures(BatchStatRsp({inode})));
  EXPECT_FALSE(oldClient.checkResponseFeatures(BatchStatByPathRsp({Result<Inode>(inode)})));
  ListRsp list;
  list.inodes.push_back(inode);
  EXPECT_FALSE(oldClient.checkResponseFeatures(list));
  inode.asFile().layout = layout(200, 0, 0);
  EXPECT_TRUE(oldClient.checkInodeFeatures(inode));
  inode.asFile().secondaryLayout = layout();
  EXPECT_FALSE(oldClient.checkInodeFeatures(inode));
  EXPECT_TRUE(newClient.checkInodeFeatures(inode));
  // Unknown additional bits do not invalidate an otherwise capable client.
  newClient.clientFeatures |= uint8_t(1u << 7);
  EXPECT_TRUE(newClient.checkInodeFeatures(inode));
}

}  // namespace
}  // namespace hf3fs::meta
