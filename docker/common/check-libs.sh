#!/bin/sh
set -eu
for binary in /opt/hf3fs/bin/*; do
    # ldd can exit successfully even when a shared library is missing.
    deps="$(ldd "$binary")"
    case "$deps" in
        *"not found"*) echo "$binary: $deps" >&2; exit 1 ;;
    esac
done
