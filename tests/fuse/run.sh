#!/bin/bash

RED='\033[0;31m'
NC='\033[0m' # No Color

function check_exists {
    if [ -z "${1:-}" ] || ! [ -e "$1" ]; then
        echo "${1:-<empty>} not exists" >&2
        exit 1
    fi
}

function is_pid_alive {
    local pid="$1"
    kill -0 "${pid}" 2>/dev/null || return 1
    if [ -r "/proc/${pid}/stat" ]; then
        local state
        state=$(sed -n 's/^.*) \([^ ]*\) .*/\1/p' "/proc/${pid}/stat" 2>/dev/null || true)
        [ "${state}" != "Z" ] && [ "${state}" != "X" ]
        return $?
    fi
    return 0
}

function run_fdbcli_checked {
    local fdb_pid="$1"
    local port="$2"
    local fdb_log="$3"
    local timeout_sec="$4"
    shift 4
    local cli_pid elapsed=0 status=0 fdb_status=0

    "$@" &
    cli_pid=$!
    while is_pid_alive "${cli_pid}"; do
        if ! is_pid_alive "${fdb_pid}"; then
            wait "${fdb_pid}" 2>/dev/null || fdb_status=$?
            kill "${cli_pid}" 2>/dev/null || true
            wait "${cli_pid}" 2>/dev/null || true
            echo "fdbserver (pid=${fdb_pid}, port=${port}) exited prematurely with status ${fdb_status}" >&2
            cat "${fdb_log}" >&2 || true
            return 1
        fi
        if (( elapsed >= timeout_sec * 5 )); then
            kill "${cli_pid}" 2>/dev/null || true
            wait "${cli_pid}" 2>/dev/null || true
            echo "fdbcli timed out after ${timeout_sec}s: $*" >&2
            cat "${fdb_log}" >&2 || true
            return 1
        fi
        sleep 0.2
        elapsed=$((elapsed + 1))
    done
    wait "${cli_pid}" || status=$?
    return "${status}"
}

# stat prints whitespace-separated key/value columns. Require exactly one
# matching row and an exact value, so 2 cannot accidentally match 12 or 255.
function assert_stat_field {
    local field="$1"
    local expected="$2"
    local file="$3"
    if ! awk -v field="$field" -v expected="$expected" '
        $1 == field { found++; if (NF != 2 || $2 != expected) bad = 1 }
        END { exit (found != 1 || bad) }
    ' "$file"; then
        echo "Expected ${field}=${expected} in ${file}" >&2
        return 1
    fi
}

function random_port {
    local min_port=8000
    local max_port=65535

    while true; do
        random_port=$((min_port + RANDOM % (max_port - min_port + 1)))
        if ! lsof -i ":$random_port" >/dev/null; then
            echo "$random_port"
            break
        fi
    done
}

function start_fdb {
    local PORT=$1
    local DATA=$2
    local LOG=$3
    local CLUSTER=${DATA}/fdb.cluster
    local fdb_pid fdb_status=0
    local fdb_timeout="${FDB_START_TIMEOUT:-20}"

    echo fdbserver: $FDB
    echo fdbclient: $FDBCLI
    echo start fdb @ port ${PORT}
    echo test${FDB_PORT}:testdb${FDB_PORT}@127.0.0.1:${FDB_PORT} >${CLUSTER}
    ${FDB} -p auto:${PORT} -d ${DATA} -L ${LOG} -C ${CLUSTER} \
        --knob-min_available_space_ratio=0.0 &> ${LOG}/fdbserver.log &
    fdb_pid=$!

    echo "sleep 5s then create database"
    for _ in $(seq 1 25); do
        if ! is_pid_alive "${fdb_pid}"; then
            wait "${fdb_pid}" 2>/dev/null || fdb_status=$?
            echo "fdbserver (pid=${fdb_pid}, port=${PORT}) exited prematurely with status ${fdb_status}" >&2
            cat "${LOG}/fdbserver.log" >&2 || true
            return 1
        fi
        sleep 0.2
    done
    run_fdbcli_checked "${fdb_pid}" "${PORT}" "${LOG}/fdbserver.log" "${fdb_timeout}" \
        "$FDBCLI" -C "${CLUSTER}" --exec "configure new memory single"

    echo "sleep 5s then check foundationdb status"
    for _ in $(seq 1 25); do
        if ! is_pid_alive "${fdb_pid}"; then
            wait "${fdb_pid}" 2>/dev/null || fdb_status=$?
            echo "fdbserver (pid=${fdb_pid}, port=${PORT}) exited prematurely with status ${fdb_status}" >&2
            cat "${LOG}/fdbserver.log" >&2 || true
            return 1
        fi
        sleep 0.2
    done
    run_fdbcli_checked "${fdb_pid}" "${PORT}" "${LOG}/fdbserver.log" "${fdb_timeout}" \
        "$FDBCLI" -C "${CLUSTER}" --exec "status minimal"
}

function create_app_config {
    local NODE=$1
    local FILE=$2

    echo "allow_empty_node_id = false" >$FILE
    echo "node_id = $NODE" >>$FILE
}

# PIDs and mountpoints of the four long-lived fuse daemons, so a mount that never
# appears can be reported with *why* instead of only that it did not.
declare -a FUSE_PIDS=()
declare -a FUSE_MOUNTS=()

# Only runs when a mount never appears. The three cases that otherwise look
# identical in the artifacts become distinguishable: the daemon never exec'd,
# it is alive but stuck before it initialises logging, or it died.
function dump_mount_diagnostics {
    local timeout="$1"
    local i=0 p st
    {
        echo "########## fuse mount diagnostics (${timeout}s timeout) ##########"
        echo "--- daemon pids: alive? where stuck? ---"
        for p in "${FUSE_PIDS[@]:-}"; do
            i=$((i + 1))
            if [ -z "$p" ]; then
                continue
            fi
            if [ -d "/proc/$p" ]; then
                echo "fuse.$i pid=$p mnt=${FUSE_MOUNTS[$((i - 1))]:-?} ALIVE"
                echo "   stat: $(awk '{print "state="$3" ppid="$4}' "/proc/$p/stat" 2>/dev/null)"
                echo "   wchan: $(cat "/proc/$p/wchan" 2>/dev/null)"
                echo "   cmdline: $(tr '\0' ' ' <"/proc/$p/cmdline" 2>/dev/null)"
                echo "   rss/threads: $(grep -E '^(VmRSS|Threads):' "/proc/$p/status" 2>/dev/null | tr '\n' ' ')"
            else
                st=0
                wait "$p" 2>/dev/null || st=$?
                echo "fuse.$i pid=$p mnt=${FUSE_MOUNTS[$((i - 1))]:-?} GONE exit=$st"
            fi
        done
        echo "--- jobs -l ---"
        jobs -l || true
        echo "--- per-daemon output (0 bytes == the daemon never logged) ---"
        for f in "${LOG}"/fuse.*.stdout "${LOG}"/fuse.*.stderr; do
            if [ ! -e "$f" ]; then
                continue
            fi
            echo "$f: $(stat -c %s "$f" 2>/dev/null) bytes / $(wc -l <"$f" 2>/dev/null) lines"
        done
        echo "--- fuse.N.log present? ---"
        ls -l "${LOG}"/fuse.*.log 2>&1 | head -20
        echo "--- binary + libs ---"
        ls -l "${BINARY}/hf3fs_fuse_main" 2>&1
        ldd "${BINARY}/hf3fs_fuse_main" 2>&1 | head -5
        echo "--- FUSE device / 3FS mounts ---"
        ls -l /dev/fuse 2>&1
        awk '$3 == "fuse.hf3fs"' /proc/mounts 2>/dev/null || true
        echo "--- host load / memory ---"
        cat /proc/loadavg 2>/dev/null || true
        free -m 2>/dev/null || true
        echo "--- kernel messages (oom-kill / segfault / fuse) ---"
        (sudo -n dmesg 2>/dev/null || dmesg 2>/dev/null) | tail -40 || echo "dmesg unreadable"
        echo "#################################################################"
    } >&2 || true
}

# Wait for a path, reporting progress while the daemons stay alive. Returns 1 on
# timeout instead of exiting, so every mount can be checked before giving up.
function wait_path {
    local file_path="$1"
    local timeout=$2
    local interval=1  # Check interval in seconds
    local elapsed_time=0
    local alive mounts

    # Wait until the file exists or timeout is reached
    while [ ! -d "$file_path" ] && [ $elapsed_time -lt $timeout ]; do
        sleep $interval
        elapsed_time=$((elapsed_time + interval))
        if [ $((elapsed_time % 5)) -eq 0 ]; then
            alive=0
            for p in "${FUSE_PIDS[@]:-}"; do
                if [ -n "$p" ] && [ -d "/proc/$p" ]; then
                    alive=$((alive + 1))
                fi
            done
            mounts=$(awk '$3 == "fuse.hf3fs" {n++} END {print n+0}' /proc/mounts 2>/dev/null || echo 0)
            echo "  +${elapsed_time}s: ${alive}/${#FUSE_PIDS[@]} fuse daemon(s) alive, ${mounts} fuse.hf3fs mount(s)"
        fi
    done

    if ! [ -d "$file_path" ]; then
        echo "Path '$file_path' not found within $timeout seconds."
        if [ ${#FUSE_PIDS[@]} -gt 0 ]; then
            dump_mount_diagnostics "$timeout"
        fi
        return 1
    fi
    return 0
}

function random_64 {
    local random_number=$(od -An -N8 -tu8 /dev/urandom | awk '{print $1}')
    echo "$random_number"
}

if (($# < 2)); then
    echo "${0} <binary> <test-dir> <log-dir> [section[,section...]]"
    echo ""
    echo "Select sections with the 4th argument or FUSE_TEST_SECTIONS (comma or"
    echo "space separated). With no selection every section runs."
    echo ""
    echo "  meta              chattr / trash / ioctl"
    echo "  chown_transfer    chown-transfer through the JSON chown and admin_cli (root or sudo)"
    echo "  runtime_readonly  runtime readonly transition checks"
    echo "  fuse_ci           FUSE CI test"
    echo "  renameat2         renameat2 semantics"
    echo "  special_files     FIFOs and Unix domain sockets"
    echo "  read_after_write  read-after-write"
    echo "  random_overwrite  random overwrite"
    echo "  random_rw         random write and read"
    echo "  read_before_close read before close"
    echo "  fuse_io           hf3fs_fuse.io (python)"
    echo "  usrbio_rs         rust usrbio test"
    echo "  high_level_io     hf3fs_fuse.high_level (python)"
    echo "  fio               fio with the hf3fs_ring engine"
    echo "  thread_cpu_bench  compare direct FUSE reads with per-thread CPU reporting off/on"
    echo "  pjdfstest         POSIX conformance"
    echo "  iflags            FS_IOC_GETFLAGS/SETFLAGS"
    echo "  incr_readdir      incremental listing (page boundaries, offsets, concurrency)"
    echo "  blob_dir          blob directory suite"
    echo "  meta_bench        meta create/stat/remove benchmark"
    echo "  progressive_layout progressive stripe and forced legacy layouts"
    echo "  lazy_eof          dual-mount Lazy EOF on the Blob storage backend"
    echo "  cross_mount       cross-mount rw / lock / physical size / atime"
    echo "  iovshare          usrbio buffer shared across two mounts"
    echo "  usrbio_fd_reg     usrbio registration by file descriptor, and its fallback"
    echo "  usrbio_access     usrbio IOs limited to the files their user holds open"
    echo "  read_hole_zerofill reads of holes on two extra mounts with read_hole_zerofill"
    echo ""
    echo "The cluster (fdb, mgmtd, meta, storage, mounts) is always brought up."
    exit 1
fi

BINARY=${1%/}
if [ -z "${2}" ]; then
    echo "TEST_DIR must not be empty" >&2
    exit 1
fi
RESOLVED_TEST_DIR=$(realpath -m -- "${2}")
if [ "${RESOLVED_TEST_DIR}" = "/" ]; then
    echo "TEST_DIR must not resolve to '/'" >&2
    exit 1
fi
if [ ! -d "${2}" ]; then
    echo "TEST_DIR '${2}' does not exist or is not a directory" >&2
    exit 1
fi
TEST_DIR=${2%/}
LOG_DIR=${3:-}

# Section selection. An empty selector runs every section, preserving the
# historical "run the whole suite" behaviour. Otherwise only the named
# sections run; the cluster and mounts are always brought up first.
#   FUSE_TEST_SECTIONS=incr_readdir bash run.sh <binary> <test-dir> <log-dir>
# A 4th positional argument selects sections too, comma or space separated.
FUSE_TEST_SECTIONS="${FUSE_TEST_SECTIONS:-}"
if [ -z "${FUSE_TEST_SECTIONS}" ] && [ "$#" -ge 4 ]; then
    FUSE_TEST_SECTIONS="${4}"
fi
SECTIONS_SELECTED="${FUSE_TEST_SECTIONS//,/ }"
KNOWN_SECTIONS="meta chown_transfer runtime_readonly fuse_ci renameat2 special_files read_after_write random_overwrite random_rw read_before_close fuse_io usrbio_rs high_level_io fio thread_cpu_bench pjdfstest iflags incr_readdir blob_dir meta_bench progressive_layout lazy_eof cross_mount iovshare usrbio_fd_reg usrbio_access timestamps read_hole_zerofill meta_cache"

section_enabled() {
    [ -z "${SECTIONS_SELECTED// /}" ] && return 0
    case " ${SECTIONS_SELECTED// / } " in
        *" $1 "*) return 0 ;;
        *) return 1 ;;
    esac
}

for _s in ${SECTIONS_SELECTED}; do
    case " ${KNOWN_SECTIONS} " in
        *" ${_s} "*) ;;
        *) echo "unknown section '${_s}'"; echo "known: ${KNOWN_SECTIONS}"; exit 1 ;;
    esac
done

# Extra --config.<key>=<value> arguments for the FUSE daemons, so a run can
# select a daemon-side behaviour without editing the generated config, e.g.
#   FUSE_DAEMON_CONFIG="--config.enable_incremental_listdir=false" bash run.sh ...
FUSE_DAEMON_CONFIG="${FUSE_DAEMON_CONFIG:-}"
if [ -n "${FUSE_DAEMON_CONFIG}" ]; then
    echo "fuse daemon extra config: ${FUSE_DAEMON_CONFIG}"
fi


set -e
fusermount3 -V

function cleanup {
    rv=$?
    echo exit with ${rv}
    fusermount3 -u "${MOUNT1}" || true
    fusermount3 -u "${MOUNT2}" || true
    fusermount3 -u "${MOUNT3}" || true
    fusermount3 -u "${MOUNT4}" || true
    for _m in ${ZEROFILL_MOUNTS:-}; do
        fusermount3 -u "${_m}" || true
    done
    sleep 1
    jobs -p | xargs -r kill || true
    sleep 1
    jobs -p | xargs -r kill -9 &> /dev/null || true
    fusermount3 -u "${MOUNT1}" &> /dev/null || true
    fusermount3 -u "${MOUNT2}" &> /dev/null || true
    fusermount3 -u "${MOUNT3}" &> /dev/null || true
    fusermount3 -u "${MOUNT4}" &> /dev/null || true
    exit $rv
}

# FUSE_KEEPALIVE=1 leaves the cluster and mounts up once the selected sections
# have finished, for measuring against this exact cluster; send TERM/INT to the
# run.sh shell to tear it down.
FUSE_KEEPALIVE="${FUSE_KEEPALIVE:-0}"
# cleanup is the only teardown path, so keep it armed in both modes: a killed
# keepalive shell must still stop the daemons and unmount
trap "cleanup" EXIT
set -euo pipefail

# storage_main needs a high nofile limit on a loaded runner, otherwise the
# cluster aborts with EMFILE before the mounts come up. Raise it early, before
# any cluster process starts.
ulimit -n 1048576 2>/dev/null || true

DATA=${TEST_DIR}/data
CONFIG=${TEST_DIR}/config
DEFAULT_LOG=${TEST_DIR}/log
LOG=${LOG_DIR:=${DEFAULT_LOG}}
MOUNT1=$(realpath -m "${TEST_DIR}/mnt1")
MOUNT2=$(realpath -m "${TEST_DIR}/mnt2")
MOUNT3=$(realpath -m "${TEST_DIR}/mnt3")
MOUNT4=$(realpath -m "${TEST_DIR}/mnt4")
if section_enabled special_files; then
    special_sock_probe="${MOUNT1}/test/18446744073709551615/special-12345678/tree/sub/sock"
    special_sock_bytes=$(LC_ALL=C; printf '%s' "$special_sock_probe" | wc -c)
    if (( special_sock_bytes > 107 )); then
        echo "TEST_DIR '${TEST_DIR}' (worst-case socket path '${special_sock_probe}', ${special_sock_bytes} bytes > 107) is too long for AF_UNIX socket paths in special_files; use a shorter path such as /var/tmp/m.XXXXXX" >&2
        exit 1
    fi
fi

export FUSE_TEST_TIMEOUT="${FUSE_TEST_TIMEOUT:-3600}"

SCRIPT_DIR=$(dirname "$0")
PROJECT_DIR=$(realpath "${SCRIPT_DIR}/../..")
BUILD_INFO="python3 ${PROJECT_DIR}/tools/fs/fuse_build_info.py"

# NOTE: need regenerate chain table if change storage number or disk number
NUM_META=2
NUM_STORAGE=3
NUM_DISK=4
export TOKEN="AACrRaoN8QDNZwFR2wDviSOi"
export TOKEN_FILE="${CONFIG}/token"
export PKEY_INDEX=${PKEY_INDEX:-0}
export FS_CLUSTER="ci_test"
export FDB_UNITTEST_CLUSTER=${DATA}/foundationdb/fdb.cluster
export TARGETS="$(seq -f \'{{\ env.STORAGE_DIR\ }}/data%g\', 1 ${NUM_DISK})"

if [ -z "${FDB_PATH+x}" ]; then
    FDB=$(which fdbserver)
    FDBCLI=$(which fdbcli)
else
    FDB=$FDB_PATH/fdbserver
    FDBCLI=$FDB_PATH/fdbcli
fi

# check network
date && echo "### check network"
export ADDRESS=$(ip -o -4 addr show | grep -E '(en|eth|ib)' | awk '{print $4}' | head -n 1 | awk -F'[/ ]' '{print $1}')
export FDB_PORT=$(random_port)
export MGMTD_PORT=$(random_port)
if [ -n "${FUSE_TEST_FDB_PORT+x}" ]; then
    echo use FUSE_TEST_FDB_PORT ${FUSE_TEST_FDB_PORT}
    lsof -i ":${FUSE_TEST_FDB_PORT}" || echo port available
    export FDB_PORT=${FUSE_TEST_FDB_PORT}
fi
if [ -n "${FUSE_TEST_MGMTD_PORT+x}" ]; then
    echo use FUSE_TEST_MGMTD_PORT ${FUSE_TEST_MGMTD_PORT}
    lsof -i ":${FUSE_TEST_MGMTD_PORT}" || echo port available
    export MGMTD_PORT=${FUSE_TEST_MGMTD_PORT}
fi
echo "NIC address ${ADDRESS}"
echo "FDB port ${FDB_PORT}"
echo "MGMTD port ${MGMTD_PORT}"

# check directory and binaries before cleaning managed subdirectories
date && echo "### check directory and file"
check_exists "${TEST_DIR}"
check_exists "${BINARY}"
check_exists "${BINARY}/mgmtd_main"
check_exists "${BINARY}/meta_main"
check_exists "${BINARY}/meta_cache_directory_main"
check_exists "${BINARY}/storage_main"
check_exists "${BINARY}/hf3fs_fuse_main"
check_exists "${BINARY}/hf3fs_fuse_ro_main"
check_exists "${BINARY}/ec_worker_main"
check_exists "${BINARY}/admin_cli"
check_exists "${FDB}"
check_exists "${FDBCLI}"

${BUILD_INFO} --expect readwrite "${BINARY}/hf3fs_fuse_main"
${BUILD_INFO} --expect readonly "${BINARY}/hf3fs_fuse_ro_main"

rm -rf -- \
    "${DATA}" \
    "${CONFIG}" \
    "${DEFAULT_LOG}" \
    "${MOUNT1}" \
    "${MOUNT2}" \
    "${MOUNT3}" \
    "${MOUNT4}" \
    "${TEST_DIR}/zerofill-mnt1" \
    "${TEST_DIR}/zerofill-mnt2" \
    "${TEST_DIR}"/iovshare-*.log

# create subdirectory
date && echo "### create subdirectory"
mkdir -p ${CONFIG}
mkdir -p ${LOG}
mkdir -p ${DATA}
mkdir -p ${MOUNT1}
mkdir -p ${MOUNT2}
mkdir -p ${MOUNT3}
mkdir -p ${MOUNT4}
mkdir -p ${DATA}/foundationdb
for i in $(seq 1 ${NUM_STORAGE}); do
    mkdir -p ${DATA}/storage-${i}
    for j in $(seq 1 ${NUM_DISK}); do
        mkdir -p ${DATA}/storage-${i}/data${j}
    done
done

# generate app config
echo "generate app config"
create_app_config 1 ${CONFIG}/mgmtd_main_app.toml
for i in $(seq 1 ${NUM_META}); do
    node=$(expr 50 + ${i})
    file=${CONFIG}/meta_main_app_${node}.toml
    create_app_config ${node} ${file}
done
create_app_config 51 ${CONFIG}/meta_main_app.toml
create_app_config 30001 ${CONFIG}/meta_cache_directory_main_app.toml
for i in $(seq 1 ${NUM_STORAGE}); do
    node=$(expr 10000 + ${i})
    file=${CONFIG}/storage_main_app_${node}.toml
    create_app_config ${node} ${file}
done
for i in $(seq 1 ${NUM_STORAGE}); do
    node=$(expr 20000 + ${i})
    file=${CONFIG}/ec_worker_main_app_${node}.toml
    create_app_config ${node} ${file}
done

# generate config
echo "generate config"
echo ${TOKEN} > ${TOKEN_FILE}
for file in ${SCRIPT_DIR}/config/*.toml; do
    echo "- generate $(basename $file)"
    cat ${file} | envsubst > ${CONFIG}/$(basename $file)
done
ADMIN_CLI="${BINARY}/admin_cli --cfg ${CONFIG}/admin_cli.toml --"

# start foundationdb
date && echo "### create foundationdb"
start_fdb $FDB_PORT ${DATA}/foundationdb ${LOG}/

# init cluster
date && echo "### init cluster"
echo "admin_cli: ${ADMIN_CLI}"
${ADMIN_CLI} user-add --root --admin --token ${TOKEN} 0 root
echo ""
${ADMIN_CLI} user-list
echo ""
${ADMIN_CLI} init-cluster \
    --mgmtd ${CONFIG}/mgmtd_main.toml \
    --meta ${CONFIG}/meta_main.toml \
    --meta-cache-directory ${CONFIG}/meta_cache_directory_main.toml \
    --storage ${CONFIG}/storage_main.toml \
    --fuse ${CONFIG}/hf3fs_fuse_main.toml \
    --ec-worker ${CONFIG}/ec_worker_main.toml \
    --gc-worker ${CONFIG}/gc_worker_main.toml \
    --skip-config-check 1 524288 8

# start mgmtd
date && echo "### start mgmtd"
LOG_FILE=${LOG}/mgmtd.log \
    PORT=${MGMTD_PORT} \
    ${BINARY}/mgmtd_main \
    --app_cfg ${CONFIG}/mgmtd_main_app.toml \
    --launcher_cfg ${CONFIG}/mgmtd_main_launcher.toml \
    --cfg ${CONFIG}/mgmtd_main.toml \
    >${LOG}/mgmtd_main.stdout 2>${LOG}/mgmtd_main.stderr &
sleep 5 && echo ""

# start meta
date && echo "### start meta & storage & ec_worker"
for i in $(seq 1 ${NUM_STORAGE}); do
    LOG_FILE=${LOG}/storage-${i}.log \
        PORT=0 \
        STORAGE_DIR=${DATA}/storage-${i}/ \
        ${BINARY}/storage_main \
        --app_cfg ${CONFIG}/storage_main_app_$(expr 10000 + ${i}).toml \
        --launcher_cfg ${CONFIG}/storage_main_launcher.toml \
        --cfg ${CONFIG}/storage_main.toml \
        >${LOG}/storage_main-${i}.stdout 2>${LOG}/storage_main-${i}.stderr &
done

for i in $(seq 1 ${NUM_STORAGE}); do
    LOG_FILE=${LOG}/ec_worker-${i}.log \
        PORT=0 \
        STORAGE_DIR=${DATA}/ec_worker-${i}/ \
        ${BINARY}/ec_worker_main \
        --app_cfg ${CONFIG}/ec_worker_main_app_$(expr 20000 + ${i}).toml \
        --launcher_cfg ${CONFIG}/ec_worker_main_launcher.toml \
        --cfg ${CONFIG}/ec_worker_main.toml \
        >${LOG}/ec_worker_main-${i}.stdout 2>${LOG}/ec_worker_main-${i}.stderr &
done

for i in $(seq 1 ${NUM_META}); do
    LOG_FILE=${LOG}/meta-${i}.log \
        PORT=0 \
        ${BINARY}/meta_main \
        --app_cfg ${CONFIG}/meta_main_app_$(expr 50 + ${i}).toml \
        --launcher_cfg ${CONFIG}/meta_main_launcher.toml \
        --cfg ${CONFIG}/meta_main.toml \
        >${LOG}/meta_main-${i}.stdout 2>${LOG}/meta_main-${i}.stderr &
done

sleep 15 && echo ""

# list nodes
date && echo "### list nodes"
${ADMIN_CLI} list-nodes

# create chains
date && echo "### create targets and chain table"
echo "create targets"
echo "ChainId,TargetId" >${CONFIG}/chains.csv
echo "ChainId" >${CONFIG}/chain-table.csv
echo "ChainId,TargetId" >${CONFIG}/ec-chains.csv
echo "ChainId" >${CONFIG}/ec-chain-table.csv
for storage in $(seq 1 ${NUM_STORAGE}); do
    node=$(expr 10000 + ${storage})
    for disk in $(seq 1 ${NUM_DISK}); do
        # cr target
        target=$(printf "%d%02d001" $node $disk)
        args="create-target --node-id ${node} --disk-index $((disk - 1)) --target-id ${target} --chain-id ${target} --use-new-chunk-engine"
        echo $args
        echo "${target},${target}" >>${CONFIG}/chains.csv
        echo "${target}" >>${CONFIG}/chain-table.csv
        ${ADMIN_CLI} ${args}

        # ec target
        target=$(printf "%d%02d002" $node $disk)
        args="create-target --node-id ${node} --disk-index $((disk - 1)) --target-id ${target} --chain-id ${target} --use-new-chunk-engine"
        echo $args
        echo "${target},${target}" >>${CONFIG}/ec-chains.csv
        echo "${target}" >>${CONFIG}/ec-chain-table.csv
        ${ADMIN_CLI} ${args}
    done
done

echo "update chains and chain table"
echo "update CR chains and chain table"
${ADMIN_CLI} upload-chains ${CONFIG}/chains.csv
${ADMIN_CLI} upload-chain-table 1 ${CONFIG}/chain-table.csv --desc cr
sleep 10
${ADMIN_CLI} list-chains
${ADMIN_CLI} list-chain-tables

echo "update EC chains and chain table"
${ADMIN_CLI} upload-chains ${CONFIG}/ec-chains.csv
${ADMIN_CLI} upload-chain-table 2 ${CONFIG}/ec-chain-table.csv --desc ec
sleep 10
${ADMIN_CLI} list-chains
${ADMIN_CLI} list-chain-tables

echo "create EC & CR mapping"
${ADMIN_CLI} add-cr-ec-mapping --cr-chain-table-id 1 --cr-chain-table-version 1 --ec-chain-table-id 2 --ec-chain-table-version 1 --cr-group-size 3 --data-fragments 2 --parity-fragments 1 1

# Initialize the root template before creating any test directories. Ordinary
# descendants inherit Q/G; blob leaves must keep the placement but clear Q/G.
${ADMIN_CLI} set-layout / --stripe-quota-chunks 8 --stripe-growth-factor 4
${ADMIN_CLI} stat / > "${LOG}/progressive-root-layout.log"
assert_stat_field Layout-StripeQuotaChunks 8 "${LOG}/progressive-root-layout.log"
assert_stat_field Layout-StripeGrowthFactor 4 "${LOG}/progressive-root-layout.log"

echo "create test user"
if [ $UID -ne 0 ]; then
    ${ADMIN_CLI} user-add ${UID} test
fi
${ADMIN_CLI} user-list
${ADMIN_CLI} mkdir --perm 0755 test
${ADMIN_CLI} set-perm --uid ${UID} --gid ${UID} test

date && echo "### start fuse"
# Page the daemon binary in once before any of the four execs. It lives on a
# network filesystem on CI; a loaded runner otherwise spends tens of seconds
# paging it in cold, four times over, while nothing is mounted yet.
if [ -f "${BINARY}/hf3fs_fuse_main" ]; then
    date && echo "#### warming ${BINARY}/hf3fs_fuse_main into the page cache"
    cat "${BINARY}/hf3fs_fuse_main" >/dev/null 2>&1 || true
    date && echo "#### binary warmed"
fi
echo "redirect stdout to ${LOG}/fuse.1.stdout, stderr to ${LOG}/fuse.1.stderr"
# Keep one regular-test mount blob-enabled from the start, so the generic FUSE
# suite exercises normal operations with blob-directory dispatch installed.
# Exercise both POSIX and USRBIO with sharded executors here; other mounts keep the default.
FIO_BINARY=${FIO_BINARY-${BINARY}/fio}
thread_cpu_bench=""
if section_enabled thread_cpu_bench; then
    if [[ -f "$FIO_BINARY" && -x "$FIO_BINARY" ]]; then
        thread_cpu_bench=1
    else
        echo "fio unavailable, skipping thread_cpu_bench"
    fi
fi
THREAD_CPU_BENCH="$thread_cpu_bench" LOG_FILE=${LOG}/fuse.1.log BLOB_DIR=1 DYNAMIC_STRIPE=true READCACHE=false \
    timeout -k 10 ${FUSE_TEST_TIMEOUT} ${BINARY}/hf3fs_fuse_main \
    --launcher_cfg ${CONFIG}/hf3fs_fuse_main_launcher.toml \
    --launcher_config.mountpoint=${MOUNT1} ${FUSE_DAEMON_CONFIG} \
    --config.async_fuse_executor_shards=2 \
    --config.usrbio_enforce_access=false \
    >${LOG}/fuse.1.stdout 2>${LOG}/fuse.1.stderr &
FUSE_PIDS+=($!); FUSE_MOUNTS+=(${MOUNT1}); echo "launched fuse.1 pid $! at $(date -Is)"

echo "redirect stdout to ${LOG}/fuse.2.stdout, stderr to ${LOG}/fuse.2.stderr"
LOG_FILE=${LOG}/fuse.2.log ENABLE_WRITE_BUFFER=1 DYNAMIC_STRIPE=false READCACHE=false \
    timeout -k 10 ${FUSE_TEST_TIMEOUT} ${BINARY}/hf3fs_fuse_main \
    --launcher_cfg ${CONFIG}/hf3fs_fuse_main_launcher.toml \
    --launcher_config.mountpoint=${MOUNT2} ${FUSE_DAEMON_CONFIG} \
    >${LOG}/fuse.2.stdout 2>${LOG}/fuse.2.stderr &
FUSE_PIDS+=($!); FUSE_MOUNTS+=(${MOUNT2}); echo "launched fuse.2 pid $! at $(date -Is)"

echo "redirect stdout to ${LOG}/fuse.3.stdout, stderr to ${LOG}/fuse.3.stderr"
# MOUNT3 starts with the eager listing path on purpose: every mount-round section
# then covers both enable_incremental_listdir settings in one run, without a
# runtime flip. FUSE cannot be reconfigured at runtime: it registers a client
# session, not a cluster node, and runs no net server, so admin_cli hot-update
# has no target. ${FUSE_DAEMON_CONFIG} comes last so an explicit override wins.
# MOUNT3 and MOUNT4 take usrbio registrations by file descriptor, MOUNT1 and
# MOUNT2 keep the /dev/shm protocol: the usrbio sections of every mount round
# cover both.
# The usrbio access check is on by default and every mount enforces it except
# MOUNT1, which keeps it off so usrbio_access can exercise the audit mode.
LOG_FILE=${LOG}/fuse.3.log DYNAMIC_STRIPE=false READCACHE=true \
    timeout -k 10 ${FUSE_TEST_TIMEOUT} ${BINARY}/hf3fs_fuse_main \
    --launcher_cfg ${CONFIG}/hf3fs_fuse_main_launcher.toml \
    --launcher_config.mountpoint=${MOUNT3} \
    --config.iov_fd_register=true \
    --config.usrbio_enforce_access=true \
    --config.enable_incremental_listdir=false ${FUSE_DAEMON_CONFIG} \
    >${LOG}/fuse.3.stdout 2>${LOG}/fuse.3.stderr &
FUSE_PIDS+=($!); FUSE_MOUNTS+=(${MOUNT3}); echo "launched fuse.3 pid $! at $(date -Is)"

echo "redirect stdout to ${LOG}/fuse.4.stdout, stderr to ${LOG}/fuse.4.stderr"
LOG_FILE=${LOG}/fuse.4.log ENABLE_WRITE_BUFFER=1 DYNAMIC_STRIPE=true READCACHE=true \
    timeout -k 10 ${FUSE_TEST_TIMEOUT} ${BINARY}/hf3fs_fuse_main \
    --launcher_cfg ${CONFIG}/hf3fs_fuse_main_launcher.toml \
    --launcher_config.mountpoint=${MOUNT4} \
    --config.iov_fd_register=true ${FUSE_DAEMON_CONFIG} \
    >${LOG}/fuse.4.stdout 2>${LOG}/fuse.4.stderr &
FUSE_PIDS+=($!); FUSE_MOUNTS+=(${MOUNT4}); echo "launched fuse.4 pid $! at $(date -Is)"

# Check every mount before giving up: the first wait_path used to exit, so the
# state of the other three was never observable. The timeout has to cover a
# loaded shared runner: the daemon binary lives on NFS and a job on the same host
# can push the first mount past 30s, which used to fail a run that came up ~15s
# later.
fuse_mounts_missing=""
for _m in ${MOUNT1} ${MOUNT2} ${MOUNT3} ${MOUNT4}; do
    if ! wait_path "${_m}/test" 180; then
        fuse_mounts_missing="${fuse_mounts_missing} ${_m}"
    fi
done
if [ -n "${fuse_mounts_missing}" ]; then
    echo "FUSE mount(s) did not appear:${fuse_mounts_missing}"
    exit 1
fi

echo "Fuse mounted"

if section_enabled runtime_readonly; then
    date && echo "### test runtime readonly"
    python3 ${SCRIPT_DIR}/test_runtime_readonly.py ${MOUNT1}
    python3 ${SCRIPT_DIR}/test_runtime_readonly.py ${MOUNT2} --pending-buffer
fi

# The meta-only suites (concurrent rm -rf, chattr/trash/ioctl) run on the
# isolated root mount; the selector must be able to skip them so a run can
# select just one other section.
if section_enabled meta; then
python3 ${SCRIPT_DIR}/concurrent_rmrf.py --mnt_path ${MOUNT1}
date && echo "### test rm-rf symlink"
python3 ${SCRIPT_DIR}/test_rmrf_symlink.py ${MOUNT1}

if [[ -v TEST_FUSE_SUDO ]]; then
    date && echo "### test chattr +i"
    sudo chattr +i ${MOUNT1}/test
    lsattr ${MOUNT1}
    sudo chattr -i ${MOUNT1}/test

    date && echo "### test gc permission check"
    mkdir -p ${MOUNT1}/test/data/subdir{1..1024}
    sudo mkdir ${MOUNT1}/test/data/subdir999/root
    sudo touch ${MOUNT1}/test/data/subdir999/root/file-{1..5}
    mv ${MOUNT1}/test/data ${MOUNT1}/3fs-virt/rm-rf
    sleep 5
    test "$(stat -c %a "${MOUNT1}/trash/gc-orphans")" = 700
    sudo ls -lR "${MOUNT1}/trash/gc-orphans"

    date && echo "### test trash"
    bash ${SCRIPT_DIR}/test_trash.sh ${BINARY} ${TEST_DIR}

    date && echo "### test ioctl"
    sudo rm -rf ${MOUNT1}/trash/`id -un`/*
    python3 ${SCRIPT_DIR}/test_ioctl.py ${MOUNT1} ${MOUNT1}/test/ioctl

    date && echo "### test trash_cli"
    python3 ${SCRIPT_DIR}/test_trash_cli.py ${BINARY} ${MOUNT1}
else
    date && echo "### disable sudo test"
    alias sudo="echo 'sudo disabled'; exit 1;"
fi
fi  # section meta

# The chown-transfer test acts as the users it registers, so it needs root.
if section_enabled chown_transfer; then
    if [ "$UID" -eq 0 ]; then
        date && echo "### test chown-transfer"
        python3 "${SCRIPT_DIR}/test_chown_transfer.py" "${MOUNT1}" --admin-cli "${ADMIN_CLI}"
    elif [[ -v TEST_FUSE_SUDO ]]; then
        date && echo "### test chown-transfer"
        sudo python3 "${SCRIPT_DIR}/test_chown_transfer.py" "${MOUNT1}" --admin-cli "${ADMIN_CLI}"
    else
        date && echo "### skip chown-transfer test (requires root or TEST_FUSE_SUDO)"
    fi
fi


# ----------------------------------------------------------------
# Mount-round suites. Each is a function so the section selector can skip
# it without disturbing the loop over the four mounts.

mount_fuse_ci() {
    section_enabled fuse_ci || return 0
        date && echo "#### run FUSE CI test"
        mkdir ${SUBDIR}/fuse_test_ci
        python3 ${SCRIPT_DIR}/fuse_test_ci.py ${SUBDIR}/fuse_test_ci
        echo ""
}

mount_renameat2() {
    section_enabled renameat2 || return 0
        date && echo "#### test renameat2"
        python3 ${SCRIPT_DIR}/test_renameat2.py ${SUBDIR} --mount ${MOUNT}
}

mount_special_files() {
    section_enabled special_files || return 0
        date && echo "#### test special files"
        python3 ${SCRIPT_DIR}/test_special_files.py ${SUBDIR}
}

mount_read_after_write() {
    section_enabled read_after_write || return 0
        date && echo "#### test read after write"
        mkdir ${SUBDIR}/read_after_write
        python3 ${SCRIPT_DIR}/read_after_write.py ${SUBDIR}/read_after_write
        echo ""

        # Both mounts disable read caching; MOUNT1 disables write buffering and MOUNT2 enables it.
        if [ "${MOUNT}" = "${MOUNT1}" ] || [ "${MOUNT}" = "${MOUNT2}" ]; then
            date && echo "#### test cross-process read-after-write visibility"
            python3 "${SCRIPT_DIR}/test_read_write_visibility.py" "${SUBDIR}/read_write_visibility" \
                --workers 2 --files-per-worker 16 \
                --output "${LOG}/read-write-visibility-$(basename "${MOUNT}").json"
        fi
}

mount_random_overwrite() {
    section_enabled random_overwrite || return 0
        date && echo "#### test random overwrite"
        python3 ${SCRIPT_DIR}/random_overwrite.py -t 60 -f ${SUBDIR}/random_overwrite.dat -s 100

        # date && echo "### test client io during update chain table"
        # # start a read/write task
        # mkdir ${SUBDIR}/rw_during_update_chain_table
        # python3 ${SCRIPT_DIR}/read_after_write.py ${SUBDIR}/rw_during_update_chain_table --seconds 60 &
        # PID=$!
        # # then update chain table in background
        # sleep 10
        # start_time=$(date +%s)
        # while true; do
        #     current_time=$(date +%s)
        #     elapsed=$(( current_time - start_time ))
        #     if [ $elapsed -lt 30 ]; then
        #         echo "update chain table"
        #         (head -n 1 ${CONFIG}/chain-table.csv && tail -n +2 ${CONFIG}/chain-table.csv | shuf) > ${CONFIG}/chain-table-shuffle.csv
        #         ${ADMIN_CLI} upload-chain-table 1 ${CONFIG}/chain-table-shuffle.csv --desc replica-1-shuflle
        #         ${ADMIN_CLI} list-chain-tables
        #     else
        #         break
        #     fi
        #     sleep 10
        # done
        # wait $PID
        # echo ""
}

mount_random_rw() {
    section_enabled random_rw || return 0
        date && echo "#### test random write and read"
        mkdir ${SUBDIR}/random_rw
        python3 ${SCRIPT_DIR}/random_rw.py ${SUBDIR}/random_rw
        echo ""
}

mount_read_before_close() {
    section_enabled read_before_close || return 0
        date && echo "#### test read before close"
        mkdir ${SUBDIR}/read_before_close
        python3 ${SCRIPT_DIR}/random_rw.py --read_before_close ${SUBDIR}/read_before_close
        echo ""
}

mount_fuse_io() {
    section_enabled fuse_io || return 0
    # probe in the `if` condition: a failed import must skip the section, not
    # abort the run, and must not leave set -e off for the sections after it
    if python3 -c 'import hf3fs_fuse.io as h3io' 2>/dev/null; then
        echo '#### test fuse io'
        mkdir ${SUBDIR}/fuse_io
        python3 ${SCRIPT_DIR}/fuse_io.py ${SUBDIR}/fuse_io ${MOUNT}
    else
        echo -e "${RED}#### can't import hf3fs_fuse.io, skip fuse io test!!!${NC}"
    fi
}

mount_usrbio_rs() {
    section_enabled usrbio_rs || return 0
        if [ -f "${USRBIO_RS_BINARY:-}" ]; then
            date && echo '#### test fuse io (rust usrbio)'
            mkdir ${SUBDIR}/usrbio_rs
            ${USRBIO_RS_BINARY} ${SUBDIR}/usrbio_rs
        else
            echo -e "${RED}#### usrbio_test_rs not found!!!${NC}"
            exit 1
        fi
}

mount_high_level_io() {
    section_enabled high_level_io || return 0
    # same: probe inside the condition so the section skips cleanly
    if python3 -c 'import hf3fs_fuse.high_level' 2>/dev/null; then
        date && echo '#### test high level fuse io'
        mkdir ${SUBDIR}/high_level_io
        python3 ${SCRIPT_DIR}/high_level_io.py ${SUBDIR}/high_level_io
    else
        echo -e "${RED}#### can't import hf3fs_fuse.high_level, skip high level io test!!!${NC}"
    fi
}

mount_fio() {
    section_enabled fio || return 0
        if [ -f "${FIO_BINARY}" ]; then
            date && echo "#### test fio with fuse io"
            mkdir ${SUBDIR}/fio
            for j in {0..3}; do
                for f in {0..2}; do
                    truncate -s 4G ${SUBDIR}/fio/j${j}-f${f}
                done
            done
            date
            LD_PRELOAD="${BINARY}/libhf3fs_api_shared.so" ${FIO_BINARY} -name=test_write -rw=write -direct=1 -ioengine=hf3fs_ring -group_reporting -numjobs=4 -bs=4m -size=4G -directory=${SUBDIR}/fio -filename_format='j$jobnum-f$filenum' -thread=1 -mountpoint=${MOUNT} -verify=crc32c -nrfiles=2 -ior_batch=1
            date
            ls -lh ${SUBDIR}/fio
            date
            LD_PRELOAD="${BINARY}/libhf3fs_api_shared.so" ${FIO_BINARY} -name=test_read -rw=randread -direct=1 -ioengine=hf3fs_ring -group_reporting -numjobs=4 -bs=4k -iodepth=100 -time_based -runtime=30 -directory=${SUBDIR}/fio -filename_format='j$jobnum-f$filenum' -thread=1 -mountpoint=${MOUNT} -iodepth_batch_submit=100 -iodepth_batch_complete_min=100 -iodepth_batch_complete_max=100 -size=4G -nrfiles=2 -ior_batch=1
            date
        else
            echo "${RED}#### fio not found, skip fio test!!!${NC}"
        fi
}

mount_pjdfstest() {
    section_enabled pjdfstest || return 0
        if [ -f ${BINARY}/pjdfstest ]; then
            date && echo "#### run pjdfstest"
            ${BINARY}/pjdfstest -c ${CONFIG}/pjdfstest.toml -p ${SUBDIR}
        else
            echo "${RED}#### pjdfstest not found, skip pjdfstest!!!${NC}"
        fi
        python3 ${SCRIPT_DIR}/test_meta_json.py ${MOUNT} ${SUBDIR}
}

mount_iflags() {
    section_enabled iflags || return 0
    touch ${SUBDIR}/test_iflags
    python3 ${SCRIPT_DIR}/test_iflags.py ${SUBDIR}/test_iflags
}


mount_incr_readdir() {
    section_enabled incr_readdir || return 0
    date && echo "#### test incremental directory listing"
    # Page boundaries, offset continuations, concurrent same-handle listings and
    # mid-iteration mutations of the incremental readdir path.
    mkdir -p ${SUBDIR}/incr_readdir
    # the workdir is on the 3FS mount here, so every environment skip would be a
    # regression: --strict turns one into a failure instead of a green run
    python3 ${SCRIPT_DIR}/test_incremental_readdir.py ${SUBDIR}/incr_readdir --strict
    # enable_incremental_listdir is a daemon setting sampled per listing; this
    # run uses the default (true). The eager path is covered by running the same
    # section with the daemon override, which this runner already applies to
    # every mount:
    #   FUSE_DAEMON_CONFIG=--config.enable_incremental_listdir=false \
    #       bash tests/fuse/run.sh <binary> <test-dir> incr_readdir
    # It cannot be flipped on a live mount: the FUSE daemons register as clients,
    # not cluster nodes, so `admin_cli hot-update-config --node-type ...` has no
    # target for them.
}

run_mount_round() {
    mount_fuse_ci; mount_renameat2; mount_special_files; mount_read_after_write; mount_random_overwrite
    mount_random_rw; mount_read_before_close; mount_fuse_io; mount_usrbio_rs
    mount_high_level_io; mount_fio; mount_pjdfstest; mount_iflags; mount_incr_readdir
}

# Keep rounds 1/2 on BYPASS, then exercise online activation without repeating
# any mount suite. The short workload starts before the daemon and checks that
# metadata operations succeed in BYPASS, WRITE_ONLY and ACTIVE.
start_meta_cache_directory() {
    date && echo "### activate meta cache directory under metadata load"
    local ready=${CONFIG}/meta-cache-workload-ready
    local directory_log=${LOG}/meta-cache-directory.log
    : > "${directory_log}"
    timeout -k 5 120 python3 "${SCRIPT_DIR}/test_meta_cache_activation.py" \
        "${MOUNT1}/test/meta-cache-activation" "${MOUNT2}/test/meta-cache-activation" \
        "${directory_log}" "${ready}" \
        >"${LOG}/meta-cache-activation.log" 2>&1 &
    local workload_pid=$!
    local i
    for i in {1..30}; do
        [ -f "${ready}" ] && break
        if ! kill -0 "${workload_pid}" 2>/dev/null; then
            cat "${LOG}/meta-cache-activation.log"
            wait "${workload_pid}"
            return 1
        fi
        sleep 1
    done
    if [ ! -f "${ready}" ]; then
        echo "meta cache activation workload did not become ready"
        return 1
    fi

    LOG_FILE=${directory_log} PORT=0 \
        timeout -k 10 ${FUSE_TEST_TIMEOUT} ${BINARY}/meta_cache_directory_main \
        --app_cfg ${CONFIG}/meta_cache_directory_main_app.toml \
        --launcher_cfg ${CONFIG}/meta_cache_directory_main_launcher.toml \
        --cfg ${CONFIG}/meta_cache_directory_main.toml \
        >${LOG}/meta_cache_directory_main.stdout 2>${LOG}/meta_cache_directory_main.stderr &
    META_CACHE_DIRECTORY_PID=$!
    if ! wait "${workload_pid}"; then
        cat "${LOG}/meta-cache-activation.log"
        tail -80 "${directory_log}" "${LOG}/meta_cache_directory_main.stderr" || true
        return 1
    fi
    cat "${LOG}/meta-cache-activation.log"
    kill -0 "${META_CACHE_DIRECTORY_PID}"
}

for MOUNT in ${MOUNT1} ${MOUNT2} ${MOUNT3} ${MOUNT4}; do
    if [ "${MOUNT}" = "${MOUNT3}" ] && section_enabled meta_cache; then
        start_meta_cache_directory
    fi
    date && echo "### run test under ${MOUNT}"
    
    SUBDIR=${MOUNT}/test/$(random_64)
    mkdir -p ${SUBDIR}
    echo "use tmp dir ${SUBDIR}"


    # skip the round entirely when the selector names none of its sections
    _mount_round=false
    for _s in fuse_ci renameat2 special_files read_after_write random_overwrite random_rw \
              read_before_close fuse_io usrbio_rs high_level_io fio pjdfstest iflags incr_readdir; do
        section_enabled "$_s" && _mount_round=true
    done
    if ! $_mount_round; then continue; fi

    run_mount_round "${MOUNT}" "${SUBDIR}"
done

if section_enabled lazy_eof; then
    date && echo "### test lazy EOF through the Blob storage backend"
    # Ordinary files on both mounts use StorageClientBlobImpl. Exercise the
    # zero-payload tail probe with buffering both off (MOUNT1) and on (MOUNT2).
    for LAZY_WRITER in "${MOUNT1}" "${MOUNT2}"; do
        if [ "${LAZY_WRITER}" = "${MOUNT1}" ]; then
            LAZY_READER="${MOUNT2}"
            LAZY_DIR="test/lazy_eof_unbuffered"
        else
            LAZY_READER="${MOUNT1}"
            LAZY_DIR="test/lazy_eof_buffered"
        fi
        mkdir -p "${LAZY_WRITER}/${LAZY_DIR}"
        ${ADMIN_CLI} set-layout "${LAZY_DIR}" --chain-table-id 1 --stripe-size 3 --chunk-size 64KB
        python3 "${SCRIPT_DIR}/test_lazy_eof.py" "${LAZY_WRITER}" "${LAZY_READER}" "${LAZY_DIR}"
    done
fi  # lazy_eof

if section_enabled blob_dir; then
    date && echo "### test blob directory"
    # the gate on a blob_dir-disabled mount: the create ioctl answers ENOTSUP
    python3 ${SCRIPT_DIR}/test_blob_dir.py ${MOUNT2}/test/blob_dir --expect-disabled

    # MOUNT1 has run the generic suite with blob_dir enabled. Reuse it for the
    # blob-directory e2e suite and remount only MOUNT4 for the peer configuration.
    # MOUNT4 additionally drops allow_other: fuseMainLoop then passes no
    # default_permissions, the kernel checks nothing, and every blob operation on
    # it exercises the daemon-side checkBlobAcl fallback; only the
    # mounting user can access it, which is all these tests need.
    date && echo "### remount MOUNT4 as blob peer"
    fusermount3 -u "${MOUNT4}"
    sleep 1

    echo "redirect stdout to ${LOG}/fuse.4-blob.stdout, stderr to ${LOG}/fuse.4-blob.stderr"
    LOG_FILE=${LOG}/fuse.4-blob.log BLOB_DIR=1 BLOB_NOOP_SETATTR=false DYNAMIC_STRIPE=false READCACHE=false \
        timeout -k 10 ${FUSE_TEST_TIMEOUT} ${BINARY}/hf3fs_fuse_main \
        --launcher_cfg ${CONFIG}/hf3fs_fuse_main_launcher.toml \
        --launcher_config.mountpoint=${MOUNT4} \
        --config.iov_fd_register=true ${FUSE_DAEMON_CONFIG} \
        --launcher_config.allow_other=false \
        >${LOG}/fuse.4-blob.stdout 2>${LOG}/fuse.4-blob.stderr &

    wait_path ${MOUNT4}/test 90 || exit 1

    # Run the complete suite with both first-read policies; each invocation sets and
    # restores the policy on both mounts. Separate directories keep the runs isolated.
    # The producer uses the default noop_setattr=true in both runs.
    mkdir -p ${MOUNT1}/test/blob_dir ${MOUNT1}/test/blob_dir_revalidated
    mkdir -p "${MOUNT1}/test/blob_layout_probe"
    ${ADMIN_CLI} stat test/blob_layout_probe > "${LOG}/blob-progressive-parent.log"
    assert_stat_field Layout-StripeQuotaChunks 8 "${LOG}/blob-progressive-parent.log"
    assert_stat_field Layout-StripeGrowthFactor 4 "${LOG}/blob-progressive-parent.log"
    # Keep a dedicated blob leaf for an explicit metadata assertion; the full suite
    # below exercises its own inherited and explicitly configured blob directories.
    python3 - "${SCRIPT_DIR}" "${MOUNT1}/test/blob_layout_probe" <<'PY_BLOB'
import sys
sys.path.insert(0, sys.argv[1])
from test_blob_dir import create_blob_dir
create_blob_dir(sys.argv[2], "layout_inheritance_probe")
PY_BLOB
    ${ADMIN_CLI} stat test/blob_layout_probe/layout_inheritance_probe > "${LOG}/blob-inherited-layout.log"
    assert_stat_field Layout-StripeQuotaChunks 0 "${LOG}/blob-inherited-layout.log"
    assert_stat_field Layout-StripeGrowthFactor 0 "${LOG}/blob-inherited-layout.log"
    python3 ${SCRIPT_DIR}/test_blob_dir.py ${MOUNT1}/test/blob_dir --peer ${MOUNT4}/test/blob_dir --revalidate-on-first-read=false
    python3 ${SCRIPT_DIR}/test_blob_dir.py ${MOUNT1}/test/blob_dir_revalidated --peer ${MOUNT4}/test/blob_dir_revalidated --revalidate-on-first-read=true
    # batched blob IO through the `.hf3fs_usrbio` control file (skips without hf3fs_fuse.io)
    python3 ${SCRIPT_DIR}/test_blob_dir_usrbio.py ${MOUNT1}/test/blob_dir_usrbio
    # Check noop_setattr=false and the same permission-bit matrix on the mount without default_permissions
    # (MOUNT4): the daemon's checkBlobAcl fallback judges by uid/primary gid
    # The assertions must not differ from the kernel-checked mounts
    mkdir -p ${MOUNT4}/test/blob_dir_perm
    python3 ${SCRIPT_DIR}/test_blob_dir.py ${MOUNT4}/test/blob_dir_perm --perm-only --noop-setattr=false
    if section_enabled special_files; then
        # special files on the same mount without default_permissions: listed, never exposed
        mkdir -p ${MOUNT1}/test/special_unchecked
        python3 ${SCRIPT_DIR}/test_special_files.py ${MOUNT1}/test/special_unchecked --unchecked-peer ${MOUNT4}/test/special_unchecked
    fi
    # cross-mount gate semantics: the same blob dir browses as an empty
    # normal directory on a mount with blob_dir disabled, while the enabled mount
    # sees the committed witness blob
    test -n "$(ls ${MOUNT1}/test/blob_dir/keep)"
    test -d ${MOUNT2}/test/blob_dir/keep
    test -z "$(ls ${MOUNT2}/test/blob_dir/keep)"
    python3 ${SCRIPT_DIR}/test_blob_dir.py ${MOUNT2}/test/blob_dir --check-disabled-rmdir
    test "$(cat ${MOUNT1}/test/blob_dir/keep/witness)" = keep

    # Negotiated writeback cache must keep blob content/creation disabled even
    # with blob_dir.enable=true. Reuse the peer after its blob tests have finished.
    fusermount3 -u "${MOUNT4}"
    # This instance serves MOUNT4 for the rest of the run, so it keeps the
    # mount's iov_fd_register=true for the usrbio_fd_reg section.
    LOG_FILE=${LOG}/fuse.4-blob-writeback.log BLOB_DIR=1 BLOB_WRITEBACK=1 DYNAMIC_STRIPE=false READCACHE=false \
        timeout -k 10 ${FUSE_TEST_TIMEOUT} ${BINARY}/hf3fs_fuse_main \
        --launcher_cfg ${CONFIG}/hf3fs_fuse_main_launcher.toml \
        --launcher_config.mountpoint=${MOUNT4} \
        --config.iov_fd_register=true ${FUSE_DAEMON_CONFIG} \
        >${LOG}/fuse.4-blob-writeback.stdout 2>${LOG}/fuse.4-blob-writeback.stderr &
    wait_path ${MOUNT4}/test 90 || exit 1
    python3 ${SCRIPT_DIR}/test_blob_dir.py ${MOUNT4}/test/blob_dir --expect-disabled
    python3 ${SCRIPT_DIR}/test_blob_dir.py ${MOUNT4}/test/blob_dir --check-disabled-rmdir
    test -z "$(ls ${MOUNT4}/test/blob_dir/keep)"
    test "$(cat ${MOUNT1}/test/blob_dir/keep/witness)" = keep
fi  # blob_dir


if section_enabled meta_bench; then
    ${ADMIN_CLI} mkdir --perm 0755 meta_bench_normal
    ${ADMIN_CLI} mkdir --perm 0755 meta_bench_chain_allocation
    ${ADMIN_CLI} set-perm --iflags 0x00001000 meta_bench_chain_allocation

    for SUBDIR in test/meta_bench_normal test/meta_bench_chain_allocation; do
        date && echo "### test meta bench"
        echo "- create files"
        ${BINARY}/meta_bench                                \
            --cfg=${CONFIG}/meta_bench.toml                 \
            --config.logging="INFO"                         \
            --config.user="0"                               \
            --config.token="${TOKEN}"                       \
            --config.work_dir=${SUBDIR}                     \
            --config.operation="Create" &> ${LOG}/$(basename ${SUBDIR}).create.log
    
        echo "- stat files"
        files=$(find "${MOUNT1}/${SUBDIR}" -type f | wc -l)
        echo found $files files
        ${BINARY}/meta_bench                                \
            --cfg=${CONFIG}/meta_bench.toml                 \
            --config.logging="INFO"                         \
            --config.user="0"                               \
            --config.token="${TOKEN}"                       \
            --config.work_dir=${SUBDIR}                     \
            --config.operation="Stat"  &> ${LOG}/$(basename ${SUBDIR}).stat.log

        echo "- remove files"
        ${BINARY}/meta_bench                                \
            --cfg=${CONFIG}/meta_bench.toml                 \
            --config.logging="INFO"                         \
            --config.user="0"                               \
            --config.token="${TOKEN}"                       \
            --config.work_dir=${SUBDIR}                     \
            --config.operation="Remove" &> ${LOG}/$(basename ${SUBDIR}).remove.log
        files=$(find "${MOUNT1}/${SUBDIR}" -type f | wc -l)
        echo found $files files
    done
fi  # meta_bench


if section_enabled progressive_layout; then
    date && echo "### test progressive stripe layout"
    # Use W=3 within the test chain table to exercise a non-power-of-two final stage.
    for engine in false true; do
        ${ADMIN_CLI} hot-update-config --node-type META --string "server.meta.enable_new_chunk_engine=${engine}"
        PROGRESSIVE_DIR=test/progressive_layout_${engine}
        mkdir -p "${MOUNT1}/${PROGRESSIVE_DIR}"
        ${ADMIN_CLI} set-layout "${PROGRESSIVE_DIR}" --chain-table-id 1 --stripe-size 3 --chunk-size 64KB --stripe-quota-chunks 2 --stripe-growth-factor 2
        python3 "${SCRIPT_DIR}/test_progressive_layout.py" "${MOUNT1}/${PROGRESSIVE_DIR}" "${MOUNT2}/${PROGRESSIVE_DIR}"
        ${ADMIN_CLI} stat "${PROGRESSIVE_DIR}/progressive.bin" > "${LOG}/progressive-layout-${engine}.log"
        assert_stat_field Layout-StripeQuotaChunks 2 "${LOG}/progressive-layout-${engine}.log"
        assert_stat_field Layout-StripeGrowthFactor 2 "${LOG}/progressive-layout-${engine}.log"
        ${ADMIN_CLI} stat "${PROGRESSIVE_DIR}/progressive.bin" --no-display-layout --display-chain-list \
            --output "${LOG}/progressive-chains-${engine}.json" > "${LOG}/progressive-chains-${engine}.log"
        grep -q '^Layout-Chains[[:space:]]' "${LOG}/progressive-chains-${engine}.log"
        if grep -q '^Layout-StripeQuotaChunks[[:space:]]' "${LOG}/progressive-chains-${engine}.log"; then
            echo "--display-chain-list must not override --no-display-layout" >&2
            exit 1
        fi
        python3 - "${LOG}/progressive-chains-${engine}.json" <<'PY_CHAINS'
import json
import sys
with open(sys.argv[1]) as stream:
    result = json.load(stream)
assert "layout" not in result
assert len(result["chains"]) == 3
PY_CHAINS
    done

    date && echo "### test forced legacy directory under progressive filesystem default"
    FORCED_LEGACY_DIR=test/force_legacy_layout
    mkdir -p "${MOUNT1}/${FORCED_LEGACY_DIR}"
    ${ADMIN_CLI} set-layout "${FORCED_LEGACY_DIR}" --chain-table-id 1 --stripe-size 3 --chunk-size 64KB --force-disable-progressive-stripe
    mkdir -p "${MOUNT1}/${FORCED_LEGACY_DIR}/child"
    python3 "${SCRIPT_DIR}/test_progressive_layout.py" "${MOUNT1}/${FORCED_LEGACY_DIR}/child" "${MOUNT2}/${FORCED_LEGACY_DIR}/child"
    ${ADMIN_CLI} stat "${FORCED_LEGACY_DIR}/child" > "${LOG}/force-legacy-directory.log"
    assert_stat_field Layout-StripeQuotaChunks 255 "${LOG}/force-legacy-directory.log"
    assert_stat_field Layout-StripeGrowthFactor 255 "${LOG}/force-legacy-directory.log"
    ${ADMIN_CLI} stat "${FORCED_LEGACY_DIR}/child/progressive.bin" > "${LOG}/force-legacy-file.log"
    assert_stat_field Layout-StripeQuotaChunks 0 "${LOG}/force-legacy-file.log"
    assert_stat_field Layout-StripeGrowthFactor 0 "${LOG}/force-legacy-file.log"
    ${ADMIN_CLI} set-layout "${FORCED_LEGACY_DIR}/child" --stripe-quota-chunks 0 --stripe-growth-factor 0
    printf 'inherited progressive layout' > "${MOUNT1}/${FORCED_LEGACY_DIR}/child/inherited"
    ${ADMIN_CLI} stat "${FORCED_LEGACY_DIR}/child/inherited" > "${LOG}/restored-progressive-file.log"
    assert_stat_field Layout-StripeQuotaChunks 8 "${LOG}/restored-progressive-file.log"
    assert_stat_field Layout-StripeGrowthFactor 4 "${LOG}/restored-progressive-file.log"
fi  # progressive_layout


if section_enabled cross_mount; then
    date && echo "### test concurrent rw"
    mkdir -p ${MOUNT1}/test/concurrent_rw1 ${MOUNT2}/test/concurrent_rw1
    python3 ${SCRIPT_DIR}/concurrent_rw.py ${MOUNT1}/test/concurrent_rw1 ${MOUNT2}/test/concurrent_rw1

    mkdir -p ${MOUNT1}/test/concurrent_rw2 ${MOUNT2}/test/concurrent_rw2
    python3 ${SCRIPT_DIR}/concurrent_rw.py ${MOUNT2}/test/concurrent_rw2 ${MOUNT1}/test/concurrent_rw2

    date && echo "### test lock directory"
    mkdir -p ${MOUNT1}/test/test_dir_lock
    python3 ${SCRIPT_DIR}/lock_directory.py ${MOUNT1}/test/test_dir_lock ${MOUNT2}/test/test_dir_lock

    date && echo "### test set physical size"
    mkdir -p ${MOUNT1}/test/physical_size
    python3 ${SCRIPT_DIR}/test_physical_size.py ${MOUNT1}/test/physical_size

    date && echo "### test atime"
    mkdir -p ${MOUNT1}/test/test_atime ${MOUNT2}/test/test_atime
    python3 ${SCRIPT_DIR}/test_atime.py ${MOUNT1}/test/test_atime --mount2 ${MOUNT2}/test/test_atime

    # date && echo "### test client io during update chain table"
    # (head -n 1 ${CONFIG}/chain-table.csv && tail -n +2 ${CONFIG}/chain-table.csv | shuf) > ${CONFIG}/chain-table-2.csv
    # ${ADMIN_CLI} upload-chain-table 1 ${CONFIG}/chain-table-2.csv --desc replica-1-version-2
    # ${ADMIN_CLI} list-chain-tables
fi  # cross_mount


if section_enabled iovshare; then
    date && echo "### test usrbio iovshare across mounts"
    # One iov (shared-memory data buffer) registered on two different FUSE
    # mounts through hf3fs_iovshare: every mount keeps its own ior, the buffer
    # itself is the same shm. Each direction owns the iov on the first mount
    # and shares it to the second one.
    if [ -x "${BINARY}/test_iovshare" ]; then
        # test_iovshare canonicalises its file arguments, so the files must
        # exist before the first run; it truncates them itself afterwards.
        mkdir -p ${MOUNT1}/test/iovshare ${MOUNT2}/test/iovshare
        : > ${MOUNT1}/test/iovshare/a.bin
        : > ${MOUNT2}/test/iovshare/b.bin
        # the test binary and the usrbio library log each step, and the contract
        # checks provoke expected errors on purpose, so keep that output in a
        # per-case log and show it only when the case fails instead of flooding
        # the test log.
        run_iovshare_case() {
            local name="$1"
            shift
            local log="${TEST_DIR}/iovshare-${name}.log"
            if ${BINARY}/test_iovshare "$@" >"${log}" 2>&1; then
                echo "iovshare ${name}: PASS"
            else
                echo -e "${RED}iovshare test failed: ${name}${NC}"
                cat "${log}"
                exit 1
            fi
        }
        run_iovshare_case "a2b" ${MOUNT1}/test/iovshare/a.bin ${MOUNT2}/test/iovshare/b.bin
        run_iovshare_case "b2a" ${MOUNT2}/test/iovshare/b.bin ${MOUNT1}/test/iovshare/a.bin
        # cross-process lifecycle: the sharer child exits; its share registration
        # must be dropped without unlinking the owner's shm, so the owner can
        # share the same buffer again and keep doing IO
        run_iovshare_case "fork-lifecycle" ${MOUNT1}/test/iovshare/a.bin ${MOUNT2}/test/iovshare/b.bin --fork-lifecycle
        # the Python case creates its own owner iovec with iovcreate() and does
        # real cross-mount IO; output is small, so keep it in the test log.
        # The 3FS Python wheel may not be installed in every environment, so
        # probe both modules and skip (instead of failing) when unavailable.
        if python3 -c 'import hf3fs_py_fuse_io, hf3fs_fuse.io' >/dev/null 2>&1; then
            python3 ${SCRIPT_DIR}/iovshare.py ${MOUNT1}/test/iovshare ${MOUNT2}
        else
            echo "SKIP: python hf3fs_py_fuse_io/hf3fs_fuse.io not available, python iovshare test not run"
        fi
    else
        echo -e "${RED}#### test_iovshare not found, usrbio iovshare test cannot run!!!${NC}"
        exit 1
    fi
fi  # iovshare


if section_enabled usrbio_fd_reg; then
    date && echo "### test usrbio registration by file descriptor"
    # MOUNT3 and MOUNT4 run with iov_fd_register=true, MOUNT1 without. Like the
    # Python iovshare case, skip where the image has no 3FS Python wheel.
    if python3 -c 'import hf3fs_py_fuse_io, hf3fs_fuse.io' >/dev/null 2>&1; then
        mkdir -p ${MOUNT3}/test/usrbio_fd_reg
        python3 ${SCRIPT_DIR}/usrbio_fd_reg.py ${MOUNT3}/test/usrbio_fd_reg ${MOUNT4} ${MOUNT1} || exit 1
        # the daemon logs the protocol of every io ring registration
        echo "fuse.3 io ring registrations: $(grep -c 'through fd' ${LOG}/fuse.3.log) by fd" \
            "($(grep -c 'shared doorbell' ${LOG}/fuse.3.log) on a shared doorbell)," \
            "$(grep -c 'through shm path' ${LOG}/fuse.3.log) by shm path," \
            "$(grep -c 'fd registration of iov .* rejected' ${LOG}/fuse.3.log) fd registrations rejected"
    else
        echo "SKIP: python hf3fs_py_fuse_io/hf3fs_fuse.io not available, usrbio_fd_reg test not run"
    fi
fi  # usrbio_fd_reg


if section_enabled usrbio_access; then
    date && echo "### test usrbio access check"
    # MOUNT3 runs with usrbio_enforce_access=true, MOUNT1 with it false.
    if python3 -c 'import hf3fs_fuse.io' >/dev/null 2>&1; then
        mkdir -p ${MOUNT3}/test/usrbio_access
        python3 ${SCRIPT_DIR}/usrbio_access.py ${MOUNT3}/test/usrbio_access ${MOUNT1} || exit 1
        echo "unauthorized usrbio IOs logged: fuse.3 $(grep -c 'usrbio ring .* of uid' ${LOG}/fuse.3.log)," \
            "fuse.1 $(grep -c 'usrbio ring .* of uid' ${LOG}/fuse.1.log)"
    else
        echo "SKIP: python hf3fs_fuse.io not available, usrbio_access test not run"
    fi
fi  # usrbio_access


if section_enabled timestamps; then
    date && echo "### test timestamps"
    # The POSIX subset on a local file system first, as an oracle for the test itself.
    (
        TIMESTAMPS_ORACLE="$(mktemp -d)"
        trap 'rm -rf "${TIMESTAMPS_ORACLE:?}"' EXIT
        python3 "${SCRIPT_DIR}/test_timestamps.py" "${TIMESTAMPS_ORACLE}"
    )
    # meta runs with the default dir_time_granularity (0, parent times off).
    mkdir -p "${MOUNT1}/test/test_timestamps"
    python3 "${SCRIPT_DIR}/test_timestamps.py" "${MOUNT1}/test/test_timestamps" --3fs --dir-time-granularity 0
fi  # timestamps


if section_enabled read_hole_zerofill; then
    date && echo "### test read hole zerofill"
    # The POSIX subset on a local file system first, as an oracle for the test itself.
    (
        ZEROFILL_ORACLE="$(mktemp -d)"
        trap 'rm -rf "${ZEROFILL_ORACLE:?}"' EXIT
        python3 "${SCRIPT_DIR}/test_read_hole_zerofill.py" "${ZEROFILL_ORACLE}" --peer "${ZEROFILL_ORACLE}"
    )
    ZEROFILL_DIR=test/read_hole_zerofill
    mkdir -p "${MOUNT1}/${ZEROFILL_DIR}"
    # Small chunks keep files of a few chunks cheap.
    ${ADMIN_CLI} set-layout "${ZEROFILL_DIR}" --chain-table-id 1 --stripe-size 3 --chunk-size 64KB
    date && echo "### test admin fill-zero"
    FILL_ZERO_FILE="${ZEROFILL_DIR}/admin_fill_zero"
    if ${ADMIN_CLI} fill-zero --dry-run "${FILL_ZERO_FILE}"; then
        echo "fill-zero --dry-run succeeded on a missing file"
        exit 1
    fi
    test ! -e "${MOUNT1}/${FILL_ZERO_FILE}"
    truncate -s 256K "${MOUNT1}/${FILL_ZERO_FILE}"
    # storage_main.toml rejects writes, but not reads, from clients that do not use the Blob backend.
    if ${BINARY}/admin_cli --cfg ${CONFIG}/admin_cli.toml --config.storage_client.implementation_type=RPC -- \
        fill-zero "${FILL_ZERO_FILE}" > "${LOG}/fill-zero-rejected.log" 2>&1; then
        echo "fill-zero succeeded although storage rejected the writes"
        exit 1
    fi
    grep "InvalidArg" "${LOG}/fill-zero-rejected.log"
    ${ADMIN_CLI} fill-zero "${FILL_ZERO_FILE}"
    ${ADMIN_CLI} fill-zero --dry-run "${FILL_ZERO_FILE}" > "${LOG}/fill-zero-dry-run.log"
    if grep "find hole" "${LOG}/fill-zero-dry-run.log"; then
        exit 1
    fi
    # Two mounts with read_hole_zerofill: buffered writes and the page cache on the
    # first, unbuffered writes and FOPEN_DIRECT_IO opens on the second. Each one
    # writes, and the other opens the files after the writer's fsync or close.
    mkdir -p ${TEST_DIR}/zerofill-mnt1 ${TEST_DIR}/zerofill-mnt2
    ZEROFILL_MOUNT1=`realpath ${TEST_DIR}/zerofill-mnt1`
    ZEROFILL_MOUNT2=`realpath ${TEST_DIR}/zerofill-mnt2`
    ZEROFILL_MOUNTS="${ZEROFILL_MOUNT1} ${ZEROFILL_MOUNT2}"
    # Small punch hole rounds on the second mount, so test_punch_hole.py covers several
    # rounds with a few dozen chunks regardless of the default.
    PUNCH_HOLE_BATCH_CHUNKS=8
    LOG_FILE=${LOG}/fuse.zerofill-1.log ENABLE_WRITE_BUFFER=1 DYNAMIC_STRIPE=false READCACHE=true \
        timeout -k 10 ${FUSE_TEST_TIMEOUT} ${BINARY}/hf3fs_fuse_main \
        --launcher_cfg ${CONFIG}/hf3fs_fuse_main_launcher.toml \
        --launcher_config.mountpoint=${ZEROFILL_MOUNT1} \
        --config.read_hole_zerofill=true ${FUSE_DAEMON_CONFIG} \
        >${LOG}/fuse.zerofill-1.stdout 2>${LOG}/fuse.zerofill-1.stderr &
    LOG_FILE=${LOG}/fuse.zerofill-2.log DYNAMIC_STRIPE=false READCACHE=false \
        timeout -k 10 ${FUSE_TEST_TIMEOUT} ${BINARY}/hf3fs_fuse_main \
        --launcher_cfg ${CONFIG}/hf3fs_fuse_main_launcher.toml \
        --launcher_config.mountpoint=${ZEROFILL_MOUNT2} \
        --config.read_hole_zerofill=true --config.punch_hole_batch_chunks=${PUNCH_HOLE_BATCH_CHUNKS} ${FUSE_DAEMON_CONFIG} \
        >${LOG}/fuse.zerofill-2.stdout 2>${LOG}/fuse.zerofill-2.stderr &
    wait_path ${ZEROFILL_MOUNT1}/test 180 || exit 1
    wait_path ${ZEROFILL_MOUNT2}/test 180 || exit 1
    # attr_timeout comes from config/hf3fs_fuse_main.toml.
    python3 "${SCRIPT_DIR}/test_read_hole_zerofill.py" "${ZEROFILL_MOUNT1}/${ZEROFILL_DIR}" --3fs --page-cache \
        --peer "${ZEROFILL_MOUNT2}/${ZEROFILL_DIR}" --attr-timeout 2
    python3 "${SCRIPT_DIR}/test_read_hole_zerofill.py" "${ZEROFILL_MOUNT2}/${ZEROFILL_DIR}" --3fs \
        --peer "${ZEROFILL_MOUNT1}/${ZEROFILL_DIR}" --peer-page-cache --attr-timeout 2
    date && echo "### test punch hole"
    # The direct-IO zerofill mount reads punched chunks as zeros.
    python3 "${SCRIPT_DIR}/test_punch_hole.py" "${ZEROFILL_MOUNT2}/${ZEROFILL_DIR}/punch_hole" \
        --batch-chunks ${PUNCH_HOLE_BATCH_CHUNKS}
    fusermount3 -u "${ZEROFILL_MOUNT1}"
    fusermount3 -u "${ZEROFILL_MOUNT2}"
    ZEROFILL_MOUNTS=""
fi  # read_hole_zerofill


# The directory must remain alive throughout the enabled half of the suite.
if section_enabled meta_cache; then
    kill -0 "${META_CACHE_DIRECTORY_PID}"
    python3 "${SCRIPT_DIR}/test_meta_cache_activation.py" --check-active "${LOG}/meta-cache-directory.log"
    # A successful fallback must not hide an invalidation bug from this suite.
    python3 - "${LOG}" <<'PY_AUDIT'
from pathlib import Path
import sys

logs = sorted(Path(sys.argv[1]).glob("meta-[0-9]*.log"))
assert logs, "no Meta logs available for the audit check"
for log in logs:
    content = log.read_text(errors="replace")
    assert "Meta cache audit mismatch" not in content, f"cache audit failed: {log}"
    assert "Meta cache list audit mismatch" not in content, f"list audit failed: {log}"
PY_AUDIT
fi

if [[ -n "$thread_cpu_bench" ]]; then
    date && echo "### compare FUSE direct reads with per-thread CPU reporting off/on"
    bench_dir=$(mktemp -d "${MOUNT1}/test/thread-cpu-bench.XXXXXXXX")
    dd if=/dev/urandom of="$bench_dir/data" bs=1M count=64 oflag=direct conv=fsync status=none
    cpu_sample='common\.thread\.cpu_usage: [1-9][0-9]*'
    for mode in off on; do
        if [[ $mode == on ]]; then
            # The session fetches the new template on renewal. Only MOUNT1 renders its benchmark block.
            sed 's/^report_thread_cpu_usage = false$/report_thread_cpu_usage = true/' \
                "${CONFIG}/hf3fs_fuse_main.toml" > "${CONFIG}/thread-cpu-on.toml"
            ${ADMIN_CLI} set-config --type FUSE --file "${CONFIG}/thread-cpu-on.toml" --desc thread-cpu-bench-on
            for _ in {1..60}; do
                grep -q 'Update config succeeded.*desc: thread-cpu-bench-on' "${LOG}/fuse.1.log" && break
                sleep 1
            done
            grep -q 'Update config succeeded.*desc: thread-cpu-bench-on' "${LOG}/fuse.1.log"
        fi
        "$FIO_BINARY" --name=thread-cpu-read --filename="$bench_dir/data" --size=64M --readonly \
            --ioengine=psync --rw=randread --bs=4k --direct=1 --numjobs=4 --group_reporting \
            --randseed=1847 --time_based --ramp_time=3 --runtime=15 --output-format=json \
            --output="${LOG}/thread-cpu-${mode}.json"
        if [[ $mode == off ]] && grep -Eq "$cpu_sample" "${LOG}/fuse.1.log"; then
            echo "unexpected CPU samples in baseline" >&2
            exit 1
        fi
    done
    grep -Em1 "$cpu_sample" "${LOG}/fuse.1.log"
    ${ADMIN_CLI} set-config --type FUSE --file "${CONFIG}/hf3fs_fuse_main.toml" --desc thread-cpu-bench-restore
    python3 - "$LOG" <<'PY_FIO'
import json
from pathlib import Path
import sys

for mode in ('off', 'on'):
    job = json.loads((Path(sys.argv[1]) / f'thread-cpu-{mode}.json').read_text())['jobs'][0]
    read = job['read']
    assert job['error'] == 0 and read['total_ios'] > 0, job
    p99_us = read['clat_ns']['percentile']['99.000000'] / 1000
    print(f'thread_cpu={mode} read_iops={read["iops"]:.1f} clat_p99_us={p99_us:.1f}')
PY_FIO
fi

# FUSE_KEEPALIVE=1 keeps the cluster and mounts up after every selected section
# has run, for measuring against this exact cluster; send TERM/INT to this shell
# to tear down (the trap routes the signal through exit so cleanup runs).
if [ "${FUSE_KEEPALIVE}" = "1" ]; then
    echo "FUSE_KEEPALIVE: sections done, cluster stays up; send TERM/INT to this shell to tear down ($(date))"
    trap "exit 0" TERM INT
    # background + wait so a signal is handled without waiting for the sleep
    while true; do sleep 30 & wait $!; done
fi

# Ordered teardown, for every selection: unmount all mounts, then stop the
# daemons in reverse start order. The EXIT trap is only the fallback, for a run
# that fails before reaching this block.
echo "unmount fuse and stop all servers"
fusermount3 -u "${MOUNT1}"
fusermount3 -u "${MOUNT2}"
fusermount3 -u "${MOUNT3}"
fusermount3 -u "${MOUNT4}"

# Stop a background process and wait for it to exit.
kill_and_wait() {
    local pid="$1"
    local cmd_name="$2"
    # Check whether the process is still running.
    if ps -p "$pid" > /dev/null; then
        # The process may exit after ps. Ignore that race under set -e.
        kill "$pid" 2>/dev/null || true
        echo "Sent kill signal to process $cmd_name with PID $pid"
        # Poll until the process exits or the timeout expires.
        for i in {1..10}; do
            sleep 1 && echo -n .
            if ! ps -p "$pid" > /dev/null; then
                echo ""
                echo "Process $cmd_name with PID $pid has exited."
                return 0
            fi
        done
        echo ""
        # Force termination if the process is still running.
        echo -e "\e[31mError: Process $cmd_name with PID $pid did not exit after 5 seconds.\e[0m"
        kill -9 "$pid" 2>/dev/null || true
    else
        echo "No process with PID $pid found."
        return 0
    fi
}

# Collect the PIDs and command names of background jobs.
jobs_array=()
while read -r pid cmd; do
    jobs_array+=("$pid $cmd") 
done < <(jobs -l | awk '{print $2, $3, $4, $5, $6, $7, $8, $9, $10}')

# Stop jobs in reverse startup order.
for (( idx=${#jobs_array[@]}-1 ; idx>=0 ; idx-- )); do
    job_info=(${jobs_array[idx]})
    pid=${job_info[0]}
    cmd_name=${job_info[@]:1}
    kill_and_wait "$pid" "$cmd_name"
done
