#include <array>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <folly/ScopeGuard.h>
#include <functional>
#include <gtest/gtest.h>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <vector>

#include "client/storage/StorageClient.h"
#include "fuse/GdrServer.h"
#include "fuse/IoRing.h"
#include "fuse/IovTable.h"
#include "lib/api/hf3fs_usrbio.h"
#include "lib/common/GdrProtocol.h"
#include "lib/common/GdrSocket.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::fuse {
namespace {

namespace fs = std::filesystem;
namespace gdr = hf3fs::lib::gdr;
using storage::client::IOBuffer;

constexpr const char *kBdf = "0000:19:00.0";
constexpr uint64_t k64K = gdr::kPageSize;

// See TestIovTableGdr.cc: an unregistered host RDMABuf stands in for the DMA-BUF MR.
using RDMABufInner = std::remove_pointer_t<decltype(std::declval<const net::RDMABuf &>().raw())>;
std::vector<uint8_t> gFakeHbm(1 << 20);

struct Pipe {
  gdr::ScopedFd rd, wr;
  Pipe() {
    int fds[2];
    EXPECT_EQ(::pipe(fds), 0);
    rd.reset(fds[0]);
    wr.reset(fds[1]);
  }
  // True once every write end (including copies passed via SCM_RIGHTS) is closed.
  bool eof(int timeoutMs = 1000) const {
    struct pollfd pfd{rd.get(), POLLIN, 0};
    char c;
    return ::poll(&pfd, 1, timeoutMs) == 1 && ::read(rd.get(), &c, 1) == 0;
  }
};

bool readable(int fd, int timeoutMs) {
  struct pollfd pfd{fd, POLLIN, 0};
  return ::poll(&pfd, 1, timeoutMs) == 1;
}

template <typename Pred>
bool waitUntil(Pred &&pred) {
  for (int i = 0; i < 400 && !pred(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  return pred();
}

template <typename Rsp, typename Req>
Rsp rpc(int fd, gdr::Op op, const Req &req, int attachFd = -1) {
  Rsp rsp{};
  rsp.errNo = -1;
  EXPECT_EQ(gdr::sendFrame(fd, op, req, attachFd), 0);
  EXPECT_EQ(gdr::recvFrame(fd, op, &rsp), 0);
  return rsp;
}

gdr::RegisterReq regReq(uint64_t len, const char *bdf = kBdf) {
  gdr::RegisterReq req{};
  std::strncpy(req.pciBusId, bdf, sizeof(req.pciBusId) - 1);
  req.alignedIova = 0x7f0000000000ULL;
  req.alignedLen = len;
  req.viewLen = len;
  return req;
}

Uuid toUuid(const uint8_t (&raw)[16]) {
  Uuid id;
  std::memcpy(id.data, raw, sizeof(id.data));
  return id;
}

TEST(TestGdrProtocol, LayoutAndFraming) {
  EXPECT_EQ(gdr::kRegFlagAllowRelaxedOrdering, HF3FS_IOV_REG_ALLOW_RELAXED_ORDERING);
  EXPECT_EQ(gdr::kMaxPacketSize, sizeof(gdr::MsgHeader) + sizeof(gdr::RegisterReq));

  int sv[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv), 0);
  gdr::ScopedFd a(sv[0]), b(sv[1]);

  // Frame round trip with an fd passed via SCM_RIGHTS; the received copy keeps the pipe open.
  {
    Pipe p;
    gdr::ProbeReq req{};
    std::strcpy(req.pciBusId, kBdf);
    ASSERT_EQ(gdr::sendFrame(a.get(), gdr::Op::kProbe, req, p.wr.get()), 0);
    p.wr.reset();
    uint8_t pkt[gdr::kMaxPacketSize];
    size_t len = 0;
    int raw = -1;
    ASSERT_EQ(gdr::recvSeqPacket(b.get(), pkt, sizeof(pkt), &len, &raw), 0);
    gdr::ScopedFd got(raw);
    ASSERT_TRUE(got.valid());
    EXPECT_EQ(len, sizeof(gdr::MsgHeader) + sizeof(req));
    EXPECT_STREQ(reinterpret_cast<const char *>(pkt + sizeof(gdr::MsgHeader)), kBdf);
    EXPECT_FALSE(p.eof(50));
    got.reset();
    EXPECT_TRUE(p.eof());
  }
  // An unwanted fd is closed by the receiver; a frame with the wrong op is -EPROTO.
  {
    Pipe p;
    ASSERT_EQ(gdr::sendFrame(a.get(), gdr::Op::kUnregister, gdr::UnregisterRsp{}, p.wr.get()), 0);
    p.wr.reset();
    gdr::UnregisterRsp rsp;
    EXPECT_EQ(gdr::recvFrame(b.get(), gdr::Op::kProbe, &rsp), -EPROTO);
    EXPECT_TRUE(p.eof());
  }
  // Oversized datagram -> -EMSGSIZE; peer close -> -ECONNRESET.
  std::array<uint8_t, 64> big{};
  ASSERT_EQ(gdr::sendSeqPacket(a.get(), big.data(), big.size()), 0);
  std::array<uint8_t, 8> small{};
  size_t len = 0;
  EXPECT_EQ(gdr::recvSeqPacket(b.get(), small.data(), small.size(), &len), -EMSGSIZE);
  a.reset();
  EXPECT_EQ(gdr::recvSeqPacket(b.get(), small.data(), small.size(), &len), -ECONNRESET);
}

TEST(TestGdrSocket, DiscoverSockPath) {
  folly::test::TemporaryDirectory tmp("gdr-discover");
  fs::path mnt(tmp.path().string());
  fs::create_directories(mnt / "3fs-virt");
  fs::create_symlink("/run/gdr.sock", mnt / "3fs-virt" / "gdr-sock");
  ::unsetenv("HF3FS_GDR_SOCK_PATH");
  EXPECT_EQ(gdr::discoverGdrSockPath(mnt.string() + "/"), "/run/gdr.sock");
  EXPECT_TRUE(gdr::discoverGdrSockPath((mnt / "missing").string()).empty());
  ::setenv("HF3FS_GDR_SOCK_PATH", "/tmp/override.sock", 1);
  SCOPE_EXIT { ::unsetenv("HF3FS_GDR_SOCK_PATH"); };
  EXPECT_EQ(gdr::discoverGdrSockPath(mnt.string()), "/tmp/override.sock");
}

class TestGdrServer : public ::testing::Test {
 protected:
  void start(uint32_t maxIovs = 1024, size_t maxBytes = 1ULL << 30) {
    iovs_.init(Path("/mnt/3fs"), 4);
    GdrServer::Config cfg;
    cfg.sockPath = (fs::path(tmp_.path().string()) / "gdr.sock").string();
    cfg.maxRegBytes = 256 * k64K;
    cfg.maxIovsPerUid = maxIovs;
    cfg.maxBytesPerUid = maxBytes;
    cfg.probeFn = [](std::string_view bdf, net::PciDistanceTier) {
      return bdf == kBdf ? std::vector<uint8_t>{2, 5} : std::vector<uint8_t>{};
    };
    cfg.registerFn = [this](uint64_t, size_t, size_t, size_t viewLen, int fd, std::span<const uint8_t> devs, bool)
        -> Result<net::RDMABuf> {
      EXPECT_GE(::fcntl(fd, F_GETFD), 0);
      EXPECT_EQ(devs.size(), 2u);
      if (failRegister_) return makeError(StatusCode::kInvalidArg, "injected");
      return net::RDMABuf(new RDMABufInner(gFakeHbm.data(), viewLen, /*isDeviceMemory=*/false));
    };
    ASSERT_OK(server_.start(cfg, iovs_));
  }

  gdr::ScopedFd connect() {
    gdr::ScopedFd fd(gdr::connectSeqPacket(server_.sockPath()));
    EXPECT_TRUE(fd.valid());
    struct timeval tv{2, 0};
    ::setsockopt(fd.get(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
  }

  gdr::RegisterRsp reg(int fd, uint64_t len) {
    Pipe dmabuf;
    return rpc<gdr::RegisterRsp>(fd, gdr::Op::kRegister, regReq(len), dmabuf.wr.get());
  }

  gdr::UnregisterRsp unreg(int fd, const uint8_t (&id)[16]) {
    gdr::UnregisterReq req;
    std::memcpy(req.iovId, id, sizeof(id));
    return rpc<gdr::UnregisterRsp>(fd, gdr::Op::kUnregister, req);
  }

  // One IO-style view of a GPU IOV, as IoRing would obtain it.
  Result<IoBufForIO> lookup(const Uuid &id, meta::Uid uid = meta::Uid(::geteuid())) {
    IoArgs args{};
    std::memcpy(args.bufId, id.data, sizeof(args.bufId));
    args.ioLen = 1;
    IoSqe sqe{0, nullptr};
    std::vector<Result<IoBufForIO>> out;
    iovs_.lookupBufs(out, &args, &sqe, 1, 1, uid);
    return std::move(out.at(0));
  }

  folly::test::TemporaryDirectory tmp_{"gdr-srv"};
  bool failRegister_ = false;
  IovTable iovs_;
  GdrServer server_;
};

TEST_F(TestGdrServer, ProbeReportsAffinityAndValidates) {
  start();
  auto c = connect();
  gdr::ProbeReq req{};
  std::strcpy(req.pciBusId, "0000:19:00.0");
  auto rsp = rpc<gdr::ProbeRsp>(c.get(), gdr::Op::kProbe, req);
  EXPECT_EQ(rsp.errNo, 0);
  EXPECT_EQ(rsp.supported, 1);
  EXPECT_EQ(rsp.affineNicCount, 2u);
  EXPECT_EQ(rsp.affineDevMask, (1u << 2) | (1u << 5));
  EXPECT_EQ(rsp.alignment, k64K);
  EXPECT_EQ(rsp.maxRegBytes, 256 * k64K);

  std::strcpy(req.pciBusId, "0000:3b:00.0");
  rsp = rpc<gdr::ProbeRsp>(c.get(), gdr::Op::kProbe, req);
  EXPECT_EQ(rsp.errNo, 0);
  EXPECT_EQ(rsp.supported, 0);
  std::strcpy(req.pciBusId, "not-a-bdf");
  EXPECT_EQ(rpc<gdr::ProbeRsp>(c.get(), gdr::Op::kProbe, req).errNo, EINVAL);

  // Unsupported version gets an EPROTONOSUPPORT reply; bad magic closes the session.
  uint8_t pkt[sizeof(gdr::MsgHeader) + sizeof(req)];
  gdr::MsgHeader hdr{};
  hdr.version = gdr::kProtocolVersion + 1;
  hdr.op = static_cast<uint16_t>(gdr::Op::kProbe);
  hdr.payloadSize = sizeof(req);
  std::memcpy(pkt, &hdr, sizeof(hdr));
  std::memcpy(pkt + sizeof(hdr), &req, sizeof(req));
  ASSERT_EQ(gdr::sendSeqPacket(c.get(), pkt, sizeof(pkt)), 0);
  ASSERT_EQ(gdr::recvFrame(c.get(), gdr::Op::kProbe, &rsp), 0);
  EXPECT_EQ(rsp.errNo, EPROTONOSUPPORT);
  hdr.magic = 0;
  std::memcpy(pkt, &hdr, sizeof(hdr));
  ASSERT_EQ(gdr::sendSeqPacket(c.get(), pkt, sizeof(pkt)), 0);
  EXPECT_EQ(gdr::recvFrame(c.get(), gdr::Op::kProbe, &rsp), -ECONNRESET);
  EXPECT_TRUE(waitUntil([&] { return server_.activeSessionCount() == 0; }));
}

TEST_F(TestGdrServer, RegisterValidatesAndClosesDmabufFdImmediately) {
  start();
  auto c = connect();
  {
    Pipe dmabuf;
    auto rsp = rpc<gdr::RegisterRsp>(c.get(), gdr::Op::kRegister, regReq(2 * k64K), dmabuf.wr.get());
    dmabuf.wr.reset();
    ASSERT_EQ(rsp.errNo, 0);
    EXPECT_EQ(rsp.affineDevMask, (1u << 2) | (1u << 5));
    EXPECT_TRUE(dmabuf.eof(0));  // the server's copy was closed before it replied
    auto buf = lookup(toUuid(rsp.iovId));
    ASSERT_OK(buf);
    ASSERT_NE(std::get_if<GpuBufForIO>(&*buf), nullptr);
    EXPECT_TRUE(lookup(toUuid(rsp.iovId), meta::Uid(::geteuid() + 1)).hasError());
  }

  auto expectErr = [&](gdr::RegisterReq req, int err, bool withFd = true) {
    Pipe dmabuf;
    auto rsp = rpc<gdr::RegisterRsp>(c.get(), gdr::Op::kRegister, req, withFd ? dmabuf.wr.get() : -1);
    dmabuf.wr.reset();
    EXPECT_EQ(rsp.errNo, err);
    EXPECT_TRUE(dmabuf.eof(0));
  };
  expectErr(regReq(k64K), EBADF, /*withFd=*/false);
  auto r = regReq(k64K);
  r.alignedIova = 0;
  expectErr(r, EINVAL);
  r = regReq(k64K);
  r.alignedIova += 4096;
  expectErr(r, EINVAL);
  expectErr(regReq(k64K + 1), EINVAL);
  expectErr(regReq(257 * k64K), EINVAL);  // > maxRegBytes
  r = regReq(k64K);
  r.viewOffset = 4096;  // view exceeds the aligned range
  expectErr(r, EINVAL);
  expectErr(regReq(k64K, "garbage"), EINVAL);
  expectErr(regReq(k64K, "0000:3b:00.0"), ENODEV);
  failRegister_ = true;
  expectErr(regReq(k64K), EINVAL);  // hook error is mapped to errno; fd still closed
}

TEST_F(TestGdrServer, UnregisterReplyWaitsForInFlightIo) {
  start();
  auto c = connect();
  auto rsp = reg(c.get(), k64K);
  ASSERT_EQ(rsp.errNo, 0);
  auto found = lookup(toUuid(rsp.iovId));
  ASSERT_OK(found);
  auto inflight = std::make_unique<IoBufForIO>(std::move(*found));

  gdr::UnregisterReq req;
  std::memcpy(req.iovId, rsp.iovId, sizeof(req.iovId));
  ASSERT_EQ(gdr::sendFrame(c.get(), gdr::Op::kUnregister, req), 0);
  EXPECT_FALSE(readable(c.get(), 100));               // barrier: no reply while an IO still holds the MR
  EXPECT_TRUE(lookup(toUuid(rsp.iovId)).hasError());  // but new IOs can no longer find it

  std::thread io([&] { inflight.reset(); });  // the IO finishes on another thread
  io.join();
  gdr::UnregisterRsp unrsp;
  ASSERT_EQ(gdr::recvFrame(c.get(), gdr::Op::kUnregister, &unrsp), 0);
  EXPECT_EQ(unrsp.errNo, 0);

  EXPECT_EQ(unreg(c.get(), rsp.iovId).errNo, ENOENT);  // already gone
  // Without in-flight IO the reply is immediate.
  rsp = reg(c.get(), k64K);
  EXPECT_EQ(unreg(c.get(), rsp.iovId).errNo, 0);
}

TEST_F(TestGdrServer, PerUidQuotas) {
  start(/*maxIovs=*/2, /*maxBytes=*/3 * k64K);
  auto c = connect();
  auto a = reg(c.get(), 2 * k64K);
  ASSERT_EQ(a.errNo, 0);
  EXPECT_EQ(reg(c.get(), 2 * k64K).errNo, ENOMEM);
  auto b = reg(c.get(), k64K);
  ASSERT_EQ(b.errNo, 0);
  EXPECT_EQ(reg(c.get(), k64K).errNo, EMFILE);
  ASSERT_EQ(unreg(c.get(), a.iovId).errNo, 0);  // quota is released with the last reference
  EXPECT_EQ(reg(c.get(), 2 * k64K).errNo, 0);
}

TEST_F(TestGdrServer, DisconnectDropsOwnedIovsAndReclaimsQuota) {
  start(/*maxIovs=*/2);
  auto c = connect();
  auto a = reg(c.get(), k64K), b = reg(c.get(), k64K);
  ASSERT_EQ(a.errNo, 0);
  ASSERT_EQ(b.errNo, 0);
  auto found = lookup(toUuid(a.iovId));
  ASSERT_OK(found);
  auto held = std::get<GpuBufForIO>(std::move(*found));
  std::weak_ptr<IOBuffer> heldBuf = held.buf;

  c.reset();
  ASSERT_TRUE(waitUntil([&] { return server_.activeSessionCount() == 0; }));
  EXPECT_TRUE(lookup(toUuid(a.iovId)).hasError());
  EXPECT_TRUE(lookup(toUuid(b.iovId)).hasError());
  EXPECT_FALSE(heldBuf.expired());  // the in-flight IO still owns its MR

  auto c2 = connect();
  EXPECT_EQ(reg(c2.get(), k64K).errNo, 0);  // b's quota came back immediately
  EXPECT_EQ(reg(c2.get(), k64K).errNo, EMFILE);
  held.buf.reset();
  EXPECT_TRUE(heldBuf.expired());
  EXPECT_EQ(reg(c2.get(), k64K).errNo, 0);

  server_.stop();  // stop drops every remaining session and IOV
  EXPECT_EQ(server_.activeSessionCount(), 0u);
}

TEST(TestGdrCApi, ArgumentValidation) {
  hf3fs_gdr_caps caps{};
  caps.struct_size = sizeof(caps);
  EXPECT_EQ(hf3fs_gdr_probe(nullptr, 0, &caps), -EINVAL);
  EXPECT_EQ(hf3fs_gdr_probe("", 0, &caps), -EINVAL);
  EXPECT_EQ(hf3fs_gdr_probe("/mnt/3fs", 0, nullptr), -EINVAL);
  EXPECT_EQ(hf3fs_gdr_probe("/mnt/3fs", -1, &caps), -ENODEV);
  caps.struct_size = sizeof(caps) - 1;
  EXPECT_EQ(hf3fs_gdr_probe("/mnt/3fs", 0, &caps), -EINVAL);

  std::array<uint8_t, 64> host{};
  hf3fs_iov iov{};
  hf3fs_iov_reg_opts opts{};
  opts.struct_size = sizeof(opts);
  opts.mem_type = HF3FS_MEM_CUDA;
  opts.mount_point = "/mnt/3fs";
  opts.ptr = host.data();
  opts.size = host.size();
  EXPECT_EQ(hf3fs_iov_register(nullptr, &opts), -EINVAL);
  EXPECT_EQ(hf3fs_iov_register(&iov, nullptr), -EINVAL);
  std::string longMount(sizeof(iov.mount_point), 'a');
  for (auto mutate : std::vector<std::function<void(hf3fs_iov_reg_opts &)>>{
           [](auto &o) { o.struct_size -= 1; },
           [](auto &o) { o.mem_type = HF3FS_MEM_HOST; },
           [](auto &o) { o.mount_point = nullptr; },
           [](auto &o) { o.mount_point = ""; },
           [&](auto &o) { o.mount_point = longMount.c_str(); },
           [](auto &o) { o.ptr = nullptr; },
           [](auto &o) { o.size = 0; },
           [](auto &o) { o.flags = 1ULL << 1; },
       }) {
    auto bad = opts;
    mutate(bad);
    EXPECT_EQ(hf3fs_iov_register(&iov, &bad), -EINVAL);
  }
  // A host pointer never registers and never falls back to host memory.
  int rc = hf3fs_iov_register(&iov, &opts);
  EXPECT_TRUE(rc == -ENOTSUP || rc == -EINVAL) << rc;
  EXPECT_EQ(hf3fs_iov_mem_type(&iov), HF3FS_MEM_HOST);

  EXPECT_EQ(hf3fs_iov_mem_type(nullptr), HF3FS_MEM_HOST);
  EXPECT_EQ(hf3fs_iov_unregister(nullptr), -EINVAL);
  int bogus = 0;
  hf3fs_iov bogusIov{};
  bogusIov.iovh = &bogus;
  EXPECT_EQ(hf3fs_iov_mem_type(&bogusIov), HF3FS_MEM_HOST);
  EXPECT_EQ(hf3fs_iov_unregister(&bogusIov), -EINVAL);
}

}  // namespace
}  // namespace hf3fs::fuse
