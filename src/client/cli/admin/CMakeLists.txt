target_add_lib(admin-cli mgmtd meta migration common-cli mgmtd-client meta-client storage-client core-client apache_arrow_static chunk_engine ec_worker gc_worker hf3fs::numa kvcache-client kvcache-prefix jemalloc)

if(HF3FS_ENABLE_OFFLINE_TARGETS_SKIP_CONFIRM)
    target_compile_definitions(admin-cli PRIVATE HF3FS_ENABLE_OFFLINE_TARGETS_SKIP_CONFIRM)
endif()
