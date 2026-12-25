target_add_lib(storage-client storage-fbs common mgmtd-client erasure-coding)

if(HF3FS_ENABLE_GDR)
    set(gdr_dir "${CMAKE_CURRENT_SOURCE_DIR}/gdr")
    set(ptx "${CMAKE_CURRENT_BINARY_DIR}/Gdr.ptx")
    add_custom_command(
        OUTPUT "${ptx}.h"
        BYPRODUCTS "${ptx}"
        COMMAND "${CUDAToolkit_NVCC_EXECUTABLE}" --ptx -O3 -std=c++17 --gpu-architecture=compute_80
                "${gdr_dir}/Kernel.cu" -o "${ptx}"
        COMMAND "${CMAKE_COMMAND}" "-DPTX=${ptx}" "-DOUTPUT=${ptx}.h" -P "${gdr_dir}/EmbedPtx.cmake"
        DEPENDS gdr/Kernel.cu gdr/Kernel.h gdr/EmbedPtx.cmake
        VERBATIM)
    target_sources(storage-client PRIVATE "${ptx}.h")
    target_include_directories(storage-client SYSTEM PRIVATE "${CUDAToolkit_INCLUDE_DIRS}" "${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(storage-client PRIVATE ${CMAKE_DL_LIBS})
endif()
