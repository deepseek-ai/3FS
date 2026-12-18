#!/bin/sh
# Shared by the C++ images. The RDMA providers are loaded dynamically.
set -eu
apt-get update
apt-get install -y --no-install-recommends \
    ca-certificates \
    ibverbs-providers \
    libatomic1 \
    libbz2-1.0 \
    libdouble-conversion3 \
    libdwarf1 \
    libevent-2.1-7t64 \
    libibverbs1 \
    liblz4-1 \
    liblzma5 \
    libnuma1 \
    libsnappy1v5 \
    libsodium23 \
    libssl3t64 \
    libstdc++6 \
    zlib1g
rm -rf /var/lib/apt/lists/*
