target_add_lib(hf3fs_fuse common core-app meta-client storage-client blobdir-client libfuse_static client-lib-common)
target_add_bin(hf3fs_fuse_main hf3fs_fuse.cpp hf3fs_fuse jemalloc)

target_compile_definitions(hf3fs_fuse PUBLIC ENABLE_FUSE_APPLICATION)

# Read-only FUSE: a separate library and binary with FUSE_READ_ONLY defined.
# The hf3fs_fuse_ro library reuses the same source files as hf3fs_fuse but
# compiles them with -DFUSE_READ_ONLY. Namespace mutations are unregistered;
# write accepts only the JSON command transport, whose operations remain read-only.
file(GLOB_RECURSE FUSE_SOURCES CONFIGURE_DEPENDS RELATIVE ${CMAKE_CURRENT_SOURCE_DIR} "*.cc" "*.h")
add_library(hf3fs_fuse_ro STATIC ${FUSE_SOURCES})
target_include_directories(hf3fs_fuse_ro
    PUBLIC
        $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
        $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}>
        $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}/src>
        $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}>
)
target_link_libraries(hf3fs_fuse_ro PUBLIC common core-app meta-client storage-client blobdir-client libfuse_static client-lib-common)
target_compile_definitions(hf3fs_fuse_ro PUBLIC FUSE_READ_ONLY ENABLE_FUSE_APPLICATION)
target_add_bin(hf3fs_fuse_ro_main hf3fs_fuse.cpp hf3fs_fuse_ro jemalloc)
