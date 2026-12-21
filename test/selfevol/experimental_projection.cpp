#include "duckdb/selfevol/runtime/projection_experiment.hpp"
#include "duckdb/selfevol/discovery/native_hotspots.hpp"
#include "duckdb/selfevol/program/projection_program.hpp"
#include "duckdb/selfevol/evaluation/projection_reference.hpp"
#include "duckdb/selfevol/lowering/projection_lowering.hpp"
#include "catch.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/selfevol/catalog/kernel_catalog.hpp"
#include "duckdb/selfevol/feedback/projection_observation.hpp"
#include "duckdb/selfevol/compiler/compiled_projection.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/dictionary_vector.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/types/interval.hpp"
#include "test_helpers.hpp"
#include "yihudb_fixture.hpp"
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

using namespace duckdb;
using namespace duckdb::selfevol;
namespace {
using Clock = std::chrono::steady_clock;
int64_t Elapsed(Clock::time_point start) {
	return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
}

class ProjectionProbe final : public ProjectionKernel {
public:
	explicit ProjectionProbe(shared_ptr<const ProjectionKernel> code_p, bool measure_p = false)
	    : code(std::move(code_p)), measure(measure_p) {
	}
	const Program &Graph() const override {
		return code->Graph();
	}
	bool TryProject(const DataChunk &input, const vector<idx_t> &slots, Vector &result) const override {
		++blocks;
		rows += input.size();
		auto start = measure ? Clock::now() : Clock::time_point();
		bool success = code->TryProject(input, slots, result);
		if (measure) {
			kernel_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
			full_blocks += input.size() == STANDARD_VECTOR_SIZE;
		}
		if (success) {
			++compiled;
			compiled_rows += input.size();
		} else {
			left = int(input.data[slots[0]].GetVectorType());
			right = slots.size() > 1 ? int(input.data[slots[1]].GetVectorType()) : -1;
		}
		return success;
	}
	std::optional<idx_t> TryResidual(const DataChunk &input, const vector<idx_t> &slots, const vector<Value> &constants,
	                                 SelectionVector &out) const override {
		++blocks;
		rows += input.size();
		auto hits = code->TryResidual(input, slots, constants, out);
		if (hits) {
			++compiled;
			compiled_rows += input.size();
			matches += *hits;
			full_blocks += input.size() == STANDARD_VECTOR_SIZE;
			for (auto slot : slots) {
				if (input.data[slot].GetVectorType() == VectorType::DICTIONARY_VECTOR) {
					indexed_rows += input.size();
					break;
				}
			}
		}
		return hits;
	}
	bool MapPayload(const Vector &mask, const Vector &values, Vector &out) const override {
		auto ok = code->MapPayload(mask, values, out);
		if (ok) {
			mapped_rows += values.size();
		}
		return ok;
	}
	bool TryProjectBatch(const DataChunk &input, const vector<idx_t> &slots, const vector<Value> &constants,
	                     const vector<reference<Vector>> &outputs) const override {
		if (constants.empty() && outputs.size() == 1) {
			return TryProject(input, slots, outputs[0].get());
		}
		++blocks;
		rows += input.size();
		if (!code->TryProjectBatch(input, slots, constants, outputs)) {
			return false;
		}
		++compiled;
		compiled_rows += input.size();
		if (measure && outputs.size() == 1 && outputs[0].get().GetType() == LogicalType::BOOLEAN) {
			full_blocks += input.size() == STANDARD_VECTOR_SIZE;
			bool indexed = false;
			for (auto slot : slots) {
				indexed |= input.data[slot].GetVectorType() == VectorType::DICTIONARY_VECTOR;
			}
			indexed_rows += indexed ? input.size() : 0;
			idx_t selected = 0;
			for (auto item : outputs[0].get().Values<bool>()) {
				selected += item.IsValid() && item.GetValue();
			}
			matches += selected;
		}
		return true;
	}
	shared_ptr<const ProjectionKernel> code;
	const bool measure;
	mutable std::atomic<uint64_t> kernel_ns {0};
	mutable std::atomic<idx_t> full_blocks {0}, indexed_rows {0}, matches {0};
	mutable std::atomic<idx_t> blocks {0}, compiled {0}, rows {0}, compiled_rows {0}, mapped_rows {0};
	mutable std::atomic<int> left {-1}, right {-1};
};
} // namespace

TEST_CASE("Self evolution joint predicate counts", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE joined AS SELECT NULLIF(i%17,1) a, i%31 b FROM range(150003) t(i)"));
	ProjectionObservation::Enable(ctx, 64);
	REQUIRE_NO_FAIL(con.Query("SELECT a>b,a<b,a=b FROM joined"));
	auto base = ProjectionObservation::Take(ctx);
	ProjectionObservation::Disable(ctx);
	REQUIRE(base.entries.size() == 1);
	REQUIRE(base.entries[0].pattern.graph);
	auto code = make_shared_ptr<ProjectionProbe>(CompileProjection(*base.entries[0].pattern.graph));
	for (auto threads : {"1", "4"}) {
		REQUIRE_NO_FAIL(con.Query("SET threads=" + string(threads)));
		for (string sql :
		     {"SELECT count(*) FILTER(WHERE a>b),count(*) FILTER(WHERE a<b),count(*) FILTER(WHERE a=b) FROM joined",
		      "SELECT count(*) FILTER(WHERE b>a),count(*) FILTER(WHERE b<a),count(*) FILTER(WHERE b=a) FROM joined"}) {
			auto native = con.Query(sql);
			REQUIRE_FALSE(native->HasError());
			code->compiled_rows = 0;
			ProjectionExperiment::Enable(ctx, code);
			auto actual = con.Query(sql);
			ProjectionExperiment::Disable(ctx);
			REQUIRE_FALSE(actual->HasError());
			REQUIRE(native->Equals(*actual));
			REQUIRE(code->compiled_rows == 150003);
		}
	}
}
TEST_CASE("Self evolution scalar regions", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query(
	    "CREATE TABLE scalar_data AS SELECT i::INTEGER k, CASE WHEN i=2 THEN 3000000000 ELSE NULLIF(i,0) END x,"
	    "i::DOUBLE a,(i+1)::DOUBLE b, DATE '1968-01-01'+i::INTEGER d, (i%100)::DECIMAL(7,2) p,(i%11)::DECIMAL(7,2) q "
	    "FROM range(4099) t(i)"));
	shared_ptr<JitPageBudget> pages;
#ifdef SELFEVOL_JITLINK_BUDGET
	pages = make_shared_ptr<JitPageBudget>(1 << 20);
#endif
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE narrow AS SELECT i k, NULLIF((i%117)::TINYINT,0) t, (i%101)::SMALLINT s, "
	                          "CASE WHEN i=0 THEN 'NaN'::FLOAT WHEN i=2 THEN '-Infinity'::FLOAT ELSE i::FLOAT END f, "
	                          "CASE WHEN i=1 THEN 'infinity'::TIMESTAMP WHEN i=2 THEN '-infinity'::TIMESTAMP ELSE "
	                          "TIMESTAMP '1969-12-31 23:59:59.999999'+i*INTERVAL '1 second' END ts,"
	                          "NULLIF(i%3,0)=1 flag,CASE WHEN i%5=0 THEN NULL WHEN i%3=0 THEN '中国abc' WHEN i%2=0 "
	                          "THEN 'abc' ELSE 'abcdefghi' END txt FROM range(4099) t(i)"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE fp AS SELECT i, CASE i%7 WHEN 0 THEN 'NaN'::DOUBLE WHEN 1 THEN '-Infinity'::DOUBLE "
	              "WHEN 2 THEN 'Infinity'::DOUBLE WHEN 3 THEN NULL WHEN 4 THEN '-0'::DOUBLE ELSE i%11-5 END a, CASE "
	              "i%5 WHEN 0 THEN 'NaN'::DOUBLE ELSE 0::DOUBLE END b FROM range(4099) t(i)"));
	for (string sql :
	     {"SELECT 42 FROM fp",
	      "SELECT 10.2::DECIMAL(8,2),1::INTEGER,NULL::DOUBLE,1::INTEGER,false FROM fp",
	      "SELECT TRUE,FALSE,NULL::BOOLEAN,1",
	      "SELECT k,contains(txt,'bc'),txt IS NULL FROM narrow",
	      "SELECT txt IS NULL,contains(txt,'中国abc') FROM narrow",
	      "SELECT k,t::DOUBLE+s::DOUBLE FROM narrow",
	      "SELECT k,year(ts),month(ts),day(ts),dayofweek(ts) FROM narrow",
	      "SELECT k,CASE WHEN flag THEN CASE WHEN t IN (1,2,NULL) THEN s ELSE t::SMALLINT END WHEN flag IS NULL THEN "
	      "NULL ELSE s END FROM narrow",
	      "SELECT k,(p*q)::DECIMAL(10,2),(p-q)::DECIMAL(9,0) FROM scalar_data",
	      "SELECT k,((a-2048.5::DOUBLE)::DECIMAL(10,2))::DECIMAL(7,0) FROM scalar_data",
	      "SELECT i,a=b,a<b,a>b,a<=b,a>=b FROM fp",
	      "SELECT k,txt='abc',prefix(txt,'中国'),txt LIKE 'abc%' FROM narrow",
	      "SELECT k,t::BIGINT,t::SMALLINT,s::TINYINT,f::DOUBLE FROM narrow",
	      "SELECT k,NOT flag,flag AND t>5,flag OR s<6 FROM narrow",
	      "SELECT k,t IN (1,3,NULL),s BETWEEN 2 AND 7,t NOT IN (2,4,NULL) FROM narrow",
	      "SELECT k,ts::DATE FROM narrow",
	      "SELECT k,dayofweek(ts::DATE) FROM narrow",
	      "SELECT k,p::DECIMAL(11,4) FROM scalar_data",
	      "SELECT k,((a-2048.5::DOUBLE)/4::DOUBLE)::DECIMAL(10,2) FROM scalar_data",
	      "SELECT k,(x::DOUBLE/2::DOUBLE)::DECIMAL(18,0) FROM scalar_data",
	      "SELECT k,x+k::BIGINT,x-k::BIGINT,x*k::BIGINT FROM scalar_data",
	      "SELECT k,x::INTEGER,k::BIGINT FROM scalar_data WHERE k<>2",
	      "SELECT k,CASE WHEN x IS NULL THEN 42 WHEN x>2147483647 THEN -1 ELSE x::INTEGER END FROM scalar_data",
	      "SELECT k,(x::DOUBLE*(a-b)+b)/b FROM scalar_data",
	      "SELECT k,p+q,p-q,p*q FROM scalar_data",
	      "SELECT k,dayofweek(d),date_trunc('quarter',d),date_trunc('month',d) FROM scalar_data",
	      "SELECT k,CASE WHEN k>100 THEN a ELSE b END,a+b FROM scalar_data"}) {
		INFO(sql);
		ProjectionObservation::Enable(ctx, 64);
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		auto base = ProjectionObservation::Take(ctx);
		REQUIRE(base.entries.size() == 1);
		auto &pattern = base.entries[0].pattern;
		REQUIRE(pattern.graph);
		REQUIRE(pattern.computation == static_cast<uint8_t>(ProjectionKind::REGION));
		auto code = CompileProjection(*pattern.graph, pages);
		ProjectionExperiment::Enable(ctx, code);
		auto actual = con.Query(sql);
		REQUIRE_FALSE(actual->HasError());
		auto after = ProjectionObservation::Take(ctx);
		REQUIRE(after.entries.size() == 1);
		REQUIRE(after.entries[0].specialized_rows == base.entries[0].work.rows);
		REQUIRE(expected->Equals(*actual));
		ProjectionExperiment::Disable(ctx);
		ProjectionObservation::Disable(ctx);
	}
	if (pages) {
		REQUIRE(pages->reserved.load() == 0);
	}
}

TEST_CASE("Self evolution region fallback", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cases AS SELECT i::INTEGER x,CASE WHEN i=2 THEN 3000000000 ELSE i END y,"
	                          "i::DOUBLE a, (i-2)::DOUBLE b FROM range(131) t(i)"));
	ProjectionObservation::Enable(ctx, 8);
	REQUIRE_NO_FAIL(con.Query("SELECT x::BIGINT,y::INTEGER FROM cases WHERE x<>2"));
	auto window = ProjectionObservation::Take(ctx);
	REQUIRE(window.entries.size() == 1);
	REQUIRE(window.entries[0].pattern.graph);
	auto code = CompileProjection(*window.entries[0].pattern.graph);
	DataChunk input;
	input.Initialize(ctx, {LogicalType::INTEGER, LogicalType::BIGINT});
	input.data[0].Append(Value::INTEGER(-1));
	input.data[1].Append(Value::BIGINT(INT64_MAX));
	input.CheckCardinality(1);
	Vector left(LogicalType::BIGINT), right(LogicalType::INTEGER);
	left.Append(Value::BIGINT(4));
	right.Append(Value::INTEGER(7));
	REQUIRE_FALSE(code->TryProjectBatch(input, {0, 1}, {}, {left, right}));
	REQUIRE(left.GetValue(0) == Value::BIGINT(4));
	REQUIRE(right.GetValue(0) == Value::INTEGER(7));
	REQUIRE_FALSE(code->TryProjectBatch(input, {0, 1}, {}, {left, left}));
	REQUIRE_FALSE(code->TryProjectBatch(input, {0, 1}, {}, {left, input.data[0]}));
	ProjectionExperiment::Enable(ctx, code);
	auto error = con.Query("SELECT x::BIGINT,y::INTEGER FROM cases");
	ProjectionExperiment::Disable(ctx);
	auto native = con.Query("SELECT x::BIGINT,y::INTEGER FROM cases");
	REQUIRE(native->HasError());
	REQUIRE(error->HasError());
	REQUIRE(native->GetError() == error->GetError());
	REQUIRE_NO_FAIL(con.Query("SELECT try_cast(y AS INTEGER) FROM cases"));
	auto unsupported = ProjectionObservation::Take(ctx);
	REQUIRE(unsupported.entries.size() == 1);
	REQUIRE_FALSE(unsupported.entries[0].pattern.graph);
	const string sql = "SELECT a/b FROM cases";
	auto expected = con.Query(sql);
	auto observed = ProjectionObservation::Take(ctx);
	REQUIRE(observed.entries.size() == 1);
	REQUIRE(observed.entries[0].pattern.graph);
	ProjectionExperiment::Enable(ctx, CompileProjection(*observed.entries[0].pattern.graph));
	auto actual = con.Query(sql);
	ProjectionExperiment::Disable(ctx);
	REQUIRE(expected->Equals(*actual));
	auto after = ProjectionObservation::Take(ctx);
	REQUIRE(after.entries.size() == 1);
	REQUIRE(after.entries[0].specialized_rows == 0);
	ProjectionObservation::Disable(ctx);
}

TEST_CASE("Self evolution decimal region guards", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE nums AS SELECT i,(i-8)::DOUBLE / 8 d FROM range(17) t(i)"));
	const string sql = "SELECT i,d::DECIMAL(10,2) FROM nums";
	ProjectionObservation::Enable(ctx, 8);
	REQUIRE_NO_FAIL(con.Query(sql));
	auto window = ProjectionObservation::Take(ctx);
	ProjectionObservation::Disable(ctx);
	REQUIRE(window.entries.size() == 1);
	REQUIRE(window.entries[0].pattern.graph);
	auto code = CompileProjection(*window.entries[0].pattern.graph);
	for (string value : {"'NaN'", "'Infinity'", "'-Infinity'", "99999999.999", "-99999999.999", "1e200"}) {
		REQUIRE_NO_FAIL(con.Query("UPDATE nums SET d=" + value + "::DOUBLE WHERE i=16"));
		auto native = con.Query(sql);
		REQUIRE(native->HasError());
		ProjectionExperiment::Enable(ctx, code);
		auto result = con.Query(sql);
		ProjectionExperiment::Disable(ctx);
		REQUIRE(result->HasError());
		REQUIRE(result->GetError() == native->GetError());
	}
}
TEST_CASE("Self evolution decimal rescaling", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE scaled(v DECIMAL(18,16))"));
	REQUIRE_NO_FAIL(con.Query(
	    "INSERT INTO scaled VALUES "
	    "(NULL),(0.4999999999999999),(-0.4999999999999999),(0.5),(-0.5),(9.4999999999999999),(-9.4999999999999999)"));
	string sql = "SELECT v::DECIMAL(1,0) FROM scaled";
	ProjectionObservation::Enable(ctx, 0);
	auto baseline = con.Query(sql);
	REQUIRE_FALSE(baseline->HasError());
	auto window = ProjectionObservation::Take(ctx);
	ProjectionObservation::Disable(ctx);
	REQUIRE(window.entries.size() == 1);
	REQUIRE(window.entries.front().pattern.graph);
	auto probe = make_shared_ptr<ProjectionProbe>(CompileProjection(*window.entries.front().pattern.graph));
	ProjectionExperiment::Enable(ctx, probe);
	auto actual = con.Query(sql);
	ProjectionExperiment::Disable(ctx);
	REQUIRE_FALSE(actual->HasError());
	REQUIRE(baseline->Equals(*actual));
	REQUIRE(probe->compiled_rows == 7);
	for (string v : {"9.5", "-9.5"}) {
		REQUIRE_NO_FAIL(con.Query("UPDATE scaled SET v=" + v));
		auto native = con.Query(sql);
		REQUIRE(native->HasError());
		ProjectionExperiment::Enable(ctx, probe);
		auto result = con.Query(sql);
		ProjectionExperiment::Disable(ctx);
		REQUIRE(result->HasError());
		REQUIRE(result->GetError() == native->GetError());
		REQUIRE(probe->compiled_rows == 7);
	}
}
TEST_CASE("Self evolution integer and date projections", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE projection_pairs AS SELECT (i-70)::INTEGER x, "
	                          "DATE '1970-01-01'+i::INTEGER a, DATE '1970-01-01'-i::INTEGER b FROM range(131) t(i)"));
	for (bool dates : {false, true}) {
		auto graph = dates ? ProjectionPrograms::DateDifference() : ProjectionPrograms::Widen();
		ProgramBuilder bad;
		auto wrong = bad.LoadColumn(0, LogicalType::BIGINT);
		auto value = bad.Append({dates ? SuboperatorType::DATE_DIFFERENCE : SuboperatorType::INTEGER_TO_BIGINT,
		                         dates ? vector<IUId> {wrong, wrong} : vector<IUId> {wrong}});
		bad.Append({SuboperatorType::EMIT_VALUES, {value}});
		REQUIRE_FALSE(std::move(bad).FinishProjection());
		unique_ptr<Expression> expr;
		ctx.RunFunctionInTransaction([&] { expr = ProjectionReference::ReferenceExpression(ctx, graph); });
		REQUIRE(expr);
		ExpressionExecutor native(ctx, *expr);
		auto code = CompileProjection(graph);
		KernelContract contract(graph);
		DataChunk input;
		input.Initialize(ctx, contract.columns);
		vector<idx_t> slots = dates ? vector<idx_t> {0, 1} : vector<idx_t> {0};
		Vector expected(LogicalType::BIGINT), result(LogicalType::BIGINT), small(LogicalType::BIGINT, 1);
		for (bool nullable : {false, true}) {
			input.Reset();
			constexpr idx_t n = 131;
			if (dates) {
				auto left = FlatVector::Writer<date_t>(input.data[0], n);
				auto right = FlatVector::Writer<date_t>(input.data[1], n);
				for (idx_t row = 0; row < n; row++) {
					if (nullable && row % 13 == 0) {
						left.WriteNull();
					} else {
						left.WriteValue(row == 1 ? date_t::infinity() : date_t(-int32_t(row)));
					}
					if (nullable && row % 17 == 0) {
						right.WriteNull();
					} else {
						right.WriteValue(row == 1 ? date_t::ninfinity() : date_t(int32_t(row)));
					}
				}
			} else {
				auto writer = FlatVector::Writer<int32_t>(input.data[0], n);
				for (idx_t row = 0; row < n; row++) {
					if (nullable && row % 7 == 0) {
						writer.WriteNull();
					} else {
						writer.WriteValue(row == 1 ? INT32_MIN : row == 2 ? INT32_MAX : int32_t(row) - 70);
					}
				}
			}
			input.CheckCardinality(n);
			for (bool indexed : {false, true}) {
				if (indexed) {
					for (idx_t col = 0; col < input.ColumnCount(); col++) {
						SelectionVector sel(n);
						for (idx_t row = 0; row < n; row++) {
							sel.set_index(row, col ? (row * 7) % n : n - 1 - row);
						}
						input.data[col].Slice(sel, n);
						if (dates && !col) {
							native.ExecuteExpression(input, expected);
							REQUIRE(code->TryProject(input, slots, result));
							for (idx_t row = 0; row < n; row++) {
								REQUIRE(Value::NotDistinctFrom(result.GetValue(row), expected.GetValue(row)));
							}
						}
					}
				}
				native.ExecuteExpression(input, expected);
				REQUIRE_FALSE(code->TryProject(input, slots, small));
				REQUIRE_FALSE(code->TryProject(input, {}, result));
				REQUIRE_FALSE(code->TryProject(input, slots, input.data[0]));
				REQUIRE(code->TryProject(input, slots, result));
				REQUIRE(result.size() == n);
				for (idx_t row = 0; row < n; row++) {
					REQUIRE(Value::NotDistinctFrom(result.GetValue(row), expected.GetValue(row)));
				}
			}
		}
		auto probe = make_shared_ptr<ProjectionProbe>(code);
		string sql = dates ? "SELECT x,a-b FROM projection_pairs" : "SELECT b,x::BIGINT FROM projection_pairs";
		auto baseline = con.Query(sql);
		REQUIRE_FALSE(baseline->HasError());
		ProjectionExperiment::Enable(ctx, probe);
		auto actual = con.Query(sql);
		ProjectionExperiment::Disable(ctx);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(baseline->Equals(*actual));
		REQUIRE(probe->compiled_rows == 131);
	}
}

TEST_CASE("Self evolution projection values", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto code = CompileProjection(ProjectionPrograms::Product());
	DataChunk input;
	input.Initialize(*con.context, {LogicalType::BIGINT, LogicalType::DOUBLE});
	Vector result(LogicalType::DOUBLE);
	vector<int64_t> x = {INT64_MIN, INT64_MAX, 0, 1, -1, (int64_t(1) << 53) + 1, (int64_t(1) << 53) + 3};
	vector<double> y = {-0.0, 0.0, 0.5, -1.0, HUGE_VAL, -HUGE_VAL, NAN, 1e300, 1e-300};
	for (idx_t n : {131, 2048, 1, 65}) {
		input.Reset();
		{
			auto a = FlatVector::Writer<int64_t>(input.data[0], n);
			auto b = FlatVector::Writer<double>(input.data[1], n);
			for (idx_t i = 0; i < n; i++) {
				a.WriteValue(x[i % x.size()]);
				b.WriteValue(y[i % y.size()]);
			}
		}
		input.CheckCardinality(n);
		if (n == 131 || n == 65) {
			FlatVector::ValidityMutable(input.data[0]).SetInvalid(63);
			FlatVector::ValidityMutable(input.data[1]).SetInvalid(64);
		}
		REQUIRE(code->TryProject(input, {0, 1}, result));
		REQUIRE(result.size() == n);
		for (idx_t i = 0; i < n; i++) {
			auto valid =
			    FlatVector::Validity(input.data[0]).RowIsValid(i) && FlatVector::Validity(input.data[1]).RowIsValid(i);
			REQUIRE(FlatVector::Validity(result).RowIsValid(i) == valid);
			if (!valid) {
				continue;
			}
			auto expected = static_cast<double>(x[i % x.size()]) * y[i % y.size()];
			auto actual = FlatVector::GetData<double>(result)[i];
			if (std::isnan(expected)) {
				REQUIRE(std::isnan(actual));
			} else {
				REQUIRE(expected == actual);
				if (expected == 0) {
					REQUIRE(std::signbit(expected) == std::signbit(actual));
				}
			}
		}
		REQUIRE_FALSE(code->TryProject(input, {1, 0}, result));
		REQUIRE_FALSE(code->TryProject(input, {0, 2}, result));
		REQUIRE_FALSE(code->TryProject(input, {0, 1}, input.data[1]));
	}
	Vector small(LogicalType::DOUBLE, 1);
	REQUIRE_FALSE(code->TryProject(input, {0, 1}, small));
	SelectionVector indices(input.size());
	for (idx_t i = 0; i < input.size(); i++) {
		indices.set_index(i, input.size() - 1 - i);
	}
	input.data[0].Slice(indices, input.size());
	REQUIRE(code->TryProject(input, {0, 1}, result));
	input.data[0].Flatten();
	Vector constant(Value::DOUBLE(1), count_t(input.size()));
	input.data[1].Reference(constant);
	REQUIRE(code->TryProject(input, {0, 1}, result));
	REQUIRE(result.size() == 65);
	Vector null_value(Value(LogicalType::BIGINT), count_t(input.size()));
	input.data[0].Reference(null_value);
	REQUIRE(code->TryProject(input, {0, 1}, result));
	REQUIRE(FlatVector::Validity(result).CountValid(65) == 0);
}

TEST_CASE("Self evolution product dictionary", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto code = CompileProjection(ProjectionPrograms::Product());
	Vector result(LogicalType::DOUBLE);
	for (idx_t mode : {3, 1, 2, 4, 0}) {
		Vector x(LogicalType::BIGINT), y(LogicalType::DOUBLE);
		{
			auto a = FlatVector::Writer<int64_t>(x, 7);
			auto b = FlatVector::Writer<double>(y, 5);
			for (int64_t i = 0; i < 7; i++) {
				if (mode == 4 || ((mode & 1) && i == 3)) {
					a.WriteNull();
				} else {
					a.WriteValue(i == 0 ? INT64_MIN : i - 2);
				}
			}
			for (int64_t i = 0; i < 5; i++) {
				if ((mode & 2) && i == 1) {
					b.WriteNull();
				} else {
					b.WriteValue(double(i) / 4);
				}
			}
		}
		SelectionVector left(131), right(131);
		for (idx_t i = 0; i < 131; i++) {
			left.set_index(i, (i * 3 + 1) % 7);
			right.set_index(i, (i * 2 + 3) % 5);
		}
		DataChunk input;
		input.Initialize(*con.context, {LogicalType::BIGINT, LogicalType::DOUBLE});
		input.data[0].Slice(x, left, 131);
		input.data[1].Slice(y, right, 131);
		input.CheckCardinality(131);
		REQUIRE_FALSE(code->TryProject(input, {0, 1}, y));
		REQUIRE(code->TryProject(input, {0, 1}, result));
		auto a = input.data[0].Values<int64_t>();
		auto b = input.data[1].Values<double>();
		auto out = result.Values<double>();
		REQUIRE(out.size() == 131);
		for (auto row : out) {
			auto i = row.GetIndex();
			REQUIRE(row.IsValid() == (a[i].IsValid() && b[i].IsValid()));
			if (row.IsValid()) {
				auto expected = double(a[i].GetValue()) * b[i].GetValue();
				REQUIRE(row.GetValue() == expected);
				REQUIRE(std::signbit(row.GetValue()) == std::signbit(expected));
			}
		}
		for (idx_t slot : {0, 1}) {
			auto &sel = DictionaryVector::SelVector(input.data[slot]);
			auto saved = sel.get_index(130);
			sel.set_index(130, slot ? 5 : 7);
			REQUIRE_FALSE(code->TryProject(input, {0, 1}, result));
			sel.set_index(130, saved);
			REQUIRE(result.size() == 131);
		}
	}
}

TEST_CASE("Self evolution projection SQL", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=4"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t AS SELECT i AS id,CASE WHEN i%13=0 THEN NULL ELSE i-10001 END AS a,CASE "
	                          "WHEN i%17=0 THEN NULL ELSE i::DOUBLE/7 END AS b FROM range(20001) t(i)"));
	auto code = CompileProjection(ProjectionPrograms::Product());
	auto probe = make_shared_ptr<ProjectionProbe>(code);
	for (string sql : {"SELECT id, a*b AS v FROM t ORDER BY id", "SELECT a*b, id FROM t WHERE id%2=1 ORDER BY id",
	                   "SELECT id,a+b FROM t ORDER BY id", "SELECT id,try_cast(a as DOUBLE)*b FROM t ORDER BY id",
	                   "SELECT id,a*b,a+1 FROM t ORDER BY id"}) {
		INFO(sql);
		auto before = probe->blocks.load();
		auto native = con.Query(sql);
		REQUIRE_FALSE(native->HasError());
		ProjectionExperiment::Enable(*con.context, probe);
		auto actual = con.Query(sql);
		ProjectionExperiment::Disable(*con.context);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(native->Equals(*actual));
		if (sql.find("a*b AS v") != string::npos) {
			REQUIRE(probe->compiled_rows.load() == 20001);
		} else if (sql.find("WHERE") == string::npos) {
			REQUIRE(probe->blocks.load() == before);
		}
	}
}

static void MeasureProjection(Connection &con, const shared_ptr<const ProjectionKernel> &code, const string &key,
                              const string &sql, bool trace_only = false) {
	auto native = con.Query(sql);
	REQUIRE_FALSE(native->HasError());
	auto probe = make_shared_ptr<ProjectionProbe>(code);
	ProjectionExperiment::Enable(*con.context, probe);
	auto actual = con.Query(sql);
	ProjectionExperiment::Disable(*con.context);
	REQUIRE_FALSE(actual->HasError());
	std::printf("PROJ_TRACE,%s,%llu,%llu,%llu,%llu,%d,%d\n", key.c_str(), (unsigned long long)probe->blocks.load(),
	            (unsigned long long)probe->compiled.load(), (unsigned long long)probe->rows.load(),
	            (unsigned long long)probe->compiled_rows.load(), probe->left.load(), probe->right.load());
	std::fflush(stdout);
	REQUIRE(native->Equals(*actual));
	REQUIRE(probe->blocks.load() > 0);
	REQUIRE(probe->compiled.load() > 0);
	if (trace_only) {
		return;
	}
	for (int round = 0; round < 4; round++) {
		unique_ptr<QueryResult> results[2];
		for (int pos = 0; pos < 2; pos++) {
			int arm = pos ^ (round % 2);
			if (arm) {
				ProjectionExperiment::Enable(*con.context, code);
			}
			auto start = Clock::now();
			results[arm] = con.Query(sql);
			auto us = Elapsed(start);
			if (arm) {
				ProjectionExperiment::Disable(*con.context);
			}
			REQUIRE_FALSE(results[arm]->HasError());
			std::printf("PROJ_TIME,%s,%d,%d,%d,%lld\n", key.c_str(), round, pos, arm, (long long)us);
			std::fflush(stdout);
		}
		REQUIRE(results[0]->Equals(*results[1]));
	}
}

#ifdef SELFEVOL_JITLINK_BUDGET
TEST_CASE("Self evolution YihuDB projection outputs", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto &ctx = *con.context;
	for (string id : {"Q65", "Q66", "Q67", "Q707", "Q561", "Q562"}) {
		INFO(id);
		std::ifstream file(string(root) + "/test/queries_full/" + id + ".sql");
		REQUIRE(file.good());
		std::stringstream buffer;
		buffer << file.rdbuf();
		auto sql = buffer.str();
		ProjectionObservation::Enable(ctx, 0);
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		auto observed = ProjectionObservation::Take(ctx);
		ProjectionObservation::Disable(ctx);
		shared_ptr<ProjectionProbe> probe;
		for (auto &entry : observed.entries) {
			if (!entry.pattern.graph) {
				continue;
			}
			auto &graph = *entry.pattern.graph;
			bool contains = false;
			for (auto &node : graph.GetRegion().nodes) {
				contains |= node.kind == SuboperatorType::TEXT_CONTAINS;
			}
			if ((id == "Q561" || id == "Q562") ? contains : graph.GetRegion().column_count == 0) {
				probe = make_shared_ptr<ProjectionProbe>(CompileProjection(graph));
				break;
			}
		}
		REQUIRE(probe);
		ProjectionExperiment::Enable(ctx, probe);
		auto actual = con.Query(sql);
		ProjectionExperiment::Disable(ctx);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		REQUIRE(probe->compiled_rows > 0);
		REQUIRE(probe->compiled_rows == probe->rows.load());
		std::printf("PROJECT_ROWS,%s,%llu\n", id.c_str(), (unsigned long long)probe->compiled_rows.load());
	}
}
TEST_CASE("Self evolution YihuDB scalar regions", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto &ctx = *con.context;
	auto pages = make_shared_ptr<JitPageBudget>(1 << 20);
	for (auto sample : vector<std::pair<string, SuboperatorType>> {{"Q08", SuboperatorType::CHECKED_INT32_CAST},
	                                                               {"Q734", SuboperatorType::CASE_WHEN},
	                                                               {"Q753", SuboperatorType::SCALE_DECIMAL},
	                                                               {"Q754", SuboperatorType::SCALE_DECIMAL},
	                                                               {"Q763", SuboperatorType::SCALE_DECIMAL},
	                                                               {"Q554", SuboperatorType::DAY_OF_WEEK},
	                                                               {"Q611", SuboperatorType::DATE_TRUNC_QUARTER},
	                                                               {"Q658", SuboperatorType::DIVIDE_DOUBLE}}) {
		if (std::getenv("YIHUDB_SKIP_CALENDAR") && sample.second == SuboperatorType::DATE_TRUNC_QUARTER) {
			continue;
		}
		INFO(sample.first);
		std::ifstream file(string(root) + "/test/queries_full/" + sample.first + ".sql");
		REQUIRE(file.good());
		std::stringstream buffer;
		buffer << file.rdbuf();
		auto sql = buffer.str();
		ProjectionObservation::Enable(ctx, 0);
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		auto observed = ProjectionObservation::Take(ctx);
		std::optional<Program> graph;
		for (auto &entry : observed.entries) {
			if (!entry.pattern.graph) {
				continue;
			}
			auto &nodes = entry.pattern.graph->GetRegion().nodes;
			if (nodes[nodes.back().inputs.front().index].kind == sample.second &&
			    (sample.second != SuboperatorType::CHECKED_INT32_CAST || nodes.back().inputs.size() > 1)) {
				graph = entry.pattern.graph;
				break;
			}
		}
		REQUIRE(graph);
		YihuDBFixedWindow window(sample.first);
		auto code = CompileProjection(*graph, pages);
		window.Built(*pages);
		ProjectionExperiment::Enable(ctx, code);
		auto actual = con.Query(sql);
		ProjectionExperiment::Disable(ctx);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		auto after = ProjectionObservation::Take(ctx);
		ProjectionObservation::Disable(ctx);
		idx_t rows = 0, compiled = 0;
		for (auto &entry : after.entries) {
			if (entry.pattern.graph && entry.pattern.graph->Matches(*graph)) {
				rows += entry.work.rows;
				compiled += entry.specialized_rows;
			}
		}
		std::printf("REGION_TRACE,%s,%llu,%llu\n", sample.first.c_str(), (unsigned long long)rows,
		            (unsigned long long)compiled);
		std::fflush(stdout);
		REQUIRE(compiled > 0);
		REQUIRE(compiled == rows);
		window.Measure(
		    con, sql, [&] { ProjectionExperiment::Enable(ctx, code); }, [&] { ProjectionExperiment::Disable(ctx); });
		code.reset();
		REQUIRE(pages->reserved.load() == 0);
	}
}
#endif
TEST_CASE("Self evolution YihuDB integer and date projections", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	for (string key : {"Q08", "Q634"}) {
		std::ifstream file(string(root) + "/test/queries_full/" + key + ".sql");
		REQUIRE(file.good());
		std::stringstream buffer;
		buffer << file.rdbuf();
		auto code =
		    CompileProjection(key == "Q08" ? ProjectionPrograms::Widen() : ProjectionPrograms::DateDifference());
		MeasureProjection(con, code, key, buffer.str(), true);
	}
}

TEST_CASE("Self evolution memory projection", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE products AS SELECT i-2000000 AS a, (i%43)::DOUBLE/8 AS b, "
	                          "CASE WHEN i%19=0 THEN NULL ELSE (i%43)::DOUBLE/8 END AS c FROM range(4000000) t(i)"));
	auto code = CompileProjection(ProjectionPrograms::Product());
	MeasureProjection(con, code, "flat", "SELECT sum(a*b) FROM products");
	MeasureProjection(con, code, "nullable", "SELECT sum(a*c) FROM products");
}

TEST_CASE("Self evolution YihuDB projection", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	// Keep the floating SUM reduction order identical in both arms.
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto start = Clock::now();
	auto code = CompileProjection(ProjectionPrograms::Product());
	std::printf("PROJ_BUILD,%lld\n", (long long)Elapsed(start));
	for (string key : {"Q78", "Q77"}) {
		INFO(key);
		std::ifstream file(string(root) + "/test/queries_full/" + key + ".sql");
		REQUIRE(file.good());
		std::stringstream buffer;
		buffer << file.rdbuf();
		auto sql = buffer.str();
		MeasureProjection(con, code, key, sql);
	}
}

TEST_CASE("Self evolution month dictionary", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto code = CompileProjection(ProjectionPrograms::Month());
	Vector child(LogicalType::DATE);
	{
		auto writer = FlatVector::Writer<date_t>(child, 6);
		writer.WriteValue(date_t(-1));
		writer.WriteNull();
		writer.WriteValue(date_t::infinity());
		writer.WriteValue(date_t::ninfinity());
		writer.WriteValue(Date::FromDate(2000, 2, 29));
		// A non-referenced value must not trigger native replay.
		writer.WriteValue(date_t(INT32_MAX - 1));
	}
	SelectionVector ids(131);
	for (idx_t i = 0; i < 131; i++) {
		ids.set_index(i, (i * 3 + 2) % 5);
	}
	DataChunk input;
	input.Initialize(*con.context, {LogicalType::DATE});
	input.data[0].Slice(child, ids, 131);
	input.CheckCardinality(131);
	REQUIRE(input.data[0].GetVectorType() == VectorType::DICTIONARY_VECTOR);
	Vector output(LogicalType::TIMESTAMP);
	REQUIRE(code->TryProject(input, {0}, output));
	REQUIRE(output.size() == 131);
	vector<date_t> expected = {Date::FromDate(1969, 12, 1), date_t(0), date_t::infinity(), date_t::ninfinity(),
	                           Date::FromDate(2000, 2, 1)};
	for (idx_t i = 0; i < 131; i++) {
		auto pos = ids.get_index(i);
		REQUIRE(FlatVector::Validity(output).RowIsValid(i) == (pos != 1));
		if (pos != 1) {
			auto stamp = Value::DATE(expected[pos]).DefaultCastAs(LogicalType::TIMESTAMP).GetValue<timestamp_t>();
			REQUIRE(FlatVector::GetData<timestamp_t>(output)[i] == stamp);
		}
	}
	auto &mapping = DictionaryVector::SelVector(input.data[0]);
	mapping.set_index(130, 5);
	REQUIRE_FALSE(code->TryProject(input, {0}, output));
	mapping.set_index(130, 6);
	REQUIRE_FALSE(code->TryProject(input, {0}, output));
	mapping.set_index(130, 0);
	Vector small(LogicalType::TIMESTAMP, 10);
	REQUIRE_FALSE(code->TryProject(input, {0}, small));
}

TEST_CASE("Self evolution month projection", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto code = CompileProjection(ProjectionPrograms::Month());
	// Every day of a full Gregorian cycle on each side of the epoch, plus a partial last batch.
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE calendar AS SELECT i AS id, DATE '1970-01-01' + i::INTEGER AS d, 'tag' AS "
	                          "label FROM range(-146097,146097) t(i)"));
	auto check = [&](const string &sql, idx_t expected_rows) {
		INFO(sql);
		auto native = con.Query(sql);
		REQUIRE_FALSE(native->HasError());
		auto probe = make_shared_ptr<ProjectionProbe>(code);
		ProjectionExperiment::Enable(*con.context, probe);
		auto actual = con.Query(sql);
		ProjectionExperiment::Disable(*con.context);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(native->Equals(*actual));
		REQUIRE(probe->compiled_rows.load() == expected_rows);
		if (!expected_rows) {
			REQUIRE(probe->blocks.load() == 0);
		}
	};
	check("SELECT id,date_trunc('month',d),label FROM calendar ORDER BY id", 292194);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE special AS SELECT i, CASE WHEN i IN (1,63,64,127) THEN NULL WHEN i=0 THEN "
	                          "DATE 'infinity' WHEN i=3 THEN DATE '-infinity' WHEN i=5 THEN DATE '0001-02-23 (BC)' "
	                          "ELSE DATE '2000-02-29' END AS d FROM range(131) t(i)"));
	check("SELECT date_trunc('MONTH',d),i FROM special ORDER BY i", 131);
	check("SELECT date_trunc('quarter',d),i FROM special ORDER BY i", 0);
	check("SELECT date_trunc('month',d::TIMESTAMP),i FROM special ORDER BY i", 0);
	check("SELECT date_trunc('month',d),i+1 FROM special ORDER BY i", 0);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE extreme(d DATE); INSERT INTO extreme VALUES ('1970-01-05'), ('400000-01-01')"));
	string sql = "SELECT date_trunc('month',d) FROM extreme";
	auto native = con.Query(sql);
	REQUIRE(native->HasError());
	auto probe = make_shared_ptr<ProjectionProbe>(code);
	ProjectionExperiment::Enable(*con.context, probe);
	auto actual = con.Query(sql);
	ProjectionExperiment::Disable(*con.context);
	REQUIRE(actual->HasError());
	REQUIRE(native->GetError() == actual->GetError());
	REQUIRE(probe->blocks.load() == 1);
	REQUIRE(probe->compiled.load() == 0);
	code = CompileProjection(ProjectionPrograms::Quarter());
	check("SELECT id,date_trunc('quarter',d),label FROM calendar ORDER BY id", 292194);
	check("SELECT date_trunc('QUARTER',d),i FROM special ORDER BY i", 131);
	check("SELECT date_trunc('month',d),i FROM special ORDER BY i", 0);
	check("SELECT date_trunc('quarter',d::TIMESTAMP),i FROM special ORDER BY i", 0);
	DataChunk input;
	input.Initialize(*con.context, {LogicalType::DATE});
	auto limit = INT64_MAX / Interval::MICROS_PER_DAY;
	input.data[0].Append(Value::DATE(date_t(NumericCast<int32_t>(-limit + 31))));
	input.CheckCardinality(1);
	Vector output(LogicalType::TIMESTAMP);
	REQUIRE_FALSE(code->TryProject(input, {0}, output));
	Vector constant(Value::DATE(Date::FromDate(2000, 2, 29)), count_t(129));
	input.data[0].Reference(constant);
	input.CheckCardinality(129);
	REQUIRE(code->TryProject(input, {0}, output));
	for (auto value : output.Values<timestamp_t>()) {
		REQUIRE(value.IsValid());
		REQUIRE(value.GetValue() ==
		        Value::DATE(Date::FromDate(2000, 1, 1)).DefaultCastAs(LogicalType::TIMESTAMP).GetValue<timestamp_t>());
	}
}

TEST_CASE("Self evolution YihuDB month projection", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	auto start = Clock::now();
	auto code = CompileProjection(ProjectionPrograms::Month());
	std::printf("PROJ_BUILD,%lld\n", (long long)Elapsed(start));
	for (string key : {"Q545", "Q552"}) {
		INFO(key);
		std::ifstream file(string(root) + "/test/queries_full/" + key + ".sql");
		REQUIRE(file.good());
		std::stringstream buffer;
		buffer << file.rdbuf();
		MeasureProjection(con, code, key, buffer.str());
	}
}

TEST_CASE("Self evolution YihuDB projection holdout", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto &ctx = *con.context;
	auto catalog = KernelCatalog::Get(ctx);
	auto read = [&](const string &name) {
		std::ifstream stream(string(root) + "/test/queries_full/" + name + ".sql");
		REQUIRE(stream.good());
		std::stringstream sql;
		sql << stream.rdbuf();
		return sql.str();
	};
	auto run = [&](const string &key, const string &sql, const shared_ptr<const ProjectionKernel> &code) {
		INFO(key);
		auto query = [&](bool active) {
			auto start = Clock::now();
			if (active) {
				ProjectionExperiment::Enable(ctx, code);
			}
			auto result = con.Query(sql);
			if (active) {
				ProjectionExperiment::Disable(ctx);
			}
			auto elapsed = Elapsed(start);
			REQUIRE_FALSE(result->HasError());
			std::printf("H_TIME,%s,%d,%lld\n", key.c_str(), active, (long long)elapsed);
			std::fflush(stdout);
			return result;
		};
		auto truth = query(false);
		auto first = query(true);
		REQUIRE(truth->Equals(*first));
		ProjectionObservation::Enable(ctx, 0);
		query(true);
		auto window = ProjectionObservation::Take(ctx);
		ProjectionObservation::Disable(ctx);
		for (auto &entry : window.entries) {
			std::printf("H_LAYOUT,%s,%u,%llu,%llu,%llu,%llu,%llu\n", key.c_str(),
			            static_cast<uint32_t>(entry.pattern.computation), (unsigned long long)entry.specialized_rows,
			            (unsigned long long)entry.layouts[0].rows, (unsigned long long)entry.layouts[1].rows,
			            (unsigned long long)entry.layouts[2].rows, (unsigned long long)entry.layouts[3].rows);
		}
		for (idx_t i = 0; i < 4; i++) {
			auto a = query(i % 2 == 1);
			auto b = query(i % 2 == 0);
			REQUIRE(a->Equals(*b));
		}
	};
	for (bool month : {true, false}) {
		auto graph = month ? ProjectionPrograms::Month() : ProjectionPrograms::Product();
		REQUIRE_NO_FAIL(con.Query("CREATE OR REPLACE TABLE training AS SELECT DATE '1969-01-01'+(i%20000)::INTEGER d, "
		                          "i AS a,(i%101)::DOUBLE b FROM range(4000000) t(i)"));
		string train = month ? "SELECT min(date_trunc('month',d)) FROM training" : "SELECT sum(a*b) FROM training";
		auto start = Clock::now();
		ProjectionObservation::Enable(ctx, 4096);
		REQUIRE_NO_FAIL(con.Query(train));
		REQUIRE_NO_FAIL(con.Query(train));
		ProjectionObservation::Disable(ctx);
		auto observed = Elapsed(start);
		auto report = catalog->RunMaintenance(ctx, MaintenanceSource::PROJECTION);
		REQUIRE((report.status == MaintenanceStatus::PUBLISHED || report.status == MaintenanceStatus::UNPROFITABLE));
		auto code = catalog->AcquireProjection(graph);
		REQUIRE(bool(code) == (report.status == MaintenanceStatus::PUBLISHED));
		auto begin = Clock::now();
		if (!code) {
#ifdef SELFEVOL_JITLINK_BUDGET
			code = CompileProjection(graph, make_shared_ptr<JitPageBudget>(1 << 20));
#else
			code = CompileProjection(graph);
#endif
		}
		std::printf("H_PREP,%d,%u,%lld,%llu,%llu,%llu,%lld,%llu\n", month, static_cast<uint32_t>(report.status),
		            (long long)observed, (unsigned long long)report.compilation_ns,
		            (unsigned long long)report.evaluation_ns, (unsigned long long)report.elapsed_ns,
		            (long long)Elapsed(begin), (unsigned long long)report.reserved_jit_bytes);
		if (month) {
			run("Q547", read("Q547"), code);
			run("Q611", read("Q611"), code);
			REQUIRE_NO_FAIL(con.Query("CREATE TABLE sample_dates AS SELECT row_number() OVER () i, "
			                          "CASE WHEN hash(click_date)%7=0 THEN NULL ELSE click_date END d "
			                          "FROM test.clicks LIMIT 4000000"));
			string sql = "SELECT max(date_trunc('month',d)) FROM sample_dates";
			run("clicks", sql, code);
			run("clicks_filtered", sql + " WHERE i%3=0", code);
		} else {
			REQUIRE_NO_FAIL(con.Query("CREATE TABLE sample_price AS SELECT id,pay_amount a,tax_amount b "
			                          "FROM test.orders LIMIT 4000000"));
			string sql = "SELECT max(a*b) FROM sample_price";
			run("price", sql, code);
			run("price_filtered", sql + " WHERE id%3=0", code);
		}
		start = Clock::now();
		catalog->Retire(false);
		code.reset();
		REQUIRE(catalog->LiveSlots() == 0);
		std::printf("H_RETIRE,%lld\n", (long long)Elapsed(start));
	}
	std::fflush(stdout);
}

static ProjectionWork TakeProductTrace(ClientContext &ctx, const Program &graph, bool filtered, bool specialized) {
	auto window = ProjectionObservation::Take(ctx);
	REQUIRE(window.overflow.work.rows == 0);
	// AVG may also project the final division.
	optional_ptr<const ObservedProjection> product;
	for (auto &candidate : window.entries) {
		if (candidate.pattern.graph && candidate.pattern.graph->Matches(graph)) {
			REQUIRE_FALSE(product);
			product = candidate;
		}
	}
	REQUIRE(product);
	auto &entry = *product;
	REQUIRE(entry.work.rows > 0);
	REQUIRE(entry.specialized_rows == (specialized ? entry.work.rows : 0));
	REQUIRE(entry.layouts[filtered ? 1 : 0].rows == entry.work.rows);
	return entry;
}

#ifdef SELFEVOL_JITLINK_BUDGET
struct ProjectionHoldout {
	string first;
	idx_t first_rows;
	string second;
	idx_t second_rows;
};
static void MeasureProjectionReuse(ProjectionKind kind, ProjectionHoldout targets = {}, idx_t bounds = 4) {
	const bool product = kind == ProjectionKind::PRODUCT;
	const bool weekday = kind == ProjectionKind::DAY_OF_WEEK;
	const bool month = kind == ProjectionKind::MONTH;
	const bool wide = kind == ProjectionKind::WIDE_PRODUCT;
	const bool paired = kind == ProjectionKind::PAIRED_BANDS;
	const bool text = kind == ProjectionKind::TEXT_EQUAL;
	const bool floating = kind == ProjectionKind::DOUBLE_BANDS;
	const bool date = kind == ProjectionKind::DATE_BANDS;
	const bool bands = date || floating || kind == ProjectionKind::PACKED_BANDS;
	const auto family = product    ? "MULTIPLY"
	                    : paired   ? "PAIRED_BANDS"
	                    : text     ? "TEXT_EQUAL"
	                    : date     ? "DATE_BANDS"
	                    : floating ? "FLOAT_BANDS"
	                    : wide     ? "WIDE"
	                    : bands    ? "BANDS"
	                    : month    ? "TRUNC_MONTH"
	                    : weekday  ? "WEEKDAY"
	                               : "QUARTER";
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	if (!std::getenv("YIHUDB_PARALLEL_HOLDOUT")) {
		REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	}
	auto &ctx = *con.context;
	auto catalog = KernelCatalog::Get(ctx);
	auto graph = product  ? ProjectionPrograms::Product()
	             : paired ? ProjectionPrograms::PairedBands()
	             : text   ? ProjectionPrograms::TextEqual()
	             : wide   ? ProjectionPrograms::WideProduct()
	             : bands  ? ProjectionPrograms::PackedBands(date       ? LogicalTypeId::DATE
	                                                          : floating ? LogicalTypeId::DOUBLE
	                                                                     : LogicalTypeId::BIGINT,
                                                             (floating || date) ? 3 : bounds)
	             : month   ? ProjectionPrograms::Month()
	             : weekday ? ProjectionPrograms::DayOfWeek()
	                       : ProjectionPrograms::Quarter();
	const string id = !targets.first.empty() ? targets.first
	                  : floating             ? "Q601"
	                  : wide                 ? "Q645"
	                  : bands                ? "Q597"
	                  : month                ? "Q545"
	                  : weekday              ? "Q554"
	                                         : "Q611";
	std::ifstream file(string(root) + "/test/queries_full/" + id + ".sql");
	REQUIRE(file.good());
	std::stringstream sql;
	sql << file.rdbuf();
	const bool large = product || (weekday && std::getenv("YIHUDB_LARGE_TRAINING"));
	const string rows = wide ? "12000000" : large ? "32000000" : "4000000";
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE training AS SELECT " + string(floating ? "(i%4093)::DOUBLE" : "i%4093") +
	                          string(product ? " k, (i%101)::DOUBLE b," : " k,") +
	                          " DATE '1969-01-01'+(i%20000)::INTEGER d FROM range(" + rows + ") t(i)"));
	if (wide) {
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE ratios AS SELECT i%5231 x, i%317 n, (i%140009)::HUGEINT h FROM range(" +
		                          rows + ") t(i)"));
	}
	if (text) {
		auto path = TestCreatePath("mask_training.parquet");
		REQUIRE_NO_FAIL(
		    con.Query("COPY (SELECT CASE i%5 WHEN 0 THEN 'black' WHEN 1 THEN 'white' WHEN 2 THEN 'orange' WHEN 3 THEN "
		              "'blue' ELSE 'green' END k,concat('label',i%9) v FROM range(24000000) r(i)) TO '" +
		              path + "' (FORMAT PARQUET)"));
		REQUIRE_NO_FAIL(con.Query("CREATE VIEW text_train AS SELECT * FROM read_parquet('" + path + "')"));
	}
	if (paired) {
		REQUIRE_NO_FAIL(con.Query(
		    "CREATE TABLE pair_train AS SELECT (i%887)::INTEGER x,((i*511)%4000)::DOUBLE y FROM range(6000000) r(i)"));
	}
	if (!product && !weekday && !month && !bands && !wide && !text && !paired) {
		REQUIRE_NO_FAIL(
		    con.Query("CREATE TABLE sample_dates AS SELECT row_number() OVER () i, CASE WHEN "
		              "hash(click_date)%7=0 THEN NULL ELSE click_date END d FROM test.clicks LIMIT 4000000"));
	}
	const string train =
	    product ? "SELECT sum(k*b) FROM training"
	    : paired
	        ? "SELECT CASE WHEN x=4 THEN 'a' WHEN x<=27 THEN 'bb' WHEN x<=340 THEN 'ccc' ELSE 'outside' END a,CASE "
	          "WHEN y<0.5 THEN 'earliest' WHEN y<28.4 THEN 'normal' WHEN y<721.5 THEN 'priority' ELSE 'end' END "
	          "b,count(*) FROM pair_train GROUP BY 1,2 ORDER BY 1,2"
	    : text ? "SELECT count(distinct CASE WHEN k='blue' THEN v END) FROM text_train"
	    : date ? "SELECT CASE WHEN d<DATE '1972-02-01' THEN 'first_range' WHEN d<DATE '1983-01-01' THEN 'second_range' "
	             "WHEN d<DATE '1997-01-01' THEN 'third' ELSE 'tail' END g,count(*) FROM training GROUP BY g ORDER BY g"
	    : floating ? "SELECT CASE WHEN k::DOUBLE<517.25 THEN 'first_range' WHEN k::DOUBLE<1101.75 THEN 'second_range' "
	                 "WHEN k::DOUBLE<3050.5 THEN 'third' ELSE 'tail' END g,count(*) FROM training GROUP BY g ORDER BY g"
	    : wide                 ? "SELECT count(*) FILTER(WHERE ok) FROM (SELECT x*n>h*7 ok FROM ratios) q"
	    : bands && bounds == 3 ? "SELECT CASE WHEN k<517 THEN 'first_range' WHEN k<1101 THEN 'second_range' WHEN "
	                             "k<3050 THEN 'third' ELSE 'tail' END g,count(*) FROM training GROUP BY g ORDER BY g"
	    : bands ? "SELECT CASE WHEN k<517 THEN 'first_range' WHEN k<1101 THEN 'second_range' WHEN k<3050 THEN 'third' "
	              "WHEN k<3421 THEN 'fourth' ELSE 'tail' END g,count(*) FROM training GROUP BY g ORDER BY g"
	    : month   ? "SELECT min(date_trunc('month',d)) FROM training"
	    : weekday ? "SELECT min(dayofweek(d)) FROM training"
	              : "SELECT min(date_trunc('quarter',d)) FROM training";
	const string filtered = "SELECT max(date_trunc('quarter',d)) FROM sample_dates WHERE i%3=0";
	const string control =
	    month ? "SELECT min(dayofweek(d)) FROM training" : "SELECT min(date_trunc('month',d)) FROM training";
	bool reverse = std::getenv("YIHUDB_REVERSE") != nullptr;
	auto pair = [&](const string &key, const string &query, bool observe, bool swap) {
		unique_ptr<QueryResult> results[2];
		int64_t us[2];
		for (idx_t pos = 0; pos < 2; pos++) {
			auto arm = pos ^ swap ^ reverse;
			auto begin = Clock::now();
			if (arm) {
				if (observe) {
					ProjectionObservation::Enable(ctx, large || wide || text ? 16384 : 4096);
				} else {
					ProjectionExperiment::Enable(ctx, catalog->AcquireProjection(graph));
				}
			}
			results[arm] = con.Query(query);
			if (arm) {
				if (observe) {
					ProjectionObservation::Disable(ctx);
				} else {
					ProjectionExperiment::Disable(ctx);
				}
			}
			us[arm] = Elapsed(begin);
			REQUIRE_FALSE(results[arm]->HasError());
		}
		REQUIRE(results[0]->Equals(*results[1]));
		std::printf("%s_PAIR,%s,%d,%lld,%lld\n", family, key.c_str(), swap != reverse, (long long)us[0],
		            (long long)us[1]);
		std::fflush(stdout);
		return us[0] - us[1];
	};
	REQUIRE_NO_FAIL(con.Query(train));
	int64_t delta = 0;
	const idx_t repetitions = (floating || paired) && std::getenv("YIHUDB_EXTENDED_BANDS") ? 4 : 1;
	for (idx_t j = 0; j < 4 * repetitions; j++) {
		delta += pair("train", train, true, j % 4 == 1 || j % 4 == 2);
	}
	MaintenanceLimits limits;
	limits.observation_ns = NumericCast<uint64_t>(MaxValue<int64_t>(0, -delta)) * 1000;
	limits.lifetime_ns = 120000000000ULL;
	limits.max_byte_seconds = 120ULL << 20;
	auto start = Clock::now();
	auto report = catalog->RunMaintenance(ctx, MaintenanceSource::PROJECTION, 4 * repetitions, limits);
	auto maintenance = Elapsed(start);
	std::printf("FORECAST,%.0f,%.0f,%llu,%llu\n", report.conservative_ns, report.savings_ns,
	            (unsigned long long)report.forecast.layouts[0].rows,
	            (unsigned long long)report.forecast.layouts[1].rows);
	if (bands || wide || text || paired) {
		std::printf("%s_VERSION,%u,%llu,%llu\n", family, static_cast<unsigned>(report.status),
		            (unsigned long long)report.version, (unsigned long long)report.worker_peak_rss);
		std::fflush(stdout);
	}
	REQUIRE(report.selected);
	REQUIRE(report.selected->graph.Matches(graph));
	std::printf("%s_PREP,%u,%lld,%lld,%llu,%llu,%llu,%.0f,%llu\n", family, static_cast<uint32_t>(report.status),
	            (long long)delta, (long long)maintenance, (unsigned long long)report.compilation_ns,
	            (unsigned long long)report.validation_ns, (unsigned long long)report.calibration_ns, report.savings_ns,
	            (unsigned long long)report.reserved_jit_bytes);
	REQUIRE_FALSE(
	    catalog->AcquireProjection(month ? ProjectionPrograms::DayOfWeek() : ProjectionPrograms::Month()));
	if (wide || text) {
		REQUIRE(report.worker_peak_rss > 0);
		for (auto &cal : report.diagnostic.calibration) {
			std::printf("WIDE_LAYOUT,%.0f,%.0f\n", cal.native_ns, cal.fixed_ns);
		}
		std::fflush(stdout);
	}
	if (!bands && !wide && !text && !paired && report.status == MaintenanceStatus::UNPROFITABLE) {
		REQUIRE(catalog->ReservedJitBytes() == 0);
		return;
	}
	REQUIRE(report.status == MaintenanceStatus::PUBLISHED);
	REQUIRE(report.validation_rows == 4 * STANDARD_VECTOR_SIZE);
	if (bands) {
		for (auto &cal : report.diagnostic.calibration) {
			std::printf("BANDS_LAYOUT,%.0f,%.0f\n", cal.native_ns, cal.fixed_ns);
		}
	}
	auto run = [&](const string &key, const string &query, idx_t rows) {
		auto expected = con.Query(query);
		REQUIRE_FALSE(expected->HasError());
		auto lease = catalog->AcquireProjection(graph);
		REQUIRE(lease);
		auto probe = make_shared_ptr<ProjectionProbe>(lease, wide);
		ProjectionExperiment::Enable(ctx, probe);
		auto actual = con.Query(query);
		ProjectionExperiment::Disable(ctx);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		if (text) {
			std::printf("TEXT_ROWS,%s,%llu,%llu\n", key.c_str(), (unsigned long long)probe->rows.load(),
			            (unsigned long long)probe->compiled_rows.load());
			std::fflush(stdout);
		}
		if (text && id == "Q715") {
			REQUIRE(probe->mapped_rows == rows);
		}
		if (text && key == targets.second) {
			REQUIRE(probe->rows > 0);
			rows = probe->rows.load();
		}
		REQUIRE(probe->compiled_rows == rows);
		REQUIRE(probe->rows == rows);
		std::printf("%s_TRACE,%s,%llu\n", family, key.c_str(), (unsigned long long)rows);
		if (wide) {
			std::printf("WIDE_WORK,%s,%llu,%llu,%llu,%llu\n", key.c_str(), (unsigned long long)probe->blocks.load(),
			            (unsigned long long)probe->full_blocks.load(), (unsigned long long)probe->indexed_rows.load(),
			            (unsigned long long)probe->matches.load());
		}
		int64_t saved = 0;
		for (idx_t j = 0; j < (product ? 4 : 2) * repetitions; j++) {
			saved += pair(key, query, false, j % 4 == 1 || j % 4 == 2);
		}
		return saved;
	};
	auto main = run(id, sql.str(), targets.first_rows ? targets.first_rows : floating ? 10000000 : 100000000);
	int64_t drift;
	if (paired || product) {
		drift = 0;
	} else if (weekday || month || bands || wide || text) {
		const string second = !targets.second.empty() ? targets.second
		                      : floating              ? "Q684"
		                      : wide                  ? "Q646"
		                      : bands                 ? "Q668"
		                      : month                 ? "Q552"
		                                              : "Q639";
		std::ifstream holdout(string(root) + "/test/queries_full/" + second + ".sql");
		REQUIRE(holdout.good());
		std::stringstream query;
		query << holdout.rdbuf();
		drift = run(second, query.str(),
		            targets.second_rows ? targets.second_rows
		            : (bands || month)  ? 100000000
		                                : 300000000);
	} else {
		drift = run("clicks", filtered, 1333333);
	}
	auto baseline = run(month ? "weekday" : "month", control, 0);
	start = Clock::now();
	catalog->Retire(false);
	auto retire = Elapsed(start);
	REQUIRE(catalog->LiveSlots() == 0);
	REQUIRE(catalog->ReservedJitBytes() == 0);
	REQUIRE(report.retention->Released());
	REQUIRE_FALSE(catalog->AcquireProjection(graph));
	auto net = main + drift - maintenance - retire + MinValue<int64_t>(0, delta);
	std::printf("%s_NET,%lld,%lld,%lld,%lld,%.3f,%lld\n", family, (long long)main, (long long)drift,
	            (long long)baseline, (long long)retire, report.retention->ByteSeconds().value(), (long long)net);
}
TEST_CASE("Self evolution YihuDB product admission", "[.][selfevol]") {
	MeasureProjectionReuse(ProjectionKind::PRODUCT, {"Q78", 100000000, "", 0});
}
TEST_CASE("Self evolution paired band reference", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto refs = ProjectionReference::ReferenceBands();
	auto graph = ProjectionPrograms::PairedBands();
	con.context->RunFunctionInTransaction([&] {
		auto binding = ProjectionLowering::Describe(*con.context, refs);
		REQUIRE(binding);
		REQUIRE(binding->Graph().Matches(graph));
	});
}
TEST_CASE("Self evolution YihuDB paired bands admission", "[.][selfevol]") {
	MeasureProjectionReuse(ProjectionKind::PAIRED_BANDS, {"Q685", 9007824, "", 0});
}
TEST_CASE("Self evolution YihuDB masked ids admission", "[.][selfevol]") {
	MeasureProjectionReuse(ProjectionKind::TEXT_EQUAL, {"Q715", 600000000, "Q716", 200000000});
}
TEST_CASE("Self evolution YihuDB text mask admission", "[.][selfevol]") {
	MeasureProjectionReuse(ProjectionKind::TEXT_EQUAL, {"Q716", 200000000, "Q627", 300000000});
}
TEST_CASE("Self evolution YihuDB balance bands admission", "[.][selfevol]") {
	MeasureProjectionReuse(ProjectionKind::PACKED_BANDS, {"Q599", 30000000, "Q686", 30000000}, 3);
}
TEST_CASE("Self evolution YihuDB registration bands admission", "[.][selfevol]") {
	MeasureProjectionReuse(ProjectionKind::DATE_BANDS, {"Q670", 29888713, "Q643", 16405330});
}
TEST_CASE("Self evolution YihuDB spend bands admission", "[.][selfevol]") {
	MeasureProjectionReuse(ProjectionKind::DOUBLE_BANDS, {"Q662", 9007824, "Q685", 9007824});
}
TEST_CASE("Self evolution YihuDB refund bands admission", "[.][selfevol]") {
	MeasureProjectionReuse(ProjectionKind::DOUBLE_BANDS, {"Q704", 10000000, "Q671", 2000000});
}
TEST_CASE("Self evolution YihuDB floating bands admission", "[.][selfevol]") {
	MeasureProjectionReuse(ProjectionKind::DOUBLE_BANDS);
}

TEST_CASE("Self evolution YihuDB wide product admission", "[.][selfevol]") {
	MeasureProjectionReuse(ProjectionKind::WIDE_PRODUCT);
}
TEST_CASE("Self evolution YihuDB packed band admission", "[.][selfevol]") {
	MeasureProjectionReuse(ProjectionKind::PACKED_BANDS);
}
TEST_CASE("Self evolution YihuDB month truncation reuse", "[.][selfevol]") {
	MeasureProjectionReuse(ProjectionKind::MONTH);
}
TEST_CASE("Self evolution YihuDB quarter reuse", "[.][selfevol]") {
	MeasureProjectionReuse(ProjectionKind::QUARTER);
}
TEST_CASE("Self evolution YihuDB weekday reuse", "[.][selfevol]") {
	MeasureProjectionReuse(ProjectionKind::DAY_OF_WEEK);
}
#endif

enum class ProductWindow : uint8_t { MIXED, DRIFT, SYNTHETIC };

static void MeasureProductReuse(ProductWindow scenario, const char *root) {
	const bool drift = scenario == ProductWindow::DRIFT;
	const bool synthetic = scenario == ProductWindow::SYNTHETIC;
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE product_window AS SELECT i a, (i%101)::DOUBLE b FROM range(8000000) t(i)"));
	auto catalog = KernelCatalog::Get(ctx);
	auto graph = ProjectionPrograms::Product();
	auto timed = [&](const string &sql, bool observe, const shared_ptr<const ProjectionKernel> &code, int64_t &us) {
		auto start = Clock::now();
		if (observe) {
			ProjectionObservation::Enable(ctx, 4096);
		}
		if (code) {
			ProjectionExperiment::Enable(ctx, code);
		}
		auto result = con.Query(sql);
		if (code) {
			ProjectionExperiment::Disable(ctx);
		}
		if (observe) {
			ProjectionObservation::Disable(ctx);
		}
		us = Elapsed(start);
		REQUIRE_FALSE(result->HasError());
		return result;
	};
	auto compare = [&](const string &sql, bool training, const shared_ptr<const ProjectionKernel> &code, idx_t round,
	                   bool filtered) {
		int64_t times[2] {};
		unique_ptr<QueryResult> results[2];
		for (idx_t pos = 0; pos < 2; pos++) {
			auto arm = pos ^ (round % 2);
			results[arm] = timed(sql, training && arm, arm ? code : nullptr, times[arm]);
		}
		REQUIRE(results[0]->Equals(*results[1]));
		std::printf("PRODUCT_PAIR,%d,%d,%llu,%lld,%lld\n", training, filtered, (unsigned long long)round,
		            (long long)times[0], (long long)times[1]);
		return times[0] - times[1];
	};
	int64_t observation_us = 0;
	for (idx_t i = 0; i < 6; i++) {
		for (bool filtered : {false, true}) {
			string sql = "SELECT sum(a*b) FROM product_window";
			if (filtered) {
				sql += " WHERE a%3=0";
			}
			observation_us -= compare(sql, true, nullptr, i, filtered);
		}
	}
	auto start = Clock::now();
	auto report = catalog->RunMaintenance(ctx, MaintenanceSource::PROJECTION);
	auto code = catalog->AcquireProjection(graph);
	auto preparation = Elapsed(start);
	REQUIRE((report.status == MaintenanceStatus::PUBLISHED || report.status == MaintenanceStatus::UNPROFITABLE));
	REQUIRE(bool(code) == (report.status == MaintenanceStatus::PUBLISHED));
	REQUIRE(report.selected.has_value());
	REQUIRE(report.forecast.reuses == 12);
	REQUIRE(report.selected->work.eligible_rows == 6 * (8000000 + 2666667));
	std::printf("PRODUCT_PREP,%d,%lld,%.0f,%.0f,%llu\n", bool(code), (long long)preparation,
	            report.forecast.MaximumSavings(), report.savings_ns, (unsigned long long)report.compilation_ns);
	for (auto &sample : report.diagnostic.calibration) {
		std::printf("PRODUCT_CAL,%.0f,%.0f\n", sample.native_ns, sample.fixed_ns);
	}
	std::fflush(stdout);
	if (root) {
		SetupYihuDB(con, root);
		REQUIRE_NO_FAIL(con.Query("SET threads=1"));
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE prices AS SELECT id,pay_amount a,tax_amount b FROM test.orders LIMIT "
		                          "8000000 OFFSET " +
		                          string(drift ? "32000000" : "16000000")));
	}
	if (synthetic || root) {
		bool forced = !code;
		if (forced) {
			start = Clock::now();
#ifdef SELFEVOL_JITLINK_BUDGET
			code = CompileProjection(graph, make_shared_ptr<JitPageBudget>(1 << 20));
#else
			code = CompileProjection(graph);
#endif
			std::printf("PRODUCT_FORCED,%lld\n", (long long)Elapsed(start));
		}
		for (bool filtered : {false, true}) {
			if ((drift || synthetic) && !filtered) {
				continue;
			}
			string sql = filtered ? "SELECT avg(a*b) FROM prices WHERE id%3=0" : "SELECT sum(a*b) FROM prices";
			constexpr idx_t filtered_rows = 2666667;
			if (synthetic) {
				sql = "SELECT sum(a*b) FROM product_window WHERE a%3=0";
				auto &layouts = report.forecast.layouts;
				REQUIRE(layouts[0].rows == 6 * 8000000);
				REQUIRE(layouts[1].rows == 6 * filtered_rows);
				REQUIRE(layouts[0].native_ns + layouts[1].native_ns == report.selected->work.eligible_ns);
				REQUIRE_FALSE(report.LayoutSavings(0, layouts[1].rows + 1));
				std::printf("PRODUCT_OBSERVATION_US,%lld\n", (long long)observation_us);
				if (!forced) {
					for (idx_t i = 0; i < layouts.size(); i++) {
						auto estimate =
						    report.LayoutSavings(i == 0 ? layouts[i].rows : 0, i == 1 ? layouts[i].rows : 0);
						REQUIRE(estimate);
						std::printf("PRODUCT_LAYOUT,%llu,%llu,%.0f\n", (unsigned long long)i,
						            (unsigned long long)layouts[i].native_ns, *estimate);
					}
				}
			}
			auto trace_pair = [&](idx_t round) {
				int64_t query_us[2] {};
				uint64_t projection_ns[2] {};
				unique_ptr<QueryResult> results[2];
				idx_t blocks = 0;
				for (idx_t pos = 0; pos < 2; pos++) {
					auto arm = pos ^ (round % 2);
					results[arm] = timed(sql, true, arm ? code : nullptr, query_us[arm]);
					auto entry = TakeProductTrace(ctx, graph, true, arm != 0);
					REQUIRE(entry.work.rows == filtered_rows);
					REQUIRE(entry.work.eligible_rows == filtered_rows);
					REQUIRE(entry.timed_rows == filtered_rows);
					REQUIRE(entry.timed_blocks == entry.work.blocks);
					if (pos) {
						REQUIRE(entry.timed_blocks == blocks);
					}
					blocks = entry.timed_blocks;
					REQUIRE((arm ? entry.native_ns : entry.specialized_ns) == 0);
					projection_ns[arm] = arm ? entry.specialized_ns : entry.native_ns;
				}
				REQUIRE(results[0]->Equals(*results[1]));
				std::printf("PRODUCT_TRACE,%llu,%llu,%lld,%lld,%llu,%llu\n", (unsigned long long)round,
				            (unsigned long long)blocks, (long long)query_us[0], (long long)query_us[1],
				            (unsigned long long)projection_ns[0], (unsigned long long)projection_ns[1]);
			};
			int64_t saved_us = 0;
			for (idx_t i = 0; i < (drift ? 12U : 6U); i++) {
				if (synthetic && i % 2) {
					trace_pair(i);
				}
				saved_us += compare(sql, false, code, i, filtered);
				if (synthetic && !(i % 2)) {
					trace_pair(i);
				}
				if (synthetic && !forced && (i == 0 || i == 2 || i == 5)) {
					auto estimate = report.LayoutSavings(0, (i + 1) * filtered_rows);
					REQUIRE(estimate);
					std::printf("PRODUCT_PREFIX,%llu,%.0f,%lld\n", (unsigned long long)(i + 1), *estimate,
					            (long long)saved_us);
				}
			}
			int64_t us;
			auto probe = synthetic ? make_shared_ptr<ProjectionProbe>(code, true) : nullptr;
			timed(sql, true, synthetic ? probe : code, us);
			auto entry = TakeProductTrace(ctx, graph, filtered, true);
			if (synthetic) {
				REQUIRE(entry.specialized_rows == filtered_rows);
				REQUIRE(probe->compiled.load() == entry.timed_blocks);
				REQUIRE(probe->compiled_rows.load() == filtered_rows);
				REQUIRE(probe->kernel_ns.load() <= entry.specialized_ns);
				std::printf("PRODUCT_PROBE,%llu,%llu,%llu,%llu,%llu\n", (unsigned long long)STANDARD_VECTOR_SIZE,
				            (unsigned long long)entry.timed_blocks, (unsigned long long)probe->full_blocks.load(),
				            (unsigned long long)entry.specialized_ns, (unsigned long long)probe->kernel_ns.load());
			}
			std::printf("PRODUCT_ROWS,%d,%llu,%llu,%llu\n", filtered, (unsigned long long)entry.specialized_rows,
			            (unsigned long long)entry.layouts[0].rows, (unsigned long long)entry.layouts[1].rows);
		}
		if (drift) {
			std::ifstream file(string(root) + "/test/queries_full/Q75.sql");
			REQUIRE(file.good());
			std::stringstream buffer;
			buffer << file.rdbuf();
			auto sql = buffer.str();
			std::printf("PRODUCT_CONTROL,Q75\n");
			for (idx_t i = 0; i < 2; i++) {
				compare(sql, false, code, i, false);
			}
			int64_t us;
			timed(sql, true, code, us);
			auto window = ProjectionObservation::Take(ctx);
			REQUIRE_FALSE(window.entries.empty());
			REQUIRE(window.overflow.work.rows == 0);
			idx_t rows = 0;
			for (auto &entry : window.entries) {
				REQUIRE(entry.specialized_rows == 0);
				REQUIRE_FALSE((entry.pattern.graph && entry.pattern.graph->Matches(graph)));
				rows += entry.work.rows;
			}
			REQUIRE(rows > 0);
			std::printf("PRODUCT_CONTROL_ROWS,%llu\n", (unsigned long long)rows);
		}
	}
	start = Clock::now();
	catalog->Retire(false);
	code.reset();
	REQUIRE(catalog->LiveSlots() == 0);
	REQUIRE(catalog->ReservedJitBytes() == 0);
	auto retired = Elapsed(start);
	if (report.retention) {
		REQUIRE(report.retention->Released());
	}
	std::printf("PRODUCT_RETIRE,%lld,%.3f\n", (long long)retired,
	            report.retention ? report.retention->ByteSeconds().value_or(-1) : -1);
	std::fflush(stdout);
}

TEST_CASE("Self evolution product reuse", "[.][selfevol]") {
	MeasureProductReuse(ProductWindow::MIXED, std::getenv("YIHUDB_COVERAGE_ROOT"));
}

TEST_CASE("Self evolution product drift", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (root) {
		MeasureProductReuse(ProductWindow::DRIFT, root);
	}
}

TEST_CASE("Self evolution product layout shift", "[.][selfevol]") {
	MeasureProductReuse(ProductWindow::SYNTHETIC, nullptr);
}

TEST_CASE("Self evolution product batch calibration", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	auto graph = ProjectionPrograms::Product();
	unique_ptr<Expression> expr;
	ctx.RunFunctionInTransaction([&] { expr = ProjectionReference::ReferenceExpression(ctx, graph); });
	REQUIRE(expr);
	ExpressionExecutor native(ctx, *expr);
	shared_ptr<JitPageBudget> pages;
#ifdef SELFEVOL_JITLINK_BUDGET
	pages = make_shared_ptr<JitPageBudget>(1 << 20);
#endif
	auto code = CompileProjection(graph, pages);
	const vector<idx_t> slots {0, 1};
	constexpr idx_t size = STANDARD_VECTOR_SIZE;
	Vector x(LogicalType::BIGINT), y(LogicalType::DOUBLE);
	{
		auto a = FlatVector::Writer<int64_t>(x, size);
		auto b = FlatVector::Writer<double>(y, size);
		for (idx_t i = 0; i < size; i++) {
			a.WriteValue(int64_t(i) - 1024);
			b.WriteValue(double(i % 101));
		}
	}
	const idx_t counts[] = {MinValue<idx_t>(128, size), (size + 2) / 3, size};
	for (bool reverse : {false, true}) {
		for (idx_t pos = 0; pos < 9; pos++) {
			auto cell = reverse ? 8 - pos : pos;
			auto count = counts[cell / 3];
			auto layout = cell % 3;
			SelectionVector left(count), right(count);
			for (idx_t i = 0; i < count; i++) {
				left.set_index(i, layout == 0 ? i : layout == 1 ? (3 * i) % size : (31 * i) % (size / 2));
				right.set_index(i, (17 * i + 3) % size);
			}
			DataChunk input;
			input.Initialize(ctx, {LogicalType::BIGINT, LogicalType::DOUBLE});
			input.data[0].Slice(x, left, count);
			input.data[1].Slice(y, layout == 2 ? right : left, count);
			input.CheckCardinality(count);
			for (auto &col : input.data) {
				REQUIRE(col.GetVectorType() == VectorType::DICTIONARY_VECTOR);
			}
			Vector expected(LogicalType::DOUBLE), actual(LogicalType::DOUBLE);
			native.ExecuteExpression(input, expected);
			REQUIRE(code->TryProject(input, slots, actual));
			REQUIRE(expected.size() == count);
			REQUIRE(actual.size() == count);
			for (idx_t i = 0; i < count; i++) {
				REQUIRE(expected.GetValue(i) == actual.GetValue(i));
			}
			constexpr idx_t repeats = 128;
			int64_t ns[2] {};
			for (idx_t arm : {0, 1, 1, 0}) {
				auto start = Clock::now();
				for (idx_t i = 0; i < repeats; i++) {
					if (!arm) {
						native.ExecuteExpression(input, expected);
					} else if (!code->TryProject(input, slots, actual)) {
						FAIL("Calibrated dictionary input refused");
					}
				}
				ns[arm] += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
			}
			std::printf("PRODUCT_BATCH,%d,%llu,%llu,%llu,%lld,%lld\n", reverse, (unsigned long long)count,
			            (unsigned long long)layout, (unsigned long long)(count * repeats * 2), (long long)ns[0],
			            (long long)ns[1]);
		}
	}
	std::fflush(stdout);
}

TEST_CASE("Self evolution mixed region layouts", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE mix AS SELECT i a,i+2 b,i+3 c FROM range(65) t(i)"));
	ProjectionObservation::Enable(ctx, 8);
	REQUIRE_NO_FAIL(con.Query("SELECT a+b,b-c FROM mix"));
	auto base = ProjectionObservation::Take(ctx);
	ProjectionObservation::Disable(ctx);
	REQUIRE(base.entries.size() == 1);
	REQUIRE(base.entries[0].pattern.graph);
	auto code = CompileProjection(*base.entries[0].pattern.graph);
	DataChunk input;
	input.Initialize(ctx, {LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::BIGINT});
	input.data[0].Sequence(120, -3, 65);
	Vector child(LogicalType::BIGINT);
	child.Append(Value::BIGINT(2));
	child.Append(Value(LogicalType::BIGINT));
	child.Append(Value::BIGINT(-4));
	SelectionVector ids(65);
	for (idx_t j = 0; j < 65; j++) {
		ids.set_index(j, j % 3);
	}
	input.data[1].Dictionary(child, 3, ids, 65);
	input.data[2].Reference(Value::BIGINT(7), count_t(65));
	input.CheckCardinality(65);
	Vector left(LogicalType::BIGINT), right(LogicalType::BIGINT);
	REQUIRE(code->TryProjectBatch(input, {0, 1, 2}, {}, {left, right}));
	for (int64_t j = 0; j < 65; j++) {
		if (j % 3 == 1) {
			REQUIRE(left.GetValue(j).IsNull());
			REQUIRE(right.GetValue(j).IsNull());
			continue;
		}
		auto b = j % 3 == 0 ? 2 : -4;
		REQUIRE(left.GetValue(j) == Value::BIGINT(120 - 3 * j + b));
		REQUIRE(right.GetValue(j) == Value::BIGINT(b - 7));
	}
	REQUIRE(input.data[0].GetVectorType() == VectorType::SEQUENCE_VECTOR);
	input.data[0].Sequence(INT64_MAX, 1, 65);
	REQUIRE_FALSE(code->TryProjectBatch(input, {0, 1, 2}, {}, {left, right}));
	REQUIRE(left.GetValue(0) == Value::BIGINT(122));
}

TEST_CASE("Self evolution FSST regions", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto path = TestCreatePath("selfevol_compressed_region.db");
	REQUIRE_NO_FAIL(con.Query("ATTACH '" + path + "' AS compressed (STORAGE_VERSION 'v1.1.0')"));
	REQUIRE_NO_FAIL(con.Query("SET force_compression='fsst'"));
	REQUIRE_NO_FAIL(con.Query(
	    "CREATE TABLE compressed.strs AS SELECT (i%3)::VARCHAR||repeat('x',100)||i::VARCHAR s FROM range(4096) t(i)"));
	REQUIRE_NO_FAIL(con.Query("CHECKPOINT compressed"));
	REQUIRE_NO_FAIL(con.Query("SET enable_fsst_vectors=true"));
	auto layout = con.Query("SELECT bool_or(vector_type(s)='FSST_VECTOR') FROM compressed.strs");
	REQUIRE_FALSE(layout->HasError());
	REQUIRE(layout->Fetch()->GetValue(0, 0) == Value::BOOLEAN(true));
	string sql = "SELECT prefix(s,'1x'),s='2' FROM compressed.strs";
	ProjectionObservation::Enable(ctx, 8);
	auto expected = con.Query(sql);
	REQUIRE_FALSE(expected->HasError());
	auto base = ProjectionObservation::Take(ctx);
	REQUIRE(base.entries.size() == 1);
	REQUIRE(base.entries[0].pattern.graph);
	ProjectionExperiment::Enable(ctx, CompileProjection(*base.entries[0].pattern.graph));
	auto actual = con.Query(sql);
	ProjectionExperiment::Disable(ctx);
	auto after = ProjectionObservation::Take(ctx);
	ProjectionObservation::Disable(ctx);
	REQUIRE(after.entries.size() == 1);
	REQUIRE(after.entries[0].specialized_rows == 4096);
	REQUIRE(expected->Equals(*actual));
	REQUIRE_NO_FAIL(con.Query("DETACH compressed"));
	DeleteDatabase(path);
}

#ifdef SELFEVOL_JITLINK_BUDGET
static void CheckPackedGroups(Connection &con, const vector<std::pair<string, string>> &queries,
                              const LogicalType &type = LogicalType::UHUGEINT,
                              std::optional<SuboperatorType> kind = {}) {
	auto &ctx = *con.context;
	shared_ptr<const CompiledProjection> code;
	shared_ptr<JitPageBudget> pages;
#ifdef SELFEVOL_JITLINK_BUDGET
	pages = make_shared_ptr<JitPageBudget>(1 << 20);
#endif
	for (auto &query : queries) {
		auto &sql = query.second;
		INFO(sql);
		ProjectionObservation::Enable(ctx, 100000);
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		auto base = ProjectionObservation::Take(ctx);
		ProjectionObservation::Disable(ctx);
		idx_t rows = 0;
		for (auto &e : base.entries) {
			if (!e.pattern.graph) {
				continue;
			}
			auto &graph = *e.pattern.graph;
			auto &outputs = graph.GetRegion().nodes.back().inputs;
			if (std::none_of(outputs.begin(), outputs.end(), [&](IUId id) {
				    return (type == LogicalType::ANY || graph.Values()[id.index].type == type) &&
				           (!kind || graph.GetRegion().nodes[id.index].kind == *kind);
			    })) {
				continue;
			}
			if (!code) {
				YihuDBFixedWindow build(query.first);
				code = CompileProjection(graph, pages);
				if (pages) {
					build.Built(*pages);
				}
			}
			REQUIRE(code->Graph().Matches(graph));
			rows += e.work.rows;
		}
		std::printf("GROUP_LABEL,%s,%llu\n", query.first.c_str(), (unsigned long long)rows);
		std::fflush(stdout);
		REQUIRE(rows > 0);
		auto enable = [&] {
			ProjectionExperiment::Enable(ctx, code);
		};
		auto disable = [&] {
			ProjectionExperiment::Disable(ctx);
		};
		ProjectionObservation::Enable(ctx, 100000);
		enable();
		auto actual = con.Query(sql);
		disable();
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		auto trace = ProjectionObservation::Take(ctx);
		ProjectionObservation::Disable(ctx);
		idx_t hits = 0;
		for (auto &e : trace.entries) {
			hits += e.specialized_rows;
		}
		REQUIRE(hits == rows);
		if (!query.first.empty()) {
			YihuDBFixedWindow(query.first).Measure(con, sql, enable, disable);
		}
	}
}
TEST_CASE("Self evolution YihuDB projection candidates", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	auto ids = std::getenv("YIHUDB_PROJECT_IDS");
	if (!root || !ids) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto &ctx = *con.context;
	for (auto &id : StringUtil::Split(ids, ',')) {
		INFO(id);
		auto sql = YihuDBQuery(root, id);
		using Clock = std::chrono::steady_clock;
		const bool costs = std::getenv("YIHUDB_PROJECT_COSTS") != nullptr;
		auto start = Clock::now();
		ProjectionObservation::Enable(ctx, 4096);
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		auto observed = ProjectionObservation::Take(ctx);
		ProjectionObservation::Disable(ctx);
		optional_ptr<ObservedProjection> best;
		for (auto &entry : observed.entries) {
			if (entry.pattern.graph && std::getenv("YIHUDB_CONDITIONAL_INPUT")) {
				auto &nodes = entry.pattern.graph->GetRegion().nodes;
				if (std::none_of(nodes.begin(), nodes.end(), [](const auto &node) {
					    return node.kind == SuboperatorType::CASE_WHEN || node.kind == SuboperatorType::TEXT_EQUAL;
				    })) {
					continue;
				}
			}
			if (entry.pattern.graph && (!best || entry.work.rows > best->work.rows ||
			                            (entry.work.rows == best->work.rows &&
			                             entry.pattern.graph->Fingerprint() < best->pattern.graph->Fingerprint()))) {
				best = entry;
			}
		}
		REQUIRE(best);
		auto observed_at = Clock::now();
		auto pages = make_shared_ptr<JitPageBudget>(1 << 20);
		YihuDBFixedWindow window(id);
		auto probe = make_shared_ptr<ProjectionProbe>(CompileProjection(*best->pattern.graph, pages));
		window.Built(*pages);
		std::printf("PROJECT_GRAPH,%s,%llu\n", id.c_str(), (unsigned long long)probe->Graph().Fingerprint());
		auto enable = [&] {
			probe->compiled_rows = probe->rows = probe->blocks = 0;
			ProjectionExperiment::Enable(ctx, probe);
		};
		auto disable = [&] {
			ProjectionExperiment::Disable(ctx);
			std::printf("PROJECTION_WORK,%s,1,%llu,%llu,%llu\n", id.c_str(), (unsigned long long)probe->blocks.load(),
			            (unsigned long long)probe->compiled_rows.load(),
			            (unsigned long long)(probe->rows.load() - probe->compiled_rows.load()));
		};
		enable();
		auto actual = con.Query(sql);
		disable();
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		auto prepared_at = Clock::now();
		auto hits = probe->compiled_rows.load();
		if (hits) {
			window.Measure(con, sql, enable, disable);
			if (costs) {
				REQUIRE(std::getenv("YIHUDB_FIXED_WINDOW"));
				string control = "SELECT i FROM range(3) t(i)";
				REQUIRE_NO_FAIL(con.Query(control));
				YihuDBFixedWindow("control_" + id).Measure(con, control, enable, disable);
				REQUIRE(probe->compiled_rows.load() == 0);
			}
		}
		auto retiring_at = Clock::now();
		probe.reset();
		REQUIRE(pages->reserved == 0);
		if (costs) {
			auto elapsed = [](Clock::time_point before, Clock::time_point after) {
				return (long long)std::chrono::duration_cast<std::chrono::nanoseconds>(after - before).count();
			};
			std::printf("PROJECT_COST,%s,%lld,%lld,%lld,%llu\n", id.c_str(), elapsed(start, observed_at),
			            elapsed(observed_at, prepared_at), elapsed(retiring_at, Clock::now()),
			            (unsigned long long)hits);
		}
		std::fflush(stdout);
	}
}

TEST_CASE("Self evolution YihuDB small projections", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	auto ids = std::getenv("YIHUDB_SMALL_PROJECT_IDS");
	if (!root || !ids) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	for (auto &id : StringUtil::Split(ids, ',')) {
		INFO(id);
		auto sql = YihuDBQuery(root, id);
		if (id == "Q727") {
			CheckPackedGroups(con, {{id + "_pack", sql}}, LogicalType::UINTEGER, SuboperatorType::COMPRESS_TEXT);
			CheckPackedGroups(con, {{id + "_unpack", sql}}, LogicalType::VARCHAR, SuboperatorType::DECOMPRESS_TEXT);
		} else {
			CheckPackedGroups(con, {{id, sql}}, LogicalType::ANY);
		}
	}
}

TEST_CASE("Self evolution masked strings", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query(
	    "CREATE TABLE strings AS SELECT CASE WHEN i%7=0 THEN NULL WHEN i%3=0 THEN 'long status' WHEN i%2=0 THEN 'a' "
	    "ELSE 'b' END k,CASE WHEN i%5=0 THEN NULL ELSE repeat('abc',8)||i END v,NULLIF(i,4) id FROM range(8195) r(i)"));
	CheckPackedGroups(con,
	                  {{"", "SELECT CASE WHEN k='a' THEN v END FROM strings"},
	                   {"", "SELECT CASE WHEN k='b' THEN v END,v FROM strings"},
	                   {"", "SELECT CASE WHEN k='a' THEN id END,id FROM strings"},
	                   {"", "SELECT CASE WHEN k='b' THEN id END FROM strings WHERE id%3<>0"}},
	                  LogicalType::BOOLEAN);
}
TEST_CASE("Self evolution YihuDB masked strings", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	CheckPackedGroups(con, {{"Q716", YihuDBQuery(root, "Q716")}}, LogicalType::BOOLEAN);
}

TEST_CASE("Self evolution grouped wide defaults", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query(
	    "CREATE TABLE src AS SELECT NULLIF(i%31,0)::INTEGER j,NULLIF(i%512,0)::HUGEINT h FROM range(4101) r(i)"));
	CheckPackedGroups(con,
	                  {{"", "SELECT CASE WHEN h IS NULL THEN 0 ELSE h END FROM src"},
	                   {"", "SELECT CASE WHEN h IS NULL THEN -2 ELSE h END FROM src"}},
	                  LogicalType::HUGEINT);
	CheckPackedGroups(con, {{"", "SELECT j::HUGEINT FROM src"}}, LogicalType::HUGEINT);
	CheckPackedGroups(con, {{"", "SELECT h::INTEGER FROM src"}}, LogicalType::INTEGER);
	auto &ctx = *con.context;
	auto sql = "SELECT CASE WHEN h IS NULL THEN 42 ELSE h END FROM src";
	REQUIRE_NO_FAIL(con.Query("UPDATE src SET h='-9223372036854775809'::HUGEINT WHERE j=7"));
	ProjectionObservation::Enable(ctx, 8);
	auto expected = con.Query(sql);
	auto base = ProjectionObservation::Take(ctx);
	REQUIRE(base.entries.size() == 1);
	REQUIRE(base.entries[0].pattern.graph);
	auto code = CompileProjection(*base.entries[0].pattern.graph);
	ProjectionExperiment::Enable(ctx, code);
	auto actual = con.Query(sql);
	ProjectionExperiment::Disable(ctx);
	auto trace = ProjectionObservation::Take(ctx);
	ProjectionObservation::Disable(ctx);
	REQUIRE(expected->Equals(*actual));
	REQUIRE(trace.entries.size() == 1);
	REQUIRE(trace.entries[0].specialized_rows < 4101);
	REQUIRE_NO_FAIL(con.Query("UPDATE src SET h=2147483648 WHERE j=7"));
	ProjectionObservation::Enable(ctx, 8);
	auto bad = con.Query("SELECT h::INTEGER FROM src");
	REQUIRE(bad->HasError());
	ProjectionObservation::Disable(ctx);
	REQUIRE_NO_FAIL(con.Query("UPDATE src SET h=3 WHERE j=7"));
	ProjectionObservation::Enable(ctx, 8);
	REQUIRE_NO_FAIL(con.Query("SELECT h::INTEGER FROM src"));
	auto cast = ProjectionObservation::Take(ctx);
	ProjectionObservation::Disable(ctx);
	REQUIRE(cast.entries.size() == 1);
	REQUIRE(cast.entries[0].pattern.graph);
	REQUIRE_NO_FAIL(con.Query("UPDATE src SET h=2147483648 WHERE j=7"));
	ProjectionExperiment::Enable(ctx, CompileProjection(*cast.entries[0].pattern.graph));
	auto retry = con.Query("SELECT h::INTEGER FROM src");
	ProjectionExperiment::Disable(ctx);
	REQUIRE(retry->HasError());
	REQUIRE(retry->GetError() == bad->GetError());
}

TEST_CASE("Self evolution YihuDB wide defaults", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	CheckPackedGroups(con, {{"Q510", YihuDBQuery(root, "Q510")}}, LogicalType::HUGEINT);
	CheckPackedGroups(con, {{"Q510", YihuDBQuery(root, "Q510")}}, LogicalType::INTEGER);
	CheckPackedGroups(
	    con,
	    {{"Q573", YihuDBQuery(root, "Q573")}, {"Q575", YihuDBQuery(root, "Q575")}, {"Q574", YihuDBQuery(root, "Q574")}},
	    LogicalType::HUGEINT, SuboperatorType::CASE_WHEN);
}

TEST_CASE("Self evolution packed group labels", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE points AS SELECT CASE WHEN i%7=0 THEN NULL ELSE i-1500 END k FROM range(4111) t(i)"));
	CheckPackedGroups(con, {{"", "SELECT CASE WHEN k<0 THEN 'abcdefghijklmn0' WHEN k<100 THEN '中国abc' ELSE 'x' END "
	                             "g,count(*) FROM points GROUP BY g ORDER BY g"},
	                        {"", "SELECT CASE WHEN k<=0 THEN 'abcdefghijklmn1' WHEN k<=300 THEN 'y' ELSE '' END "
	                             "g,count(*) FROM points GROUP BY g ORDER BY g"}});
}
TEST_CASE("Self evolution independent packed output", "[selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE bands AS SELECT i%8 n, CASE WHEN i%13=0 THEN NULL WHEN i%17=0 THEN "
	                          "'NaN'::DOUBLE ELSE i%64 END x FROM range(8195) t(i)"));
	const string key =
	    "CASE WHEN x<1.5 THEN 'short' WHEN x<25.0 THEN 'medium_length' WHEN x<40.25 THEN 'long' ELSE 'other' END";
	const string peer = "CASE WHEN n<2 THEN 'first_label' WHEN n<5 THEN 'second_label' ELSE 'last' END";
	auto graph = ProjectionPrograms::PackedBands(LogicalTypeId::DOUBLE, 3);
	REQUIRE(ProjectionPrograms::Classify(graph) == ProjectionKind::DOUBLE_BANDS);
	shared_ptr<JitPageBudget> pages;
#ifdef SELFEVOL_JITLINK_BUDGET
	pages = make_shared_ptr<JitPageBudget>(1 << 20);
#endif
	auto code = CompileProjection(graph, pages);
	for (auto group : {key, key + "," + peer, peer + "," + key, peer}) {
		auto sql = "SELECT " + group + ",count(*) FROM bands GROUP BY ALL ORDER BY ALL";
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		auto probe = make_shared_ptr<ProjectionProbe>(code);
		ProjectionExperiment::Enable(*con.context, probe);
		auto result = con.Query(sql);
		ProjectionExperiment::Disable(*con.context);
		REQUIRE_FALSE(result->HasError());
		REQUIRE(expected->Equals(*result));
		REQUIRE(probe->compiled_rows == (group == peer ? 0 : 8195));
	}
}

TEST_CASE("Self evolution YihuDB packed groups", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	if (std::getenv("YIHUDB_MIXED_OUTPUTS")) {
		for (string id : {"Q673", "Q686", "Q699"}) {
			CheckPackedGroups(con, {{id, YihuDBQuery(root, id)}});
		}
		return;
	}
	CheckPackedGroups(con, {{"Q597", YihuDBQuery(root, "Q597")}, {"Q668", YihuDBQuery(root, "Q668")}});
	for (string id : {"Q673", "Q686", "Q699", "Q601", "Q684"}) {
		CheckPackedGroups(con, {{id, YihuDBQuery(root, id)}});
	}
}

TEST_CASE("Self evolution YihuDB region reuse", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto &ctx = *con.context;
	bool reverse = std::getenv("YIHUDB_REVERSE") != nullptr;
	auto run = [&](string train, string holdout, SuboperatorType kind) {
		auto read = [&](const string &key) {
			std::ifstream file(string(root) + "/test/queries_full/" + key + ".sql");
			REQUIRE(file.good());
			std::stringstream buf;
			buf << file.rdbuf();
			return buf.str();
		};
		auto sql = read(train);
		REQUIRE_NO_FAIL(con.Query(sql));
		auto begin = Clock::now();
		auto native = con.Query(sql);
		auto baseline = Elapsed(begin);
		REQUIRE_FALSE(native->HasError());
		begin = Clock::now();
		ProjectionObservation::Enable(ctx, 4096);
		auto observed = con.Query(sql);
		auto window = ProjectionObservation::Take(ctx);
		ProjectionObservation::Disable(ctx);
		auto observation = Elapsed(begin) - baseline;
		REQUIRE(native->Equals(*observed));
		std::optional<Program> graph;
		for (auto &entry : window.entries) {
			if (!entry.pattern.graph) {
				continue;
			}
			auto &nodes = entry.pattern.graph->GetRegion().nodes;
			auto &first = nodes[nodes.back().inputs.front().index];
			if (first.kind == kind &&
			    (kind != SuboperatorType::SIGNED_CAST || first.source_type == LogicalTypeId::SMALLINT)) {
				REQUIRE_FALSE(graph);
				graph = entry.pattern.graph;
			}
		}
		REQUIRE(graph);
		auto pages = make_shared_ptr<JitPageBudget>(1 << 20);
		begin = Clock::now();
		auto code = CompileProjection(*graph, pages);
		auto build = Elapsed(begin);
		std::printf("REUSE_BUILD,%s,%lld,%lld,%llu\n", train.c_str(), (long long)observation, (long long)build,
		            (unsigned long long)pages->reserved.load());
		for (auto &id : {train, holdout}) {
			INFO(id);
			auto query = read(id);
			auto expected = con.Query(query);
			REQUIRE_FALSE(expected->HasError());
			ProjectionObservation::Enable(ctx, 4096);
			ProjectionExperiment::Enable(ctx, code);
			auto actual = con.Query(query);
			ProjectionExperiment::Disable(ctx);
			auto trace = ProjectionObservation::Take(ctx);
			ProjectionObservation::Disable(ctx);
			REQUIRE_FALSE(actual->HasError());
			REQUIRE(expected->Equals(*actual));
			idx_t rows = 0;
			for (auto &entry : trace.entries) {
				if (entry.pattern.graph && entry.pattern.graph->Matches(*graph)) {
					REQUIRE(entry.work.rows == entry.specialized_rows);
					rows += entry.specialized_rows;
					std::printf("REUSE_TRACE,%s,%llu,%llu,%llu,%llu\n", id.c_str(), (unsigned long long)rows,
					            (unsigned long long)entry.layouts[0].rows, (unsigned long long)entry.layouts[1].rows,
					            (unsigned long long)entry.specialized_ns);
				}
			}
			REQUIRE(rows > 0);
			std::fflush(stdout);
			for (idx_t pair = 0; pair < 2; pair++) {
				unique_ptr<QueryResult> result[2];
				int64_t us[2];
				for (idx_t pos = 0; pos < 2; pos++) {
					auto arm = pos ^ pair ^ reverse;
					begin = Clock::now();
					if (arm) {
						ProjectionExperiment::Enable(ctx, code);
					}
					result[arm] = con.Query(query);
					if (arm) {
						ProjectionExperiment::Disable(ctx);
					}
					us[arm] = Elapsed(begin);
					REQUIRE_FALSE(result[arm]->HasError());
				}
				REQUIRE(result[0]->Equals(*result[1]));
				std::printf("REUSE_PAIR,%s,%llu,%lld,%lld\n", id.c_str(), (unsigned long long)pair, (long long)us[0],
				            (long long)us[1]);
				std::fflush(stdout);
			}
		}
		begin = Clock::now();
		code.reset();
		REQUIRE(pages->reserved.load() == 0);
		std::printf("REUSE_RELEASE,%s,%lld\n", train.c_str(), (long long)Elapsed(begin));
	};
	run("Q731", "Q732", SuboperatorType::SIGNED_CAST);
	run("Q559", "Q577", SuboperatorType::TEXT_EQUAL);
}
#endif

TEST_CASE("Self evolution dictionary text regions", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE tokens AS SELECT * FROM (VALUES ('cat'),('z'),('a')) t(s)"));
	ProjectionObservation::Enable(ctx, 8);
	for (idx_t j = 0; j < 2; j++) {
		REQUIRE_NO_FAIL(con.Query("SELECT s='cat',prefix(s,'ca') FROM tokens"));
	}
	auto base = ProjectionObservation::Take(ctx);
	REQUIRE_FALSE(NativeHotspots::Rank(base).best);
	ProjectionObservation::Disable(ctx);
	REQUIRE(base.entries.size() == 1);
	REQUIRE(base.entries[0].pattern.graph);
	auto code = CompileProjection(*base.entries[0].pattern.graph);
	DataChunk input;
	input.Initialize(ctx, {LogicalType::VARCHAR});
	Vector dict(LogicalType::VARCHAR);
	dict.Append(Value("cat"));
	dict.Append(Value(LogicalType::VARCHAR));
	dict.Append(Value("carriage"));
	dict.Append(Value("a"));
	SelectionVector sel(65);
	for (idx_t j = 0; j < 65; j++) {
		sel.set_index(j, j % 4);
	}
	input.data[0].Dictionary(dict, 4, sel, 65);
	input.CheckCardinality(65);
	Vector eq(LogicalType::BOOLEAN), starts(LogicalType::BOOLEAN);
	REQUIRE(code->TryProjectBatch(input, {0}, {Value("cat"), Value("ca")}, {eq, starts}));
	REQUIRE(eq.GetVectorType() == VectorType::DICTIONARY_VECTOR);
	sel.set_index(0, 3);
	input.Reset();
	for (idx_t j = 0; j < 65; j++) {
		if (j % 4 == 1) {
			REQUIRE(eq.GetValue(j).IsNull());
			REQUIRE(starts.GetValue(j).IsNull());
		} else {
			REQUIRE(eq.GetValue(j) == Value::BOOLEAN(j % 4 == 0));
			REQUIRE(starts.GetValue(j) == Value::BOOLEAN(j % 2 == 0));
		}
	}
}

TEST_CASE("Self evolution weekday fusion", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE days AS SELECT i, CASE WHEN i%31=0 THEN NULL WHEN i%29=0 THEN DATE 'infinity' WHEN "
	              "i%27=0 THEN DATE '-infinity' ELSE DATE '1550-01-01'+i::INTEGER END d FROM range(292199) t(i)"));
	auto day = ProjectionPrograms::DayOfWeek();
	auto kernel = CompileProjection(day);
	for (string where : {"", " WHERE i%3=0"}) {
		auto sql = "SELECT i,dayofweek(d) FROM days" + where;
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		auto probe = make_shared_ptr<ProjectionProbe>(kernel);
		ProjectionExperiment::Enable(ctx, probe);
		auto actual = con.Query(sql);
		ProjectionExperiment::Disable(ctx);
		REQUIRE(expected->Equals(*actual));
		REQUIRE(probe->compiled_rows == (where.empty() ? 292199 : 97400));
	}
	shared_ptr<const CompiledProjection> fused;
	for (string key : {"1", "4"}) {
		auto sql = "SELECT i,dayofweek(d)>" + key + " FROM days WHERE i%3=0";
		ProjectionObservation::Enable(ctx, 8);
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		auto window = ProjectionObservation::Take(ctx);
		REQUIRE(window.entries.size() == 1);
		auto &graph = window.entries[0].pattern.graph;
		REQUIRE(graph);
		REQUIRE_FALSE(graph->Matches(day));
		if (!fused) {
			fused = CompileProjection(*graph);
		}
		REQUIRE(fused->Graph().Matches(*graph));
		ProjectionExperiment::Enable(ctx, fused);
		auto actual = con.Query(sql);
		ProjectionExperiment::Disable(ctx);
		REQUIRE(expected->Equals(*actual));
		auto trace = ProjectionObservation::Take(ctx);
		ProjectionObservation::Disable(ctx);
		REQUIRE(trace.entries.size() == 1);
		REQUIRE(trace.entries.front().specialized_rows == 97400);
	}
}

TEST_CASE("Self evolution hugeint boundaries", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query(
	    "CREATE TABLE amounts AS SELECT i, CASE WHEN i=0 THEN NULL WHEN i=1 THEN 9223372036854775807::HUGEINT WHEN i=2 "
	    "THEN '-9223372036854775808'::HUGEINT ELSE (i-33)::HUGEINT END x FROM range(4099) t(i)"));
	const string sql = "SELECT i::HUGEINT,x::BIGINT FROM amounts";
	ProjectionObservation::Enable(ctx, 8);
	auto expected = con.Query(sql);
	REQUIRE_FALSE(expected->HasError());
	auto base = ProjectionObservation::Take(ctx);
	REQUIRE(base.entries.size() == 1);
	REQUIRE(base.entries[0].pattern.graph);
	auto code = CompileProjection(*base.entries[0].pattern.graph);
	ProjectionExperiment::Enable(ctx, code);
	auto actual = con.Query(sql);
	ProjectionExperiment::Disable(ctx);
	REQUIRE(expected->Equals(*actual));
	auto trace = ProjectionObservation::Take(ctx);
	ProjectionObservation::Disable(ctx);
	REQUIRE(trace.entries.size() == 1);
	REQUIRE(trace.entries[0].specialized_rows == 4099);
	ProjectionObservation::Enable(ctx, 8);
	auto flat = con.Query("SELECT (i::HUGEINT) FROM amounts");
	auto widen = ProjectionObservation::Take(ctx);
	REQUIRE(widen.entries.size() == 1);
	REQUIRE(widen.entries.front().pattern.graph);
	ProjectionExperiment::Enable(ctx, CompileProjection(*widen.entries.front().pattern.graph));
	auto values = con.Query("SELECT (i::HUGEINT) FROM amounts");
	ProjectionExperiment::Disable(ctx);
	REQUIRE_FALSE(values->HasError());
	REQUIRE(flat->Equals(*values));
	REQUIRE(ProjectionObservation::Take(ctx).entries.at(0).specialized_rows == 4099);
	ProjectionObservation::Disable(ctx);
	REQUIRE_NO_FAIL(con.Query("UPDATE amounts SET x=9223372036854775808::HUGEINT WHERE i=8"));
	auto bad = con.Query(sql);
	REQUIRE(bad->HasError());
	ProjectionExperiment::Enable(ctx, code);
	auto retry = con.Query(sql);
	ProjectionExperiment::Disable(ctx);
	REQUIRE(retry->HasError());
	REQUIRE(bad->GetError() == retry->GetError());
}

TEST_CASE("Self evolution mixed narrow lanes", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE mixed AS SELECT i, CASE WHEN i%2=0 THEN '-9223372036854775808'::HUGEINT "
	                          "ELSE 9223372036854775807::HUGEINT END x FROM range(4101) t(i)"));
	string sql = "SELECT i::INTEGER,x::BIGINT FROM mixed";
	ProjectionObservation::Enable(ctx, 16);
	auto original = con.Query(sql);
	auto base = ProjectionObservation::Take(ctx);
	ProjectionObservation::Disable(ctx);
	REQUIRE_FALSE(original->HasError());
	REQUIRE(base.entries.size() == 1);
	auto code = CompileProjection(*base.entries.at(0).pattern.graph);
	for (auto change : {"", "UPDATE mixed SET x=9223372036854775808::HUGEINT WHERE i=4100",
	                    "UPDATE mixed SET x='-9223372036854775809'::HUGEINT WHERE i=4100",
	                    "UPDATE mixed SET x=NULL WHERE i=4100", "UPDATE mixed SET i=2147483648 WHERE i=5"}) {
		if (*change) {
			REQUIRE_NO_FAIL(con.Query(change));
		}
		auto expected = con.Query(sql);
		ProjectionExperiment::Enable(ctx, code);
		auto actual = con.Query(sql);
		ProjectionExperiment::Disable(ctx);
		if (expected->HasError()) {
			REQUIRE(actual->HasError());
			REQUIRE(expected->GetError() == actual->GetError());
		} else {
			REQUIRE_FALSE(actual->HasError());
			REQUIRE(expected->Equals(*actual));
		}
	}
}

TEST_CASE("Self evolution wide product comparison", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (root) {
		SetupYihuDB(con, root);
	}
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE metrics AS SELECT i, NULLIF(i%99-34,0) x, i%55+1 n, "
	                          "NULLIF(i%71-27,0)::HUGEINT h FROM range(16387) t(i)"));
	auto &ctx = *con.context;
	string training = "SELECT i,x*n>h*3 FROM metrics";
	ProjectionObservation::Enable(ctx, 64);
	REQUIRE_NO_FAIL(con.Query(training));
	auto work = ProjectionObservation::Take(ctx);
	ProjectionObservation::Disable(ctx);
	REQUIRE(work.entries.size() == 1);
	auto &pattern = work.entries[0].pattern;
	REQUIRE(pattern.graph);
	shared_ptr<JitPageBudget> pages;
#ifdef SELFEVOL_JITLINK_BUDGET
	pages = make_shared_ptr<JitPageBudget>(1 << 20);
#endif
	YihuDBFixedWindow build("wide_product");
	auto code = CompileProjection(*pattern.graph, pages);
	if (pages) {
		build.Built(*pages);
	}
	auto check = [&](const string &id, const string &sql, bool decline = false) {
		INFO(id);
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		auto probe = make_shared_ptr<ProjectionProbe>(code);
		ProjectionExperiment::Enable(ctx, probe);
		auto trial = con.Query(sql);
		ProjectionExperiment::Disable(ctx);
		INFO((trial->HasError() ? trial->GetError() : ""));
		REQUIRE_FALSE(trial->HasError());
		REQUIRE(expected->Equals(*trial));
		std::printf("WIDE_PRODUCT,%s,%llu,%llu\n", id.c_str(), (unsigned long long)probe->rows.load(),
		            (unsigned long long)probe->compiled_rows.load());
		std::fflush(stdout);
		REQUIRE(probe->rows > 0);
		if (decline) {
			REQUIRE(probe->compiled_rows < probe->rows);
		} else {
			REQUIRE(probe->compiled_rows == probe->rows);
		}
		if (id == "Q645" || id == "Q646") {
			YihuDBFixedWindow(id).Measure(
			    con, sql, [&] { ProjectionExperiment::Enable(ctx, code); },
			    [&] { ProjectionExperiment::Disable(ctx); });
		}
	};
	check("train", training);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE rhs AS SELECT i%701 k,n,h FROM metrics WHERE i<2400"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE lhs AS SELECT i%701 k,x::INTEGER v FROM metrics"));
	check("join", "SELECT count(*) FROM lhs a JOIN rhs b ON a.k=b.k AND a.v*b.n>3*b.h");
	check("post_match", "SELECT a.i,a.x*b.n>b.h*3 FROM metrics a JOIN rhs b ON a.i%701=b.k ORDER BY 1,2");
	REQUIRE_NO_FAIL(con.Query("INSERT INTO rhs VALUES (2,3,9223372036854775808::HUGEINT)"));
	check("join_fallback", "SELECT count(*) FROM lhs a JOIN rhs b ON a.k=b.k AND a.v*b.n>3*b.h", true);
	REQUIRE_NO_FAIL(con.Query("INSERT INTO metrics VALUES "
	                          "(17000,3,2,9223372036854775808::HUGEINT),(17001,7,9,-9223372036854775807::HUGEINT)"));
	check("outside", training, true);
	for (string values : {"9223372036854775807,2,1", "1,2,170141183460469231731687303715884105727::HUGEINT"}) {
		REQUIRE_NO_FAIL(con.Query("CREATE OR REPLACE TABLE overflowing AS SELECT * FROM metrics LIMIT 0"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO overflowing VALUES (1," + values + ")"));
		string query = "SELECT x*n>h*3 FROM overflowing";
		auto expected = con.Query(query);
		REQUIRE(expected->HasError());
		auto probe = make_shared_ptr<ProjectionProbe>(code);
		ProjectionExperiment::Enable(ctx, probe);
		auto trial = con.Query(query);
		ProjectionExperiment::Disable(ctx);
		REQUIRE(trial->HasError());
		REQUIRE(expected->GetError() == trial->GetError());
		REQUIRE(probe->rows == 1);
		REQUIRE(probe->compiled_rows == 0);
	}
	if (root) {
		for (string id : {"Q645", "Q646"}) {
			check(id, YihuDBQuery(root, id));
		}
	}
}

TEST_CASE("Self evolution YihuDB grouped cast costs", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto &ctx = *con.context;
	bool supplemental = std::getenv("YIHUDB_WIDE_SUPPLEMENT") != nullptr;
	bool reuse = std::getenv("YIHUDB_WIDE_REUSE") != nullptr;
	shared_ptr<const ProjectionKernel> shared_code;
	idx_t hits = 0;
	for (string id : {"Q588", "Q625", "Q709", "Q558", "Q654", "Q526", "Q674", "Q645", "Q522", "Q629", "Q642"}) {
		if (reuse && id != "Q526" && id != "Q629" && id != "Q642") {
			continue;
		}
		if (supplemental != (id == "Q588" || id == "Q625" || id == "Q709")) {
			continue;
		}
		if (std::getenv("YIHUDB_WIDE_FILTER") && id != "Q558" && id != "Q654") {
			continue;
		}
		if (!reuse && std::getenv("YIHUDB_FIXED_WINDOW") && id != "Q526") {
			continue;
		}
		auto sql = YihuDBQuery(root, id);
		auto start = std::chrono::steady_clock::now();
		ProjectionObservation::Enable(ctx, 500000);
		auto actual = con.Query(sql);
		auto work = ProjectionObservation::Take(ctx);
		ProjectionObservation::Disable(ctx);
		INFO((actual->HasError() ? actual->GetError() : ""));
		REQUIRE_FALSE(actual->HasError());
		std::printf(
		    "GROUP_CAST_QUERY,%s,%lld\n", id.c_str(),
		    (long long)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start)
		        .count());
		for (auto &entry : work.entries) {
			if (!entry.pattern.graph) {
				continue;
			}
			auto &graph = *entry.pattern.graph;
			auto &region = graph.GetRegion();
			for (auto &node : region.nodes) {
				if (node.kind != SuboperatorType::BIGINT_TO_HUGEINT &&
				    node.kind != SuboperatorType::HUGEINT_TO_BIGINT) {
					continue;
				}
				if (node.kind == SuboperatorType::HUGEINT_TO_BIGINT && (reuse || entry.work.rows > 100000)) {
					shared_ptr<JitPageBudget> pages;
#ifdef SELFEVOL_JITLINK_BUDGET
					pages = make_shared_ptr<JitPageBudget>(1 << 20);
#endif
					auto code = shared_code;
					if (!code) {
						YihuDBFixedWindow build(id);
						code = CompileProjection(graph, pages);
						if (pages) {
							build.Built(*pages);
						}
						if (reuse) {
							shared_code = code;
						}
					}
					REQUIRE(code->Graph().Matches(graph));
					ProjectionObservation::Enable(ctx, 500000);
					ProjectionExperiment::Enable(ctx, code);
					auto trial = con.Query(sql);
					ProjectionExperiment::Disable(ctx);
					auto trace = ProjectionObservation::Take(ctx);
					ProjectionObservation::Disable(ctx);
					REQUIRE_FALSE(trial->HasError());
					REQUIRE(actual->Equals(*trial));
					YihuDBFixedWindow(id).Measure(
					    con, sql, [&] { ProjectionExperiment::Enable(ctx, code); },
					    [&] { ProjectionExperiment::Disable(ctx); });
					idx_t specialized = 0;
					for (auto &item : trace.entries) {
						if (item.specialized_rows) {
							specialized += item.specialized_rows;
							std::printf("MIXED_TRACE,%s,%llu,%llu,%llu\n", id.c_str(),
							            (unsigned long long)item.specialized_rows,
							            (unsigned long long)item.specialized_ns, (unsigned long long)item.native_ns);
						}
					}
					REQUIRE(specialized == entry.work.rows);
					++hits;
				}
				std::printf("GROUP_CAST,%s,%s,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n", id.c_str(),
				            node.kind == SuboperatorType::BIGINT_TO_HUGEINT ? "wide" : "narrow",
				            (unsigned long long)region.nodes.back().inputs.size(), (unsigned long long)entry.work.rows,
				            (unsigned long long)entry.timed_rows, (unsigned long long)entry.native_ns,
				            (unsigned long long)entry.layouts[0].rows, (unsigned long long)entry.layouts[1].rows,
				            (unsigned long long)entry.work.eligible_rows);
			}
		}
		std::fflush(stdout);
	}
	if (reuse) {
		REQUIRE(hits == 3);
	}
}

TEST_CASE("Self evolution YihuDB hugeint casts", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto &ctx = *con.context;
	auto sql = YihuDBQuery(root, "Q750");
	ProjectionObservation::Enable(ctx, 64);
	REQUIRE_NO_FAIL(con.Query(sql));
	auto base = ProjectionObservation::Take(ctx);
	ProjectionObservation::Disable(ctx);
	idx_t matched = 0;
	for (auto &entry : base.entries) {
		if (!entry.pattern.graph) {
			continue;
		}
		auto &nodes = entry.pattern.graph->GetRegion().nodes;
		auto kind = nodes[nodes.back().inputs.front().index].kind;
		REQUIRE((kind == SuboperatorType::BIGINT_TO_HUGEINT || kind == SuboperatorType::HUGEINT_TO_BIGINT));
		string suffix = kind == SuboperatorType::BIGINT_TO_HUGEINT ? "_wide" : "_narrow";
		shared_ptr<JitPageBudget> pages;
#ifdef SELFEVOL_JITLINK_BUDGET
		pages = make_shared_ptr<JitPageBudget>(1 << 20);
#endif
		YihuDBFixedWindow build("Q750" + suffix);
		auto code = CompileProjection(*entry.pattern.graph, pages);
		if (pages) {
			build.Built(*pages);
		}
		for (string id : {"Q750", "Q511", "Q565", "Q636", "Q647"}) {
			if (id != "Q750" && !std::getenv("YIHUDB_FIXED_WINDOW")) {
				break;
			}
			auto query = YihuDBQuery(root, id);
			auto expected = con.Query(query);
			REQUIRE_FALSE(expected->HasError());
			ProjectionObservation::Enable(ctx, 64);
			auto enable = [&] {
				ProjectionExperiment::Enable(ctx, code);
			};
			enable();
			auto actual = con.Query(query);
			ProjectionExperiment::Disable(ctx);
			REQUIRE_FALSE(actual->HasError());
			REQUIRE(expected->Equals(*actual));
			auto trace = ProjectionObservation::Take(ctx);
			ProjectionObservation::Disable(ctx);
			idx_t rows = 0;
			for (auto &hit : trace.entries) {
				rows += hit.specialized_rows;
			}
			std::printf("CAST_ROWS,%s,%llu\n", (id + suffix).c_str(), (unsigned long long)rows);
			if (!rows) {
				REQUIRE(expected->RowCount() == 0);
				continue;
			}
			YihuDBFixedWindow(id + suffix).Measure(con, query, enable, [&] { ProjectionExperiment::Disable(ctx); });
		}
		matched++;
	}
	REQUIRE(matched == 2);
}

TEST_CASE("Self evolution compressed values", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	using K = SuboperatorType;
	for (LogicalType type : {LogicalType::UINTEGER, LogicalType::UBIGINT}) {
		ProgramBuilder b;
		auto input = b.LoadColumn(0, LogicalType::VARCHAR);
		auto pack = b.Append({K::COMPRESS_TEXT, {input}, 0, ExpressionType::INVALID, type.id()});
		auto unpack = b.Append({K::DECOMPRESS_TEXT, {pack}});
		b.Append({K::EMIT_VALUES, {pack, unpack}});
		auto program = std::move(b).FinishProjection();
		REQUIRE(program);
		auto code = CompileProjection(*program);
		Vector keys(type), text(LogicalType::VARCHAR);
		DataChunk data;
		data.Initialize(ctx, {LogicalType::VARCHAR});
		auto &column = data.data[0];
		column.Append(Value("abc"));
		column.Append(Value(""));
		column.Append(Value(LogicalType::VARCHAR));
		column.Append(Value("字"));
		column.Append(Value(string("a\0c", 3)));
		data.CheckCardinality(5);
		REQUIRE(code->TryProjectBatch(data, {0}, {}, {keys, text}));
		auto key = keys.GetValue(0).GetValue<uint64_t>();
		REQUIRE(key == (type == LogicalType::UINTEGER ? 0x61626303ULL : 0x6162630000000003ULL));
		for (idx_t i = 0; i < 5; i++) {
			REQUIRE(Value::NotDistinctFrom(column.GetValue(i), text.GetValue(i)));
		}
		column.Append(Value("abcdefgh"));
		data.CheckCardinality(6);
		REQUIRE_FALSE(code->TryProjectBatch(data, {0}, {}, {keys, text}));
		REQUIRE(keys.size() == 5);
	}
	for (bool wide : {true, false}) {
		ProgramBuilder b;
		auto source = b.LoadColumn(0, LogicalType::BIGINT);
		auto base = b.LoadConstant(0, LogicalType::BIGINT);
		auto small = b.Append({K::COMPRESS_INTEGER,
		                       {source, base},
		                       0,
		                       ExpressionType::INVALID,
		                       wide ? LogicalTypeId::USMALLINT : LogicalTypeId::INVALID});
		auto large = b.Append({K::DECOMPRESS_INTEGER, {small, base}});
		b.Append({K::EMIT_VALUES, {small, large}});
		auto code = CompileProjection(std::move(b).FinishProjection().value());
		DataChunk data;
		data.Initialize(ctx, {LogicalType::BIGINT});
		data.data[0].Append(Value::BIGINT(-100));
		auto last = Value::BIGINT(wide ? 65435 : 155);
		data.data[0].Append(last);
		data.CheckCardinality(2);
		Vector packed(wide ? LogicalType::USMALLINT : LogicalType::UTINYINT), restored(LogicalType::BIGINT);
		REQUIRE(code->TryProjectBatch(data, {0}, {Value::BIGINT(-100)}, {packed, restored}));
		REQUIRE(restored.GetValue(1) == last);
		REQUIRE(packed.GetValue(1) == (wide ? Value::USMALLINT(65535) : Value::UTINYINT(255)));
		for (int64_t offset : {-101, -99}) {
			REQUIRE_FALSE(code->TryProjectBatch(data, {0}, {Value::BIGINT(offset)}, {packed, restored}));
			REQUIRE(restored.GetValue(1) == last);
		}
	}
}

TEST_CASE("Self evolution singleton metadata", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE items AS SELECT i FROM range(2500) t(i)"));
	string sql = "SELECT count(*) FROM items";
	ProjectionObservation::Enable(ctx, 32);
	REQUIRE_NO_FAIL(con.Query(sql));
	auto observed = ProjectionObservation::Take(ctx);
	ProjectionObservation::Disable(ctx);
	REQUIRE(observed.entries.size() == 1);
	REQUIRE(observed.entries[0].pattern.graph);
	auto probe = make_shared_ptr<ProjectionProbe>(CompileProjection(*observed.entries[0].pattern.graph));
	auto check = [&](const string &query, idx_t hits) {
		INFO(query);
		auto expected = con.Query(query);
		REQUIRE_FALSE(expected->HasError());
		probe->compiled_rows = 0;
		ProjectionExperiment::Enable(ctx, probe);
		auto actual = con.Query(query);
		ProjectionExperiment::Disable(ctx);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		REQUIRE(probe->compiled_rows.load() == hits);
	};
	check(sql, 1);
	REQUIRE_NO_FAIL(con.Query("INSERT INTO items VALUES(5000)"));
	check(sql, 1);
	check("SELECT * FROM (VALUES (1::BIGINT),(2::BIGINT)) t(i)", 0);
	check("SELECT * FROM (VALUES ('long string')) t(i)", 0);
	check("SELECT * FROM items WHERE false", 0);
}

#ifdef SELFEVOL_JITLINK_BUDGET
TEST_CASE("Self evolution YihuDB grouped calendar windows", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db), peer(db);
	SetupYihuDB(con, root);
	shared_ptr<const ProjectionKernel> code;
	auto pages = make_shared_ptr<JitPageBudget>(1 << 20);
	for (string key : {"Q609", "Q610"}) {
		auto &connection = code ? peer : con;
		REQUIRE_NO_FAIL(connection.Query("SET threads=1"));
		REQUIRE_NO_FAIL(connection.Query("SET debug_enable_cbo=false"));
		auto &ctx = *connection.context;
		auto sql = YihuDBQuery(root, key);
		ProjectionObservation::Enable(ctx, 500000);
		auto expected = connection.Query(sql);
		auto base = ProjectionObservation::Take(ctx);
		ProjectionObservation::Disable(ctx);
		REQUIRE_FALSE(expected->HasError());
		idx_t matched = 0;
		for (auto &entry : base.entries) {
			if (!entry.pattern.graph) {
				continue;
			}
			auto &graph = *entry.pattern.graph;
			bool year = false, month = false;
			for (auto &node : graph.GetRegion().nodes) {
				year |= node.kind == SuboperatorType::DATE_YEAR;
				month |= node.kind == SuboperatorType::DATE_MONTH;
			}
			if (!year || !month) {
				continue;
			}
			matched += entry.work.rows;
			if (!code) {
				code = CompileProjection(graph, pages);
			}
			REQUIRE(code->Graph().Matches(graph));
		}
		REQUIRE(matched == 100000000);
		ProjectionObservation::Enable(ctx, 500000);
		ProjectionExperiment::Enable(ctx, code);
		auto actual = connection.Query(sql);
		ProjectionExperiment::Disable(ctx);
		auto trace = ProjectionObservation::Take(ctx);
		ProjectionObservation::Disable(ctx);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		idx_t rows = 0;
		for (auto &hit : trace.entries) {
			rows += hit.specialized_rows;
		}
		std::printf("CALENDAR_ROWS,%s,%llu\n", key.c_str(), (unsigned long long)rows);
		REQUIRE(rows == matched);
	}
	code.reset();
	REQUIRE(pages->reserved == 0);
}
TEST_CASE("Self evolution string literal version reuse", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection origin(db), peer(db);
	REQUIRE_NO_FAIL(origin.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(peer.Query("SET debug_enable_cbo=false"));
	auto &ctx = *origin.context;
	for (bool wide : {false, true}) {
		const string prefix = wide ? "SELECT 1,2,3,4,5,6,7,8,9,10,11,12,13," : "SELECT ";
		ProjectionObservation::Enable(ctx, 8);
		REQUIRE_NO_FAIL(origin.Query(prefix + " 'abcdefg-long-original-1','abcdefg-long-original-2',1::BIGINT"));
		auto observed = ProjectionObservation::Take(ctx);
		ProjectionObservation::Disable(ctx);
		REQUIRE(observed.entries.size() == 1);
		REQUIRE(observed.entries.front().pattern.graph);
		auto pages = make_shared_ptr<JitPageBudget>(1 << 20);
		auto run = [&](Connection &con, const string &sql, idx_t expected) {
			auto native = con.Query(prefix + sql);
			REQUIRE_FALSE(native->HasError());
			auto probe =
			    make_shared_ptr<ProjectionProbe>(CompileProjection(*observed.entries.front().pattern.graph, pages));
			ProjectionExperiment::Enable(*con.context, probe);
			auto actual = con.Query(prefix + sql);
			ProjectionExperiment::Disable(*con.context);
			REQUIRE_FALSE(actual->HasError());
			REQUIRE(probe->compiled_rows.load() == expected);
			probe.reset();
			REQUIRE(native->Equals(*actual));
		};
		auto batch = JitPageBudget::BeginBatch(pages);
		run(peer, "'abcdefg-long-peer-2', 'abcdefg-long-peer-1', 55::BIGINT", 1);
		run(origin, "repeat('b',64),NULL::VARCHAR,-19::BIGINT", 1);
		run(peer, "'abcdefg-long-peer-2',repeat('a',65),1::BIGINT", 0);
		run(origin, "'one','two',1::INTEGER", 0);
		REQUIRE(pages->compilations == 1);
		REQUIRE(pages->image_hits == 3);
		if (wide) {
			run(peer, "'a','b',1::BIGINT,17", 0);
			REQUIRE(pages->image_hits == 4);
		}
		batch.reset();
		REQUIRE(pages->reserved == 0);
		run(peer, "repeat('b',36),'changed',999::BIGINT", 1);
		REQUIRE(pages->compilations == 2);
		REQUIRE(pages->reserved == 0);
	}
}
#endif

TEST_CASE("Self evolution short literal projection", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	for (string sql : {"SELECT 'abcdefg', NULL::VARCHAR, '', '中文', 42::BIGINT", "SELECT 'a', 'z', 'a'",
	                   "SELECT 1,2,3,4,5,6,7,8,9,10,11,12,13,NULL::DOUBLE,'中文',TIMESTAMP '2020-01-01'",
	                   "SELECT 'abcdefghijklmno', 'abcdefghijklmnp',NULL::VARCHAR,repeat('x',64)"}) {
		ProjectionObservation::Enable(ctx, 32);
		auto native = con.Query(sql);
		REQUIRE_FALSE(native->HasError());
		auto observed = ProjectionObservation::Take(ctx);
		REQUIRE(observed.entries.size() == 1);
		REQUIRE(observed.entries[0].pattern.graph);
		auto code = CompileProjection(*observed.entries[0].pattern.graph);
		ProjectionExperiment::Enable(ctx, code);
		auto actual = con.Query(sql);
		ProjectionExperiment::Disable(ctx);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(native->Equals(*actual));
		auto trace = ProjectionObservation::Take(ctx);
		ProjectionObservation::Disable(ctx);
		REQUIRE(trace.entries.at(0).specialized_rows == 1);
	}
}

TEST_CASE("Self evolution date parts and constants", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE dates AS SELECT i, CASE WHEN i=0 THEN DATE '-infinity' WHEN i=1 THEN DATE 'infinity' "
	              "WHEN i=2 THEN NULL ELSE DATE '0001-01-01'+(i-73049)::INTEGER END d FROM range(146103) t(i)"));
	REQUIRE_NO_FAIL(con.Query(
	    "INSERT INTO dates VALUES(146103,DATE '2000-02-29'),(146104,DATE '1900-03-01'),(146105,DATE '1970-01-01')"));
	for (string sql : {"SELECT i,year(d),month(d),day(d),'label',42 FROM dates",
	                   "SELECT CASE WHEN (i>5 AND i<30) OR d IS NULL THEN i+1 ELSE i-1 END, i=5 FROM dates"}) {
		INFO(sql);
		ProjectionObservation::Enable(ctx, 32);
		auto native = con.Query(sql);
		REQUIRE_FALSE(native->HasError());
		auto observed = ProjectionObservation::Take(ctx);
		REQUIRE(observed.entries.size() == 1);
		REQUIRE(observed.entries[0].pattern.graph);
		auto &graph = *observed.entries[0].pattern.graph;
		if (sql.find("CASE") != string::npos) {
			REQUIRE(graph.GetRegion().constant_count == 3);
		}
		auto code = CompileProjection(graph);
		ProjectionExperiment::Enable(ctx, code);
		auto actual = con.Query(sql);
		ProjectionExperiment::Disable(ctx);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(native->Equals(*actual));
		auto trace = ProjectionObservation::Take(ctx);
		ProjectionObservation::Disable(ctx);
		REQUIRE(trace.entries.at(0).specialized_rows == 146106);
	}
}

TEST_CASE("Self evolution YihuDB compressed groups", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	for (string id : {"Q555", "Q700", "Q727"}) {
		INFO(id);
		auto sql = YihuDBQuery(root, id);
		ProjectionObservation::Enable(ctx, 4096);
		REQUIRE_NO_FAIL(con.Query(sql));
		auto observed = ProjectionObservation::Take(ctx);
		ProjectionObservation::Disable(ctx);
		idx_t hits = 0;
		for (auto &entry : observed.entries) {
			if (!entry.pattern.graph) {
				continue;
			}
			auto &graph = *entry.pattern.graph;
			bool compressed = false;
			for (auto &node : graph.GetRegion().nodes) {
				using K = SuboperatorType;
				compressed |= node.kind == K::COMPRESS_INTEGER || node.kind == K::DECOMPRESS_INTEGER ||
				              node.kind == K::COMPRESS_TEXT || node.kind == K::DECOMPRESS_TEXT;
			}
			if (!compressed) {
				continue;
			}
			auto expected = con.Query(sql);
			REQUIRE_FALSE(expected->HasError());
			auto code = CompileProjection(graph);
			ProjectionObservation::Enable(ctx, 4096);
			ProjectionExperiment::Enable(ctx, code);
			auto actual = con.Query(sql);
			ProjectionExperiment::Disable(ctx);
			REQUIRE_FALSE(actual->HasError());
			REQUIRE(expected->Equals(*actual));
			auto trace = ProjectionObservation::Take(ctx);
			ProjectionObservation::Disable(ctx);
			idx_t rows = 0;
			for (auto &item : trace.entries) {
				rows += item.specialized_rows;
			}
			REQUIRE(rows > 0);
			std::printf("COMPRESSED,%s,%llu\n", id.c_str(), (unsigned long long)rows);
			hits++;
		}
		REQUIRE(hits >= 2);
	}
}

TEST_CASE("Self evolution string bytes and sign", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE symbols AS SELECT (i-1000) v, CASE WHEN i%7=0 THEN NULL WHEN i%2=0 THEN "
	                          "'字' ELSE 'xyz1234' END s FROM range(4096) t(i)"));
	string sql = "SELECT sign(v),strlen(s) FROM symbols";
	ProjectionObservation::Enable(ctx, 8);
	auto expected = con.Query(sql);
	REQUIRE_FALSE(expected->HasError());
	auto base = ProjectionObservation::Take(ctx);
	REQUIRE(base.entries.size() == 1);
	REQUIRE(base.entries.at(0).pattern.graph);
	auto code = CompileProjection(*base.entries.at(0).pattern.graph);
	ProjectionExperiment::Enable(ctx, code);
	auto actual = con.Query(sql);
	ProjectionExperiment::Disable(ctx);
	REQUIRE(expected->Equals(*actual));
	auto trace = ProjectionObservation::Take(ctx);
	ProjectionObservation::Disable(ctx);
	REQUIRE(trace.entries.at(0).specialized_rows == 4096);
	REQUIRE_NO_FAIL(con.Query("INSERT INTO symbols VALUES (NULL,'a longer value')"));
	expected = con.Query(sql);
	ProjectionExperiment::Enable(ctx, code);
	actual = con.Query(sql);
	ProjectionExperiment::Disable(ctx);
	REQUIRE(expected->Equals(*actual));
}
