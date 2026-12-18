# Running 3FS with systemd

## Stage the runtime

Start with a [completed build](../../README.md#build-3fs). If you used a CMake preset, set `build_dir` to its directory (for example, `build/release` or `build/dev`) instead of `build`. Install the binaries in `/opt/hf3fs/bin`, shared libraries in `/opt/hf3fs/lib` and default templates in `/opt/hf3fs/configs`. Keep host edits in `/opt/hf3fs/etc`. The copy below preserves existing files.

```bash
build_dir=build  # or build/release, build/dev when using a preset
sudo cmake --install "$build_dir" --prefix /opt/hf3fs
sudo install -d /opt/hf3fs/etc
sudo cp -n /opt/hf3fs/configs/*.toml /opt/hf3fs/etc/
```

For units marked Yes in the FoundationDB column, replace the source path with the cluster connection file and set the relevant `clusterFile` fields to `/opt/hf3fs/etc/fdb.cluster`.

```bash
sudo install -m 0600 /path/to/fdb.cluster /opt/hf3fs/etc/fdb.cluster
```

Set the cluster ID, management addresses and host-specific paths before starting services. Use absolute paths. Assign each server a distinct `node_id` in its `<component>_app.toml`. Configure storage targets on local `O_DIRECT` storage. The default `mgmtd_main.toml`, `meta_main.toml`, and `storage_main.toml` templates all use ports `8000` (RDMA) and `9000` (Core), so assign distinct ports when co-locating multiple roles on one host.

Before starting services on a new cluster, bootstrap the root administrator and cluster state directly in FoundationDB:

1. Create the root admin (`admin_cli --cfg /opt/hf3fs/etc/admin_cli.toml -- user-add --root --admin 0 root`) and copy the returned token into `[user_info]` (`uid = 0`, `gid = 0`, `token = "..."`) in `/opt/hf3fs/etc/admin_cli.toml`.
2. Initialize the cluster with its three required positional arguments (`<chaintableid> <chunksize> <stripesize>`), for example `admin_cli --cfg /opt/hf3fs/etc/admin_cli.toml -- init-cluster 1 1048576 4` (optionally passing `--mgmtd /opt/hf3fs/etc/mgmtd_main.toml`, `--meta`, `--storage`, etc. to seed initial configs directly into FoundationDB).

Register dependent server nodes with `admin_cli --cfg /opt/hf3fs/etc/admin_cli.toml -- register-node <node_id> <MGMTD|META|STORAGE|...>` **after** `mgmtd_main.service` starts and reports `PRIMARY_MGMTD` (`register-node` sends an RPC to mgmtd and returns `6004 RoutingInfoNotReady` before mgmtd becomes primary, while `mgmtd_main.toml` defaults to `allow_heartbeat_from_unregistered = false`).

## Choose units

| Unit | FoundationDB | Purpose |
| --- | --- | --- |
| `mgmtd_main.service` | Yes | Cluster management |
| `meta_main.service` | Yes | Filesystem metadata |
| `storage_main.service` | No | Storage server |
| `storage_main@.service` | No | Storage per NUMA node |
| `gc_worker_main.service` | No | Garbage collection |
| `ec_worker_main.service` | Yes | Erasure coding |
| `ec_worker_main@.service` | Yes | Erasure coding per NUMA node |
| `meta_cache_directory_main.service` | Yes | Metadata cache directory |
| `monitor_collector_main.service` | No | TCP metrics collector. For ClickHouse, create the [monitoring tables](../sql/monitor_tables.sql). |
| `fuse_main.service` | No | FUSE client |
| `webui.service` | No | HTTP management UI; see [WebUI guide](../../src/client/hf3fs-webui/README.md). |
| `trash_cleaner.service` | No | Periodic 3FS trash cleanup |

Choose either a single service or NUMA instances for each role. The templates need the `numactl` package. For instance `storage_main@0.service` binds CPUs and memory to NUMA node 0. Copy each app file to `/opt/hf3fs/etc/numa<N>/<component>_app.toml` and assign distinct node IDs. Instances share the launcher. Keep listener ports and storage targets separate.

## Install and configure

```bash
sudo cp deploy/systemd/*.service /etc/systemd/system/
sudo systemctl daemon-reload
```

Two-phase units omit `--cfg` so mgmtd can push runtime configuration published with `admin_cli set-config`. Server units with `--cfg_persist_prefix` save timestamped snapshots in `/var/log/hf3fs`. The TCP collector reads its local `monitor_collector_main.toml` directly.

To bootstrap mgmtd before its config is stored in FoundationDB, or to use a local main config, reset `ExecStart` in a drop-in and repeat the complete command with `--cfg /opt/hf3fs/etc/<component>.toml`. **Supplying `--cfg` disables remote config pushes.**

```bash
sudo systemctl edit mgmtd_main.service
```

For mgmtd, enter the following drop-in.

```ini
[Service]
ExecStart=
ExecStart=/opt/hf3fs/bin/mgmtd_main --launcher_cfg /opt/hf3fs/etc/mgmtd_main_launcher.toml --app_cfg /opt/hf3fs/etc/mgmtd_main_app.toml --cfg_persist_prefix /var/log/hf3fs/mgmtd_main.toml --cfg /opt/hf3fs/etc/mgmtd_main.toml
```

After publishing the remote config, remove the override with `systemctl edit` and restart the service to resume remote updates.

## Start and inspect

Enable only the roles configured for this host. Start `mgmtd_main.service` first, wait until `admin_cli --cfg /opt/hf3fs/etc/admin_cli.toml -- list-nodes` reports `PRIMARY_MGMTD`, run `register-node` for each dependent node (`META`, `STORAGE`, etc.), and then start the remaining services. By default, the generated `FILE` log writers place `<Server>.log` and trace files under `/var/log/hf3fs/` alongside the journal output.

```bash
sudo systemctl enable --now mgmtd_main.service
sudo journalctl -u mgmtd_main.service -n 50
```

For FUSE, set `mountpoint` and `token_file` in `hf3fs_fuse_main_launcher.toml` and ensure `/dev/fuse` is accessible. The unit prefers the system `/usr/bin/fusermount3` from `fuse3` over the bundled helper. The client resets `SIGTERM` for libfuse and passes `auto_unmount`. For read-only mounts, use the same drop-in pattern, replacing the executable with `/opt/hf3fs/bin/hf3fs_fuse_ro_main` and keeping the launcher argument.

```bash
sudo systemctl enable --now fuse_main.service
sudo journalctl -u fuse_main.service -f
```

### webui.service

The service listens on `127.0.0.1:8080` and stores its configuration and history in `/var/lib/hf3fs-webui` (mode `0700`). To pre-register clusters, copy and edit the [example configuration](../../src/client/hf3fs-webui/config.toml.example) before the first start.

```bash
sudo install -d -m 0700 /var/lib/hf3fs-webui
sudo install -m 0600 /opt/hf3fs/configs/hf3fs-webui.toml.example /var/lib/hf3fs-webui/config.toml
sudoedit /var/lib/hf3fs-webui/config.toml
```

Set `HF3FS_WEBUI_LISTEN`, `HF3FS_WEBUI_SSO_CLIENT_SECRET` and `HF3FS_WEBUI_API_TOKENS` as needed in `/opt/hf3fs/etc/hf3fs-webui.env` (root-owned, mode `0600`). Protect the UI with SSO or an authenticated proxy before exposing it beyond loopback. For a URL prefix, run `sudo systemctl edit webui.service`, reset `ExecStart` as above and append `--base-path <prefix>` to the original command.

### trash_cleaner.service

The cleaner runs as root so it can switch to each user's effective UID and GID with `seteuid` and `setegid`. Verify the 3FS FUSE mount is ready before starting the cleaner. Each path must contain `trash` and reside on a mounted 3FS FUSE filesystem.

Override the defaults in `/opt/hf3fs/etc/trash_cleaner.env`. Set `TRASH_PATHS` to a space-separated list of paths (default `/mnt/3fs/trash`) and `TRASH_SCAN_INTERVAL` to the seconds between scans (default `600`). Keep `$TRASH_PATHS` unbraced in `ExecStart` so systemd passes each path as a separate argument.

Daily logs go to `/var/log/hf3fs/trash_cleaner/{log,event}`. To schedule scans with a systemd `.timer`, use a `Type=oneshot` drop-in and replace `ExecStart` with the same command using `--interval 0` so each invocation exits after one scan.
