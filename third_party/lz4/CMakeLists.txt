# Shared by the native Parquet extension and the optional Rocks storage backend.
add_library(duckdb_lz4 STATIC lz4.cpp)
target_include_directories(duckdb_lz4 PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>)
set_target_properties(duckdb_lz4 PROPERTIES POSITION_INDEPENDENT_CODE ON)
install(TARGETS duckdb_lz4 EXPORT "${DUCKDB_EXPORT_SET}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")
