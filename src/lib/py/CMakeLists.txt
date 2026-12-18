pybind11_add_module(hf3fs_py_fuse_io fuse_io_binding.cc)

target_compile_definitions(hf3fs_py_fuse_io
                           PRIVATE) # VERSION_INFO=${PYCLIENT_VERSION_INFO})

target_include_directories(hf3fs_py_fuse_io
  PRIVATE
  $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
  $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}>
  $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}/src>
  $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}>
  )
target_link_libraries(hf3fs_py_fuse_io PRIVATE hf3fs_api_shared)

# Uuid parsing uses Folly logging. Link the archive directly to avoid importing
# Folly's full link interface. GflagsGlog.cmake already hides glog and gflags.
if(TARGET folly)
  target_include_directories(hf3fs_py_fuse_io SYSTEM PRIVATE $<TARGET_PROPERTY:folly,INTERFACE_INCLUDE_DIRECTORIES>)
  target_link_libraries(hf3fs_py_fuse_io PRIVATE $<TARGET_FILE:folly> ${DOUBLE_CONVERSION_LIBRARY})
  target_link_options(hf3fs_py_fuse_io PRIVATE "LINKER:--exclude-libs=$<TARGET_FILE_NAME:folly>")
endif()
if(TARGET glog::glog)
  target_link_libraries(hf3fs_py_fuse_io PRIVATE glog::glog)
endif()
if(TARGET fmt)
  target_link_libraries(hf3fs_py_fuse_io PRIVATE fmt)
  target_link_options(hf3fs_py_fuse_io PRIVATE "LINKER:--exclude-libs=$<TARGET_FILE_NAME:fmt>")
endif()

pybind11_add_module(hf3fs_py_high_level high_level_binding.cc)

target_compile_definitions(hf3fs_py_high_level
                           PRIVATE) # VERSION_INFO=${PYCLIENT_VERSION_INFO})

target_include_directories(hf3fs_py_high_level
  PRIVATE
  $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
  $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}>
  $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}/src>
  $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}>
  )
target_link_libraries(hf3fs_py_high_level PRIVATE hf3fs_api_shared)

# Bindings instantiate Boost exception types in their own objects. Keep those
# symbols private using the same rules as the API library.
set(api_map "${CMAKE_CURRENT_SOURCE_DIR}/../api/hf3fs_api_shared.map")
foreach(module IN ITEMS hf3fs_py_fuse_io hf3fs_py_high_level)
  set_property(TARGET ${module} APPEND PROPERTY LINK_DEPENDS "${api_map}")
  set_property(TARGET ${module} APPEND PROPERTY BUILD_RPATH "$ORIGIN")
  set_property(TARGET ${module} APPEND PROPERTY INSTALL_RPATH "$ORIGIN")
  target_link_options(${module} PRIVATE "LINKER:--as-needed" "LINKER:--version-script=${api_map}")
endforeach()
