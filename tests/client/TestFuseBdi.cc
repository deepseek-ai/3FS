#include <folly/FileUtil.h>
#include <folly/experimental/TestUtil.h>
#include <gtest/gtest.h>
#include <sys/stat.h>

#include "fuse/FuseBdi.h"

namespace hf3fs::test {
namespace {

using fuse::findMountDevice;
using fuse::setBdiMinDirtyBytes;

constexpr std::string_view kMountinfo =
    "22 1 259:2 / / rw,relatime shared:1 - ext4 /dev/nvme0n1p2 rw\n"
    "30 22 0:805 / /mnt/a rw,nosuid,nodev,relatime shared:2 - fuse.hf3fs hf3fs.example rw,user_id=0\n"
    "31 22 0:806 / /mnt/with\\040space rw,relatime shared:3 - fuse.hf3fs hf3fs.x rw\n"
    "32 30 0:918 / /mnt/a rw,relatime shared:4 - fuse.hf3fs hf3fs.example rw,user_id=0\n";

TEST(TestFuseBdi, FindMountDevice) {
  // the later mount on the same path is the visible one
  EXPECT_EQ(findMountDevice(kMountinfo, "/mnt/a"), "0:918");
  EXPECT_EQ(findMountDevice(kMountinfo, "/mnt/with space"), "0:806");
  EXPECT_EQ(findMountDevice(kMountinfo, "/"), "259:2");
  EXPECT_EQ(findMountDevice(kMountinfo, "/mnt"), std::nullopt);
  EXPECT_EQ(findMountDevice("", "/mnt/a"), std::nullopt);
  EXPECT_EQ(findMountDevice("garbage\n", "/mnt/a"), std::nullopt);
}

class TestFuseBdiSysfs : public ::testing::Test {
 protected:
  void SetUp() override {
    mountinfo_ = (dir_.path() / "mountinfo").string();
    ASSERT_TRUE(folly::writeFile(std::string(kMountinfo), mountinfo_.c_str()));
    bdi_ = (dir_.path() / "bdi").string();
    ASSERT_EQ(::mkdir(bdi_.c_str(), 0755), 0);
    ASSERT_EQ(::mkdir((bdi_ + "/0:918").c_str(), 0755), 0);
    minBytes_ = bdi_ + "/0:918/min_bytes";
    ASSERT_TRUE(folly::writeFile(std::string("0\n"), minBytes_.c_str()));
  }

  std::string readMin() {
    std::string s;
    EXPECT_TRUE(folly::readFile(minBytes_.c_str(), s));
    return s;
  }

  folly::test::TemporaryDirectory dir_;
  std::string mountinfo_;
  std::string bdi_;
  std::string minBytes_;
};

TEST_F(TestFuseBdiSysfs, WritesMinBytes) {
  setBdiMinDirtyBytes("/mnt/a", 256ull << 20, mountinfo_, bdi_);
  EXPECT_EQ(readMin(), std::to_string(256ull << 20));
}

TEST_F(TestFuseBdiSysfs, ClampsToMaxBytes) {
  ASSERT_TRUE(folly::writeFile(std::string("1048576\n"), (bdi_ + "/0:918/max_bytes").c_str()));
  setBdiMinDirtyBytes("/mnt/a", 256ull << 20, mountinfo_, bdi_);
  EXPECT_EQ(readMin(), "524288");
}

TEST_F(TestFuseBdiSysfs, ZeroKeepsKernelDefault) {
  setBdiMinDirtyBytes("/mnt/a", 0, mountinfo_, bdi_);
  EXPECT_EQ(readMin(), "0\n");
}

TEST_F(TestFuseBdiSysfs, FailuresAreNotFatal) {
  // mount missing from mountinfo, mountinfo unreadable, BDI without min_bytes (old kernel)
  setBdiMinDirtyBytes("/mnt/missing", 1 << 20, mountinfo_, bdi_);
  setBdiMinDirtyBytes("/mnt/a", 1 << 20, mountinfo_ + ".absent", bdi_);
  setBdiMinDirtyBytes("/mnt/with space", 1 << 20, mountinfo_, bdi_);
  EXPECT_EQ(readMin(), "0\n");

  // no write permission (root bypasses file modes, so only check when unprivileged)
  if (::geteuid() != 0) {
    ASSERT_EQ(::chmod(minBytes_.c_str(), 0444), 0);
    setBdiMinDirtyBytes("/mnt/a", 1 << 20, mountinfo_, bdi_);
    EXPECT_EQ(readMin(), "0\n");
  }
}

}  // namespace
}  // namespace hf3fs::test
