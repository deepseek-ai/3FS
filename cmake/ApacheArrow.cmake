include(ExternalProject)

# Prefer Arrow's own mirror because the CI runner can time out reaching the
# Apache archive. Both serve the release tarball pinned in Arrow's versions.txt.
set(arrow_thrift_urls
  "https://apache.jfrog.io/artifactory/arrow/thirdparty/7.0.0/thrift-0.16.0.tar.gz"
  "https://archive.apache.org/dist/thrift/0.16.0/thrift-0.16.0.tar.gz")
if(NOT "$ENV{ARROW_THRIFT_URL}" STREQUAL "")
  set(arrow_thrift_urls "$ENV{ARROW_THRIFT_URL}")
endif()
# Pass Arrow's URL list as one environment variable through ExternalProject.
list(JOIN arrow_thrift_urls "|" arrow_thrift_url)
set(_hf3fs_arrow_env "ARROW_THRIFT_URL=${arrow_thrift_url}")
set(_hf3fs_arrow_build_env "${CMAKE_COMMAND}" -E env --unset=MAKEFLAGS --unset=MFLAGS --unset=MAKELEVEL)
if(HF3FS_THIRD_PARTY_POLICY_VERSION_MINIMUM)
  list(APPEND _hf3fs_arrow_env "CMAKE_POLICY_VERSION_MINIMUM=${HF3FS_THIRD_PARTY_POLICY_VERSION_MINIMUM}")
  list(APPEND _hf3fs_arrow_build_env "CMAKE_POLICY_VERSION_MINIMUM=${HF3FS_THIRD_PARTY_POLICY_VERSION_MINIMUM}")
endif()
hf3fs_dependency_cmake_args(_hf3fs_arrow_cmake_args LANGUAGES C CXX)
list(APPEND _hf3fs_arrow_cmake_args
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=<INSTALL_DIR> -DCMAKE_INSTALL_LIBDIR=lib
  -DARROW_USE_CCACHE=OFF -DARROW_USE_SCCACHE=OFF -DARROW_DEPENDENCY_SOURCE=BUNDLED
  -DARROW_BUILD_STATIC=ON -DARROW_BUILD_SHARED=OFF -DARROW_JEMALLOC=OFF
  -DARROW_SIMD_LEVEL=DEFAULT -DARROW_BUILD_EXAMPLES=OFF
  -DARROW_PARQUET=ON -DARROW_CSV=ON -DARROW_WITH_ZSTD=ON -DARROW_WITH_LZ4=ON -DARROW_WITH_ZLIB=ON)
set(arrow_prefix "${PROJECT_BINARY_DIR}/third_party/arrow")
set(arrow_revision b7d2f7ffca66c868bd2fce5b3749c6caa002a7f0)
ExternalProject_Add(apache-arrow-cpp
  PREFIX "${arrow_prefix}"
  URL "https://github.com/apache/arrow/archive/${arrow_revision}.tar.gz"
  URL_HASH SHA256=4b769f863b00125f7f5adb587d434b4db1c469025fd9bd203c973990095644b1
  INSTALL_DIR "${arrow_prefix}"
  LIST_SEPARATOR "|"
  CONFIGURE_COMMAND "${CMAKE_COMMAND}" -E env --unset=MAKEFLAGS --unset=MFLAGS --unset=MAKELEVEL ${_hf3fs_arrow_env}
    "${CMAKE_COMMAND}" -S <SOURCE_DIR>/cpp -B <BINARY_DIR> -G "${CMAKE_GENERATOR}"
    ${_hf3fs_arrow_cmake_args}
  BUILD_COMMAND ${_hf3fs_arrow_build_env} "${CMAKE_COMMAND}" --build <BINARY_DIR> --target install -j ${HF3FS_ARROW_BUILD_JOBS}
  BUILD_BYPRODUCTS <INSTALL_DIR>/lib/libarrow.a <INSTALL_DIR>/lib/libparquet.a
                   <INSTALL_DIR>/lib/libarrow_bundled_dependencies.a
  INSTALL_COMMAND "")
unset(_hf3fs_arrow_env)
unset(_hf3fs_arrow_build_env)
unset(_hf3fs_arrow_cmake_args)

add_library(apache_arrow_static INTERFACE)
foreach(lib IN ITEMS parquet arrow arrow_bundled_dependencies)
  add_library(${lib}_static STATIC IMPORTED)
  set_target_properties(${lib}_static PROPERTIES IMPORTED_LOCATION "${arrow_prefix}/lib/lib${lib}.a")
  add_dependencies(${lib}_static apache-arrow-cpp)
  target_link_libraries(apache_arrow_static INTERFACE ${lib}_static)
endforeach()
target_include_directories(apache_arrow_static SYSTEM INTERFACE "${arrow_prefix}/include")
