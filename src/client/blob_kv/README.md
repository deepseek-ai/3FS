# BlobKV Client

`src/client/blob_kv` implements a distributed key-value client on 3FS that packs values into large chunks on chunk chains (for example, HDD chains) while storing per-key metadata indexes on key chains (for example, SSD chains). The key store and chunk store can live on the same 3FS cluster or on separate clusters with independent `mgmtd` services.

- **Writes**: `batchPut` packs values into self-describing chunks with CRC32C checksums and publishes per-key `KeyRecord` entries using timestamp last-write-wins (LWW). Empty values write metadata only, and values larger than a single chunk span multiple chunks published atomically by one `KeyRecord`.
- **Deletes**: `batchDelete` writes a tombstone to prevent older writes from resurrecting a deleted key; physical chunk reclamation happens asynchronously in the background maintenance service.
- **Maintenance**: Background workers process pending chunk hints, check live key references, compact low-utilization chunks, and reclaim unreferenced chunks after a reader grace period.

## Components

| Path | Target / Artifact | Role |
| --- | --- | --- |
| `src/client/blob_kv/` | `blob-kv-client` | Core C++20 async client (`BlobKVClient.h`), packer, planner, and table catalog |
| `lib/` | `hf3fs_blob_kv_shared` | Synchronous C++ facade (`BlobKvLib.h`) shared library |
| `maintenance/` | `blob_kv_maintenance_service`, `blob_kv_maintenance` | Background reclamation/compaction daemon and table maintenance CLI |
| `tool/` | `blob_kv_tool` | Read-only inspection CLI (`list-tables`, `describe-table`, `dump-keys`, `list-events`) |

## Configuration

BlobKV separates deployment routing from per-process runtime limits:

- **Cluster config** ([`lib/cluster.toml.example`](lib/cluster.toml.example)): defines `key_cluster_id` / `chunk_cluster_id`, `mgmtd_server_addresses`, chain table IDs/versions, `chunk_size`, and default table limits (`footer_reserved`, `max_value_size`).
- **Service config**:
  - Client SDK example: [`lib/service.toml.example`](lib/service.toml.example)
  - Maintenance service example: [`maintenance/service.toml.example`](maintenance/service.toml.example)

Place `cluster.toml` alongside your service TOML (or point `cluster_config` to its path).

## Quick start

### C++ (`BlobKvLibClient`)

```cpp
#include "client/blob_kv/lib/BlobKvLib.h"

using hf3fs::blob_kv::lib::BlobKvLibClient;
using hf3fs::blob_kv::lib::GetRequest;
using hf3fs::blob_kv::lib::PutRequest;

BlobKvLibClient client("service.toml");
auto opened = client.openTable("demo", /*timeoutUs=*/std::nullopt);
if (!opened.status.ok()) {
  return;
}

const std::string payload = "hello";
PutRequest put{
    .key = "k1",
    .data = reinterpret_cast<const uint8_t *>(payload.data()),
    .size = payload.size(),
};
auto putResults = opened.table->batchPut(&put, 1, /*overwrite=*/true, std::nullopt);

GetRequest get{.key = "k1"};
auto getResults = opened.table->batchGet(&get, 1, /*metaOnly=*/false, std::nullopt);

client.close();
```

## Building

From the repository root, using a configured CMake build directory (`build/`):

```bash
cmake --build build --target hf3fs_blob_kv_shared blob_kv_maintenance_service blob_kv_maintenance blob_kv_tool
```
