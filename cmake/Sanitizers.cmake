#
# Copyright (C) 2018-2022 by George Cave - gcave@stablecoder.ca
#
# Licensed under the Apache License, Version 2.0 (the "License"); you may not
# use this file except in compliance with the License. You may obtain a copy of
# the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
# WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the
# License for the specific language governing permissions and limitations under
# the License.
#
# Modified by DeepSeek for 3FS.

if(NOT HF3FS_SANITIZER)
    return()
endif()
if(NOT UNIX AND NOT (MSVC AND HF3FS_SANITIZER STREQUAL "ASAN"))
    message(FATAL_ERROR "${HF3FS_SANITIZER} is not supported on this platform")
endif()

if(HF3FS_SANITIZER STREQUAL "ASAN")
    set(HF3FS_SANITIZER_FLAGS "-fsanitize=address")
elseif(HF3FS_SANITIZER STREQUAL "MSAN")
    set(HF3FS_SANITIZER_FLAGS "-fsanitize=memory")
elseif(HF3FS_SANITIZER STREQUAL "UBSAN")
    set(HF3FS_SANITIZER_FLAGS "-fsanitize=undefined")
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND EXISTS "${BLACKLIST_FILE}")
        string(APPEND HF3FS_SANITIZER_FLAGS " -fsanitize-ignorelist=${BLACKLIST_FILE}")
    endif()
elseif(HF3FS_SANITIZER STREQUAL "TSAN")
    set(HF3FS_SANITIZER_FLAGS "-fsanitize=thread")
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        string(APPEND HF3FS_SANITIZER_FLAGS " -fsanitize-ignorelist=${PROJECT_SOURCE_DIR}/tsan_ignore.txt")
    endif()
endif()

# CMake passes language flags to both the compiler and the linker. Recheck
# the selected runtime when reconfiguring the same tree for another sanitizer.
set(HF3FS_SANITIZER_COMPILE_FLAGS "${HF3FS_SANITIZER_FLAGS}")
if(NOT HF3FS_ENABLE_FRAME_POINTER)
    string(APPEND HF3FS_SANITIZER_COMPILE_FLAGS " -fno-omit-frame-pointer")
endif()
if(CMAKE_BUILD_TYPE_UC STREQUAL "DEBUG")
    string(APPEND HF3FS_SANITIZER_COMPILE_FLAGS " -O1")
endif()
foreach(lang IN ITEMS C CXX)
    string(APPEND CMAKE_${lang}_FLAGS " ${HF3FS_SANITIZER_COMPILE_FLAGS}")
    if(AFL)
        list(PREPEND CMAKE_${lang}_COMPILER_LAUNCHER "${CMAKE_COMMAND}" -E env "AFL_USE_${HF3FS_SANITIZER}=1")
    endif()
endforeach()
unset(lang)

include(CheckCXXSourceCompiles)
unset(HF3FS_SANITIZER_SUPPORTED CACHE)
check_cxx_source_compiles("int main() { return 0; }" HF3FS_SANITIZER_SUPPORTED)
if(NOT HF3FS_SANITIZER_SUPPORTED)
    message(FATAL_ERROR "${HF3FS_SANITIZER} is not available for ${CMAKE_CXX_COMPILER} (${HF3FS_SANITIZER_FLAGS})")
endif()
