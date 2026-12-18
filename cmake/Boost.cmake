# The GitHub release asset contains the CMake build files and all Boost libraries.
# GitHub's automatic source archives omit the nested repositories.
include(FetchContent)
set(HF3FS_BOOST_VERSION "1.83.0")
if(NOT HF3FS_BOOST_URL)
  set(HF3FS_BOOST_URL "https://github.com/boostorg/boost/releases/download/boost-${HF3FS_BOOST_VERSION}/boost-${HF3FS_BOOST_VERSION}.tar.xz")
endif()
FetchContent_Declare(hf3fs_boost
  URL "${HF3FS_BOOST_URL}"
  URL_HASH SHA256=c5a0688e1f0c05f354bbd0b32244d36085d9ffc9f932e8a18983a9908096f614
  # Add Boost ourselves after setting the include paths. FetchContent only
  # supports EXCLUDE_FROM_ALL directly starting with CMake 3.28.
  SOURCE_SUBDIR no-auto-add)
FetchContent_MakeAvailable(hf3fs_boost)
set(HF3FS_BOOST_SOURCE_DIR "${hf3fs_boost_SOURCE_DIR}")

# Include every library's headers to avoid mixing in a different system Boost,
# even for targets that do not link any of the compiled Boost libraries.
file(GLOB HF3FS_BOOST_INCLUDE_DIRS CONFIGURE_DEPENDS LIST_DIRECTORIES true
  "${HF3FS_BOOST_SOURCE_DIR}/libs/*/include"
  "${HF3FS_BOOST_SOURCE_DIR}/libs/*/*/include")
list(FILTER HF3FS_BOOST_INCLUDE_DIRS INCLUDE REGEX "/include$")
if(NOT HF3FS_BOOST_INCLUDE_DIRS OR NOT EXISTS "${HF3FS_BOOST_SOURCE_DIR}/tools/cmake/include/BoostRoot.cmake")
  message(FATAL_ERROR "Expected the complete Boost ${HF3FS_BOOST_VERSION} CMake source tree in ${HF3FS_BOOST_SOURCE_DIR}")
endif()
list(GET HF3FS_BOOST_INCLUDE_DIRS 0 HF3FS_BOOST_INCLUDE_DIR)
include_directories(SYSTEM ${HF3FS_BOOST_INCLUDE_DIRS})

# The compiled libraries that folly and this project ask for. Boost adds the libraries they depend on.
set(HF3FS_BOOST_LIBRARIES context filesystem json program_options regex system thread)
set(BOOST_INCLUDE_LIBRARIES ${HF3FS_BOOST_LIBRARIES})
add_subdirectory("${HF3FS_BOOST_SOURCE_DIR}" "${PROJECT_BINARY_DIR}/third_party/boost" EXCLUDE_FROM_ALL)

function(hf3fs_boost_collect_targets RESULT DIRECTORY)
  get_property(targets DIRECTORY "${DIRECTORY}" PROPERTY BUILDSYSTEM_TARGETS)
  get_property(subdirectories DIRECTORY "${DIRECTORY}" PROPERTY SUBDIRECTORIES)
  foreach(subdirectory ${subdirectories})
    hf3fs_boost_collect_targets(nested "${subdirectory}")
    list(APPEND targets ${nested})
  endforeach()
  set(${RESULT} ${targets} PARENT_SCOPE)
endfunction()

hf3fs_boost_collect_targets(HF3FS_BOOST_TARGETS "${HF3FS_BOOST_SOURCE_DIR}")
foreach(target ${HF3FS_BOOST_TARGETS})
  get_target_property(type ${target} TYPE)
  if(type STREQUAL "STATIC_LIBRARY")
    target_compile_options(${target} PRIVATE -w)
    # Keep the library out of the dynamic symbol tables, see cmake/GflagsGlog.cmake.
    target_link_options(${target} INTERFACE "LINKER:--exclude-libs=$<TARGET_FILE_NAME:${target}>")
  endif()
endforeach()

# Upstream Boost exposes the header-only library as Boost::headers instead of Boost::boost.
if(TARGET boost_headers AND NOT TARGET Boost::boost)
  add_library(Boost::boost ALIAS boost_headers)
endif()

# find_package(Boost) resolves to these targets (cmake/modules/FindBoost.cmake).
set(CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake/modules" ${CMAKE_MODULE_PATH})
