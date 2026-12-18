target_add_lib(gc_worker core-app new-core-service gc_worker-fbs mgmtd-client storage-client kvcache-client memory-common analytics)
target_add_bin(gc_worker_main "main.cpp" gc_worker jemalloc)
