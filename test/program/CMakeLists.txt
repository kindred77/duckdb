duckdb_add_test_bundle(yihudb_program_tests
  SOURCES test_mysql_wire.cpp test_mysql_frames.cpp test_duckdb_session.cpp test_mysql_server.cpp
    test_mysql_client.cpp test_terminal_output.cpp
  LINK_LIBRARIES yihudb_mysql_common yihudb_duckdb_session yihudb_mysql_server dbclient_repl)
if(WIN32)
  link_extension_libraries(yihudb_program_tests_loadable_extension "")
endif()
