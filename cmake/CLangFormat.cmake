find_program(CLANG_FORMAT_18 NAMES clang-format-18)
if(CLANG_FORMAT_18)
    message(STATUS "Found clang-format at ${CLANG_FORMAT_18}")
    # Let find batch the arguments, preserving spaces and propagating failures.
    set(format_files find "${PROJECT_SOURCE_DIR}/src" "${PROJECT_SOURCE_DIR}/tests"
        "${PROJECT_SOURCE_DIR}/benchmarks" -type f
        "(" -name "*.cc" -o -name "*.cpp" -o -name "*.h" ")" ! -name "*_generated.h"
        -exec "${CLANG_FORMAT_18}")
    add_custom_target(format
        COMMAND ${format_files} -i "{}" + VERBATIM)
    add_custom_target(check-format
        COMMAND ${format_files} --Werror --dry-run "{}" + VERBATIM)
else()
    message(WARNING "clang-format-18 not found; format and check-format targets are disabled")
endif()
