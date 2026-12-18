target_add_lib(blob-kv-lib blob-kv-runtime)

# Skipped with OVERRIDE_CXX_NEW_DELETE: the SDK would allocate the objects it returns
# with its hidden operator new, and the consumer would free them with its own.
if(NOT HF3FS_EFFECTIVE_ALLOCATOR_MODE STREQUAL "DEFAULT")
  message(STATUS "hf3fs_blob_kv_shared is not built with HF3FS_ALLOCATOR_MODE=${HF3FS_EFFECTIVE_ALLOCATOR_MODE}")
  return()
endif()

# Shared runtime for the C++ SDK. Third-party libraries, including
# liberasurecode, are linked statically with PIC just like the existing
# hf3fs_api_shared runtime.
add_library(hf3fs_blob_kv_shared SHARED
  BlobKvLib.cc
  BlobKvLib.h
  BlobKvLibTypes.cc
  BlobKvLibTypes.h)

target_include_directories(hf3fs_blob_kv_shared
  PUBLIC
  $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
  $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}>
  $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}/src>
  $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}>)

target_link_libraries(hf3fs_blob_kv_shared PRIVATE blob-kv-runtime)

set_target_properties(hf3fs_blob_kv_shared PROPERTIES OUTPUT_NAME hf3fs_blob_kv)
hf3fs_configure_client_dso(hf3fs_blob_kv_shared
  VERSION_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/hf3fs_blob_kv.map"
  RPATH "$ORIGIN")

add_library(hf3fs::blob_kv ALIAS hf3fs_blob_kv_shared)

install(TARGETS hf3fs_blob_kv_shared
  LIBRARY DESTINATION lib
  COMPONENT blobkv_cpp
  EXCLUDE_FROM_ALL)
install(FILES BlobKvLib.h BlobKvLibTypes.h
  DESTINATION include/hf3fs/blob_kv
  COMPONENT blobkv_cpp
  EXCLUDE_FROM_ALL)
