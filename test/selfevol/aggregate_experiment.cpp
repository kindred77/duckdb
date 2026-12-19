#include "catch.hpp"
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
	auto code = CompileBigIntSum();
	auto check = [&](const string &sql) {
		INFO(sql);
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		SumExperiment::Enable(ctx, code);
		auto actual = con.Query(sql);
		SumExperiment::Disable(ctx);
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
