# Single-host filesystem demo

Mount 3FS with FUSE and try two file layouts for small files and sequential writes.

## Before you start

- [Build 3FS](../../../README.md#build-3fs) on an RDMA host. The `RDMA` listener matches `en*` and `eth*` interfaces by default. IPoIB (`ib*`) and `bond*` names do not match. On a Linux host without physical RDMA NICs, you can attach Soft-RoCE to an `en*`/`eth*` interface for functional testing only (not benchmarking), for example `sudo modprobe rdma_rxe && sudo rdma link add rxe0 type rxe netdev <iface>` (verify with `ibv_devices`, remove afterward with `sudo rdma link delete rxe0`). Minimal or cloud Ubuntu kernels may require installing `linux-modules-extra-$(uname -r)`, `rdma-core`, and `ibverbs-providers` first.
- The demo needs RDMA ports `8000` (mgmtd), `8001` (meta), and `8002` (storage) and loopback `Core` ports `9000`–`9002`.
- Put `$demo` (under `/var/tmp` by default) on a local filesystem that supports `O_DIRECT`. Avoid `tmpfs` and container `overlayfs`. All targets share that disk. `storage_main` also requires `io_uring` (`sysctl kernel.io_uring_disabled` must be `0`).
- Before starting, check `ulimit -l` and `ulimit -n` in the demo shell. Raise them as needed with `ulimit -l unlimited` for the 512 MiB of storage RDMA buffers and `ulimit -n 1048576` for open files (raising above the current hard limit requires root, e.g. `sudo prlimit --pid "$$" --memlock=unlimited --nofile=1048576` for the current shell or configuring `/etc/security/limits.d/`).
- Prepare an **empty, dedicated FoundationDB database**. If you do not already have one, see [Start a local FoundationDB](#start-a-local-foundationdb-optional) below.
- Make sure you can access `/dev/fuse`. For non-root mounts, use the system setuid-root `/usr/bin/fusermount3` from `fuse3` ahead of `<build>/bin/fusermount3`. The client passes `-o auto_unmount`. Enable `user_allow_other` in `/etc/fuse.conf` if your system helper requires it for that option or if you enable `allow_other`.

## Start a local FoundationDB (optional)

Skip this section if you already have an empty, dedicated FoundationDB database and its `fdb.cluster` file. Otherwise, choose one option below. Both listen on loopback at `127.0.0.1:4500`, initialize a single-node `memory` database, and set `fdb` for step 1. Keep the same Bash session open.

### Local fdbserver

Builds with `BUILD_TESTING=ON`, such as `cmake --preset dev` (recommended, using Clang 18+) or `cmake -S . -B build -DCMAKE_C_COMPILER=clang-18 -DCMAKE_CXX_COMPILER=clang++-18`, download `fdbserver` and `fdbcli` into `<build>/bin` by default. The `release` preset sets `BUILD_TESTING=OFF` and skips both downloads. In that case, use a test-enabled build, install the FoundationDB packages on the host, or use the Docker option below.

Run these commands from the repository root. Use the external `timeout 20s` because `fdbcli` 7.1 lacks `--timeout`.

```bash
build_dir=build/dev  # or build for manual Clang-18 builds
export PATH="$PATH:$PWD/$build_dir/bin"
fdb_dir=$(mktemp -d /var/tmp/3fs-fdb.XXXXXX)
mkdir -p "$fdb_dir/data" "$fdb_dir/logs"
fdb="$fdb_dir/fdb.cluster"
echo "demo:demo3fs@127.0.0.1:4500" > "$fdb"
fdbserver -p 127.0.0.1:4500 -d "$fdb_dir/data" -L "$fdb_dir/logs" -C "$fdb" &
timeout 20s fdbcli -C "$fdb" --exec "configure new single memory"
timeout 20s fdbcli -C "$fdb" --exec "status minimal"
```

If the database reports issues during startup, wait a few seconds and repeat only the status command. Proceed when it reports “The database is available.”

### Docker (foundationdb/foundationdb)

Use tag `7.1.11` on x86_64 or `7.3.68` on ARM64, matching [cmake/FoundationDB.cmake](../../../cmake/FoundationDB.cmake).

```bash
fdb_tag=7.1.11  # use 7.3.68 on ARM64
fdb_dir=$(mktemp -d /var/tmp/3fs-fdb.XXXXXX)
fdb="$fdb_dir/fdb.cluster"
echo "demo:demo3fs@127.0.0.1:4500" > "$fdb"
docker run -d --name 3fs-demo-fdb --network=host \
    -e FDB_NETWORKING_MODE=host \
    -e FDB_PORT=4500 \
    -e FDB_CLUSTER_FILE_CONTENTS="$(<"$fdb")" \
    "foundationdb/foundationdb:$fdb_tag"
for _ in $(seq 1 20); do
    docker exec 3fs-demo-fdb test -s /var/fdb/fdb.cluster && break
    sleep 1
done
timeout 20s docker exec 3fs-demo-fdb fdbcli -C /var/fdb/fdb.cluster --exec "configure new single memory"
```

## Set up the cluster

### 1. Copy the configuration

Start at the repository root and keep the same Bash session open. Set `build_dir` to your CMake build directory. The examples use `build/dev` (or `build/release`) for preset builds and `build` for manual Clang-18 builds. Replace `192.0.2.1` with the IPv4 address of the host's RDMA interface. If you skipped the optional FoundationDB setup above, also set `fdb` to the path to your FoundationDB connection file.

```bash
build_dir=build/dev  # or build/release, or build for manual Clang-18 builds
rdma_ip=192.0.2.1
# Set this if you skipped the optional FoundationDB step above:
# fdb=/path/to/fdb.cluster
admin_cfg=admin_cli.toml
```

Copy the files into a private working directory and set the mgmtd address in the copies. All remaining commands run there.

```bash
export PATH="$PATH:$PWD/$build_dir/bin"
demo=$(mktemp -d /var/tmp/3fs-fs.XXXXXX)
cp deploy/demo/fs/*.{toml,csv} "$demo/"
sed -i "s/192\.0\.2\.1/$rdma_ip/g" "$demo"/*.toml
cp "$fdb" "$demo/fdb.cluster"
cd "$demo"
mkdir data mnt
```

### 2. Create the administrator

Save the new administrator token to a file.

```bash
if out=$(admin_cli --cfg "$admin_cfg" -- user-add --root --admin 0 root); then
    awk '$1=="Token" {sub(/\(.*/, "", $2); print $2}' <<< "$out" > token
else
    printf '%s\n' "$out" >&2
    false
fi
```

### 3. Initialize the cluster

Run this once to save the token in the local copy of `admin_cli.toml` and initialize the cluster.

```bash
if [[ -s token ]]; then
    if ! grep -q '^\[user_info\]' "$admin_cfg"; then
        printf '\n[user_info]\nuid = 0\ngid = 0\ntoken = "%s"\n' "$(<token)" >> "$admin_cfg"
    fi
    admin_cli --cfg "$admin_cfg" -- init-cluster 1 1048576 4
else
    echo "Missing administrator token. Check step 2 before continuing."
fi
```

### 4. Start mgmtd

```bash
mgmtd_main --app_config.node_id=1 \
    --launcher_cfg mgmtd_main_launcher.toml --cfg mgmtd_main.toml &
```

Run `admin_cli --cfg "$admin_cfg" -- list-nodes` until node `1` shows **`PRIMARY_MGMTD`**. While waiting, repeat only the status command.

### 5. Start storage

```bash
storage_main --app_config.node_id=10001 \
    --launcher_cfg server_launcher.toml --cfg storage_main.toml &
```

Wait for `admin_cli --cfg "$admin_cfg" -- list-nodes` to show **`HEARTBEAT_CONNECTED`** for node `10001`.

### 6. Create the storage targets

Run this once. Each row in `chains.csv` assigns one target to one chain.

```bash
tail -n +2 chains.csv | while IFS=, read -r chain target; do
    admin_cli --cfg "$admin_cfg" -- create-target --node-id 10001 --disk-index 0 \
        --chain-id "$chain" --target-id "$target" || exit 1
done
```

### 7. Register the chains

After all targets have been created, upload the chains and the CR table.

```bash
admin_cli --cfg "$admin_cfg" -- upload-chains chains.csv
admin_cli --cfg "$admin_cfg" -- upload-chain-table 1 cr.csv --desc cr
```

Run `admin_cli --cfg "$admin_cfg" -- list-chains` until all 4 targets show **`SERVING-UPTODATE`**.

## Mount the filesystem

### 8. Start Meta

```bash
meta_main --app_config.node_id=51 \
    --launcher_cfg server_launcher.toml --cfg meta_main.toml &
```

Wait for `admin_cli --cfg "$admin_cfg" -- list-nodes` to show **`HEARTBEAT_CONNECTED`** for node `51`.

### 9. Create the two file layouts

| Directory after mounting | Chunk size | Maximum stripe width |
| --- | --- | --- |
| `mnt/small` | 64 KiB | 1 |
| `mnt/stream` | 4 MiB | 4 |

```bash
admin_cli --cfg "$admin_cfg" -- mkdir --chain-table-id 1 --chunk-size 64KB --stripe-size 1 /small
admin_cli --cfg "$admin_cfg" -- mkdir --chain-table-id 1 --chunk-size 4MB --stripe-size 4 /stream
```

Give your local user ownership of both directories.

```bash
gid=$(id -g)
if (( UID != 0 )); then
    if (( gid != UID )); then
        admin_cli --cfg "$admin_cfg" -- user-add --groups "$gid" "$UID" demo
    else
        admin_cli --cfg "$admin_cfg" -- user-add "$UID" demo
    fi
fi
admin_cli --cfg "$admin_cfg" -- set-perm --uid "$UID" --gid "$gid" /small
admin_cli --cfg "$admin_cfg" -- set-perm --uid "$UID" --gid "$gid" /stream
```

### 10. Mount with FUSE

```bash
env -u HF3FS_FUSE_TOKEN hf3fs_fuse_main \
    --launcher_cfg hf3fs_fuse_main_launcher.toml --cfg hf3fs_fuse_main.toml &
```

Confirm that `mnt` is mounted before writing. You should see both `small` and `stream`.

```bash
mountpoint mnt && ls mnt
```

Write and read back a small file and a 4 MiB file. Both `cmp` commands should succeed silently.

```bash
printf 'hello\n' > mnt/small/hello && printf 'hello\n' | cmp - mnt/small/hello
head -c 4M /dev/urandom > blob.ref
cp blob.ref mnt/stream/blob && cmp blob.ref mnt/stream/blob
```

## Stop the demo

Unmount the filesystem first.

```bash
fusermount3 -u mnt
```

Run `jobs -l` in the original shell to find the demo processes. Use `kill -TERM <pid>` to stop Meta first, then storage, then mgmtd. The data and credentials remain in `$demo`. If you started a local FoundationDB instance for the demo, stop it after mgmtd (`kill -TERM <pid>` for `fdbserver`, or `docker rm -fv 3fs-demo-fdb` for Docker).
