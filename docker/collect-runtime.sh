#!/usr/bin/env bash
# Collect runtime binaries, libraries, and config templates for 3FS components
# from a CMake build directory into a standalone runtime directory.
#
# Usage:
#   docker/collect-runtime.sh --output DIR [options] [component ...]
#
# Options:
#   --build-dir DIR   CMake build directory (default: build)
#   --output DIR      Output runtime directory (required)
#   --keep-debug      Preserve debug sections in collected binaries and jemalloc
#   --help            Show this help
#
# Components (all collected by default):
#   admin-cli ec-worker fuse gc-worker meta meta-cache-directory
#   mgmtd monitor-collector storage trash-cleaner trash-cli webui

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

ALL_COMPONENTS=(
  admin-cli
  ec-worker
  fuse
  gc-worker
  meta
  meta-cache-directory
  mgmtd
  monitor-collector
  storage
  trash-cleaner
  trash-cli
  webui
)

BUILD_DIR="build"
OUTPUT_DIR=""
KEEP_DEBUG=0

usage() {
  sed -n '2,/^$/p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

require_arg() {
  if (($# < 2)) || [[ -z "$2" ]]; then
    echo "Missing value for $1" >&2
    usage >&2
    exit 2
  fi
}

while (($#)); do
  case "$1" in
    --build-dir) require_arg "$@"; BUILD_DIR="$2"; shift 2 ;;
    --output) require_arg "$@"; OUTPUT_DIR="$2"; shift 2 ;;
    --keep-debug) KEEP_DEBUG=1; shift ;;
    --help|-h) usage; exit 0 ;;
    --) shift; break ;;
    -*) echo "Unknown option: $1" >&2; usage >&2; exit 2 ;;
    *) break ;;
  esac
done

components=("$@")
if (( ! ${#components[@]} )); then
  components=("${ALL_COMPONENTS[@]}")
fi

for c in "${components[@]}"; do
  case "$c" in
    admin-cli|ec-worker|fuse|gc-worker|meta|meta-cache-directory|\
    mgmtd|monitor-collector|storage|trash-cleaner|trash-cli|webui) ;;
    *) echo "Unknown component: $c" >&2; exit 2 ;;
  esac
done

if [[ -z "$OUTPUT_DIR" ]]; then
  echo "Missing required option: --output DIR" >&2
  usage >&2
  exit 2
fi

if [[ ! -d "$BUILD_DIR" ]]; then
  echo "Build directory not found: $BUILD_DIR" >&2
  exit 1
fi

mkdir -p "$OUTPUT_DIR"
output_dir="$(cd "$OUTPUT_DIR" && pwd)"
build_dir="$(cd "$BUILD_DIR" && pwd)"
if [[ "$output_dir" -ef "$build_dir" || "$output_dir/bin" -ef "$build_dir/bin" ]]; then
  echo "Use an output directory separate from the build tree" >&2
  exit 2
fi

# Strip only installed copies, even if the caller normally installs symlinks.
unset CMAKE_INSTALL_MODE

JEMALLOC_DONE=0
FDB_DONE=0

strip_file() {
  local rel=$1
  if (( KEEP_DEBUG )); then
    return 0
  fi
  if [[ -L "$output_dir/$rel" || "$output_dir/$rel" -ef "$build_dir/$rel" ]]; then
    echo "Refusing to strip a linked build artifact: $output_dir/$rel" >&2
    exit 1
  fi
  "${STRIP:-strip}" --strip-debug "$output_dir/$rel"
}

finish_bins() {
  local rel
  for rel in "$@"; do
    if [[ ! -x "$output_dir/$rel" ]]; then
      echo "Missing executable: $output_dir/$rel" >&2
      exit 1
    fi
    strip_file "$rel"
  done
}

copy_configs() {
  local cfg
  mkdir -p "$output_dir/configs"
  for cfg in "$@"; do
    cp "$REPO_DIR/configs/$cfg" "$output_dir/configs/$cfg"
  done
}

install_jemalloc() {
  (( JEMALLOC_DONE )) && return 0
  cmake --install "$build_dir" --prefix "$output_dir" --component hf3fs_jemalloc
  if [[ ! -f "$output_dir/lib/libjemalloc.so.2" ]]; then
    echo "Missing library: $output_dir/lib/libjemalloc.so.2" >&2
    exit 1
  fi
  strip_file lib/libjemalloc.so.2
  JEMALLOC_DONE=1
}

install_fdb() {
  (( FDB_DONE )) && return 0
  cmake --install "$build_dir" --prefix "$output_dir" --component hf3fs_fdb
  if [[ ! -f "$output_dir/lib/libfdb_c.so" ]]; then
    echo "Missing library: $output_dir/lib/libfdb_c.so" >&2
    exit 1
  fi
  FDB_DONE=1
}

for component in "${components[@]}"; do
  case "$component" in
    admin-cli)
      cmake --install "$build_dir" --prefix "$output_dir" --component hf3fs_admin-cli
      install_jemalloc
      install_fdb
      copy_configs admin_cli.toml
      finish_bins bin/admin_cli
      ;;
    ec-worker)
      cmake --install "$build_dir" --prefix "$output_dir" --component hf3fs_ec-worker
      install_fdb
      copy_configs ec_worker_main.toml ec_worker_main_app.toml ec_worker_main_launcher.toml
      finish_bins bin/ec_worker_main
      ;;
    fuse)
      cmake --install "$build_dir" --prefix "$output_dir" --component hf3fs_fuse
      install_jemalloc
      copy_configs hf3fs_fuse_main.toml hf3fs_fuse_main_app.toml hf3fs_fuse_main_launcher.toml
      finish_bins bin/hf3fs_fuse_main bin/hf3fs_fuse_ro_main bin/fusermount3
      ;;
    gc-worker)
      cmake --install "$build_dir" --prefix "$output_dir" --component hf3fs_gc-worker
      install_jemalloc
      copy_configs gc_worker_main.toml gc_worker_main_app.toml gc_worker_main_launcher.toml
      finish_bins bin/gc_worker_main
      ;;
    meta)
      cmake --install "$build_dir" --prefix "$output_dir" --component hf3fs_meta
      install_jemalloc
      install_fdb
      copy_configs meta_main.toml meta_main_app.toml meta_main_launcher.toml
      finish_bins bin/meta_main
      ;;
    meta-cache-directory)
      cmake --install "$build_dir" --prefix "$output_dir" --component hf3fs_meta-cache-directory
      install_jemalloc
      install_fdb
      copy_configs meta_cache_directory_main.toml meta_cache_directory_main_app.toml meta_cache_directory_main_launcher.toml
      finish_bins bin/meta_cache_directory_main
      ;;
    mgmtd)
      cmake --install "$build_dir" --prefix "$output_dir" --component hf3fs_mgmtd
      install_jemalloc
      install_fdb
      copy_configs mgmtd_main.toml mgmtd_main_app.toml mgmtd_main_launcher.toml
      finish_bins bin/mgmtd_main
      ;;
    monitor-collector)
      cmake --install "$build_dir" --prefix "$output_dir" --component hf3fs_monitor-collector
      copy_configs monitor_collector_main.toml
      finish_bins bin/monitor_collector_main
      ;;
    storage)
      cmake --install "$build_dir" --prefix "$output_dir" --component hf3fs_storage
      install_jemalloc
      copy_configs storage_main.toml storage_main_app.toml storage_main_launcher.toml
      finish_bins bin/storage_main
      ;;
    trash-cleaner)
      cmake --install "$build_dir" --prefix "$output_dir" --component hf3fs_trash-cleaner
      finish_bins bin/trash_cleaner
      ;;
    trash-cli)
      cmake --install "$build_dir" --prefix "$output_dir" --component hf3fs_trash-cli
      finish_bins bin/trash_cli
      ;;
    webui)
      cmake --install "$build_dir" --prefix "$output_dir" --component hf3fs_webui
      finish_bins bin/hf3fs-webui
      ;;
  esac
done
