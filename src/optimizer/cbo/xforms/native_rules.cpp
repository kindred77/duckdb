#include "conditional_aggregate.hpp"
#include "duckdb/execution/base_aggregate_hashtable.hpp"
#include "duckdb/function/aggregate/distributive_function_utils.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/optimizer/late_materialization.hpp"
#include "duckdb/optimizer/partition_aggregate.hpp"
#include "duckdb/optimizer/runtime_filter_cast.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/function/scalar/string_cost.hpp"
#include "duckdb/planner/expression/shared_expression_equality.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/optimizer/build_probe_side_optimizer.hpp"
#include "duckdb/optimizer/column_lifetime_analyzer.hpp"
#include "duckdb/optimizer/join_order/join_order_optimizer.hpp"
#include "duckdb/optimizer/cbo/xforms/rule_registry.hpp"
#include "duckdb/optimizer/window_self_join.hpp"
#include "duckdb/optimizer/cbo/base/native_filter_properties.hpp"
#include "duckdb/optimizer/grouping_sets_optimizer.hpp"
#include "duckdb/optimizer/duplicate_eliminated_domain/domain_expression.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/optimizer/duplicate_eliminated_domain_optimizer.hpp"
#include "duckdb/planner/operator/logical_any_join.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_expression_get.hpp"
#include "duckdb/optimizer/cbo/search/binding_prefix_index.hpp"
#include "duckdb/optimizer/row_number_rewriter.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/self_join_aggregate.hpp"
#include "duckdb/optimizer/aggregate_reuse.hpp"
#include "duckdb/optimizer/filter_combiner.hpp"
#include "duckdb/optimizer/filter_pushdown.hpp"
#include "duckdb/optimizer/column_origin.hpp"
#include "duckdb/optimizer/mark_join_simplifier.hpp"
#include "duckdb/optimizer/join_simplification.hpp"
#include "duckdb/optimizer/join_to_semi_join.hpp"
#include "duckdb/optimizer/scalar_aggregate_merger.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/operator/logical_window.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rules.hpp"
#include "duckdb/optimizer/cbo/metadata/statistics_provider.hpp"
#include "duckdb/planner/logical_operator_repeatability.hpp"
#include "duckdb/optimizer/cte_filter_helpers.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_fragment.hpp"
#include "duckdb/optimizer/cbo/search/memo_expression_handle.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/column_binding_map.hpp"

#include <algorithm>
#include <iterator>
#include "duckdb/optimizer/partial_aggregate_pushdown.hpp"
#include "duckdb/optimizer/aggregate_function_rewriter.hpp"
#include "duckdb/optimizer/common_aggregate_optimizer.hpp"
#include "duckdb/optimizer/statistics_propagator.hpp"
#include "duckdb/planner/expression_nullability.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/expression_barrier.hpp"
#include "duckdb/optimizer/remove_redundant_order.hpp"
#include "duckdb/optimizer/remove_unused_columns.hpp"
#include "duckdb/optimizer/multi_stage_aggregate_rewriter.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/optimizer/set_operation_aggregate.hpp"

namespace duckdb {

namespace {
struct AggregateGenerationExhausted {};

struct AggregateShapeProgress {
	struct Frame {
		reference<const LogicalOperator> op;
		idx_t remaining;
	};
	vector<Frame> ancestors;
	idx_t nodes = 0;

	void Validate(const LogicalOperator &root, NativeRuleContext &context, const std::function<void()> &checkpoint) {
		do {
			checkpoint();
			if (ancestors.size() >= context.memo.GetMaximumDepth() || ++nodes > context.memo.GetMaximumNodes()) {
				throw AggregateGenerationExhausted();
			}
			// Enter one child per checkpoint, in the same reverse order as the pending stack.
			auto &op = ancestors.empty() ? root : *ancestors.back().op.get().children[--ancestors.back().remaining];
			if (!op.children.empty()) {
				ancestors.push_back({op, op.children.size()});
			}
			while (!ancestors.empty() && ancestors.back().remaining == 0) {
				ancestors.pop_back();
			}
		} while (!ancestors.empty());
		nodes = 0;
	}
};

template <bool REQUIRE_COMMON_PAIR = false>
bool AggregateMatchPreservesEvaluation(const MemoBinding &binding, NativeRuleContext &context) {
	// Both aggregate output patterns bind a unary chain ending in an opaque group.
	auto check = [next = optional_ptr<const MemoBinding>(binding)](NativeRuleContext &ctx) mutable {
		while (next) {
			if (!ctx.budget.TryConsumeWork(SearchWork::MATCH)) {
				return false;
			}
			if (next->children.size() > 1) {
				return false;
			}
			if (next->expression.IsValid()) {
				auto &snapshot = ctx.memo.GetOperatorSnapshot(next->expression);
				auto &op = snapshot.GetOperator();
				if (snapshot.RequiresSeparateEvaluation() ||
				    (REQUIRE_COMMON_PAIR && op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY &&
				     op.expressions.size() < 2)) {
					return false;
				}
			}
			next = next->children.empty() ? nullptr : &next->children.front();
		}
		return true;
	};
	return CheckNativeBinding(context, std::move(check));
}

struct AggregateProofProgress {
	struct Cursor {
		optional<GroupId> group;
		idx_t depth = 0;
		idx_t slot = 0;
		bool started = false;
		bool mapped = false;
		Memo::SlotMappingProgress mapping;

		void Advance(GroupId child, idx_t target) {
			group = child;
			slot = target;
			started = false;
			mapped = false;
		}
	};
	unordered_map<idx_t, BindingPrefixIndex> inputs;
	unordered_map<idx_t, BindingPrefixIndex> aliases;
	Cursor cursor;
};

bool ProveAggregateColumn(NativeRuleContext &context, NativeRuleFragment &fragment,
                          const std::function<void()> &checkpoint, AggregateProofProgress &state,
                          const LogicalOperator &input, const BoundColumnRefExpression &column) {
	auto boundary = fragment.GetInputGroup(input);
	if (!boundary) {
		return false;
	}
	auto &memo = context.memo;
	auto group = *boundary;
	auto expression = memo.GetRepresentativeExpressionId(group);
	if (memo.GetOperatorSnapshot(expression).GetOperator().type != LogicalOperatorType::LOGICAL_CTE_REF) {
		return false;
	}

	auto &cursor = state.cursor;
	if (!cursor.group) {
		auto slot = state.inputs[group.index].Find(memo.GetOriginalOutputBindings(group), column.Binding(), checkpoint);
		if (!slot.IsValid()) {
			return false;
		}
		cursor.group = group;
		cursor.slot = slot.GetIndex();
	}
	// Follow only direct aliases. A join, computed value or unknown producer cannot prove non-nullability.
	for (; cursor.depth < memo.GetMaximumDepth(); cursor.depth++) {
		group = *cursor.group;
		if (!cursor.started) {
			checkpoint();
			cursor.started = true;
		}
		expression = memo.GetRepresentativeExpressionId(group);
		auto &snapshot = memo.GetOperatorSnapshot(expression);
		auto &op = snapshot.GetOperator();
		if (!cursor.mapped) {
			auto mapping = memo.GetSlotMapping(group, memo.GetExpressionGroup(expression), checkpoint, &cursor.mapping);
			if (cursor.slot >= mapping.GetColumnCount()) {
				return false;
			}
			cursor.slot = mapping.GetTarget(cursor.slot);
			cursor.mapped = true;
		}
		auto slot = cursor.slot;
		if (!op.types.at(slot).EqualsIncludingCollation(column.GetReturnType())) {
			return false;
		}
		if (op.type == LogicalOperatorType::LOGICAL_CTE_REF) {
			auto &ref = op.Cast<LogicalCTERef>();
			if (ref.is_recurring || ref.correlated_columns ||
			    context.GetStatistics().IsRecursiveCTEReference(expression)) {
				return false;
			}
			cursor.Advance(context.GetStatistics().GetCTEProducerGroup(expression), slot);
			continue;
		}
		if (op.type == LogicalOperatorType::LOGICAL_GET) {
			BoundColumnRefExpression source(op.types[slot], snapshot.GetOutputBindings().at(slot));
			return NotNullExpressionAnalyzer::IsScanColumnNotNull(context.optimizer.context, op.Cast<LogicalGet>(),
			                                                      source, false);
		}
		if (op.type != LogicalOperatorType::LOGICAL_PROJECTION) {
			return false;
		}
		auto &value = *op.expressions.at(slot);
		if (value.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			return false;
		}
		auto &alias = value.Cast<BoundColumnRefExpression>();
		if (alias.Depth()) {
			return false;
		}
		auto &child = snapshot.GetChildOutputBindings().at(0);
		auto target = state.aliases[expression.index].Find(child, alias.Binding(), checkpoint);
		if (!target.IsValid()) {
			return false;
		}
		cursor.Advance(memo.GetChildGroups(expression).at(0), target.GetIndex());
	}
	return false;
}

NotNullExpressionAnalyzer::InputProof AggregateInputProof(NativeRuleContext &context, NativeRuleFragment &fragment,
                                                          const std::function<void()> &checkpoint,
                                                          AggregateProofProgress &state) {
	return [&context, &fragment, checkpoint, &state](const LogicalOperator &input,
	                                                 const BoundColumnRefExpression &column) {
		auto result = ProveAggregateColumn(context, fragment, checkpoint, state, input, column);
		// Keep the cursor only if the budget interrupted this column.
		state.cursor = AggregateProofProgress::Cursor();
		return result;
	};
}

bool CanFoldPartitionAggregates(const LogicalOperator &op) {
	auto &aggr = op.Cast<LogicalAggregate>();
	if (!aggr.groups.empty() || aggr.grouping_sets.size() > 1 || !aggr.grouping_functions.empty() ||
	    op.expressions.empty() || op.expressions.size() > 8) {
		return false;
	}
	for (auto &expr : op.expressions) {
		auto &aggregate = expr->Cast<BoundAggregateExpression>();
		auto &name = aggregate.Function().GetName();
		if (aggregate.GetOrderBys() || aggregate.GetFilter() || aggregate.IsDistinct() ||
		    (name != "min" && name != "max" && name != "count_star")) {
			return false;
		}
		for (auto &child : aggregate.GetChildren()) {
			if (child->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
				return false;
			}
		}
	}
	return true;
}

} // namespace

struct PartitionAggregateGeneration {
	NativeCandidatePlan Capture(NativeRuleFragment &fragment, const MemoBinding &binding, const Memo &memo) {
		// The reduction consumed the only scan. Its result is a standalone literal relation.
		auto &plan = fragment.GetPlan();
		if (plan->type != LogicalOperatorType::LOGICAL_EXPRESSION_GET || plan->children.size() != 1 ||
		    plan->children[0]->type != LogicalOperatorType::LOGICAL_DUMMY_SCAN ||
		    plan->Cast<LogicalExpressionGet>().expressions.size() != 1 ||
		    !plan->Cast<LogicalExpressionGet>().IsFoldable()) {
			throw InternalException("Expected literal values from exact partition aggregation");
		}
		NativeCandidatePlan candidate;
		// A scalar reduction projects one row and needs no VALUES materialization.
		auto &row = plan->Cast<LogicalExpressionGet>();
		auto projection = make_uniq<LogicalProjection>(row.table_index, std::move(row.expressions.front()));
		projection->children = std::move(row.children);
		projection->ResolveOperatorTypesFromChildren();
		auto values = NativeOperatorSnapshot::CaptureOperator(std::move(projection));
		auto dummy = NativeOperatorSnapshot::CaptureOperator(std::move(values.children[0]));
		auto input = candidate.AddExpression(std::move(dummy.snapshot), {});
		candidate.AddExpression(std::move(values.snapshot), {NativeCandidateInput::NewExpression(input)});
		reference<const MemoBinding> leaf = binding;
		while (!leaf.get().children.empty()) {
			leaf = leaf.get().children.at(0);
		}
		const auto scan = leaf.get().expression;
		using Certificate = NativeCandidatePlan::PartitionAggregateCertificate;
		candidate.partition_aggregate = make_uniq<Certificate>(
		    Certificate {memo, binding.expression, memo.GetLogicalExpressionIdentity(binding.expression), scan,
		                 memo.GetLogicalExpressionIdentity(scan)});
		return candidate;
	}

	idx_t paid = 0;
	bool attempted_fold = false;
	bool folded = false;

	// CheckRowStatistics derives the built-in cast range from both endpoints and declines overflow.
	static bool CanProveIntegerCast(const Expression &predicate) {
		if (!BoundComparisonExpression::IsComparison(predicate)) {
			return false;
		}
		auto &comparison = predicate.Cast<BoundFunctionExpression>();
		auto &left = BoundComparisonExpression::Left(comparison);
		if (comparison.Function().GetErrorMode() == FunctionErrors::CAN_THROW_RUNTIME_ERROR ||
		    BoundComparisonExpression::Right(comparison).GetExpressionClass() != ExpressionClass::BOUND_CONSTANT ||
		    !RuntimeFilterCastUtil::IsBuiltinCast(left)) {
			return false;
		}
		auto &cast = left.Cast<BoundFunctionExpression>();
		auto &child = BoundCastExpression::Child(cast);
		auto &implementation = BoundCastExpression::GetBoundCast(cast);
		return child.GetExpressionClass() == ExpressionClass::BOUND_REF && child.GetReturnType().IsIntegral() &&
		       cast.GetReturnType().IsIntegral() && !BoundCastExpression::IsTryCast(cast) &&
		       !implementation.IsFallible() && implementation.HasStatisticsCallback();
	}

	bool FoldPartitions(NativeRuleContext &context, unique_ptr<LogicalOperator> &plan,
	                    const std::function<void()> &checkpoint) {
		if (!CanFoldPartitionAggregates(*plan)) {
			return false;
		}
		reference<LogicalOperator> input = *plan->children[0];
		idx_t columns = 0;
		while (input.get().type == LogicalOperatorType::LOGICAL_PROJECTION) {
			columns += 1 + input.get().expressions.size();
			if (columns > 64) {
				return false;
			}
			for (auto &expr : input.get().expressions) {
				if (expr->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF &&
				    expr->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
					return false;
				}
			}
			input = *input.get().children[0];
		}
		if (input.get().type != LogicalOperatorType::LOGICAL_GET) {
			return false;
		}
		auto &get = input.get().Cast<LogicalGet>();
		const auto filter_count = get.table_filters.ColumnFilterCount();
		if (!get.function.get_partition_stats_bounded || !get.bind_data || get.bind_data->SupportStatementCache() ||
		    get.table_filters.HasMultiColumnFilters() || filter_count > 8 || get.dynamic_filters ||
		    get.extra_info.sample_options || get.has_pushed_projection || get.at_clause) {
			return false;
		}
		for (auto &entry : get.table_filters.ColumnFilters()) {
			auto &filter = ExpressionFilter::GetExpressionFilter(entry.Filter(), "FoldPartitions");
			if (filter_count > 1 && filter.expr->CanThrow()) {
				return false;
			}
			if (filter.expr->HasParameter() || filter.expr->IsVolatile() ||
			    ExpressionFilter::IsOptionalExpression(*filter.expr)) {
				return false;
			}
		}
		// Prepay the complete source walk and each reduction before borrowing row group metadata.
		static constexpr idx_t MAX_PARTITIONS = 1024;
		while (paid < MAX_PARTITIONS * (1 + filter_count + plan->expressions.size())) {
			checkpoint();
			paid++;
		}
		auto &client = context.optimizer.context;
		auto interrupt = [&]() {
			context.budget.CheckInterrupt();
		};
		TryFoldPartitionAggregates(
		    client, plan,
		    [&](LogicalGet &scan) {
			    GetPartitionStatsInput stats(scan.function, scan.bind_data.get());
			    auto partitions = scan.function.get_partition_stats_bounded(client, stats, MAX_PARTITIONS, interrupt);
			    if (!partitions || partitions->size() > MAX_PARTITIONS) {
				    return vector<PartitionStatistics>();
			    }
			    return std::move(*partitions);
		    },
		    interrupt, CanProveIntegerCast);
		return plan->type == LogicalOperatorType::LOGICAL_EXPRESSION_GET;
	}
};

namespace {
struct AggregateStatisticsGeneration : PartitionAggregateGeneration {
	explicit AggregateStatisticsGeneration(GroupId input_group) : input_group(input_group) {
	}
	GroupId input_group;
	AggregateProofProgress proof;
	optional<NativeStatisticsColumns> scan_columns;

	vector<ColumnBinding> bindings;
	column_binding_map_t<unique_ptr<BaseStatistics>> columns;
	unique_ptr<BaseStatistics> pending_column;
	idx_t column = 0;
	idx_t expression = 0;
	StatisticsPropagator::ExpressionProgress progress;
	unique_ptr<Expression> rewritten;
	bool changed = false;
	bool removed = false;
	bool Rewrite(NativeRuleContext &context, NativeRuleFragment &fragment, const std::function<void()> &checkpoint) {
		if (!attempted_fold) {
			if (FoldPartitions(context, fragment.GetPlan(), checkpoint)) {
				folded = true;
				return true;
			}
			attempted_fold = true;
		}
		auto &plan = *fragment.GetPlan();
		auto &input = *plan.children[0];
		if (bindings.empty()) {
			bindings = input.GetColumnBindings();
			// Expose filters proven true before common aggregate matching, not just during physical costing.
			const bool projected_scan = input.type == LogicalOperatorType::LOGICAL_PROJECTION &&
			                            input.children[0]->type == LogicalOperatorType::LOGICAL_GET &&
			                            std::all_of(input.expressions.begin(), input.expressions.end(), [](auto &expr) {
				                            return expr->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF;
			                            });
			if ((input.type == LogicalOperatorType::LOGICAL_GET || projected_scan) &&
			    bindings == context.memo.GetOriginalOutputBindings(input_group)) {
				scan_columns.emplace(context.GetStatistics().GetGroupColumns(input_group));
			}
		}
		NotNullExpressionAnalyzer nonnull(context.optimizer.context, plan,
		                                  AggregateInputProof(context, fragment, checkpoint, proof));
		for (; column < bindings.size(); column++) {
			if (!pending_column) {
				checkpoint();
				if (scan_columns) {
					auto &source = scan_columns->GetColumn(column);
					if (source.statistics && source.type.EqualsIncludingCollation(input.types[column])) {
						pending_column = source.statistics->ToUnique();
					}
				}
				if (!pending_column) {
					pending_column = BaseStatistics::CreateUnknown(input.types[column]).ToUnique();
				}
			}
			BoundColumnRefExpression ref(input.types[column], bindings[column]);
			if (nonnull.IsNotNull(input, ref)) {
				pending_column->Set(StatsInfo::CANNOT_HAVE_NULL_VALUES);
			}

			columns.emplace(bindings[column], std::move(pending_column));
		}
		StatisticsPropagator propagator(context.optimizer.context, checkpoint);
		for (; expression < plan.expressions.size(); expression++) {
			auto &expr = plan.expressions[expression];
			if (!rewritten) {
				checkpoint();
				rewritten = expr->Copy();
			}
			try {
				propagator.PropagateExpressionStatistics(rewritten, std::move(columns), progress);
			} catch (const AggregateGenerationExhausted &) {
				removed |= propagator.HasRemovedExpressions();
				columns = propagator.GetStatisticsMap();
				throw;
			}
			columns = propagator.GetStatisticsMap();
			changed |= !Expression::Equals(*expr, *rewritten);
			removed |= propagator.HasRemovedExpressions();
			expr = std::move(rewritten);
		}
		// A statistics rewrite can turn COUNT(non-null column) into a foldable COUNT(*).
		if (changed && removed && FoldPartitions(context, fragment.GetPlan(), checkpoint)) {
			folded = true;
			return true;
		}
		return changed && removed;
	}
	void Finish(NativeRuleContext &, NativeRuleFragment &) {
		columns.clear();
		bindings.clear();
	}
};
static bool MatchesAggregateFunctions(const LogicalOperator &op, bool input_context) {
	if (op.HasVolatileExpressions() || op.HasLocalSideEffects()) {
		return false;
	}
	for (auto &expr : op.expressions) {
		auto &aggregate = expr->Cast<BoundAggregateExpression>();
		auto &function = aggregate.Function();
		if (function.HasDirectRewriteCallback() || function.GetName() == "avg" ||
		    (function.GetName() == "list" && aggregate.GetOrderBys())) {
			return true;
		}
		if (function.GetName() == "sum" && aggregate.GetChildren().size() == 1 &&
		    aggregate.GetChildren()[0]->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
			// SumRewriteRule matches addition and subtraction. The input rule can also remove sorts.
			auto &child = aggregate.GetChildren()[0]->Cast<BoundFunctionExpression>();
			auto &name = child.Function().GetName();
			if (input_context || name == "+" || name == "-") {
				return true;
			}
		}
	}
	return false;
}

struct AggregateFunctionGeneration {
	AggregateFunctionGeneration(GroupExpressionId source, bool input_context)
	    : source(source), input_context(input_context) {
	}
	GroupExpressionId source;
	bool input_context;
	AggregateProofProgress proof_state;
	AggregateFunctionRewriter::UnaryProgress progress;
	bool Rewrite(NativeRuleContext &context, NativeRuleFragment &fragment, const std::function<void()> &checkpoint) {
		AggregateFunctionRewriter generator(context.optimizer);
		NotNullExpressionAnalyzer::InputProof proof;
		if (input_context && !context.OptimizerDisabled(OptimizerType::STATISTICS_PROPAGATION)) {
			proof = AggregateInputProof(context, fragment, checkpoint, proof_state);
		}
		generator.Optimize(
		    fragment.GetPlan(), checkpoint, [&](OptimizerType type) { return context.OptimizerDisabled(type); },
		    std::move(proof), &progress);
		return true;
	}
	void Finish(NativeRuleContext &context, NativeRuleFragment &fragment) {
		auto &plan = fragment.GetPlan();
		if (plan->type == LogicalProjection::TYPE) {
			auto &output = plan->Cast<LogicalProjection>().table_index;
			output = context.BindRootOutput(source, output);
		}
		if (input_context && !context.OptimizerDisabled(OptimizerType::REDUNDANT_ORDER)) {
			RemoveRedundantOrder order;
			order.Optimize(plan);
		}
		context.budget.CheckInterrupt();
	}
};

struct CommonAggregateGeneration {
	CommonAggregateOptimizer::UnaryProgress progress;
	bool Rewrite(NativeRuleContext &, NativeRuleFragment &fragment, const std::function<void()> &checkpoint) {
		CommonAggregateOptimizer generator(checkpoint);
		generator.VisitUnary(*fragment.GetPlan(), progress);
		return generator.WasChanged();
	}
	void Finish(NativeRuleContext &, NativeRuleFragment &) {
		progress.state.reset();
	}
};

struct ForwardingProjections {
	optional_ptr<LogicalOperator> current;
	vector<unique_ptr<Expression>> forwarded;

	void Collapse(const std::function<void()> &checkpoint) {
		// Aggregate rewrites can leave successive projections forwarding the same slots under different names.
		while (current->children.size() == 1) {
			auto &input = current->children.front();
			auto &outputs = current->expressions;
			if (current->type != LogicalProjection::TYPE || input->type != LogicalProjection::TYPE ||
			    input->children.empty() || outputs.empty() || outputs.size() != input->expressions.size()) {
				checkpoint();
				current = *input;
				continue;
			}
			auto table = input->Cast<LogicalProjection>().table_index;
			while (forwarded.size() < outputs.size()) {
				checkpoint();
				auto i = forwarded.size();
				auto &outer = *outputs[i];
				auto &inner = *input->expressions[i];
				if (outer.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
				    inner.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
					break;
				}
				auto &ref = outer.Cast<BoundColumnRefExpression>();
				auto &source = inner.Cast<BoundColumnRefExpression>();
				if (ref.Depth() || source.Depth() || ref.Binding() != ColumnBinding(table, ProjectionIndex(i)) ||
				    !ref.GetReturnType().EqualsIncludingCollation(source.GetReturnType())) {
					break;
				}
				forwarded.push_back(ref.WithBinding(source.Binding()));
			}
			if (forwarded.size() == outputs.size()) {
				outputs.swap(forwarded);
				auto child = std::move(input->children.front());
				input = std::move(child);
			} else {
				current = *input;
			}
			forwarded.clear();
		}
	}
};

struct DistinctAggregateGeneration {
	shared_ptr<MultiStageAggregateRewriter::Progress> progress;
	AggregateShapeProgress shape;
	ForwardingProjections projections;

	bool Rewrite(NativeRuleContext &context, NativeRuleFragment &fragment, const std::function<void()> &checkpoint) {
		if (!projections.current) {
			auto validate = [&](const LogicalOperator &root) {
				shape.Validate(root, context, checkpoint);
			};
			MultiStageAggregateRewriter generator(context.optimizer, AggregateRewritePolicy::UNCONDITIONAL, true,
			                                      nullptr, checkpoint, validate);
			auto changed = generator.RewriteFragment(fragment.GetPlan(), progress, context.GetDistinctBindings());
			progress.reset();
			context.budget.CheckInterrupt();
			if (!changed) {
				return false;
			}
			projections.current = *fragment.GetPlan();
		}
		projections.Collapse(checkpoint);
		return true;
	}
	void Finish(NativeRuleContext &, NativeRuleFragment &) {
	}
};

struct UnusedAggregateGeneration {
	unique_ptr<AggregateOutputPruner> pruner;
	ForwardingProjections projections;

	bool Rewrite(NativeRuleContext &context, NativeRuleFragment &fragment, const std::function<void()> &checkpoint) {
		if (!pruner) {
			pruner = make_uniq<AggregateOutputPruner>(context.optimizer, *fragment.GetPlan(), checkpoint);
		}
		if (!projections.current) {
			if (!pruner->Prune()) {
				return false;
			}
			projections.current = *fragment.GetPlan();
		}
		projections.Collapse(checkpoint);
		return true;
	}
	void Finish(NativeRuleContext &, NativeRuleFragment &) {
		pruner.reset();
	}
};

template <class RewriteState>
optional<NativeCandidatePlan> CaptureAggregateCandidate(RewriteState &, NativeRuleFragment &fragment,
                                                        const MemoBinding &, const Memo &) {
	return fragment.ResumeCandidateCapture();
}

optional<NativeCandidatePlan> CaptureAggregateCandidate(AggregateStatisticsGeneration &state,
                                                        NativeRuleFragment &fragment, const MemoBinding &binding,
                                                        const Memo &memo) {
	if (!state.folded) {
		return fragment.ResumeCandidateCapture();
	}
	return state.Capture(fragment, binding, memo);
}

template <class RewriteState>
struct UnaryAggregateGeneration {
	explicit UnaryAggregateGeneration(RewriteState state) : rewrite(std::move(state)) {
	}
	RewriteState rewrite;
	NativeRuleFragment::CopyProgress copy;
	unique_ptr<NativeRuleFragment> fragment;
	bool rewritten = false;
	AggregateShapeProgress shape;
	bool validated = false;
	optional<NativeCandidatePlan> candidate;
	vector<idx_t> output_mapping;

	void operator()(const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		auto &budget = context.budget;
		auto checkpoint = [&budget]() {
			if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
				throw AggregateGenerationExhausted();
			}
		};
		try {
			if (!candidate) {
				if (!fragment) {
					fragment = NativeRuleFragment::ResumeBindingCopy(context.memo, binding, context.budget,
					                                                 context.optimizer.binder, copy);
					if (!fragment) {
						return;
					}
				}
				if (!validated) {
					if (!rewritten) {
						if (!rewrite.Rewrite(context, *fragment, checkpoint)) {
							return;
						}
						rewritten = true;
					}
					shape.Validate(*fragment->GetPlan(), context, checkpoint);
					rewrite.Finish(context, *fragment);
					fragment->GetPlan()->ResolveOperatorTypes();
					output_mapping = fragment->GetOutputMapping();
					validated = true;
				}
				candidate = CaptureAggregateCandidate(rewrite, *fragment, binding, context.memo);
				if (!candidate) {
					return;
				}
				fragment.reset();
			}
			emit.TryEmitPreparedPlan(*candidate, output_mapping);
		} catch (const AggregateGenerationExhausted &) {
		}
	}
};

template <class RewriteState>
void GenerateUnaryAggregate(const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit,
                            RewriteState state) {
	UnaryAggregateGeneration<RewriteState> generation(std::move(state));
	generation(binding, context, emit);
	if (context.budget.IsExhausted()) {
		auto saved = make_shared_ptr<UnaryAggregateGeneration<RewriteState>>(std::move(generation));
		emit.Suspend([saved](const MemoBinding &next, NativeRuleContext &ctx, NativeCandidateEmitter &out) {
			(*saved)(next, ctx, out);
		});
	}
}

} // namespace

static bool CanRestrictAggregateInput(const Expression &expr) {
	return !ExpressionBarrier::Required(expr) && !ExpressionBarrier::Contains(expr) && expr.IsConsistent();
}

static optional_ptr<const BoundColumnRefExpression>
ScalarCountColumn(const LogicalOperator &op, optional_ptr<const LogicalComparisonJoin> join = nullptr) {
	auto &agg = op.Cast<LogicalAggregate>();
	if (!agg.groups.empty() || !agg.grouping_sets.empty() || !agg.grouping_functions.empty()) {
		return nullptr;
	}
	optional_ptr<const BoundColumnRefExpression> input;
	bool same_column = true;
	for (auto &expr : agg.expressions) {
		auto &count = expr->Cast<BoundAggregateExpression>();
		auto &args = count.GetChildren();
		if (args.size() != 1 || (count.GetFilter() && !CanRestrictAggregateInput(*count.GetFilter())) ||
		    count.GetOrderBys() || count.StateExportMode() != AggregateStateExportMode::NONE ||
		    count.Function().GetName() != "count" ||
		    !(count.Function().GetCallbacks() == CountFunctionBase::GetFunction().GetCallbacks())) {
			return nullptr;
		}
		auto &argument = *args.front();
		if (argument.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF &&
		    (!CanRestrictAggregateInput(argument) || !argument.PropagatesNullValues())) {
			return nullptr;
		}
		auto column = JoinSimplification::GetNullPropagatingColumn(argument);
		if (!column || column->Depth() || (input && input->Binding().table_index != column->Binding().table_index)) {
			return nullptr;
		}
		if (input && input->Binding() != column->Binding()) {
			same_column = false;
		}
		input = column;
	}
	// Before binding the join we only need to check that the counts read one input.
	if (!join || same_column) {
		return input;
	}
	if (join->join_type != JoinType::LEFT && join->join_type != JoinType::RIGHT) {
		return nullptr;
	}
	// Different payloads can independently be NULL. Only a match can contribute on the null-supplying side.
	for (const auto &key : join->conditions) {
		if (!key.IsComparison() || !JoinSimplification::FiltersNulls(key.GetComparisonType())) {
			continue;
		}
		auto match_key =
		    DomainExpression::DirectColumn(join->join_type == JoinType::LEFT ? key.GetRHS() : key.GetLHS());
		if (match_key && match_key->Binding().table_index == input->Binding().table_index) {
			return match_key;
		}
	}
	return nullptr;
}

static bool RestrictCountInput(NativeRuleContext &context, unique_ptr<LogicalOperator> &plan) {
	if (plan->children.size() != 1 || plan->children[0]->type != LogicalFilter::TYPE) {
		return false;
	}
	auto &filter = plan->children.front()->Cast<LogicalFilter>();
	if (filter.HasProjectionMap() || filter.children.size() != 1 ||
	    filter.children[0]->type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		return false;
	}
	auto column = ScalarCountColumn(*plan, filter.children.front()->Cast<LogicalComparisonJoin>());
	if (!column) {
		return false;
	}
	for (auto &expr : filter.expressions) {
		if (!CanRestrictAggregateInput(*expr)) {
			return false;
		}
	}
	auto &optimizer = context.optimizer;
	// The constraint holds for every contributing row, including for DISTINCT counts.
	const auto verify = Settings::Get<DebugVerifyStatsSetting>(optimizer.context);
	StatisticsPropagator constraints(optimizer.context, [&] { context.budget.CheckInterrupt(); });
	for (auto &expr : filter.expressions) {
		column_binding_map_t<unique_ptr<BaseStatistics>> inputs;
		auto stats = BaseStatistics::CreateUnknown(column->GetReturnType()).ToUnique();
		stats->Set(StatsInfo::CANNOT_HAVE_NULL_VALUES);
		inputs[column->Binding()] = std::move(stats);
		constraints.PropagateExpressionStatistics(expr, std::move(inputs));
		// The conjuncts can run in any order. The constraint only describes contributing rows.
		if (verify) {
			expr = expr->Copy();
		}
	}
	filter.expressions.push_back(
	    make_uniq<BoundOperatorExpression>(ExpressionType::OPERATOR_IS_NOT_NULL, LogicalType::BOOLEAN, column->Copy()));
	if (!context.OptimizerDisabled(OptimizerType::EXPRESSION_REWRITER)) {
		optimizer.rewriter.VisitOperator(filter);
	}
	JoinSimplification simplify(optimizer.context, JoinSimplificationPhase::AFTER_FILTER_PUSHDOWN);
	simplify.Optimize(plan);
	return simplify.ExposedFilterInput() &&
	       filter.children.front()->Cast<LogicalComparisonJoin>().join_type == JoinType::INNER;
}

struct NativeRuleFragment::Generation {
	unique_ptr<NativeCandidatePlan::ScanPairCertificate> pair;

	GroupExpressionId late_scan;

	static bool CanClusterUpdates(const LogicalAggregate &aggregate) {
		idx_t count = 0;
		for (auto &expr : aggregate.expressions) {
			auto &bound = expr->Cast<BoundAggregateExpression>();
			count += !bound.GetFilter() && bound.Function().HasStateClusterUpdateCallback();
		}
		return BaseAggregateHashTable::CanCluster(count);
	}

	bool RewriteConditional(const MemoBinding &binding, NativeRuleContext &context) {
		auto &plan = fragment->GetPlan();
		auto &aggregate = plan->Cast<LogicalAggregate>();
		// Original inputs can defer CASE normalization. A later rewrite can expose a new CASE
		// whose conversion to FILTER changes how a companion floating aggregate combines a run.
		const bool sensitive =
		    context.memo.GetExpressionOrigin(binding.expression) && HasOrderSensitiveClusterUpdate(aggregate, false);
		const bool clustered = sensitive && CanClusterUpdates(aggregate);
		AggregateFunctionRewriter rewrite(context.optimizer);
		const bool preserve_distinct = !context.optimizer.OptimizerDisabled(OptimizerType::DISTINCT_AGGREGATE_REWRITE);
		const bool use_statistics = !context.OptimizerDisabled(OptimizerType::STATISTICS_PROPAGATION);
		if (!rewrite.RewriteCaseToFilter(plan, use_statistics, preserve_distinct, nullptr, true,
		                                 [&]() { context.budget.RecordMandatoryWork(); })) {
			return false;
		}
		// The rewriter updates the aggregate in place and may wrap it in a projection.
		if (sensitive && clustered != CanClusterUpdates(aggregate)) {
			return false;
		}
		plan->ResolveOperatorTypes();
		return true;
	}

	bool RewriteLateFetch(const MemoBinding &binding, NativeRuleContext &context) {
		auto &plan = fragment->GetPlan();
		if (fragment->boundaries.size() != 1 || fragment->root_partition_estimate) {
			return false;
		}
		auto &memo = context.memo;
		reference<const MemoBinding> source = binding;
		while (!source.get().children.empty()) {
			source = source.get().children.front();
		}
		const auto scan = source.get().expression;
		const auto original_types = plan->types;
		const auto outputs = plan->GetColumnBindings();
		const auto root = plan->type;
		LateMaterialization rewrite(context.optimizer);
		plan = rewrite.Optimize(std::move(plan));
		context.budget.CheckInterrupt();
		if (plan->type == root || plan->children.size() != 1 || plan->children.front()->children.size() != 1) {
			return false;
		}
		plan->ResolveOperatorTypes();
		auto &join = *plan->children.front()->children.front();
		if (join.type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
		    join.Cast<LogicalComparisonJoin>().join_type != JoinType::SEMI ||
		    !DefaultImplementationRules().CanImplement(join) || plan->GetColumnBindings() != outputs ||
		    plan->types != original_types) {
			return false;
		}
		auto &payload = *join.children.front();
		reference<LogicalOperator> selected = *join.children.back();
		while (selected.get().children.size() == 1) {
			selected = *selected.get().children.front();
		}
		if (payload.type != LogicalOperatorType::LOGICAL_GET ||
		    selected.get().type != LogicalOperatorType::LOGICAL_GET || !fragment->GetInputGroup(selected.get())) {
			return false;
		}
		auto &get = payload.Cast<LogicalGet>();
		auto &keys = selected.get().Cast<LogicalGet>();
		// Only the key scan may skip row groups. Fetch every selected row even if ordering keys tie.
		if (keys.row_group_order_options) {
			if (!get.function.set_scan_order) {
				return false;
			}
			get.function.set_scan_order(nullptr, get.bind_data);
		}
		auto &original = memo.GetOperatorSnapshot(scan).GetOperator().Cast<LogicalGet>();
		if (get.GetTable().get() != original.GetTable().get() || keys.GetTable().get() != original.GetTable().get()) {
			return false;
		}
		fragment->boundaries.clear();
		for (auto &leaf : {reference<LogicalOperator>(payload), selected}) {
			auto &node = leaf.get();
			fragment->boundaries.emplace(
			    reinterpret_cast<uintptr_t>(&node),
			    Boundary {GroupId(), node.type, node.GetColumnBindings(), node.types, false, GroupExpressionId()});
		}
		late_scan = scan;
		return true;
	}

	bool GenerateJoinLayout(NativeRuleContext &context) {
		auto &plan = fragment->GetPlan();
		auto &optimizer = context.optimizer;
		const bool filtered = plan->children.front()->type == LogicalOperatorType::LOGICAL_FILTER;
		if (plan->Cast<LogicalAggregate>().groups.empty() && !RestrictCountInput(context, plan)) {
			return false;
		}
		if (filtered) {
			FilterPushdown pushdown(optimizer, FilterPushdown::ProjectionMode::PRESERVE_COMPUTED_EXPRESSIONS);
			plan->children.front() = pushdown.Rewrite(std::move(plan->children.front()));
			plan->ResolveOperatorTypes();
		}
		JoinOrderOptimizer order(optimizer.context);
		plan = order.Optimize(std::move(plan));
		plan->ResolveOperatorTypes();
		ColumnLifetimeAnalyzer lifetime(optimizer, *plan, true);
		lifetime.VisitOperator(*plan);
		plan->ResolveOperatorTypes();
		context.budget.CheckInterrupt();
		BuildProbeSideOptimizer sides(optimizer.context, *plan);
		sides.VisitOperator(*plan);
		plan->ResolveOperatorTypes();
		// Keep compression as a separate alternative on filtered inputs.
		StatisticsPropagator statistics(optimizer, plan,
		                                filtered ? StatisticsPropagationMode::FILTER_SIMPLIFICATION
		                                         : StatisticsPropagationMode::FULL);
		statistics.PropagateStatistics(plan);
		plan->ResolveOperatorTypes();
		// Propagation may prove a branch empty. Only publish layouts retaining every scan.
		idx_t scans = 0;
		vector<reference<LogicalOperator>> pending {*plan};
		while (!pending.empty()) {
			context.budget.CheckInterrupt();
			auto &node = pending.back().get();
			pending.pop_back();
			if (node.children.empty()) {
				if (!fragment->GetInputGroup(node)) {
					return false;
				}
				scans++;
			}
			for (auto &child : node.children) {
				pending.emplace_back(*child);
			}
		}
		return scans == fragment->boundaries.size();
	}

	bool RemoveFixedRestriction(NativeRuleContext &context) {
		auto &plan = fragment->GetPlan();
		auto &group = *plan->children[1]->children[0];
		auto &restriction = group.children[0]->Cast<LogicalComparisonJoin>();
		if (restriction.join_type != JoinType::SEMI) {
			return false;
		}
		// Only the old literal key set may disappear. Never release a demand or table scan.
		reference<LogicalOperator> keys = *restriction.children[1];
		while (!keys.get().children.empty()) {
			context.budget.CheckInterrupt();
			auto &node = keys.get();
			if (node.children.size() != 1 ||
			    (node.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY && !node.expressions.empty())) {
				return false;
			}
			bool safe = true;
			LogicalOperatorVisitor::EnumerateExpressions(node, [&](const unique_ptr<Expression> *expr) {
				safe &= (*expr)->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT ||
				        (node.type != LogicalOperatorType::LOGICAL_EXPRESSION_GET &&
				         DomainExpression::DirectColumn(**expr));
			});
			if (!safe) {
				return false;
			}
			keys = *keys.get().children.front();
		}
		auto anchor = fragment->boundaries.find(reinterpret_cast<uintptr_t>(&keys.get()));
		if (anchor == fragment->boundaries.end() || anchor->second.type != LogicalOperatorType::LOGICAL_DUMMY_SCAN) {
			return false;
		}
		DuplicateEliminatedDomainOptimizer domains(context.optimizer);
		domains.Optimize(plan);
		context.budget.CheckInterrupt();
		if (plan->type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
		    plan->children[1]->type != LogicalOperatorType::LOGICAL_PROJECTION ||
		    plan->children[1]->children[0].get() != &group ||
		    group.children[0]->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
			return false;
		}
		fragment->boundaries.erase(anchor);
		return true;
	}

	static bool ReuseGroupedPayload(unique_ptr<LogicalOperator> &plan, NativeRuleContext &context) {
		if (context.OptimizerDisabled(OptimizerType::MARK_JOIN_SIMPLIFIER)) {
			return false;
		}
		auto &input = plan->children[0];
		auto &mark = input->children[0]->Cast<LogicalComparisonJoin>();
		if (mark.join_type != JoinType::MARK || mark.HasProjectionMap() || !mark.mark_types.empty() ||
		    mark.conditions.size() != 1 || !mark.conditions[0].IsComparison() || input->HasProjectionMap()) {
			return false;
		}
		auto &inner = mark.children[0]->Cast<LogicalComparisonJoin>();
		auto &key = mark.conditions[0].GetLHS();
		if (inner.join_type != JoinType::INNER || inner.HasProjectionMap() ||
		    key.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
		    !ColumnOriginHelper::GetDirectReferenceIndex(key, *inner.children[0]).IsValid()) {
			return false;
		}
		// Simplify only the filter. The aggregate still references the original join bindings.
		MarkJoinSimplifier simplifier(context.optimizer);
		simplifier.Optimize(input);
		if (input->type != LogicalOperatorType::LOGICAL_PROJECTION ||
		    input->children[0]->type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
			return false;
		}
		auto semi = std::move(input->children[0]);
		if (semi->Cast<LogicalComparisonJoin>().join_type != JoinType::SEMI || semi->children[0].get() != &inner) {
			return false;
		}
		// The SEMI key uses only the owner. Move it below the INNER without changing owner multiplicity.
		input = std::move(semi->children[0]);
		semi->children[0] = std::move(inner.children[0]);
		inner.children[0] = std::move(semi);
		plan->ResolveOperatorTypes();
		AggregateReuseOptimizer reuse(context.optimizer);
		reuse.VisitOperator(plan);
		return plan->type == LogicalOperatorType::LOGICAL_PROJECTION;
	}

	unique_ptr<MemoBinding> region;
	vector<reference<MemoBinding>> pending;
	idx_t visited = 0;
	idx_t scans = 0;
	idx_t aggregates = 0;
	bool has_mark = false;

	bool BindRegion(const MemoBinding &binding, NativeRuleContext &context, idx_t limit) {
		auto &memo = context.memo;
		if (!region) {
			region = make_uniq<MemoBinding>();
			region->group = binding.group;
			region->expression = binding.expression;
			pending.emplace_back(*region);
		}
		while (!pending.empty()) {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE) || ++visited > limit) {
				return false;
			}
			auto &node = pending.back().get();
			pending.pop_back();
			node.memo_version = binding.memo_version;
			auto id = node.expression;
			if (!id.IsValid() || memo.GetPartitionedSource(id).IsValid() || memo.GetAuxiliarySource(id).IsValid()) {
				return false;
			}
			auto &snapshot = memo.GetOperatorSnapshot(id);
			auto &op = snapshot.GetOperator();
			if (op.type != LogicalOperatorType::LOGICAL_GET && snapshot.RequiresSeparateEvaluation()) {
				return false;
			}
			switch (op.type) {
			case LogicalOperatorType::LOGICAL_GET:
				scans++;
				if (!memo.GetChildGroups(id).empty()) {
					return false;
				}
				break;
			case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
				aggregates += !op.expressions.empty();
				break;
			case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE: {
				auto &cte = op.Cast<LogicalMaterializedCTE>();
				if (!cte.correlated_columns.empty() || cte.filter_dependency ||
				    cte.column_count != snapshot.GetChildOutputTypes()[0].size()) {
					return false;
				}
				break;
			}
			case LogicalOperatorType::LOGICAL_CTE_REF:
			case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
			case LogicalOperatorType::LOGICAL_PROJECTION:
			case LogicalOperatorType::LOGICAL_FILTER:
				break;
			case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
				has_mark |= op.Cast<LogicalComparisonJoin>().join_type == JoinType::MARK;
				break;
			default:
				return false;
			}
			auto &children = memo.GetChildGroups(id);
			node.children.resize(children.size());
			for (idx_t i = 0; i < children.size(); i++) {
				auto &child = node.children[i];
				child.group = children[i];
				child.expression = memo.TryGetOriginalRepresentativeExpressionId(child.group);
				pending.emplace_back(child);
			}
		}
		return has_mark && scans >= 3 && scans % 2 == 1 && aggregates == 1;
	}

	bool ReuseMaterialized(NativeRuleContext &context) {
		auto &plan = fragment->GetPlan();
		auto &inputs = fragment->boundaries;
		MarkJoinSimplifier simplifier(context.optimizer);
		simplifier.Optimize(plan);
		FilterPushdown pushdown(context.optimizer, FilterPushdown::ProjectionMode::PRESERVE_COMPUTED_EXPRESSIONS);
		plan = pushdown.Rewrite(std::move(plan));
		plan->ResolveOperatorTypes();
		// Pushdown may prove a branch empty. Only aggregate reuse may remove a scan here.
		const auto original_leaves = inputs.size();
		idx_t leaves = 0;
		unordered_map<TableIndex, TableIndex> producers;
		vector<reference<LogicalOperator>> nodes {*plan};
		while (!nodes.empty()) {
			context.budget.CheckInterrupt();
			auto &op = nodes.back().get();
			nodes.pop_back();
			if (op.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
				auto &cte = op.Cast<LogicalMaterializedCTE>();
				auto index = context.optimizer.binder.GenerateTableIndex();
				if (!producers.emplace(cte.table_index, index).second) {
					return false;
				}
				cte.table_index = index;
			} else if (op.type == LogicalOperatorType::LOGICAL_CTE_REF) {
				auto &ref = op.Cast<LogicalCTERef>();
				auto producer = producers.find(ref.cte_index);
				if (producer == producers.end() || ref.correlated_columns || ref.is_recurring) {
					return false;
				}
				ref.cte_index = producer->second;
				if (!inputs.erase(reinterpret_cast<uintptr_t>(&op))) {
					return false;
				}
			} else if (op.children.empty() &&
			           (op.type != LogicalOperatorType::LOGICAL_GET || !fragment->GetInputGroup(op))) {
				return false;
			}
			if (op.children.empty()) {
				leaves++;
			}
			for (auto &child : op.children) {
				nodes.emplace_back(*child);
			}
		}
		if (leaves != original_leaves) {
			return false;
		}
		AggregateReuseOptimizer reuse(context.optimizer);
		reuse.CollectCTEs(*plan);
		reuse.VisitOperator(plan);
		return true;
	}

	bool MergeScans(const MemoBinding &binding, NativeRuleContext &context, OptimizerType type) {
		auto &memo = context.memo;
		auto &inputs = fragment->boundaries;
		const bool reuse = type == OptimizerType::AGGREGATE_REUSE;
		if (!region && inputs.size() != (reuse ? 3 : 2)) {
			return false;
		}
		for (auto &entry : inputs) {
			auto id = entry.second.scan_source;
			if (reuse && !id.IsValid() &&
			    entry.second.type ==
			        (region ? LogicalOperatorType::LOGICAL_CTE_REF : LogicalOperatorType::LOGICAL_EXTENSION_OPERATOR)) {
				continue;
			}
			if (!id.IsValid() || memo.HasMergedScan(id)) {
				return false;
			}
			auto &get = memo.GetOperatorSnapshot(id).GetOperator().Cast<LogicalGet>();
			auto table = get.GetTable();
			if (!table || !table->IsDuckTable() || get.bind_info || get.has_pushed_projection ||
			    ClassifyLogicalOperatorLocalRepeatability(get) != LogicalOperatorRepeatability::REPEATABLE) {
				return false;
			}
		}
		auto &plan = fragment->GetPlan();
		if (reuse) {
			if (region ? !ReuseMaterialized(context) : !ReuseGroupedPayload(plan, context)) {
				return false;
			}
		} else if (type == OptimizerType::SELF_JOIN_AGGREGATE) {
			SelfJoinAggregate rewriter(context.optimizer);
			plan = rewriter.Optimize(std::move(plan));
		} else {
			ScalarAggregateMerger rewriter(context.optimizer);
			rewriter.Optimize(plan);
		}
		context.budget.CheckInterrupt();
		// Native materialized reuse proves one distinct source per table in each join graph.
		reference_map_t<TableCatalogEntry, reference<LogicalGet>> surviving;
		vector<reference<LogicalOperator>> pending {*plan};
		while (!pending.empty()) {
			context.budget.CheckInterrupt();
			auto &node = pending.back().get();
			pending.pop_back();
			if (node.type == LogicalOperatorType::LOGICAL_GET) {
				auto &scan = node.Cast<LogicalGet>();
				auto table = scan.GetTable();
				if (!table || !node.children.empty() || !fragment->GetInputGroup(scan) ||
				    !surviving.emplace(*table, scan).second) {
					return false;
				}
			}
			for (auto &child : node.children) {
				pending.emplace_back(*child);
			}
		}
		if (region ? surviving.size() * 2 != scans + 1 : surviving.size() != 1) {
			return false;
		}
		using Proof = NativeCandidatePlan::ScanPairCertificate;
		pair = make_uniq<Proof>(
		    Proof {memo, binding.expression, memo.GetLogicalExpressionIdentity(binding.expression), {}});
		for (auto it = inputs.begin(); it != inputs.end();) {
			auto removed = it->second.scan_source;
			if (!removed.IsValid()) {
				++it;
				continue;
			}
			auto &original = memo.GetOperatorSnapshot(removed).GetOperator().Cast<LogicalGet>();
			auto match = surviving.find(*original.GetTable());
			if (match == surviving.end()) {
				return false;
			}
			auto &scan = match->second.get();
			auto kept = inputs.find(reinterpret_cast<uintptr_t>(&scan));
			if (kept == it) {
				++it;
				continue;
			}
			auto retained = kept->second.scan_source;
			auto &source = memo.GetOperatorSnapshot(retained).GetOperator().Cast<LogicalGet>();
			auto check = [&]() {
				context.budget.CheckInterrupt();
			};
			if (kept->second.reuse_scan ||
			    (region ? !NativeScanInvocationsEqual(scan, source, check) : !NativeScansEqual(scan, source, check))) {
				return false;
			}
			// Each retained leaf carries exactly one additional evaluation occurrence.
			kept->second.reuse_scan = false;
			pair->matches.push_back({retained, memo.GetLogicalExpressionIdentity(retained), removed,
			                         memo.GetLogicalExpressionIdentity(removed)});
			it = inputs.erase(it);
		}
		return !pair->matches.empty();
	}

	NativeRuleFragment::CopyProgress copy;
	unique_ptr<NativeRuleFragment> fragment;
	optional<NativeCandidatePlan> candidate;
	vector<idx_t> mapping;

	void Run(const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit,
	         FrozenFragmentRewrite rewrite, idx_t maximum_nodes, idx_t maximum_depth,
	         optional<OptimizerType> operation) {
		if (!candidate) {
			if (!fragment) {
				if (operation && *operation == OptimizerType::AGGREGATE_REUSE &&
				    context.memo.GetOperatorSnapshot(binding.expression).GetOperator().type ==
				        LogicalOperatorType::LOGICAL_MATERIALIZED_CTE &&
				    !BindRegion(binding, context, maximum_nodes)) {
					return;
				}
				fragment = NativeRuleFragment::ResumeBindingCopy(
				    context.memo, region ? *region : binding, context.budget, context.optimizer.binder, copy, false,
				    maximum_nodes, maximum_depth,
				    operation &&
				        (*operation == OptimizerType::PARTIAL_AGGREGATE_PUSHDOWN ||
				         *operation == OptimizerType::JOIN_ORDER || *operation == OptimizerType::SELF_JOIN_AGGREGATE ||
				         *operation == OptimizerType::SCALAR_AGGREGATE_MERGE ||
				         *operation == OptimizerType::AGGREGATE_REUSE));
				if (!fragment) {
					return;
				}
				const auto source = fragment->GetPlan()->type;
				bool changed;
				if (!operation) {
					changed = rewrite(context.optimizer, fragment->GetPlan());
				} else if (*operation == OptimizerType::CASE_TO_FILTER_AGGREGATE) {
					changed = RewriteConditional(binding, context);
				} else if (*operation == OptimizerType::LATE_MATERIALIZATION) {
					changed = RewriteLateFetch(binding, context);
				} else if (*operation == OptimizerType::JOIN_ORDER) {
					changed = GenerateJoinLayout(context);
				} else if (*operation == OptimizerType::PARTIAL_AGGREGATE_PUSHDOWN) {
					auto &plan = fragment->GetPlan();
					ColumnLifetimeAnalyzer::ClearProjectionMaps(*plan);
					plan->ResolveOperatorTypes();
					FilterPushdown push(context.optimizer,
					                    FilterPushdown::ProjectionMode::PRESERVE_COMPUTED_EXPRESSIONS);
					plan->children[0] = push.Rewrite(std::move(plan->children[0]));
					plan->ResolveOperatorTypes();
					PartialAggregatePushdown generator(context.optimizer);
					changed = generator.TryGenerateSingleSideCandidate(plan);
				} else if (*operation == OptimizerType::BUILD_SIDE_PROBE_SIDE) {
					auto &join = fragment->GetPlan()->Cast<LogicalComparisonJoin>();
					BuildProbeSideOptimizer::FlipChildren(join);
					join.ResolveOperatorTypes();
					changed = DefaultImplementationRules().CanImplement(join);
				} else if (*operation == OptimizerType::DUPLICATE_ELIMINATED_DOMAIN) {
					changed = RemoveFixedRestriction(context);
				} else {
					changed = MergeScans(binding, context, *operation);
				}
				if (!changed) {
					return;
				}
				if (source == LogicalOperatorType::LOGICAL_DELIM_JOIN &&
				    fragment->GetPlan()->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
					fragment->ReleaseEliminatedDelimScans();
				}
				mapping = fragment->GetOutputMapping();
				if (operation && *operation == OptimizerType::BUILD_SIDE_PROBE_SIDE) {
					auto &join = fragment->GetPlan()->Cast<LogicalComparisonJoin>();
					// Semi and anti joins still emit the same side. Other joins exchanged their output blocks.
					if (join.join_type != JoinType::RIGHT_SEMI && join.join_type != JoinType::RIGHT_ANTI) {
						const auto width = join.right_projection_map.empty() ? join.children[1]->types.size()
						                                                     : join.right_projection_map.size();
						if (width > mapping.size()) {
							throw InternalException("Join orientation lost an output block");
						}
						std::rotate(mapping.begin(), mapping.begin() + width, mapping.end());
					}
				}
			}
			candidate = fragment->ResumeCandidateCapture();
			if (!candidate) {
				return;
			}
			if (late_scan.IsValid()) {
				auto &memo = context.memo;
				auto input = memo.GetExpressionGroup(late_scan);
				using Proof = NativeCandidatePlan::AuxiliaryCertificate;
				candidate->auxiliary = make_uniq<Proof>(
				    Proof {memo, binding.expression, memo.GetLogicalExpressionIdentity(binding.expression),
				           binding.group, memo.GetLogicalMembersVersion(binding.group).group_identity, input,
				           memo.GetLogicalMembersVersion(input).group_identity, CandidateExpressionId(0), mapping,
				           late_scan, memo.GetLogicalExpressionIdentity(late_scan)});
			}
			candidate->scan_pair = std::move(pair);
			fragment.reset();
		}
		emit.TryEmitPreparedPlan(*candidate, mapping);
	}
};

namespace {
enum class CTERewrite : uint8_t { INLINE_EMPTY, INLINE_SINGLE, RESTRICT };

struct CTEGeneration {
	explicit CTEGeneration(CTERewrite rewrite_p) : rewrite(rewrite_p) {
	}
	const CTERewrite rewrite;
	TableIndex restricted_index;
	vector<unique_ptr<Expression>> predicates;
	vector<GroupId> producer;

	struct Frame {
		explicit Frame(GroupId group_p) : group(group_p) {
		}
		GroupId group;
		vector<NativeCandidateInput> inputs;
	};

	vector<Frame> pending;
	NativeCandidatePlan plan;
	vector<idx_t> mapping;
	idx_t visited = 0;
	idx_t consumers = 0;
	bool ready = false;

	bool RequiresMatch(NativeRuleContext &context, const LogicalComparisonJoin &join,
	                   vector<reference<const Expression>> &local) const {
		if (join.join_type == JoinType::SEMI) {
			return true;
		}
		if (join.join_type != JoinType::MARK || pending.size() < 3) {
			return false;
		}
		auto &memo = context.memo;
		auto id = memo.GetOriginalRepresentativeExpressionId(pending[pending.size() - 3].group);
		const auto &parent = memo.GetOperatorSnapshot(id).GetOperator();
		if (parent.type != LogicalOperatorType::LOGICAL_FILTER) {
			return false;
		}
		bool required = false;
		for (auto &expr : parent.expressions) {
			context.budget.CheckInterrupt();
			if (expr->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
				auto &column = expr->Cast<BoundColumnRefExpression>();
				if (!column.Depth() && column.Binding() == ColumnBinding(join.mark_index, ProjectionIndex(0))) {
					required = true;
					continue;
				}
			}
			if (expr->IsVolatile() || expr->CanThrow() || ExpressionBarrier::Contains(*expr)) {
				return false;
			}
			unordered_set<TableIndex> tables;
			LogicalJoin::GetExpressionBindings(*expr, tables);
			if (!tables.count(join.mark_index)) {
				local.push_back(*expr);
			}
		}
		return required;
	}

	unique_ptr<Expression> ConsumerPredicate(NativeRuleContext &context, const vector<ColumnBinding> &bindings,
	                                         const vector<ColumnBinding> &producer_bindings) const {
		if (pending.size() < 2) {
			return nullptr;
		}
		auto &memo = context.memo;
		const auto &parent = pending[pending.size() - 2];
		auto id = memo.GetOriginalRepresentativeExpressionId(parent.group);
		const auto &op = memo.GetOperatorSnapshot(id).GetOperator();
		if (op.type == LogicalOperatorType::LOGICAL_FILTER) {
			return CTEFilterInfo::CopyConsumerFilter(op.Cast<LogicalFilter>(), bindings, producer_bindings, true);
		}
		if (op.type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN || !parent.inputs.empty()) {
			return nullptr;
		}
		const auto &join = op.Cast<LogicalComparisonJoin>();
		vector<reference<const Expression>> local;
		if (join.conditions.size() != 1 || !RequiresMatch(context, join, local)) {
			return nullptr;
		}
		const auto &key = join.conditions.front();
		if (!key.IsComparison() || key.GetLHS().GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
		    key.GetRHS().GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			return nullptr;
		}
		auto &right = key.GetRHS().Cast<BoundColumnRefExpression>();
		vector<unique_ptr<Expression>> guarantees;
		if (right.Depth() ||
		    !context.filter_properties->CollectGuaranteedFilters(memo.GetChildGroups(id)[1], right, guarantees)) {
			return nullptr;
		}
		vector<reference<const Expression>> filters;
		for (auto &expr : guarantees) {
			filters.push_back(*expr);
		}
		LogicalFilter inferred;
		FilterCombiner::GenerateJoinFilters(join.conditions, filters, JoinSide::LEFT, [&](unique_ptr<Expression> expr) {
			inferred.expressions.push_back(std::move(expr));
		});
		for (auto &expr : local) {
			inferred.expressions.push_back(expr.get().Copy());
		}
		return CTEFilterInfo::CopyConsumerFilter(inferred, bindings, producer_bindings, true);
	}

	bool Replace(NativeRuleContext &context, GroupExpressionId owner, GroupExpressionId id, Frame &frame,
	             NativeCandidateInput &result) {
		auto &memo = context.memo;
		const auto &snapshot = memo.GetOperatorSnapshot(id);
		const auto &op = snapshot.GetOperator();
		unique_ptr<LogicalOperator> node;
		if (op.type == LogicalOperatorType::LOGICAL_CTE_REF) {
			auto &ref = op.Cast<LogicalCTERef>();
			const auto &source = memo.GetOperatorSnapshot(owner);
			auto &cte = source.GetOperator().Cast<LogicalMaterializedCTE>();
			if (ref.cte_index != cte.table_index || ref.correlated_columns || ref.is_recurring ||
			    op.types.size() != source.GetChildOutputTypes()[0].size()) {
				return false;
			}
			for (idx_t i = 0; i < op.types.size(); i++) {
				if (!op.types[i].EqualsIncludingCollation(source.GetChildOutputTypes()[0][i])) {
					return false;
				}
			}
			if (rewrite == CTERewrite::RESTRICT) {
				auto predicate =
				    ConsumerPredicate(context, snapshot.GetOutputBindings(), source.GetChildOutputBindings()[0]);
				if (!predicate) {
					return false;
				}
				predicates.push_back(std::move(predicate));
				node = snapshot.CopyOperatorWithoutChildren();
				node->Cast<LogicalCTERef>().cte_index = restricted_index;
			} else if (!consumers) {
				// Keep the producer once, including any scan occurrence behind the empty proof.
				node = LogicalProjection::CreateIdentity(
				    ref.table_index, make_uniq<LogicalEmptyResult>(op.types, source.GetChildOutputBindings()[0]));
				frame.inputs.push_back(NativeCandidateInput::ExistingGroup(memo.GetChildGroups(owner)[0]));
			} else if (rewrite == CTERewrite::INLINE_EMPTY) {
				node = make_uniq<LogicalEmptyResult>(op.types, snapshot.GetOutputBindings());
			} else {
				return false;
			}
			node->ResolveOperatorTypes();
			consumers++;
		} else {
			bool changed = false;
			for (auto &input : frame.inputs) {
				changed |= input.expression.IsValid();
			}
			if (!changed) {
				result = NativeCandidateInput::ExistingGroup(frame.group);
				return true;
			}
			if (snapshot.RequiresSeparateEvaluation() || memo.GetPartitionedSource(id).IsValid() ||
			    memo.GetAuxiliarySource(id).IsValid()) {
				return false;
			}
			node = snapshot.CopyOperatorWithoutChildren();
			for (idx_t i = 0; i < frame.inputs.size(); i++) {
				auto child = make_uniq<LogicalEmptyResult>(snapshot.GetChildOutputTypes()[i],
				                                           snapshot.GetChildOutputBindings()[i]);
				child->ResolveOperatorTypes();
				node->children.push_back(std::move(child));
			}
		}
		auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(node));
		if (captured.snapshot->GetOutputBindings() != snapshot.GetOutputBindings()) {
			return false;
		}
		result = NativeCandidateInput::NewExpression(
		    plan.AddExpression(std::move(captured.snapshot), std::move(frame.inputs)));
		return true;
	}

	void Restrict(const Memo &memo, GroupExpressionId owner, NativeCandidateInput body) {
		const auto &source = memo.GetOperatorSnapshot(owner);
		auto filter = make_uniq<LogicalFilter>(
		    BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_OR, std::move(predicates)));
		filter->SplitPredicates();
		filter->children.push_back(
		    make_uniq<LogicalEmptyResult>(source.GetChildOutputTypes()[0], source.GetChildOutputBindings()[0]));
		filter->ResolveOperatorTypes();
		auto producer_id = plan.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(filter)).snapshot,
		                                      {NativeCandidateInput::ExistingGroup(memo.GetChildGroups(owner)[0])});
		// Distinct producer groups need distinct statistics owners.
		auto cte = source.CopyOperatorWithoutChildren();
		cte->Cast<LogicalMaterializedCTE>().table_index = restricted_index;
		for (idx_t i = 0; i < 2; i++) {
			cte->children.push_back(
			    make_uniq<LogicalEmptyResult>(source.GetChildOutputTypes()[i], source.GetChildOutputBindings()[i]));
		}
		cte->ResolveOperatorTypes();
		plan.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(cte)).snapshot,
		                   {NativeCandidateInput::NewExpression(producer_id), body});
	}

	void Run(const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		auto &memo = context.memo;
		if (!ready && pending.empty()) {
			if (rewrite == CTERewrite::RESTRICT) {
				restricted_index = context.optimizer.binder.GenerateTableIndex();
			}
			pending.emplace_back(memo.GetChildGroups(binding.expression)[1]);
		}
		while (!pending.empty()) {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				return;
			}
			auto &frame = pending.back();
			auto id = memo.TryGetOriginalRepresentativeExpressionId(frame.group);
			if (!id.IsValid()) {
				return;
			}
			auto type = memo.GetOperatorSnapshot(id).GetOperator().type;
			if (type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE ||
			    type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE || type == LogicalOperatorType::LOGICAL_DELIM_JOIN) {
				return;
			}
			auto &children = memo.GetChildGroups(id);
			if (frame.inputs.size() < children.size()) {
				if (++visited >= memo.GetMaximumNodes() || pending.size() >= memo.GetMaximumDepth()) {
					return;
				}
				auto child = children[frame.inputs.size()];
				pending.emplace_back(child);
				continue;
			}
			NativeCandidateInput result;
			if (!Replace(context, binding.expression, id, frame, result)) {
				return;
			}
			pending.pop_back();
			if (!pending.empty()) {
				pending.back().inputs.push_back(result);
			} else if (!consumers) {
				return;
			} else {
				if (rewrite == CTERewrite::RESTRICT) {
					Restrict(memo, binding.expression, result);
				}
				if (rewrite != CTERewrite::INLINE_EMPTY) {
					producer.push_back(memo.GetChildGroups(binding.expression)[0]);
				}
				mapping = memo.GetGroupSlotMapping(memo.GetExpressionGroup(binding.expression), binding.group,
				                                   [&]() { context.budget.CheckInterrupt(); });
				ready = true;
			}
		}
		// Restriction and inlining can skip producer evaluation.
		while (!producer.empty()) {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				return;
			}
			auto id = memo.TryGetOriginalRepresentativeExpressionId(producer.back());
			producer.pop_back();
			if (!id.IsValid() || ++visited >= memo.GetMaximumNodes()) {
				return;
			}
			auto &op = memo.GetOperatorSnapshot(id).GetOperator();
			if (op.type == LogicalOperatorType::LOGICAL_CTE_REF ||
			    op.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE || op.HasLocalSideEffects() ||
			    ClassifyLogicalOperatorLocalRepeatability(op) != LogicalOperatorRepeatability::REPEATABLE) {
				return;
			}
			auto &children = memo.GetChildGroups(id);
			if (children.size() > memo.GetMaximumNodes() - visited - producer.size()) {
				return;
			}
			producer.insert(producer.end(), children.begin(), children.end());
		}
		emit.TryEmitPreparedPlan(plan, mapping);
	}
};

} // namespace

static NativeCandidateEmitter::Generator CreateFragmentGenerator(FrozenFragmentRewrite rewrite, idx_t maximum_nodes,
                                                                 idx_t maximum_depth,
                                                                 optional<OptimizerType> operation) {
	return [=](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		NativeRuleFragment::Generation generation;
		generation.Run(binding, context, emit, rewrite, maximum_nodes, maximum_depth, operation);
		if (context.budget.IsExhausted()) {
			auto saved = make_shared_ptr<NativeRuleFragment::Generation>(std::move(generation));
			emit.Suspend([=](const MemoBinding &next, NativeRuleContext &ctx, NativeCandidateEmitter &out) {
				saved->Run(next, ctx, out, rewrite, maximum_nodes, maximum_depth, operation);
			});
		}
	};
}

NativeCandidateEmitter::Generator CreateFrozenFragmentGenerator(FrozenFragmentRewrite rewrite, idx_t maximum_nodes,
                                                                idx_t maximum_depth) {
	return CreateFragmentGenerator(rewrite, maximum_nodes, maximum_depth, nullopt);
}

NativeRuleDefinition CreateLateMaterializationRule(LogicalOperatorType type) {
	NativeRuleDefinition rule;
	rule.name = type == LogicalOperatorType::LOGICAL_TOP_N ? "late_fetch_top_n" : "late_fetch_limit";
	rule.option = OptimizerType::LATE_MATERIALIZATION;
	rule.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	rule.stage_independent = true;
	rule.pattern = MemoPattern::CreateOperatorPattern(type, {MemoPattern::CreatePartitionInputPattern()});
	rule.root_predicate = [](const LogicalOperator &op) {
		if (op.type == LogicalOperatorType::LOGICAL_TOP_N) {
			return !op.Cast<LogicalTopN>().orders.empty();
		}
		auto &limit = op.Cast<LogicalLimit>();
		return limit.limit_val.Type() == LimitNodeType::CONSTANT_VALUE &&
		       limit.offset_val.Type() == LimitNodeType::CONSTANT_VALUE;
	};
	rule.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		auto &memo = context.memo;
		auto &root = memo.GetOperatorSnapshot(binding.expression).GetOperator();
		if (root.type == LogicalOperatorType::LOGICAL_TOP_N &&
		    root.Cast<LogicalTopN>().limit >
		        Settings::Get<LateMaterializationMaxRowsSetting>(context.optimizer.context)) {
			return false;
		}
		if (context.GetStatistics().HasRecursiveCTE()) {
			return false;
		}
		bool computed_projection = false;
		reference<const MemoBinding> current = binding;
		for (idx_t depth = 0; depth < 64; depth++) {
			context.budget.CheckInterrupt();
			auto id = current.get().expression;
			auto &snapshot = memo.GetOperatorSnapshot(id);
			auto &op = snapshot.GetOperator();
			if (memo.GetAuxiliarySource(id).IsValid() || memo.GetPartitionedSource(id).IsValid()) {
				return false;
			}
			if (op.type == LogicalOperatorType::LOGICAL_GET) {
				auto &get = op.Cast<LogicalGet>();
				auto table = get.GetTable();
				if (!table || !table->IsDuckTable() || !get.function.late_materialization || get.bind_info ||
				    get.has_pushed_projection || get.extra_info.sample_options || get.dynamic_filters ||
				    !get.scan_partition_indices.empty() || memo.HasMergedScan(id) ||
				    ClassifyLogicalOperatorLocalRepeatability(get) != LogicalOperatorRepeatability::REPEATABLE) {
					return false;
				}
				for (auto &column : get.GetColumnIds()) {
					if (column.IsRowIdColumn()) {
						return false;
					}
				}
				return true;
			}
			if (snapshot.RequiresSeparateEvaluation() || current.get().children.size() != 1) {
				return false;
			}
			if (op.type == LogicalOperatorType::LOGICAL_PROJECTION) {
				bool computed = false;
				for (auto &expr : op.expressions) {
					context.budget.CheckInterrupt();
					if (expr->CanThrow()) {
						return false;
					}
					computed |= expr->GetExpressionType() != ExpressionType::BOUND_COLUMN_REF;
				}
				// Inlining through multiple computed layers can multiply the expression tree.
				if (computed && computed_projection) {
					return false;
				}
				computed_projection |= computed;
			}
			current = current.get().children.front();
		}
		return false;
	};
	rule.generate = CreateFragmentGenerator(nullptr, 64, 64, rule.option);
	return rule;
}

static bool IsUnconditionalInnerJoin(const LogicalAnyJoin &join) {
	if (join.join_type != JoinType::INNER || !join.condition ||
	    join.condition->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
		return false;
	}
	const auto &value = join.condition->Cast<BoundConstantExpression>().GetValue();
	return value.type() == LogicalType::BOOLEAN && !value.IsNull() && BooleanValue::Get(value);
}

static bool HasOpaqueJoinInput(const Memo &memo, GroupExpressionId expression, bool check_child_join = true) {
	bool scan = false;
	bool derived = false;
	for (auto child : memo.GetChildGroups(expression)) {
		auto id = memo.TryGetOriginalRepresentativeExpressionId(child);
		if (!id.IsValid()) {
			continue;
		}
		auto type = memo.GetOperatorSnapshot(id).GetOperator().type;
		if (type == LogicalOperatorType::LOGICAL_LIMIT || type == LogicalOperatorType::LOGICAL_TOP_N) {
			return true;
		}
		scan |= type == LogicalOperatorType::LOGICAL_GET;
		if (check_child_join && type == LogicalOperatorType::LOGICAL_ANY_JOIN) {
			derived |= IsUnconditionalInnerJoin(memo.GetOperatorSnapshot(id).GetOperator().Cast<LogicalAnyJoin>());
		}
		// A single opaque leaf also prevents enumeration of the enclosing three-way join.
		if (check_child_join && type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN &&
		    memo.GetOperatorSnapshot(id).GetOperator().Cast<LogicalComparisonJoin>().join_type == JoinType::INNER) {
			derived |= HasOpaqueJoinInput(memo, id, false);
		}
		// A derived table can retain its output projection above the aggregate.
		if (type == LogicalOperatorType::LOGICAL_PROJECTION && memo.GetChildGroups(id).size() == 1) {
			id = memo.TryGetOriginalRepresentativeExpressionId(memo.GetChildGroups(id).front());
			if (!id.IsValid()) {
				continue;
			}
			type = memo.GetOperatorSnapshot(id).GetOperator().type;
		}
		derived |=
		    type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY || type == LogicalOperatorType::LOGICAL_CTE_REF;
	}
	return scan && derived;
}

NativeRuleDefinition CreateJoinOrientationRule() {
	NativeRuleDefinition rule;
	rule.name = "comparison_join_build_side";
	rule.stage_independent = true;
	rule.option = OptimizerType::BUILD_SIDE_PROBE_SIDE;
	rule.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	auto input = MemoPattern::CreateGroupPattern();
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_COMPARISON_JOIN, {input, input});
	rule.original_input_predicate = [](const Memo &memo, GroupExpressionId expression) {
		const auto &join = memo.GetOperatorSnapshot(expression).GetOperator().Cast<LogicalComparisonJoin>();
		if (join.join_type != JoinType::INNER) {
			return true;
		}
		// Exchange opaque inputs as whole groups without reordering their descendants.
		if (HasOpaqueJoinInput(memo, expression)) {
			return true;
		}
		// Ordinary inner joins already compete through the join graph.
		auto left = memo.TryGetOriginalRepresentativeExpressionId(memo.GetChildGroups(expression)[0]);
		if (!left.IsValid()) {
			return false;
		}
		const auto &op = memo.GetOperatorSnapshot(left).GetOperator();
		return op.type == LogicalOperatorType::LOGICAL_CTE_REF && op.Cast<LogicalCTERef>().is_recurring;
	};
	rule.root_predicate = [](const LogicalOperator &op) {
		auto &join = op.Cast<LogicalComparisonJoin>();
		switch (join.join_type) {
		case JoinType::INNER:
		case JoinType::LEFT:
		case JoinType::RIGHT:
		case JoinType::OUTER:
		case JoinType::SEMI:
		case JoinType::ANTI:
			break;
		default:
			return false;
		}
		if (join.conditions.empty() || join.HasArbitraryConditions() || join.filter_pushdown ||
		    join.mark_index.IsValid() || !join.mark_types.empty() || !join.duplicate_eliminated_columns.empty() ||
		    join.delim_flipped || !join.expressions.empty() || op.HasVolatileExpressions()) {
			return false;
		}
		for (auto &condition : join.conditions) {
			if (condition.GetLHS().CanThrow() || condition.GetRHS().CanThrow()) {
				return false;
			}
		}
		return true;
	};
	rule.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		auto &memo = context.memo;
		const auto &join = memo.GetOperatorSnapshot(binding.expression).GetOperator().Cast<LogicalComparisonJoin>();
		// A pushed filter creates a new build input. Never re-exchange a join produced by an exchange.
		if (auto origin = memo.GetExpressionOrigin(binding.expression)) {
			if (origin->intermediate || (join.join_type != JoinType::LEFT && join.join_type != JoinType::ANTI) ||
			    memo.GetOperatorSnapshot(origin->source).GetOperator().type != LogicalOperatorType::LOGICAL_FILTER ||
			    memo.GetExpressionOrigin(origin->source)) {
				return false;
			}
		}
		if (memo.GetPartitionedSource(binding.expression).IsValid() ||
		    memo.GetAuxiliarySource(binding.expression).IsValid()) {
			return false;
		}
		if (join.join_type != JoinType::INNER) {
			return !context.GetStatistics().HasRecursiveCTE();
		}
		if (!join.left_projection_map.empty() || !join.right_projection_map.empty()) {
			return false;
		}
		if (!context.GetStatistics().HasRecursiveCTE()) {
			return HasOpaqueJoinInput(memo, binding.expression);
		}
		// A recurring reader must be on the indexed side.
		auto recurring = [&](GroupId group) {
			auto id = memo.GetRepresentativeExpressionId(group);
			const auto &op = memo.GetOperatorSnapshot(id).GetOperator();
			return op.type == LogicalOperatorType::LOGICAL_CTE_REF && op.Cast<LogicalCTERef>().is_recurring;
		};
		const auto &children = memo.GetChildGroups(binding.expression);
		return recurring(children[0]) && !recurring(children[1]);
	};
	rule.generate = CreateFragmentGenerator(nullptr, 64, 64, rule.option);
	return rule;
}

void RegisterNativeRowNumberRules(NativeRuleRegistry &registry) {
	NativeRuleDefinition rule;
	rule.name = "native_row_number_scan";
	rule.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	rule.option = OptimizerType::ROW_NUMBER_REWRITER;
	rule.pattern = MemoPattern::CreateOperatorPattern(
	    LogicalOperatorType::LOGICAL_WINDOW, {MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_GET)});
	rule.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		return RowNumberRewriter::CanRewrite(
		    context.memo.GetOperatorSnapshot(binding.expression).GetOperator().Cast<LogicalWindow>(),
		    context.memo.GetOperatorSnapshot(binding.children[0].expression).GetOperator().Cast<LogicalGet>());
	};
	rule.generate = NativeCandidatePlan::GenerateRowNumber;
	registry.RegisterBuiltin(std::move(rule));
}

struct CommonSubExpressionGenerationStopped {};

//! Select larger expressions first, preserving first-occurrence order for ties.
struct CommonOccurrenceSelection {
	map<idx_t, vector<idx_t>> by_size;
	idx_t indexed = 0;
	idx_t member = 0;
	idx_t position = 0;
	optional_idx first;
	bool shared = false;
	bool selecting = false;
	bool complete = false;
	map<vector<idx_t>, idx_t> selected;

	bool Covered(const vector<idx_t> &path) const {
		auto previous = selected.upper_bound(path);
		if (previous == selected.begin()) {
			return false;
		}
		const auto &prefix = std::prev(previous)->first;
		return prefix.size() <= path.size() && std::equal(prefix.begin(), prefix.end(), path.begin());
	}

	void Select(CommonSubExpressionAnalysis &analysis, const std::function<void()> &checkpoint) {
		const auto &expressions = analysis.expressions;
		auto select_path = [&](const vector<idx_t> &path, idx_t index) {
			checkpoint();
			selected.emplace(path, index);
			// A selected subtree is copied in full, but only its root is rewritten.
			analysis.root_work.at(path.front()) -= expressions[index].node_count - 1;
		};
		for (; indexed < expressions.size(); indexed++) {
			checkpoint();
			by_size[expressions[indexed].node_count].push_back(indexed);
		}
		while (!by_size.empty()) {
			auto group = std::prev(by_size.end());
			for (; member < group->second.size(); member++) {
				const auto index = group->second[member];
				const auto &nodes = expressions[index].occurrences;
				const auto &conditional = expressions[index].conditional_occurrences;
				for (; position < nodes.size(); position++) {
					if (!selecting) {
						checkpoint();
					}
					const auto path = analysis.paths.GetPath(nodes[position]);
					if (!selecting && Covered(path)) {
						if (position == 0 && nodes.size() == 2) {
							break;
						}
						continue;
					}
					if (!first.IsValid()) {
						// A short-circuited occurrence cannot justify eager evaluation.
						if (!std::binary_search(conditional.begin(), conditional.end(), position)) {
							first = position;
						}
						continue;
					}
					// Keep the current occurrence paid while either path insertion is suspended.
					selecting = true;
					if (!shared) {
						select_path(analysis.paths.GetPath(nodes[first.GetIndex()]), index);
						shared = true;
					}
					select_path(path, index);
					selecting = false;
				}
				position = 0;
				first = optional_idx();
				shared = false;
			}
			member = 0;
			by_size.erase(group);
		}
		complete = true;
	}
};

struct CommonProjectionState {
	TableIndex index;
	vector<ProjectionIndex> class_slots;
	column_binding_map_t<ProjectionIndex> passthrough;
	vector<unique_ptr<Expression>> expressions;
	vector<unique_ptr<Expression>> groups;
	vector<unique_ptr<Expression>> rewritten;
	idx_t checked_inputs = 0;
	idx_t paid = 0;
};

class CommonExpressionProjection {
public:
	CommonExpressionProjection(CommonProjectionState &state, const vector<ColumnBinding> &bindings,
	                           const vector<LogicalType> &types, map<vector<idx_t>, idx_t> &occurrences,
	                           const CommonSubExpressionAnalysis &analysis, const std::function<void()> &checkpoint)
	    : index(state.index), input_types(types), occurrences(occurrences), class_slots(state.class_slots),
	      slot_sources(analysis.aggregate_slot_sources), groups(state.groups), rewritten(state.rewritten),
	      input_slots(analysis.input_slots), passthrough(state.passthrough), expressions(state.expressions) {
		if (input_slots.size() == bindings.size()) {
			return;
		}
		for (auto &i = state.checked_inputs; i < bindings.size(); i++) {
			checkpoint();
			const auto first = input_slots.at(bindings[i]);
			if (i != first && !types[i].EqualsIncludingCollation(types[first])) {
				throw CommonSubExpressionGenerationStopped();
			}
		}
	}

	void RewriteRoot(unique_ptr<Expression> &expression, idx_t root_index) {
		path = {root_index};
		// Keep explicit aliases. A synthetic alias would hide rewritten slot references in EXPLAIN.
		RewriteExpression(expression);
	}

	unique_ptr<LogicalProjection> Finish() {
		auto projection = make_uniq<LogicalProjection>(index, std::move(expressions));
		projection->ResolveOperatorTypesFromChildren();
		return projection;
	}

private:
	void RewriteExpression(unique_ptr<Expression> &expression, optional_ptr<const Expression> parent = nullptr) {
		auto source = slot_sources.find(path);
		if (source != slot_sources.end()) {
			// Analysis numbers grouping keys before aggregate expressions.
			const auto &origin = source->second;
			const auto &aggregate =
			    (origin.front() == path.front() ? *parent : *rewritten.at(origin.front() - groups.size()))
			        .Cast<BoundAggregateExpression>();
			// ExpressionIterator visits arguments, the optional filter, then order keys.
			const auto arguments = aggregate.GetChildren().size();
			if (origin.back() < arguments) {
				expression = aggregate.GetChildren()[origin.back()]->Copy();
			} else if (origin.back() == arguments && aggregate.GetFilter()) {
				expression = aggregate.GetFilter()->Copy();
			} else {
				const auto order = origin.back() - arguments - idx_t(bool(aggregate.GetFilter()));
				if (!aggregate.GetOrderBys() || order >= aggregate.GetOrderBys()->orders.size()) {
					throw InternalException("Missing rewritten source for a shared aggregate slot");
				}
				expression = aggregate.GetOrderBys()->orders[order].expression->Copy();
			}
			return;
		}
		RewriteValue(expression);
	}

	void RewriteValue(unique_ptr<Expression> &expression) {
		auto selected = occurrences.find(path);
		if (selected != occurrences.end()) {
			auto &slot = class_slots.at(selected->second);
			occurrences.erase(selected);
			const auto alias = expression->GetAlias();
			const auto type = expression->GetReturnType();
			if (!slot.IsValid()) {
				slot = ColumnBinding::PushExpression(expressions, std::move(expression));
			}
			expression = make_uniq<BoundColumnRefExpression>(alias, type, ColumnBinding(index, slot));
			return;
		}
		if (expression->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
			auto &column = expression->Cast<BoundColumnRefExpression>();
			auto input = input_slots.find(column.Binding());
			if (column.Depth() || input == input_slots.end()) {
				throw CommonSubExpressionGenerationStopped();
			}
			auto slot = passthrough.find(column.Binding());
			if (slot == passthrough.end()) {
				auto ref = make_uniq<BoundColumnRefExpression>(input_types.at(input->second), column.Binding());
				auto column_index = ColumnBinding::PushExpression(expressions, std::move(ref));
				slot = passthrough.emplace(column.Binding(), column_index).first;
			}
			expression = column.WithBinding(ColumnBinding(index, slot->second));
			return;
		}
		idx_t child_index = 0;
		ExpressionIterator::EnumerateChildren(*expression, [&](unique_ptr<Expression> &child) {
			path.push_back(child_index++);
			RewriteExpression(child, *expression);
			path.pop_back();
		});
	}

	TableIndex index;
	const vector<LogicalType> &input_types;
	map<vector<idx_t>, idx_t> &occurrences;
	vector<ProjectionIndex> &class_slots;
	const map<vector<idx_t>, vector<idx_t>> &slot_sources;
	const vector<unique_ptr<Expression>> &groups;
	const vector<unique_ptr<Expression>> &rewritten;
	const column_binding_map_t<idx_t> &input_slots;
	column_binding_map_t<ProjectionIndex> &passthrough;
	vector<idx_t> path;
	vector<unique_ptr<Expression>> &expressions;
};

struct NativeCandidatePlan::CommonExpressionGeneration {
	MemoExpressionHandle::InputProgress inputs;
	CommonSubExpressionAnalysis analysis;
	CommonOccurrenceSelection selection;

	CommonProjectionState projection_state;
	Memo::SlotMappingProgress walk;
	optional<MemoSlotMapping> slots;
	vector<idx_t> output_mapping;
	optional<NativeCandidatePlan> prepared;

	void Build(const MemoBinding &binding, NativeRuleContext &context, const MemoExpressionHandle &handle,
	           const std::function<void()> &checkpoint) {
		const auto &memo = context.memo;
		const auto version = memo.GetVersion();
		const auto &snapshot = memo.GetOperatorSnapshot(binding.expression);
		const auto &op = handle.GetOperator();
		auto &state = projection_state;
		if (!state.index.IsValid()) {
			state.index = context.optimizer.binder.GenerateTableIndex();
		}
		CommonExpressionProjection builder(state, handle.GetChildBindings().at(0), snapshot.GetChildOutputTypes().at(0),
		                                   selection.selected, analysis, checkpoint);
		auto rewrite = [&](const vector<unique_ptr<Expression>> &sources, vector<unique_ptr<Expression>> &target,
		                   idx_t offset) {
			while (target.size() < sources.size()) {
				const auto &source = *sources[target.size()];
				const auto index = offset + target.size();
				const auto required = analysis.root_work.at(index);
				while (state.paid < required) {
					checkpoint();
					state.paid++;
				}
				auto expression = source.Copy();
				builder.RewriteRoot(expression, index);
				target.push_back(std::move(expression));
				state.paid = 0;
			}
		};
		if (op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			rewrite(op.Cast<LogicalAggregate>().groups, state.groups, 0);
		}
		rewrite(op.expressions, state.rewritten, state.groups.size());
		if (!selection.selected.empty()) {
			throw InternalException("CSE rewrite did not consume all selected occurrences");
		}
		auto parent = snapshot.CopyOperatorWithExpressions(std::move(state.rewritten), std::move(state.groups));
		auto projection = builder.Finish();
		auto bindings = projection->GetColumnBindings();
		auto types = projection->types;
		NativeCandidatePlan plan;
		auto child = plan.AddExpression(
		    NativeOperatorSnapshot::CaptureColumnLifetimeOperator(
		        std::move(projection), bindings, snapshot.GetChildOutputBindings(), snapshot.GetChildOutputTypes()),
		    {NativeCandidateInput::ExistingGroup(handle.GetChildGroup(0))});
		plan.AddExpression(
		    NativeOperatorSnapshot::CaptureColumnLifetimeOperator(std::move(parent), snapshot.GetOutputBindings(),
		                                                          {std::move(bindings)}, {std::move(types)}),
		    {NativeCandidateInput::NewExpression(child)});
		plan.InheritRootPartitionEstimate(memo, binding.expression);
		if (snapshot.RequiresSeparateEvaluation()) {
			// Only deterministic subtrees moved. Preserve the original volatile roots in output order.
			if (op.type != LogicalOperatorType::LOGICAL_PROJECTION ||
			    plan.expressions.front().snapshot->RequiresSeparateEvaluation() ||
			    !plan.RootSnapshot().RequiresSeparateEvaluation()) {
				throw InternalException("Common expression rewrite moved a volatile occurrence");
			}
			plan.volatile_projection = make_uniq<ProjectionCertificate>(ProjectionCertificate {
			    memo, binding.expression, memo.GetLogicalExpressionIdentity(binding.expression)});
		}
		if (memo.GetVersion() != version) {
			throw InternalException("Memo changed during common expression candidate preparation");
		}
		prepared = std::move(plan);
	}

	void operator()(const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		const auto handle =
		    MemoExpressionHandle::Attach(context.memo, binding.group, binding.expression, context.budget, inputs);
		if (!handle) {
			return;
		}
		const std::function<void()> checkpoint = [&]() {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				throw CommonSubExpressionGenerationStopped();
			}
		};
		try {
			if (!selection.complete && analysis.expressions.empty()) {
				auto result = handle->AnalyzeCommonSubExpressions(inputs);
				if (!result || result->expressions.empty() ||
				    (handle->GetOperator().type != LogicalOperatorType::LOGICAL_PROJECTION &&
				     context.memo.GetOperatorSnapshot(binding.expression).RequiresSeparateEvaluation())) {
					return;
				}
				analysis = std::move(*result);
			}
			if (!selection.complete) {
				selection.Select(analysis, checkpoint);
				if (selection.selected.empty()) {
					return;
				}
				// Rewriting resumes from the selected paths and class slots alone.
				projection_state.class_slots.resize(analysis.expressions.size());
				analysis.paths = CSEPathIndex();
				vector<CommonSubExpression>().swap(analysis.expressions);
			}
			if (!prepared) {
				Build(binding, context, *handle, checkpoint);
				analysis = CommonSubExpressionAnalysis();
				projection_state = CommonProjectionState();
			}
			if (!slots) {
				const auto &memo = context.memo;
				const auto owner = memo.GetExpressionGroup(binding.expression);
				slots = memo.GetSlotMapping(owner, memo.ResolveGroup(owner), checkpoint, walk);
			}
			while (output_mapping.size() < slots->GetColumnCount()) {
				checkpoint();
				output_mapping.push_back(slots->GetTarget(output_mapping.size()));
			}
			emit.TryEmitPreparedPlan(*prepared, output_mapping);
		} catch (const CommonSubExpressionGenerationStopped &) {
		}
	}
};

void NativeCandidatePlan::GenerateCommonExpressionProjection(const MemoBinding &binding, NativeRuleContext &context,
                                                             NativeCandidateEmitter &emit) {
	CommonExpressionGeneration generation;
	generation(binding, context, emit);
	if (context.budget.IsExhausted()) {
		auto saved = make_shared_ptr<CommonExpressionGeneration>(std::move(generation));
		emit.Suspend([saved](const MemoBinding &next, NativeRuleContext &ctx, NativeCandidateEmitter &out) {
			(*saved)(next, ctx, out);
		});
	}
}

// Follow one unconditional input through scalar calls with constant arguments.
static optional<reference<unique_ptr<Expression>>> FilterConversion(unique_ptr<Expression> &root) {
	reference<unique_ptr<Expression>> current = root;
	while (true) {
		auto &expr = *current.get();
		if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION || ExpressionBarrier::IsBarrier(expr)) {
			return nullopt;
		}
		auto &function = expr.Cast<BoundFunctionExpression>();
		if (function.Function().GetStability() == FunctionStability::VOLATILE ||
		    function.Function().RequiresOrderedExecution()) {
			return nullopt;
		}
		auto source = GetStringScanSource(expr, 0);
		if (source.column && source.case_conversions && !source.column->Depth() && !expr.CanThrow()) {
			return current;
		}
		auto &children = function.GetChildrenMutable();
		bool found = false;
		for (auto &child : children) {
			if (child->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
				continue;
			}
			if (found) {
				return nullopt;
			}
			found = true;
			current = child;
		}
		if (!found) {
			return nullopt;
		}
	}
}

static bool ShareFilterConversion(Optimizer &optimizer, unique_ptr<LogicalOperator> &plan) {
	auto &filter = plan->children.front()->Cast<LogicalFilter>();
	if (!filter.projection_map.empty() || filter.project_none || filter.expressions.size() != 1) {
		return false;
	}
	auto &output = plan->expressions.front();
	auto &input = plan->type == LogicalOperatorType::LOGICAL_PROJECTION
	                  ? output
	                  : output->Cast<BoundAggregateExpression>().GetChildrenMutable().front();
	auto upper = FilterConversion(input);
	auto lower = FilterConversion(filter.expressions.front());
	if (!upper || !lower || !SharedExpressionEquality {}(*upper->get(), *lower->get())) {
		return false;
	}
	auto index = optimizer.binder.GenerateTableIndex();
	auto binding = ColumnBinding(index, ProjectionIndex(0));
	auto &conversion = *lower->get();
	auto predicate = make_uniq<BoundColumnRefExpression>(conversion.GetAlias(), conversion.GetReturnType(), binding);
	auto consumer = make_uniq<BoundColumnRefExpression>(upper->get()->GetAlias(), conversion.GetReturnType(), binding);
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(std::move(lower->get()));
	lower->get() = std::move(predicate);
	upper->get() = std::move(consumer);
	auto projection = make_uniq<LogicalProjection>(index, std::move(expressions));
	projection->AddChild(std::move(filter.children.front()));
	filter.children.front() = std::move(projection);
	plan->ResolveOperatorTypes();
	return true;
}

static NativeRuleDefinition FilterConversionRule(LogicalOperatorType type) {
	NativeRuleDefinition rule;
	rule.name = "filter_conversion_" + LogicalOperatorToString(type);
	rule.option = OptimizerType::COMMON_SUBEXPRESSIONS;
	rule.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	auto filter =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER, {MemoPattern::CreateGroupPattern()});
	rule.pattern = MemoPattern::CreateOperatorPattern(type, {filter});
	rule.root_predicate = [](const LogicalOperator &op) {
		if (op.expressions.size() != 1) {
			return false;
		}
		if (op.type == LogicalOperatorType::LOGICAL_PROJECTION) {
			return op.expressions.front()->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION;
		}
		auto &aggregate = op.Cast<LogicalAggregate>();
		auto &expr = op.expressions.front()->Cast<BoundAggregateExpression>();
		return aggregate.groups.empty() && aggregate.grouping_sets.empty() && !expr.IsDistinct() && !expr.GetFilter() &&
		       !expr.GetOrderBys() && expr.GetChildren().size() == 1 &&
		       expr.GetChildren().front()->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION;
	};
	rule.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		auto &memo = context.memo;
		const auto &filter = binding.children.front();
		auto scan = memo.TryGetOriginalRepresentativeExpressionId(filter.children.front().group);
		if (!scan.IsValid() || memo.GetOperatorSnapshot(scan).GetOperator().type != LogicalOperatorType::LOGICAL_GET ||
		    !memo.GetChildGroups(scan).empty() || memo.GetPartitionedSource(scan).IsValid() ||
		    memo.GetAuxiliarySource(scan).IsValid()) {
			return false;
		}
		for (auto id : {binding.expression, filter.expression}) {
			if (memo.GetPartitionedSource(id).IsValid() || memo.GetAuxiliarySource(id).IsValid() ||
			    memo.GetOperatorSnapshot(id).RequiresSeparateEvaluation()) {
				return false;
			}
		}
		return true;
	};
	rule.generate = CreateFrozenFragmentGenerator(ShareFilterConversion, 4, 4);
	return rule;
}

void RegisterNativeCommonSubExpressionRules(NativeRuleRegistry &registry) {
	for (const auto type :
	     {LogicalOperatorType::LOGICAL_PROJECTION, LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY}) {
		NativeRuleDefinition rule;
		rule.name = "native_cse_" + LogicalOperatorToString(type);
		rule.option = OptimizerType::COMMON_SUBEXPRESSIONS;
		rule.root_predicate = CommonSubExpressionOptimizer::MayHaveCommonSubExpressions;
		rule.dependency = NativeRuleDependency::BINDING_LAYOUTS;
		rule.pattern = MemoPattern::CreateOperatorPattern(type, {MemoPattern::CreateGroupPattern()});
		rule.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
			return !context.memo.GetPartitionedSource(binding.expression).IsValid() &&
			       !context.memo.GetAuxiliarySource(binding.expression).IsValid();
		};
		rule.generate = NativeCandidatePlan::GenerateCommonExpressionProjection;
		registry.RegisterBuiltin(std::move(rule));
	}

	for (auto rewrite : {CTERewrite::INLINE_EMPTY, CTERewrite::INLINE_SINGLE, CTERewrite::RESTRICT}) {
		const bool empty = rewrite == CTERewrite::INLINE_EMPTY;
		NativeRuleDefinition rule;
		rule.name = rewrite == CTERewrite::RESTRICT ? "restrict_cte" : empty ? "inline_empty_cte" : "inline_single_cte";
		rule.option = rewrite == CTERewrite::RESTRICT ? OptimizerType::CTE_FILTER_PUSHER : OptimizerType::CTE_INLINING;
		rule.dependency = rewrite == CTERewrite::RESTRICT ? NativeRuleDependency::BINDING_FILTER_PROPERTIES
		                                                  : NativeRuleDependency::BINDING_REGION;
		rule.pattern = MemoPattern::CreateOperatorPattern(
		    LogicalOperatorType::LOGICAL_MATERIALIZED_CTE,
		    {empty ? MemoPattern::CreateEmptyInputPattern() : MemoPattern::CreateGroupPattern(),
		     MemoPattern::CreateGroupPattern()});
		if (rewrite == CTERewrite::RESTRICT) {
			rule.root_predicate = [](const LogicalOperator &op) {
				const auto &cte = op.Cast<LogicalMaterializedCTE>();
				return !cte.correlated_columns.size() && !cte.filter_dependency;
			};
		} else {
			rule.root_predicate = [](const LogicalOperator &op) {
				const auto &cte = op.Cast<LogicalMaterializedCTE>();
				return cte.materialize != CTEMaterialize::CTE_MATERIALIZE_ALWAYS && !cte.correlated_columns.size() &&
				       !cte.filter_dependency;
			};
		}
		rule.legal = [rewrite](const MemoBinding &binding, NativeRuleContext &context) {
			if (rewrite == CTERewrite::RESTRICT) {
				if (context.OptimizerDisabled(OptimizerType::FILTER_PUSHDOWN)) {
					return false;
				}
				// Aggregation staging exposes new consumer filters. A restriction itself originates at a CTE.
				auto origin = context.memo.GetExpressionOrigin(binding.expression);
				return !origin ||
				       (!origin->intermediate && context.memo.GetOperatorSnapshot(origin->source).GetOperator().type ==
				                                     LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);
			}
			reference<const MemoBinding> input = binding.children[0];
			while (!input.get().children.empty()) {
				context.budget.CheckInterrupt();
				const auto &snapshot = context.memo.GetOperatorSnapshot(input.get().expression);
				if (snapshot.RequiresSeparateEvaluation()) {
					return false;
				}
				auto &op = snapshot.GetOperator();
				if (op.type == LogicalOperatorType::LOGICAL_LIMIT) {
					auto &limit = op.Cast<LogicalLimit>();
					auto fixed = [](const BoundLimitNode &value) {
						return value.Type() == LimitNodeType::UNSET || value.Type() == LimitNodeType::CONSTANT_VALUE;
					};
					if (!fixed(limit.limit_val) || !fixed(limit.offset_val)) {
						return false;
					}
				}
				input = input.get().children[0];
			}
			return true;
		};
		rule.generate = [rewrite](const MemoBinding &binding, NativeRuleContext &context,
		                          NativeCandidateEmitter &emit) {
			auto state = make_shared_ptr<CTEGeneration>(rewrite);
			state->Run(binding, context, emit);
			if (context.budget.IsExhausted()) {
				emit.Suspend([state](const MemoBinding &next, NativeRuleContext &ctx, NativeCandidateEmitter &out) {
					state->Run(next, ctx, out);
				});
			}
		};
		registry.RegisterBuiltin(std::move(rule));
	}

	registry.RegisterBuiltin(FilterConversionRule(LogicalOperatorType::LOGICAL_PROJECTION));
	registry.RegisterBuiltin(FilterConversionRule(LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY));

	const auto branch_rule = RuleId(registry.GetRuleCount());
	for (auto layout : {SharedAggregateLayout::BRANCH_OUTPUT, SharedAggregateLayout::AGGREGATE_OUTPUT}) {
		NativeRuleDefinition shared;
		shared.name = layout == SharedAggregateLayout::BRANCH_OUTPUT ? "common_subplan_aggregate"
		                                                             : "common_subplan_aggregate_inputs";
		shared.option = OptimizerType::COMMON_SUBPLAN;
		shared.dependency = NativeRuleDependency::BINDING_REGION;
		shared.pattern = MemoPattern::CreateSharedAggregatePattern();
		const auto rule = RuleId(registry.GetRuleCount());
		shared.legal = [layout, branch_rule, rule](const MemoBinding &binding, NativeRuleContext &context) {
			auto origin = context.memo.GetExpressionOrigin(binding.expression);
			if (!origin) {
				return true;
			}
			// Only the aggregate output rule extends a previously shared plan.
			if (layout != SharedAggregateLayout::AGGREGATE_OUTPUT || !origin->intermediate ||
			    (origin->rule != branch_rule && origin->rule != rule)) {
				return false;
			}
			const auto &inputs = context.memo.GetChildGroups(binding.expression);
			if (inputs.size() >= 4) {
				return true;
			}
			// A nested input can contain both an earlier consumer and an unmatched aggregate.
			for (auto input : inputs) {
				if (context.memo.IsOriginalSharingPath(input)) {
					return true;
				}
			}
			return false;
		};
		shared.generate = [layout](const MemoBinding &binding, NativeRuleContext &context,
		                           NativeCandidateEmitter &emit) {
			NativeCandidatePlan::GenerateSharedAggregate(binding, context, emit, layout);
		};
		registry.RegisterBuiltin(std::move(shared));
	}
}

static bool MatchesJoinLayout(const LogicalOperator &op, bool filtered) {
	auto &aggr = op.Cast<LogicalAggregate>();
	if (aggr.groups.empty()) {
		return filtered && ScalarCountColumn(op);
	}
	if (aggr.preserve_input_order || aggr.grouping_sets.size() > 1 || !aggr.grouping_functions.empty()) {
		return false;
	}
	bool sensitive = false;
	for (auto &expr : op.expressions) {
		auto &bound = expr->Cast<BoundAggregateExpression>();
		if (bound.IsDistinct() || bound.GetOrderBys() || bound.GetFilter() ||
		    bound.StateExportMode() != AggregateStateExportMode::NONE) {
			return false;
		}
		if (filtered && bound.Function().GetOrderDependent() != AggregateOrderDependent::NOT_ORDER_DEPENDENT) {
			return false;
		}
		sensitive |= OrderSensitiveFloat(bound);
	}
	return filtered ? !op.expressions.empty() : sensitive;
}

bool MatchesGroupedJoinLayout(const LogicalOperator &op) {
	return MatchesJoinLayout(op, false);
}

namespace {
struct JoinLayoutCheck {
	bool scalar;
	vector<reference<const MemoBinding>> pending;
	bool entered = false;
	idx_t leaves = 1;
	idx_t splits = 3;
	idx_t nodes = 0;
	idx_t paid = 0;

	bool operator()(NativeRuleContext &context) {
		auto step = [&]() {
			return context.budget.TryConsumeWork(SearchWork::GENERATE);
		};
		while (!pending.empty()) {
			auto &current = pending.back().get();
			if (!entered) {
				if (!step() || !current.expression.IsValid()) {
					return false;
				}
				++nodes;
				entered = true;
			}
			auto &snapshot = context.memo.GetOperatorSnapshot(current.expression);
			if (!snapshot.IsLocalRewriteSafe(step)) {
				return false;
			}
			auto &op = snapshot.GetOperator();
			if (op.type == LogicalOperatorType::LOGICAL_GET) {
				if (op.Cast<LogicalGet>().function.stability == FunctionStability::VOLATILE) {
					return false;
				}
			} else if (op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
				// Each binary join adds one leaf. A filter adds work but no join inputs.
				if (++leaves > 8) {
					return false;
				}
				splits *= 3;
				auto &join = op.Cast<LogicalComparisonJoin>();
				const bool allowed = scalar ? join.join_type == JoinType::LEFT || join.join_type == JoinType::RIGHT
				                            : join.join_type == JoinType::INNER;
				if (!allowed || join.HasProjectionMap() || !join.expressions.empty() ||
				    (scalar ? join.conditions.empty() : join.conditions.size() != 1)) {
					return false;
				}
				// One strict conjunct proves a non-NULL key on every real match.
				bool has_null_rejecting_key = false;
				for (auto &key : join.conditions) {
					context.budget.CheckInterrupt();
					if (!key.IsComparison() || (!scalar && key.GetComparisonType() != ExpressionType::COMPARE_EQUAL) ||
					    !DomainExpression::DirectColumn(key.GetLHS()) ||
					    !DomainExpression::DirectColumn(key.GetRHS())) {
						return false;
					}
					has_null_rejecting_key |= JoinSimplification::FiltersNulls(key.GetComparisonType());
				}
				if (scalar && !has_null_rejecting_key) {
					return false;
				}
			}
			pending.pop_back();
			entered = false;
			for (auto &child : current.children) {
				pending.push_back(child);
			}
		}
		// Each leaf is on the left, on the right or outside a split. Reserve the local passes before copying.
		const auto work = splits + 4 * nodes;
		if (scalar ? leaves != 2 : leaves < 3) {
			return false;
		}
		for (; paid < work; paid++) {
			if (!step()) {
				return false;
			}
		}
		return true;
	}
};
} // namespace

static bool CanGenerateJoinLayout(const MemoBinding &binding, NativeRuleContext &context) {
	if (context.OptimizerDisabled(OptimizerType::COLUMN_LIFETIME) ||
	    context.OptimizerDisabled(OptimizerType::BUILD_SIDE_PROBE_SIDE) ||
	    context.OptimizerDisabled(OptimizerType::STATISTICS_PROPAGATION) ||
	    context.OptimizerDisabled(OptimizerType::FILTER_PUSHDOWN) || context.GetStatistics().HasRecursiveCTE()) {
		return false;
	}
	auto &aggregate = context.memo.GetOperatorSnapshot(binding.expression).GetOperator().Cast<LogicalAggregate>();
	const bool scalar = aggregate.groups.empty();
	if (scalar && context.OptimizerDisabled(OptimizerType::OUTER_JOIN_SIMPLIFICATION)) {
		return false;
	}
	return CheckNativeBinding(context, JoinLayoutCheck {scalar, {binding}});
}

static bool MatchesPartialAggregate(const LogicalOperator &op, bool single_side) {
	auto &aggr = op.Cast<LogicalAggregate>();
	if (aggr.preserve_input_order || aggr.groups.empty() || aggr.expressions.empty() ||
	    (!single_side && aggr.grouping_sets.size() > 1) || !aggr.grouping_functions.empty()) {
		return false;
	}
	for (auto &expr : aggr.expressions) {
		auto &bound = expr->Cast<BoundAggregateExpression>();
		// Combining floating partial states by join key can change even HAVING membership.
		if (OrderSensitiveFloat(bound)) {
			return false;
		}
		if (bound.IsDistinct() || (!single_side && bound.GetFilter()) || bound.GetOrderBys() ||
		    bound.GetChildren().size() > 1 ||
		    (!single_side && bound.StateExportMode() != AggregateStateExportMode::NONE)) {
			return false;
		}
	}
	return true;
}

bool MatchesAggregateDomain(const LogicalOperator &op, bool demand_left) {
	auto &join = op.Cast<LogicalComparisonJoin>();
	if ((join.join_type != JoinType::INNER && (!demand_left || join.join_type != JoinType::LEFT)) ||
	    join.conditions.size() != 1 || !join.expressions.empty() || !join.duplicate_eliminated_columns.empty()) {
		return false;
	}
	auto &key = join.conditions.front();
	idx_t range_count = 0;
	return join.HasEquality(range_count) && DomainExpression::DirectColumn(key.GetLHS()) &&
	       DomainExpression::DirectColumn(key.GetRHS()) &&
	       key.GetLHS().GetReturnType().EqualsIncludingCollation(key.GetRHS().GetReturnType());
}

vector<RuleId> RegisterNativeAggregateRules(NativeRuleRegistry &registry) {
	vector<RuleId> ids;
	NativeRuleDefinition rule;
	rule.name = "single_side_aggregate_pushdown";
	rule.stage_independent = true;
	rule.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	rule.option = OptimizerType::PARTIAL_AGGREGATE_PUSHDOWN;
	auto scan = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_GET);
	auto join = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_COMPARISON_JOIN, {scan, scan});
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY,
	                                                  {MemoPattern::CreateProjectedJoinPattern({scan, scan}, true)});
	rule.root_predicate = [](const LogicalOperator &op) {
		return MatchesPartialAggregate(op, true) && !op.HasVolatileExpressions();
	};
	rule.legal = [](const MemoBinding &, NativeRuleContext &) {
		return true;
	};
	auto plain = CreateFrozenFragmentGenerator(
	    [](Optimizer &optimizer, unique_ptr<LogicalOperator> &plan) {
		    PartialAggregatePushdown generator(optimizer);
		    return generator.TryGenerateSingleSideCandidate(plan);
	    },
	    64, 64);
	auto filtered = CreateFragmentGenerator(nullptr, 64, 64, rule.option);
	rule.generate = [plain, filtered](const MemoBinding &binding, NativeRuleContext &context,
	                                  NativeCandidateEmitter &emit) {
		reference<const MemoBinding> current = binding.children.front();
		while (current.get().children.size() == 1) {
			auto &node = context.memo.GetOperatorSnapshot(current.get().expression).GetOperator();
			if (node.type == LogicalOperatorType::LOGICAL_FILTER) {
				if (context.OptimizerDisabled(OptimizerType::FILTER_PUSHDOWN) ||
				    context.GetStatistics().HasRecursiveCTE()) {
					return;
				}
				auto &input = current.get().children.front();
				auto &join = context.memo.GetOperatorSnapshot(input.expression).GetOperator();
				if (join.type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
				    join.Cast<LogicalComparisonJoin>().join_type != JoinType::INNER) {
					return;
				}
				auto safe = [&](const MemoBinding &part) {
					return context.memo.GetOperatorSnapshot(part.expression).IsLocalRewriteSafe([&]() {
						return context.budget.TryConsumeWork(SearchWork::GENERATE);
					});
				};
				if (!safe(current.get()) || !safe(input)) {
					return;
				}
				for (auto &child : input.children) {
					if (!safe(child) || context.memo.GetOperatorSnapshot(child.expression)
					                            .GetOperator()
					                            .Cast<LogicalGet>()
					                            .function.stability == FunctionStability::VOLATILE) {
						return;
					}
				}
				filtered(binding, context, emit);
				return;
			}
			current = current.get().children.front();
		}
		plain(binding, context, emit);
	};
	ids.push_back(registry.RegisterBuiltin(std::move(rule)));

	NativeRuleDefinition functions;
	functions.name = "native_aggregate_functions";
	functions.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	functions.option = OptimizerType::AGGREGATE_FUNCTION_REWRITER;
	functions.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY,
	                                                       {MemoPattern::CreateGroupPattern()});
	functions.root_predicate = [](const LogicalOperator &op) {
		return MatchesAggregateFunctions(op, false);
	};
	functions.legal = [](const MemoBinding &, NativeRuleContext &) {
		return true;
	};
	functions.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		GenerateUnaryAggregate(binding, context, emit, AggregateFunctionGeneration(binding.expression, false));
	};
	NativeRuleDefinition input_functions = functions;
	input_functions.root_predicate = [](const LogicalOperator &op) {
		return MatchesAggregateFunctions(op, true);
	};
	input_functions.name = "native_aggregate_input_functions";
	input_functions.dependency = NativeRuleDependency::BINDING_STATISTICS;
	input_functions.statistics_boundary_type = LogicalOperatorType::LOGICAL_CTE_REF;
	input_functions.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY,
	                                                             {MemoPattern::CreateAggregateInputPattern()});
	input_functions.generate = [](const MemoBinding &binding, NativeRuleContext &context,
	                              NativeCandidateEmitter &emit) {
		GenerateUnaryAggregate(binding, context, emit, AggregateFunctionGeneration(binding.expression, true));
	};
	ids.push_back(registry.RegisterBuiltin(std::move(functions)));

	NativeRuleDefinition distinct;
	distinct.name = "native_distinct_aggregate_stages";
	distinct.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	distinct.stage_independent = true;
	distinct.option = OptimizerType::DISTINCT_AGGREGATE_REWRITE;
	distinct.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY,
	                                                      {MemoPattern::CreateGroupPattern()});
	distinct.root_predicate = [](const LogicalOperator &op) {
		if (op.HasVolatileExpressions() || op.HasLocalSideEffects()) {
			return false;
		}
		for (auto &expr : op.expressions) {
			if (expr->Cast<BoundAggregateExpression>().IsDistinct()) {
				return true;
			}
		}
		return false;
	};
	distinct.legal = [](const MemoBinding &, NativeRuleContext &) {
		return true;
	};
	distinct.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		GenerateUnaryAggregate(binding, context, emit, DistinctAggregateGeneration());
	};
	ids.push_back(registry.RegisterBuiltin(std::move(distinct)));
	ids.push_back(registry.RegisterBuiltin(std::move(input_functions)));

	NativeRuleDefinition common;
	common.name = "native_common_aggregate";
	common.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	common.option = OptimizerType::COMMON_AGGREGATE;
	common.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                    {MemoPattern::CreateProjectionAggregatePattern()});
	common.legal = AggregateMatchPreservesEvaluation<true>;
	common.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		GenerateUnaryAggregate(binding, context, emit, CommonAggregateGeneration());
	};
	ids.push_back(registry.RegisterBuiltin(std::move(common)));

	NativeRuleDefinition statistics;
	statistics.name = "native_aggregate_statistics";
	statistics.dependency = NativeRuleDependency::BINDING_STATISTICS;
	statistics.statistics_boundary_type = LogicalOperatorType::LOGICAL_CTE_REF;
	statistics.option = OptimizerType::STATISTICS_PROPAGATION;
	statistics.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY,
	                                                        {MemoPattern::CreateAggregateInputPattern()});
	statistics.root_predicate = [](const LogicalOperator &op) {
		if (op.HasVolatileExpressions() || op.HasLocalSideEffects()) {
			return false;
		}
		for (auto &expr : op.expressions) {
			if (expr->Cast<BoundAggregateExpression>().Function().GetCallbacks().HasStatisticsCallback()) {
				return true;
			}
		}
		return CanFoldPartitionAggregates(op);
	};
	statistics.legal = [](const MemoBinding &, NativeRuleContext &) {
		return true;
	};
	statistics.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		GenerateUnaryAggregate(binding, context, emit, AggregateStatisticsGeneration(binding.children.at(0).group));
	};
	ids.push_back(registry.RegisterBuiltin(std::move(statistics)));

	NativeRuleDefinition unused;
	unused.name = "native_unused_aggregate";
	unused.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	unused.option = OptimizerType::UNUSED_COLUMNS;
	unused.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                    {MemoPattern::CreateAggregateOutputPattern()});
	unused.legal = AggregateMatchPreservesEvaluation<>;
	unused.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		GenerateUnaryAggregate(binding, context, emit, UnusedAggregateGeneration());
	};
	ids.push_back(registry.RegisterBuiltin(std::move(unused)));
	auto project = [](MemoPattern input) {
		return MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION, {std::move(input)});
	};
	auto aggregate = [](MemoPattern input) {
		return MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY,
		                                          {std::move(input)});
	};
	auto filter = [](MemoPattern input) {
		return MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER, {std::move(input)});
	};
	auto add_pair = [&](const string &name, OptimizerType option, MemoPattern pattern) {
		NativeRuleDefinition pair;
		pair.name = name;
		pair.option = option;
		pair.dependency = pattern.IsFullySpecified() ? NativeRuleDependency::BINDING_EXPRESSIONS
		                                             : NativeRuleDependency::BINDING_LAYOUTS;
		pair.pattern = std::move(pattern);
		if (option == OptimizerType::SELF_JOIN_AGGREGATE) {
			pair.root_predicate = [](const LogicalOperator &op) {
				if (!op.Cast<LogicalAggregate>().IgnoresDuplicates()) {
					return false;
				}
				unordered_set<TableIndex> required;
				JoinToSemiJoin::AddReadTables(op, required);
				return required.size() == 1;
			};
		}
		pair.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
			vector<reference<const MemoBinding>> pending {binding};
			while (!pending.empty()) {
				context.budget.CheckInterrupt();
				auto &node = pending.back().get();
				pending.pop_back();
				if (!node.expression.IsValid()) {
					continue;
				}
				auto &snapshot = context.memo.GetOperatorSnapshot(node.expression);
				if ((snapshot.GetOperator().type != LogicalOperatorType::LOGICAL_GET &&
				     snapshot.RequiresSeparateEvaluation()) ||
				    context.memo.GetPartitionedSource(node.expression).IsValid() ||
				    context.memo.GetAuxiliarySource(node.expression).IsValid()) {
					return false;
				}
				for (auto &child : node.children) {
					pending.push_back(child);
				}
			}
			return true;
		};
		pair.generate = CreateFragmentGenerator(nullptr, 64, 64, option);
		ids.push_back(registry.RegisterBuiltin(std::move(pair)));
	};
	auto cross = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_CROSS_PRODUCT, {scan, scan});
	add_pair("self_join_aggregate", OptimizerType::SELF_JOIN_AGGREGATE, aggregate(project(join)));
	add_pair("filtered_self_join_aggregate", OptimizerType::SELF_JOIN_AGGREGATE, aggregate(project(filter(cross))));
	auto owner_join = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_COMPARISON_JOIN,
	                                                     {MemoPattern::CreateGroupPattern(), scan});
	auto grouped = project(filter(aggregate(scan)));
	auto mark = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_COMPARISON_JOIN, {owner_join, grouped});
	add_pair("aggregate_reuse", OptimizerType::AGGREGATE_REUSE, aggregate(filter(mark)));
	NativeRuleDefinition materialized;
	materialized.name = "materialized_aggregate_reuse";
	materialized.option = OptimizerType::AGGREGATE_REUSE;
	materialized.dependency = NativeRuleDependency::BINDING_REGION;
	materialized.pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_MATERIALIZED_CTE,
	                                       {MemoPattern::CreateGroupPattern(), MemoPattern::CreateGroupPattern()});
	materialized.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		return !context.OptimizerDisabled(OptimizerType::MARK_JOIN_SIMPLIFIER) &&
		       !context.OptimizerDisabled(OptimizerType::FILTER_PUSHDOWN) &&
		       !context.memo.GetExpressionOrigin(binding.expression);
	};
	materialized.generate = CreateFragmentGenerator(nullptr, 64, 64, OptimizerType::AGGREGATE_REUSE);
	ids.push_back(registry.RegisterBuiltin(std::move(materialized)));
	auto branch = project(aggregate(filter(scan)));
	add_pair("scalar_aggregate_merge", OptimizerType::SCALAR_AGGREGATE_MERGE,
	         MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_CROSS_PRODUCT, {branch, branch}));

	NativeRuleDefinition removal;
	removal.name = "remove_fixed_domain";
	removal.option = OptimizerType::DUPLICATE_ELIMINATED_DOMAIN;
	removal.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	auto restricted = MemoPattern::CreateOperatorPattern(
	    LogicalOperatorType::LOGICAL_COMPARISON_JOIN,
	    {MemoPattern::CreatePartitionInputPattern(), project(MemoPattern::CreateFixedKeyPattern())});
	removal.pattern = MemoPattern::CreateOperatorPattern(
	    LogicalOperatorType::LOGICAL_COMPARISON_JOIN,
	    {project(MemoPattern::CreateOperatorPattern(
	         LogicalOperatorType::LOGICAL_EXPRESSION_GET,
	         {MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_DUMMY_SCAN)})),
	     project(aggregate(restricted))});
	removal.root_predicate = [](const LogicalOperator &op) {
		return MatchesAggregateDomain(op, true);
	};
	removal.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		auto &group = binding.children[1].children[0];
		auto &memo = context.memo;
		auto &demand = memo.GetOperatorSnapshot(binding.children[0].children[0].expression).GetOperator();
		return demand.Cast<LogicalExpressionGet>().IsFoldable() &&
		       !memo.GetPartitionedSource(group.expression).IsValid() &&
		       !memo.GetAuxiliarySource(group.expression).IsValid() &&
		       memo.GetOperatorSnapshot(group.children[0].expression)
		               .GetOperator()
		               .Cast<LogicalComparisonJoin>()
		               .join_type == JoinType::SEMI;
	};
	removal.generate = CreateFragmentGenerator(nullptr, 64, 64, OptimizerType::DUPLICATE_ELIMINATED_DOMAIN);
	ids.push_back(registry.RegisterBuiltin(std::move(removal)));

	NativeRuleDefinition grouping;
	grouping.name = "native_grouping_sets";
	grouping.stage_independent = true;
	grouping.option = OptimizerType::GROUPING_SETS;
	grouping.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	grouping.pattern = aggregate(MemoPattern::CreateGroupPattern());
	grouping.root_predicate = [](const LogicalOperator &op) {
		auto &aggr = op.Cast<LogicalAggregate>();
		// Bound the cascade and shared-input branches within a single frozen fragment.
		return aggr.grouping_sets.size() >= 2 && aggr.grouping_sets.size() <= 8 && !aggr.preserve_input_order &&
		       !aggr.expressions.empty();
	};
	grouping.legal = AggregateMatchPreservesEvaluation<>;
	grouping.generate = CreateFrozenFragmentGenerator(
	    [](Optimizer &optimizer, unique_ptr<LogicalOperator> &plan) {
		    GroupingSetsOptimizer rewrite(optimizer);
		    rewrite.VisitOperator(plan);
		    optimizer.context.InterruptCheck();
		    return plan->type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE;
	    },
	    64, 64);
	ids.push_back(registry.RegisterBuiltin(std::move(grouping)));

	NativeRuleDefinition window;
	window.name = "shared_window_aggregate";
	window.dependency = NativeRuleDependency::BINDING_FILTER_PROPERTIES;
	window.option = OptimizerType::WINDOW_SELF_JOIN;
	window.pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_WINDOW, {MemoPattern::CreateGroupPattern()});
	window.root_predicate = [](const LogicalOperator &op) {
		return !op.expressions.empty() &&
		       op.expressions.front()->GetExpressionType() == ExpressionType::WINDOW_AGGREGATE &&
		       !op.HasVolatileExpressions();
	};
	window.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		return context.filter_properties->IsRewriteSafe(binding.children.front().group);
	};
	window.generate = CreateFrozenFragmentGenerator(
	    [](Optimizer &optimizer, unique_ptr<LogicalOperator> &plan) {
		    WindowSelfJoinOptimizer rewrite(optimizer);
		    if (!rewrite.TryShareWindowInput(plan)) {
			    return false;
		    }
		    return DefaultImplementationRules().CanImplement(*plan->children[1]);
	    },
	    64, 64);
	ids.push_back(registry.RegisterBuiltin(std::move(window)));

	NativeRuleDefinition conditional;
	conditional.name = "conditional_join_aggregate_filter";
	conditional.option = OptimizerType::CASE_TO_FILTER_AGGREGATE;
	conditional.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	conditional.pattern = aggregate(join);
	conditional.root_predicate = [](const LogicalOperator &op) {
		auto &aggr = op.Cast<LogicalAggregate>();
		if (aggr.groups.empty() || aggr.preserve_input_order) {
			return false;
		}
		for (auto &expr : aggr.expressions) {
			if (HasCaseArgument(expr->Cast<BoundAggregateExpression>())) {
				return true;
			}
		}
		return false;
	};
	conditional.legal = [](const MemoBinding &, NativeRuleContext &) {
		return true;
	};
	conditional.generate = CreateFragmentGenerator(nullptr, 64, 64, conditional.option);
	ids.push_back(registry.RegisterBuiltin(std::move(conditional)));

	NativeRuleDefinition eager;
	eager.name = "double_eager_aggregate_pushdown";
	eager.stage_independent = true;
	eager.option = OptimizerType::PARTIAL_AGGREGATE_PUSHDOWN;
	eager.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	eager.pattern = aggregate(MemoPattern::CreateProjectedJoinPattern(
	    {MemoPattern::CreateGroupPattern(), MemoPattern::CreateGroupPattern()}));
	eager.root_predicate = [](const LogicalOperator &op) {
		return MatchesPartialAggregate(op, false);
	};
	eager.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		reference<const MemoBinding> current = binding.children.front();
		while (current.get().children.size() == 1) {
			context.budget.CheckInterrupt();
			current = current.get().children.front();
		}
		auto &input = context.memo.GetOperatorSnapshot(current.get().expression);
		return input.GetOperator().Cast<LogicalComparisonJoin>().join_type == JoinType::INNER &&
		       !input.RequiresSeparateEvaluation() && !context.GetStatistics().HasRecursiveCTE();
	};
	eager.generate = CreateFrozenFragmentGenerator(
	    [](Optimizer &optimizer, unique_ptr<LogicalOperator> &plan) {
		    PartialAggregatePushdown generator(optimizer);
		    return generator.TryGenerateDoubleEagerCandidate(plan);
	    },
	    64, 64);
	ids.push_back(registry.RegisterBuiltin(std::move(eager)));

	NativeRuleDefinition layout;
	layout.name = "grouped_join_layout";
	layout.stage_independent = true;
	layout.option = OptimizerType::JOIN_ORDER;
	layout.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	layout.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY,
	                                                    {MemoPattern::CreateJoinRegionPattern(true)});
	layout.pattern.input_origin = MemoPattern::InputOrigin::ORIGINAL;
	layout.original_input_predicate = [](const Memo &memo, GroupExpressionId expression) {
		auto input = memo.TryGetOriginalRepresentativeExpressionId(memo.GetChildGroups(expression).front());
		if (!input.IsValid()) {
			return false;
		}
		auto type = memo.GetOperatorSnapshot(input).GetOperator().type;
		return (type == LogicalOperatorType::LOGICAL_FILTER || type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) &&
		       MatchesJoinLayout(memo.GetOperatorSnapshot(expression).GetOperator(),
		                         type == LogicalOperatorType::LOGICAL_FILTER);
	};
	layout.legal = CanGenerateJoinLayout;
	layout.generate = CreateFragmentGenerator(nullptr, 64, 64, layout.option);
	ids.push_back(registry.RegisterBuiltin(std::move(layout)));
	return ids;
}

void RegisterNativeSetOperationRules(NativeRuleRegistry &registry) {
	for (auto type : {LogicalOperatorType::LOGICAL_EXCEPT, LogicalOperatorType::LOGICAL_INTERSECT}) {
		NativeRuleDefinition bag;
		bag.name =
		    type == LogicalOperatorType::LOGICAL_EXCEPT ? "except_all_to_aggregate" : "intersect_all_to_aggregate";
		bag.dependency = NativeRuleDependency::BINDING_LAYOUTS;
		bag.option = OptimizerType::SET_OPERATION_AGGREGATE;
		bag.pattern = MemoPattern::CreateOperatorPattern(
		    type, {MemoPattern::CreateGroupPattern(), MemoPattern::CreateGroupPattern()});
		bag.root_predicate = [](const LogicalOperator &op) {
			return op.Cast<LogicalSetOperation>().setop_all;
		};
		bag.legal = [](const MemoBinding &, NativeRuleContext &) {
			return true;
		};
		bag.generate = CreateFrozenFragmentGenerator(
		    [](Optimizer &optimizer, unique_ptr<LogicalOperator> &plan) {
			    SetOperationAggregate generator(optimizer, true);
			    auto alternative = generator.CreateAggregateAlternative(plan->Cast<LogicalSetOperation>());
			    optimizer.context.InterruptCheck();
			    if (!alternative) {
				    return false;
			    }
			    plan = std::move(alternative);
			    return true;
		    },
		    64, 64);
		registry.RegisterBuiltin(std::move(bag));
	}
}

} // namespace duckdb
