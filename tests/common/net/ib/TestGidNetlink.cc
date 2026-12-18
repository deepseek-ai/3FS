#include <cerrno>
#include <cstring>
#include <gtest/gtest.h>
#include <vector>

#include "common/net/ib/GidQueryNetlink.h"

namespace hf3fs::net::detail {
namespace {

class TestGidNetlink : public ::testing::Test {
 protected:
  using Bytes = std::vector<char>;

  void SetUp() override {
    replies.clear();
    next = 0;
    sender = 0;
    flags = 0;
    receiveError = EAGAIN;
  }

  static void attribute(Bytes &bytes, uint16_t type, const void *data, size_t size) {
    auto offset = bytes.size();
    nlattr attr{static_cast<uint16_t>(NLA_HDRLEN + size), type};
    bytes.resize(offset + NLA_ALIGN(attr.nla_len));
    memcpy(bytes.data() + offset, &attr, sizeof(attr));
    memcpy(bytes.data() + offset + NLA_HDRLEN, data, size);
  }

  static Bytes reply(bool chardev, const char *name, std::optional<uint32_t> value) {
    Bytes bytes(NLMSG_HDRLEN);
    if (name) {
      attribute(bytes, 2, name, strlen(name) + 1);
    }
    if (value) {
      attribute(bytes, chardev ? 73 : 1, &*value, sizeof(*value));
    }
    nlmsghdr header{};
    header.nlmsg_len = bytes.size();
    header.nlmsg_type = (5 << 10) | (chardev ? 15 : 1);
    header.nlmsg_flags = chardev ? 0 : NLM_F_MULTI;
    header.nlmsg_seq = 1;
    memcpy(bytes.data(), &header, sizeof(header));
    return bytes;
  }

  static ssize_t receive(int fd, msghdr *msg, int) {
    EXPECT_EQ(fd, -1);
    if (next == replies.size()) {
      errno = receiveError;
      return -1;
    }
    auto &bytes = replies[next++];
    if (bytes.size() > msg->msg_iov[0].iov_len) {
      return -1;
    }
    memcpy(msg->msg_iov[0].iov_base, bytes.data(), bytes.size());
    static_cast<sockaddr_nl *>(msg->msg_name)->nl_pid = sender;
    msg->msg_flags = flags;
    return bytes.size();
  }

  static std::optional<uint32_t> query(bool chardev = false) {
    return receiveGidNetlinkReply(-1, chardev, "mlx5_1", receive);
  }

  inline static std::vector<Bytes> replies;
  inline static size_t next = 0;
  inline static uint32_t sender = 0;
  inline static int flags = 0;
  inline static int receiveError = EAGAIN;
};

TEST_F(TestGidNetlink, RequestsUsePublicUapi) {
  auto request = makeGidNetlinkRequest(false, 0);
  EXPECT_EQ(request.header.nlmsg_len, NLMSG_HDRLEN);
  EXPECT_EQ(request.header.nlmsg_type, (5 << 10) | 1);
  EXPECT_EQ(request.header.nlmsg_flags, NLM_F_REQUEST | NLM_F_DUMP);
  EXPECT_EQ(request.header.nlmsg_seq, 1);
  request = makeGidNetlinkRequest(true, 42);
  EXPECT_EQ(request.header.nlmsg_len, 36);
  EXPECT_EQ(request.header.nlmsg_type, (5 << 10) | 15);
  EXPECT_EQ(request.header.nlmsg_flags, NLM_F_REQUEST);
  EXPECT_EQ(request.indexAttr.nla_type, 1);
  EXPECT_EQ(request.indexAttr.nla_len, 8);
  EXPECT_EQ(request.index, 42);
  EXPECT_EQ(request.typeAttr.nla_type, 69);
  EXPECT_EQ(request.typeAttr.nla_len, 11);
  EXPECT_STREQ(request.type, "uverbs");
}

TEST_F(TestGidNetlink, FindsDeviceInMultipleMessages) {
  auto bytes = reply(false, "mlx5_0", 0);
  auto matching = reply(false, "mlx5_1", 42);
  bytes.insert(bytes.end(), matching.begin(), matching.end());
  replies = {bytes};
  EXPECT_EQ(query(), 42);
  EXPECT_EQ(next, 1);
}

TEST_F(TestGidNetlink, FindsDeviceAcrossDatagrams) {
  replies = {reply(false, "mlx5_0", 0), reply(false, "mlx5_1", 42)};
  EXPECT_EQ(query(), 42);
  EXPECT_EQ(next, 2);
}

TEST_F(TestGidNetlink, RequiresBothDeviceNameAndIndex) {
  replies = {reply(false, nullptr, 42), reply(false, "mlx5_1", {}), reply(false, "mlx5_2", 3)};
  EXPECT_FALSE(query());
}

TEST_F(TestGidNetlink, DriverIdZeroIsValidButMissingIsNot) {
  replies = {reply(true, nullptr, 0)};
  EXPECT_EQ(query(true), 0);
  next = 0;
  replies = {reply(true, nullptr, {})};
  EXPECT_FALSE(query(true));
}

TEST_F(TestGidNetlink, KernelErrorAndDumpEndReturnNoValue) {
  for (auto type : {NLMSG_ERROR, NLMSG_DONE}) {
    nlmsghdr header{};
    header.nlmsg_len = NLMSG_HDRLEN;
    header.nlmsg_type = type;
    header.nlmsg_seq = 1;
    Bytes bytes(NLMSG_HDRLEN);
    memcpy(bytes.data(), &header, sizeof(header));
    next = 0;
    replies = {bytes};
    EXPECT_FALSE(query(true));
  }
}

TEST_F(TestGidNetlink, TimeoutAndReceiveErrorReturnNoValue) {
  for (int error : {EAGAIN, EINTR, EIO, EPERM}) {
    receiveError = error;
    EXPECT_FALSE(query(true));
  }
}

TEST_F(TestGidNetlink, RejectsTruncatedOrNonKernelReplies) {
  replies = {reply(true, nullptr, 1)};
  flags = MSG_TRUNC;
  EXPECT_FALSE(query(true));
  next = 0;
  flags = 0;
  sender = 123;
  EXPECT_FALSE(query(true));
}

TEST_F(TestGidNetlink, RejectsMalformedHeadersAndAttributes) {
  auto good = reply(true, nullptr, 1);
  auto shortHeader = Bytes(3);
  auto shortAttr = good;
  nlattr invalid{2, 73};
  memcpy(shortAttr.data() + NLMSG_HDRLEN, &invalid, sizeof(invalid));
  auto longAttr = good;
  invalid.nla_len = 100;
  memcpy(longAttr.data() + NLMSG_HDRLEN, &invalid, sizeof(invalid));
  for (auto &bytes : {shortHeader, shortAttr, longAttr}) {
    replies = {bytes};
    next = 0;
    EXPECT_FALSE(query(true));
  }
}

TEST_F(TestGidNetlink, RejectsWrongSequenceAndInterruptedDump) {
  for (bool interrupted : {false, true}) {
    auto bytes = reply(true, nullptr, 1);
    nlmsghdr header;
    memcpy(&header, bytes.data(), sizeof(header));
    header.nlmsg_seq = interrupted ? 1 : 2;
    header.nlmsg_flags = interrupted ? NLM_F_DUMP_INTR : 0;
    memcpy(bytes.data(), &header, sizeof(header));
    replies = {bytes};
    next = 0;
    EXPECT_FALSE(query(true));
  }
}

}  // namespace
}  // namespace hf3fs::net::detail
