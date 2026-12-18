#!/bin/bash
set -euo pipefail

_FDB_LOOPBACK_CREATED_DIR=""
function cleanup {
    rv=$?
    jobs -p | xargs -r kill || true
    if [ -n "${_FDB_LOOPBACK_CREATED_DIR}" ] && [ -d "${_FDB_LOOPBACK_CREATED_DIR}" ]; then
        rm -rf -- "${_FDB_LOOPBACK_CREATED_DIR}"
    fi
    exit $rv
}
trap "cleanup" EXIT

if (( $# == 0 )) ; then
    echo "FDB_PATH=<fdb-binary-path> FDB_PORT=<fdb-port> FDB_CLUSTER_SIZE=<n> ${0} <data> <cmd>"
    exit 1
fi

DATA_DIR=${1}
COMMAND=${2:-}

if [ -z "${DATA_DIR}" ]; then
    echo "DATA_DIR must not be empty" >&2
    exit 1
fi

RESOLVED_DATA_DIR=$(realpath -m -- "${DATA_DIR}")
if [ "${RESOLVED_DATA_DIR}" = "/" ]; then
    echo "DATA_DIR must not resolve to '/'" >&2
    exit 1
fi

echo "${DATA_DIR}" "${COMMAND}"

FDB_PORT=${FDB_PORT:-8000}
FDB_CLUSTER_SIZE=${FDB_CLUSTER_SIZE:-1}

echo "${FDB_PORT}" "${FDB_CLUSTER_SIZE}"

if [ -z "${FDB_PATH:-}" ]; then
    FDB=$(which fdbserver)
    FDBCLI=$(which fdbcli)
else
    FDB="${FDB_PATH}/fdbserver"
    FDBCLI="${FDB_PATH}/fdbcli"
fi

echo "fdbserver: ${FDB}"
echo "fdbclient: ${FDBCLI}"

mkdir -p -- "${DATA_DIR}"
WORK_DIR=$(mktemp -d "${DATA_DIR}/fdb-loopback.XXXXXX")
_FDB_LOOPBACK_CREATED_DIR="${WORK_DIR}"

CLUSTER_FILE="test${FDB_PORT}:testdb${FDB_PORT}@127.0.0.1:${FDB_PORT}"
CLUSTER="${WORK_DIR}/fdb.cluster"
echo "${CLUSTER_FILE}" > "${CLUSTER}"
echo "Starting Cluster: ${CLUSTER_FILE}"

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

declare -a FDB_PIDS=()
declare -a FDB_PORTS=()

function assert_fdbservers_alive {
    local idx pid port status
    for idx in "${!FDB_PIDS[@]}"; do
        pid="${FDB_PIDS[${idx}]}"
        port="${FDB_PORTS[${idx}]}"
        if ! is_pid_alive "${pid}"; then
            status=0
            wait "${pid}" 2>/dev/null || status=$?
            echo "fdbserver (pid=${pid}, port=${port}) exited prematurely with status ${status}" >&2
            return 1
        fi
    done
    return 0
}

function run_fdbcli {
    local cmd="$1"
    local timeout_sec="${FDB_START_TIMEOUT:-20}"
    local out_file="${WORK_DIR}/fdbcli.out"
    local cli_pid elapsed=0 status=0

    "${CLI[@]}" "${cmd}" >"${out_file}" 2>&1 &
    cli_pid=$!
    while is_pid_alive "${cli_pid}"; do
        if ! assert_fdbservers_alive; then
            kill "${cli_pid}" 2>/dev/null || true
            wait "${cli_pid}" 2>/dev/null || true
            cat "${out_file}" >&2 || true
            return 1
        fi
        if (( elapsed >= timeout_sec * 5 )); then
            kill "${cli_pid}" 2>/dev/null || true
            wait "${cli_pid}" 2>/dev/null || true
            echo "fdbcli timed out after ${timeout_sec}s running: ${cmd}" >&2
            cat "${out_file}" >&2 || true
            return 1
        fi
        sleep 0.2
        elapsed=$((elapsed + 1))
    done
    wait "${cli_pid}" || status=$?
    cat "${out_file}"
    return "${status}"
}

for j in $(seq 1 "${FDB_CLUSTER_SIZE}"); do
    PORT=$((FDB_PORT + j - 1))
    LOG="${WORK_DIR}/${j}/log"
    DATA="${WORK_DIR}/${j}/data"
    mkdir -p -- "${LOG}" "${DATA}"
    "${FDB}" -p "auto:${PORT}" -d "${DATA}" -L "${LOG}" -C "${CLUSTER}" &
    FDB_PIDS+=($!)
    FDB_PORTS+=("${PORT}")
done

CLI=("${FDBCLI}" -C "${CLUSTER}" --exec)
for _ in $(seq 1 25); do
    assert_fdbservers_alive
    sleep 0.2
done
run_fdbcli "configure new memory single"
for _ in $(seq 1 25); do
    assert_fdbservers_alive
    sleep 0.2
done
echo "Check Foundationdb status:"
run_fdbcli "status"

echo ""
echo "Run test:"
FDB_CLUSTER_FILE=$(realpath -- "${CLUSTER}")
echo "export FDB_UNITTEST_CLUSTER=${FDB_CLUSTER_FILE}"
export FDB_UNITTEST_CLUSTER="${FDB_CLUSTER_FILE}"

if [ -z "${COMMAND}" ]; then
    while read -p "> " -r command; do
        echo Executing command: "${command}"
        eval "${command}"
    done
else
    echo Executing command: "${COMMAND}"
    eval "${COMMAND}"
fi
