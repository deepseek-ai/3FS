#!/usr/bin/env bash
# Collect the kvcache release into <build-dir>/kvcache-libs:
# the shared SDK, the system libraries it bundles, jemalloc (for LD_PRELOAD) and its headers.
# Checks the release here so that a broken one fails validation before reaching the consumer.
#
# Usage: collect-kvcache-libs.sh <build-dir>
set -euo pipefail

fail() {
  echo "ERROR: $*" >&2
  exit 1
}

needed_of() {
  readelf -d "$1" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p'
}

[ "$#" -eq 1 ] || { echo "Usage: $0 <build-dir>" >&2; exit 2; }
build_dir=$1
out="${build_dir}/kvcache-libs"
sdk="${out}/lib/libhf3fs_kvcache.so"

# Provided by the host: C/C++ runtime, zlib, lzma, and RDMA (matches the host drivers).
host='^(ld-linux.*|lib(c|m|dl|pthread|rt|gcc_s|stdc\+\+|atomic|z|lzma|ibverbs)\.so.*)$'
# The only symbols the SDK may export (HF3FS_KVCACHE_API, hf3fs_kvcache.map).
api='^((vtable|typeinfo|typeinfo name) for )?hf3fs::kvcache::lib::'

rm -rf "${out}"
cmake --install "${build_dir}" --prefix "${out}" --component kvcache_sdk

# Dependency closure. The SDK's $ORIGIN DT_RPATH also serves the dependencies of bundled
# libraries, so every NEEDED entry must be bundled or host-provided.
readelf -d "${sdk}" | grep -q '(RPATH).*\[\$ORIGIN\]' || fail "libhf3fs_kvcache.so must have an \$ORIGIN DT_RPATH"
for lib in "${out}"/lib/*.so*; do
  for needed in $(needed_of "${lib}"); do
    if [ ! -e "${out}/lib/${needed}" ] && ! [[ "${needed}" =~ ${host} ]]; then
      fail "$(basename "${lib}") needs ${needed}, neither bundled nor provided by the host"
    fi
  done
done

# Exports.
bad=$(nm -D --defined-only --demangle "${sdk}" | cut -d' ' -f3- | grep -v -E "${api}" || true)
[ -z "${bad}" ] || fail "libhf3fs_kvcache.so exports symbols outside the facade:"$'\n'"${bad}"

# Each installed header must compile on its own from the flat directory.
cxx=$(sed -n 's/^CMAKE_CXX_COMPILER:[A-Z]*=//p' "${build_dir}/CMakeCache.txt")
for path in "${out}"/include/*.h; do
  header=$(basename "${path}")
  echo "#include \"${header}\"" | "${cxx}" -std=c++20 -fsyntax-only -x c++ -I "${out}/include" - \
    || fail "${header} is not self-contained"
done

ls -la "${out}/lib/" "${out}/include/"
