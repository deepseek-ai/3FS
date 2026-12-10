#include "lib/api/CudaDriverLoader.h"

#include <cctype>
#include <cerrno>
#include <cstring>
#include <dlfcn.h>
#include <folly/logging/xlog.h>
#include <limits>

namespace hf3fs::lib::api {
namespace {

// Self-contained subset of the NVIDIA CUDA Driver API ABI (cuda.h).
using CUresult = int;
using CUdevice = int;
using CUdeviceptr = uint64_t;

constexpr CUresult kSuccess = 0, kInvalidValue = 1, kOutOfMemory = 2, kNotInitialized = 3, kDeinitialized = 4,
                   kNoDevice = 100, kInvalidDevice = 101, kNotSupported = 801;
constexpr unsigned kMemoryTypeDevice = 2;
constexpr int kPtrAttrMemoryType = 2, kPtrAttrSyncMemops = 6, kPtrAttrIsManaged = 8, kPtrAttrDeviceOrdinal = 9;
constexpr int kDevAttrDmabufSupported = 124;
constexpr int kHandleTypeDmabufFd = 1;

struct Api {
  CUresult (*cuInit)(unsigned) = nullptr;
  CUresult (*cuDeviceGetCount)(int *) = nullptr;
  CUresult (*cuDeviceGet)(CUdevice *, int) = nullptr;
  CUresult (*cuDeviceGetAttribute)(int *, int, CUdevice) = nullptr;
  CUresult (*cuDeviceGetPCIBusId)(char *, int, CUdevice) = nullptr;
  CUresult (*cuPointerGetAttribute)(void *, int, CUdeviceptr) = nullptr;
  CUresult (*cuPointerSetAttribute)(const void *, int, CUdeviceptr) = nullptr;
  CUresult (*cuMemGetAddressRange)(CUdeviceptr *, size_t *, CUdeviceptr) = nullptr;
  CUresult (*cuMemGetHandleForAddressRange)(void *, CUdeviceptr, size_t, int, unsigned long long) = nullptr;
  bool loaded = false;
  bool available = false;
  CUresult initResult = kSuccess;
};

template <typename Fn>
void load(void *lib, Fn &fn, const char *name) {
  void *sym = dlsym(lib, name);
  static_assert(sizeof(fn) == sizeof(sym));
  std::memcpy(&fn, &sym, sizeof(fn));
}

// dlopen + cuInit(0) exactly once (thread-safe static initialization).
const Api &api() {
  static const Api instance = [] {
    Api a;
    void *lib = dlopen("libcuda.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) {
      const char *err = dlerror();
      XLOGF(DBG, "CUDA driver library libcuda.so.1 not available: {}", err ? err : "unknown error");
      return a;
    }
    a.loaded = true;
    load(lib, a.cuInit, "cuInit");
    load(lib, a.cuDeviceGetCount, "cuDeviceGetCount");
    load(lib, a.cuDeviceGet, "cuDeviceGet");
    load(lib, a.cuDeviceGetAttribute, "cuDeviceGetAttribute");
    load(lib, a.cuDeviceGetPCIBusId, "cuDeviceGetPCIBusId");
    load(lib, a.cuPointerGetAttribute, "cuPointerGetAttribute");
    load(lib, a.cuPointerSetAttribute, "cuPointerSetAttribute");
    load(lib, a.cuMemGetAddressRange, "cuMemGetAddressRange_v2");
    if (!a.cuMemGetAddressRange) load(lib, a.cuMemGetAddressRange, "cuMemGetAddressRange");
    load(lib, a.cuMemGetHandleForAddressRange, "cuMemGetHandleForAddressRange");
    if (!a.cuInit || !a.cuDeviceGetCount || !a.cuDeviceGet || !a.cuDeviceGetAttribute || !a.cuDeviceGetPCIBusId ||
        !a.cuPointerGetAttribute || !a.cuMemGetAddressRange) {
      XLOGF(WARN, "libcuda.so.1 is missing required CUDA Driver API symbols");
      return a;
    }
    a.initResult = a.cuInit(0);
    a.available = a.initResult == kSuccess;
    if (!a.available) XLOGF(DBG, "cuInit(0) failed with CUresult {}", a.initResult);
    return a;
  }();
  return instance;
}

int toErrno(CUresult r) {
  if (r == kSuccess) return 0;
  if (r == kInvalidValue) return -EINVAL;
  if (r == kOutOfMemory) return -ENOMEM;
  if (r == kNoDevice || r == kInvalidDevice) return -ENODEV;
  if (r == kNotSupported || r == kNotInitialized || r == kDeinitialized) return -ENOTSUP;
  return -EIO;
}

int fail(CUresult res, const char *what) {
  XLOGF(WARN, "{} failed with CUresult {}", what, res);
  return toErrno(res);
}

int pciBusId(const Api &a, CUdevice dev, std::string *out) {
  char buf[gdr::kPciBusIdBufLen]{};
  if (CUresult res = a.cuDeviceGetPCIBusId(buf, static_cast<int>(sizeof(buf)), dev); res != kSuccess) {
    return fail(res, "cuDeviceGetPCIBusId");
  }
  buf[sizeof(buf) - 1] = '\0';
  out->clear();
  for (const char *p = buf; *p; ++p) out->push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*p))));
  return 0;
}

}  // namespace

int CudaDriverLoader::probeDevice(int cudaDeviceId, DeviceProbeInfo *out) {
  if (!out) return -EINVAL;
  *out = DeviceProbeInfo{};
  const Api &a = api();
  if (!a.available) return a.loaded && a.initResult == kNoDevice ? -ENODEV : -ENOTSUP;

  int count = 0;
  if (CUresult res = a.cuDeviceGetCount(&count); res != kSuccess) return fail(res, "cuDeviceGetCount");
  if (cudaDeviceId < 0 || cudaDeviceId >= count) return -ENODEV;
  CUdevice dev = 0;
  if (CUresult res = a.cuDeviceGet(&dev, cudaDeviceId); res != kSuccess) return fail(res, "cuDeviceGet");
  std::string bdf;
  if (int rc = pciBusId(a, dev, &bdf); rc < 0) return rc;

  int dmabuf = 0;
  CUresult res = a.cuDeviceGetAttribute(&dmabuf, kDevAttrDmabufSupported, dev);
  if (res != kSuccess && res != kInvalidValue && res != kNotSupported) return fail(res, "cuDeviceGetAttribute");
  out->pciBusId = std::move(bdf);
  out->dmabufSupported = res == kSuccess && dmabuf == 1 && a.cuMemGetHandleForAddressRange;
  return 0;
}

int CudaDriverLoader::exportDmabuf(void *ptr, size_t size, DmabufExport *out) {
  if (!ptr || size == 0 || !out) return -EINVAL;
  *out = DmabufExport{};
  const Api &a = api();
  if (!a.available || !a.cuMemGetHandleForAddressRange) return -ENOTSUP;

  const auto dptr = static_cast<CUdeviceptr>(reinterpret_cast<uintptr_t>(ptr));
  unsigned memType = 0, isManaged = 0;
  CUresult res = a.cuPointerGetAttribute(&memType, kPtrAttrMemoryType, dptr);
  if (res != kSuccess) return res == kNotSupported ? -ENOTSUP : -EINVAL;
  if (memType != kMemoryTypeDevice) {
    XLOGF(WARN, "Pointer {:#x} is not CUDA device memory (memType={})", dptr, memType);
    return -EINVAL;
  }
  if ((res = a.cuPointerGetAttribute(&isManaged, kPtrAttrIsManaged, dptr)) != kSuccess) {
    return fail(res, "cuPointerGetAttribute(IS_MANAGED)");
  }
  if (isManaged) {
    XLOGF(WARN, "Pointer {:#x} is CUDA Managed Memory, which is not supported for GDR DMA-BUF", dptr);
    return -EINVAL;
  }
  int ordinal = -1;
  if ((res = a.cuPointerGetAttribute(&ordinal, kPtrAttrDeviceOrdinal, dptr)) != kSuccess) {
    return fail(res, "cuPointerGetAttribute(DEVICE_ORDINAL)");
  }
  if (ordinal < 0) return -ENODEV;
  CUdevice dev = 0;
  if ((res = a.cuDeviceGet(&dev, ordinal)) != kSuccess) return fail(res, "cuDeviceGet");
  int dmabuf = 0;
  if (a.cuDeviceGetAttribute(&dmabuf, kDevAttrDmabufSupported, dev) != kSuccess || dmabuf != 1) {
    XLOGF(WARN, "CUDA device {} does not support DMA-BUF", ordinal);
    return -ENOTSUP;
  }
  std::string bdf;
  if (int rc = pciBusId(a, dev, &bdf); rc < 0) return rc;

  CUdeviceptr allocBase = 0;
  size_t allocSize = 0;
  if ((res = a.cuMemGetAddressRange(&allocBase, &allocSize, dptr)) != kSuccess) {
    return fail(res, "cuMemGetAddressRange");
  }
  constexpr uint64_t kMax = std::numeric_limits<uint64_t>::max();
  constexpr uint64_t kMask = gdr::kPageSize - 1;
  static_assert((gdr::kPageSize & kMask) == 0, "kPageSize must be a power of 2");
  if (allocSize == 0 || dptr < allocBase || allocBase > kMax - allocSize || dptr - allocBase > allocSize ||
      size > allocSize - (dptr - allocBase) || dptr + size > kMax - kMask) {
    XLOGF(WARN,
          "GPU range [{:#x}, +{:#x}) is outside CUDA allocation [{:#x}, +{:#x})",
          dptr,
          size,
          allocBase,
          allocSize);
    return -EINVAL;
  }
  const uint64_t allocEnd = allocBase + allocSize;
  const uint64_t alignedBase = dptr & ~kMask;
  const uint64_t alignedEnd = (dptr + size + kMask) & ~kMask;
  if (alignedBase < allocBase || alignedEnd > allocEnd) {
    XLOGF(WARN,
          "64 KiB-aligned range [{:#x}, {:#x}) exceeds CUDA allocation [{:#x}, {:#x}); allocate in "
          "64 KiB-aligned, 64 KiB-sized chunks",
          alignedBase,
          alignedEnd,
          allocBase,
          allocEnd);
    return -EINVAL;
  }

  // Best-effort SYNC_MEMOPS; CUDA_ERROR_NOT_SUPPORTED is expected for CUDA VMM / expandable_segments.
  if (a.cuPointerSetAttribute) {
    unsigned one = 1;
    if (CUresult r = a.cuPointerSetAttribute(&one, kPtrAttrSyncMemops, allocBase);
        r != kSuccess && r != kNotSupported) {
      XLOGF(DBG, "cuPointerSetAttribute(SYNC_MEMOPS, {:#x}) returned CUresult {}", allocBase, r);
    }
  }

  int fd = -1;
  res = a.cuMemGetHandleForAddressRange(&fd, alignedBase, alignedEnd - alignedBase, kHandleTypeDmabufFd, 0ULL);
  if (res != kSuccess) return fail(res, "cuMemGetHandleForAddressRange");
  if (fd < 0) return -EIO;

  out->dmabufFd.reset(fd);
  out->pciBusId = std::move(bdf);
  out->alignedIova = alignedBase;
  out->alignedLen = alignedEnd - alignedBase;
  out->viewOffset = dptr - alignedBase;
  out->viewLen = size;
  return 0;
}

}  // namespace hf3fs::lib::api
