include(CheckCXXSourceCompiles)
include(CMakePushCheckState)

find_path(IBVERBS_INCLUDE_DIR infiniband/verbs.h)
find_library(IBVERBS_LIBRARY NAMES ibverbs)
if(NOT IBVERBS_INCLUDE_DIR OR NOT IBVERBS_LIBRARY)
    message(FATAL_ERROR "libibverbs headers or library not found (install libibverbs-dev)")
endif()

cmake_push_check_state(RESET)
set(CMAKE_REQUIRED_INCLUDES "${IBVERBS_INCLUDE_DIR}")
set(CMAKE_REQUIRED_LIBRARIES "${IBVERBS_LIBRARY}")
check_cxx_source_compiles([=[
#include <infiniband/verbs.h>
int main() {
    ibv_gid_entry entry{};
    entry.gid_type = IBV_GID_TYPE_ROCE_V2;
    return ibv_query_gid_ex(nullptr, 1, 0, &entry, 0);
}
]=] HF3FS_HAVE_IBV_QUERY_GID_EX)
cmake_pop_check_state()

if(NOT TARGET hf3fs::ibverbs)
    add_library(hf3fs::ibverbs UNKNOWN IMPORTED GLOBAL)
    set_target_properties(hf3fs::ibverbs PROPERTIES IMPORTED_LOCATION "${IBVERBS_LIBRARY}")
    target_include_directories(hf3fs::ibverbs SYSTEM INTERFACE "${IBVERBS_INCLUDE_DIR}")
    target_compile_definitions(hf3fs::ibverbs INTERFACE
        "HF3FS_HAVE_IBV_QUERY_GID_EX=$<BOOL:${HF3FS_HAVE_IBV_QUERY_GID_EX}>")
endif()
