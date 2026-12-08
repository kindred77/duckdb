duckdb_add_test_bundle(yihudb_program_tests
  SOURCES test_mysql_wire.cpp test_mysql_frames.cpp
  LINK_LIBRARIES yihudb_mysql_common)
