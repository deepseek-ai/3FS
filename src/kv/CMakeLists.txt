add_library(leveldb_logger STATIC LevelDBLogger.cpp)
target_link_libraries(leveldb_logger PUBLIC common leveldb)
target_compile_options(leveldb_logger PRIVATE "-fno-rtti")

target_add_lib(kv common leveldb leveldb_logger rocksdb)
target_include_directories(kv PUBLIC ${HF3FS_ROCKSDB_SOURCE_DIR}/include)
