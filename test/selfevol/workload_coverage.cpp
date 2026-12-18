#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "catch.hpp"
#include "duckdb/common/enum_util.hpp"
#include "duckdb/selfevol/feedback/opportunity.hpp"
#ifdef SELFEVOL_TEST_LLVM
#include "duckdb/selfevol/catalog/kernel_catalog.hpp"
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
