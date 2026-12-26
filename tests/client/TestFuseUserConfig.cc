#include <atomic>
#include <gtest/gtest.h>
#include <thread>

#include "fuse/UserConfig.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::test {
namespace {

flat::UserInfo user(uint32_t uid) { return {flat::Uid(uid), flat::Gid(1), ""}; }

TEST(TestFuseUserConfig, MissingAndOutOfRangeUsersUseGlobalConfig) {
  fuse::FuseConfig global;
  ASSERT_OK(global.atomicallyUpdate(std::string_view("max_uid = 31"), false));
  fuse::UserConfig users;
  users.init(global);
  for (auto uid : {0u, 31u, 32u, UINT32_MAX}) {
    EXPECT_EQ(&users.getConfig(user(uid)), &global);
  }
}

TEST(TestFuseUserConfig, OverridesStayIsolatedAcrossGlobalUpdates) {
  fuse::FuseConfig global;
  ASSERT_OK(global.atomicallyUpdate(std::string_view("max_uid = 31"), false));
  fuse::UserConfig users;
  users.init(global);
  ASSERT_OK(users.setConfig("usr.enable_read_cache", "false", user(7)));
  ASSERT_OK(users.setConfig("usr.attr_timeout", "11", user(8)));
  const auto *local = &users.getConfig(user(7));
  EXPECT_NE(local, &global);
  EXPECT_FALSE(local->enable_read_cache());
  EXPECT_TRUE(users.getConfig(user(8)).enable_read_cache());
  ASSERT_OK(global.atomicallyUpdate(std::string_view("attr_timeout = 17"), true));
  EXPECT_DOUBLE_EQ(local->attr_timeout(), 17);
  EXPECT_DOUBLE_EQ(users.getConfig(user(8)).attr_timeout(), 11);
  EXPECT_DOUBLE_EQ(users.getConfig(user(9)).attr_timeout(), 17);
  ASSERT_OK(users.setConfig("usr.enable_read_cache", "true", user(7)));
  EXPECT_EQ(&users.getConfig(user(7)), local);
  EXPECT_TRUE(local->enable_read_cache());
}

TEST(TestFuseUserConfig, GlobalReadonlyCannotBeOverriddenByExistingUserConfig) {
  fuse::FuseConfig global;
  ASSERT_OK(global.atomicallyUpdate(std::string_view("max_uid = 31"), false));
  fuse::UserConfig users;
  users.init(global);

  // A user can prime an explicit false before the administrator flips the
  // cluster-wide switch. The global value remains the lower bound.
  ASSERT_OK(users.setConfig("usr.readonly", "false", user(7)));
  ASSERT_FALSE(users.getConfig(user(7)).readonly());

  ASSERT_OK(global.atomicallyUpdate(std::string_view("readonly = true"), true));
  EXPECT_TRUE(users.getConfig(user(7)).readonly());
  auto observed = users.lookupConfig("usr.readonly", user(7));
  ASSERT_OK(observed);
  EXPECT_EQ(observed->target, "true");
  ASSERT_ERROR(users.setConfig("usr.readonly", "false", user(7)), StatusCode::kInvalidArg);

  // Once the global switch is lifted, the user's original preference applies.
  ASSERT_OK(global.atomicallyUpdate(std::string_view("readonly = false"), true));
  EXPECT_FALSE(users.getConfig(user(7)).readonly());
}

TEST(TestFuseUserConfig, AutoLazyEofFollowsTheMountUnlessTheUserChoosesOtherwise) {
  fuse::FuseConfig global;
  ASSERT_OK(global.atomicallyUpdate(std::string_view("max_uid = 31"), false));
  fuse::UserConfig users;
  users.init(global);
  EXPECT_TRUE(users.getConfig(user(7)).auto_lazy_eof());
  EXPECT_EQ(users.getConfig(user(7)).auto_lazy_eof_min_appends(), 3);
  ASSERT_OK(users.setConfig("usr.auto_lazy_eof", "false", user(7)));
  ASSERT_OK(users.setConfig("usr.auto_lazy_eof_min_appends", "8", user(8)));
  EXPECT_FALSE(users.getConfig(user(7)).auto_lazy_eof());
  EXPECT_TRUE(users.getConfig(user(8)).auto_lazy_eof());
  EXPECT_EQ(users.getConfig(user(8)).auto_lazy_eof_min_appends(), 8);
  // get-conf echoes the value as set-conf received it.
  auto observed = users.lookupConfig("usr.auto_lazy_eof_min_appends", user(8));
  ASSERT_OK(observed);
  EXPECT_EQ(observed->target, "8");

  ASSERT_OK(users.setConfig("usr.auto_lazy_eof", "true", user(8)));
  ASSERT_OK(global.atomicallyUpdate(std::string_view("auto_lazy_eof = false\nauto_lazy_eof_min_appends = 5"), true));
  EXPECT_FALSE(users.getConfig(user(7)).auto_lazy_eof());
  EXPECT_EQ(users.getConfig(user(7)).auto_lazy_eof_min_appends(), 5);
  EXPECT_TRUE(users.getConfig(user(8)).auto_lazy_eof());
  EXPECT_EQ(users.getConfig(user(8)).auto_lazy_eof_min_appends(), 8);
  EXPECT_FALSE(users.getConfig(user(9)).auto_lazy_eof());

  // A streak cannot be shorter than one append, and both are per-user preferences,
  // not mount-wide `sys.` keys.
  ASSERT_ERROR(users.setConfig("usr.auto_lazy_eof_min_appends", "0", user(7)), StatusCode::kConfigInvalidValue);
  EXPECT_EQ(users.getConfig(user(7)).auto_lazy_eof_min_appends(), 5);
  EXPECT_FALSE(global.atomicallyUpdate(std::string_view("auto_lazy_eof_min_appends = 0"), true));
  ASSERT_ERROR(users.setConfig("sys.auto_lazy_eof", "true", user(7)), StatusCode::kInvalidArg);
  ASSERT_ERROR(users.setConfig("sys.auto_lazy_eof_min_appends", "1", user(7)), StatusCode::kInvalidArg);
}

TEST(TestFuseUserConfig, ConcurrentPublicationPreservesReaderReferences) {
  fuse::FuseConfig global;
  ASSERT_OK(global.atomicallyUpdate(std::string_view("max_uid = 31"), false));
  fuse::UserConfig users;
  users.init(global);
  std::atomic<bool> stop = false;
  std::thread reader([&] {
    while (!stop.load()) {
      for (uint32_t uid = 1; uid < 16; ++uid) {
        const auto &config = users.getConfig(user(uid));
        EXPECT_GT(config.attr_timeout(), 0);
      }
    }
  });
  for (uint32_t uid = 1; uid < 16; ++uid) {
    EXPECT_TRUE(users.setConfig("usr.enable_read_cache", "false", user(uid)));
  }
  stop.store(true);
  reader.join();
  for (uint32_t uid = 1; uid < 16; ++uid) {
    EXPECT_FALSE(users.getConfig(user(uid)).enable_read_cache());
  }
}

TEST(TestFuseUserConfig, StopDetachesFromGlobalConfig) {
  auto global = std::make_unique<fuse::FuseConfig>();
  ASSERT_OK(global->atomicallyUpdate(std::string_view("max_uid = 31"), false));
  fuse::UserConfig users;
  users.init(*global);
  ASSERT_OK(users.setConfig("usr.attr_timeout", "11", user(7)));
  users.stop();
  users.stop();
  global.reset();
}

TEST(TestFuseUserConfig, ConcurrentGlobalUpdatesPreserveConfigQueries) {
  fuse::FuseConfig global;
  ASSERT_OK(global.atomicallyUpdate(std::string_view("max_uid = 31"), false));
  fuse::UserConfig users;
  users.init(global);
  ASSERT_OK(users.setConfig("usr.enable_read_cache", "false", user(7)));
  std::atomic<bool> stop = false;
  std::atomic<size_t> reads = 0;
  std::thread reader([&] {
    while (!stop.load()) {
      auto result = users.lookupConfig("usr.enable_read_cache", user(7));
      EXPECT_TRUE(result);
      if (result) EXPECT_EQ(result->target, "false");
      ++reads;
    }
  });
  while (!reads.load()) std::this_thread::yield();
  for (int i = 0; i < 100; ++i) {
    EXPECT_TRUE(global.atomicallyUpdate(std::string_view(i % 2 ? "attr_timeout = 19" : "attr_timeout = 17"), true));
  }
  stop.store(true);
  reader.join();
  EXPECT_DOUBLE_EQ(users.getConfig(user(7)).attr_timeout(), 19);
  EXPECT_FALSE(users.getConfig(user(7)).enable_read_cache());
}

TEST(TestFuseUserConfig, OnlyRootCanChangeSystemKeys) {
  fuse::FuseConfig global;
  ASSERT_OK(global.atomicallyUpdate(std::string_view("max_uid = 31"), false));
  fuse::UserConfig users;
  users.init(global);
  ASSERT_ERROR(users.setConfig("sys.periodic_sync.enable", "false", {flat::Uid(7), flat::Gid(1), ""}),
               MetaCode::kNoPermission);
  ASSERT_OK(users.setConfig("sys.periodic_sync.enable", "false", {flat::Uid(0), flat::Gid(0), ""}));
}

TEST(TestFuseUserConfig, TransmissionLimitCannotBeDoubledRepeatedly) {
  fuse::FuseConfig global;
  ASSERT_OK(global.atomicallyUpdate(std::string_view("max_uid = 31"), false));
  fuse::UserConfig users;
  users.init(global);
  const flat::UserInfo root{flat::Uid(0), flat::Gid(0), ""};
  const char *key = "sys.storage.net_client.rdma_control.max_concurrent_transmission";
  const auto base = global.storage().net_client().rdma_control().max_concurrent_transmission();
  ASSERT_OK(users.setConfig(key, std::to_string(2 * base).c_str(), root));
  ASSERT_ERROR(users.setConfig(key, std::to_string(4 * base).c_str(), root), StatusCode::kInvalidArg);
}

}  // namespace
}  // namespace hf3fs::test
