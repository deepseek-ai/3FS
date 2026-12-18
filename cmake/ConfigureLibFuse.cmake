if(NOT BUILD_TYPE)
    message(FATAL_ERROR "BUILD_TYPE is required")
endif()

unset(ENV{MAKEFLAGS})
unset(ENV{MFLAGS})
unset(ENV{MAKELEVEL})
set(ENV{CC} "${C_COMPILER}")
set(args setup)
if(EXISTS "${BINARY_DIR}/meson-private/coredata.dat")
    list(APPEND args --wipe)
endif()
list(APPEND args "${BINARY_DIR}" "${SOURCE_DIR}" "--prefix=${INSTALL_DIR}"
    "--buildtype=${BUILD_TYPE}" --default-library=static -Dtests=false -Dexamples=false
    "-Dc_args=${FRAME_POINTER_FLAGS}")
execute_process(COMMAND "${MESON}" ${args} COMMAND_ERROR_IS_FATAL ANY)
