#include "lib/common/GdrSocket.h"

#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace hf3fs::lib::gdr {

int sendSeqPacket(int sockFd, const void *data, size_t len, int attachFd) {
  if (sockFd < 0 || (data == nullptr && len > 0)) {
    return -EINVAL;
  }

  struct iovec iov{};
  iov.iov_base = const_cast<void *>(data);
  iov.iov_len = len;

  struct msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;

  alignas(struct cmsghdr) char cbuf[CMSG_SPACE(sizeof(int))] = {};
  if (attachFd >= 0) {
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    std::memcpy(CMSG_DATA(cmsg), &attachFd, sizeof(int));
    msg.msg_controllen = CMSG_SPACE(sizeof(int));
  }

  int flags = 0;
#ifdef MSG_NOSIGNAL
  flags |= MSG_NOSIGNAL;
#endif

  ssize_t n = 0;
  do {
    n = ::sendmsg(sockFd, &msg, flags);
  } while (n < 0 && errno == EINTR);

  if (n < 0) {
    return -errno;
  }
  if (static_cast<size_t>(n) != len) {
    return -EIO;
  }
  return 0;
}

int recvSeqPacket(int sockFd, void *buf, size_t bufLen, size_t *outLen, int *outFd) {
  if (outLen != nullptr) {
    *outLen = 0;
  }
  if (outFd != nullptr) {
    *outFd = -1;
  }
  if (sockFd < 0 || (buf == nullptr && bufLen > 0)) {
    return -EINVAL;
  }

  struct iovec iov{};
  iov.iov_base = buf;
  iov.iov_len = bufLen;

  alignas(struct cmsghdr) char cbuf[CMSG_SPACE(sizeof(int) * 16)] = {};

  struct msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = cbuf;
  msg.msg_controllen = sizeof(cbuf);

  int flags = 0;
#ifdef MSG_CMSG_CLOEXEC
  flags |= MSG_CMSG_CLOEXEC;
#endif

  ssize_t n = 0;
  do {
    n = ::recvmsg(sockFd, &msg, flags);
  } while (n < 0 && errno == EINTR);

  if (n < 0) {
    return -errno;
  }

  // Always parse and drain SCM_RIGHTS so no received file descriptors can leak.
  ScopedFd receivedFd;
  for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
    if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
      if (cmsg->cmsg_len >= CMSG_LEN(0)) {
        size_t dataLen = static_cast<size_t>(cmsg->cmsg_len - CMSG_LEN(0));
        size_t fdCount = dataLen / sizeof(int);
        const auto *fdData = reinterpret_cast<const unsigned char *>(CMSG_DATA(cmsg));
        for (size_t i = 0; i < fdCount; ++i) {
          int fd = -1;
          std::memcpy(&fd, fdData + i * sizeof(int), sizeof(int));
          if (fd < 0) {
            continue;
          }
#ifndef MSG_CMSG_CLOEXEC
          (void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
#endif
          if (outFd != nullptr && !receivedFd.valid()) {
            receivedFd.reset(fd);
          } else {
            ::close(fd);
          }
        }
      }
    }
  }

  if (n == 0) {
    return -ECONNRESET;
  }
  if ((msg.msg_flags & MSG_TRUNC) != 0 || (msg.msg_flags & MSG_CTRUNC) != 0) {
    return -EMSGSIZE;
  }

  if (outLen != nullptr) {
    *outLen = static_cast<size_t>(n);
  }
  if (outFd != nullptr) {
    *outFd = receivedFd.release();
  }
  return 0;
}

int connectSeqPacket(const std::string &sockPath) {
  if (sockPath.empty()) {
    return -EINVAL;
  }

  struct sockaddr_un addr{};
  if (sockPath.size() >= sizeof(addr.sun_path)) {
    return -ENAMETOOLONG;
  }
  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, sockPath.data(), sockPath.size());
  addr.sun_path[sockPath.size()] = '\0';

  int type = SOCK_SEQPACKET;
#ifdef SOCK_CLOEXEC
  type |= SOCK_CLOEXEC;
#endif
  ScopedFd fd(::socket(AF_UNIX, type, 0));
  if (!fd.valid()) {
    return -errno;
  }
#ifndef SOCK_CLOEXEC
  if (::fcntl(fd.get(), F_SETFD, FD_CLOEXEC) < 0) {
    return -errno;
  }
#endif

  socklen_t addrLen = static_cast<socklen_t>(offsetof(struct sockaddr_un, sun_path) + sockPath.size() + 1);
  int rc = 0;
  do {
    rc = ::connect(fd.get(), reinterpret_cast<const struct sockaddr *>(&addr), addrLen);
  } while (rc < 0 && errno == EINTR);

  if (rc < 0 && errno != EISCONN) {
    return -errno;
  }
  return fd.release();
}

std::string discoverGdrSockPath(const std::string &mountPoint) {
  if (const char *envPath = std::getenv("HF3FS_GDR_SOCK_PATH"); envPath != nullptr && envPath[0] != '\0') {
    return std::string(envPath);
  }
  if (mountPoint.empty()) {
    return {};
  }

  std::string linkPath = mountPoint;
  while (linkPath.size() > 1 && linkPath.back() == '/') {
    linkPath.pop_back();
  }
  if (linkPath == "/") {
    linkPath = "/3fs-virt/gdr-sock";
  } else {
    linkPath += "/3fs-virt/gdr-sock";
  }

  char buf[PATH_MAX];
  ssize_t n = ::readlink(linkPath.c_str(), buf, sizeof(buf) - 1);
  if (n <= 0 || static_cast<size_t>(n) >= sizeof(buf)) {
    return {};
  }
  return std::string(buf, static_cast<size_t>(n));
}

}  // namespace hf3fs::lib::gdr
