#include "GidQuery.h"

#include <array>
#include <cerrno>
#include <cstring>
#include <fmt/format.h>
#include <folly/FileUtil.h>
#include <folly/ScopeGuard.h>
#include <folly/String.h>
#include <linux/netlink.h>
#include <memory>
#include <new>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include "GidQueryIoctl.h"
#include "GidQueryNetlink.h"

namespace hf3fs::net {
namespace {

Result<uint32_t> querySysfsType(const ibv_device &device, uint8_t port, int index) {
  auto attributes = fmt::format("{}/ports/{}/gid_attrs", device.ibdev_path, port);
  auto path = fmt::format("{}/types/{}", attributes, index);
  std::string contents;
  if (folly::readFile(path.c_str(), contents)) {
    auto type = folly::trimWhitespace(contents);
    if (type == "RoCE v2") {
      return kGidTypeRoCEv2;
    }
    if (type == "IB/RoCE v1") {
      return uint32_t{1};
    }
    return makeError(RPCCode::kIBOpenPortFailed, fmt::format("unknown GID type '{}' at {}", type, path));
  }

  auto error = errno;
  // Old kernels without gid_attrs only support RoCE v1. A missing individual
  // entry or an unreadable directory must not be mistaken for that case.
  struct stat attr {};
  if (stat(attributes.c_str(), &attr) != 0 && errno == ENOENT) {
    return uint32_t{1};
  }
  return makeError(RPCCode::kIBOpenPortFailed, fmt::format("cannot read GID type at {}, errno {}", path, error));
}

// Fixed IDs from the public Linux RDMA netlink UAPI. Keeping them local
// allows compilation with headers predating the GID ioctl and GET_CHARDEV.
constexpr uint16_t kNldev = 5 << 10;
constexpr uint16_t kGetDevice = 1;
constexpr uint16_t kGetChardev = 15;
constexpr uint16_t kDeviceIndex = 1;
constexpr uint16_t kDeviceName = 2;
constexpr uint16_t kChardevType = 69;
constexpr uint16_t kDriverId = 73;

int systemIoctl(int fd, unsigned long request, void *arg) { return ioctl(fd, request, arg); }

}  // namespace

namespace detail {

GidNetlinkRequest makeGidNetlinkRequest(bool chardev, uint32_t index) noexcept {
  GidNetlinkRequest request{};
  request.header.nlmsg_len = chardev ? sizeof(request) : NLMSG_HDRLEN;
  request.header.nlmsg_type = kNldev | (chardev ? kGetChardev : kGetDevice);
  request.header.nlmsg_flags = NLM_F_REQUEST | (chardev ? 0 : NLM_F_DUMP);
  request.header.nlmsg_seq = 1;
  request.indexAttr = {NLA_HDRLEN + sizeof(uint32_t), kDeviceIndex};
  request.index = index;
  request.typeAttr = {NLA_HDRLEN + sizeof("uverbs"), kChardevType};
  memcpy(request.type, "uverbs", sizeof("uverbs"));
  return request;
}

std::optional<uint32_t> receiveGidNetlinkReply(int fd,
                                               bool chardev,
                                               std::string_view deviceName,
                                               GidRecvmsg recvFn) noexcept {
  struct alignas(nlmsghdr) ReceiveBuffer {
    std::array<char, 65536> data;
  };
  std::unique_ptr<ReceiveBuffer> buffer(new (std::nothrow) ReceiveBuffer);
  if (!buffer) {
    return {};
  }
  std::optional<uint32_t> result;
  while (!result) {
    iovec iov{buffer->data.data(), buffer->data.size()};
    sockaddr_nl sender{};
    msghdr msg{};
    msg.msg_name = &sender;
    msg.msg_namelen = sizeof(sender);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    auto length = recvFn(fd, &msg, 0);
    if (length <= 0 || (msg.msg_flags & MSG_TRUNC) || sender.nl_pid != 0) {
      return {};
    }
    bool valid = false;
    for (auto h = reinterpret_cast<nlmsghdr *>(buffer->data.data()); NLMSG_OK(h, length); h = NLMSG_NEXT(h, length)) {
      valid = true;
      // This also rejects NLMSG_ERROR and a dump ending without a match.
      if ((h->nlmsg_flags & NLM_F_DUMP_INTR) || h->nlmsg_seq != 1 ||
          h->nlmsg_type != (kNldev | (chardev ? kGetChardev : kGetDevice))) {
        return {};
      }
      auto data = static_cast<const char *>(NLMSG_DATA(h));
      size_t remaining = h->nlmsg_len - NLMSG_HDRLEN;
      std::optional<uint32_t> value;
      bool matches = chardev;
      while (remaining >= NLA_HDRLEN) {
        nlattr attr;
        memcpy(&attr, data, sizeof(attr));
        size_t step = NLA_ALIGN(attr.nla_len);
        if (attr.nla_len < NLA_HDRLEN || step > remaining) {
          return {};
        }
        auto payload = data + NLA_HDRLEN;
        size_t size = attr.nla_len - NLA_HDRLEN;
        auto type = attr.nla_type & NLA_TYPE_MASK;
        if (type == (chardev ? kDriverId : kDeviceIndex) && size == sizeof(uint32_t)) {
          uint32_t number;
          memcpy(&number, payload, sizeof(number));
          value = number;
        }
        if (!chardev && type == kDeviceName && size && payload[size - 1] == '\0') {
          matches = std::string_view(payload, size - 1) == deviceName;
        }
        data += step;
        remaining -= step;
      }
      if (remaining) {
        return {};
      }
      if (matches && value) {
        result = value;
        break;
      }
      if (!(h->nlmsg_flags & NLM_F_MULTI)) {
        return {};
      }
    }
    if (!result && (!valid || length != 0)) {
      return {};
    }
  }
  return result;
}

}  // namespace detail

std::optional<uint32_t> queryGidDriverId(std::string_view deviceName) noexcept {
  // Resolve the device index, then its uverbs driver ID using a fresh socket.
  std::optional<uint32_t> result;
  for (bool chardev : {false, true}) {
    auto fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_RDMA);
    if (fd < 0) {
      return {};
    }
    SCOPE_EXIT { close(fd); };
    timeval timeout{1, 0};
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout))) {
      return {};
    }
    auto request = detail::makeGidNetlinkRequest(chardev, result.value_or(0));
    sockaddr_nl kernel{};
    kernel.nl_family = AF_NETLINK;
    if (sendto(fd, &request, request.header.nlmsg_len, 0, reinterpret_cast<sockaddr *>(&kernel), sizeof(kernel)) !=
        request.header.nlmsg_len) {
      return {};
    }
    result = detail::receiveGidNetlinkReply(fd, chardev, deviceName);
    if (!result) {
      return {};
    }
  }
  return result;
}

Result<uint32_t> queryGidType(ibv_context *context,
                              uint8_t port,
                              int index,
                              std::optional<uint32_t> driverId,
                              GidIoctl ioctlFn) {
  if (driverId) {
    detail::GidEntry entry{};
    detail::GidIoctlRequest request{};
    request.length = sizeof(request);
    request.objectId = 0;  // UVERBS_OBJECT_DEVICE
    request.methodId = 6;  // UVERBS_METHOD_QUERY_GID_ENTRY
    request.numAttrs = 4;
    request.driverId = *driverId;
    for (uint16_t i = 0; i < 4; ++i) {
      request.attrs[i].attrId = i;
      request.attrs[i].flags = detail::kMandatory;
    }
    request.attrs[0].len = sizeof(uint64_t);
    request.attrs[0].data = port;
    request.attrs[1].len = sizeof(uint64_t);
    request.attrs[1].data = index;
    request.attrs[2].len = sizeof(uint32_t);  // flags = 0
    request.attrs[3].len = sizeof(entry);
    request.attrs[3].data = reinterpret_cast<uintptr_t>(&entry);
    auto call = ioctlFn ? ioctlFn : systemIoctl;
    errno = 0;
    if (call(context->cmd_fd, detail::kGidIoctlCommand, &request) == 0) {
      return entry.gidType;
    }
    auto error = errno ? errno : EIO;
    if (error == ENODATA) {
      return uint32_t{0};
    }
    XLOGF(WARN,
          "GID type ioctl failed for {}:{} GID[{}], errno {}; trying sysfs",
          context->device->name,
          port,
          index,
          error);
  }
  return querySysfsType(*context->device, port, index);
}

}  // namespace hf3fs::net
