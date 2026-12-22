find_package(Threads REQUIRED)
if(NOT TARGET duckdb_lz4)
  add_third_party(lz4)
endif()
add_third_party(rocksdb)
add_third_party(roaring)

add_library(rocks_storage_contracts STATIC storage/storage_contracts.cpp)
target_include_directories(rocks_storage_contracts PUBLIC include)
target_compile_features(rocks_storage_contracts PUBLIC cxx_std_20)
set_target_properties(rocks_storage_contracts PROPERTIES POSITION_INDEPENDENT_CODE ON)
add_library(rocks_storage_runtime STATIC storage/base_codec.cpp io/base_file.cpp io/native_environment.cpp storage/delta_store.cpp
  storage/position_set_codec.cpp storage/delete_bitmap.cpp
  storage/memory_admission.cpp storage/native_resources.cpp storage/bitmap_codec.cpp storage/bitmap_merge.cpp
  storage/bitmap_store.cpp storage/native_reclaim.cpp
  storage/column_predicate.cpp storage/column_page_synopsis.cpp storage/column_statistics.cpp
  storage/base_maintenance.cpp storage/storage_domain.cpp storage/storage_data.cpp transaction/rocks_transaction.cpp transaction/rocks_transaction_manager.cpp
  catalog/rocks_catalog.cpp execution/rocks_scan.cpp execution/rocks_scan_work.cpp execution/rocks_planning_facts.cpp execution/rocks_dml.cpp)
target_include_directories(rocks_storage_runtime PUBLIC include PRIVATE
  ${_DUCKDB_PROJECT_SRC_DIR}/third_party/lz4 ${_DUCKDB_PROJECT_SRC_DIR}/third_party/mbedtls/include
  ${_DUCKDB_PROJECT_SRC_DIR}/third_party/rocksdb)
target_link_libraries(rocks_storage_runtime PUBLIC rocks_storage_contracts PRIVATE duckdb_lz4 duckdb_mbedtls duckdb_rocksdb duckdb_fastpforlib)
target_link_libraries(rocks_storage_runtime PUBLIC duckdb_roaring)
set_target_properties(rocks_storage_runtime PROPERTIES POSITION_INDEPENDENT_CODE ON)
build_extension_library(rocksdb rocksdb_extension.cpp)
target_link_libraries(rocksdb_extension rocks_storage_runtime duckdb_rocksdb)
target_link_libraries(rocksdb_loadable_extension rocks_storage_runtime duckdb_rocksdb)
