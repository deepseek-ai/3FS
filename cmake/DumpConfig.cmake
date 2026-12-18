# admin_cli and monitor_collector_main do not have app/launcher config pairs.
set(DUMP_SINGLE_CONFIG_TOOLS admin_cli monitor_collector_main)
set(DUMP_APP_TOOLS meta_main mgmtd_main storage_main ec_worker_main gc_worker_main meta_cache_directory_main hf3fs_fuse_main)

add_custom_target(dump-config)
foreach(tool IN LISTS DUMP_SINGLE_CONFIG_TOOLS)
    add_custom_command(TARGET dump-config POST_BUILD
        COMMAND "${CMAKE_COMMAND}" "-DTOOL=$<TARGET_FILE:${tool}>"
                "-DOUTPUT=${PROJECT_SOURCE_DIR}/configs/${tool}"
                "-DDUMP_APP_LAUNCHER=OFF"
                -P "${CMAKE_CURRENT_LIST_DIR}/DumpToolConfig.cmake"
        VERBATIM)
    add_dependencies(dump-config ${tool})
endforeach()
foreach(tool IN LISTS DUMP_APP_TOOLS)
    add_custom_command(TARGET dump-config POST_BUILD
        COMMAND "${CMAKE_COMMAND}" "-DTOOL=$<TARGET_FILE:${tool}>"
                "-DOUTPUT=${PROJECT_SOURCE_DIR}/configs/${tool}"
                "-DDUMP_APP_LAUNCHER=ON"
                -P "${CMAKE_CURRENT_LIST_DIR}/DumpToolConfig.cmake"
        VERBATIM)
    add_dependencies(dump-config ${tool})
endforeach()
