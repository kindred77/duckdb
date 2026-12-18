#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "catch.hpp"
#include "duckdb/common/enum_util.hpp"
#include "duckdb/selfevol/feedback/opportunity.hpp"
#ifdef SELFEVOL_TEST_LLVM
#include "duckdb/selfevol/catalog/kernel_catalog.hpp"
#include "duckdb/selfevol/runtime/smallint_set_input.hpp"
#include "duckdb/common/vector/dictionary_vector.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#endif
#include "duckdb/selfevol/feedback/filter_observation.hpp"
#include "test_helpers.hpp"
#include <chrono>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <cstdlib>

using namespace duckdb;
using namespace duckdb::selfevol;

static void SetupYihuDB(Connection &con, const char *root) {
	REQUIRE_NO_FAIL(con.Query("SET threads=4"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET memory_limit='4GB'"));
	REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA test"));
	for (string table : {"city", "cust", "prod", "inv", "orders", "returns", "clicks"}) {
		REQUIRE_NO_FAIL(con.Query("CREATE VIEW test." + table + " AS SELECT * FROM read_parquet('" + string(root) +
		                          "/data/" + table + ".parquet')"));
	}
}

#ifdef SELFEVOL_TEST_LLVM
namespace {
class HandSetFilter final : public FilterKernel {
public:
	explicit HandSetFilter(FilterBinding binding_p) : binding(std::move(binding_p)) {
	}
	const char *Implementation() const override {
		return "handwritten";
	}
	idx_t Id() const override {
		return 1;
	}
	std::optional<idx_t> TrySelect(const DataChunk &input, SelectionVector &output) const override {
		const auto &keys = binding.Constants();
		auto col = binding.Columns().front();
		if (col >= input.ColumnCount() || input.size() > output.Capacity() || !output.data()) {
			return std::nullopt;
		}
		SmallIntSetInput view;
		if (!view.Bind(input.data[col], input.size())) {
			return std::nullopt;
		}
		idx_t hits = 0;
		for (idx_t j = 0; j < input.size(); j++) {
			auto x = view.indices ? view.dictionary[view.indices[j]] : view.flat[j];
			bool match = (x == keys[0]) | (x == keys[1]);
			if (keys.size() == 3) {
				match |= x == keys[2];
			}
			output.set_index(hits, j);
			hits += match;
		}
		return hits;
	}

private:
	FilterBinding binding;
};
} // namespace

TEST_CASE("Self evolution smallint kernel", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	auto lower = [](vector<Value> keys) {
		vector<unique_ptr<Expression>> terms;
		for (auto &key : keys) {
			auto col = make_uniq<BoundReferenceExpression>(LogicalType::SMALLINT, 0);
			auto literal = make_uniq<BoundConstantExpression>(key);
			if (terms.empty()) {
				terms.push_back(BoundComparisonExpression::Create(ExpressionType::COMPARE_EQUAL, std::move(literal),
				                                                  std::move(col)));
			} else {
				terms.push_back(BoundComparisonExpression::Create(ExpressionType::COMPARE_EQUAL, std::move(col),
				                                                  std::move(literal)));
			}
		}
		return FilterBinding::Lower(
		    *BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_OR, std::move(terms)));
	};
	auto binding = lower({Value::SMALLINT(-32768), Value::SMALLINT(-1), Value::SMALLINT(-1)});
	REQUIRE(binding.has_value());
	REQUIRE(binding->Graph().IsSmallIntSet());
	REQUIRE_FALSE(lower({Value::SMALLINT(0), Value(LogicalType::SMALLINT)}).has_value());
	CompiledFilter code(*binding);
	auto other = code.Rebind(lower({Value::SMALLINT(32767), Value::SMALLINT(0), Value::SMALLINT(1)}).value());
	REQUIRE(other);
	REQUIRE_FALSE(code.Rebind(lower({Value::SMALLINT(1), Value::SMALLINT(2)}).value()));
	DataChunk chunk;
	chunk.Initialize(*con.context, {LogicalType::SMALLINT});
	{
		auto writer = FlatVector::Writer<int16_t>(chunk.data[0], 7);
		for (auto value : {-32768, -1, 0, 1, 32767, -1, 8}) {
			writer.WriteValue(static_cast<int16_t>(value));
		}
	}
	chunk.CheckCardinality(7);
	SelectionVector result(7);
	for (bool eager : {false, true}) {
		REQUIRE(code.TrySelect(chunk, result, eager) == 3);
		REQUIRE(result.get_index(0) == 0);
		REQUIRE(result.get_index(1) == 1);
		REQUIRE(result.get_index(2) == 5);
		REQUIRE(other->TrySelect(chunk, result, eager) == 3);
		REQUIRE(result.get_index(0) == 2);
		REQUIRE(result.get_index(1) == 3);
		REQUIRE(result.get_index(2) == 4);
	}
	SelectionVector small(1);
	REQUIRE_FALSE(code.TrySelect(chunk, small, true).has_value());
	FlatVector::ValidityMutable(chunk.data[0]).SetInvalid(0);
	REQUIRE_FALSE(code.TrySelect(chunk, result, true).has_value());
	Vector constant(Value::SMALLINT(-1), count_t(7));
	REQUIRE_FALSE(Int16ColumnView::TryBorrow(constant, 7).has_value());
	Vector dict(chunk.data[0], result, 3);
	REQUIRE_FALSE(Int16ColumnView::TryBorrow(dict, 3).has_value());
	SelectionVector ids(7);
	idx_t pos = 0;
	for (auto j : {0, 5, 0, 2, 6, 1, 0}) {
		ids.set_index(pos++, j);
	}
	DataChunk mapped;
	mapped.Initialize(*con.context, {LogicalType::SMALLINT});
	mapped.data[0].Slice(chunk.data[0], ids, 7);
	mapped.CheckCardinality(7);
	REQUIRE(mapped.data[0].GetVectorType() == VectorType::DICTIONARY_VECTOR);
	for (bool eager : {false, true}) {
		REQUIRE(code.TrySelect(mapped, result, eager) == 2);
		REQUIRE(result.get_index(0) == 1);
		REQUIRE(result.get_index(1) == 5);
		REQUIRE(other->TrySelect(mapped, result, eager) == 1);
		REQUIRE(result.get_index(0) == 3);
	}
	Vector large(LogicalType::SMALLINT);
	{
		auto writer = FlatVector::Writer<int16_t>(large, SmallIntSetInput::MAX_ENTRIES + 1);
		for (idx_t j = 0; j <= SmallIntSetInput::MAX_ENTRIES; j++) {
			writer.WriteValue(0);
		}
	}
	mapped.data[0].Slice(large, ids, 7);
	REQUIRE_FALSE(code.TrySelect(mapped, result, true).has_value());
}

TEST_CASE("Self evolution YihuDB smallint membership", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	auto &ctx = *con.context;
	auto catalog = KernelCatalog::Get(ctx);
	for (string key : {"Q267", "Q268"}) {
		std::ifstream file(string(root) + "/test/queries_full/" + key + ".sql");
		REQUIRE(file.good());
		std::stringstream buffer;
		buffer << file.rdbuf();
		auto sql = buffer.str();
		auto count = [&](unique_ptr<QueryResult> result) {
			REQUIRE_FALSE(result->HasError());
			REQUIRE(result->ColumnCount() == 1);
			auto chunk = result->Fetch();
			REQUIRE(chunk);
			REQUIRE(chunk->size() == 1);
			auto n = chunk->GetValue(0, 0).GetValue<int64_t>();
			REQUIRE_FALSE(result->Fetch());
			return n;
		};
		FilterObservation::Enable(ctx);
		auto expected = count(con.Query(sql));
		REQUIRE(count(con.Query(sql)) == expected);
		FilterObservation::Disable(ctx);
		auto report = catalog->RunMaintenance(ctx);
		std::printf("SET_GATE,%s,%d,%llu,%llu,%.0f,%.0f,%.0f,%llu\n", key.c_str(), int(report.status),
		            (unsigned long long)(report.selected ? report.selected->work.eligible_rows : 0),
		            (unsigned long long)report.elapsed_ns, report.native_ns, report.fixed_ns, report.savings_ns,
		            (unsigned long long)report.validation_rows);
		std::fflush(stdout);
		REQUIRE(report.selected);
		REQUIRE(report.selected->graph.IsSmallIntSet());
		if (report.status == MaintenanceStatus::UNPROFITABLE) {
			REQUIRE_FALSE(catalog->Capture().Lookup(report.selected->graph));
			continue;
		}
		REQUIRE(report.status == MaintenanceStatus::PUBLISHED);
		auto enable = [&](int mode) {
			if (mode == 2) {
				KernelCatalog::EnableExperiment(ctx);
			} else if (mode == 1) {
				FilterExperiment::Enable(ctx, []() {
					return [](const Expression &expr) -> unique_ptr<FilterKernel> {
						auto binding = FilterBinding::Lower(expr);
						if (!binding || !binding->IsSmallIntSet() || binding->Constants().size() > 3) {
							return nullptr;
						}
						return make_uniq<HandSetFilter>(std::move(*binding));
					};
				});
			}
		};
		for (int mode = 0; mode < 3; mode++) {
			enable(mode);
			auto plan = con.Query("EXPLAIN " + sql);
			REQUIRE_FALSE(plan->HasError());
			auto text = plan->ToString();
			REQUIRE((text.find("SelfEvol") != string::npos) == (mode != 0));
			REQUIRE((text.find("LLVM v") != string::npos) == (mode == 2));
			REQUIRE((text.find("handwritten") != string::npos) == (mode == 1));
			REQUIRE(text.find("optional:") != string::npos);
			std::printf("SET_PLAN,%s,%d,%s\n", key.c_str(), mode, text.c_str());
			FilterObservation::Enable(ctx);
			REQUIRE(count(con.Query(sql)) == expected);
			FilterObservation::Disable(ctx);
			auto trace = FilterObservation::Take(ctx);
			REQUIRE(trace.profile.Entries().size() == 1);
			auto &entry = trace.profile.Entries().front();
			REQUIRE(entry.work.hits == idx_t(expected));
			REQUIRE(entry.work.eligible_rows > 0);
			if (mode == 2) {
				REQUIRE(entry.version == report.version);
			}
			REQUIRE((entry.version != 0) == (mode != 0));
			std::printf("SET_TRACE,%s,%d,%llu,%llu,%llu,%llu,%llu\n", key.c_str(), mode,
			            (unsigned long long)entry.work.rows, (unsigned long long)entry.work.hits,
			            (unsigned long long)entry.work.eligible_rows, (unsigned long long)entry.work.blocks,
			            (unsigned long long)entry.work.eligible_ns);
			if (mode) {
				FilterExperiment::Disable(ctx);
			}
		}
		for (int round = 0; round < 6; round++) {
			for (int pos = 0; pos < 3; pos++) {
				auto mode = (round + (round % 2 ? 2 - pos : pos)) % 3;
				enable(mode);
				auto start = std::chrono::steady_clock::now();
				auto result = con.Query(sql);
				auto us =
				    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start)
				        .count();
				REQUIRE(count(std::move(result)) == expected);
				if (mode) {
					FilterExperiment::Disable(ctx);
				}
				std::printf("SET_TIME,%s,%d,%d,%d,%lld\n", key.c_str(), round, pos, mode, (long long)us);
				std::fflush(stdout);
			}
		}
		catalog->Retire(false);
		REQUIRE(catalog->LiveSlots() == 0);
	}
}

TEST_CASE("Self evolution workload coverage", "[.][selfevol]") {
	if (!std::getenv("YIHUDB_TPC_COVERAGE")) {
		return;
	}
	for (bool retail : {false, true}) {
		DuckDB db(nullptr);
		Connection con(db);
		auto &ctx = *con.context;
		string suite = retail ? "tpcds" : "tpch";
		REQUIRE_NO_FAIL(con.Query("SET threads=1"));
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
		REQUIRE_NO_FAIL(con.Query("IMPORT DATABASE 'build/m53-" + suite + "'"));
		auto catalog = KernelCatalog::Get(ctx);
		for (int i = 1; i <= (retail ? 99 : 22); i++) {
			string key = (i < 10 ? "0" : "") + to_string(i);
			std::ifstream file((retail ? "extension/tpcds/dsdgen/queries/" : "extension/tpch/dbgen/queries/q") + key +
			                   ".sql");
			REQUIRE(file.good());
			std::stringstream buffer;
			buffer << file.rdbuf();
			auto sql = buffer.str();
			auto run = [&]() {
				auto start = std::chrono::steady_clock::now();
				auto result = con.Query(sql);
				auto elapsed =
				    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start)
				        .count();
				if (result->HasError()) {
					std::printf("TPC_ERROR,%s,%s,%s\n", suite.c_str(), key.c_str(), result->GetError().c_str());
					std::fflush(stdout);
					return int64_t(-1);
				}
				return int64_t(elapsed);
			};
			if (run() < 0) {
				continue;
			}
			FilterObservation::Enable(ctx);
			auto observed = run();
			auto window = FilterObservation::Take(ctx);
			auto first = run();
			auto second = run();
			FilterObservation::Disable(ctx);
			auto report = catalog->RunMaintenance(ctx);
			if (observed < 0 || first < 0 || second < 0) {
				continue;
			}
			idx_t rows = 0, eligible = 0;
			uint64_t ns = 0;
			for (auto &entry : window.profile.Entries()) {
				rows += entry.work.rows;
				eligible += entry.work.eligible_rows;
				ns += entry.work.eligible_ns;
			}
			int64_t native = 0, trial = 0;
			for (int j = 0; j < 4; j++) {
				bool enabled = j == 1 || j == 2;
				if (enabled) {
					KernelCatalog::EnableExperiment(ctx);
				}
				auto elapsed = run();
				REQUIRE(elapsed >= 0);
				(enabled ? trial : native) += elapsed;
				if (enabled) {
					FilterExperiment::Disable(ctx);
				}
			}
			KernelCatalog::EnableExperiment(ctx);
			FilterObservation::Enable(ctx);
			REQUIRE(run() >= 0);
			auto trace = FilterObservation::Take(ctx);
			FilterObservation::Disable(ctx);
			FilterExperiment::Disable(ctx);
			idx_t compiled = 0;
			for (auto &entry : trace.profile.Entries()) {
				if (entry.version) {
					compiled += entry.work.eligible_rows;
				}
			}
			std::printf("TPC_ROW,%s,%s,%llu,%llu,%llu,%llu,%llu,%llu,%d,%llu,%lld,%lld,%lld\n", suite.c_str(),
			            key.c_str(), (unsigned long long)window.unsupported_rows, (unsigned long long)rows,
			            (unsigned long long)eligible, (unsigned long long)ns,
			            (unsigned long long)window.profile.Entries().size(),
			            (unsigned long long)(window.dropped_local + window.profile.Dropped()), int(report.status),
			            (unsigned long long)compiled, (long long)native, (long long)trial, (long long)observed);
			std::fflush(stdout);
			if (report.version) {
				catalog->Retire(false);
			}
		}
	}
}

static const char *ClassifyFilter(const Expression &expr) {
	if (expr.GetExpressionType() == ExpressionType::CONJUNCTION_OR) {
		return "or";
	}
	if (expr.GetExpressionType() != ExpressionType::CONJUNCTION_AND) {
		return BoundComparisonExpression::IsComparison(expr) ? "single_comparison" : "other_root";
	}
	for (auto &child : expr.Cast<BoundConjunctionExpression>().GetChildren()) {
		if (!BoundComparisonExpression::IsComparison(*child)) {
			return "complex_term";
		}
		for (auto &arg : child->Cast<BoundFunctionExpression>().GetChildren()) {
			if (arg->GetReturnType() != LogicalType::INTEGER) {
				return "non_integer";
			}
			if (arg->GetExpressionClass() != ExpressionClass::BOUND_REF &&
			    arg->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
				return "computed";
			}
		}
	}
	return "other_contract";
}

TEST_CASE("Self evolution YihuDB coverage", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	SetupYihuDB(con, root);
	auto ids = std::getenv("YIHUDB_COVERAGE_IDS");
	auto catalog = KernelCatalog::Get(ctx);
	string current;
	idx_t filters = 0, conjunctions = 0, lowered = 0;
	if (!ids) {
		FilterExperiment::Enable(ctx, [&]() {
			return [&](const Expression &expr) -> unique_ptr<FilterKernel> {
				++filters;
				if (expr.GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION) {
					++conjunctions;
				}
				if (FilterBinding::Lower(expr)) {
					++lowered;
				} else {
					std::printf("Y_REASON,%s,%s\n", current.c_str(), ClassifyFilter(expr));
				}
				return nullptr;
			};
		});
	}
	idx_t total = 0;
	for (int i = 1; i <= 810; i++) {
		string key = "Q" + string(i < 10 ? "0" : "") + to_string(i);
		if (ids && ("," + string(ids) + ",").find("," + key + ",") == string::npos) {
			continue;
		}
		std::ifstream file(string(root) + "/test/queries_full/" + key + ".sql");
		if (!file.good()) {
			continue;
		}
		++total;
		std::stringstream buffer;
		buffer << file.rdbuf();
		auto sql = buffer.str();
		if (!ids) {
			current = key;
			filters = conjunctions = lowered = 0;
			auto plan = con.Query("EXPLAIN " + sql);
			std::printf("Y_PLAN,%s,%d,%llu,%llu,%llu\n", key.c_str(), int(!plan->HasError()),
			            (unsigned long long)filters, (unsigned long long)conjunctions, (unsigned long long)lowered);
			if (plan->HasError()) {
				std::printf("Y_ERROR,%s,%s\n", key.c_str(), plan->GetError().c_str());
			}
			std::fflush(stdout);
			continue;
		}
		std::printf("Y_START,%s\n", key.c_str());
		std::fflush(stdout);
		FilterObservation::Enable(ctx);
		for (int j = 0; j < 2; j++) {
			REQUIRE_NO_FAIL(con.Query(sql));
		}
		FilterObservation::Disable(ctx);
		auto report = catalog->RunMaintenance(ctx);
		int64_t times[4];
		for (int j = 0; j < 4; j++) {
			bool enabled = j == 1 || j == 2;
			if (enabled) {
				KernelCatalog::EnableExperiment(ctx);
			}
			auto start = std::chrono::steady_clock::now();
			auto result = con.Query(sql);
			times[j] =
			    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
			REQUIRE_FALSE(result->HasError());
			if (enabled) {
				FilterExperiment::Disable(ctx);
			}
		}
		KernelCatalog::EnableExperiment(ctx);
		FilterObservation::Enable(ctx);
		REQUIRE_NO_FAIL(con.Query(sql));
		FilterObservation::Disable(ctx);
		FilterExperiment::Disable(ctx);
		auto trace = FilterObservation::Take(ctx);
		idx_t rows = 0, eligible = 0, compiled = 0;
		for (auto &entry : trace.profile.Entries()) {
			rows += entry.work.rows;
			eligible += entry.work.eligible_rows;
			if (entry.version) {
				compiled += entry.work.eligible_rows;
			}
		}
		std::printf("Y_RUN,%s,%llu,%llu,%llu,%llu,%d,%lld,%lld,%lld,%lld\n", key.c_str(),
		            (unsigned long long)trace.unsupported_rows, (unsigned long long)rows, (unsigned long long)eligible,
		            (unsigned long long)compiled, int(report.status), (long long)times[0], (long long)times[1],
		            (long long)times[2], (long long)times[3]);
		std::fflush(stdout);
		if (report.version) {
			catalog->Retire(false);
		}
	}
	REQUIRE(total > 0);
	if (!ids) {
		FilterExperiment::Disable(ctx);
	}
}
#endif

// Query identifiers are retained only by this test for post-ranking attribution.
TEST_CASE("Self evolution YihuDB opportunities", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	auto ids = std::getenv("YIHUDB_DISCOVERY_IDS");
	if (!root || !ids) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	auto &context = *con.context;
	for (idx_t budget : {64, 1000000}) {
		PatternProfile window;
		vector<pair<string, ComputationPattern>> sources;
		std::istringstream cases(ids);
		string key;
		idx_t total = 0;
		FilterObservation::EnableDiscovery(context, budget);
		while (std::getline(cases, key, ',')) {
			REQUIRE(key.size() >= 2);
			REQUIRE(key[0] == 'Q');
			REQUIRE(key.find_first_not_of("0123456789", 1) == string::npos);
			std::ifstream file(string(root) + "/test/queries_full/" + key + ".sql");
			REQUIRE(file.good());
			std::stringstream buffer;
			buffer << file.rdbuf();
			REQUIRE_NO_FAIL(con.Query(buffer.str()));
			auto query = FilterObservation::Take(context);
			window.Publish(query.patterns);
			for (auto &entry : query.patterns.Entries()) {
				sources.emplace_back(key, entry.pattern);
			}
			++total;
		}
		FilterObservation::Disable(context);
		REQUIRE(total > 0);
		auto report = OpportunityDiscovery::Rank(window);
		REQUIRE(report.overflow.work.blocks == 0);
		REQUIRE(report.by_savings.empty());
		std::printf("DISCOVERY,%llu,%llu,%llu\n", (unsigned long long)budget, (unsigned long long)total,
		            (unsigned long long)report.hotspots.size());
		idx_t rank = 0;
		for (auto &hot : report.hotspots) {
			auto &entry = window.Entries()[hot.entry];
			auto &pattern = entry.pattern;
			auto &s = entry.stats;
			string names, description;
			for (auto &item : sources) {
				if (item.second.Matches(pattern)) {
					names += (names.empty() ? "" : "|") + item.first;
				}
			}
			for (idx_t i = 0; i < pattern.count; i++) {
				auto &node = pattern.nodes[i];
				description += (i ? " " : "") + ExpressionTypeToString(node.op) + "." + EnumUtil::ToString(node.type) +
				               "." + to_string(node.children) + "." + to_string(node.slot);
			}
			REQUIRE_FALSE(names.empty());
			REQUIRE(entry.version == 0);
			if (budget > 64) {
				REQUIRE(hot.evidence == TimingEvidence::COMPLETE);
				REQUIRE(s.timed_rows == s.work.rows);
			}
			std::printf("OPP,%llu,%llu,%s,%llu,%llu,%llu,%llu,%llu,%llu,%.0f,%d,%d,%d,%d,%d,%d,%s\n",
			            (unsigned long long)budget, (unsigned long long)++rank, names.c_str(),
			            (unsigned long long)s.work.executions, (unsigned long long)s.work.rows,
			            (unsigned long long)s.work.hits, (unsigned long long)s.work.blocks,
			            (unsigned long long)s.timed_rows, (unsigned long long)s.sampled_ns, hot.window_ns.value_or(-1),
			            int(hot.action), int(pattern.rejection), int(pattern.opaque), int(pattern.truncated),
			            int(hot.evidence), int(hot.Owner()), description.c_str());
			std::fflush(stdout);
		}
	}
}
