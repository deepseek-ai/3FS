function(hf3fs_import_fdb prefix)
    foreach(header IN ITEMS fdb_c.h fdb_c_options.g.h fdb_c_types.h)
        if(NOT EXISTS "${prefix}/include/foundationdb/${header}")
            message(FATAL_ERROR "Missing FoundationDB header: ${prefix}/include/foundationdb/${header}")
        endif()
    endforeach()
    # Restrict both halves of the client to the same prefix, even after a reconfigure.
    find_file(FDB_CLIENT_LIB libfdb_c.so PATHS "${prefix}"
        PATH_SUFFIXES lib lib64 "lib/${CMAKE_LIBRARY_ARCHITECTURE}" NO_DEFAULT_PATH NO_CACHE REQUIRED)
    add_library(fdb_c SHARED IMPORTED)
    set_target_properties(fdb_c PROPERTIES
        IMPORTED_LOCATION "${FDB_CLIENT_LIB}"
        INTERFACE_INCLUDE_DIRECTORIES "${prefix}/include")
endfunction()

if(HF3FS_FDB_ROOT)
    hf3fs_import_fdb("${HF3FS_FDB_ROOT}")
    set(FDB_BIN_DIR "${HF3FS_FDB_ROOT}/bin")
    return()
endif()

if(TARGET_ARCH STREQUAL "x86")
    set(FDB_VERSION "7.1.11")
    set(FDB_DEB_NAME "foundationdb-clients_${FDB_VERSION}-1_amd64.deb")
    set(FDB_DEB_SHA256 "235a49f5458dbf0d276509d42872c4b7134716f87c547d37cde8021680cd6e58")
    set(FDB_SERVER_NAME "fdbserver.x86_64")
    set(FDB_SERVER_SHA256 "f6f94e0874343d76a39d76e4ddac3afdc99df6b816dad32d8fd8cd0ae239898e")
    set(FDB_CLI_NAME "fdbcli.x86_64")
    set(FDB_CLI_SHA256 "e2d1d2f24cf2f1c5a741e33e60dfb085f80b05b45bf2071beb7c6b168e654b5e")
else()
    set(FDB_VERSION "7.3.68")
    set(FDB_DEB_NAME "foundationdb-clients_${FDB_VERSION}-1_aarch64.deb")
    set(FDB_DEB_SHA256 "07624baeb3d2fc451a68f6bcae7aa0fb7d5bd64aa8ff2fb0f81bcc49a035216f")
    set(FDB_SERVER_NAME "fdbserver.aarch64")
    set(FDB_SERVER_SHA256 "52e04109aa85aa1b75c8e2809b7e12dfe00f533414163b3a7f88fbb1be06e8ce")
    set(FDB_CLI_NAME "fdbcli.aarch64")
    set(FDB_CLI_SHA256 "ed300085fb4f41af0b4854fa2c19f38c137f03d59825f7c8c7e0f136d9ef7bfb")
endif()

set(FDB_RELEASE_URL "${HF3FS_FDB_RELEASE_URL}/${FDB_VERSION}")

# A .deb is an ar archive containing a compressed data tarball. CMake can
# extract both layers, including on hosts without Debian packaging tools.
set(FDB_CLIENT_DIR "${CMAKE_CURRENT_BINARY_DIR}/fdb-dependencies/client-pkg")
set(FDB_STAMP "${FDB_CLIENT_DIR}/.extracted-${FDB_DEB_SHA256}")
if(NOT EXISTS "${FDB_STAMP}" OR NOT EXISTS "${FDB_CLIENT_DIR}/usr/lib/libfdb_c.so"
   OR NOT EXISTS "${FDB_CLIENT_DIR}/usr/include/foundationdb/fdb_c.h")
    set(FDB_DEB "${CMAKE_CURRENT_BINARY_DIR}/download/foundationdb-clients.deb")
    file(DOWNLOAD "${FDB_RELEASE_URL}/${FDB_DEB_NAME}" "${FDB_DEB}"
        EXPECTED_HASH SHA256=${FDB_DEB_SHA256} SHOW_PROGRESS STATUS FDB_STATUS)
    list(GET FDB_STATUS 0 FDB_STATUS_CODE)
    if(NOT FDB_STATUS_CODE EQUAL 0)
        message(FATAL_ERROR "Failed to download ${FDB_DEB_NAME}: ${FDB_STATUS}")
    endif()
    file(REMOVE_RECURSE "${FDB_CLIENT_DIR}")
    file(ARCHIVE_EXTRACT INPUT "${FDB_DEB}" DESTINATION "${FDB_CLIENT_DIR}" PATTERNS "data.tar.*")
    file(GLOB FDB_DATA "${FDB_CLIENT_DIR}/data.tar.*")
    file(ARCHIVE_EXTRACT INPUT "${FDB_DATA}" DESTINATION "${FDB_CLIENT_DIR}")
    file(REMOVE "${FDB_DATA}")
    file(TOUCH "${FDB_STAMP}")
endif()
hf3fs_import_fdb("${FDB_CLIENT_DIR}/usr")

if(BUILD_TESTING)
    set(FDB_BIN_DIR "${CMAKE_CURRENT_BINARY_DIR}/bin")
    foreach(tool IN ITEMS SERVER CLI)
        string(TOLOWER "fdb${tool}" binary)
        file(DOWNLOAD "${FDB_RELEASE_URL}/${FDB_${tool}_NAME}" "${FDB_BIN_DIR}/${binary}"
            EXPECTED_HASH SHA256=${FDB_${tool}_SHA256} SHOW_PROGRESS STATUS FDB_STATUS)
        list(GET FDB_STATUS 0 FDB_STATUS_CODE)
        if(NOT FDB_STATUS_CODE EQUAL 0)
            message(FATAL_ERROR "Failed to download ${binary}: ${FDB_STATUS}")
        endif()
        file(CHMOD "${FDB_BIN_DIR}/${binary}"
            PERMISSIONS OWNER_EXECUTE OWNER_WRITE OWNER_READ GROUP_EXECUTE GROUP_READ WORLD_EXECUTE WORLD_READ)
    endforeach()
endif()
