if(_hf3fs_debug_build)
    set(CARGO_PROFILE dev)
    set(CARGO_OUTPUT_DIR "${HF3FS_CARGO_TARGET_DIR}/debug")
elseif(CMAKE_BUILD_TYPE_UC STREQUAL "RELWITHDEBINFO")
    set(CARGO_PROFILE release-cmake)
    set(CARGO_OUTPUT_DIR "${HF3FS_CARGO_TARGET_DIR}/release-cmake")
else()
    set(CARGO_PROFILE release)
    set(CARGO_OUTPUT_DIR "${HF3FS_CARGO_TARGET_DIR}/release")
endif()
set(CXXBRIDGE_DIR "${HF3FS_CARGO_TARGET_DIR}/cxxbridge")
find_program(CARGO_EXECUTABLE cargo REQUIRED)

# Cargo owns dependency tracking and workspace feature resolution. Give all
# crates a single producer, including recovery after a CMake clean.
set(CXXBRIDGE_CRATES crc32c_ffi chunk_engine)
foreach(crate IN LISTS CXXBRIDGE_CRATES)
    list(APPEND cargo_outputs
        "${CARGO_OUTPUT_DIR}/lib${crate}.a"
        "${CXXBRIDGE_DIR}/${crate}/src/cxx.rs.h"
        "${CXXBRIDGE_DIR}/${crate}/src/cxx.rs.cc")
endforeach()
add_custom_target(cargo_build_all ALL
    COMMAND "${CMAKE_COMMAND}" "-DCARGO=${CARGO_EXECUTABLE}" "-DPROFILE=${CARGO_PROFILE}"
            "-DTARGET_DIR=${HF3FS_CARGO_TARGET_DIR}" "-DCRATES=${CXXBRIDGE_CRATES}"
            "-DC_COMPILER=${CMAKE_C_COMPILER}" "-DCXX_COMPILER=${CMAKE_CXX_COMPILER}"
            "-DTARGET_ARCH=${TARGET_ARCH}" "-DCXX_COMPILER_ID=${CMAKE_CXX_COMPILER_ID}"
            "-DLLD_LINKER=${HF3FS_LLD_LINKER}"
            "-DJOBS=${HF3FS_DEPENDENCY_BUILD_JOBS}"
            "-DHF3FS_ENABLE_FRAME_POINTER=${HF3FS_ENABLE_FRAME_POINTER}"
            "-DHF3FS_ENABLE_LTO=${CMAKE_INTERPROCEDURAL_OPTIMIZATION}"
            -P "${CMAKE_CURRENT_LIST_DIR}/BuildCrates.cmake"
    BYPRODUCTS ${cargo_outputs} "${CARGO_OUTPUT_DIR}/trash_cli" "${CARGO_OUTPUT_DIR}/trash_cleaner"
               "${CARGO_OUTPUT_DIR}/hf3fs-webui"
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    VERBATIM)

function(add_crate name)
    cmake_parse_arguments(CRATE "PRIVATE_HEADERS" "" "" ${ARGN})
    set(scope PUBLIC)
    if(CRATE_PRIVATE_HEADERS)
        set(scope PRIVATE)
    endif()
    set(bridge "${CXXBRIDGE_DIR}/${name}/src/cxx.rs.cc")
    set_source_files_properties("${bridge}" PROPERTIES GENERATED TRUE)
    add_library(${name} STATIC "${bridge}")
    add_dependencies(${name} cargo_build_all)
    target_link_libraries(${name} PUBLIC pthread dl "${CARGO_OUTPUT_DIR}/lib${name}.a")
    target_include_directories(${name} ${scope} "${CXXBRIDGE_DIR}")
    target_compile_options(${name} ${scope} $<$<CXX_COMPILER_ID:Clang,AppleClang>:-Wno-dollar-in-identifier-extension>)
endfunction()
