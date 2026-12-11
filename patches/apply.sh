#!/bin/bash

set -e

cd "$(dirname "$0")"

if git -C ../third_party/rocksdb apply --reverse --check ../../patches/rocksdb.patch &>/dev/null; then
    echo "rocksdb patch already applied. skipping."
else
    git -C ../third_party/rocksdb apply ../../patches/rocksdb.patch
fi

if git -C ../third_party/rocksdb apply --reverse --check ../../patches/rocksdb.patch.2 &>/dev/null; then
    echo "rocksdb patch 2 already applied. skipping."
else
    git -C ../third_party/rocksdb apply ../../patches/rocksdb.patch.2
fi

if git -C ../third_party/folly apply --reverse --check ../../patches/folly.patch &>/dev/null; then
    echo "folly patch already applied. skipping."
else
    git -C ../third_party/folly apply ../../patches/folly.patch
fi

# aarch64 only: folly 2023-06 has no hardware CRC32C path for ARM, so
# folly::crc32c falls back to Boost's byte-wise software CRC. Add an
# __crc32cd/__crc32cw/__crc32ch/__crc32cb implementation guarded by
# FOLLY_ARM_FEATURE_CRC32 (defined when -march=armv8-a+crc is enabled).
# Inert on x86.
if git -C ../third_party/folly apply --reverse --check ../../patches/folly-arm-crc32c.patch &>/dev/null; then
    echo "folly ARM crc32c patch already applied. skipping."
else
    git -C ../third_party/folly apply ../../patches/folly-arm-crc32c.patch
fi
