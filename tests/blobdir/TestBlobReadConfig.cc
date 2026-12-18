#include <gtest/gtest.h>

#include "fuse/UserConfig.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::fuse {
namespace {

TEST(TestBlobReadConfig, SystemKeysReadAndUpdateMountConfig) {
  FuseConfig config;
  config.set_max_uid(8);
  UserConfig userConfig;
  userConfig.init(config);
  const meta::UserInfo alice(meta::Uid(1), meta::Gid(1));
  const meta::UserInfo bob(meta::Uid(2), meta::Gid(2));
  auto check = [&](const char *name, bool defaultValue, auto getter) {
    SCOPED_TRACE(name);
    const auto key = fmt::format("sys.blob_dir.{}", name);
    const auto userKey = fmt::format("usr.blob_dir.{}", name);
    auto initial = userConfig.lookupConfig(key.c_str(), alice);
    ASSERT_OK(initial);
    ASSERT_TRUE(initial->isSymlink());
    EXPECT_EQ(initial->target, defaultValue ? "true" : "false");
    EXPECT_EQ(getter(), defaultValue);
    const auto ino = initial->id;
    for (bool enabled : {false, true, false}) {
      const auto value = enabled ? "true" : "false";
      auto updated = userConfig.setConfig(key.c_str(), value, alice);
      ASSERT_OK(updated);
      EXPECT_EQ(updated->id, ino);
      EXPECT_EQ(getter(), enabled);
      // Both controls are mount-wide, regardless of the requesting UID.
      auto observed = userConfig.lookupConfig(key.c_str(), bob);
      ASSERT_OK(observed);
      EXPECT_EQ(observed->id, ino);
      EXPECT_EQ(observed->target, value);
      auto stat = userConfig.statConfig(ino, alice);
      ASSERT_OK(stat);
      EXPECT_EQ(stat->target, value);
    }
    ASSERT_ERROR(userConfig.lookupConfig(userKey.c_str(), alice), StatusCode::kInvalidArg);
    ASSERT_ERROR(userConfig.setConfig(userKey.c_str(), "true", alice), StatusCode::kInvalidArg);
    auto invalid = userConfig.setConfig(key.c_str(), "invalid-bool", alice);
    ASSERT_TRUE(invalid.hasError());
    EXPECT_FALSE(getter());
  };
  check("revalidate_on_first_read", false, [&] { return config.blob_dir().revalidate_on_first_read(); });
  check("estale_as_enoent", false, [&] { return config.blob_dir().estale_as_enoent(); });
}

}  // namespace
}  // namespace hf3fs::fuse
