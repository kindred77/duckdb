#include "profile.hpp"
#include "duckdb.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/cbo/native_rules.hpp"
#include "duckdb/optimizer/cbo/cost_based_optimizer.hpp"
#include "duckdb/optimizer/cbo/physical_candidate.hpp"
#include "duckdb/optimizer/cbo/native_plan_selection.hpp"
#include <iostream>
#include <fstream>
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include <iomanip>
#include <stdexcept>
using namespace duckdb;
static void Check(bool ok, const char *message = "diagnostic precondition failed") {
	if (!ok)
		throw std::runtime_error(message);
}

int main(int argc, char **argv) {
	try {
		Check(argc == 2);
		bool all = true, eager = false, prune = string(argv[1]) == "prune", staged = true;
		DuckDB db(nullptr);
		Connection con(db);
		std::ifstream init_file(".superpowers/sdd/gporca_alignment_a5_a6_plan/search_progress_v1/setup.sql");
		string setup((std::istreambuf_iterator<char>(init_file)), std::istreambuf_iterator<char>());
		
		auto init = con.Query(setup);
		Check(!init->HasError());
		con.BeginTransaction();
		Parser parser(*con.context);
		std::ifstream query_file(".superpowers/sdd/gporca_alignment_a5_a6_plan/search_progress_v1/query.sql");
		string query((std::istreambuf_iterator<char>(query_file)), std::istreambuf_iterator<char>());
		parser.ParseQuery(query);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Optimizer optimizer(*planner.binder, *con.context);
		SearchBudget budget(*con.context, 300000);
		auto normalized = NativeRuleAdapter::NormalizeInput(optimizer, std::move(planner.plan), budget);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(normalized));
		NativeRuleRegistry registry;
		if (all)
			RegisterNativeRowNumberRules(registry);
		RegisterNativeAggregateRules(registry);
		if (all) {
			RegisterNativeSetOperationRules(registry);
			RegisterNativeJoinRules(registry);
			RegisterNativeTopNRules(registry);
			RegisterNativeScanRules(registry);
			RegisterProfileFilterRules(registry);
			RegisterProfileCompressionRules(registry);
			RegisterProfilePartitionRules(registry);
		}
		NativeRuleSearch rules(optimizer, memo, budget, registry);
		if (eager)
			Check(rules.Explore() == SchedulerResult::COMPLETED, "eager exploration did not complete");
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider, prune, 100000,
		                    eager ? optional_ptr<NativeRuleSearch>() : optional_ptr<NativeRuleSearch>(rules), false);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEnvironment env;
		env.resources.max_threads = 1;
		env.resources.memory_limit_bytes = 268435456;
		auto incumbent = engine.CreateIncumbent(root, required, env);
		vector<SearchStage> stages =
		    staged ? vector<SearchStage> {{SearchStageId(0), vector<RuleId> {}, 4096}, {SearchStageId(1)}}
		           : vector<SearchStage> {{SearchStageId(0)}};
		auto result = engine.OptimizeStages(root, required, stages, env);
		Check(result.best != nullptr);
		std::cout << std::setprecision(17) << "RESULT " << all << " " << eager << " " << prune << " " << staged
		          << " outcome=" << idx_t(result.outcome) << " cost=" << result.best->cost.total
		          << " incumbent=" << incumbent->cost.total << " work=" << budget.GetConsumedWork()
		          << " groups=" << memo.GetGroupCount() << " expr=" << memo.GetExpressionCount()
		          << " contexts=" << engine.GetContextCount() << "\n";
		for (idx_t i = 0; i < idx_t(SearchWork::COUNT); i++) {
			std::cout << "WORK " << i << " " << budget.GetConsumedWork(SearchWork(i)) << "\n";
		}
		for (auto &stage : engine.GetStageResults()) {
			std::cout << "STAGE " << stage.stage.index << " outcome=" << idx_t(stage.result.outcome)
			          << " work=" << stage.optional_work << "\n";
		}
		for (auto &trigger : rules.GetRuleTriggers()) {
			std::cout << "TRIGGER " << trigger.rule.index << " expression=" << trigger.expression.index
			          << " legal=" << trigger.legal << " candidates=" << trigger.candidates
			          << " complete=" << trigger.completed << "\n";
		}
		for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
			auto id = GroupExpressionId(i);
			if (!memo.IsLogicalExpression(id)) { continue; }
			const auto &snapshot = memo.GetOperatorSnapshot(id);
			const auto &op = snapshot.GetOperator();
			std::cout << "NODE " << i << " " << op.GetName() << " owner=" << memo.GetExpressionGroup(id).index << " children=";
			for (auto child : memo.GetChildGroups(id)) { std::cout << child.index << ":" << memo.ResolveGroup(child).index << ","; }
			std::cout << " columns=" << snapshot.GetOutputBindings().size();
			if (op.type == LogicalOperatorType::LOGICAL_GET) {
				const auto &get = op.Cast<LogicalGet>();
				std::cout << " table=" << get.table_index.index << " filters=" << get.table_filters.ColumnFilterCount();
			}
			if (op.type == LogicalOperatorType::LOGICAL_FILTER) {
				const auto &filter = op.Cast<LogicalFilter>();
				std::cout << " none=" << filter.project_none << " map=";
				for (auto index : filter.projection_map) { std::cout << index.GetIndex() << ","; }
			}
			std::cout << " expressions=";
			for (auto &expr : op.expressions) { std::cout << expr->ToString() << ";"; }
			std::cout << "\n";
		}

		for (auto &record : rules.GetCandidateRecords())
			std::cout << "RULE " << record.rule.index << " source=" << record.source.index
			          << " target=" << record.target.index << " insertion=" << record.insertion.expression.index
			          << " all=" << record.invalidates_all << "\n";
		for (idx_t i = 0; i < engine.GetContextCount(); i++) {
			auto &ctx = engine.GetOptimizationContext(OptimizationContextId(i));
			for (auto &cost : ctx.cost_contexts) {
				std::cout << "COST context=" << i << " group=" << ctx.key.group.index
				          << " stage=" << ctx.key.stage.index << " id=" << cost->id.index
				          << " expression=" << cost->expression.index
				          << " type=" << memo.GetOperatorSnapshot(cost->expression).GetOperator().GetName()
				          << " state=" << idx_t(cost->state) << " exec=" << cost->IsExecutable()
				          << " pruned=" << cost->pruned << " feasible=" << cost->cost.feasible
				          << " total=" << cost->cost.total << " local_cpu=" << cost->input.extra_cpu_work
                          << " groups=" << cost->input.groups
                          << " inrows=" << (cost->input.inputs.empty() ? 0 : cost->input.inputs[0].local_rows)
                          << " outrows=" << cost->input.output.local_rows << " children=";
				for (auto &child : cost->children)
					std::cout << child->id.index << ",";
				std::cout << "\n";
			}
		}
		auto fixed = NativePlanSelection::Extract(memo, root, *result.best, provider, budget, *planner.binder);
		std::cout << fixed.logical->ToString() << std::endl;
		for (auto &entry: rule_profiles) for(idx_t phase=0;phase<2;phase++) {
		 std::cout << "PROFILE " << entry.first << " phase=" << phase << " calls=" << entry.second.calls[phase];
		 for(idx_t k=0;k<6;k++) std::cout << " work" << k << "=" << entry.second.work[phase][k];
		 std::cout << "\n";
		}
		return 0;
	} catch (const std::exception &ex) {
		std::cerr << ex.what() << std::endl;
		return 1;
	}
}
