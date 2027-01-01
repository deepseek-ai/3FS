cmake_minimum_required(VERSION 3.25)
project(3FS VERSION 0.1.5 LANGUAGES C CXX)

# Several vendored third_party submodules declare cmake_minimum_required < 3.5,
# which CMake 4.0+ rejects unless CMAKE_POLICY_VERSION_MINIMUM is at least 3.5.
if(DEFINED CMAKE_POLICY_VERSION_MINIMUM AND NOT CMAKE_POLICY_VERSION_MINIMUM STREQUAL "")
    set(HF3FS_THIRD_PARTY_POLICY_VERSION_MINIMUM "${CMAKE_POLICY_VERSION_MINIMUM}")
elseif(NOT "$ENV{CMAKE_POLICY_VERSION_MINIMUM}" STREQUAL "")
    set(HF3FS_THIRD_PARTY_POLICY_VERSION_MINIMUM "$ENV{CMAKE_POLICY_VERSION_MINIMUM}")
else()
    set(HF3FS_THIRD_PARTY_POLICY_VERSION_MINIMUM "3.5")
endif()

# Regenerate an empty test list when tests are turned off in an existing build.
enable_testing()

# RocksDB otherwise changes the default prefix of the entire build to /usr.
if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    set(CMAKE_INSTALL_PREFIX "${PROJECT_BINARY_DIR}/install" CACHE PATH "Install prefix" FORCE)
    set(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT FALSE)
endif()

get_property(_hf3fs_is_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(_hf3fs_is_multi_config)
    message(FATAL_ERROR
        "Multi-config generators (${CMAKE_GENERATOR}) are not supported. "
        "Use a single-config generator such as Ninja or Unix Makefiles.")
endif()
unset(_hf3fs_is_multi_config)

include(cmake/Options.cmake)
include(cmake/SubmodulePatches.cmake)

# Keep vendored targets out of 3FS LTO; Target.cmake sets the 3FS policy.
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION OFF)
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_${CMAKE_BUILD_TYPE_UC} OFF)

# Folly uses NDEBUG in both its headers and its compiled logging code. Keep it
# consistent across in-tree dependencies and their callers, even with custom flags.
if(_hf3fs_assertions_enabled)
    add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:-UNDEBUG>)
else()
    add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:-DNDEBUG>)
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED OFF)
set(CMAKE_C_EXTENSIONS ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
# Use $ORIGIN-relative RUNPATH for build-tree targets so binaries built inside a
# container (e.g. /workspace/build) keep resolving bundled build-tree libraries
# when invoked from another mount path on a compatible host.
set(CMAKE_BUILD_RPATH_USE_ORIGIN ON)
if("${CMAKE_EXPORT_COMPILE_COMMANDS}" STREQUAL "")
    set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
endif()

if(NOT HF3FS_ALLOW_UNSUPPORTED_COMPILER)
    if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang" OR CMAKE_CXX_COMPILER_VERSION VERSION_LESS 18
       OR NOT CMAKE_C_COMPILER_ID STREQUAL "Clang" OR CMAKE_C_COMPILER_VERSION VERSION_LESS 18)
        message(FATAL_ERROR
            "3FS requires Clang 18 or newer (found C=${CMAKE_C_COMPILER_ID} ${CMAKE_C_COMPILER_VERSION}, "
            "CXX=${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}). Configure with "
            "-DCMAKE_C_COMPILER=clang-18 -DCMAKE_CXX_COMPILER=clang++-18 "
            "(or -DHF3FS_ALLOW_UNSUPPORTED_COMPILER=ON to bypass this check).")
    endif()
endif()

if (CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    # set (CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fcoroutines-ts")
    # set(CMAKE_CXX_LINK_FLAGS "${CMAKE_CXX_LINK_FLAGS} -latomic")
    # Memory-mapped linker output can SIGBUS on 3FS FUSE build directories.
    # Use buffered output for both executables and shared libraries.
    string(REGEX MATCH "^[0-9]+" _hf3fs_clang_major "${CMAKE_CXX_COMPILER_VERSION}")
    find_program(HF3FS_LLD_LINKER NAMES "ld.lld-${_hf3fs_clang_major}" ld.lld)
    if(NOT HF3FS_LLD_LINKER)
        message(FATAL_ERROR "Clang builds require lld (install lld or lld-${_hf3fs_clang_major})")
    endif()
    unset(_hf3fs_clang_major)
    add_link_options("--ld-path=${HF3FS_LLD_LINKER}" "LINKER:--no-mmap-output-file")
elseif (CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    set(HF3FS_LLD_LINKER "")
    set (CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fcoroutines")
else()
    set(HF3FS_LLD_LINKER "")
endif()

# Remove project root from the __FILE__ macro variable
add_compile_options(-fmacro-prefix-map=${PROJECT_SOURCE_DIR}=.)

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
    message(STATUS "Detected Architecture: x86_64")
    set(TARGET_ARCH "x86")
    add_compile_options(-msse4.2 -mavx2)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
    message(STATUS "Detected Architecture: ARM64")
    set(TARGET_ARCH "arm")
    add_compile_options(-march=armv8-a+lse)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        # ARM architecture detected:
        # Clang on ARM uses built-in runtime library (compiler-rt) to provide symbols like '__muloti4'.
        # Without explicitly specifying '-rtlib=compiler-rt', linking may fail due to missing '__muloti4'.
        # '-unwindlib=libgcc' ensures proper exception unwinding compatibility.
        message(STATUS "ARM architecture with Clang detected, linking with compiler-rt and libgcc.")
        add_link_options("-rtlib=compiler-rt" "-unwindlib=libgcc")
    endif()
else()
    message(FATAL_ERROR "Unsupported architecture: ${CMAKE_SYSTEM_PROCESSOR} (supported: x86_64, aarch64)")
endif()
# Frame pointers let perf unwind call stacks with --call-graph fp: its DWARF unwinding loses most coroutine stacks of
# these binaries. Typically costs 1-2% of CPU, so off by default. Applies to this
# project and its in-tree third-party libraries (set before their flags are stored); the externally built libfuse and
# jemalloc take FRAME_POINTER_FLAGS. Without frame pointers, lld lays out loadable segments page-aligned, so file offsets
# match addresses: perf's DWARF unwinding (perf 5.15) mis-resolves addresses in lld's default layout, where segments
# share file pages.
set(FRAME_POINTER_FLAGS "")
if(HF3FS_ENABLE_FRAME_POINTER)
    set(FRAME_POINTER_FLAGS "-fno-omit-frame-pointer -mno-omit-leaf-frame-pointer")
    add_compile_options($<$<OR:$<COMPILE_LANGUAGE:C>,$<COMPILE_LANGUAGE:CXX>>:-fno-omit-frame-pointer>)
    add_compile_options($<$<OR:$<COMPILE_LANGUAGE:C>,$<COMPILE_LANGUAGE:CXX>>:-mno-omit-leaf-frame-pointer>)
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    add_link_options("LINKER:-z,separate-loadable-segments")
endif()

include(cmake/Sanitizers.cmake)
include(cmake/CompileFlags.cmake)
include(cmake/CheckIBVerbs.cmake)
if(HF3FS_ENABLE_GDR)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR NOT TARGET_ARCH STREQUAL "x86")
        message(FATAL_ERROR "HF3FS_ENABLE_GDR currently requires Linux x86-64 with discrete PCIe GPUs")
    endif()
    find_package(CUDAToolkit 12.8 REQUIRED)
    if(NOT CUDAToolkit_NVCC_EXECUTABLE)
        message(FATAL_ERROR "HF3FS_ENABLE_GDR requires nvcc to build the embedded PTX")
    endif()
endif()
include(cmake/SystemDeps.cmake)

set(_hf3fs_saved_policy_version_minimum_defined FALSE)
if(DEFINED CMAKE_POLICY_VERSION_MINIMUM)
    set(_hf3fs_saved_policy_version_minimum_defined TRUE)
    set(_hf3fs_saved_policy_version_minimum "${CMAKE_POLICY_VERSION_MINIMUM}")
endif()
set(CMAKE_POLICY_VERSION_MINIMUM "${HF3FS_THIRD_PARTY_POLICY_VERSION_MINIMUM}")

set(_hf3fs_saved_cmp0077_defined FALSE)
if(DEFINED CMAKE_POLICY_DEFAULT_CMP0077)
    set(_hf3fs_saved_cmp0077_defined TRUE)
    set(_hf3fs_saved_cmp0077 "${CMAKE_POLICY_DEFAULT_CMP0077}")
endif()
set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)

# Dependencies must not register their own tests in the 3FS test suite.
set(_hf3fs_saved_build_testing "${BUILD_TESTING}")
set(BUILD_TESTING OFF)

# folly can't work normally under -Werror
store_compile_flags()
add_subdirectory("third_party/fmt" EXCLUDE_FROM_ALL)
restore_compile_flags()
# 3FS, Folly and RocksDB all link libzstd_static. Extra Zstd targets are optional.
set(ZSTD_BUILD_STATIC ON CACHE BOOL "build static libzstd" FORCE)
option(ZSTD_BUILD_SHARED "Build shared libzstd" OFF)
option(ZSTD_BUILD_PROGRAMS "Build zstd command line programs" OFF)
option(ZSTD_BUILD_TESTS "Build zstd tests" OFF)
option(ZSTD_BUILD_CONTRIB "Build zstd contrib" OFF)
add_subdirectory("third_party/zstd/build/cmake" EXCLUDE_FROM_ALL)
# RocksDB and clickhouse-cpp use zstd::zstd with different Findzstd variable names.
add_library(zstd::zstd ALIAS libzstd_static)
set(ZSTD_INCLUDE_DIR "${PROJECT_SOURCE_DIR}/third_party/zstd/lib")
target_include_directories(libzstd_static INTERFACE "$<BUILD_INTERFACE:${ZSTD_INCLUDE_DIR}>")
set(zstd_INCLUDE_DIRS "${ZSTD_INCLUDE_DIR}")
set(zstd_LIBRARIES libzstd_static)
set(zstd_INCLUDE_DIR "${ZSTD_INCLUDE_DIR}")
set(zstd_LIBRARY libzstd_static)
set(ZSTD_LIBRARY_RELEASE libzstd_static)
set(ZSTD_LIBRARY_DEBUG libzstd_static)
restore_compile_flags()
if(_hf3fs_saved_build_testing)
    add_subdirectory("third_party/googletest" EXCLUDE_FROM_ALL)
    restore_compile_flags()
endif()
include(cmake/GflagsGlog.cmake)
include(cmake/Boost.cmake)
set(FOLLY_NO_EXCEPTION_TRACER ON)
# Like glog, Folly must leave exception unwinding to libgcc_s in every client DSO.
set(FOLLY_DISABLE_LIBUNWIND ON CACHE BOOL "Build Folly without libunwind" FORCE)
# 3FS uses io_uring and does not call folly::AsyncIO; avoid pulling libaio into DT_NEEDED.
set(CMAKE_DISABLE_FIND_PACKAGE_LibAIO ON)
add_subdirectory("${HF3FS_FOLLY_SOURCE_DIR}" third_party/folly EXCLUDE_FROM_ALL)
restore_compile_flags()
# Use LevelDB's bundled CRC32C implementation consistently across build hosts.
set(HAVE_CRC32C OFF)
set(LEVELDB_BUILD_TESTS OFF CACHE BOOL "Disable LevelDB tests")
set(LEVELDB_BUILD_BENCHMARKS OFF CACHE BOOL "Disable LevelDB benchmarks")
set(LEVELDB_INSTALL OFF CACHE BOOL "Disable LevelDB install")
add_subdirectory("third_party/leveldb" EXCLUDE_FROM_ALL)
restore_compile_flags()
set(WITH_LZ4 ON)
set(WITH_ZSTD ON)
# Default to the project CPU baseline and honor RocksDB's native build opt-in.
set(PORTABLE "${HF3FS_ROCKSDB_PORTABLE}")
if(PORTABLE AND NOT FORCE_SSE42)
    # RocksDB skips the probe in portable mode but still uses a cached positive
    # result to add -mpclmul to crc32c.cc after switching from a native build.
    unset(HAVE_SSE42 CACHE)
endif()
# RocksDB declares USE_RTTI with set(CACHE), which is not covered by CMP0077.
set(USE_RTTI ON CACHE STRING "Enable RTTI in RocksDB builds")

add_subdirectory("${HF3FS_ROCKSDB_SOURCE_DIR}" third_party/rocksdb EXCLUDE_FROM_ALL)
unset(PORTABLE)
target_compile_definitions(rocksdb
    PUBLIC ROCKSDB_NAMESPACE=rocksdb_internal
    PRIVATE RegisterTtlObjects=RegisterTtlObjects_rocksdb_internal)
restore_compile_flags()
set(SCN_TESTS OFF)
set(SCN_EXAMPLES OFF)
set(SCN_BENCHMARKS OFF)
set(SCN_DOCS OFF)
set(SCN_INSTALL OFF)
set(SCN_PEDANTIC OFF)
add_subdirectory("third_party/scnlib" EXCLUDE_FROM_ALL)
restore_compile_flags()
# HF3FS_PYBIND11_STABLE_ABI builds the Python extensions against the CPython
# stable ABI (abi3), so one module covers CPython 3.12+ instead of one per
# version. It needs pybind11 >= 3.2, which dropped Python 3.8, hence the second
# submodule: the default (OFF) keeps the 2.10.0 pin and the cp38 wheels.
# Stable ABI also requires CMake >= 3.26 and pybind11's FindPython mode.
if(HF3FS_PYBIND11_STABLE_ABI)
  if(CMAKE_VERSION VERSION_LESS 3.26)
    message(FATAL_ERROR "HF3FS_PYBIND11_STABLE_ABI needs CMake >= 3.26, have ${CMAKE_VERSION}.")
  endif()
  set(PYBIND11_FINDPYTHON ON)
  set(PYBIND11_STABLE_ABI ON)
  add_subdirectory("third_party/pybind11-next" EXCLUDE_FROM_ALL)
else()
  add_subdirectory("third_party/pybind11" EXCLUDE_FROM_ALL)
endif()
restore_compile_flags()
add_subdirectory("third_party/jinja2cpp-cmake" third_party/jinja2cpp EXCLUDE_FROM_ALL)
restore_compile_flags()
add_subdirectory("third_party/toml11" EXCLUDE_FROM_ALL)
restore_compile_flags()
set(WITH_SYSTEM_ZSTD ON)
add_subdirectory("third_party/clickhouse-cpp" EXCLUDE_FROM_ALL)
restore_compile_flags()
add_subdirectory("third_party/liburing-cmake" EXCLUDE_FROM_ALL)
restore_compile_flags()
set(BUILD_TESTING "${_hf3fs_saved_build_testing}")
unset(_hf3fs_saved_build_testing)

if(_hf3fs_saved_cmp0077_defined)
    set(CMAKE_POLICY_DEFAULT_CMP0077 "${_hf3fs_saved_cmp0077}")
else()
    unset(CMAKE_POLICY_DEFAULT_CMP0077)
endif()
unset(_hf3fs_saved_cmp0077_defined)
unset(_hf3fs_saved_cmp0077)

if(_hf3fs_saved_policy_version_minimum_defined)
    set(CMAKE_POLICY_VERSION_MINIMUM "${_hf3fs_saved_policy_version_minimum}")
else()
    unset(CMAKE_POLICY_VERSION_MINIMUM)
endif()
unset(_hf3fs_saved_policy_version_minimum_defined)
unset(_hf3fs_saved_policy_version_minimum)
# RocksDB (and jinja2cpp's bundled RapidJSON) set the global launch rules to ccache whenever it is installed, which
# wraps every compile in the project. Clear them so CMAKE_<LANG>_COMPILER_LAUNCHER alone decides whether to use ccache.
set_property(GLOBAL PROPERTY RULE_LAUNCH_COMPILE "")
set_property(GLOBAL PROPERTY RULE_LAUNCH_LINK "")

add_compile_options(
    $<$<COMPILE_LANGUAGE:CXX>:-Wall>
    $<$<COMPILE_LANGUAGE:CXX>:-Wextra>
    $<$<COMPILE_LANGUAGE:CXX>:-Wpedantic>
)

if(_hf3fs_assertions_enabled)
    add_compile_definitions(_DEBUG)
endif()
unset(_hf3fs_assertions_enabled)

if(HF3FS_SHUFFLE_METHOD STREQUAL "stdshuffle")
    add_compile_definitions(USE_STD_SHUFFLE)
elseif(HF3FS_SHUFFLE_METHOD STREQUAL "g++10")
    add_compile_definitions(USE_GCC10_SHUFFLE)
elseif(HF3FS_SHUFFLE_METHOD STREQUAL "g++11")
    add_compile_definitions(USE_GCC11_SHUFFLE)
endif()

if(NOT HF3FS_EFFECTIVE_ALLOCATOR_MODE STREQUAL "DEFAULT")
    add_compile_definitions(OVERRIDE_CXX_NEW_DELETE)
    if(HF3FS_EFFECTIVE_ALLOCATOR_MODE STREQUAL "OVERRIDE_WITH_SIZE")
        add_compile_definitions(SAVE_ALLOCATE_SIZE)
    endif()
endif()

# Apply 3FS defaults only to unmodified flag sets. In particular, keep custom
# optimization levels in CMAKE_<LANG>_FLAGS_<CONFIG> intact.
foreach(_hf3fs_lang IN ITEMS CXX C)
    string(STRIP "${CMAKE_${_hf3fs_lang}_FLAGS_RELWITHDEBINFO_INIT}" _hf3fs_default_flags)
    if(CMAKE_${_hf3fs_lang}_FLAGS_RELWITHDEBINFO STREQUAL _hf3fs_default_flags)
        string(REGEX REPLACE "(^| )-O2( |$)" "\\1-O3\\2"
            CMAKE_${_hf3fs_lang}_FLAGS_RELWITHDEBINFO "${CMAKE_${_hf3fs_lang}_FLAGS_RELWITHDEBINFO}")
    endif()
    string(STRIP "${CMAKE_${_hf3fs_lang}_FLAGS_DEBUG_INIT}" _hf3fs_default_flags)
    if(CMAKE_${_hf3fs_lang}_FLAGS_DEBUG STREQUAL _hf3fs_default_flags)
        if(NOT HF3FS_SANITIZER)
            string(APPEND CMAKE_${_hf3fs_lang}_FLAGS_DEBUG " -O0")
        endif()
        string(APPEND CMAKE_${_hf3fs_lang}_FLAGS_DEBUG " -fno-inline")
    endif()
    if("${CMAKE_${_hf3fs_lang}_FLAGS_FASTDEBUG}" STREQUAL "")
        set(CMAKE_${_hf3fs_lang}_FLAGS_FASTDEBUG "-O0 -g0 -fno-inline")
    endif()
endforeach()
unset(_hf3fs_default_flags)
unset(_hf3fs_lang)

include(cmake/FoundationDB.cmake)
find_package(Threads REQUIRED)
find_package(Boost REQUIRED COMPONENTS filesystem system program_options)

include(cmake/CodeCoverage.cmake)
include(cmake/CLangFormat.cmake)
include(cmake/CLangTidy.cmake)
include(cmake/Target.cmake)
include(cmake/ClientSdk.cmake)
include(cmake/DumpConfig.cmake)
include(cmake/Jemalloc.cmake)
include(cmake/LibFuse.cmake)
include(cmake/ApacheArrow.cmake)
include(cmake/AddCrate.cmake)
include(cmake/LibErasureCode.cmake)

add_subdirectory(src)
include(cmake/Runtime.cmake)
if(BUILD_TESTING)
    add_subdirectory(tests)
endif()
if(HF3FS_BUILD_BENCHMARKS)
    add_subdirectory(benchmarks)
endif()
if(HF3FS_BUILD_TOOLS)
    add_subdirectory(tools)
endif()
