# Native filesystem client

`src/client/fs` (CMake target `fs`) lets a process use a 3FS cluster without a
FUSE mount. `fs::Client` combines the mgmtd, meta and storage clients in one
runtime and provides:

- namespace operations and regular-file handles (`fs::File`);
- the existing storage-backed blob directory protocol, with authorized uploads
  (`BlobPut`) and incremental enumeration (`BlobScan`);
- cluster administration helpers (`ClientForAdmin`).

The API consists of C++20 coroutines returning `CoTryTask`; it is not a stable C
or Rust ABI. It needs neither a FUSE mount nor Linux root, but requires network
access to the cluster and the configured RDMA devices.

| File | Contents |
| --- | --- |
| `Client.h`, `Client.cc` | `Client`, `File`, `BlobPut` and `ClientForAdmin` |
| `BlobScan.h`, `BlobScan.cc` | `BlobScan` incremental blob enumeration |
| `tools/fs/fs.cc` | `fs_main`, a minimal example program |

## Quick start

```cpp
using namespace hf3fs;
using folly::coro::blockingWait;

client::fs::Client::Config config;
config.set_cluster_id("my-cluster");
config.mgmtd().set_mgmtd_server_addresses({mgmtdAddress});  // net::Address
config.user_info().set_uid(flat::Uid{1000});
config.user_info().set_gid(flat::Gid{1000});
config.user_info().set_token(token);

client::fs::Client client(config);
RETURN_ON_ERROR(client.start());

auto file = blockingWait(client.open(Path("/data/out.bin"), O_CREAT | O_WRONLY));
RETURN_ON_ERROR(file);
RETURN_ON_ERROR(blockingWait(file->write("hello", 0)));
RETURN_ON_ERROR(blockingWait(file->close()));  // publishes the new length

client.stop();
```

`blockingWait` suits plain threads such as `main()`; inside a coroutine, use
`co_await`. Never block a 3FS executor thread this way.

## Configuration

`Client` keeps its own copy of `Client::Config`: later changes to the caller's
object have no effect, so construct a new `Client` to apply a different
configuration. `Config::init(&argc, &argv)` loads the TOML file given by `--cfg`
and applies `--config.<key>=<value>` overrides, as `fs_main` does.

| Item | Default | Notes |
| --- | --- | --- |
| `cluster_id` | empty | Must match the cluster. |
| `user_info.{uid,gid,gids,token}` | process UID, GID and groups; empty token | Identity used by overloads without a user argument. |
| `ib_devices` | | RDMA devices started by `start()`. |
| `client` | | `net::Client` settings. |
| `mgmtd` | routing auto-refresh and client-session renewal enabled | Set `mgmtd_server_addresses`. |
| `meta` | | Meta client settings, such as retries and timeouts. |
| `storage` | `implementation_type = RPC` | Storage backend (`RPC`, `Txn`, `Blob` or `InMem`) and its settings, including the per-IO `traffic_control.{read,write}.max_batch_bytes` limits. |
| `metadata_cache_ttl` | 1 s | `stat` cache lifetime; zero disables the cache. |
| `metadata_cache_capacity` | 4096 | Positive maximum number of cached `stat` results. |
| `blob_put_max_duration` | 3 h | Blob upload lifetime; see [Uploads](#uploads). |
| `blob_dir_stat_max_age` | 1 min | Blob directory stat freshness; see [Uploads](#uploads). |

## Lifecycle and threading

`start()` builds a new runtime:

1. starts the IB devices and the `net::Client`;
2. starts the mgmtd client, refreshes routing information and establishes a
   client session, which is renewed in the background;
3. creates the storage client and, for an RPC-derived (`StorageClientImpl`,
   including Txn) or Blob backend, one shared `BlobDirectory`;
4. creates the meta client and starts its background tasks.

If a step fails, `start()` returns its error without installing the new runtime.
`stop()` stops the meta, storage and mgmtd clients and joins the network
threads. A stopped client can be started again; that creates a new runtime.

- File handles, blob objects and sub-client accessors share the runtime through
  `shared_ptr`s and keep it alive after `stop()` or `Client` destruction.
  Except for the blob methods, which return `kIOError`, using the client before
  `start()` or after `stop()` is invalid.
- Serialize lifecycle calls with all requests, including the implicit close in
  `File` destruction, and close writable files before `stop()`.
- `stop()`, destroying an unclosed writable `File` and releasing the last
  runtime owner can wait for RPCs and background tasks and join client threads.
  Run them **outside 3FS executors**.
- Tasks start lazily. Keep the `Client` and any reference arguments of a
  namespace operation alive until its task completes. The blob task factories
  instead bind the runtime and copy their inputs when called.
- Different requests and different `File` handles may run concurrently;
  operations on one `File` must be externally serialized.

## Identity and path resolution

Every namespace method has an overload that uses `Config::user_info` and one
that takes a request identity (`flat::UserInfo`: UID, GID, groups and token).
Meta checks permissions with that identity. The client does not authenticate
users or map them to 3FS identities: embedders must resolve each authenticated
user to an authoritative UID, GID, group list and token.

`open_at(user, ...)` binds that identity to the handle's storage IO, `sync()`
and `close()`. Permissions are checked when the file is opened, not again on
each IO.

Paths start at the cluster namespace root; `open_at` resolves relative paths
from `parent`. `open` and `open_at` reject input paths containing `..`, while
the other methods use normal Meta path resolution. Symlink targets can still
leave a directory, so rejecting `..` is not a subtree boundary: embedders that
export a subtree must enforce it themselves.

## Namespace operations

| Method | Behavior |
| --- | --- |
| `mkdir(path, perm = 0755, recursive = false, layout = {})` | Creates a directory; `recursive` also creates missing parents. New files and directories inherit the parent's layout unless one is given. |
| `open(path, flags = O_RDONLY, perm = 0644)` | `open_at()` from the root. |
| `open_at([user,] parent, path, flags, perm)` | Opens or creates a regular file; see below. |
| `stat(path, followLastSymlink = true)` | Returns the inode; results are cached (see [Metadata cache](#metadata-cache)). |
| `list(path, prev = {}, limit = 1024, needStatus = true)` | Returns one page of entries. `limit` is a hint: a page can be larger or smaller. Pass the last entry name as `prev` while `ListRsp::more` is true. Blob entries are not listed. |
| `remove(path, recursive = false)` | Removes an entry; a non-empty directory requires `recursive`. |
| `rename(src, dst, flags = 0)` | Renames an entry; `flags` may be `RENAME_NOREPLACE` or `RENAME_EXCHANGE`. |

Opening a file:

- Supported flags are an access mode (`O_RDONLY`, `O_WRONLY` or `O_RDWR`),
  `O_CREAT`, `O_EXCL`, `O_TRUNC` and `O_NOFOLLOW`. Others, such as `O_APPEND` or
  `O_SYNC`, return `kInvalidArg`: IO uses explicit offsets, and `sync()` and
  `close()` publish metadata. Only `O_CREAT` creates a missing file, and
  `O_TRUNC` requires `O_WRONLY` or `O_RDWR`.
- Without `O_NOFOLLOW`, symlinks are followed. With it, `path` must be a single
  name other than `.` or `..`: a symlink is rejected with `kTooManySymlinks`, an
  existing file is opened by inode without a second path lookup, and a missing
  file is created directly in `parent`.
- Only regular files can be opened.
- Writable opens reject a parent directory that has already been deleted
  (concurrent namespace changes can still race), register a file session, and
  disable partial dynamic striping in metadata so that files created through
  FUSE can grow beyond their initial stripe.

## Metadata cache

`stat()` caches successful results by full request identity, path and follow
flag. An entry expires `metadata_cache_ttl` after its query was issued, and at
most `metadata_cache_capacity` entries are kept, evicting the least recently
used. Local `mkdir`, `remove` and `rename`, writable or creating opens, and
`sync()`/`close()` of handles with local writes clear the whole cache; a reply
issued before such a change is not cached. Read-only handles do not invalidate
it.

Changes made elsewhere, including permission or token revocation, can stay
invisible for up to the TTL. `list()`, `open` and file IO consistency checks
always query Meta. Mutations made directly through `meta_client()` bypass
invalidation.

## File handles

`File` is move-only; it holds its identity and a share of the runtime.

- `file()` is the metadata and layout snapshot from open or the last
  `sync()`/`close()`. `length()` is that length extended by this handle's
  successful writes.
- `read(data, offset, fillZero = false)` reads at most `data.size()` bytes into
  `data`, stops at `length()` and returns the byte count. Without `fillZero`, a
  missing chunk fails with `kChunkNotFound` and a short chunk ends the read
  early. With `fillZero`, holes read as zeros, but a chunk missing because the
  layout changed since open or sync (for example after migration) fails with
  `kInvalidFileLayout` until `sync()` or reopen. Because `length()` is a
  snapshot, a file truncated by another client reads as zeros up to the old
  length until `sync()` or reopen. A storage error fails the whole call, even
  after earlier batches were copied into `data`. Write-only handles return
  `kNoPermission`.
- `write(data, offset, options = {})` writes to storage; read-only handles
  return `kNoPermission`, and a range that overflows the 64-bit offset is
  rejected before IO. The new length stays local until `sync()` or `close()`.
  A failed or cancelled write may have partially changed storage: `sync()`
  before relying on `length()`, and retry `sync()`/`close()` from an
  uncancelled context after the write completes.
- `sync()` publishes this handle's writes and IO timestamps and refreshes the
  snapshot, keeping the write session open. Meta takes the length from storage,
  which also covers partially failed writes. Without local writes, `sync()`
  only refreshes metadata and never publishes another writer's length.
- `close()` does the same and releases the write session. Check the result of
  `sync()` or `close()` before reporting an upload as complete.
- Only writable handles register file sessions. Read-only `sync()`/`close()`
  publish the access time without a file session or write-close event.
- Destroying an unclosed writable handle closes it on a best-effort basis: this
  blocks, only logs errors, and is skipped once the runtime is stopped.

Each `read()` or `write()` stages data through one pooled 64 MiB RDMA buffer.
A runtime has 64 of them, and further calls wait for a free buffer. A request is
processed in serial batches of up to the buffer size; each batch issues
per-chunk IOs of at most the storage `traffic_control.{read,write}.max_batch_bytes`,
using the routing snapshot current when the call started. Reads verify checksums.

## Administration and sub-clients

`client_for_admin()` returns a `ClientForAdmin` that sends cluster-management
requests with the configured identity; mgmtd requests require administrator
privileges.

- `routing_info(force)` refreshes routing information, blocking the calling
  thread, and returns it.
- `create_target(node, req)`, `set_chains(chains)` and
  `set_chain_table(table, chains, desc)` manage targets and chains.
- `add_cr_ec_mapping(id, crTable, ecTable, crGroupSize, dataFragments,
  parityFragments)` adds a CR-to-EC mapping between version 1 of both chain
  tables, encoded with ISA-L Reed-Solomon (Cauchy) and word size 8.

`mgmtd_client()`, `meta_client()`, `storage_client()`, `storage_client_impl()`
and `storage_client_txn()` return aliasing `shared_ptr`s to the sub-clients that
keep the runtime alive. They are meant for tests and low-level callers. The
typed storage accessors return null for other backends.

## Blob directories

Blob directories keep their entries only in storage, so ordinary Meta listings,
including `list()`, do not show them. `fs::Client` exposes the existing
`blobdir::BlobDirectory` protocol, which is shared with FUSE; there is no
separate fs blob format or second implementation of blob IO.

### Runtime and authorization

`blob_client()` returns an aliasing `shared_ptr` to the runtime's
`BlobDirectory` that keeps the runtime alive. Unsupported backends (`InMem`)
return `kNotSupported`; requests before start or after stop return `kIOError`.

The protocol object performs no Meta authorization. Resolve the path using the
caller identity, then call `check_blob_directory(user, inode, access, layout)`
before direct operations. It refreshes directory liveness and ACLs, rejects a
changed layout and read-only mutations, and checks the freshness of the stat
response. Use the original layout for subsequent checks.

Before **every** `removeBlob`, pass `removing=true` to `check_blob_directory`.
Removal always adds `WRITE | EXEC` to the requested access. In a sticky directory,
only root or the directory owner passes this check: blob entries have no separate
owner. Direct use of the underlying protocol does not apply these fs checks.

Finish outstanding operations before `stop()`. Keep a protocol handle alive until
all raw `PutSession`s obtained from it are destroyed. Scans, upload checks and
upload handles also retain the runtime. `check_blob_directory()`,
`begin_blob_put()` and `scan_blobs()` bind the current runtime and copy their
inputs when called, not when their lazy tasks are awaited: a task stays valid
after its `Client` is destroyed, and fails with `kIOError` if that runtime was
stopped, even if the `Client` was restarted. Releasing the runtime's last owner
can stop/join threads and block on RPC shutdown, so release that owner **outside
client executors**, including when destroying a callback or its coroutine frame.

### Uploads

Use `begin_blob_put(user, inode, layout, name, mode, ...)` to create a `BlobPut`
containing the original protocol `PutSession` and its fixed authorization/deadline
check. The factory records the upload start when called, before its task is
awaited, authorization or session creation, and runs the initial check itself.
It cannot attach a new deadline to an existing session. Copying its check
preserves the original deadline; a new upload creates a new session and does not
renew an old upload.

Use `upload.session()` for protocol operations and `upload.check()` for its bound
check. Await that same check before every write and at commit entry, and pass it
to `session().commit(upload.check())` for the final check immediately before index
publication. Keep the `BlobPut` alive throughout the operation and serialize calls
on each session. Do not substitute a check from another upload. The protocol
requires caller-owned registered IO buffers.

A failed write requires aborting or discarding that session; never commit it.
If commit throws or is cancelled, discard the session **without aborting**: the
index may already have been published. Normal commit results perform their own
protocol cleanup. Handle `Published` and `Superseded` separately; `Superseded`
does not publish this session's UUID. There is no implicit destructor commit or
abort. Raw `BlobDirectory::beginPut()` remains a low-level protocol API whose
caller must supply the complete authorization and lifetime policy.

| Configuration | Default / maximum | Contract |
| --- | --- | --- |
| `blob_put_max_duration` | 3 hours | Positive upload lifetime, measured from `begin_blob_put` on `CLOCK_BOOTTIME`, including host suspension. It must expire before scrub can reclaim unindexed data. |
| `blob_dir_stat_max_age` | 1 minute | Positive maximum age of a successful directory stat, measured from request start on `CLOCK_BOOTTIME`. Meta's `blob_dir_gc_delay` must remain at least **5 times** this bound. |

`begin_blob_put` also requires the chunk size of the layout the upload writes
data with (the directory's current data layout)
to fit within storage's write `max_batch_bytes`. The upload deadline does not
replace the stat freshness bound: a delayed successful response can already
describe a reclaimed directory.

### Incremental scans

`scan_blobs(user, inode)` returns an independent, move-only `BlobScan` retaining
the runtime and original layout. Its public `create()` factory unwraps a Blob
backend to its raw CR index client and returns `kNotSupported` for other
backends; callers cannot directly construct a cursor with an incorrectly
selected index backend.

`create()` resolves the layout's physical chains once; later routing updates do
not change them. A valid layout pins an immutable chain table version (or names
chain IDs directly), and mgmtd only appends new table versions. Storage routes
every request to the chain's current targets, and the `scan_blobs()` check
rejects a changed directory layout before listing.

- `next(limit)` returns at most `min(limit, 1024)` entries; zero limit is invalid.
  The budget is shared across deduplicated physical chains. Memory is bounded by
  chain count and the batch size; small limits can require multiple serial rounds
  when many chains are empty.
- Enumeration is unordered and is not a concurrent snapshot. Stable entries are
  returned once. An empty batch marks EOF, which stays ended for that cursor.
- Cursors returned by `Client::scan_blobs()` recheck READ permission and directory
  liveness on each call, including at EOF. Direct `BlobScan::create()` callers
  provide their own check callback; it has no built-in Meta authorization.
- Errors and cancellation preserve all undelivered entries. Overlapping calls and
  calls on a moved-from cursor return `kInvalidArg`. Keep the cursor alive and do
  not move it until `next()` completes.
- Responses must contain strictly descending chunk IDs per chain. Invalid order,
  invalid range or corrupt indexes fail without advancing the cursor. Missing
  inline index data is `kDataCorruption` and must be repaired before progress.

`BlobDirectory::listBlobs()` materializes the whole directory instead. It logs
DFATAL for missing inline data and skips that record if execution continues
(debug builds can terminate); it uses the minimum returned ID as its cursor.
`BlobScan` deliberately fails on these malformed replies so incremental callers
cannot mistake a skipped entry for a complete enumeration.

Scan operation results use `blob_dir.op.*` with `instance=scan`. Successful scan
batch sizes, including zero at EOF, use the separate `blob_dir.scan.entries`
distribution; they do not mix with the complete-directory `blob_dir.list.entries`
metric.
