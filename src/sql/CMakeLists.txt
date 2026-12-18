add_library(sqlite3 STATIC sqlite3/sqlite3.c sqlite3/sqlite3.h sqlite3/sqlite3ext.h)
target_include_directories(sqlite3 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(sqlite3 PRIVATE SQLITE_ENABLE_RTREE)
target_compile_definitions(sqlite3 PRIVATE SQLITE_ENABLE_FTS4)
target_compile_definitions(sqlite3 PRIVATE SQLITE_ENABLE_FTS5)

include("${PROJECT_SOURCE_DIR}/cmake/Libpqxx.cmake")
target_add_lib(sql common hf3fs_pqxx sqlite3)
