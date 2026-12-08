add_library(yihudb_mysql_common STATIC
  src/net/Socket.cpp
  src/proto/MySqlAuth.cpp
  src/proto/MySqlCommand.cpp
  src/proto/MySqlError.cpp
  src/proto/MySqlFrames.cpp
  src/proto/MySqlHandshake.cpp
  src/proto/MySqlPacket.cpp
  src/proto/MySqlResultSet.cpp)
target_include_directories(yihudb_mysql_common PUBLIC include)
target_compile_features(yihudb_mysql_common PUBLIC cxx_std_20)
target_include_directories(yihudb_mysql_common PRIVATE ${PROJECT_SOURCE_DIR}/third_party/mbedtls/include)
target_link_libraries(yihudb_mysql_common PRIVATE duckdb_mbedtls)
set_target_properties(yihudb_mysql_common PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(WIN32)
  target_link_libraries(yihudb_mysql_common PUBLIC ws2_32 bcrypt)
endif()
