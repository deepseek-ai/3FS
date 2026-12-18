#include <gtest/gtest.h>

#include "client/cli/admin/Layout.h"

namespace hf3fs::client::cli {
namespace {
std::optional<meta::Layout> parseProgressiveArgs(std::vector<std::string> args, meta::Layout base) {
  argparse::ArgumentParser parser("layout");
  addLayoutArguments(parser);
  args.insert(args.begin(), "layout");
  parser.parse_args(args);
  return parseLayout(parser, base);
}

TEST(ProgressiveLayoutArgs, TableChangesPreservePolicyAndExplicitVersion) {
  auto base = meta::Layout::newEmpty(flat::ChainTableId(1), 65536, 200);
  base.stripeQuotaChunks = 8;
  base.stripeGrowthFactor = 4;
  auto changed = parseProgressiveArgs({"--chain-table-id", "2", "--chain-table-ver", "7"}, base);
  ASSERT_TRUE(changed);
  EXPECT_EQ(changed->tableId, flat::ChainTableId(2));
  EXPECT_EQ(changed->tableVersion, flat::ChainTableVersion(7));
  EXPECT_EQ(changed->stripeQuotaChunks, 8);
  EXPECT_EQ(changed->stripeGrowthFactor, 4);
  auto cleared = parseProgressiveArgs({"--stripe-quota-chunks", "0", "--stripe-growth-factor", "0"}, *changed);
  ASSERT_TRUE(cleared);
  EXPECT_EQ(cleared->stripeQuotaChunks, 0);
  EXPECT_EQ(cleared->stripeGrowthFactor, 0);
  EXPECT_EQ(cleared->tableVersion, flat::ChainTableVersion(7));
}

TEST(ProgressiveLayoutArgs, RejectPartialAndOutOfRangePoliciesBeforeNarrowing) {
  auto base = meta::Layout::newEmpty(flat::ChainTableId(1), 65536, 200);
  EXPECT_ANY_THROW(parseProgressiveArgs({"--stripe-quota-chunks", "8"}, base));
  EXPECT_ANY_THROW(parseProgressiveArgs({"--stripe-quota-chunks", "256", "--stripe-growth-factor", "4"}, base));
  EXPECT_ANY_THROW(parseProgressiveArgs({"--stripe-quota-chunks", "8", "--stripe-growth-factor", "1"}, base));
  EXPECT_ANY_THROW(parseProgressiveArgs({"--stripe-quota-chunks", "0", "--stripe-growth-factor", "4"}, base));
  auto changed = parseProgressiveArgs({"--stripe-quota-chunks", "255", "--stripe-growth-factor", "255"}, base);
  ASSERT_TRUE(changed);
  EXPECT_EQ(changed->stripeQuotaChunks, 255);
  EXPECT_EQ(changed->stripeGrowthFactor, 255);
  EXPECT_TRUE(changed->progressiveStripeDisabled());
  EXPECT_ANY_THROW(parseProgressiveArgs({"--stripe-quota-chunks", "255", "--stripe-growth-factor", "4"}, base));
  EXPECT_ANY_THROW(parseProgressiveArgs({"--stripe-quota-chunks", "8", "--stripe-growth-factor", "255"}, base));
  EXPECT_ANY_THROW(parseProgressiveArgs({"--stripe-quota-chunks", "255", "--stripe-growth-factor", "0"}, base));
  EXPECT_ANY_THROW(parseProgressiveArgs({"--stripe-quota-chunks", "0", "--stripe-growth-factor", "255"}, base));
}

TEST(ProgressiveLayoutArgs, ForceDisableFlagAndRestoreInheritance) {
  auto base = meta::Layout::newEmpty(flat::ChainTableId(1), 65536, 200);
  base.stripeQuotaChunks = 8;
  base.stripeGrowthFactor = 4;
  auto disabled = parseProgressiveArgs({"--force-disable-progressive-stripe"}, base);
  ASSERT_TRUE(disabled);
  EXPECT_TRUE(disabled->progressiveStripeDisabled());
  auto moved = parseProgressiveArgs({"--chain-table-id", "2"}, *disabled);
  ASSERT_TRUE(moved);
  EXPECT_TRUE(moved->progressiveStripeDisabled());
  auto inherited = parseProgressiveArgs({"--stripe-quota-chunks", "0", "--stripe-growth-factor", "0"}, *disabled);
  ASSERT_TRUE(inherited);
  EXPECT_EQ(inherited->stripeQuotaChunks, 0);
  EXPECT_EQ(inherited->stripeGrowthFactor, 0);
  EXPECT_ANY_THROW(parseProgressiveArgs(
      {"--force-disable-progressive-stripe", "--stripe-quota-chunks", "8", "--stripe-growth-factor", "4"},
      base));
  EXPECT_ANY_THROW(parseProgressiveArgs({"--force-disable-progressive-stripe", "--stripe-growth-factor", "255"}, base));
}
}  // namespace
}  // namespace hf3fs::client::cli
