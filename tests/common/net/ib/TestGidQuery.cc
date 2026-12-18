#include <cerrno>
#include <cstring>
#include <folly/FileUtil.h>
#include <folly/experimental/TestUtil.h>
#include <gtest/gtest.h>

#include "common/net/ib/GidQuery.h"
#include "common/net/ib/GidQueryIoctl.h"

namespace hf3fs::net {
namespace {

class TestGidQuery : public ::testing::Test {
 protected:
  void SetUp() override {
    context.device = &device;
    context.cmd_fd = -1;
    calls = 0;
    ioctlError = ENOTTY;
    auto path = root.path().string();
    ASSERT_LT(path.size(), sizeof(device.ibdev_path));
    memcpy(device.ibdev_path, path.c_str(), path.size() + 1);
    folly::fs::create_directories(root.path() / "ports/1/gid_attrs/types");
  }

  void write(folly::StringPiece type) {
    ASSERT_TRUE(folly::writeFile(type, (root.path() / "ports/1/gid_attrs/types/3").c_str()));
  }

  static int fakeIoctl(int fd, unsigned long command, void *buffer) {
    ++calls;
    EXPECT_EQ(fd, -1);
    EXPECT_EQ(command, detail::kGidIoctlCommand);
    auto request = static_cast<detail::GidIoctlRequest *>(buffer);
    EXPECT_EQ(request->length, 88);
    EXPECT_EQ(request->objectId, 0);
    EXPECT_EQ(request->methodId, 6);
    EXPECT_EQ(request->driverId, 1);
    EXPECT_EQ(request->numAttrs, 4);
    EXPECT_EQ(request->attrs[0].data, 1);
    EXPECT_EQ(request->attrs[1].data, 3);
    EXPECT_EQ(request->attrs[2].data, 0);
    EXPECT_EQ(request->attrs[0].len, 8);
    EXPECT_EQ(request->attrs[1].len, 8);
    EXPECT_EQ(request->attrs[2].len, 4);
    EXPECT_EQ(request->attrs[3].len, sizeof(detail::GidEntry));
    for (int i = 0; i < 4; ++i) {
      EXPECT_EQ(request->attrs[i].attrId, i);
      EXPECT_EQ(request->attrs[i].flags, detail::kMandatory);
    }
    auto entry = reinterpret_cast<detail::GidEntry *>(request->attrs[3].data);
    entry->gidType = kGidTypeRoCEv2;
    errno = ioctlError;
    return ioctlError ? -1 : 0;
  }

  Result<uint32_t> query() { return queryGidType(&context, 1, 3, 1, fakeIoctl); }

  inline static int calls = 0;
  inline static int ioctlError = 0;
  ibv_context context{};

  folly::test::TemporaryDirectory root;
  ibv_device device{};
};

TEST_F(TestGidQuery, IoctlWorksWithoutSysfs) {
  folly::fs::remove_all(root.path() / "ports");
  ioctlError = 0;
  auto result = query();
  ASSERT_TRUE(result);
  EXPECT_EQ(*result, kGidTypeRoCEv2);
  EXPECT_EQ(calls, 1);
}

TEST_F(TestGidQuery, IoctlEmptySlotDoesNotReadSysfs) {
  write("RoCE v2\n");
  ioctlError = ENODATA;
  auto result = query();
  ASSERT_TRUE(result);
  EXPECT_EQ(*result, 0);
}

TEST_F(TestGidQuery, IoctlErrorsFallBackWithoutCachingFailure) {
  write("IB/RoCE v1\n");
  for (int error : {ENOTTY, EPROTONOSUPPORT, EOPNOTSUPP, EINVAL, EIO, EPERM, EINTR}) {
    ioctlError = error;
    auto result = query();
    ASSERT_TRUE(result);
    EXPECT_EQ(*result, 1);  // Discard the failed ioctl response.
  }
  ioctlError = 0;
  auto result = query();
  ASSERT_TRUE(result);
  EXPECT_EQ(*result, kGidTypeRoCEv2);
  EXPECT_EQ(calls, 8);
}

TEST_F(TestGidQuery, MissingDriverIdUsesSysfsWithoutIoctl) {
  write("RoCE v2\n");
  auto result = queryGidType(&context, 1, 3, {}, fakeIoctl);
  ASSERT_TRUE(result);
  EXPECT_EQ(*result, kGidTypeRoCEv2);
  EXPECT_EQ(calls, 0);
}

TEST_F(TestGidQuery, RoCEv2) {
  write("RoCE v2\n");
  auto result = query();
  ASSERT_TRUE(result);
  EXPECT_EQ(*result, kGidTypeRoCEv2);
}

TEST_F(TestGidQuery, RoCEv1) {
  write("IB/RoCE v1\n");
  auto result = query();
  ASSERT_TRUE(result);
  EXPECT_EQ(*result, 1);
}

TEST_F(TestGidQuery, MissingAttributesUsesLegacyType) {
  folly::fs::remove_all(root.path() / "ports/1/gid_attrs");
  auto result = query();
  ASSERT_TRUE(result);
  EXPECT_EQ(*result, 1);
}

TEST_F(TestGidQuery, MissingEntryIsAnError) {
  auto result = query();
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().code(), RPCCode::kIBOpenPortFailed);
  EXPECT_NE(result.error().message().find("gid_attrs/types/3"), std::string_view::npos);
}

TEST_F(TestGidQuery, UnknownOrEmptyTypeIsAnError) {
  for (auto type : {"unknown\n", "", "RoCE v2\nextra\n"}) {
    write(type);
    auto result = query();
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), RPCCode::kIBOpenPortFailed);
    EXPECT_NE(result.error().message().find("unknown GID type"), std::string_view::npos);
  }
}

TEST_F(TestGidQuery, UnreadableTypeIsAnError) {
  folly::fs::create_directory(root.path() / "ports/1/gid_attrs/types/3");
  EXPECT_FALSE(query());
}

}  // namespace
}  // namespace hf3fs::net
