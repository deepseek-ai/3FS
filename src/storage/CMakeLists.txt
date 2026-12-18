add_crate(chunk_engine)
# The adapter uses the StatsLevel enum from RocksDB without linking the C++ library.
target_include_directories(chunk_engine INTERFACE ${HF3FS_ROCKSDB_SOURCE_DIR}/include)
target_compile_definitions(chunk_engine INTERFACE ROCKSDB_NAMESPACE=rocksdb_internal)

target_add_lib(storage core-app core-service new-core-service memory-common storage-fbs mgmtd-client analytics chunk_engine hf3fs::profiler)
target_add_bin(storage_main "storage.cpp" storage jemalloc)
