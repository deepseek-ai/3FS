# Contiguous KVCache prefix checks

Link `kvcache-prefix` and include `client/kvcache/prefix/KvCachePrefixCheck.h`.
Use one checker per physical table and reuse domain. The native client must
outlive the checker and all in-flight operations. The regular per-key CHECK
API keeps its existing semantics.

```cpp
// Once, while setting up the routing service.
auto opened = kvcache::KvCachePrefixCheck::open(client, table, {.traceDir = gcTraceDir});
CO_RETURN_ON_ERROR(opened);
auto checker = std::move(*opened);

// For each request, pass one root-to-leaf path, starting at depth zero.
auto estimate = co_await checker->check(requests);
CO_RETURN_ON_ERROR(estimate);
// Use *estimate for routing only. On the chosen route, provide full-size
// output buffers and use the verified count for this request.
auto readable = co_await checker->read(requests);
CO_RETURN_ON_ERROR(readable);
```

The caller must use unconditional keys. Each key must identify its **entire**
prefix, including model, layout and tenant. Raw token blocks or arbitrary
lists of IDs do not meet this requirement. A new version of the same key
needs a unique nonempty ETag. Full reads validate versions and lengths.
Before skipping computation the caller must still check model-specific
state, layout and resume boundaries.

## Request handling

A cold path issues one batched metadata query through `KvCacheClient::read`
with `metaOnly` and `skipUpdateAccessTs` set. When a path extends a cached
prefix, the query covers only the unknown suffix, preserving the original
depths. Extending a 1,023-block hit by one block queries one key. The
checker rechecks the last matched block's version and the prefix length
after I/O. A detached suffix is discarded. Publication stops at the first
missing block. A newer overlapping fill supersedes older requests for the
same keys. No directory lock is held across I/O.

A warm CHECK validates the shape of the request in O(n) time. Because all
published blocks have live ancestors, the search uses O(log n) hash lookups
and constructs only the probed physical IDs. A cached hit does not refresh
access timestamps. A full read updates normal access timestamps and costs
O(n) for the selected path.

`read` checks the route again and snapshots the connected path. Each checker
keeps up to two immutable plans of block IDs and versions. Reuse requires
an exact match of every key in the selected prefix. Plans own no request
buffers. An eviction, index reset or incomplete confirmation clears the
cache. In-flight readers retain their snapshot and check it against the
live index after I/O. Each call still reads the data and returns only the
leading run of complete, version-matched reads. A definite
miss or version mismatch invalidates the affected subtree. A short read
or transient error stops reuse without removing shared entries. Ignore
all buffers beyond the returned count.

The default miss TTL is one second. A rewritten block may remain hidden
until the next check after this interval. Set `missTtl` to zero to disable
negative caching. The default limit is 1,048,576 blocks per checker.
When a suffix would exceed the limit the checker queries the whole path
so it can rebuild the local index from the root. If another fill consumes
the remaining capacity during a suffix query, the checker returns the
current match and leaves the suffix for a later call. Index resets do not
evict data from storage.

## GC trace input

Make the GC workers' `event_trace_log` files visible to the checker under
`traceDir`. The directory must exist. A background thread recursively polls
it once per second by default. Set `pollInterval` to tune this interval.
An empty directory setting disables polling. No network transport is
provided. The consumer does not remove files. Limit retention on the
producer side because the poller tracks file metadata for the visible tree.

The successful conditional delete now appends the metadata ETag as an
opaque Parquet BINARY column to `GC_DELETE`. Separate schemas for positional
readers. The consumer skips files without a binary version, empty trailing
rows and aggregated records. It checks the schema and validates a complete
file before applying any rows. Incomplete or damaged files are retried.
The file name, size and modification time suppress duplicate work. Replaying
a record only invalidates the matching physical blob ID and ETag.

Removing B from A-B-C and A-B-D leaves A visible on both paths, while A-X
remains intact. Delivery depends on the worker closing the file, its
visibility at the consumer and the poll interval. This trace is best effort.
If it is missing or late, a routing estimate can temporarily be too high.
Always confirm actual data before reuse.

## Running the native benchmark

Use an existing table populated by `kvcache-bench` with identical prefix,
tree count and depth. For example, on a configured cluster run

```sh
admin_cli --cfg "$admin_cfg" -- kvcache-bench --table bench_demo \
  --rw read --meta_only --skip_update_access_ts --trees 8 --tree_depth 128 \
  --batch 128 --coroutines 2 --seconds 30 --prefix_check --gc_trace_dir "$traces"
```

Omit the last two options and the directory argument for per-key metadata
reads. Compare batch latencies. A prefix operation counts one path, while
the per-key benchmark counts individual results. Random reads, partial
trees and batches spanning more than one tree are unsupported in prefix mode.
