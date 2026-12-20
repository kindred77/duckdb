#include "catch.hpp"
#include "test_helpers.hpp"
#include "yihudb_fixture.hpp"
#include "duckdb/selfevol/runtime/projection_experiment.hpp"
#include <chrono>
#include <cstdio>

using namespace duckdb;
using namespace duckdb::selfevol;

TEST_CASE("Self evolution fixed fusion", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE src AS SELECT i id,NULLIF(i%17,0) a, NULLIF(i%101,0)::DOUBLE b "
	                          "FROM range(1000003) t(i)"));
	const string sql = "SELECT id,a,a*b p,b,id FROM src WHERE a=1 OR a=4 OR a=9";
	const string guarded = "SELECT id,CAST(CASE WHEN a=2 THEN 'bad' ELSE '1' END AS INT) FROM src WHERE a=1 OR a=4";
	auto expected = con.Query(sql);
	REQUIRE_FALSE(expected->HasError());
	for (auto mode : {FusionMode::SPLIT, FusionMode::FUSED}) {
		ProjectionExperiment::EnableFusion(*con.context, mode);
		auto explain = con.Query("EXPLAIN " + sql)->ToString();
		INFO(explain);
		REQUIRE(explain.find(mode == FusionMode::FUSED ? "Fused Product" : "Split Product") != string::npos);
		auto actual = con.Query(sql);
		REQUIRE_FALSE(actual->HasError());
		auto reference = con.Query(guarded);
		REQUIRE_FALSE(reference->HasError());
		REQUIRE(con.Query("EXPLAIN " + guarded)->ToString().find(" Product") == string::npos);
		REQUIRE(con.Query("SELECT CAST(CASE WHEN a=2 THEN 'bad' ELSE '1' END AS INT) FROM src WHERE a=1 OR a=2")
		            ->HasError());
		ProjectionExperiment::Disable(*con.context);
		auto truth = con.Query(sql);
		REQUIRE(truth->Equals(*actual));
	}
	for (idx_t repeat = 0; repeat < 3; repeat++) {
		for (auto mode : {FusionMode::OFF, FusionMode::SPLIT, FusionMode::FUSED, FusionMode::FUSED, FusionMode::SPLIT,
		                  FusionMode::OFF}) {
			if (mode != FusionMode::OFF) {
				ProjectionExperiment::EnableFusion(*con.context, mode);
			}
			auto start = std::chrono::steady_clock::now();
			auto result = con.Query(sql);
			auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
			REQUIRE_FALSE(result->HasError());
			REQUIRE(result->RowCount() == expected->RowCount());
			std::printf("FUSION,%u,%.3f\n", static_cast<uint32_t>(mode), elapsed);
			ProjectionExperiment::Disable(*con.context);
		}
	}
	std::fflush(stdout);
}

TEST_CASE("Self evolution fused minimum", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE items AS SELECT NULLIF(i%17,0) a, NULLIF(i%101,0)::DOUBLE b FROM range(100003) t(i)"));
	for (string sql : {"SELECT min(a*b) FROM items WHERE a=1 OR a=4 OR a=9",
	                   "SELECT min(a*b) FROM items WHERE a=1 OR a=4", "SELECT max(a*b) FROM items WHERE a=1 OR a=4"}) {
		auto native = con.Query(sql);
		REQUIRE_FALSE(native->HasError());
		ProjectionExperiment::EnableFusion(*con.context, FusionMode::FUSED);
		auto explain = con.Query("EXPLAIN " + sql)->ToString();
		INFO(explain);
		REQUIRE((explain.find("Fused Product Min") != string::npos) == (sql.find("min(") != string::npos));
		REQUIRE((explain.find("Fused Product Max") != string::npos) == (sql.find("max(") != string::npos));
		auto actual = con.Query(sql);
		ProjectionExperiment::Disable(*con.context);
		REQUIRE(native->Equals(*actual));
	}
}

TEST_CASE("Self evolution YihuDB fusion window", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE src AS SELECT pay_amount%17 a,tax_amount b FROM test.orders WHERE id<=4000000"));
	string sql = "SELECT min(a*b) FROM src WHERE a=1 OR a=4 OR a=9";
	auto native = con.Query(sql);
	auto enable = [&] {
		ProjectionExperiment::EnableFusion(*con.context, FusionMode::FUSED);
	};
	auto disable = [&] {
		ProjectionExperiment::Disable(*con.context);
	};
	enable();
	REQUIRE(con.Query("EXPLAIN " + sql)->ToString().find("Fused Product Min") != string::npos);
	auto actual = con.Query(sql);
	disable();
	REQUIRE_FALSE(actual->HasError());
	REQUIRE(native->Equals(*actual));
	YihuDBFixedWindow("derived_min").Measure(con, sql, enable, disable);
}

TEST_CASE("Self evolution nullable join count", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a AS SELECT i k FROM range(10003) t(i)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE b AS SELECT i k, NULLIF(i%7,0) v FROM range(9001) t(i)"));
	for (string threads : {"1", "4"}) {
		REQUIRE_NO_FAIL(con.Query("SET threads=" + threads));
		for (string condition : {"b.k IS NULL OR b.v>3", "b.v IS NULL", "b.k IS NULL", "b.v IS NOT NULL"}) {
			for (string arg : {"*", "b.k", "b.v", "DISTINCT b.v", "b.v+1"}) {
				auto query = "SELECT count(" + arg + ") FROM a LEFT JOIN b ON a.k=b.k WHERE " + condition;
				auto expected = con.Query(query);
				REQUIRE_FALSE(expected->HasError());
				ProjectionExperiment::EnableFusion(*con.context, FusionMode::SCAN_COUNT);
				auto plan = con.Query("EXPLAIN " + query)->ToString();
				auto actual = con.Query(query);
				ProjectionExperiment::Disable(*con.context);
				REQUIRE_FALSE(actual->HasError());
				REQUIRE(expected->Equals(*actual));
				INFO(plan);
				REQUIRE((plan.find("Fused Scan Count") != string::npos) ==
				        ((arg == "*" || arg == "b.k" || arg == "b.v") && condition != "b.v IS NOT NULL" &&
				         !(arg == "*" && condition == "b.k IS NULL")));
			}
		}
	}
}
TEST_CASE("Self evolution YihuDB fused cardinalities", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	auto &ctx = *con.context;
	using Clock = std::chrono::steady_clock;
	bool reverse = std::getenv("YIHUDB_REVERSE");
	for (auto item : vector<pair<string, FusionMode>> {{"Q274", FusionMode::FUSED},
	                                                   {"Q274", FusionMode::SCAN_COUNT},
	                                                   {"Q398", FusionMode::SCAN_COUNT},
	                                                   {"Q302", FusionMode::SCAN_COUNT},
	                                                   {"Q305", FusionMode::SCAN_COUNT},
	                                                   {"Q01", FusionMode::SCAN_COUNT}}) {
		auto sql = YihuDBQuery(root, item.first);
		string marker = item.second == FusionMode::FUSED ? "Fused Constant Filter" : "Fused Scan Count";
		for (idx_t rep = 0; rep < 3; rep++) {
			unique_ptr<QueryResult> result[2];
			int64_t us[2];
			for (idx_t pos = 0; pos < 2; pos++) {
				auto arm = pos ^ reverse ^ (rep % 2);
				auto begin = Clock::now();
				if (arm) {
					ProjectionExperiment::EnableFusion(ctx, item.second);
				}
				if (!rep) {
					auto plan = con.Query("EXPLAIN " + sql)->ToString();
					INFO(plan);
					REQUIRE((plan.find(marker) != string::npos) == (arm && item.first != "Q01"));
				}
				result[arm] = con.Query(sql);
				if (arm) {
					ProjectionExperiment::Disable(ctx);
				}
				us[arm] = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - begin).count();
				REQUIRE_FALSE(result[arm]->HasError());
			}
			REQUIRE(result[0]->Equals(*result[1]));
			if (rep) {
				std::printf("FUSION,%s,%s,%lld,%lld\n", item.first.c_str(), marker.c_str(), (long long)us[0],
				            (long long)us[1]);
				std::fflush(stdout);
			}
		}
	}
}
