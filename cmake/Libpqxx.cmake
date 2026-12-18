# Keep libpqxx static in admin_cli. Some distribution packages build the
# archive with C++17 but declare different exception constructors in C++20.
find_package(PostgreSQL REQUIRED)
find_path(PQXX_INCLUDE_DIR pqxx/pqxx)
find_library(PQXX_STATIC_LIBRARY NAMES libpqxx.a)
if(PQXX_INCLUDE_DIR AND PQXX_STATIC_LIBRARY)
    include(CheckCXXSourceCompiles)
    include(CMakePushCheckState)
    cmake_push_check_state(RESET)
    set(CMAKE_REQUIRED_INCLUDES "${PQXX_INCLUDE_DIR}")
    set(CMAKE_REQUIRED_LIBRARIES "${PQXX_STATIC_LIBRARY}" PostgreSQL::PostgreSQL)
    check_cxx_source_compiles([=[
        #include <pqxx/pqxx>
        int main() { pqxx::conversion_error error{"probe"}; return error.what() == nullptr; }
    ]=] HF3FS_PQXX_LINKS)
    cmake_pop_check_state()
endif()

add_library(hf3fs_pqxx STATIC IMPORTED)
if(NOT (PQXX_INCLUDE_DIR AND PQXX_STATIC_LIBRARY AND HF3FS_PQXX_LINKS))
    message(STATUS "Building static libpqxx with C++${CMAKE_CXX_STANDARD} for SQL targets")
    include(ExternalProject)
    set(pqxx_prefix "${PROJECT_BINARY_DIR}/third_party/libpqxx")
    set(PQXX_INCLUDE_DIR "${pqxx_prefix}/include")
    set(PQXX_STATIC_LIBRARY "${pqxx_prefix}/lib/libpqxx.a")
    file(MAKE_DIRECTORY "${PQXX_INCLUDE_DIR}")
    hf3fs_dependency_cmake_args(_hf3fs_pqxx_cmake_args LANGUAGES CXX)
    list(APPEND _hf3fs_pqxx_cmake_args
        "-DCMAKE_CXX_STANDARD=${CMAKE_CXX_STANDARD}"
        "-DPostgreSQL_LIBRARY=${PostgreSQL_LIBRARY}" "-DPostgreSQL_INCLUDE_DIR=${PostgreSQL_INCLUDE_DIR}"
        -DCMAKE_INSTALL_PREFIX=<INSTALL_DIR> -DCMAKE_INSTALL_LIBDIR=lib
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON
        -DBUILD_SHARED_LIBS=OFF -DBUILD_TEST=OFF)
    ExternalProject_Add(libpqxx_project
        PREFIX "${pqxx_prefix}"
        URL "https://github.com/jtv/libpqxx/archive/refs/tags/7.8.1.tar.gz"
        URL_HASH SHA256=0f4c0762de45a415c9fd7357ce508666fa88b9a4a463f5fb76c235bc80dd6a84
        CMAKE_ARGS ${_hf3fs_pqxx_cmake_args}
        BUILD_COMMAND "${CMAKE_COMMAND}" -E env --unset=MAKEFLAGS --unset=MFLAGS --unset=MAKELEVEL
                      "${CMAKE_COMMAND}" --build <BINARY_DIR> --target install -j ${HF3FS_DEPENDENCY_BUILD_JOBS}
        BUILD_BYPRODUCTS "${PQXX_STATIC_LIBRARY}" "${PQXX_INCLUDE_DIR}/pqxx/pqxx"
        INSTALL_COMMAND ""
        EXCLUDE_FROM_ALL TRUE)
    unset(_hf3fs_pqxx_cmake_args)
    add_dependencies(hf3fs_pqxx libpqxx_project)
endif()
set_target_properties(hf3fs_pqxx PROPERTIES IMPORTED_LOCATION "${PQXX_STATIC_LIBRARY}"
                      INTERFACE_INCLUDE_DIRECTORIES "${PQXX_INCLUDE_DIR}")
target_link_libraries(hf3fs_pqxx INTERFACE PostgreSQL::PostgreSQL)
