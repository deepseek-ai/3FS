# Configure a self-contained 3FS client shared library or Python extension module.
# Enforces hidden visibility, static archive hiding (--exclude-libs,ALL),
# strict export whitelist (--version-script), intra-DSO function binding
# (-Bsymbolic-functions), dead DT_NEEDED pruning (--as-needed), and optional
# scoped $ORIGIN DT_RPATH (--disable-new-dtags).
function(hf3fs_configure_client_dso TARGET)
  cmake_parse_arguments(SDK "" "VERSION_SCRIPT;RPATH" "" ${ARGN})
  if(NOT SDK_VERSION_SCRIPT)
    message(FATAL_ERROR "hf3fs_configure_client_dso(${TARGET}): VERSION_SCRIPT is required")
  endif()
  set_target_properties(${TARGET} PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    LINK_DEPENDS "${SDK_VERSION_SCRIPT}")
  target_link_options(${TARGET} PRIVATE
    "LINKER:--exclude-libs,ALL"
    "LINKER:--version-script=${SDK_VERSION_SCRIPT}"
    "LINKER:-Bsymbolic-functions"
    "LINKER:--as-needed")
  if(SDK_RPATH)
    set_target_properties(${TARGET} PROPERTIES
      BUILD_WITH_INSTALL_RPATH ON
      INSTALL_RPATH "${SDK_RPATH}")
    target_link_options(${TARGET} PRIVATE "LINKER:--disable-new-dtags")
  endif()
  get_target_property(_sdk_type ${TARGET} TYPE)
  if(_sdk_type STREQUAL "SHARED_LIBRARY" AND NOT HF3FS_SANITIZER)
    target_link_options(${TARGET} PRIVATE "LINKER:--no-undefined")
  endif()
endfunction()

# The common and API DSOs export their own symbols but keep embedded
# third-party archives private. SDKs with an explicit export map hide all.
function(hf3fs_hide_static_dependencies target)
  foreach(dep IN ITEMS libzstd_static rocksdb folly
                       liberasurecode_static libnullcode_static libXorcode_static liberasurecode_rs_vand_static
                       scn clickhouse-cpp-lib absl_int128 cityhash lz4
                       jinja2cpp fmt 3fs_liburing crc32c_ffi)
    if(NOT TARGET "${dep}")
      if(PROJECT_NAME STREQUAL "3FS")
        message(FATAL_ERROR "hf3fs_hide_static_dependencies(${target}): unknown target '${dep}'")
      endif()
      continue()
    endif()
    get_target_property(_dep_type "${dep}" TYPE)
    if(_dep_type STREQUAL "STATIC_LIBRARY")
      target_link_options(${target} PRIVATE "LINKER:--exclude-libs=$<TARGET_FILE_NAME:${dep}>")
    else()
      message(FATAL_ERROR "hf3fs_hide_static_dependencies(${target}): expected '${dep}' to be a static library, got ${_dep_type}")
    endif()
  endforeach()
  unset(_dep_type)
endfunction()
