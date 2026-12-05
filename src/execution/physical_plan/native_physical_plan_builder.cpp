#include "duckdb/execution/native_physical_plan_builder.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/operator/aggregate/physical_hash_aggregate.hpp"
#include "duckdb/execution/operator/aggregate/physical_perfecthash_aggregate.hpp"
#include "duckdb/execution/operator/aggregate/physical_partitioned_aggregate.hpp"
#include "duckdb/execution/operator/aggregate/physical_ungrouped_aggregate.hpp"
#include "duckdb/execution/operator/helper/physical_streaming_limit.hpp"
#include "duckdb/execution/operator/join/physical_hash_join.hpp"
#include "duckdb/execution/operator/join/physical_nested_loop_join.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/planner/operator/list.hpp"

#include <limits>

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
	case NativePhysicalImplementation::UNION_ALL:
	case NativePhysicalImplementation::UNION_DISTINCT:
		expected = LogicalOperatorType::LOGICAL_UNION;
		arity = child_count;
		break;
	case NativePhysicalImplementation::EXCEPT_ALL:
	case NativePhysicalImplementation::EXCEPT_DISTINCT:
		expected = LogicalOperatorType::LOGICAL_EXCEPT;
		arity = 2;
		break;
	case NativePhysicalImplementation::INTERSECT_ALL:
	case NativePhysicalImplementation::INTERSECT_DISTINCT:
		expected = LogicalOperatorType::LOGICAL_INTERSECT;
		arity = 2;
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
	case NativePhysicalImplementation::PARTITIONED_AGGREGATE:
	case NativePhysicalImplementation::PERFECT_HASH_AGGREGATE:
	case NativePhysicalImplementation::HASH_AGGREGATE:
	case NativePhysicalImplementation::UNGROUPED_AGGREGATE:
		expected = LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY;
		break;
	case NativePhysicalImplementation::ORDER:
		expected = LogicalOperatorType::LOGICAL_ORDER_BY;
		break;
	case NativePhysicalImplementation::TOP_N:
		expected = LogicalOperatorType::LOGICAL_TOP_N;
		break;
	case NativePhysicalImplementation::CROSS_PRODUCT:
		expected = LogicalOperatorType::LOGICAL_CROSS_PRODUCT;
		arity = 2;
		break;
	case NativePhysicalImplementation::EMPTY_RESULT:
		expected = LogicalOperatorType::LOGICAL_EMPTY_RESULT;
		arity = 0;
		break;
	case NativePhysicalImplementation::UNNEST:
		expected = LogicalOperatorType::LOGICAL_UNNEST;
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
	if (expected == LogicalOperatorType::LOGICAL_UNION || expected == LogicalOperatorType::LOGICAL_EXCEPT ||
	    expected == LogicalOperatorType::LOGICAL_INTERSECT) {
		auto &setop = op.Cast<LogicalSetOperation>();
		const bool all = implementation == NativePhysicalImplementation::UNION_ALL ||
		                 implementation == NativePhysicalImplementation::EXCEPT_ALL ||
		                 implementation == NativePhysicalImplementation::INTERSECT_ALL;
		if (child_count < 2 || !setop.column_count || (!op.types.empty() && setop.column_count != op.types.size()) ||
		    setop.setop_all != all || setop.correlated_column_count > setop.column_count ||
		    (!setop.comparison_types.empty() && setop.comparison_types.size() != setop.column_count)) {
			return "Native set operation recipe has invalid arity, layout or semantics";
		}
	}
	if (expected == LogicalOperatorType::LOGICAL_TOP_N) {
		auto &topn = op.Cast<LogicalTopN>();
		if (topn.orders.empty() || topn.limit > std::numeric_limits<idx_t>::max() - topn.offset) {
			return "Native physical TopN recipe requires sort keys and a non-overflowing heap size";
		}
	}
	if (expected == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		auto &join = op.Cast<LogicalComparisonJoin>();
		if (join.join_type == JoinType::INVALID || join.conditions.empty() || !join.mark_types.empty() ||
		    !join.duplicate_eliminated_columns.empty()) {
			return "Native physical recipe requires an ordinary comparison join without delim state";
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
		if (implementation == NativePhysicalImplementation::NESTED_LOOP_JOIN) {
			if (join.join_type == JoinType::SEMI || join.join_type == JoinType::ANTI ||
			    join.join_type == JoinType::MARK || join.join_type == JoinType::RIGHT_SEMI) {
				for (auto &condition : join.conditions) {
					auto type = condition.GetLHS().GetReturnType().InternalType();
					if (condition.GetComparisonType() == ExpressionType::COMPARE_NOT_DISTINCT_FROM &&
					    type != PhysicalType::STRUCT && type != PhysicalType::LIST && type != PhysicalType::ARRAY) {
						return "Native scalar nested loop mark kernel does not support null-safe equality";
					}
				}
			}
			if (join.join_type == JoinType::SINGLE || join.join_type == JoinType::RIGHT_ANTI ||
			    (join.join_type == JoinType::MARK && join.conditions.size() != 1) ||
			    !PhysicalNestedLoopJoin::IsSupported(join.conditions, join.join_type)) {
				return "Unsupported native physical nested loop join recipe";
			}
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
	case NativePhysicalImplementation::UNION_ALL:
	case NativePhysicalImplementation::UNION_DISTINCT:
	case NativePhysicalImplementation::EXCEPT_ALL:
	case NativePhysicalImplementation::EXCEPT_DISTINCT:
	case NativePhysicalImplementation::INTERSECT_ALL:
	case NativePhysicalImplementation::INTERSECT_DISTINCT:
		return generator.CreatePlan(op.Cast<LogicalSetOperation>());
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
	case NativePhysicalImplementation::TOP_N:
		return generator.CreatePlan(op.Cast<LogicalTopN>());
	case NativePhysicalImplementation::CROSS_PRODUCT:
		return generator.CreatePlan(op.Cast<LogicalCrossProduct>());
	case NativePhysicalImplementation::EMPTY_RESULT:
		return generator.CreatePlan(op.Cast<LogicalEmptyResult>());
	case NativePhysicalImplementation::UNNEST:
		return generator.CreatePlan(op.Cast<LogicalUnnest>());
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
		auto pruned = generator.ExtractPrunedJoinProjection(join, left, right, join.join_type != JoinType::MARK, true);
		auto &result = generator.Make<PhysicalNestedLoopJoin>(
		    generator.context, join, left, right, std::move(join.conditions), join.join_type,
		    join.estimated_cardinality, std::move(join.filter_pushdown));
		return generator.RestorePrunedJoinProjection(join, result, std::move(pruned));
	}
	case NativePhysicalImplementation::PARTITIONED_AGGREGATE:
	case NativePhysicalImplementation::PERFECT_HASH_AGGREGATE:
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
		if (entry->second == NativePhysicalImplementation::PARTITIONED_AGGREGATE) {
			vector<column_t> partition_columns;
			if (!PhysicalPlanGenerator::CanUsePartitionedAggregate(aggregate) ||
			    !PhysicalPlanGenerator::HasSingleValuePartitions(generator.context, aggregate.groups, input,
			                                                     partition_columns)) {
				throw InternalException("Selected native partitioned aggregate recipe is no longer legal");
			}
			auto &result = generator.Make<PhysicalPartitionedAggregate>(
			    generator.context, op.types, std::move(aggregate.expressions), std::move(aggregate.groups),
			    std::move(partition_columns), op.estimated_cardinality);
			result.children.emplace_back(input);
			return result;
		}
		if (entry->second == NativePhysicalImplementation::PERFECT_HASH_AGGREGATE) {
			vector<idx_t> required_bits;
			if (!PhysicalPlanGenerator::CanUsePerfectHashAggregate(generator.context, aggregate, required_bits)) {
				throw InternalException("Selected native perfect hash recipe is no longer legal");
			}
			auto &result = generator.Make<PhysicalPerfectHashAggregate>(
			    generator.context, op.types, std::move(aggregate.expressions), std::move(aggregate.groups),
			    aggregate.group_stats, std::move(required_bits), op.estimated_cardinality);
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
