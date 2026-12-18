include(ExternalProject)

if(TARGET_ARCH STREQUAL "x86")
  find_program(NASM_EXECUTABLE nasm)
  if(NOT NASM_EXECUTABLE)
    message(WARNING "nasm not found; building ISA-L / erasure-coding targets on x86_64 requires nasm")
  endif()
endif()

set(ISAL_DIR "${PROJECT_BINARY_DIR}/third_party/isa-l")
hf3fs_dependency_cmake_args(_hf3fs_isal_cmake_args LANGUAGES C)
list(APPEND _hf3fs_isal_cmake_args
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON
  -DCMAKE_INSTALL_PREFIX=<INSTALL_DIR> -DCMAKE_INSTALL_LIBDIR=lib
  -DBUILD_SHARED_LIBS=OFF -DISAL_BUILD_ISAL_SHIM=OFF
  -DISAL_BUILD_TESTS=OFF -DISAL_BUILD_PERF_TESTS=OFF)
# Use the upstream CMake project in its own scope. Its installed headers
# are also needed by liberasurecode's configure checks.
ExternalProject_Add(ISAL_project
  SOURCE_DIR "${PROJECT_SOURCE_DIR}/third_party/isa-l"
  INSTALL_DIR "${ISAL_DIR}"
  CMAKE_ARGS ${_hf3fs_isal_cmake_args}
  BUILD_COMMAND "${CMAKE_COMMAND}" -E env --unset=MAKEFLAGS --unset=MFLAGS --unset=MAKELEVEL
                "${CMAKE_COMMAND}" --build <BINARY_DIR> --target install -j ${HF3FS_DEPENDENCY_BUILD_JOBS}
  BUILD_BYPRODUCTS "${ISAL_DIR}/lib/libisal.a" "${ISAL_DIR}/include/isa-l.h"
  INSTALL_COMMAND "")
unset(_hf3fs_isal_cmake_args)
file(GLOB_RECURSE ISAL_INPUTS CONFIGURE_DEPENDS
  "${PROJECT_SOURCE_DIR}/third_party/isa-l/*.c" "${PROJECT_SOURCE_DIR}/third_party/isa-l/*.h"
  "${PROJECT_SOURCE_DIR}/third_party/isa-l/*.asm" "${PROJECT_SOURCE_DIR}/third_party/isa-l/*.S"
  "${PROJECT_SOURCE_DIR}/third_party/isa-l/*.inc" "${PROJECT_SOURCE_DIR}/third_party/isa-l/*.cmake"
  "${PROJECT_SOURCE_DIR}/third_party/isa-l/*.in" "${PROJECT_SOURCE_DIR}/third_party/isa-l/CMakeLists.txt")
ExternalProject_Add_StepDependencies(ISAL_project build ${ISAL_INPUTS})

add_library(isal STATIC IMPORTED)
set_target_properties(isal PROPERTIES IMPORTED_LOCATION "${ISAL_DIR}/lib/libisal.a")
add_dependencies(isal ISAL_project)
file(MAKE_DIRECTORY "${ISAL_DIR}/include")
target_include_directories(isal SYSTEM INTERFACE "${ISAL_DIR}/include")
# Keep the embedded implementation private when loaded beside other ISA-L users.
target_link_options(isal INTERFACE "LINKER:--exclude-libs=libisal.a")
