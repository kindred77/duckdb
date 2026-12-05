#include "duckdb/execution/native_physical_plan_builder.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/operator/aggregate/physical_hash_aggregate.hpp"
#include "duckdb/execution/operator/aggregate/physical_ungrouped_aggregate.hpp"
#include "duckdb/execution/operator/helper/physical_streaming_limit.hpp"
#include "duckdb/execution/operator/join/physical_hash_join.hpp"
#include "duckdb/execution/operator/join/physical_nested_loop_join.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/planner/operator/list.hpp"

namespace duckdb {

static bool IsColumnJoinCondition(const JoinCondition &condition) {
	return condition.IsComparison() && condition.GetLHS().GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF &&
	       condition.GetRHS().GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF;
}

static const char *NativeImplementationRejection(const LogicalOperator &op, NativePhysicalImplementation implementation,
                                                 idx_t child_count) {
	idx_t arity = 1;
	LogicalOperatorType expected;
	switch (implementation) {
	case NativePhysicalImplementation::TABLE_SCAN:
		expected = LogicalOperatorType::LOGICAL_GET;
		arity = 0;
		break;
	case NativePhysicalImplementation::DUMMY_SCAN:
		expected = LogicalOperatorType::LOGICAL_DUMMY_SCAN;
		arity = 0;
		break;
	case NativePhysicalImplementation::FILTER:
		expected = LogicalOperatorType::LOGICAL_FILTER;
		break;
	case NativePhysicalImplementation::PROJECTION:
		expected = LogicalOperatorType::LOGICAL_PROJECTION;
		break;
	case NativePhysicalImplementation::HASH_JOIN:
	case NativePhysicalImplementation::NESTED_LOOP_JOIN:
		expected = LogicalOperatorType::LOGICAL_COMPARISON_JOIN;
		arity = 2;
		break;
	case NativePhysicalImplementation::HASH_AGGREGATE:
	case NativePhysicalImplementation::UNGROUPED_AGGREGATE:
		expected = LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY;
		break;
	case NativePhysicalImplementation::ORDER:
		expected = LogicalOperatorType::LOGICAL_ORDER_BY;
		break;
	case NativePhysicalImplementation::EXPLAIN:
		expected = LogicalOperatorType::LOGICAL_EXPLAIN;
		break;
	case NativePhysicalImplementation::PREPARE:
		expected = LogicalOperatorType::LOGICAL_PREPARE;
		break;
	case NativePhysicalImplementation::COLUMN_DATA_SCAN:
		expected = LogicalOperatorType::LOGICAL_CHUNK_GET;
		arity = 0;
		break;
	case NativePhysicalImplementation::STREAMING_LIMIT:
		expected = LogicalOperatorType::LOGICAL_LIMIT;
		break;
	default:
		return "Unknown native physical implementation";
	}
	if (op.type != expected || child_count != arity) {
		return "Native physical implementation does not match logical operator";
	}
	if (arity == 2) {
		auto &join = op.Cast<LogicalComparisonJoin>();
		if (join.join_type != JoinType::INNER || join.conditions.empty() || !join.mark_types.empty() ||
		    !join.duplicate_eliminated_columns.empty()) {
			return "Native physical recipe requires an inner comparison join";
		}
		for (auto &condition : join.conditions) {
			if (!IsColumnJoinCondition(condition)) {
				return "Native physical join recipe requires column comparisons";
			}
		}
		idx_t range_count = 0;
		if (implementation == NativePhysicalImplementation::HASH_JOIN && !join.HasEquality(range_count)) {
			return "Native physical hash join recipe requires equality";
		}
		if (implementation == NativePhysicalImplementation::NESTED_LOOP_JOIN &&
		    !PhysicalNestedLoopJoin::IsSupported(join.conditions, join.join_type)) {
			return "Unsupported native physical nested loop join recipe";
		}
	}
	if (expected == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		auto &aggregate = op.Cast<LogicalAggregate>();
		auto ungrouped = aggregate.groups.empty() && aggregate.grouping_sets.size() <= 1;
		if (ungrouped != (implementation == NativePhysicalImplementation::UNGROUPED_AGGREGATE)) {
			return "Native physical aggregate implementation does not match grouping";
		}
	}
	if (expected == LogicalOperatorType::LOGICAL_LIMIT) {
		auto &limit = op.Cast<LogicalLimit>();
		if (limit.limit_val.Type() == LimitNodeType::CONSTANT_PERCENTAGE ||
		    limit.limit_val.Type() == LimitNodeType::EXPRESSION_PERCENTAGE) {
			return "Native physical streaming limit recipe does not support percentage";
		}
	}
	return nullptr;
}

bool NativePhysicalPlanBuilder::IsSupported(const LogicalOperator &op, NativePhysicalImplementation implementation,
                                            idx_t child_count) {
	return NativeImplementationRejection(op, implementation, child_count) == nullptr;
}

void NativePhysicalPlanBuilder::Validate(ClientContext &context, LogicalOperator &logical,
                                         const vector<NativePhysicalPlanRecipe> &recipes) {
	if (recipes.empty() || recipes.size() > 100000) {
		throw InternalException("Invalid native physical recipe count");
	}
	for (auto &recipe : recipes) {
		context.InterruptCheck();
		if (recipe.path.size() > 1000) {
			throw InternalException("Native physical recipe path exceeds depth limit");
		}
		reference<LogicalOperator> current(logical);
		for (auto index : recipe.path) {
			if (index >= current.get().children.size()) {
				throw InternalException("Invalid native physical recipe path");
			}
			current = *current.get().children[index];
		}
		if (auto rejection =
		        NativeImplementationRejection(current, recipe.implementation, current.get().children.size())) {
			throw NotImplementedException("%s", rejection);
		}
		if (!implementations.emplace(current, recipe.implementation).second) {
			throw InternalException("Duplicate native physical recipe path");
		}
	}
	vector<reference<LogicalOperator>> pending {logical};
	while (!pending.empty()) {
		context.InterruptCheck();
		auto &op = pending.back().get();
		pending.pop_back();
		if (implementations.find(op) == implementations.end()) {
			throw InternalException("Missing native physical recipe");
		}
		for (auto &child : op.children) {
			pending.emplace_back(*child);
		}
	}
}

unique_ptr<PhysicalPlan> NativePhysicalPlanBuilder::Plan(ClientContext &context, unique_ptr<LogicalOperator> logical,
                                                         const vector<NativePhysicalPlanRecipe> &recipes,
                                                         optional_ptr<LogicalDependencyList> dependencies) {
	if (!logical) {
		throw InternalException("Missing native physical recipe logical plan");
	}
	NativePhysicalPlanBuilder builder;
	builder.Validate(context, *logical, recipes);
	PhysicalPlanGenerator generator(context, builder);
	auto result = generator.Plan(std::move(logical));
	if (dependencies) {
		for (auto &dependency : generator.dependencies.Set()) {
			dependencies->AddDependency(dependency);
		}
	}
	return result;
}

PhysicalOperator &NativePhysicalPlanBuilder::CreatePlan(PhysicalPlanGenerator &generator, LogicalOperator &op) const {
	auto entry = implementations.find(op);
	if (entry == implementations.end()) {
		throw InternalException("Missing selected native physical recipe");
	}
	switch (entry->second) {
	case NativePhysicalImplementation::TABLE_SCAN:
		return generator.CreatePlan(op.Cast<LogicalGet>());
	case NativePhysicalImplementation::DUMMY_SCAN:
		return generator.CreatePlan(op.Cast<LogicalDummyScan>());
	case NativePhysicalImplementation::FILTER:
		return generator.CreatePlan(op.Cast<LogicalFilter>());
	case NativePhysicalImplementation::PROJECTION:
		return generator.CreatePlan(op.Cast<LogicalProjection>());
	case NativePhysicalImplementation::ORDER:
		return generator.CreatePlan(op.Cast<LogicalOrder>());
	case NativePhysicalImplementation::EXPLAIN:
		return generator.CreatePlan(op.Cast<LogicalExplain>());
	case NativePhysicalImplementation::PREPARE:
		return generator.CreatePlan(op.Cast<LogicalPrepare>());
	case NativePhysicalImplementation::COLUMN_DATA_SCAN:
		return generator.CreatePlan(op.Cast<LogicalColumnDataGet>());
	case NativePhysicalImplementation::HASH_JOIN:
	case NativePhysicalImplementation::NESTED_LOOP_JOIN: {
		auto &join = op.Cast<LogicalComparisonJoin>();
		auto &left = generator.CreatePlan(*op.children[0]);
		auto &right = generator.CreatePlan(*op.children[1]);
		if (entry->second == NativePhysicalImplementation::HASH_JOIN) {
			return generator.Make<PhysicalHashJoin>(join, left, right, std::move(join.conditions), join.join_type,
			                                        join.left_projection_map, join.right_projection_map,
			                                        std::move(join.mark_types), join.estimated_cardinality,
			                                        std::move(join.filter_pushdown));
		}
		auto pruned = generator.ExtractPrunedJoinProjection(join, left, right, true, true);
		auto &result = generator.Make<PhysicalNestedLoopJoin>(
		    generator.context, join, left, right, std::move(join.conditions), join.join_type,
		    join.estimated_cardinality, std::move(join.filter_pushdown));
		return generator.RestorePrunedJoinProjection(join, result, std::move(pruned));
	}
	case NativePhysicalImplementation::HASH_AGGREGATE:
	case NativePhysicalImplementation::UNGROUPED_AGGREGATE: {
		auto &aggregate = op.Cast<LogicalAggregate>();
		auto &child = generator.CreatePlan(*op.children[0]);
		const bool ungrouped = entry->second == NativePhysicalImplementation::UNGROUPED_AGGREGATE;
		auto &input = generator.ExtractAggregateExpressions(child, aggregate.expressions, aggregate.groups,
		                                                    aggregate.grouping_sets, !ungrouped);
		if (ungrouped) {
			auto &result = generator.Make<PhysicalUngroupedAggregate>(
			    op.types, std::move(aggregate.expressions), op.estimated_cardinality, aggregate.distinct_validity);
			result.children.emplace_back(input);
			return result;
		}
		auto &result = generator.Make<PhysicalHashAggregate>(
		    generator.context, op.types, std::move(aggregate.expressions), std::move(aggregate.groups),
		    std::move(aggregate.grouping_sets), std::move(aggregate.grouping_functions), op.estimated_cardinality,
		    TupleDataValidityType::CAN_HAVE_NULL_VALUES, aggregate.distinct_validity);
		result.children.emplace_back(input);
		return result;
	}
	case NativePhysicalImplementation::STREAMING_LIMIT: {
		auto &limit = op.Cast<LogicalLimit>();
		auto &child = generator.CreatePlan(*op.children[0]);
		PhysicalPlanGenerator::ValidateLimitOffsetOrder(generator.context, limit, child);
		auto &result = generator.Make<PhysicalStreamingLimit>(
		    op.types, std::move(limit.limit_val), std::move(limit.offset_val), op.estimated_cardinality, false);
		result.children.emplace_back(child);
		return result;
	}
	default:
		throw InternalException("Unknown selected native physical implementation");
	}
}
} // namespace duckdb
