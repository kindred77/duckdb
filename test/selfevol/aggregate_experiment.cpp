#include "catch.hpp"
#include "yihudb_fixture.hpp"
#include "duckdb/selfevol/compiler/jit_page_budget.hpp"
#include "duckdb/selfevol/catalog/kernel_catalog.hpp"
#include <cstdlib>
#include <fstream>
#include <sstream>
#include "test_helpers.hpp"
#include "duckdb/selfevol/runtime/aggregate_experiment.hpp"
#include "duckdb/common/vector/vector_writer.hpp"

using namespace duckdb;
using namespace duckdb::selfevol;

static shared_ptr<BigIntAggregateKernel> RankKernel() {
#ifdef SELFEVOL_JITLINK_BUDGET
	return CompileBigIntAggregate(BigIntReduction::TOP_KEYS, make_shared_ptr<JitPageBudget>(1 << 20));
#else
	return CompileBigIntAggregate(BigIntReduction::TOP_KEYS);
#endif
}

#ifdef SELFEVOL_JITLINK_BUDGET
TEST_CASE("Self evolution rank batch preparation", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	vector<string> queries;
	for (auto key : {"Q36", "Q119", "Q152", "Q156"}) {
		queries.push_back(YihuDBQuery(root, key));
		REQUIRE_NO_FAIL(con.Query(queries.back()));
	}
	using Clock = std::chrono::steady_clock;
	auto elapsed = [](Clock::time_point start) {
		return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
	};
	for (idx_t i = 0; i < 4; i++) {
		bool reuse = (i == 1 || i == 2) != (std::getenv("YIHUDB_REVERSE") != nullptr);
		auto start = Clock::now();
		auto pages = make_shared_ptr<JitPageBudget>(1 << 20);
		auto batch = reuse ? JitPageBudget::BeginBatch(pages) : nullptr;
		int64_t observe = 0, compile = 0, validate = 0, retire = 0;
		idx_t peak = 0;
		for (auto &sql : queries) {
			auto mark = Clock::now();
			FilterWork observed;
			AggregateExperiment::ObserveRank(*con.context,
			                                 [&](const FilterWork &sample) { observed.Accumulate(sample); });
			auto native = con.Query(sql);
			AggregateExperiment::Disable(*con.context);
			REQUIRE_FALSE(native->HasError());
			REQUIRE(observed.eligible_rows > 0);
			observe += elapsed(mark);
			mark = Clock::now();
			auto code = CompileBigIntAggregate(BigIntReduction::TOP_KEYS, pages);
			compile += elapsed(mark);
			peak = MaxValue<idx_t>(peak, pages->reserved.load());
			mark = Clock::now();
			idx_t rows = 0;
			double baseline = 0, fixed = 0;
			AggregateExperiment::CalibrateRank(*con.context, *code, rows, baseline, fixed);
			REQUIRE(rows > 0);
			AggregateExperiment::Enable(*con.context, code);
			auto actual = con.Query(sql);
			AggregateExperiment::Disable(*con.context);
			REQUIRE_FALSE(actual->HasError());
			REQUIRE(native->Equals(*actual));
			REQUIRE(code->accepted.load() == observed.eligible_rows);
			REQUIRE(code->fallback.load() == 0);
			validate += elapsed(mark);
			mark = Clock::now();
			code.reset();
			retire += elapsed(mark);
		}
		batch.reset();
		REQUIRE(pages->reserved == 0);
		REQUIRE(pages->compilations == (reuse ? 1 : 4));
		REQUIRE(pages->image_hits == (reuse ? 3 : 0));
		std::printf("RANK_BATCH,%d,%lld,%lld,%lld,%lld,%lld,%llu,%llu,%llu\n", int(reuse), (long long)observe,
		            (long long)compile, (long long)validate, (long long)retire, (long long)elapsed(start),
		            (unsigned long long)peak, (unsigned long long)pages->worker_cpu_ns.load(),
		            (unsigned long long)pages->last_worker_rss.load());
	}
}
TEST_CASE("Self evolution rank preparation costs", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	for (idx_t j = 0; j < 9; j++) {
		auto pages = make_shared_ptr<JitPageBudget>(1 << 20);
		using Clock = std::chrono::steady_clock;
		auto begin = Clock::now();
		auto code = CompileBigIntAggregate(BigIntReduction::TOP_KEYS, pages);
		auto compiled = Clock::now();
		idx_t rows = 0;
		double native = 0, fixed = 0;
		auto gain = AggregateExperiment::CalibrateRank(*con.context, *code, rows, native, fixed);
		auto done = Clock::now();
		REQUIRE(rows > 0);
		REQUIRE(pages->worker_cpu_ns > 0);
		std::printf("PREP_COST,%llu,%llu,%llu,%llu,%llu,%llu,%.6f\n", (unsigned long long)j,
		            (unsigned long long)pages->worker_cpu_ns.load(),
		            (unsigned long long)std::chrono::duration_cast<std::chrono::nanoseconds>(compiled - begin).count(),
		            (unsigned long long)std::chrono::duration_cast<std::chrono::nanoseconds>(done - compiled).count(),
		            (unsigned long long)pages->last_worker_rss.load(), (unsigned long long)pages->reserved.load(),
		            gain);
		code.reset();
		REQUIRE(pages->reserved == 0);
	}
}
#endif
TEST_CASE("Self evolution partition indexes", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE win AS SELECT i,CASE WHEN i<8200 THEN 0 ELSE i%211 END p,DATE "
	                          "'2005-01-01'+NULLIF(i%73,11)::INT d, CASE WHEN i%17<>0 THEN repeat('a',21)||i::VARCHAR "
	                          "END s FROM range(9011) t(i)"));
	auto code = RankKernel();
	for (auto threads : {"1", "4"}) {
		REQUIRE_NO_FAIL(con.Query("SET threads=" + string(threads)));
		for (string fn : {"row_number()", "ntile(10)", "ntile(10000)", "lag(d)", "lag(d,2049,DATE '2020-01-01')",
		                  "lag(i,0)", "lag(i,3)", "lag(nullif(i%11,1)::DOUBLE,7)", "lag(s,9,'missing')", "lag(s,2560)",
		                  "lag(d,3)", "lag(d,0)", "lag(d,2051)", "lag(d,-1)", "lag(d IGNORE NULLS)", "ntile(i+1)"}) {
			auto sql = "SELECT i," + fn + " OVER(PARTITION BY p ORDER BY i) FROM win ORDER BY i";
			INFO(sql);
			auto expected = con.Query(sql);
			REQUIRE_FALSE(expected->HasError());
			code->accepted = 0;
			AggregateExperiment::Enable(*con.context, code);
			auto actual = con.Query(sql);
			AggregateExperiment::Disable(*con.context);
			REQUIRE_FALSE(actual->HasError());
			REQUIRE(expected->Equals(*actual));
			bool native = fn == "lag(d,-1)" || fn == "lag(d IGNORE NULLS)" || fn == "ntile(i+1)";
			REQUIRE(code->accepted.load() == (native ? 0 : 9011));
		}
	}
}
TEST_CASE("Self evolution merge rank window", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=4"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE ranks AS SELECT i, NULLIF(hash(i)%23,0) k, repeat('z',24)||i::VARCHAR v "
	                          "FROM range(600001) t(i)"));
	auto code = RankKernel();
	auto check = [&](string sql, idx_t hits) {
		INFO(sql);
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		code->accepted = 0;
		AggregateExperiment::EnableRuns(*con.context, code, AggregateExperiment::RankStage::MERGE);
		auto actual = con.Query(sql);
		AggregateExperiment::Disable(*con.context);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		REQUIRE(code->accepted.load() == hits);
	};
	REQUIRE_NO_FAIL(con.Query("SET memory_limit='48MB'"));
	check("SELECT i,k,v FROM ranks ORDER BY k DESC NULLS FIRST,i LIMIT 13 OFFSET 540000", 13);
	REQUIRE_NO_FAIL(con.Query("SET memory_limit='256MB'"));
	check("SELECT i,k FROM ranks ORDER BY k,i DESC LIMIT 32 OFFSET 599998", 3);
	check("SELECT i FROM ranks ORDER BY i LIMIT 1 OFFSET 600001", 0);
	check("SELECT i FROM ranks ORDER BY i LIMIT 100 OFFSET 500000", 0);
	check("SELECT i,k,v FROM ranks ORDER BY k,i LIMIT 777 OFFSET 540000", 777);
	check("SELECT k FROM ranks ORDER BY k LIMIT 1000000 OFFSET 590000", 10001);
	check("SELECT i FROM ranks ORDER BY i LIMIT 1048577 OFFSET 500000", 0);
	check("SELECT k FROM ranks ORDER BY k NULLS FIRST LIMIT 17 OFFSET 500000", 17);
	string branches =
	    "SELECT * FROM ((SELECT i FROM ranks ORDER BY i DESC) UNION ALL (SELECT i FROM ranks ORDER BY i)) u ";
	check(branches + "LIMIT 9 OFFSET 599997", 0);
	check(branches + "LIMIT 12 OFFSET 1100000", 0);
	check(branches + "LIMIT 5 OFFSET 1200002", 0);
}

TEST_CASE("Self evolution shared prefix sort", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto code = RankKernel();
	for (auto prefix : {7, 10, 16, 25}) {
		for (bool outlier : {false, true}) {
			auto sql = "SELECT (CASE WHEN i=" + to_string(outlier ? 77 : -1) + " THEN '!' ELSE repeat('x'," +
			           to_string(prefix) +
			           ") END) || (hash(i)%50000)::VARCHAR s, i FROM range(200003) t(i) ORDER BY s, i DESC";
			INFO(sql);
			auto expected = con.Query(sql);
			REQUIRE_FALSE(expected->HasError());
			code->accepted = 0;
			AggregateExperiment::EnableRuns(*con.context, code);
			auto actual = con.Query(sql);
			AggregateExperiment::Disable(*con.context);
			REQUIRE_FALSE(actual->HasError());
			REQUIRE(expected->Equals(*actual));
			REQUIRE(code->accepted.load() == (outlier ? 0 : 32));
		}
	}
}

TEST_CASE("Self evolution binary sort payloads", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE packed AS SELECT i, NULLIF(i%23,5) k, CASE WHEN i%5=0 THEN NULL WHEN i%7=0 "
	                          "THEN '' ELSE repeat('中',(i%32)::INT)||i::VARCHAR END v FROM range(65539) t(i)"));
	auto code = RankKernel();
	for (auto threads : {"1", "4"}) {
		REQUIRE_NO_FAIL(con.Query("SET threads=" + string(threads)));
		for (string order : {"i DESC", "k DESC NULLS FIRST,i", "v DESC NULLS LAST,i", "k,v DESC,i", "v,k,i DESC"}) {
			auto sql = "SELECT i,k,v,hash(i) FROM packed ORDER BY " + order;
			INFO(sql);
			auto expected = con.Query(sql);
			REQUIRE_FALSE(expected->HasError());
			code->accepted = 0;
			AggregateExperiment::EnableRuns(*con.context, code);
			auto actual = con.Query(sql);
			AggregateExperiment::Disable(*con.context);
			REQUIRE_FALSE(actual->HasError());
			REQUIRE(expected->Equals(*actual));
			REQUIRE(code->accepted.load() == 65539);
		}
	}
}
TEST_CASE("Self evolution ordered payload windows", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	// Keep the leading row groups so late violations exercise full replay.
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='row_group_pruner'"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET memory_limit='256MB'"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE ord AS SELECT i::INTEGER k, NULLIF((i%101)::TINYINT,2) a, DATE "
	                          "'1990-01-01'+NULLIF(i%41,1)::INTEGER d, CASE WHEN i%7=0 THEN NULL ELSE "
	                          "repeat('长',(i%11)::INT)||i::VARCHAR END s FROM range(300005) r(i)"));
	auto code = RankKernel();
	auto check = [&](const string &sql, bool match, bool replay) {
		INFO(sql);
		FilterWork observed;
		AggregateExperiment::ObserveRank(*con.context, [&](const FilterWork &sample) { observed.Accumulate(sample); });
		auto expected = con.Query(sql);
		AggregateExperiment::Disable(*con.context);
		REQUIRE(observed.eligible_rows == (match ? 300005 : 0));
		REQUIRE_FALSE(expected->HasError());
		code->accepted = 0;
		code->fallback = 0;
		AggregateExperiment::Enable(*con.context, code);
		auto actual = con.Query(sql);
		AggregateExperiment::Disable(*con.context);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		REQUIRE(code->accepted.load() == (match ? 300005 : 0));
		REQUIRE((code->fallback.load() > 0) == replay);
	};
	check("SELECT a,k FROM ord ORDER BY k LIMIT 20 OFFSET 299990", true, false);
	check("SELECT k,s,a FROM ord ORDER BY k,a,s LIMIT 5004 OFFSET 230117", true, false);
	check("SELECT k,d,a FROM ord ORDER BY k,a LIMIT 6789 OFFSET 250000", true, false);
	check("SELECT k,d,a FROM ord ORDER BY k,a LIMIT 6 OFFSET 320000", true, false);
	check("SELECT k,d,a FROM ord ORDER BY k DESC,a LIMIT 6 OFFSET 220000", false, true);
	REQUIRE_NO_FAIL(con.Query("UPDATE ord SET k=282709 WHERE k=282710"));
	check("SELECT k,s,a FROM ord ORDER BY k,a,s LIMIT 100 OFFSET 282660", false, true);
	REQUIRE_NO_FAIL(con.Query("UPDATE ord SET k=NULL WHERE k=228555"));
	check("SELECT k,d,a FROM ord ORDER BY k NULLS FIRST,a LIMIT 20 OFFSET 228550", false, true);
}
TEST_CASE("Self evolution packed rank windows", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET memory_limit='256MB'"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE ord AS SELECT (i%251-125)::TINYINT a,(i*173%900001-320000)::INTEGER "
	                          "b,i::INTEGER c FROM range(300005) r(i)"));
	auto code = RankKernel();
	auto check = [&](const string &sql, bool match) {
		INFO(sql);
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		code->accepted = 0;
		code->fallback = 0;
		AggregateExperiment::Enable(*con.context, code);
		auto actual = con.Query(sql);
		AggregateExperiment::Disable(*con.context);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		INFO(code->fallback.load());
		REQUIRE((code->accepted.load() > 0) == match);
	};
	check("SELECT a,b FROM ord ORDER BY a DESC,b LIMIT 9 OFFSET 210000", true);
	check("SELECT DATE '1990-01-01'+NULLIF(a,42)::INTEGER d,b FROM ord ORDER BY d DESC NULLS FIRST,b LIMIT 17 OFFSET "
	      "270000",
	      true);
	check("SELECT CASE WHEN a=42 THEN DATE 'infinity' ELSE DATE '1990-01-01'+a::INTEGER END d,b FROM ord ORDER BY d "
	      "ASC NULLS LAST,b LIMIT 17 OFFSET 270000",
	      false);
	check("SELECT b FROM ord ORDER BY b DESC LIMIT 41 OFFSET 220000", true);
	check("SELECT a FROM ord ORDER BY a LIMIT 20 OFFSET 200000", true);
	check("SELECT DATE '1990-01-01'+a::INTEGER d,b FROM ord ORDER BY d DESC,b LIMIT 17 OFFSET 270000", true);
	check("SELECT DATE '1990-01-01'+a::INTEGER d FROM ord ORDER BY d LIMIT 17 OFFSET 270000", true);
	check("SELECT a,b FROM ord ORDER BY b DESC,a DESC LIMIT 4000 OFFSET 299001", true);
	check("SELECT b,c FROM ord ORDER BY b,c DESC LIMIT 1 OFFSET 310000", true);
	check("SELECT a,b,c FROM ord ORDER BY b,c LIMIT 5 OFFSET 270000", false);
	REQUIRE_NO_FAIL(con.Query("UPDATE ord SET a=NULL WHERE c=282710"));
	check("SELECT a,b FROM ord ORDER BY a DESC NULLS FIRST,b LIMIT 10 OFFSET 250000", true);
	REQUIRE_NO_FAIL(con.Query("UPDATE ord SET a=NULL WHERE c%11=0"));
	check("SELECT a,b FROM ord ORDER BY a ASC NULLS LAST,b DESC LIMIT 10 OFFSET 295000", true);
	check("SELECT b,a FROM ord ORDER BY b DESC,a NULLS FIRST LIMIT 10 OFFSET 215000", true);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE tags AS SELECT CASE WHEN c%7=0 THEN NULL WHEN c%11=0 THEN '' ELSE "
	                          "repeat('界',6)||c%3 END s,b,c FROM ord"));
	check("SELECT s,b FROM tags ORDER BY s DESC NULLS LAST,b LIMIT 10 OFFSET 290000", true);
	check("SELECT b,s FROM tags ORDER BY s NULLS FIRST,b DESC LIMIT 10 OFFSET 150000", true);
	check("SELECT CASE WHEN c<100000 THEN s ELSE c::VARCHAR END t,b FROM tags ORDER BY t,b LIMIT 10 OFFSET 150000",
	      false);
	REQUIRE_NO_FAIL(con.Query("UPDATE ord SET b=NULL WHERE c=299000"));
	check("SELECT a,b FROM ord ORDER BY a DESC NULLS LAST,b LIMIT 10 OFFSET 250000", false);
	check("SELECT b FROM ord ORDER BY b DESC NULLS LAST LIMIT 10 OFFSET 250000", false);
	check("SELECT b FROM ord ORDER BY b ASC NULLS FIRST LIMIT 10 OFFSET 250000", false);
}
TEST_CASE("Self evolution adjacent dates", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE dates AS SELECT i, NULLIF(i%7,2) p, (i/400000)::INT s, DATE '2000-01-01' + "
	                          "NULLIF((i%500)::INT,1) d FROM range(1200001) t(i)"));
	auto code = RankKernel();
	for (auto threads : {"1", "4"}) {
		REQUIRE_NO_FAIL(con.Query("SET threads=" + string(threads)));
		for (string args : {"d", "d,1,NULL", "d,2", "d,1,DATE '1900-01-01'", "d IGNORE NULLS"}) {
			auto sql = "SELECT i,lag(" + args + ") OVER(PARTITION BY p,s ORDER BY d,i) FROM dates ORDER BY i";
			auto native = con.Query(sql);
			REQUIRE_FALSE(native->HasError());
			code->accepted = 0;
			AggregateExperiment::EnableRank(*con.context, code, AggregateExperiment::RankMode::DATE_SHIFT);
			auto actual = con.Query(sql);
			AggregateExperiment::Disable(*con.context);
			REQUIRE_FALSE(actual->HasError());
			REQUIRE(native->Equals(*actual));
			INFO(args);
			REQUIRE((code->accepted.load() > 0) == (args == "d" || args == "d,1,NULL"));
		}
	}
}
TEST_CASE("Self evolution partition prefix", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE keys AS SELECT i,i%101 x, NULLIF((i*137)%901,1) k FROM range(300000) t(i)"));
	auto code = RankKernel();
	auto check = [&](const string &filter, const string &sort, bool match) {
		auto sql = "SELECT k,i,rn FROM (SELECT k,i,row_number() OVER(PARTITION BY k ORDER BY x DESC,i DESC) rn "
		           "FROM keys) t WHERE " +
		           filter + " ORDER BY " + sort + " LIMIT 20 OFFSET 2";
		INFO(sql);
		auto native = con.Query(sql);
		REQUIRE_FALSE(native->HasError());
		code->accepted = 0;
		code->filtered_rows = 0;
		AggregateExperiment::EnableRank(*con.context, code, AggregateExperiment::RankMode::PARTITION_PREFIX);
		auto actual = con.Query(sql);
		AggregateExperiment::Disable(*con.context);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(native->Equals(*actual));
		REQUIRE((code->filtered_rows.load() > 0) == match);
	};
	for (auto n : {"1", "4"}) {
		REQUIRE_NO_FAIL(con.Query("SET threads=" + string(n)));
		check("rn < 4", "k NULLS LAST,rn", true);
		check("rn <= 1", "k NULLS LAST,rn", true);
		check("rn < 4", "k NULLS FIRST,rn", false);
		check("rn < 4", "k DESC,rn", false);
		check("i < 50", "k,rn", false);
		check("rn > 4", "k,rn", false);
	}
}
#ifdef SELFEVOL_JITLINK_BUDGET
TEST_CASE("Self evolution YihuDB partition prefix", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto sample = std::getenv("YIHUDB_DATE_SHIFT");
	string key = sample ? sample : "Q721";
	auto sql = YihuDBQuery(root, key);
	REQUIRE_NO_FAIL(con.Query(sql));
	using Clock = std::chrono::steady_clock;
	auto us = [](Clock::time_point t) {
		return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t).count();
	};
	auto start = Clock::now();
	auto pages = make_shared_ptr<JitPageBudget>(1 << 20);
	auto code = CompileBigIntAggregate(BigIntReduction::TOP_KEYS, pages);
	idx_t rows = 0;
	double a = 0, b = 0;
	AggregateExperiment::CalibrateRank(*con.context, *code, rows, a, b);
	auto prep = us(start);
	int64_t net = -prep, noise = 0;
	auto measure = [&](const string &id, const string &query) {
		for (idx_t j = 0; j < 2; j++) {
			auto swap = (j == 1) != (std::getenv("YIHUDB_REVERSE") != nullptr);
			unique_ptr<QueryResult> result[2];
			int64_t elapsed[2];
			code->accepted = 0;
			code->filtered_rows = 0;
			code->fallback = 0;
			for (idx_t k = 0; k < 2; k++) {
				auto arm = k ^ swap;
				start = Clock::now();
				if (arm) {
					AggregateExperiment::EnableRank(*con.context, code,
					                                sample ? AggregateExperiment::RankMode::DATE_SHIFT
					                                       : AggregateExperiment::RankMode::PARTITION_PREFIX);
				}
				result[arm] = con.Query(query);
				if (arm) {
					AggregateExperiment::Disable(*con.context);
				}
				elapsed[arm] = us(start);
				REQUIRE_FALSE(result[arm]->HasError());
			}
			REQUIRE(result[0]->Equals(*result[1]));
			REQUIRE(code->accepted.load() + code->fallback.load() == (id == "control" ? 0 : 100000000));
			REQUIRE((code->accepted.load() > 0) == (id != "control"));
			if (!sample) {
				REQUIRE((code->filtered_rows.load() > 0) == (id != "control"));
			}
			(id == "control" ? noise : net) += elapsed[0] - elapsed[1];
			std::printf("PREFIX_PAIR,%s,%d,%lld,%lld,%llu,%llu\n", id.c_str(), int(swap), (long long)elapsed[0],
			            (long long)elapsed[1], (unsigned long long)code->accepted.load(),
			            (unsigned long long)code->filtered_rows.load());
			std::fflush(stdout);
		}
	};
	measure(key, sql);
	measure("control", "SELECT sum(id) FROM test.city");
	start = Clock::now();
	code.reset();
	REQUIRE(pages->reserved == 0);
	auto retire = us(start);
	std::printf("PREFIX_NET,%lld,%lld,%lld,%lld\n", (long long)(net - retire), (long long)noise, (long long)prep,
	            (long long)retire);
}
#endif
TEST_CASE("Self evolution ordered slice strategies", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='row_group_pruner'"));
	REQUIRE_NO_FAIL(con.Query("SET memory_limit='256MB'"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE lanes AS SELECT i::INT v, ((i*173)%230001-100000)::INT w, "
	                          "((i%256)-128)::TINYINT k FROM range(230001) t(i)"));
	using Mode = AggregateExperiment::RankMode;
	auto kernel = RankKernel();
	auto check = [&](Mode mode, const string &fields, const string &order, bool match = true) {
		auto sql = "SELECT " + fields + " FROM lanes ORDER BY " + order + " LIMIT 10 OFFSET 229922";
		INFO(sql);
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		kernel->accepted = 0;
		AggregateExperiment::EnableRank(*con.context, kernel, mode);
		auto actual = con.Query(sql);
		AggregateExperiment::Disable(*con.context);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		REQUIRE(kernel->accepted.load() == (match ? 230001 : 0));
	};
	check(Mode::MONOTONE_SLICE, "v", "v DESC");
	check(Mode::MONOTONE_SLICE, "w", "w DESC");
	check(Mode::MONOTONE_SLICE, "k,v", "k,v", false);
	check(Mode::DATE_EDGE, "DATE '2000-01-01' + (v%64) d,v", "d,v");
	check(Mode::DATE_EDGE, "DATE '2000-01-01' + v d,v", "d DESC,v DESC");
	check(Mode::DATE_EDGE, "k,v", "k,v", false);
	check(Mode::REVERSE_BIN, "k,v", "k DESC,v DESC", false);
	check(Mode::REVERSE_BIN, "nullif(k,1) j,v", "j DESC NULLS LAST,v DESC");
	check(Mode::REVERSE_BIN, "nullif(k,1) j,w", "j NULLS LAST,w DESC");
	check(Mode::REVERSE_BIN, "k,v", "k DESC,v", false);
	check(Mode::TAIL_HEAP, "w,v", "w,v");
	check(Mode::TAIL_HEAP, "w,v", "w DESC,v", false);
	check(Mode::MIXED_RADIX, "w,v", "w DESC,v");
	check(Mode::MIXED_RADIX, "w,v", "w,v", false);
	check(Mode::ORDERED_BIN, "k,v", "k,v");
	check(Mode::ORDERED_BIN, "k,w", "k DESC,w");
	check(Mode::ORDERED_BIN, "nullif(k,1) j,v", "j NULLS LAST,v", false);
	check(Mode::NULL_SLICE, "nullif(k,1) j,v", "j NULLS LAST,v");
	check(Mode::NULL_SLICE, "k,v", "k NULLS LAST,v", false);
	check(Mode::NULL_SLICE, "nullif(k,1) j,v", "j NULLS FIRST,v", false);
	check(Mode::COMPACT_PREFIX, "v,nullif(k,88) j", "v,j DESC NULLS FIRST");
	check(Mode::COMPACT_PREFIX, "k,w", "w,k", false);
	REQUIRE_NO_FAIL(con.Query("UPDATE lanes SET v=-1 WHERE v=229999"));
	check(Mode::COMPACT_PREFIX, "v,nullif(k,88) j", "v,j NULLS LAST", false);
}
TEST_CASE("Self evolution sort contract isolation", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET memory_limit='256MB'"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE keys AS SELECT (i%11)::TINYINT k,((i*173)%230001-100000)::INT "
	                          "v,repeat('界',6)||(i%3)::VARCHAR s FROM range(230001) t(i)"));
	using Mode = AggregateExperiment::RankMode;
	auto kernel = RankKernel();
	vector<std::pair<Mode, string>> queries {
	    {Mode::DATE_ORDER, "SELECT DATE '2000-01-01'+(v%90) d,v FROM keys ORDER BY d,v LIMIT 10 OFFSET 210000"},
	    {Mode::WIDE_PAIR, "SELECT -v AS w,v FROM keys ORDER BY w,v LIMIT 10 OFFSET 210000"},
	    {Mode::NARROW_SUFFIX, "SELECT k,v FROM keys ORDER BY v,k LIMIT 10 OFFSET 210000"},
	    {Mode::BYTE_BUCKET, "SELECT nullif(k,1) j,v FROM keys ORDER BY j DESC NULLS FIRST,v LIMIT 10 OFFSET 210000"},
	    {Mode::SCALAR_ORDER, "SELECT v FROM keys ORDER BY v DESC LIMIT 10 OFFSET 210000"},
	    {Mode::PAIR_ORDER, "SELECT k,v FROM keys ORDER BY k,v DESC LIMIT 10 OFFSET 210000"},
	    {Mode::TEXT_ORDER, "SELECT s,v FROM keys ORDER BY s,v DESC LIMIT 10 OFFSET 210000"},
	    {Mode::ENCODED_TOP, "SELECT i,i%17 AS j FROM range(230001) t(i) ORDER BY j,i DESC LIMIT 3"}};
	for (auto &q : queries) {
		for (auto &mode : queries) {
			CAPTURE(q.second);
			CAPTURE(int(mode.first));
			kernel->accepted = 0;
			AggregateExperiment::EnableRank(*con.context, kernel, mode.first);
			auto actual = con.Query(q.second);
			AggregateExperiment::Disable(*con.context);
			REQUIRE_FALSE(actual->HasError());
			auto native = con.Query(q.second);
			REQUIRE(native->Equals(*actual));
			REQUIRE(kernel->accepted.load() == (mode.first == q.first ? 230001 : 0));
		}
	}
}

TEST_CASE("Self evolution rank mode isolation", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	using Mode = AggregateExperiment::RankMode;
	for (auto mode : {Mode::INLINE_KEYS, Mode::BUFFERED_KEYS, Mode::MERGE_OFFSET, Mode::ENCODED_TOP, Mode::SCALAR_ORDER,
	                  Mode::PAIR_ORDER, Mode::TEXT_ORDER, Mode::BYTE_BUCKET, Mode::WIDE_PAIR, Mode::NARROW_SUFFIX,
	                  Mode::DATE_ORDER, Mode::MONOTONE_SLICE, Mode::DATE_EDGE, Mode::REVERSE_BIN}) {
		for (idx_t limit : {16, 17}) {
			auto sql = "SELECT i FROM range(10007) t(i) ORDER BY i DESC LIMIT " + to_string(limit);
			auto expected = con.Query(sql);
			auto kernel = RankKernel();
			AggregateExperiment::EnableRank(*con.context, kernel, mode);
			auto actual = con.Query(sql);
			AggregateExperiment::Disable(*con.context);
			REQUIRE_FALSE(actual->HasError());
			REQUIRE(expected->Equals(*actual));
			const auto wanted = limit == 16 ? Mode::INLINE_KEYS : Mode::BUFFERED_KEYS;
			REQUIRE(kernel->accepted.load() == (mode == wanted ? 10007 : 0));
		}
	}
}

TEST_CASE("Self evolution ranked keys", "[selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE scores AS SELECT CASE WHEN i%9121=0 THEN '-9223372036854775808'::BIGINT WHEN i%4211=0 "
	              "THEN 9223372036854775807 ELSE i*173%97 END k, i id FROM range(500013) t(i)"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	FilterWork observed;
	idx_t callbacks = 0;
	AggregateExperiment::ObserveRank(*con.context, [&](const FilterWork &local) {
		observed.Accumulate(local);
		callbacks++;
	});
	REQUIRE_NO_FAIL(con.Query("SELECT k FROM range(2000000) t(k) ORDER BY k DESC LIMIT 6"));
	AggregateExperiment::Disable(*con.context);
	REQUIRE(callbacks == 1);
	REQUIRE(observed.rows == 2000000);
	REQUIRE(observed.blocks == (2000000 + STANDARD_VECTOR_SIZE - 1) / STANDARD_VECTOR_SIZE);
	REQUIRE(observed.eligible_ns > 0);
	auto code = RankKernel();
	AggregateExperiment::Enable(*con.context, code);
	auto empty = con.Query("SELECT k FROM scores WHERE false ORDER BY k LIMIT 5");
	AggregateExperiment::Disable(*con.context);
	REQUIRE_FALSE(empty->HasError());
	REQUIRE(empty->RowCount() == 0);
	REQUIRE(code->accepted == 0);
	Vector overflow(LogicalType::BIGINT);
	overflow.Sequence(INT64_MAX, 1, 65);
	int64_t keys[65] = {};
	REQUIRE_FALSE(code->Rank(overflow, {keys, 1}, false));
	REQUIRE_FALSE(code->Compact(overflow, {keys, 65}, true, 0));
	REQUIRE(keys[0] == 0);
	auto check = [&](const string &sql, bool match) {
		INFO(sql);
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		code->accepted = 0;
		code->fallback = 0;
		AggregateExperiment::Enable(*con.context, code);
		auto result = con.Query(sql);
		AggregateExperiment::Disable(*con.context);
		REQUIRE_FALSE(result->HasError());
		REQUIRE(expected->Equals(*result));
		REQUIRE((code->accepted.load() > 0) == match);
	};
	for (string threads : {"1", "4"}) {
		REQUIRE_NO_FAIL(con.Query("SET threads=" + threads));
		for (string order : {"ASC", "DESC"}) {
			check("SELECT k FROM range(12457) t(k) ORDER BY k " + order + " LIMIT 9", true);
			check("SELECT k FROM range(12457,0,-3) t(k) ORDER BY k " + order + " LIMIT 130", true);
			check("SELECT k FROM scores ORDER BY k " + order + " LIMIT 1", true);
			check("SELECT k FROM scores ORDER BY k " + order + " LIMIT 6 OFFSET 10", true);
			check("SELECT k FROM scores WHERE id%3=1 ORDER BY k " + order + " LIMIT 3", true);
			check("SELECT k FROM scores WHERE id<3 ORDER BY k " + order + " LIMIT 2 OFFSET 4", true);
			check("SELECT k FROM scores ORDER BY k " + order + " LIMIT 17", true);
			check("SELECT k FROM scores WHERE id%3=1 ORDER BY k " + order + " LIMIT 3000 OFFSET 100", true);
			check("SELECT id FROM scores ORDER BY id " + order + " LIMIT 5000", true);
		}
		code->boundary_rows = 0;
		check("SELECT k,id FROM scores ORDER BY k,id LIMIT 5", true);
		REQUIRE(code->boundary_rows > 0);
		check("SELECT k,id FROM scores ORDER BY id DESC LIMIT 5 OFFSET 3", true);
		check("SELECT id,repeat('界',20)||id payload FROM scores ORDER BY id ASC LIMIT 7", true);
		check("SELECT k,id FROM scores ORDER BY id LIMIT 1025", false);
		check("SELECT id,k FROM scores ORDER BY id*13%500017 DESC LIMIT 8", true);
		check("SELECT id,k FROM scores ORDER BY CASE WHEN id=0 THEN NULL ELSE id END NULLS FIRST LIMIT 8", true);
		check("SELECT id,k FROM scores WHERE id%3=1 ORDER BY k DESC,id LIMIT 6 OFFSET 2", true);
		check("SELECT k,id FROM scores ORDER BY k DESC,id DESC LIMIT 7", true);
		check("SELECT k,id FROM scores ORDER BY k,id LIMIT 1025", false);
		check("SELECT id,repeat('界',20)||id payload,k FROM scores ORDER BY k DESC,id LIMIT 1000 OFFSET 8", true);
		check("SELECT id,CASE WHEN k%3=0 THEN NULL ELSE repeat('界',20)||k END s,k FROM scores "
		      "ORDER BY s DESC NULLS FIRST,id ASC LIMIT 9 OFFSET 3",
		      true);
		check("SELECT id,CASE WHEN k%3=0 THEN 'NaN'::DOUBLE ELSE k::DOUBLE END d,k FROM scores "
		      "ORDER BY d DESC NULLS LAST,id DESC LIMIT 8",
		      true);
		check("SELECT id,DATE '2020-01-01'+(id%59)::INT dt FROM scores ORDER BY dt,id LIMIT 1", true);
	}
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO scores VALUES(NULL,500014)"));
	check("SELECT k FROM scores ORDER BY k NULLS FIRST LIMIT 1", true);
	check("SELECT k FROM scores ORDER BY k NULLS FIRST LIMIT 5", true);
	REQUIRE(code->fallback > 0);
	check("SELECT k FROM scores ORDER BY k NULLS FIRST LIMIT 5000", true);
	REQUIRE(code->fallback > 0);
	check("SELECT k FROM scores ORDER BY k DESC NULLS LAST LIMIT 5", true);
	REQUIRE(code->fallback > 0);
	REQUIRE_NO_FAIL(con.Query("UPDATE scores SET k=NULL WHERE id%17=3"));
	check("SELECT k,id FROM scores ORDER BY k DESC NULLS FIRST,id DESC LIMIT 7", true);
	check("SELECT k,id FROM scores ORDER BY k ASC NULLS LAST,id LIMIT 7", true);
}

TEST_CASE("Self evolution YihuDB ranked keys", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	auto ids = std::getenv("YIHUDB_RANK_IDS");
	if (!root || !ids) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto code = RankKernel();
	for (auto &key : StringUtil::Split(ids, ',')) {
		REQUIRE(key.size() > 1);
		REQUIRE(key.front() == 'Q');
		REQUIRE(key.find_first_not_of("0123456789", 1) == string::npos);
		INFO(key);
		auto sql = YihuDBQuery(root, key);
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		auto enable = [&] {
			AggregateExperiment::Enable(*con.context, code);
		};
		auto disable = [&] {
			AggregateExperiment::Disable(*con.context);
		};
		code->accepted = 0;
		code->fallback = 0;
		enable();
		auto result = con.Query(sql);
		disable();
		REQUIRE_FALSE(result->HasError());
		REQUIRE(expected->Equals(*result));
		std::printf("ENCODED_ROWS,%s,%llu\n", key.c_str(), (unsigned long long)code->filtered_rows.exchange(0));
		std::printf("KEY_HITS,%s,%llu,%llu\n", key.c_str(), (unsigned long long)code->accepted.load(),
		            (unsigned long long)code->fallback.load());
		std::fflush(stdout);
		REQUIRE(code->accepted > 0);
		REQUIRE(code->fallback == 0);
		YihuDBFixedWindow(key).Measure(con, sql, enable, disable);
	}
}

TEST_CASE("Self evolution ungrouped sum", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=4"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE amounts AS SELECT CASE WHEN i=0 THEN 9223372036854775807::BIGINT "
	                          "WHEN i%19=0 THEN NULL ELSE i END a FROM range(1000003) t(i)"));
	auto code = CompileBigIntAggregate(BigIntReduction::SUM);
	auto check = [&](const string &sql) {
		INFO(sql);
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		AggregateExperiment::Enable(ctx, code);
		auto actual = con.Query(sql);
		AggregateExperiment::Disable(ctx);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
	};
	check("SELECT sum(a) FROM amounts");
	REQUIRE(code->accepted > 0);
	REQUIRE(code->fallback > 0);
	REQUIRE(code->accepted + code->fallback == 1000003);
	check("SELECT sum(i) FROM range(0) t(i)");
	check("SELECT sum(NULL::BIGINT) FROM range(4097)");
	// The optimizer can move DISTINCT and FILTER below the aggregate.
	check("SELECT sum(DISTINCT a) FROM amounts");
	check("SELECT sum(a) FILTER (WHERE a>10) FROM amounts");
	auto before = code->accepted.load() + code->fallback.load();
	check("SELECT sum(a),count(*) FROM amounts");
	check("SELECT sum((a%100)::DOUBLE) FROM amounts");
	REQUIRE(code->accepted + code->fallback == before);
	Vector v(LogicalType::BIGINT);
	REQUIRE_FALSE(code->Partial(v));
	{
		auto writer = FlatVector::Writer<int64_t>(v, 65);
		for (idx_t i = 0; i < 65; i++) {
			writer.WriteNull();
		}
	}
	REQUIRE_FALSE(code->Partial(v));
	Vector negative(LogicalType::BIGINT), cancel(LogicalType::BIGINT);
	{
		auto writer = FlatVector::Writer<int64_t>(negative, 2);
		writer.WriteValue(INT64_MIN);
		writer.WriteValue(-1);
	}
	REQUIRE_FALSE(code->Partial(negative));
	{
		auto writer = FlatVector::Writer<int64_t>(cancel, 3);
		writer.WriteValue(INT64_MIN);
		writer.WriteValue(INT64_MAX);
		writer.WriteValue(1);
	}
	REQUIRE(code->Partial(cancel).value() == 0);
}

TEST_CASE("Self evolution ungrouped reductions", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=4"));
	REQUIRE_NO_FAIL(con.Query(
	    "CREATE TABLE amounts AS SELECT i, CASE WHEN i=1 THEN '-9223372036854775808'::BIGINT "
	    "WHEN i=2 THEN 9223372036854775807::BIGINT WHEN i%19=0 THEN NULL ELSE i END a FROM range(1000003) t(i)"));
	Vector values(LogicalType::BIGINT);
	{
		auto writer = FlatVector::Writer<int64_t>(values, 66);
		writer.WriteValue(INT64_MAX);
		for (idx_t i = 1; i < 65; i++) {
			writer.WriteNull();
		}
		writer.WriteValue(INT64_MIN);
	}
	SelectionVector sel(4);
	sel.set_index(0, 65);
	sel.set_index(1, 64);
	sel.set_index(2, 0);
	sel.set_index(3, 65);
	Vector dict(values, sel, 4);
	Vector constant(Value::BIGINT(-7), count_t(65));
	Vector nulls(Value(LogicalType::BIGINT), count_t(65));
	for (auto op : {BigIntReduction::COUNT, BigIntReduction::MIN, BigIntReduction::MAX}) {
		bool count = op == BigIntReduction::COUNT;
		string name = count ? "count" : op == BigIntReduction::MIN ? "min" : "max";
		INFO(name);
		auto code = CompileBigIntAggregate(op);
		idx_t valid = 0;
		REQUIRE(code->Partial(dict, valid).value() == (count ? 3 : op == BigIntReduction::MIN ? INT64_MIN : INT64_MAX));
		if (!count) {
			REQUIRE(valid == 3);
		}
		REQUIRE(code->Partial(constant).value() == (count ? 65 : -7));
		REQUIRE(code->Partial(nulls) == (count ? std::optional<int64_t>(0) : std::nullopt));
		REQUIRE_FALSE(code->Partial(Vector(Value::INTEGER(5), count_t(3))));
		auto check = [&](const string &sql) {
			INFO(sql);
			auto expected = con.Query(sql);
			REQUIRE_FALSE(expected->HasError());
			AggregateExperiment::Enable(*con.context, code);
			auto actual = con.Query(sql);
			AggregateExperiment::Disable(*con.context);
			REQUIRE_FALSE(actual->HasError());
			REQUIRE(expected->Equals(*actual));
		};
		check("SELECT " + name + "(a) FROM amounts WHERE i%3<>0");
		REQUIRE(code->accepted == 666668);
		REQUIRE(code->fallback == 0);
		check("SELECT " + name + "(a) FROM amounts WHERE i%19=0");
		check("SELECT " + name + "(a) FROM amounts WHERE false");
		check("SELECT " + name + "(a) FILTER (WHERE i%7=0) FROM amounts");
		auto before = code->accepted.load() + code->fallback.load();
		check("SELECT " + name + "(a), sum(i) FROM amounts");
		check("SELECT " + name + "(a::DOUBLE) FROM amounts");
		check("SELECT i%4," + name + "(a) FROM amounts GROUP BY 1 ORDER BY 1");
		check("SELECT count(*) FROM amounts");
		check("SELECT sum(a) FROM amounts");
		REQUIRE(code->accepted + code->fallback == before);
	}
}

#ifdef SELFEVOL_JITLINK_BUDGET
TEST_CASE("Self evolution YihuDB reductions", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	auto pages = make_shared_ptr<JitPageBudget>(1 << 20);
	auto check = [&](const string &key, BigIntReduction op) {
		INFO(key);
		std::ifstream file(string(root) + "/test/queries_full/" + key + ".sql");
		REQUIRE(file.good());
		std::stringstream sql;
		sql << file.rdbuf();
		auto expected = con.Query(sql.str());
		REQUIRE_FALSE(expected->HasError());
		YihuDBFixedWindow window(key);
		auto code = CompileBigIntAggregate(op, pages);
		window.Built(*pages);
		REQUIRE(pages->reserved.load() > 0);
		AggregateExperiment::Enable(*con.context, code);
		auto actual = con.Query(sql.str());
		AggregateExperiment::Disable(*con.context);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		std::printf("REDUCTION|%s|%llu|%llu\n", key.c_str(), (unsigned long long)code->accepted.load(),
		            (unsigned long long)code->fallback.load());
		REQUIRE(code->accepted > 0);
		window.Measure(
		    con, sql.str(), [&] { AggregateExperiment::Enable(*con.context, code); },
		    [&] { AggregateExperiment::Disable(*con.context); });
		REQUIRE(code->fallback == 0);
	};
	check("Q320", BigIntReduction::COUNT);
	REQUIRE(pages->reserved.load() == 0);
	check("Q420", BigIntReduction::MIN);
	REQUIRE(pages->reserved.load() == 0);
}
#endif

TEST_CASE("Self evolution multiple reductions", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=2"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE multi AS SELECT i, CASE WHEN i=1 THEN 9223372036854775807::BIGINT WHEN "
	                          "i%13=0 THEN NULL ELSE i END a FROM range(100003) t(i)"));
	auto minimum = CompileBigIntAggregate(BigIntReduction::MIN);
	auto count = CompileBigIntAggregate(BigIntReduction::COUNT);
	auto sum = CompileBigIntAggregate(BigIntReduction::SUM);
	auto check = [&](const string &sql) {
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		AggregateExperiment::EnableMany(*con.context, {minimum, count, sum});
		auto actual = con.Query(sql);
		AggregateExperiment::Disable(*con.context);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
	};
	check("SELECT min(i),count(a),sum(a) FROM multi");
	REQUIRE(sum->accepted > 0);
	REQUIRE(sum->fallback > 0);
	REQUIRE(sum->accepted + sum->fallback == 100003);
	REQUIRE(minimum->accepted.load() == sum->accepted.load());
	REQUIRE(count->fallback.load() == sum->fallback.load());
	check("SELECT min(i),count(a),sum(a) FROM multi WHERE i%13=0");
	auto seen = sum->accepted + sum->fallback;
	check("SELECT min(i),count(a),max(a) FROM multi");
	REQUIRE(sum->accepted + sum->fallback == seen);
}

TEST_CASE("Self evolution compressed keys", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=2"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE facts AS SELECT i,CASE WHEN i%21=0 THEN NULL ELSE i%17*1000000007 END k "
	                          "FROM range(100003) t(i)"));
	REQUIRE_NO_FAIL(con.Query(
	    "CREATE TABLE dim AS SELECT i,CASE WHEN i=25 THEN NULL ELSE i%13*1000000007 END k FROM range(26) t(i)"));
	auto check = [&](const string &sql) {
		INFO(sql);
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		auto keys = KeyExperiment::Enable(*con.context);
		auto actual = con.Query(sql);
		KeyExperiment::Disable(*con.context);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		return keys;
	};
	auto group = check("SELECT k,min(i),max(i),count(*),sum(i) FROM facts GROUP BY k ORDER BY k");
	REQUIRE(group->grouped_rows > 0);
	REQUIRE(group->group_keys * 2 < group->grouped_rows);
	for (auto cmp : {"=", " IS NOT DISTINCT FROM "}) {
		auto join = check(string("SELECT f.i,d.i FROM facts f LEFT JOIN dim d ON f.k") + cmp + "d.k ORDER BY f.i,d.i");
		REQUIRE(join->probe_rows > 0);
		REQUIRE(join->probe_keys * 2 < join->probe_rows);
	}
	auto rejected = check("SELECT i*1000000007 AS k2,count(*) FROM facts GROUP BY k2 ORDER BY k2");
	REQUIRE(rejected->grouped_rows == 0);
	REQUIRE(rejected->refused_rows > 0);
}

TEST_CASE("Self evolution compiled cardinality", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	auto count = CompileBigIntAggregate(BigIntReduction::COUNT_STAR);
	auto check = [&](const string &sql, idx_t rows) {
		INFO(sql);
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		auto before = count->accepted.load();
		AggregateExperiment::Enable(*con.context, count);
		auto actual = con.Query(sql);
		AggregateExperiment::Disable(*con.context);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		REQUIRE(count->accepted == before + rows);
	};
	check("SELECT count(*) FROM range(0)", 0);
	check("SELECT count(*) FROM range(1)", 1);
	check("SELECT count(*) FROM range(100003)", 100003);
	check("SELECT count(*) FILTER (WHERE i<33335) FROM range(100003) t(i)", 33335);
	check("SELECT count(*) FILTER (WHERE i%3=0) FROM range(100003) t(i)", 0);
	check("SELECT count(DISTINCT i%7) FROM range(100003) t(i)", 0);
	check("SELECT count(nullif(i, 1)) FROM range(100003) t(i)", 0);
	check("SELECT count(*), sum(i) FROM range(100003) t(i)", 0);
	REQUIRE_NO_FAIL(con.Query("SET threads=4"));
	check("SELECT count(*) FROM range(4000003)", 4000003);
	REQUIRE(count->fallback == 0);
}

#ifdef SELFEVOL_JITLINK_BUDGET
TEST_CASE("Self evolution YihuDB cardinality", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto pages = make_shared_ptr<JitPageBudget>(1 << 20);
	for (auto id : {"Q02", "Q230", "Q231", "Q307"}) {
		INFO(id);
		auto sql = YihuDBQuery(root, id);
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		YihuDBFixedWindow window(id);
		auto code = CompileBigIntAggregate(BigIntReduction::COUNT_STAR, pages);
		window.Built(*pages);
		auto enable = [&] {
			AggregateExperiment::Enable(*con.context, code);
		};
		auto disable = [&] {
			AggregateExperiment::Disable(*con.context);
		};
		enable();
		auto actual = con.Query(sql);
		disable();
		REQUIRE_FALSE(actual->HasError());
		auto rows = expected->Collection().GetValue(0, 0).GetValue<int64_t>();
		REQUIRE(expected->Equals(*actual));
		REQUIRE(code->accepted == NumericCast<idx_t>(rows));
		std::printf("COUNT_STAR,%s,%lld\n", id, (long long)rows);
		if (rows) {
			window.Measure(con, sql, enable, disable);
		}
		REQUIRE(code->fallback == 0);
		code.reset();
		REQUIRE(pages->reserved == 0);
	}
}
#endif

TEST_CASE("Self evolution host count with reductions", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE amounts AS SELECT i,NULLIF(i%113,0) a FROM range(100003) t(i)"));
	auto count = CompileBigIntAggregate(BigIntReduction::HOST_COUNT_STAR);
	auto sum = CompileBigIntAggregate(BigIntReduction::SUM);
	auto check = [&](const string &sql) {
		auto baseline = con.Query(sql);
		REQUIRE_FALSE(baseline->HasError());
		AggregateExperiment::EnableMany(*con.context, {count, sum});
		auto actual = con.Query(sql);
		AggregateExperiment::Disable(*con.context);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(baseline->Equals(*actual));
	};
	check("SELECT count(*),sum(a) FROM amounts");
	REQUIRE(sum->accepted == 100003);
	check("SELECT count(*),sum(a) FROM amounts WHERE i%113=0");
	REQUIRE(sum->fallback > 0);
	auto seen = sum->accepted + sum->fallback;
	check("SELECT count(*),sum(a) FILTER(WHERE i>1) FROM amounts");
	REQUIRE(sum->accepted + sum->fallback == seen + 100003);
	REQUIRE(sum->filtered_rows == 100001);
	seen = sum->accepted + sum->fallback;
	check("SELECT count(*),sum(DISTINCT a) FILTER(WHERE i>1) FROM amounts");
	REQUIRE(sum->accepted + sum->fallback == seen);
}

TEST_CASE("Self evolution exact sum lanes", "[.][selfevol]") {
	auto sum = CompileBigIntAggregate(BigIntReduction::SUM);
	Vector input(LogicalType::BIGINT);
	constexpr idx_t n = STANDARD_VECTOR_SIZE;
	auto check = [&](int64_t a, int64_t b, std::optional<int64_t> expected) {
		{
			auto writer = FlatVector::Writer<int64_t>(input, n);
			for (idx_t i = 0; i < n; i++) {
				writer.WriteValue(i % 2 ? a : b);
			}
		}
		REQUIRE(sum->Partial(input) == expected);
		SelectionVector sel(n);
		for (idx_t i = 0; i < n; i++) {
			sel.set_index(i, (i * 31) % n);
		}
		Vector dict(input, sel, n);
		REQUIRE(sum->Partial(dict) == expected);
	};
	check(INT64_MAX, INT64_MIN, -int64_t(n / 2));
	check(INT64_MAX, INT64_MAX, std::nullopt);
	check(INT64_MIN, INT64_MIN, std::nullopt);
	check(INT64_C(4294967295), INT64_C(-4294967296), -int64_t(n / 2));
	for (auto v : {-1048575, 0, 1048575, 1048576}) {
		Vector values(LogicalType::BIGINT);
		{
			auto writer = FlatVector::Writer<int64_t>(values, 3);
			writer.WriteValue(v);
			writer.WriteNull();
			writer.WriteValue(-1);
		}
		SelectionVector sel(n);
		for (idx_t i = 0; i < n; i++) {
			sel.set_index(i, i % 2);
		}
		Vector dict(values, sel, n);
		idx_t valid = 0;
		REQUIRE(sum->Partial(dict, valid) == int64_t(v) * int64_t(n / 2));
		REQUIRE(valid == n / 2);
		auto summary = sum->Summarize(dict);
		if (v == 1048576) {
			REQUIRE_FALSE(summary);
		} else {
			REQUIRE(summary);
			REQUIRE(summary->minimum == v);
			REQUIRE(summary->maximum == v);
			REQUIRE(summary->sum == int64_t(v) * int64_t(n / 2));
			REQUIRE(summary->count == n / 2);
		}
		Vector tail(values, sel, n - 1);
		REQUIRE_FALSE(sum->Summarize(tail));
	}
}

TEST_CASE("Self evolution dictionary summary fallback", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	auto file = TestCreatePath("summary_fallback.parquet");
	REQUIRE_NO_FAIL(con.Query("COPY (SELECT NULLIF(i%33,0)-17 a, i%19 b FROM range(122889) t(i)) TO '" + file +
	                          "' (FORMAT PARQUET)"));
	REQUIRE_NO_FAIL(con.Query("CREATE VIEW data AS SELECT * FROM read_parquet('" + file + "')"));
	auto code = CompileBigIntAggregate(BigIntReduction::SUM);
	auto check = [&](const string &columns, bool supported) {
		auto sql = "SELECT " + columns + " FROM data";
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		code->accepted = 0;
		code->fallback = 0;
		AggregateExperiment::EnableShared(ctx, code);
		auto actual = con.Query(sql);
		AggregateExperiment::Disable(ctx);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		if (supported) {
			REQUIRE(code->accepted == 122880);
			REQUIRE(code->fallback == 9);
		} else {
			REQUIRE(code->accepted == 0);
			REQUIRE(code->fallback == 0);
		}
	};
	check("min(a),max(a),sum(a),count(a),count(*)", true);
	check("min(a),max(b)", false);
	check("sum(a) FILTER(WHERE a>0),count(a)", false);
	check("count(distinct a),sum(a)", false);
	check("avg(a)", true);
}

static void MeasureSummary(bool text, bool rank = false, bool grouped = false) {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	using Clock = std::chrono::steady_clock;
	auto micros = [](Clock::time_point begin) {
		return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - begin).count();
	};
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto &ctx = *con.context;
	auto catalog = KernelCatalog::Get(ctx);
	bool counting = grouped && std::getenv("YIHUDB_GROUP_COUNT");
	const bool runs = rank && std::getenv("YIHUDB_SORT_RUNS");
	const bool audit_groups = grouped && std::getenv("YIHUDB_AUDIT_GROUPS");
	idx_t traced_rows = 0, traced_fallback = 0;
	auto graph = counting  ? ProgramBuilder::GroupedCount()
	             : grouped ? ProgramBuilder::GroupedSum()
	             : rank    ? ProgramBuilder::RankedKeys()
	                       : ProgramBuilder::DictionarySummary(text ? LogicalTypeId::VARCHAR : LogicalTypeId::BIGINT);
	REQUIRE_FALSE(graph.IsScalarRegion());
	REQUIRE_FALSE(graph.EmitsSelection());
	REQUIRE_FALSE(KernelABI::PublishedFilter(graph));
	auto file = TestCreatePath(text ? "selfevol_train_extrema.parquet" : "selfevol_train_summary.parquet");
	if (counting) {
		REQUIRE_NO_FAIL(con.Query("COPY (SELECT i%13 a,i%3 b,NULLIF(i%5,1) v FROM range(32000000) r(i)) TO '" + file +
		                          "' (FORMAT PARQUET)"));
	} else if (grouped) {
		REQUIRE_NO_FAIL(con.Query("COPY (SELECT i%20 a,i%3 b,i%12345 v FROM range(24000000) r(i)) TO '" + file +
		                          "' (FORMAT PARQUET)"));
	} else if (rank) {
		REQUIRE_NO_FAIL(con.Query("COPY (SELECT i+17 k FROM range(2000000) r(i)) TO '" + file + "' (FORMAT PARQUET)"));
	} else if (text) {
		REQUIRE_NO_FAIL(
		    con.Query("COPY (SELECT 'category-'||NULLIF((i*31)%11,0)::VARCHAR AS v FROM range(32000000) r(i)) TO '" +
		              file + "' (FORMAT PARQUET)"));
	} else {
		REQUIRE_NO_FAIL(con.Query("COPY (SELECT NULLIF((i*4099)%37,0)-18 AS v FROM range(32000000) r(i)) TO '" + file +
		                          "' (FORMAT PARQUET)"));
	}
	if (rank) {
		REQUIRE_NO_FAIL(con.Query("CREATE VIEW rank_train AS SELECT * FROM read_parquet('" + file + "')"));
	}
	auto host = CompileBigIntAggregate(BigIntReduction::HOST_COUNT_STAR);
	auto train =
	    counting
	        ? "SELECT a*10000000000,b,count(*),count(v) FROM read_parquet('" + file + "') GROUP BY 1,2 ORDER BY 1,2"
	    : grouped ? "SELECT a*10000000000,b,count(*),sum(v) FROM read_parquet('" + file + "') GROUP BY 1,2 ORDER BY 1,2"
	    : rank    ? string(std::getenv("YIHUDB_BUFFERED_RANK") ? "SELECT k FROM rank_train ORDER BY k DESC LIMIT 1000"
	                                                           : "SELECT k FROM rank_train ORDER BY k DESC LIMIT 6")
	              : (text ? "SELECT min(v) FROM read_parquet('"
	                      : "SELECT sum(v),count(v),min(v),max(v) FROM read_parquet('") +
	                 file + "')";
	if (text) {
		train += " WHERE v > 'category-1'";
	}
	bool reverse = std::getenv("YIHUDB_REVERSE") != nullptr;
	REQUIRE_NO_FAIL(con.Query(train));
	idx_t version = 0;
	auto enable = [&](shared_ptr<BigIntAggregateKernel> code) {
		REQUIRE(code);
		if (grouped) {
			AggregateExperiment::EnableMany(ctx, {host, code});
		} else if (rank && std::getenv("YIHUDB_MERGE_RANK")) {
			AggregateExperiment::EnableRuns(ctx, std::move(code), AggregateExperiment::RankStage::MERGE);
		} else if (runs) {
			AggregateExperiment::EnableRuns(ctx, std::move(code));
		} else if (rank) {
			AggregateExperiment::Enable(ctx, std::move(code));
		} else {
			AggregateExperiment::EnableShared(ctx, std::move(code));
		}
	};
	auto pair = [&](const string &key, const string &sql, bool swap) {
		bool observe = version == 0;
		shared_ptr<BigIntAggregateKernel> measured;
		idx_t executions = 0, fallbacks = 0;
		unique_ptr<QueryResult> results[2];
		int64_t times[2];
		for (idx_t pos = 0; pos < 2; pos++) {
			auto arm = pos ^ swap ^ reverse;
			FilterWork work;
			auto begin = Clock::now();
			if (arm) {
				if (observe && grouped) {
					AggregateExperiment::ObserveGroups(
					    ctx, [&](idx_t rows, uint64_t nanos) { work.Add(rows, rows, true, nanos); });
				} else if (observe && rank) {
					AggregateExperiment::ObserveRank(ctx, [&](const FilterWork &local) { work.Accumulate(local); });
				} else if (observe) {
					AggregateExperiment::ObserveShared(
					    ctx, [&](idx_t rows, uint64_t nanos) { work.Add(rows, rows, true, nanos); }, text);
				} else {
					measured = catalog->AcquireSummary(version);
					enable(measured);
				}
			}
			results[arm] = con.Query(sql);
			if (arm) {
				AggregateExperiment::Disable(ctx);
				if (observe) {
					REQUIRE(work.eligible_rows > 0);
					if (rank) {
						std::printf("RANK_OBS,%llu,%llu\n", (unsigned long long)work.eligible_rows,
						            (unsigned long long)work.eligible_ns);
					}
					catalog->Commit(graph, 0, work);
				}
			}
			if (measured) {
				executions = measured->accepted.load();
				fallbacks = measured->fallback.load();
				measured.reset();
			}
			times[arm] = micros(begin);
			REQUIRE_FALSE(results[arm]->HasError());
		}
		REQUIRE(results[0]->Equals(*results[1]));
		if ((rank || (!grouped && !text)) && !observe) {
			REQUIRE((executions > 0) == (key != "control"));
			REQUIRE(fallbacks == 0);
		}
		if (audit_groups && !observe) {
			std::printf("GROUP_EXEC,%s,%llu,%llu\n", key.c_str(), (unsigned long long)executions,
			            (unsigned long long)fallbacks);
			REQUIRE((executions > 0) == (traced_rows > 0));
			REQUIRE((fallbacks > 0) == (traced_fallback > 0));
		}
		std::printf("REDUCE_PAIR,%s,%u,%lld,%lld\n", key.c_str(), unsigned(swap != reverse), (long long)times[0],
		            (long long)times[1]);
		return times[0] - times[1];
	};
	int64_t delta = 0;
	for (idx_t i = 0; i < (rank ? 10 : 8); i++) {
		delta += pair("train", train, i % 2);
	}
	MaintenanceLimits limits;
	limits.observation_ns = MaxValue<int64_t>(0, -delta) * 1000;
	limits.lifetime_ns = 120000000000ULL;
	limits.max_byte_seconds = 120ULL << 20;
	auto start = Clock::now();
	auto report = catalog->RunMaintenance(ctx, MaintenanceSource::REPLAY, rank ? 10 : 8, limits);
	auto prep = micros(start);
	std::printf("REDUCE_PREP,%u,%llu,%lld,%lld,%.0f,%.0f,%.0f,%llu,%llu\n", static_cast<uint32_t>(report.status),
	            (unsigned long long)report.version, (long long)delta, (long long)prep, report.native_ns,
	            report.fixed_ns, report.savings_ns, (unsigned long long)report.reserved_jit_bytes,
	            (unsigned long long)report.worker_peak_rss);
	std::fflush(stdout);
	REQUIRE(report.status == MaintenanceStatus::PUBLISHED);
	REQUIRE(report.selected->graph.Matches(graph));
	REQUIRE(report.validation_rows > 0);
	version = report.version;
	REQUIRE_FALSE(catalog->AcquireSummary(version + 1));
	if ((!text && !rank && !grouped && std::getenv("YIHUDB_PARALLEL_SUMMARY")) ||
	    (counting && std::getenv("YIHUDB_PARALLEL_GROUPS")) || (rank && std::getenv("YIHUDB_PARALLEL_RANK"))) {
		REQUIRE_NO_FAIL(con.Query("SET threads=4"));
	}
	int64_t savings = 0, control = 0;
	auto ids = grouped ? vector<string> {"Q573", "Q669", "control"}
	           : rank  ? (std::getenv("YIHUDB_BUFFERED_RANK")
	                          ? vector<string> {"Q446", "Q448", "Q450", "Q452", "Q260", "control"}
	                          : vector<string> {"Q37", "Q94", "Q182", "Q252", "Q88", "control"})
	           : text  ? vector<string> {"Q444", "Q497", "Q499", "Q682", "control"}
	                   : vector<string> {"Q189", "Q419", "control"};
	idx_t repeat = rank || audit_groups ? 2 : 4;
	if (auto keys = std::getenv("YIHUDB_REDUCTION_HOLDOUT")) {
		ids = StringUtil::Split(keys, ',');
		REQUIRE(ids.size() >= (counting || rank || (!text && !grouped) ? 1 : 2));
		unordered_set<string> seen;
		for (auto &id : ids) {
			REQUIRE(id.size() > 1);
			REQUIRE(id.front() == 'Q');
			REQUIRE(id.find_first_not_of("0123456789", 1) == string::npos);
			REQUIRE(seen.insert(id).second);
		}
		ids.push_back("control");
		if (std::getenv("YIHUDB_REPEAT_EIGHT")) {
			repeat = 8;
		}
	}
	repeat = YihuDBReusePairs(repeat);
	for (auto &id : ids) {
		auto sql = id == "control" ? (rank ? string("SELECT sum(k) FROM rank_train")
		                                   : string("SELECT min(discount) FROM test.orders"))
		                           : YihuDBQuery(root, id);
		auto expected = con.Query(sql);
		auto lease = catalog->AcquireSummary(version);
		REQUIRE(lease);
		enable(lease);
		auto actual = con.Query(sql);
		AggregateExperiment::Disable(ctx);
		REQUIRE_FALSE(expected->HasError());
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		std::printf("REDUCE_TRACE,%s,%llu,%llu\n", id.c_str(), (unsigned long long)lease->accepted.load(),
		            (unsigned long long)lease->fallback.load());
		std::fflush(stdout);
		if (grouped) {
			std::printf("GROUP_PROBED,%s,%llu\n", id.c_str(), (unsigned long long)lease->filtered_rows.load());
			std::fflush(stdout);
		}
		if (rank) {
			std::printf("PAIR_BOUNDARY,%s,%llu\n", id.c_str(), (unsigned long long)lease->boundary_rows.load());
			std::printf("RANK_SKIPPED,%s,%llu\n", id.c_str(), (unsigned long long)lease->filtered_rows.load());
			std::fflush(stdout);
		}
		if (rank && id != "control" && !lease->accepted.load() && !lease->fallback.load() &&
		    std::getenv("YIHUDB_AUDIT_EMPTY_RANK")) {
			// A pruned stream has no execution evidence and cannot enter the admission window.
			std::printf("RANK_NO_WORK,%s\n", id.c_str());
			continue;
		}
		if (audit_groups) {
			traced_rows = lease->accepted.load();
			traced_fallback = lease->fallback.load();
			if (id == "control") {
				REQUIRE(traced_rows == 0);
				REQUIRE(traced_fallback == 0);
			}
		} else if (rank || grouped) {
			REQUIRE((lease->accepted.load() > 0) == (id != "control"));
		} else {
			REQUIRE(lease->accepted.load() == (id == "control" ? 0 : text && id != "Q682" ? 96998792 : 100000000));
		}
		if (!audit_groups) {
			REQUIRE(lease->fallback.load() == 0);
		}
		for (idx_t rep = 0; rep < repeat; rep++) {
			bool swap = rep % 4 == 1 || rep % 4 == 2;
			(id == "control" ? control : savings) += pair(id, sql, swap);
		}
	}
	start = Clock::now();
	catalog->Retire(false);
	auto retire = micros(start);
	REQUIRE(report.retention->Released());
	REQUIRE(catalog->LiveSlots() == 0);
	REQUIRE(catalog->ReservedJitBytes() == 0);
	REQUIRE_FALSE(catalog->AcquireSummary(version));
	std::printf("REDUCE_NET,%lld,%lld,%lld,%.3f\n", (long long)(savings + MinValue<int64_t>(0, delta) - prep - retire),
	            (long long)control, (long long)retire, report.retention->ByteSeconds().value());
}

TEST_CASE("Self evolution YihuDB group admission", "[.][selfevol]") {
	MeasureSummary(false, false, true);
}
TEST_CASE("Self evolution YihuDB rank admission", "[.][selfevol]") {
	MeasureSummary(false, true);
}
TEST_CASE("Self evolution YihuDB summary admission", "[.][selfevol]") {
	MeasureSummary(false);
}
TEST_CASE("Self evolution YihuDB extrema admission", "[.][selfevol]") {
	MeasureSummary(true);
}
TEST_CASE("Self evolution YihuDB dictionary aggregates", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto &ctx = *con.context;
	shared_ptr<JitPageBudget> pages;
#ifdef SELFEVOL_JITLINK_BUDGET
	pages = make_shared_ptr<JitPageBudget>(1 << 20);
#endif
	YihuDBFixedWindow build("dictionary_summary");
	auto sum = CompileBigIntAggregate(BigIntReduction::SUM, pages);
	if (pages) {
		build.Built(*pages);
	}
	for (string id : {"Q189", "Q419", "Q188"}) {
		auto sql = YihuDBQuery(root, id);
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		auto enable = [&] {
			AggregateExperiment::EnableShared(ctx, sum);
		};
		auto disable = [&] {
			AggregateExperiment::Disable(ctx);
		};
		sum->accepted = 0;
		sum->fallback = 0;
		enable();
		auto actual = con.Query(sql);
		disable();
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		std::printf("SUMMARY_TRACE,%s,%llu,%llu\n", id.c_str(), (unsigned long long)sum->accepted.load(),
		            (unsigned long long)sum->fallback.load());
		std::fflush(stdout);
		REQUIRE(sum->accepted.load() > 0);
		YihuDBFixedWindow(id).Measure(con, sql, enable, disable);
	}
}

TEST_CASE("Self evolution paired sums", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE two AS SELECT i a,7-i b FROM range(10003) r(i)"));
	auto sum = CompileBigIntAggregate(BigIntReduction::SUM);
	auto star = CompileBigIntAggregate(BigIntReduction::HOST_COUNT_STAR);
	auto check = [&](const string &sql, bool hit) {
		auto expected = con.Query(sql);
		AggregateExperiment::EnableMany(*con.context, {star, sum, sum});
		auto actual = con.Query(sql);
		AggregateExperiment::Disable(*con.context);
		REQUIRE_FALSE(expected->HasError());
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		INFO(sql);
		REQUIRE((sum->paired.exchange(0) > 0) == hit);
	};
	string sql = "SELECT count(*),sum(a),sum(b) FROM two";
	check(sql, true);
	check(sql + " WHERE a%3=0", true);
	check("SELECT count(*),sum(a) FILTER(WHERE b<0),sum(b) FILTER(WHERE b<0) FROM two", true);
	check("SELECT count(*),sum(a) FILTER(WHERE b<0),sum(b) FILTER(WHERE b>0) FROM two", false);
	const string many = "SELECT count(*),sum(a),sum(b),sum(a+b) FROM two";
	auto expected = con.Query(many);
	AggregateExperiment::EnableMany(*con.context, {star, sum, sum, sum});
	auto actual = con.Query(many);
	AggregateExperiment::Disable(*con.context);
	REQUIRE_FALSE(expected->HasError());
	REQUIRE_FALSE(actual->HasError());
	REQUIRE(expected->Equals(*actual));
	REQUIRE(sum->paired.exchange(0) == 10003);
	const string mixed = "SELECT count(*),sum(a),sum(b),sum(NULLIF(a,4)::DOUBLE/7) FROM two";
	expected = con.Query(mixed);
	AggregateExperiment::EnableMany(*con.context, {star, sum, sum, sum});
	actual = con.Query(mixed);
	AggregateExperiment::Disable(*con.context);
	REQUIRE_FALSE(expected->HasError());
	REQUIRE_FALSE(actual->HasError());
	REQUIRE(expected->Equals(*actual));
	REQUIRE(sum->paired.exchange(0) == 10003);
	REQUIRE_NO_FAIL(con.Query("UPDATE two SET b=9223372036854775807"));
	check(sql, false);
	REQUIRE_NO_FAIL(con.Query("UPDATE two SET b=NULL"));
	check(sql, false);
}
TEST_CASE("Self evolution YihuDB shared sums", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto &ctx = *con.context;
	shared_ptr<JitPageBudget> pages;
#ifdef SELFEVOL_JITLINK_BUDGET
	pages = make_shared_ptr<JitPageBudget>(1 << 20);
#endif
	YihuDBFixedWindow build("shared");
	auto sum = CompileBigIntAggregate(BigIntReduction::SUM, pages);
	auto count = CompileBigIntAggregate(BigIntReduction::COUNT, pages);
	auto star = CompileBigIntAggregate(BigIntReduction::HOST_COUNT_STAR);
	if (pages) {
		build.Built(*pages);
	}
	for (string id : {"Q189", "Q681", "Q512", "Q569"}) {
		auto sql = YihuDBQuery(root, id);
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		auto enable = [&] {
			if (id == "Q189") {
				AggregateExperiment::EnableMany(ctx, {sum, count});
			} else if (id == "Q681") {
				AggregateExperiment::EnableMany(ctx, {star, sum, sum});
			} else {
				AggregateExperiment::EnableMany(ctx, {star, sum});
			}
		};
		auto disable = [&] {
			AggregateExperiment::Disable(ctx);
		};
		sum->accepted = 0;
		sum->fallback = 0;
		enable();
		auto actual = con.Query(sql);
		disable();
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		std::printf("PAIR_TRACE,%s,%llu\n", id.c_str(), (unsigned long long)sum->paired.exchange(0));
		std::printf("SUM_TRACE,%s,%llu,%llu\n", id.c_str(), (unsigned long long)sum->accepted.load(),
		            (unsigned long long)sum->fallback.load());
		std::fflush(stdout);
		REQUIRE(sum->accepted.load() > 0);
		YihuDBFixedWindow(id).Measure(con, sql, enable, disable);
	}
}
TEST_CASE("Self evolution YihuDB expanded updates", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	shared_ptr<JitPageBudget> pages;
#ifdef SELFEVOL_JITLINK_BUDGET
	pages = make_shared_ptr<JitPageBudget>(1 << 20);
#endif
	YihuDBFixedWindow build("Q512");
	auto count = CompileBigIntAggregate(BigIntReduction::HOST_COUNT_STAR);
	auto sum = CompileBigIntAggregate(BigIntReduction::SUM, pages);
	if (pages) {
		build.Built(*pages);
	}
	for (auto id : {"Q512", "Q569"}) {
		std::ifstream file(string(root) + "/test/queries_full/" + id + ".sql");
		REQUIRE(file.good());
		std::stringstream buf;
		buf << file.rdbuf();
		auto expected = con.Query(buf.str());
		REQUIRE_FALSE(expected->HasError());
		auto before = sum->accepted.load();
		auto enable = [&] {
			AggregateExperiment::EnableMany(*con.context, {count, sum});
		};
		enable();
		auto actual = con.Query(buf.str());
		AggregateExperiment::Disable(*con.context);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		REQUIRE(sum->accepted > before);
		YihuDBFixedWindow(id).Measure(con, buf.str(), enable, [&] { AggregateExperiment::Disable(*con.context); });
		std::printf("UPDATE,%s,%llu\n", id, (unsigned long long)(sum->accepted - before));
	}
}

TEST_CASE("Self evolution YihuDB multi column sums", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto star = CompileBigIntAggregate(BigIntReduction::HOST_COUNT_STAR);
	auto sum = CompileBigIntAggregate(BigIntReduction::SUM);
	for (string id : {"Q506", "Q681"}) {
		auto sql = YihuDBQuery(root, id);
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		vector<shared_ptr<BigIntAggregateKernel>> codes {star, sum, sum};
		if (id == "Q506") {
			codes.push_back(sum);
		}
		AggregateExperiment::EnableMany(*con.context, std::move(codes));
		auto actual = con.Query(sql);
		AggregateExperiment::Disable(*con.context);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		auto rows = sum->paired.exchange(0);
		std::printf("PAIRED,%s,%llu,%llu\n", id.c_str(), (unsigned long long)rows,
		            (unsigned long long)sum->fallback.exchange(0));
		REQUIRE(rows > 0);
	}
}
TEST_CASE("Self evolution YihuDB conditional updates", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	shared_ptr<JitPageBudget> pages;
#ifdef SELFEVOL_JITLINK_BUDGET
	pages = make_shared_ptr<JitPageBudget>(1 << 20);
#endif
	YihuDBFixedWindow build("Q508");
	auto count = CompileBigIntAggregate(BigIntReduction::HOST_COUNT_STAR);
	auto sum = CompileBigIntAggregate(BigIntReduction::SUM, pages);
	if (pages) {
		build.Built(*pages);
	}
	for (string id : {"Q508", "Q784"}) {
		auto sql = YihuDBQuery(root, id);
		auto native = con.Query(sql);
		REQUIRE_FALSE(native->HasError());
		auto before = sum->accepted.load();
		auto selected = sum->filtered_rows.load();
		auto enable = [&] {
			vector<shared_ptr<BigIntAggregateKernel>> codes {count, count, sum};
			if (id == "Q784") {
				codes = {count, sum, count};
			}
			AggregateExperiment::EnableMany(*con.context, std::move(codes));
		};
		enable();
		auto actual = con.Query(sql);
		AggregateExperiment::Disable(*con.context);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(native->Equals(*actual));
		std::printf("CONDITIONAL,%s,%llu,%llu,%llu\n", id.c_str(), (unsigned long long)(sum->accepted - before),
		            (unsigned long long)(sum->filtered_rows - selected), (unsigned long long)sum->fallback.load());
		std::fflush(stdout);
		REQUIRE(sum->accepted > before);
		REQUIRE(sum->fallback == 0);
		REQUIRE((sum->filtered_rows > selected) == (id == "Q508"));
		if (sum->filtered_rows > selected) {
			YihuDBFixedWindow(id).Measure(con, sql, enable, [&] { AggregateExperiment::Disable(*con.context); });
		}
	}
}

TEST_CASE("Self evolution dictionary extrema", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto low = CompileBigIntAggregate(BigIntReduction::MIN);
	auto high = CompileBigIntAggregate(BigIntReduction::MAX);
	sel_t ids[] = {0, 1, 63, 3, 3, 3, 3, 3, 4};
	REQUIRE(low->Present(array_ptr<const sel_t>(ids, 9)) == ((uint64_t(1) << 63) | 27));
	ids[8] = 64;
	REQUIRE_FALSE(high->Present(array_ptr<const sel_t>(ids, 9)));
	REQUIRE_FALSE(low->Present(array_ptr<const sel_t>(ids, 7)));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE dates AS SELECT CASE WHEN i%5=0 THEN NULL ELSE DATE '1960-01-01'+i::INT "
	                          "END d, repeat('a',i%40) s FROM range(4107) t(i)"));
	auto check = [&](const string &sql) {
		auto expected = con.Query(sql);
		AggregateExperiment::EnableMany(*con.context, {low, high});
		auto actual = con.Query(sql);
		AggregateExperiment::Disable(*con.context);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
	};
	check("SELECT min(d),max(d) FROM dates");
	REQUIRE(low->accepted == 4107);
	check("SELECT min(s),max(s) FROM dates");
	REQUIRE(low->fallback > 0);
}

TEST_CASE("Self evolution YihuDB dictionary extrema", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	shared_ptr<JitPageBudget> pages;
#ifdef SELFEVOL_JITLINK_BUDGET
	pages = make_shared_ptr<JitPageBudget>(1 << 20);
#endif
	YihuDBFixedWindow build("Q499");
	auto low = CompileBigIntAggregate(BigIntReduction::MIN, pages);
	if (pages) {
		build.Built(*pages);
	}
	for (string id : {"Q499", "Q682"}) {
		vector<shared_ptr<BigIntAggregateKernel>> codes {low};
		idx_t uses = 1;
		if (id == "Q682") {
			YihuDBFixedWindow more(id);
			auto high = CompileBigIntAggregate(BigIntReduction::MAX, pages);
			auto sum = CompileBigIntAggregate(BigIntReduction::SUM, pages);
			auto count = CompileBigIntAggregate(BigIntReduction::HOST_COUNT_STAR);
			codes = {count, sum, low, high, low, high, low};
			uses = 3;
			if (pages) {
				more.Built(*pages);
			}
		}
		auto sql = YihuDBQuery(root, id);
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		auto before = low->accepted.load(), refused = low->fallback.load();
		auto enable = [&] {
			AggregateExperiment::EnableMany(*con.context, codes);
		};
		auto disable = [&] {
			AggregateExperiment::Disable(*con.context);
		};
		enable();
		auto actual = con.Query(sql);
		disable();
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		std::printf("EXTREMA,%s,%llu,%llu\n", id.c_str(), (unsigned long long)((low->accepted - before) / uses),
		            (unsigned long long)((low->fallback - refused) / uses));
		std::fflush(stdout);
		REQUIRE(low->accepted > before);
		YihuDBFixedWindow(id).Measure(con, sql, enable, disable);
	}
}

TEST_CASE("Self evolution typed filtered reductions", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE red AS SELECT NULLIF(i%10,0)::INTEGER x,NULLIF(i%8,0)::SMALLINT y, "
	                          "NULLIF(i%3,0)=1 keep FROM range(8195) t(i)"));
	auto sum = CompileBigIntAggregate(BigIntReduction::SUM);
	auto count = CompileBigIntAggregate(BigIntReduction::COUNT);
	auto low = CompileBigIntAggregate(BigIntReduction::MIN);
	auto high = CompileBigIntAggregate(BigIntReduction::MAX);
	auto check = [&](const string &sql) {
		INFO(sql);
		auto native = con.Query(sql);
		REQUIRE_FALSE(native->HasError());
		auto before = sum->accepted.load();
		AggregateExperiment::EnableMany(*con.context, {sum, count, low, high});
		auto actual = con.Query(sql);
		AggregateExperiment::Disable(*con.context);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(native->Equals(*actual));
		REQUIRE(sum->accepted > before);
	};
	check("SELECT sum(x),count(x),min(y),max(x) FROM red");
	check("SELECT sum(y) FILTER(WHERE keep),count(y) FILTER(WHERE keep),min(x),max(y) FROM red");
	check("SELECT sum(x) FILTER(WHERE y>2 AND keep),count(x) FILTER(WHERE y>2 AND keep),min(y),max(x) FROM red");
	REQUIRE_NO_FAIL(con.Query("UPDATE red SET keep=false"));
	check("SELECT sum(x) FILTER(WHERE keep),count(x) FILTER(WHERE keep),min(y),max(x) FROM red");
}

TEST_CASE("Self evolution clustered counts", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (root && std::getenv("YIHUDB_GROUP_COUNTS")) {
		SetupYihuDB(con, root);
	}
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	shared_ptr<JitPageBudget> pages;
#ifdef SELFEVOL_JITLINK_BUDGET
	pages = make_shared_ptr<JitPageBudget>(1 << 20);
#endif
	YihuDBFixedWindow build("count");
	auto host = CompileBigIntAggregate(BigIntReduction::HOST_COUNT_STAR);
	auto code = CompileBigIntAggregate(BigIntReduction::COUNT, pages);
	if (pages) {
		build.Built(*pages);
	}
	auto check = [&](const string &sql, const string &id) {
		auto native = con.Query(sql);
		REQUIRE_FALSE(native->HasError());
		auto before = code->accepted.load(), refused = code->fallback.load();
		auto enable = [&] {
			AggregateExperiment::EnableMany(*con.context, {host, code});
		};
		auto disable = [&] {
			AggregateExperiment::Disable(*con.context);
		};
		enable();
		auto actual = con.Query(sql);
		disable();
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(native->Equals(*actual));
		std::printf("CLUSTER_COUNT,%s,%llu,%llu\n", id.c_str(), (unsigned long long)(code->accepted - before),
		            (unsigned long long)(code->fallback - refused));
		std::fflush(stdout);
		REQUIRE(code->accepted > before);
		if (!id.empty()) {
			YihuDBFixedWindow(id).Measure(con, sql, enable, disable);
		}
	};
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cnt AS SELECT 'long group key '||CAST(i%5 AS VARCHAR) k, CASE WHEN i%5=1 "
	                          "OR i%7=0 THEN NULL ELSE i END v FROM range(20003) t(i)"));
	check("SELECT k,count(*) FILTER (WHERE v>15000),count(*) FILTER (WHERE v%2=0) FROM cnt GROUP BY k ORDER BY k", "");
	check("SELECT k,sum(CASE WHEN v%3=0 THEN 1 ELSE 0 END),sum(CASE WHEN v%3=1 THEN 1 ELSE 0 END),sum(CASE WHEN v%3=2 "
	      "THEN 1 ELSE 0 END),sum(CASE WHEN v IS NULL THEN 1 ELSE 0 END) FROM cnt GROUP BY k ORDER BY k",
	      "");
	check("SELECT k,count(*),count(v) FROM cnt GROUP BY k ORDER BY k", "");
	check("SELECT k,count(*) FROM cnt GROUP BY k ORDER BY k", "");
	check("SELECT DISTINCT v::INTEGER i,DATE '2020-01-01'+(v%70)::INT d FROM cnt ORDER BY ALL", "");
	check("SELECT v::INTEGER i,DATE '2020-01-01'+(v%70)::INT d,count(*) FROM cnt GROUP BY ALL ORDER BY ALL", "");
	check("SELECT k,v%10 x,DATE '2020-01-01'+(v%70)::INT d,count(*) FROM cnt GROUP BY ALL ORDER BY ALL", "");

	check("SELECT k,CASE WHEN v IS NULL THEN NULL ELSE k END s,count(*) FROM cnt GROUP BY k,s ORDER BY k,s", "");
	REQUIRE(code->filtered_rows > 0);
	check("SELECT (i%4-2)::TINYINT a,(4294967295-i%9)::UINTEGER b,count(*) FROM range(8193) t(i) GROUP BY ALL ORDER BY "
	      "ALL",
	      "");
	check("SELECT (i%8)::UTINYINT a,(i%7-4)::SMALLINT b,count(*) FROM range(8193) t(i) GROUP BY ALL ORDER BY ALL", "");
	REQUIRE_NO_FAIL(con.Query("SET perfect_ht_threshold=0"));
	check("SELECT DATE '1970-01-01'-(i%8)::INTEGER a,(i%7-4)::INTEGER b,count(*) FROM range(8193) t(i) GROUP BY ALL "
	      "ORDER BY ALL",
	      "");
	check("SELECT (i%4-2)::TINYINT a,(i%5-3)::SMALLINT b,(i%7-4)::INTEGER c,count(*) FROM range(8193) t(i) GROUP BY "
	      "ALL ORDER BY ALL",
	      "");
	check("SELECT CASE WHEN i%29=0 THEN NULL ELSE (((i/10)::BIGINT%13)-6)*512+(i%3) END k,count(*) FROM range(20237) "
	      "t(i) GROUP BY ALL ORDER BY ALL",
	      "");
	check("SELECT DISTINCT CASE WHEN i%13=0 THEN NULL ELSE (((i/10)::BIGINT%17)-8)*512+(i%3) END k FROM range(20237) "
	      "t(i) ORDER BY k",
	      "");
	check("SELECT NULLIF(i%5,0)::BIGINT k,count(*) FROM range(8193) t(i) GROUP BY ALL ORDER BY ALL", "");
	check("SELECT (i%4)::INTEGER a,NULLIF(i%7,0)::BIGINT b,count(*) FROM range(8193) t(i) GROUP BY ALL ORDER BY ALL",
	      "");
	check("SELECT DISTINCT CASE WHEN i<4096 THEN NULL ELSE i%7 END k FROM range(8192) t(i) ORDER BY k", "");
	REQUIRE_NO_FAIL(con.Query("RESET perfect_ht_threshold"));
	auto before = code->accepted.load();
	auto high = "SELECT i,count(*) FROM range(16384) t(i) GROUP BY i ORDER BY i";
	check("SELECT CASE i%3 WHEN 0 THEN NULL WHEN 1 THEN (-9223372036854775808)::BIGINT ELSE i%2 END a,count(*) FROM "
	      "range(8192) t(i) GROUP BY ALL ORDER BY ALL",
	      "");
	before = code->accepted.load();
	auto expected = con.Query(high);
	AggregateExperiment::EnableMany(*con.context, {host, code});
	auto actual = con.Query(high);
	AggregateExperiment::Disable(*con.context);
	REQUIRE_FALSE(expected->HasError());
	REQUIRE_FALSE(actual->HasError());
	REQUIRE(expected->Equals(*actual));
	REQUIRE(code->accepted.load() == before);
	for (auto &columns :
	     vector<string> {"(i%2)::INTEGER a, CASE i%3 WHEN 0 THEN NULL WHEN 1 THEN 4294967296::BIGINT ELSE 0 END b"}) {
		auto sql = "SELECT " + columns + ",count(*) FROM range(8192) t(i) GROUP BY ALL ORDER BY ALL";
		auto reference = con.Query(sql);
		AggregateExperiment::EnableMany(*con.context, {host, code});
		auto result = con.Query(sql);
		AggregateExperiment::Disable(*con.context);
		REQUIRE_FALSE(reference->HasError());
		REQUIRE_FALSE(result->HasError());
		REQUIRE(reference->Equals(*result));
		REQUIRE(code->accepted.load() == before);
	}
	if (root && std::getenv("YIHUDB_GROUP_COUNTS")) {
		check(YihuDBQuery(root, "Q533"), "Q533");
	}
}

TEST_CASE("Self evolution clustered sum runs", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE runs AS SELECT CASE WHEN i%5=0 THEN NULL ELSE 'long group name '||CAST(i%5 "
	                          "AS VARCHAR) END k,NULLIF(i%17,0) v FROM range(20003) t(i)"));
	auto count = CompileBigIntAggregate(BigIntReduction::HOST_COUNT_STAR);
	auto sum = CompileBigIntAggregate(BigIntReduction::SUM);
	auto check = [&](const string &sql) {
		auto native = con.Query(sql);
		REQUIRE_FALSE(native->HasError());
		auto before = sum->accepted.load();
		AggregateExperiment::EnableMany(*con.context, {count, sum});
		auto actual = con.Query(sql);
		AggregateExperiment::Disable(*con.context);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(native->Equals(*actual));
		return sum->accepted - before;
	};
	auto sql = "SELECT k,count(*),sum(v) FROM runs GROUP BY k ORDER BY k";
	REQUIRE(check(sql) > 0);
	auto pairs =
	    "SELECT coalesce(k,'missing') a,coalesce(k,'na')||'X' b,count(*),sum(v) FROM runs GROUP BY a,b ORDER BY a,b";
	REQUIRE(check(pairs) > 0);
	REQUIRE(sum->filtered_rows > 0);
	REQUIRE_NO_FAIL(con.Query("SET threads=4"));
	REQUIRE(check(pairs) > 0);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	if (STANDARD_VECTOR_SIZE >= 257) {
		uint64_t keys[257];
		sel_t reps[257], ids[257];
		for (idx_t j = 0; j < 257; j++) {
			keys[j] = j * 512;
		}
		REQUIRE(sum->ProbeGroups({keys, 256}, {reps, 256}, {ids, 256}) == 256);
		REQUIRE(sum->ProbeGroups({keys, 257}, {reps, 257}, {ids, 257}) == 257);
	}
	auto filtered = sum->grouped.load();
	REQUIRE(check("SELECT k,count(*),sum(v) FILTER(WHERE v>3) FROM runs GROUP BY k ORDER BY k") > 0);
	REQUIRE(sum->grouped > filtered);
	REQUIRE(check("SELECT k,coalesce(k,'x') b,count(*),sum(v) FILTER(WHERE v>3 AND v<13) FROM runs GROUP BY k,b ORDER "
	              "BY k,b") > 0);
	REQUIRE(check("SELECT k,count(*),sum(CASE WHEN v>2 OR v IS NULL THEN (v::INTEGER)::BIGINT END) FROM runs GROUP BY "
	              "k ORDER BY k") > 0);
	REQUIRE(check("SELECT k,count(*) FILTER(WHERE v>3),sum(v) FROM runs GROUP BY k ORDER BY k") == 0);
	REQUIRE_NO_FAIL(con.Query("UPDATE runs SET v=NULL WHERE k IS NULL"));
	auto before = sum->grouped.load();
	REQUIRE(check(sql) > 0);
	REQUIRE(sum->grouped > before);
	REQUIRE_NO_FAIL(con.Query("UPDATE runs SET v=CASE WHEN k IS NULL THEN NULL ELSE -268435456 END"));
	REQUIRE(check(pairs) > 0);
	REQUIRE_NO_FAIL(con.Query("UPDATE runs SET v=NULL"));
	REQUIRE(check(pairs) > 0);
	REQUIRE_NO_FAIL(con.Query("UPDATE runs SET v=9223372036854775807"));
	REQUIRE(check(sql) == 0);
	REQUIRE(check(pairs) == 0);
}

TEST_CASE("Self evolution YihuDB clustered updates", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	shared_ptr<JitPageBudget> pages;
#ifdef SELFEVOL_JITLINK_BUDGET
	pages = make_shared_ptr<JitPageBudget>(1 << 20);
#endif
	YihuDBFixedWindow build("Q510");
	auto count = CompileBigIntAggregate(BigIntReduction::HOST_COUNT_STAR);
	auto sum = CompileBigIntAggregate(BigIntReduction::SUM, pages);
	if (pages) {
		build.Built(*pages);
	}
	auto enable = [&] {
		AggregateExperiment::EnableMany(*con.context, {count, sum});
	};
	auto disable = [&] {
		AggregateExperiment::Disable(*con.context);
	};
	for (string id : {"Q510", "Q669", "Q573"}) {
		auto sql = YihuDBQuery(root, id);
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		auto before = sum->accepted.load(), rejected = sum->fallback.load();
		auto direct = sum->grouped.load();
		enable();
		auto actual = con.Query(sql);
		disable();
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		std::printf("CLUSTERED,%s,%llu,%llu\n", id.c_str(), (unsigned long long)(sum->accepted - before),
		            (unsigned long long)(sum->fallback - rejected));
		std::fflush(stdout);
		REQUIRE(sum->accepted > before);
		std::printf("DIRECT_GROUP,%s,%llu\n", id.c_str(), (unsigned long long)(sum->grouped.load() - direct));
		YihuDBFixedWindow(id).Measure(con, sql, enable, disable);
	}
}

TEST_CASE("Self evolution grouped partial updates", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE g AS SELECT i, NULLIF(i%7,0) k, NULLIF(i%113,0) v FROM range(10003) t(i)"));
	auto sum = CompileBigIntAggregate(BigIntReduction::SUM);
	auto check = [&](const string &sql, const string &plan) {
		INFO(sql);
		auto native = con.Query(sql);
		REQUIRE_FALSE(native->HasError());
		auto explain = con.Query("EXPLAIN " + sql)->ToString();
		INFO(explain);
		REQUIRE(explain.find(plan) != string::npos);
		auto before = sum->accepted.load();
		KeyExperiment::Enable(*con.context);
		AggregateExperiment::Enable(*con.context, sum);
		auto actual = con.Query(sql);
		AggregateExperiment::Disable(*con.context);
		KeyExperiment::Disable(*con.context);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(native->Equals(*actual));
		REQUIRE(sum->accepted > before);
	};
	check("SELECT k,sum(v) FROM g GROUP BY k ORDER BY k", "Perfect Hash Group By");
	check("SELECT k*1000000000000,sum(v) FROM g GROUP BY 1 ORDER BY 1", "Hash Group By");
	auto before = sum->fallback.load();
	REQUIRE_NO_FAIL(con.Query("UPDATE g SET v=NULL WHERE i<2048"));
	check("SELECT k,sum(v) FROM g GROUP BY k ORDER BY k", "Perfect Hash Group By");
	REQUIRE(sum->fallback > before);
}

TEST_CASE("Self evolution YihuDB typed updates", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto sum = CompileBigIntAggregate(BigIntReduction::SUM);
	auto count = CompileBigIntAggregate(BigIntReduction::HOST_COUNT_STAR);
	for (string id : {"Q683", "Q509"}) {
		INFO(id);
		auto sql = YihuDBQuery(root, id);
		auto native = con.Query(sql);
		REQUIRE_FALSE(native->HasError());
		auto before = sum->accepted.load();
		vector<shared_ptr<BigIntAggregateKernel>> codes {count, sum};
		if (id == "Q509") {
			codes.push_back(count);
		}
		AggregateExperiment::EnableMany(*con.context, std::move(codes));
		auto actual = con.Query(sql);
		AggregateExperiment::Disable(*con.context);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(native->Equals(*actual));
		REQUIRE(sum->accepted > before);
		std::printf("TYPED_UPDATE,%s,%llu\n", id.c_str(), (unsigned long long)(sum->accepted - before));
	}
}
