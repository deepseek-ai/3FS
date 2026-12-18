# Running 3FS containers

See [Build component runtime images](../README.md#build-component-runtime-images) for [build-components.sh](./build-components.sh) usage. Run the examples in Bash from the repository root.

## Image layout and runtime requirements

Paths are relative to `/opt/hf3fs`. Each image starts the executable shown under `bin/`. C++ images set `LD_LIBRARY_PATH=/opt/hf3fs/lib` and ship generated templates under `configs/`. For each `*_main` entrypoint except the collector, the templates are `<entrypoint>.toml`, `<entrypoint>_app.toml` and `<entrypoint>_launcher.toml`. The collector and admin CLI each ship only `<entrypoint>.toml`. The three Rust images contain binaries only.

For RDMA rows, use the flags below. The RDMA listener matches `en*` and `eth*` interfaces by default. For FDB rows, mount `fdb.cluster` at the configured path. Mount your edited configs separately.

| Image | Entrypoint | Network | FDB | Files and devices |
| --- | --- | --- | --- | --- |
| `3fs-admin-cli` | `bin/admin_cli` | RDMA | yes | `admin_cli.toml` and command inputs |
| `3fs-ec-worker` | `bin/ec_worker_main` | RDMA | yes | Worker configs |
| `3fs-fuse` | `bin/hf3fs_fuse_main` | RDMA | no | Token, `/dev/fuse` and shared mountpoint |
| `3fs-gc-worker` | `bin/gc_worker_main` | RDMA | no | Worker configs |
| `3fs-meta` | `bin/meta_main` | RDMA | yes | Metadata configs |
| `3fs-meta-cache-directory` | `bin/meta_cache_directory_main` | RDMA | yes | Directory service configs |
| `3fs-mgmtd` | `bin/mgmtd_main` | RDMA | yes | Management configs |
| `3fs-monitor-collector` | `bin/monitor_collector_main` | TCP | no | `monitor_collector_main.toml` |
| `3fs-storage` | `bin/storage_main` | RDMA | no | Bind local `O_DIRECT` target storage. Avoid `overlayfs` and `tmpfs`. Requires `io_uring` (`sysctl kernel.io_uring_disabled=0` and a seccomp policy on `storage` allowing `io_uring_setup`, `io_uring_enter`, and `io_uring_register`). |
| `3fs-trash-cleaner` | `bin/trash_cleaner` | none | no | Bind the mounted 3FS FUSE path |
| `3fs-trash-cli` | `bin/trash_cli` | none | no | Bind the mounted 3FS FUSE path |
| `3fs-webui` | `bin/hf3fs-webui` | HTTP | no | Writable data directory |

## Docker run examples

Use these independently of Compose. For RDMA examples, set `DEMO_DIR` to the prepared directory below and start the required upstream services first. Run storage only once per node ID. The `3fs-storage` example passes `--security-opt seccomp=unconfined` so `io_uring` works under Docker's default seccomp profile (substitute `--security-opt seccomp=/path/to/uring-seccomp.json` allowing `io_uring_setup`, `io_uring_enter`, and `io_uring_register` in hardened deployments).

```bash
admin_cfg=admin_cli.toml
docker run --rm -d --network=host --device=/dev/infiniband --cap-add=IPC_LOCK \
    --security-opt seccomp=unconfined \
    --ulimit memlock=-1 --ulimit nofile=1048576 -w /demo -v "$DEMO_DIR:/demo" \
    3fs-storage:dev --app_config.node_id=10001 \
    --launcher_cfg server_launcher.toml --cfg storage_main.toml
docker run --rm --network=host --device=/dev/infiniband --cap-add=IPC_LOCK \
    --ulimit memlock=-1 --ulimit nofile=1048576 -w /demo -v "$DEMO_DIR:/demo" \
    3fs-admin-cli:dev --cfg "$admin_cfg" -- list-nodes
```

`3fs-fuse` also includes `bin/hf3fs_fuse_ro_main` and setuid-root `bin/fusermount3`. Choose one mount command. The launcher uses `{{ env.PWD }}` to locate `mnt`. For non-root host access to a root container's mount, set `allow_other = true` in the launcher and grant the user 3FS permissions. Both commands below pass `--security-opt apparmor=unconfined` so AppArmor does not block container mounting.

```bash
# Read-write
docker run --rm -d --network=host --device=/dev/infiniband --cap-add=IPC_LOCK \
    --ulimit memlock=-1 --ulimit nofile=1048576 -w /demo -v "$DEMO_DIR:/demo" \
    --device=/dev/fuse --cap-add=SYS_ADMIN --security-opt apparmor=unconfined \
    -e PWD=/demo -v "$DEMO_DIR/mnt:/demo/mnt:rshared" \
    3fs-fuse:dev --launcher_cfg hf3fs_fuse_main_launcher.toml --cfg hf3fs_fuse_main.toml
# Read-only alternative
docker run --rm -d --network=host --device=/dev/infiniband --cap-add=IPC_LOCK \
    --ulimit memlock=-1 --ulimit nofile=1048576 -w /demo -v "$DEMO_DIR:/demo" \
    --device=/dev/fuse --cap-add=SYS_ADMIN --security-opt apparmor=unconfined \
    -e PWD=/demo -v "$DEMO_DIR/mnt:/demo/mnt:rshared" \
    --entrypoint /opt/hf3fs/bin/hf3fs_fuse_ro_main \
    3fs-fuse:dev --launcher_cfg hf3fs_fuse_main_launcher.toml --cfg hf3fs_fuse_main.toml
```

The collector uses TCP only (`OnePhaseApplication`) and requires no InfiniBand device. Prepare `monitor_collector_main.toml` from the [template](../configs/monitor_collector_main.toml), configure the reporter and create the [ClickHouse tables](../deploy/sql/monitor_tables.sql). Pass the file with `--cfg <path>`. The HTTP management UI supports an optional `--base-path <prefix>`. See [hf3fs-webui](../src/client/hf3fs-webui/README.md) for `config.toml` and authentication options.

```bash
docker run --rm -d --network=host -v "$PWD/monitor_collector_main.toml:/collector.toml:ro" \
    3fs-monitor-collector:dev --cfg /collector.toml
docker run --rm -d -p 127.0.0.1:8080:8080 -v 3fs-webui-data:/data \
    3fs-webui:dev --data-dir /data --listen 0.0.0.0:8080
```

## Single-host filesystem demo with Docker Compose

Use the [Compose template](docker-compose.yml) on a Linux RDMA host with Docker Compose v2. Check the [demo prerequisites](../deploy/demo/fs/README.md#before-you-start) and reserve loopback ports 4500 for FoundationDB and 8080 for the WebUI (override with `WEBUI_LISTEN`). Keep the same shell throughout. Stop on errors and check readiness between steps.

The template sets `seccomp=${STORAGE_SECCOMP:-unconfined}` on `storage` (set `STORAGE_SECCOMP=/path/to/uring-seccomp.json` to use a custom seccomp profile allowing `io_uring_setup`, `io_uring_enter`, and `io_uring_register`) and `apparmor:unconfined` on `fuse`.

### 1. Build the images

Start with a configured CMake build directory. Set `build_dir` to `build` for a manual build or to the preset directory, such as `build/release` or `build/dev`. The template defaults to local `dev` images. For prebuilt images, export `IMAGE_PREFIX` including the trailing slash and set `TAG`.

```bash
build_dir=build  # or build/release, build/dev when using a preset
cmake --build "$build_dir" --target mgmtd_main storage_main meta_main hf3fs_fuse_main hf3fs_fuse_ro_main admin_cli cargo_build_all -j "$(nproc)"
docker/build-components.sh --build-dir "$build_dir" --tag dev mgmtd storage meta fuse admin-cli webui
```

### 2. Prepare the bind mounts

Replace `192.0.2.1` with your RDMA interface's IPv4 address. Use local `O_DIRECT` storage for the directory. If you override `FDB_CLUSTER_FILE_CONTENTS`, write the same value to `fdb.cluster`. If the parent mount is private, make just the demo directory shared so the FUSE mount propagates back to the host.

```bash
compose_file=docker/docker-compose.yml
admin_cfg=admin_cli.toml
rdma_ip=192.0.2.1
DEMO_DIR=$(mktemp -d /var/tmp/3fs-fs.XXXXXX)
export DEMO_DIR
cp deploy/demo/fs/*.{toml,csv} "$DEMO_DIR/"
sed -i "s/192\.0\.2\.1/$rdma_ip/g" "$DEMO_DIR"/*.toml
echo "demo:demo3fs@127.0.0.1:4500" > "$DEMO_DIR/fdb.cluster"
mkdir "$DEMO_DIR"/{data,mnt,webui}
if [[ $(findmnt -no PROPAGATION -T "$DEMO_DIR") != *shared* ]]; then
    sudo mount --bind "$DEMO_DIR" "$DEMO_DIR"
    sudo mount --make-rshared "$DEMO_DIR"
fi
findmnt -T "$DEMO_DIR/mnt" -o TARGET,PROPAGATION
```

### 3. Initialize FoundationDB

Use `FDB_TAG=7.1.11` on x86_64 (default) or `export FDB_TAG=7.3.68` on ARM64. Repeat only the status command until the database is available.

```bash
docker compose -f "$compose_file" up -d fdb
for _ in {1..20}; do
    docker compose -f "$compose_file" exec -T fdb test -s /var/fdb/fdb.cluster && break
    sleep 1
done
timeout 20s docker compose -f "$compose_file" exec -T fdb fdbcli -C /var/fdb/fdb.cluster --exec "configure new single memory"
timeout 20s docker compose -f "$compose_file" exec -T fdb fdbcli -C /var/fdb/fdb.cluster --exec "status minimal"
```

### 4. Bootstrap the cluster

Run once. The tools profile runs the CLI on demand. Keep the token and the edited configuration private.

```bash
if out=$(docker compose -f "$compose_file" run --rm --no-deps admin-cli --cfg "$admin_cfg" -- user-add --root --admin 0 root </dev/null); then
    token=$(awk '$1=="Token" {sub(/\(.*/, "", $2); print $2}' <<< "$out")
    if [[ -n "$token" ]]; then
        (
            cd "$DEMO_DIR" || exit 1
            printf '%s\n' "$token" > token || exit 1
            if ! grep -q '^\[user_info\]' "$admin_cfg"; then
                printf '\n[user_info]\nuid = 0\ngid = 0\ntoken = "%s"\n' "$token" >> "$admin_cfg"
            fi
        ) &&
        docker compose -f "$compose_file" run --rm --no-deps admin-cli --cfg "$admin_cfg" -- init-cluster 1 1048576 4
    else
        printf 'Missing token\n%s\n' "$out" >&2
        false
    fi
else
    printf '%s\n' "$out" >&2
    false
fi
```

### 5. Bring up storage, metadata, and WebUI

Repeat only the status commands while waiting. Wait for `PRIMARY_MGMTD` on node 1 before starting storage.

```bash
docker compose -f "$compose_file" up -d mgmtd
docker compose -f "$compose_file" run --rm --no-deps admin-cli --cfg "$admin_cfg" -- list-nodes
```

Wait for `HEARTBEAT_CONNECTED` on node 10001 before creating targets.

```bash
docker compose -f "$compose_file" up -d storage
docker compose -f "$compose_file" run --rm --no-deps admin-cli --cfg "$admin_cfg" -- list-nodes
```

Create targets once. Wait for `SERVING-UPTODATE` on all four targets before starting Meta.

```bash
tail -n +2 "$DEMO_DIR/chains.csv" | while IFS=, read -r chain target; do
    docker compose -f "$compose_file" run --rm --no-deps admin-cli --cfg "$admin_cfg" -- create-target \
        --node-id 10001 --disk-index 0 --chain-id "$chain" --target-id "$target" </dev/null || exit 1
done &&
docker compose -f "$compose_file" run --rm --no-deps admin-cli --cfg "$admin_cfg" -- upload-chains chains.csv &&
docker compose -f "$compose_file" run --rm --no-deps admin-cli --cfg "$admin_cfg" -- upload-chain-table 1 cr.csv --desc cr &&
docker compose -f "$compose_file" run --rm --no-deps admin-cli --cfg "$admin_cfg" -- list-chains
```

Wait for `HEARTBEAT_CONNECTED` on node 51 before creating the two directories.

```bash
docker compose -f "$compose_file" up -d meta
docker compose -f "$compose_file" run --rm --no-deps admin-cli --cfg "$admin_cfg" -- list-nodes
```

```bash
docker compose -f "$compose_file" run --rm --no-deps admin-cli --cfg "$admin_cfg" -- mkdir --chain-table-id 1 --chunk-size 64KB --stripe-size 1 /small
docker compose -f "$compose_file" run --rm --no-deps admin-cli --cfg "$admin_cfg" -- mkdir --chain-table-id 1 --chunk-size 4MB --stripe-size 4 /stream
docker compose -f "$compose_file" up -d fuse
```

Preconfigure `$DEMO_DIR/webui/config.toml` for `demo_fs` and start the WebUI. By default it publishes `127.0.0.1:8080` (override with `WEBUI_LISTEN`). The demo servers use the default HTTP token `hf3fs-default-http-token`; replace `http_auth_token` on production servers and protect the UI before exposing it beyond loopback.

```bash
install -m 600 /dev/null "$DEMO_DIR/webui/config.toml"
cat > "$DEMO_DIR/webui/config.toml" <<EOF
refresh_interval_secs = 3

[[clusters]]
name = "demo_fs"
endpoints = ["http://$rdma_ip:8000"]
auth_token = "hf3fs-default-http-token"
meta_token = "$(<"$DEMO_DIR/token")"
EOF
docker compose -f "$compose_file" up -d webui
```

### 6. Verify and stop

Wait for `mountpoint` to succeed before writing as root. Both comparisons should succeed silently.

```bash
mountpoint "$DEMO_DIR/mnt"
```

```bash
printf 'hello\n' | sudo tee "$DEMO_DIR/mnt/small/hello" >/dev/null
printf 'hello\n' | sudo cmp - "$DEMO_DIR/mnt/small/hello"
head -c 4M /dev/urandom > "$DEMO_DIR/blob.ref"
sudo cp "$DEMO_DIR/blob.ref" "$DEMO_DIR/mnt/stream/blob"
sudo cmp "$DEMO_DIR/blob.ref" "$DEMO_DIR/mnt/stream/blob"
```

Open `http://127.0.0.1:8080/` (or your `WEBUI_LISTEN` address) to inspect nodes, targets, chains, clients, and file topology in the WebUI.

Unmount first, then stop the services. If the host lacks `fusermount3`, use `docker compose -f "$compose_file" exec fuse fusermount3 -u /demo/mnt` instead. Remove the temporary self-bind if created. Data and credentials remain in `DEMO_DIR`.

```bash
sudo fusermount3 -u "$DEMO_DIR/mnt"
docker compose -f "$compose_file" down -v
if mountpoint -q "$DEMO_DIR"; then sudo umount "$DEMO_DIR"; fi
```
