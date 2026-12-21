# Fire-Flyer File System (3FS)

[![License](https://img.shields.io/badge/LICENSE-MIT-blue.svg)](LICENSE)
[![Paper](https://img.shields.io/badge/Paper-PDF-b31b1b.svg)](docs/3fs_paper.pdf)

> [!NOTE]
> Compared with `main`, this `vnext` branch adds **erasure coding (EC)** support and a dedicated **[KVCache client](src/client/kvcache/lib/README.md)**. Whereas KVCache was previously stored as regular files, the new client accesses the storage service directly via its chunk API.

The Fire-Flyer File System (3FS) is a high-performance distributed file system designed to address the challenges of AI training and inference workloads. It leverages modern SSDs and RDMA networks to provide a shared storage layer that simplifies development of distributed applications. Key features and benefits of 3FS include:

- Performance and Usability
  - **Disaggregated Architecture**: Combines the throughput of thousands of SSDs and the network bandwidth of hundreds of storage nodes, enabling applications to access storage resources in a locality-oblivious manner.
  - **Strong Consistency**: Implements Chain Replication with Apportioned Queries (CRAQ) for strong consistency, making application code simple and easy to reason about.
  - **File Interfaces**: Develops stateless metadata services backed by a transactional key-value store (e.g., FoundationDB). The file interface is well known and used everywhere. There is no need to learn a new storage API.
  - **High-Performance I/O Interfaces**: Provides FUSE and USRBIO (user-space ring-based I/O) interfaces, as well as native filesystem and blob clients for applications that need direct access without a FUSE mount.

- Diverse Workloads
  - **Data Preparation**: Organizes outputs of data analytics pipelines into hierarchical directory structures and manages a large volume of intermediate outputs efficiently.
  - **Dataloaders**: Eliminates the need for prefetching or shuffling datasets by enabling random access to training samples across compute nodes.
  - **Checkpointing**: Supports high-throughput parallel checkpointing for large-scale training.
  - **KVCache for Inference**: Provides a cost-effective alternative to DRAM-based caching, offering high throughput and significantly larger capacity.

<p align="center">
  <img src="docs/images/3fs_architecture.png" alt="3FS Architecture" width="600">
</p>

## Documentation

* [3FS Paper (PDF)](docs/3fs_paper.pdf)
* [Native Filesystem Client](src/client/fs/README.md)
* [Python USRBIO and FUSE I/O Bindings](src/lib/py/README.md)
* [KVCache Client SDK](src/client/kvcache/lib/README.md)
* [Blob KV Client](src/client/blob_kv/README.md)
* [Chunk Engine](src/storage/chunk_engine/README.md)
* [WebUI](src/client/hf3fs-webui/README.md)
* [Trash CLI](src/client/trash_cli/README.md) and [hf3fs_cli Utilities](hf3fs_utils/README.md)
* [Data Placement](deploy/data_placement/README.md)
* [Running 3FS Containers](docker/README.md)

Additional component documentation can be found under `src/`.

## Performance

### 1. Cluster-scale bandwidth

The following figure shows the cluster-wide read and write bandwidth over one day on a 240-node production 3FS cluster while post-training and evaluation jobs run concurrently. Each storage node is equipped with a 96-core CPU, 12×96GB DDR5 6400 MHz RAM, 20×30.72TB PCIe 5.0×4 SSDs, and 2×400Gbps RDMA NICs. Aggregate read bandwidth averages 0.96 TiB/s and peaks at 4.67 TiB/s, while aggregate write bandwidth averages 0.25 TiB/s and peaks at 3.23 TiB/s; every 20 minutes, write bandwidth bursts to around 3 TiB/s for about 6 seconds during checkpoint writes.

<p align="center">
  <img src="docs/images/cluster_scale_bandwidth.png" alt="Cluster-scale read and write bandwidth over one day" width="600">
</p>

To benchmark a 3FS mount with fio, see the [USRBIO fio engine](benchmarks/fio_usrbio/README.md).

### 2. KVCache

KVCache is a technique used to optimize the LLM inference process. It avoids redundant computations by caching the key and value vectors of previous tokens in the decoder layers.

In our production LLM serving deployment, a dedicated 300-node 3FS instance stores ~100 PiB of KVCache. Over one day, it sustains an average aggregate read bandwidth of 6.3 TiB/s (peaking at 10.8 TiB/s) and an average write bandwidth of 530 GiB/s (peaking at 858 GiB/s) with a 14.7 ms median read latency per request. The large dedicated capacity maintains high KVCache hit rates (averaging ~95.0% for DeepSeek-V4-Flash and 97.6% for DeepSeek-V4-Pro) and day-level TTLs (at least 2.7 days for API and 7.7 days for chatbot) across a full week.

<p align="center">
  <img src="docs/images/kvcache_bw_latency.png" alt="KVCache aggregate read/write bandwidth and latency over one day" width="600">
</p>
<p align="center">
  <img src="docs/images/kvcache_hit_ttl_week.png" alt="KVCache hit rate and observed TTL lower bound over one week" width="600">
</p>

## Check out source code

After cloning the repository, check out the submodules:

```bash
git submodule update --init --recursive
```

## Install dependencies

Target hosts require SSE4.2 and AVX2 on x86_64, or ARMv8-A with LSE on ARM64.

### Docker build environment (recommended)

The repository includes a reproducible Ubuntu 24.04 build environment in `docker/Dockerfile.build-env`. It provides clang-18/lld-18, CMake, Ninja, Meson, Rust 1.100.1, `uv`, `nasm`, and the system libraries required by 3FS and its third-party dependencies.

```bash
docker build -f docker/Dockerfile.build-env -t 3fs-build-env:dev docker
docker run --rm -it -v "$PWD":/workspace -w /workspace 3fs-build-env:dev bash
```

The Dockerfile supports `BASE_IMAGE`, `RUSTUP_INIT_URL`, `RUSTUP_DIST_SERVER`, `RUSTUP_UPDATE_ROOT`, `RUST_VERSION`, `UV_RELEASE_URL`, and `UV_VERSION` build arguments (for example, to use a different base image or release mirror). Build-tree binaries embed `$ORIGIN`-relative `RUNPATH` entries (`CMAKE_BUILD_RPATH_USE_ORIGIN`) for bundled `libfdb_c.so` and `libjemalloc.so.2`, but running container-built binaries directly on the host still requires compatible host glibc and system libraries (matching Ubuntu 24.04); otherwise run them inside the container or build natively.

### Native prerequisites (Ubuntu 24.04)

To build outside Docker, install the packages listed in [docker/Dockerfile.build-env](docker/Dockerfile.build-env) (or equivalents for your distribution). Key requirements:

- Clang/LLVM 18 (`clang-18`, `clang++-18`, `lld-18`, `g++` for `libstdc++`, plus `clang-format-18`, `clang-tidy-18`, `libclang-rt-18-dev`, and `llvm-18` for formatting, sanitizers, and coverage)
- CMake 3.25+, Ninja or Unix Makefiles, Meson, `make`, autotools (`autoconf`, `automake`, `libtool`, `m4`), pkg-config, Git, `python3-dev`, and `nasm` (on x86_64)
- Rust 1.95+ (the build image uses Rust 1.100.1)
- System libraries from `docker/Dockerfile.build-env` (Boost, gflags, and glog are built from source by CMake, so their system packages are unnecessary)

During configure, CMake automatically downloads the pinned Boost 1.83.0 archive and FoundationDB client package (plus `fdbserver` and `fdbcli` for test builds). For offline or mirrored builds, pass `-DHF3FS_BOOST_URL` for Boost and `-DHF3FS_FDB_ROOT` (local prefix) or `-DHF3FS_FDB_RELEASE_URL` (mirror) for FoundationDB; see [cmake/Boost.cmake](cmake/Boost.cmake) and [cmake/FoundationDB.cmake](cmake/FoundationDB.cmake) for details. libfuse, Apache Arrow, and (if needed) libpqxx are also downloaded and compiled during the build.

## Build 3FS

For a full `RelWithDebInfo` build with tests enabled and 8 parallel jobs, plan for roughly **32 GiB of RAM and 60 GiB of free disk space**. Check available resources with `free -h` and `df -h .`. Reduce `jobs` if the host or container has less memory. Allow extra disk space for Docker images, caches and additional build presets.

```bash
jobs=8
cmake -S . -B build \
      -DCMAKE_CXX_COMPILER=clang++-18 -DCMAKE_C_COMPILER=clang-18 \
      -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
      -DHF3FS_DEPENDENCY_BUILD_JOBS="$jobs" \
      -DHF3FS_SHUFFLE_METHOD=g++10
cmake --build build -j "$jobs"
```

The main build and nested dependency builds can run concurrently. If you run out of memory, set `jobs=4` and rerun both CMake commands with the same `build/` directory to reuse completed work. If you don't need tests, add `-DBUILD_TESTING=OFF` to the configure command to save disk space.

C++ component binaries are built under `build/bin/` (`storage_main`, `meta_main`, `mgmtd_main`, `admin_cli`, `hf3fs_fuse_main`, `hf3fs_fuse_ro_main`, `gc_worker_main`, `ec_worker_main`, `meta_cache_directory_main`, `monitor_collector_main`), and Rust binaries (`hf3fs-webui`, `trash_cli`, `trash_cleaner`) under `build/cargo-target/<profile>/` (override with `-DHF3FS_CARGO_TARGET_DIR=<dir>`).

`cmake --install build --prefix <dir>` installs binaries, bundled `libjemalloc.so.2`/`libfdb_c.so`, and default configs into a dedicated prefix such as `/opt/hf3fs` (default: `build/install`; avoid `/usr` or `/usr/local` so bundled libraries and `fusermount3` do not shadow system packages).

[CMakePresets.json](CMakePresets.json) also defines `release`, `dev`, `asan`, and `tsan` Ninja presets that build under `build/<preset>` (for example, `cmake --preset release -DHF3FS_DEPENDENCY_BUILD_JOBS=8 && cmake --build --preset release -j 8`). The `release` preset sets `BUILD_TESTING=OFF` (skipping tests and `fdbserver`/`fdbcli` downloads). The other presets enable tests by default.

### CMake options

[cmake/Options.cmake](cmake/Options.cmake) defines all project options (pass as `-DNAME=value` at configure time). Common options:

- `BUILD_TESTING=OFF`: skip tests and test-only dependencies (enabled by default).
- `HF3FS_BUILD_BENCHMARKS=ON` / `HF3FS_BUILD_TOOLS=OFF`: toggle microbenchmarks (`benchmarks/`) and development tools (`tools/`).
- `HF3FS_DEPENDENCY_BUILD_JOBS=<n>`: parallelism for nested dependency builds (defaults to CPU count capped at 48; Arrow also honors `HF3FS_ARROW_BUILD_JOBS`, Cargo honors `CARGO_BUILD_JOBS`).
- `HF3FS_ENABLE_CLANG_TIDY=ON` / `HF3FS_ENABLE_COVERAGE=ON` / `HF3FS_ENABLE_FRAME_POINTER=ON`: enable clang-tidy, coverage, or frame pointers (`perf record --call-graph fp`).
- `HF3FS_ENABLE_LTO=ON`: enable IPO/ThinLTO for optimized 3FS targets without sanitizers (default `OFF`).
- `HF3FS_ENABLE_ASSERTIONS=AUTO|ON|OFF`: control assertions (`AUTO` enables them for `Debug` and `FastDebug` only).
- `HF3FS_SANITIZER=OFF|ASAN|MSAN|UBSAN|TSAN`: select a sanitizer (default `OFF`).
- `HF3FS_ALLOCATOR_MODE=DEFAULT|OVERRIDE|OVERRIDE_WITH_SIZE`: configure the global C++ allocator (keep `DEFAULT` for the C++ SDKs).
- `HF3FS_ROCKSDB_PORTABLE=OFF`: let RocksDB use `-march=native` on x86_64 instead of portable builds.
- `-DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache`: enable optional `ccache` caching.

### HF3FS_SHUFFLE_METHOD

Binaries built with different implementations of `std::shuffle` may be [incompatible](https://github.com/deepseek-ai/3FS/issues/368). Set `HF3FS_SHUFFLE_METHOD` to `g++10` (the default), `g++11`, or `stdshuffle`:

- For existing clusters, match the shuffle algorithm used at deployment.
- For new clusters, choose `g++10` or `g++11` and keep that choice for all future builds.

### Build component runtime images

For preset builds, use `build/<preset>` (for example, `build/release`) wherever the commands below use `build`.

To build all component runtime images from a native build on a host with Docker installed:

```bash
docker/build-components.sh --build-dir build --tag dev
```

Pass component names (see `docker/build-components.sh --help`) to build a subset, and use `--base-image`, `--registry`, and `--push` to customize the base image and publishing. For example, to build only `storage` and `trash-cli`:

```bash
docker/build-components.sh --build-dir build --tag dev storage trash-cli
```

If you built inside `docker/Dockerfile.build-env` (which does not include a Docker CLI), collect the runtime files inside the build container first, then build the images on the Docker host (pass the same component names to both commands when building a subset):

```bash
# Inside the build container
docker/collect-runtime.sh --build-dir build --output runtime

# On the Docker host
docker/build-components.sh --runtime-dir runtime --tag dev
```

Each directory under [docker/components](docker/components) contains one component's `Dockerfile`. [docker/collect-runtime.sh](docker/collect-runtime.sh) installs the binaries, bundled libraries, and config templates into a runtime directory and strips debug sections from the installed executables and jemalloc (pass `--keep-debug` to keep them, or set `STRIP` to select a different strip executable). [docker/build-components.sh](docker/build-components.sh) streams each component's `Dockerfile` and runtime files into `docker build`; with `--runtime-dir`, the build host requires only Bash, GNU tar, and Docker.

### FoundationDB runtime image

The component images do not include FoundationDB. For containerized deployments, run the official [`foundationdb/foundationdb`](https://hub.docker.com/r/foundationdb/foundationdb) image matching the version pinned in [cmake/FoundationDB.cmake](cmake/FoundationDB.cmake) (`7.1.11` on x86_64, `7.3.68` on ARM64) as a dedicated container sharing the same `fdb.cluster` file. See [docker/README.md](docker/README.md) for container run flags and the [docker/docker-compose.yml](docker/docker-compose.yml) template.

### Development commands

Tests are built by default (`BUILD_TESTING=ON`). Integration and end-to-end suites may require RDMA, FoundationDB (`FDB_UNITTEST_CLUSTER`; see `tests/scripts/fdb_loopback.sh`), FUSE, `libjerasure2`/`libgf-complete1t64` (`test_erasure_coding`), or a local PostgreSQL test database `hf3fs_test` on `127.0.0.1:30432` (`test_sql`, `test_migration`).

Storage tests (`test_storage_store` and other `test_storage*` suites), `TestLibUring` (`test_common`), and integration suites that start storage services also require `io_uring` (`sysctl kernel.io_uring_disabled=0`). Docker's default seccomp profile blocks `io_uring_setup`, `io_uring_enter`, and `io_uring_register`; when running these tests in a container, use a custom seccomp profile allowing those syscalls, or pass `--security-opt seccomp=unconfined` to a disposable test container (see [docker/README.md](docker/README.md)).

```bash
# Build and run a single lightweight unit test (works inside the build container)
cmake --build build --target test_monitor_collector -j 8
ctest --test-dir build --output-on-failure -R test_monitor_collector

# Run the full test suite (or use `ctest --preset dev` for a preset build)
ctest --test-dir build --output-on-failure

# Run Rust workspace tests (chunk_engine tests auto-raise soft nofile; pass `-- --test-threads=8` if the hard limit is low)
cargo test --workspace

# Build and test with AddressSanitizer or ThreadSanitizer presets
cmake --preset asan -DHF3FS_DEPENDENCY_BUILD_JOBS=4 && cmake --build --preset asan -j 4 && ctest --preset asan
cmake --preset tsan -DHF3FS_DEPENDENCY_BUILD_JOBS=4 && cmake --build --preset tsan -j 4 && ctest --preset tsan

# Format C++ code / check formatting (requires clang-format-18)
cmake --build build --target format
cmake --build build --target check-format

# Run clang-tidy (requires clang-tidy-18)
cmake --build build --target clang-tidy

# Regenerate default server configs under configs/
cmake --build build --target dump-config -j 8
```

## Configuration and deployment

Choose a deployment guide or single-host demo:

- [Filesystem demo](deploy/demo/fs/README.md): mount 3FS with FUSE and try two file layouts.
- [KVCache demo](deploy/demo/kvcache/README.md): write and read values with chain replication and erasure coding.
- [Docker and Docker Compose](docker/README.md): run component containers and the single-host [docker/docker-compose.yml](docker/docker-compose.yml) demo.
- [systemd deployment](deploy/systemd/README.md): bare-metal deployments managed by systemd.
- [Grafana dashboards](deploy/grafana/README.md) for monitoring servers and clients with ClickHouse.

The `dump-config` target regenerates the full defaults in `configs/`. See [Data Placement](deploy/data_placement/README.md) for multi-host layouts, and initialize ClickHouse metric tables for `monitor_collector` with [deploy/sql/monitor_tables.sql](deploy/sql/monitor_tables.sql).

## Report issues

Please use the repository issue tracker to report bugs.

## License

3FS is released under the [MIT License](LICENSE).
