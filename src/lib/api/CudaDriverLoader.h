#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "lib/common/GdrSocket.h"

namespace hf3fs::lib::api {

struct DmabufExport {
  gdr::ScopedFd dmabufFd{-1};
  std::string pciBusId;  // lowercase PCI BDF
  uint64_t alignedIova = 0;
  uint64_t alignedLen = 0;
  uint64_t viewOffset = 0;
  uint64_t viewLen = 0;
};

struct DeviceProbeInfo {
  std::string pciBusId;  // lowercase PCI BDF
  bool dmabufSupported = false;
};

// Loads the CUDA Driver API via dlopen("libcuda.so.1") with self-contained ABI definitions,
// so libhf3fs_api_shared.so has no compile-time or link-time CUDA dependency.
class CudaDriverLoader {
 public:
  static CudaDriverLoader &instance() {
    static CudaDriverLoader loader;
    return loader;
  }

  // Queries PCI bus ID and DMA-BUF support without creating a CUDA context.
  // Returns 0, -ENOTSUP if libcuda.so.1 is unusable, -ENODEV for an invalid device, or -errno.
  int probeDevice(int cudaDeviceId, DeviceProbeInfo *out);

  // Validates a CUDA device range (host and managed memory are rejected with -EINVAL), aligns it
  // outward to 64 KiB within its allocation and exports a dma-buf FD. Returns 0 or -errno.
  int exportDmabuf(void *ptr, size_t size, DmabufExport *out);

 private:
  CudaDriverLoader() = default;
  CudaDriverLoader(const CudaDriverLoader &) = delete;
  CudaDriverLoader &operator=(const CudaDriverLoader &) = delete;
};

}  // namespace hf3fs::lib::api
