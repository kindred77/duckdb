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
#include "instrumented_filter_rules.cpp"
int main(int argc, char **argv) {
	try {
		Check(argc == 6);
		bool all = string(argv[1]) == "all", eager = string(argv[2]) == "eager", prune = string(argv[3]) == "prune",
		     staged = string(argv[4]) == "two";
		DuckDB db(nullptr);
		Connection con(db);
		std::ifstream init_file(".superpowers/sdd/gporca_alignment_a5_a6_plan/search_progress_v1/setup.sql");
		string setup((std::istreambuf_iterator<char>(init_file)), std::istreambuf_iterator<char>());
		if (string(argv[5]) != "none") { setup += " SET disabled_optimizers='" + string(argv[5]) + "';"; }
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
			RegisterAuditedFilterRules(registry);
			RegisterNativeCompressionRules(registry);
			RegisterNativePartitionedExecutionRules(registry);
		}
		NativeRuleSearch rules(optimizer, memo, budget, registry);
		if (eager)
			Check(rules.Explore() == SchedulerResult::COMPLETED, "eager exploration did not complete");
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider, prune, 100000,
		                    eager ? optional_ptr<NativeRuleSearch>() : optional_ptr<NativeRuleSearch>(rules), true);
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
		for (idx_t i = 0; i < 2; i++) {
			auto &audit = filter_audit[i];
			std::cout << "FILTER_PROFILE rule=" << i + 15 << " legal_calls=" << audit.legal_calls
			          << " legal_work=" << audit.legal_work << " generate_calls=" << audit.generate_calls
			          << " generate_work=" << audit.generate_work << "\n";
		}
		// Read-only enumeration after the unchanged production search has stopped.
		SearchBudget audit_budget(*con.context, 3000000);
		idx_t total = 0, total_nodes = 0, legal_shape = 0;
		for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
			auto id = GroupExpressionId(i);
			if (!memo.IsLogicalExpression(id)) {
				continue;
			}
			idx_t count = 0, nodes = 0, legal = 0, minimum = 100000, maximum = 0;
			auto before = audit_budget.GetConsumedWork();
			auto status = NativeRuleAdapter::EnumerateBindings(
			    memo, id, MemoPattern::CreateFilterRegionPattern(), audit_budget,
			    [&](const MemoBinding &binding) {
				    idx_t size = 0;
				    bool filter = false, relation = false;
				    vector<reference<const MemoBinding>> pending {binding};
				    while (!pending.empty()) {
					    const auto &node = pending.back().get();
					    pending.pop_back();
					    size++;
					    auto type = memo.GetOperatorSnapshot(node.expression).GetOperator().type;
					    filter = filter || type == LogicalOperatorType::LOGICAL_FILTER;
					    relation = relation || type == LogicalOperatorType::LOGICAL_PROJECTION ||
					               type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
					               type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT ||
					               type == LogicalOperatorType::LOGICAL_UNION ||
					               type == LogicalOperatorType::LOGICAL_EXCEPT ||
					               type == LogicalOperatorType::LOGICAL_INTERSECT;
					    for (const auto &child : node.children) {
						    pending.push_back(child);
					    }
				    }
				    count++;
				    nodes += size;
				    legal += filter && relation;
				    minimum = MinValue(minimum, size);
				    maximum = MaxValue(maximum, size);
				    return true;
			    });
			std::cout << "BINDING_AUDIT expression=" << i << " type="
			          << memo.GetOperatorSnapshot(id).GetOperator().GetName()
			          << " count=" << count << " nodes=" << nodes << " shape_eligible=" << legal
			          << " min=" << (count ? minimum : 0) << " max=" << maximum
			          << " match_work=" << audit_budget.GetConsumedWork() - before
			          << " status=" << idx_t(status) << "\n";
			total += count;
			total_nodes += nodes;
			legal_shape += legal;
			if (status != MemoMatchResult::COMPLETED) {
				break;
			}
		}
		std::cout << "BINDING_TOTAL count=" << total << " nodes=" << total_nodes
		          << " shape_eligible=" << legal_shape << " match_work=" << audit_budget.GetConsumedWork()
		          << " exhausted=" << audit_budget.IsExhausted() << "\n";

		con.Rollback();
		return 0;
	} catch (std::exception &e) {
		std::cerr << e.what() << std::endl;
		return 1;
	}
}
