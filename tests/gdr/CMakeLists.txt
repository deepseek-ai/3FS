# GDR (GPU Direct RDMA) Tests
#
# Built unconditionally with zero CUDA Toolkit dependency.
# Hardware-dependent tests use GTEST_SKIP when runtime GPU/IB support is unavailable.
#
# target_add_test() picks up local *.cc files. The FUSE IovTable/PioV test
# stays in tests/fuse and is added explicitly below.

# libfuse3 search paths (mirrored from src/fuse/CMakeLists.txt)
if(CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64")
  link_directories(/usr/local/lib/x86_64-linux-gnu/ /usr/lib64 /usr/local/lib64)
elseif(CMAKE_SYSTEM_PROCESSOR STREQUAL "aarch64")
  link_directories(/usr/local/lib/aarch64-linux-gnu/ /usr/lib64 /usr/local/lib64)
endif()

target_add_test(test_gdr hf3fs_api common hf3fs_fuse storage-client fdb mgmtd-fbs)
target_sources(test_gdr PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../fuse/TestIovTableGdr.cc)
target_include_directories(test_gdr PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/..  # For tests/GtestHelpers.h
  ${CMAKE_SOURCE_DIR}/src         # For source headers
)
