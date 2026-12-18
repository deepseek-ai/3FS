#include <gtest/gtest.h>

#include "fuse/FuseBuildInfo.h"
#include "fuse/FuseOps.h"
#include "fuse/UserConfig.h"

#ifndef FUSE_READ_ONLY
#error "test_fuse_ro must be compiled with FUSE_READ_ONLY"
#endif

namespace hf3fs::test {

TEST(TestFuseReadOnly, MutationCallbacksStayUnregistered) {
  const auto &ops = fuse::getFuseOps();

  EXPECT_EQ(ops.setattr, nullptr);
  EXPECT_EQ(ops.mknod, nullptr);
  EXPECT_EQ(ops.mkdir, nullptr);
  EXPECT_EQ(ops.rmdir, nullptr);
  EXPECT_EQ(ops.rename, nullptr);
  EXPECT_EQ(ops.link, nullptr);
  EXPECT_EQ(ops.setxattr, nullptr);
  EXPECT_EQ(ops.removexattr, nullptr);
  EXPECT_EQ(ops.create, nullptr);

  // The read-only build retains only the command/observation entry points.
  EXPECT_NE(ops.write, nullptr);
  EXPECT_NE(ops.symlink, nullptr);
  EXPECT_NE(ops.unlink, nullptr);
  EXPECT_NE(ops.ioctl, nullptr);
}

TEST(TestFuseReadOnly, BuildMetadataMatchesCompileMode) {
  EXPECT_EQ(fuse::fuseBuildMode(), "readonly");
  EXPECT_NE(fuse::fuseBuildMetadata().find("HF3FS_FUSE_BUILD_V1\nkind=fuse\nmode=readonly\n"), std::string_view::npos);
}

TEST(TestFuseReadOnly, EffectivePolicyIsAlwaysReadonly) {
  fuse::UserConfig config;
  EXPECT_TRUE(config.readonly(meta::UserInfo{}));
}

}  // namespace hf3fs::test
