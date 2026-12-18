target_add_lib(test-fabric-lib fdb core-user meta mgmtd storage ec_worker gc_worker meta_cache_directory_server fs mgmtd-test-helper)
# Cluster.cc checks the selected FoundationDB bin directory before falling back to PATH.
target_compile_definitions(test-fabric-lib PRIVATE HF3FS_FDB_BIN_DIR="${FDB_BIN_DIR}")
