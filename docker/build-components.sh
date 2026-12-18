#!/usr/bin/env bash
# Build and optionally push runtime images for 3FS components.
#
# Usage:
#   docker/build-components.sh [options] [component ...]
#
# Options:
#   --build-dir DIR    CMake build directory (default: build)
#   --runtime-dir DIR  Pre-collected runtime directory from docker/collect-runtime.sh
#   --keep-debug       Preserve debug sections when collecting from --build-dir
#   --tag TAG          Image tag (default: dev)
#   --registry NAME    Image registry/namespace (default: none, images tagged locally)
#   --base-image IMG   Runtime base image (default: docker.io/library/ubuntu:24.04)
#   --push             Push each image after building it
#   --help             Show this help
#
# Components (all built by default):
#   admin-cli ec-worker fuse gc-worker meta meta-cache-directory
#   mgmtd monitor-collector storage trash-cleaner trash-cli webui
#
# Example:
#   docker/build-components.sh --registry registry.example.com/team --tag dev --push storage meta mgmtd admin-cli

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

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
BUILD_DIR_SET=0
RUNTIME_DIR=""
TAG="dev"
REGISTRY="${REGISTRY:-}"
BASE_IMAGE="${BASE_IMAGE:-docker.io/library/ubuntu:24.04}"
PUSH=0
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

require_optional_arg() {
  if (($# < 2)); then
    echo "Missing value for $1" >&2
    usage >&2
    exit 2
  fi
}

while (($#)); do
  case "$1" in
    --build-dir) require_arg "$@"; BUILD_DIR="$2"; BUILD_DIR_SET=1; shift 2 ;;
    --runtime-dir) require_arg "$@"; RUNTIME_DIR="$2"; shift 2 ;;
    --tag) require_arg "$@"; TAG="$2"; shift 2 ;;
    --registry) require_optional_arg "$@"; REGISTRY="$2"; shift 2 ;;
    --base-image) require_arg "$@"; BASE_IMAGE="$2"; shift 2 ;;
    --keep-debug) KEEP_DEBUG=1; shift ;;
    --push) PUSH=1; shift ;;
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

if (( BUILD_DIR_SET )) && [[ -n "$RUNTIME_DIR" ]]; then
  echo "--build-dir and --runtime-dir are mutually exclusive" >&2
  exit 2
fi

if (( KEEP_DEBUG )) && [[ -n "$RUNTIME_DIR" ]]; then
  echo "--keep-debug cannot be used with --runtime-dir (pass --keep-debug to docker/collect-runtime.sh instead)" >&2
  exit 2
fi

if [[ -n "$RUNTIME_DIR" ]]; then
  if [[ ! -d "$RUNTIME_DIR" ]]; then
    echo "Runtime directory not found: $RUNTIME_DIR" >&2
    exit 1
  fi
  runtime_dir="$(cd "$RUNTIME_DIR" && pwd)"
else
  tmp_runtime="$(mktemp -d "${TMPDIR:-/tmp}/3fs-runtime.XXXXXX")"
  trap 'rm -rf "$tmp_runtime"' EXIT
  collect_args=(--build-dir "$BUILD_DIR" --output "$tmp_runtime")
  if (( KEEP_DEBUG )); then
    collect_args+=(--keep-debug)
  fi
  "$SCRIPT_DIR/collect-runtime.sh" "${collect_args[@]}" -- "${components[@]}"
  runtime_dir="$tmp_runtime"
fi

build_image() {
  local component=$1; shift
  local image="${REGISTRY:+$REGISTRY/}3fs-${component}:${TAG}"
  local helpers=() files=() f
  while (($#)); do
    case "$1" in
      common/*) helpers+=("$1") ;;
      *) files+=("$1") ;;
    esac
    shift
  done

  for f in "${files[@]}"; do
    if [[ ! -f "$runtime_dir/$f" ]]; then
      echo "Missing $component runtime file: $runtime_dir/$f" >&2
      exit 1
    fi
    if [[ "$f" == bin/* && ! -x "$runtime_dir/$f" ]]; then
      echo "Not executable: $runtime_dir/$f" >&2
      exit 1
    fi
  done

  echo "==> Building $image"
  tar -chf - --transform='s,^\(bin\|lib\|configs\)/,payload/\1/,' \
      -C "$SCRIPT_DIR/components/$component" Dockerfile \
      -C "$SCRIPT_DIR" common/check-libs.sh "${helpers[@]}" \
      -C "$runtime_dir" "${files[@]}" \
    | docker build --build-arg "BASE_IMAGE=$BASE_IMAGE" \
        --label "org.opencontainers.image.version=$TAG" \
        --label "org.opencontainers.image.base.name=$BASE_IMAGE" \
        -t "$image" -

  if (( PUSH )); then
    echo "==> Pushing $image"
    docker push "$image"
  fi
}

for component in "${components[@]}"; do
  case "$component" in
    admin-cli)
      build_image admin-cli common/install-native.sh \
        bin/admin_cli lib/libjemalloc.so.2 lib/libfdb_c.so \
        configs/admin_cli.toml
      ;;
    ec-worker)
      build_image ec-worker common/install-native.sh \
        bin/ec_worker_main lib/libfdb_c.so \
        configs/ec_worker_main.toml configs/ec_worker_main_app.toml configs/ec_worker_main_launcher.toml
      ;;
    fuse)
      build_image fuse common/install-native.sh \
        bin/hf3fs_fuse_main bin/hf3fs_fuse_ro_main bin/fusermount3 lib/libjemalloc.so.2 \
        configs/hf3fs_fuse_main.toml configs/hf3fs_fuse_main_app.toml configs/hf3fs_fuse_main_launcher.toml
      ;;
    gc-worker)
      build_image gc-worker common/install-native.sh \
        bin/gc_worker_main lib/libjemalloc.so.2 \
        configs/gc_worker_main.toml configs/gc_worker_main_app.toml configs/gc_worker_main_launcher.toml
      ;;
    meta)
      build_image meta common/install-native.sh \
        bin/meta_main lib/libjemalloc.so.2 lib/libfdb_c.so \
        configs/meta_main.toml configs/meta_main_app.toml configs/meta_main_launcher.toml
      ;;
    meta-cache-directory)
      build_image meta-cache-directory common/install-native.sh \
        bin/meta_cache_directory_main lib/libjemalloc.so.2 lib/libfdb_c.so \
        configs/meta_cache_directory_main.toml configs/meta_cache_directory_main_app.toml configs/meta_cache_directory_main_launcher.toml
      ;;
    mgmtd)
      build_image mgmtd common/install-native.sh \
        bin/mgmtd_main lib/libjemalloc.so.2 lib/libfdb_c.so \
        configs/mgmtd_main.toml configs/mgmtd_main_app.toml configs/mgmtd_main_launcher.toml
      ;;
    monitor-collector)
      build_image monitor-collector common/install-native.sh \
        bin/monitor_collector_main \
        configs/monitor_collector_main.toml
      ;;
    storage)
      build_image storage common/install-native.sh \
        bin/storage_main lib/libjemalloc.so.2 \
        configs/storage_main.toml configs/storage_main_app.toml configs/storage_main_launcher.toml
      ;;
    trash-cleaner)
      build_image trash-cleaner bin/trash_cleaner
      ;;
    trash-cli)
      build_image trash-cli bin/trash_cli
      ;;
    webui)
      build_image webui bin/hf3fs-webui
      ;;
  esac
done
