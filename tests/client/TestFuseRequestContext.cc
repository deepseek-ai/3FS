#include <gtest/gtest.h>
#include <initializer_list>
#include <string>
#include <string_view>

#include "fuse/FuseRequestContext.h"

namespace hf3fs::test {
namespace {
auto environment(const char *uid, const char *gid) {
  return [=](const char *name) { return std::string_view(name) == "HF3FS_MAP_TO_UID" ? uid : gid; };
}

TEST(TestFuseRequestContext, UnsetUidDisablesMappingWithoutReadingGid) {
  fuse::RootUserMapping mapping;
  ASSERT_TRUE(mapping.init([](const char *name) -> const char * {
    EXPECT_STREQ(name, "HF3FS_MAP_TO_UID");
    return nullptr;
  }));
  auto ctx = mapping.map(fuse_ctx{});
  EXPECT_EQ(ctx.uid, 0);
  EXPECT_EQ(ctx.gid, 0);
  EXPECT_FALSE(mapping.isMappedIdentity(0, 0));
}

TEST(TestFuseRequestContext, GidAloneDoesNotEnableMapping) {
  fuse::RootUserMapping mapping;
  ASSERT_TRUE(mapping.init(environment(nullptr, "2002")));
  auto ctx = mapping.map(fuse_ctx{});
  EXPECT_EQ(ctx.uid, 0);
  EXPECT_EQ(ctx.gid, 0);
  EXPECT_FALSE(mapping.isMappedIdentity(0, 0));
}

TEST(TestFuseRequestContext, MapsOnlyRootPairAndPreservesProcessContext) {
  fuse::RootUserMapping mapping;
  ASSERT_TRUE(mapping.init(environment("1001", "2002")));
  for (auto uid : {0u, 1001u}) {
    for (auto gid : {0u, 2002u}) {
      fuse_ctx original{};
      original.uid = uid;
      original.gid = gid;
      original.pid = 12345;
      original.umask = 0027;
      const auto ctx = mapping.map(original);
      EXPECT_EQ(ctx.uid, uid == 0 && gid == 0 ? 1001u : uid);
      EXPECT_EQ(ctx.gid, uid == 0 && gid == 0 ? 2002u : gid);
      EXPECT_EQ(ctx.pid, original.pid);
      EXPECT_EQ(ctx.umask, original.umask);
      EXPECT_EQ(original.uid, uid);
      EXPECT_EQ(original.gid, gid);
    }
  }
  EXPECT_TRUE(mapping.isMappedIdentity(1001, 2002));
  EXPECT_FALSE(mapping.isMappedIdentity(1001, 0));
  EXPECT_FALSE(mapping.isMappedIdentity(0, 2002));
}

TEST(TestFuseRequestContext, RequiresGidWhenUidIsSet) {
  fuse::RootUserMapping mapping;
  auto result = mapping.init(environment("1001", nullptr));
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().code(), StatusCode::kInvalidArg);
  EXPECT_NE(result.error().message().find("HF3FS_MAP_TO_GID"), std::string::npos);
}

TEST(TestFuseRequestContext, RejectsInvalidIds) {
  for (const char *value :
       std::initializer_list<const char *>{"", "-1", "+1", " 1", "1 ", "1x", "0x10", "4294967295", "4294967296"}) {
    SCOPED_TRACE(value);
    fuse::RootUserMapping mapping;
    auto uid = mapping.init(environment(value, "2002"));
    ASSERT_FALSE(uid);
    EXPECT_EQ(uid.error().code(), StatusCode::kInvalidArg);
    EXPECT_NE(uid.error().message().find("HF3FS_MAP_TO_UID"), std::string::npos);
    auto gid = mapping.init(environment("1001", value));
    ASSERT_FALSE(gid);
    EXPECT_EQ(gid.error().code(), StatusCode::kInvalidArg);
    EXPECT_NE(gid.error().message().find("HF3FS_MAP_TO_GID"), std::string::npos);
  }
}

TEST(TestFuseRequestContext, AcceptsBoundaryIdsAndSnapshotsEnvironment) {
  fuse::RootUserMapping mapping;
  std::string uid = "0";
  std::string gid = "4294967294";
  ASSERT_TRUE(mapping.init(
      [&](const char *name) { return std::string_view(name) == "HF3FS_MAP_TO_UID" ? uid.c_str() : gid.c_str(); }));
  uid = "1001";
  gid = "2002";
  auto ctx = mapping.map(fuse_ctx{});
  EXPECT_EQ(ctx.uid, 0);
  EXPECT_EQ(ctx.gid, 4294967294u);
}
}  // namespace
}  // namespace hf3fs::test
