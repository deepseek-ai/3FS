#!/bin/bash
# Standalone concurrent large-directory listing test.
#
# Brings up its own fdb/mgmtd/meta/storage/ec-worker cluster plus one FUSE
# client, builds large directories and measures paged vs eager listings on them.
# The startup sequence is a trimmed copy of tests/fuse/run.sh (one mount instead
# of four, test sections dropped); run.sh stays the source of truth for how the
# cluster is brought up, so mirror any change to it here.
#
#   INCR=true|false   daemon config enable_incremental_listdir (default true)
#   PAR=true|false    daemon config enable_parallel_dirops (default false). It is
#                    startup-only, so it must be passed at launch. Without it the
#                    kernel serializes lookup/readdir within one directory and the
#                    same-dir N-handle numbers measure kernel queueing, not daemon
#                    concurrency.
#   N=<entries>       entries per large dir      (default 200000)
#   DIRS=<count>      how many large dirs        (default 2)
#   TH=<threads>      concurrent list threads    (default 16)
#   KEEP=1            keep the cluster up and wait, for manual probing
#
#   bash tests/fuse/concurrent_listdir_test.sh <binary-dir> <test-dir> [log-dir]
#
# All state lives under <test-dir>; the cluster is torn down on exit.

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

function wait_path {
    local file_path="$1"
    local timeout=$2
    local interval=1  # Check interval in seconds
    local elapsed_time=0

    # Wait until the file exists or timeout is reached
    while [ ! -d "$file_path" ] && [ $elapsed_time -lt $timeout ]; do
        sleep $interval
        elapsed_time=$((elapsed_time + interval))
    done
    
    if ! [ -d "$file_path" ]; then
        echo "Path '$file_path' not found within $timeout seconds."
        exit 1
    fi
}

function random_64 {
    local random_number=$(od -An -N8 -tu8 /dev/urandom | awk '{print $1}')
    echo "$random_number"
}

if (($# < 2)); then
    echo "${0} <binary-dir> <test-dir> [log-dir]"
    echo ""
    echo "Brings up its own cluster, builds large directories, then lists them from"
    echo "N distinct dir handles concurrently and checks the results."
    echo ""
    echo "  INCR=true|false   enable_incremental_listdir (default true)"
    echo "  PAR=true|false    enable_parallel_dirops (default false, startup-only)"
    echo "  N=<entries>       entries per large dir         (default 200000)"
    echo "  DIRS=<count>      how many large dirs           (default 2)"
    echo "  TH=<threads>      concurrent list threads       (default 16)"
    echo "  KEEP=1            keep the cluster up and wait, for manual probing"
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


set -e
fusermount3 -V

function cleanup {
    rv=$?
    echo exit with ${rv}
    fusermount3 -u "${MOUNT1}" || true
    fusermount3 -u "${MOUNT2}" || true
    fusermount3 -u "${MOUNT3}" || true
    fusermount3 -u "${MOUNT4}" || true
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

# cleanup is the only teardown path, so keep it armed even when KEEP=1: a
# killed shell must still stop the daemons and unmount
trap "cleanup" EXIT
set -euo pipefail

DATA=${TEST_DIR}/data
CONFIG=${TEST_DIR}/config
DEFAULT_LOG=${TEST_DIR}/log
LOG=${LOG_DIR:=${DEFAULT_LOG}}
MOUNT1=$(realpath -m -- "${TEST_DIR}/mnt1")
MOUNT2=$(realpath -m -- "${TEST_DIR}/mnt2")
MOUNT3=$(realpath -m -- "${TEST_DIR}/mnt3")
MOUNT4=$(realpath -m -- "${TEST_DIR}/mnt4")

export FUSE_TEST_TIMEOUT="${FUSE_TEST_TIMEOUT:-3600}"

SCRIPT_DIR=$(dirname "$0")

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
BENCH="${SCRIPT_DIR}/large_listdir_bench.py"
check_exists "${TEST_DIR}"
check_exists "${BINARY}"
check_exists "${BINARY}/mgmtd_main"
check_exists "${BINARY}/meta_main"
check_exists "${BINARY}/storage_main"
check_exists "${BINARY}/hf3fs_fuse_main"
check_exists "${BINARY}/ec_worker_main"
check_exists "${BINARY}/admin_cli"
check_exists "${FDB}"
check_exists "${FDBCLI}"
check_exists "${BENCH}"

rm -rf -- \
    "${DATA}" \
    "${CONFIG}" \
    "${DEFAULT_LOG}" \
    "${MOUNT1}" \
    "${MOUNT2}" \
    "${MOUNT3}" \
    "${MOUNT4}"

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

echo "create test user"
if [ $UID -ne 0 ]; then
    ${ADMIN_CLI} user-add ${UID} test
fi
${ADMIN_CLI} user-list
${ADMIN_CLI} mkdir --perm 0755 test
${ADMIN_CLI} set-perm --uid ${UID} --gid ${UID} test

# --------------------------------------------------------------------------
# Client mount + concurrent large-directory listing benchmark
# --------------------------------------------------------------------------
INCR="${INCR:-true}"
PAR="${PAR:-false}"
N="${N:-200000}"
DIRS="${DIRS:-2}"
TH="${TH:-16}"
KEEP="${KEEP:-0}"

BENCH="${SCRIPT_DIR}/large_listdir_bench.py"
if [ ! -f "${BENCH}" ]; then
    echo -e "${RED}large_listdir_bench.py not found next to this script${NC}"
    exit 1
fi

echo "### start fuse (enable_incremental_listdir=${INCR} enable_parallel_dirops=${PAR})"
LOG_FILE=${LOG}/fuse.1.log BLOB_DIR=1 \
    DYNAMIC_STRIPE=true READCACHE=false \
    timeout -k 10 ${FUSE_TEST_TIMEOUT} ${BINARY}/hf3fs_fuse_main \
    --launcher_cfg ${CONFIG}/hf3fs_fuse_main_launcher.toml \
    --launcher_config.mountpoint=${MOUNT1} \
    --config.async_fuse_executor_shards=2 \
    --config.enable_incremental_listdir=${INCR} \
    --config.enable_parallel_dirops=${PAR} \
    >${LOG}/fuse.1.stdout 2>${LOG}/fuse.1.stderr &

wait_path ${MOUNT1}/test 60

echo "### mounted ${MOUNT1} $(date +%H:%M:%S)"

mkdir -p ${MOUNT1}/test/biglist
echo "### benchmark incremental=${INCR} dirs=${DIRS} x ${N} entries, ${TH} threads"
python3 "${BENCH}" ${MOUNT1}/test/biglist --count ${N} --dirs ${DIRS} --threads ${TH} \
    --label "incr=${INCR},par=${PAR}" 2>&1
BENCH_EXIT=$?

# KEEP=1 keeps the cluster up after the benchmark has run, for manual probing;
# the wait must come after the benchmark, not before it.
if [ "${KEEP}" = "1" ]; then
    echo "KEEP=1: benchmark done, cluster and mount stay up; send TERM/INT to this shell to tear down"
    trap "exit 0" TERM INT
    while true; do sleep 30 & wait $!; done
fi
echo "### done $(date +%H:%M:%S) bench_exit=${BENCH_EXIT}"
exit ${BENCH_EXIT}
