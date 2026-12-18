target_add_lib(mgmtd core-app core-user core-service new-core-service fdb mgmtd-fbs memory-common)
target_include_directories(mgmtd SYSTEM PUBLIC ${PROJECT_SOURCE_DIR}/third_party/immer)
target_add_bin(mgmtd_main "mgmtd.cpp" mgmtd jemalloc)

