target_add_bin(blob_kv_maintenance "Main.cc" blob-kv-cli)
target_add_bin(blob_kv_maintenance_service "ServiceMain.cc" blob-kv-cli)

install(TARGETS blob_kv_maintenance blob_kv_maintenance_service
  RUNTIME DESTINATION bin COMPONENT blobkv_maintenance EXCLUDE_FROM_ALL)
install(FILES service.toml.example DESTINATION etc COMPONENT blobkv_maintenance EXCLUDE_FROM_ALL)
install(FILES ../lib/cluster.toml.example DESTINATION etc COMPONENT blobkv_maintenance EXCLUDE_FROM_ALL)
