add_library(yihudb_duckdb_session STATIC
  src/engine/duckdb_session.cpp
  src/engine/mysql_type_mapping.cpp)
target_include_directories(yihudb_duckdb_session PUBLIC include)
# Consumers select the native executable core or the test bundle's own core.
target_compile_definitions(yihudb_duckdb_session PRIVATE DUCKDB_STATIC_BUILD)
target_link_libraries(yihudb_duckdb_session PUBLIC yihudb_mysql_common)
set_target_properties(yihudb_duckdb_session PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_library(yihudb_mysql_server STATIC src/server/mysql_server.cpp src/net/Listener.cpp)
target_link_libraries(yihudb_mysql_server PUBLIC yihudb_duckdb_session Threads::Threads)
target_compile_definitions(yihudb_mysql_server PRIVATE DUCKDB_STATIC_BUILD)
set_target_properties(yihudb_mysql_server PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_executable(dbserver src/main.cpp)
if(MINGW)
  target_link_options(dbserver PRIVATE -municode)
endif()
target_compile_definitions(dbserver PRIVATE DUCKDB_STATIC_BUILD)
target_link_libraries(dbserver PRIVATE yihudb_mysql_server duckdb_static)
link_extension_libraries(dbserver PRIVATE)
