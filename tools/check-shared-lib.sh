#!/usr/bin/env bash
# Check shared libraries that are released on their own: the dependencies linked statically must neither be needed
# from the host nor exported, so that the copy inside a library stays private to it and cannot clash with another
# version of the same dependency in the process that loads the library.
#
# Usage: check-shared-lib.sh <library>...
set -euo pipefail

# Linked statically (cmake/GflagsGlog.cmake, cmake/Boost.cmake).
static='^lib(glog|gflags|boost_[a-z_]+)\.so'
# Ahead of libgcc_s it would unwind the exceptions of the library, while a host whose libstdc++ is already loaded
# keeps using libgcc_s: the two do not work on each other's exceptions, and the process aborts.
unwinder='^libunwind\.so'
# Mangled names that name Boost, glog or gflags (src/lib/api/hf3fs_api_shared.map), and flags defined with gflags
# (namespaces fLB, fLI, fLS, ...).
hidden='^_Z.*(5boost|6google|[0-9]+fL[A-Z0-9]+[0-9]+FLAGS_)'

[ "$#" -gt 0 ] || { echo "Usage: $0 <library>..." >&2; exit 2; }
status=0
for library in "$@"; do
  needed=$(readelf -d "${library}" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p')
  bad=$(grep -E "${static}" <<<"${needed}" || true)
  if [ -n "${bad}" ]; then
    echo "ERROR: ${library} needs libraries that must be linked statically:"$'\n'"${bad}" >&2
    status=1
  fi
  bad=$(grep -E "${unwinder}" <<<"${needed}" || true)
  if [ -n "${bad}" ]; then
    echo "ERROR: ${library} needs ${bad}, which must not unwind its exceptions" >&2
    status=1
  fi
  exported=$(nm -D --defined-only "${library}" | awk '{print $NF}')
  bad=$(grep -E "${hidden}" <<<"${exported}" || true)
  if [ -n "${bad}" ]; then
    echo "ERROR: ${library} exports $(wc -l <<<"${bad}") symbols of statically linked libraries, including:" >&2
    head -n 5 <<<"${bad}" >&2
    status=1
  fi
  echo "${library}: needs $(tr '\n' ' ' <<<"${needed}")"
done
exit "${status}"
