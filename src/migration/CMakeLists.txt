target_add_lib(migration core-app core-user core-service migration-fbs mgmtd-client meta-client storage-client memory-common sql)
target_add_bin(migration_main "main.cpp" migration)
