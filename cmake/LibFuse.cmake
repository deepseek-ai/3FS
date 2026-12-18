include(ExternalProject)
set(LIBFUSE_VERSION "3.17.4")
set(FUSE_PREFIX "${PROJECT_BINARY_DIR}/third_party/libfuse")
set(fuse_bin "${PROJECT_BINARY_DIR}/bin")
find_program(MESON_EXECUTABLE meson)
find_program(NINJA_EXECUTABLE ninja)
if(MESON_EXECUTABLE AND NINJA_EXECUTABLE)
    if(CMAKE_BUILD_TYPE_UC MATCHES "^(DEBUG|FASTDEBUG)$")
        set(_libfuse_build_type debug)
    elseif(CMAKE_BUILD_TYPE_UC STREQUAL "RELWITHDEBINFO")
        set(_libfuse_build_type debugoptimized)
    elseif(CMAKE_BUILD_TYPE_UC STREQUAL "RELEASE")
        set(_libfuse_build_type release)
    elseif(CMAKE_BUILD_TYPE_UC STREQUAL "MINSIZEREL")
        set(_libfuse_build_type minsize)
    else()
        set(_libfuse_build_type plain)
    endif()
    set(_libfuse_configure_cmd
        "${CMAKE_COMMAND}" "-DMESON=${MESON_EXECUTABLE}" "-DC_COMPILER=${CMAKE_C_COMPILER}"
        "-DBINARY_DIR=<BINARY_DIR>" "-DSOURCE_DIR=<SOURCE_DIR>" "-DINSTALL_DIR=<INSTALL_DIR>"
        "-DBUILD_TYPE=${_libfuse_build_type}"
        "-DFRAME_POINTER_FLAGS=${FRAME_POINTER_FLAGS}"
        -P "${CMAKE_CURRENT_LIST_DIR}/ConfigureLibFuse.cmake")
    set(_libfuse_build_cmd
        "${CMAKE_COMMAND}" -E env --unset=MAKEFLAGS --unset=MFLAGS --unset=MAKELEVEL
        "${NINJA_EXECUTABLE}" -j ${HF3FS_DEPENDENCY_BUILD_JOBS} -C <BINARY_DIR>)
else()
    message(WARNING "meson or ninja not found; building libfuse / FUSE targets requires meson and ninja")
    set(_libfuse_configure_cmd
        "${CMAKE_COMMAND}" -E echo "ERROR: Building libfuse requires both meson and ninja (install meson and ninja-build)."
        COMMAND "${CMAKE_COMMAND}" -E false)
    set(_libfuse_build_cmd "${CMAKE_COMMAND}" -E false)
endif()
ExternalProject_Add(libfuse_project
    PREFIX "${FUSE_PREFIX}"
    URL "https://github.com/libfuse/libfuse/archive/refs/tags/fuse-${LIBFUSE_VERSION}.tar.gz"
    URL_HASH SHA256=dd21d1545c05e73ada594b93fe593351b7dbf10940fd93b934b9395513108b34
    CONFIGURE_COMMAND ${_libfuse_configure_cmd}
    BUILD_COMMAND ${_libfuse_build_cmd}
    BUILD_BYPRODUCTS <BINARY_DIR>/util/fusermount3 <BINARY_DIR>/lib/libfuse3.a <BINARY_DIR>/libfuse_config.h
    INSTALL_COMMAND "")
ExternalProject_Add_StepDependencies(libfuse_project configure "${CMAKE_CURRENT_LIST_DIR}/ConfigureLibFuse.cmake")
unset(_libfuse_build_type)
unset(_libfuse_configure_cmd)
unset(_libfuse_build_cmd)

# Skip Meson's system install hooks.
ExternalProject_Get_Property(libfuse_project SOURCE_DIR BINARY_DIR)
add_custom_command(
    OUTPUT "${fuse_bin}/fusermount3"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${fuse_bin}"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${BINARY_DIR}/util/fusermount3" "${fuse_bin}/fusermount3"
    DEPENDS libfuse_project "${BINARY_DIR}/util/fusermount3"
    VERBATIM)
add_custom_target(libfuse ALL DEPENDS "${fuse_bin}/fusermount3")

add_library(libfuse_static INTERFACE)
add_dependencies(libfuse_static libfuse)
target_include_directories(libfuse_static INTERFACE "${SOURCE_DIR}/include" "${BINARY_DIR}" "${BINARY_DIR}/include")
target_link_libraries(libfuse_static INTERFACE "${BINARY_DIR}/lib/libfuse3.a" ${CMAKE_DL_LIBS})
