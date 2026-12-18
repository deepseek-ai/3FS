# Keep the checkout usable by other build trees. Give each build its own
# patched files and link unchanged sources back to the pinned submodule.
find_package(Git REQUIRED)

function(hf3fs_stage_sources name result)
  set(source "${PROJECT_SOURCE_DIR}/third_party/${name}")
  set(patch "${ARGV2}")
  set(stage "${PROJECT_BINARY_DIR}/_deps/${name}-src")
  if(NOT IS_DIRECTORY "${source}" OR (patch AND NOT EXISTS "${source}/CMakeLists.txt"))
    message(FATAL_ERROR "Initialize ${name} with: git submodule update --init third_party/${name}")
  endif()

  set(originals "")
  set(fingerprint "")
  if(patch)
    # Only the files edited by the patch need private, writable copies.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${patch}")
    file(SHA256 "${patch}" fingerprint)
    file(STRINGS "${patch}" edits REGEX "^diff --git a/")
    foreach(edit IN LISTS edits)
      string(REGEX REPLACE "^diff --git a/(.*) b/.*$" "\\1" path "${edit}")
      if(NOT EXISTS "${source}/${path}")
        continue() # A file added by this patch.
      endif()
      list(APPEND originals "${path}")
      set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${source}/${path}")
      file(SHA256 "${source}/${path}" hash)
      string(APPEND fingerprint "${hash}")
    endforeach()
  endif()

  # Exclude VCS metadata even when .git is a directory. Folly discovers
  # sources recursively, so the directories themselves must be real.
  file(GLOB roots CONFIGURE_DEPENDS "${source}/[a-zA-Z0-9_]*" "${source}/.gitignore")
  set(files "")
  foreach(root IN LISTS roots)
    if(IS_DIRECTORY "${root}")
      file(GLOB_RECURSE subtree CONFIGURE_DEPENDS RELATIVE "${source}" "${root}/*")
      list(APPEND files ${subtree})
    else()
      get_filename_component(path "${root}" NAME)
      list(APPEND files "${path}")
    endif()
  endforeach()
  string(SHA256 fingerprint "${fingerprint};${files}")
  set(${result} "${stage}" PARENT_SCOPE)
  set(stamp "${stage}/.hf3fs-${fingerprint}")
  set(${result}_STAMP "${stamp}" PARENT_SCOPE)
  if(EXISTS "${stamp}")
    return()
  endif()

  file(REMOVE_RECURSE "${stage}")
  foreach(path IN LISTS files)
    get_filename_component(dir "${stage}/${path}" DIRECTORY)
    file(MAKE_DIRECTORY "${dir}")
    if(path IN_LIST originals)
      configure_file("${source}/${path}" "${stage}/${path}" COPYONLY)
    else()
      file(CREATE_LINK "${source}/${path}" "${stage}/${path}" SYMBOLIC)
    endif()
  endforeach()

  if(patch)
    # A build inside the checkout must not let git apply discover the parent repository.
    get_filename_component(parent "${stage}/.." REALPATH)
    execute_process(
      COMMAND "${CMAKE_COMMAND}" -E env "GIT_CEILING_DIRECTORIES=${parent}" "${GIT_EXECUTABLE}" apply "${patch}"
      WORKING_DIRECTORY "${stage}"
      COMMAND_ERROR_IS_FATAL ANY)
  endif()
  file(TOUCH "${stamp}")
endfunction()

hf3fs_stage_sources(folly HF3FS_FOLLY_SOURCE_DIR "${PROJECT_SOURCE_DIR}/patches/folly.patch")
hf3fs_stage_sources(rocksdb HF3FS_ROCKSDB_SOURCE_DIR "${PROJECT_SOURCE_DIR}/patches/rocksdb.patch")
hf3fs_stage_sources(jinja2cpp HF3FS_JINJA2CPP_SOURCE_DIR "${PROJECT_SOURCE_DIR}/patches/jinja2cpp.patch")
