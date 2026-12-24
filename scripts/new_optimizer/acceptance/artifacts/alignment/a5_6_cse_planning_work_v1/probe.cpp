#include "duckdb.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/optimizer/cbo/optimizer/cost_based_optimizer.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rules.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_adapter.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/planner.hpp"

#include <iomanip>
#include <iostream>

using namespace duckdb;

namespace {
void Query(Connection &con, const string &sql) {
	auto result = con.Query(sql);
	if (result->HasError()) {
		result->ThrowError();
	}
}

void Bind(Planner &planner, ClientContext &context, const string &sql) {
	Parser parser(context);
	parser.ParseQuery(sql);
	planner.CreatePlan(std::move(parser.statements[0]));
}

void WriteBudget(const SearchBudget &budget) {
	for (auto kind : {SearchWork::MATCH, SearchWork::GENERATE, SearchWork::INSERT, SearchWork::CONTEXT,
	                  SearchWork::DEPENDENCY, SearchWork::SCHEDULE}) {
		std::cout << '\t' << budget.GetConsumedWork(kind);
	}
	std::cout << '\t' << budget.GetMandatoryWorkCount() << '\n';
}

void Measure(Connection &con, const string &name, const string &sql, bool cse, bool prune, bool full) {
	auto &context = *con.context;
	Query(con, cse ? "RESET disabled_optimizers" : "SET disabled_optimizers='common_subexpressions'");
	Planner planner(context);
	Bind(planner, context, sql);
	CostBasedOptimizerOptions options;
	options.enable_pruning = prune;
	if (full) {
		CostBasedOptimizer cbo(*planner.binder, context, options);
		auto plan = cbo.Optimize(std::move(planner.plan));
		auto &info = cbo.GetInfo();
		if (!plan || info.outcome != SearchOutcome::COMPLETED || !info.physical_built) {
			throw InternalException("Production optimizer failed to complete");
		}
		std::cout << name << '\t' << cse << '\t' << prune << "\tproduction\t" << info.optional_work << '\t'
		          << info.mandatory_work << '\t' << info.logical_candidates << '\t' << info.groups << '\t'
		          << info.expressions << '\t' << info.contexts << '\t' << info.pruned_candidates << '\t'
		          << info.selected_cost << '\n';
		return;
	}

	SearchBudget budget(context, options.optional_work_limit);
	Optimizer native(*planner.binder, context);
	auto input = NativeRuleAdapter::NormalizeInput(native, std::move(planner.plan), budget);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input));
	NativeRuleRegistry registry;
	RegisterNativeCommonSubExpressionRules(registry);
	NativeStatisticsProvider stats(context, memo, budget);
	NativeRuleSearch rules(native, memo, budget, registry, nullopt, stats);
	PhysicalSearchSession provider(context, memo, stats);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto environment = options.environment;
	environment.resources.memory_limit_bytes = 256 * 1000000;
	environment.resources.max_threads = 1;
	SearchEngine engine(memo, stats, budget, provider, prune, 100000, &rules);
	auto incumbent = engine.CreateIncumbent(root, required, environment);
	if (!incumbent) {
		throw InternalException("Expected independent incumbent");
	}
	std::cout << name << '\t' << cse << '\t' << prune << "\tincumbent";
	WriteBudget(budget);
	auto result = engine.OptimizeStages(root, required,
	                                    {{SearchStageId(0), vector<RuleId> {}, 4096}, {SearchStageId(1)}}, environment);
	if (!result.best || result.outcome != SearchOutcome::COMPLETED) {
		throw InternalException("Isolated CSE optimizer failed to complete");
	}
	std::cout << name << '\t' << cse << '\t' << prune << "\tisolated\t" << rules.GetCandidateRecords().size() << '\t'
	          << memo.GetGroupCount() << '\t' << memo.GetExpressionCount() << '\t' << engine.GetContextCount() << '\t'
	          << engine.GetPrunedCandidateCount() << '\t' << result.best->cost.total;
	WriteBudget(budget);
}
} // namespace

int main(int argc, char **argv) {
	if (argc > 2 || (argc == 2 && string(argv[1]) != "--extended")) {
		std::cerr << "Usage: probe [--extended]\n";
		return 1;
	}
	std::cout << std::setprecision(17);
	DuckDB database(nullptr);
	Connection con(database);
	Query(con, "SET threads=1; SET memory_limit='256MB'; SET debug_enable_cbo=true");
	Query(con, "CREATE TABLE fact AS SELECT i, repeat('AbCd',256) || lpad(i::VARCHAR,10,'0') AS s "
	           "FROM range(32768) t(i); CREATE TABLE tiny AS SELECT 0::BIGINT AS i, 'AbCd' AS s; ANALYZE");
	vector<pair<string, string>> queries {
	    {"cheap", "SELECT lower(s) AS x, lower(s) AS y, i FROM tiny"},
	    {"selective", "SELECT lower(s) AS x, lower(s) AS y, i FROM fact WHERE i=7"},
	    {"repeated_aggregate", "SELECT sum(length(lower(s)))::BIGINT AS a, max(length(lower(s))+1) AS b FROM fact"},
	    {"unique_aggregate", "SELECT sum(length(lower(s)))::BIGINT AS a, max(length(upper(s))+1) AS b FROM fact"},
	};
	if (argc == 2) {
		Query(con, "CREATE TABLE holdout AS SELECT i, repeat('ȿ',495) || lpad(i::VARCHAR,10,'0') AS s "
		           "FROM range(8192) t(i); ANALYZE holdout");
		queries.emplace_back("wide_projection", "SELECT lower(s) AS x, lower(s) AS y, i FROM fact WHERE i<4097");
		queries.emplace_back("unicode_holdout", "SELECT sum(octet_length(encode(upper(s))))::BIGINT AS a, "
		                                        "max(octet_length(encode(upper(s)))+1) AS b FROM holdout");
	}
	con.BeginTransaction();
	for (const auto &test : queries) {
		for (bool enable_pruning : {false, true}) {
			for (bool enable_cse : {false, true}) {
				Measure(con, test.first, test.second, enable_cse, enable_pruning, true);
				Measure(con, test.first, test.second, enable_cse, enable_pruning, false);
			}
		}
	}
	con.Rollback();
}
