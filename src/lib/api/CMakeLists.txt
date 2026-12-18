target_add_lib(hf3fs_api client-lib-common storage-client hf3fs::numa rt)
target_add_shared_lib(hf3fs_api_shared client-lib-common storage-client hf3fs::numa rt)
target_link_options(hf3fs_api_shared PRIVATE "LINKER:--as-needed")
hf3fs_hide_static_dependencies(hf3fs_api_shared)
# Boost, glog and gflags are static and their archives hidden (cmake/Boost.cmake, cmake/GflagsGlog.cmake).
# hf3fs_api_shared.map also drops what the objects of this library define of them.
set_target_properties(hf3fs_api_shared PROPERTIES LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/hf3fs_api_shared.map)
target_link_options(hf3fs_api_shared PRIVATE
    "LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/hf3fs_api_shared.map")
