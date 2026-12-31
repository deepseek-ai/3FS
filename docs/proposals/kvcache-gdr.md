# Proposal: GPUDirect RDMA for the 3FS KVCache SDK

**Status:** Proposed for `vnext`

**Discussion:** [#508](https://github.com/deepseek-ai/3FS/pull/508)

**Related:** [Original request #395](https://github.com/deepseek-ai/3FS/issues/395) | [Earlier proposal #402](https://github.com/deepseek-ai/3FS/pull/402) | [Reference implementation #509](https://github.com/deepseek-ai/3FS/pull/509)

## Decision requested

Should 3FS support NVIDIA device memory as a first-class buffer in the native
KVCache SDK, for workloads that already have direct access to the storage
RDMA fabric?

The proposal is to add one explicit registration method and reuse the
existing blocking table API. An application could write from GPU memory and
read into GPU memory without reserving a host staging buffer for the KV data.
The same keys would remain readable from ordinary host buffers.

## Why revisit the original proposal?

The problem raised in #395 is the cost of staging GPU-resident data in host
memory. For example, a KV cache hit can require both a network transfer into
host memory and a subsequent host-to-device copy before the engine can use
the block. That second step competes for host bandwidth and requires staging
capacity proportional to outstanding I/O.

On `main` the proposed integration point was `usrbio`. The application owned
the GPU allocation, but a separate FUSE daemon owned the storage connections.
A central question was how the daemon could obtain a valid registration and
know when to release it.

On `vnext` the [native client](../../src/client/kvcache/lib/README.md) already
runs the storage stack in the inference process. That process can own both
ends of the local lifetime contract: the CUDA allocation and its RDMA
registration. Passing GPU memory to a daemon would reintroduce a boundary
that this SDK does not otherwise need.

This narrows the use case. An application that can access only a FUSE mount
does not gain GPU I/O from this proposal. A general file API or a broker for
isolated containers would need a separate design.

## Proposed application contract

```cpp
// New member of KvCacheLibClient
Result<std::shared_ptr<IoBufHandle>> register_cuda_buf(
    void *device_ptr, size_t size, int numa_node = -1) const;
```

1. Register a device pool once, with its owning CUDA context current. Use
   `register_io_buf` for host memory. Do not guess the memory type or silently
   fall back to a host copy when device registration fails.
2. Obtain views with `sub_slice` and pass them through `ReadRequest` and
   `WriteRequest`. A device view needs room for the logical block only. The
   client is responsible for any extra coding space. NUMA still selects CPU
   execution resources, not a GPU or network adapter.
3. Finish GPU producers before calling `write`. Keep the source immutable
   until return. Give `read` an idle destination. After success, submit new
   work on the owning GPU to consume the result. A failed read may have
   modified the destination. A timeout must not permit late access to a slice
   that has been handed back to the caller.
4. The engine owns the allocation and context until all operations and
   handles are gone. The client owns registration and temporary buffers.
   Neither a CUDA stream nor a new request type enters the public API.

## What must remain true

- **Data integrity:** chain replication and erasure coding (EC) must both
  work across host and GPU clients. Preserve the on-disk format, ETags,
  conditional updates, recovery and garbage collection. With verification
  enabled, check the actual received data before counting a fragment toward
  recovery. Device errors are not evidence that a stored fragment is missing.
- **Placement:** a process may serve several GPUs with disjoint adapter sets.
  Each transfer must use an adapter registered for its buffer, including on
  retries. An atomic operation with no common route must fail rather than
  split the operation.
- **Completion:** both existing read modes, server Push and client Pull, must
  provide the same application-visible result. Transport completion and CUDA
  visibility are separate obligations. Keep the visibility requirement even
  when read checksums are disabled.
- **Deployment:** keep the feature opt-in. A host-only installation must not
  require a CUDA toolkit or driver. The proposed scope is Linux x86-64 with
  discrete NVIDIA GPUs, DMA-BUF-capable adapters and one PCIe ordering domain.
  Unsupported setups must be reported explicitly.

## Alternatives and costs

| Alternative | Trade-off |
| --- | --- |
| Keep pinned host staging | Simple and portable. It remains the baseline for small blocks and for deployments without direct fabric access. |
| Extend `usrbio` through FUSE | Covers file workloads and isolated containers, but requires cross-process handle transfer, revocation and failure handling for every registration. |
| Expose a second GPU-specific table API | Could accept streams and return device events, but would define a second completion and cancellation model. The proposed blocking contract can be evaluated independently. |
| Support only replicated data | Simpler, but the SDK chooses placement by table policy and object size. An application should not need to predict the storage format before choosing a buffer. |

Direct transfers move some cost onto the GPU. Checksums and EC kernels can
compete with inference, scratch buffers consume device memory, and adapter
constraints can reduce connection reuse. The design does not assume these
costs are smaller than the copies saved.

## How to evaluate the proposal

Compare direct transfers with registered pinned host memory plus explicit
GPU copies. Hold the table, block layout, batch size, concurrency, checksum
policy and read protocol constant. Measure reads and writes separately, from
a ready GPU source or to a consumable GPU destination. Include small and large
KV blocks, healthy reads and recovery, and both one-process-per-GPU and
multi-GPU clients.

Report throughput, P50/P99 batch latency, host bandwidth, CPU usage, peak
device memory and GPU interference. Check payload correctness and use
transfer traces to rule out hidden host staging. A claim about time to first
token requires an inference workload, not just an isolated storage benchmark.

## Questions for reviewers

- Is direct storage-fabric access a reasonable prerequisite for the intended
  KVCache deployments? Which deployments still require a separate broker?
- Is a blocking, owner-GPU completion boundary sufficient for current engines,
  or is there a concrete workload that requires stream-ordered completion?
- Which EC layouts, GPU/HCA topologies and block sizes should be required in
  the acceptance matrix before enabling this in production?

The [implementation design in #509](https://github.com/SimonCqk/3FS/blob/c75bbf111bc053f03c77aa54b264b92a1d9a9870/docs/design/kvcache-gdr.md)
describes the proposed mechanism, including registration, transport selection,
ordering, checksum computation and recovery. This proposal asks for agreement
on the use case and observable contract, not on those implementation details.
