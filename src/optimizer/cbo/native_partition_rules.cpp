#include "duckdb/optimizer/cbo/native_rules.hpp"
#include "duckdb/optimizer/cbo/memo_expression_handle.hpp"
#include "duckdb/optimizer/cbo/statistics_provider.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/partitioned_execution.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/logical_operator_repeatability.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"

namespace duckdb {
namespace {
struct PartitionGenerationExhausted {};

// The application retains the binding and invalidates its continuation on Memo changes.
struct PartitionGeneration {
	PartitionGeneration(const Memo &memo, const MemoBinding &binding)
	    : version(memo.GetVersion()), epoch(memo.GetLogicalPropertiesEpoch()), current(binding) {
	}
	idx_t version;
	idx_t epoch;
	optional_ptr<const MemoBinding> current;
	bool started = false;
	MemoExpressionHandle::InputProgress input;
	vector<MemoExpressionHandle> handles;
	vector<reference<const LogicalOperator>> chain;
	optional<OrderPartitionInfo> ranges;
	TableIndex union_index;
	optional<NativeCandidatePlan> candidate;
	Memo::SlotMappingProgress walk;
	optional<MemoSlotMapping> slots;
	vector<idx_t> mapping;

	void Generate(const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		auto &statistics = context.GetStatistics();
		auto checkpoint = [&]() {
			if (version != context.memo.GetVersion() || epoch != context.memo.GetLogicalPropertiesEpoch()) {
				throw InternalException("Memo changed during CBO partition metadata derivation");
			}
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				throw PartitionGenerationExhausted();
			}
		};
		try {
			while (current) {
				if (!started) {
					checkpoint();
					started = true;
				}
				const auto &node = *current;
				auto handle =
				    MemoExpressionHandle::Attach(context.memo, node.group, node.expression, context.budget, input);
				if (!handle) {
					return;
				}
				chain.emplace_back(handle->GetOperator());
				handles.push_back(std::move(*handle));
				started = false;
				if (node.children.empty()) {
					current = nullptr;
					break;
				}
				if (node.children.size() != 1) {
					throw InternalException("Partition binding is not a unary input chain");
				}
				current = node.children[0];
			}
			if (!candidate) {
				if (!ranges) {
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
					ranges = PartitionedExecution::GetRangePartitions(
					    context.optimizer, chain, statistics.GetGroupStatistics(binding.group).GetEstimatedRows(),
					    map_column, checkpoint);
				}
				checkpoint();
				statistics.GetVersion();
				if (ranges->boundaries.empty()) {
					return;
				}
				const auto source_type = context.memo.GetOperatorSnapshot(binding.expression).GetOperator().type;
				if (source_type == LogicalOperatorType::LOGICAL_ORDER_BY && ranges->key_index &&
				    !statistics.HasConstantOrderPrefix(context.memo, binding.expression, ranges->key_index)) {
					return;
				}
				if (!union_index.IsValid()) {
					union_index = context.optimizer.binder.GenerateTableIndex();
				}
				auto partitions = std::move(*ranges);
				ranges.reset();
				candidate = source_type == LogicalOperatorType::LOGICAL_ORDER_BY
				                ? NativeCandidatePlan::CreatePartitionedOrder(
				                      context.memo, binding.expression, std::move(partitions.boundaries), union_index,
				                      checkpoint, std::move(partitions.row_counts), std::move(partitions.overlaps),
				                      partitions.key_index, statistics)
				            : source_type == LogicalOperatorType::LOGICAL_WINDOW
				                ? NativeCandidatePlan::CreatePartitionedWindow(
				                      context.memo, binding.expression, std::move(partitions.boundaries), union_index,
				                      partitions.key_index, checkpoint, std::move(partitions.row_counts),
				                      std::move(partitions.overlaps))
				                : NativeCandidatePlan::CreatePartitionedAggregate(
				                      context.memo, binding.expression, std::move(partitions.boundaries), union_index,
				                      partitions.key_index, checkpoint, std::move(partitions.row_counts),
				                      std::move(partitions.overlaps));
			}
			if (!slots) {
				slots = context.memo.GetSlotMapping(context.memo.GetExpressionGroup(binding.expression), binding.group,
				                                    checkpoint, walk);
			}
			while (mapping.size() < slots->GetColumnCount()) {
				checkpoint();
				mapping.push_back(slots->GetTarget(mapping.size()));
			}
			emit.TryEmitPreparedPlan(*candidate, mapping);
		} catch (const PartitionGenerationExhausted &) {
		}
	}
};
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
		if (type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			rule.root_predicate = [](const LogicalOperator &op) {
				const auto &aggregate = op.Cast<LogicalAggregate>();
				return !aggregate.preserve_input_order && !aggregate.groups.empty() &&
				       aggregate.grouping_sets.size() <= 1 && aggregate.grouping_functions.empty();
			};
		}
		rule.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
			auto check = [pending = vector<reference<const MemoBinding>> {binding}, nodes = idx_t(0),
			              started = false](NativeRuleContext &ctx) mutable {
				while (!pending.empty()) {
					if (!started) {
						if (!ctx.budget.TryConsumeWork(SearchWork::GENERATE) || ++nodes > 64) {
							return false;
						}
						started = true;
					}
					auto &node = pending.back().get();

					if (!node.expression.IsValid()) {
						return false;
					}
					const auto &snapshot = ctx.memo.GetOperatorSnapshot(node.expression);
					const auto &op = snapshot.GetOperator();
					if (ClassifyLogicalOperatorLocalRepeatability(op) != LogicalOperatorRepeatability::REPEATABLE ||
					    (op.type == LogicalOperatorType::LOGICAL_GET &&
					     op.Cast<LogicalGet>().function.stability == FunctionStability::VOLATILE) ||
					    !snapshot.IsLocalRewriteSafe(
					        [&]() { return ctx.budget.TryConsumeWork(SearchWork::GENERATE); })) {
						return false;
					}
					pending.pop_back();
					started = false;
					for (auto &child : node.children) {
						pending.push_back(child);
					}
				}
				return true;
			};

			const auto legal = check(context);
			if (context.resume_legal && (legal || context.budget.IsExhausted())) {
				*context.resume_legal = std::move(check);
			}
			return legal;
		};
		rule.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
			PartitionGeneration generation(context.memo, binding);
			generation.Generate(binding, context, emit);
			if (context.budget.IsExhausted()) {
				auto saved = make_shared_ptr<PartitionGeneration>(std::move(generation));
				emit.Suspend([saved](const MemoBinding &next, NativeRuleContext &ctx, NativeCandidateEmitter &out) {
					saved->Generate(next, ctx, out);
				});
			}
		};
		registry.RegisterRule(std::move(rule));
	}
}
} // namespace duckdb
