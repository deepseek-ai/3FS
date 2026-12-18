target_add_lib(blob-kv-client DIRECT_SOURCES storage-client storage-fbs common mgmtd-client)

add_subdirectory(internal)
add_subdirectory(lib)
add_subdirectory(cli)
add_subdirectory(maintenance)
add_subdirectory(tool)
