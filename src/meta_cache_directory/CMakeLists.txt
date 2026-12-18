file(GLOB_RECURSE COMMON_FILES CONFIGURE_DEPENDS RELATIVE ${CMAKE_CURRENT_SOURCE_DIR}
     "common/*.cc" "common/*.h")
add_library(meta_cache_directory_common STATIC ${COMMON_FILES})
target_include_directories(meta_cache_directory_common
    PUBLIC
        $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
        $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}>
        $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}/src>
        $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}>
)
# The client and server share the protocol and FDB control records.
target_link_libraries(meta_cache_directory_common PUBLIC common fdb)

add_subdirectory(client)
add_subdirectory(server)

target_add_bin(meta_cache_directory_main "main.cpp" meta_cache_directory_server jemalloc)
