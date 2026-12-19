#include "catch.hpp"
#include "yihudb_fixture.hpp"
#include "duckdb/selfevol/compiler/jit_page_budget.hpp"
#include <cstdlib>
#include <fstream>
#include <sstream>
#include "test_helpers.hpp"
#include "duckdb/selfevol/runtime/aggregate_experiment.hpp"
#include "duckdb/common/vector/vector_writer.hpp"

using namespace duckdb;
using namespace duckdb::selfevol;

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
	REQUIRE(sum->accepted + sum->fallback == seen);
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
	REQUIRE_NO_FAIL(con.Query("UPDATE red SET keep=false"));
	check("SELECT sum(x) FILTER(WHERE keep),count(x) FILTER(WHERE keep),min(y),max(x) FROM red");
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
