# Resolve find_package(Boost) to the pinned targets built by cmake/Boost.cmake.
# Add missing components to HF3FS_BOOST_LIBRARIES there.

set(Boost_INCLUDE_DIR "${HF3FS_BOOST_INCLUDE_DIR}")
set(Boost_INCLUDE_DIRS "${HF3FS_BOOST_INCLUDE_DIRS}")
set(Boost_VERSION "${HF3FS_BOOST_VERSION}")
set(Boost_VERSION_STRING "${HF3FS_BOOST_VERSION}")
set(Boost_LIBRARIES "")
foreach(component ${Boost_FIND_COMPONENTS})
  string(TOUPPER "${component}" upper)
  if(TARGET Boost::${component})
    set(Boost_${component}_FOUND TRUE)
    set(Boost_${upper}_FOUND TRUE)
    set(Boost_${upper}_LIBRARY Boost::${component})
    list(APPEND Boost_LIBRARIES Boost::${component})
  else()
    set(Boost_${component}_FOUND FALSE)
    set(Boost_${upper}_FOUND FALSE)
  endif()
endforeach()

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(Boost
  REQUIRED_VARS Boost_INCLUDE_DIR
  VERSION_VAR Boost_VERSION_STRING
  HANDLE_COMPONENTS)
