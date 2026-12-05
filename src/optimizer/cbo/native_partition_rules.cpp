#include "duckdb/optimizer/cbo/native_rules.hpp"
#include "duckdb/optimizer/cbo/native_rule_fragment.hpp"
#include "duckdb/optimizer/cbo/statistics_provider.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/partitioned_execution.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

namespace duckdb {
namespace {
struct PartitionGenerationExhausted {};
} // namespace

void RegisterNativePartitionedExecutionRules(NativeRuleRegistry &registry) {
	NativeRuleDefinition rule;
	rule.name = "native_order_range_split";
	rule.category = NativeRuleClass::EXPLORE;
	rule.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	rule.option = OptimizerType::PARTITIONED_EXECUTION;
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_ORDER_BY,
	                                                  {MemoPattern::CreateFilterRegionPattern()});
	rule.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		vector<reference<const MemoBinding>> pending {binding};
		idx_t nodes = 0;
		while (!pending.empty()) {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE) || ++nodes > 64) {
				return false;
			}
			auto &node = pending.back().get();
			pending.pop_back();
			if (!node.expression.IsValid()) {
				return false;
			}
			const auto &op = context.memo.GetOperatorSnapshot(node.expression).GetOperator();
			if (op.HasVolatileExpressions() || op.HasSideEffects() ||
			    (op.type == LogicalOperatorType::LOGICAL_GET &&
			     op.Cast<LogicalGet>().function.stability == FunctionStability::VOLATILE)) {
				return false;
			}
			bool parameters = false;
			LogicalOperatorVisitor::EnumerateExpressions(op, [&](const unique_ptr<Expression> *expression) {
				parameters =
				    parameters || (*expression)->HasParameter() || !context.budget.TryConsumeWork(SearchWork::GENERATE);
			});
			if (parameters) {
				return false;
			}
			for (auto &child : node.children) {
				pending.push_back(child);
			}
		}
		return true;
	};
	rule.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		NativeStatisticsProvider statistics(context.optimizer.context, context.memo, context.budget);
		auto fragment = NativeRuleFragment::CopyBinding(
		    context.memo, binding, context.budget, 64, 64, false,
		    [&](const MemoBinding &node, unique_ptr<LogicalOperator> &logical, const vector<idx_t> &) {
			    logical->SetEstimatedCardinality(statistics.GetGroupStatistics(node.group).GetEstimatedRows());
		    });
		if (!fragment) {
			return;
		}
		auto checkpoint = [&]() {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				throw PartitionGenerationExhausted();
			}
		};
		try {
			PartitionedExecution partition(context.optimizer, fragment->GetPlan());
			auto partitions = partition.GetOrderPartitions(*fragment->GetPlan(), checkpoint);
			if (partitions.boundaries.empty()) {
				return;
			}
			auto candidate = NativeCandidatePlan::CreatePartitionedOrder(
			    context.memo, binding.expression, std::move(partitions.boundaries),
			    context.optimizer.binder.GenerateTableIndex(), checkpoint, std::move(partitions.row_counts),
			    std::move(partitions.overlaps));
			auto mapping = context.memo.GetGroupSlotMapping(context.memo.GetExpressionGroup(binding.expression),
			                                                binding.group, checkpoint);
			emit.EmitPlanCandidate(std::move(candidate), std::move(mapping));
		} catch (const PartitionGenerationExhausted &) {
			return;
		}
	};
	registry.RegisterRule(std::move(rule));
}
} // namespace duckdb
