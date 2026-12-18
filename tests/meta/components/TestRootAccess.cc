#include <atomic>
#include <chrono>
#include <folly/experimental/TestUtil.h>
#include <fstream>
#include <gtest/gtest.h>
#include <thread>

#include "meta/base/RootAccess.h"

namespace hf3fs::meta::server {

TEST(RootAccess, EnabledOperations) {
  RootAccessConfig config;
  RootAccessPolicy policy(config);
  EXPECT_EQ(config.enable(), (std::vector<std::string>{"recursive_rm"}));
  EXPECT_FALSE(policy.snapshot()->enabled(false));
  EXPECT_TRUE(policy.snapshot()->enabled(true));
  ASSERT_TRUE(config.atomicallyUpdate(std::string_view("enable = ['recursive_rm']"), true));
  EXPECT_FALSE(policy.snapshot()->enabled(false));
  EXPECT_TRUE(policy.snapshot()->enabled(true));
  ASSERT_TRUE(config.atomicallyUpdate(std::string_view("enable = ['rm']"), true));
  EXPECT_TRUE(policy.snapshot()->enabled(false));
  EXPECT_TRUE(policy.snapshot()->enabled(true));
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("enable = ['typo']"), true));
  EXPECT_EQ(config.enable(), (std::vector<std::string>{"rm"}));
  ASSERT_TRUE(config.atomicallyUpdate(std::string_view("enable = []"), true));
  EXPECT_FALSE(policy.snapshot()->enabled(true));
}

TEST(RootAccess, AddressesAndInvalidUpdates) {
  RootAccessConfig config;
  RootAccessPolicy policy(config);
  EXPECT_FALSE(policy.snapshot()->allows("10.20.30.40"));
  ASSERT_TRUE(config.atomicallyUpdate(std::string_view("allow_ips = ['10.20.30.40', '10.20.40.0/24']"), true));
  EXPECT_TRUE(policy.snapshot()->allows("10.20.30.40"));
  EXPECT_FALSE(policy.snapshot()->allows("10.20.30.41"));
  EXPECT_TRUE(policy.snapshot()->allows("10.20.40.255"));
  EXPECT_FALSE(policy.snapshot()->allows("10.20.41.0"));
  EXPECT_FALSE(policy.snapshot()->allows(""));
  EXPECT_FALSE(policy.snapshot()->allows("null"));
  EXPECT_FALSE(policy.snapshot()->allows("10.20.30.40:1234"));
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("allow_ips = ['10.20.40.0/33']"), true));
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("allow_ips = ['::1']"), true));
  EXPECT_TRUE(policy.snapshot()->allows("10.20.30.40"));
  ASSERT_TRUE(config.atomicallyUpdate(std::string_view("enable = ['rm']"), true));
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("allow_ips = ['bad']"), true));
  EXPECT_TRUE(policy.snapshot()->allows("10.20.30.40"));
  ASSERT_TRUE(config.atomicallyUpdate(std::string_view("allow_ips = []"), true));
  EXPECT_FALSE(policy.snapshot()->allows("10.20.30.40"));
  ASSERT_TRUE(config.atomicallyUpdate(std::string_view("allow_ips = ['0.0.0.0/0']"), true));
  EXPECT_FALSE(policy.snapshot()->allows("0.0.0.0"));
}

TEST(RootAccess, SnapshotsAndCallbackLifetime) {
  RootAccessConfig config;
  ASSERT_TRUE(config.set_enable({"rm"}));
  ASSERT_TRUE(config.set_allow_ips({"10.0.0.0/24"}));
  {
    RootAccessPolicy policy(config);
    auto old = policy.snapshot();
    EXPECT_TRUE(old->enabled(false));
    EXPECT_TRUE(old->allows("10.0.0.1"));
    EXPECT_EQ(policy.snapshot(), old);  // Reads reuse the parsed snapshot.
    ASSERT_TRUE(
        config.atomicallyUpdate(std::string_view("enable = ['recursive_rm']\nallow_ips = ['10.0.1.0/24']"), true));
    auto current = policy.snapshot();
    EXPECT_NE(current, old);
    EXPECT_FALSE(current->enabled(false));
    EXPECT_TRUE(current->enabled(true));
    EXPECT_FALSE(current->allows("10.0.0.1"));
    EXPECT_TRUE(current->allows("10.0.1.1"));
    EXPECT_TRUE(old->enabled(false));
    EXPECT_TRUE(old->allows("10.0.0.1"));
    EXPECT_FALSE(config.atomicallyUpdate(std::string_view("enable = ['rm']\nallow_ips = ['bad']"), true));
    EXPECT_EQ(policy.snapshot(), current);
  }
  // The destroyed policy must no longer receive callbacks.
  EXPECT_TRUE(config.atomicallyUpdate(std::string_view("enable = []\nallow_ips = []"), true));
}

TEST(RootAccess, ConcurrentUpdatesPublishCompleteSnapshots) {
  RootAccessConfig config;
  const std::string_view first = "enable = ['rm']\nallow_ips = ['10.0.0.1']";
  const std::string_view second = "enable = ['recursive_rm']\nallow_ips = ['10.0.0.2']";
  ASSERT_TRUE(config.atomicallyUpdate(first, true));
  RootAccessPolicy policy(config);
  std::atomic<bool> done = false;
  std::thread writer([&] {
    for (int i = 0; i < 100; ++i) {
      EXPECT_TRUE(config.atomicallyUpdate(i % 2 ? first : second, true));
    }
    done.store(true);
  });
  do {
    auto snapshot = policy.snapshot();
    EXPECT_TRUE(snapshot->enabled(true));
    EXPECT_EQ(snapshot->allows("10.0.0.1"), snapshot->enabled(false));
    EXPECT_EQ(snapshot->allows("10.0.0.2"), !snapshot->enabled(false));
  } while (!done.load());
  writer.join();
}

TEST(RootAccess, FileUnionAndFailedReload) {
  folly::test::TemporaryDirectory directory;
  auto path = (directory.path() / "allow.toml").string();
  auto write = [&](std::string_view content) { std::ofstream(path) << content; };
  RootAccessConfig config;
  ASSERT_TRUE(config.set_allow_ips({"10.0.0.1"}));
  ASSERT_TRUE(config.set_allow_ips_file(path));
  RootAccessPolicy policy(config);
  EXPECT_FALSE(policy.reload());  // A missing file is a failure, not an empty list.
  write("allow_ips = ['10.1.0.0/24']");
  ASSERT_TRUE(policy.reload());
  EXPECT_TRUE(policy.snapshot()->allows("10.0.0.1"));
  EXPECT_TRUE(policy.snapshot()->allows("10.1.0.2"));
  auto loaded = policy.snapshot();
  ASSERT_TRUE(policy.reload());
  EXPECT_EQ(loaded, policy.snapshot());  // Unchanged contents do not republish.
  for (auto invalid : {"allow_ips = ['bad']",
                       "allow_ips = ['::1']",
                       "allow_ips = [1]",
                       "allow_ips = ['10.1.0.3']\nallow_ip = ['10.1.0.4']",
                       "enable = ['rm']",
                       "",
                       "["}) {
    write(invalid);
    EXPECT_FALSE(policy.reload());
    EXPECT_EQ(loaded, policy.snapshot());  // Failures keep the last loaded list.
  }
  // Inline hot updates keep the loaded file list.
  ASSERT_TRUE(config.atomicallyUpdate(std::string_view("allow_ips = ['10.2.0.1']\nenable = ['rm']"), true));
  EXPECT_TRUE(policy.snapshot()->enabled(false));
  EXPECT_FALSE(policy.snapshot()->allows("10.0.0.1"));
  EXPECT_TRUE(policy.snapshot()->allows("10.2.0.1"));
  EXPECT_TRUE(policy.snapshot()->allows("10.1.0.2"));
  write("allow_ips = []");  // Explicitly revokes every file entry.
  ASSERT_TRUE(policy.reload());
  EXPECT_FALSE(policy.snapshot()->allows("10.1.0.2"));
  EXPECT_TRUE(policy.snapshot()->allows("10.2.0.1"));
}

TEST(RootAccess, FileSettingsAreStartupOnly) {
  RootAccessConfig config;
  EXPECT_TRUE(config.allow_meta_ips());
  EXPECT_EQ(config.reload_interval(), 30_s);
  EXPECT_FALSE(config.set_reload_interval(0_ms));
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("allow_ips_file = '/tmp/x.toml'"), true));
  EXPECT_FALSE(config.atomicallyUpdate(std::string_view("reload_interval = '1s'"), true));
  EXPECT_TRUE(config.allow_ips_file().empty());
  RootAccessPolicy policy(config);
  ASSERT_TRUE(policy.start());  // No file configured: nothing to load.
  EXPECT_FALSE(policy.snapshot()->allows("10.0.0.1"));
}

TEST(RootAccess, MetaIps) {
  RootAccessConfig config;
  ASSERT_TRUE(config.set_reload_interval(20_ms));
  std::atomic<bool> includeMeta{true};
  RootAccessPolicy policy(config, [&] {
    std::vector<std::string> ips{"127.0.0.0/8"};
    if (includeMeta.load()) ips.push_back("10.9.0.1");
    return ips;
  });
  ASSERT_TRUE(policy.start());
  EXPECT_TRUE(policy.snapshot()->allows("127.0.0.1"));
  EXPECT_TRUE(policy.snapshot()->allows("10.9.0.1"));

  auto waitAllows = [&](std::string_view ip, bool allowed) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (policy.snapshot()->allows(ip) != allowed && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return policy.snapshot()->allows(ip) == allowed;
  };

  includeMeta.store(false);
  EXPECT_TRUE(waitAllows("10.9.0.1", false));
  EXPECT_TRUE(policy.snapshot()->allows("127.0.0.1"));

  ASSERT_TRUE(config.atomicallyUpdate(std::string_view("allow_meta_ips = false"), true));
  EXPECT_FALSE(policy.snapshot()->allows("127.0.0.1"));

  ASSERT_TRUE(config.atomicallyUpdate(std::string_view("allow_meta_ips = true"), true));
  EXPECT_TRUE(waitAllows("127.0.0.1", true));
}

TEST(RootAccess, FileFailureStillRefreshesMetaIps) {
  folly::test::TemporaryDirectory directory;
  auto path = (directory.path() / "allow.toml").string();
  RootAccessConfig config;
  ASSERT_TRUE(config.set_allow_ips_file(path));
  std::string metaIp = "10.9.0.1";
  RootAccessPolicy policy(config, [&] { return std::vector<std::string>{metaIp}; });
  std::ofstream(path) << "allow_ips = ['10.1.0.1']";
  ASSERT_TRUE(policy.reload());
  std::ofstream(path) << "[";
  metaIp = "10.9.0.2";
  EXPECT_FALSE(policy.reload());
  EXPECT_TRUE(policy.snapshot()->allows("10.1.0.1"));  // Keeps the last loaded file list.
  EXPECT_FALSE(policy.snapshot()->allows("10.9.0.1"));
  EXPECT_TRUE(policy.snapshot()->allows("10.9.0.2"));
}

TEST(RootAccess, StartAndPeriodicReload) {
  folly::test::TemporaryDirectory directory;
  auto path = (directory.path() / "allow.toml").string();
  RootAccessConfig config;
  ASSERT_TRUE(config.set_reload_interval(20_ms));
  ASSERT_TRUE(config.set_allow_ips_file(path));
  RootAccessPolicy policy(config);
  EXPECT_FALSE(policy.start());  // A configured file must load at startup.
  std::ofstream(path) << "allow_ips = ['10.0.0.1']";
  ASSERT_TRUE(policy.start());
  EXPECT_FALSE(policy.start());  // Started once only.
  EXPECT_TRUE(policy.snapshot()->allows("10.0.0.1"));
  auto replacement = path + ".new";
  std::ofstream(replacement) << "allow_ips = ['10.0.0.2']";
  ASSERT_EQ(std::rename(replacement.c_str(), path.c_str()), 0);
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!policy.snapshot()->allows("10.0.0.2") && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_TRUE(policy.snapshot()->allows("10.0.0.2"));
  EXPECT_FALSE(policy.snapshot()->allows("10.0.0.1"));
}

}  // namespace hf3fs::meta::server
