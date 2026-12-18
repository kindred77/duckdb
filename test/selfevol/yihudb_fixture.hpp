#pragma once
#include "test_helpers.hpp"
namespace duckdb {
inline void SetupYihuDB(Connection &con, const char *root) {
	REQUIRE_NO_FAIL(con.Query("SET threads=4"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET memory_limit='4GB'"));
	REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA test"));
	for (string table : {"city", "cust", "prod", "inv", "orders", "returns", "clicks"}) {
		REQUIRE_NO_FAIL(con.Query("CREATE VIEW test." + table + " AS SELECT * FROM read_parquet('" + string(root) +
		                          "/data/" + table + ".parquet')"));
	}
}

} // namespace duckdb
