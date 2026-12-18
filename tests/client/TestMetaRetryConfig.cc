#include <gtest/gtest.h>

#include "client/meta/MetaClientImpl.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::test {
namespace {

using meta::client::MetaClientImpl;

TEST(TestMetaRetryConfig, InheritsEveryFieldFromCurrentDefaults) {
  MetaClientImpl::Config config;
  ASSERT_OK(config.update(toml::parse(R"(
[retry_default]
rpc_timeout = '3s'
retry_send = 2
retry_fast = '100ms'
retry_init_wait = '200ms'
retry_max_wait = '4s'
retry_total_time = '20s'
max_failures_before_failover = 3
)")));
  EXPECT_EQ(config.retry_sync().resolve(config.retry_default()), config.retry_default());
  EXPECT_TRUE(config.retry_sync().toToml().empty());

  ASSERT_OK(config.update(toml::parse("[retry_default]\nretry_send = 4\nretry_total_time = '30s'"), true));
  EXPECT_EQ(config.retry_sync().resolve(config.retry_default()), config.retry_default());
}

TEST(TestMetaRetryConfig, PartialOverrideSurvivesDefaultUpdatesAndConfigRoundTrip) {
  MetaClientImpl::Config config;
  ASSERT_OK(config.update(toml::parse(R"(
[retry_sync]
rpc_timeout = '15s'
retry_init_wait = '0ns'
retry_send = 1
)")));
  ASSERT_OK(config.update(toml::parse(R"(
[retry_default]
rpc_timeout = '4s'
retry_send = 3
retry_fast = '200ms'
retry_init_wait = '100ms'
retry_max_wait = '6s'
retry_total_time = '30s'
max_failures_before_failover = 2
)"),
                          true));
  auto expected = config.retry_default().clone();
  expected.set_rpc_timeout(15_s);
  expected.set_retry_init_wait(0_s);
  expected.set_retry_send(1);
  EXPECT_EQ(config.retry_sync().resolve(config.retry_default()), expected);

  auto dumped = config.retry_sync().toToml();
  EXPECT_EQ(dumped.size(), 3);
  EXPECT_FALSE(dumped.contains("retry_max_wait"));
  MetaClientImpl::Config restored;
  ASSERT_OK(restored.update(config.toToml(), false));
  ASSERT_OK(restored.update(toml::parse("[retry_default]\nretry_max_wait = '7s'"), true));
  expected.set_retry_max_wait(7_s);
  EXPECT_EQ(restored.retry_sync().resolve(restored.retry_default()), expected);
}

TEST(TestMetaRetryConfig, AllOverridesRemainIndependent) {
  MetaClientImpl::Config config;
  ASSERT_OK(config.update(toml::parse(R"(
[retry_sync]
rpc_timeout = '19s'
retry_send = 2
retry_fast = '200ms'
retry_init_wait = '300ms'
retry_max_wait = '4s'
retry_total_time = '20s'
max_failures_before_failover = 3
)")));
  MetaClientImpl::RetryConfig expected;
  ASSERT_OK(expected.update(config.retry_sync().toToml()));
  ASSERT_OK(config.update(toml::parse("[retry_default]\nrpc_timeout = '7s'\nretry_send = 4"), true));
  EXPECT_EQ(config.retry_sync().resolve(config.retry_default()), expected);
}

TEST(TestMetaRetryConfig, RejectsInvalidPositiveOverrides) {
  MetaClientImpl::Config config;
  EXPECT_FALSE(config.update(toml::parse("[retry_sync]\nretry_send = 0")));
  EXPECT_FALSE(config.update(toml::parse("[retry_sync]\nmax_failures_before_failover = 0")));
  EXPECT_TRUE(config.retry_sync().toToml().empty());
}

}  // namespace
}  // namespace hf3fs::test
