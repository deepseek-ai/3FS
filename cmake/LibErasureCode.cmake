include("${CMAKE_CURRENT_LIST_DIR}/ISAL.cmake")
find_program(MAKE_EXECUTABLE NAMES make gmake REQUIRED)
find_program(AUTORECONF_EXECUTABLE autoreconf)
find_program(LIBTOOLIZE_EXECUTABLE NAMES libtoolize glibtoolize)
if(NOT AUTORECONF_EXECUTABLE OR NOT LIBTOOLIZE_EXECUTABLE)
  message(WARNING "autoreconf or libtoolize not found; building liberasurecode / erasure-coding targets requires autoconf, automake, and libtool")
endif()

# autoreconf generates files alongside Makefile.am. Stage links to the
# vendored sources so it writes only into this build tree.
hf3fs_stage_sources(liberasurecode ec_source)
set(ec_prefix "${PROJECT_BINARY_DIR}/third_party/liberasurecode")
set(ec_libraries erasurecode nullcode Xorcode erasurecode_rs_vand)
set(ec_archives "")
foreach(lib IN LISTS ec_libraries)
  list(APPEND ec_archives "${ec_prefix}/lib/lib${lib}.a")
endforeach()

set(_hf3fs_ec_cflags "")
if(FRAME_POINTER_FLAGS)
  set(_hf3fs_ec_cflags "CFLAGS=-g -O2 ${FRAME_POINTER_FLAGS}")
endif()

ExternalProject_Add(LibErasureCode_project
  DEPENDS ISAL_project
  SOURCE_DIR "${ec_source}"
  INSTALL_DIR "${ec_prefix}"
  CONFIGURE_COMMAND "${CMAKE_COMMAND}" -E chdir <SOURCE_DIR> ./autogen.sh
  COMMAND "${CMAKE_COMMAND}" -E env --unset=MAKEFLAGS --unset=MFLAGS --unset=MAKELEVEL
          <SOURCE_DIR>/configure --prefix=<INSTALL_DIR> --with-pic --disable-shared
          "CC=${CMAKE_C_COMPILER}" ${_hf3fs_ec_cflags}
          "CPPFLAGS=-I${ISAL_DIR}/include"
          "LDFLAGS=-L${ISAL_DIR}/lib" "LIBS=-l:libisal.a"
  # Libtool does not relink existing archives when only LIBS changes.
  COMMAND "${CMAKE_COMMAND}" -E env --unset=MAKEFLAGS --unset=MFLAGS --unset=MAKELEVEL
          "${MAKE_EXECUTABLE}" -j ${HF3FS_DEPENDENCY_BUILD_JOBS} clean
  BUILD_COMMAND "${CMAKE_COMMAND}" -E env --unset=MAKEFLAGS --unset=MFLAGS --unset=MAKELEVEL
          "${MAKE_EXECUTABLE}" -j ${HF3FS_DEPENDENCY_BUILD_JOBS} install
  BUILD_BYPRODUCTS "${ec_prefix}/include/liberasurecode/erasurecode.h" ${ec_archives}
  INSTALL_COMMAND "")
unset(_hf3fs_ec_cflags)

set(ec_inputs "${PROJECT_SOURCE_DIR}/third_party/liberasurecode")
file(GLOB_RECURSE ec_config CONFIGURE_DEPENDS
  "${ec_inputs}/*.am" "${ec_inputs}/*.ac" "${ec_inputs}/*.m4" "${ec_inputs}/*.in")
file(GLOB_RECURSE ec_code CONFIGURE_DEPENDS "${ec_inputs}/src/*.c" "${ec_inputs}/include/*.h")
ExternalProject_Add_StepDependencies(LibErasureCode_project configure
  "${ec_source_STAMP}" "${ec_inputs}/autogen.sh" "${ec_inputs}/get_flags_from_cpuid.c" ${ec_config})
ExternalProject_Add_StepDependencies(LibErasureCode_project build ${ec_code})

add_library(liberasurecode INTERFACE)
foreach(lib IN LISTS ec_libraries)
  add_library(lib${lib}_static STATIC IMPORTED)
  add_dependencies(lib${lib}_static LibErasureCode_project)
  set_target_properties(lib${lib}_static PROPERTIES IMPORTED_LOCATION "${ec_prefix}/lib/lib${lib}.a")
  target_link_libraries(liberasurecode INTERFACE lib${lib}_static)
endforeach()
target_include_directories(liberasurecode SYSTEM INTERFACE "${ec_prefix}/include")
target_link_libraries(liberasurecode INTERFACE isal z m pthread ${CMAKE_DL_LIBS})
