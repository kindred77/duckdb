#include "catch.hpp"
#include "duckdb/selfevol/compiler/compiled_projection.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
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
	explicit ProjectionProbe(shared_ptr<const ProjectionKernel> code_p) : code(std::move(code_p)) {
	}
	const Program &Graph() const override {
		return code->Graph();
	}
	bool TryProject(const DataChunk &input, const vector<idx_t> &slots, Vector &result) const override {
		++blocks;
		rows += input.size();
		bool success = code->TryProject(input, slots, result);
		if (success) {
			++compiled;
			compiled_rows += input.size();
		} else {
			left = int(input.data[slots[0]].GetVectorType());
			right = int(input.data[slots[1]].GetVectorType());
		}
		return success;
	}
	shared_ptr<const ProjectionKernel> code;
	mutable std::atomic<idx_t> blocks {0}, compiled {0}, rows {0}, compiled_rows {0};
	mutable std::atomic<int> left {-1}, right {-1};
};
} // namespace

TEST_CASE("Self evolution projection values", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto code = CompileProjection(ProjectionExperiment::Product());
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
	REQUIRE_FALSE(code->TryProject(input, {0, 1}, result));
	input.data[0].Flatten();
	Vector constant(Value::DOUBLE(1), count_t(input.size()));
	input.data[1].Reference(constant);
	REQUIRE_FALSE(code->TryProject(input, {0, 1}, result));
	REQUIRE(result.size() == 65);
}

TEST_CASE("Self evolution projection SQL", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=4"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t AS SELECT i AS id,CASE WHEN i%13=0 THEN NULL ELSE i-10001 END AS a,CASE "
	                          "WHEN i%17=0 THEN NULL ELSE i::DOUBLE/7 END AS b FROM range(20001) t(i)"));
	auto code = CompileProjection(ProjectionExperiment::Product());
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
                              const string &sql) {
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

TEST_CASE("Self evolution memory projection", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE products AS SELECT i-2000000 AS a, (i%43)::DOUBLE/8 AS b, "
	                          "CASE WHEN i%19=0 THEN NULL ELSE (i%43)::DOUBLE/8 END AS c FROM range(4000000) t(i)"));
	auto code = CompileProjection(ProjectionExperiment::Product());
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
	auto code = CompileProjection(ProjectionExperiment::Product());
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
