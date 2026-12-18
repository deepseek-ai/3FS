# Verify required system libraries upfront so missing development packages fail
# at configure time instead of late in compilation or linking.
function(hf3fs_require_system_library prefix target_name header lib_name package_hint)
    find_path(${prefix}_INCLUDE_DIR "${header}")
    find_library(${prefix}_LIBRARY NAMES "${lib_name}")
    if(NOT ${prefix}_INCLUDE_DIR OR NOT ${prefix}_LIBRARY)
        message(FATAL_ERROR
            "Required system dependency '${lib_name}' (${header}) was not found "
            "(install ${package_hint})")
    endif()
    if(NOT TARGET "${target_name}")
        add_library("${target_name}" UNKNOWN IMPORTED GLOBAL)
        set_target_properties("${target_name}" PROPERTIES
            IMPORTED_LOCATION "${${prefix}_LIBRARY}")
        target_include_directories("${target_name}" SYSTEM INTERFACE "${${prefix}_INCLUDE_DIR}")
    endif()
endfunction()

hf3fs_require_system_library(NUMA hf3fs::numa numa.h numa libnuma-dev)
hf3fs_require_system_library(PROFILER hf3fs::profiler gperftools/profiler.h profiler libgoogle-perftools-dev)
