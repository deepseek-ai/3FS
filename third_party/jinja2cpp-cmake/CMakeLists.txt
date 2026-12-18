# Build Jinja2Cpp from the upstream 1.2.2 baseline submodule using the project's
# fmt/Boost targets and the submodule-bundled header-only dependencies.

set(JINJA2CPP_SOURCE_DIR "${HF3FS_JINJA2CPP_SOURCE_DIR}")
if(NOT EXISTS "${JINJA2CPP_SOURCE_DIR}/include/jinja2cpp/template.h"
   OR NOT EXISTS "${JINJA2CPP_SOURCE_DIR}/thirdparty/nonstd/expected-lite/include/nonstd/expected.hpp")
  message(FATAL_ERROR "Initialize jinja2cpp with: git submodule update --init --recursive third_party/jinja2cpp")
endif()

set(JINJA2CPP_SOURCES
  src/binding/rapid_json_serializer.cpp
  src/error_info.cpp
  src/expression_evaluator.cpp
  src/expression_parser.cpp
  src/filesystem_handler.cpp
  src/filters.cpp
  src/generic_list.cpp
  src/internal_value.cpp
  src/lexer.cpp
  src/serialize_filters.cpp
  src/statements.cpp
  src/string_converter_filter.cpp
  src/template.cpp
  src/template_env.cpp
  src/template_parser.cpp
  src/testers.cpp
  src/value.cpp
)
list(TRANSFORM JINJA2CPP_SOURCES PREPEND "${JINJA2CPP_SOURCE_DIR}/")

add_library(jinja2cpp STATIC ${JINJA2CPP_SOURCES})
target_include_directories(jinja2cpp
  SYSTEM PUBLIC
    "${JINJA2CPP_SOURCE_DIR}/include"
    "${JINJA2CPP_SOURCE_DIR}/thirdparty/nonstd/expected-lite/include"
    "${JINJA2CPP_SOURCE_DIR}/thirdparty/nonstd/optional-lite/include"
    "${JINJA2CPP_SOURCE_DIR}/thirdparty/nonstd/string-view-lite/include"
    "${JINJA2CPP_SOURCE_DIR}/thirdparty/nonstd/variant-lite/include"
)
target_include_directories(jinja2cpp PRIVATE
    "${JINJA2CPP_SOURCE_DIR}/src"
    "${JINJA2CPP_SOURCE_DIR}/thirdparty/json/rapid/include"
)
target_compile_definitions(jinja2cpp PUBLIC
  BOOST_SYSTEM_NO_DEPRECATED
  BOOST_ERROR_CODE_HEADER_ONLY
)
target_compile_definitions(jinja2cpp PRIVATE nsel_CONFIG_SELECT_EXPECTED=1)
target_link_libraries(jinja2cpp PUBLIC Boost::filesystem Boost::json fmt)
