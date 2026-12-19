#pragma once
#include "test_helpers.hpp"
#include "duckdb/selfevol/compiler/jit_page_budget.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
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

inline string YihuDBQuery(const string &root, const string &key) {
	std::ifstream file(root + "/test/queries_full/" + key + ".sql");
	REQUIRE(file.good());
	std::stringstream buf;
	buf << file.rdbuf();
	return buf.str();
}

inline idx_t YihuDBReusePairs(idx_t default_pairs) {
	auto value = std::getenv("YIHUDB_REUSE_PAIRS");
	if (!value) {
		return default_pairs;
	}
	string option(value);
	for (idx_t pairs : {8U, 12U, 16U, 20U, 40U}) {
		if (option == std::to_string(pairs) && pairs >= default_pairs) {
			return pairs;
		}
	}
	throw InvalidInputException("Unsupported YihuDB reuse window");
}

class YihuDBFixedWindow {
	using Clock = std::chrono::steady_clock;

public:
	explicit YihuDBFixedWindow(const string &key_p) : key(key_p), start(Clock::now()) {
	}
	void Built(const selfevol::JitPageBudget &pages) const {
		auto us = Elapsed(start);
		if (enabled) {
			REQUIRE(pages.reserved.load() > 0);
			REQUIRE(pages.last_worker_rss.load() > 0);
			std::printf("FIXED_BUILD,%s,%lld,%llu,%llu\n", key.c_str(), (long long)us,
			            (unsigned long long)pages.reserved.load(), (unsigned long long)pages.last_worker_rss.load());
		}
	}
	// The caller warms both arms and removes observation before entering the window.
	template <class ENABLE, class DISABLE>
	void Measure(Connection &con, const string &sql, ENABLE enable, DISABLE disable, idx_t pairs = 4) const {
		if (!enabled) {
			return;
		}
		for (idx_t pair = 0; pair < pairs; pair++) {
			unique_ptr<QueryResult> result[2];
			for (idx_t pos = 0; pos < 2; pos++) {
				auto fixed = pos ^ (pair % 4 == 1 || pair % 4 == 2) ^ (std::getenv("YIHUDB_REVERSE") != nullptr);
				auto begin = Clock::now();
				if (fixed) {
					enable();
				}
				result[fixed] = con.Query(sql);
				if (fixed) {
					disable();
				}
				auto elapsed = Elapsed(begin);
				REQUIRE_FALSE(result[fixed]->HasError());
				std::printf("FIXED_TIME,%s,%u,%u,%u,%lld\n", key.c_str(), NumericCast<uint32_t>(pair),
				            NumericCast<uint32_t>(pos), NumericCast<uint32_t>(fixed), (long long)elapsed);
			}
			REQUIRE(result[0]->Equals(*result[1]));
			std::fflush(stdout);
		}
	}

private:
	static int64_t Elapsed(Clock::time_point begin) {
		return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - begin).count();
	}
	const bool enabled = std::getenv("YIHUDB_FIXED_WINDOW") != nullptr;
	const string key;
	const Clock::time_point start;
};
} // namespace duckdb
