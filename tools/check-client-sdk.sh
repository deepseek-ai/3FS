#!/usr/bin/env bash
# Enforce unified ELF isolation, RPATH scoping, and export whitelist invariants
# across 3FS client SDK shared libraries and Python extension modules.
#
# Usage: check-client-sdk.sh <blob_kv|kvcache> <library>
set -euo pipefail

if [ "$#" -ne 2 ]; then
  echo "Usage: $0 <blob_kv|kvcache> <library>" >&2
  exit 2
fi

kind="$1"
library="$2"
test -f "${library}" || {
  echo "ERROR: missing library ${library}" >&2
  exit 1
}

dynamic="$(readelf -d "${library}")"
needed="$(sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' <<<"${dynamic}")"
rpath_lines="$(sed -n 's/.*(RPATH).*Library rpath: \[\(.*\)\]/\1/p' <<<"${dynamic}")"
runpath_lines="$(sed -n 's/.*(RUNPATH).*Library runpath: \[\(.*\)\]/\1/p' <<<"${dynamic}")"

status=0

# 1. Verify --as-needed and static linking pruned unwanted/unwinder DT_NEEDED entries (including optional auditwheel hash suffixes).
forbidden_needed_regex='^(libunwind|libglog|libgflags|libboost_[A-Za-z0-9_]+|libaio|libdwarf|libelf|libssl|libcrypto|libicudata|libicui18n|libicuuc)(-[0-9a-f]+)?\.so'
bad_needed="$(grep -E "${forbidden_needed_regex}" <<<"${needed}" || true)"
if [ -n "${bad_needed}" ]; then
  echo "ERROR: ${library} has forbidden DT_NEEDED entries (check --as-needed / static linking / -DFOLLY_DISABLE_LIBUNWIND=ON):"$'\n'"${bad_needed}" >&2
  status=1
fi

unversioned_unwind="$(readelf --dyn-syms --wide "${library}" | awk '$7 == "UND" && $8 ~ /^_Unwind_/ && $8 !~ /@GCC_/ {print $8}' || true)"
if [ -n "${unversioned_unwind}" ]; then
  echo "ERROR: ${library} has unversioned _Unwind_* references (must bind to libgcc_s @GCC_*):"$'\n'"${unversioned_unwind}" >&2
  status=1
fi

# 2. Verify RPATH hygiene for shared C++ client SDKs.
if [ -n "${runpath_lines}" ]; then
  echo "ERROR: ${library} uses DT_RUNPATH instead of DT_RPATH (--disable-new-dtags required): ${runpath_lines}" >&2
  status=1
fi
if [ -z "${rpath_lines}" ]; then
  echo "ERROR: ${library} is missing scoped \$ORIGIN DT_RPATH" >&2
  status=1
else
  IFS=':' read -ra rpath_entries <<<"${rpath_lines}"
  for entry in "${rpath_entries[@]}"; do
    case "${entry}" in
      '$ORIGIN'|'$ORIGIN'/*) ;;
      *)
        echo "ERROR: ${library} DT_RPATH entry '${entry}' must start with \$ORIGIN" >&2
        status=1
        ;;
    esac
  done
fi

# 3. Verify no hidden operator new/delete overrides are exported.
defined_raw="$(nm -P -D --defined-only "${library}" | awk '{print $1}')"
bad_alloc="$(grep -E '^(_Znwm|_Znam|_ZdlPv|_ZdaPv|_ZdlPvm|_ZdaPvm)' <<<"${defined_raw}" || true)"
if [ -n "${bad_alloc}" ]; then
  echo "ERROR: ${library} exports C++ operator new/delete overrides:"$'\n'"${bad_alloc}" >&2
  status=1
fi

# 4. Verify strict whitelist symbol exports.
case "${kind}" in
  blob_kv)
    defined_demangled="$(nm -P -D --defined-only "${library}" | awk '{print $1}' | c++filt)"
    bad_syms="$(grep -Ev '^((vtable for |typeinfo for |typeinfo name for )?hf3fs::blob_kv::lib::)' <<<"${defined_demangled}" || true)"
    bad_impl="$(grep -E '::Impl\b' <<<"${defined_demangled}" || true)"
    if [ -n "${bad_impl}" ]; then
      echo "ERROR: ${library} leaked private Impl symbols:"$'\n'"${bad_impl}" >&2
      status=1
    fi
    bad_span="$(grep -E 'std::span<' <<<"${defined_demangled}" || true)"
    if [ -n "${bad_span}" ]; then
      echo "ERROR: ${library} exports std::span across .so boundary (use pointer + count):"$'\n'"${bad_span}" >&2
      status=1
    fi
    ;;
  kvcache)
    defined_demangled="$(nm -P -D --defined-only "${library}" | awk '{print $1}' | c++filt)"
    bad_syms="$(grep -Ev '^((vtable for |typeinfo for |typeinfo name for )?hf3fs::kvcache::lib::)' <<<"${defined_demangled}" || true)"
    ;;
  *)
    echo "ERROR: unknown SDK kind '${kind}'" >&2
    exit 2
    ;;
esac

if [ -n "${bad_syms}" ]; then
  echo "ERROR: ${library} (${kind}) exported non-whitelisted symbols:"$'\n'"$(head -n 20 <<<"${bad_syms}")" >&2
  status=1
fi

echo "${library} (${kind}): exports=$(wc -l <<<"${defined_raw}") rpath='${rpath_lines}' needed=$(tr '\n' ' ' <<<"${needed}")"
exit "${status}"
