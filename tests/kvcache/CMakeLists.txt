target_add_test(test_kvcache_client test-fabric-lib kvcache-client)
if(HF3FS_ENABLE_GDR)
    target_link_libraries(test_kvcache_client PRIVATE CUDA::cudart_static)
endif()
