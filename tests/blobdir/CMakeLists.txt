target_add_test(test_blobdir test-fabric-lib blobdir-client storage-client meta mgmtd)
# Exercise FUSE name-slot and configuration state without FUSE requests:
# compile these sources directly instead of linking the whole
# hf3fs_fuse target (which would drag libfuse and the FuseClients singleton along).
target_sources(test_blobdir PRIVATE
    ${PROJECT_SOURCE_DIR}/src/fuse/BlobDir.cc
    ${PROJECT_SOURCE_DIR}/src/fuse/UserConfig.cc
    ${PROJECT_SOURCE_DIR}/src/fuse/virt/VirtNode.cc
    ${PROJECT_SOURCE_DIR}/src/fuse/virt/StaticVirtDir.cc)
