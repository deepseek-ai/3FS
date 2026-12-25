#pragma once

#include <cuda.h>
#include <dlfcn.h>

#include "common/utils/Result.h"

namespace hf3fs::gdr {

// The SDK also runs in processes with no CUDA driver. Resolve the versioned
// names selected by cuda.h only on the first explicit CUDA registration.
struct Driver {
  void *lib = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
  bool ready = lib != nullptr;

  template <typename T>
  T symbol(const char *name) {
    auto fn = lib ? reinterpret_cast<T>(dlsym(lib, name)) : nullptr;
    if (!fn) ready = false;
    return fn;
  }

#define GDR_STRINGIFY(name) #name
#define GDR_FUNCTION(name) decltype(&::name) name = symbol<decltype(&::name)>(GDR_STRINGIFY(name))
  GDR_FUNCTION(cuInit);
  GDR_FUNCTION(cuCtxGetCurrent);
  GDR_FUNCTION(cuCtxGetDevice);
  GDR_FUNCTION(cuCtxPushCurrent);
  GDR_FUNCTION(cuCtxPopCurrent);
  GDR_FUNCTION(cuDeviceGetAttribute);
  GDR_FUNCTION(cuDeviceGetPCIBusId);
  GDR_FUNCTION(cuPointerGetAttributes);
  GDR_FUNCTION(cuPointerSetAttribute);
  GDR_FUNCTION(cuMemGetHandleForAddressRange);
  GDR_FUNCTION(cuFlushGPUDirectRDMAWrites);
  GDR_FUNCTION(cuModuleLoadData);
  GDR_FUNCTION(cuModuleUnload);
  GDR_FUNCTION(cuModuleGetFunction);
  GDR_FUNCTION(cuLaunchKernel);
  GDR_FUNCTION(cuStreamCreate);
  GDR_FUNCTION(cuStreamSynchronize);
  GDR_FUNCTION(cuStreamDestroy);
  GDR_FUNCTION(cuMemAlloc);
  GDR_FUNCTION(cuMemFree);
  GDR_FUNCTION(cuMemcpyDtoHAsync);
  GDR_FUNCTION(cuMemcpyDtoDAsync);
  GDR_FUNCTION(cuMemsetD8Async);
  GDR_FUNCTION(cuMemAllocHost);
  GDR_FUNCTION(cuMemFreeHost);
#undef GDR_FUNCTION
#undef GDR_STRINGIFY
};

inline const Driver &driver() {
  static const Driver api;
  return api;
}

inline Result<Void> check(CUresult result, const char *call) {
  if (result == CUDA_SUCCESS) return Void{};
  return MAKE_ERROR_F(result == CUDA_ERROR_OUT_OF_MEMORY ? StatusCode::kNotEnoughMemory : StatusCode::kIOError,
                      "{} failed with CUDA error {}",
                      call,
                      static_cast<int>(result));
}

}  // namespace hf3fs::gdr
