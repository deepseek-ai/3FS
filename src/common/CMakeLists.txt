include(${PROJECT_SOURCE_DIR}/cmake/GitVersion.cmake)
CheckGitSetup(${PROJECT_SOURCE_DIR})

add_crate(crc32c_ffi PRIVATE_HEADERS)

if(NOT EXISTS "${PROJECT_SOURCE_DIR}/third_party/googletest/googletest/include/gtest/gtest_prod.h")
    message(FATAL_ERROR
        "Missing gtest/gtest_prod.h in third_party/googletest. "
        "Initialize it with: git submodule update --init third_party/googletest")
endif()

target_add_lib(common memory-common version-info folly hf3fs::numa hf3fs::ibverbs scn::scn clickhouse-cpp-lib-static jinja2cpp toml11 libzstd_static 3fs_liburing crc32c_ffi)
target_compile_definitions(common PUBLIC HF3FS_ENABLE_GDR=$<BOOL:${HF3FS_ENABLE_GDR}>)
target_include_directories(common SYSTEM PUBLIC
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/third_party/googletest/googletest/include>")
target_include_directories(common PRIVATE "${CXXBRIDGE_DIR}")
add_dependencies(common MonitorCollectorService-fbs)
target_sources(common PRIVATE utils/Linenoise.c)
