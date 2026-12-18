# Enable IPO only after vendored targets have been created. Set both defaults
# since the per-configuration property takes priority over the generic one.
if(HF3FS_ENABLE_LTO AND NOT _hf3fs_debug_build AND NOT HF3FS_SANITIZER)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT HAVE_IPO OUTPUT _hf3fs_ipo_error)
    if(NOT HAVE_IPO)
        message(FATAL_ERROR "HF3FS_ENABLE_LTO requested but IPO/LTO is not supported: ${_hf3fs_ipo_error}")
    endif()
    unset(_hf3fs_ipo_error)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_${CMAKE_BUILD_TYPE_UC} ON)
endif()
message(STATUS "HF3FS_ENABLE_LTO: ${HF3FS_ENABLE_LTO} (effective: ${CMAKE_INTERPROCEDURAL_OPTIMIZATION})")

function(target_add_lib NAME)
    cmake_parse_arguments(LIB "DIRECT_SOURCES" "" "" ${ARGN})
    if(LIB_DIRECT_SOURCES)
        file(GLOB FILES CONFIGURE_DEPENDS RELATIVE ${CMAKE_CURRENT_SOURCE_DIR} "*.cc" "*.h")
    else()
        file(GLOB_RECURSE FILES CONFIGURE_DEPENDS RELATIVE ${CMAKE_CURRENT_SOURCE_DIR} "*.cc" "*.h")
    endif()
    add_library(${NAME} STATIC ${FILES})
    target_include_directories(${NAME}
        PUBLIC
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}>
            $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}/src>
            $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}>
    )
    if(LIB_UNPARSED_ARGUMENTS)
        target_link_libraries(${NAME} PUBLIC ${LIB_UNPARSED_ARGUMENTS})
    endif()
endfunction()

function(target_add_shared_lib NAME)
    file(GLOB_RECURSE FILES CONFIGURE_DEPENDS RELATIVE ${CMAKE_CURRENT_SOURCE_DIR} "*.cc" "*.h")
    add_library(${NAME} SHARED ${FILES})
    target_include_directories(${NAME}
        PUBLIC
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}>
            $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}/src>
            $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}>
    )
    if(NOT "${ARGN}" STREQUAL "")
        target_link_libraries(${NAME} PRIVATE ${ARGN})
    endif()
endfunction()

function(target_add_bin NAME MAIN_FILE)
    add_executable(${NAME} ${MAIN_FILE})
    if(NOT "${ARGN}" STREQUAL "")
        target_link_libraries(${NAME} PRIVATE ${ARGN})
    endif()
    target_include_directories(${NAME}
        PRIVATE
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}>
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src/lib/api>
            $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}/src>
            $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}>
    )
    set_target_properties(${NAME} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/bin")
endfunction()

function(target_add_test NAME)
    file(GLOB_RECURSE FILES CONFIGURE_DEPENDS RELATIVE ${CMAKE_CURRENT_SOURCE_DIR} "*.cc")
    add_executable(${NAME} ${FILES})
    target_compile_definitions(${NAME} PRIVATE HF3FS_TEST)
    target_link_libraries(${NAME} PRIVATE gmock test_main ${ARGN})
    target_include_directories(${NAME}
        PRIVATE
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/src>
            $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}>
            $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}/src>
            $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}>
    )
    add_test(NAME ${NAME} COMMAND ${NAME})
    set_target_properties(${NAME} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/tests")
endfunction()
