# Using a local prefix index for KVCache CHECK

`KvCachePrefixIndex` is an optional native C++ helper for a router that
already computes one ID per complete prefix. A hit is a **routing estimate**.
Only the leading run of complete, version-matched reads can be reused.
The index does not change `KvCacheClient::read` or enable a background service.

## Maintaining one index

- Serialize calls per index, for example on the owning CHECK shard. Release
  the shard lock during I/O. Discard superseded write completions. Keep a
  separate domain for incompatible models, layouts, tenants or routing maps.
- Use `blobKeyToChunkId(makePhysicalKey(physicalTable, key.key))` for each ID.
  Each key must identify the **entire** prefix, including the reuse domain.
  A repeated token block or an arbitrary list of blob keys cannot be searched
  this way. Keep the original keys for issuing reads.
- After a successful native write or metadata check, call `publish` with
  the ID and the returned `meta.etag`, in parent-first order. Each new
  version needs a distinct nonempty ETag. Pass the exact parent block,
  or a null parent for a root. Invalidate the old version before replacing
  it. Recheck descendants before publishing them again.
- When consuming a finalized GC worker trace, forward individual deletions
  to the appropriate owner. For an already decoded record, use

```cpp
if (event.eventType == GcEventType::GC_DELETE && event.numDeleted == 1 && !event.etag.empty()) {
  index.invalidate(event.blobId, event.etag);
}
```

A version match removes that node and all its descendants from the index.
Removing B from A-B-C and A-B-D leaves A visible on both paths. A-X stays
visible. This operation does not delete the remaining blobs from storage.

`GC_DELETE` is a best-effort structured trace. Delivery may be delayed,
disabled or lost. A consumer must supply transport and shard routing.
The appended `etag` column changes the Parquet schema. Separate old and new
files for positional readers and skip unversioned files for invalidation.
Ignore empty trailing rows. `BlobChangeLog` uses logical table names and
scan times and lacks version information. Use it for accounting only.

## Checking and reading

For a valid path, membership is monotone because publication requires a live
parent and removing an ancestor also removes its descendants. `match` makes
O(log n) hash lookups over precomputed IDs. Plan construction and confirmation
are linear in the selected prefix. Invalidation visits the removed subtree
and scans its parent's direct children.

```cpp
// In the CHECK owner, with ids and reqs in the same root-to-leaf order.
const auto count = index.match(ids);
// On the selected route, capture current versions under the same ownership.
const auto plan = index.plan(std::span(ids).first(count));
// Outside the lock. Supply a full-size output buffer per request.
auto reads = co_await client.read(physicalTable, std::span(reqs).first(plan.size()), /*metaOnly=*/false);
// Back on the owner, validate the returned data against the original plan.
const auto readable = index.confirm(plan, reads);
```

Skip I/O for an empty plan. A miss or version mismatch cuts the affected
subtree even when the GC notification was lost. An error, short read or
incomplete batch stops reuse for this request without removing shared entries.
Validate application-specific sizes, model state and resume boundaries before
skipping any computation. On restart, start empty and repopulate from
confirmed metadata. The index has no built-in memory cap. Its owner can
invalidate cold subtrees to stay within a memory budget.
