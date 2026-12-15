# Proposal: GPU Direct RDMA (GDR) for 3FS usrbio

- **Status:** Draft (Revised v2 — Dual-Container DMA-BUF Architecture)
- **Authors:** @SimonCqk
- **Last Updated:** 2026-12-15

---

## 1. Motivation

In the current 3FS `usrbio` implementation, GPU workloads must bounce data through host shared memory (`/dev/shm`): the storage service transfers data to host DRAM via RDMA, and the application copies it between host DRAM and GPU HBM over PCIe. This host bounce doubles PCIe traffic, wastes host memory bandwidth and CPU cycles, and increases tail latency for training dataloaders, checkpointing, and inference KV-cache offloading.

GPU Direct RDMA (GDR) eliminates the host bounce buffer by allowing storage servers to RDMA Read/Write directly from/to GPU HBM over PCIe P2P.

### Why a First-Principles Dual-Container Design Matters

In production AI clusters (Kubernetes / Slurm / Docker), **the 3FS FUSE daemon (`hf3fs_fuse_main`) and training/inference processes run in separate containers on the same host**. Designing GDR strictly from hardware, Linux kernel, and container-isolation first principles yields three invariants:

1. **RDMA PD/QP Ownership (`Container F`):** InfiniBand/RoCE hardware requires every `ibv_mr` used in a transfer to belong to the same `ibv_pd` (and `ibv_context`) as the Queue Pair (`QP`). Because 3FS centralizes storage QPs in `hf3fs_fuse_main` to avoid $R \times S$ QP explosion and keep storage fabric credentials isolated from tenant containers, `Container F` must remain the sole owner of `ibv_context`, `ibv_pd`, `ibv_mr`, and `IBSocket` QPs.
2. **GPU Memory & Container Isolation (`Container T`):** `Container F` is a node-level daemon and must **not** mount `/dev/nvidia*`, link `libcuda.so`/`libcudart.so`, or create CUDA primary contexts (~300–600 MB HBM per GPU, breaking `EXCLUSIVE_PROCESS`, MIG, and `nvidia-smi --gpu-reset`). Conversely, `Container T` must **not** receive `Container F`'s `uverbs cmd_fd` or shared `ibv_pd`.
3. **Kernel-Enforced Lifecycle & Hardware Ordering:** Cross-container memory registration cannot rely on legacy CUDA IPC (`cudaIpcOpenMemHandle` + `nvidia_peermem`, which fails with `EFAULT` on cross-process pointers, fails with `cudaErrorAlreadyMapped` on multiple PyTorch `CUDACachingAllocator` views in the same slab, fails on CUDA VMM `cuMemCreate` / `expandable_segments:True`, breaks under `CUDA_VISIBLE_DEVICES` ordinal remapping, and leaks on crash). Likewise, GPU read visibility requires hardware PCIe flushing—not a device-wide `cudaDeviceSynchronize()`.

This proposal specifies a **Linux DMA-BUF + `AF_UNIX` `SOCK_SEQPACKET` (`SCM_RIGHTS`) + Connection-as-Lease + PCIe-Affine Routing + Same-QP Server GDR Read Flush** architecture that satisfies all three invariants.

---

## 2. Goals and Non-Goals

### Goals

1. **Clean Dual-Container Ownership:** `Container T` exports externally owned CUDA memory as a transient Linux `dma-buf` FD and closes it immediately after `SCM_RIGHTS` transfer; `Container F` registers the MR via `ibv_reg_dmabuf_mr()` on PCIe-affine storage HCAs only and closes the FD immediately, with **zero `/dev/nvidia*` and zero CUDA dependencies** in `Container F`.
2. **Minimal, Unconditional C ABI & First-Class Python/PyTorch Support:** Provide a clean, versioned, unconditionally exported C API (`hf3fs_gdr_probe`, `hf3fs_iov_register`, `hf3fs_iov_unregister`, `hf3fs_iov_mem_type`) plus zero-copy PyTorch tensor bindings—with zero `#ifdef` header divergence, zero CUDA Toolkit build dependencies (`dlopen("libcuda.so.1")` in the client library only), and zero silent fallback to host memory.
3. **Modern CUDA Allocator Compatibility:** Natively support `cudaMalloc`, CUDA VMM (`cuMemCreate`/`cuMemMap`, PyTorch `PYTORCH_CUDA_ALLOC_CONF=expandable_segments:True`), `cudaMallocAsync`, and arbitrary sub-allocation tensor views (with automatic 64 KiB outward alignment and Managed Memory rejection).
4. **Full Multi-GPU / Multi-HCA Bandwidth:** Raise `IBDevice::kMaxDeviceCnt` to 16, add pure-sysfs PCIe topology discovery (`PIX > PXB > PHB > SYS`), sparse `RDMARemoteBuf` rkey serialization, and per-HCA `TransportPool` / `IBSocket` affinity routing so every GPU's traffic stays on its local PCIe-switch HCA.
5. **Hardware-Correct Coherency & Explicit Sparse-Hole Semantics Without CUDA in FUSE:** Use a server-side 1-byte `RDMA_READ` (`FeatureFlags::GDR_READ_FLUSH`) on the same storage RC QP after `RDMA_WRITE`s complete (eliminating user `iovsync`, device-wide `cudaDeviceSynchronize()`, and client loopback QPs), while explicitly rejecting interior sparse-file holes on GPU buffers with `-ENODATA` (`ClientAgentCode::kHoleInIoOutcome`).
6. **Storage Checksum Integrity:** Ensure `FeatureFlags::SERVER_COMPUTE_CHECKSUM` is Head-only and cleared before chain forwarding so Middle/Tail replicas validate Head's materialized checksum rather than overwriting it.

### Non-Goals

1. Legacy proprietary `nvidia.ko` + `nvidia_peermem` cross-process registration (clusters should run `nvidia-open` R515+/R550+, which is NVIDIA's default and mandatory on Hopper/Blackwell).
2. Non-CUDA accelerators (ROCm/Level Zero) in the initial client loader, though the `hf3fs_mem_type` enum, `hf3fs_iov_reg_opts` struct, and DMA-BUF FUSE server are vendor-neutral by construction.
3. Cross-process GPU buffer re-opening (`hf3fs_iovopen_device`)—each process registers its own device buffer with `GdrServer`.

---

## 3. API Design

### 3.1 C ABI (`src/lib/api/hf3fs_usrbio.h`)

All host APIs (`hf3fs_iovcreate`, `hf3fs_iovopen`, `hf3fs_iovwrap`, `hf3fs_iorcreate*`, `hf3fs_prep_io`, `hf3fs_submit_ios`, `hf3fs_wait_for_ios`) remain unchanged.

GDR introduces **four unconditionally declared C functions** (zero `#ifdef HF3FS_ENABLE_GDR` in the public header, safe for C99, C++20, Rust `bindgen`, and Python bindings). External device buffer registration is the primary primitive—no `block_size` dead parameter, no caller-supplied `id[16]`, no redundant `device_id`, and no `hf3fs_iovsync()`:

```c
enum hf3fs_mem_type {
  HF3FS_MEM_HOST = 0,
  HF3FS_MEM_CUDA = 1,
};

#define HF3FS_IOV_REG_ALLOW_RELAXED_ORDERING (1ULL << 0)

struct hf3fs_iov_reg_opts {
  uint32_t struct_size;          // sizeof(struct hf3fs_iov_reg_opts)
  uint32_t mem_type;             // enum hf3fs_mem_type (HF3FS_MEM_CUDA)
  uint64_t flags;                // e.g. HF3FS_IOV_REG_ALLOW_RELAXED_ORDERING
  const char *mount_point;       // target 3FS mount point
  void *ptr;                     // externally owned CUDA device pointer (any alignment)
  size_t size;                   // byte length of the view
};

struct hf3fs_gdr_caps {
  uint32_t struct_size;          // sizeof(struct hf3fs_gdr_caps)
  bool supported;                // true iff client dmabuf + FUSE + affine HCA all succeed
  uint32_t alignment;            // recommended alignment (65536 bytes)
  uint32_t affine_nic_count;     // number of affine storage HCAs for this GPU
  uint64_t max_reg_bytes;        // maximum single registration size
};

// End-to-end capability probe (client dmabuf check + UDS probe to FUSE for this mount/GPU)
int hf3fs_gdr_probe(const char *hf3fs_mount_point,
                    int cuda_device_id,
                    struct hf3fs_gdr_caps *out_caps);

// Register externally owned device memory with FUSE via DMA-BUF FD.
// Auto-detects GPU PCI BDF, auto-generates iov->id, outward-aligns to 64 KiB.
// Never falls back to host memory; returns 0 or -errno.
int hf3fs_iov_register(struct hf3fs_iov *iov, const struct hf3fs_iov_reg_opts *opts);

// Unpublish from FUSE, wait for all in-flight I/Os to drain, and deregister IB MRs.
// Synchronous barrier: once this returns 0, caller may safely cudaFree() the buffer.
// hf3fs_iovdestroy() transparently invokes hf3fs_iov_unregister() for device IOVs.
int hf3fs_iov_unregister(struct hf3fs_iov *iov);

// Returns HF3FS_MEM_CUDA for a registered device IOV, HF3FS_MEM_HOST otherwise.
enum hf3fs_mem_type hf3fs_iov_mem_type(const struct hf3fs_iov *iov);
```

### 3.2 Synchronization Contract (No `hf3fs_iovsync`)

- **Reads (Storage → GPU):** When `FeatureFlags::GDR_READ_FLUSH` is set on a GPU `BatchReadReq`, the storage target posts a 1-byte `RDMA_READ` per unique client MR on the **same `IBSocket` RC QP** after all `RDMA_WRITE`s complete and before sending `BatchReadRsp`. By InfiniBand Architecture Vol 1 §9.5.2.2 and PCIe Ordering Rule A2b, the client HCA's non-posted PCIe Read to GPU BAR1 flushes all prior posted PCIe Writes into GPU HBM before completing. When `hf3fs_wait_for_ios()` returns, data is already visible in GPU HBM—the application may launch dependent CUDA kernels immediately without calling any sync API.
- **Writes (GPU → Storage):** Before calling `hf3fs_prep_io()` / `hf3fs_submit_ios()`, the application synchronizes **only the producer CUDA stream** (`cudaStreamSynchronize(stream)` or `cudaEventSynchronize(event)`). Other concurrent training/NCCL streams on the same GPU are never stalled.

### 3.3 Python / PyTorch API (`hf3fs_py_usrbio` & `hf3fs_fuse/io.py`)

- `gdr_probe(hf3fs_mount_point, cuda_device_id=0)` → dict `{supported, alignment, affine_nic_count, max_reg_bytes}`.
- `make_gpu_iovec(tensor_or_ptr, hf3fs_mount_point, size=None, flags=0)` accepts PyTorch `torch.Tensor` (`data_ptr()` / `nbytes`), `__cuda_array_interface__` objects, or raw `(ptr, size)`.
- The Python wrapper pins a reference to the backing tensor so Python GC cannot free CUDA memory before `hf3fs_iov_unregister()` completes, supports `with make_gpu_iovec(...) as iov:`, and explicitly rejects Python host buffer-protocol access (`memoryview` / `def_buffer`) to prevent CPU dereference `SIGSEGV`.

---

## 4. Architecture

### 4.1 Dual-Container Process & Ownership Model

```text
+--------------------------------------------+       +---------------------------------------------+
|  Container T (Training / Inference)        |       |  Container F (hf3fs_fuse_main)              |
|  Devices: /dev/nvidia* (NO /dev/infiniband)|       |  Devices: /dev/infiniband, /dev/fuse        |
|  CUDA: libcuda.so.1 via dlopen()           |       |  CUDA: NONE (zero /dev/nvidia*, zero CUDA)  |
|                                            |       |                                             |
|  App / PyTorch                             |       |  GdrServer (net::EventLoop, EPOLLET)        |
|   |- CUDA buffer / Tensor (HBM)            |       |   |- SO_PEERCRED auth + per-UID quotas      |
|   |- CudaDriverLoader                      |       |   |- PciTopology (/sys PCIe affinity)       |
|   |   cuMemGetHandleForAddressRange()      |       |   |- ibv_reg_dmabuf_mr() -> ScopedFd.reset()|
|   |- hf3fs_iov_register()                  |       |   `- IovTable::addGpuIov(uuid, uid, IOBuf)  |
|   |   sendmsg(SCM_RIGHTS, dmabuf_fd) ------+-------+--> AF_UNIX SOCK_SEQPACKET (shared UDS dir)  |
|   |   ScopedFd.reset() (immediate close)   |  UDS  |   (discovered via <mnt>/3fs-virt/gdr-sock)  |
|   |                                        |       |                                             |
|   `- USRBIO hf3fs_ior (shared /dev/shm) ---+-------+--> IoRing worker -> StorageClientImpl       |
|       prep_io(iov.id, bufOff) / wait       |  SHM  |    |- TransportPool (per-HCA preferredDev)  |
+---------------------+----------------------+       |    `- RDMA Read/Write + 1B GDR_READ_FLUSH   |
                      |                              +----------------------+----------------------+
======================|========== Linux Kernel (>= 5.12) ===================|=======================
                      |                                                     |
           nvidia-open (dma_buf_ops) <---- dma_buf_attachment ----> mlx5_ib (ibv_reg_dmabuf_mr)
           dma_buf_move_notify()           (kernel-pinned)                 |
                      |                                                    | PCIe P2P DMA
                  [ GPU HBM ] <=====================================> [ Storage HCA ] <== IB/RoCE ==> [ 3FS Storage Nodes ]
```

### 4.2 Descriptor Ownership & Fault-Recovery Invariants

| Resource | Single Authoritative Owner | Lifetime & Cleanup Guarantee |
|---|---|---|
| **GPU VRAM allocation** | Container T (application / PyTorch) | Never freed by 3FS. If freed prematurely or on `SIGKILL`, `nvidia-open` dynamic `dma-buf` invokes `dma_buf_move_notify()`, immediately revoking the hardware MKey in `mlx5_ib`. |
| **Transient `dmabuf_fd`** | Neither container long-term | Container T calls `close(dmabuf_fd)` immediately after `sendmsg(SCM_RIGHTS)`. Container F calls `close(dmabuf_fd)` immediately after `ibv_reg_dmabuf_mr()` (kernel `ib_umem_dmabuf_get()` holds a `struct dma_buf` reference tied strictly to the `ibv_mr`). Zero FD leakage in either container. |
| **`ibv_mr` / `ibv_pd` / `QP`** | Container F (`hf3fs_fuse_main`) | Bound to the client's UDS `SOCK_SEQPACKET` session on `net::EventLoop`. Normal `kUnregister` removes from `IovTable` and defers `ibv_dereg_mr()`, quota release, and `UnregisterRsp` to the `std::shared_ptr<IOBuffer>` custom deleter once all in-flight `GpuBufForIO` handles drop. Client crash/disconnect delivers `EPOLLRDHUP`/`EOF`, automatically unpublishing and draining all session MRs. FUSE crash closes `uverbs` FD, releasing all kernel `dma_buf` pins immediately. |
| **Control-plane identity** | `SO_PEERCRED` UID/GID + UDS session | Immune to PID namespace isolation, multi-threaded TID vs TGID mismatch, read-only mounts, and `ls /3fs-virt/iovs` `releasedir` side effects. |

---

## 5. Detailed Design

### 5.1 Zero-CUDA Build & Dynamic Client Driver Loading

- **Build (`cmake/Gdr.cmake`):** 3FS never searches for `CUDAToolkit` and never links `CUDA::cudart` or `CUDA::cuda_driver`. `cmake/Gdr.cmake` only probes `libibverbs` via `check_symbol_exists(ibv_reg_dmabuf_mr "infiniband/verbs.h" HF3FS_HAVE_IBV_REG_DMABUF_MR)`. Every binary (`hf3fs_fuse_main`, `storage_main`, `meta_main`, `mgmtd_main`, `libhf3fs_api_shared.so`) has **zero `DT_NEEDED` on `libcuda` or `libcudart`**.
- **Client Loader (`src/lib/api/CudaDriverLoader.{h,cc}`):** Embeds self-contained NVIDIA Driver C ABI constants and lazily `dlopen("libcuda.so.1", RTLD_LAZY | RTLD_LOCAL)` + `cuInit(0)` via `std::call_once`:
  - `probeDevice(cuda_device_id)`: calls `cuDeviceGet`, `cuDeviceGetPCIBusId`, and `cuDeviceGetAttribute(CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED)` **without creating a CUDA context**.
  - `exportDmabuf(ptr, size)`: verifies `CU_POINTER_ATTRIBUTE_MEMORY_TYPE == CU_MEMORYTYPE_DEVICE` and **`CU_POINTER_ATTRIBUTE_IS_MANAGED == 0`** (rejecting Managed Memory), queries `cuMemGetAddressRange()`, outward-aligns `[ptr, ptr + size)` to 64 KiB within the underlying allocation, best-effort sets `CU_POINTER_ATTRIBUTE_SYNC_MEMOPS = 1` (ignoring `CUDA_ERROR_NOT_SUPPORTED` for VMM allocations), and calls `cuMemGetHandleForAddressRange(..., CU_MEM_RANGE_HANDLE_TYPE_DMA_BUF_FD, 0)`.

### 5.2 Control-Plane UDS Protocol (`src/lib/common/GdrProtocol.h`, `src/fuse/GdrServer.{h,cc}`)

`GdrServer` runs non-blocking sessions on `net::EventLoop` (`EPOLLET`, zero dedicated polling or drain threads) and listens on an `AF_UNIX` `SOCK_SEQPACKET` pathname socket placed in a directory bind-mounted into both containers (discovered via `HF3FS_GDR_SOCK_PATH` or read-only virtual symlink `<mount>/3fs-virt/gdr-sock`, inode `InodeId::gdrSock()`). Pathname sockets work across isolated PID, IPC, Network, and Mount namespaces without `--ipc=host` or `--pid=host`.

Fixed-size standard-layout messages (`kProtocolMagic = 0x33465347`, `kProtocolVersion = 1`):

- **`Op::kProbe`:** `{ pciBusId[32] }` → `{ errNo, alignment, affineNicCount, affineDevMask, maxRegBytes, supported }`
- **`Op::kRegister` (+ `SCM_RIGHTS` `dmabuf_fd`):** `{ pciBusId[32], alignedIova, alignedLen, viewOffset, viewLen, flags }` → `{ errNo, affineDevMask, iovId[16] }`
  - Validates `alignedIova != 0`, 64 KiB alignment of `alignedIova`/`alignedLen`, `alignedLen <= maxRegBytes`, view bounds, normalized PCI BDF, and per-UID count/byte quotas (`max_iovs_per_uid`, `max_bytes_per_uid`).
  - Wraps received FD in `ScopedFd`, calls `RDMABuf::createFromDmabuf()` on affine HCAs only, closes FD immediately, wraps the resulting `IOBuffer` in a `std::shared_ptr<IOBuffer>` with an `IovRelease` custom deleter, and inserts into `IovTable::addGpuIov(uuid, uid, buf)`.
- **`Op::kUnregister`:** `{ iovId[16] }` → `{ errNo }`
  - Marks `replyOnRelease = true`, removes entry via `IovTable::rmGpuIov()`, and drops the session's `shared_ptr<IOBuffer>`. When the last reference drops (immediately if idle, or asynchronously on the finishing `ioRingWorker` thread without blocking `GdrServer`'s `EventLoop`), `IovRelease` runs `ibv_dereg_mr()`, reclaims UID quota, and sends `UnregisterRsp{errNo = 0}`.

### 5.3 PCIe Topology Affinity, Sparse RKeys & Per-HCA Routing

- **16-HCA Capacity & Sparse RKeys (`IBDevice.h`, `RDMABuf.{h,cc}`):**
  - `IBDevice::kMaxDeviceCnt` is raised from `4` to `16` to support 8-GPU/8-NIC and 16-NIC hosts.
  - `RDMABuf::createFromDmabuf()` registers MRs **only on the GPU's affine HCA(s)** and stores `IBDevice::Ptr` references inside `RDMABuf::Inner` so deregistration remains safe even during shutdown.
  - `SerdeMethod<RDMARemoteBuf>` serializes only populated slots (`devId >= 0`) instead of breaking at the first `-1`, preserving exact wire compatibility for dense host buffers while supporting sparse GPU rkeys.
- **Pure-Sysfs PCIe Topology (`PciTopology.{h,cc}`):**
  - Resolves canonical sysfs paths under `/sys/bus/pci/devices/<bdf>` and `/sys/class/infiniband/<dev>/device` (zero CUDA/NVML dependency).
  - Ranks HCAs by tier: **`PIX`** (shared PCIe switch) > **`PXB`** (shared root complex) > **`PHB`** (same NUMA node) > **`SYS`** (cross-socket), filtered by `IBConfig::gdr_max_pcie_tier` (default `PHB`), selecting only the best available tier.
- **Per-HCA Connection Routing (`TransportPool`, `IOWorker`, `IBConnect`, `StorageClientImpl`):**
  - `UserRequestOptions::preferredIbDevId` flows through `StorageMessenger` → `Client::serdeCtx` → `ClientContext` → `IOWorker` → `TransportPool` (partitioned by `(Address, preferredIbDevId)`) → `Transport` (preserved across retries) → `IBSocket::connect` → `IBQueryRsp::selectDevice` (strictly filtering local HCA to `preferredIbDevId`).
  - `StorageClientImpl::groupOpsByNodeId` groups `ReadIO`s and `WriteIO`s by `(NodeId, affinity)` (encoding `preferredIbDevId` and `isDeviceMemory`), keeping host and GPU batches cleanly separated so host reads retain inline transfers and client CPU checksums while GPU I/Os route 100% over their affine HCA.

### 5.4 Same-QP Server-Side GDR Read Flush & Sparse-Hole Semantics

1. **Same-QP 1-Byte GDR Read Flush (`FeatureFlags::GDR_READ_FLUSH`, `StorageOperator::batchRead`):**
   - When `StorageClient::Config::enable_gdr_read_flush` is enabled (default `true`), `StorageClientImpl` sets `FeatureFlags::GDR_READ_FLUSH` (`32`) on GPU `BatchReadReq`s.
   - In `StorageOperator::batchRead`, after `writeBatch.post()` finishes all `RDMA_WRITE`s into GPU HBM, the storage server posts a 1-byte `RDMA_READ` (`ctx.readTransmission()`, throttled by `concurrentRdmaReadSemaphore_`) on the **exact same `IBSocket` RC QP** for each deduplicated remote `rkeys()` entry before sending `BatchReadRsp`.
   - By InfiniBand Architecture Vol 1 §9.5.2.2 and PCIe Ordering Rule A2b, the client HCA's non-posted PCIe Read against GPU BAR1 cannot pass earlier posted PCIe Writes on the same HCA/PCIe path, guaranteeing HBM visibility before `BatchReadRsp` arrives—with **zero** extra client loopback QPs/MRs and **zero** post-RPC client flush round-trip.
2. **Explicit Interior Sparse-Hole Rejection on GPU Buffers (`PioV::zeroReadRange`):**
   - Trailing short reads / unallocated chunks at EOF succeed normally on GPU buffers and return actual bytes read without touching trailing device memory.
   - Interior sparse-file holes (unallocated chunks strictly preceding written data within the same read range) cannot be CPU-`memset` without CUDA and return `ClientAgentCode::kHoleInIoOutcome` (`-ENODATA` in `cqe.result`, matching `HF3FS_IOR_FORBID_READ_HOLES`), avoiding pinned zero-fill host buffers and loopback state machines for an unused case in dense AI training datasets, checkpoints, and KV-cache blobs.

### 5.5 Hot-Path Efficiency & Storage Protocol Correctness

- **Zero Coroutine Heap Allocation per GPU SQE:** `GpuBufForIO` (`std::shared_ptr<IOBuffer>` + byte slice) is resolved synchronously via `std::get_if` in `IoRing::process()`.
- **Zero-Alloc `IovTable::lookupBufs` & SHM TOCTOU Elimination:** `IoRing::process()` snapshots SQEs and `IoArgs` once with explicit `0 <= sqe.index < entries` bounds validation, and eliminates the per-batch `std::vector<IovLookupRequest>` heap allocation.
- **Head-Only `SERVER_COMPUTE_CHECKSUM` (`StorageOperator.{h,cc}`, `ReliableForwarding.cc`):**
  - GPU writes with checksum enabled send `ChecksumInfo{targetType, 0}` + `FeatureFlags::SERVER_COMPUTE_CHECKSUM` (`16`).
  - `StorageOperator` validates preconditions (`fromClient && target->isHead`, `isWrite()`, `checksum.type != NONE`, `rdmabuf.size() >= length`, not `BYPASS_RDMAXMIT` without inline) *before* acquiring chunk locks or staging RDMA.
  - Head materializes `CRC32C` over its staged host buffer and **clears `FeatureFlags::SERVER_COMPUTE_CHECKSUM`** before forwarding to Middle/Tail (also cleared in `ReliableForwarding::doForward` as defense-in-depth). Non-Head replicas reject `SERVER_COMPUTE_CHECKSUM` and verify incoming bytes against Head's checksum, eliminating both $N\times$ CPU waste and silent replica divergence.
- **GPU Read Checksum Skip:** Because GPU read batches are partitioned separately from host batches, `StorageClientImpl` sends `ChecksumType::NONE` for GPU reads rather than making storage servers compute CRC32C values that the client discards.

---

## 6. Usage Examples

### A. C API (Registering an External CUDA Buffer / Slab)

```c
#include <cuda_runtime.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

#include "hf3fs_usrbio.h"

int run_gdr_example(const char *mount_point, const char *file_path) {
  struct hf3fs_gdr_caps caps = { .struct_size = sizeof(caps) };
  int rc = hf3fs_gdr_probe(mount_point, /*cuda_device_id=*/0, &caps);
  if (rc != 0 || !caps.supported) {
    return rc != 0 ? rc : -ENOTSUP;
  }

  const size_t kBytes = 128ULL << 20;  // 128 MiB GPU slab
  void *gpu_buf = NULL;
  cudaMalloc(&gpu_buf, kBytes);

  struct hf3fs_iov iov = {0};
  struct hf3fs_iov_reg_opts opts = {
      .struct_size = sizeof(opts),
      .mem_type = HF3FS_MEM_CUDA,
      .flags = HF3FS_IOV_REG_ALLOW_RELAXED_ORDERING,
      .mount_point = mount_point,
      .ptr = gpu_buf,
      .size = kBytes,
  };
  rc = hf3fs_iov_register(&iov, &opts);
  if (rc != 0) {
    cudaFree(gpu_buf);
    return rc;
  }

  struct hf3fs_ior ior = {0};
  hf3fs_iorcreate4(&ior, mount_point, 64, /*for_read=*/true, 0, 0, -1, 0);

  int fd = open(file_path, O_RDONLY);
  hf3fs_reg_fd(fd, 0);

  // Storage -> Affine HCA -> GPU HBM (zero host copies)
  hf3fs_prep_io(&ior, &iov, /*read=*/true, iov.base, fd, /*off=*/0, kBytes, NULL);
  hf3fs_submit_ios(&ior);

  struct hf3fs_cqe cqe;
  hf3fs_wait_for_ios(&ior, &cqe, 1, 1, NULL);
  // Data is already flushed to GPU HBM; launch CUDA kernels directly.

  hf3fs_dereg_fd(fd);
  close(fd);
  hf3fs_iordestroy(&ior);
  hf3fs_iov_unregister(&iov);  // Synchronous drain + ibv_dereg_mr barrier
  cudaFree(gpu_buf);           // Safe immediately after unregister returns 0
  return 0;
}
```

### B. Python / PyTorch Integration

```python
import os
import torch
from hf3fs_fuse import io as h3fio

mount = "/mnt/3fs"
caps = h3fio.gdr_probe(mount, cuda_device_id=0)
assert caps["supported"], f"GDR unavailable: {caps}"

# Works with standard cudaMalloc, PyTorch CUDACachingAllocator slabs, and expandable_segments (VMM)
tensor = torch.empty((1024, 1024, 32), dtype=torch.float32, device="cuda:0")

fd = os.open(f"{mount}/checkpoints/weights.bin", os.O_RDONLY)
h3fio.register_fd(fd)
ior = h3fio.make_ioring(mount, entries=64, for_read=True)

with h3fio.make_gpu_iovec(tensor, mount, flags=h3fio.IOV_REG_ALLOW_RELAXED_ORDERING) as iov:
    ior.prepare(iov[:], True, fd, 0)
    cqes = ior.submit().wait(min_results=1)
    assert cqes[0].result == tensor.nbytes
    # Immediately consume tensor in PyTorch — no device-wide sync required
    checksum = tensor.sum().item()

h3fio.deregister_fd(fd)
os.close(fd)
```

For writes from a PyTorch stream, call `stream.synchronize()` (only on the producer stream) before `ior.prepare(...)` / `ior.submit()`.

---

## 7. Alternatives Considered & Known Constraints

1. **Why DMA-BUF (`ibv_reg_dmabuf_mr`) replaced CUDA IPC + `nvidia_peermem`:**
   - The initial v1 draft proposed `cudaIpcOpenMemHandle` + `nvidia_peermem` + FUSE `.gdr` symlinks. In dual-container production deployments, `nvidia_p2p_get_pages()` rejects cross-process IPC pointers with `EFAULT`, `cudaIpcOpenMemHandle` fails with `cudaErrorAlreadyMapped` on multiple sub-allocations in the same PyTorch allocator slab, CUDA VMM (`expandable_segments:True`) is unsupported, `CUDA_VISIBLE_DEVICES` breaks ordinal matching, and `hf3fs_fuse_main` must mount all GPUs and pin 2.4–4.8 GB HBM in persistent CUDA primary contexts.
   - Linux DMA-BUF + `SCM_RIGHTS` solves all of these simultaneously with a kernel-native abstraction that works across container namespaces and keeps `Container F` completely CUDA-free.
2. **Why `ibv_import_device` / `ibv_import_pd` / `ibv_import_mr` was not chosen as the primary path:**
   - While `rdma-core` import/export allows `Container T` to call `ibv_reg_mr` on an imported PD, `Container F`'s `IBSocket` QPs share `IBDevice::pd_`; handing `Container F`'s `uverbs cmd_fd` and shared `pd->handle` to `Container T` breaks multi-tenant isolation and introduces split MR-destruction ownership (`ibv_unimport_mr` does not destroy kernel objects).
3. **Host Driver Prerequisite (`nvidia-open`):**
   - Linux `dma_buf_export` is `EXPORT_SYMBOL_GPL`, so DMA-BUF export requires NVIDIA Open Kernel Modules (`nvidia-open` R515+/R550+) and Linux ≥ 5.12 + `rdma-core` ≥ 34.
4. **64 KiB Alignment & Allocation Bounds:**
   - `CudaDriverLoader` automatically outward-aligns arbitrary views to 64 KiB; the aligned range must lie inside the underlying CUDA allocation reported by `cuMemGetAddressRange()`. Managed/Unified memory (`cudaMallocManaged`) is explicitly rejected (`-EINVAL`).
5. **High-Frequency Registration Guidance:**
   - `ibv_reg_dmabuf_mr` is a control-plane operation. Applications performing high-IOPS transfers should register long-lived GPU staging slabs or allocator pools once and slice them via `hf3fs_prep_io()` offsets rather than registering/unregistering per I/O.
