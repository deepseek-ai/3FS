#include "fuse/GdrServer.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <folly/ScopeGuard.h>
#include <folly/logging/xlog.h>
#include <limits>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "client/storage/StorageClient.h"
#include "common/net/ib/IBDevice.h"
#include "common/utils/StatusCode.h"
#include "fuse/IovTable.h"

namespace hf3fs::fuse {

using namespace lib::gdr;
using storage::client::IOBuffer;

struct GdrServer::Quota {
  struct Usage {
    uint32_t iovs = 0;
    size_t bytes = 0;
  };
  std::mutex mu;
  uint32_t maxIovs = 0;
  size_t maxBytes = 0;
  std::unordered_map<uid_t, Usage> byUid;

  int acquire(uid_t uid, size_t bytes) {
    std::lock_guard lock(mu);
    auto &u = byUid[uid];
    if (u.iovs >= maxIovs) return EMFILE;
    if (bytes > maxBytes || u.bytes > maxBytes - bytes) return ENOMEM;
    ++u.iovs;
    u.bytes += bytes;
    return 0;
  }
  void release(uid_t uid, size_t bytes) {
    std::lock_guard lock(mu);
    auto it = byUid.find(uid);
    if (it == byUid.end()) return;
    it->second.iovs -= std::min<uint32_t>(it->second.iovs, 1);
    it->second.bytes -= std::min(it->second.bytes, bytes);
    if (it->second.iovs == 0) byUid.erase(it);
  }
};

// One accepted client connection. sock is closed and responses are sent under mu (responses may come from IO
// threads via IovRelease); owned is only touched on the loop thread, or by stop() after the loop has joined.
struct GdrServer::Session : net::EventLoop::EventHandler, std::enable_shared_from_this<GdrServer::Session> {
  Session(GdrServer &srv, ScopedFd fd, uid_t uid, gid_t gid)
      : srv(srv),
        rawFd(fd.get()),
        sock(std::move(fd)),
        uid(uid),
        gid(gid) {}
  int fd() const override { return rawFd; }
  void handleEvents(uint32_t) override { srv.drainSession(shared_from_this()); }

  GdrServer &srv;
  const int rawFd;
  ScopedFd sock;
  std::mutex mu;
  uid_t uid;
  gid_t gid;
  std::unordered_map<Uuid, std::shared_ptr<IOBuffer>> owned;
};

struct GdrServer::Listener : net::EventLoop::EventHandler {
  Listener(GdrServer &srv, ScopedFd fd)
      : srv(srv),
        sock(std::move(fd)) {}
  int fd() const override { return sock.get(); }
  void handleEvents(uint32_t) override { srv.acceptAll(); }

  GdrServer &srv;
  ScopedFd sock;
};

namespace {

template <typename Rsp>
bool reply(GdrServer::Session &s, Op op, const Rsp &rsp) {
  std::lock_guard lock(s.mu);
  if (!s.sock.valid()) return false;  // session already closed
  int rc = sendFrame(s.sock.get(), op, rsp);
  XLOGF_IF(WARN, rc < 0, "GdrServer reply op={} uid={} failed: errno={}", static_cast<int>(op), s.uid, -rc);
  return rc == 0;
}

// Deleter of a registered GPU IOV. Runs on whichever thread drops the last reference (loop thread, or an IO
// worker still holding a GpuBufForIO): deregisters the MR, releases quota and answers a pending Unregister.
// replyOnRelease is set by the loop thread while it still holds a reference, so the refcount release orders it.
struct IovRelease {
  std::shared_ptr<GdrServer::Quota> quota;
  uid_t uid = 0;
  size_t bytes = 0;
  std::weak_ptr<GdrServer::Session> session;
  bool replyOnRelease = false;

  void operator()(IOBuffer *p) const {
    delete p;
    quota->release(uid, bytes);
    if (auto s = session.lock(); s && replyOnRelease) {
      reply(*s, Op::kUnregister, UnregisterRsp{});
    }
  }
};

std::optional<std::string> parseBdf(const char (&id)[kPciBusIdBufLen]) {
  return net::normalizePciBusId(std::string_view(id, ::strnlen(id, kPciBusIdBufLen)));
}

uint32_t devMask(std::span<const uint8_t> devs) {
  uint32_t mask = 0;
  for (auto d : devs) mask |= d < 32 ? (1u << d) : 0;
  return mask;
}

int errnoOf(status_code_t code) {
  int err = StatusCode::toErrno(code);
  return err > 0 ? err : EIO;
}

}  // namespace

size_t GdrServer::activeSessionCount() const {
  std::lock_guard lock(sessionsMu_);
  return sessions_.size();
}

Result<Void> GdrServer::start(const Config &config, IovTable &iovs) {
  struct sockaddr_un addr{};
  if (loop_) return makeError(StatusCode::kInvalidArg, "GdrServer already started");
  if (config.sockPath.empty() || config.sockPath.size() >= sizeof(addr.sun_path)) {
    return MAKE_ERROR_F(StatusCode::kInvalidArg, "invalid GDR socket path '{}'", config.sockPath);
  }
  if (auto parent = std::filesystem::path(config.sockPath).parent_path(); !parent.empty()) {
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
    if (ec) return MAKE_ERROR_F(StatusCode::kOSError, "create GDR socket dir {}: {}", parent.native(), ec.message());
  }

  (void)::unlink(config.sockPath.c_str());
  ScopedFd fd(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, config.sockPath.c_str(), config.sockPath.size() + 1);
  if (!fd.valid() || ::bind(fd.get(), reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
    return MAKE_ERROR_F(StatusCode::kOSError, "create/bind GDR socket {}: errno={}", config.sockPath, errno);
  }
  bool ok = false;
  SCOPE_EXIT {
    if (!ok) {
      listener_.reset();
      loop_.reset();
      (void)::unlink(config.sockPath.c_str());
    }
  };
  if (::chmod(config.sockPath.c_str(), config.sockMode) < 0 || ::listen(fd.get(), 128) < 0) {
    return MAKE_ERROR_F(StatusCode::kOSError, "chmod/listen GDR socket {}: errno={}", config.sockPath, errno);
  }

  config_ = config;
  maxTier_ = net::parsePciDistanceTier(config.maxPcieTier);
  iovs_ = &iovs;
  quota_ = std::make_shared<Quota>();
  quota_->maxIovs = config.maxIovsPerUid;
  quota_->maxBytes = config.maxBytesPerUid;

  loop_ = net::EventLoop::create();
  RETURN_ON_ERROR(loop_->start("GdrServer"));
  listener_ = std::make_shared<Listener>(*this, std::move(fd));
  RETURN_ON_ERROR(loop_->add(listener_, EPOLLIN | EPOLLET));
  ok = true;
  XLOGF(INFO, "GdrServer listening on {} (maxPcieTier={})", config_.sockPath, config_.maxPcieTier);
  return Void{};
}

void GdrServer::stop() {
  if (!loop_) return;
  // Join the loop first so no handler runs concurrently with the teardown below.
  loop_->stopAndJoin();
  std::vector<std::shared_ptr<Session>> all;
  {
    std::lock_guard lock(sessionsMu_);
    for (auto &[_, s] : sessions_) all.push_back(s);
  }
  for (auto &s : all) closeSession(s);
  (void)loop_->remove(listener_.get());
  listener_.reset();
  loop_.reset();
  (void)::unlink(config_.sockPath.c_str());
  iovs_ = nullptr;
  XLOGF(INFO, "GdrServer stopped");
}

void GdrServer::acceptAll() {
  while (true) {
    int raw = ::accept4(listener_->sock.get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (raw < 0) {
      if (errno == EINTR) continue;
      XLOGF_IF(WARN, errno != EAGAIN && errno != EWOULDBLOCK, "GdrServer accept4 failed: errno={}", errno);
      return;
    }
    ScopedFd fd(raw);
    struct ucred cred{};
    socklen_t credLen = sizeof(cred);
    if (::getsockopt(fd.get(), SOL_SOCKET, SO_PEERCRED, &cred, &credLen) < 0) {
      XLOGF(WARN, "GdrServer SO_PEERCRED failed: errno={}", errno);
      continue;
    }
    auto s = std::make_shared<Session>(*this, std::move(fd), cred.uid, cred.gid);
    {
      std::lock_guard lock(sessionsMu_);
      sessions_.emplace(s.get(), s);
    }
    if (!loop_->add(s, EPOLLIN | EPOLLRDHUP | EPOLLET)) {
      std::lock_guard lock(sessionsMu_);
      sessions_.erase(s.get());
    }
  }
}

void GdrServer::drainSession(const std::shared_ptr<Session> &s) {
  uint8_t pkt[kMaxPacketSize];
  while (true) {
    size_t len = 0;
    int rawFd = -1;
    int rc = recvSeqPacket(s->rawFd, pkt, sizeof(pkt), &len, &rawFd);
    ScopedFd attached(rawFd);
    if (rc == -EAGAIN || rc == -EWOULDBLOCK) return;
    if (rc < 0 || !handleMessage(s, pkt, len, std::move(attached))) {
      closeSession(s);
      return;
    }
  }
}

bool GdrServer::handleMessage(const std::shared_ptr<Session> &s, const uint8_t *pkt, size_t len, ScopedFd fd) {
  MsgHeader hdr;
  if (len < sizeof(hdr)) return false;
  std::memcpy(&hdr, pkt, sizeof(hdr));
  if (hdr.magic != kProtocolMagic || len != sizeof(hdr) + hdr.payloadSize) return false;
  const uint8_t *body = pkt + sizeof(hdr);
  const int verErr = hdr.version == kProtocolVersion ? 0 : EPROTONOSUPPORT;

  switch (static_cast<Op>(hdr.op)) {
    case Op::kProbe: {
      ProbeRsp rsp{};
      rsp.alignment = kPageSize;
      rsp.maxRegBytes = config_.maxRegBytes;
      ProbeReq req;
      std::optional<std::string> bdf;
      if (verErr || hdr.payloadSize != sizeof(req)) {
        rsp.errNo = verErr ? verErr : EINVAL;
      } else if (std::memcpy(&req, body, sizeof(req)); !(bdf = parseBdf(req.pciBusId))) {
        rsp.errNo = EINVAL;
      } else {
        auto devs = findAffine(*bdf);
        rsp.affineNicCount = static_cast<uint32_t>(devs.size());
        rsp.affineDevMask = devMask(devs);
        rsp.supported = !devs.empty();
      }
      return reply(*s, Op::kProbe, rsp);
    }
    case Op::kRegister: {
      RegisterReq req;
      if (verErr || hdr.payloadSize != sizeof(req)) {
        fd.reset();
        return reply(*s, Op::kRegister, RegisterRsp{.errNo = verErr ? verErr : EINVAL});
      }
      std::memcpy(&req, body, sizeof(req));
      return handleRegister(s, req, std::move(fd));
    }
    case Op::kUnregister: {
      UnregisterReq req;
      if (verErr || hdr.payloadSize != sizeof(req)) {
        return reply(*s, Op::kUnregister, UnregisterRsp{.errNo = verErr ? verErr : EINVAL});
      }
      std::memcpy(&req, body, sizeof(req));
      return handleUnregister(*s, req);
    }
  }
  return false;
}

bool GdrServer::handleRegister(const std::shared_ptr<Session> &s, const RegisterReq &req, ScopedFd fd) {
  auto fail = [&](int err) {
    fd.reset();  // the dmabuf fd never outlives the request, whatever the outcome
    return reply(*s, Op::kRegister, RegisterRsp{.errNo = err});
  };
  const uint64_t iova = req.alignedIova, len = req.alignedLen, off = req.viewOffset, vlen = req.viewLen;
  if (!fd.valid()) return fail(EBADF);
  if (iova == 0 || iova % kPageSize || len == 0 || len % kPageSize || len > config_.maxRegBytes ||
      iova > std::numeric_limits<uint64_t>::max() - len || vlen == 0 || off > len || vlen > len - off) {
    return fail(EINVAL);
  }
  auto bdf = parseBdf(req.pciBusId);
  if (!bdf) return fail(EINVAL);
  auto devs = findAffine(*bdf);
  if (devs.empty()) return fail(ENODEV);
  if (int err = quota_->acquire(s->uid, len)) return fail(err);

  const bool relaxed = config_.allowRelaxedOrdering && (req.flags & kRegFlagAllowRelaxedOrdering);
  auto rdma = config_.registerFn ? config_.registerFn(iova, len, off, vlen, fd.get(), devs, relaxed)
                                 : net::RDMABuf::createFromDmabuf(iova, len, off, vlen, fd.get(), devs, relaxed);
  fd.reset();  // the MR pins the pages
  if (!rdma || !rdma->valid()) {
    quota_->release(s->uid, len);
    XLOGF(WARN, "GdrServer register uid={} gpu={} len={} failed", s->uid, *bdf, len);
    return fail(rdma ? EIO : errnoOf(rdma.error().code()));
  }
  const uint32_t mask = rdma->registeredDevMask();
  // From here the deleter owns the quota release.
  std::shared_ptr<IOBuffer> buf(new IOBuffer(std::move(*rdma)), IovRelease{quota_, s->uid, len, s});
  auto id = Uuid::random();
  if (auto res = iovs_->addGpuIov(id, meta::Uid(s->uid), buf); !res) return fail(errnoOf(res.error().code()));
  s->owned.emplace(id, std::move(buf));

  RegisterRsp rsp{.errNo = 0, .affineDevMask = mask ? mask : devMask(devs)};
  std::memcpy(rsp.iovId, id.data, sizeof(rsp.iovId));
  return reply(*s, Op::kRegister, rsp);
}

bool GdrServer::handleUnregister(Session &s, const UnregisterReq &req) {
  Uuid id;
  std::memcpy(id.data, req.iovId, sizeof(id.data));
  auto it = s.owned.find(id);
  if (it == s.owned.end()) return reply(s, Op::kUnregister, UnregisterRsp{.errNo = ENOENT});
  auto buf = std::move(it->second);
  s.owned.erase(it);
  if (auto *rel = std::get_deleter<IovRelease>(buf)) rel->replyOnRelease = true;
  (void)iovs_->rmGpuIov(id, meta::Uid(s.uid));
  return true;  // `buf` drops here; UnregisterRsp is sent when the last (possibly in-flight IO) ref drops.
}

void GdrServer::closeSession(const std::shared_ptr<Session> &s) {
  {
    std::lock_guard lock(sessionsMu_);
    if (!sessions_.erase(s.get())) return;
  }
  (void)loop_->remove(s.get());
  {
    std::lock_guard lock(s->mu);
    s->sock.reset();
  }
  auto owned = std::move(s->owned);
  s->owned.clear();
  for (auto &[id, _] : owned) (void)iovs_->rmGpuIov(id, meta::Uid(s->uid));
  // `owned` drops here; each MR is deregistered once its last in-flight IO releases it.
}

std::vector<uint8_t> GdrServer::findAffine(std::string_view bdf) const {
  if (config_.probeFn) return config_.probeFn(bdf, maxTier_);
  if (!net::IBManager::initialized()) return {};
  return net::PciTopology::findAffineDevices(bdf, maxTier_);
}

}  // namespace hf3fs::fuse
