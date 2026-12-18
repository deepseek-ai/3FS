cmake_minimum_required(VERSION 3.25)

function(expect name value)
    if(NOT "${${name}}" STREQUAL "${value}")
        message(FATAL_ERROR "Expected ${name}=${value}, got '${${name}}'")
    endif()
endfunction()

# Function scopes discard effective settings between runs, keeping only the
# cache, like successive configurations of the same build tree.
function(check_options build_type assertions allocator arrow_jobs)
    set(CMAKE_BUILD_TYPE "${build_type}" CACHE STRING "" FORCE)
    include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/Options.cmake")
    expect(_hf3fs_assertions_enabled "${assertions}")
    expect(HF3FS_EFFECTIVE_ALLOCATOR_MODE "${allocator}")
    expect(HF3FS_ARROW_BUILD_JOBS "${arrow_jobs}")
endfunction()

set(BUILD_TESTING OFF CACHE BOOL "")
set(HF3FS_SHUFFLE_METHOD "g++11" CACHE STRING "")
set(HF3FS_ALLOCATOR_MODE OVERRIDE_WITH_SIZE CACHE STRING "")
set(HF3FS_SANITIZER ASAN CACHE STRING "")
set(HF3FS_DEPENDENCY_BUILD_JOBS 8 CACHE STRING "")
check_options(Debug ON DEFAULT 8)
expect(BUILD_TESTING OFF)
expect(HF3FS_SHUFFLE_METHOD "g++11")
expect(HF3FS_ALLOCATOR_MODE OVERRIDE_WITH_SIZE)
expect(HF3FS_SANITIZER ASAN)
expect(HF3FS_ARROW_BUILD_JOBS "")

set(HF3FS_SANITIZER OFF CACHE STRING "" FORCE)
set(HF3FS_DEPENDENCY_BUILD_JOBS 48 CACHE STRING "" FORCE)
check_options(FastDebug ON OVERRIDE_WITH_SIZE 16)

check_options("" OFF OVERRIDE_WITH_SIZE 16)
expect(CMAKE_BUILD_TYPE RelWithDebInfo)
check_options(None OFF OVERRIDE_WITH_SIZE 16)
expect(CMAKE_BUILD_TYPE None)

# Check updating cached options and explicit overrides.
set(BUILD_TESTING ON CACHE BOOL "" FORCE)
set(HF3FS_SHUFFLE_METHOD "g++10" CACHE STRING "" FORCE)
set(HF3FS_ARROW_BUILD_JOBS 4 CACHE STRING "" FORCE)
set(HF3FS_ALLOCATOR_MODE OVERRIDE CACHE STRING "" FORCE)
set(HF3FS_ENABLE_ASSERTIONS ON CACHE STRING "" FORCE)
check_options(Release ON OVERRIDE 4)
expect(BUILD_TESTING ON)
expect(HF3FS_SHUFFLE_METHOD "g++10")
