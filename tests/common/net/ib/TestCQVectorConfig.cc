#include <gtest/gtest.h>

#include "common/net/ib/IBDevice.h"
#include "common/net/ib/IBSocket.h"

namespace hf3fs::net::test {
namespace {

TEST(TestCQVectorConfig, DefaultsAndRoundTrip) {
  IBConfig config;
  EXPECT_EQ(config.cq_vector_strategy(), CQVectorStrategy::ROUND_ROBIN);
  for (auto strategy : {CQVectorStrategy::ZERO, CQVectorStrategy::ROUND_ROBIN, CQVectorStrategy::PROCESS_RANDOM}) {
    auto input = toml::parse(fmt::format("cq_vector_strategy = '{}'", magic_enum::enum_name(strategy)));
    ASSERT_TRUE(config.update(input, false));
    EXPECT_EQ(config.cq_vector_strategy(), strategy);
    IBConfig restored;
    ASSERT_TRUE(restored.update(config.toToml(), false));
    EXPECT_EQ(restored.cq_vector_strategy(), strategy);
  }
  EXPECT_FALSE(config.update(toml::parse("cq_vector_strategy = 'INHERIT'"), false));
  EXPECT_FALSE(config.update(toml::parse("cq_vector_strategy = 'RANDOM'"), false));
  EXPECT_EQ(config.cq_vector_strategy(), CQVectorStrategy::PROCESS_RANDOM);

  EXPECT_TRUE(config.cq_vector_skip_zero());
  ASSERT_TRUE(config.update(toml::parse("cq_vector_skip_zero = false"), false));
  EXPECT_FALSE(config.cq_vector_skip_zero());
  IBConfig restored;
  ASSERT_TRUE(restored.update(config.toToml(), false));
  EXPECT_FALSE(restored.cq_vector_skip_zero());

  EXPECT_TRUE(config.cq_vectors().empty());
  ASSERT_TRUE(config.update(toml::parse("cq_vectors = [3, 1, 2]"), false));
  EXPECT_EQ(config.cq_vectors(), (std::vector<uint32_t>{3, 1, 2}));
  IBConfig restoredVectors;
  ASSERT_TRUE(restoredVectors.update(config.toToml(), false));
  EXPECT_EQ(restoredVectors.cq_vectors(), (std::vector<uint32_t>{3, 1, 2}));
}

TEST(TestCQVectorConfig, RejectsHotUpdate) {
  IBConfig config;
  EXPECT_FALSE(config.update(toml::parse("cq_vector_strategy = 'ZERO'"), true));
  EXPECT_EQ(config.cq_vector_strategy(), CQVectorStrategy::ROUND_ROBIN);
  EXPECT_FALSE(config.update(toml::parse("cq_vector_skip_zero = false"), true));
  EXPECT_TRUE(config.cq_vector_skip_zero());
  EXPECT_FALSE(config.update(toml::parse("cq_vectors = [1]"), true));
  EXPECT_TRUE(config.cq_vectors().empty());
}

TEST(TestCQVectorConfig, SocketOverrideHotUpdateAndReset) {
  IBSocket::Config config;
  EXPECT_EQ(config.cq_vector_strategy(), CQVectorStrategy::INHERIT);
  for (auto strategy : {CQVectorStrategy::ZERO,
                        CQVectorStrategy::ROUND_ROBIN,
                        CQVectorStrategy::PROCESS_RANDOM,
                        CQVectorStrategy::INHERIT}) {
    ASSERT_TRUE(
        config.update(toml::parse(fmt::format("cq_vector_strategy = '{}'", magic_enum::enum_name(strategy))), true));
    EXPECT_EQ(config.cq_vector_strategy(), strategy);
    ASSERT_TRUE(config.update(toml::table{}, true));
    EXPECT_EQ(config.cq_vector_strategy(), strategy);
    IBSocket::Config restored;
    ASSERT_TRUE(restored.update(config.toToml(), false));
    EXPECT_EQ(restored.cq_vector_strategy(), strategy);
  }
  EXPECT_FALSE(config.update(toml::parse("cq_vector_strategy = 'RANDOM'"), true));
  EXPECT_EQ(config.cq_vector_strategy(), CQVectorStrategy::INHERIT);
}

}  // namespace
}  // namespace hf3fs::net::test
