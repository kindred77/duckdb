#include "duckdb/selfevol/discovery/native_hotspots.hpp"
#include "duckdb/selfevol/program/projection_program.hpp"
#include "catch.hpp"
#include "duckdb/selfevol/runtime/projection_experiment.hpp"
#include "test_helpers.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/selfevol/kernel/input/month_input.hpp"
#include "yihudb_fixture.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include "duckdb/selfevol/feedback/projection_observation.hpp"

using namespace duckdb;
using namespace duckdb::selfevol;

TEST_CASE("Self evolution projection with pass through columns", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	string columns;
	for (idx_t i = 0; i < ProjectionPattern::MAX_OUTPUTS; i++) {
		columns += "i+" + to_string(i) + " c" + to_string(i) + ",";
	}
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE wide AS SELECT " + columns + "i::DOUBLE k FROM range(4097) t(i)"));
	auto &ctx = *con.context;
	for (idx_t count : {ProjectionPattern::MAX_OUTPUTS - 1, ProjectionPattern::MAX_OUTPUTS}) {
		string sql = "SELECT ";
		for (idx_t i = 0; i < count; i++) {
			sql += "c" + to_string(i) + ",";
		}
		sql += "c0*k FROM wide";
		ProjectionObservation::Enable(ctx, 8);
		for (idx_t i = 0; i < 2; i++) {
			REQUIRE_NO_FAIL(con.Query(sql));
		}
		auto observed = ProjectionObservation::Take(ctx);
		ProjectionObservation::Disable(ctx);
		REQUIRE(observed.entries.size() == 1);
		auto &entry = observed.entries.front();
		REQUIRE(entry.pattern.count == ProjectionPattern::MAX_OUTPUTS);
		REQUIRE(entry.pattern.truncated == (count == ProjectionPattern::MAX_OUTPUTS));
		REQUIRE(entry.pattern.graph);
		REQUIRE(entry.work.eligible_rows == 8194);
		if (entry.pattern.truncated) {
			REQUIRE_FALSE(NativeHotspots::Rank(observed).best);
		}
	}
}

TEST_CASE("Self evolution calibrated projection ranking", "[.][selfevol]") {
	ProjectionWindow window;
	ProjectionWork work;
	work.work.Add(128, 128, true, 100);
	ProjectionPattern pattern;
	ProgramBuilder b;
	auto input = b.LoadColumn(0, LogicalTypeId::BIGINT);
	auto cast = b.Append({SuboperatorType::CHECKED_INT32_CAST, {input}});
	b.Append({SuboperatorType::EMIT_VALUES, {cast}});
	pattern.graph = std::move(b).FinishProjection();
	REQUIRE(pattern.graph);
	pattern.computation = static_cast<uint8_t>(ProjectionKind::MONTH);
	window.Merge(pattern, work, true);
	window.Merge(pattern, work, true);
	REQUIRE_FALSE(NativeHotspots::Rank(window).best);
	pattern.graph = ProjectionPrograms::Quarter();
	pattern.computation = static_cast<uint8_t>(ProjectionKind::REGION);
	work.work.eligible_ns = 10;
	window.Merge(pattern, work, true);
	window.Merge(pattern, work, true);
	REQUIRE(NativeHotspots::Rank(window).best == &window.entries.back());
}

TEST_CASE("Self evolution projection observation", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db), peer(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=4"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE projection_inputs AS SELECT i::BIGINT a, "
	                          "NULLIF((i%19)::DOUBLE, 0) b FROM range(100000) t(i)"));
	const string sql = "SELECT sum(a::DOUBLE*b) FROM projection_inputs";
	REQUIRE_NO_FAIL(con.Query(sql));
	REQUIRE(ProjectionObservation::Take(ctx).entries.empty());
	ProjectionObservation::Enable(ctx, 3);
	ProjectionObservation::Enable(ctx, 3);
	REQUIRE_THROWS(ProjectionObservation::Enable(ctx, 4));
	REQUIRE_NO_FAIL(peer.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(peer.Query(sql));
	REQUIRE(ProjectionObservation::Take(ctx).entries.empty());
	DuckDB isolated_db(nullptr);
	Connection isolated(isolated_db);
	REQUIRE(ProjectionObservation::Take(*isolated.context).entries.empty());
	REQUIRE_NO_FAIL(con.Query(sql));
	REQUIRE_NO_FAIL(con.Query(sql));
	auto window = ProjectionObservation::Take(*peer.context);
	REQUIRE(window.entries.size() == 1);
	auto &entry = window.entries[0];
	REQUIRE(entry.work.executions == 2);
	REQUIRE(entry.work.rows == 200000);
	REQUIRE(entry.work.eligible_rows == 200000);
	REQUIRE(entry.timed_blocks == 6);
	REQUIRE(entry.native_ns > 0);
	REQUIRE(entry.work.eligible_ns == entry.native_ns);
	REQUIRE(NativeHotspots::Rank(window).best == &entry);
	REQUIRE(entry.specialized_rows == 0);
	REQUIRE(entry.pattern.computation == 1);
	REQUIRE(entry.layouts[0].rows == 200000);
	REQUIRE(entry.layouts[0].native_ns == entry.native_ns);
	REQUIRE(entry.layouts[0].eligible_native_ns == entry.work.eligible_ns);
	REQUIRE(entry.layouts[0].eligible_native_rows == entry.timed_rows);
	REQUIRE(entry.layouts[0].eligible_native_rows < entry.work.eligible_rows);
	REQUIRE(entry.refusal_rows[static_cast<idx_t>(ProjectionRefusal::NONE)] == 200000);
	REQUIRE(ProjectionObservation::Take(ctx).entries.empty());
	auto failed = con.Query("SELECT error(sum(a::DOUBLE*b)::VARCHAR) FROM projection_inputs");
	REQUIRE(failed->HasError());
	REQUIRE(ProjectionObservation::Take(ctx).entries.empty());
	auto cancelled = con.Submit("SELECT a*b FROM projection_inputs");
	con.Interrupt();
	cancelled->Complete();
	REQUIRE(cancelled->HasError());
	REQUIRE(ProjectionObservation::Take(ctx).entries.empty());
	REQUIRE_NO_FAIL(con.Query("PREPARE projection_stmt AS " + sql));
	REQUIRE_NO_FAIL(con.Query("EXECUTE projection_stmt"));
	REQUIRE_NO_FAIL(con.Query("EXECUTE projection_stmt"));
	auto prepared = ProjectionObservation::Take(ctx);
	REQUIRE(prepared.entries.size() == 1);
	REQUIRE(prepared.entries[0].work.executions == 2);
	REQUIRE(prepared.entries[0].work.rows == 200000);
	REQUIRE_NO_FAIL(con.Query("DEALLOCATE projection_stmt"));
	ProjectionObservation::Disable(ctx);
	ProjectionObservation::Enable(ctx, 0);
	REQUIRE_NO_FAIL(con.Query(sql));
	auto counts = ProjectionObservation::Take(ctx);
	REQUIRE(counts.entries.size() == 1);
	REQUIRE(counts.entries[0].work.rows == 100000);
	REQUIRE(counts.entries[0].timed_blocks == 0);
	REQUIRE(counts.entries[0].native_ns == 0);
	REQUIRE_FALSE(NativeHotspots::Rank(counts).best);
	ProjectionObservation::Disable(ctx);
}

TEST_CASE("Self evolution projection unsupported and date observation", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE date_observed AS SELECT i a, (i%19)::DOUBLE b, "
	                          "DATE '1969-01-01'+(i%1000)::INTEGER d FROM range(20000) t(i)"));
	ProjectionObservation::Enable(*con.context, 64);
	REQUIRE_NO_FAIL(con.Query("SELECT sum(sin(b)) FROM date_observed"));
	auto unknown = ProjectionObservation::Take(*con.context);
	REQUIRE(unknown.entries.size() == 1);
	REQUIRE(unknown.entries[0].pattern.computation == 0);
	REQUIRE(unknown.entries[0].work.rows == 20000);
	REQUIRE(unknown.entries[0].work.eligible_rows == 0);
	REQUIRE(unknown.entries[0].layouts[0].eligible_native_ns == 0);
	REQUIRE(unknown.entries[0].layouts[0].eligible_native_rows == 0);
	REQUIRE(unknown.entries[0].refusal_rows[static_cast<idx_t>(ProjectionRefusal::SEMANTICS)] == 20000);
	REQUIRE_NO_FAIL(con.Query("SELECT min(date_trunc('month',d)) FROM date_observed"));
	auto dates = ProjectionObservation::Take(*con.context);
	REQUIRE(dates.entries.size() == 1);
	REQUIRE(dates.entries[0].pattern.computation == 2);
	REQUIRE(dates.entries[0].work.rows == 20000);
	REQUIRE(dates.entries[0].work.eligible_rows == 20000);
	for (string sql : {"SELECT a,a*b,b FROM date_observed", "SELECT a*b,b+1 FROM date_observed"}) {
		REQUIRE_NO_FAIL(con.Query(sql));
		auto multi = ProjectionObservation::Take(*con.context);
		REQUIRE(multi.entries.size() == 1);
		auto &entry = multi.entries.front();
		REQUIRE(entry.work.rows == 20000);
		REQUIRE(entry.work.eligible_rows == 20000);
	}
	ProjectionObservation::Disable(*con.context);
}

TEST_CASE("Self evolution projection window bounds", "[.][selfevol]") {
	ProjectionWindow window;
	ProjectionWork work;
	work.work.Add(7, 7, false, 0);
	work.layouts[2].rows = 7;
	work.layouts[2].blocks = 1;
	work.refusal_rows[static_cast<idx_t>(ProjectionRefusal::SEMANTICS)] = 7;
	for (idx_t i = 0; i < ProjectionWindow::CAPACITY + 2; i++) {
		ProjectionPattern pattern;
		pattern.count = 1;
		pattern.outputs[0].count = 1;
		pattern.outputs[0].nodes[0].slot = static_cast<uint8_t>(i);
		window.Merge(pattern, work, false);
	}
	REQUIRE(window.entries.size() == ProjectionWindow::CAPACITY);
	REQUIRE(window.entries[0].work.executions == 0);
	REQUIRE(window.overflow.work.rows == 14);
	REQUIRE(window.overflow.work.executions == 0);
	REQUIRE(window.overflow.layouts[2].rows == 14);
}

namespace {
class ObservedProduct final : public ProjectionKernel {
public:
	ObservedProduct() : graph(ProjectionPrograms::Product()) {
	}
	const Program &Graph() const override {
		return graph;
	}
	bool TryProject(const DataChunk &input, const vector<idx_t> &slots, Vector &result) const override {
		auto left = input.data[slots[0]].Values<int64_t>();
		auto right = input.data[slots[1]].Values<double>();
		auto writer = FlatVector::Writer<double>(result, input.size());
		for (idx_t i = 0; i < input.size(); i++) {
			if (!left[i].IsValid() || !right[i].IsValid()) {
				writer.WriteNull();
			} else {
				writer.WriteValue(static_cast<double>(left[i].GetValue()) * right[i].GetValue());
			}
		}
		return true;
	}
	Program graph;
};
} // namespace

TEST_CASE("Self evolution projection execution accounting", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE accounting AS SELECT i a, NULLIF((i%7)::DOUBLE,0) b FROM range(10000) t(i)"));
	const string sql = "SELECT sum(a::DOUBLE*b) FROM accounting";
	auto expected = con.Query(sql);
	REQUIRE_FALSE(expected->HasError());
	ProjectionObservation::Enable(ctx, 64);
	ProjectionExperiment::Enable(ctx, make_shared_ptr<ObservedProduct>());
	auto actual = con.Query(sql);
	REQUIRE_FALSE(actual->HasError());
	REQUIRE(expected->Equals(*actual));
	auto window = ProjectionObservation::Take(ctx);
	REQUIRE(window.entries.size() == 1);
	REQUIRE(window.entries[0].specialized_rows == 10000);
	REQUIRE(window.entries[0].specialized_ns > 0);
	REQUIRE(window.entries[0].native_ns == 0);
	REQUIRE(window.entries[0].work.eligible_ns == 0);
	REQUIRE(window.entries[0].layouts[0].eligible_native_rows == 0);
	REQUIRE_FALSE(NativeHotspots::Rank(window).best);
	ProjectionExperiment::Disable(ctx);
	ProjectionObservation::Disable(ctx);
}

TEST_CASE("Self evolution YihuDB projection observation", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	for (string id : {"Q77", "Q78", "Q545"}) {
		// Keep the floating-point SUM reduction order identical in both arms.
		REQUIRE_NO_FAIL(con.Query(id == "Q78" ? "SET threads=1" : "SET threads=4"));
		INFO(id);
		std::ifstream file(string(root) + "/test/queries_full/" + id + ".sql");
		REQUIRE(file.good());
		std::stringstream text;
		text << file.rdbuf();
		auto expected = con.Query(text.str());
		REQUIRE_FALSE(expected->HasError());
		ProjectionObservation::Enable(*con.context, 64);
		auto actual = con.Query(text.str());
		ProjectionObservation::Disable(*con.context);
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(expected->Equals(*actual));
		auto window = ProjectionObservation::Take(*con.context);
		const auto target = id == "Q545" ? ProjectionKind::MONTH : ProjectionKind::PRODUCT;
		idx_t target_rows = 0;
		idx_t timed_blocks = 0;
		for (auto &entry : window.entries) {
			timed_blocks += entry.timed_blocks;
			REQUIRE(entry.specialized_rows == 0);
			if (entry.pattern.computation) {
				// Other operators in the same plan may also have recognized scalar regions.
				REQUIRE(entry.pattern.graph);
				auto kind = ProjectionPrograms::Classify(*entry.pattern.graph);
				REQUIRE(entry.pattern.computation == static_cast<uint8_t>(kind));
				REQUIRE(entry.work.eligible_rows <= entry.work.rows);
				if (kind == target) {
					target_rows += entry.work.rows;
					REQUIRE(entry.work.eligible_rows == entry.work.rows);
					REQUIRE(entry.timed_rows > 0);
				}
				for (idx_t i = 0; i < entry.layouts.size(); i++) {
					auto &layout = entry.layouts[i];
					std::printf("I3_LAYOUT,%s,%llu,%llu,%llu,%llu\n", id.c_str(), (unsigned long long)i,
					            (unsigned long long)layout.blocks, (unsigned long long)layout.rows,
					            (unsigned long long)layout.eligible_rows);
				}
				std::printf("I3_PROJECTION,%s,%u,%llu,%llu,%llu,%llu\n", id.c_str(),
				            unsigned(entry.pattern.computation), (unsigned long long)entry.work.rows,
				            (unsigned long long)entry.work.eligible_rows, (unsigned long long)entry.timed_rows,
				            (unsigned long long)entry.native_ns);
			}
		}
		REQUIRE(target_rows == (id == "Q77" ? 5 : 100000000));
		REQUIRE(timed_blocks <= 64);
	}
}

TEST_CASE("Self evolution projection observation overhead", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	for (idx_t rows : {idx_t(5), idx_t(1000000)}) {
		REQUIRE_NO_FAIL(con.Query("CREATE OR REPLACE TABLE observation_cost AS SELECT i a, "
		                          "(i%11)::DOUBLE b FROM range(" +
		                          to_string(rows) + ") t(i)"));
		const string sql = "SELECT sum(a::DOUBLE*b) FROM observation_cost";
		auto expected = con.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		auto expected_value = expected->Fetch()->GetValue(0, 0);
		for (idx_t pass = 0; pass < 5; pass++) {
			for (idx_t arm = 0; arm < 3; arm++) {
				auto mode = pass % 2 ? 2 - arm : arm;
				if (mode) {
					ProjectionObservation::Enable(*con.context, mode == 1 ? 0 : 64);
				}
				auto start = std::chrono::steady_clock::now();
				auto result = con.Query(sql);
				auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start)
				              .count();
				if (mode) {
					ProjectionObservation::Disable(*con.context);
				}
				REQUIRE_FALSE(result->HasError());
				auto output = result->Fetch();
				REQUIRE(output);
				REQUIRE(output->size() == 1);
				REQUIRE(output->GetValue(0, 0) == expected_value);
				auto window = ProjectionObservation::Take(*con.context);
				REQUIRE(window.entries.size() == idx_t(mode != 0));
				if (mode) {
					REQUIRE(window.entries[0].work.rows == rows);
					REQUIRE(window.entries[0].timed_blocks <= (mode == 1 ? 0 : 64));
				}
				if (pass) {
					std::printf("I3_OVERHEAD,%llu,%llu,%llu,%lld\n", (unsigned long long)rows, (unsigned long long)pass,
					            (unsigned long long)mode, (long long)ns);
				}
			}
		}
	}
}

TEST_CASE("Self evolution month observation range", "[.][selfevol]") {
	Vector dates(LogicalType::DATE);
	constexpr int32_t limit = INT64_MAX / Interval::MICROS_PER_DAY;
	{
		auto writer = FlatVector::Writer<date_t>(dates, 5);
		writer.WriteValue(date_t(0));
		writer.WriteValue(date_t(-limit + 29));
		writer.WriteNull();
		writer.WriteValue(date_t::infinity());
		writer.WriteValue(date_t::ninfinity());
	}
	REQUIRE_FALSE(MonthInputRange(dates));
	SelectionVector sel(4);
	sel.set_index(0, 4);
	sel.set_index(1, 0);
	sel.set_index(2, 0);
	sel.set_index(3, 2);
	dates.Slice(sel, 4);
	REQUIRE(MonthInputRange(dates));
}
