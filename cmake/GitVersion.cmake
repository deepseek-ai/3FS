if(CMAKE_SCRIPT_MODE_FILE)
    cmake_minimum_required(VERSION 3.25)
endif()

if (NOT DEFINED PRE_CONFIGURE_DIR)
    set(PRE_CONFIGURE_DIR ${PROJECT_SOURCE_DIR}/src/common/utils)
endif ()

if (NOT DEFINED POST_BUILD_DIR)
    set(POST_BUILD_DIR ${PROJECT_BINARY_DIR})
endif ()

set(PRE_CONFIGURE_FILE ${PRE_CONFIGURE_DIR}/VersionInfo.cc.in)
set(POST_CONFIGURE_FILE ${POST_BUILD_DIR}/src/common/utils/VersionInfo.cc)

function(CheckGitVersion)
    # Source archives have no Git metadata. Keep their version fields valid
    # and deterministic without inheriting a parent repository's revision.
    set(BUILD_COMMIT_HASH_FULL "unknown")
    set(BUILD_COMMIT_HASH_SHORT "00000000")
    set(BUILD_TIMESTAMP 0)
    set(BUILD_DATE "19700101")
    set(BUILD_TAG 0)
    set(BUILD_TAG_SEQ_NUM 0)
    if(EXISTS "${PROJECT_SOURCE_DIR}/.git")
        find_package(Git REQUIRED)
        execute_process(COMMAND "${CMAKE_COMMAND}" -E env TZ=UTC "${GIT_EXECUTABLE}"
                        log -1 --format=%H%n%at%n%ad --date=format-local:%Y%m%d
                        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" OUTPUT_VARIABLE revision
                        OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
        string(REPLACE "\n" ";" revision "${revision}")
        list(GET revision 0 BUILD_COMMIT_HASH_FULL)
        list(GET revision 1 BUILD_TIMESTAMP)
        list(GET revision 2 BUILD_DATE)
        string(SUBSTRING "${BUILD_COMMIT_HASH_FULL}" 0 8 BUILD_COMMIT_HASH_SHORT)
        execute_process(COMMAND "${GIT_EXECUTABLE}" describe --tags --long
                        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" OUTPUT_VARIABLE description
                        OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
        if(description MATCHES "^([0-9]+)-([0-9]+)-g[0-9a-f]+$")
            set(BUILD_TAG "${CMAKE_MATCH_1}")
            set(BUILD_TAG_SEQ_NUM "${CMAKE_MATCH_2}")
        endif()
    endif()
    message(STATUS "Git Commit hash: ${BUILD_COMMIT_HASH_SHORT} ${BUILD_COMMIT_HASH_FULL}")
    message(STATUS "Git Commit Date & Timestamp: ${BUILD_DATE} ${BUILD_TIMESTAMP}")
    message(STATUS "Git Commit Tag & Seq Num: ${BUILD_TAG} ${BUILD_TAG_SEQ_NUM}")

    set(BUILD_VERSION_MAJOR "${PROJECT_VERSION_MAJOR}")
    set(BUILD_VERSION_MINOR "${PROJECT_VERSION_MINOR}")
    set(BUILD_VERSION_PATCH "${PROJECT_VERSION_PATCH}")
    set(BUILD_VERSION "${PROJECT_VERSION}")

    # Both commands preserve timestamps when their contents are unchanged.
    file(CONFIGURE OUTPUT "${POST_BUILD_DIR}/git-state.txt"
         CONTENT "@BUILD_COMMIT_HASH_FULL@\n@BUILD_ON_RELEASE_BRANCH@\n@BUILD_PIPELINE_ID@" @ONLY)
    configure_file("${PRE_CONFIGURE_FILE}" "${POST_CONFIGURE_FILE}" @ONLY)
endfunction()

function(CheckGitSetup project_src_dir)
    if (BUILD_ON_RELEASE_BRANCH)
        set(BUILD_ON_RELEASE_BRANCH "true")
    else()
        set(BUILD_ON_RELEASE_BRANCH "false")
    endif ()
    if (NOT DEFINED BUILD_PIPELINE_ID)
        set(BUILD_PIPELINE_ID "999999")
    endif ()
    add_custom_target(AlwaysCheckGit COMMAND ${CMAKE_COMMAND}
        -DRUN_CHECK_GIT_VERSION=1
        -DPRE_CONFIGURE_DIR=${PRE_CONFIGURE_DIR}
        -DPOST_BUILD_DIR=${POST_BUILD_DIR}
        -DPROJECT_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
        -DPROJECT_VERSION_MINOR=${PROJECT_VERSION_MINOR}
        -DPROJECT_VERSION_PATCH=${PROJECT_VERSION_PATCH}
        -DPROJECT_VERSION=${PROJECT_VERSION}
        -DPROJECT_SOURCE_DIR=${project_src_dir}
        -DBUILD_ON_RELEASE_BRANCH=${BUILD_ON_RELEASE_BRANCH}
        -DBUILD_PIPELINE_ID=${BUILD_PIPELINE_ID}
        -P ${PROJECT_SOURCE_DIR}/cmake/GitVersion.cmake
        DEPENDS ${PRE_CONFIGURE_FILE}
        BYPRODUCTS ${POST_CONFIGURE_FILE}
        VERBATIM
    )

    add_library(version-info STATIC ${POST_CONFIGURE_FILE})
    target_include_directories(version-info PUBLIC ${PROJECT_SOURCE_DIR}/src)
    add_dependencies(version-info AlwaysCheckGit)
    CheckGitVersion()
endfunction()

if (RUN_CHECK_GIT_VERSION)
    CheckGitVersion()
endif ()
