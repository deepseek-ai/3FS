set(KVCACHE_LIB_DEPS kvcache-client mgmtd-client mgmtd-stub stubs-common storage-client common hf3fs::numa)
target_add_lib(kvcache-lib ${KVCACHE_LIB_DEPS})

# libhf3fs_kvcache.so: the C++ SDK shared library, also linkable from Rust FFI consumers.
# All dependencies, including the Rust crates in common (crc32c_ffi), are linked in and hidden,
# so the consumer sees only the KvCacheLib facade and its own Rust runtime cannot clash with ours.
#
# Skipped with OVERRIDE_CXX_NEW_DELETE: the SDK would allocate the objects it returns (results,
# Status messages) with its hidden operator new, and the consumer would free them with its own.
if(NOT HF3FS_EFFECTIVE_ALLOCATOR_MODE STREQUAL "DEFAULT")
  message(STATUS "hf3fs_kvcache_shared is not built with HF3FS_ALLOCATOR_MODE=${HF3FS_EFFECTIVE_ALLOCATOR_MODE}")
  return()
endif()

file(GLOB KVCACHE_SDK_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/*.cc)
add_library(hf3fs_kvcache_shared SHARED ${KVCACHE_SDK_SOURCES})
target_include_directories(hf3fs_kvcache_shared
  PRIVATE
  $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
  $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}>
  $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}/src>
  $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}>)
target_link_libraries(hf3fs_kvcache_shared PRIVATE ${KVCACHE_LIB_DEPS})
set_target_properties(hf3fs_kvcache_shared PROPERTIES OUTPUT_NAME hf3fs_kvcache)

# Exports: declarations marked HF3FS_KVCACHE_API (KvCacheExport.h) plus whitelist hf3fs_kvcache.map,
# -Bsymbolic-functions, --exclude-libs,ALL, and scoped $ORIGIN DT_RPATH.
hf3fs_configure_client_dso(hf3fs_kvcache_shared
  VERSION_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/hf3fs_kvcache.map"
  RPATH "$ORIGIN")

# Package only the runtime libraries actually needed by the SDK. The host
# supplies the C++ runtime, base compression libraries and RDMA drivers.
install(TARGETS hf3fs_kvcache_shared RUNTIME_DEPENDENCY_SET kvcache_runtime
  LIBRARY DESTINATION lib COMPONENT kvcache_sdk EXCLUDE_FROM_ALL)
install(RUNTIME_DEPENDENCY_SET kvcache_runtime
  PRE_INCLUDE_REGEXES "^lib(double-conversion|event-2[.]1|lz4|numa)[.]so[.]"
  PRE_EXCLUDE_REGEXES ".*"
  LIBRARY DESTINATION lib COMPONENT kvcache_sdk EXCLUDE_FROM_ALL)
install(FILES "$<TARGET_FILE:hf3fs_jemalloc_shared>" DESTINATION lib COMPONENT kvcache_sdk EXCLUDE_FROM_ALL)
install(FILES KvCacheLib.h SmallBytesKey.h KvCacheExport.h DESTINATION include COMPONENT kvcache_sdk EXCLUDE_FROM_ALL)
