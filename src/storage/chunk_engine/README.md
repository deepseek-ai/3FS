# chunk-engine

![Architecture](./docs/architecture.drawio.svg)

[Live resync metadata pagination: interfaces, ordering, concurrency semantics, and Rust/CXX examples (Chinese)](./docs/sync-pagination.md)

[Transparent chunk ID encoding and range queries: legacy/new regions, pagination, and format upgrade (Chinese)](./docs/query-chunks.md)

[Continuous read/write and GC stress testing: running and latency metrics (Chinese)](./docs/continuous-stress.md)

### Write-age distribution of non-inline chunks

```sh
cargo run --release --example chunk_viewer -- /path/to/engine/meta \
  --prefix-len 4
```

`--prefix-len` must match the database's namespace prefix length. The tool scans metadata read-only and counts each committed non-inline chunk once using the elapsed time from `ChunkMeta::timestamp` to scan start (timestamps later than scan start count as zero). It prints P10, P20, ..., P90, P95, P99, and Max formatted as `<days>d HH:MM:SS.ffffff`. `~` marks quantile estimates with relative error below 0.8%, while Max is exact. By default, quantiles are printed after diagnostics; pass `--write-time-distribution` to output only the quantiles and Max.

### Design

1. The entire Chunk Engine can be divided into two components:
   1. **Allocator**: Responsible for allocating/reclaiming chunks and modifying memory states.
   2. **MetaStore**: Responsible for persisting allocation/reclamation events.
2. Workflow for writing a new chunk:
   1. The **Allocator** assigns a new chunk position, pointing to a disk space (purely in-memory operation).
   2. Write data to this chunk position. If a power failure or write failure occurs at this stage, no existing data is affected.
   3. Generate corresponding chunk metadata and persist it alongside the allocation event to the **MetaStore**. Using RocksDB's WriteBatch ensures **atomic** updates—the entire write operation either succeeds or fails, with no intermediate states.
3. Maintaining the Allocator's in-memory state:
   1. At startup, the Allocator **quickly** loads all allocation information from RocksDB.
   2. Allocation is performed in-memory first, followed by persistence. If a failure occurs before persistence, the allocation event is lost.
   3. Reclamation first persists the event to disk, then modifies the memory state. Even if a chunk deletion event is persisted, the chunk remains readable as long as memory holds its reference.
   4. This ensures conflict-free read/write operations: a read operation acquires a chunk reference, guaranteeing the chunk's validity until the read completes.
4. Each on-disk `Chunk` owns a reference to each of its extents. Reads return an
   `Arc<Chunk>` that keeps these extents readable through concurrent writes,
   relocation and deletion. An uncommitted allocation becomes reusable once
   its last holder releases it.

### Allocator

Storage hierarchy:

1. **Chunk**: Basic data unit, currently proposed as 64KB, 512KB, and 4MB.
2. **Group**: Each group contains 256 chunks (16MB, 128MB, or 1GB depending on chunk size).
3. **File**: For 512KB chunks, a single file (~120GB) contains ~960 groups.
4. **Disk**: Single disk capacity of 30TB, divided into 256 files per chunk size.
5. **Node**: A single node contains 10–20 disks.

This configuration supports up to ~1.2 billion chunks and ~5 million groups per machine.

Implementation details:
1. Each group uses a 256-bit bitset (4 `uint64_t`) to track allocation status.
2. Maintain three in-memory structures:
   - `allocated_groups`: Groups with allocated space but no chunks assigned.
   - `unallocated_groups`: Groups without allocated space.
   - `active_groups`: Map of `<group_id, group_state>` tracking allocation status.
3. Chunk allocation workflow:
   1. Prioritize finding free slots in `active_groups` using **`__builtin_ctz`** for fast bitwise operations.
   2. If `active_groups` is empty, acquire a new group from `allocated_groups`.
   3. If `allocated_groups` is empty, fetch a group from `unallocated_groups` and allocate disk space synchronously.
4. Background threads:
   - **`allocate_thread`**: Maintains `active_groups` within a target size range to ensure in-memory allocation efficiency.
   - **`compact_thread`**: Periodically scans `active_groups`, migrates all chunks from selected groups, releases space, and returns groups to `allocated_groups`.

### MetaStore

Persists three mappings:
1. **`chunk_id -> chunk_meta`**: Metadata includes chunk location, length, hash, version, etc., serialized using **`derse`**.
2. **`group_id -> group_state`**: Tracks chunk allocation status within groups, leveraging RocksDB's **MergeOp** for atomic updates.
3. **`chunk_pos -> chunk_id`**: Maps physical positions to chunk IDs, used by `compact_thread` during chunk migration.

### Chunk Engine

1. The metadata cache maps `chunk_id` to `Arc<Chunk>`.
2. A read request retains its own `Arc<Chunk>` until I/O completes.
3. **Write operation workflow**:
   1. Query `MetaCache` to retrieve the current `chunk_info`.
   2. Invoke `Allocator::allocate()` to obtain a new chunk position.
   3. Read existing chunk data, write it to the new chunk position, append the new write request, and generate `new_chunk_info`.
   4. Persist `new_chunk_info` to the **MetaStore** along with a release record for the original chunk position.

### C++ content cache identity

A content cache can store verified bytes alongside the `rust::Box<WeakChunk>`
returned by `engine.downgrade_raw_chunk(chunk)`. Create it while holding a
read handle from `get_raw_chunk` or `get_raw_chunks`. On a later read, acquire
the current owning read handle and call `identity->matches(*current)` before
serving those bytes. Reloading metadata, updating access statistics or moving
a chunk can give the same bytes a new handle and produce a cache miss.

When the last strong owner releases the original chunk, its extent references
are released and `identity->expired()` returns true. The weak handle then
reserves only the Arc allocation, which prevents address reuse during identity
comparison. A cache may discard expired entries at its convenience. Each
request keeps its owning read handle through all asynchronous I/O.

### RocksDB metrics

These methods return the interval since the previous call to the same method:

- `take_raw_rocksdb_db_get_count_micros()`: number of point lookups and their total duration in microseconds (`rocksdb.db.get.micros`); empty below `kExceptDetailedTimers`
- `take_raw_rocksdb_db_seek_count_micros()`: number of timed keyed seeks and their total duration in microseconds (`rocksdb.db.seek.micros`); `Next` is not counted; empty below `kExceptDetailedTimers`
- `take_raw_rocksdb_block_cache_hit_count()`: block cache hits (`rocksdb.block.cache.hit`)
- `take_raw_rocksdb_block_cache_miss_count()`: block cache misses (`rocksdb.block.cache.miss`); a miss may still be served from the page cache
- `take_raw_rocksdb_db_write_bytes()`: serialized `WriteBatch` bytes of every `DB::Write` call (`rocksdb.bytes.written`)
- `take_raw_rocksdb_db_write_count_micros()`: number of `DB::Write` calls and their total duration in microseconds (`rocksdb.db.write.micros`); empty below `kExceptDetailedTimers`
- `take_raw_rocksdb_wal_sync_count_micros()`: number of WAL syncs and their total duration in microseconds (`rocksdb.wal.file.sync.micros`); empty below `kExceptDetailedTimers`
- `take_raw_rocksdb_compaction_write_bytes()`: automatic and manual compaction file I/O write bytes
- `take_raw_rocksdb_flush_write_bytes()`: memtable flush file I/O write bytes
- `take_raw_rocksdb_stall_micros()`: total write stall time in microseconds (`rocksdb.stall.micros`)

Each method advances its own sampling baseline without consuming the other metric or resetting RocksDB's underlying statistics. The first call returns what accumulated since open; discard it if collection should start from that point. Reopening starts fresh baselines. Engine clones share each baseline, so use one collector per metric per metadata DB. The metrics may be collected at different intervals.

The statistics level is `EngineOption::stats_level` at open. The CXX method `set_rocksdb_stats_level_cxx` changes it on an open engine using the same numbering.

Two methods report current values instead:

- `raw_rocksdb_immutable_memtable_count()`: number of immutable memtables waiting for flush (`rocksdb.num-immutable-mem-table`)
- `raw_rocksdb_level0_file_count()`: current number of level-0 files (`rocksdb.num-files-at-level0`)

They read RocksDB properties and consume no sampling baseline.

Compaction and flush bytes include Direct I/O alignment padding and exclude WAL and chunk-file writes. They measure distinct operations and are not total device I/O.

Call once per second and report the returned interval bytes directly, or add them
to reporting counters. For example, in the periodic callback with a CXX `Engine`
reference named `engine`:

```cpp
const auto compaction_bytes = engine.take_raw_rocksdb_compaction_write_bytes();
const auto flush_bytes = engine.take_raw_rocksdb_flush_write_bytes();
// Replace with the application's interval reporting functions.
report_compaction_write_bytes(compaction_bytes);
report_flush_write_bytes(flush_bytes);
```

For bytes/second, divide by the actual elapsed time between calls. RocksDB
publishes compaction progress in batches and at completion, and flush bytes near
flush completion, so one-second deltas can be uneven. Sampling reads in-memory
statistics without disk I/O.

### Discarding a rejected write batch

Call `Engine::discard_chunks` with the persisted writing handles while holding
the batch's chunk locks. The CXX method `discard_raw_chunks` consumes every
handle on both success and failure. The operation synchronously deletes only
the batch's pending WAL records. A failure leaves them available for recovery.

### Pending writes at startup

After `Engine::open()` succeeds, choose whether to recover or discard the pending
writes loaded for each prefix. Use `handle_uncommitted_chunks(prefix, chain_ver)`
for recovery, or `discard_uncommitted_chunks(prefix)` when the caller has decided
to abandon them. The CXX equivalents are `handle_uncommitted_raw_chunks` and
`discard_uncommitted_raw_chunks`. The prefix must contain exactly the configured
`prefix_len` bytes; use an empty prefix when `prefix_len` is zero.

Discard requires exclusive startup access, before normal writes or background
maintenance begin. It synchronously deletes the pending WAL records before
releasing their in-memory holders, and returns the number discarded. Committed
data is preserved, and positions still held by readers remain valid. The CXX
wrapper clears and sets its `error` string; check it before interpreting the count.

Discard keeps dirty markers. Complete the usual `check_dirty_chunks_on_load`
(`raw_check_dirty_chunks_on_load` in CXX) recovery before starting normal
operations or background maintenance.

### Testing

Each opened `Engine` opens at least 5,632 file descriptors (11 standard size
classes × 256 cluster files × 2 fds). The `chunk_engine` test binaries
automatically raise their soft `RLIMIT_NOFILE` up to the process hard limit
before tests run. If the hard limit is too low (for example `1024`), raise it
before running `cargo test -p chunk_engine`, or limit concurrency on high-core
hosts with `cargo test -p chunk_engine -- --test-threads=8`.
