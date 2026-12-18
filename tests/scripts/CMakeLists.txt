add_custom_target(fdb_loopback ALL DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/fdb_loopback.sh)
add_custom_command(
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/fdb_loopback.sh
    COMMAND "${CMAKE_COMMAND}" -E create_symlink "${CMAKE_CURRENT_SOURCE_DIR}/fdb_loopback.sh"
                                                  "${CMAKE_CURRENT_BINARY_DIR}/fdb_loopback.sh"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/fdb_loopback.sh"
    VERBATIM)

add_test(NAME test_cmake_options COMMAND "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_SOURCE_DIR}/test_cmake_options.cmake")
add_test(NAME test_build_crates COMMAND "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_SOURCE_DIR}/test_build_crates.cmake")
