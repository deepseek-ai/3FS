#include "CudaContext.h"

#if HF3FS_ENABLE_GDR
#include <bit>
#include <cctype>
#include <folly/ScopeGuard.h>
#include <unistd.h>

#include "Driver.h"
#include "Gdr.ptx.h"
#include "Kernel.h"
#include "PciTopology.h"
#include "common/utils/Crc32c.h"

namespace hf3fs::net {
namespace {
using namespace hf3fs::gdr;

#define CUDA_TRY(call) RETURN_ON_ERROR(check(driver().call, #call))

class ScopedContext {
 public:
  explicit ScopedContext(CUcontext ctx)
      : result(driver().cuCtxPushCurrent(ctx)) {}
  ~ScopedContext() {
    if (result == CUDA_SUCCESS) {
      CUcontext previous;
      auto rc = driver().cuCtxPopCurrent(&previous);
      XLOGF_IF(ERR, rc != CUDA_SUCCESS, "cuCtxPopCurrent failed: {}", int(rc));
    }
  }

  CUresult result;
};

Result<RDMAAffinity> selectDevices(CUdevice device) {
  char bdf[32]{};
  CUDA_TRY(cuDeviceGetPCIBusId(bdf, sizeof(bdf), device));
  std::string id(bdf);
  std::ranges::transform(id, id.begin(), [](unsigned char c) { return std::tolower(c); });
  std::error_code ec;
  auto gpu = std::filesystem::canonical("/sys/bus/pci/devices/" + id, ec);
  if (ec) return MAKE_ERROR_F(StatusCode::kNotSupported, "cannot resolve PCI path for GPU {}: {}", id, ec.message());
  std::vector<PciDevice> devices;
  for (const auto &dev : IBDevice::all()) {
    auto path = std::filesystem::canonical("/sys/class/infiniband/" + dev->name() + "/device", ec);
    if (!ec) devices.push_back({dev->id(), std::move(path)});
  }
  auto affinity = selectHcas(gpu, devices);
  if (!affinity.allowed) return MAKE_ERROR_F(StatusCode::kNotSupported, "no compatible PCIe HCA for GPU {}", id);
  return affinity;
}

struct Worker {
  std::mutex mutex;
  CUstream stream = nullptr;
  CUdeviceptr parts = 0;
  uint32_t *host = nullptr;

  Result<Void> init() {
    CUDA_TRY(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING));
    CUDA_TRY(cuMemAlloc(&parts, kMaxParts * sizeof(uint32_t)));
    CUDA_TRY(cuMemAllocHost(reinterpret_cast<void **>(&host), kMaxParts * sizeof(uint32_t)));
    return Void{};
  }

  void release() {
    if (stream) driver().cuStreamDestroy(stream);
    if (parts) driver().cuMemFree(parts);
    if (host) driver().cuMemFreeHost(host);
  }
};

}  // namespace

struct CudaContext::Impl {
  CUcontext context = nullptr;
  CUmodule module = nullptr;
  CUfunction crc = nullptr;
  CUfunction linear = nullptr;
  bool flush = false;
  RDMAAffinity affinity;
  Worker workers[4];
  std::atomic<unsigned> next{0};

  // Idle buffers do not retain the context; leased views keep it alive.
  std::mutex poolMutex;
  std::vector<RDMABuf> idle;
  size_t reserved = 0;
  static constexpr size_t kBudget = 256u << 20;

  Result<Void> init(CUdevice device) {
    int integrated = 0, major = 0, dma = 0, rdma = 0, ordering = 0, options = 0;
    CUDA_TRY(cuDeviceGetAttribute(&integrated, CU_DEVICE_ATTRIBUTE_INTEGRATED, device));
    CUDA_TRY(cuDeviceGetAttribute(&major, CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MAJOR, device));
    if (integrated || major < 8) return makeError(StatusCode::kNotSupported, "GDR requires a discrete SM80+ GPU");
    CUDA_TRY(cuDeviceGetAttribute(&dma, CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED, device));
    CUDA_TRY(cuDeviceGetAttribute(&rdma, CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_SUPPORTED, device));
    CUDA_TRY(cuDeviceGetAttribute(&ordering, CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_WRITES_ORDERING, device));
    CUDA_TRY(cuDeviceGetAttribute(&options, CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_FLUSH_WRITES_OPTIONS, device));
    flush = ordering < CU_GPU_DIRECT_RDMA_WRITES_ORDERING_OWNER;
    if (!dma || !rdma || (flush && !(options & CU_FLUSH_GPU_DIRECT_RDMA_WRITES_OPTION_HOST))) {
      return makeError(StatusCode::kNotSupported, "GPU lacks DMA-BUF, RDMA or owner visibility");
    }
    auto devices = selectDevices(device);
    RETURN_ON_ERROR(devices);
    affinity = *devices;
    CUDA_TRY(cuModuleLoadData(&module, kGdrPtx));
    CUDA_TRY(cuModuleGetFunction(&crc, module, "crc32cBlocks"));
    CUDA_TRY(cuModuleGetFunction(&linear, module, "linearCombination"));
    for (auto &worker : workers) RETURN_ON_ERROR(worker.init());
    return Void{};
  }

  static void freeWorkspace(RDMABuf buf) {
    auto ptr = reinterpret_cast<CUdeviceptr>(buf.address());
    buf = {};  // Deregister every MR before releasing the allocation.
    auto rc = driver().cuMemFree(ptr);
    XLOGF_IF(ERR, rc != CUDA_SUCCESS, "cuMemFree failed: {}", int(rc));
  }

  ~Impl() {
    if (!context) return;
    ScopedContext guard(context);
    if (guard.result != CUDA_SUCCESS) {
      XLOG(ERR, "CUDA context released before registered buffers");
      return;
    }
    for (auto &buf : idle) freeWorkspace(std::move(buf));
    for (auto &worker : workers) worker.release();
    if (module) driver().cuModuleUnload(module);
  }

  template <class F>
  Result<Void> run(F &&fn, bool alreadySynchronized = false) {
    ScopedContext guard(context);
    RETURN_ON_ERROR(check(guard.result, "cuCtxPushCurrent"));
    auto &worker = workers[next.fetch_add(1, std::memory_order_relaxed) % std::size(workers)];
    std::lock_guard lock(worker.mutex);
    auto result = fn(worker);
    // Drain even after a later launch/copy failed: views may be reused on return.
    if (!result || !alreadySynchronized) CUDA_TRY(cuStreamSynchronize(worker.stream));
    return result;
  }
};

CudaContext::CudaContext()
    : impl_(std::make_unique<Impl>()) {}
CudaContext::~CudaContext() = default;

Result<RDMABuf> CudaContext::Registry::registerBuffer(void *ptr, size_t length) {
  auto address = reinterpret_cast<uintptr_t>(ptr);
  static const auto page = size_t(sysconf(_SC_PAGESIZE));
  if (!address || !length || length > UINTPTR_MAX - address || address % page || length % page) {
    return makeError(StatusCode::kInvalidArg, "register a non-empty, host-page aligned CUDA pool, then sub-slice it");
  }
  if (!driver().ready) return makeError(StatusCode::kNotSupported, "CUDA driver is missing required symbols");
  CUDA_TRY(cuInit(0));
  CUcontext current = nullptr;
  CUDA_TRY(cuCtxGetCurrent(&current));
  if (!current) return makeError(StatusCode::kInvalidArg, "CUDA registration requires a current context");

  CUcontext owner = nullptr;
  CUdevice device = -1, ordinal = -1;
  CUdeviceptr base = 0;
  size_t size = 0;
  unsigned managed = 0, type = 0;
  CUpointer_attribute attrs[] = {CU_POINTER_ATTRIBUTE_CONTEXT,
                                 CU_POINTER_ATTRIBUTE_MEMORY_TYPE,
                                 CU_POINTER_ATTRIBUTE_IS_MANAGED,
                                 CU_POINTER_ATTRIBUTE_DEVICE_ORDINAL,
                                 CU_POINTER_ATTRIBUTE_RANGE_START_ADDR,
                                 CU_POINTER_ATTRIBUTE_RANGE_SIZE};
  void *values[] = {&owner, &type, &managed, &ordinal, &base, &size};
  CUDA_TRY(cuCtxGetDevice(&device));
  CUDA_TRY(cuPointerGetAttributes(std::size(attrs), attrs, values, address));
  if (owner != current || device != ordinal || type != CU_MEMORYTYPE_DEVICE || managed || address < base ||
      length > size || address - base > size - length) {
    return makeError(StatusCode::kInvalidArg, "expected an RDMA-capable device allocation in the current context");
  }
  std::shared_ptr<CudaContext> ctx;
  {
    std::lock_guard lock(mutex_);
    std::erase_if(contexts_, [](const auto &weak) { return weak.expired(); });
    for (auto &weak : contexts_) {
      if (auto found = weak.lock(); found && found->impl_->context == current) {
        ctx = std::move(found);
        break;
      }
    }
    if (!ctx) {
      ctx.reset(new CudaContext);
      ctx->impl_->context = current;
      RETURN_ON_ERROR(ctx->impl_->init(device));
      contexts_.push_back(ctx);
    }
  }
  return ctx->exportBuffer(address, length);
}

Result<RDMABuf> CudaContext::exportBuffer(uintptr_t address, size_t length) {
  unsigned sync = 1;
  CUDA_TRY(cuPointerSetAttribute(&sync, CU_POINTER_ATTRIBUTE_SYNC_MEMOPS, address));
  int fd = -1;
  // Discrete x86 PCIe only. The PCIE override is for dual-path C2C
  // systems, which this backend deliberately does not admit.
  CUDA_TRY(cuMemGetHandleForAddressRange(&fd, address, length, CU_MEM_RANGE_HANDLE_TYPE_DMA_BUF_FD, 0));
  SCOPE_EXIT { close(fd); };
  auto buf =
      RDMABuf::createFromDmaBuf(reinterpret_cast<uint8_t *>(address), length, fd, impl_->affinity, shared_from_this());
  if (!buf) return makeError(StatusCode::kIOError, "no HCA registered the CUDA DMA-BUF");
  return buf;
}

Result<RDMABuf> CudaContext::workspace(size_t length) {
  if (!length || length > Impl::kBudget) return makeError(StatusCode::kNotEnoughMemory, "invalid GDR workspace size");
  static const auto page = size_t(sysconf(_SC_PAGESIZE));
  auto rounded = std::bit_ceil(std::max(length, page));
  RDMABuf buf;
  {
    std::lock_guard lock(impl_->poolMutex);
    auto &idle = impl_->idle;
    if (auto it = std::ranges::find(idle, rounded, &RDMABuf::size); it != idle.end()) {
      buf = std::move(*it);
      std::iter_swap(it, idle.end() - 1);
      idle.pop_back();
      buf.buf_->cuda = shared_from_this();
    } else {
      ScopedContext guard(impl_->context);
      RETURN_ON_ERROR(check(guard.result, "cuCtxPushCurrent"));
      while (impl_->reserved + rounded > Impl::kBudget && !idle.empty()) {
        impl_->reserved -= idle.back().size();
        Impl::freeWorkspace(std::move(idle.back()));
        idle.pop_back();
      }
      if (impl_->reserved + rounded > Impl::kBudget) {
        return makeError(StatusCode::kNotEnoughMemory, "GDR workspace exhausted");
      }
      CUdeviceptr address;
      CUDA_TRY(cuMemAlloc(&address, rounded));
      SCOPE_FAIL { driver().cuMemFree(address); };
      auto result = exportBuffer(address, rounded);
      if (!result) {
        driver().cuMemFree(address);
        RETURN_ERROR(result);
      }
      buf = std::move(*result);
      impl_->reserved += rounded;
    }
  }

  // The lease, not the transaction, controls reuse. Pull tickets and retries
  // can retain subranges after the original view is gone.
  auto *inner = buf.buf_.get();
  auto release = [ctx = shared_from_this(), buf = std::move(buf)](RDMABuf::Inner *) mutable {
    buf.buf_->cuda.reset();
    std::lock_guard lock(ctx->impl_->poolMutex);
    ctx->impl_->idle.push_back(std::move(buf));
  };
  return RDMABuf(std::shared_ptr<RDMABuf::Inner>(inner, std::move(release))).first(length);
}

bool CudaContext::needsFlush() const { return impl_->flush; }

Result<Void> CudaContext::flushWrites() {
  if (!impl_->flush) return Void{};
  ScopedContext guard(impl_->context);
  RETURN_ON_ERROR(check(guard.result, "cuCtxPushCurrent"));
  CUDA_TRY(cuFlushGPUDirectRDMAWrites(CU_FLUSH_GPU_DIRECT_RDMA_WRITES_TARGET_CURRENT_CTX,
                                      CU_FLUSH_GPU_DIRECT_RDMA_WRITES_TO_OWNER));
  return Void{};
}

Result<std::vector<uint32_t>> CudaContext::checksums(std::span<const RDMABuf> buffers) {
  std::vector<uint32_t> result(buffers.size(), ~0u);
  auto status = impl_->run(
      [&](Worker &worker) -> Result<Void> {
        for (size_t start = 0; start < buffers.size();) {
          Batch batch{};
          unsigned parts = 0;
          while (start + batch.count < buffers.size() && batch.count < kMaxRanges) {
            auto &buf = buffers[start + batch.count];
            if (buf.cuda() != this || buf.size() > size_t(kTile) * kMaxParts) {
              return makeError(StatusCode::kInvalidArg, "invalid CUDA checksum range");
            }
            auto count = (buf.size() + kTile - 1) / kTile;
            if (parts + count > kMaxParts) break;
            batch.ranges[batch.count++] = {buf.address(), uint32_t(buf.size()), parts};
            parts += count;
          }
          if (parts) {
            void *args[] = {&batch, &worker.parts};
            CUDA_TRY(cuLaunchKernel(impl_->crc, parts, 1, 1, kThreads, 1, 1, 0, worker.stream, args, nullptr));
            CUDA_TRY(cuMemcpyDtoHAsync(worker.host, worker.parts, parts * sizeof(uint32_t), worker.stream));
            CUDA_TRY(cuStreamSynchronize(worker.stream));
            for (unsigned i = 0; i < batch.count; ++i) {
              auto &range = batch.ranges[i];
              if (!range.size) continue;
              auto &crc = result[start + i];
              crc = worker.host[range.firstBlock];
              for (unsigned pos = kTile; pos < range.size; pos += kTile) {
                auto tail = worker.host[range.firstBlock + pos / kTile];
                crc = ~crc32c::combine(~crc, ~tail, std::min(kTile, range.size - pos));
              }
            }
          }
          start += batch.count;
        }
        return Void{};
      },
      /*alreadySynchronized=*/true);
  RETURN_ON_ERROR(status);
  return result;
}

Result<Void> CudaContext::transform(std::span<const RDMABuf> inputs,
                                    std::span<const RDMABuf> outputs,
                                    std::span<const uint8_t> coefficients) {
  if (inputs.empty() || inputs.size() > kMaxInputs || coefficients.size() != inputs.size() * outputs.size() ||
      inputs.front().size() > UINT32_MAX)
    return makeError(StatusCode::kInvalidArg, "invalid CUDA EC matrix");
  unsigned length = inputs.front().size();
  Equation equation{};
  for (auto &input : inputs) {
    if (input.cuda() != this || input.size() != length) return makeError(StatusCode::kInvalidArg);
    equation.inputs[equation.count++] = input.address();
  }
  return impl_->run([&](Worker &worker) -> Result<Void> {
    for (auto &output : outputs) {
      if (output.cuda() != this || output.size() != length || !length) return makeError(StatusCode::kInvalidArg);
      std::copy_n(coefficients.data(), equation.count, equation.coefficients);
      coefficients = coefficients.subspan(equation.count);
      auto addr = output.address();
      void *args[] = {&equation, &addr, &length};
      CUDA_TRY(cuLaunchKernel(impl_->linear,
                              (length - 1) / kThreads + 1,
                              1,
                              1,
                              kThreads,
                              1,
                              1,
                              0,
                              worker.stream,
                              args,
                              nullptr));
    }
    return Void{};
  });
}

Result<Void> CudaContext::copy(const RDMABuf &dst, const RDMABuf &src, size_t length, bool zeroPad) {
  if (dst.cuda() != this || src.cuda() != this || length > src.size() || length > dst.size()) {
    return makeError(StatusCode::kInvalidArg, "invalid CUDA copy range");
  }
  return impl_->run([&](Worker &worker) -> Result<Void> {
    auto to = reinterpret_cast<CUdeviceptr>(dst.address());
    if (length) CUDA_TRY(cuMemcpyDtoDAsync(to, reinterpret_cast<CUdeviceptr>(src.address()), length, worker.stream));
    if (zeroPad && length < dst.size()) CUDA_TRY(cuMemsetD8Async(to + length, 0, dst.size() - length, worker.stream));
    return Void{};
  });
}

#undef CUDA_TRY

}  // namespace hf3fs::net
#else
namespace hf3fs::net {
namespace {
auto disabled() { return makeError(StatusCode::kNotSupported, "3FS built without HF3FS_ENABLE_GDR"); }
}  // namespace

Result<RDMABuf> CudaContext::Registry::registerBuffer(void *, size_t) { return disabled(); }
Result<RDMABuf> CudaContext::workspace(size_t) { return disabled(); }
bool CudaContext::needsFlush() const { return true; }
Result<Void> CudaContext::flushWrites() { return disabled(); }
Result<std::vector<uint32_t>> CudaContext::checksums(std::span<const RDMABuf>) { return disabled(); }
Result<Void> CudaContext::transform(std::span<const RDMABuf>, std::span<const RDMABuf>, std::span<const uint8_t>) {
  return disabled();
}
Result<Void> CudaContext::copy(const RDMABuf &, const RDMABuf &, size_t, bool) { return disabled(); }

}  // namespace hf3fs::net
#endif
