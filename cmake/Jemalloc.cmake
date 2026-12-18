include(ExternalProject)
set(JEMALLOC_DIR "${PROJECT_BINARY_DIR}/third_party/jemalloc")
set(JEMALLOC_SOURCE_DIR "${PROJECT_SOURCE_DIR}/third_party/jemalloc")
if(NOT EXISTS "${JEMALLOC_SOURCE_DIR}/configure.ac")
  message(FATAL_ERROR "Initialize jemalloc with: git submodule update --init third_party/jemalloc")
endif()
find_program(AUTOCONF_EXECUTABLE autoconf REQUIRED)
find_program(MAKE_EXECUTABLE NAMES make gmake REQUIRED)

set(_jemalloc_options)
if(HF3FS_SANITIZER)
  set(_jemalloc_options EXCLUDE_FROM_ALL TRUE)
endif()

# Generate configure in the binary directory, then point it at the read-only
# submodule. autogen.sh also runs configure in the checkout, so skip it.
ExternalProject_Add(Hf3fsJemalloc_project
  ${_jemalloc_options}
  SOURCE_DIR "${JEMALLOC_SOURCE_DIR}"
  INSTALL_DIR "${JEMALLOC_DIR}"
  CONFIGURE_COMMAND "${AUTOCONF_EXECUTABLE}" -I <SOURCE_DIR> -o configure <SOURCE_DIR>/configure.ac
  # Dynamic TLS can recurse through glibc's DTV when jemalloc interposes free().
  COMMAND "${CMAKE_COMMAND}" -E env --unset=MAKEFLAGS --unset=MFLAGS --unset=MAKELEVEL
          ./configure --srcdir=<SOURCE_DIR> --prefix=<INSTALL_DIR> --with-lg-page=16
          --disable-cxx --enable-prof --enable-initial-exec-tls --disable-static
          "CC=${CMAKE_C_COMPILER}" "EXTRA_CFLAGS=${FRAME_POINTER_FLAGS}"
  BUILD_COMMAND "${CMAKE_COMMAND}" -E env --unset=MAKEFLAGS --unset=MFLAGS --unset=MAKELEVEL
          "${MAKE_EXECUTABLE}" -j ${HF3FS_DEPENDENCY_BUILD_JOBS} install_include install_lib_shared
  BUILD_BYPRODUCTS "${JEMALLOC_DIR}/include/jemalloc/jemalloc.h" "${JEMALLOC_DIR}/lib/libjemalloc.so.2"
  INSTALL_COMMAND "")
unset(_jemalloc_options)
ExternalProject_Add_StepDependencies(Hf3fsJemalloc_project configure
  "${JEMALLOC_SOURCE_DIR}/configure.ac" "${JEMALLOC_SOURCE_DIR}/Makefile.in")

add_library(hf3fs_jemalloc_shared SHARED IMPORTED)
add_dependencies(hf3fs_jemalloc_shared Hf3fsJemalloc_project)
set_target_properties(hf3fs_jemalloc_shared PROPERTIES IMPORTED_LOCATION "${JEMALLOC_DIR}/lib/libjemalloc.so.2")
file(MAKE_DIRECTORY "${JEMALLOC_DIR}/include")
target_include_directories(hf3fs_jemalloc_shared INTERFACE "${JEMALLOC_DIR}/include")

if(HF3FS_SANITIZER)
  # Let the sanitizer intercept allocations without jemalloc interposing them.
  add_library(jemalloc INTERFACE)
  message(STATUS "jemalloc: disabled for ${HF3FS_SANITIZER} build")
else()
  add_library(jemalloc ALIAS hf3fs_jemalloc_shared)
endif()
