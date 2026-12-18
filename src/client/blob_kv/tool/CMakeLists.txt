# Keeps Arrow out of the SDK library and the maintenance binaries.
add_library(blob-kv-dump-keys STATIC DumpKeys.cc)
target_link_libraries(blob-kv-dump-keys PUBLIC blob-kv-client apache_arrow_static)

# Read-only user tool, released apart from maintenance so users never get its mutating actions.
target_add_bin(blob_kv_tool "ToolMain.cc" blob-kv-cli blob-kv-dump-keys)
install(TARGETS blob_kv_tool RUNTIME DESTINATION bin COMPONENT blobkv_tools EXCLUDE_FROM_ALL)
