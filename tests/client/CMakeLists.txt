target_add_test(test_client hf3fs_api storage-client blobdir-client meta-client meta mgmtd libfuse_static common-cli apache_arrow_static)

# Check the final DSOs for a second unwinder and exported third-party symbols.
set(client_dsos
    "$<TARGET_FILE:hf3fs_api_shared>" "$<TARGET_FILE:hf3fs_py_fuse_io>" "$<TARGET_FILE:hf3fs_py_high_level>")
foreach(sdk_dso IN ITEMS hf3fs_blob_kv_shared hf3fs_kvcache_shared)
    if(TARGET ${sdk_dso})
        list(APPEND client_dsos "$<TARGET_FILE:${sdk_dso}>")
    endif()
endforeach()
add_test(NAME test_client_shared_libraries COMMAND bash "${PROJECT_SOURCE_DIR}/tools/check-shared-lib.sh" ${client_dsos})

target_add_bin(test_iovr "test_iovr.cpp" hf3fs_api)
target_add_bin(test_iovshare "test_iovshare.cpp" hf3fs_api)

# The observer is independent of libfuse and the FuseClients singleton.
target_sources(test_client PRIVATE ${PROJECT_SOURCE_DIR}/src/fuse/MetadataRequestObserver.cc)

# The command-file state machine is independent of the kernel and FUSE singleton.
target_sources(test_client PRIVATE
    ${PROJECT_SOURCE_DIR}/src/fuse/virt/VirtNode.cc
    ${PROJECT_SOURCE_DIR}/src/fuse/virt/MetaJsonNode.cc
    ${PROJECT_SOURCE_DIR}/src/fuse/MetaJsonIoctl.cc)

# Test shutdown with real libfuse sessions without initializing FuseClients.
target_sources(test_client PRIVATE ${PROJECT_SOURCE_DIR}/src/fuse/FuseSessionLoop.cc)

# Exercise set-layout through the dispatcher; its concrete calls only need common-cli and meta-client.
# AdminEnv is currently header-only here; keep dependencies aligned if this command adds other clients.
target_sources(test_client PRIVATE ${PROJECT_SOURCE_DIR}/src/client/cli/admin/SetLayout.cc)

# Exercise GC queue migration through the dispatcher, including metadata cache registration.
target_sources(test_client PRIVATE ${PROJECT_SOURCE_DIR}/src/client/cli/admin/GcQueue.cc)

# Exercise chunk listing and Parquet dumps through the dispatcher.
target_sources(test_client PRIVATE
    ${PROJECT_SOURCE_DIR}/src/client/cli/admin/QueryChunks.cc
    ${PROJECT_SOURCE_DIR}/src/client/cli/admin/DumpChunkMeta.cc)

# BDI sysfs setup takes the mountinfo and sysfs roots as arguments.
target_sources(test_client PRIVATE ${PROJECT_SOURCE_DIR}/src/fuse/FuseBdi.cc)

# Per-user config reads do not require a mounted FUSE session.
target_sources(test_client PRIVATE ${PROJECT_SOURCE_DIR}/src/fuse/UserConfig.cc)

# Submission ownership and CQ capacity do not require a running FUSE daemon.
target_sources(test_client PRIVATE ${PROJECT_SOURCE_DIR}/src/fuse/IoRingQueue.cc)

# Exercise the chain table diff printed by upload-chain-table through the dispatcher.
target_sources(test_client PRIVATE
    ${PROJECT_SOURCE_DIR}/src/client/cli/admin/ChainTableDiff.cc
    ${PROJECT_SOURCE_DIR}/src/client/cli/admin/UploadChainTable.cc)

# Exercise stat output/routing separation through the dispatcher.
target_sources(test_client PRIVATE ${PROJECT_SOURCE_DIR}/src/client/cli/admin/Stat.cc)

# Exercise per-inode force-sync output through the dispatcher.
target_sources(test_client PRIVATE ${PROJECT_SOURCE_DIR}/src/client/cli/admin/Sync.cc)

# File-session padding command with an in-memory KV engine.
target_sources(test_client PRIVATE ${PROJECT_SOURCE_DIR}/src/client/cli/admin/SessionPad.cc)

# fd registration checks and the io ring doorbell set only use the kernel.
target_sources(test_client PRIVATE
    ${PROJECT_SOURCE_DIR}/src/fuse/IovFdRegister.cc
    ${PROJECT_SOURCE_DIR}/src/fuse/IoRingDoorbell.cc)
