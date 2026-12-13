duckdb_add_test_bundle(yihudb_rocks_tests
  SOURCES test_source_thread_profile.cpp test_scan_metrics.cpp test_scan_predicates.cpp test_scan_cursor.cpp test_lookup_columns.cpp test_primary_batch.cpp test_storage_contracts.cpp test_native_dependency.cpp test_datachunk_boundary.cpp
          test_base_file.cpp test_base_scale.cpp
          test_directory_sync.cpp test_delta_records.cpp test_delete_bitmap.cpp test_native_resources.cpp test_domain_metadata.cpp test_delta_transaction.cpp test_native_transaction.cpp test_wal_faults.cpp test_catalog_scan.cpp test_dml_identity.cpp
  LINK_LIBRARIES rocks_storage_runtime duckdb_rocksdb)
if(TARGET rocksdb_loadable_extension)
  add_dependencies(yihudb_rocks_tests_loadable_extension rocksdb_loadable_extension)
endif()
if(WIN32)
  link_extension_libraries(yihudb_rocks_tests_loadable_extension "")
endif()
if(BUILD_YIHUDB_PROGRAMS)
  target_sources(yihudb_rocks_tests_loadable_extension PRIVATE test_mysql_storage.cpp)
  target_link_libraries(yihudb_rocks_tests_loadable_extension yihudb_mysql_server)
endif()
