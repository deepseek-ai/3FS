target_add_lib(ec_worker core-app core-user new-core-service fdb ec_worker-fbs mgmtd-client storage-client memory-common analytics)
target_add_bin(ec_worker_main "main.cpp" ec_worker)
