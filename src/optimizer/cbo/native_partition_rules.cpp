#include "duckdb/optimizer/cbo/native_rules.hpp"
#include "duckdb/optimizer/cbo/memo_expression_handle.hpp"
#include "duckdb/optimizer/cbo/statistics_provider.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/partitioned_execution.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/logical_operator_repeatability.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"

namespace duckdb {
namespace {
struct PartitionGenerationExhausted {};
} // namespace

void RegisterNativePartitionedExecutionRules(NativeRuleRegistry &registry) {
	for (auto type : {LogicalOperatorType::LOGICAL_ORDER_BY, LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY,
	                  LogicalOperatorType::LOGICAL_WINDOW}) {
		NativeRuleDefinition rule;
		rule.name = type == LogicalOperatorType::LOGICAL_ORDER_BY ? "native_order_range_split"
		            : type == LogicalOperatorType::LOGICAL_WINDOW ? "native_window_range_split"
		                                                          : "native_aggregate_range_split";
		rule.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
		rule.option = OptimizerType::PARTITIONED_EXECUTION;
		rule.pattern = MemoPattern::CreateOperatorPattern(type, {MemoPattern::CreatePartitionInputPattern()});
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
				if (ClassifyLogicalOperatorLocalRepeatability(op) != LogicalOperatorRepeatability::REPEATABLE ||
				    op.HasVolatileExpressions() || op.HasSideEffects() ||
				    (op.type == LogicalOperatorType::LOGICAL_GET &&
				     op.Cast<LogicalGet>().function.stability == FunctionStability::VOLATILE)) {
					return false;
				}
				bool parameters = false;
				LogicalOperatorVisitor::EnumerateExpressions(op, [&](const unique_ptr<Expression> *expression) {
					parameters = parameters || (*expression)->HasParameter() ||
					             !context.budget.TryConsumeWork(SearchWork::GENERATE);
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
			const auto &source = context.memo.GetOperatorSnapshot(binding.expression).GetOperator();
			if (source.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY &&
			    source.Cast<LogicalAggregate>().preserve_input_order) {
				return;
			}
			auto &statistics = context.GetStatistics();
			const auto version = context.memo.GetVersion();
			const auto epoch = context.memo.GetLogicalPropertiesEpoch();
			auto checkpoint = [&]() {
				if (version != context.memo.GetVersion() || epoch != context.memo.GetLogicalPropertiesEpoch()) {
					throw InternalException("Memo changed during CBO partition metadata derivation");
				}
				if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
					throw PartitionGenerationExhausted();
				}
			};
			try {
				vector<MemoExpressionHandle> handles;
				vector<reference<const LogicalOperator>> chain;
				reference<const MemoBinding> current(binding);
				for (;;) {
					checkpoint();
					const auto &node = current.get();
					auto handle =
					    MemoExpressionHandle::Attach(context.memo, node.group, node.expression, context.budget);
					if (!handle) {
						return;
					}
					chain.emplace_back(handle->GetOperator());
					handles.push_back(std::move(*handle));
					if (node.children.empty()) {
						break;
					}
					if (node.children.size() != 1) {
						throw InternalException("Partition binding is not a unary input chain");
					}
					current = node.children[0];
				}
				auto map_column = [&](idx_t parent, const ColumnBinding &column) {
					checkpoint();
					const auto &bindings = handles[parent].GetChildBindings().at(0);
					for (idx_t slot = 0; slot < bindings.size(); slot++) {
						checkpoint();
						if (bindings[slot] == column) {
							return handles[parent + 1].GetOutputBindings().at(slot);
						}
					}
					throw InternalException("Partition key is outside the selected child layout");
				};
				auto partitions = PartitionedExecution::GetRangePartitions(
				    context.optimizer, chain, statistics.GetGroupStatistics(binding.group).GetEstimatedRows(),
				    map_column, checkpoint);
				checkpoint();
				statistics.GetVersion();
				if (partitions.boundaries.empty()) {
					return;
				}
				const auto source_type = context.memo.GetOperatorSnapshot(binding.expression).GetOperator().type;
				if (source_type == LogicalOperatorType::LOGICAL_ORDER_BY && partitions.key_index &&
				    !statistics.HasConstantOrderPrefix(context.memo, binding.expression, partitions.key_index)) {
					return;
				}
				auto candidate =
				    source_type == LogicalOperatorType::LOGICAL_ORDER_BY
				        ? NativeCandidatePlan::CreatePartitionedOrder(
				              context.memo, binding.expression, std::move(partitions.boundaries),
				              context.optimizer.binder.GenerateTableIndex(), checkpoint,
				              std::move(partitions.row_counts), std::move(partitions.overlaps), partitions.key_index,
				              statistics)
				    : source_type == LogicalOperatorType::LOGICAL_WINDOW
				        ? NativeCandidatePlan::CreatePartitionedWindow(
				              context.memo, binding.expression, std::move(partitions.boundaries),
				              context.optimizer.binder.GenerateTableIndex(), partitions.key_index, checkpoint,
				              std::move(partitions.row_counts), std::move(partitions.overlaps))
				        : NativeCandidatePlan::CreatePartitionedAggregate(
				              context.memo, binding.expression, std::move(partitions.boundaries),
				              context.optimizer.binder.GenerateTableIndex(), partitions.key_index, checkpoint,
				              std::move(partitions.row_counts), std::move(partitions.overlaps));
				auto mapping = context.memo.GetGroupSlotMapping(context.memo.GetExpressionGroup(binding.expression),
				                                                binding.group, checkpoint);
				emit.EmitPlanCandidate(std::move(candidate), std::move(mapping));
			} catch (const PartitionGenerationExhausted &) {
				return;
			}
		};
		registry.RegisterRule(std::move(rule));
	}
}
} // namespace duckdb
