target_add_lib(meta core-app core-user core-service new-core-service fdb meta-fbs mgmtd-client storage-client blobdir-client memory-common analytics meta_cache_directory_client)
target_add_bin(meta_main "meta.cpp" meta jemalloc)
