#include "catch.hpp"
#include "duckdb/selfevol/catalog/kernel_candidate.hpp"
#include "duckdb/selfevol/maintenance/filter_reference.hpp"
#include "test_helpers.hpp"

using namespace duckdb;
using namespace duckdb::selfevol;

namespace {
void CheckResult(const Value &actual, const Value &expected) {
	REQUIRE(actual.type() == expected.type());
	REQUIRE(actual.IsNull() == expected.IsNull());
	if (!expected.IsNull()) {
		REQUIRE(actual == expected);
	}
}

std::optional<Program> SetProgram(bool selection) {
	ProgramBuilder builder;
	auto x = builder.LoadColumn(0, LogicalType::SMALLINT);
	auto a = builder.LoadConstant(0, LogicalType::SMALLINT);
	auto b = builder.LoadConstant(1, LogicalType::SMALLINT);
	auto predicate = builder.Append({SuboperatorType::SET_CONTAINS, {x, a, b}});
	builder.Append({selection ? SuboperatorType::EMIT_SELECTION : SuboperatorType::EMIT_VALUES, {predicate}});
	return selection ? std::move(builder).FinishFilter() : std::move(builder).FinishProjection();
}
} // namespace

TEST_CASE("Self evolution kernel contract", "[.][selfevol]") {
	auto filter = SetProgram(true);
	auto mask = SetProgram(false);
	REQUIRE(filter.has_value());
	REQUIRE(mask.has_value());
	REQUIRE_FALSE(mask->Matches(*filter));
	REQUIRE(mask->Fingerprint() != filter->Fingerprint());
	REQUIRE_FALSE(mask->IsSmallIntSet());
	REQUIRE_FALSE(KernelABI::PublishedFilter(*mask).has_value());
	REQUIRE_FALSE(
	    EvaluateFilterReference(*mask, {Value::SMALLINT(1)}, {Value::SMALLINT(1), Value::SMALLINT(2)}).has_value());
	auto unknown =
	    EvaluateProjectionReference(*mask, {Value(LogicalType::SMALLINT)}, {Value::SMALLINT(1), Value::SMALLINT(2)});
	REQUIRE(unknown.has_value());
	CheckResult(unknown->front(), Value(LogicalType::BOOLEAN));
	auto abi = KernelABI::PublishedFilter(*filter);
	REQUIRE(abi.has_value());
	REQUIRE(abi->version == 2);
	REQUIRE(abi->layout == KernelLayout::SMALLINT_FLAT_OR_DICTIONARY);
	KernelCandidate candidate {*filter, 1, {}, *abi};
	REQUIRE(candidate.SupportsFilter(*filter));
	REQUIRE_FALSE(candidate.SupportsFilter(*mask));
	REQUIRE(candidate.contract.AcceptsSelection(0, 0));
	REQUIRE(candidate.contract.AcceptsSelection(32, 32));
	REQUIRE_FALSE(candidate.contract.AcceptsSelection(32, 31));
	REQUIRE_FALSE(candidate.contract.AcceptsValues({}, 32, 32));
	candidate.version = 0;
	REQUIRE_FALSE(candidate.SupportsFilter(*filter));
	candidate.version = 1;
	candidate.abi.layout = KernelLayout::FLAT_ALL_VALID;
	REQUIRE_FALSE(candidate.SupportsFilter(*filter));
	candidate.abi = *abi;
	candidate.abi.version++;
	REQUIRE_FALSE(candidate.SupportsFilter(*filter));
	candidate.abi = *abi;
	candidate.abi.max_batch_rows--;
	REQUIRE_FALSE(candidate.SupportsFilter(*filter));

	for (auto kind : {SuboperatorType::BIGINT_TO_DOUBLE, SuboperatorType::DATE_TRUNC_MONTH,
	                  SuboperatorType::CHECKED_INT32_CAST, SuboperatorType::MULTIPLY_DOUBLE}) {
		ProgramBuilder invalid;
		auto col = invalid.LoadColumn(0, LogicalType::INTEGER);
		auto value = invalid.Append({kind, {col}});
		invalid.Append({SuboperatorType::EMIT_VALUES, {value}});
		REQUIRE_FALSE(std::move(invalid).FinishProjection().has_value());
	}
	ProgramBuilder wrong;
	auto col = wrong.LoadColumn(0, LogicalType::BOOLEAN);
	wrong.Append({SuboperatorType::EMIT_VALUES, {col}});
	REQUIRE_FALSE(std::move(wrong).FinishFilter().has_value());
	ProgramBuilder empty;
	empty.LoadColumn(0, LogicalType::INTEGER);
	empty.Append({SuboperatorType::EMIT_VALUES, {}});
	REQUIRE_FALSE(std::move(empty).FinishProjection().has_value());
}

TEST_CASE("Self evolution typed value boundaries", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	ProgramBuilder predicate;
	auto input = predicate.LoadColumn(0, LogicalType::BIGINT);
	auto checked = predicate.Append({SuboperatorType::CHECKED_INT32_CAST, {input}});
	auto limit = predicate.LoadConstant(0, LogicalType::INTEGER);
	auto gt = predicate.Append({SuboperatorType::COMPARE, {checked, limit}, 0, ExpressionType::COMPARE_GREATERTHAN});
	predicate.Append({SuboperatorType::EMIT_SELECTION, {gt}});
	auto filter = std::move(predicate).FinishFilter();
	REQUIRE(filter.has_value());
	REQUIRE_FALSE(KernelABI::PublishedFilter(*filter).has_value());
	KernelContract selection(*filter);
	REQUIRE(selection.AcceptsInputs({LogicalType::DATE, LogicalType::BIGINT}, {1}, {LogicalType::INTEGER}));
	REQUIRE_FALSE(selection.AcceptsInputs({LogicalType::BIGINT}, {0}, {LogicalType::BIGINT}));
	vector<Value> constants {Value::INTEGER(500000)};
	REQUIRE_FALSE(EvaluateProjectionReference(*filter, {Value::BIGINT(0)}, constants).has_value());
	REQUIRE_FALSE(EvaluateFilterReference(*filter, {Value::INTEGER(0)}, constants).has_value());
	REQUIRE_THROWS(EvaluateFilterReference(*filter, {Value::BIGINT(2147483648LL)}, constants));
	REQUIRE(con.Query("SELECT CAST(2147483648::BIGINT AS INTEGER)")->HasError());

	ProgramBuilder builder;
	auto a = builder.LoadColumn(0, LogicalType::BIGINT);
	auto b = builder.LoadColumn(1, LogicalType::DOUBLE);
	auto d = builder.LoadColumn(2, LogicalType::DATE);
	auto cast = builder.Append({SuboperatorType::BIGINT_TO_DOUBLE, {a}});
	auto product = builder.Append({SuboperatorType::MULTIPLY_DOUBLE, {cast, b}});
	auto month = builder.Append({SuboperatorType::DATE_TRUNC_MONTH, {d}});
	builder.Append({SuboperatorType::EMIT_VALUES, {month, product, a, product}});
	auto projection = std::move(builder).FinishProjection();
	REQUIRE(projection.has_value());
	KernelContract contract(*projection);
	vector<LogicalType> host {LogicalType::DATE, LogicalType::VARCHAR, LogicalType::DOUBLE, LogicalType::BIGINT};
	REQUIRE(contract.AcceptsInputs(host, {3, 2, 0}, {}));
	REQUIRE_FALSE(contract.AcceptsInputs(host, {3, 0, 2}, {}));
	REQUIRE_FALSE(contract.AcceptsInputs(host, {3, 2, 4}, {}));
	REQUIRE_FALSE(contract.AcceptsInputs(host, {3, 2}, {}));
	REQUIRE_FALSE(contract.AcceptsInputs(host, {3, 2, 0}, {LogicalType::BOOLEAN}));
	vector<LogicalType> output {LogicalType::TIMESTAMP, LogicalType::DOUBLE, LogicalType::BIGINT, LogicalType::DOUBLE};
	REQUIRE(contract.AcceptsValues(output, 5, 5));
	REQUIRE_FALSE(contract.AcceptsValues(output, 6, 5));
	std::swap(output[0], output[1]);
	REQUIRE_FALSE(contract.AcceptsValues(output, 5, 5));
	REQUIRE_FALSE(contract.AcceptsSelection(5, 5));
	REQUIRE_FALSE(KernelABI::PublishedFilter(*projection).has_value());
	auto sql = con.Query("SELECT a,b,d,CAST(a AS INTEGER)>500000,date_trunc('month',d),a*b FROM (VALUES "
	                     "(500000::BIGINT,0.5::DOUBLE,DATE '2024-02-29'),(500001,-2,DATE '1969-12-31'),"
	                     "(NULL,3,NULL),(2147483647,NULL,DATE 'infinity'),(-2147483648,1,DATE '-infinity')) t(a,b,d)");
	REQUIRE_FALSE(sql->HasError());
	auto rows = sql->Fetch();
	REQUIRE(rows);
	REQUIRE(rows->size() == 5);
	for (idx_t i = 0; i < rows->size(); i++) {
		auto x = rows->GetValue(0, i);
		auto selected = EvaluateFilterReference(*filter, {x}, constants);
		REQUIRE(selected.has_value());
		CheckResult(*selected, rows->GetValue(3, i));
		auto result = EvaluateProjectionReference(*projection, {x, rows->GetValue(1, i), rows->GetValue(2, i)}, {});
		REQUIRE(result.has_value());
		REQUIRE(result->size() == 4);
		CheckResult((*result)[0], rows->GetValue(4, i));
		CheckResult((*result)[1], rows->GetValue(5, i));
		CheckResult((*result)[2], x);
		CheckResult((*result)[3], rows->GetValue(5, i));
	}
}
