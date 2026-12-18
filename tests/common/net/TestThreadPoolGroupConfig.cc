#include <gtest/gtest.h>

#include "common/net/ThreadPoolGroup.h"

namespace hf3fs::test {
namespace {
TEST(TestThreadPoolGroupConfig, OptionalWakeUpIntervals) {
  net::ThreadPoolGroup::Config config;
  EXPECT_FALSE(config.proc_thread_pool_wake_up_interval());
  EXPECT_FALSE(config.io_thread_pool_wake_up_interval());
  EXPECT_FALSE(config.bg_thread_pool_wake_up_interval());
  for (auto key :
       {"proc_thread_pool_wake_up_interval", "io_thread_pool_wake_up_interval", "bg_thread_pool_wake_up_interval"}) {
    SCOPED_TRACE(key);
    EXPECT_FALSE(config.toToml().contains(key));
    for (auto value : {"0us", "20us"}) {
      net::ThreadPoolGroup::Config parsed;
      ASSERT_TRUE(parsed.update(toml::parse(fmt::format("{} = '{}'", key, value)), false));
      EXPECT_TRUE(parsed.toToml().contains(key));
      const auto expected = *Duration::from(value);
      EXPECT_EQ(parsed.proc_thread_pool_wake_up_interval(),
                std::string_view(key).starts_with("proc_") ? std::optional{expected} : std::nullopt);
      EXPECT_EQ(parsed.io_thread_pool_wake_up_interval(),
                std::string_view(key).starts_with("io_") ? std::optional{expected} : std::nullopt);
      EXPECT_EQ(parsed.bg_thread_pool_wake_up_interval(),
                std::string_view(key).starts_with("bg_") ? std::optional{expected} : std::nullopt);
      net::ThreadPoolGroup::Config restored;
      ASSERT_TRUE(restored.update(parsed.toToml(), false));
      EXPECT_EQ(restored.toString(), parsed.toString());
    }
    EXPECT_FALSE(config.update(toml::parse(fmt::format("{} = '-1us'", key)), false));
  }
}
TEST(TestThreadPoolGroupConfig, OptionalSpinMax) {
  net::ThreadPoolGroup::Config config;
  EXPECT_FALSE(config.proc_thread_pool_spin_max());
  EXPECT_FALSE(config.io_thread_pool_spin_max());
  EXPECT_FALSE(config.bg_thread_pool_spin_max());
  for (auto key : {"proc_thread_pool_spin_max", "io_thread_pool_spin_max", "bg_thread_pool_spin_max"}) {
    SCOPED_TRACE(key);
    EXPECT_FALSE(config.toToml().contains(key));
    for (auto value : {"0us", "5us"}) {
      net::ThreadPoolGroup::Config parsed;
      ASSERT_TRUE(parsed.update(toml::parse(fmt::format("{} = '{}'", key, value)), false));
      EXPECT_TRUE(parsed.toToml().contains(key));
      const auto expected = *Duration::from(value);
      EXPECT_EQ(parsed.proc_thread_pool_spin_max(),
                std::string_view(key).starts_with("proc_") ? std::optional{expected} : std::nullopt);
      EXPECT_EQ(parsed.io_thread_pool_spin_max(),
                std::string_view(key).starts_with("io_") ? std::optional{expected} : std::nullopt);
      EXPECT_EQ(parsed.bg_thread_pool_spin_max(),
                std::string_view(key).starts_with("bg_") ? std::optional{expected} : std::nullopt);
      net::ThreadPoolGroup::Config restored;
      ASSERT_TRUE(restored.update(parsed.toToml(), false));
      EXPECT_EQ(restored.toString(), parsed.toString());
    }
    EXPECT_FALSE(config.update(toml::parse(fmt::format("{} = '-1us'", key)), false));
  }
}
}  // namespace
}  // namespace hf3fs::test
