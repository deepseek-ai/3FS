# 3FS Grafana Dashboards

Pre-built Grafana dashboards for monitoring 3FS servers and clients via ClickHouse metrics collected by `monitor_collector_main`.

## Prerequisites

1. **Create the ClickHouse metric tables**. Run these commands from the repository root to initialize `counters` and `distributions` using [monitor_tables.sql](../sql/monitor_tables.sql).

   ```bash
   clickhouse-client --query "CREATE DATABASE IF NOT EXISTS hf3fs"
   clickhouse-client --database hf3fs --multiquery < deploy/sql/monitor_tables.sql
   ```

2. **Metric collector**. Copy [monitor_collector_main.toml](../../configs/monitor_collector_main.toml) outside the repository. In `[server.monitor_collector.reporter.clickhouse]`, set `db = 'hf3fs'`, `host`, the native port as a string (usually `port = '9000'`), `user` and `passwd`. Give this account write access to both metric tables. Keep credentials out of the source template, which is packaged in the collector image. Start the collector with `monitor_collector_main --cfg /path/to/monitor_collector_main.toml`.

3. **Grafana ClickHouse plugin**. Install [`grafana-clickhouse-datasource`](https://grafana.com/grafana/plugins/grafana-clickhouse-datasource/). Use a [dedicated read-only account](https://grafana.com/docs/plugins/grafana-clickhouse-datasource/latest/configure/#clickhouse-user-and-permissions) with access to the metrics tables, their entries in `system.tables` and permission to adjust `max_execution_time`.

On each dashboard, `DS_CH` selects a ClickHouse datasource. The `Deployment` dropdown lists the databases where the account can see both `counters` and `distributions`.

## Send server metrics to the collector

For example, edit the active storage server main configuration based on [storage_main.toml](../../configs/storage_main.toml). Under `[common.monitor]`, replace the `reporters = []` line with the following block. Keep the other monitor settings above it.

```toml
[[common.monitor.reporters]]
type = 'monitor_collector'

[common.monitor.reporters.monitor_collector]
remote_ip = '127.0.0.1:10000'
```

The collector listens on TCP port 10000 by default. Use its reachable IPv4 address when it runs on another host or in another container. Apply the main configuration through mgmtd or the local `--cfg` file, then restart the reporting service. Repeat for other servers and clients that should send metrics.

On a running storage server with a configured disk, check for recent samples in ClickHouse.

```sql
SELECT host, max(TIMESTAMP) AS last_sample
FROM hf3fs.counters
WHERE metricName = 'storage.disk_info.capacity'
  AND TIMESTAMP >= now() - INTERVAL 5 MINUTE
GROUP BY host;
```

The Net dashboard's NetClient panels require RPC metrics on the reporting client. For example, set `default_report_metrics = true` in `[server.client]` for the storage server's outbound RPCs. Sync, verify and EC panels can be empty when those jobs are idle.

## Usage

### Option 1: File provisioning

Copy the example datasource file. Set the ClickHouse host reachable from the Grafana container, port, database and read-only username in the copy. Export `CLICKHOUSE_GRAFANA_PASSWORD` in your shell so Grafana can read it at startup.

```bash
cp deploy/grafana/provisioning/datasources/clickhouse.yaml.example \
   deploy/grafana/provisioning/datasources/clickhouse.yaml
```

Mount the provisioning configs and dashboards into Grafana. This Docker example exposes Grafana on the local machine.

```bash
docker run -d --name grafana -p 127.0.0.1:3000:3000 \
  -e CLICKHOUSE_GRAFANA_PASSWORD \
  -e GF_PLUGINS_PREINSTALL_SYNC=grafana-clickhouse-datasource \
  -v "$PWD/deploy/grafana/provisioning/dashboards:/etc/grafana/provisioning/dashboards:ro" \
  -v "$PWD/deploy/grafana/provisioning/datasources/clickhouse.yaml:/etc/grafana/provisioning/datasources/clickhouse.yaml:ro" \
  -v "$PWD/deploy/grafana/dashboards:/var/lib/grafana/dashboards/3fs:ro" \
  grafana/grafana:latest
```

### Option 2: Manual UI import

In Grafana, navigate to **Dashboards → New → Import** and upload any JSON file under [dashboards/](dashboards/). Select your ClickHouse datasource (`DS_CH`) and ClickHouse database (`Deployment`) from the dropdowns at the top of the dashboard.

In **Storage Client Deepdive**, set **Slow threshold (GiB/s)** to suit your workload. The default is 1 GiB/s. The table lists clients whose peak bandwidth fell below that threshold in at least one reporting interval.

## Included dashboards

| Dashboard | File | Scope |
| --- | --- | --- |
| 3FS Storage Overview | [3fs-storage-overview.json](dashboards/3fs-storage-overview.json) | Cluster-wide storage throughput, operations, write path, disk headroom, chunk engine, cache, RocksDB, and RPC |
| 3FS Storage Server | [3fs-storage-server.json](dashboards/3fs-storage-server.json) | Per-node storage server read/write/sync/AIO/lock/disk deep dive |
| 3FS Storage Sync & Verify | [3fs-storage-sync-verify.json](dashboards/3fs-storage-sync-verify.json) | Resync and verification progress, chain comparisons, failures, and operation latency |
| 3FS Storage Client Overview | [3fs-storage-client-overview.json](dashboards/3fs-storage-client-overview.json) | Aggregate storage client throughput, IO patterns, and latency |
| 3FS Storage Client Deepdive | [3fs-storage-client-deepdive.json](dashboards/3fs-storage-client-deepdive.json) | Per-client/pod IO patterns, waiting-time breakdown, retries, slow clients, and memory registration |
| 3FS Meta Server | [3fs-meta-server.json](dashboards/3fs-meta-server.json) | Metadata service ops, latency, FoundationDB transactions, path resolution, atime, FUSE sync, and GC |
| 3FS Meta Client | [3fs-meta-client.json](dashboards/3fs-meta-client.json) | Metadata client request rates, latencies, server selection, and truncate ops |
| 3FS Mgmtd | [3fs-mgmtd.json](dashboards/3fs-mgmtd.json) | Cluster node/client status, chains and targets, RPC metrics, and background tasks |
| 3FS Mgmtd Status Details | [3fs-mgmtd-status-details.json](dashboards/3fs-mgmtd-status-details.json) | Server status timelines and replica states for abnormal chains |
| 3FS Mgmtd Client | [3fs-mgmtd-client.json](dashboards/3fs-mgmtd-client.json) | Client-side mgmtd RPC latency, heartbeat, and session health |
| 3FS FUSE | [3fs-fuse.json](dashboards/3fs-fuse.json) | FUSE storage client types, shared-memory IOV, operations, IoRing, and submit breakdown |
| 3FS Blob Client | [3fs-blob-client.json](dashboards/3fs-blob-client.json) | Blob client read/write/encode/reconstruct/GC/remove/list, CR/EC paths, and DMA pool allocator |
| 3FS KVCache Client Aggregated | [3fs-kvcache-client-aggregated.json](dashboards/3fs-kvcache-client-aggregated.json) | KVCache client cluster-level throughput comparison, API overview, transactions, read/write/remove/migration |
| 3FS KVCache Client Deepdive | [3fs-kvcache-client-deepdive.json](dashboards/3fs-kvcache-client-deepdive.json) | Per-host/pod KVCache client latency and chunk IO breakdown |
| 3FS GC Worker | [3fs-gc-worker.json](dashboards/3fs-gc-worker.json) | GC worker capacity usage, blob scan/delete rates, operations, and eviction age |
| 3FS EC Resync | [3fs-ec-resync.json](dashboards/3fs-ec-resync.json) | Erasure-coding resync offline time, encode/resync/validate progress, and per-chain ETA |
| 3FS Net | [3fs-net.json](dashboards/3fs-net.json) | RDMA connections, IB throughput/latency stats, and NetClient RPC transport |
