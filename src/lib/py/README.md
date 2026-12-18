# Python fuseio wheels

The `hf3fs_py_fuse_io` distribution includes the fuseio (`hf3fs_py_fuse_io`)
and high-level (`hf3fs_py_high_level`) Python bindings and
`libhf3fs_api_shared.so`. The repair tool bundles their external
userspace libraries (including libevent and libnuma) into
`hf3fs_py_fuse_io.libs`, preserving their original SONAMEs and filenames without
content-hash suffixes. No loader environment or separate installation of these
libraries is needed in a compatible process environment.

Build and repair in the same build environment so that the exact linked
dependencies are available:

```bash
CMAKE_BUILD_PARALLEL_LEVEL="$(nproc)" python3 setup.py bdist_wheel --dist-dir dist/fuseio-raw
uv run --no-project --python python3 --with 'auditwheel==6.1.0' --with 'patchelf==0.17.2.1' \
  python tools/repair_wheel.py --plat manylinux_2_31_x86_64 \
  --wheel-dir dist dist/fuseio-raw/hf3fs_py_fuse_io-*.whl
python3 tests/client/check_fuseio_wheel.py dist/hf3fs_py_fuse_io-*.whl
```

Run these commands from the repository root, selecting the platform matching
the build environment (`uv` is preinstalled in `docker/Dockerfile.build-env`,
avoiding PEP 668 system-Python installation issues). Keep `auditwheel==6.1.0`
pinned (`auditwheel` 6.2+ changed internal `lddtree` APIs imported by
`tools/repair_wheel.py`). Only distribute the final repaired wheel. Raw wheels
under `dist/fuseio-raw` and intermediate auditwheel output are not release
artifacts. Example platform tags include `manylinux_2_31_x86_64`,
`manylinux_2_39_x86_64`, and `manylinux_2_39_aarch64`.

## Stable ABI (abi3)

`-DHF3FS_PYBIND11_STABLE_ABI=ON` builds the extension modules against the
CPython stable ABI, so a single `hf3fs_py_fuse_io.abi3.so` loads on CPython
3.12 and every later version, instead of one module per version. The option is
off by default and changes nothing for the current builds.

It selects the `third_party/pybind11-next` submodule, because the stable ABI
needs pybind11 >= 3.2 while `third_party/pybind11` stays on 2.10.0 for the
Python 3.8 wheels (pybind11 dropped 3.8 after v3.0). Both submodules track the
same repository on different branches. The option also needs CMake >= 3.26
(configuring fails with a clear message otherwise) and turns on pybind11's
FindPython mode; pass `-DPython_EXECUTABLE=` pointing at the CPython version to
target. The bindings themselves need no source change.

For a version-specific `cp38` wheel, run `setup.py` with CPython 3.8 and leave
`HF3FS_WHEEL_STABLE_ABI` unset. For a `cp312-abi3` wheel covering CPython 3.12
and later, set `HF3FS_WHEEL_STABLE_ABI=cp312` and run `setup.py` with CPython
3.12. The script checks that the interpreter matches the requested version,
enables the stable ABI, and sets the wheel tag.

Python ABI, CPU architecture, glibc, and libstdc++ must still be compatible with
the wheel. The shared client also links RDMA: `libibverbs.so.1`,
`librdmacm.so.1`, `libnl-3.so.200`, and `libnl-route-3.so.200` are excluded from
bundling and remain host requirements when needed. Driver/provider libraries,
the running 3FS FUSE daemon, and its mount are provided by the deployment.
The PEP 600 tags require pip 20.3 or newer; they do not describe the additional
RDMA host requirements.

The repair tool uses auditwheel's dependency analysis and manylinux policy to
collect the transitive userspace dependencies. It copies each library under its
original SONAME, rejecting missing libraries or conflicting files for one SONAME.
It then sets relative search paths for the entire bundle, including the shared
API at the wheel root, and removes build-host search paths. Auditwheel validates
ABI compatibility and updates the platform tags after the dependencies are
already inside the wheel. Final checks reject any unexpected library renaming.

ISA-L is linked statically, with its symbols hidden inside the API library.
The liberasurecode ISA-L backends use direct calls and do not load a shared
`libisal.so.2`. The shared repair tool rejects shared ISA-L files and ELF
dependencies, then updates wheel RECORD hashes.

CMake builds Boost from a checksum-verified release archive and builds
gflags and glog from the `third_party/gflags` and `third_party/glog` submodules.
All three link statically with their compiled symbols hidden (`cmake/Boost.cmake`,
`cmake/GflagsGlog.cmake`). The wheel neither bundles nor loads `libboost_*`,
`libgflags` or `libglog`, so it does not depend on the versions a distribution
ships. glog takes its stack traces from the unwinder of `libgcc_s`, the one
libstdc++ uses: with `libunwind` the bundle would carry a second unwinder ahead
of it, and an exception inside the library would abort a process whose
libstdc++ is already loaded, for instance by another C++ extension.

Libraries already loaded under the same SONAME may be reused, and globally
visible symbols may interpose on symbols in the bundle. This wheel provides
dependencies, not library-version or symbol isolation. Other native libraries
loaded in the same process must be ABI-compatible.

`check_fuseio_wheel.py` installs into a temporary directory and runs both
bindings with loader overrides cleared. A Linux loader audit module blocks
host copies of the bundled libraries. The check verifies the loaded library
paths with all shared ISA-L loads blocked, confirms that removing a bundled
library fails instead of falling back to the host, and runs an exception inside
the API library in an interpreter that loaded libstdc++ first. It needs no
cluster.

For cluster tests, install the repaired wheel and run the FUSE I/O and
high-level I/O tests against a test cluster.
