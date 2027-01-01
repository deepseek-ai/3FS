# GPUDirect RDMA for the 3FS KVCache SDK

A KVCache client can register a pool of NVIDIA device memory and use slices of
that pool with the existing blocking read and write APIs. The network adapter
transfers KV payloads directly to or from GPU memory. The CPU still handles
metadata, routing, transaction state, coding matrices and checksum scalars.

This document describes the implementation in [#509](https://github.com/deepseek-ai/3FS/pull/509).
For the scope and alternatives, see [proposal #508](https://github.com/deepseek-ai/3FS/pull/508).
For build flags, deployment requirements and examples, see the
[SDK guide](../../src/client/kvcache/lib/README.md#nvidia-gpudirect-rdma).

## Why the SDK owns registration

The original file I/O design put the CUDA allocation in the application and the
storage connections in a FUSE daemon. That split required a protocol to pass a
handle to the daemon, associate it with a client and revoke access on disconnect.

On `vnext`, the native KVCache client already runs storage transactions in the
application process. When that process has access to both CUDA and the storage
fabric, it can register the allocation against the same protection domains as
its storage connections. No CUDA IPC import, file descriptor transfer between
processes, or daemon-side registration service is needed. Deployments that
isolate the storage fabric behind a daemon cannot use this path.

```text
Application process                                      Storage node
  Engine: allocation, producer and consumer streams
      |
  KVCache SDK: registered pool -> bounded slice
      |
  KvCacheClient: placement, version, CR or EC
      |
  StorageClientTxn: batch, admit, retry  <----- RPC -----> Storage service
      |                                                        |
  HBM (user slice or EC workspace) <-> local HCA <== RDMA ==> peer HCA
```

The application maps its own paged or layered KV layout onto contiguous
slices. This design removes the full host payload copy on the client. It does
not eliminate application gather/scatter, storage-side buffers or the small
device-to-device copies needed for a padded EC tail. It does not extend
`usrbio`, FUSE or the Blob KV API.

## Buffer contract

[`KvCacheLibClient`](../../src/client/kvcache/lib/KvCacheLib.h) adds one non-virtual member:

```cpp
Result<std::shared_ptr<IoBufHandle>> register_cuda_buf(
    void *device_ptr, size_t size, int numa_node = -1) const;
```

Register a pool once, then call `sub_slice` for each block. Host registration
continues to use `register_io_buf`. Both produce the same opaque handle, and
neither changes the request layout. A slice is bounded by its immediate parent.
An invalid range returns `nullptr`, including when adding the offset and length
would overflow. Releasing a parent does not invalidate a live slice.

| Resource | Owner | Release condition |
| --- | --- | --- |
| Device allocation and CUDA context | Application | All operations have returned and all handles, including those in requests, have been dropped |
| Exported DMA-BUF descriptor | Registration call | Close after attempting registration on all candidate adapters, including on error |
| Verbs memory regions (MRs) and adapter references | Shared `RDMABuf::Inner` | Deregister before releasing the adapter references when the last view is dropped |
| CUDA streams, kernel module and scratch pool | Per-client, per-CUDA-context state | Release idle registrations before freeing their device storage |
| Scratch lease | All views of an in-flight workspace | Return to the pool only after the last view, including a Pull ticket, is dropped |

The handle keeps registration alive, not the application's allocation. Do not
unmap, recycle or free that allocation behind a live handle. Stop issuing I/O
and registration before shutdown. A retained handle may outlive shutdown for
destruction, but another SDK instance cannot use it. The in-memory client
rejects CUDA buffers.

### Registration

1. With the owning CUDA context current, validate a nonempty, host-page-aligned
   range inside a device allocation. Reject managed memory, a mismatched device
   or context, and arithmetic overflow. The caller must keep the entire exported
   range mapped and resident on that device.
2. [`CudaContext`](../../src/client/storage/gdr/CudaContext.cc) checks device
   capabilities, determines the visibility action, resolves PCI topology and
   loads the embedded kernels. The registry reuses this state for allocations
   in the same CUDA context.
3. Set `CU_POINTER_ATTRIBUTE_SYNC_MEMOPS` and export the range with
   [`cuMemGetHandleForAddressRange`](https://docs.nvidia.com/cuda/cuda-driver-api/cuda_driver_api/group__CUDA__MEM.html).
   Use DMA-BUF offset zero and the device address as the I/O virtual address.
   Page alignment satisfies the [verbs offset requirement](https://man7.org/linux/man-pages/man3/ibv_reg_mr.3.html).
   Slices need not be page-aligned.
4. Register one MR per eligible local adapter with `ibv_reg_dmabuf_mr`. Do not
   request relaxed ordering for device memory. A failed registration removes
   that adapter from the buffer's routes. No successful registration means
   no handle. Host memory still uses `ibv_reg_mr`.

[`RDMABuf`](../../src/common/net/ib/RDMABuf.h) carries the context and route
through every subrange. `address()` supplies a transport address; `ptr()` and
host span conversions require CPU-accessible memory. The storage client never
selects inline payloads for device memory, even below the hot-updated inline
threshold. Metadata can still travel inline in the same operation.

## Choosing a registered route

The launcher's `device_filter` limits the host channel adapters (HCAs) opened
by the process. It does not choose a single HCA for every GPU. The
[PCI topology selector](../../src/client/storage/gdr/PciTopology.h) resolves the
GPU PCI bus ID and each HCA's sysfs path. It excludes unknown and different
PCI roots, then prefers the shortest paths among candidates. This conservative
rule can exclude working cross-root paths. A successful MR registration, not
distance alone, determines eligibility.

Each buffer carries [two masks and a constraint bit](../../src/common/utils/RDMAAffinity.h).
`allowed` is a hard restriction. `preferred` ranks candidates within a health
tier. The constraint bit distinguishes a GPU registered on all 16 devices
from unconstrained host memory. An empty allowed set is an error, never a
request to use any adapter.

For example, GPU A may register on devices {1, 6} and GPU B on {15}. Both can
use the same client. Independent requests to the same node form separate
batches. An indivisible `MultiRead` or `MultiUpdate` spanning A and B has no
valid route and fails. An inline metadata update plus A's payload can use
either 1 or 6. Splitting the metadata compare-and-swap (CAS) from the payload
would break atomicity.

- [Storage batching](../../src/client/storage/StorageClientImpl.cc) intersects
  constraints within an atomic operation and groups independent operations
  by route. Pending reads can merge only when their batch parameters, including
  affinity, agree. NUMA selection still governs CPU executors independently.
- The local [endpoint key](../../src/common/utils/Address.h) includes affinity
  for the connection pool, thread cache, waiters and replacement connections.
  TCP negotiation uses the original address group. Both ordinary and standby
  [connection selection](../../src/common/net/ib/IBConnect.cc) exclude
  ineligible HCAs. [RPC dispatch](../../src/common/serde/ClientContext.h)
  checks the actual queue pair (QP) before sending.
- Local keys are indexed by HCA ID. A presence bitmap distinguishes an absent
  remote key from a valid zero key. The wire descriptor contains the address,
  length, count and only the registered `(rkey, devId)` pairs. For {1, 6} the
  count is two, not seven. The decoder rejects duplicate or out-of-range IDs,
  excessive counts and overflowing ranges. Storage nodes need the updated
  decoder before using more than four devices. The route itself is local.

## Transfer and completion

A KV **write** makes the server issue an RDMA READ from the client. A KV
**read** puts bytes into client memory, either by server Push or client Pull.
The difference matters for ownership and for CUDA visibility.

| Operation | Who moves the payload | When the client can proceed |
| --- | --- | --- |
| Read, Push (default) | Server posts RDMA WRITE to the advertised destination | Server completes the transfer and returns the read response |
| Read, Pull | Client posts RDMA READ into ticket-owned destinations | The explicit destination layout and lengths match the result, and the ticket is finished or reclaimed |
| Write | Server posts RDMA READ from the registered source | The write protocol completes, including the applicable transaction checks |

Push and Pull use the existing [storage protocol](../../src/storage/service/StorageOperator.cc).
`storage.enable_batch_read_rdma_pull` selects Pull. In that mode the client
clears the Push descriptors so a request cannot authorize both paths. Neither
mode needs a GPU-specific server flag or server-side CUDA runtime.

### Device visibility and integrity

An RPC response or a local completion is not, by itself, the CUDA consumer
contract. The client first establishes transport completion, then makes
incoming writes visible to the owning GPU, then verifies the data if required.

1. If `CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_WRITES_ORDERING` covers the owner,
   no explicit flush is needed. Otherwise the device must support host flush.
   The worker binds the owning context, calls `cuFlushGPUDirectRDMAWrites`
   with owner scope and restores the previous context. This step does not
   depend on whether CRC is enabled.
2. With verification enabled, group received ranges by context and compute
   CRC32C over the actual bytes in GPU memory. Compare each result with
   its storage response before counting a successful EC read toward quorum.
   A matching server checksum and metadata checksum alone would not test
   what reached the destination.
3. Return success only after the required data, version, recovery and integrity
   checks. The application may then submit work to the owning GPU. A read
   destination must be idle beforehand. An already-running kernel or another
   GPU is not covered. A failed read can leave partial data.

Before a write, the application must finish all producers and keep the source
unchanged through return. The SDK does not infer the caller's CUDA stream.
It uses nonblocking worker streams and waits for its own work, not a
device-wide synchronization. Transaction code uses
[`ExecutionContext::wait`](../../src/client/storage/StorageClientTxn.h) when
offloading GPU work, without concurrently issuing another operation on that
transaction.

The supported deployment is a single PCIe ordering domain, not a mix of
PCIe and CPU/GPU C2C paths. A driver-reported ordering scope alone does
not establish cross-domain ordering. See NVIDIA's
[GPUDirect memory ordering rules](https://docs.nvidia.com/cuda/gpudirect-rdma/#synchronization-and-memory-ordering)
and [flush API](https://docs.nvidia.com/cuda/cuda-driver-api/cuda_driver_api/group__CUDA__DEVICE.html).

### Timeouts and retries

[`StorageMessenger`](../../src/client/storage/StorageMessenger.cc) disables
transparent send retries for constrained requests. Otherwise a failed send
could detach the waiter from the QP that still has access to the allocation.

For Push and writes that expose a remote buffer, the client invalidates the
failed transport and waits for its local read/write tasks before forcing
the QP to ERROR. The sender-status check (`CHECK_RDMA_BUFFER`) is not a
substitute for this step. [Transport closure](../../src/common/net/Transport.cc)
retries a failed QP transition. A persistent provider failure can therefore
block return beyond the RPC timeout. The storage layer owns any retry.

For [Pull cancellation](../../src/common/net/RDMAPull.cc), the receiver
prevents new posts, waits for posted work and forces the QP into error if the
reclaim timeout expires. It also waits for a cancelled pre-admission segment
to drop its GPU views. The reclaim timeout is not permission to free memory.
Provider behavior under late DMA and QP failure needs hardware validation.

## Preserving KV semantics

### Chain replication (CR)

The [write path](../../src/client/kvcache/KvCacheWrite.cc) batches logical
CRCs per CUDA context and retains them in `BlobWriteCtx` across transaction
retries. Data, the metadata CAS and any garbage-collection record remain one
same-chain `multiUpdate`. A zero-length blob is metadata-only.

The [read path](../../src/client/kvcache/KvCacheRead.cc) uses the length in
`MetaChunk`. A speculative data read can be shorter. The client then rereads
the required range, checks the ETag and compares the verified CRC with the
metadata checksum when verification is enabled. An absent key remains a miss;
registration, transport and checksum errors are not cache misses.

### Erasure coding (EC)

For a logical length `L` and `k` data plus `m` parity fragments, let
`F = ceil(L / k)` and `D = floor(L / F)` for nonempty data. Host callers
provide `(k + m) * F` bytes. A CUDA caller provides only `L` bytes.
The [layout](../../src/client/kvcache/FragmentLayout.h) maps the first `D`
complete fragments directly to the caller. A registered GPU workspace holds
the remaining `k + m - D` fragments when needed.

For example, with `L = 13` and EC(4, 2), `F = 4`. The first 12 bytes stay
in place. The last data fragment contains one user byte and three zero bytes,
followed by two parity fragments in the workspace. Only that one user byte
is copied back on read. No operation borrows bytes from the next KV slice.

- **Write:** choose the coding group once. Prepare the workspace, pad the tail,
  encode parity and calculate fragment CRCs before `writeEC_start` can remove
  old metadata. Combine valid data prefixes for the logical CRC; include the
  padding only in fragment CRCs. Retain the ETag, group, offset and logical CRC
  across retries. Existing fragment failure thresholds, GC ownership checks
  and the final metadata commit still apply.
- **Read:** select fragments using the table policy. If too few succeed,
  scan the remaining eligible fragments, keeping prior successes and definitive
  failures. Prefer valid data fragments for decoding. An aligned data-only read
  needs no workspace. A policy that selects parity can require recovery even
  when the cluster is healthy.
- **Recover:** [ISA-L](../../src/erasure_coding/IsalErasureCodeHelper.cc)
  supplies the parity matrix or inverse rows for the chosen inputs.
  [CUDA kernels](../../src/client/storage/gdr/Kernel.cu) perform the byte
  operations and CRCs. Verify the reconstructed data against the logical CRC
  extended with zero padding. Only confirmed missing fragments or ETag
  mismatches inform [read repair](../../src/client/kvcache/KvCacheReconstruct.cc)
  and unrecoverable-blob cleanup. Short reads, local device errors and checksum
  failures do not establish permanent loss.

Workspace allocations are rounded up to a power of two, with a host-page
minimum. The budget is 256 MiB per live CUDA context per client, including
in-flight leases. Idle entries are evicted before rejecting an allocation.
CRC batches are limited to 128 ranges and 16,384 tiles of 16 KiB per launch.
The CPU combines per-tile scalars using the storage CRC convention.

## Deployment and validation

`HF3FS_ENABLE_GDR` defaults to OFF. The SDK entry point remains available and
returns an unsupported status in that build. ON requires Linux x86-64,
CUDA Toolkit 12.8 or newer, a discrete NVIDIA GPU of compute capability 8.0
or newer, a driver that can load the embedded PTX, and a verbs provider that
can register GPU DMA-BUFs. The SDK loads the CUDA driver on first registration.
A deployment also needs access to sysfs and the storage HCAs. Unsupported
requests fail rather than silently staging on the host.

Use the [test and benchmark commands](../../src/client/kvcache/lib/README.md#validation)
on a disposable cluster. Validate the following independently:

| Question | Evidence |
| --- | --- |
| Do host and GPU data agree? | Cross-read CR and EC writes in both directions, with Push/Pull, CRC on/off, non-aligned slices and sentinels. Compare [kernel arithmetic](../../tests/kvcache/TestGdrAlgorithms.cc) and [combined CRCs](../../tests/kvcache/TestGdrChecksum.cc) against host implementations. |
| Is access confined to the intended registration? | Test disjoint GPU/HCA sets, partial MR failures, pooled connections, standby failover, retries and delayed handle destruction. Check the QP device against both user and scratch registrations. |
| Is reuse safe after failure? | Cancel before and after posting, delay completions, inject QP errors and immediately overwrite the released slice. Corrupt received bytes without changing the response checksum and verify that they cannot satisfy quorum. |
| Does it help the workload? | Compare [GDR and pinned host staging](../../benchmarks/benchmark_kvcache_gdr.cc) with identical layouts, protocols, checksums and concurrency. Report batch P50/P99, throughput, CPU, PCIe/DRAM traffic, HBM use and GPU interference. Measure time to first token in the actual inference engine. |

The expected benefit is less client host-memory traffic. GPU coding, checksum
work, extra connections and scratch memory all have costs. A transport
microbenchmark alone cannot establish an inference latency improvement.
