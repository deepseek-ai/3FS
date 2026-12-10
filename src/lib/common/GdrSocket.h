#pragma once

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <unistd.h>
#include <utility>

#include "lib/common/GdrProtocol.h"

namespace hf3fs::lib::gdr {

class ScopedFd {
 public:
  explicit ScopedFd(int fd = -1) noexcept
      : fd_(fd) {}

  ~ScopedFd() { reset(); }

  ScopedFd(const ScopedFd &) = delete;
  ScopedFd &operator=(const ScopedFd &) = delete;

  ScopedFd(ScopedFd &&other) noexcept
      : fd_(std::exchange(other.fd_, -1)) {}

  ScopedFd &operator=(ScopedFd &&other) noexcept {
    if (this != &other) {
      reset(other.release());
    }
    return *this;
  }

  int get() const noexcept { return fd_; }
  bool valid() const noexcept { return fd_ >= 0; }
  explicit operator bool() const noexcept { return valid(); }

  int release() noexcept { return std::exchange(fd_, -1); }

  void reset(int fd = -1) noexcept {
    if (fd_ >= 0) {
      ::close(fd_);
    }
    fd_ = fd;
  }

 private:
  int fd_ = -1;
};

// Send one SEQPACKET datagram, optionally attaching one file descriptor via SCM_RIGHTS.
// Returns 0 on success or -errno on error.
int sendSeqPacket(int sockFd, const void *data, size_t len, int attachFd = -1);

// Receive one SEQPACKET datagram, optionally extracting one attached fd via SCM_RIGHTS.
// Any extra or unwanted received fds are closed cleanly.
// Returns 0 on packet received, -ECONNRESET on EOF (n == 0), or -errno on error.
int recvSeqPacket(int sockFd, void *buf, size_t bufLen, size_t *outLen, int *outFd = nullptr);

// Create and connect a SOCK_SEQPACKET | SOCK_CLOEXEC Unix domain socket.
// Returns connected fd >= 0 on success or -errno on error.
int connectSeqPacket(const std::string &sockPath);

// Discover the FUSE GDR UDS socket path: checks HF3FS_GDR_SOCK_PATH env var first,
// otherwise readlink("<mountPoint>/3fs-virt/gdr-sock"). Returns empty string if unavailable.
std::string discoverGdrSockPath(const std::string &mountPoint);

// Send one framed message (MsgHeader + Body) as a single SEQPACKET datagram.
template <typename Body>
int sendFrame(int sockFd, Op op, const Body &body, int attachFd = -1) {
  uint8_t pkt[sizeof(MsgHeader) + sizeof(Body)];
  MsgHeader hdr{};
  hdr.op = static_cast<uint16_t>(op);
  hdr.payloadSize = sizeof(Body);
  std::memcpy(pkt, &hdr, sizeof(hdr));
  std::memcpy(pkt + sizeof(hdr), &body, sizeof(Body));
  return sendSeqPacket(sockFd, pkt, sizeof(pkt), attachFd);
}

// Receive one framed message and validate magic/version/op/size. Returns 0, -EPROTO, or -errno.
template <typename Body>
int recvFrame(int sockFd, Op expectedOp, Body *body) {
  uint8_t pkt[sizeof(MsgHeader) + sizeof(Body)];
  size_t len = 0;
  if (int rc = recvSeqPacket(sockFd, pkt, sizeof(pkt), &len); rc < 0) {
    return rc;
  }
  MsgHeader hdr{};
  std::memcpy(&hdr, pkt, sizeof(hdr));
  if (len != sizeof(pkt) || hdr.magic != kProtocolMagic || hdr.version != kProtocolVersion ||
      hdr.op != static_cast<uint16_t>(expectedOp) || hdr.payloadSize != sizeof(Body)) {
    return -EPROTO;
  }
  std::memcpy(body, pkt + sizeof(hdr), sizeof(Body));
  return 0;
}

}  // namespace hf3fs::lib::gdr
