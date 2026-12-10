#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <folly/ScopeGuard.h>
#include <gtest/gtest.h>
#include <optional>
#include <thread>
#include <unistd.h>
#include <vector>

#include "client/storage/StorageClient.h"
#include "common/net/ib/IBDevice.h"
#include "common/net/ib/PciTopology.h"
#include "fuse/GdrServer.h"
#include "fuse/IoRing.h"
#include "fuse/IovTable.h"
#include "lib/api/CudaDriverLoader.h"
#include "lib/api/hf3fs_usrbio.h"
#include "lib/common/GdrProtocol.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::fuse {
namespace {

namespace fs = std::filesystem;

// Minimal CUDA Driver API via dlopen, so the test has no link-time CUDA dependency.
struct Cuda {
  using CUdeviceptr = uint64_t;
  int (*cuInit)(unsigned) = nullptr;
  int (*cuDeviceGet)(int *, int) = nullptr;
  int (*cuDevicePrimaryCtxRetain)(void **, int) = nullptr;
  int (*cuDevicePrimaryCtxRelease)(int) = nullptr;
  int (*cuCtxSetCurrent)(void *) = nullptr;
  int (*cuMemAlloc)(CUdeviceptr *, size_t) = nullptr;
  int (*cuMemFree)(CUdeviceptr) = nullptr;

  template <typename Fn>
  static bool load(void *lib, Fn &fn, const char *name, const char *fallback = nullptr) {
    void *sym = ::dlsym(lib, name);
    if (!sym && fallback) sym = ::dlsym(lib, fallback);
    std::memcpy(&fn, &sym, sizeof(fn));
    return sym != nullptr;
  }

  static std::optional<Cuda> open() {
    void *lib = ::dlopen("libcuda.so.1", RTLD_LAZY | RTLD_LOCAL);
    Cuda c;
    if (!lib || !load(lib, c.cuInit, "cuInit") || !load(lib, c.cuDeviceGet, "cuDeviceGet") ||
        !load(lib, c.cuDevicePrimaryCtxRetain, "cuDevicePrimaryCtxRetain") ||
        !load(lib, c.cuDevicePrimaryCtxRelease, "cuDevicePrimaryCtxRelease_v2", "cuDevicePrimaryCtxRelease") ||
        !load(lib, c.cuCtxSetCurrent, "cuCtxSetCurrent") || !load(lib, c.cuMemAlloc, "cuMemAlloc_v2", "cuMemAlloc") ||
        !load(lib, c.cuMemFree, "cuMemFree_v2", "cuMemFree") || c.cuInit(0) != 0) {
      return std::nullopt;
    }
    return c;
  }
};

// Real hardware only: CUDA GPU with DMA-BUF export + an RDMA HCA reachable over PCIe. Skips cleanly otherwise.
TEST(TestGdrEndToEnd, RegisterGpuMemoryOnAffineHcaAndUnregisterBarrier) {
  lib::api::DeviceProbeInfo gpu;
  if (int rc = lib::api::CudaDriverLoader::instance().probeDevice(0, &gpu); rc != 0 || !gpu.dmabufSupported) {
    GTEST_SKIP() << "no CUDA GPU 0 with DMA-BUF support (rc=" << rc << ")";
  }
  auto cuda = Cuda::open();
  if (!cuda) GTEST_SKIP() << "libcuda.so.1 is unusable";

  const bool startedIb = !net::IBManager::initialized();
  if (startedIb) {
    net::IBConfig ibConfig;
    ibConfig.set_allow_no_usable_devices(true);
    if (!net::IBManager::start(ibConfig)) GTEST_SKIP() << "IBManager::start failed";
  }
  SCOPE_EXIT {
    if (startedIb) net::IBManager::stop();
  };
  if (net::IBDevice::all().empty()) GTEST_SKIP() << "no RDMA HCA";

  std::string tier = "PHB";
  auto affine = net::PciTopology::findAffineDevices(gpu.pciBusId, net::PciDistanceTier::kPhb);
  if (affine.empty()) {
    tier = "SYS";
    affine = net::PciTopology::findAffineDevices(gpu.pciBusId, net::PciDistanceTier::kSys);
  }
  if (affine.empty()) GTEST_SKIP() << "no HCA reachable from GPU " << gpu.pciBusId;

  int dev = 0;
  void *ctx = nullptr;
  ASSERT_EQ(cuda->cuDeviceGet(&dev, 0), 0);
  ASSERT_EQ(cuda->cuDevicePrimaryCtxRetain(&ctx, dev), 0);
  ASSERT_EQ(cuda->cuCtxSetCurrent(ctx), 0);
  SCOPE_EXIT {
    cuda->cuCtxSetCurrent(nullptr);
    cuda->cuDevicePrimaryCtxRelease(dev);
  };
  constexpr size_t kPage = lib::gdr::kPageSize, kView = 4 * kPage;
  Cuda::CUdeviceptr base = 0;
  ASSERT_EQ(cuda->cuMemAlloc(&base, kView + kPage), 0);
  SCOPE_EXIT { cuda->cuMemFree(base); };
  void *view = reinterpret_cast<void *>((base + kPage - 1) & ~(kPage - 1));

  // Real GdrServer (default probe + RDMABuf::createFromDmabuf), discovered through <mount>/3fs-virt/gdr-sock.
  folly::test::TemporaryDirectory tmp("gdr-e2e");
  const fs::path dir(tmp.path().string()), mnt = dir / "mnt";
  const std::string sock = (dir / "gdr.sock").string();
  fs::create_directories(mnt / "3fs-virt");
  fs::create_symlink(sock, mnt / "3fs-virt" / "gdr-sock");
  ::unsetenv("HF3FS_GDR_SOCK_PATH");

  IovTable iovs;
  iovs.init(Path(mnt.string()), 4);
  GdrServer server;
  GdrServer::Config cfg;
  cfg.sockPath = sock;
  cfg.maxPcieTier = tier;
  ASSERT_OK(server.start(cfg, iovs));

  hf3fs_gdr_caps caps{};
  caps.struct_size = sizeof(caps);
  ASSERT_EQ(hf3fs_gdr_probe(mnt.c_str(), 0, &caps), 0);
  EXPECT_TRUE(caps.supported);
  EXPECT_EQ(caps.affine_nic_count, affine.size());

  hf3fs_iov iov{};
  hf3fs_iov_reg_opts opts{};
  opts.struct_size = sizeof(opts);
  opts.mem_type = HF3FS_MEM_CUDA;
  opts.flags = HF3FS_IOV_REG_ALLOW_RELAXED_ORDERING;
  opts.mount_point = mnt.c_str();
  opts.ptr = view;
  opts.size = kView;
  int rc = hf3fs_iov_register(&iov, &opts);
  if (rc == -ENOTSUP || rc == -EOPNOTSUPP || rc == -ENOSYS) GTEST_SKIP() << "ibv_reg_dmabuf_mr unsupported";
  ASSERT_EQ(rc, 0) << std::strerror(-rc);
  EXPECT_EQ(hf3fs_iov_mem_type(&iov), HF3FS_MEM_CUDA);

  // The MR lives on an affine HCA and exposes an rkey for it.
  IoArgs args{};
  std::memcpy(args.bufId, iov.id, sizeof(args.bufId));
  args.ioLen = kView;
  IoSqe sqe{0, nullptr};
  std::vector<Result<IoBufForIO>> out;
  iovs.lookupBufs(out, &args, &sqe, 1, 1, meta::Uid(::geteuid()));
  ASSERT_OK(out.at(0));
  auto held = std::get<GpuBufForIO>(std::move(*out[0]));
  auto memh = held.memh(kView);
  ASSERT_OK(memh);
  auto *ioBuf = *memh;
  EXPECT_TRUE(ioBuf->isDeviceMemory());
  EXPECT_EQ(held.ptr(), static_cast<uint8_t *>(view));
  const int devId = ioBuf->preferredIbDevId();
  ASSERT_GE(devId, 0);
  EXPECT_NE(std::find(affine.begin(), affine.end(), devId), affine.end());
  auto remote = ioBuf->subrangeRemote(kPage, kPage);
  EXPECT_TRUE(remote.valid());
  EXPECT_TRUE(remote.getRkey(devId).has_value());

  // Unregister is a barrier: it returns only after the in-flight IO drops its reference.
  std::atomic<bool> dropped{false};
  std::thread io([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    dropped = true;
    held.buf.reset();
  });
  rc = hf3fs_iov_unregister(&iov);
  io.join();
  EXPECT_EQ(rc, 0);
  EXPECT_TRUE(dropped.load());
  out.clear();
  iovs.lookupBufs(out, &args, &sqe, 1, 1, meta::Uid(::geteuid()));
  EXPECT_TRUE(out.at(0).hasError());
  server.stop();
}

}  // namespace
}  // namespace hf3fs::fuse
