duckdb_add_test_bundle(yihudb_selfevol_tests SOURCES filter_baseline.cpp)
if(WIN32)
  link_extension_libraries(yihudb_selfevol_tests_loadable_extension "")
endif()
