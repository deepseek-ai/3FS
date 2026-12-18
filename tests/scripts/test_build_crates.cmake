cmake_minimum_required(VERSION 3.25)

string(RANDOM LENGTH 12 suffix)
set(root "${CMAKE_CURRENT_BINARY_DIR}/test_build_crates-${suffix}")
file(MAKE_DIRECTORY "${root}")
file(WRITE "${root}/cargo" [=[#!/bin/sh
printf '%s\n%s' "$CARGO_ENCODED_RUSTFLAGS" "${RUSTFLAGS-unset}" > "$CARGO_TARGET_DIR/flags"
]=])
file(CHMOD "${root}/cargo" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)

function(check_flags name rustflags encoded expected)
    if("${rustflags}" STREQUAL "")
        unset(ENV{RUSTFLAGS})
    else()
        set(ENV{RUSTFLAGS} "${rustflags}")
    endif()
    set(ENV{CARGO_ENCODED_RUSTFLAGS} "${encoded}")
    set(target_dir "${root}/${name}")
    file(MAKE_DIRECTORY "${target_dir}")
    execute_process(
        COMMAND "${CMAKE_COMMAND}" "-DCARGO=${root}/cargo" "-DTARGET_DIR=${target_dir}"
                -DPROFILE=dev -DCXX_COMPILER=clang++ -DLLD_LINKER=ld.lld -DCXX_COMPILER_ID=Clang
                ${ARGN} -P "${CMAKE_CURRENT_LIST_DIR}/../../cmake/BuildCrates.cmake"
        COMMAND_ERROR_IS_FATAL ANY)
    file(READ "${target_dir}/flags" actual)
    if(NOT "${actual}" STREQUAL "${expected}")
        string(REPLACE "${us}" "|" actual "${actual}")
        string(REPLACE "${us}" "|" expected "${expected}")
        message(FATAL_ERROR "${name}: expected '${expected}', got '${actual}'")
    endif()
endfunction()

string(ASCII 31 us)
set(base "-Clinker=clang++${us}-Clink-arg=--ld-path=ld.lld${us}-Clink-arg=-Wl,--no-mmap-output-file")
check_flags(defaults "" "" "${base}\nunset")
check_flags(plain "-C target-cpu=native -D warnings" ""
            "${base}${us}-C${us}target-cpu=native${us}-D${us}warnings\nunset")
set(encoded "-Clinker=custom${us}-Clink-arg=path with spaces;and semicolons")
check_flags(encoded "-D ignored" "${encoded}" "${base}${us}${encoded}\n-D ignored")
check_flags(frame_pointer "-Cforce-frame-pointers=no" ""
            "${base}${us}-Cforce-frame-pointers=yes${us}-Cforce-frame-pointers=no\nunset"
            -DHF3FS_ENABLE_FRAME_POINTER=ON)
check_flags(arm "" "" "${base}${us}-Clink-arg=-rtlib=compiler-rt${us}-Clink-arg=-unwindlib=libgcc\nunset"
            -DTARGET_ARCH=arm)

file(REMOVE_RECURSE "${root}")
