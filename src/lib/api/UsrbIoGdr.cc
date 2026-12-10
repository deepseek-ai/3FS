/**
 * GPU Direct RDMA (GDR) client API via Linux DMA-BUF over UDS.
 *
 * The application exports a 64 KiB outward-aligned dma-buf FD (CudaDriverLoader), passes it to the
 * FUSE daemon over an AF_UNIX SOCK_SEQPACKET socket via SCM_RIGHTS and closes its local copy right
 * after sending. FUSE registers the RDMA MR and drains in-flight I/Os synchronously on unregister.
 */

#include <cerrno>
#include <cstring>
#include <folly/logging/xlog.h>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <unistd.h>
#include <unordered_map>

#include "lib/api/CudaDriverLoader.h"
#include "lib/api/UsrbIoGdrInternal.h"
#include "lib/api/hf3fs_usrbio.h"
#include "lib/common/GdrSocket.h"

namespace {

namespace gdr = hf3fs::lib::gdr;
using hf3fs::lib::api::CudaDriverLoader;

static_assert(HF3FS_IOV_REG_ALLOW_RELAXED_ORDERING == gdr::kRegFlagAllowRelaxedOrdering);
static_assert(sizeof(hf3fs_iov::id) == sizeof(gdr::RegisterRsp::iovId));
static_assert(sizeof(hf3fs_iov::id) == sizeof(gdr::UnregisterReq::iovId));

int negErrno(int32_t errNo) { return errNo > 0 ? -errNo : errNo; }

bool isBrokenPipe(int rc) {
  return rc == -EPIPE || rc == -ECONNRESET || rc == -ENOTCONN || rc == -EBADF || rc == -ESHUTDOWN;
}

// Persistent per-mount connection to the FUSE GDR socket; one request/response at a time.
class Connection {
 public:
  explicit Connection(std::string mountPoint)
      : mountPoint_(std::move(mountPoint)) {}

  // reconnect=true (probe/register): connect lazily and retry once on a broken pipe. A request that
  // carried an fd is only retried if sending failed. reconnect=false (unregister): require the live
  // connection and never retry. attachFd is closed right after sending, leaving the kernel SCM_RIGHTS
  // queue / FUSE as the only holders of the dma-buf.
  template <typename Req, typename Rsp>
  int call(gdr::Op op, const Req &req, Rsp *rsp, bool reconnect, gdr::ScopedFd attachFd = gdr::ScopedFd()) {
    std::lock_guard lock(mtx_);
    const bool hasFd = attachFd.valid();
    for (int attempt = 0;; ++attempt) {
      const bool canRetry = reconnect && attempt == 0;
      if (!sock_) {
        if (!reconnect) return -ENOTCONN;
        if (int rc = connectLocked(); rc < 0) return rc;
      }
      int rc = gdr::sendFrame(sock_.get(), op, req, attachFd.get());
      if (isBrokenPipe(rc)) {
        sock_.reset();
        if (canRetry) continue;
      }
      attachFd.reset();
      if (rc < 0) return rc;
      if ((rc = gdr::recvFrame(sock_.get(), op, rsp)) < 0) {
        sock_.reset();
        if (canRetry && !hasFd && isBrokenPipe(rc)) continue;
      }
      return rc;
    }
  }

 private:
  int connectLocked() {
    auto sockPath = gdr::discoverGdrSockPath(mountPoint_);
    if (sockPath.empty()) {
      return ::access((mountPoint_ + "/3fs-virt").c_str(), F_OK) == 0 ? -ENOTSUP : -ENOENT;
    }
    int fd = gdr::connectSeqPacket(sockPath);
    if (fd < 0) {
      XLOGF(WARN, "Failed to connect to GDR UDS socket '{}': {}", sockPath, std::strerror(-fd));
      return fd;
    }
    sock_.reset(fd);
    return 0;
  }

  const std::string mountPoint_;
  std::mutex mtx_;
  gdr::ScopedFd sock_;
};

struct GdrIov {
  uint8_t id[16]{};
  std::shared_ptr<Connection> conn;
};

std::mutex gConnsMutex;
std::unordered_map<std::string, std::shared_ptr<Connection>> gConns;

// Keyed by iov->iovh, which hf3fs_prep_io() never touches.
std::mutex gIovsMutex;
std::unordered_map<void *, std::unique_ptr<GdrIov>> gIovs;

// May throw std::bad_alloc.
std::shared_ptr<Connection> connectionFor(const char *mountPoint) {
  std::string mp(mountPoint);
  while (mp.size() > 1 && mp.back() == '/') mp.pop_back();
  std::lock_guard lock(gConnsMutex);
  auto &conn = gConns[mp];
  if (!conn) conn = std::make_shared<Connection>(mp);
  return conn;
}

}  // namespace

extern "C" {

bool hf3fs_iov_is_gdr_internal(const struct hf3fs_iov *iov) {
  if (!iov || !iov->iovh) return false;
  std::lock_guard lock(gIovsMutex);
  return gIovs.count(iov->iovh) != 0;
}

int hf3fs_gdr_probe(const char *hf3fs_mount_point, int cuda_device_id, struct hf3fs_gdr_caps *out_caps) {
  if (!hf3fs_mount_point || !*hf3fs_mount_point || !out_caps || out_caps->struct_size < sizeof(*out_caps)) {
    return -EINVAL;
  }
  if (cuda_device_id < 0) return -ENODEV;
  std::memset(out_caps, 0, sizeof(*out_caps));
  out_caps->struct_size = sizeof(*out_caps);

  hf3fs::lib::api::DeviceProbeInfo dev;
  int rc = CudaDriverLoader::instance().probeDevice(cuda_device_id, &dev);
  if (rc == -ENOTSUP || (rc == 0 && !dev.dmabufSupported)) return 0;  // supported = false
  if (rc < 0) return rc;

  gdr::ProbeReq req;
  std::strncpy(req.pciBusId, dev.pciBusId.c_str(), sizeof(req.pciBusId) - 1);
  gdr::ProbeRsp rsp;
  try {
    rc = connectionFor(hf3fs_mount_point)->call(gdr::Op::kProbe, req, &rsp, true);
  } catch (const std::bad_alloc &) {
    return -ENOMEM;
  }
  if (rc == -ENOTSUP) return 0;
  if (rc < 0) return rc;
  if (rsp.errNo != 0) return negErrno(rsp.errNo);

  out_caps->supported = rsp.supported != 0;
  out_caps->alignment = rsp.alignment;
  out_caps->affine_nic_count = rsp.affineNicCount;
  out_caps->max_reg_bytes = rsp.maxRegBytes;
  return 0;
}

int hf3fs_iov_register(struct hf3fs_iov *iov, const struct hf3fs_iov_reg_opts *opts) {
  if (!iov || !opts || opts->struct_size < sizeof(*opts) || opts->mem_type != HF3FS_MEM_CUDA || !opts->mount_point ||
      !opts->mount_point[0] || std::strlen(opts->mount_point) >= sizeof(iov->mount_point) || !opts->ptr ||
      opts->size == 0 || (opts->flags & ~HF3FS_IOV_REG_ALLOW_RELAXED_ORDERING) != 0) {
    return -EINVAL;
  }

  hf3fs::lib::api::DmabufExport exported;
  int rc = CudaDriverLoader::instance().exportDmabuf(opts->ptr, opts->size, &exported);
  if (rc < 0) return rc;

  std::unique_ptr<GdrIov> handle;
  try {
    handle = std::make_unique<GdrIov>();
    handle->conn = connectionFor(opts->mount_point);
  } catch (const std::bad_alloc &) {
    return -ENOMEM;
  }

  gdr::RegisterReq req;
  std::strncpy(req.pciBusId, exported.pciBusId.c_str(), sizeof(req.pciBusId) - 1);
  req.alignedIova = exported.alignedIova;
  req.alignedLen = exported.alignedLen;
  req.viewOffset = exported.viewOffset;
  req.viewLen = exported.viewLen;
  req.flags = opts->flags & gdr::kRegFlagAllowRelaxedOrdering;
  gdr::RegisterRsp rsp;
  rc = handle->conn->call(gdr::Op::kRegister, req, &rsp, true, std::move(exported.dmabufFd));
  if (rc < 0) return rc;
  if (rsp.errNo != 0) return negErrno(rsp.errNo);
  std::memcpy(handle->id, rsp.iovId, sizeof(handle->id));

  void *key = handle.get();
  try {
    std::lock_guard lock(gIovsMutex);
    gIovs[key] = std::move(handle);  // the move only happens after the node was inserted
  } catch (const std::bad_alloc &) {
    // Roll back the FUSE registration if local insertion failed.
    gdr::UnregisterReq unreq;
    std::memcpy(unreq.iovId, rsp.iovId, sizeof(unreq.iovId));
    gdr::UnregisterRsp unrsp;
    handle->conn->call(gdr::Op::kUnregister, unreq, &unrsp, false);
    return -ENOMEM;
  }

  std::memset(iov, 0, sizeof(*iov));
  iov->base = static_cast<uint8_t *>(opts->ptr);
  iov->iovh = key;
  std::memcpy(iov->id, rsp.iovId, sizeof(iov->id));
  std::strcpy(iov->mount_point, opts->mount_point);
  iov->size = opts->size;
  iov->block_size = 0;
  iov->numa = -1;
  return 0;
}

int hf3fs_iov_unregister(struct hf3fs_iov *iov) {
  if (!iov || !iov->iovh) return -EINVAL;

  std::unique_ptr<GdrIov> handle;
  {
    std::lock_guard lock(gIovsMutex);
    auto it = gIovs.find(iov->iovh);
    if (it == gIovs.end()) return -EINVAL;
    handle = std::move(it->second);
    gIovs.erase(it);
  }

  // Synchronous barrier: FUSE replies only after in-flight I/Os drained and the MR is deregistered.
  gdr::UnregisterReq req;
  std::memcpy(req.iovId, handle->id, sizeof(req.iovId));
  gdr::UnregisterRsp rsp;
  int rc = handle->conn->call(gdr::Op::kUnregister, req, &rsp, false);
  std::memset(iov, 0, sizeof(*iov));
  if (rc < 0) return rc;
  return negErrno(rsp.errNo);
}

}  // extern "C"
