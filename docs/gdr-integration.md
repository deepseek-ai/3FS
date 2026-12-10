# GPU Direct RDMA (GDR) Integration Guide

## 1. Overview & Dual-Container Architecture

3FS implements GPU Direct RDMA (GDR) over Linux **DMA-BUF** (`ibv_reg_dmabuf_mr`) and an `AF_UNIX` `SOCK_SEQPACKET` control channel with `SCM_RIGHTS` file-descriptor passing. The design strictly decouples GPU ownership from storage RDMA ownership so training/inference workloads and the 3FS FUSE daemon run in completely isolated containers:

- **Container T (Training / Inference)**: Owns the GPUs and CUDA contexts (`/dev/nvidia*`, `libcuda.so.1`). Links `libhf3fs_api_shared.so` (or `hf3fs_py_usrbio`), which dynamically loads `libcuda.so.1` via `dlopen`. Exports a transient `dma-buf` FD for an externally owned CUDA buffer, passes it to Container F over a shared Unix domain socket via `SCM_RIGHTS`, and **immediately closes** its local `dma-buf` FD. Needs **no** `/dev/infiniband`, **no** RDMA verbs, and **no** `ibv_mr` ownership.
- **Container F (`hf3fs_fuse_main`)**: Owns the storage InfiniBand / RoCE HCAs (`/dev/infiniband`, `ibv_pd`, `ibv_mr`, and storage RC QPs). Has **zero** `/dev/nvidia*` devices, **zero** CUDA libraries, and **zero** CUDA contexts. Receives the `dma-buf` FD on `GdrServer`, selects PCIe-affine storage HCAs via host sysfs, calls `ibv_reg_dmabuf_mr()`, **immediately closes** the `dma-buf` FD, and drives RDMA data transfers directly between 3FS storage nodes and GPU HBM.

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

### Why `dma-buf` + `SCM_RIGHTS` + Connection-as-Lease

| Problem | Legacy CUDA IPC + `nvidia_peermem` | 3FS DMA-BUF + `SCM_RIGHTS` + Connection-as-Lease |
|---|---|---|
| **Cross-container `ibv_mr` ownership** | Requires Container F to mount `/dev/nvidia*`, run a CUDA context, call `cuIpcOpenMemHandle`, and share PID/IPC visibility. | `dma-buf` is a kernel `struct file` transferred over `SCM_RIGHTS`. Container F calls `ibv_reg_dmabuf_mr()` directly with **zero** GPU devices or CUDA libraries. |
| **CUDA VMM & PyTorch `CUDACachingAllocator`** | `cuIpcGetMemHandle` fails on CUDA Virtual Memory Management (`cuMemCreate`/`cuMemMap`) used by `PYTORCH_CUDA_ALLOC_CONF=expandable_segments:True`. | `cuMemGetHandleForAddressRange(..., CU_MEM_RANGE_HANDLE_TYPE_DMA_BUF_FD, 0)` natively supports `cudaMalloc`, CUDA VMM / `expandable_segments`, and sub-allocation tensor views. |
| **`CUDA_VISIBLE_DEVICES` isolation & crash cleanup** | CUDA device ordinals differ across containers; crashed clients leak imported mappings without `--pid=host` polling. | Container T sends the hardware PCI Bus-Device-Function (`dddd:bb:dd.f`, immune to ordinal remapping). Each client holds a persistent `SOCK_SEQPACKET` session to `GdrServer`: process exit or `SIGKILL` immediately delivers UDS EOF, triggering automatic drain and `ibv_dereg_mr()`. |

### Control-Plane Wire Protocol

`GdrServer` (`src/fuse/GdrServer.h`) and `UsrbIoGdr` (`src/lib/api/UsrbIoGdr.cc`) exchange fixed-size, standard-layout packets (`src/lib/common/GdrProtocol.h`) over `AF_UNIX` `SOCK_SEQPACKET` (`kProtocolMagic = 0x33465347` / `"3FSG"`, `kProtocolVersion = 1`):

- **`Op::kProbe` (1)**: `ProbeReq { pciBusId[32] }` -> `ProbeRsp { errNo, alignment, affineNicCount, affineDevMask, maxRegBytes, supported }`.
- **`Op::kRegister` (2)**: `RegisterReq { pciBusId[32], alignedIova, alignedLen, viewOffset, viewLen, flags }` + 1 `SCM_RIGHTS` `dma-buf` FD -> `RegisterRsp { errNo, affineDevMask, iovId[16] }`.
- **`Op::kUnregister` (3)**: `UnregisterReq { iovId[16] }` -> `UnregisterRsp { errNo }`.

---

## 2. Prerequisites & Container Deployment

### Host OS, Kernel, RDMA, and GPU Driver

- **Linux kernel >= 5.12** with `mlx5_ib` DMA-BUF MR support (`CONFIG_DMABUF_MOVE_NOTIFY`, `CONFIG_PCI_P2PDMA`, `CONFIG_INFINIBAND_ON_DEMAND_PAGING`).
- **`rdma-core` >= 34** providing `ibv_reg_dmabuf_mr()` in `libibverbs` (`infiniband/verbs.h`).
- **NVIDIA Open Kernel Modules (`nvidia-open`)** R515+ (R550+ recommended) exposing `CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED == 1` and `cuMemGetHandleForAddressRange` in `libcuda.so.1`. Proprietary `nvidia.ko` does **not** support DMA-BUF export (`nvidia_peermem` is **not** used).
- **RDMA HCAs** supporting DMA-BUF MRs (e.g., NVIDIA ConnectX-5/6/7 via `mlx5_ib`) with PCIe P2P enabled between GPUs and storage HCAs.

### Zero CUDA Toolkit Build Requirement

3FS has **zero compile-time or link-time CUDA dependencies**. No CUDA Toolkit, `nvcc`, `cuda.h`, `libcudart`, or `libcuda` is needed on build hosts or in Container F:

- `cmake/Gdr.cmake` probes only `libibverbs` for `ibv_reg_dmabuf_mr`:
  ```cmake
  check_symbol_exists(ibv_reg_dmabuf_mr "infiniband/verbs.h" HF3FS_HAVE_IBV_REG_DMABUF_MR)
  ```
  When present, `target_add_gdr_support()` defines `HF3FS_HAVE_IBV_REG_DMABUF_MR=1` on `common` / `hf3fs_common_shared`. When absent, `IBDevice::regDmabufMemory()` returns `nullptr` with `errno = ENOTSUP`.
- `CudaDriverLoader` (`src/lib/api/CudaDriverLoader.h`) embeds self-contained NVIDIA C ABI definitions and calls `dlopen("libcuda.so.1", RTLD_LAZY | RTLD_LOCAL)` lazily at runtime inside the client library (`hf3fs_api` / `libhf3fs_api_shared.so`) only.
- **Zero `DT_NEEDED` on `libcudart` or `libcuda`** in `hf3fs_fuse_main`, `storage_main`, `libhf3fs_api_shared.so`, and `hf3fs_py_usrbio`.

### Dual-Container Mount Setup

Neither `--ipc=host` nor `--pid=host` is required.

| Resource | Container F (`hf3fs_fuse_main`) | Container T (Training / Inference) |
|---|---|---|
| `/dev/infiniband` | **Required** (storage HCAs) | **Not required** |
| `/dev/fuse` | **Required** (FUSE mount) | **Not required** |
| `/dev/nvidia*` & `libcuda.so.1` | **Not required** (keep unmounted) | **Required** (NVIDIA Container Toolkit) |
| 3FS mountpoint (e.g., `/mnt/3fs`) | Mounts FUSE with `rshared` / `Bidirectional` propagation | Bind-mounts `/mnt/3fs` with `rslave` / `HostToContainer` |
| Shared UDS directory (e.g., `/run/hf3fs-gdr`) | Bind-mount read-write; set `[gdr].sock_path = '/run/hf3fs-gdr/gdr.sock'` | Bind-mount at the same path (or override with `HF3FS_GDR_SOCK_PATH`) |
| Shared `/dev/shm` | Bind-mount shared host/pod `tmpfs` (for USRBIO `hf3fs_ior` rings and submit semaphores) | Bind-mount the same `/dev/shm` `tmpfs` |
| `RLIMIT_MEMLOCK` | `unlimited` (`--ulimit memlock=-1`) | Default (no IB MR registration in Container T) |
| `/sys` | Read-only host `/sys` (for PCIe topology lookup in `PciTopology`) | Standard container `/sys` |

### Configuration Knobs

#### 1. `FuseConfig` `[gdr]` section (`hf3fs_fuse_main.toml`)

```toml
[gdr]
enable = true
sock_path = '/run/hf3fs-gdr/gdr.sock'  # Empty => /tmp/hf3fs-gdr-<16-hex-mount-hash>.sock
sock_mode = 438                        # 0666 octal (applied via chmod)
max_iovs_per_uid = 1024                # Exceeding returns -EMFILE
max_bytes_per_uid = '64GB'             # Aligned registered bytes per UID; exceeding returns -ENOMEM
max_reg_bytes = '16GB'                 # Max single registration view size; exceeding returns -EINVAL
allow_relaxed_ordering = true          # Server-side gate for IBV_ACCESS_RELAXED_ORDERING
```

- When `sock_path` is empty, `FuseClients::init()` binds `/tmp/hf3fs-gdr-<16-hex-hash>.sock` (hash of the normalized mountpoint). For dual-container deployments, always set an explicit `sock_path` inside the shared UDS directory.
- If an explicitly configured `sock_path` fails to bind, `hf3fs_fuse_main` fails startup. If the empty-config default path fails to bind, FUSE logs a warning and continues with GDR disabled.

#### 2. `IBConfig` `[ib_devices]` GDR knobs (`hf3fs_fuse_main_launcher.toml`, or `hf3fs_fuse_main.toml` without `ENABLE_FUSE_APPLICATION`)

```toml
[ib_devices]
gdr_max_pcie_tier = 'PHB'              # 'PIX' | 'PXB' | 'PHB' | 'SYS' (default 'PHB')
gdr_allow_relaxed_ordering = true      # ANDed with [gdr].allow_relaxed_ordering and caller flag
```

**Relaxed Ordering Gate**: `IBV_ACCESS_RELAXED_ORDERING` is enabled on a DMA-BUF MR only when **all three** are set:
1. `[gdr].allow_relaxed_ordering = true`
2. `[ib_devices].gdr_allow_relaxed_ordering = true`
3. Caller passes `HF3FS_IOV_REG_ALLOW_RELAXED_ORDERING` in `opts.flags` (otherwise strict PCIe ordering `IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ` is used).

#### 3. `StorageClient::Config` `[storage]` (`hf3fs_fuse_main.toml`)

```toml
[storage]
enable_gdr_read_flush = true           # Hot-updatable; sets FeatureFlags::GDR_READ_FLUSH on GPU batchRead
```

#### 4. Client UDS Socket Auto-Discovery

`discoverGdrSockPath(mountPoint)` (`src/lib/common/GdrSocket.h`) resolves the socket path in order:
1. **`HF3FS_GDR_SOCK_PATH` environment variable** (if non-empty, used verbatim — useful when Container T mounts the UDS directory at a different path than Container F).
2. **`readlink("<mount_point>/3fs-virt/gdr-sock")`**: Whenever `GdrServer` is active, FUSE exposes `/3fs-virt/gdr-sock` as a read-only (`0444`) virtual symlink pointing to `GdrServer::sockPath()`.

If neither resolves and `<mount_point>/3fs-virt` exists, the client returns `-ENOTSUP` (causing `hf3fs_gdr_probe()` to succeed with `supported = false`); if the mountpoint itself does not exist, it returns `-ENOENT`.

---

## 3. C API & Python / PyTorch API Reference

### C API (`#include <hf3fs_usrbio.h>`)

All GDR symbols are unconditionally declared in `src/lib/api/hf3fs_usrbio.h` and exported by `libhf3fs_api_shared.so` / `hf3fs_api`.

#### Types & Constants

```c
enum hf3fs_mem_type {
  HF3FS_MEM_HOST = 0,
  HF3FS_MEM_CUDA = 1,
};

#define HF3FS_IOV_REG_ALLOW_RELAXED_ORDERING (1ULL << 0)

struct hf3fs_iov_reg_opts {
  uint32_t struct_size;    // MUST be sizeof(struct hf3fs_iov_reg_opts)
  uint32_t mem_type;       // MUST be HF3FS_MEM_CUDA
  uint64_t flags;          // 0 or HF3FS_IOV_REG_ALLOW_RELAXED_ORDERING
  const char *mount_point; // 3FS FUSE mount point
  void *ptr;               // Externally owned CUDA device pointer
  size_t size;             // View size in bytes (> 0)
};

struct hf3fs_gdr_caps {
  uint32_t struct_size;    // MUST be sizeof(struct hf3fs_gdr_caps)
  bool supported;          // true iff local CUDA DMA-BUF AND FUSE affine HCA both ready
  uint32_t alignment;      // Required DMA-BUF export granularity (65536 bytes)
  uint32_t affine_nic_count; // Number of best-tier PCIe-affine IB HCAs for this GPU
  uint64_t max_reg_bytes;  // Server [gdr].max_reg_bytes limit
};
```

#### Functions

```c
int hf3fs_gdr_probe(const char *hf3fs_mount_point,
                    int cuda_device_id,
                    struct hf3fs_gdr_caps *out_caps);

int hf3fs_iov_register(struct hf3fs_iov *iov,
                       const struct hf3fs_iov_reg_opts *opts);

int hf3fs_iov_unregister(struct hf3fs_iov *iov);

enum hf3fs_mem_type hf3fs_iov_mem_type(const struct hf3fs_iov *iov);
```

- **`hf3fs_gdr_probe`**: Probes end-to-end DMA-BUF GDR capability **without creating a CUDA context**. Returns `0` on success (inspect `out_caps->supported`), or `-errno` on invalid arguments (`-EINVAL`), invalid/missing CUDA device ordinal (`-ENODEV`), missing mountpoint (`-ENOENT`), or UDS transport failure (`-ECONNREFUSED`, `-EACCES`, `-ECONNRESET`, `-EPROTO`). Returns `0` with `out_caps->supported = false` if `libcuda.so.1` is absent, `CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED == 0`, GDR is disabled in FUSE, or no PCIe-affine HCA exists within `gdr_max_pcie_tier`.
- **`hf3fs_iov_register`**: Validates `opts`, confirms `ptr` is non-managed CUDA device memory, aligns `[ptr, ptr + size)` outward to 64 KiB within its CUDA allocation bounds, exports a `dma-buf` FD, and registers it with FUSE. On success, populates `iov->base = opts->ptr`, `iov->size = opts->size`, `iov->block_size = 0`, `iov->numa = -1`, and the server-assigned 16-byte `iov->id`. **Never falls back to host memory.**
  - Representative errors: `-EINVAL` (bad args/flags, host pointer, CUDA Managed Memory, range or 64 KiB outward alignment exceeds underlying CUDA allocation, or `size > max_reg_bytes`), `-ENOTSUP` (`libcuda.so.1` / `DMA_BUF_SUPPORTED` / `ibv_reg_dmabuf_mr` / `GdrServer` unavailable), `-ENODEV` (no PCIe-affine IB HCA), `-EMFILE` (`max_iovs_per_uid` or `IovTable` limit), `-ENOMEM` (`max_bytes_per_uid` or memory error), `-EIO`/`-EBADF`/`-EPROTO`.
- **`hf3fs_iov_unregister`**: Removes `iov` from FUSE's `IovTable`, **synchronously blocks** until all in-flight I/Os referencing `iov` drain and `ibv_dereg_mr()` finishes on every registered HCA, zeroes `*iov`, and returns `0` (or `-EINVAL` / `-ENOTCONN` / `-ENOENT`). The caller **must** wait for `hf3fs_iov_unregister()` to return before calling `cudaFree()`.
- **`hf3fs_iov_mem_type`**: Returns `HF3FS_MEM_CUDA` for an active registered CUDA device IOV, or `HF3FS_MEM_HOST` otherwise.
- **Interaction with legacy helpers**: `hf3fs_iovdestroy(&iov)` transparently calls `hf3fs_iov_unregister(&iov)` on CUDA device IOVs (it never calls `cudaFree()`). `hf3fs_iovunlink(&iov)` is a no-op for CUDA device IOVs. `hf3fs_prep_io()`, `hf3fs_submit_ios()`, and `hf3fs_wait_for_ios()` work identically with `iov.base` passed as an opaque device address.

#### Complete C Example

```c
#include <cuda_runtime.h>
#include <fcntl.h>
#include <hf3fs_usrbio.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(void) {
  const char *mount_point = "/mnt/3fs";
  const char *file_path = "/mnt/3fs/checkpoint.bin";
  const size_t bytes = 16UL * 1024 * 1024;  // 16 MiB (64 KiB-aligned)

  // 1. Probe GDR capability on GPU 0 (does not create a CUDA context).
  struct hf3fs_gdr_caps caps = { .struct_size = sizeof(caps) };
  int rc = hf3fs_gdr_probe(mount_point, /*cuda_device_id=*/0, &caps);
  if (rc != 0 || !caps.supported) {
    fprintf(stderr, "GDR unavailable: rc=%d supported=%d\n", rc, caps.supported);
    return 1;
  }
  printf("GDR ready: alignment=%u affine_nics=%u max_reg_bytes=%llu\n",
         caps.alignment, caps.affine_nic_count, (unsigned long long)caps.max_reg_bytes);

  // 2. Allocate externally owned CUDA device memory (e.g., slab or tensor buffer).
  cudaSetDevice(0);
  cudaStream_t stream = NULL;
  cudaStreamCreate(&stream);

  void *dev_buf = NULL;
  if (cudaMalloc(&dev_buf, bytes) != cudaSuccess) {
    cudaStreamDestroy(stream);
    return 1;
  }

  // 3. Register the CUDA buffer with FUSE via DMA-BUF over UDS.
  struct hf3fs_iov iov = {0};
  struct hf3fs_iov_reg_opts opts = {
      .struct_size = sizeof(opts),
      .mem_type = HF3FS_MEM_CUDA,
      .flags = HF3FS_IOV_REG_ALLOW_RELAXED_ORDERING,
      .mount_point = mount_point,
      .ptr = dev_buf,
      .size = bytes,
  };
  rc = hf3fs_iov_register(&iov, &opts);
  if (rc != 0) {
    fprintf(stderr, "hf3fs_iov_register failed: %s\n", strerror(-rc));
    cudaFree(dev_buf);
    cudaStreamDestroy(stream);
    return 1;
  }
  // hf3fs_iov_mem_type(&iov) == HF3FS_MEM_CUDA

  // 4. Open and register a 3FS file descriptor and create USRBIO I/O rings.
  int fd = open(file_path, O_CREAT | O_RDWR | O_TRUNC, 0644);
  if (fd < 0 || hf3fs_reg_fd(fd, 0) > 0) {
    if (fd >= 0) close(fd);
    hf3fs_iov_unregister(&iov);
    cudaFree(dev_buf);
    cudaStreamDestroy(stream);
    return 1;
  }

  struct hf3fs_ior write_ior = {0}, read_ior = {0};
  hf3fs_iorcreate4(&write_ior, mount_point, 64, /*for_read=*/false, 0, 0, -1, 0);
  hf3fs_iorcreate4(&read_ior, mount_point, 64, /*for_read=*/true, 0, 0, -1, 0);

  // 5. GPU Write: fill buffer on stream, MUST synchronize producer stream BEFORE prep_io!
  cudaMemsetAsync(dev_buf, 0xAB, bytes, stream);
  cudaStreamSynchronize(stream);

  struct hf3fs_cqe cqe = {0};
  hf3fs_prep_io(&write_ior, &iov, /*read=*/false, iov.base, fd, /*off=*/0, bytes, NULL);
  hf3fs_submit_ios(&write_ior);
  hf3fs_wait_for_ios(&write_ior, &cqe, 1, 1, NULL);
  if (cqe.result != (int64_t)bytes) {
    fprintf(stderr, "GPU write failed: result=%lld\n", (long long)cqe.result);
  }

  // 6. GPU Read: zero user GPU sync needed after wait_for_ios() returns!
  cudaMemsetAsync(dev_buf, 0x00, bytes, stream);
  cudaStreamSynchronize(stream);  // ensure memset finishes before RDMA overwrites buffer

  hf3fs_prep_io(&read_ior, &iov, /*read=*/true, iov.base, fd, /*off=*/0, bytes, NULL);
  hf3fs_submit_ios(&read_ior);
  hf3fs_wait_for_ios(&read_ior, &cqe, 1, 1, NULL);
  // Data is already visible in GPU HBM; launch consumer CUDA kernels immediately on any stream.

  // 7. Teardown: unregister IOV (drains I/Os & calls ibv_dereg_mr) BEFORE cudaFree().
  hf3fs_iordestroy(&read_ior);
  hf3fs_iordestroy(&write_ior);
  hf3fs_dereg_fd(fd);
  close(fd);

  rc = hf3fs_iov_unregister(&iov);
  if (rc != 0) {
    fprintf(stderr, "hf3fs_iov_unregister failed: %s\n", strerror(-rc));
  }
  cudaFree(dev_buf);
  cudaStreamDestroy(stream);
  return 0;
}
```

### Python / PyTorch API (`hf3fs_fuse.io` and `hf3fs_py_usrbio`)

`hf3fs_fuse/io.py` wraps `hf3fs_py_usrbio` (`src/lib/py/usrbio_binding.cc`) with PyTorch-friendly lifetime management:

- **`gdr_probe(hf3fs_mount_point: str, cuda_device_id: int = 0) -> dict`**: Releases the GIL during `hf3fs_gdr_probe()` and returns `{"supported": bool, "alignment": int, "affine_nic_count": int, "max_reg_bytes": int}` (raises `OSError` on negative errno).
- **`IOV_REG_ALLOW_RELAXED_ORDERING`** (`1`): Flag passed to `make_gpu_iovec(..., flags=...)` or `iovec.from_device_ptr(..., flags=...)`.
- **`make_gpu_iovec(tensor_or_ptr, hf3fs_mount_point, size=None, flags=0) -> hf3fs_fuse.io.iovec`**:
  - Accepts a contiguous CUDA `torch.Tensor`, any C-contiguous object implementing `__cuda_array_interface__` (e.g., CuPy), or a raw integer device pointer (requiring `size > 0`).
  - Retains a strong Python reference (`_owner`) to the tensor/array until `close()` finishes `unregister()`, preventing premature GC or `CUDACachingAllocator` block reuse while RDMA MRs exist.
  - Supports context-manager usage (`with make_gpu_iovec(tensor, mp) as iov:`), explicit `iov.close()`, `iov.is_device`, `iov.data_ptr`, and byte slicing `iov[start:stop]` (`step == 1`; slices hold a reference to the parent C++ `iovec` and do not double-unregister).
- **Low-level `hf3fs_py_usrbio.iovec.from_device_ptr(ptr: int, size: int, hf3fs_mount_point: str, flags: int = 0)`**: Releases the GIL during both `hf3fs_iov_register()` and `iov.unregister()`.
- **Zero host-buffer-protocol `SIGSEGV`**: Attempting host buffer access (`memoryview(raw_iov)`, `bytes(raw_iov)`, `np.frombuffer(raw_iov)`) on a CUDA device `iovec` raises `RuntimeError("cannot access CUDA device iovec via host buffer protocol")` instead of dereferencing a device pointer. Calling `raw_iov.slice_by(host_buf)` raises `RuntimeError("cannot slice CUDA device iovec with a host buffer; use iov[start:stop]")`.

#### Complete PyTorch Example

```python
import os
import torch
from hf3fs_fuse.io import (
    IOV_REG_ALLOW_RELAXED_ORDERING,
    deregister_fd,
    gdr_probe,
    make_gpu_iovec,
    make_ioring,
    register_fd,
)

mount_point = "/mnt/3fs"
path = "/mnt/3fs/tensor_ckpt.bin"

caps = gdr_probe(mount_point, cuda_device_id=0)
assert caps["supported"], f"GDR unavailable: {caps}"

# Allocate contiguous GPU tensors (compatible with default and expandable_segments allocators).
src = torch.arange(4 * 1024 * 1024, dtype=torch.int32, device="cuda:0")  # 16 MiB
dst = torch.empty_like(src)

fd = os.open(path, os.O_CREAT | os.O_RDWR | os.O_TRUNC, 0o644)
register_fd(fd)
try:
    write_ior = make_ioring(mount_point, entries=64, for_read=False)
    read_ior = make_ioring(mount_point, entries=64, for_read=True)

    # Write: synchronize the producer CUDA stream before prepare() / submit().
    torch.cuda.current_stream().synchronize()
    with make_gpu_iovec(src, mount_point, flags=IOV_REG_ALLOW_RELAXED_ORDERING) as w_iov:
        write_ior.prepare(w_iov[0 : src.nbytes], False, fd, 0)
        done = write_ior.submit().wait(min_results=1)[0]
        assert done.result == src.nbytes, f"write failed: {done.result}"

    # Read: 3FS performs the GDR PCIe flush before wait() returns — zero user GPU sync needed.
    with make_gpu_iovec(dst, mount_point, flags=IOV_REG_ALLOW_RELAXED_ORDERING) as r_iov:
        read_ior.prepare(r_iov[0 : dst.nbytes], True, fd, 0)
        done = read_ior.submit().wait(min_results=1)[0]
        assert done.result == dst.nbytes, f"read failed: {done.result}"

    # Immediately consume dst on GPU without extra synchronization.
    assert torch.equal(src, dst)
finally:
    deregister_fd(fd)
    os.close(fd)
```

---

## 4. Data Path Semantics & Hardware Guarantees

### Synchronization Contract & Same-QP Server-Side GDR Read Flush

- **Reads (zero user `iovsync`)**: Remote `RDMA_WRITE`s from storage nodes into GPU HBM are posted PCIe writes; the storage node receives its RDMA completion before those posted writes are guaranteed visible to GPU SMs. When `StorageClient::Config::enable_gdr_read_flush` is `true` (default), `StorageClientImpl::batchReadWithoutRetry()` sets `FeatureFlags::GDR_READ_FLUSH` (`32`) on GPU read batches:
  - In `StorageOperator::batchRead`, after `writeBatch.post()` finishes all `RDMA_WRITE` payloads into GPU HBM, the storage server posts a 1-byte `RDMA_READ` (`ctx.readTransmission()`) on the **same `IBSocket` RC QP** for each unique remote `rkeys()` array before returning `BatchReadRsp`.
  - By InfiniBand Architecture Vol 1 §9.5.2.2 and PCIe Ordering Rule A2b, the client RNIC executes a non-posted PCIe Read against GPU BAR1 on the exact same HCA/PCIe path, flushing all prior posted PCIe Writes into GPU HBM before returning the RDMA Read response to the storage server.
  - Zero extra loopback QPs are needed on the client, and zero extra network RTT is added relative to a post-RPC flush because the `RDMA_READ` completes in hardware before `BatchReadRsp` is sent. If the flush fails, `batchRead` fails the batch with an RDMA transmission error before `hf3fs_wait_for_ios()` delivers the CQE.
- **Writes (caller stream/event sync)**: Before submitting a GPU buffer for writing, the caller **must** synchronize its producer CUDA stream (`cudaStreamSynchronize` / `cudaEventSynchronize` / `torch.cuda.current_stream().synchronize()`). Because FUSE workers can discover prepared SQEs before `hf3fs_submit_ios()`, perform the stream synchronization **before `hf3fs_prep_io()`**.

### PCIe Topology Affinity, Sparse Rkeys, & `TransportPool` Per-HCA Routing

1. **PCIe Topology Ranking (`src/common/net/ib/PciTopology.h`)**:
   Container F resolves `/sys/bus/pci/devices/<normalized_gpu_bdf>` and `/sys/class/infiniband/<dev>/device` via `std::filesystem::canonical` and classifies each HCA relative to the GPU into four ordered tiers:
   - **`PIX` (0)**: Same PCIe host bridge (`pciDDDD:BB`) and shared PCIe switch/bridge (`commonDepth >= 2`).
   - **`PXB` (1)**: Same PCIe host bridge, different switch (`commonDepth == 1`).
   - **`PHB` (2)**: Different PCIe host bridge, same NUMA node (`numa_node >= 0` matches).
   - **`SYS` (3)**: Different NUMA node (cross-socket interconnect).

   `PciTopology::rankDevices()` filters out HCAs worse than `gdr_max_pcie_tier` (default `PHB`) and sorts by `(tier, hops, devId, devName)`. `findAffineDevices()` selects only the HCAs tied at the **best achieved tier** (e.g., all `PIX` HCAs if any exist).
2. **Sparse Rkeys (`IBDevice::kMaxDeviceCnt = 16`)**:
   `RDMABuf::createFromDmabuf()` calls `ibv_reg_dmabuf_mr()` only on the selected affine HCAs (not every HCA on the host). `preferredIbDevId_` is set to the first (best-ranked) registered HCA ID and `registeredDevMask_` tracks all registered HCAs. `RDMARemoteBuf` carries a sparse `std::array<Rkey, 16>` (unregistered entries have `devId = -1`); `SerdeMethod<RDMARemoteBuf>` serializes only valid `(rkey, devId)` entries on the wire.
3. **Per-HCA `TransportPool` Routing (`src/common/net/TransportPool.h`)**:
   - `TransportSet` partitions connections into `kNumDevSlots = IBDevice::kMaxDeviceCnt + 1` slots (`slot 0` for host/`-1`, `slots 1..16` for pinned HCA IDs `0..15`), cached in `tlsCache_` by `TransportCacheKey{addr, idx, preferredIbDevId}`.
   - `IBQueryRsp::findMatchDevices()` restricts QP establishment to `local->id() == preferredIbDevId` when `preferredIbDevId >= 0`.
   - `StorageClientImpl` groups reads by `(NodeId, affinity)` (never mixing host and GPU buffers or different GPUs' preferred HCAs in one `BatchReadReq`) and passes `preferredIbDevId` on both `batchRead` and `write` RPCs so storage traffic always traverses the GPU's PCIe-affine HCA.

### Sparse Read Holes on GPU Buffers

- **Trailing EOF / unallocated tail chunks**: Reading past EOF or unallocated trailing chunks succeeds normally on GPU buffers and returns the actual byte count read without touching trailing device memory.
- **Interior sparse-file holes**: When an unallocated hole precedes written data within the same read request, host buffers zero-fill the hole via `std::memset()`. Because Container F has zero CUDA runtime and cannot `memset` device VAs on the CPU, interior sparse holes on GPU buffers return `ClientAgentCode::kHoleInIoOutcome` (delivered as `-ENODATA` in `cqe.result`, matching `HF3FS_IOR_FORBID_READ_HOLES`). Dense AI training datasets, checkpoints, and KV-cache blobs do not contain interior sparse holes; applications reading sparse files into GPU memory should either read into host memory or split I/Os at known extent boundaries.

### GPU Checksums & Inline Suppression

- **No CPU dereference or inline data**: `RDMABuf::operator std::span` / `ByteRange` aborts fatally if called on device memory. Inline reads (`SEND_DATA_INLINE`) and inline writes (`max_inline_write_bytes`) are always suppressed for GPU buffers.
- **GPU Read Checksum Skip**: For GPU-only read batches (`allGpuBuffers`), `StorageClientImpl` requests `ChecksumType::NONE` so storage servers skip read checksum generation, and the client skips CPU checksum verification on `isDeviceMemory()` buffers.
- **GPU Write Checksums (Head-Only `SERVER_COMPUTE_CHECKSUM`)**:
  1. When `verifyChecksum` is enabled and `chunk_checksum_type != ChecksumType::NONE` (default `CRC32C`), `prepareWriteChecksum()` sends `{targetType, 0}` and sets `FeatureFlags::SERVER_COMPUTE_CHECKSUM`.
  2. The chain Head validates via `validateServerComputedChecksum()` that `SERVER_COMPUTE_CHECKSUM` is set **only** for `fromClient && isHead`, `WRITE` updates, non-`NONE` target checksum type, and non-bypassed RDMA transfers.
  3. After RDMA-reading the GPU payload into its host staging buffer, the Head computes the actual checksum via `materializeServerComputedChecksum()`.
  4. **Before forwarding to Middle/Tail**, the Head clears `FeatureFlags::SERVER_COMPUTE_CHECKSUM` (in both `StorageOperator.cc` and `ReliableForwarding::doForward()`, which also clears `fromClient`). Successors therefore strictly verify the Head-computed checksum instead of recomputing over forwarded data.
  - **Rolling upgrade note**: Upgrade all storage servers before enabling GPU writes with write checksums enabled; older storage servers do not materialize `SERVER_COMPUTE_CHECKSUM`.

### Descriptor Ownership, Crash Cleanup, & Premature-`cudaFree` Lifecycle

- **Zero lingering `dma-buf` FDs (`ScopedFd` immediate close on both sides)**:
  - Container T (`UsrbIoGdr.cc`) closes its `dma-buf` FD immediately after `sendSeqPacket()` returns.
  - Container F (`GdrServer.cc`) closes the received `dma-buf` FD immediately after `ibv_reg_dmabuf_mr()` returns (on both success and failure); `recvSeqPacket` uses `MSG_CMSG_CLOEXEC` and drains/closes any unexpected ancillary FDs. Once registered, `mlx5_ib` holds the kernel `dma_buf_attachment` directly.
- **Synchronous Drain Barrier (`hf3fs_iov_unregister`)**:
  1. `GdrServer` runs non-blocking UDS sessions on `net::EventLoop` (`EPOLLET`) and stores each registered `IOBuffer` as a `std::shared_ptr<IOBuffer>` with a custom deleter (`IovRelease`), while active `IoRing::process()` coroutines hold lightweight `GpuBufForIO` (`std::shared_ptr<IOBuffer>`) handles.
  2. `GdrServer::handleUnregister()` verifies session ownership, marks `replyOnRelease = true`, removes the UUID from `IovTable` (`rmGpuIov`) so no new SQEs can resolve it, and drops the session's `shared_ptr<IOBuffer>`.
  3. When the last `shared_ptr<IOBuffer>` reference drops (immediately if idle, or asynchronously on the finishing `ioRingWorker` thread without blocking `GdrServer`'s `EventLoop`), `IovRelease` destroys `IOBuffer` -> `RDMABuf::Inner` -> `ibv_dereg_mr()` on every registered HCA, releases per-UID quotas, and sends `UnregisterRsp{errNo = 0}`.
- **Client Crash / UDS EOF Cleanup (`Connection-as-Lease`)**:
  If Container T exits or is `SIGKILL`ed without unregistering, `GdrServer`'s `EventLoop` receives `EPOLLRDHUP`/`EPOLLHUP`/EOF and invokes `closeSession()`. All session-owned UUIDs are removed from `IovTable` and their session `shared_ptr<IOBuffer>` handles are dropped; idle IOVs deregister immediately, while in-flight IOVs deregister and release per-UID quotas automatically as soon as their last active `ioRingWorker` coroutine completes.
- **Premature `cudaFree()` Safety (`dma_buf_move_notify`)**:
  If an application violates the contract and calls `cudaFree()` before `hf3fs_iov_unregister()`, the `nvidia-open` driver triggers the kernel's `dma_buf_move_notify` callback, causing `mlx5_ib` to invalidate the HCA page tables before VRAM is reclaimed. In-flight RDMA ops fail cleanly at the HCA/QP layer rather than corrupting reallocated VRAM or panicking the kernel. Always unregister before `cudaFree()` to prevent spurious I/O errors and quota retention.
- **FUSE Shutdown Ordering (`FuseClients::stop()`)**:
  Cancels and joins all `ioRingWorker` coroutines (`client->stopAndJoin()`), stops `gdrServer`, calls `iovs.clearGpuIovs()` (releasing all remaining GPU MRs), and only afterward stops `IBManager` (destroying `ibv_pd`/`ibv_context`).

---

## 5. Known Constraints & Hardware Validation

### Known Constraints

1. **Proprietary `nvidia.ko` is unsupported**: Hosts running NVIDIA's proprietary kernel driver report `CU_DEVICE_ATTRIBUTE_DMA_BUF_SUPPORTED == 0`; `hf3fs_gdr_probe()` returns `supported = false` and `hf3fs_iov_register()` returns `-ENOTSUP`. Switch to NVIDIA Open Kernel Modules (`nvidia-open` R515+/R550+; check `modinfo nvidia | grep license` shows `Dual MIT/GPL`).
2. **64 KiB outward alignment within the underlying CUDA allocation**: `CudaDriverLoader::exportDmabuf()` rounds `[ptr, ptr + size)` outward to 64 KiB (`kPageSize = 65536`) boundaries and requires `[alignedBase, alignedEnd)` to fit inside `[allocBase, allocBase + allocSize)` reported by `cuMemGetAddressRange()`. Standalone `cudaMalloc` buffers smaller than 64 KiB (or unaligned tail allocations where rounding up exceeds `allocEnd`) fail with `-EINVAL`. Allocate backing buffers at 64 KiB-multiple sizes or register sub-views inside a larger aligned slab / PyTorch `CUDACachingAllocator` block.
3. **CUDA Managed Memory unsupported**: `cudaMallocManaged` pointers (`CU_POINTER_ATTRIBUTE_IS_MANAGED != 0`) are rejected with `-EINVAL`.
4. **No silent host fallback**: Device APIs return explicit `-errno` / `OSError` on failure. Applications desiring host fallback should inspect `hf3fs_gdr_probe()` / `gdr_probe()` and call `hf3fs_iovcreate()` / `make_iovec()` explicitly.
5. **PCIe affinity cutoff & HCA count cap**: With default `gdr_max_pcie_tier = "PHB"`, GPUs having only cross-socket (`SYS`) HCAs report `supported = false` / `-ENODEV` unless `gdr_max_pcie_tier = "SYS"` is configured. `IBDevice::kMaxDeviceCnt = 16` caps active HCAs per FUSE instance (use `[ib_devices].device_filter` on hosts with >16 RDMA devices).
6. **Session-scoped GPU IOVs**: GPU IOVs are hidden from `/3fs-virt/iovs` directory listings, scoped to the registering UDS connection and UID, and not shareable across processes by UUID.
7. **Storage server version alignment**: Upgrade storage nodes before enabling GDR reads (`FeatureFlags::GDR_READ_FLUSH`) or checksummed GDR writes (`FeatureFlags::SERVER_COMPUTE_CHECKSUM`).

### Build & Hardware Validation

1. **Verify zero CUDA link-time dependencies**:
   ```bash
   readelf -d build/src/fuse/hf3fs_fuse_main build/src/lib/api/libhf3fs_api_shared.so | grep -E 'NEEDED|cuda'
   # Must show ZERO DT_NEEDED entries for libcuda or libcudart
   ```
2. **Verify host kernel & driver prerequisites**:
   ```bash
   uname -r                            # >= 5.12
   modinfo nvidia | grep license       # Dual MIT/GPL (nvidia-open)
   nvidia-smi topo -m                  # Verify GPU <-> NIC PCIe affinity (PIX/PXB/PHB)
   ```
3. **Run the GDR unit/integration test suite**:
   ```bash
   ctest --test-dir build -R test_gdr --output-on-failure
   ```
4. **Real hardware dual-container end-to-end validation**:
   - Launch Container F (`hf3fs_fuse_main`) with `/dev/infiniband` + `/dev/fuse` + shared UDS dir + shared `/dev/shm` and **zero** `/dev/nvidia*`. Confirm `<mount>/3fs-virt/gdr-sock` resolves to the configured `[gdr].sock_path`.
   - Launch Container T with `/dev/nvidia*` + 3FS mount + shared UDS dir + shared `/dev/shm` and **zero** `/dev/infiniband`.
   - Verify `gdr_probe(mount_point, gpu_id)` returns `supported: True`, `alignment: 65536`, and the expected `affine_nic_count` matching `nvidia-smi topo -m`.
   - Execute real storage write -> readback (verifying zero user GPU sync on reads and checksum verification on storage replicas), interior sparse-file hole readback (verifying `-ENODATA` rejection on GPU buffers and normal short-read handling at EOF), `hf3fs_iov_unregister()` followed by `cudaFree()`, and `SIGKILL` of a client process verifying `GdrServer` releases all MRs and UID quotas cleanly.

---

## References

- [Linux Kernel DMA-BUF RDMA MR (`ibv_reg_dmabuf_mr`)](https://man7.org/linux/man-pages/man3/ibv_reg_mr.3.html)
- [NVIDIA GPUDirect RDMA: DMA-BUF Support & Memory Ordering](https://docs.nvidia.com/cuda/gpudirect-rdma/)
- [NVIDIA CUDA Driver API: `cuMemGetHandleForAddressRange`](https://docs.nvidia.com/cuda/cuda-driver-api/group__CUDA__MEM.html)
- [USRBIO API Reference](../src/lib/api/UsrbIo.md)
