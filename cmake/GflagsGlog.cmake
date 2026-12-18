# gflags and glog are built from the third_party submodules and linked statically, so that binaries and shared
# libraries do not depend on the versions a distribution ships: the glog SONAME differs between Ubuntu releases. Both
# are static and hidden in shared libraries, since two copies of glog that share one libgflags abort when they register
# the same flags.
#
# They are built into a prefix inside the build directory while configuring. folly, RocksDB and glog itself probe these
# libraries with find modules and try-compile checks, which need the installed headers and archives. Installing them
# before any compilation also keeps the system headers of the same libraries from being used instead.

set(HF3FS_GFLAGS_GLOG_DIR "${PROJECT_BINARY_DIR}/third_party/gflags-glog")

function(hf3fs_build_while_configuring NAME)
  set(source "${PROJECT_SOURCE_DIR}/third_party/${NAME}")
  set(build "${HF3FS_GFLAGS_GLOG_DIR}/build/${NAME}")
  set(log "${HF3FS_GFLAGS_GLOG_DIR}/${NAME}.log")
  if(NOT EXISTS "${source}/CMakeLists.txt")
    message(FATAL_ERROR "Initialize ${NAME} with: git submodule update --init third_party/${NAME}")
  endif()
  hf3fs_dependency_cmake_args(args LANGUAGES C CXX SANITIZE)
  list(APPEND args
    -G "${CMAKE_GENERATOR}"
    "-DCMAKE_MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
    -DCMAKE_BUILD_TYPE=RelWithDebInfo
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON
    "-DCMAKE_INSTALL_PREFIX=${HF3FS_GFLAGS_GLOG_DIR}"
    -DCMAKE_INSTALL_LIBDIR=lib
    # Neither read nor write ~/.cmake/packages.
    -DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF
    -DCMAKE_EXPORT_NO_PACKAGE_REGISTRY=ON
    -DBUILD_SHARED_LIBS=OFF
    -DBUILD_TESTING=OFF
    ${ARGN})
  # A configure run started by make must not hand its job server to the nested build.
  set(run ${CMAKE_COMMAND} -E env --unset=MAKEFLAGS --unset=MFLAGS --unset=MAKELEVEL)
  if(HF3FS_THIRD_PARTY_POLICY_VERSION_MINIMUM)
    list(APPEND run "CMAKE_POLICY_VERSION_MINIMUM=${HF3FS_THIRD_PARTY_POLICY_VERSION_MINIMUM}")
  endif()

  # Configure again only when the arguments change; the build itself is incremental.
  set(stamp "${build}/hf3fs-configure-args")
  set(previous "")
  if(EXISTS "${stamp}")
    file(READ "${stamp}" previous)
  endif()
  if(NOT previous STREQUAL "${args}")
    message(STATUS "Configuring ${NAME} from ${source}")
    file(REMOVE_RECURSE "${build}")
    file(MAKE_DIRECTORY "${build}")
    execute_process(
      COMMAND ${run} ${CMAKE_COMMAND} -S "${source}" -B "${build}" ${args}
      RESULT_VARIABLE result OUTPUT_FILE "${log}" ERROR_FILE "${log}")
    if(result)
      message(FATAL_ERROR "Failed to configure ${NAME}, see ${log}")
    endif()
    file(WRITE "${stamp}" "${args}")
  endif()
  execute_process(
    COMMAND ${run} ${CMAKE_COMMAND} --build "${build}" --target install -j ${HF3FS_DEPENDENCY_BUILD_JOBS}
    RESULT_VARIABLE result OUTPUT_FILE "${log}" ERROR_FILE "${log}")
  if(result)
    message(FATAL_ERROR "Failed to build ${NAME}, see ${log}")
  endif()
endfunction()

hf3fs_build_while_configuring(gflags
  -DBUILD_STATIC_LIBS=ON
  -DBUILD_gflags_LIB=ON
  -DBUILD_gflags_nothreads_LIB=OFF
  -DBUILD_PACKAGING=OFF
  -DREGISTER_INSTALL_PREFIX=OFF)
set(gflags_DIR "${HF3FS_GFLAGS_GLOG_DIR}/lib/cmake/gflags" CACHE PATH "gflags built from third_party/gflags" FORCE)
# The package configuration of gflags 2.2.2 selects the single-threaded library when only static ones are installed.
set(GFLAGS_NOTHREADS OFF CACHE BOOL "Use the multi-threaded gflags library" FORCE)

# RocksDB defaults GFLAGS_USE_TARGET_NAMESPACE to ON, whereas glog expects the unnamespaced gflags target.
set(GFLAGS_USE_TARGET_NAMESPACE OFF CACHE BOOL "Use the gflags targets without a namespace" FORCE)

hf3fs_build_while_configuring(glog
  -DWITH_GFLAGS=ON
  -DWITH_GTEST=OFF
  -DWITH_PKGCONFIG=OFF
  # Stack traces come from the unwinder of libgcc. With libunwind, every shared library would need libunwind.so ahead
  # of libgcc_s, and both define the _Unwind_* functions: in a process whose libstdc++ already runs on libgcc_s
  # (Python after another C++ extension), an exception that unwinds through the library would then abort.
  -DWITH_UNWIND=OFF
  "-Dgflags_DIR=${gflags_DIR}"
  -DGFLAGS_NOTHREADS=OFF
  -DGFLAGS_USE_TARGET_NAMESPACE=OFF)
set(glog_DIR "${HF3FS_GFLAGS_GLOG_DIR}/lib/cmake/glog" CACHE PATH "glog built from third_party/glog" FORCE)

# Everything that looks for the packages finds these through gflags_DIR and glog_DIR.
find_package(gflags CONFIG REQUIRED)
find_package(glog CONFIG REQUIRED)
get_target_property(HF3FS_GLOG_LINK_LIBRARIES glog::glog INTERFACE_LINK_LIBRARIES)
if(NOT TARGET gflags OR NOT HF3FS_GLOG_LINK_LIBRARIES MATCHES "(^|;)gflags(;|$)")
  message(FATAL_ERROR "glog must link the gflags target, not ${HF3FS_GLOG_LINK_LIBRARIES}")
endif()
if(HF3FS_GLOG_LINK_LIBRARIES MATCHES "unwind")
  message(FATAL_ERROR "glog must not link libunwind: ${HF3FS_GLOG_LINK_LIBRARIES}")
endif()

# folly's find module searches the system directories first.
set(GLOG_LIBRARY_RELEASE glog::glog CACHE STRING "glog built from third_party/glog" FORCE)
set(GLOG_LIBRARY_DEBUG glog::glog CACHE STRING "glog built from third_party/glog" FORCE)
set(GLOG_INCLUDE_DIR "${HF3FS_GFLAGS_GLOG_DIR}/include" CACHE PATH "glog built from third_party/glog" FORCE)

# Keep both out of the dynamic symbol tables: each shared library then uses its own copy, whatever else the process
# loads. This applies to every link in the tree instead of following the imported targets, so that it does not depend
# on which of their names a dependency links.
add_link_options("LINKER:--exclude-libs=libgflags.a" "LINKER:--exclude-libs=libglog.a")
