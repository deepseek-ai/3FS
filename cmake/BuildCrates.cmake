# cxx-build reads the environment even when Cargo receives --target-dir.
set(ENV{CARGO_TARGET_DIR} "${TARGET_DIR}")
# CMake does not forward the Make jobserver descriptors to this script.
unset(ENV{MAKEFLAGS})
unset(ENV{MFLAGS})
unset(ENV{MAKELEVEL})

if(JOBS AND "$ENV{CARGO_BUILD_JOBS}" STREQUAL "")
    set(ENV{CARGO_BUILD_JOBS} "${JOBS}")
endif()

# Align Cargo's C/C++ compilers and linker with the CMake toolchain unless the
# caller explicitly overrides them in the environment.
if(C_COMPILER AND "$ENV{CC}" STREQUAL "")
    set(ENV{CC} "${C_COMPILER}")
endif()
if(CXX_COMPILER AND "$ENV{CXX}" STREQUAL "")
    set(ENV{CXX} "${CXX_COMPILER}")
endif()

set(_rustflags "")
if(CXX_COMPILER)
    list(APPEND _rustflags "-Clinker=${CXX_COMPILER}")
    if(LLD_LINKER)
        # Memory-mapped linker output can SIGBUS on 3FS FUSE build directories.
        list(APPEND _rustflags "-Clink-arg=--ld-path=${LLD_LINKER}" "-Clink-arg=-Wl,--no-mmap-output-file")
    endif()
    if(TARGET_ARCH STREQUAL "arm" AND CXX_COMPILER_ID MATCHES "Clang")
        list(APPEND _rustflags "-Clink-arg=-rtlib=compiler-rt" "-Clink-arg=-unwindlib=libgcc")
    endif()
endif()
if(HF3FS_ENABLE_FRAME_POINTER)
    list(APPEND _rustflags "-Cforce-frame-pointers=yes")
endif()

# Cargo prefers encoded flags. Keep them opaque and put caller overrides last.
string(ASCII 31 _us)
if(NOT "$ENV{CARGO_ENCODED_RUSTFLAGS}" STREQUAL "")
    if(_rustflags)
        list(JOIN _rustflags "${_us}" _prefix)
        set(ENV{CARGO_ENCODED_RUSTFLAGS} "${_prefix}${_us}$ENV{CARGO_ENCODED_RUSTFLAGS}")
    endif()
else()
    if(NOT "$ENV{RUSTFLAGS}" STREQUAL "")
        separate_arguments(_user_rustflags UNIX_COMMAND "$ENV{RUSTFLAGS}")
        list(APPEND _rustflags "${_user_rustflags}")
        unset(ENV{RUSTFLAGS})
    endif()
    if(_rustflags)
        list(JOIN _rustflags "${_us}" _encoded_rustflags)
        set(ENV{CARGO_ENCODED_RUSTFLAGS} "${_encoded_rustflags}")
    endif()
endif()

if(HF3FS_ENABLE_LTO)
    if(PROFILE STREQUAL "release" AND "$ENV{CARGO_PROFILE_RELEASE_LTO}" STREQUAL "")
        set(ENV{CARGO_PROFILE_RELEASE_LTO} "thin")
    elseif(PROFILE STREQUAL "release-cmake" AND "$ENV{CARGO_PROFILE_RELEASE_CMAKE_LTO}" STREQUAL "")
        set(ENV{CARGO_PROFILE_RELEASE_CMAKE_LTO} "thin")
    endif()
endif()

# Cargo can cache build.rs even when clean removed the CXX output links.
# Invalidate only affected packages before the single workspace build.
# Check CACHEDIR.TAG too: generators such as Ninja pre-create BYPRODUCTS parent
# directories before Cargo has ever initialized TARGET_DIR.
if(IS_DIRECTORY "${TARGET_DIR}" AND EXISTS "${TARGET_DIR}/CACHEDIR.TAG")
    foreach(crate IN LISTS CRATES)
        set(bridge "${TARGET_DIR}/cxxbridge/${crate}/src/cxx.rs")
        if(NOT EXISTS "${bridge}.h" OR NOT EXISTS "${bridge}.cc")
            execute_process(COMMAND "${CARGO}" clean --target-dir "${TARGET_DIR}"
                            --profile "${PROFILE}" --package "${crate}" COMMAND_ERROR_IS_FATAL ANY)
        endif()
    endforeach()
endif()
execute_process(COMMAND "${CARGO}" build --locked --workspace --target-dir "${TARGET_DIR}"
                --profile "${PROFILE}" COMMAND_ERROR_IS_FATAL ANY)
