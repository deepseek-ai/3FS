# Chunk Engine — Agent Guide

This document is intended for coding agents working on this codebase.
Read it before making any changes.

---

## Project Overview

`chunk_engine` is a Rust library that manages on-disk storage of variable-size
data chunks. It is compiled as both a `lib` and a `staticlib` and is consumed
by a C++ caller via a CXX FFI bridge (`src/cxx.rs`).

The engine is responsible for:
- Allocating and freeing fixed-size slots on disk (grouped into 256-slot Groups)
- Persisting chunk metadata to RocksDB
- Maintaining checksums (CRC32C) at both the chunk and fragment (64 KiB) level
- Tracking access timestamps and access counts per chunk
- Background compaction (moving data out of sparse groups) and checksum backfill

---

## Repository Layout

```
src/
  lib.rs               # Re-exports all public types
  cxx.rs               # CXX bridge: all FFI types and function impls
  alloc/               # Space allocation layer (in-memory state)
    allocator.rs       # Single chunk-size Allocator
    allocator_counter.rs # AllocatorCounter + UsedSize (metrics)
    allocators.rs      # Multi-size Allocators (11 standard + exact)
    chunk.rs           # Chunk read/write, copy-on-write, safe_write
    chunk_allocator.rs # ChunkAllocator: group-level state machine
    group_allocator.rs # GroupAllocator: fallocate / deallocate tasks
    writing_chunk.rs   # WritingChunk (uncommitted write transaction)
  core/
    engine.rs          # Engine: top-level API
    backfill.rs        # Background fragment checksum backfill worker
  file/
    cluster.rs         # Single file: pread / pwrite / fallocate
    clusters.rs        # Collection of up to 256 cluster files per size
    fs_type.rs         # Filesystem detection (Direct I/O support)
  meta/
    batch.rs           # MetaBatch: WriteBatch + deferred per-namespace used-size deltas
    meta_key.rs        # RocksDB key format (all prefix constants)
    meta_merge.rs      # RocksDB MergeOperator for GroupState
    meta_store.rs      # MetaStore: all RocksDB read/write operations
    rocksdb.rs         # Low-level RocksDB wrapper
  types/
    access_timestamp.rs # AccessTimestamp: u64 = [32-bit primary][32-bit secondary]
    chunk_meta.rs      # ChunkMeta: full chunk metadata (serialised to RocksDB)
    constants.rs       # Chunk size constants
    group_id.rs        # GroupId encoding
    group_state.rs     # GroupState: 256-bit bitmap
    merge_state.rs     # MergeState for RocksDB merge ops
    position.rs        # Position: physical disk address encoding
  utils/
    aligned.rs         # Aligned buffer
    bytes.rs           # Bytes type
    result.rs          # Error type
    shards_map.rs      # Sharded HashMap (reduces lock contention)
    shards_set.rs      # Sharded HashSet
    size.rs            # Size type (KiB/MiB/GiB arithmetic)
    worker.rs          # Background Worker thread
```

---

## Architecture

```
Engine (core/engine.rs)
  ├── Allocators (alloc/allocators.rs)   — in-memory space allocation
  │     ├── [Arc<Allocator>; 11]         — standard 2^N sizes, 64KiB–64MiB
  │     └── DashMap<Size, Allocator>     — exact 4KiB-aligned sizes (lazy)
  ├── MetaStore (meta/meta_store.rs)     — RocksDB persistence
  └── File / Clusters (file/)            — physical I/O
```

### Chunk Size Classes

| Constant           | Value  | Notes                              |
|--------------------|--------|------------------------------------|
| `CHUNK_SIZE_INLINE`| 8 KiB  | Stored in RocksDB, no disk file    |
| `CHUNK_SIZE_SMALL` | 64 KiB | Smallest on-disk size              |
| `CHUNK_SIZE_NORMAL`| 512 KiB|                                    |
| `CHUNK_SIZE_LARGE` | 4 MiB  |                                    |
| `CHUNK_SIZE_ULTRA` | 64 MiB | Largest standard size              |
| `CHUNK_SIZE_NUMBER`| 11     | Standard sizes: 64KiB × 2^(0..10) |

**Exact size-class** (`exact_chunk_size = true`): data size rounded up to the
nearest 4 KiB multiple. Falls back to standard allocator when the result is a
power-of-two standard size.

### Group / Position Model

- One **Group** = 256 chunk slots of the same size.
- **Position** (u64): `[24-bit chunk_size >> 8][8-bit cluster][24-bit group][8-bit index]`
- Physical offset = `chunk_size × (group × 256 + index)`
- A disk chunk consists of its first `ChunkMeta::pos` and the ordered trailing
  `additional_positions`. Each extent contributes its complete slot capacity to
  the logical address space. Contiguous legacy chunks have no trailing positions.
  `ChunkMeta::positions()` enumerates every owned disk slot; `capacity()` sums them.
- Groups have four states tracked by `AllocatorCounter`:
  - **empty**: fallocated, 0 slots used
  - **active**: 1–255 slots used (includes frozen/compacting groups)
  - **full**: all 256 slots used
- Invariant: `(full + active + empty) × 256 × chunk_size` = total allocated disk space per size class

In-flight reads, owning FFI read handles and uncommitted writes can retain
physical extent references after metadata LRU eviction. A content cache can
store a `WeakChunk` to compare read-handle identities without pinning extents.
The position table tracks only positions with live references and stores the reference/alive state
together with a 32-bit fingerprint of the full engine chunk ID (including prefix).
The fingerprint fills the original entry's padding on 64-bit targets, keeping its
size at 16 bytes. Same-owner reloads and metadata versions may share a position;
references with different fingerprints are rejected. Fingerprints use a
process-wide seed and are not persisted.
Ordinary metadata loads use the bitmap and live-reference fingerprints without
reading the position-to-chunk index. This is a probabilistic in-memory check,
not an allocation generation or a full metadata consistency check.

Every `Chunk` owns a reference to each physical extent, including extents shared
with older metadata versions. Loading a layout references all extents before
publishing the handle and releases acquired references if any later reference
fails. When references reach zero the position-table entry is removed. A committed
position remains occupied in the group bitmap until deletion; an uncommitted or
deleted position is freed. Commit updates the bitmap, reverse index and namespace
used-size by the old/new position set difference, preserving shared extents.
Startup checks independent uncommitted positions for conflicts against the
position-to-chunk index, bitmap and other pending positions before installing any
temporary mappings. Recovery records the independent positions per pending chunk,
so a pending append can share a committed prefix while retaining the new tail's
in-memory reservation until commit or final release. Recovery trusts committed
metadata without validating the reverse mappings of its positions.

After a successful open, the caller may explicitly abandon a namespace's pending
writes with `discard_uncommitted_chunks(prefix)` (CXX:
`discard_uncommitted_raw_chunks`). This requires exclusive startup access before
normal writes or background maintenance. It validates the exact prefix length,
rejects active holders, synchronously deletes pending WAL records, then removes
the holders. Failed deletion retains the holders and their position reservations.
Committed metadata and dirty markers are preserved; the usual startup dirty
verification must still complete. `abort = true` is not proof of startup origin.

For a rejected foreground batch, `discard_chunks` (CXX: `discard_raw_chunks`)
consumes the active persisted handles while the caller holds their chunk locks.
Their pending WAL keys are deleted in one synchronous batch before the in-memory
holders are released. A write error leaves the pending records recoverable.

### Write Path

```
Engine::write / update
  └── update_chunk()
        ├── inline path → copy_inline_chunk() [data ≤ 8 KiB, no disk I/O]
        ├── new chunk   → write_new_chunk() → allocators.allocate() + write_new()
        ├── append     → retain extents + allocate tail on capacity growth + safe_write()
        └── CoW path   → chunk.copy_on_write() → allocate new + pread old + pwrite merged
  └── persist_chunks()  → RocksDB write_batch (WAL)
  └── commit_chunk()    → mark_alive(new extents) + mark_deleted(removed extents)
```

Standard append growth retains existing extents instead of copying their data:
64 KiB initially, then an additional 64 KiB, 128 KiB, 256 KiB, and so on. Logical
reads and writes split at extent boundaries while checksums remain indexed by
logical 64 KiB fragments. Existing CoW rules still provide reader isolation for
overwrites and shrinking truncates. CoW replacement capacity is selected only
from the resulting logical length, rounded to a standard size class or an exact
4 KiB-aligned class when requested; it does not reserve growth headroom from the
previous capacity. Physical relocation keeps layouts ending in 64 KiB extents
and moves only the slots in the group being compacted. Other layouts use a
contiguous replacement. Retired slots are released after references drain.

When a previous write remains pending, an append or extend that would write into
the committed layout's spare capacity uses CoW. The pending version may already
reference data in that space and must survive a replacement that fails before
persist. An append starting at a full layout can still allocate independent tails.
CXX exposes `RawReadExtent` descriptors; C++ batch read splits each logical request
into physical reads and reports completion only after all parts finish.

`UpdateReq::disable_append_optimization` defaults to false. Setting it true makes
an append that exceeds capacity allocate a contiguous CoW replacement sized from
the resulting logical length. In-capacity appends still share the current layout,
and existing multi-extent chunks remain readable and writable. This is a per-write
policy: changing it does not rewrite existing chunks or alter already prepared
pending writes. Exact-size allocation continues to use contiguous CoW for growth.

`UpdateReq::use_64kib_extents` defaults to false. When enabled, new disk layouts
use 64 KiB slots. An overwrite retains unchanged, aligned 64 KiB slots and
replaces modified ones. It reads old fragments when required to preserve bytes
and combines the resulting fragment checksums into the chunk checksum. An
overwrite of a legacy layout also copies preserved bytes out of incompatible
slots. Appends use existing spare capacity when safe and add as many 64 KiB
slots as needed, retaining any legacy extents. If a pending write may occupy the
spare capacity, the append replaces the affected slot in a fixed layout. A
shrinking truncate retains complete prefix slots and replaces a partial final
slot to protect readers of the old version. `exact_chunk_size` takes precedence
over `use_64kib_extents`, which takes precedence over
`disable_append_optimization`. Existing disk metadata uses the same extent
encoding and is read as stored.

`Chunk::write_new()` writes the data, any leading gap, and the zero-filled tail
to the slot capacity in one write operation (with retries for short writes or
interruptions). Aligned data uses `pwritev` with the shared zero buffer. Unaligned
data uses the existing aligned scratch buffer, fills the entire tail once, and
writes the full slot with `pwrite`. Capacity padding is excluded from the logical
length and checksums. In-place `safe_write()` does not fill the remaining capacity;
aligned gap padding and appended data are written together.

When a foreground allocation exhausts the preallocated group pool, it reserves a
group ID under the per-size-class allocator mutex, performs `fallocate` after
releasing the mutex, then reacquires the mutex to publish and consume the group.
A condition variable limits this slow path to one in-flight foreground group per
size class so concurrent writers reuse the result instead of over-allocating.

---

## RocksDB Key Space

| Prefix | Constant                        | Content                                      |
|--------|---------------------------------|----------------------------------------------|
| 1      | `CHUNK_META_KEY_PREFIX`         | chunk_id (V6 mixed encoding) -> ChunkMeta    |
| 2      | `GROUP_BITS_KEY_PERFIX`         | group_id → GroupState (256-bit bitmap)       |
| 3      | `POS_TO_CHUNK_KEY_PREFIX`       | position → chunk_id (reverse map for compact)|
| 4      | `USED_SIZE_KEY_PREFIX`          | prefix → used size counter                   |
| 5      | `USED_SIZE_PREFIX_LEN_KEY`      | prefix_len config                            |
| 6      | `TIMESTAMP_KEY_PREFIX`          | (write_ts, chunk_id) -> ChunkMeta snapshot    |
| 7      | *(reserved / unused)*           |                                              |
| 8      | `VERSION_KEY`                   | schema version                               |
| 9      | `WRITING_CHUNK_KEY_PREFIX`      | uncommitted chunk WAL entries                |
| 10     | `BACKFILL_KEY_PREFIX`           | queue of chunks needing fragment checksums   |
| 11     | `DIRTY_CHUNK_KEY_PREFIX`        | legacy dirty chunk IDs; read and cleared only |
| 12     | `ACCESS_TIMESTAMP_KEY_PREFIX`   | chunk_id -> `[access_timestamp u64 LE][access_count u32 LE]` |
| 20     | `DIRTY_CHUNK_EPOCH_KEY_PREFIX`  | `[epoch u64 BE][chunk_id]` -> empty; Direct I/O dirty markers |

**Key encoding note**: prefixes 1 and 12 use V6 marker-dependent chunk-ID
encoding. For a full ID `P | m | S`, `P` has the fixed `prefix_len` bytes and is
always complemented. If `m < 0x80`, complement both `m` and `S` exactly as V3
did. If `m >= 0x80`, store `m - 0x80` and leave `S` unchanged. A short prefix
without a marker is complemented throughout. The two encoded marker ranges are
disjoint; the new region follows ordinary ascending byte order. All public IDs
remain original IDs: callers must not complement them. Prefix 6 stores the
original namespace and ID suffix around its timestamp; its encoding is unchanged.
WAL, position-to-chunk, backfill, and dirty records also retain original IDs.

`V7_MULTI_EXTENT_CHUNKS` is database version 7. It retains the V6 key codec and
adds the trailing physical-extent list to `ChunkMeta`. Missing lists decode as
empty. New single-extent records encode an explicit empty trailing list; historical
records without that list remain readable. `additional_positions` uses ThinVec in
memory and derse's count-prefixed sequence encoding, identical to Vec on disk.
Opening V6 writable publishes V7 without rewriting chunk records. Older engines
must not open V7: their metadata decoder could otherwise silently ignore trailing
extents. Reverting requires relocating every fragmented chunk and an explicit
format conversion; lowering the version key alone is unsafe. An older database
requires a writable upgrade before read-only V7 access. Offline tools such as
`examples/chunk_viewer.rs` may instead use `MetaStore::open_for_inspection`,
which requires `read_only`, performs no upgrade, and accepts V0..V3 and V6/V7.
The caller decodes V0..V3 metadata keys with the V3 all-complemented codec
(`MetaStore::uses_v3_chunk_id_keys`). On a legacy database, use this store
only for inspection.

`V6_MIXED_CHUNK_ID_KEYS` introduced database version 6. Opening validates the persisted
`prefix_len` before decoding or migration and rejects a different value. The
legacy V0..V3 upgrade checks metadata and access-timestamp keys for original
ID markers `>= 0x80` before making any migration writes. It seeks past each
namespace's safe region rather than scanning every chunk. If unsafe keys exist,
it reports at most ten offending keys total, writing each diagnostic to stderr
and `tracing::error!` (hex database keys and original IDs), then returns an error
without publishing V6. Safe records keep
their existing key bytes. Older ETag and backfill migrations still complete
before the V6 codec is published, then the V7 gate is published. Versions 4
and 5 are reserved and rejected on open.

`query_chunks` / `batch_query_chunks` retain their existing API and take original
IDs. Each range must stay within one namespace, and each bound must contain at
least `prefix_len` bytes. After these checks, `begin >= end` returns no records.
A nonempty range that actually includes both encoding regions is `InvalidArg`,
even with a zero limit. `[old_begin, P | 0x80)` is valid because its upper bound
is exclusive. Different ranges in one batch may select different regions;
any error fails the whole call. New-region results are in ordinary byte order
and can resume at `last_id + [0]`; legacy-region ordering and its variable-length
range limitations are retained. Prefix scans match the exact encoded prefix,
including for `batch_remove`, and are not subject to this range restriction.

Valid metadata queries over `[begin, begin + one zero byte)` use an exact-key seek
for any positive count limit; zero returns an empty result. This applies to
single-range and batched queries. Mixed point/range batches share one iterator
snapshot, including access timestamps and access counts. A missing point returns
an empty result even if its exclusive endpoint exists.

`Engine::merge_query_chunks` (CXX free function `merge_query_raw_chunks`) merges
explicit `(engine, namespace_prefix)` sources over one namespace-relative
`[begin, end)` and one global count limit. Both bounds must start with a byte
`>= 0x80`; empty bounds are invalid. Prefix lengths must match across sources,
and every supplied prefix must have exactly that length. Results retain full
IDs but compare only the namespace-relative suffix. Equal suffixes are retained
in source order, so suffix-only pagination can skip duplicates when a limit
splits a tie. Each source holds its own iterator snapshot through metadata and
access-field reads; there is no shared snapshot across sources. A heap merges
current IDs and only winning metadata is decoded, using O(K + N) memory for K
sources and N results. The CXX `MergeQuerySource` borrows an Engine and prefix
only for the synchronous call; returned `RawChunks` owns its result.

`Engine::query_chunk_metadata_page` (CXX `query_raw_chunk_metadata_page`)
scans a namespace in committed-key order, merging pending records as in
`query_all_chunks`. Each call takes a fresh view. An empty `begin` starts the
scan. A nonempty `begin` is an inclusive full ID with the requested prefix.
A valid zero limit returns an empty page. Large limits, including `u32::MAX`,
are accepted. Collecting more than 2^22 distinct IDs in one call returns
`InvalidArg`; read smaller pages to enumerate larger namespaces. For pages
smaller than that ceiling, request one extra entry and resume
at the full ID of the first unconsumed entry. Pending deletions and retained
aborted writes report `uncommitted`. The result retains all physical extents
for `capacity()` and omits inline contents and fragment checksums.

Resync pages also allow both regions. `compare_sync_chunk_ids` uses V6 committed
key order on namespace-relative IDs: the empty ID first, the new region in
ascending byte order, then the legacy region in its original complemented order.
Committed scans, pending-entry filtering and page boundaries use the same order.
See [range-query examples](docs/query-chunks.md) and
[resync pagination](docs/sync-pagination.md).

Prefix 13 (`ACCESS_TIMESTAMP_INDEX_KEY_PREFIX`) was **removed** — do not
re-introduce it. The access_timestamp index (sorted by timestamp for range
queries) was deleted because it added an extra write per operation and was no
longer needed.

### Dirty cleanup epochs

Dirty markers sample the shared `MetaStore` epoch **after all physical writes
finish**, and are published in the same batch as their metadata or pending WAL.
Cleanup advances the epoch before `syncfs`, then deletes only epochs at or below
its own cutoff, plus legacy prefix 11 markers. Writers do not acquire an extra
lock. An old-epoch batch published late refers to data already covered by that
sync; a marker published after deletion can conservatively remain for the next
cleanup. Failed syncs neither delete markers nor roll the epoch back.

Opening resumes above the largest stored epoch; overflow is an error. Dirty
queries, counts and startup verification deduplicate chunk IDs across epochs.
The caller guarantees startup recovery (`check_dirty_chunks_on_load`) finishes
before normal operations and background maintenance begin; repeated recovery
checks also require exclusive access from the caller.

New engines read both dirty formats. Older binaries do not understand prefix 20;
clearing these markers does not make a V7 database compatible with an older
binary. Reverting also requires an explicit metadata-format conversion; do not
just lower the version key.

---

## CXX FFI Interface (`src/cxx.rs`)

The CXX bridge exposes Rust types and functions to the C++ caller. Key types:

| Rust type           | CXX type            | Purpose                              |
|---------------------|---------------------|--------------------------------------|
| `Engine`            | `Engine`            | Main engine handle                   |
| `Chunk`             | `Chunk`             | Read-only chunk reference            |
| `WeakChunk`         | `WeakChunk`         | Weak identity of a read handle       |
| `WritingChunk`      | `WritingChunk`      | Uncommitted write transaction        |
| `RawChunks`         | `RawChunks`         | Batch query result                   |
| `RawBatchChunks`    | `RawBatchChunks`    | Multi-range batch query result       |
| `RawBackfillStatus` | `RawBackfillStatus` | Backfill worker progress             |
| `LogGuard`          | `LogGuard`          | Holds rolling log file handle        |

`Engine::downgrade_raw_chunk(chunk)` returns an owned `Box<WeakChunk>`.
Keep the owning read reference from `get_raw_chunk` / `get_raw_chunks` alive
throughout this call. `WritingChunk::raw_chunk` returns a borrowed pointer
and is ineligible. A null pointer yields an expired handle. Store the weak
handle with the verified cached bytes. On lookup, `matches(current)` compares
against the live chunk held by the request. Metadata reloads, access-stat
updates and physical relocation can create a different Arc for the same data.
`expired()` becomes true when the last strong owner releases the original
Chunk. The weak handle reserves the Arc allocation address until its own drop
and can outlive the Engine. Each in-flight I/O retains its owning read handle
through completion.

`Engine::raw_chunk_strong_count(chunk)` uses the same input ownership contract
and returns a snapshot of this Rust Arc's strong count (zero for null). A count
of one can be an eviction hint for a caller holding the last strong reference.
The allocator tracks physical extent references separately in `position_rc`.

Key shared structs (must keep `UsedSize` ↔ `RawUsedSize` in sync):

- **`UpdateReq`**: write request parameters + output metrics fields
  (`copy_on_write_times`, `pwrite_times`, `allocate_latency`, etc.)
- **`RawMeta`**: flattened ChunkMeta for FFI (must be layout-compatible with `ChunkMeta`)
- **`RawUsedSize`**: per-size-class metrics exposed by `raw_count_chunk_sizes()`
  Fields (in order): `allocated_size`, `reserved_size`, `position_count`,
  `position_rc`, `full_groups`, `active_groups`, `empty_groups`
- **`RocksDBMetrics`**: prepare/write/finish latency (µs), `write_batch_len` (operation count),
  and `write_batch_bytes` (serialized batch bytes, including header and record encoding)
  per batch persist/commit call

**Critical invariant**: `UsedSize` (Rust, `#[repr(C)]`) and `ffi::RawUsedSize`
must have identical field order, types, and count. They are converted with
`std::mem::transmute`. A `static_assertions::const_assert_eq!` checks their
size and alignment at compile time.

---

## Metrics and Observability

### Per-size-class group metrics (`UsedSize` / `RawUsedSize`)

Exposed via `raw_count_chunk_sizes(chunk_size_list, used_size_list)`:

| Field            | Meaning                                                     |
|------------------|-------------------------------------------------------------|
| `allocated_size` | Total fallocated bytes for this size class                  |
| `reserved_size`  | Free (unallocated) bytes within fallocated space            |
| `position_count` | Distinct positions with live in-memory `Chunk` objects      |
| `position_rc`    | Number of live `Chunk` objects across tracked positions (not `Arc` strong references) |
| `full_groups`    | Groups with all 256 slots occupied                          |
| `active_groups`  | Groups with 1–255 slots used (incl. frozen/compacting ones) |
| `empty_groups`   | Fully empty groups held in the pre-allocated pool           |

Invariant: `(full_groups + active_groups + empty_groups) × 256 × chunk_size == allocated_size`

`allocated_size - reserved_size` = bytes actively used by live chunks.

### Per-request write metrics (`UpdateReq`)

Returned in-place by `update_raw_chunk()`. All are cumulative counters for
that single request:

- CoW: `copy_on_write_times`, `copy_on_write_latency` (µs), `copy_on_write_read_bytes/times/latency`
- Checksum: `checksum_reuse`, `checksum_combine`, `checksum_recalculate`
- Safe-write: `safe_write_direct_append`, `safe_write_indirect_append`,
  `safe_write_truncate_shorten/extend`, `safe_write_read_tail_times/bytes`
- Update stages: `meta_lock_times/latency`, `meta_lookup_times/latency`,
  `allocate_times/latency`, `pread_times/latency`, `pwrite_times/latency`.
  Latencies are in µs and accumulate completed operations within the request.
  `meta_lock` includes cache entry acquisition, LRU work and lock waits;
  `meta_lookup` includes cached lookup or loading metadata and access timestamps
  from RocksDB. `pread` includes CoW, append-tail and truncate reads; `pwrite`
  includes new-chunk tail zero-fill; a combined `pwritev` counts as one completed
  write operation. A stage with no operations must not produce
  a latency sample. Persistence/commit is measured separately by `RocksDBMetrics`.

---

## Important Conventions

### Never use `allocate_group` / `deallocate_group` on `AllocatorCounter`

Those methods no longer exist. Use the named transition methods instead:

| Transition         | Method                    |
|--------------------|---------------------------|
| new fallocate      | `on_group_fallocated()`   |
| group returned     | `on_group_deallocated()`  |
| empty → active     | `on_group_empty_to_active()` |
| active → full      | `on_group_active_to_full()` |
| full → active      | `on_group_full_to_active()` |
| active → empty     | `on_group_active_to_empty()` |
| active → frozen (compact start) | no counter change — frozen counts as active |
| frozen → active (compact abort) | no counter change |
| frozen → empty (compact done)   | `on_group_active_to_empty()` |

### `pub use ::cxx::{CxxString, CxxVector}` in `src/cxx.rs`

Must use the `::cxx::` path (absolute), not `cxx::`, because the file is
named `cxx.rs` and is imported as a module named `cxx` via `use crate::*`,
creating an ambiguity. Never simplify this import.

### Chunk ID encoding in RocksDB keys

Chunk IDs under prefixes 1 and 12 use the V6 mixed encoding. Use the
`MetaKey::*` constructors and parsers with the fixed namespace `prefix_len`;
do not encode IDs manually or use a process-global prefix length. Prefix 6
stores original IDs. The explicit V3 helpers are only for legacy-format
inspection and migration. Prefixes 14–19 are reserved.

### `UsedSize` / `RawUsedSize` layout

These two structs are transmuted between each other in `raw_count_chunk_sizes`.
If you add or reorder fields in one, you must do the same in the other. The
`static_assertions` block at the bottom of `cxx.rs` enforces size and
alignment equality but not field order — field order errors are silent.

---

## Testing

```bash
# Run all unit tests
cargo test

# Run only alloc / meta / core module tests (fast, no SIGABRT risk)
cargo test alloc:: meta:: core::
```

There is a known pre-existing `IO Safety violation: owned file descriptor
already closed` SIGABRT that may occur in certain tests involving Direct I/O.
This is not related to the alloc/meta/core modules. The `alloc::`, `meta::`,
and `core::` test subsets are reliable.

Tests use `tempfile::tempdir()` for isolation. The `.config/nextest.toml`
configures `cargo nextest` if it is available.

---

## What NOT to Do

- Do not re-add prefix 13 (`ACCESS_TIMESTAMP_INDEX_KEY_PREFIX`). It was
  intentionally removed to eliminate the extra write per update operation.
- Do not add index keys that are written on every chunk write without explicit
  approval — each extra key adds RocksDB write amplification.
- Do not add new fields to `UsedSize` without also adding them to
  `ffi::RawUsedSize` in the same order.
- Do not call `counter.init(allocated, reserved)` with only two arguments —
  the signature now requires five arguments including group counts.
