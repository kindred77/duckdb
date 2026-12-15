add_library(dbclient_core STATIC src/session/MySqlConnection.cpp)
target_include_directories(dbclient_core PUBLIC include)
target_link_libraries(dbclient_core PUBLIC yihudb_mysql_common)
set_target_properties(dbclient_core PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_library(dbclient_repl STATIC
  src/repl/LineEditor.cpp src/repl/SecretReader.cpp src/repl/QueryMonitor.cpp
  src/repl/ResultPrinter.cpp src/repl/SqlStatementAccumulator.cpp
  src/repl/TerminalDisplay.cpp src/repl/TerminalStyle.cpp)
target_include_directories(dbclient_repl PUBLIC include)
target_include_directories(dbclient_repl PRIVATE ${PROJECT_SOURCE_DIR}/third_party/utf8proc/include)
target_link_libraries(dbclient_repl PUBLIC dbclient_core indicators::indicators PRIVATE replxx::replxx duckdb_utf8proc Threads::Threads)
set_target_properties(dbclient_repl PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_executable(dbclient src/main.cpp)
if(MINGW)
  target_link_options(dbclient PRIVATE -municode)
endif()
target_link_libraries(dbclient PRIVATE dbclient_repl)
