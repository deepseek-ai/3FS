target_add_test(test_erasure_coding erasure-coding test-fabric-lib)

add_executable(test_static_isal TestStaticIsal.c)
target_link_libraries(test_static_isal PRIVATE liberasurecode)
target_link_options(test_static_isal PRIVATE "LINKER:--wrap=dlopen,--wrap=dlsym,--wrap=dlclose")
set_target_properties(test_static_isal PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/tests")
add_test(NAME test_static_isal COMMAND test_static_isal)
