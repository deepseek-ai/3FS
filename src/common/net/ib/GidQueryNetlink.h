#pragma once

#include <cstdint>
#include <linux/netlink.h>
#include <optional>
#include <string_view>
#include <sys/socket.h>

namespace hf3fs::net::detail {

struct GidNetlinkRequest {
  nlmsghdr header;
  nlattr indexAttr;
  uint32_t index;
  nlattr typeAttr;
  char type[8];
};

static_assert(sizeof(GidNetlinkRequest) == NLMSG_HDRLEN + NLA_ALIGN(NLA_HDRLEN + 4) + NLA_ALIGN(NLA_HDRLEN + 7));

using GidRecvmsg = ssize_t (*)(int, msghdr *, int);
GidNetlinkRequest makeGidNetlinkRequest(bool chardev, uint32_t index) noexcept;
std::optional<uint32_t> receiveGidNetlinkReply(int fd,
                                               bool chardev,
                                               std::string_view deviceName,
                                               GidRecvmsg recvFn = ::recvmsg) noexcept;

}  // namespace hf3fs::net::detail
