#include "duckdb.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/optimizer/cbo/native_plan_selection.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"

#include <iostream>

using namespace duckdb;

int main() {
	DuckDB db(nullptr);
	Connection con(db);
	auto settings = con.Query("SET threads=4");
	if (settings->HasError()) {
		std::cerr << settings->GetError() << std::endl;
		return 1;
	}
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT i % 8 FROM range(1000000) t(i) GROUP BY 1 LIMIT 5");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, 300000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider, false);
	auto result = engine.Optimize(root, required);
	if (!result.best) {
		return 1;
	}
	for (idx_t i = 0; i < engine.GetContextCount(); i++) {
		auto &context = engine.GetOptimizationContext(OptimizationContextId(i));
		for (const auto &candidate : context.cost_contexts) {
			const auto &input = candidate->input;
			if (input.operation == CostOperation::LIMITED_DISTINCT ||
			    input.operation == CostOperation::PERFECT_HASH_AGGREGATE) {
				std::cout << "AGG id=" << candidate->id.index
				          << " limited=" << (input.operation == CostOperation::LIMITED_DISTINCT)
				          << " groups=" << input.groups << " consumed=" << input.consumed_rows
				          << " input=" << input.inputs[0].local_rows << " child_total=" << candidate->cost.child_cost
				          << " total=" << candidate->cost.total << " cpu=" << candidate->cost.cpu_work << std::endl;
			}
		}
	}
	auto selected = NativePlanSelection::Extract(memo, root, *result.best, provider, budget, *planner.binder);
	auto plan = NativePhysicalPlanBuilder::Plan(*con.context, std::move(selected.logical), selected.recipes);
	std::cout << plan->Root().ToString() << std::endl;
	con.Rollback();
}
