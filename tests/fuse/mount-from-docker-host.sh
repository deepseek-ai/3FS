#!/usr/bin/env bash
set -euo pipefail

mount_dir=${3:-/mnt/3fs}
if [[ $# -lt 2 || $# -gt 3 || $2 != /* || $mount_dir != /* ]]; then
    echo "Usage: sudo bash $0 CONTAINER /absolute/path/to/test-dir [/mnt/3fs]" >&2
    exit 2
fi

container=$1
test_dir=${2%/}
target_pid=$(docker inspect --type container --format '{{.State.Pid}}' "$container")
if [[ ! $target_pid =~ ^[1-9][0-9]*$ ]]; then
    echo "Container $container is not running" >&2
    exit 1
fi

# The FUSE process enters the container namespaces and keeps the host device cgroup.
exec nsenter --target "$target_pid" --mount --net --uts --ipc --pid --root --wd -- \
    /bin/bash -s -- "$test_dir" "${mount_dir%/}" <<'CONTAINER_NAMESPACE'
set -euo pipefail
umask 077

test_dir=$1
lab=$(dirname -- "$test_dir")
mount_dir=$2
launcher_config="$test_dir/config/hf3fs_fuse_main_launcher.toml"
fuse_bin="$lab/src/build/bin/hf3fs_fuse_main"
log="$test_dir/log/host-fuse.log"

if [[ ! -r $launcher_config || ! -x $fuse_bin ]]; then
    echo "Expected the built FUSE client and existing test cluster in $test_dir" >&2
    exit 1
fi
if [[ -L $mount_dir ]]; then
    echo "Mount point $mount_dir is a symbolic link" >&2
    exit 1
fi

mount_type() {
    findmnt -rn --mountpoint "$mount_dir" -o FSTYPE || true
}

verify_mount() {
    timeout --kill-after=3s 15s /bin/bash -euc '
        probe=$(mktemp "$1/test/fuse-smoke.XXXXXXXX")
        trap '\''rm -f -- "$probe"'\'' EXIT
        printf "3FS TCP FUSE smoke test\n" > "$probe"
        cmp -- "$probe" <(printf "3FS TCP FUSE smoke test\n")
    ' verify "$mount_dir"
    printf '3FS FUSE is ready at %s (write and read verified)\n' "$mount_dir"
}

current_type=$(mount_type)
if [[ $current_type == fuse.hf3fs ]]; then
    verify_mount
    exit 0
fi
if [[ -n $current_type ]]; then
    echo "Mount point $mount_dir is already in use ($current_type)" >&2
    exit 1
fi

exec 9>>"$test_dir/log/host-fuse.lock"
launcher_pid=
if flock -n 9 && [[ -z $(mount_type) ]]; then
    mkdir -p -- "$mount_dir"
    if [[ -n $(find "$mount_dir" -mindepth 1 -maxdepth 1 -print -quit) ]]; then
        echo "Mount point $mount_dir is not empty" >&2
        exit 1
    fi
    if [[ ! -e /dev/fuse ]]; then
        mknod -m 600 /dev/fuse c 10 229
    fi
    if [[ ! -c /dev/fuse || $(stat -Lc '%t:%T' /dev/fuse) != a:e5 ]]; then
        echo '/dev/fuse must be the FUSE character device (10:229)' >&2
        exit 1
    fi
    if ! ( : <>/dev/fuse ); then
        echo 'Cannot open /dev/fuse with the current host device permissions' >&2
        exit 1
    fi

    export PATH="$lab/fuse3/bin:$PATH"
    export LD_LIBRARY_PATH="$lab/fuse3/lib:$lab/fdb/root/usr/lib64:$lab/toolchain/lib:/usr/local/lib64"
    cd "$test_dir"
    printf '\nStarting 3FS FUSE at %s\n' "$(date -Is)" >> "$log"
    nohup setsid --wait "$fuse_bin" \
        --launcher_cfg "$launcher_config" \
        --launcher_config.mountpoint="$mount_dir" \
        </dev/null >> "$log" 2>&1 &
    launcher_pid=$!
fi

for ((attempt = 0; attempt < 45; attempt++)); do
    if [[ $(mount_type) == fuse.hf3fs ]]; then
        verify_mount
        exit 0
    fi
    if [[ -n $launcher_pid ]] && ! kill -0 "$launcher_pid" 2>/dev/null; then
        break
    fi
    sleep 1
done

echo "3FS FUSE did not mount. See $log" >&2
exit 1
CONTAINER_NAMESPACE
