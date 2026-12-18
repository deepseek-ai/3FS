# Keep the Docker build context independent of dependency build directories.
# Install the shared runtime and core component binaries by default; callers
# such as docker/collect-runtime.sh can still collect individual hf3fs_* components.
if(NOT HF3FS_SANITIZER)
    install(FILES "$<TARGET_FILE:hf3fs_jemalloc_shared>" DESTINATION lib COMPONENT hf3fs_runtime)
endif()
install(FILES "$<TARGET_FILE:fdb_c>" DESTINATION lib COMPONENT hf3fs_runtime)
install(DIRECTORY configs DESTINATION . COMPONENT hf3fs_runtime)
install(FILES "${PROJECT_SOURCE_DIR}/src/client/hf3fs-webui/config.toml.example"
        DESTINATION configs
        RENAME hf3fs-webui.toml.example
        COMPONENT hf3fs_runtime)

# Docker can collect a single component without building unrelated libraries.
install(FILES "$<TARGET_FILE:hf3fs_jemalloc_shared>" DESTINATION lib COMPONENT hf3fs_jemalloc EXCLUDE_FROM_ALL)
install(FILES "$<TARGET_FILE:fdb_c>" DESTINATION lib COMPONENT hf3fs_fdb EXCLUDE_FROM_ALL)

function(hf3fs_runtime_binaries component)
    set_target_properties(${ARGN} PROPERTIES INSTALL_RPATH "$ORIGIN/../lib")
    install(TARGETS ${ARGN} RUNTIME DESTINATION bin COMPONENT hf3fs_${component})
endfunction()

hf3fs_runtime_binaries(storage storage_main)
hf3fs_runtime_binaries(meta meta_main)
hf3fs_runtime_binaries(mgmtd mgmtd_main)
hf3fs_runtime_binaries(admin-cli admin_cli)
hf3fs_runtime_binaries(fuse hf3fs_fuse_main hf3fs_fuse_ro_main)
hf3fs_runtime_binaries(gc-worker gc_worker_main)
hf3fs_runtime_binaries(ec-worker ec_worker_main)
hf3fs_runtime_binaries(meta-cache-directory meta_cache_directory_main)
hf3fs_runtime_binaries(monitor-collector monitor_collector_main)
install(PROGRAMS "${fuse_bin}/fusermount3" DESTINATION bin COMPONENT hf3fs_fuse)
install(PROGRAMS "${CARGO_OUTPUT_DIR}/trash_cleaner" DESTINATION bin COMPONENT hf3fs_trash-cleaner)
install(PROGRAMS "${CARGO_OUTPUT_DIR}/trash_cli" DESTINATION bin COMPONENT hf3fs_trash-cli)
install(PROGRAMS "${CARGO_OUTPUT_DIR}/hf3fs-webui" DESTINATION bin COMPONENT hf3fs_webui)
