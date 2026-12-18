find_program(CLANG_TIDY NAMES clang-tidy-18)
find_program(RUN_CLANG_TIDY NAMES run-clang-tidy-18)

set(tidy_config "${PROJECT_SOURCE_DIR}/.clang-tidy")
set(tidy_headers "${PROJECT_SOURCE_DIR}/(src|tests|benchmarks)/")
if(HF3FS_ENABLE_CLANG_TIDY)
    if(NOT CLANG_TIDY)
        message(FATAL_ERROR "HF3FS_ENABLE_CLANG_TIDY requires clang-tidy-18")
    endif()
    set(CMAKE_CXX_CLANG_TIDY "${CLANG_TIDY}" "--config-file=${tidy_config}" "--header-filter=${tidy_headers}")
endif()

if(CLANG_TIDY AND RUN_CLANG_TIDY)
    add_custom_target(clang-tidy
        COMMAND "${RUN_CLANG_TIDY}" -clang-tidy-binary "${CLANG_TIDY}" -config-file "${tidy_config}"
                -header-filter "${tidy_headers}" "${PROJECT_SOURCE_DIR}/src/"
        VERBATIM)
endif()
