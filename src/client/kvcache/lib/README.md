# kvcache-lib

C++ synchronous wrapper around `KvCacheClient`, designed for Rust FFI consumption.

Internally manages the full lifecycle of IB, net::Client, MgmtdClient, and KvCacheClient. Config comes from a local
launcher file plus a config published in mgmtd (`createFromMgmtd`), or, for debugging only, from one local TOML file
(`create`, deprecated), see [Configuration](#configuration).

## Architecture

```
KvCacheLibClient (abstract, public API)       KvCacheLibTable (abstract, public API: IO, from open_table())
  ├── KvCacheLibImplClient        (real impl in KvCacheLib.cc; its tables hold a shared_ptr to it + the name)
  │     Holds: IBManager, net::Client, MgmtdClient, KvCacheClient, BackgroundRunner
  │     Async→Sync: scheduleOn(executor).start().get()
  │     Config updates: mgmtd session renewals (createFromMgmtd) or local file polling (create)
  └── KvCacheLibInMemoryClient    (test impl in KvCacheLibInMemory.cc)
        Holds: one folly::ConcurrentHashMap per table, folly::CPUThreadPoolExecutor (parallel memcpy)
```

## File Structure

```
src/client/kvcache/lib/
├── KvCacheLib.h              # Public header: BlobKey, ReadRequest, WriteRequest, KvCacheLibClient
├── KvCacheLib.cc             # Real implementation (IB/net/mgmtd/kvcache)
├── KvCacheLibConfig.h/.cc    # Config types: KvCacheLibConfig, KvCacheLauncherConfig, KvCacheRuntimeConfig
├── KvCacheLibInMemory.h      # In-memory client for testing
├── KvCacheLibInMemory.cc
├── SmallBytesKey.h/.cc       # Byte key with inline storage for up to 16 bytes
├── IoBufHandle.h             # IoBufHandle (wraps RDMABuf), registerIoBuf(), sliceIoBuf()
├── KvCacheExport.h           # HF3FS_KVCACHE_API: marks the exported API of libhf3fs_kvcache.so
├── Conv.h                    # Type conversion: lib types <-> internal KvBlobKey/KvBlobUpdate types
├── hf3fs_kvcache.map         # Linker version script for libhf3fs_kvcache.so
└── CMakeLists.txt
```

## Usage

The release (`libhf3fs_kvcache.so`) ships `KvCacheLib.h`, `SmallBytesKey.h` and
`KvCacheExport.h` (`HF3FS_KVCACHE_API`, which marks the exported API) in a flat `include/`
directory. `IoBufHandle` is opaque there: obtain it from `register_io_buf()` /
`sub_slice()` and pass the `shared_ptr` back. `IoBufHandle.h` and its helpers are in-tree only
(they need internal headers and hidden symbols).

```cpp
#include "KvCacheLib.h"  // in-tree: "client/kvcache/lib/KvCacheLib.h"

using namespace hf3fs::kvcache::lib;

// Init (once per process)
init();

// Create client from a local launcher file plus the KVCACHE config published in mgmtd.
auto result = KvCacheLibClient::createFromMgmtd("/path/to/launcher.toml",
                                                RuntimeConfigType::KVCACHE,
                                                /*numaConfig=*/std::nullopt);
auto client = std::move(*result);

// Application config: the [app] table of the runtime config, poll it for updates.
auto appToml = client->app_config();

// Open a table (any number of them); IO goes through the table.
auto table = std::move(*client->open_table("my_table"));

// Register RDMA buffer (once at startup)
auto buf = client->register_io_buf(rawPtr, size, /*numa_node=*/-1);

// Slice sub-regions for IO (zero-cost)
auto slice = client->sub_slice(*buf, offset, length);

// Write with 5-second timeout.
// key and root are variable-length byte strings.
const uint8_t rawKey[] = {0x01, 0x02, 0x03};
BlobKey key{
    .key = SmallBytesKey(rawKey, sizeof(rawKey)),
    .root = SmallBytesKey(rawKey, sizeof(rawKey)),
    .depth = 0,
};
WriteRequest wreq{.key = key, .buf = slice, .dataLength = 1024};
auto writeResults = table->write(std::span(&wreq, 1), /*timeout_us=*/5000000);

// Read (no timeout, normal touch behavior)
ReadRequest rreq{.key = key, .buf = slice, .dataLength = 1024};
auto readResults = table->read(std::span(&rreq, 1), ReadOptions::withTimeout(0));
// Read without updating access timestamp / count (e.g. offline data generation)
auto untouchResults = table->read(std::span(&rreq, 1), ReadOptions::withoutTouch(0));

// Check (metadata only)
auto checkResults = table->check(std::span(&key, 1), /*timeout_us=*/0);

// Remove
auto removeResults = table->remove(std::span(&key, 1), /*timeout_us=*/0);

// Shutdown (also called by destructor)
client->shutdown();
```

### In-Memory (for testing)

```cpp
auto client = KvCacheLibClient::createInMemory(/*numaNodeCount=*/1);
auto table = std::move(*client->open_table("test_table"));  // any name; same name shares data
// Same API, data stored in memory. No IB/net/mgmtd needed.
// Thread-safe via folly::ConcurrentHashMap; reads use parallel memcpy.
```

## Configuration

| Factory | Config | Updates | Session |
|---|---|---|---|
| `createFromMgmtd(launcherPath, configType, numaConfig)` | `KvCacheLauncherConfig` (local) + `KvCacheRuntimeConfig` (mgmtd) | session renewals | `configType`: `KVCACHE` or `VECACHE` |
| `create(configPath, numaConfig)` (deprecated, debugging only) | `KvCacheLibConfig`: one local file | polls the file | `CLIENT` |

Configs are jinja2 templates; see `RenderConfig.cc` for the variables (`app.hostname`, `app.clusterId`, `app.tags`
with `hasTag`, `env`, ...).

### Local file (`create`, deprecated)

```toml
cluster_id = "my_cluster"
check_config_interval = "60s"  # hot-reload interval, "0s" to disable

[ib_devices]
default_traffic_class = 96
[[ib_devices.subnets]]
subnet = "192.0.2.0/24"
network_zones = ["RoCE"]

[client.thread_pool]
num_io_threads = 16
num_proc_threads = 64
num_bg_threads = 2

[mgmtd]
mgmtd_server_addresses = ["RDMA://192.0.2.1:9520"]

[[kvcache.table_configs]]
name = "my_table"
chains_per_tree = 4
cr_chain_table_id = 1
cr_chain_table_version = 1

[storage]
# StorageClient config

[log]
# Logging config
```

The file is re-read every `check_config_interval` and applied as a hot update; a changed cold
field rejects the whole update. Configs that mgmtd returns to the `CLIENT` session are ignored
(MgmtdClient still acknowledges them, so `list-clients` does not reflect this instance's config).

### Config from mgmtd (`createFromMgmtd`)

| Config | Source | Sections | Applied |
|---|---|---|---|
| `KvCacheLauncherConfig` | local file | `cluster_id`, `ib_devices`, `client`, `mgmtd`, `log`, `monitor` | once at startup |
| `KvCacheRuntimeConfig` | mgmtd `KVCACHE`/`VECACHE` config | `client`, `mgmtd`, `kvcache`, `storage`, `numa_executor`, `bind_cpu_cores` | cold at startup, then hot |
| application config | top-level `[app]` of the same config | anything | by the application, see below |

Each application has its own `RuntimeConfigType` (`KVCACHE`, `VECACHE`), so configs,
versions and sessions are separate. Table layouts are defined in `kvcache.table_configs`; which tables to open is
the application's choice, e.g. a `table` in its `[app]`.

Like FUSE's launcher, the local file holds only what is needed to reach mgmtd. Startup has two phases: bootstrap
net::Client and MgmtdClient built from the launcher's `client`/`mgmtd` fetch the universal tags and the latest
runtime config (no session, no routing info), and are stopped; then the long-lived net::Client and MgmtdClient,
KvCacheClient, StorageClient and NUMA executors are created from the runtime config. So everything except
`cluster_id`, `ib_devices`, `log` and `monitor` follows mgmtd.

Compared with the single file of `create()` (`KvCacheLibConfig`), the runtime config lacks `cluster_id`,
`ib_devices`, `log` and `monitor` (launcher only, never re-read, change on restart) and `check_config_interval`.
The top-level `client` serves only mgmtd RPCs; data-path network settings belong in `storage.net_client`.

**The launcher's `[client]` and `[mgmtd]` are bootstrap and initial values only.** They build the bootstrap clients
and are copied into the runtime config at startup, under the published config, so a published config sets only what
differs (it should not set `mgmtd.mgmtd_server_addresses`). The launcher is never re-read: to change a value of a
running client, publish it in the runtime config. A key the published config sets always wins over the launcher;
one it no longer sets keeps its last value until restart, then takes the launcher's. Hot fields (timeouts, routing
refresh interval, ...) follow later versions; cold ones (thread pools,
`work_queue_size`, ...) take the published value at startup. One exception: `mgmtd.enable_auto_refresh` is hot, but
the periodic routing refresh is only started when it is `true` at startup; disabled at startup, enabling it later
takes a restart (disabling it later works).

**From a `create()` file.** Each type rejects the other's keys (`Invalid key`), so a single file splits in two: the
launcher keeps `cluster_id`, `[ib_devices]`, `[client]`, `[mgmtd]`, `[log]` and `[monitor]`; `[kvcache]`, `[storage]`,
`[numa_executor]` and `bind_cpu_cores` move to the published config, and `check_config_interval` is dropped.
`bind_cpu_cores` (default `false`, cold) pins `KvNuma` executor threads to `NumaConfig::numa_cpu_cores`: when `true`
and at least one node lists explicit CPU cores, empty `numa_cpu_cores[i]` slots are inactive placeholders (no threads
spawned, skipped by round-robin ops, rejected if targeted by a buffered request) to preserve physical NUMA node
indexing (e.g. `[node0_cores, {}, node2_cores, {}]`); when `false` or all entries are empty, all nodes fall back to
`numa_run_on_node(i)`.

```toml
# launcher.toml
cluster_id = "my_cluster"
[ib_devices]
default_traffic_class = 96
[[ib_devices.subnets]]
subnet = "192.0.2.0/24"
network_zones = ["RoCE"]
[mgmtd]
mgmtd_server_addresses = ["RDMA://192.0.2.1:9520"]
```

```toml
# runtime config published in mgmtd
[mgmtd]
auto_refresh_interval = "5s"
[[kvcache.table_configs]]
name = "my_table"
chains_per_tree = 4
cr_chain_table_id = 1
cr_chain_table_version = 1
[storage]
warmup_connections_on_startup = true
[storage.traffic_control.read]
max_concurrent_requests = 32
[app]                # passed through to the application
table = "my_table"
[app.engine.store]
get_timeout_ms = 1000
```

**Application config (`[app]`).** KvCacheLib renders the top-level `[app]` with the rest of the template, removes it
before applying the runtime config and keeps it, with any structure, for `app_config()` (`[app.engine.store]`
becomes `[engine.store]`). A published version is one atomic unit: `[app]` is replaced only together with a
successful update of the runtime part and has no separate update; a version without `[app]` clears it. Since `[app]`
may be spread over the document, it is re-serialized rather than sliced, so it carries no formatting or comments.
The application polls and parses it, detects changes by comparing parsed values (not text), validates it and
decides which fields are hot. KvCacheLib cannot validate it, so a version is acknowledged once its runtime part
applies. A version whose content equals the applied one is acknowledged without being applied again.
`[app]` is only guaranteed to be valid TOML accepted together with the runtime part by the config types: when
KvCacheClient then fails to rebuild its table snapshot (e.g. an EC spread chain table not in routing yet), it keeps
the previous snapshot and only logs, while the version is acknowledged and `[app]` has moved on. So treat what
`[app]` names as possibly unusable: if `open_table` fails, keep the previous table and retry on a later poll.

**Deployment.** Upgrade **all potential mgmtd primaries and admin tools** to support `KVCACHE`/`VECACHE`
first (old mgmtd cannot read its persisted configs), then publish with `admin_cli`:

```text
set-config -t KVCACHE -f kvcache-runtime.toml --desc "..."
get-config -t KVCACHE -o kvcache-current.toml
list-clients
```

**Updates.** Startup fetches the latest config with a `GetConfig` RPC; later versions ride on `KVCACHE`/`VECACHE`
session renewals (default every 10s) with no extra RPC.
Like FUSE, templates see this host's universal tags (`set-universal-tags <hostname> ...`), fetched
once at startup, so a fleet-wide template can branch with `hasTag`; tag changes apply on restart.
The config fetched at startup, before the long-lived clients are created, is applied cold;
`createFromMgmtd` fails if it is missing or invalid, and `open_table` if it does not define the table. The first
renewal acknowledges it without applying it again (or applies a newer version hot). Later versions are
hot updates: changing a cold field fails until restart. This includes a version published between the startup fetch
and the first renewal: if it changes a cold field, a client starting right then keeps the fetched version until
restart. An invalid version
keeps the old config and is not
acknowledged, so, as with FUSE, `list-clients` shows the session's version lagging behind the latest one. Like the
file reload of `create()`, it is logged as one warning (reason and version); renewals bringing the same content again
are rejected silently, and a version with new content is tried again.
During mgmtd outages the last config stays in effect; startup has no offline fallback. Both the
launcher and every runtime version must keep session renewal enabled and server heartbeats disabled, so a
version cannot cut clients off from later ones.

**Publishing.**

- Publish the complete set of managed values each time; omitted fields keep their previous values.
  Roll back by publishing old values as a new version.
- Updates are validated by the config types only, as with the local file of `create()`. `table_configs`
  is replaced as a whole and is hot-updatable, so nothing stops a version from removing a table in use or
  changing an existing table's placement (`chains_per_tree`, `chain_mapper`, `cr_chain_table_*`), which
  remaps its keys. Never publish such changes; add a new table instead.
- For tables with EC spread (`ec_spread_factor > 1`), create the chain tables and CR/EC mapping first and
  wait a routing refresh before publishing: clients that cannot see them yet keep their old tables, and do
  not retry until the next published version.
- Like FUSE, the clients check each version themselves (see **Updates**); `verify-config` does not support
  KVCACHE/VECACHE, since these clients have no RPC service to test a config on. An invalid version blocks new
  clients from starting, so publish it while watching `list-clients` (lagging versions) and metrics, and roll back
  if needed.

## Init / Shutdown Sequence

**Process init** (`init`, once): `folly::init` without fatal signal handlers. Signals belong to the
host process; the SDK does not install crash handlers.

**Init** (`create`): load config -> logging -> IBManager -> Monitor -> net::Client -> MgmtdClient (start with background tasks + routing + `CLIENT` session) -> KvCacheClient -> BackgroundRunner (file reload)

**Init** (`createFromMgmtd`): load launcher config -> logging -> IBManager -> Monitor -> bootstrap net::Client + MgmtdClient from the launcher (universal tags + `GetConfig`, runtime config applied cold; then stopped) -> net::Client + MgmtdClient from the runtime config (start + routing + `KVCACHE`/`VECACHE` session) -> KvCacheClient -> MgmtdClient background tasks -> NUMA executors

**Shutdown** (`shutdown()`, or destruction once the caller and all tables dropped the client; must not race with table IO, later table IO fails with `kNotInitialized`): BackgroundRunner -> NUMA executors -> stop MgmtdClient (drains in-flight config and routing callbacks) -> KvCacheClient -> destroy MgmtdClient -> net::Client -> IBManager -> Monitor

## Design Decisions

- **Timeout & ReadOptions**: `uint64_t timeout_us` in microseconds on all IO methods (`0` means use internal default). `read` accepts `ReadOptions{timeout_us, mode}` where `ReadMode::WITHOUT_TOUCH` skips updating blob access timestamps and access counts on storage (while `ReadMode::NORMAL` updates them as usual).
- **Table**: `open_table(name)` returns a lightweight `KvCacheLibTable` (the client + the name), so a client serves any number of tables. Opening fails fast if the table is not in the current table configs; each IO call still resolves the table, so handles follow hot updates.
- **UserInfo**: uses default `flat::UserInfo{}` at construction time; not exposed in public API.
- **IoBufHandle**: forward-declared (opaque) in `KvCacheLib.h`, defined in the in-tree `IoBufHandle.h` (wraps `net::RDMABuf`). Register large buffers at startup with `register_io_buf()`, slice zero-cost sub-regions for IO with `sub_slice()`.
- **EC buffer sizing**: `dataLength` is actual data size; `buf.size()` must be >= `dataLength * (k+m) / k` to hold parity.
- **Zero-length blobs**: `dataLength = 0` writes a metadata-only blob (MetaChunk only, no data chunk).
  `WriteRequest.buf` / `ReadRequest.buf` may be `nullptr`; a read returns `ReadResponse.dataLength == 0`.
  Note `ReadRequest.dataLength` is ignored by the RDMA implementation (the length comes from the
  blob's metadata) and is only used as a copy bound by the in-memory implementation.
  In NUMA mode, a request without a buffer carries no NUMA affinity: it is exempt from the batch
  NUMA validation, and a batch made up entirely of such requests runs on a round-robin NUMA
  executor. A request **with** a buffer must still carry a valid `numa_node` (`-1` is rejected as
  before).
- **ABI stability**: virtual methods use `(T *ptr, size_t count)` instead of `std::span` across the shared-library boundary; convenience `std::span` overloads are non-virtual inline wrappers.
- **Error codes**: internal `StatusCode` / `StorageClientCode` int32 values pass through to `Status.code_`. Use `describeErrorCode()` for human-readable text.
- **InMemory thread safety**: uses `folly::ConcurrentHashMap` for lock-free concurrent access; reads dispatch parallel `memcpy` via `folly::CPUThreadPoolExecutor`.
- **userAttrs (tags)**: `WriteRequest.userAttrs` / `BlobMeta.userAttrs` are flat
  `std::vector<std::pair<std::string, std::string>>` with **unique keys guaranteed by the caller** —
  kvcache never validates or deduplicates them (TagsMap `emplace`/`insert` do dedup; the flat
  construction used on the write path does not). `write()` only **copies** the tags into the internal
  request and does not consume/move them, so the same `WriteRequest` can be reused or retried after a
  failed write without losing its attributes. Reads return the tags as-is.

## Build Targets

- `kvcache-lib` — full library (includes in-memory client, depends on kvcache-client, mgmtd-client, storage-client, etc.)
- `hf3fs_kvcache_shared` — C++ SDK (`libhf3fs_kvcache.so`), requires `HF3FS_ALLOCATOR_MODE=DEFAULT`.
  Run `tools/collect-kvcache-libs.sh <build-dir>` to package and verify the SDK.

### Experimental colocated shared buffer (Linux, RFC 498)

Use only in a dedicated, isolated single-host cluster with **one trusted client**,
one IB device and a single effective UID. All peers must be trusted. An address
and rkey are range selectors, not authentication. There is no session nonce on
the wire. Never use this mode on shared or remotely accessible clusters.

Build both `storage_main` and `hf3fs_kvcache_shared`. Keep IB and memlock
configured. Before starting storage and the client, give both processes the
same fresh path on a private tmpfs mount, with space for the buffer plus 64 KiB:

```sh
umask 077
export HF3FS_LOCAL_SHM_FILE="$(mktemp -d /dev/shm/hf3fs.XXXXXXXX)/buffer"
```

Use one allocation for the largest outstanding wave (up to 1 GiB):

```cpp
uint8_t *data = nullptr;
auto region = hf3fs::kvcache::lib::allocateLocal(client, capacity, &data);
if (!region) throw std::runtime_error("shared registration failed");
auto slice = client.sub_slice(*region, offset, length);
```

The SDK publishes the registered mapping with a hard link. Keep the handle
alive until all operations finish. Slices retain the mapping. Do not truncate,
replace or resize it. On normal teardown the final handle unlinks the file and
reports LOCAL_SHM GET and PUT byte counts to stderr. After a crash or timeout,
stop both processes and use a new directory before restarting.

Storage copies matching legacy push reads into the mapping and copies writes
out of it before processing them. Misses keep the normal RDMA path. Inline
and pull reads retain their existing paths. For a control run use ordinary
`register_io_buf` with the variable unset. Verify payloads in both directions,
check nonzero local counters for the experimental run and repeat with a
standard client. Successful IO alone does not prove local transfer.
