target_add_test(test_blob_kv_e2e test-fabric-lib blob-kv-client blob-kv-lib blob-kv-dump-keys)
# Keep full file/line stack traces and coverage while cutting template DWARF bloat in E2E test TUs
# (works on both Clang and GCC without changing global target_add_test).
target_compile_options(test_blob_kv_e2e PRIVATE -g1)
# Keep maintenance/tool binaries out of test_blob_kv_e2e so local builds do not trigger 3 parallel LTO binary links
# (blob_kv_maintenance_service, blob_kv_maintenance, blob_kv_tool). CI's `--target all` builds them all;
# use `test_blob_kv_e2e_all` locally when running CLI/maintenance subprocess tests.
add_custom_target(test_blob_kv_e2e_all
  DEPENDS test_blob_kv_e2e blob_kv_maintenance_service blob_kv_maintenance blob_kv_tool)
