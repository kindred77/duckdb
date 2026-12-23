#include "duckdb/optimizer/cbo/operators/physical_multi.hpp"
#include "duckdb/optimizer/cbo/operators/physical_pipeline.hpp"
#include "duckdb/optimizer/cbo/operators/physical_access.hpp"
#include "duckdb/optimizer/cbo/operators/published.hpp"
#include "duckdb/optimizer/cbo/operators/physical_blocking.hpp"
#include "duckdb/optimizer/cbo/operators/physical_join.hpp"
#include "duckdb/common/no_destructor.hpp"
#include "duckdb/optimizer/cbo/rule_registry.hpp"
#include "duckdb/planner/operator/logical_pivot.hpp"
#include "duckdb/planner/operator/logical_recursive_cte.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/selfevol/runtime/filter_experiment.hpp"
#include "duckdb/optimizer/cbo/native_type_width.hpp"
#include "duckdb/optimizer/cbo/operators/native_relational.hpp"
#include "duckdb/common/map.hpp"
#include "duckdb/optimizer/cbo/native_scalar_walk.hpp"
#include "duckdb/optimizer/projection_batch.hpp"
#include "duckdb/execution/projection_plan.hpp"
#include "duckdb/function/aggregate/update_cost.hpp"
#include "duckdb/function/scalar/projection_cost.hpp"
#include "duckdb/function/scalar/string_cost.hpp"
#include "duckdb/function/window/window_aggregate_function.hpp"
#include "duckdb/function/window/window_executor.hpp"
#include "duckdb/function/window/window_shared_expressions.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/common/types/column/column_data_collection_segment.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_expression_get.hpp"
#include "duckdb/execution/operator/aggregate/physical_limited_distinct.hpp"
#include "duckdb/execution/operator/projection/physical_tableinout_function.hpp"
#include "duckdb/execution/top_key_plan.hpp"
#include "duckdb/planner/operator/logical_top_key_filter.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/execution/sample_plan.hpp"
#include "duckdb/planner/operator/logical_sample.hpp"
#include "duckdb/planner/operator/logical_explain.hpp"
#include "duckdb/execution/radix_ht_memory.hpp"
#include "duckdb/execution/radix_partitioned_hashtable.hpp"
#include "duckdb/execution/aggregate_state_spilling.hpp"
#include "duckdb/execution/aggregate_hashtable.hpp"
#include "duckdb/execution/base_aggregate_hashtable.hpp"
#include "duckdb/common/clustered_aggregate.hpp"
#include "duckdb/execution/mark_join_metadata.hpp"
#include "duckdb/execution/ht_entry.hpp"
#include "duckdb/execution/operator/aggregate/distinct_aggregate_data.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/storage/arena_allocator.hpp"
#include "duckdb/storage/statistics/string_stats.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/function/table/table_scan.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/execution/aggregate_plan.hpp"
#include "duckdb/optimizer/statistics_propagator.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/partition_statistics_snapshot.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics_helper.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/execution/window_planner.hpp"
#include "duckdb/execution/operator/aggregate/physical_window.hpp"
#include "duckdb/execution/operator/aggregate/physical_streaming_window.hpp"
#include "duckdb/common/sorting/sort_strategy.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/operator/logical_window.hpp"
#include "duckdb/optimizer/relation_properties.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/optimizer/cbo/binding_prefix_index.hpp"
#include "duckdb/optimizer/cbo/physical_candidate.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/execution/set_operation_plan.hpp"
#include "duckdb/common/types/row/tuple_data_layout.hpp"
#include "duckdb/common/sorting/sort.hpp"
#include "duckdb/execution/column_binding_resolver.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/common/types/hash.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics_extractor.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"

#include <limits>
#include <atomic>
#include <cmath>

#include "duckdb/planner/operator/logical_set_operation.hpp"

namespace duckdb {

optional_idx cbo::PhysicalDistinctLimit(const LogicalLimit &limit) {
	return NativeLimitedDistinctPlan::GetLimit(limit);
}

struct NativeWindowSourceProgress {
	idx_t next = 0;
	NativePhysicalSourceCapabilities result;
};

namespace {
idx_t NextNativeProviderVersion() {
	static std::atomic<idx_t> next {1};
	return next.fetch_add(1);
}
struct NativeCandidateWork {
	SearchBudget &budget;
	bool mandatory;

	optional<GroupExpressionId> NextMember(const Memo &memo, GroupId group, idx_t &position) {
		auto member = memo.NextLogicalGroupExpression(group, position, budget,
		                                              mandatory ? nullopt : optional<SearchWork>(SearchWork::GENERATE));
		if (!member && !mandatory && budget.IsExhausted()) {
			throw NativeCandidateBudgetExhausted();
		}
		return member;
	}

	void Step() {
		if (mandatory) {
			budget.RecordMandatoryWork();
		} else if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
			throw NativeCandidateBudgetExhausted();
		}
	}
};

double NativeCandidateAdd(double left, double right) {
	return MinValue(std::numeric_limits<double>::max(), left + right);
}

double EstimateProjectionExpressionWork(const CostBatchWork &input, double expressions, double vector_expressions) {
	return NativeCandidateAdd((expressions - vector_expressions) * input.rows, vector_expressions * input.chunks);
}

double EstimateStringArenaBytes(idx_t rows, idx_t width) {
	if (width <= string_t::INLINE_LENGTH) {
		return 0;
	}
	auto capacity = MaxValue<idx_t>(NextPowerOfTwo(width), 2 * ArenaAllocator::ARENA_ALLOCATOR_INITIAL_CAPACITY);
	const auto plateau = MaxValue(capacity, ArenaAllocator::ARENA_ALLOCATOR_MAX_CAPACITY);
	double bytes = 0;
	// Model a batch of uniformly sized strings using the native arena's block growth.
	for (; rows && capacity < plateau; capacity *= 2) {
		bytes += double(capacity);
		rows -= MinValue(rows, capacity / width);
	}
	return NativeCandidateAdd(bytes, std::ceil(double(rows) / double(plateau / width)) * double(plateau));
}

idx_t NativeCandidateEstimatedRows(double rows) {
	if (!std::isfinite(rows) || rows < 0) {
		throw InternalException("Invalid selected native row estimate");
	}
	const auto maximum = std::numeric_limits<idx_t>::max();
	return rows >= double(maximum) ? maximum : idx_t(std::ceil(rows));
}

DerivedProperties NativeCandidateProperties(vector<PropertyColumn> columns) {
	DerivedProperties result;
	result.columns = std::move(columns);
	result.distribution.type = DistributionType::SINGLE;
	result.distribution.scope = PartitionScope::HOST;
	result.distribution.placements = {0};
	return result;
}

NativePhysicalSourceCapabilities DescribeWindowSource(const NativeWindowPlan &program,
                                                      NativePhysicalSourceCapabilities input,
                                                      optional_ptr<NativeCandidateWork> work,
                                                      NativeWindowSourceProgress &progress) {
	if (!progress.next) {
		progress.result = input;
	}
	auto &result = progress.result;
	while (progress.next < program.groups.size()) {
		if (work) {
			work->Step();
		}
		auto &group = program.groups[progress.next++];
		if (group.mode == NativeWindowMode::STREAMING) {
			continue;
		}
		if (group.mode != NativeWindowMode::BLOCKING && group.mode != NativeWindowMode::PARTITIONED) {
			throw InternalException("Selected native source has an invalid Window mode");
		}
		auto index = PhysicalWindow::GetOrderIndex(group.expressions);
		auto &expr = group.expressions[index]->Cast<BoundWindowExpression>();
		result.supports_batch_index = expr.Partitions().empty();
		result.source_order = !expr.Partitions().empty() ? OrderPreservationType::NO_ORDER
		                      : expr.OrderBy().empty()   ? OrderPreservationType::INSERTION_ORDER
		                                                 : OrderPreservationType::FIXED_ORDER;
	}
	return result;
}

NativePhysicalSourceCapabilities
DescribeNativeSourceCapabilities(const LogicalOperator &op, NativePhysicalImplementation implementation,
                                 const vector<NativePhysicalSourceCapabilities> &children,
                                 optional_ptr<const NativeWindowPlan> window_program = nullptr,
                                 optional_ptr<NativeCandidateWork> work = nullptr,
                                 optional_ptr<const NativeSamplePlan> sample_program = nullptr) {
	auto inherited_order = [&]() {
		for (auto &child : children) {
			if (child.source_order != OrderPreservationType::INSERTION_ORDER) {
				return child.source_order;
			}
		}
		return OrderPreservationType::INSERTION_ORDER;
	};
	switch (implementation) {
	case NativePhysicalImplementation::MATERIALIZED_CTE:
		return children[1];
	case NativePhysicalImplementation::TABLE_SCAN:
	case NativePhysicalImplementation::LOOKUP_TABLE_SCAN:
	case NativePhysicalImplementation::STAGED_TABLE_SCAN: {
		auto &function = op.Cast<LogicalGet>().function;
		return {function.order_preservation_type, bool(function.get_partition_data)};
	}
	case NativePhysicalImplementation::POSITIONAL_SCAN:
	case NativePhysicalImplementation::POSITIONAL_JOIN:
	case NativePhysicalImplementation::RECURSIVE_UNION_ALL:
	case NativePhysicalImplementation::RECURSIVE_UNION:
	case NativePhysicalImplementation::DELIM_SCAN:
	case NativePhysicalImplementation::DUMMY_SCAN:
	case NativePhysicalImplementation::PARTITIONED_AGGREGATE:
	case NativePhysicalImplementation::UNGROUPED_AGGREGATE:
	case NativePhysicalImplementation::UPDATE:
	case NativePhysicalImplementation::DELETE_OPERATOR:
	case NativePhysicalImplementation::MERGE_INTO:
	case NativePhysicalImplementation::INSERT:
	case NativePhysicalImplementation::EXPORT_DATABASE:
	case NativePhysicalImplementation::SET_VARIABLE:
	case NativePhysicalImplementation::VACUUM:
	case NativePhysicalImplementation::CREATE_TYPE:
	case NativePhysicalImplementation::CREATE_TABLE_AS:
	case NativePhysicalImplementation::COPY_TO_FILE:
	case NativePhysicalImplementation::PREPARE:
		return {OrderPreservationType::INSERTION_ORDER, false};
	case NativePhysicalImplementation::EMPTY_RESULT:
	case NativePhysicalImplementation::COLUMN_DATA_SCAN:
		if (op.type == LogicalOperatorType::LOGICAL_CTE_REF) {
			throw InvalidInputException("Native CTE source capabilities require a selected producer");
		}
		return {OrderPreservationType::INSERTION_ORDER, true};
	case NativePhysicalImplementation::ORDER:
	case NativePhysicalImplementation::TOP_N:
		return {OrderPreservationType::FIXED_ORDER, true};
	case NativePhysicalImplementation::LIMITED_DISTINCT:
	case NativePhysicalImplementation::DELIM_HASH_JOIN:
	case NativePhysicalImplementation::ASOF_LOOP_JOIN:
	case NativePhysicalImplementation::HASH_AGGREGATE:
	case NativePhysicalImplementation::PERFECT_HASH_AGGREGATE:
	case NativePhysicalImplementation::UNION_DISTINCT:
	case NativePhysicalImplementation::EXCEPT_DISTINCT:
	case NativePhysicalImplementation::INTERSECT_DISTINCT:
		return {OrderPreservationType::NO_ORDER, false};
	case NativePhysicalImplementation::ASOF_JOIN:
	case NativePhysicalImplementation::IE_JOIN:
	case NativePhysicalImplementation::HASH_JOIN:
	case NativePhysicalImplementation::EXCEPT_ALL:
	case NativePhysicalImplementation::INTERSECT_ALL:
		return {OrderPreservationType::NO_ORDER, false};
	case NativePhysicalImplementation::PIECEWISE_MERGE_JOIN:
	case NativePhysicalImplementation::BLOCKWISE_NL_JOIN:
	case NativePhysicalImplementation::NESTED_LOOP_JOIN:
		if (PropagatesBuildSide(op.Cast<LogicalJoin>().join_type)) {
			return {OrderPreservationType::NO_ORDER, false};
		}
		return {inherited_order(), children[0].supports_batch_index};
	case NativePhysicalImplementation::RECURSIVE_KEY_JOIN:
	case NativePhysicalImplementation::CROSS_PRODUCT:
		return {inherited_order(), children[0].supports_batch_index};
	case NativePhysicalImplementation::UNION_ALL: {
		bool batch = true;
		for (auto &child : children) {
			batch = batch && child.supports_batch_index;
		}
		return {inherited_order(), batch};
	}
	case NativePhysicalImplementation::TOP_KEY_FILTER:
	case NativePhysicalImplementation::STAGED_FILTER:
	case NativePhysicalImplementation::FILTER:
	case NativePhysicalImplementation::PROJECTION:
	case NativePhysicalImplementation::STREAMING_LIMIT:
	case NativePhysicalImplementation::TABLE_IN_OUT:
	case NativePhysicalImplementation::SECURE_VIEW:
	case NativePhysicalImplementation::PIVOT:
	case NativePhysicalImplementation::UNNEST:
	case NativePhysicalImplementation::EXPRESSION_SCAN:
		return children[0];
	case NativePhysicalImplementation::SAMPLE_SCAN:
	case NativePhysicalImplementation::SAMPLE:
		if (!sample_program || !sample_program->options) {
			throw InternalException("Selected native source has no frozen SAMPLE program");
		}
		if (sample_program->options->method == SampleMethod::RESERVOIR_SAMPLE ||
		    sample_program->limit_mode == NativeSampleLimitMode::BATCH) {
			return {OrderPreservationType::INSERTION_ORDER, false};
		}
		return children[0];
	case NativePhysicalImplementation::WINDOW: {
		if (!window_program) {
			throw InternalException("Selected native source has no frozen Window program");
		}
		NativeWindowSourceProgress progress;
		return DescribeWindowSource(*window_program, children[0], work, progress);
	}
	case NativePhysicalImplementation::EXPLAIN:
		return {OrderPreservationType::INSERTION_ORDER,
		        op.Cast<LogicalExplain>().explain_type != ExplainType::EXPLAIN_ANALYZE};
	default:
		throw InternalException("Missing selected native source capability descriptor");
	}
}

void SetNativeSourceProperties(DerivedProperties &properties, const NativePhysicalSourceCapabilities &caps,
                               bool preserve_insertion_order) {
	properties.native_source_order = caps.source_order;
	properties.source_batch_index = caps.supports_batch_index;
	properties.native_source_batch_index = caps.supports_batch_index;
	properties.preserve_source_order =
	    caps.source_order == OrderPreservationType::FIXED_ORDER ||
	    (caps.source_order == OrderPreservationType::INSERTION_ORDER && preserve_insertion_order);
}

optional<vector<NativePhysicalSourceCapabilities>>
NativeChildSourceCapabilities(const vector<reference<const DerivedProperties>> &children) {
	vector<NativePhysicalSourceCapabilities> result;
	for (auto &child : children) {
		if (!child.get().native_source_order ||
		    (!child.get().native_source_batch_index && !child.get().source_batch_index)) {
			return nullopt;
		}
		result.push_back({*child.get().native_source_order, child.get().source_batch_index});
	}
	return result;
}

optional<bool> NativeSingleSourceProof(const DerivedProperties &properties) {
	if (properties.native_single_source) {
		return properties.native_single_source;
	}
	return properties.single_source ? optional<bool>(true) : nullopt;
}

PositionalInput PositionalScanCapability(const LogicalGet &get) {
	// A residual filter above a scan is not a valid positional input.
	if (get.table_filters.HasFilters() && get.function.supports_pushdown_type) {
		return PositionalInput::NONE;
	}
	if (!get.function.projection_pushdown && NeedsNativeScanProjection(get.GetColumnIds(), get.returned_types.size())) {
		return PositionalInput::SCAN_OR_PROJECTION;
	}
	return PositionalInput::SCAN;
}

bool HasNativeSourceRequest(const RequiredProperties &required) {
	return required.filter_scan_input || required.sample_scan_input || required.single_source ||
	       required.source_batch_index || required.preserve_source_order || required.native_source_order ||
	       required.native_source_batch_index || required.native_single_source;
}

RequiredProperties NativeSourceRequest(const RequiredProperties &required) {
	RequiredProperties result;
	result.source_batch_index = required.source_batch_index;
	result.preserve_source_order = required.preserve_source_order;
	result.native_source_order = required.native_source_order;
	result.native_source_batch_index = required.native_source_batch_index;
	result.native_single_source = required.native_single_source;
	return result;
}
using NativeSourceKind = cbo::SourceBehavior;

NativeSourceKind NativeSources(const LogicalOperator &op, NativePhysicalImplementation implementation) {
	switch (implementation) {
	case NativePhysicalImplementation::TOP_KEY_FILTER:
	case NativePhysicalImplementation::MATERIALIZED_CTE:
	case NativePhysicalImplementation::STAGED_FILTER:
	case NativePhysicalImplementation::FILTER:
	case NativePhysicalImplementation::PROJECTION:
	case NativePhysicalImplementation::STREAMING_LIMIT:
	case NativePhysicalImplementation::TABLE_IN_OUT:
	case NativePhysicalImplementation::SECURE_VIEW:
	case NativePhysicalImplementation::PIVOT:
	case NativePhysicalImplementation::UNNEST:
	case NativePhysicalImplementation::EXPRESSION_SCAN:
	case NativePhysicalImplementation::RECURSIVE_KEY_JOIN:
	case NativePhysicalImplementation::CROSS_PRODUCT:
		return NativeSourceKind::PROBE;
	case NativePhysicalImplementation::PIECEWISE_MERGE_JOIN:
	case NativePhysicalImplementation::BLOCKWISE_NL_JOIN:
	case NativePhysicalImplementation::NESTED_LOOP_JOIN:
		return PropagatesBuildSide(op.Cast<LogicalJoin>().join_type) ? NativeSourceKind::MULTIPLE
		                                                             : NativeSourceKind::PROBE;
	case NativePhysicalImplementation::ASOF_JOIN:
	case NativePhysicalImplementation::IE_JOIN:
	case NativePhysicalImplementation::HASH_JOIN:
	case NativePhysicalImplementation::UNION_ALL:
	case NativePhysicalImplementation::EXCEPT_ALL:
	case NativePhysicalImplementation::INTERSECT_ALL:
	case NativePhysicalImplementation::POSITIONAL_JOIN:
		return NativeSourceKind::MULTIPLE;
	case NativePhysicalImplementation::POSITIONAL_SCAN:
	case NativePhysicalImplementation::TABLE_SCAN:
	case NativePhysicalImplementation::LOOKUP_TABLE_SCAN:
	case NativePhysicalImplementation::STAGED_TABLE_SCAN:
	case NativePhysicalImplementation::RECURSIVE_UNION_ALL:
	case NativePhysicalImplementation::RECURSIVE_UNION:
	case NativePhysicalImplementation::DELIM_SCAN:
	case NativePhysicalImplementation::DUMMY_SCAN:
	case NativePhysicalImplementation::EMPTY_RESULT:
	case NativePhysicalImplementation::COLUMN_DATA_SCAN:
	case NativePhysicalImplementation::ORDER:
	case NativePhysicalImplementation::TOP_N:
	case NativePhysicalImplementation::LIMITED_DISTINCT:
	case NativePhysicalImplementation::DELIM_HASH_JOIN:
	case NativePhysicalImplementation::ASOF_LOOP_JOIN:
	case NativePhysicalImplementation::HASH_AGGREGATE:
	case NativePhysicalImplementation::PERFECT_HASH_AGGREGATE:
	case NativePhysicalImplementation::PARTITIONED_AGGREGATE:
	case NativePhysicalImplementation::UNGROUPED_AGGREGATE:
	case NativePhysicalImplementation::UNION_DISTINCT:
	case NativePhysicalImplementation::EXCEPT_DISTINCT:
	case NativePhysicalImplementation::INTERSECT_DISTINCT:
	case NativePhysicalImplementation::EXPLAIN:
	case NativePhysicalImplementation::UPDATE:
	case NativePhysicalImplementation::DELETE_OPERATOR:
	case NativePhysicalImplementation::MERGE_INTO:
	case NativePhysicalImplementation::INSERT:
	case NativePhysicalImplementation::EXPORT_DATABASE:
	case NativePhysicalImplementation::SET_VARIABLE:
	case NativePhysicalImplementation::VACUUM:
	case NativePhysicalImplementation::CREATE_TYPE:
	case NativePhysicalImplementation::CREATE_TABLE_AS:
	case NativePhysicalImplementation::COPY_TO_FILE:
	case NativePhysicalImplementation::PREPARE:
		return NativeSourceKind::SINGLE;
	default:
		throw InternalException("Missing native physical source capability");
	}
}

template <class OP>
void RegisterPhysicalRule(NativeRuleRegistry &registry, string name, NativePhysicalImplementation implementation,
                          MemoPattern pattern, std::function<bool(const LogicalOperator &, idx_t)> legal) {
	cbo::ImplementationRule rule;
	rule.name = std::move(name);
	rule.family = EncodeNativePhysicalOperator(implementation);
	rule.pattern = std::move(pattern);
	rule.legal = std::move(legal);
	rule.generate = [family = rule.family](const Memo &memo, GroupExpressionId expression) {
		ImplementationTemplate result;
		result.physical.op = make_shared_ptr<OP>(family, memo.GetLogicalExpressionIdentity(expression),
		                                         memo.GetOperatorSnapshotOwner(expression));
		result.children = memo.GetChildGroups(expression);
		return result;
	};
	registry.RegisterImplementation(std::move(rule));
}

template <class OP, class LOGICAL>
void RegisterRelationalRule(NativeRuleRegistry &registry, string name, NativePhysicalImplementation implementation,
                            idx_t arity, LogicalOperatorType root = LOGICAL::TYPE) {
	auto pattern =
	    MemoPattern::CreateOperatorPattern(root, vector<MemoPattern>(arity, MemoPattern::CreateGroupPattern()));
	auto legal = [implementation](const LogicalOperator &op, idx_t count) {
		if constexpr (std::is_same<OP, cbo::PhysicalLookupScan>::value ||
		              std::is_same<OP, cbo::PhysicalStagedScan>::value) {
			return OP::Supports(op.Cast<LogicalGet>());
		}
		if constexpr (LOGICAL::TYPE == LogicalAggregate::TYPE) {
			// Grouping legality is checked during interruptible aggregate preparation.
			return count == 1;
		}
		return NativePhysicalPlanBuilder::IsSupported(op, implementation, count);
	};
	RegisterPhysicalRule<OP>(registry, std::move(name), implementation, std::move(pattern), std::move(legal));
}

const NativeRuleRegistry &DefaultImplementationRules() {
	struct Defaults {
		Defaults() {
			RegisterNativeImplementationRules(registry);
			registry.Freeze();
		}
		NativeRuleRegistry registry;
	};
	static const NoDestructor<Defaults> defaults;
	return defaults->registry;
}

vector<NativePhysicalImplementation> NativeImplementations(const NativeRuleRegistry &registry,
                                                           const LogicalOperator &op, idx_t child_count,
                                                           bool filter_source = false) {
	vector<NativePhysicalImplementation> matches;
	for (const auto &rule : registry.Implementations()) {
		if (rule.family == EncodeNativePhysicalOperator(NativePhysicalImplementation::RECURSIVE_KEY_JOIN)) {
			continue;
		}
		if (!filter_source &&
		    rule.family == EncodeNativePhysicalOperator(NativePhysicalImplementation::STAGED_FILTER)) {
			continue;
		}
		if (op.type == LogicalExpressionGet::TYPE &&
		    rule.family == EncodeNativePhysicalOperator(NativePhysicalImplementation::COLUMN_DATA_SCAN)) {
			continue;
		}
		if (!rule.publication && !IsAlternateNativePhysicalOperator(rule.family) && rule.Matches(op, child_count)) {
			matches.push_back(DecodeNativePhysicalOperator(rule.family));
		}
	}
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_RECURSIVE_CTE: {
		auto &rec = op.Cast<LogicalRecursiveCTE>();
		return {rec.union_all ? NativePhysicalImplementation::RECURSIVE_UNION_ALL
		                      : NativePhysicalImplementation::RECURSIVE_UNION};
	}
	case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE:
		return {NativePhysicalImplementation::MATERIALIZED_CTE};
	case LogicalOperatorType::LOGICAL_DELIM_JOIN:
		return {NativePhysicalImplementation::DELIM_HASH_JOIN};
	case LogicalOperatorType::LOGICAL_DELIM_GET:
		return {NativePhysicalImplementation::DELIM_SCAN};
	default:
		return matches;
	}
}
template <class Selection>
static void BindNativeParameters(Selection &selection, shared_ptr<const NativeCandidateParameters> parameters) {
	selection.implementation = parameters->id;
	selection.native_parameters = std::move(parameters);
}

NativeCandidateProgram AggregateOrSourceProgram(vector<shared_ptr<const BaseStatistics>> group_statistics,
                                                shared_ptr<const NativeAggregateRecipe> aggregate,
                                                shared_ptr<const TableScanPlan> scan,
                                                shared_ptr<const NativeTableInOutInputPlan> table_in_out) {
	if (aggregate || !group_statistics.empty()) {
		return NativeAggregateCandidateProgram {std::move(group_statistics), std::move(aggregate)};
	}
	if (scan) {
		return scan;
	}
	if (table_in_out) {
		return table_in_out;
	}
	return std::monostate();
}
} // namespace

// Even a scan returning no rows must open the source and check for data.
static void AccountScanStart(CostInput &cost, NativePhysicalImplementation implementation) {
	if (implementation == NativePhysicalImplementation::TABLE_SCAN && !cost.scan_work && cost.output.local_rows == 0) {
		cost.extra_cpu_work = MaxValue(cost.extra_cpu_work, 1.0);
	}
}

struct NativeComparisonJoinWork {
	idx_t probe_nodes = 0;
	idx_t build_nodes = 0;
	idx_t residual_nodes = 0;
	idx_t probe_batch_keys = 0;
	idx_t build_batch_keys = 0;

	void SetKeys(const NativeScalarProperties &scalar) {
		probe_nodes = scalar.left_key_nodes;
		build_nodes = scalar.right_key_nodes;
		probe_batch_keys = scalar.left_batch_keys;
		build_batch_keys = scalar.right_batch_keys;
	}

	double Estimate(const CostInput &input) const {
		const auto probe = input.inputs[0].local_rows;
		const auto build = input.inputs[1].local_rows;
		const auto keys = NativeCandidateAdd(
		    EstimateProjectionExpressionWork(input.inputs[0].Batches(), double(probe_nodes), double(probe_batch_keys)),
		    EstimateProjectionExpressionWork(input.inputs[1].Batches(), double(build_nodes), double(build_batch_keys)));
		if (!residual_nodes || !build || !probe) {
			return keys;
		}
		if (input.operation == CostOperation::ASOF_LOOP_JOIN) {
			// The inverse loop compares every pair after computing the keys on their respective inputs.
			return NativeCandidateAdd(keys, double(residual_nodes) * probe * build);
		}
		// In the absence of pre-filter hit counts, allow one hit per probe or the estimated fanout.
		const auto pairs = MinValue(probe * build, MaxValue(probe, input.output.local_rows));
		return NativeCandidateAdd(keys, double(residual_nodes) * pairs);
	}
};

static void RegisterSampleRule(NativeRuleRegistry &registry, bool pushed, bool ordered) {
	cbo::ImplementationRule rule;
	rule.name = pushed ? "SampleToScan" : "SampleToOperator";
	if (ordered) {
		rule.name += "Ordered";
	}
	const auto implementation =
	    pushed ? NativePhysicalImplementation::SAMPLE_SCAN : NativePhysicalImplementation::SAMPLE;
	rule.family = EncodeNativePhysicalOperator(implementation, ordered);
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalSample::TYPE, {MemoPattern::CreateGroupPattern()});
	rule.legal = [](const LogicalOperator &op, idx_t arity) {
		return arity == 1 && bool(op.Cast<LogicalSample>().sample_options);
	};
	rule.generate = [family = rule.family, pushed, ordered](const Memo &memo, GroupExpressionId expression) {
		ImplementationTemplate result;
		result.physical.op =
		    make_shared_ptr<cbo::PhysicalSample>(family, memo.GetLogicalExpressionIdentity(expression),
		                                         memo.GetOperatorSnapshotOwner(expression), pushed, ordered);
		result.children = memo.GetChildGroups(expression);
		return result;
	};
	registry.RegisterImplementation(std::move(rule));
}

static void RegisterColumnDataRule(NativeRuleRegistry &registry) {
	cbo::ImplementationRule rule;
	rule.name = "ColumnDataToScan";
	rule.family = EncodeNativePhysicalOperator(NativePhysicalImplementation::COLUMN_DATA_SCAN);
	rule.pattern = MemoPattern::CreateGroupPattern();
	rule.legal = [](const LogicalOperator &op, idx_t arity) {
		return (!arity && (op.type == LogicalColumnDataGet::TYPE || op.type == LogicalCTERef::TYPE)) ||
		       (arity == 1 && op.type == LogicalExpressionGet::TYPE && op.Cast<LogicalExpressionGet>().IsFoldable());
	};
	rule.generate = [family = rule.family](const Memo &memo, GroupExpressionId expression) {
		ImplementationTemplate result;
		auto identity = memo.GetLogicalExpressionIdentity(expression);
		const auto &parameters = memo.GetOperatorSnapshotOwner(expression);
		switch (parameters->GetOperator().type) {
		case LogicalColumnDataGet::TYPE:
			result.physical.op = make_shared_ptr<cbo::PhysicalColumnScan>(family, identity, parameters);
			break;
		case LogicalCTERef::TYPE:
			result.physical.op = make_shared_ptr<cbo::PhysicalCTEReference>(family, identity, parameters);
			break;
		case LogicalExpressionGet::TYPE:
			result.physical.op = make_shared_ptr<cbo::PhysicalFoldedValues>(family, identity, parameters);
			break;
		default:
			throw InternalException("Invalid column data scan source");
		}
		result.children = memo.GetChildGroups(expression);
		return result;
	};
	registry.RegisterImplementation(std::move(rule));
}

void RegisterNativeImplementationRules(NativeRuleRegistry &registry) {
	RegisterRelationalRule<cbo::PhysicalScan, LogicalGet>(registry, "GetToScan",
	                                                      NativePhysicalImplementation::TABLE_SCAN, 0);
	RegisterRelationalRule<cbo::PhysicalFilter, LogicalFilter>(registry, "FilterToFilter",
	                                                           NativePhysicalImplementation::FILTER, 1);
	RegisterRelationalRule<cbo::PhysicalProjection, LogicalProjection>(registry, "ProjectToProjection",
	                                                                   NativePhysicalImplementation::PROJECTION, 1);
	RegisterRelationalRule<cbo::PhysicalHashJoin, LogicalComparisonJoin>(registry, "ComparisonToHashJoin",
	                                                                     NativePhysicalImplementation::HASH_JOIN, 2,
	                                                                     LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
	RegisterRelationalRule<cbo::PhysicalNestedLoopJoin, LogicalComparisonJoin>(
	    registry, "ComparisonToNestedLoopJoin", NativePhysicalImplementation::NESTED_LOOP_JOIN, 2,
	    LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
	using Impl = NativePhysicalImplementation;
	using Logical = LogicalOperatorType;
	auto comparison = [](const LogicalOperator &op, idx_t count) {
		return op.type == Logical::LOGICAL_COMPARISON_JOIN && count == 2;
	};
	RegisterPhysicalRule<cbo::PhysicalPiecewiseMergeJoin>(
	    registry, "ComparisonToPiecewiseMerge", Impl::PIECEWISE_MERGE_JOIN, MemoPattern::CreateGroupPattern(),
	    [comparison](const LogicalOperator &op, idx_t count) {
		    return comparison(op, count) &&
		           NativePhysicalPlanBuilder::IsSupported(op, Impl::PIECEWISE_MERGE_JOIN, count);
	    });
	RegisterPhysicalRule<cbo::PhysicalIEJoin>(
	    registry, "ComparisonToIEJoin", Impl::IE_JOIN, MemoPattern::CreateGroupPattern(),
	    [comparison](const LogicalOperator &op, idx_t count) {
		    return comparison(op, count) && op.Cast<LogicalComparisonJoin>().conditions.size() >= 2 &&
		           NativePhysicalPlanBuilder::IsSupported(op, Impl::IE_JOIN, count);
	    });
	RegisterPhysicalRule<cbo::PhysicalBlockwiseJoin>(
	    registry, "JoinToBlockwise", Impl::BLOCKWISE_NL_JOIN, MemoPattern::CreateGroupPattern(),
	    [comparison](const LogicalOperator &op, idx_t count) {
		    return (op.type == Logical::LOGICAL_ANY_JOIN && count == 2) ||
		           (comparison(op, count) &&
		            !NativePhysicalPlanBuilder::IsSupported(op, Impl::NESTED_LOOP_JOIN, count) &&
		            !NativePhysicalPlanBuilder::IsSupported(op, Impl::HASH_JOIN, count) &&
		            NativePhysicalPlanBuilder::IsSupported(op, Impl::BLOCKWISE_NL_JOIN, count));
	    });
	RegisterPhysicalRule<cbo::PhysicalRecursiveKeyJoin>(registry, "ComparisonToRecursiveKey", Impl::RECURSIVE_KEY_JOIN,
	                                                    MemoPattern::CreateGroupPattern(), comparison);
	RegisterPhysicalRule<cbo::PhysicalAsOfJoin>(registry, "AsOfToSorted", Impl::ASOF_JOIN,
	                                            MemoPattern::CreateGroupPattern(),
	                                            [](const LogicalOperator &op, idx_t count) {
		                                            return op.type == Logical::LOGICAL_ASOF_JOIN && count == 2 &&
		                                                   !op.Cast<LogicalComparisonJoin>().HasArbitraryConditions();
	                                            });
	RegisterPhysicalRule<cbo::PhysicalAsOfLoopJoin>(
	    registry, "AsOfToLoop", Impl::ASOF_LOOP_JOIN, MemoPattern::CreateGroupPattern(),
	    [](const LogicalOperator &op, idx_t count) { return op.type == Logical::LOGICAL_ASOF_JOIN && count == 2; });
	RegisterRelationalRule<cbo::PhysicalPositionalScan, LogicalPositionalJoin>(registry, "PositionalToScan",
	                                                                           Impl::POSITIONAL_SCAN, 2);
	RegisterRelationalRule<cbo::PhysicalPositionalJoin, LogicalPositionalJoin>(registry, "PositionalToJoin",
	                                                                           Impl::POSITIONAL_JOIN, 2);
	RegisterRelationalRule<cbo::PhysicalCrossProduct, LogicalCrossProduct>(registry, "CrossToProduct",
	                                                                       Impl::CROSS_PRODUCT, 2);
	RegisterRelationalRule<cbo::PhysicalLimitedDistinct, LogicalAggregate>(registry, "AggregateToLimitedDistinct",
	                                                                       Impl::LIMITED_DISTINCT, 1);
	RegisterRelationalRule<cbo::PhysicalHashAggregate, LogicalAggregate>(registry, "AggregateToHashAggregate",
	                                                                     Impl::HASH_AGGREGATE, 1);
	RegisterRelationalRule<cbo::PhysicalUngroupedAggregate, LogicalAggregate>(registry, "AggregateToUngroupedAggregate",
	                                                                          Impl::UNGROUPED_AGGREGATE, 1);
	RegisterRelationalRule<cbo::PhysicalPerfectHashAggregate, LogicalAggregate>(
	    registry, "AggregateToPerfectHashAggregate", Impl::PERFECT_HASH_AGGREGATE, 1);
	RegisterRelationalRule<cbo::PhysicalPartitionedAggregate, LogicalAggregate>(
	    registry, "AggregateToPartitionedAggregate", Impl::PARTITIONED_AGGREGATE, 1);
	RegisterPhysicalRule<cbo::PhysicalSetOperation<CostOperation::UNION_ALL>>(
	    registry, "UnionToAll", Impl::UNION_ALL, MemoPattern::CreateGroupPattern(),
	    [](const LogicalOperator &op, idx_t count) { return op.type == Logical::LOGICAL_UNION && count > 1; });
	RegisterPhysicalRule<cbo::PhysicalSetOperation<CostOperation::UNION_DISTINCT>>(
	    registry, "UnionToDistinct", Impl::UNION_DISTINCT, MemoPattern::CreateGroupPattern(),
	    [](const LogicalOperator &op, idx_t count) { return op.type == Logical::LOGICAL_UNION && count > 1; });
	RegisterPhysicalRule<cbo::PhysicalSetOperation<CostOperation::EXCEPT_ALL>>(
	    registry, "ExceptToAll", Impl::EXCEPT_ALL, MemoPattern::CreateGroupPattern(),
	    [](const LogicalOperator &op, idx_t count) { return op.type == Logical::LOGICAL_EXCEPT && count == 2; });
	RegisterPhysicalRule<cbo::PhysicalSetOperation<CostOperation::EXCEPT_DISTINCT>>(
	    registry, "ExceptToDistinct", Impl::EXCEPT_DISTINCT, MemoPattern::CreateGroupPattern(),
	    [](const LogicalOperator &op, idx_t count) { return op.type == Logical::LOGICAL_EXCEPT && count == 2; });
	RegisterPhysicalRule<cbo::PhysicalSetOperation<CostOperation::INTERSECT_ALL>>(
	    registry, "IntersectToAll", Impl::INTERSECT_ALL, MemoPattern::CreateGroupPattern(),
	    [](const LogicalOperator &op, idx_t count) { return op.type == Logical::LOGICAL_INTERSECT && count == 2; });
	RegisterPhysicalRule<cbo::PhysicalSetOperation<CostOperation::INTERSECT_DISTINCT>>(
	    registry, "IntersectToDistinct", Impl::INTERSECT_DISTINCT, MemoPattern::CreateGroupPattern(),
	    [](const LogicalOperator &op, idx_t count) { return op.type == Logical::LOGICAL_INTERSECT && count == 2; });
	RegisterRelationalRule<cbo::PhysicalStagedScan, LogicalGet>(registry, "GetToStagedScan",
	                                                            NativePhysicalImplementation::STAGED_TABLE_SCAN, 0);
	RegisterRelationalRule<cbo::PhysicalLookupScan, LogicalGet>(registry, "GetToLookupScan",
	                                                            NativePhysicalImplementation::LOOKUP_TABLE_SCAN, 0);
	RegisterRelationalRule<cbo::PhysicalDummyScan, LogicalDummyScan>(registry, "DummyScanToDummyScan",
	                                                                 NativePhysicalImplementation::DUMMY_SCAN, 0);
	RegisterRelationalRule<cbo::PhysicalEmptyResult, LogicalEmptyResult>(registry, "EmptyResultToEmptyResult",
	                                                                     NativePhysicalImplementation::EMPTY_RESULT, 0);
	RegisterRelationalRule<cbo::PhysicalStagedFilter, LogicalFilter>(registry, "FilterToStagedFilter",
	                                                                 NativePhysicalImplementation::STAGED_FILTER, 1);
	RegisterRelationalRule<cbo::PhysicalOrder, LogicalOrder>(registry, "OrderToOrder",
	                                                         NativePhysicalImplementation::ORDER, 1);
	RegisterRelationalRule<cbo::PhysicalTopN, LogicalTopN>(registry, "TopNToTopN", NativePhysicalImplementation::TOP_N,
	                                                       1);
	RegisterRelationalRule<cbo::PhysicalTopKeyFilter, LogicalTopKeyFilter>(
	    registry, "TopKeyFilterToTopKeyFilter", NativePhysicalImplementation::TOP_KEY_FILTER, 1);
	RegisterRelationalRule<cbo::PhysicalStreamingLimit, LogicalLimit>(registry, "LimitToStreamingLimit",
	                                                                  NativePhysicalImplementation::STREAMING_LIMIT, 1);
	RegisterColumnDataRule(registry);
	for (bool pushed : {true, false}) {
		RegisterSampleRule(registry, pushed, false);
		RegisterSampleRule(registry, pushed, true);
	}
	RegisterRelationalRule<cbo::PhysicalWindow, LogicalWindow>(registry, "WindowToWindow",
	                                                           NativePhysicalImplementation::WINDOW, 1);
	RegisterRelationalRule<cbo::PhysicalTableInOut, LogicalGet>(registry, "GetToTableInOut",
	                                                            NativePhysicalImplementation::TABLE_IN_OUT, 1);
	RegisterRelationalRule<cbo::PhysicalPivot, LogicalPivot>(registry, "PivotToPivot",
	                                                         NativePhysicalImplementation::PIVOT, 1);
	RegisterRelationalRule<cbo::PhysicalSecureView, LogicalSecureView>(registry, "SecureViewToSecureView",
	                                                                   NativePhysicalImplementation::SECURE_VIEW, 1);
	RegisterRelationalRule<cbo::PhysicalUnnest, LogicalUnnest>(registry, "UnnestToUnnest",
	                                                           NativePhysicalImplementation::UNNEST, 1);
	RegisterRelationalRule<cbo::PhysicalRuntimeValues, LogicalExpressionGet>(
	    registry, "ExpressionGetToRuntimeValues", NativePhysicalImplementation::EXPRESSION_SCAN, 1);
}

struct NativePhysicalCandidateProvider::State {
	const NativeRuleRegistry &registry;
	ClientContext &context;
	const Memo &memo;
	NativeStatisticsProvider &statistics;
	idx_t registered_implementations = 0;
	unordered_map<table_function_get_scan_work_t, shared_ptr<TableFunctionInfo>> scan_work_states;
	unordered_map<table_function_get_staged_scan_t, shared_ptr<TableFunctionInfo>> staged_scan_states;
	unordered_map<table_function_get_staged_filter_t, shared_ptr<TableFunctionInfo>> staged_filter_states;
	unordered_map<hash_t, vector<shared_ptr<const NativeCandidateParameters>>> reusable_parameters;
	using MemoVersion = pair<idx_t, idx_t>;
	mutable MemoVersion observed_memo_version;
	mutable idx_t provider_version;
	mutable unordered_map<idx_t, vector<vector<idx_t>>> unique_sets_cache;
	struct FilterSourceCheck {
		idx_t next = 0;
		optional<bool> supported;
	};
	mutable unordered_map<idx_t, FilterSourceCheck> filter_sources;
	struct SelectedLayout {
		shared_ptr<const CostContext> owner;
		vector<idx_t> positions;
	};
	mutable reference_map_t<const CostContext, unique_ptr<SelectedLayout>> selected_layouts;
	string default_collation;
	idx_t perfect_hash_threshold;
	bool enable_optimizer;
	bool statistics_enabled;
	bool preserve_insertion_order;
	bool cache_operators;
	bool sample_pushdown_enabled;
	bool force_external;
	bool verify_parallelism;
	idx_t native_threads;

	MemoVersion GetMemoVersion() const {
		return {memo.GetVersion(), memo.GetRevision()};
	}

	State(ClientContext &context, const Memo &memo, NativeStatisticsProvider &statistics,
	      const NativeRuleRegistry &registry_p)
	    : registry(registry_p), context(context), memo(memo), statistics(statistics),
	      observed_memo_version(GetMemoVersion()), provider_version(NextNativeProviderVersion()),
	      default_collation(Settings::Get<DefaultCollationSetting>(context)),
	      perfect_hash_threshold(Settings::Get<PerfectHtThresholdSetting>(context)),
	      enable_optimizer(Settings::Get<EnableOptimizerSetting>(context)),
	      statistics_enabled(!Optimizer::OptimizerDisabled(context, OptimizerType::STATISTICS_PROPAGATION)),
	      preserve_insertion_order(Settings::Get<PreserveInsertionOrderSetting>(context)),
	      cache_operators(Settings::Get<EnableCachingOperatorsSetting>(context)),
	      sample_pushdown_enabled(!Optimizer::OptimizerDisabled(context, OptimizerType::SAMPLING_PUSHDOWN)),
	      force_external(Settings::Get<DebugForceExternalSetting>(context)),
	      verify_parallelism(ClientConfig::GetConfig(context).verify_parallelism),
	      native_threads(TaskScheduler::GetScheduler(context).NumberOfThreads()) {
	}

	idx_t GetVersion() const {
		if (TaskScheduler::GetScheduler(context).NumberOfThreads() != native_threads ||
		    ClientConfig::GetConfig(context).verify_parallelism != verify_parallelism) {
			throw InternalException("Native thread policy changed during planning");
		}
		if (Settings::Get<EnableCachingOperatorsSetting>(context) != cache_operators) {
			throw InternalException("Native operator caching policy changed during planning");
		}
		if (Settings::Get<PreserveInsertionOrderSetting>(context) != preserve_insertion_order) {
			throw InternalException("Native physical source order policy changed during planning");
		}
		if (statistics_enabled != !Optimizer::OptimizerDisabled(context, OptimizerType::STATISTICS_PROPAGATION)) {
			throw InternalException("Native aggregate statistics policy changed during planning");
		}
		if (Settings::Get<EnableOptimizerSetting>(context) != enable_optimizer) {
			throw InternalException("Native Window optimizer policy changed during planning");
		}
		if (Settings::Get<DefaultCollationSetting>(context) != default_collation) {
			throw InternalException("Native physical candidate collation changed during planning");
		}
		if (Settings::Get<PerfectHtThresholdSetting>(context) != perfect_hash_threshold) {
			throw InternalException("Native physical candidate perfect hash threshold changed during planning");
		}
		if (sample_pushdown_enabled != !Optimizer::OptimizerDisabled(context, OptimizerType::SAMPLING_PUSHDOWN)) {
			throw InternalException("Native sampling pushdown policy changed during planning");
		}
		if (force_external != Settings::Get<DebugForceExternalSetting>(context)) {
			throw InternalException("Native external execution policy changed during planning");
		}
		if (observed_memo_version != GetMemoVersion()) {
			unique_sets_cache.clear();
			filter_sources.clear();
			selected_layouts.clear();
			observed_memo_version = GetMemoVersion();
			provider_version = NextNativeProviderVersion();
		}
		return provider_version;
	}

	MemoSlotMapping Slots(GroupId from, GroupId to, NativeCandidateWork &work,
	                      optional_ptr<Memo::SlotMappingProgress> progress = nullptr) const {
		return memo.GetSlotMapping(
		    from, to, [&]() { work.Step(); }, progress);
	}

	void AppendColumns(GroupId group, NativeCandidateWork &work, vector<PropertyColumn> &result,
	                   optional_ptr<const MemoSlotMapping> slots = nullptr) const {
		auto layout = memo.GetOutputLayout(group, [&]() { work.Step(); });
		result.reserve(layout.GetColumnCount());
		while (result.size() < layout.GetColumnCount()) {
			work.Step();
			auto slot = result.size();
			result.push_back({slot, layout.GetType(slots ? slots->GetTarget(slot) : slot)});
		}
	}

	vector<PropertyColumn> Columns(GroupId group, NativeCandidateWork &work) const {
		vector<PropertyColumn> result;
		AppendColumns(group, work, result);
		return result;
	}

	using SlotKeys = vector<vector<idx_t>>;
	struct KeyBindings {
		optional<SlotKeys> keys;
		vector<column_binding_set_t> translated;
		column_binding_set_t columns;
		idx_t next = 0;

		void Translate(const vector<ColumnBinding> &bindings, NativeCandidateWork &work) {
			while (translated.size() < keys->size()) {
				auto &key = (*keys)[translated.size()];
				while (next < key.size()) {
					work.Step();
					auto slot = key[next];
					if (slot >= bindings.size()) {
						throw InternalException("Native unique-set child slot is outside its layout");
					}
					columns.insert(bindings[slot]);
					next++;
				}
				translated.push_back(std::move(columns));
				columns.clear();
				next = 0;
			}
		}
	};

	struct UniqueGroup;
	struct UniqueExpression {
		explicit UniqueExpression(GroupExpressionId expression_p) : expression(expression_p) {
		}
		GroupExpressionId expression;
		bool entered = false;
		optional<vector<column_binding_set_t>> native;
		unique_ptr<UniqueGroup> child;
		KeyBindings input;
		column_binding_map_t<idx_t> outputs;
		idx_t binding = 0;
		SlotKeys result;
		vector<idx_t> slots;
		optional<SlotKeys> keys;
		Memo::SlotMappingProgress walk;
		optional<MemoSlotMapping> mapping;
		idx_t key = 0;
	};
	struct UniqueGroup {
		optional<MemoVersion> version;
		idx_t next = 0;
		unique_ptr<UniqueExpression> current;
		SlotKeys result;
	};
	struct UniqueWalk {
		idx_t nodes = 0;
		unordered_set<idx_t> active;
		UniqueGroup root;
	};

	SlotKeys UniqueSetsForExpression(NativeCandidateWork &work, idx_t depth, UniqueWalk &walk, UniqueExpression &step,
	                                 const MemoVersion &version) {
		const auto expression = step.expression;
		if (!step.entered) {
			if (depth >= 1000) {
				throw InvalidInputException("Native unique-set dependency limit exceeded");
			}
			auto cached = unique_sets_cache.find(expression.index);
			if (cached != unique_sets_cache.end()) {
				return cached->second;
			}
			if (!walk.active.insert(expression.index).second) {
				return {};
			}
			if (++walk.nodes > 100000) {
				throw InvalidInputException("Native unique-set dependency limit exceeded");
			}
			step.entered = true;
		}
		auto &snapshot = memo.GetOperatorSnapshot(expression);
		auto &bindings = snapshot.GetOutputBindings();
		if (!step.native) {
			auto get_child_keys = [&](idx_t i) {
				if (!step.input.keys) {
					if (!step.child) {
						step.child = make_uniq<UniqueGroup>();
					}
					step.input.keys =
					    UniqueSets(memo.GetChildGroups(expression)[i], work, depth + 1, walk, *step.child);
					step.child.reset();
				}
				step.input.Translate(snapshot.GetChildOutputBindings()[i], work);
				return std::move(step.input.translated);
			};
			if (!step.child && !step.input.keys) {
				work.Step();
			}
			step.native = RelationProperties::GetOperatorUniqueSets(snapshot.GetOperator(), bindings,
			                                                        snapshot.GetChildOutputBindings(), get_child_keys);
			step.input = KeyBindings();
		}
		while (step.binding < bindings.size()) {
			work.Step();
			step.outputs.emplace(bindings[step.binding], step.binding);
			step.binding++;
		}
		while (step.result.size() < step.native->size()) {
			auto &key = (*step.native)[step.result.size()];
			while (!key.empty()) {
				work.Step();
				auto found = step.outputs.find(*key.begin());
				if (found == step.outputs.end()) {
					throw InternalException("Native unique-set proof escaped its output layout");
				}
				step.slots.push_back(found->second);
				key.erase(key.begin());
			}
			std::sort(step.slots.begin(), step.slots.end());
			step.slots.erase(std::unique(step.slots.begin(), step.slots.end()), step.slots.end());
			step.result.push_back(std::move(step.slots));
			step.slots.clear();
		}
		work.Step();
		if (GetMemoVersion() != version) {
			throw InternalException("Memo changed during native unique-set derivation");
		}
		walk.active.erase(expression.index);
		auto &result = step.result;
		std::sort(result.begin(), result.end());
		result.erase(std::unique(result.begin(), result.end()), result.end());
		return unique_sets_cache.emplace(expression.index, std::move(result)).first->second;
	}

	SlotKeys UniqueSets(GroupId group, NativeCandidateWork &work, idx_t depth, UniqueWalk &walk, UniqueGroup &frame) {
		if (!frame.version) {
			work.Step();
			frame.version = GetMemoVersion();
		}
		if (*frame.version != GetMemoVersion()) {
			throw InternalException("Memo changed during native unique-set remapping");
		}
		while (true) {
			if (!frame.current) {
				auto member = work.NextMember(memo, group, frame.next);
				if (!member) {
					break;
				}
				frame.current = make_uniq<UniqueExpression>(*member);
			}
			auto &step = *frame.current;
			if (!step.keys) {
				step.keys = UniqueSetsForExpression(work, depth, walk, step, *frame.version);
			}
			if (!step.mapping) {
				step.mapping = Slots(memo.GetExpressionGroup(step.expression), group, work, &step.walk);
			}
			while (step.key < step.keys->size()) {
				auto &key = (*step.keys)[step.key];
				while (step.slots.size() < key.size()) {
					work.Step();
					auto slot = key[step.slots.size()];
					if (slot >= step.mapping->GetColumnCount()) {
						throw InternalException("Native unique-set owner slot is outside its layout");
					}
					step.slots.push_back(step.mapping->GetTarget(slot));
				}
				std::sort(step.slots.begin(), step.slots.end());
				frame.result.push_back(std::move(step.slots));
				step.slots.clear();
				step.key++;
			}
			frame.current.reset();
		}
		work.Step();
		if (GetMemoVersion() != *frame.version) {
			throw InternalException("Memo changed during native unique-set remapping");
		}
		auto &result = frame.result;
		std::sort(result.begin(), result.end());
		result.erase(std::unique(result.begin(), result.end()), result.end());
		return std::move(result);
	}

	void PrepareStatisticsRequests(SearchCandidate &candidate, NativeCandidateWork &work,
	                               optional_ptr<Memo::SlotMappingProgress> progress = nullptr) {
		if (candidate.children.empty()) {
			return;
		}
		const auto version = GetMemoVersion();
		const auto owner = memo.GetExpressionGroup(candidate.expression);
		const auto canonical = memo.ResolveGroup(owner);
		auto layout = memo.GetOutputLayout(canonical, [&]() { work.Step(); });
		shared_ptr<const NativeChildStatisticsColumns> dependencies;
		optional<MemoSlotMapping> output_slots;
		if (!candidate.enforcer) {
			dependencies =
			    memo.GetOperatorSnapshot(candidate.expression).GetChildStatisticsColumns([&]() { work.Step(); });
			D_ASSERT(dependencies->local.size() == candidate.children.size());
			if (owner != canonical) {
				output_slots = memo.GetSlotMapping(
				    canonical, owner, [&]() { work.Step(); }, progress);
			}
		}
		candidate.child_request =
		    [this, version, request = std::move(candidate.child_request), layout = std::move(layout),
		     dependencies = std::move(dependencies), output_slots = std::move(output_slots),
		     children = candidate.children.size()](idx_t child, const OptimizationContextKey &parent,
		                                           const vector<shared_ptr<const CostContext>> &previous) {
			    if (version != GetMemoVersion() || child >= children) {
				    throw InternalException("Stale or invalid native statistics child request");
			    }
			    auto result = request(child, parent, previous);
			    auto inputs = result.inputs ? *result.inputs : parent.inputs;
			    auto columns = result.inputs ? result.inputs->relational.statistics_columns : vector<PropertyColumn>();
			    if (dependencies) {
				    const auto &local = dependencies->local[child];
				    columns.insert(columns.end(), local.begin(), local.end());
			    }
			    for (auto &needed : parent.inputs.relational.statistics_columns) {
				    if (needed.slot >= layout.GetColumnCount() ||
				        !needed.type.EqualsIncludingCollation(layout.GetType(needed.slot))) {
					    throw InvalidInputException("Native statistics request changes an output slot or type");
				    }
				    if (dependencies) {
					    const auto slot = output_slots ? output_slots->GetTarget(needed.slot) : needed.slot;
					    for (auto &dependency : dependencies->forwarded[slot]) {
						    if (dependency.first == child) {
							    columns.push_back(dependency.second);
						    }
					    }
				    } else {
					    columns.push_back(needed);
				    }
			    }
			    if (!dependencies) {
				    for (auto &key : parent.required.order.keys) {
					    columns.push_back({key.slot, layout.GetType(key.slot)});
				    }
			    }
			    std::sort(columns.begin(), columns.end(),
			              [](const PropertyColumn &a, const PropertyColumn &b) { return a.slot < b.slot; });
			    columns.erase(std::unique(columns.begin(), columns.end()), columns.end());
			    inputs.relational.statistics_columns = std::move(columns);
			    result.inputs = std::move(inputs);
			    return result;
		    };
	}

	bool HasDummyValuesInput(GroupExpressionId expression) const {
		const auto &children = memo.GetChildGroups(expression);
		return children.size() == 1 &&
		       memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(children[0])).GetOperator().type ==
		           LogicalOperatorType::LOGICAL_DUMMY_SCAN;
	}

	bool SupportsStagedFilter(GroupId group, NativeCandidateWork &work) const {
		if (observed_memo_version != GetMemoVersion()) {
			GetVersion();
		}
		group = memo.ResolveGroup(group);
		auto &check = filter_sources[group.index];
		if (check.supported.has_value()) {
			return *check.supported;
		}
		// Publish a negative answer only after every input has been checked.
		bool supported = false;
		while (auto member = work.NextMember(memo, group, check.next)) {
			const auto &source = memo.GetOperatorSnapshot(*member).GetOperator();
			if (source.type == LogicalOperatorType::LOGICAL_GET &&
			    source.Cast<LogicalGet>().function.get_staged_filter) {
				supported = true;
				break;
			}
		}
		check.supported = supported;
		return supported;
	}

	bool RequiresCTEMaterialization(const SearchEnvironment &environment) const {
		// A recursive term schedules its events separately. A producer cannot finish a direct consumer across
		// schedules.
		return environment.resources.require_known_memory || statistics.HasRecursiveCTE();
	}

	optional_ptr<const BoundColumnRefExpression> RecursiveKeyColumn(const Expression &expression,
	                                                                NativeCandidateWork &work) const {
		optional_ptr<const Expression> input = expression;
		while (input->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
			work.budget.CheckInterrupt();
			const auto &children = input->Cast<BoundFunctionExpression>().GetChildren();
			if (children.size() != 1) {
				return nullptr;
			}
			input = children.front().get();
		}
		if (input->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			return nullptr;
		}
		const auto &column = input->Cast<BoundColumnRefExpression>();
		const auto &type = column.GetReturnType();
		if (column.Depth() != 0 || type.IsNested()) {
			return nullptr;
		}
		if (type.IsIntegral()) {
			if (input.get() != &expression) {
				return nullptr;
			}
			return column;
		}
		unique_ptr<Expression> expected = column.Copy();
		ExpressionBinder::PushCollation(context, expected, type);
		if (!Expression::Equals(expression, *expected)) {
			return nullptr;
		}
		return column;
	}

	struct RecursiveKeyMatch {
		bool partial;
		idx_t residuals;
	};

	optional<RecursiveKeyMatch> MatchRecursiveKeys(GroupExpressionId expression, NativeCandidateWork &work) const {
		const auto &snapshot = memo.GetOperatorSnapshot(expression);
		const auto &join = snapshot.GetOperator().Cast<LogicalComparisonJoin>();
		const auto &children = memo.GetChildGroups(expression);
		if (!NativePhysicalPlanBuilder::IsSupported(join, NativePhysicalImplementation::RECURSIVE_KEY_JOIN,
		                                            children.size())) {
			return nullopt;
		}
		const auto &left = memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(children[0])).GetOperator();
		if (left.type == LogicalOperatorType::LOGICAL_CTE_REF && left.Cast<LogicalCTERef>().is_recurring) {
			return nullopt;
		}
		auto reader = memo.GetRepresentativeExpressionId(children[1]);
		const auto &state = memo.GetOperatorSnapshot(reader);
		if (state.GetOperator().type != LogicalOperatorType::LOGICAL_CTE_REF) {
			return nullopt;
		}
		const auto &ref = state.GetOperator().Cast<LogicalCTERef>();
		if (!ref.is_recurring || ref.correlated_columns || memo.ResolveGroup(children[1]) != children[1] ||
		    state.GetOutputBindings() != memo.GetOriginalOutputBindings(children[1])) {
			return nullopt;
		}
		auto owner = statistics.GetUniqueCTEDefinition(reader);
		if (!owner || !statistics.IsRecursiveCTEReference(reader)) {
			return nullopt;
		}
		const auto &cte = memo.GetOperatorSnapshot(*owner).GetOperator().Cast<LogicalRecursiveCTE>();
		if (cte.key_targets.empty()) {
			return nullopt;
		}
		unordered_set<idx_t> keys;
		for (auto &key : cte.key_targets) {
			work.budget.CheckInterrupt();
			keys.insert(key->Cast<BoundColumnRefExpression>().Binding().column_index.GetIndex());
		}
		const auto &bindings = snapshot.GetChildOutputBindings()[1];
		idx_t residuals = 0;
		for (auto &condition : join.conditions) {
			work.budget.CheckInterrupt();
			auto comparison = condition.GetComparisonType();
			if (comparison != ExpressionType::COMPARE_EQUAL &&
			    comparison != ExpressionType::COMPARE_NOT_DISTINCT_FROM) {
				residuals++;
				continue;
			}
			auto column = RecursiveKeyColumn(condition.GetRHS(), work);
			auto probe = RecursiveKeyColumn(condition.GetLHS(), work);
			if (!column || !probe || !column->GetReturnType().EqualsIncludingCollation(probe->GetReturnType())) {
				return nullopt;
			}
			auto index = column->Binding().column_index;
			if (!index.IsValid() || index.GetIndex() >= bindings.size() ||
			    bindings[index.GetIndex()] != column->Binding() || !keys.erase(index.GetIndex())) {
				return nullopt;
			}
		}
		if (keys.size() == cte.key_targets.size()) {
			return nullopt;
		}
		return RecursiveKeyMatch {!keys.empty(), residuals};
	}

	vector<NativePhysicalImplementation> Implementations(GroupExpressionId expression,
	                                                     NativeCandidateWork &work) const {
		const auto &op = memo.GetOperatorSnapshot(expression).GetOperator();
		if (op.type == LogicalOperatorType::LOGICAL_EXPRESSION_GET && HasDummyValuesInput(expression) &&
		    op.Cast<LogicalExpressionGet>().IsFoldable()) {
			return {NativePhysicalImplementation::COLUMN_DATA_SCAN};
		}
		const auto &children = memo.GetChildGroups(expression);
		const bool filter_source = op.type == LogicalOperatorType::LOGICAL_FILTER && children.size() == 1 &&
		                           SupportsStagedFilter(children[0], work);
		auto implementations = NativeImplementations(registry, op, children.size(), filter_source);
		if (op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN && statistics.HasRecursiveCTE()) {
			if (MatchRecursiveKeys(expression, work)) {
				implementations.push_back(NativePhysicalImplementation::RECURSIVE_KEY_JOIN);
			}
			implementations.erase(
			    std::remove(implementations.begin(), implementations.end(), NativePhysicalImplementation::IE_JOIN),
			    implementations.end());
		}
		return implementations;
	}

	shared_ptr<const NativeCandidateParameters>
	FreezeCandidateParameters(GroupExpressionId expression, NativePhysicalImplementation implementation,
	                          const OrderSpec &order, idx_t estimated_cardinality, NativeCandidateProgram program,
	                          bool alternate) {
		if (registered_implementations >= 100000) {
			throw InvalidInputException("Native physical implementation limit exceeded");
		}
		const auto version = GetMemoVersion();
		const auto registration_version = observed_memo_version == version ? provider_version : GetVersion();
		auto parameters = make_shared_ptr<const NativeCandidateParameters>(NativeCandidateParameters {
		    ImplementationId(registered_implementations), expression, implementation,
		    EncodeNativePhysicalOperator(implementation, alternate), order, estimated_cardinality, registration_version,
		    version.first, version.second, std::move(program), nullptr});
		registered_implementations++;
		return parameters;
	}

	struct RegistrationProgress {
		hash_t hash = 0;
		idx_t key = 0;
		idx_t existing = 0;
	};

	shared_ptr<const NativeCandidateParameters>
	Register(GroupExpressionId expression, NativePhysicalImplementation implementation, const OrderSpec &order,
	         idx_t estimated_cardinality, NativeCandidateWork &work, NativeCandidateProgram &&program = {},
	         bool alternate = false, optional_ptr<RegistrationProgress> progress = nullptr) {
		RegistrationProgress scratch;
		auto &cursor = progress ? *progress : scratch;
		auto &hash = cursor.hash;
		if (!cursor.key) {
			hash = CombineHash(Hash(expression.index), Hash(memo.GetVersion()));
			hash = CombineHash(hash, Hash(estimated_cardinality));
			hash = CombineHash(hash, Hash(static_cast<uint8_t>(implementation)));
			if (alternate) {
				hash = CombineHash(hash, Hash(alternate));
			}
		}
		for (; cursor.key < order.keys.size(); cursor.key++) {
			auto &key = order.keys[cursor.key];
			work.Step();
			hash = CombineHash(hash, Hash(key.slot));
			hash = CombineHash(hash, Hash(static_cast<uint8_t>(key.direction)));
			hash = CombineHash(hash, Hash(static_cast<uint8_t>(key.null_order)));
			hash = CombineHash(hash, Hash(key.collation.c_str(), key.collation.size()));
		}
		auto bucket =
		    CombineHash(hash, Hash(static_cast<uint8_t>(order.keys.empty() ? PropertyScope::LOCAL : order.scope)));
		// Reuse identities for parameter-free operators and normalized sort keys.
		const bool reusable = std::holds_alternative<std::monostate>(program) ||
		                      std::holds_alternative<vector<BoundOrderByNode>>(program);
		auto found = reusable_parameters.find(bucket);
		if (reusable && found != reusable_parameters.end()) {
			for (; cursor.existing < found->second.size(); cursor.existing++) {
				const auto &existing = found->second[cursor.existing];
				work.Step();
				if (existing->expression == expression && existing->implementation == implementation &&
				    IsAlternateNativePhysicalOperator(existing->physical_operator) == alternate &&
				    existing->memo_version == memo.GetVersion() && existing->memo_revision == memo.GetRevision() &&
				    existing->enforced_order == order && existing->estimated_cardinality == estimated_cardinality) {
					return existing;
				}
			}
		}
		work.Step();
		auto parameters = FreezeCandidateParameters(expression, implementation, order, estimated_cardinality,
		                                            std::move(program), alternate);
		if (reusable) {
			reusable_parameters[bucket].push_back(parameters);
		}
		return parameters;
	}

	const NativeCandidateParameters &ValidateParameters(const shared_ptr<const NativeCandidateParameters> &parameters,
	                                                    ImplementationId implementation) const {
		if (!implementation.IsValid() || !parameters || parameters->id != implementation) {
			throw InternalException("Missing or mismatched native implementation parameters");
		}
		const auto version = GetVersion();
		statistics.GetVersion();
		if (parameters->provider_version != version || parameters->memo_version != memo.GetVersion() ||
		    parameters->memo_revision != memo.GetRevision()) {
			throw InternalException("Stale native implementation parameters");
		}
		return *parameters;
	}

	const NativeCandidateParameters &Parameters(const CostContext &selected) const {
		const auto &parameters = ValidateParameters(selected.native_parameters, selected.implementation);
		if (selected.key.implementations != parameters.provider_version ||
		    selected.expression != parameters.expression) {
			throw InternalException("Native selection belongs to different implementation parameters");
		}
		return parameters;
	}

	// Each preparation cursor owns one frozen child layout. Charge the caller only after lookup can finish.
	struct InputSlots {
		BindingPrefixIndex index;

		optional_idx Find(const NativeOperatorSnapshot &snapshot, idx_t child, ColumnBinding binding,
		                  NativeCandidateWork &work) {
			return index.Find(snapshot.GetChildOutputBindings().at(child), binding, [&]() { work.Step(); });
		}

		idx_t Require(const NativeOperatorSnapshot &snapshot, idx_t child, ColumnBinding binding,
		              NativeCandidateWork &work) {
			auto slot = Find(snapshot, child, binding, work);
			work.Step();
			if (!slot.IsValid()) {
				throw InternalException("Native physical candidate lost its input binding");
			}
			return slot.GetIndex();
		}

		optional_idx Resolve(const NativeOperatorSnapshot &snapshot, const Expression &key, NativeCandidateWork &work) {
			if (key.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
			    key.Cast<BoundColumnRefExpression>().Depth()) {
				work.Step();
				return {};
			}
			return Require(snapshot, 0, key.Cast<BoundColumnRefExpression>().Binding(), work);
		}
	};

	struct SortCostProgress {
		vector<ColumnBinding> bindings;
		vector<idx_t> projections;
		vector<LogicalType> types;
		unique_ptr<ColumnBindingResolver> resolver;
		vector<BoundOrderByNode> orders;
		double key_bytes = 0;
		double payload_bytes = 0;
		bool variable_state = false;
		bool ready = false;
	};

	void PrepareSortCost(const vector<BoundOrderByNode> &orders, const vector<PropertyColumn> &columns,
	                     NativeCandidateWork &work, CostInput &cost, SortCostProgress &cursor) {
		if (orders.empty()) {
			cost.operation = CostOperation::PASS_THROUGH;
			return;
		}
		if (!cursor.ready) {
			while (cursor.types.size() < columns.size()) {
				work.Step();
				cursor.types.push_back(columns[cursor.types.size()].type);
			}
			if (!cursor.resolver) {
				cursor.resolver = make_uniq<ColumnBindingResolver>(std::move(cursor.bindings), cursor.types);
			}
			while (cursor.orders.size() < orders.size()) {
				work.Step();
				cursor.orders.push_back(orders[cursor.orders.size()].Copy());
				cursor.resolver->VisitExpression(&cursor.orders.back().expression);
			}
			duckdb::Sort sort(context, cursor.orders, cursor.types, std::move(cursor.projections));
			cursor.key_bytes = double(sort.GetKeyLayout().GetRowWidth());
			cursor.payload_bytes = double(sort.GetPayloadLayout().GetRowWidth());
			cursor.variable_state = !sort.GetKeyLayout().AllConstant() || !sort.GetPayloadLayout().AllConstant();
			work.budget.CheckInterrupt();
			cursor.ready = true;
			cursor.resolver.reset();
			cursor.orders.clear();
			cursor.types.clear();
		}
		cost.sort_key_bytes = cursor.key_bytes;
		cost.sort_payload_bytes = cursor.payload_bytes;
		cost.variable_state = cursor.variable_state;
	}

	double AggregateHashBytes(double rows) {
		if (rows >= double(uint64_t(1) << 62)) {
			return std::numeric_limits<double>::max();
		}
		return double(GroupedAggregateHashTable::GetCapacityForCount(NativeCandidateEstimatedRows(rows))) *
		       double(sizeof(ht_entry_t));
	}

	static void AddAggregateUpdates(CostAggregateStateWork &work, const BoundAggregateFunction &function, double rows,
	                                CostOperation operation) {
		work.update_rows = NativeCandidateAdd(work.update_rows, rows);
		const bool ungrouped = operation == CostOperation::UNGROUPED_AGGREGATE;
		if (!ungrouped && operation != CostOperation::PARTITIONED_AGGREGATE) {
			return;
		}
		if (!function.HasStateClusterUpdateCallback()) {
			work.state_pointer_writes = NativeCandidateAdd(work.state_pointer_writes, rows);
		} else if (ungrouped && function.GetProperties().GetBooleanProperty(INTEGER_ACCUMULATION_PROPERTY)) {
			work.integer_accumulation_rows = NativeCandidateAdd(work.integer_accumulation_rows, rows);
		}
	}

	idx_t NativeRowGroupWorkers(const LogicalGet &get) const {
		if (native_threads == 1 || verify_parallelism || !statistics_enabled ||
		    !get.function.get_partition_stats_bounded || !TableScanFunction::SupportsBindDataCopy(get.function)) {
			return 1;
		}
		const auto &bind = get.bind_data->Cast<TableScanBindData>();
		if (bind.is_index_scan || bind.is_create_index || bind.order_options || bind.partitions_to_scan) {
			return 1;
		}
		return MinValue(native_threads, bind.table.Cast<DuckTableEntry>().GetStorage().MaxThreads(context));
	}

	struct PartitionReadProgress {
		optional_idx count;
		idx_t paid = 0;
		optional<vector<PartitionColumnStatistics>> ranges;
		idx_t range = 0;
	};

	bool ReadPartitionStatistics(const LogicalGet &get, ProjectionIndex column, NativeCandidateWork &work,
	                             PartitionReadProgress &cursor) {
		static constexpr idx_t MAX_ROW_GROUPS = 64;
		if (!cursor.ranges) {
			if (!cursor.count.IsValid()) {
				const auto &bind = get.bind_data->Cast<TableScanBindData>();
				auto &storage = bind.table.Cast<DuckTableEntry>().GetStorage();
				const auto count = storage.GetRowGroupCountWithoutLoading(context);
				if (count < 2 || count > MAX_ROW_GROUPS) {
					return false;
				}
				cursor.count = count;
			}
			// Prepay enumeration and column capture. No row group lease may cross a stage boundary.
			const auto count = cursor.count.GetIndex();
			while (cursor.paid < 2 * count) {
				work.Step();
				cursor.paid++;
			}
			cursor.ranges = CaptureSourcePartitionColumnStatistics(context, get, column, count,
			                                                       [&]() { work.budget.CheckInterrupt(); });
			work.budget.CheckInterrupt();
			GetVersion();
			if (!cursor.ranges || cursor.ranges->size() != count) {
				return false;
			}
		}
		return true;
	}

	struct SinkCopyProgress : PartitionReadProgress {
		Memo::SlotMappingProgress mapping;
		optional_idx position;
		idx_t nonempty = 0;
		idx_t workers = 0;
		double rows = 0;
		map<hugeint_t, int32_t> endpoints;
		optional<map<hugeint_t, int32_t>::const_iterator> point;
		hugeint_t previous;
		int32_t active = 0;
		double covered = 0;
		double copies = 0;
	};

	optional<double> EstimateSinkStateCopies(GroupExpressionId expression, const Expression &key,
	                                         const CostContext &input, NativeCandidateWork &work,
	                                         SinkCopyProgress &cursor) {
		const auto &source = input.properties.partition_source;
		const auto &type = key.GetReturnType();
		if (!source.source.IsValid() || key.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
		    !type.IsIntegral() || type.InternalType() == PhysicalType::INT128 ||
		    type.InternalType() == PhysicalType::UINT128 || input.input.output.has_unknown_rows) {
			return {};
		}
		if (!cursor.position.IsValid()) {
			const auto &ref = key.Cast<BoundColumnRefExpression>();
			const auto &bindings = memo.GetOperatorSnapshot(expression).GetChildOutputBindings()[0];
			auto binding = std::find(bindings.begin(), bindings.end(), ref.Binding());
			if (ref.Depth() || binding == bindings.end()) {
				return {};
			}
			const auto child = memo.GetChildGroups(expression)[0];
			const auto slot =
			    Slots(child, input.key.group, work, cursor.mapping).GetTarget(idx_t(binding - bindings.begin()));
			cursor.position = source.columns[slot];
			if (!cursor.position.IsValid()) {
				return {};
			}
		}
		const auto position = cursor.position;
		auto &get =
		    memo.GetOperatorSnapshot(GroupExpressionId(source.source.GetIndex())).GetOperator().Cast<LogicalGet>();
		if (!cursor.workers) {
			cursor.workers = NativeRowGroupWorkers(get);
			if (cursor.workers < 2) {
				return {};
			}
		}
		const auto column =
		    get.projection_ids.empty() ? ProjectionIndex(position.GetIndex()) : get.projection_ids[position.GetIndex()];
		if (!ReadPartitionStatistics(get, column, work, cursor)) {
			return {};
		}
		auto &endpoints = cursor.endpoints;
		for (; cursor.range < cursor.ranges->size(); cursor.range++) {
			work.Step();
			const auto &range = (*cursor.ranges)[cursor.range];
			if (!range.count) {
				continue;
			}
			const auto &stats = range.statistics;
			if (range.count_type != CountType::COUNT_EXACT || !range.min_max_exact || !stats || stats->CanHaveNull() ||
			    !NumericStats::HasMinMax(*stats)) {
				return {};
			}
			const auto lower = NumericStats::Min(*stats).GetValue<hugeint_t>();
			const auto upper = NumericStats::Max(*stats).GetValue<hugeint_t>();
			endpoints[lower]++;
			endpoints[upper + 1]--;
			cursor.nonempty++;
			cursor.rows += double(range.count);
		}
		if (cursor.nonempty < 2 || cursor.rows != input.input.output.local_rows) {
			return {};
		}
		// Weight each key interval by the number of workers that could see it.
		if (!cursor.point) {
			cursor.point = endpoints.cbegin();
			cursor.previous = endpoints.begin()->first;
		}
		for (auto &it = *cursor.point; it != endpoints.cend(); ++it) {
			work.Step();
			if (cursor.active > 0) {
				const auto width = Hugeint::Cast<double>(it->first - cursor.previous);
				cursor.covered += width;
				cursor.copies += width * double(MinValue(idx_t(cursor.active), cursor.workers));
			}
			cursor.previous = it->first;
			cursor.active += it->second;
		}
		return cursor.covered > 0 ? optional<double>(cursor.copies / cursor.covered) : nullopt;
	}

	struct DistinctReplayProgress {
		unique_ptr<LogicalAggregate> grouping;
		CostRelation replay;
		double qualifying_rows = 0;
		bool estimated = false;
		idx_t width = 0;
		NativeTypeWidthWalk walk;
	};

	struct HashGroupingProgress {
		GroupingSet::const_iterator key;
		vector<LogicalType> types;
		vector<ProjectionIndex> keys;
		shared_ptr<TupleDataLayout> layout;
		bool regular_done = false;
		unique_ptr<DistinctAggregateData> data;
		unordered_set<idx_t> priced;
		idx_t replay_index = 0;
		optional<DistinctReplayProgress> replay;
		idx_t table = 0;
		bool table_started = false;
	};

	struct AggregateHashProgress {
		vector<idx_t> state_sizes;
		vector<AggregateObject> objects;
		bool has_filters = false;
		bool has_non_distinct = false;
		bool has_distinct = false;
		GroupingSet all;
		vector<unique_ptr<Expression>> expressions;
		vector<unique_ptr<Expression>> filters;
		unique_ptr<Expression> copy;
		idx_t child = 0;
		idx_t filter = 0;
		idx_t next_reference = 0;
		unique_ptr<DistinctAggregateCollectionInfo> info;
		optional<CostInput> cost;
		double empty_state_bytes = 0;
		bool awaiting_first_output = false;
		idx_t set_index = 0;
		optional<HashGroupingProgress> grouping;
		optional<AggregateStateMemoryInfo> state;
		unique_ptr<SinkCopyProgress> sink;

		void PrepareBindings(LogicalAggregate &aggregate, NativeCandidateWork &work) {
			D_ASSERT(state_sizes.size() == aggregate.expressions.size());
			while (objects.size() < aggregate.expressions.size()) {
				work.Step();
				const auto index = objects.size();
				auto &bound = aggregate.expressions[index]->Cast<BoundAggregateExpression>();
				objects.push_back(MakeAggregateObject(bound, state_sizes[index]));
				has_filters |= bool(bound.GetFilter());
				has_non_distinct |= !bound.IsDistinct();
				has_distinct |= bound.IsDistinct();
			}
			if (aggregate.grouping_sets.empty()) {
				while (all.size() < aggregate.groups.size()) {
					work.Step();
					all.insert(ProjectionIndex(all.size()));
				}
			}
			while (expressions.size() < aggregate.expressions.size()) {
				if (!copy) {
					work.Step();
					copy = aggregate.expressions[expressions.size()]->Copy();
				}
				auto &aggr = copy->Cast<BoundAggregateExpression>();
				if (aggr.IsDistinct()) {
					// Native extraction gives each DISTINCT argument its own projected column.
					auto &arguments = aggr.GetChildrenMutable();
					for (; child < arguments.size(); child++) {
						work.Step();
						auto &argument = arguments[child];
						argument = make_uniq<BoundReferenceExpression>(argument->GetReturnType(), next_reference++);
					}
					if (aggr.GetFilter()) {
						auto &predicate = aggr.GetFilterMutable();
						for (; filter < filters.size(); filter++) {
							work.Step();
							if (!predicate->IsVolatile() && Expression::Equals(*filters[filter], *predicate)) {
								break;
							}
						}
						if (filter == filters.size()) {
							filters.push_back(predicate->Copy());
						}
						predicate = make_uniq<BoundReferenceExpression>(predicate->GetReturnType(), filter);
						next_reference++;
					}
				}
				expressions.push_back(std::move(copy));
				child = filter = 0;
			}
		}
	};

	static void AddClusterPermutationWork(CostInput &cost, idx_t clustered_count, double groups) {
		// Estimate a permutation write per row when each cursor can keep the key domain hot.
		if (!BaseAggregateHashTable::CanCluster(clustered_count) || groups >= ClusteredAggr::MAX_HOTKEYS / 2) {
			return;
		}
		const auto batches = cost.inputs[0].Batches();
		if (batches.rows >= batches.chunks * ClusteredAggr::SAMPLE_SIZE) {
			cost.extra_cpu_work = NativeCandidateAdd(cost.extra_cpu_work, batches.rows);
		}
	}

	void PrepareAggregateHashState(LogicalAggregate &aggregate, const SearchEnvironment &environment,
	                               NativeCandidateWork &work, CostInput &output, AggregateHashProgress &cursor,
	                               const vector<CardinalityValue> &grouping_set_rows,
	                               optional_ptr<const RelationStats> input_statistics,
	                               const unordered_map<idx_t, RelationStats> &distinct_filters, bool ungrouped,
	                               GroupExpressionId expression, optional_ptr<const CostContext> selected_input) {
		auto &buffer_manager = BufferManager::GetBufferManager(context);
		const auto threads = TaskScheduler::GetScheduler(context).NumberOfThreads();
		const auto block_size = buffer_manager.GetBlockAllocSize();
		const auto operator_limit = buffer_manager.GetOperatorMemoryLimit();
		const auto budget = MinValue(environment.resources.memory_limit_bytes, double(buffer_manager.GetMaxMemory()));
		const auto count = MaxValue<idx_t>(1, aggregate.grouping_sets.size());
		D_ASSERT(grouping_set_rows.empty() || grouping_set_rows.size() == count);
		if (!cursor.cost) {
			cursor.PrepareBindings(aggregate, work);
			if (!ungrouped && !cursor.has_distinct && count == 1) {
				AddClusterPermutationWork(output, BaseAggregateHashTable::CountAggregatesClustered(cursor.objects),
				                          output.groups);
			}
			cursor.info = DistinctAggregateCollectionInfo::Create(cursor.expressions);
			work.budget.CheckInterrupt();
			cursor.awaiting_first_output = !cursor.has_distinct && (threads == 1 || count == 1);
			cursor.empty_state_bytes = ungrouped ? output.group_state_bytes : 0;
			output.group_state_bytes = cursor.empty_state_bytes;
			output.fixed_memory_bytes = cursor.empty_state_bytes;
			output.aggregate_memory_bytes = cursor.empty_state_bytes;
			output.can_spill = true;
			output.can_spill_while_scanning = true;
			output.memory_check_deferred = false;
			cursor.cost.emplace(output);
		}
		auto &cost = *cursor.cost;
		auto &empty_state_bytes = cursor.empty_state_bytes;
		const auto has_distinct = cursor.has_distinct;
		auto describe = [&](const TupleDataLayout &layout, double groups, bool distinct, bool emits_on_empty,
		                    bool first_output) {
			if (first_output) {
				cost.aggregate_state_work->startup_merge_work = 0;
			}
			const auto width = layout.GetRowWidth();
			if (width > block_size) {
				throw InternalException("Native aggregate row exceeds its reservation block");
			}
			if (!cursor.state) {
				work.Step();
				cursor.state.emplace(AggregateStateSpilling::DescribeStateMemory(layout));
				work.budget.CheckInterrupt();
			}
			const auto &state = *cursor.state;
			const auto empty_state = emits_on_empty ? double(width) : 0;
			auto record_layout = [&]() {
				cost.group_state_bytes = NativeCandidateAdd(cost.group_state_bytes, double(width));
				cost.can_spill = cost.can_spill && state.kind != AggregateStateMemoryKind::UNKNOWN;
				cost.can_spill_while_scanning = cost.can_spill_while_scanning && layout.AllConstant() &&
				                                state.kind == AggregateStateMemoryKind::FIXED;
				empty_state_bytes = NativeCandidateAdd(empty_state_bytes, empty_state);
			};
			if (!cost.inputs[0].has_unknown_rows && cost.inputs[0].local_rows == 0) {
				record_layout();
				cost.aggregate_memory_bytes = NativeCandidateAdd(*cost.aggregate_memory_bytes, empty_state);
				cost.fixed_memory_bytes = NativeCandidateAdd(cost.fixed_memory_bytes, empty_state);
				return;
			}
			RadixHTMemoryConfig memory(width, layout.AllConstant(), bool(state.export_plan), threads, operator_limit,
			                           block_size);
			const auto sink_bits = MaxValue(memory.InitialSinkRadixBits(threads), memory.MaximumSinkRadixBits());
			const auto sink_capacity = memory.SinkCapacity();
			// The capacity-sized reservation is a demand estimate, not mandatory occupied row storage.
			// Reserve the executor's per-thread headroom even when all excess rows can spill.
			const auto sink_floor =
			    memory.RequiredSinkReservation(memory.MinimumReservation(sink_bits, sink_capacity, 0));
			const auto occupancy =
			    MinValue(sink_capacity, GroupedAggregateHashTable::GetCapacityForCount(
			                                MinValue<idx_t>(sink_capacity, NativeCandidateEstimatedRows(groups))));
			auto demand = memory.MinimumReservation(sink_bits, occupancy);
			demand += threads * (sink_capacity - occupancy) * sizeof(ht_entry_t);
			const auto materialized =
			    distinct || groups > double(GroupedAggregateHashTable::ResizeThreshold(sink_capacity))
			        ? MaxValue(groups, cost.inputs[0].local_rows)
			        : MaxValue(groups, MinValue(cost.inputs[0].local_rows, groups * double(threads)));
			const auto tuples_per_block = block_size / width;
			auto row_bytes = [&](double rows) {
				return MinValue(std::numeric_limits<double>::max(),
				                std::ceil(rows / double(tuples_per_block)) * double(block_size));
			};
			auto peak = NativeCandidateAdd(row_bytes(materialized),
			                               MaxValue(AggregateHashBytes(materialized),
			                                        double(threads) * double(sink_capacity) * sizeof(ht_entry_t)));
			peak = MaxValue(peak, double(memory.RequiredSinkReservation(demand)));
			const bool force_export = force_external && state.export_plan;
			const bool external_rows = peak > budget && state.kind != AggregateStateMemoryKind::UNKNOWN;
			optional<double> sink_copies;
			// Export at the end of a worker's sink moves the partial rows it has already formed.
			// Under pressure the sink can abandon its table repeatedly, adding copies within a worker.
			if (!ungrouped && !has_distinct && !external_rows && selected_input &&
			    selected_input->properties.partition_source.source.IsValid() && aggregate.groups.size() == 1 &&
			    !emits_on_empty && (aggregate.grouping_sets.empty() || aggregate.grouping_sets.size() == 1) &&
			    groups + STANDARD_VECTOR_SIZE < double(GroupedAggregateHashTable::ResizeThreshold(sink_capacity))) {
				if (!cursor.sink) {
					cursor.sink = make_uniq<SinkCopyProgress>();
				}
				sink_copies =
				    EstimateSinkStateCopies(expression, *aggregate.groups[0], *selected_input, work, *cursor.sink);
				cursor.sink.reset();
			}
			record_layout();
			// The first chunk creates a local table and clears every pointer, even for a single key.
			if (!distinct) {
				cost.extra_cpu_work = NativeCandidateAdd(cost.extra_cpu_work, double(sink_capacity));
			}
			if (!ungrouped && !has_distinct && (force_export || external_rows || sink_copies)) {
				auto &state_work = *cost.aggregate_state_work;
				const auto functions = double(layout.GetAggregates().size());
				const auto merge_rows = sink_copies ? MinValue(materialized, groups * *sink_copies) : materialized;
				const auto duplicates = (merge_rows - groups) * functions;
				const auto key_work = NativeCandidateAdd(0, merge_rows * double(layout.ColumnCount() - 1));
				const auto imports = force_export ? NativeCandidateAdd(0, merge_rows * functions) : 0;
				// Only repeated keys combine states. A new key moves the source row into the result table.
				state_work.merge_key_work = NativeCandidateAdd(state_work.merge_key_work, key_work);
				state_work.combine_states = NativeCandidateAdd(state_work.combine_states, duplicates);
				state_work.initialize_states = NativeCandidateAdd(state_work.initialize_states, duplicates);
				state_work.import_states = NativeCandidateAdd(state_work.import_states, imports);
				if (first_output) {
					// Source workers finish one partition before scanning it. Use the initial radix layout
					// for startup, as reservation changes may add further partitions during the sink.
					const auto initial_bits = memory.InitialSinkRadixBits(threads);
					const auto partitions = MinValue(double(uint64_t(1) << initial_bits), MaxValue(1.0, groups));
					const auto merge_work = NativeCandidateAdd(NativeCandidateAdd(key_work, duplicates), imports);
					state_work.startup_merge_work = merge_work / partitions;
					const auto first_finalize = groups / partitions * functions;
					state_work.startup_finalize_states = MinValue(
					    state_work.startup_finalize_states.value_or(state_work.finalize_states), first_finalize);
				}
			}
			const auto source_bits = peak > budget ? memory.ExternalRadixBits(0, false) : sink_bits;
			const auto partitions = double(uint64_t(1) << source_bits);
			const auto partition_rows = std::ceil(materialized / partitions);
			const auto source_workers = MinValue(double(threads), partitions);
			const auto source_floor = MinValue(
			    std::numeric_limits<double>::max(),
			    source_workers * NativeCandidateAdd(row_bytes(partition_rows), AggregateHashBytes(partition_rows)));
			const auto resident = MaxValue(double(sink_floor), source_floor);
			cost.fixed_memory_bytes = NativeCandidateAdd(cost.fixed_memory_bytes, resident);
			cost.aggregate_memory_bytes = NativeCandidateAdd(*cost.aggregate_memory_bytes, MaxValue(peak, resident));
		};
		auto &distinct_info = cursor.info;
		const auto skip_regular_sink = CanSkipRegularHashAggregateSink(!aggregate.expressions.empty(),
		                                                               cursor.has_non_distinct, cursor.has_filters);
		auto add_group_key_work = [&](const GroupingSet &set, const CostRelation &input) {
			// The synthetic key for the empty grouping set is constant within each chunk.
			const auto key_work = set.empty() ? input.Batches().chunks : double(set.size()) * input.local_rows;
			cost.extra_cpu_work = NativeCandidateAdd(cost.extra_cpu_work, key_work);
		};
		for (auto &set_index = cursor.set_index; set_index < count; set_index++) {
			const auto &set = aggregate.grouping_sets.empty() ? cursor.all : aggregate.grouping_sets[set_index];
			if (!cursor.grouping) {
				work.Step();
				cursor.grouping.emplace();
				cursor.grouping->key = set.begin();
			}
			auto &group = *cursor.grouping;
			if (!group.layout) {
				for (; group.key != set.end(); ++group.key) {
					work.Step();
					group.keys.push_back(*group.key);
					group.types.push_back(aggregate.groups[*group.key]->GetReturnType());
				}
				// All grouping sets use the same bound states, but each layout owns its descriptors.
				auto objects = set_index + 1 == count ? std::move(cursor.objects) : cursor.objects;
				group.layout = RadixPartitionedHashTable::CreateLayout(std::move(group.types), std::move(objects),
				                                                       TupleDataValidityType::CAN_HAVE_NULL_VALUES);
			}
			if (!group.regular_done) {
				if (ungrouped) {
					const auto state = AggregateStateSpilling::DescribeStateMemory(*group.layout);
					work.budget.CheckInterrupt();
					cost.can_spill = cost.can_spill && state.kind == AggregateStateMemoryKind::FIXED;
					cost.can_spill_while_scanning = false;
				} else {
					const auto groups =
					    grouping_set_rows.empty() ? cost.groups : grouping_set_rows[set_index].GetDouble();
					const auto first_output = cursor.awaiting_first_output && (set.empty() || groups > 0);
					describe(*group.layout, set.empty() ? 1 : groups, false, set.empty(), first_output);
					cursor.state.reset();
					cursor.awaiting_first_output = cursor.awaiting_first_output && !first_output;
					if (!skip_regular_sink) {
						add_group_key_work(set, cost.inputs[0]);
					}
				}
				group.regular_done = true;
			}
			if (distinct_info) {
				if (!group.data) {
					group.data = make_uniq<DistinctAggregateData>(*distinct_info, set, &aggregate.groups,
					                                              aggregate.distinct_validity);
				}
				auto &data = *group.data;
				for (auto &i = group.replay_index; i < distinct_info->indices.size(); i++) {
					const auto index = distinct_info->indices[i];
					const auto &bound = aggregate.expressions[index]->Cast<BoundAggregateExpression>();
					const auto filtered = distinct_filters.find(index);
					const bool conditioned = filtered != distinct_filters.end();
					if (!group.replay) {
						work.Step();
						group.replay.emplace();
						auto rows = cost.inputs[0].local_rows;
						if (conditioned) {
							rows = MinValue(rows, filtered->second.GetCardinalityForCost().GetDouble());
						}
						group.replay->qualifying_rows = rows;
						group.replay->replay.has_unknown_rows = cost.inputs[0].has_unknown_rows;
						if (input_statistics && (!conditioned || rows > 0)) {
							group.replay->grouping = make_uniq<LogicalAggregate>(TableIndex(0), TableIndex(1),
							                                                     vector<unique_ptr<Expression>> {});
						}
					}
					auto &item = *group.replay;
					auto &replay = item.replay;
					const auto qualifying_rows = item.qualifying_rows;
					if (!item.estimated) {
						auto rows = qualifying_rows;
						if (item.grouping) {
							auto &keys = item.grouping->groups;
							while (keys.size() < group.keys.size() + bound.GetChildren().size()) {
								work.Step();
								auto &key = keys.size() < group.keys.size()
								                ? aggregate.groups[group.keys[keys.size()]]
								                : bound.GetChildren()[keys.size() - group.keys.size()];
								keys.push_back(key->Copy());
							}
							auto groups = RelationStatisticsHelper::ExtractAggregationStats(
							    *item.grouping, conditioned ? filtered->second : *input_statistics, context);
							work.budget.CheckInterrupt();
							GetVersion();
							if (groups) {
								rows = MinValue(rows, groups->GetCardinalityForCost().GetDouble());
							}
							item.grouping.reset();
						}
						replay.global_rows = replay.local_rows = rows;
						item.estimated = true;
					}
					const auto rows = replay.local_rows;
					auto table = distinct_info->table_map.at(index);
					auto &types = data.grouped_aggregate_data[table]->group_types;
					for (; item.width < types.size(); item.width++) {
						replay.width_bytes = NativeCandidateAdd(
						    replay.width_bytes,
						    item.walk.Run(types[item.width], replay.has_variable_width, [&]() { work.Step(); }));
					}
					cost.distinct_inputs.push_back(replay);
					group.replay.reset();
					// Each aggregate replays its input groups after FILTER and deduplication.
					AddAggregateUpdates(*cost.aggregate_state_work, bound.Function(), rows, cost.operation);
					if (!ungrouped) {
						add_group_key_work(set, cost.distinct_inputs.back());
					}
					if (!group.priced.insert(table).second) {
						continue;
					}
					auto keys = data.grouped_aggregate_data[table]->groups.size();
					// Price the native dedup table with the ordinary hash aggregate model.
					const auto &layout = data.radix_tables[table]->GetLayout();
					CostInput grouping_cost;
					grouping_cost.operation = CostOperation::HASH_AGGREGATE;
					grouping_cost.topology = cost.topology;
					auto dedup_input = cost.inputs[0];
					dedup_input.global_rows = MinValue(dedup_input.global_rows, qualifying_rows);
					dedup_input.local_rows = qualifying_rows;
					dedup_input.pipelines.reset();
					dedup_input.uncached_pipelines.reset();
					grouping_cost.inputs = {dedup_input};
					grouping_cost.output = {rows, rows, double(layout.GetRowWidth()), cost.inputs[0].has_unknown_rows,
					                        !layout.AllConstant()};
					grouping_cost.groups = rows;
					grouping_cost.group_state_bytes = double(layout.GetRowWidth());
					grouping_cost.extra_cpu_work = NativeCandidateAdd(0, 2.0 * double(keys) * qualifying_rows);
					if (qualifying_rows > 0 || dedup_input.has_unknown_rows) {
						RadixHTMemoryConfig memory(layout.GetRowWidth(), layout.AllConstant(), false, threads,
						                           operator_limit, block_size);
						grouping_cost.extra_cpu_work =
						    NativeCandidateAdd(grouping_cost.extra_cpu_work, double(memory.SinkCapacity()));
					}
					auto estimate = NativeCostModel().GetLowerBound(grouping_cost, CostResources());
					if (!estimate.feasible) {
						throw InternalException("Native distinct table is infeasible without resource limits");
					}
					cost.extra_cpu_work = NativeCandidateAdd(cost.extra_cpu_work, estimate.cpu_work);
				}
				for (; group.table < data.radix_tables.size(); group.table++) {
					if (!group.table_started) {
						work.Step();
						group.table_started = true;
					}
					auto &table = data.radix_tables[group.table];
					if (table) {
						describe(table->GetLayout(), cost.inputs[0].local_rows, true, false, false);
						cursor.state.reset();
					}
					group.table_started = false;
				}
			}
			cursor.grouping.reset();
		}
		cost.can_spill_while_scanning = cost.can_spill_while_scanning && cost.can_spill;
		if (cost.fixed_memory_bytes > budget) {
			// Sink allocates the HT only after receiving rows; empty inputs can still finish.
			cost.memory_check_deferred = true;
			cost.aggregate_memory_bytes = empty_state_bytes;
			cost.fixed_memory_bytes = empty_state_bytes;
			cost.can_spill_while_scanning = false;
		}
		output = std::move(cost);
	}

	static CostRelation EstimateRelation(const NativeStatisticsEstimate &estimate) {
		const auto rows = double(estimate.estimated_rows);
		return {rows, rows, estimate.width_bytes, estimate.has_unknown_rows, estimate.has_variable_width};
	}

	static CostRelation SelectedInputRelation(const CostContext &child) {
		auto relation = CostRelation::FromSingleHostStatistics(*child.statistics);
		relation.batch_rows = child.input.output.batch_rows;
		if (relation.local_rows == child.input.output.local_rows) {
			relation.pipelines = child.input.output.pipelines;
			relation.uncached_pipelines = child.input.output.uncached_pipelines;
		}
		relation.has_unknown_rows = relation.has_unknown_rows || child.cost.statistics_unknown;
		return relation;
	}

	CostRelation RepresentativeRelation(GroupId group) {
		// Slot remapping does not change cardinality, total width or variable-width status.
		return EstimateRelation(statistics.GetExpressionEstimate(memo.GetRepresentativeExpressionId(group)));
	}

	const NativeStatisticsSnapshot &SelectedFunctionInput(GroupId child, const CostContext &selected) {
		if (!selected.statistics || !selected.baseline_statistics ||
		    !(selected.statistics->version == statistics.GetVersion()) ||
		    memo.ResolveGroup(selected.statistics->group) != memo.ResolveGroup(child)) {
			throw InternalException("Native function metadata requires current selected child statistics");
		}
		return *selected.statistics;
	}

	NativeStatisticsColumns GetFunctionInputColumns(GroupExpressionId expression, NativeCandidateWork &work,
	                                                optional_ptr<const CostContext> selected_input,
	                                                optional_ptr<Memo::SlotMappingProgress> progress = nullptr,
	                                                idx_t child_index = 0) {
		const auto child = memo.GetChildGroups(expression)[child_index];
		if (!selected_input) {
			return statistics.GetGroupColumns(child);
		}
		const auto &selected = SelectedFunctionInput(child, *selected_input);
		auto mapping = Slots(child, selected.group, work, progress);
		const auto &bindings = memo.GetOperatorSnapshot(expression).GetChildOutputBindings()[child_index];
		if (selected.GetColumns().size() != mapping.GetColumnCount() || selected.bindings.size() != bindings.size() ||
		    mapping.GetColumnCount() != bindings.size()) {
			throw InvalidInputException("CBO plan statistics have an invalid output layout");
		}
		return NativeStatisticsColumns(selected_input->statistics, std::move(mapping),
		                               selected_input->cost.statistics_unknown);
	}

	RelationStats FunctionInputRelation(GroupExpressionId expression, NativeCandidateWork &work,
	                                    optional_ptr<const CostContext> selected_input, idx_t child_index,
	                                    optional_ptr<Memo::SlotMappingProgress> progress = nullptr) {
		const auto child = memo.GetChildGroups(expression)[child_index];
		if (!selected_input) {
			return statistics.CopyGroupRelation(child);
		}
		const auto &selected = SelectedFunctionInput(child, *selected_input);
		auto mapping = Slots(child, selected.group, work, progress);
		return selected.CopyRelationStatistics(
		    mapping, memo.GetOperatorSnapshot(expression).GetChildOutputBindings()[child_index], work.budget);
	}

	struct ScanPruningProgress : PartitionReadProgress {
		double rows = 0;
		double skipped = 0;
	};

	void PrepareOptionalScanWork(CostInput &cost, const LogicalGet &get, NativeCandidateWork &work,
	                             unique_ptr<ScanPruningProgress> &progress) {
		if (!statistics_enabled || cost.topology.hosts != 1 || cost.output.has_unknown_rows ||
		    get.table_filters.ColumnFilterCount() != 1 || get.table_filters.HasMultiColumnFilters() ||
		    !get.function.get_partition_stats_bounded || !TableScanFunction::SupportsBindDataCopy(get.function) ||
		    !get.bind_data || get.dynamic_filters || get.extra_info.sample_options) {
			return;
		}
		const auto &bind = get.bind_data->Cast<TableScanBindData>();
		if (bind.is_index_scan || bind.is_create_index || bind.order_options || bind.partitions_to_scan) {
			return;
		}
		for (auto &entry : get.table_filters.ColumnFilters()) {
			if (!ExpressionFilter::IsOptionalFilter(entry.Filter())) {
				return;
			}
			const auto &filter = ExpressionFilter::GetExpressionFilter(entry.Filter(), "PrepareOptionalScanWork");
			auto predicate = ExpressionFilter::GetOptionalFilterChild(*filter.expr);
			if (!predicate || predicate->GetExpressionType() != ExpressionType::CONJUNCTION_OR) {
				return;
			}
			auto &terms = predicate->Cast<BoundConjunctionExpression>().GetChildren();
			if (terms.size() > 16) {
				return;
			}
			for (auto &term : terms) {
				if (!BoundComparisonExpression::IsComparison(*term)) {
					return;
				}
				auto &comparison = term->Cast<BoundFunctionExpression>();
				if (BoundComparisonExpression::Left(comparison).GetExpressionClass() != ExpressionClass::BOUND_REF ||
				    BoundComparisonExpression::Right(comparison).GetExpressionClass() !=
				        ExpressionClass::BOUND_CONSTANT) {
					return;
				}
			}
			if (!progress) {
				progress = make_uniq<ScanPruningProgress>();
			}
			auto &cursor = *progress;
			if (!ReadPartitionStatistics(get, entry.GetIndex(), work, cursor)) {
				return;
			}
			for (; cursor.range < cursor.ranges->size(); cursor.range++) {
				work.Step();
				auto &range = (*cursor.ranges)[cursor.range];
				if (range.count_type != CountType::COUNT_EXACT || !range.min_max_exact || !range.statistics) {
					return;
				}
				cursor.rows += double(range.count);
				auto result = ExpressionFilter::CheckExpressionStatistics(*predicate, *range.statistics);
				if (result == FilterPropagateResult::FILTER_ALWAYS_FALSE ||
				    result == FilterPropagateResult::FILTER_FALSE_OR_NULL) {
					cursor.skipped += double(range.count);
				}
			}
			// A zonemap hint saves reads, but the residual filter still owns selectivity.
			if (cursor.skipped && cursor.rows == cost.output.local_rows) {
				TableScanWork scan;
				scan.synopsis_gets = double(cursor.ranges->size());
				scan.base_bytes = (cursor.rows - cursor.skipped) * cost.output.width_bytes;
				cost.scan_work = scan;
			}
		}
	}

	struct StringScanProgress {
		idx_t next = 0;
		double bytes_per_row = 0;
	};

	static double StringScanWidth(const BaseStatistics &stats) {
		const auto maximum = StringStats::MaxStringLength(stats);
		const auto minimum = StringStats::MinStringLength(stats);
		return minimum.IsValid() ? (double(minimum.GetIndex()) + maximum) / 2 : double(maximum);
	}

	static double ConversionBufferBytes(const BaseStatistics &stats, idx_t batch_rows) {
		const auto width =
		    MaxCaseConvertedStringLength(StringStats::MaxStringLength(stats), StringStats::CanContainUnicode(stats));
		return double(sizeof(string_t) * STANDARD_VECTOR_SIZE) + EstimateStringArenaBytes(batch_rows, width);
	}

	struct ScanStringProgress {
		vector<NativeScalarWalk::PendingExpression> pending;
		idx_t scans = 0;
		idx_t conversions = 0;
	};

	void PrepareScanStringWork(CostInput &cost, GroupExpressionId expression, const LogicalGet &get,
	                           const SearchEnvironment &environment, NativeCandidateWork &work,
	                           unique_ptr<ScanStringProgress> &progress) {
		if (!TableScanFunction::SupportsBindDataCopy(get.function) || get.table_filters.ColumnFilterCount() != 1 ||
		    get.table_filters.HasMultiColumnFilters() || get.dynamic_filters || get.extra_info.sample_options ||
		    memo.GetPartitionedSource(expression).IsValid()) {
			return;
		}
		// A single mandatory predicate sees the source rows before selection.
		for (auto &entry : get.table_filters.ColumnFilters()) {
			if (get.GetColumnType(get.GetColumnIndex(entry.GetIndex())).id() != LogicalTypeId::VARCHAR ||
			    ExpressionFilter::IsOptionalFilter(entry.Filter())) {
				return;
			}
			if (!progress) {
				const auto &filter = ExpressionFilter::GetExpressionFilter(entry.Filter(), "PrepareScanStringWork");
				progress = make_uniq<ScanStringProgress>();
				progress->pending.push_back({*filter.expr, 0, false, 0});
			}
			auto &state = *progress;
			while (!state.pending.empty()) {
				work.Step();
				auto item = state.pending.back();
				state.pending.pop_back();
				const auto &node = item.expression.get();
				const auto source = GetStringScanSource<BoundReferenceExpression>(node, item.case_conversions);
				if (source.column && source.column->Index() == 0) {
					state.scans += source.ScanCount();
					state.conversions += source.case_conversions;
				}
				ExpressionIterator::EnumerateChildren(node, [&](const Expression &child) {
					state.pending.push_back({child, item.depth + 1, false, source.case_conversions});
				});
			}
			if (!state.scans) {
				return;
			}
			const auto view = statistics.GetExpressionStatistics(expression);
			const auto &relation = view.relation;
			auto column = relation.GetColumnStats(ColumnBinding(get.table_index, entry.GetIndex()));
			if (!view.rows.IsValid() || relation.row_retention.IsZero() || !column || !column->base_stats ||
			    column->base_stats->GetStatsType() != StatisticsType::STRING_STATS ||
			    !StringStats::HasMaxStringLength(*column->base_stats)) {
				return;
			}
			const auto rows = (relation.cardinality / relation.row_retention).GetDouble();
			const auto &stats = *column->base_stats;
			cost.extra_cpu_work =
			    NativeCandidateAdd(cost.extra_cpu_work, rows * state.scans * StringScanWidth(stats) / sizeof(uint64_t));
			if (state.conversions && rows > 0) {
				const auto workers = MinValue(
				    native_threads, MinValue(environment.resources.max_threads, environment.topology.workers_per_host));
				const auto batch = idx_t(std::ceil(MinValue(rows, double(STANDARD_VECTOR_SIZE))));
				cost.projection_memory_bytes =
				    ConversionBufferBytes(stats, batch) * double(state.conversions) * double(workers);
			}
		}
	}

	double StringScanWork(const NativeStatisticsColumns &input, double rows, const vector<idx_t> &slots,
	                      NativeCandidateWork &work, optional_ptr<StringScanProgress> progress = nullptr) {
		StringScanProgress scratch;
		auto &cursor = progress ? *progress : scratch;
		auto &bytes_per_row = cursor.bytes_per_row;
		for (; cursor.next < slots.size(); cursor.next++) {
			work.Step();
			const auto slot = slots[cursor.next];
			const auto &column = input.GetColumn(slot);
			if (!column.statistics || column.statistics->GetStatsType() != StatisticsType::STRING_STATS ||
			    !StringStats::HasMaxStringLength(*column.statistics)) {
				continue;
			}
			bytes_per_row = NativeCandidateAdd(bytes_per_row, StringScanWidth(*column.statistics));
		}
		// Use the same word-sized work unit as native key comparisons.
		return NativeCandidateAdd(0, rows * (bytes_per_row / sizeof(uint64_t)));
	}

	struct ProjectionCostInputs {
		double fixed_result_bytes = 0;
		bool integer_finalize = false;
		idx_t vector_expressions = 0;
		bool column_references_only = true;
		vector<idx_t> scans;
		vector<idx_t> materializations;

		void AddExpression(const Expression &expression) {
			column_references_only =
			    column_references_only && expression.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF;
			if (expression.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
				return;
			}
			const auto &properties = expression.Cast<BoundFunctionExpression>().Function().GetProperties();
			if (properties.GetGenericProperties().empty()) {
				return;
			}
			if (properties.GetBooleanProperty(FIXED_RESULT_VECTOR_PROPERTY)) {
				integer_finalize = integer_finalize || properties.GetBooleanProperty(INTEGER_FINALIZE_PROPERTY);
			}
		}
	};

	struct ProjectionCostProgress {
		StringScanProgress scans;
		unique_ptr<NativeStatisticsColumns> input;
		Memo::SlotMappingProgress mapping;
		idx_t materialization = 0;
		double batch_bytes = 0;
	};

	void PrepareProjectionWork(CostInput &cost, GroupExpressionId expression, double expression_work,
	                           const ProjectionCostInputs &projection, const SearchEnvironment &environment,
	                           NativeCandidateWork &work, optional_ptr<const CostContext> selected_input = nullptr,
	                           shared_ptr<const NativeStatisticsSnapshot> representative = nullptr,
	                           optional_ptr<ProjectionCostProgress> progress = nullptr) {
		const auto rows = cost.inputs[0].local_rows;
		cost.extra_cpu_work = EstimateProjectionExpressionWork(cost.inputs[0].Batches(), expression_work,
		                                                       double(projection.vector_expressions));
		cost.projection_memory_bytes.reset();
		cost.finalize_source = projection.integer_finalize && rows > 0 && selected_input
		                           ? GetFinalizeSource(selected_input->input.operation)
		                           : CostFinalizeSource::NONE;
		if (rows == 0) {
			return;
		}
		ProjectionCostProgress scratch;
		auto &cursor = progress ? *progress : scratch;
		auto &batch_bytes = cursor.batch_bytes;
		if (!cursor.materialization) {
			batch_bytes = projection.fixed_result_bytes;
		}
		if (!projection.scans.empty()) {
			if (!cursor.input) {
				if (representative) {
					cursor.input = make_uniq<NativeStatisticsColumns>(std::move(representative));
				} else {
					cursor.input = make_uniq<NativeStatisticsColumns>(
					    GetFunctionInputColumns(expression, work, selected_input, cursor.mapping));
				}
			}
			const auto &input = *cursor.input;
			cost.extra_cpu_work = NativeCandidateAdd(cost.extra_cpu_work,
			                                         StringScanWork(input, rows, projection.scans, work, cursor.scans));
			const auto batch_rows = idx_t(std::ceil(MinValue(rows, double(STANDARD_VECTOR_SIZE))));
			for (auto &i = cursor.materialization; i < projection.materializations.size(); i++) {
				work.Step();
				const auto slot = projection.materializations[i];
				const auto &stats = input.GetColumn(slot).statistics;
				if (!stats || stats->GetStatsType() != StatisticsType::STRING_STATS ||
				    !StringStats::HasMaxStringLength(*stats)) {
					continue;
				}
				batch_bytes = NativeCandidateAdd(batch_bytes, ConversionBufferBytes(*stats, batch_rows));
			}
		}
		if (batch_bytes) {
			const auto workers = MinValue(
			    native_threads, MinValue(environment.resources.max_threads, environment.topology.workers_per_host));
			cost.projection_memory_bytes = NativeCandidateAdd(0, batch_bytes * double(workers));
		}
	}

	struct CorrelatedMarkProgress {
		Memo::SlotMappingProgress mapping;
		LogicalAggregate grouping {TableIndex(0), TableIndex(1), vector<unique_ptr<Expression>> {}};
		optional<double> groups;
		vector<unique_ptr<BoundAggregateExpression>> aggregates;
		vector<AggregateObject> objects;
		double result_vectors = 0;
	};

	optional<double> GroupedJoinMemory(const TupleDataLayout &layout, double groups, double width,
	                                   double result_vectors) {
		auto &buffers = BufferManager::GetBufferManager(context);
		const auto rows_per_block = buffers.GetBlockSize() / layout.GetRowWidth();
		if (!rows_per_block) {
			return nullopt;
		}
		double state_memory = std::numeric_limits<double>::max();
		if (groups < double(uint64_t(1) << 62)) {
			const auto count = NativeCandidateEstimatedRows(groups);
			const auto initial = GroupedAggregateHashTable::InitialCapacity();
			const auto capacity = count <= GroupedAggregateHashTable::ResizeThreshold(initial)
			                          ? initial
			                          : GroupedAggregateHashTable::GetCapacityForCount(count);
			const auto blocks = std::ceil(double(count) / double(rows_per_block));
			state_memory =
			    NativeCandidateAdd(double(capacity) * sizeof(ht_entry_t), blocks * double(buffers.GetBlockAllocSize()));
			state_memory = NativeCandidateAdd(state_memory, result_vectors);
			if (!layout.AllConstant()) {
				state_memory = NativeCandidateAdd(state_memory, groups * width);
			}
		}
		const auto states = double(TaskScheduler::GetScheduler(context).NumberOfThreads()) + 1;
		return NativeCandidateAdd(0, state_memory * states);
	}

	bool PrepareDelimCost(GroupExpressionId expression, const CostContext &producer, NativeCandidateWork &work,
	                      CostInput &cost, Memo::SlotMappingProgress &mapping) {
		auto &join = memo.GetOperatorSnapshot(expression).GetOperator().Cast<LogicalComparisonJoin>();
		const auto side = cost.delim_producer.GetIndex();
		auto input = FunctionInputRelation(expression, work, producer, side, mapping);
		RelationStatsExtractor extractor(context);
		auto keys = RelationStatisticsHelper::ExtractDelimKeyStats(join, input, extractor);
		if (!keys) {
			return false;
		}
		vector<LogicalType> types;
		for (auto &key : join.duplicate_eliminated_columns) {
			work.budget.CheckInterrupt();
			types.push_back(key->GetReturnType());
		}
		types.push_back(LogicalType::HASH);
		TupleDataLayout layout;
		layout.Initialize(std::move(types), TupleDataValidityType::CAN_HAVE_NULL_VALUES);
		const auto groups = keys->GetCardinalityForCost().GetDouble();
		auto memory = GroupedJoinMemory(layout, groups, cost.inputs[side].width_bytes, 0);
		if (!memory) {
			return false;
		}
		cost.fixed_memory_bytes = *memory;
		cost.extra_cpu_work = NativeCandidateAdd(
		    cost.extra_cpu_work, NativeCandidateAdd(groups, double(join.duplicate_eliminated_columns.size()) *
		                                                        cost.inputs[side].local_rows));
		cost.can_spill = false;
		cost.can_spill_while_scanning = false;
		return true;
	}

	bool PrepareCorrelatedMarkCost(GroupExpressionId expression, const CostContext &build, NativeCandidateWork &work,
	                               CostInput &cost, unique_ptr<CorrelatedMarkProgress> &progress) {
		auto &join = memo.GetOperatorSnapshot(expression).GetOperator().Cast<LogicalComparisonJoin>();
		if (join.join_type != JoinType::MARK || join.mark_types.empty() ||
		    join.mark_types.size() + 1 != join.conditions.size()) {
			return true;
		}
		if (!progress) {
			progress = make_uniq<CorrelatedMarkProgress>();
		}
		auto &cursor = *progress;
		if (!cursor.groups) {
			auto &keys = cursor.grouping.groups;
			while (keys.size() < join.mark_types.size()) {
				work.Step();
				keys.push_back(join.conditions[keys.size()].GetRHS().Copy());
			}
			auto input = FunctionInputRelation(expression, work, build, 1, cursor.mapping);
			auto groups = RelationStatisticsHelper::ExtractAggregationStats(cursor.grouping, input, context);
			if (!groups) {
				throw InternalException("Native MARK grouping lost its selected build domains");
			}
			cursor.groups = MinValue(std::numeric_limits<double>::max(), groups->GetCardinalityForCost().GetDouble());
			cursor.aggregates = BindCorrelatedMarkJoinAggregates(context);
			work.budget.CheckInterrupt();
			GetVersion();
		}
		cost.groups = *cursor.groups;
		auto &objects = cursor.objects;
		auto &result_vectors = cursor.result_vectors;
		while (objects.size() < cursor.aggregates.size()) {
			work.Step();
			auto &aggregate = cursor.aggregates[objects.size()];
			objects.emplace_back(*aggregate);
			result_vectors =
			    NativeCandidateAdd(result_vectors, double(GetTypeIdSize(aggregate->GetReturnType().InternalType())) *
			                                               STANDARD_VECTOR_SIZE +
			                                           double(ValidityMask::ValidityMaskSize(STANDARD_VECTOR_SIZE)));
		}
		auto types = join.mark_types;
		types.push_back(LogicalType::HASH);
		TupleDataLayout layout;
		layout.Initialize(std::move(types), std::move(objects), TupleDataValidityType::CAN_HAVE_NULL_VALUES);
		work.budget.CheckInterrupt();
		GetVersion();
		cost.group_state_bytes = double(layout.GetRowWidth());
		auto memory = GroupedJoinMemory(layout, cost.groups, cost.inputs[1].width_bytes, result_vectors);
		if (!memory) {
			return false;
		}
		cost.aggregate_memory_bytes = *memory;
		cost.variable_state = true;
		cost.can_spill = false;
		cost.can_spill_while_scanning = false;
		CostInput aggregate_cost;
		aggregate_cost.operation = CostOperation::HASH_AGGREGATE;
		aggregate_cost.topology = cost.topology;
		aggregate_cost.inputs = {cost.inputs[1]};
		aggregate_cost.output = {cost.groups, cost.groups, cost.group_state_bytes, cost.inputs[1].has_unknown_rows,
		                         !layout.AllConstant()};
		aggregate_cost.groups = cost.groups;
		aggregate_cost.group_state_bytes = cost.group_state_bytes;
		aggregate_cost.aggregate_memory_bytes = cost.aggregate_memory_bytes;
		aggregate_cost.extra_cpu_work =
		    NativeCandidateAdd(0, double(join.mark_types.size()) * cost.inputs[1].local_rows);
		auto aggregate_estimate = NativeCostModel().GetLowerBound(aggregate_cost, CostResources());
		if (!aggregate_estimate.feasible) {
			throw InternalException("Native MARK aggregate description is infeasible without resource limits");
		}
		cost.extra_cpu_work = NativeCandidateAdd(cost.extra_cpu_work, aggregate_estimate.cpu_work);
		cost.extra_cpu_work =
		    NativeCandidateAdd(cost.extra_cpu_work, double(join.mark_types.size() + 1) * cost.inputs[0].local_rows);
		return true;
	}

	struct PerfectHashProgress {
		idx_t group = 0;
		bool started = false;
		idx_t dependency = 0;
		Memo::SlotMappingProgress mapping;
		optional<vector<idx_t>> bits;
		idx_t bit = 0;
		idx_t total_bits = 0;
		vector<AggregateObject> objects;
		optional_idx width;
		idx_t clustered_count = 0;
		vector<shared_ptr<const BaseStatistics>> statistics;
	};

	bool PreparePerfectHashAggregate(GroupExpressionId expression, LogicalAggregate &aggregate,
	                                 optional_ptr<const CostContext> selected_input, NativeCandidateWork &work,
	                                 CostInput &cost, optional<NativeStatisticsColumns> &child_columns,
	                                 PerfectHashProgress &cursor) {
		aggregate.group_stats.resize(aggregate.groups.size());
		const auto &snapshot = memo.GetOperatorSnapshot(expression);
		const auto &source = snapshot.GetOperator().Cast<LogicalAggregate>();
		const auto &bindings = snapshot.GetChildOutputBindings()[0];
		for (auto &group_idx = cursor.group; group_idx < aggregate.groups.size(); group_idx++, cursor.started = false) {
			if (!cursor.started) {
				work.Step();
				cursor.started = true;
				cursor.dependency = 0;
			}
			auto &key = *aggregate.groups[group_idx];
			if (key.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
				continue;
			}
			auto binding = key.Cast<BoundColumnRefExpression>().Binding();
			const bool preserves_range =
			    source.grouping_sets.empty() ||
			    (source.grouping_sets.size() == 1 && source.grouping_sets[0].count(ProjectionIndex(group_idx)));
			// Propagation has already copied the input statistics for an unchanged direct key.
			if (statistics_enabled && preserves_range && binding.table_index != source.group_index &&
			    group_idx < source.groups.size() && key.Equals(*source.groups[group_idx])) {
				continue;
			}
			if (!child_columns) {
				child_columns.emplace(GetFunctionInputColumns(expression, work, selected_input, cursor.mapping));
			}
			const auto dependencies = snapshot.GetChildStatisticsColumns([&]() { work.Step(); });
			for (auto &i = cursor.dependency; i < dependencies->local[0].size(); i++) {
				const auto slot = dependencies->local[0][i].slot;
				work.Step();
				if (bindings[slot] != binding) {
					continue;
				}
				const auto &column = child_columns->GetColumn(slot);
				if (column.statistics && column.type == key.GetReturnType()) {
					aggregate.group_stats[group_idx] = make_uniq<BaseStatistics>(column.statistics->Copy());
					break;
				}
			}
		}
		if (!cursor.bits) {
			cursor.bits.emplace();
			if (!PhysicalPlanGenerator::CanUsePerfectHashAggregate(context, aggregate, *cursor.bits)) {
				return false;
			}
		}
		for (; cursor.bit < cursor.bits->size(); cursor.bit++) {
			work.Step();
			cursor.total_bits += (*cursor.bits)[cursor.bit];
		}
		if (cursor.total_bits >= 63) {
			return false;
		}
		cost.allocated_groups = double(uint64_t(1) << cursor.total_bits);
		if (!cursor.width.IsValid()) {
			while (cursor.objects.size() < aggregate.expressions.size()) {
				work.Step();
				auto &bound = aggregate.expressions[cursor.objects.size()]->Cast<BoundAggregateExpression>();
				if (!bound.Function().HasStateSizeCallback()) {
					return false;
				}
				cursor.objects.emplace_back(bound);
			}
			cursor.clustered_count = BaseAggregateHashTable::CountAggregatesClustered(cursor.objects);
			TupleDataLayout layout;
			layout.Initialize(std::move(cursor.objects));
			cursor.width = layout.GetRowWidth() + sizeof(bool);
			work.budget.CheckInterrupt();
		}
		cost.group_state_bytes = double(cursor.width.GetIndex());
		return true;
	}

	optional<vector<column_t>> PartitionColumns(const CostContext &input, const vector<idx_t> &columns,
	                                            SearchBudget &budget) {
		budget.RecordMandatoryWork();
		const auto implementation_version = GetVersion();
		const auto statistics_version = statistics.GetVersion();
		if (input.key.implementations != implementation_version || !(input.key.statistics == statistics_version)) {
			throw InternalException("Stale native partition source selection");
		}
		input.properties.Validate(input.key.environment.topology);
		auto &source = input.properties.partition_source;
		if (!source.source.IsValid()) {
			return {};
		}
		vector<idx_t> positions;
		for (auto column : columns) {
			budget.RecordMandatoryWork();
			if (column >= source.columns.size()) {
				throw InvalidInputException("Native partition request refers to an invalid output slot");
			}
			if (!source.columns[column].IsValid()) {
				return {};
			}
			positions.push_back(source.columns[column].GetIndex());
		}
		auto &op = memo.GetOperatorSnapshot(GroupExpressionId(source.source.GetIndex())).GetOperator();
		if (op.type != LogicalOperatorType::LOGICAL_GET) {
			throw InternalException("Native partition source is not a selected scan");
		}
		vector<column_t> normalized;
		const bool available =
		    PhysicalPlanGenerator::HasSingleValuePartitions(context, op.Cast<LogicalGet>(), positions, normalized);
		budget.RecordMandatoryWork();
		if (GetVersion() != implementation_version || !(statistics.GetVersion() == statistics_version)) {
			throw InternalException("Stale native partition source metadata");
		}
		if (!available) {
			return {};
		}
		return normalized;
	}

	struct FunctionMetadataProgress {
		idx_t implementation = 0;
		StatisticsVersion statistics {};
		unique_ptr<LogicalOperator> node;
		Memo::SlotMappingProgress mapping;
		vector<ColumnBinding> bindings;
		vector<LogicalType> types;
		column_binding_map_t<unique_ptr<BaseStatistics>> columns;
		unique_ptr<StatisticsPropagator> propagator;
		unique_ptr<StatisticsPropagator::OperatorProgress> progress;
		bool propagated = false;
		bool checked = false;
		idx_t output = 0;
	};

	unique_ptr<LogicalOperator> PrepareFunctionMetadata(GroupExpressionId expression, NativeCandidateWork &work,
	                                                    optional_ptr<const CostContext> selected_input,
	                                                    optional<NativeStatisticsColumns> &child_columns,
	                                                    optional_ptr<FunctionMetadataProgress> resume = nullptr) {
		FunctionMetadataProgress scratch;
		auto &cursor = resume ? *resume : scratch;
		auto &node = cursor.node;
		if (!node) {
			work.Step();
			cursor.implementation = GetVersion();
			cursor.statistics = statistics.GetVersion();
		} else {
			work.budget.CheckInterrupt();
			if (cursor.implementation != GetVersion() || !(cursor.statistics == statistics.GetVersion())) {
				throw InternalException("Stale native function metadata");
			}
		}
		auto &snapshot = memo.GetOperatorSnapshot(expression);
		const auto &children = memo.GetChildGroups(expression);
		if (children.size() != 1 || snapshot.GetChildOutputBindings().size() != 1) {
			throw InternalException("Native function metadata requires one child layout");
		}
		if (!node) {
			node = snapshot.CopyOperatorWithoutChildren();
		}
		if (!statistics_enabled) {
			return std::move(node);
		}
		const auto &input_bindings = snapshot.GetChildOutputBindings()[0];
		if (!child_columns) {
			child_columns.emplace(GetFunctionInputColumns(expression, work, selected_input, cursor.mapping));
		}
		const auto &input = *child_columns;
		if (input.GetColumnCount() != input_bindings.size()) {
			throw InternalException("Native function metadata has a different input column count");
		}
		auto dependencies = snapshot.GetChildStatisticsColumns([&]() { work.Step(); });
		auto &bindings = cursor.bindings;
		auto &types = cursor.types;
		auto &columns = cursor.columns;
		const auto &read_slots = dependencies->local[0];
		bindings.reserve(read_slots.size());
		types.reserve(read_slots.size());
		while (bindings.size() < read_slots.size()) {
			const auto &dependency = read_slots[bindings.size()];
			work.Step();
			const auto &column = input.GetColumn(dependency.slot);
			if (!dependency.type.EqualsIncludingCollation(column.type)) {
				throw InternalException("Native function metadata has a different input type");
			}
			const auto binding = input_bindings[dependency.slot];
			bindings.push_back(binding);
			types.push_back(dependency.type);
			if (column.statistics && columns.find(binding) == columns.end()) {
				columns.emplace(binding, column.statistics->ToUnique());
			}
		}
		if (!cursor.propagated) {
			if (cursor.propagator) {
				cursor.propagator->ResumeOperatorExpressions(*cursor.progress);
			} else {
				auto rows = input.rows.IsValid() ? make_uniq<NodeStatistics>(input.rows.GetIndex())
				                                 : make_uniq<NodeStatistics>();
				// A bound is independent of the estimate, including when the point estimate is unknown.
				if (input.max_cardinality.IsValid()) {
					rows->has_max_cardinality = true;
					rows->max_cardinality = input.max_cardinality.GetIndex();
				}
				if (resume) {
					cursor.propagator = make_uniq<StatisticsPropagator>(context, [work]() mutable { work.Step(); });
					cursor.progress = make_uniq<StatisticsPropagator::OperatorProgress>();
					cursor.propagator->PropagateOperatorExpressions(*node, bindings, types, std::move(columns),
					                                                std::move(rows), nullptr, *cursor.progress);
				} else {
					StatisticsPropagator propagator(context, [&]() { work.Step(); });
					propagator.PropagateOperatorExpressions(*node, bindings, types, std::move(columns),
					                                        std::move(rows));
				}
			}
			cursor.propagated = true;
			cursor.propagator.reset();
			cursor.progress.reset();
		}
		if (!cursor.checked) {
			work.Step();
			if (GetVersion() != cursor.implementation || !(statistics.GetVersion() == cursor.statistics)) {
				throw InternalException("Stale native aggregate function metadata");
			}
			cursor.checked = true;
		}
		auto &original = snapshot.GetOperator();
		if (node->expressions.size() != original.expressions.size()) {
			throw InternalException("Native function metadata changed its output arity");
		}
		for (auto &i = cursor.output; i < node->expressions.size(); i++) {
			work.Step();
			if (!node->expressions[i]->GetReturnType().EqualsIncludingCollation(
			        original.expressions[i]->GetReturnType())) {
				throw InternalException("Native function metadata changed its output type");
			}
		}
		return std::move(node);
	}

	struct SetOperationProgress {
		vector<SetOperationWindowMaterialization> layouts;
		vector<CostWindowInput> windows;
		idx_t input = 0;
		double cpu = 0;
	};

	void PrepareSetOperationCost(GroupExpressionId expression, NativePhysicalImplementation implementation,
	                             double expression_work, NativeCandidateWork &work, CostInput &cost,
	                             unique_ptr<SetOperationProgress> &progress) {
		const auto &snapshot = memo.GetOperatorSnapshot(expression);
		auto &setop = snapshot.GetOperator().Cast<LogicalSetOperation>();
		cost.extra_cpu_work = MinValue(std::numeric_limits<double>::max(), expression_work * cost.inputs[0].local_rows);
		if (implementation == NativePhysicalImplementation::UNION_ALL) {
			cost.operation = CostOperation::UNION_ALL;
		}
		if (implementation == NativePhysicalImplementation::UNION_DISTINCT) {
			cost.operation = CostOperation::UNION_DISTINCT;
		}
		if (implementation == NativePhysicalImplementation::EXCEPT_ALL) {
			cost.operation = CostOperation::EXCEPT_ALL;
		}
		if (implementation == NativePhysicalImplementation::EXCEPT_DISTINCT) {
			cost.operation = CostOperation::EXCEPT_DISTINCT;
		}
		if (implementation == NativePhysicalImplementation::INTERSECT_ALL) {
			cost.operation = CostOperation::INTERSECT_ALL;
		}
		if (implementation == NativePhysicalImplementation::INTERSECT_DISTINCT) {
			cost.operation = CostOperation::INTERSECT_DISTINCT;
		}
		cost.groups = cost.output.local_rows;
		cost.group_state_bytes = NativeCandidateAdd(64, cost.output.width_bytes);
		cost.variable_state = !setop.setop_all || setop.type != LogicalOperatorType::LOGICAL_UNION;
		if (!cost.variable_state) {
			return;
		}
		if (!progress) {
			progress = make_uniq<SetOperationProgress>();
			progress->cpu = cost.extra_cpu_work;
			// Bag window layouts depend on the bound types, not on the selected input cardinalities.
			if (setop.setop_all) {
				if (cost.window_inputs.empty()) {
					progress->layouts =
					    GetSetOperationWindowMaterializations(context, setop, snapshot.GetChildOutputTypes());
					work.budget.CheckInterrupt();
				} else {
					progress->windows = std::move(cost.window_inputs);
				}
			}
		}
		auto &cursor = *progress;
		while (cursor.windows.size() < cursor.layouts.size()) {
			work.Step();
			const auto &layout = cursor.layouts[cursor.windows.size()];
			CostWindowInput window;
			window.grouping.width_bytes = double(layout.row_width);
			window.grouping.has_variable_width = layout.variable_width;
			window.partitioned = layout.partitioned;
			window.sort_key_bytes = double(layout.sort_key_width);
			window.sort_payload_bytes = double(layout.sort_payload_width);
			window.variable_sort_width = layout.variable_sort_width;
			cursor.windows.push_back(std::move(window));
		}
		for (auto &i = cursor.input; i < cost.inputs.size(); i++) {
			work.Step();
			const auto &input = cost.inputs[i];
			if (setop.setop_all) {
				auto &grouping = cursor.windows.at(i).grouping;
				auto width = grouping.width_bytes;
				auto variable = grouping.has_variable_width;
				grouping = input;
				grouping.width_bytes = width;
				grouping.has_variable_width = variable;
			}
			cursor.cpu = NativeCandidateAdd(cursor.cpu,
			                                double(setop.column_count + (setop.setop_all ? 1 : 0)) * input.local_rows);
		}
		cost.extra_cpu_work = cursor.cpu;
		cost.window_inputs = std::move(cursor.windows);
	}

	struct AggregateProjectionProgress {
		struct Pending {
			reference<const Expression> expression;
			idx_t conversions;
			bool reused;
			bool inline_filter;
		};
		AggregateExpressionSlots projections;
		AggregateExpressionSlots filters;
		idx_t next_projection = 0;
		idx_t next_filter = 0;
		idx_t group = 0;
		idx_t function = 0;
		idx_t argument = 0;
		vector<Pending> pending;
		idx_t nodes = 0;
		idx_t vector_expressions = 0;
		column_binding_map_t<idx_t> string_scans;
		InputSlots input_slots;
		idx_t scan = 0;
		vector<idx_t> scan_slots;
		StringScanProgress scans;
		Memo::SlotMappingProgress mapping;

		void CountBatchInputs(const Expression &expression) {
			if (NativeScalarProperties::IsBatchProjection(expression)) {
				vector_expressions++;
			} else if (PassesProjectionBatch(expression, 0)) {
				pending.push_back({expression, 0, false, false});
			}
		}

		void Bind(const Expression &expression, bool share) {
			if (projections.BindProjection(expression, share, next_projection) == next_projection) {
				next_projection++;
				CountBatchInputs(expression);
			} else {
				pending.push_back({expression, 0, true, false});
			}
		}

		void Run(const LogicalAggregate &aggregate, bool extract_filters, NativeCandidateWork &work) {
			while (group < aggregate.groups.size()) {
				work.Step();
				Bind(*aggregate.groups[group++], false);
			}
			while (!pending.empty() || function < aggregate.expressions.size()) {
				if (!pending.empty()) {
					work.Step();
					const auto entry = pending.back();
					pending.pop_back();
					const auto &node = entry.expression.get();
					if (!entry.reused && !entry.inline_filter) {
						idx_t child_index = 0;
						ExpressionIterator::EnumerateChildren(node, [&](const Expression &child) {
							if (PassesProjectionBatch(node, child_index++)) {
								CountBatchInputs(child);
							}
						});
						continue;
					}
					if (entry.inline_filter && node.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
						Bind(node, true);
						continue;
					}
					idx_t conversions = 0;
					if (entry.reused) {
						nodes++;
						const auto source = GetStringScanSource(node, entry.conversions);
						conversions = source.case_conversions;
						if (source.column) {
							string_scans[source.column->Binding()] += source.ScanCount();
						}
					}
					ExpressionIterator::EnumerateChildren(node, [&](const Expression &child) {
						pending.push_back({child, conversions, entry.reused, entry.inline_filter});
					});
					continue;
				}
				auto &bound = aggregate.expressions[function]->Cast<BoundAggregateExpression>();
				if (argument < bound.GetChildren().size()) {
					work.Step();
					Bind(*bound.GetChildren()[argument++], !bound.IsDistinct());
					continue;
				}
				auto &filter = bound.GetFilter();
				if (filter && ProjectAggregateFilter(*filter, extract_filters)) {
					work.Step();
					Bind(*filter, true);
				} else if (filter) {
					// DISTINCT sinks apply their filters while building their distinct tables.
					const bool reused = !bound.IsDistinct() && filters.Bind(*filter, next_filter) != next_filter;
					if (!bound.IsDistinct() && !reused) {
						next_filter++;
					}
					pending.push_back({*filter, 0, reused, true});
				}
				function++;
				argument = 0;
			}
		}
	};

	double AggregateProjectionWork(GroupExpressionId expression, const LogicalAggregate &aggregate,
	                               const NativeScalarProperties &scalar, bool extract_filters,
	                               const CostBatchWork &input, optional_ptr<const CostContext> selected_input,
	                               optional<NativeStatisticsColumns> &child_columns, NativeCandidateWork &work,
	                               AggregateProjectionProgress &cursor) {
		cursor.Run(aggregate, extract_filters, work);
		const auto state_expressions = aggregate.expressions.size();
		D_ASSERT(cursor.nodes + state_expressions <= scalar.node_count);
		const auto scalar_expressions = scalar.node_count - cursor.nodes - state_expressions;
		D_ASSERT(cursor.vector_expressions <= scalar_expressions);
		const auto result =
		    EstimateProjectionExpressionWork(input, double(scalar_expressions), double(cursor.vector_expressions));
		if (scalar.string_scan_inputs.empty()) {
			return result;
		}
		const auto &snapshot = memo.GetOperatorSnapshot(expression);
		for (auto &i = cursor.scan; i < scalar.string_scan_inputs.size(); i++) {
			const auto &binding = scalar.string_scan_inputs[i].binding;
			auto shared = cursor.string_scans.find(binding);
			if (shared != cursor.string_scans.end() && shared->second) {
				work.Step();
				shared->second--;
			} else {
				cursor.scan_slots.push_back(cursor.input_slots.Require(snapshot, 0, binding, work));
			}
		}
		if (cursor.scan_slots.empty()) {
			return result;
		}
		if (!child_columns) {
			child_columns.emplace(GetFunctionInputColumns(expression, work, selected_input, cursor.mapping));
		}
		return NativeCandidateAdd(result,
		                          StringScanWork(*child_columns, input.rows, cursor.scan_slots, work, cursor.scans));
	}

	struct AggregateInputProgress {
		unique_ptr<FunctionMetadataProgress> metadata;
		optional<NativeStatisticsColumns> columns;
		unique_ptr<LogicalOperator> prepared;
		NativeScalarWalk scalar;
		AggregateProjectionProgress projection;
		unique_ptr<PerfectHashProgress> perfect;
	};

	LogicalAggregate &PrepareAggregateInput(GroupExpressionId expression,
	                                        optional_ptr<const CostContext> selected_input, NativeCandidateWork &work,
	                                        AggregateInputProgress &cursor, bool resumable,
	                                        shared_ptr<const NativeStatisticsSnapshot> representative = nullptr) {
		auto &child_columns = cursor.columns;
		if (!cursor.prepared) {
			if (representative && !child_columns) {
				D_ASSERT(!selected_input);
				child_columns.emplace(std::move(representative));
			}
			if (resumable && !cursor.metadata) {
				cursor.metadata = make_uniq<FunctionMetadataProgress>();
			}
			cursor.prepared =
			    PrepareFunctionMetadata(expression, work, selected_input, child_columns, cursor.metadata.get());
			cursor.metadata.reset();
		}
		return cursor.prepared->Cast<LogicalAggregate>();
	}

	struct AggregateCostProgress : AggregateInputProgress {
		idx_t sorted = 0;
		bool order_dependent = false;
		unique_ptr<AggregateHashProgress> hash;
		idx_t first_set = 0;
		optional<double> first_groups;
		idx_t update = 0;
		bool update_started = false;
		Memo::SlotMappingProgress relation_mapping;
		optional<RelationStats> input_statistics;
		unordered_map<idx_t, RelationStats> distinct_filters;
		bool has_distinct = false;
		optional<CostAggregateStateWork> updates;
		double group_state_bytes = 0;
	};

	shared_ptr<const NativeAggregateRecipe>
	PrepareAggregateCost(GroupExpressionId expression, NativePhysicalImplementation implementation,
	                     const SearchEnvironment &environment, optional_ptr<const CostContext> selected_input,
	                     const vector<CardinalityValue> &grouping_set_rows, NativeCandidateWork &work, CostInput &cost,
	                     vector<shared_ptr<const BaseStatistics>> &group_statistics,
	                     shared_ptr<const NativeStatisticsSnapshot> representative = nullptr,
	                     optional_ptr<AggregateCostProgress> resume = nullptr) {
		const bool ungrouped = implementation == NativePhysicalImplementation::UNGROUPED_AGGREGATE;
		const bool partitioned = implementation == NativePhysicalImplementation::PARTITIONED_AGGREGATE;
		cost.memory_check_deferred = false;
		cost.fixed_memory_bytes = 0;
		cost.aggregate_memory_bytes.reset();
		cost.aggregate_state_work.reset();
		cost.distinct_inputs.clear();
		cost.allocated_groups = 0;
		cost.group_state_bytes = 0;
		cost.can_spill = false;
		cost.can_spill_while_scanning = false;
		optional<AggregateCostProgress> scratch;
		if (!resume) {
			scratch.emplace();
		}
		auto &cursor = resume ? *resume : *scratch;
		auto &child_columns = cursor.columns;
		auto &aggregate =
		    PrepareAggregateInput(expression, selected_input, work, cursor, bool(resume), std::move(representative));
		for (auto &i = cursor.sorted; i < aggregate.expressions.size(); i++) {
			work.Step();
			auto &bound = aggregate.expressions[i]->Cast<BoundAggregateExpression>();
			if (bound.GetOrderBys()) {
				FunctionBinder::BindSortedAggregate(context, bound, aggregate.groups, aggregate.grouping_sets);
				work.budget.CheckInterrupt();
			}
			cursor.has_distinct |= bound.IsDistinct();
			cursor.order_dependent |= bound.Function().GetOrderDependent() == AggregateOrderDependent::ORDER_DEPENDENT;
		}
		cursor.scalar.Run(
		    aggregate, [&]() { work.Step(); }, nullptr);
		const auto &scalar = cursor.scalar.result;
		if (!scalar.supported_bindings ||
		    !NativePhysicalPlanBuilder::IsSupported(aggregate, implementation,
		                                            memo.GetChildGroups(expression).size()) ||
		    (partitioned && !PhysicalPlanGenerator::CanUsePartitionedAggregate(aggregate))) {
			return nullptr;
		}
		const auto state_expressions = aggregate.expressions.size();
		const auto &input_bindings = memo.GetOperatorSnapshot(expression).GetChildOutputBindings()[0];
		const double input_rows = cost.inputs[0].local_rows;
		cost.extra_cpu_work =
		    AggregateProjectionWork(expression, aggregate, scalar, !ungrouped, cost.inputs[0].Batches(), selected_input,
		                            child_columns, work, cursor.projection);
		const bool perfect = implementation == NativePhysicalImplementation::PERFECT_HASH_AGGREGATE;
		if (perfect) {
			if (!cursor.perfect) {
				cursor.perfect = make_uniq<PerfectHashProgress>();
			}
			if (!PreparePerfectHashAggregate(expression, aggregate, selected_input, work, cost, child_columns,
			                                 *cursor.perfect)) {
				return nullptr;
			}
			AddClusterPermutationWork(cost, cursor.perfect->clustered_count, cost.allocated_groups);
		}
		cost.aggregate_state_work = CostAggregateStateWork();
		auto &state_work = *cost.aggregate_state_work;
		const double functions = double(state_expressions);
		const double grouping_sets = double(MaxValue<idx_t>(1, aggregate.grouping_sets.size()));
		const auto drivers =
		    MaxValue<idx_t>(1, MinValue(native_threads, MinValue(environment.resources.max_threads,
		                                                         environment.topology.workers_per_host)));
		const auto output_groups = ungrouped ? 1.0 : cost.output.local_rows;
		state_work.finalize_states = MinValue(std::numeric_limits<double>::max(), output_groups * functions);
		if (!ungrouped && !partitioned) {
			// A serial hash source returns a chunk from one grouping set before advancing to the next.
			if (native_threads == 1 && !cursor.first_groups) {
				while (cursor.first_set < grouping_set_rows.size()) {
					work.Step();
					const auto &rows = grouping_set_rows[cursor.first_set++];
					if (!rows.IsZero()) {
						cursor.first_groups = MinValue(output_groups, MaxValue(1.0, rows.GetDouble()));
						break;
					}
				}
			}
			state_work.startup_finalize_states =
			    MinValue(cursor.first_groups.value_or(output_groups), double(STANDARD_VECTOR_SIZE)) * functions;
		}
		if (ungrouped) {
			// All functions initialize a global state and one state per sink task.
			state_work.initialize_states = (1.0 + double(drivers)) * functions;
			// Ordinary states combine at the sink, DISTINCT states during replay.
			state_work.combine_states = double(drivers) * functions;
		} else if (perfect) {
			// Dense tables initialize every slot in the global and each estimated local table.
			state_work.initialize_states = MinValue(std::numeric_limits<double>::max(),
			                                        double(cost.allocated_groups) * (double(drivers) + 1) * functions);
			const auto occupied_local_slots = MinValue(input_rows, output_groups * double(drivers));
			state_work.combine_states = MinValue(std::numeric_limits<double>::max(), occupied_local_slots * functions);
		} else if (partitioned) {
			// Each output group has a global state and at least one local state to combine.
			state_work.combine_states = state_work.finalize_states;
			state_work.initialize_states = NativeCandidateAdd(state_work.finalize_states, state_work.combine_states);
		} else {
			// Each output group needs an initial state. Local duplicates can create additional states.
			state_work.initialize_states = MinValue(std::numeric_limits<double>::max(), output_groups * functions);
		}

		if (ungrouped) {
			cost.operation = CostOperation::UNGROUPED_AGGREGATE;
		} else if (perfect) {
			cost.operation = CostOperation::PERFECT_HASH_AGGREGATE;
		} else {
			cost.operation = partitioned ? CostOperation::PARTITIONED_AGGREGATE : CostOperation::HASH_AGGREGATE;
		}
		cost.groups = cost.output.local_rows;
		if (!perfect) {
			cost.group_state_bytes = NativeCandidateAdd(64, cost.output.width_bytes);
		}
		if (partitioned) {
			cost.extra_cpu_work = NativeCandidateAdd(cost.extra_cpu_work,
			                                         double(aggregate.groups.size()) * cost.inputs[0].Batches().chunks);
		}
		cost.variable_state = true;
		const auto has_distinct = cursor.has_distinct;
		const auto hash = implementation == NativePhysicalImplementation::HASH_AGGREGATE || (ungrouped && has_distinct);
		if (hash && !cursor.hash) {
			cursor.hash = make_uniq<AggregateHashProgress>();
			cursor.hash->state_sizes.reserve(state_expressions);
		}
		auto &input_statistics = cursor.input_statistics;
		auto get_input_statistics = [&]() -> const RelationStats & {
			if (!input_statistics) {
				input_statistics = FunctionInputRelation(expression, work, selected_input, 0, cursor.relation_mapping);
			}
			return *input_statistics;
		};
		auto &distinct_filters = cursor.distinct_filters;
		if (cursor.updates) {
			state_work = *cursor.updates;
			cost.group_state_bytes = cursor.group_state_bytes;
		}
		for (auto &index = cursor.update; index < aggregate.expressions.size(); index++) {
			if (!cursor.update_started) {
				work.Step();
				cursor.update_started = true;
			}
			auto &bound = aggregate.expressions[index]->Cast<BoundAggregateExpression>();
			optional<RelationStats> filtered;
			const auto &filter = bound.GetFilter();
			if (filter && input_rows > 0 && !cost.inputs[0].has_unknown_rows && !filter->IsVolatile() &&
			    !filter->CanThrow() && !filter->HasParameter()) {
				const auto &input = get_input_statistics();
				work.Step();
				filtered = RelationStatisticsHelper::TryConditionFilterStats(context, input, *filter, input_bindings);
			}
			if (bound.IsDistinct()) {
				if (filtered) {
					distinct_filters.emplace(index, std::move(*filtered));
				}
			} else {
				const auto rows =
				    filtered ? MinValue(input_rows, filtered->GetCardinalityForCost().GetDouble()) : input_rows;
				const auto updates = MinValue(std::numeric_limits<double>::max(), rows * grouping_sets);
				AddAggregateUpdates(state_work, bound.Function(), updates, cost.operation);
				if (perfect && bound.Function().GetProperties().GetBooleanProperty(VALIDITY_COUNT_UPDATE_PROPERTY)) {
					state_work.validity_count_rows = NativeCandidateAdd(state_work.validity_count_rows, updates);
				}
			}
			if (!bound.Function().HasStateSizeCallback()) {
				return nullptr;
			}
			if (!perfect) {
				const auto size = bound.Function().GetStateSize(bound.BindInfo().get());
				if (hash) {
					cursor.hash->state_sizes.push_back(size);
				}
				cost.group_state_bytes = NativeCandidateAdd(cost.group_state_bytes, double(size));
			}
			work.budget.CheckInterrupt();
			if (resume) {
				cursor.updates = state_work;
				cursor.group_state_bytes = cost.group_state_bytes;
			}
			cursor.update_started = false;
		}
		if (ungrouped && has_distinct) {
			// Each DISTINCT replay task creates a local state for every function.
			state_work.initialize_states =
			    NativeCandidateAdd(state_work.initialize_states, double(drivers) * functions);
		}
		if (hash) {
			optional_ptr<const RelationStats> input;
			if (has_distinct) {
				input = get_input_statistics();
			}
			PrepareAggregateHashState(aggregate, environment, work, cost, *cursor.hash, grouping_set_rows, input,
			                          distinct_filters, ungrouped, expression, selected_input);
		}
		if (perfect) {
			// Only executable candidates retain ranges. Transfer the private metadata after costing.
			auto &ranges = cursor.perfect->statistics;
			ranges.reserve(aggregate.group_stats.size());
			while (ranges.size() < aggregate.group_stats.size()) {
				work.Step();
				ranges.emplace_back(std::move(aggregate.group_stats[ranges.size()]));
			}
			group_statistics = std::move(ranges);
		}
		return make_shared_ptr<const NativeAggregateRecipe>(std::move(aggregate.expressions), cursor.order_dependent);
	}

	struct WindowDescriptionProgress {
		unique_ptr<UniqueWalk> walk;
		KeyBindings keys;
		Memo::SlotMappingProgress mapping;
		optional<MemoSlotMapping> child_slots;
		unique_ptr<FunctionMetadataProgress> metadata;
		optional<NativeStatisticsColumns> columns;
		unique_ptr<LogicalOperator> prepared;
		unique_ptr<NativeWindowPlanner> planner;
		vector<idx_t> partition_slots;
		optional<NativeWindowPlan> program;
	};

	NativeWindowPlan DescribeWindow(GroupExpressionId expression, optional_ptr<const CostContext> input,
	                                NativeCandidateWork &work,
	                                optional_ptr<WindowDescriptionProgress> resume = nullptr) {
		if (resume && resume->program) {
			work.Step();
			return std::move(*resume->program);
		}
		auto &snapshot = memo.GetOperatorSnapshot(expression);
		auto child = memo.GetChildGroups(expression)[0];
		auto &bindings = snapshot.GetChildOutputBindings()[0];
		optional<NativeStatisticsColumns> input_columns;
		unique_ptr<LogicalOperator> scratch;
		auto &prepared = resume ? resume->prepared : scratch;
		if (!prepared) {
			if (resume && !resume->metadata) {
				resume->metadata = make_uniq<FunctionMetadataProgress>();
			}
			prepared = PrepareFunctionMetadata(expression, work, input, resume ? resume->columns : input_columns,
			                                   resume ? resume->metadata.get() : nullptr);
			if (resume) {
				resume->metadata.reset();
			}
		}
		WindowDescriptionProgress local;
		auto &state = resume ? *resume : local;
		if (!state.keys.keys) {
			if (!state.walk) {
				state.walk = make_uniq<UniqueWalk>();
			}
			state.keys.keys = UniqueSets(child, work, 0, *state.walk, state.walk->root);
			state.walk.reset();
		}
		state.keys.Translate(bindings, work);
		auto &unique_sets = state.keys.translated;
		if (!state.child_slots) {
			state.child_slots = Slots(child, memo.ResolveGroup(child), work, &state.mapping);
		}
		auto &child_slots = *state.child_slots;
		if (!state.planner) {
			work.Step();
			ColumnBindingResolver resolver(bindings, snapshot.GetChildOutputTypes()[0]);
			LogicalOperatorVisitor::EnumerateExpressions(
			    *prepared, [&](unique_ptr<Expression> *expr) { resolver.VisitExpression(expr); });
			state.planner = make_uniq<NativeWindowPlanner>(context, prepared->Cast<LogicalWindow>(), bindings.size());
		}
		std::function<void()> checkpoint;
		if (!work.mandatory && work.budget.HasLocalLimit()) {
			checkpoint = [&]() {
				if (work.budget.DeadlineReached()) {
					throw NativeCandidateBudgetExhausted();
				}
			};
		}
		auto result = state.planner->Plan(
		    unique_sets, bindings, input && input->properties.single_source,
		    [&](const vector<unique_ptr<Expression>> &partitions, vector<column_t> &normalized) {
			    if (!input) {
				    return false;
			    }
			    auto &slots = state.partition_slots;
			    while (slots.size() < partitions.size()) {
				    work.Step();
				    auto index = partitions[slots.size()]->Cast<BoundReferenceExpression>().Index();
				    if (index >= child_slots.GetColumnCount()) {
					    slots.clear();
					    return false;
				    }
				    slots.push_back(child_slots.GetTarget(index));
			    }
			    auto columns = PartitionColumns(*input, slots, work.budget);
			    slots.clear();
			    if (!columns) {
				    return false;
			    }
			    normalized = std::move(*columns);
			    return true;
		    },
		    checkpoint);
		state.planner.reset();
		prepared.reset();
		if (resume) {
			resume->program.emplace(std::move(result));
			work.Step();
			return std::move(*resume->program);
		}
		work.Step();
		return result;
	}

	// Keep expression references only for the current stage of the owned Window program.
	struct WindowCharges {
		enum class Action : uint8_t { COUNT, DEDUCT, PRICE, STREAM, SCAN, FLUSH };
		struct Entry {
			Action action;
			optional_ptr<const Expression> root;
			double factor;
		};
		vector<Entry> entries;
		idx_t next = 0;
		idx_t scalar = 0;
		struct PendingExpression {
			reference<const Expression> expression;
			idx_t depth;
			idx_t case_conversions;
		};
		vector<PendingExpression> pending;
		idx_t nodes = 0;
		vector<idx_t> slots;
		StringScanProgress scans;

		void Reset() {
			D_ASSERT(next == entries.size() && pending.empty() && slots.empty() && nodes == 0);
			entries.clear();
			next = 0;
			scalar = 0;
		}

		void Add(Action action, const Expression &root, double factor = 1) {
			entries.push_back({action, root, factor});
		}
		void Flush(double rows) {
			entries.push_back({Action::FLUSH, nullptr, rows});
		}
	};

	struct WindowCostProgress {
		CostRelation current;
		optional<CostRelation> layout;
		optional<NativeStatisticsColumns> columns;
		Memo::SlotMappingProgress mapping;
		WindowCharges charges;
		bool hoisted = false;
		idx_t group = 0;
		bool entered = false;
		optional<SortStrategyDescription> sort;
		optional_idx order;
		bool packed = false;
		bool sorted = false;
		bool functions = false;
		WindowSharedExpressions shared;
		idx_t function = 0;
		idx_t projection = 0;
		bool projection_started = false;
		bool vector_only = true;
		double projection_work = 0;
		bool complete = false;
	};

	void PriceWindowCharges(GroupExpressionId expression, const CostContext &selected_input, idx_t width,
	                        WindowCostProgress &state, CostInput &stage, NativeCandidateWork &work) {
		using Action = WindowCharges::Action;
		auto &batch = state.charges;
		while (batch.next < batch.entries.size()) {
			auto &entry = batch.entries[batch.next];
			if (entry.action == Action::FLUSH) {
				if (!batch.slots.empty()) {
					if (!state.columns) {
						state.columns.emplace(GetFunctionInputColumns(expression, work, selected_input, state.mapping));
					}
					auto rows = MinValue(entry.factor, std::numeric_limits<double>::max());
					stage.extra_cpu_work = NativeCandidateAdd(
					    stage.extra_cpu_work, StringScanWork(*state.columns, rows, batch.slots, work, batch.scans));
					batch.slots.clear();
					batch.scans = StringScanProgress();
				}
				batch.next++;
				continue;
			}
			if (batch.pending.empty()) {
				batch.pending.push_back({*entry.root, 0, 0});
			}
			while (!batch.pending.empty()) {
				work.Step();
				auto item = batch.pending.back();
				batch.pending.pop_back();
				if (++batch.nodes > 100000 || item.depth >= 1000) {
					throw InvalidInputException("Native Window cost expression limit exceeded");
				}
				const auto &node = item.expression.get();
				idx_t conversions = 0;
				if (entry.action != Action::COUNT && entry.action != Action::DEDUCT) {
					const auto source = GetStringScanSource<BoundReferenceExpression>(node, item.case_conversions);
					conversions = source.case_conversions;
					if (source.column) {
						const auto slot = source.column->Index();
						if (slot < width) {
							batch.slots.insert(batch.slots.end(), source.ScanCount(), slot);
						}
					}
				}
				ExpressionIterator::EnumerateChildren(node, [&](const Expression &child) {
					batch.pending.push_back({child, item.depth + 1, conversions});
				});
			}
			switch (entry.action) {
			case Action::COUNT:
				batch.scalar += batch.nodes;
				break;
			case Action::DEDUCT:
			case Action::STREAM:
				batch.scalar -= batch.nodes;
				if (entry.action == Action::STREAM) {
					stage.extra_cpu_work = NativeCandidateAdd(stage.extra_cpu_work, double(batch.nodes) * entry.factor);
				}
				break;
			case Action::PRICE:
				stage.extra_cpu_work = NativeCandidateAdd(
				    stage.extra_cpu_work, double(batch.nodes) * stage.inputs[0].local_rows * entry.factor);
				break;
			default:
				break;
			}
			batch.nodes = 0;
			batch.next++;
		}
	}

	void DescribeWindowFunction(const NativeWindowGroup &group, const BoundWindowExpression &window,
	                            WindowCostProgress &state, double rows) {
		using Action = WindowCharges::Action;
		auto &batch = state.charges;
		batch.Add(Action::COUNT, window);
		if (state.sort && (state.sort->partitioned || state.sort->kind == SortStrategyKind::HASHED)) {
			for (auto &key : window.Partitions()) {
				context.FastInterruptCheck();
				batch.Add(Action::DEDUCT, *key);
			}
		}
		if (state.sort && (state.sort->kind == SortStrategyKind::TOP_N || state.sort->kind == SortStrategyKind::FULL ||
		                   state.sort->kind == SortStrategyKind::HASHED)) {
			for (auto &key : window.OrderBy()) {
				context.FastInterruptCheck();
				batch.Add(Action::DEDUCT, *key.expression);
			}
		}
		const bool aggregate = window.GetExpressionType() == ExpressionType::WINDOW_AGGREGATE;
		if (group.mode == NativeWindowMode::STREAMING) {
			if (window.WindowFunction()) {
				auto arguments = WindowExpressionLayout::DescribeStreaming(context, window, rows);
				if (arguments) {
					for (idx_t i = 0; i < arguments->size(); i++) {
						context.FastInterruptCheck();
						batch.Add(Action::STREAM, *window.GetChildren()[i], (*arguments)[i]);
						batch.Flush((*arguments)[i]);
					}
				}
			}
			if (aggregate) {
				for (auto &argument : window.GetChildren()) {
					context.FastInterruptCheck();
					batch.Add(Action::SCAN, *argument);
				}
				if (window.Filter()) {
					batch.Add(Action::SCAN, *window.Filter());
				}
				batch.Flush(rows);
			}
			return;
		}
		auto &shared = state.shared;
		auto frame = shared.RegisterFrame(window);
		if (window.StartExpr()) {
			batch.Add(Action::DEDUCT, *window.StartExpr());
		}
		if (window.EndExpr()) {
			batch.Add(Action::DEDUCT, *window.EndExpr());
		}
		if ((window.WindowFunction() && WindowExpressionLayout::Describe(window, frame.range, shared)) ||
		    (aggregate && WindowAggregateExecutor::DescribeArgumentSharing(window, context, shared))) {
			for (auto &argument : window.GetChildren()) {
				context.FastInterruptCheck();
				batch.Add(Action::DEDUCT, *argument);
			}
			for (auto &order : window.ArgOrders()) {
				context.FastInterruptCheck();
				batch.Add(Action::DEDUCT, *order.expression);
			}
		}
		if (aggregate && window.Filter()) {
			shared.RegisterSink(window.Filter());
			batch.Add(Action::DEDUCT, *window.Filter());
		}
	}
	void WindowCost(GroupExpressionId expression, const NativeWindowPlan &program, const CostContext &selected_input,
	                const SearchEnvironment &environment, NativeCandidateWork &work, WindowCostProgress &state,
	                CostInput &result) {
		if (state.complete) {
			return;
		}
		using Action = WindowCharges::Action;
		auto &current = state.current;
		auto &batch = state.charges;
		if (result.inputs.empty()) {
			result.operation = CostOperation::WINDOW;
			result.inputs = {CostRelation::FromSingleHostStatistics(*selected_input.statistics)};
			result.inputs[0].has_unknown_rows =
			    result.inputs[0].has_unknown_rows || selected_input.cost.statistics_unknown;
			result.topology = environment.topology;
			current = result.inputs[0];
		}
		auto relation = [&](const vector<LogicalType> &schema) {
			if (!state.layout) {
				work.Step();
				TupleDataLayout layout;
				layout.Initialize(schema, TupleDataValidityType::CAN_HAVE_NULL_VALUES);
				state.layout = current;
				state.layout->width_bytes = double(layout.GetRowWidth());
				state.layout->has_variable_width = !layout.AllConstant();
			}
			return *state.layout;
		};
		auto stage = [&](CostOperation operation, const CostRelation &output) -> CostInput & {
			work.Step();
			CostInput next;
			next.operation = operation;
			next.inputs = {current};
			next.output = output;
			next.topology = environment.topology;
			result.window_stages.push_back(std::move(next));
			current = output;
			state.layout.reset();
			return result.window_stages.back();
		};
		auto price = [&]() {
			PriceWindowCharges(expression, selected_input, program.child_types.size(), state,
			                   result.window_stages.back(), work);
		};
		if (!state.hoisted && !program.hoisted.empty()) {
			if (batch.entries.empty()) {
				auto &hoist = stage(CostOperation::PROJECTION, relation(program.input_types));
				for (auto &key : program.hoisted) {
					context.FastInterruptCheck();
					batch.Add(Action::PRICE, *key);
				}
				batch.Flush(hoist.inputs[0].local_rows);
				hoist.fixed_memory_bytes = current.width_bytes * double(STANDARD_VECTOR_SIZE);
				hoist.variable_state = current.has_variable_width;
			}
			price();
			batch.Reset();
			state.hoisted = true;
		}
		while (state.group < program.groups.size()) {
			auto &group = program.groups[state.group];
			if (!state.entered) {
				work.Step();
				if (group.mode != NativeWindowMode::STREAMING) {
					auto &types = state.group ? program.groups[state.group - 1].types : program.input_types;
					state.sort = PhysicalWindow::DescribeSort(
					    context, group.expressions, types, group.partition_columns,
					    selected_input.statistics->GetCardinalityForPlan(), program.partition_limit);
				}
				state.entered = true;
			}
			if (state.sort && !state.sorted) {
				if (!state.order.IsValid()) {
					work.Step();
					state.order = PhysicalWindow::GetOrderIndex(group.expressions);
				}
				const auto &order = group.expressions[state.order.GetIndex()]->Cast<BoundWindowExpression>();
				auto &description = *state.sort;
				if (description.kind == SortStrategyKind::HASHED && !state.packed) {
					if (batch.entries.empty()) {
						auto grouping = current;
						grouping.width_bytes = double(description.grouping_width);
						grouping.has_variable_width = description.variable_grouping;
						auto &packed = stage(CostOperation::MATERIALIZE, grouping);
						packed.can_spill = true;
						packed.extra_cpu_work =
						    2 * current.local_rows * std::ceil(current.width_bytes / double(sizeof(uint64_t)));
						for (auto &key : order.Partitions()) {
							context.FastInterruptCheck();
							batch.Add(Action::PRICE, *key);
						}
						batch.Flush(packed.inputs[0].local_rows);
					}
					price();
					batch.Reset();
					state.packed = true;
				}
				if (batch.entries.empty()) {
					const bool top_n = description.kind == SortStrategyKind::TOP_N;
					if (top_n || description.kind == SortStrategyKind::FULL ||
					    description.kind == SortStrategyKind::HASHED) {
						auto retained_rows = double(description.retained_rows);
						auto sorted_output = current;
						if (top_n && !description.partitioned) {
							sorted_output.global_rows = MinValue(sorted_output.global_rows, retained_rows);
							sorted_output.local_rows = MinValue(sorted_output.local_rows, retained_rows);
						}
						auto &sorted = stage(top_n ? CostOperation::TOP_N : CostOperation::SORT, sorted_output);
						if (top_n) {
							sorted.retained_rows = retained_rows;
							sorted.variable_state = true;
						} else {
							sorted.sort_key_bytes = double(description.key_width);
							sorted.sort_payload_bytes = double(description.payload_width);
							sorted.variable_state = description.variable_sort;
							sorted.can_spill = true;
						}
						if (description.kind == SortStrategyKind::HASHED) {
							for (auto &key : order.Partitions()) {
								context.FastInterruptCheck();
								batch.Add(Action::PRICE, *key);
							}
						}
						for (auto &key : order.OrderBy()) {
							context.FastInterruptCheck();
							batch.Add(Action::PRICE, *key.expression);
						}
						batch.Flush(sorted.inputs[0].local_rows);
					} else {
						stage(CostOperation::MATERIALIZE, current).can_spill = true;
					}
				}
				price();
				batch.Reset();
				state.sorted = true;
			}
			if (!state.functions) {
				auto input_width = current.width_bytes;
				auto &functions = stage(CostOperation::PROJECTION, relation(group.types));
				functions.variable_state = true;
				functions.fixed_memory_bytes = current.width_bytes * double(STANDARD_VECTOR_SIZE);
				if (group.mode == NativeWindowMode::STREAMING) {
					functions.fixed_memory_bytes = NativeCandidateAdd(
					    functions.fixed_memory_bytes,
					    2 * double(PhysicalStreamingWindow::GetMaxBufferSize() + STANDARD_VECTOR_SIZE) * input_width);
				}
				state.functions = true;
			}
			auto &functions = result.window_stages.back();
			while (state.function < group.expressions.size()) {
				auto &window = group.expressions[state.function]->Cast<BoundWindowExpression>();
				if (batch.entries.empty()) {
					DescribeWindowFunction(group, window, state, functions.inputs[0].local_rows);
				}
				price();
				double state_width = double(sizeof(uint64_t));
				if (window.AggregateFunction() && window.AggregateFunction()->HasStateSizeCallback()) {
					work.Step();
					AggregateStateInput input(*window.AggregateFunction(), window.BindInfo().get());
					state_width = double(window.AggregateFunction()->GetStateSizeCallback()(input));
					work.budget.CheckInterrupt();
				}
				functions.extra_cpu_work =
				    NativeCandidateAdd(functions.extra_cpu_work, double(batch.scalar) * current.local_rows);
				auto state_rows = group.mode == NativeWindowMode::STREAMING
				                      ? double(PhysicalStreamingWindow::GetMaxBufferSize())
				                      : current.local_rows;
				functions.fixed_memory_bytes =
				    NativeCandidateAdd(functions.fixed_memory_bytes, state_rows * state_width);
				batch.Reset();
				state.function++;
			}
			if (batch.entries.empty()) {
				auto add_shared = [&](WindowSharedExpressions::Shared &slots, double evaluations) {
					for (auto &item : WindowSharedExpressions::GetSortedExpressions(slots)) {
						context.FastInterruptCheck();
						batch.Add(Action::PRICE, *item, evaluations);
					}
					batch.Flush(functions.inputs[0].local_rows * evaluations);
				};
				add_shared(state.shared.sink_shared, 1);
				add_shared(state.shared.coll_shared, 1);
				add_shared(state.shared.eval_shared, double(group.expressions.size()));
			}
			price();
			batch.Reset();
			state.group++;
			state.entered = state.packed = state.sorted = state.functions = false;
			state.function = 0;
			state.shared = WindowSharedExpressions();
			state.sort.reset();
			state.order = optional_idx();
		}
		auto &original = memo.GetOperatorSnapshot(expression).GetOperator();
		while (state.projection < program.projection.size()) {
			auto i = state.projection;
			if (!state.projection_started) {
				work.Step();
				state.projection_started = true;
			}
			bool direct = program.projection[i]->GetExpressionClass() == ExpressionClass::BOUND_REF;
			state.vector_only = state.vector_only && direct;
			if (!direct && i >= program.child_types.size()) {
				if (batch.entries.empty()) {
					batch.Add(Action::COUNT, *original.expressions[i - program.child_types.size()]);
				}
				PriceWindowCharges(expression, selected_input, program.child_types.size(), state, result, work);
				state.projection_work = NativeCandidateAdd(state.projection_work, double(batch.scalar));
				batch.Reset();
			}
			state.projection++;
			state.projection_started = false;
		}
		auto &projection = stage(state.vector_only ? CostOperation::VECTOR_PROJECTION : CostOperation::PROJECTION,
		                         relation(program.output_types));
		projection.extra_cpu_work = state.projection_work * current.local_rows;
		if (!state.vector_only) {
			projection.fixed_memory_bytes = current.width_bytes * double(STANDARD_VECTOR_SIZE);
			projection.variable_state = true;
		}
		result.output = current;
		state.complete = true;
	}
	struct CandidateLayout;

	optional<SearchCandidate> LimitedDistinct(GroupExpressionId expression,
	                                          shared_ptr<const cbo::PhysicalOperator> definition,
	                                          const RequiredProperties &required, const SearchEnvironment &environment,
	                                          NativeCandidateWork &work, optional_ptr<CandidateLayout> resume) {
		if (!required.distinct_limit.IsValid() || !required.order.keys.empty() ||
		    required.distinct_limit.GetIndex() > NativeLimitedDistinctPlan::MAXIMUM_LIMIT) {
			return nullopt;
		}
		auto &logical = memo.GetOperatorSnapshot(expression).GetOperator().Cast<LogicalAggregate>();
		if (!NativeLimitedDistinctPlan::SupportsGroups(logical.groups.size(), logical.expressions.size(),
		                                               logical.grouping_sets.size(),
		                                               logical.grouping_functions.size())) {
			return nullopt;
		}
		const auto limit = required.distinct_limit.GetIndex();
		auto program = make_shared_ptr<const NativeLimitedDistinctPlan>(limit);
		program->Validate(logical);
		auto child = memo.GetChildGroups(expression)[0];
		CandidateLayout scratch;
		auto &layout = resume ? *resume : scratch;
		PrepareOutputLayout(expression, layout, work);
		PrepareChildRequests(memo.GetChildGroups(expression), layout, work);
		auto properties = NativeCandidateProperties(std::move(layout.columns));
		properties.distinct_limit = optional_idx(limit);
		properties.single_source = true;
		properties.native_single_source = true;
		SetNativeSourceProperties(properties, {OrderPreservationType::NO_ORDER, false}, preserve_insertion_order);
		SearchCandidate result;
		result.expression = expression;
		result.children = {child};
		result.op = std::move(definition);
		result.physical_operator = EncodeNativePhysicalOperator(NativePhysicalImplementation::LIMITED_DISTINCT);
		auto input = std::move(layout.requests[0]);
		result.child_request = [input = std::move(input)](idx_t index, const OptimizationContextKey &,
		                                                  const vector<shared_ptr<const CostContext>> &) {
			if (index) {
				throw InternalException("Limited distinct requires one complete input");
			}
			return ChildOptimizationRequest(input);
		};
		result.derive = [properties](const RequiredProperties &, const vector<reference<const DerivedProperties>> &) {
			return properties;
		};
		result.cost.operation = CostOperation::LIMITED_DISTINCT;
		result.cost.inputs = {RepresentativeRelation(child)};
		result.cost.topology = environment.topology;
		CandidateCompletion completion(std::move(result), 0);
		completion.program = std::move(program);
		return CompleteCandidate(std::move(completion), NativePhysicalImplementation::LIMITED_DISTINCT, required,
		                         environment, work, resume);
	}

	struct LimitedDistinctProgress : AggregateInputProgress {
		bool checked = false;
		optional<NativeStatisticsView> view;
		idx_t column = 0;
		vector<LogicalType> types;
		NativeTypeWidthWalk vector_width;
		double vectors = 0;
	};

	bool PrepareLimitedDistinctCost(GroupExpressionId expression, const NativeLimitedDistinctPlan &program,
	                                const CostContext &owner, NativeCandidateWork &work, FinalizedCandidate &result,
	                                LimitedDistinctProgress &cursor) {
		auto &cost = result.cost;
		auto &aggregate = PrepareAggregateInput(expression, owner.children[0].get(), work, cursor, true);
		if (!cursor.checked) {
			program.Validate(aggregate);
			if (!cursor.perfect) {
				cursor.perfect = make_uniq<PerfectHashProgress>();
			}
			CostInput dense;
			if (PreparePerfectHashAggregate(expression, aggregate, *owner.children[0], work, dense, cursor.columns,
			                                *cursor.perfect) &&
			    dense.allocated_groups <= double(program.limit)) {
				return false;
			}
			cursor.perfect.reset();
			cursor.checked = true;
		}
		const double local_bound = program.limit ? double(program.limit) + STANDARD_VECTOR_SIZE - 1 : 0;
		const double global_bound = local_bound * double(native_threads);
		if (!result.statistics) {
			result.statistics.emplace();
		}
		auto &pair = *result.statistics;
		auto refine = [&](const shared_ptr<const NativeStatisticsSnapshot> &source,
		                  shared_ptr<const NativeStatisticsSnapshot> &target) {
			if (target) {
				return;
			}
			if (!cursor.view) {
				cursor.view.emplace(source->CopyDerivationInput(work.budget));
				auto &view = *cursor.view;
				RelationStatisticsHelper::ApplyCardinality(
				    view.relation, MinValue(view.relation.cardinality, CardinalityValue(global_bound)));
				if (view.rows.IsValid()) {
					view.rows = optional_idx(view.relation.cardinality.GetIndex());
				}
			}
			auto &view = *cursor.view;
			for (auto &i = cursor.column; i < view.columns.size(); i++) {
				work.Step();
				if (view.columns[i].distinct_count.IsValid()) {
					view.columns[i].distinct_count = optional_idx(
					    MinValue(view.columns[i].distinct_count.GetIndex(), view.relation.cardinality.GetIndex()));
				}
			}
			target = make_shared_ptr<const NativeStatisticsSnapshot>(source->version, source->group, view, work.budget,
			                                                         source->group_version, source->dependencies);
			cursor.view.reset();
			cursor.column = 0;
		};
		refine(owner.statistics, pair.current);
		if (owner.statistics == owner.baseline_statistics) {
			pair.baseline = pair.current;
		} else {
			refine(owner.baseline_statistics, pair.baseline);
		}
		cost.output = CostRelation::FromSingleHostStatistics(*pair.current);
		const auto groups = owner.statistics->GetCardinalityForCost().GetDouble();
		const auto rows = cost.inputs[0].local_rows;
		auto rows_to_limit = rows;
		if (!CostRelation::FromSingleHostStatistics(*owner.statistics).has_unknown_rows &&
		    double(program.limit) < groups) {
			// Invert the uniform occupancy estimate, then account for whole input batches per driver.
			rows_to_limit = -groups * std::log1p(-double(program.limit) / groups);
		}
		const auto &input = cost.inputs[0];
		CostBatchWork consumed {0, 0};
		if (program.limit && input.pipelines) {
			consumed = input.pipelines->Prefix(rows_to_limit, 1);
		} else if (program.limit) {
			const auto batch_rows = double(input.batch_rows);
			consumed.rows = MinValue(rows, std::ceil(rows_to_limit / batch_rows) * batch_rows * double(native_threads));
			consumed.chunks = std::ceil(consumed.rows / batch_rows);
		}
		cost.consumed_rows = consumed.rows;
		cursor.scalar.Run(
		    aggregate, [&]() { work.Step(); }, nullptr);
		const auto &scalar = cursor.scalar.result;
		if (!scalar.supported_bindings) {
			return false;
		}

		const auto projection_work =
		    AggregateProjectionWork(expression, aggregate, scalar, true, consumed, owner.children[0].get(),
		                            cursor.columns, work, cursor.projection);
		cost.extra_cpu_work = NativeCandidateAdd(projection_work, double(aggregate.groups.size()) * cost.consumed_rows);
		cost.groups = cost.output.local_rows;
		auto &types = cursor.types;
		auto &vectors = cursor.vectors;
		while (types.size() < aggregate.groups.size()) {
			const auto &type = aggregate.groups[types.size()]->GetReturnType();
			const auto bytes = cursor.vector_width.VectorBytes(type, [&]() { work.Step(); });
			vectors = NativeCandidateAdd(vectors, bytes);
			types.push_back(type);
		}
		types.push_back(LogicalType::HASH);
		TupleDataLayout layout;
		layout.Initialize(std::move(types), vector<AggregateObject> {}, TupleDataValidityType::CAN_HAVE_NULL_VALUES);
		auto &buffers = BufferManager::GetBufferManager(context);
		const auto rows_per_block = buffers.GetBlockSize() / layout.GetRowWidth();
		if (!rows_per_block) {
			return false;
		}
		auto memory = [&](double count) {
			auto rows = NativeCandidateEstimatedRows(count);
			auto initial_capacity = GroupedAggregateHashTable::InitialCapacity();
			auto capacity = rows <= GroupedAggregateHashTable::ResizeThreshold(initial_capacity)
			                    ? initial_capacity
			                    : GroupedAggregateHashTable::GetCapacityForCount(rows);
			return NativeCandidateAdd(double(capacity) * sizeof(ht_entry_t),
			                          std::ceil(count / double(rows_per_block)) * buffers.GetBlockAllocSize());
		};
		cost.group_state_bytes = double(layout.GetRowWidth());
		cost.aggregate_memory_bytes =
		    NativeCandidateAdd(memory(global_bound), double(native_threads) * memory(local_bound));
		cost.aggregate_memory_bytes =
		    NativeCandidateAdd(*cost.aggregate_memory_bytes, vectors * double(native_threads + 1));
		cost.memory_check_deferred = !layout.AllConstant();
		cost.variable_state = !layout.AllConstant();
		cost.can_spill = false;
		cost.can_spill_while_scanning = false;
		return true;
	}

	void PrepareOutputLayout(GroupExpressionId expression, CandidateLayout &layout, NativeCandidateWork &work) {
		auto canonical = memo.ResolveGroup(memo.GetExpressionGroup(expression));
		if (!layout.outputs) {
			layout.outputs = Slots(memo.GetExpressionGroup(expression), canonical, work, layout.walk);
		}

		AppendColumns(canonical, work, layout.columns);
	}

	void PrepareChildRequests(const vector<GroupId> &children, CandidateLayout &layout, NativeCandidateWork &work) {
		// MakeKey canonicalizes requests once, using the physical expression's declared child groups.
		while (layout.child < children.size()) {
			if (layout.requests.size() == layout.child) {
				work.Step();
				layout.requests.emplace_back();
			}
			const auto child = children[layout.child];
			const auto root = memo.ResolveGroup(child);
			if (!layout.child_slots) {
				layout.child_slots = Slots(child, root, work, layout.walk);
			}
			// Requests use the declared child coordinates. Keep the last mapping for unary and CTE properties.
			AppendColumns(root, work, layout.requests.back().columns, *layout.child_slots);
			if (layout.child + 1 < children.size()) {
				layout.child_slots.reset();
			}
			layout.child++;
		}
	}

	struct WindowOutputProgress {
		FinalizedCandidate result;
		WindowCostProgress cost;
		NativeWindowSourceProgress source;
		bool initialized = false;
		bool blocking = false;
		idx_t group = 0;
		bool order_complete = false;
		idx_t column = 0;
		vector<idx_t> partitions;
		bool properties_complete = false;
	};
	struct WindowFinalizationProgress {
		CostContextId id;
		optional_ptr<SearchBudget> budget;
		shared_ptr<const NativeStatisticsSnapshot> statistics;
		shared_ptr<const NativeStatisticsSnapshot> baseline;
		shared_ptr<const CostContext> input;
		WindowDescriptionProgress description;
		optional<NativeWindowPlan> program;
		WindowOutputProgress output;
	};

	optional<SearchCandidate> Window(GroupExpressionId expression, shared_ptr<const cbo::PhysicalOperator> definition,
	                                 const RequiredProperties &required, const SearchEnvironment &environment,
	                                 NativeCandidateWork &work, optional_ptr<CandidateLayout> resume) {
		const auto version = GetMemoVersion();
		CandidateLayout scratch;
		auto &layout = resume ? *resume : scratch;
		PrepareOutputLayout(expression, layout, work);
		const auto &children = memo.GetChildGroups(expression);
		PrepareChildRequests(children, layout, work);
		auto &outputs = *layout.outputs;
		auto &inputs = *layout.child_slots;
		auto &request = layout.requests[0];
		if (required.single_source || !required.single_value_partitions.empty()) {
			if (!layout.window_passthrough) {
				if (resume && !layout.window) {
					layout.window = make_uniq<WindowDescriptionProgress>();
				}
				layout.window_passthrough =
				    DescribeWindow(expression, nullptr, work, layout.window.get()).groups.empty();
				layout.window.reset();
			}
			if (*layout.window_passthrough) {
				request.single_source = required.single_source;
				while (request.single_value_partitions.size() < required.single_value_partitions.size()) {
					work.Step();
					auto slot = required.single_value_partitions[request.single_value_partitions.size()];
					auto position = outputs.FindSource(slot);
					if (!position.IsValid() || position.GetIndex() >= inputs.GetColumnCount()) {
						return nullopt;
					}
					request.single_value_partitions.push_back(position.GetIndex());
				}
			} else if (!required.single_value_partitions.empty()) {
				return nullopt;
			}
		}
		auto properties = NativeCandidateProperties(std::move(layout.columns));
		SearchCandidate candidate;
		candidate.derive_plan_statistics = true;
		candidate.op = std::move(definition);
		if (!candidate.op) {
			throw InternalException("Missing pipeline operator definition");
		}
		candidate.physical_operator = candidate.op->family;
		candidate.expression = expression;
		candidate.children = children;
		candidate.child_request = [request](idx_t index, const OptimizationContextKey &,
		                                    const vector<shared_ptr<const CostContext>> &) {
			if (index) {
				throw InternalException("Window candidate has an invalid child index");
			}
			return ChildOptimizationRequest(request);
		};
		candidate.derive = [properties](const RequiredProperties &,
		                                const vector<reference<const DerivedProperties>> &) {
			return properties;
		};
		candidate.finalize = [this, expression, version, suspended = shared_ptr<WindowFinalizationProgress>(),
		                      properties = std::move(properties), outputs = std::move(outputs),
		                      inputs = std::move(inputs),
		                      request = std::move(request)](const CostContext &cost_context, SearchBudget &budget,
		                                                    bool initial) mutable -> optional<FinalizedCandidate> {
			const auto &context_key = cost_context.key;
			const auto &selected = cost_context.children;
			const auto &required = context_key.required;
			const auto &environment = context_key.environment;
			NativeCandidateWork work {budget, initial};
			auto saved = initial ? nullptr : std::move(suspended);
			if (saved &&
			    (saved.use_count() != 1 || saved->id != cost_context.id || saved->budget.get() != &budget ||
			     saved->statistics != cost_context.statistics || saved->baseline != cost_context.baseline_statistics ||
			     selected.size() != 1 || saved->input != selected[0])) {
				saved.reset();
			}
			const bool resumable =
			    !initial && cost_context.id.IsValid() && budget.HasLocalLimit() && !budget.HasThrowingWorkLimit();
			try {
				if (!saved) {
					work.Step();
					if (resumable) {
						saved = make_shared_ptr<WindowFinalizationProgress>();
						saved->id = cost_context.id;
						saved->budget = budget;
						saved->statistics = cost_context.statistics;
						saved->baseline = cost_context.baseline_statistics;
						if (selected.size() == 1) {
							saved->input = selected[0];
						}
					}
				} else {
					budget.CheckInterrupt();
				}
				GetVersion();
				if (version != GetMemoVersion() || !cost_context.statistics || !cost_context.baseline_statistics ||
				    selected.size() != 1 || !selected[0] || !selected[0]->statistics ||
				    !selected[0]->baseline_statistics) {
					throw InternalException("Stale or incomplete Window statistics");
				}
				if (!std::isfinite(selected[0]->cost.global_rows) || selected[0]->cost.global_rows < 0 ||
				    !std::isfinite(selected[0]->cost.local_rows) || selected[0]->cost.local_rows < 0) {
					throw InternalException("Invalid selected child row estimate");
				}
				optional<NativeWindowPlan> scratch;
				auto &description = saved ? saved->program : scratch;
				if (!description) {
					description.emplace(
					    DescribeWindow(expression, *selected[0], work, saved ? &saved->description : nullptr));
				}
				auto &program = *description;
				optional<WindowOutputProgress> scratch_output;
				if (!saved) {
					scratch_output.emplace();
				}
				auto &output = saved ? saved->output : *scratch_output;
				auto &result = output.result;
				if (!output.initialized) {
					result.properties = properties;
					output.initialized = true;
				}
				if (!output.properties_complete) {
					const auto &input = selected[0]->properties;
					if (input.native_source_order && (input.native_source_batch_index || input.source_batch_index)) {
						SetNativeSourceProperties(
						    result.properties,
						    DescribeWindowSource(program, {*input.native_source_order, input.source_batch_index}, work,
						                         output.source),
						    preserve_insertion_order);
					}
					while (output.group < program.groups.size()) {
						work.Step();
						auto &group = program.groups[output.group++];
						output.blocking = output.blocking || group.mode != NativeWindowMode::STREAMING;
					}
					result.properties.single_source = output.blocking || input.single_source;
					result.properties.native_single_source =
					    output.blocking ? optional<bool>(true) : NativeSingleSourceProof(input);
					if (!output.blocking && !output.order_complete) {
						auto &order = result.properties.order;
						order.scope = input.order.scope;
						while (order.keys.size() < input.order.keys.size()) {
							work.Step();
							auto key = input.order.keys[order.keys.size()];
							auto position = inputs.FindSource(key.slot);
							if (!position.IsValid()) {
								break;
							}
							key.slot = outputs.GetTarget(position.GetIndex());
							order.keys.push_back(std::move(key));
						}
						output.order_complete = true;
					}
					if (program.groups.empty()) {
						if (input.partition_source.source.IsValid()) {
							auto &source = result.properties.partition_source;
							source.source = input.partition_source.source;
							source.columns.resize(properties.columns.size());
							while (output.column < inputs.GetColumnCount()) {
								work.Step();
								auto i = output.column++;
								source.columns[outputs.GetTarget(i)] =
								    input.partition_source.columns[inputs.GetTarget(i)];
							}
						}
						while (output.partitions.size() < request.single_value_partitions.size()) {
							work.Step();
							output.partitions.push_back(
							    inputs.GetTarget(request.single_value_partitions[output.partitions.size()]));
						}
						if (input.single_value_partitions == output.partitions) {
							result.properties.single_value_partitions = required.single_value_partitions;
						}
					}
					output.properties_complete = true;
				}
				WindowCost(expression, program, *selected[0], environment, work, output.cost, result.cost);
				auto rows = cost_context.statistics->GetCardinalityForPlan();
				work.Step();
				BindNativeParameters(result, FreezeCandidateParameters(
				                                 expression, NativePhysicalImplementation::WINDOW, {}, rows,
				                                 make_shared_ptr<const NativeWindowRecipe>(std::move(program)), false));
				return std::move(result);
			} catch (const NativeCandidateBudgetExhausted &) {
				if (resumable) {
					suspended = std::move(saved);
				}
				return nullopt;
			}
		};
		CandidateCompletion completion(std::move(candidate),
		                               statistics.GetExpressionEstimate(expression).estimated_rows);
		return CompleteCandidate(std::move(completion), NativePhysicalImplementation::WINDOW, required, environment,
		                         work, resume);
	}

	struct SampleLayout {
		SampleLayout(MemoSlotMapping outputs, MemoSlotMapping inputs)
		    : outputs(std::move(outputs)), inputs(std::move(inputs)) {
		}
		MemoSlotMapping outputs;
		MemoSlotMapping inputs;
	};

	struct SampleInputFrame {
		explicit SampleInputFrame(const CostContext &input) : input(input) {
		}
		reference<const CostContext> input;
		unique_ptr<LogicalOperator> node;
	};

	struct SampleCostProgress {
		vector<SampleInputFrame> stack;
		idx_t nodes = 0;
		optional_idx child_rows;
		optional<NativeSamplePlan> program;
		OrderSpec order;
		bool order_complete = false;
		vector<idx_t> mapping;
		idx_t mapped = 0;
		optional<NativeStatisticsView> view;
		idx_t column = 0;
	};

	// Native SAMPLE uses the selected tree's EstimateCardinality, independently of cost selectivity.
	void EstimateSampleInput(const CostContext &root, NativeCandidateWork &work, SampleCostProgress &cursor) {
		auto &stack = cursor.stack;
		if (stack.empty()) {
			stack.emplace_back(root);
		}
		while (!stack.empty()) {
			auto &frame = stack.back();
			auto &input = frame.input.get();
			if (!frame.node) {
				work.Step();
				if (stack.size() > 1000 || ++cursor.nodes > 100000) {
					throw InvalidInputException("Native sample cardinality description exceeds its limit");
				}
				const auto &recipe = Parameters(input);
				if (input.enforcer) {
					if (input.children.size() != 1 || !input.children[0] ||
					    recipe.implementation != NativePhysicalImplementation::ORDER) {
						throw InternalException("Invalid native sample cardinality enforcer");
					}
					stack.emplace_back(*input.children[0]);
					continue;
				}
				if (input.expression != recipe.expression ||
				    input.children.size() != memo.GetChildGroups(recipe.expression).size()) {
					throw InternalException("Native sample cardinality selection has a different expression or arity");
				}
				frame.node = memo.GetOperatorSnapshot(recipe.expression).CopyOperatorWithoutChildren();
			}
			if (frame.node->children.size() < input.children.size()) {
				auto &child = input.children[frame.node->children.size()];
				if (!child) {
					throw InternalException("Native sample cardinality selection has a missing child");
				}
				stack.emplace_back(*child);
				continue;
			}
			auto node = std::move(frame.node);
			stack.pop_back();
			// Order enforcers have no logical node in the cardinality description.
			while (!stack.empty() && stack.back().input.get().enforcer) {
				stack.pop_back();
			}
			if (stack.empty()) {
				cursor.child_rows = node->EstimateCardinality(context);
			} else {
				stack.back().node->children.push_back(std::move(node));
			}
		}
	}

	optional<SearchCandidate> Sample(GroupExpressionId expression, NativePhysicalImplementation implementation,
	                                 const RequiredProperties &required, const SearchEnvironment &environment,
	                                 NativeCandidateWork &work, shared_ptr<const cbo::PhysicalOperator> definition,
	                                 optional_ptr<CandidateLayout> resume) {
		if (!required.single_value_partitions.empty()) {
			return nullopt;
		}
		if (!definition || !definition->TryCast<cbo::PhysicalSample>()) {
			throw InternalException("Missing physical sample definition");
		}
		const auto &sample = *definition->TryCast<cbo::PhysicalSample>();
		if (!sample.Eligible(sample_pushdown_enabled)) {
			return nullopt;
		}
		CandidateLayout scratch;
		auto &layout = resume ? *resume : scratch;
		const auto &children = memo.GetChildGroups(expression);
		PrepareOutputLayout(expression, layout, work);
		PrepareChildRequests(children, layout, work);
		auto &request = layout.requests[0];
		sample.RequireInput(0, required, request);
		if (sample.PreservesOrder()) {
			while (request.order.keys.size() < required.order.keys.size()) {
				auto key = required.order.keys[request.order.keys.size()];
				work.Step();
				auto position = layout.outputs->FindSource(key.slot);
				if (!position.IsValid()) {
					return nullopt;
				}
				key.slot = position.GetIndex();
				request.order.keys.push_back(std::move(key));
			}
			request.order.scope = required.order.scope;
		}
		SearchCandidate candidate;
		candidate.op = std::move(definition);
		if (!candidate.op) {
			throw InternalException("Missing pipeline operator definition");
		}
		candidate.physical_operator = candidate.op->family;
		candidate.expression = expression;
		candidate.children = children;
		candidate.cost.operation = sample.pushed ? CostOperation::SAMPLE_SCAN : CostOperation::SAMPLE;
		candidate.cost.inputs = {RepresentativeRelation(children[0])};
		candidate.cost.topology = environment.topology;
		auto properties = NativeCandidateProperties(std::move(layout.columns));
		const bool serial_input = sample.SerialInput();
		candidate.child_request = [request = std::move(request), environment,
		                           serial_input](idx_t index, const OptimizationContextKey &,
		                                         const vector<shared_ptr<const CostContext>> &) {
			if (index) {
				throw InternalException("SAMPLE candidate has an invalid child index");
			}
			ChildOptimizationRequest result(request);
			if (serial_input) {
				auto serial = environment;
				serial.resources.max_threads = 1;
				result.environment = serial;
			}
			return result;
		};
		candidate.derive = [properties = std::move(properties)](const RequiredProperties &,
		                                                        const vector<reference<const DerivedProperties>> &) {
			return properties;
		};
		CandidateCompletion completion(std::move(candidate),
		                               statistics.GetExpressionEstimate(expression).estimated_rows);
		completion.sample =
		    make_shared_ptr<const SampleLayout>(std::move(*layout.outputs), std::move(*layout.child_slots));
		return CompleteCandidate(std::move(completion), implementation, required, environment, work, resume);
	}

	bool PrepareSampleCost(const NativeCandidateParameters &recipe, const SampleLayout &layout,
	                       const CostContext &owner, NativeCandidateWork &work, FinalizedCandidate &result,
	                       SampleCostProgress &cursor) {
		const auto expression = recipe.expression;
		const auto implementation = recipe.implementation;
		const bool pushed = implementation == NativePhysicalImplementation::SAMPLE_SCAN;
		const auto &context_key = owner.key;
		const auto &environment = context_key.environment;
		const auto &selected = owner.children;
		const auto &outputs = layout.outputs;
		const auto &inputs = layout.inputs;
		auto &input = selected[0]->properties;
		if (pushed && (!input.sample_scan_input ||
		               Parameters(*selected[0]).implementation != NativePhysicalImplementation::TABLE_SCAN)) {
			throw InternalException("Native sampling scan selection lost its eligible leaf");
		}
		if (!input.native_source_order || !input.native_source_batch_index) {
			throw InternalException("Native SAMPLE child has unknown source capabilities");
		}
		auto &options = *memo.GetOperatorSnapshot(expression).GetOperator().Cast<LogicalSample>().sample_options;
		if (!cursor.child_rows.IsValid()) {
			EstimateSampleInput(*selected[0], work, cursor);
		}
		if (!cursor.program) {
			const auto child_rows = cursor.child_rows.GetIndex();
			work.Step();
			const bool preserve =
			    *input.native_source_order == OrderPreservationType::FIXED_ORDER ||
			    (*input.native_source_order == OrderPreservationType::INSERTION_ORDER && preserve_insertion_order);
			auto program = CreateNativeSamplePlan(options, child_rows, preserve,
			                                      preserve && native_threads > 1 && *input.native_source_batch_index);
			if (IsAlternateNativePhysicalOperator(recipe.physical_operator)) {
				if (!preserve) {
					return false;
				}
				program.limit_mode = NativeSampleLimitMode::STREAMING_ORDERED;
			}
			program.scan_pushdown = pushed;
			cursor.program.emplace(std::move(program));
		}
		auto &program = *cursor.program;
		const bool blocking = options.method == SampleMethod::RESERVOIR_SAMPLE;
		const bool owned = blocking || program.limit_mode == NativeSampleLimitMode::BATCH;
		SetNativeSourceProperties(
		    result.properties,
		    DescribeNativeSourceCapabilities(memo.GetOperatorSnapshot(expression).GetOperator(), implementation,
		                                     {{*input.native_source_order, *input.native_source_batch_index}}, nullptr,
		                                     work, program),
		    preserve_insertion_order);
		result.properties.single_source = owned || input.single_source;
		result.properties.native_single_source = owned ? optional<bool>(true) : NativeSingleSourceProof(input);
		if (!blocking && !cursor.order_complete) {
			cursor.order.scope = input.order.scope;
			while (cursor.order.keys.size() < input.order.keys.size()) {
				work.Step();
				auto key = input.order.keys[cursor.order.keys.size()];
				auto position = inputs.FindSource(key.slot);
				if (!position.IsValid()) {
					break;
				}
				key.slot = outputs.GetTarget(position.GetIndex());
				cursor.order.keys.push_back(std::move(key));
			}
			cursor.order_complete = true;
		}
		auto &mapping = cursor.mapping;
		mapping.resize(outputs.GetColumnCount());
		for (auto &i = cursor.mapped; i < outputs.GetColumnCount(); i++) {
			work.Step();
			mapping[outputs.GetTarget(i)] = inputs.GetTarget(i);
		}
		const auto &bindings = memo.GetOriginalOutputBindings(context_key.group);
		optional<double> physical_rate;
		if (!options.is_percentage && options.method == SampleMethod::SYSTEM_SAMPLE) {
			physical_rate = MinValue(1.0, program.options->sample_rate);
		}
		auto derive_statistics = [&](const shared_ptr<const NativeStatisticsSnapshot> &source,
		                             const shared_ptr<const NativeStatisticsSnapshot> &output,
		                             shared_ptr<const NativeStatisticsSnapshot> &target) {
			if (target) {
				return;
			}
			if (!cursor.view) {
				work.Step();
				auto view = source->CopyDerivationInput(mapping, bindings, work.budget);
				view.grouping_set_rows.clear();
				auto relation =
				    RelationStatisticsHelper::ExtractSampleStats(view.relation, bindings, options, physical_rate);
				if (!relation) {
					throw InternalException("Native SAMPLE statistics lost the selected child domains");
				}
				view.relation = std::move(*relation);
				view.rows = source->rows.IsValid() ? optional_idx(view.GetEstimatedRows()) : optional_idx();
				view.source = view.rows.IsValid() ? StatisticsSource::NATIVE_ESTIMATE : StatisticsSource::UNKNOWN;
				cursor.view.emplace(std::move(view));
			}
			auto &view = *cursor.view;
			for (auto &i = cursor.column; i < view.columns.size(); i++) {
				work.Step();
				const auto &domain = view.relation.columns[i].current_domain;
				view.columns[i].distinct_count = domain.source == DistinctCountSource::CARDINALITY
				                                     ? optional_idx()
				                                     : optional_idx(domain.distinct_count.GetIndex());
			}
			target = make_shared_ptr<const NativeStatisticsSnapshot>(context_key.statistics, context_key.group, view,
			                                                         work.budget, output->group_version,
			                                                         output->dependencies);
			cursor.view.reset();
			cursor.column = 0;
		};
		if (!result.statistics) {
			result.statistics.emplace();
		}
		auto &pair = *result.statistics;
		derive_statistics(selected[0]->baseline_statistics, owner.baseline_statistics, pair.baseline);
		if (selected[0]->statistics == selected[0]->baseline_statistics &&
		    owner.statistics == owner.baseline_statistics) {
			pair.current = pair.baseline;
		} else {
			derive_statistics(selected[0]->statistics, owner.statistics, pair.current);
		}
		result.properties.order = std::move(cursor.order);
		const auto max_rows = selected[0]->statistics->max_cardinality;
		auto &cost = result.cost;
		cost.output = CostRelation::FromSingleHostStatistics(*pair.current);
		const auto local_rows = cost.output.local_rows;
		cost.output.has_unknown_rows = cost.output.has_unknown_rows || selected[0]->cost.statistics_unknown;
		cost.parallel = !blocking && ((options.is_percentage && (pushed || !options.repeatable)) ||
		                              (pushed && (program.limit_mode == NativeSampleLimitMode::BATCH ||
		                                          program.limit_mode == NativeSampleLimitMode::STREAMING_PARALLEL)));
		cost.threads = cost.parallel ? MinValue(native_threads, MinValue(environment.resources.max_threads,
		                                                                 environment.topology.workers_per_host))
		                             : 1;
		cost.sample_blocking = blocking || program.limit_mode == NativeSampleLimitMode::BATCH;
		const auto memory = DescribeNativeSampleMemory(program, cost.inputs[0].local_rows, cost.inputs[0].width_bytes,
		                                               inputs.GetColumnCount(), native_threads,
		                                               max_rows.IsValid() && max_rows.GetIndex() == 0);
		cost.fixed_memory_bytes = memory.initial_bytes;
		cost.sample_memory_bytes = memory.peak_bytes;
		cost.variable_state = true;
		cost.extra_cpu_work = options.method == SampleMethod::SYSTEM_SAMPLE && options.is_percentage
		                          ? std::ceil(cost.inputs[0].local_rows / double(STANDARD_VECTOR_SIZE))
		                          : cost.inputs[0].local_rows;
		if (pushed) {
			cost.extra_cpu_work = 0;
		}
		if (blocking) {
			cost.extra_cpu_work =
			    NativeCandidateAdd(cost.extra_cpu_work, local_rows * (1 + std::log2(MaxValue(2.0, local_rows))));
		}
		return true;
	}

	struct CTESafetyFrame {
		enum class Role : uint8_t { PRODUCER, INPUT, QUERY };
		CTESafetyFrame(const CostContext &plan, Role role) : plan(plan), role(role) {
		}
		reference<const CostContext> plan;
		Role role;
		bool entered = false;
		bool checked = false;
		idx_t child = 0;
	};

	struct CTEColumnFrame {
		explicit CTEColumnFrame(const CostContext &plan) : plan(plan) {
		}
		reference<const CostContext> plan;
		bool entered = false;
		optional<MemoSlotMapping> outputs;
		optional<MemoSlotMapping> inputs;
		column_binding_map_t<optional_idx> bindings;
		idx_t child = 0;
		idx_t column = 0;
	};

	struct CTERequestProgress {
		CostContextId id;
		optional_ptr<SearchBudget> budget;
		idx_t version = 0;
		GroupExpressionId physical;
		GroupExpressionId expression;
		vector<shared_ptr<const CostContext>> children;
		vector<CTESafetyFrame> safety;
		reference_set_t<const CostContext> safe_producers;
		idx_t root = 0;
		vector<CTEColumnFrame> path;
		idx_t nodes = 0;
		Memo::SlotMappingProgress walk;
		//! Completed child slots are consumed by the parent before advancing to the next child.
		optional<vector<optional_idx>> columns;
		optional<MemoSlotMapping> output;
		optional<MemoSlotMapping> remap;
		optional<RequiredProperties> required;
		idx_t column = 0;
		idx_t distribution = 0;
		idx_t partition = 0;
		idx_t order = 0;
		OrderSpec requested;
	};
	unique_ptr<CTERequestProgress> cte_request;

	bool CTEReorderSafe(CTERequestProgress &cursor, NativeCandidateWork &work) {
		using Role = CTESafetyFrame::Role;
		auto &stack = cursor.safety;
		while (!stack.empty()) {
			auto &frame = stack.back();
			auto &plan = frame.plan.get();
			if (!frame.entered) {
				work.Step();
				if (stack.size() > 1000 || ++cursor.nodes > 100000) {
					throw InvalidInputException("Native CTE requirement graph exceeds its limit");
				}
				frame.entered = true;
			}
			if (!frame.checked) {
				const auto &snapshot = memo.GetOperatorSnapshot(plan.expression);
				const auto &op = snapshot.GetOperator();
				if (op.HasLocalSideEffects() ||
				    (op.type == LogicalOperatorType::LOGICAL_GET &&
				     op.Cast<LogicalGet>().function.stability == FunctionStability::VOLATILE)) {
					return false;
				}
				if (frame.role == Role::QUERY &&
				    (op.type == LogicalOperatorType::LOGICAL_LIMIT || op.type == LogicalOperatorType::LOGICAL_TOP_N ||
				     op.type == LogicalOperatorType::LOGICAL_SAMPLE || op.type == LogicalOperatorType::LOGICAL_WINDOW ||
				     op.type == LogicalOperatorType::LOGICAL_TOP_KEY_FILTER ||
				     op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY)) {
					return false;
				}
				const auto &scalar = snapshot.GetScalarProperties([&]() { work.Step(); });
				if (!scalar.supported_bindings || !scalar.can_push_order) {
					return false;
				}
				frame.checked = true;
				if (op.type == LogicalOperatorType::LOGICAL_CTE_REF) {
					auto input = CTEBinding(plan);
					if (!input) {
						return false;
					}
					if (!cursor.safe_producers.count(*input->producer)) {
						stack.emplace_back(*input->producer, Role::PRODUCER);
					}
					continue;
				}
			}
			if (frame.child == plan.children.size()) {
				// Only completed producers can be reused. Query paths have stricter order barriers.
				if (frame.role == Role::PRODUCER) {
					cursor.safe_producers.insert(plan);
				}
				stack.pop_back();
				continue;
			}
			auto &child = plan.children[frame.child++];
			if (!child) {
				return false;
			}
			const auto role = frame.role == Role::QUERY ? Role::QUERY : Role::INPUT;
			stack.emplace_back(*child, role);
		}
		return true;
	}

	void CTEOutputColumns(TableIndex cte, NativeCandidateWork &work, CTERequestProgress &cursor) {
		auto &path = cursor.path;
		while (!path.empty()) {
			auto &frame = path.back();
			auto &plan = frame.plan.get();
			if (!frame.entered) {
				work.Step();
				if (path.size() > 1000 || ++cursor.nodes > 100000) {
					throw InvalidInputException("Native CTE column mapping exceeds its limit");
				}
				frame.entered = true;
			}
			if (plan.enforcer) {
				if (plan.children.size() != 1 || plan.children[0]->key.group != plan.key.group) {
					throw InternalException("Native CTE order mapping has an invalid enforcer");
				}
				if (!cursor.columns) {
					path.emplace_back(*plan.children[0]);
				} else {
					path.pop_back();
				}
				continue;
			}
			auto &snapshot = memo.GetOperatorSnapshot(plan.expression);
			auto &op = snapshot.GetOperator();
			if (!frame.outputs) {
				frame.outputs = Slots(memo.GetExpressionGroup(plan.expression), plan.key.group, work, cursor.walk);
			}
			auto &outputs = *frame.outputs;
			const bool ref = op.type == LogicalOperatorType::LOGICAL_CTE_REF;
			if (!ref && memo.GetChildGroups(plan.expression).size() != plan.children.size()) {
				throw InternalException("Native CTE order mapping has an invalid child graph");
			}
			if (!ref && frame.child < plan.children.size()) {
				auto &groups = memo.GetChildGroups(plan.expression);
				auto &child = *plan.children[frame.child];
				if (!cursor.columns) {
					path.emplace_back(child);
					continue;
				}
				if (!frame.inputs) {
					frame.inputs = Slots(groups[frame.child], child.key.group, work, cursor.walk);
				}
				auto &bindings = snapshot.GetChildOutputBindings()[frame.child];
				for (auto &j = frame.column; j < bindings.size(); j++) {
					work.Step();
					auto value = (*cursor.columns)[frame.inputs->GetTarget(j)];
					auto inserted = frame.bindings.emplace(bindings[j], value);
					auto &previous = inserted.first->second;
					if (!inserted.second && (previous.IsValid() != value.IsValid() ||
					                         (previous.IsValid() && previous.GetIndex() != value.GetIndex()))) {
						previous = optional_idx();
					}
				}
				cursor.columns.reset();
				frame.inputs.reset();
				frame.column = 0;
				frame.child++;
				continue;
			}
			if (!cursor.columns) {
				cursor.columns.emplace(outputs.GetColumnCount());
			}
			if (!ref || op.Cast<LogicalCTERef>().cte_index == cte) {
				for (auto &i = frame.column; i < outputs.GetColumnCount(); i++) {
					work.Step();
					if (ref) {
						(*cursor.columns)[outputs.GetTarget(i)] = i;
						continue;
					}
					auto binding = snapshot.GetOutputBindings()[i];
					if (op.type == LogicalOperatorType::LOGICAL_PROJECTION) {
						auto &expression = *op.expressions[i];
						if (expression.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
						    expression.Cast<BoundColumnRefExpression>().Depth()) {
							continue;
						}
						binding = expression.Cast<BoundColumnRefExpression>().Binding();
					}
					auto found = frame.bindings.find(binding);
					if (found != frame.bindings.end()) {
						(*cursor.columns)[outputs.GetTarget(i)] = found->second;
					}
				}
			}
			path.pop_back();
		}
	}

	optional<RequiredProperties> CTEProducerRequest(const CostContext &selected, NativeCandidateWork &work,
	                                                CTERequestProgress &cursor) {
		if (cursor.children.empty()) {
			work.Step();
			if (selected.children.size() != 2 || !selected.IsExecutable()) {
				throw InternalException("Native CTE reoptimization requires a complete selected sequence");
			}
			if (selected.children[1]->properties.order.keys.empty()) {
				return nullopt;
			}
			cursor.children = selected.children;
		}
		auto &producer = *selected.children[0];
		auto &query = *selected.children[1];
		while (cursor.root < cursor.children.size()) {
			if (cursor.safety.empty()) {
				cursor.safety.emplace_back(*cursor.children[cursor.root], cursor.root == 1
				                                                              ? CTESafetyFrame::Role::QUERY
				                                                              : CTESafetyFrame::Role::PRODUCER);
			}
			if (!CTEReorderSafe(cursor, work)) {
				return nullopt;
			}
			cursor.root++;
		}
		if (cursor.path.empty() && !cursor.columns) {
			cursor.nodes = 0;
			cursor.path.emplace_back(query);
		}
		if (!cursor.path.empty()) {
			auto &op = memo.GetOperatorSnapshot(selected.expression).GetOperator().Cast<LogicalMaterializedCTE>();
			CTEOutputColumns(op.table_index, work, cursor);
		}
		auto physical_child = memo.GetChildGroups(selected.physical_expression)[0];
		if (!cursor.output) {
			auto declared = memo.GetChildGroups(selected.expression)[0];
			cursor.output = Slots(declared, physical_child, work, cursor.walk);
		}
		if (!cursor.remap) {
			cursor.remap = Slots(producer.key.group, physical_child, work, cursor.walk);
			cursor.required = producer.key.required;
			cursor.requested.scope = query.properties.order.scope;
		}
		auto &required = *cursor.required;
		auto &remap = *cursor.remap;
		for (auto &i = cursor.column; i < required.columns.size(); i++) {
			work.Step();
			auto &slot = required.columns[i].slot;
			slot = remap.GetTarget(slot);
		}
		for (auto &i = cursor.distribution; i < required.distribution.keys.size(); i++) {
			work.Step();
			auto &key = required.distribution.keys[i];
			key = remap.GetTarget(key);
		}
		for (auto &i = cursor.partition; i < required.single_value_partitions.size(); i++) {
			work.Step();
			auto &key = required.single_value_partitions[i];
			key = remap.GetTarget(key);
		}
		for (auto &i = cursor.order; i < required.order.keys.size(); i++) {
			work.Step();
			auto &slot = required.order.keys[i].slot;
			slot = remap.GetTarget(slot);
		}
		auto &keys = cursor.requested.keys;
		auto &columns = *cursor.columns;
		while (keys.size() < query.properties.order.keys.size()) {
			work.Step();
			auto key = query.properties.order.keys[keys.size()];
			if (key.slot >= columns.size() || !columns[key.slot].IsValid()) {
				break;
			}
			auto source = columns[key.slot].GetIndex();
			if (source >= cursor.output->GetColumnCount()) {
				throw InternalException("Native CTE order mapping changes producer arity");
			}
			key.slot = cursor.output->GetTarget(source);
			keys.push_back(std::move(key));
		}
		if (keys.empty() || cursor.requested == required.order) {
			return nullopt;
		}
		required.order = std::move(cursor.requested);
		return std::move(required);
	}

	NativePhysicalSourceCapabilities CTESourceCapabilities(const NativePhysicalSourceCapabilities &producer,
	                                                       CTEExecutionPolicy policy) const {
		const bool preserve =
		    producer.source_order == OrderPreservationType::FIXED_ORDER ||
		    (producer.source_order == OrderPreservationType::INSERTION_ORDER && preserve_insertion_order);
		return {preserve ? producer.source_order : OrderPreservationType::NO_ORDER,
		        policy == CTEExecutionPolicy::MATERIALIZE ||
		            (preserve && native_threads > 1 && producer.supports_batch_index)};
	}

	optional_ptr<const CTEPlanInput> CTEBinding(const CostContext &consumer) {
		auto &ref = memo.GetOperatorSnapshot(consumer.expression).GetOperator().Cast<LogicalCTERef>();
		optional_ptr<const CTEPlanInput> result;
		for (auto &input : consumer.key.inputs.cte_plans) {
			if (input.cte != ref.cte_index) {
				continue;
			}
			if (result || !input.producer || !input.producer->IsExecutable() ||
			    input.producer->key.stage != consumer.key.stage ||
			    input.producer->key.implementations != GetVersion() ||
			    !(input.producer->key.statistics == statistics.GetVersion()) ||
			    memo.ResolveGroup(statistics.GetCTEProducerGroup(consumer.expression)) != input.producer->key.group) {
				throw InvalidInputException("Native CTE physical input does not match its producer");
			}
			result = input;
		}
		return result;
	}

	struct CTEOrderProgress {
		Memo::SlotMappingProgress walk;
		optional<MemoSlotMapping> input;
		optional<MemoSlotMapping> output;
		vector<CTEPlanInput> bindings;
	};

	void DeriveCTEProperties(const CostContext &consumer, DerivedProperties &properties, NativeCandidateWork &work,
	                         CTEOrderProgress &cursor) {
		auto cte = CTEBinding(consumer);
		if (!cte) {
			return;
		}
		if (statistics.IsRecursiveCTEReference(consumer.expression)) {
			SetNativeSourceProperties(properties, {OrderPreservationType::INSERTION_ORDER, false},
			                          preserve_insertion_order);
			return;
		}
		auto &producer = *cte->producer;
		auto sources = NativeChildSourceCapabilities({producer.properties});
		if (!sources) {
			return;
		}
		auto caps = CTESourceCapabilities((*sources)[0], cte->execution_policy);
		SetNativeSourceProperties(properties, caps, preserve_insertion_order);
		if (caps.source_order == OrderPreservationType::NO_ORDER) {
			return;
		}
		if (!cursor.input) {
			auto input = statistics.GetCTEProducerGroup(consumer.expression);
			cursor.input = Slots(producer.key.group, input, work, cursor.walk);
		}
		if (!cursor.output) {
			cursor.output = Slots(memo.GetExpressionGroup(consumer.expression), consumer.key.group, work, cursor.walk);
		}
		if (cursor.input->GetColumnCount() != cursor.output->GetColumnCount()) {
			throw InvalidInputException("Native CTE physical input changes its producer layout");
		}
		const auto &order = producer.properties.order;
		properties.order.scope = order.scope;
		auto &keys = properties.order.keys;
		while (keys.size() < order.keys.size()) {
			work.Step();
			auto key = order.keys[keys.size()];
			if (key.slot >= cursor.input->GetColumnCount()) {
				throw InvalidInputException("Native CTE producer order has an invalid output slot");
			}
			key.slot = cursor.output->GetTarget(cursor.input->GetTarget(key.slot));
			keys.push_back(std::move(key));
		}
	}

	struct SelectedInputLayout {
		const vector<idx_t> &positions;
		MemoSlotMapping mapping;

		idx_t GetColumnCount() const {
			return mapping.GetColumnCount();
		}

		idx_t GetPosition(idx_t slot) const {
			if (slot >= GetColumnCount()) {
				throw InternalException("Selected native input slot is outside its layout");
			}
			return positions.at(mapping.GetTarget(slot));
		}
	};

	struct SelectedLayoutProgress {
		shared_ptr<const CostContext> owner;
		idx_t depth = 0;
		bool entered = false;
		Memo::SlotMappingProgress walk;
		optional<MemoSlotMapping> mapping;
		unique_ptr<SelectedLayout> pending;
		unique_ptr<SelectedLayoutProgress> first;
		unique_ptr<SelectedLayoutProgress> second;
		optional<SelectedInputLayout> result;
		idx_t position = 0;
		struct TableInputs {
			unordered_map<idx_t, vector<idx_t>> positions;
			unordered_map<idx_t, idx_t> used;
			vector<idx_t> remapped;
			idx_t next = 0;
		};
		unique_ptr<TableInputs> table;
	};

	const SelectedInputLayout &GetSelectedChildLayout(const CostContext &owner, idx_t child_index,
	                                                  NativeCandidateWork &work, idx_t depth,
	                                                  unique_ptr<SelectedLayoutProgress> &progress) {
		if (!progress) {
			work.Step();
			auto &groups = memo.GetChildGroups(owner.expression);
			if (owner.children.size() != groups.size() || child_index >= groups.size()) {
				throw InternalException("Invalid selected native layout graph");
			}
			auto &child = owner.children[child_index];
			if (!child || child->key.group != memo.ResolveGroup(groups[child_index])) {
				throw InternalException("Selected native layout has a foreign child");
			}
			progress = make_uniq<SelectedLayoutProgress>();
			progress->owner = child;
			progress->depth = depth + 1;
		}
		if (!progress->result) {
			auto &layout = GetSelectedLayout(*progress, work);
			auto group = memo.GetChildGroups(owner.expression)[child_index];
			auto mapping = Slots(group, progress->owner->key.group, work, progress->walk);
			if (layout.size() != mapping.GetColumnCount()) {
				throw InternalException("Selected native child layout arity changed");
			}
			progress->result.emplace(SelectedInputLayout {layout, std::move(mapping)});
		}
		return *progress->result;
	}

	void MapSelectedOutputPositions(const CostContext &owner, vector<idx_t> &positions, NativeCandidateWork &work,
	                                SelectedLayoutProgress &cursor) {
		auto &op = memo.GetOperatorSnapshot(owner.expression).GetOperator();
		switch (op.type) {
		case LogicalOperatorType::LOGICAL_LIMIT:
		case LogicalOperatorType::LOGICAL_TOP_N:
		case LogicalOperatorType::LOGICAL_TOP_KEY_FILTER:
		case LogicalOperatorType::LOGICAL_SAMPLE:
		case LogicalOperatorType::LOGICAL_UNNEST:
		case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE:
		case LogicalOperatorType::LOGICAL_POSITIONAL_JOIN:
		case LogicalOperatorType::LOGICAL_CROSS_PRODUCT: {
			const idx_t first_child = op.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE ? 1 : 0;
			auto &first = GetSelectedChildLayout(owner, first_child, work, cursor.depth, cursor.first);
			const auto first_count = first.GetColumnCount();
			optional_ptr<const SelectedInputLayout> second;
			if (op.type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT ||
			    op.type == LogicalOperatorType::LOGICAL_POSITIONAL_JOIN) {
				second = GetSelectedChildLayout(owner, 1, work, cursor.depth, cursor.second);
			}
			for (auto &i = cursor.position; i < positions.size(); i++) {
				auto &slot = positions[i];
				work.Step();
				if (slot < first_count) {
					slot = first.GetPosition(slot);
				} else if (second && second->GetColumnCount()) {
					slot = first_count + second->GetPosition(slot - first_count);
				}
			}
			break;
		}
		case LogicalOperatorType::LOGICAL_GET: {
			auto &projected = op.Cast<LogicalGet>().projected_input;
			if (projected.empty()) {
				break;
			}
			auto &child = GetSelectedChildLayout(owner, 0, work, cursor.depth, cursor.first);
			if (!cursor.table) {
				cursor.table = make_uniq<SelectedLayoutProgress::TableInputs>();
			}
			auto &projected_positions = cursor.table->positions;
			for (auto &i = cursor.table->next; i < projected.size(); i++) {
				work.Step();
				projected_positions[projected[i]].push_back(i);
			}
			auto &remapped = cursor.table->remapped;
			auto &used = cursor.table->used;
			while (remapped.size() < projected.size()) {
				work.Step();
				auto input = projected[remapped.size()];
				auto actual = child.GetPosition(input);
				auto found = projected_positions.find(actual);
				auto occurrence = used[actual]++;
				if (found == projected_positions.end() || occurrence >= found->second.size()) {
					throw InternalException("Selected native table function lost a projected input binding");
				}
				remapped.push_back(found->second[occurrence]);
			}
			const auto offset = op.types.size() - projected.size();
			for (auto &i = cursor.position; i < positions.size(); i++) {
				auto &slot = positions[i];
				work.Step();
				if (slot >= offset) {
					slot = offset + remapped.at(slot - offset);
				}
			}
			break;
		}
		// Extraction rebinds projection maps and restores positional Window/SetOp inputs.
		case LogicalOperatorType::LOGICAL_FILTER:
		case LogicalOperatorType::LOGICAL_ORDER_BY:
		case LogicalOperatorType::LOGICAL_ANY_JOIN:
		case LogicalOperatorType::LOGICAL_RECURSIVE_CTE:
		case LogicalOperatorType::LOGICAL_DELIM_GET:
		case LogicalOperatorType::LOGICAL_DELIM_JOIN:
		case LogicalOperatorType::LOGICAL_ASOF_JOIN:
		case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
		case LogicalOperatorType::LOGICAL_WINDOW:
		case LogicalOperatorType::LOGICAL_UNION:
		case LogicalOperatorType::LOGICAL_EXCEPT:
		case LogicalOperatorType::LOGICAL_INTERSECT:
		case LogicalOperatorType::LOGICAL_PROJECTION:
		case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
		case LogicalOperatorType::LOGICAL_CTE_REF:
		case LogicalOperatorType::LOGICAL_EXPRESSION_GET:
		case LogicalOperatorType::LOGICAL_SECURE_VIEW:
		case LogicalOperatorType::LOGICAL_PIVOT:
		case LogicalOperatorType::LOGICAL_CHUNK_GET:
		case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
		case LogicalOperatorType::LOGICAL_EMPTY_RESULT:
			break;
		default:
			throw InternalException("Missing native selected layout for %s", op.GetName());
		}
	}

	const vector<idx_t> &GetSelectedLayout(SelectedLayoutProgress &cursor, NativeCandidateWork &work) {
		auto &owner = cursor.owner;
		while (!cursor.entered) {
			work.Step();
			if (cursor.depth >= 1000) {
				throw InvalidInputException("Selected native layout depth limit exceeded");
			}
			if (!owner->enforcer) {
				cursor.entered = true;
				break;
			}
			if (owner->children.size() != 1 || !owner->children[0] ||
			    owner->key.group != owner->children[0]->key.group) {
				throw InternalException("Selected native layout has an invalid enforcer");
			}
			owner = owner->children[0];
			cursor.depth++;
		}
		auto found = selected_layouts.find(*owner);
		if (found != selected_layouts.end()) {
			return found->second->positions;
		}
		if (!cursor.mapping) {
			cursor.mapping = Slots(owner->key.group, memo.GetExpressionGroup(owner->expression), work, cursor.walk);
			cursor.pending = make_uniq<SelectedLayout>();
			cursor.pending->owner = owner;
			cursor.pending->positions.reserve(cursor.mapping->GetColumnCount());
		}
		auto &positions = cursor.pending->positions;
		while (positions.size() < cursor.mapping->GetColumnCount()) {
			work.Step();
			positions.push_back(cursor.mapping->GetTarget(positions.size()));
		}
		MapSelectedOutputPositions(*owner, positions, work, cursor);
		auto inserted = selected_layouts.emplace(*owner, std::move(cursor.pending));
		return inserted.first->second->positions;
	}

	struct ProjectionLayoutProgress {
		unique_ptr<SelectedLayoutProgress> child;
		column_binding_map_t<idx_t> slots;
		idx_t binding = 0;
		idx_t column = 0;
		optional<bool> omitted;
	};

	bool OmitsSelectedProjection(const CostContext &owner, NativeCandidateWork &work,
	                             ProjectionLayoutProgress &cursor) {
		if (cursor.omitted) {
			return *cursor.omitted;
		}
		auto &snapshot = memo.GetOperatorSnapshot(owner.expression);
		auto &projection = snapshot.GetOperator().Cast<LogicalProjection>();
		auto &bindings = snapshot.GetChildOutputBindings()[0];
		auto &types = snapshot.GetChildOutputTypes()[0];
		if (projection.types.size() != bindings.size()) {
			return false;
		}
		auto &layout = GetSelectedChildLayout(owner, 0, work, 0, cursor.child);
		auto &slots = cursor.slots;
		for (auto &i = cursor.binding; i < bindings.size(); i++) {
			work.Step();
			auto inserted = slots.emplace(bindings[i], i);
			if (!inserted.second && layout.GetPosition(inserted.first->second) != layout.GetPosition(i)) {
				throw InternalException("Ambiguous native projection input binding");
			}
		}
		cursor.omitted = CanOmitNativeProjection(
		    projection.types, layout.GetColumnCount(),
		    [&](idx_t i) -> optional_ptr<const LogicalType> {
			    work.Step();
			    auto &reference = projection.expressions[i]->Cast<BoundColumnRefExpression>();
			    auto found = slots.find(reference.Binding());
			    if (reference.Depth() || found == slots.end() || reference.GetReturnType() != types[found->second]) {
				    throw InternalException("Invalid native projection input binding");
			    }
			    return layout.GetPosition(found->second) == i ? optional_ptr<const LogicalType>(types[found->second])
			                                                  : nullptr;
		    },
		    cursor.column);
		return *cursor.omitted;
	}

	struct CTEDeliveryProgress {
		using Mode = PipelineBroadcastExchangeConsumerMode;
		struct Branch {
			reference<const CostContext> node;
			Mode mode;
			bool waits_for_build;
			double prefix = 0;
			idx_t next_child = 0;
			optional_idx references_before = optional_idx();
			optional_ptr<const CostContext> nested_producer = nullptr;
			bool grouped_input = false;
		};

		vector<Branch> pending;
		PipelineBroadcastExchangeConsumerSummary consumers;
		double prefix_rows = 0;
		double gated_prefix_rows = 0;
		idx_t gated_readers = 0;
		idx_t grouped_readers = 0;
		reference_set_t<const CostContext> independent_producers;
		idx_t cte_references = 0;
		bool exhaustive_reader = false;
		bool blocking_sort = false;
		bool started = false;
	};

	PipelineBroadcastExchangeConsumerSummary EstimateCTEDelivery(const CostContext &owner, TableIndex cte,
	                                                             NativeCandidateWork &work,
	                                                             CTEDeliveryProgress &cursor) {
		using Mode = CTEDeliveryProgress::Mode;
		if (!cursor.started) {
			cursor.pending.push_back({*owner.children[1], Mode::UNRESOLVED, false});
			cursor.started = true;
		}
		while (!cursor.pending.empty()) {
			work.Step();
			const auto &node = cursor.pending.back().node.get();
			auto mode = cursor.pending.back().mode;
			const auto &branch = cursor.pending.back();
			const bool depends =
			    branch.references_before.IsValid() && cursor.cte_references != branch.references_before.GetIndex();
			const bool waits_for_build = branch.waits_for_build || (!branch.nested_producer && depends);
			auto prefix = cursor.pending.back().prefix;
			const auto grouped_input = branch.grouped_input;
			const auto next = cursor.pending.back().next_child;
			if (!node.native_parameters ||
			    (node.enforcer && node.native_parameters->implementation != NativePhysicalImplementation::ORDER)) {
				return {};
			}
			const auto &parameters = *node.native_parameters;
			const auto implementation = parameters.implementation;
			const bool aggregate = implementation == NativePhysicalImplementation::HASH_AGGREGATE ||
			                       implementation == NativePhysicalImplementation::PERFECT_HASH_AGGREGATE ||
			                       implementation == NativePhysicalImplementation::UNGROUPED_AGGREGATE;
			if (aggregate || (mode == Mode::DIRECT && implementation == NativePhysicalImplementation::PROJECTION)) {
				// Both explicit projections and the projection extracted below an aggregate must be parallel.
				const auto &snapshot = memo.GetOperatorSnapshot(node.expression);
				if (snapshot.GetScalarProperties([&]() { work.Step(); }).requires_ordered_execution) {
					return {};
				}
			}
			// A nested body follows its producer. Publish independence only after the whole producer was visited.
			if (branch.nested_producer && !depends) {
				cursor.independent_producers.insert(*branch.nested_producer);
			}
			cursor.pending.pop_back();
			switch (implementation) {
			case NativePhysicalImplementation::TABLE_SCAN:
			case NativePhysicalImplementation::STAGED_TABLE_SCAN:
			case NativePhysicalImplementation::LOOKUP_TABLE_SCAN:
			case NativePhysicalImplementation::DUMMY_SCAN:
				if (!node.children.empty()) {
					return {};
				}
				continue;
			case NativePhysicalImplementation::COLUMN_DATA_SCAN: {
				const auto &op = memo.GetOperatorSnapshot(node.expression).GetOperator();
				if (op.type != LogicalOperatorType::LOGICAL_CTE_REF) {
					return {};
				}
				const auto binding = CTEBinding(node);
				if (binding && binding->cte != cte) {
					// Only a dependency propagates across exchanges. The sibling owns its reader and prefix.
					if (!cursor.independent_producers.count(*binding->producer)) {
						cursor.cte_references++;
					}
					continue;
				}
				cursor.cte_references++;
				if (!binding || binding->producer != owner.children[0] ||
				    binding->execution_policy != CTEExecutionPolicy::ADAPTIVE) {
					return {};
				}
				auto &consumers = cursor.consumers;
				if (mode == Mode::DIRECT) {
					consumers.direct++;
					cursor.grouped_readers += idx_t(grouped_input);
				} else if (mode == Mode::BUFFERED) {
					auto &longest = waits_for_build ? cursor.gated_prefix_rows : cursor.prefix_rows;
					longest = MaxValue(longest, prefix);
					consumers.buffered++;
					cursor.gated_readers += idx_t(waits_for_build);
				} else {
					consumers.materialized++;
					cursor.exhaustive_reader = !waits_for_build;
				}
				continue;
			}
			case NativePhysicalImplementation::HASH_AGGREGATE:
			case NativePhysicalImplementation::PERFECT_HASH_AGGREGATE:
			case NativePhysicalImplementation::UNGROUPED_AGGREGATE: {
				const auto &recipe = parameters.AggregateProgram().expressions;
				// A limit above this sink bounds output groups, not the input of its own pipeline.
				if (!recipe || (implementation == NativePhysicalImplementation::UNGROUPED_AGGREGATE &&
				                recipe->IsOrderDependent())) {
					return {};
				}
				mode = Mode::DIRECT;
				prefix = 0;
				break;
			}
			case NativePhysicalImplementation::ORDER:
				// A blocking sort consumes its entire input and does not accept direct external pushes.
				if (node.input.operation == CostOperation::SORT) {
					cursor.blocking_sort = true;
					mode = Mode::UNRESOLVED;
					prefix = 0;
				}
				break;
			case NativePhysicalImplementation::STREAMING_LIMIT: {
				const auto &limit = memo.GetOperatorSnapshot(node.expression).GetOperator().Cast<LogicalLimit>();
				if (mode != Mode::UNRESOLVED || limit.limit_val.Type() != LimitNodeType::CONSTANT_VALUE ||
				    !limit.limit_val.GetConstantValue() ||
				    (limit.offset_val.Type() != LimitNodeType::UNSET &&
				     limit.offset_val.Type() != LimitNodeType::CONSTANT_VALUE)) {
					return {};
				}
				const auto offset = limit.offset_val.Type() == LimitNodeType::CONSTANT_VALUE
				                        ? double(limit.offset_val.GetConstantValue())
				                        : 0;
				prefix = NativeCandidateAdd(double(limit.limit_val.GetConstantValue()), offset);
				mode = Mode::BUFFERED;
				break;
			}
			case NativePhysicalImplementation::MATERIALIZED_CTE:
				if (mode != Mode::UNRESOLVED || node.children.size() != 2) {
					return {};
				}
				// The nested producer starts its own pipeline. Only its body inherits the parent build dependency.
				cursor.pending.push_back(
				    {*node.children[1], mode, waits_for_build, 0, 0, cursor.cte_references, *node.children[0]});
				cursor.pending.push_back({*node.children[0], Mode::UNRESOLVED, false});
				continue;
			case NativePhysicalImplementation::UNION_ALL:
				if (mode != Mode::UNRESOLVED || node.children.size() < 2) {
					return {};
				}
				// Union siblings inherit the same dependency. Keep wide fanouts interruptible.
				if (next + 2 < node.children.size()) {
					cursor.pending.push_back({node, mode, waits_for_build, 0, next + 1});
				} else {
					cursor.pending.push_back({*node.children[next + 1], mode, waits_for_build});
				}
				cursor.pending.push_back({*node.children[next], mode, waits_for_build});
				continue;
			case NativePhysicalImplementation::HASH_JOIN:
			case NativePhysicalImplementation::PIECEWISE_MERGE_JOIN:
			case NativePhysicalImplementation::BLOCKWISE_NL_JOIN:
			case NativePhysicalImplementation::NESTED_LOOP_JOIN:
			case NativePhysicalImplementation::POSITIONAL_JOIN:
			case NativePhysicalImplementation::CROSS_PRODUCT:
				if (mode != Mode::UNRESOLVED || node.children.size() != 2) {
					return {};
				}
				// Visit the build first to distinguish independent inputs from possible exchange dependencies.
				cursor.pending.push_back({*node.children[0], mode, waits_for_build, 0, 0, cursor.cte_references});
				cursor.pending.push_back({*node.children[1], mode, false});
				continue;
			case NativePhysicalImplementation::PROJECTION:
				break;
			case NativePhysicalImplementation::FILTER:
				if (mode == Mode::BUFFERED) {
					return {};
				}
				break;
			default:
				return {};
			}
			if (node.children.size() != 1) {
				return {};
			}
			cursor.pending.push_back({*node.children[0], mode, waits_for_build, prefix});
			// Grouping creates a fresh sink pipeline. Require the scan immediately below it.
			cursor.pending.back().grouped_input =
			    aggregate && implementation != NativePhysicalImplementation::UNGROUPED_AGGREGATE;
		}
		auto consumers = cursor.consumers;
		// Multiple readers behind blocking sorts need the complete pipeline dependency graph.
		if (cursor.blocking_sort && consumers.materialized + consumers.ExchangeConsumerCount() != 1) {
			return {};
		}
		// PhysicalCTE buffers a sole reader even without a stopping limit.
		if (cursor.exhaustive_reader && consumers.materialized == 1 && !consumers.ExchangeConsumerCount()) {
			consumers.materialized = 0;
			consumers.buffered = 1;
			cursor.prefix_rows = owner.children[0]->input.output.local_rows;
		}
		if (consumers.direct) {
			// Direct pushes keep the producer live even when buffered readers cannot start yet.
			cursor.prefix_rows = MaxValue(cursor.prefix_rows, cursor.gated_prefix_rows);
		} else {
			consumers.buffered -= cursor.gated_readers;
			consumers.materialized += cursor.gated_readers;
		}
		return consumers;
	}

	struct ColumnDataProgress {
		vector<LogicalType> types;
		optional<CostColumnDataBlock> block;
		optional<NativeStatisticsColumns> columns;
		Memo::SlotMappingProgress mapping;
		optional_ptr<const CostContext> scan;
		optional<bool> use_totals;
		idx_t slot = 0;
		bool descriptor = false;
		idx_t heap_length = 0;
		idx_t remaining = 0;
	};

	bool PreservesScanPopulation(const CostContext &producer, NativeCandidateWork &work,
	                             optional_ptr<const CostContext> &current) {
		if (!current) {
			current = producer;
		}
		while (current->native_parameters) {
			work.Step();
			const auto &node = *current;
			const auto &parameters = *node.native_parameters;
			if (parameters.implementation == NativePhysicalImplementation::TABLE_SCAN && node.children.empty()) {
				auto &get = memo.GetOperatorSnapshot(parameters.expression).GetOperator().Cast<LogicalGet>();
				return !get.table_filters.HasFilters() && !get.dynamic_filters && !get.extra_info.sample_options;
			}
			if (parameters.implementation != NativePhysicalImplementation::PROJECTION || node.children.size() != 1) {
				break;
			}
			current = *node.children[0];
		}
		return false;
	}

	void PrepareColumnDataLayout(GroupExpressionId expression, idx_t child_index, const CostContext &producer,
	                             NativeCandidateWork &work, ColumnDataProgress &cursor) {
		const auto &snapshot = memo.GetOperatorSnapshot(expression);
		const auto &op = snapshot.GetOperator();
		const bool recursive = op.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE;
		const auto &types = recursive ? op.Cast<LogicalRecursiveCTE>().ReferenceTypes(false)
		                              : snapshot.GetChildOutputTypes()[child_index];
		if (types.empty()) {
			return;
		}
		if (!cursor.block) {
			auto &buffers = BufferManager::GetBufferManager(context);
			cursor.block = CostColumnDataBlock {buffers.GetBlockSize(), buffers.GetBlockAllocSize(), {}};
			cursor.block->column_count = types.size();
		}
		auto &block = *cursor.block;
		auto &columns = cursor.columns;
		auto &use_totals = cursor.use_totals;
		auto append_heaps = [&](bool first) {
			while (cursor.remaining) {
				if (!first) {
					work.Step();
				}
				const auto count = MinValue(cursor.remaining, block.payload_bytes / cursor.heap_length);
				block.vector_bytes.push_back(AlignValue(count * cursor.heap_length));
				cursor.remaining -= count;
				first = false;
			}
		};
		for (auto &slot = cursor.slot; slot < types.size(); slot++, cursor.descriptor = false) {
			if (cursor.remaining) {
				append_heaps(false);
				continue;
			}
			if (!cursor.descriptor) {
				work.Step();
			}
			const auto type = types[slot].InternalType();
			if (!TypeIsConstantSize(type) && type != PhysicalType::VARCHAR) {
				block.vector_bytes.clear();
				block.dedicated_heaps.clear();
				slot = types.size();
				break;
			}
			const auto bytes =
			    ColumnDataCollectionSegment::GetDataSize(GetTypeIdSize(type)) + ValidityMask::STANDARD_MASK_SIZE;
			if (bytes > block.payload_bytes) {
				block.vector_bytes.clear();
				block.dedicated_heaps.clear();
				slot = types.size();
				break;
			}
			if (!cursor.descriptor) {
				block.vector_bytes.push_back(bytes);
				cursor.descriptor = true;
			}
			// A later frontier can contain values outside the first step's string statistics.
			if (type != PhysicalType::VARCHAR || recursive) {
				continue;
			}
			if (!columns) {
				columns.emplace(GetFunctionInputColumns(expression, work, producer, cursor.mapping, child_index));
			}
			const auto &stats = columns->GetColumn(slot).statistics;
			if (!stats || stats->GetStatsType() != StatisticsType::STRING_STATS ||
			    !StringStats::HasMaxStringLength(*stats)) {
				continue;
			}
			const idx_t maximum = StringStats::MaxStringLength(*stats);
			const auto minimum = StringStats::MinStringLength(*stats);
			if (maximum <= string_t::INLINE_LENGTH || !minimum.IsValid() || minimum.GetIndex() > maximum) {
				continue;
			}
			auto length = maximum;
			idx_t remaining = STANDARD_VECTOR_SIZE;
			const auto shortest = minimum.GetIndex();
			double oversized_fraction = 1;
			idx_t ordinary_length = 0;
			const auto total = StringStats::TotalStringLength(*stats);
			const auto rows = columns->rows;
			if ((shortest != maximum || stats->CanHaveNull()) && total.IsValid() && rows.IsValid() && rows.GetIndex() &&
			    !use_totals) {
				use_totals = PreservesScanPopulation(producer, work, cursor.scan);
			}
			const bool full_scan = total.IsValid() && rows.IsValid() && rows.GetIndex() && use_totals && *use_totals;
			if (shortest == maximum) {
				// Equal non-inline lengths let us recover the non-null count without reducing descriptor storage.
				if (full_scan && stats->CanHaveNull() && total.GetIndex() % length == 0) {
					const auto valid = total.GetIndex() / length;
					if (valid && valid < rows.GetIndex()) {
						oversized_fraction = double(valid) / double(rows.GetIndex());
						remaining = NativeCandidateEstimatedRows(oversized_fraction * STANDARD_VECTOR_SIZE);
					}
				}
			} else {
				const auto range = maximum - shortest;
				double average = double(shortest) + double(range) / 2;
				if (full_scan) {
					const auto observed = double(total.GetIndex()) / double(rows.GetIndex());
					if (observed >= double(shortest) && observed <= double(maximum)) {
						average = observed;
					}
				}
				// Use endpoint frequencies when the two lengths require different allocation policies.
				const auto fraction = (average - double(shortest)) / double(range);
				if (!fraction && shortest <= string_t::INLINE_LENGTH) {
					continue;
				}
				if (maximum > block.payload_bytes && shortest <= block.payload_bytes && fraction > 0) {
					oversized_fraction = fraction;
					ordinary_length = shortest <= string_t::INLINE_LENGTH ? 0 : shortest;
				} else if (shortest <= string_t::INLINE_LENGTH) {
					remaining = NativeCandidateEstimatedRows(fraction * STANDARD_VECTOR_SIZE);
				} else {
					length = idx_t(average);
				}
			}
			if (length > block.payload_bytes) {
				const auto bytes =
				    BufferManager::GetAllocSize(AlignValue(idx_t(length)) + Storage::DEFAULT_BLOCK_HEADER_SIZE);
				block.dedicated_heaps.push_back(
				    {block.vector_bytes.size() - 1, bytes, oversized_fraction, ordinary_length});
				continue;
			}
			// ColumnDataCopy splits heaps at string boundaries, keeping the same descriptor vector.
			cursor.heap_length = length;
			cursor.remaining = remaining;
			append_heaps(true);
		}
	}

	idx_t TopKeyWorkers(const SearchEnvironment &environment) const {
		return MaxValue<idx_t>(1, MinValue(native_threads, MinValue(environment.resources.max_threads,
		                                                            environment.topology.workers_per_host)));
	}

	struct TopKeySourceProgress {
		vector<pair<reference<const CostContext>, idx_t>> pending;
		idx_t nodes = 0;
		idx_t sources = 0;
	};

	idx_t TopKeyStateCapacity(const CostContext &owner, NativeCandidateWork &work, TopKeySourceProgress &cursor) {
		if (owner.children.size() != 1 || !owner.children[0]) {
			throw InternalException("Stale or incomplete selected TopKey input");
		}
		if (!cursor.nodes && cursor.pending.empty()) {
			cursor.pending.emplace_back(*owner.children[0], 0);
		}
		while (!cursor.pending.empty()) {
			auto &entry = cursor.pending.back();
			auto &plan = entry.first.get();
			if (!entry.second) {
				work.Step();
				if (++cursor.nodes > 100000 || cursor.pending.size() > 1000) {
					throw InvalidInputException("Native TopKey source traversal limit exceeded");
				}
				if (plan.children.empty()) {
					cursor.sources++;
				}
			}
			if (entry.second == plan.children.size()) {
				cursor.pending.pop_back();
				continue;
			}
			auto &child = plan.children[entry.second++];
			if (!child) {
				throw InternalException("Selected TopKey input source is missing");
			}
			cursor.pending.emplace_back(*child, 0);
		}
		const auto workers = TopKeyWorkers(owner.key.environment);
		const auto maximum = std::numeric_limits<idx_t>::max();
		return cursor.sources > maximum / workers ? maximum : cursor.sources * workers;
	}

	// UNION ALL connects child pipelines without combining their chunks.
	static void AddUnionBatch(CostRelation &output, const CostRelation &input, idx_t index) {
		auto batch = input.batch_rows;
		if (input.has_unknown_rows || input.local_rows <= 0) {
			batch = STANDARD_VECTOR_SIZE;
		} else if (input.local_rows < double(batch)) {
			batch = idx_t(std::ceil(input.local_rows));
		} else if (std::fmod(input.local_rows, double(batch)) != 0) {
			batch = STANDARD_VECTOR_SIZE;
		}
		output.batch_rows = !index || output.batch_rows == batch ? batch : STANDARD_VECTOR_SIZE;
	}

	// CrossProductExecutor repeats the larger chunk for each row of the smaller one.
	static idx_t CrossProductBatch(double rows, idx_t batch, double offset, double right, bool cache) {
		const auto left = MinValue(rows, double(batch));
		const auto width = MaxValue(left, right);
		// A short first or last chunk can change the repeated width within this pipeline.
		if (left > right && rows + offset > double(batch) && (offset || std::fmod(rows, double(batch)) != 0)) {
			return STANDARD_VECTOR_SIZE;
		}
		const auto size = idx_t(std::ceil(width));
		// The cache appends whole chunks and flushes before the next chunk would overflow.
		if (cache && size && size <= CachingPhysicalOperator::CACHE_THRESHOLD) {
			return (STANDARD_VECTOR_SIZE / size) * size;
		}
		return size;
	}

	static void AppendCrossProductBatches(CostPipelineLayout &layout, double rows, idx_t batch, double offset,
	                                      double right, double limit, bool continuation, bool cache,
	                                      bool may_stop_early) {
		cache = cache && !may_stop_early;
		const auto first = offset ? MinValue(rows, double(batch) - offset) : 0;
		const auto tail = std::fmod(rows - first, double(batch));
		const auto complete = rows - first - tail;
		auto emit = [&](double count, idx_t width) {
			if (count > 0 && layout.Rows() < limit) {
				layout.Append(MinValue(count, limit - layout.Rows()), width, 0, continuation, may_stop_early);
				continuation = true;
			}
		};
		const bool packed = right > STANDARD_VECTOR_SIZE;
		if (std::floor(rows) != rows || std::floor(right) != right || (!packed && right >= double(batch))) {
			emit(rows * right, packed ? STANDARD_VECTOR_SIZE : CrossProductBatch(rows, batch, offset, right, cache));
			return;
		}
		const auto remainder = packed ? std::fmod(right, double(STANDARD_VECTOR_SIZE)) : right;
		auto append = [&](double count, double width) {
			if (count <= 0 || layout.Rows() >= limit) {
				return;
			}
			if (packed) {
				if (width == STANDARD_VECTOR_SIZE || !remainder) {
					emit(count * right, STANDARD_VECTOR_SIZE);
					return;
				}
				if (count > width) {
					// Each short probe chunk starts a fresh scan of the same packed build input.
					const auto size = CrossProductBatch(width, batch, 0, remainder, cache);
					layout.Append(MinValue(count * right, limit - layout.Rows()), size, 0, continuation, may_stop_early,
					              {width * (right - remainder), width * remainder});
					continuation = true;
					return;
				}
				emit(count * (right - remainder), STANDARD_VECTOR_SIZE);
			}
			emit(count * remainder, CrossProductBatch(width, batch, 0, remainder, cache));
		};
		append(first, first);
		append(complete, double(batch));
		append(tail, tail);
	}

	struct PipelineProgress {
		CostPipelineLayout layout;
		idx_t child = 0;
		idx_t run = 0;
		double skip = 0;
	};

	struct CrossProductInput {
		double rows;
		bool cache;
	};

	static void AppendCrossProductRun(CostPipelineLayout &layout, double rows, idx_t batch, double offset,
	                                  CostPipelineLayout::Cycle cycle, CrossProductInput build, double limit,
	                                  bool continuation, bool may_stop_early) {
		auto append = [&](double count, idx_t width, double skip) {
			if (count > 0 && layout.Rows() < limit) {
				AppendCrossProductBatches(layout, count, width, skip, build.rows, limit, continuation, build.cache,
				                          may_stop_early);
				continuation = true;
			}
		};
		if (!cycle.full_rows) {
			append(rows, batch, offset);
			return;
		}
		const auto right = build.rows;
		const auto probe = MinValue(cycle.tail_rows, double(batch));
		const bool uniform = std::fmod(cycle.tail_rows, probe) == 0;
		const bool cache = build.cache && !may_stop_early;
		auto complete = [&](double count, double prefix, double repetitions) {
			if (!count || layout.Rows() >= limit) {
				return;
			}
			const auto rows_out = MinValue(count * right, limit - layout.Rows());
			if (right <= STANDARD_VECTOR_SIZE && std::floor(right) == right && (right >= probe || uniform)) {
				const auto width = CrossProductBatch(probe, batch, 0, right, cache);
				layout.Append(rows_out, width, 0, continuation, may_stop_early,
				              {cycle.full_rows * right, cycle.tail_rows * right, prefix * right, repetitions});
			} else if (right > STANDARD_VECTOR_SIZE && std::floor(right) == right && uniform && repetitions == 1) {
				const auto remainder = std::fmod(right, double(STANDARD_VECTOR_SIZE));
				if (!remainder || probe == STANDARD_VECTOR_SIZE) {
					layout.Append(rows_out, STANDARD_VECTOR_SIZE, 0, continuation, may_stop_early);
				} else {
					// Each short probe restarts the packed build after the full-width prefix.
					const auto width = CrossProductBatch(probe, batch, 0, remainder, cache);
					layout.Append(rows_out, width, 0, continuation, may_stop_early,
					              {probe * (right - remainder), probe * remainder, (prefix + cycle.full_rows) * right,
					               cycle.tail_rows / probe});
				}
			} else {
				// More nesting or unequal probe tails require additional widths within each scan.
				append(count, STANDARD_VECTOR_SIZE, 0);
				return;
			}
			continuation = true;
		};
		// Only boundary scans can have shortened chunks. Keep the intervening scans compressed.
		auto scan = [&](double start, double count) {
			const auto full = MinValue(count, MaxValue(0.0, cycle.full_rows - start));
			append(full, STANDARD_VECTOR_SIZE, std::fmod(start, double(STANDARD_VECTOR_SIZE)));
			const auto tail_offset = MaxValue(0.0, start - cycle.full_rows);
			append(count - full, batch, std::fmod(tail_offset, double(batch)));
		};
		auto slice = [&](double start, double count) {
			const auto prefix = MinValue(count, MaxValue(0.0, cycle.prefix_rows - start));
			append(prefix, STANDARD_VECTOR_SIZE, std::fmod(start, double(STANDARD_VECTOR_SIZE)));
			count -= prefix;
			const auto in_scan = std::fmod(MaxValue(0.0, start - cycle.prefix_rows), cycle.ScanRows());
			if (in_scan) {
				const auto first = MinValue(count, cycle.ScanRows() - in_scan);
				scan(in_scan, first);
				count -= first;
			}
			const auto tail = std::fmod(count, cycle.ScanRows());
			complete(count - tail, 0, 1);
			scan(0, tail);
		};
		if (offset) {
			const auto first = MinValue(rows, cycle.Rows() - offset);
			slice(offset, first);
			rows -= first;
		}
		const auto tail = std::fmod(rows, cycle.Rows());
		complete(rows - tail, cycle.prefix_rows, cycle.repetitions);
		slice(0, tail);
	}

	static void PreparePipelines(CostInput &cost, double offset, NativeCandidateWork &work,
	                             unique_ptr<PipelineProgress> &progress, optional<CrossProductInput> cross = nullopt,
	                             bool uncached = false) {
		auto &output = uncached ? cost.output.uncached_pipelines : cost.output.pipelines;
		if (output || !cost.output.local_rows || cost.output.has_unknown_rows) {
			return;
		}
		if (!progress) {
			progress = make_uniq<PipelineProgress>();
			progress->skip = offset;
		}
		auto &cursor = *progress;
		auto &layout = cursor.layout;
		// A cross product streams the left pipelines and scans its packed right input for each left chunk.
		const auto inputs = cross ? idx_t(1) : cost.inputs.size();
		for (auto &i = cursor.child; i < inputs && layout.Rows() < cost.output.local_rows; i++) {
			const auto &input = cost.inputs[i];
			const auto &pipelines = uncached && input.uncached_pipelines ? input.uncached_pipelines : input.pipelines;
			const auto count = pipelines ? pipelines->Runs().size() : 1;
			for (auto &j = cursor.run; j < count && layout.Rows() < cost.output.local_rows; j++) {
				work.Step();
				auto rows = input.local_rows;
				auto batch = input.batch_rows;
				CostPipelineLayout::Cycle cycle {};
				double first_offset = 0;
				bool continuation = false;
				bool may_stop_early = cost.operation == CostOperation::LIMIT;
				if (pipelines) {
					const auto &entries = pipelines->Runs();
					rows = entries[j].end_rows - (j ? entries[j - 1].end_rows : 0);
					batch = entries[j].batch_rows;
					cycle = entries[j].cycle;
					first_offset = entries[j].first_offset;
					continuation = entries[j].first_run != j;
					may_stop_early |= entries[j].may_stop_early;
				}
				if (cross) {
					AppendCrossProductRun(layout, rows, batch, first_offset, cycle, *cross, cost.output.local_rows,
					                      continuation, may_stop_early);
					continue;
				}
				const auto skipped = MinValue(cursor.skip, rows);
				cursor.skip -= skipped;
				if (skipped > 0) {
					first_offset = std::fmod(first_offset + skipped, cycle.full_rows ? cycle.Rows() : double(batch));
				}
				layout.Append(MinValue(rows - skipped, cost.output.local_rows - layout.Rows()), batch, first_offset,
				              continuation, may_stop_early, cycle);
			}
			cursor.run = 0;
		}
		if (layout.Rows() == cost.output.local_rows) {
			output = make_shared_ptr<CostPipelineLayout>(std::move(layout));
		}
	}

	struct StagedFilterProgress {
		Memo::SlotMappingProgress walk;
		optional<MemoSlotMapping> parent_slots;
		optional<MemoSlotMapping> child_slots;
		InputSlots inputs;
		unique_ptr<Expression> predicate;
		vector<reference<unique_ptr<Expression>>> pending;
		vector<idx_t> final_columns;
	};

	struct FilterProgress {
		vector<unique_ptr<Expression>> terms;
		unique_ptr<StagedFilterProgress> staged;
	};

	shared_ptr<const TableScanPlan> PrepareStagedFilter(GroupExpressionId expression, const CostContext &child,
	                                                    NativeCandidateWork &work, FilterProgress &progress) {
		if (child.enforcer || !child.children.empty()) {
			return nullptr;
		}
		const auto &recipe = Parameters(child);
		if (recipe.implementation != NativePhysicalImplementation::TABLE_SCAN ||
		    child.input.operation != CostOperation::SCAN) {
			return nullptr;
		}
		const auto &scan_snapshot = memo.GetOperatorSnapshot(recipe.expression);
		const auto &get = scan_snapshot.GetOperator().Cast<LogicalGet>();
		if (!get.function.get_staged_filter || !get.bind_data) {
			return nullptr;
		}
		const auto &parent = memo.GetOperatorSnapshot(expression);
		const auto &filter = parent.GetOperator().Cast<LogicalFilter>();
		const auto group = memo.ResolveGroup(child.key.group);

		if (!progress.staged) {
			progress.staged = make_uniq<StagedFilterProgress>();
		}
		auto &cursor = *progress.staged;
		if (!cursor.parent_slots) {
			cursor.parent_slots = Slots(memo.GetChildGroups(expression)[0], group, work, cursor.walk);
		}
		if (!cursor.child_slots) {
			cursor.child_slots = Slots(memo.GetExpressionGroup(recipe.expression), group, work, cursor.walk);
		}
		const auto &scan_bindings = scan_snapshot.GetOutputBindings();
		auto scan_column = [&](ColumnBinding binding) -> optional_idx {
			auto at = cursor.inputs.Find(parent, 0, binding, work);
			work.Step();
			if (!at.IsValid()) {
				return optional_idx();
			}
			auto source = cursor.child_slots->FindSource(cursor.parent_slots->GetTarget(at.GetIndex()));
			if (!source.IsValid()) {
				return optional_idx();
			}
			return scan_bindings[source.GetIndex()].column_index.GetIndex();
		};
		auto &terms = progress.terms;
		while (terms.size() < filter.expressions.size()) {
			if (!cursor.predicate) {
				work.Step();
				cursor.predicate = filter.expressions[terms.size()]->Copy();
				cursor.pending.emplace_back(cursor.predicate);
			}
			while (!cursor.pending.empty()) {
				auto &node = cursor.pending.back().get();
				if (node->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
					const auto &ref = node->Cast<BoundColumnRefExpression>();
					if (ref.Depth()) {
						return nullptr;
					}
					auto input = scan_column(ref.Binding());
					if (!input.IsValid()) {
						return nullptr;
					}
					node = make_uniq<BoundReferenceExpression>(ref.GetReturnType(), input.GetIndex());
					cursor.pending.pop_back();
				} else {
					work.Step();
					cursor.pending.pop_back();
					ExpressionIterator::EnumerateChildren(
					    *node, [&](unique_ptr<Expression> &part) { cursor.pending.emplace_back(part); });
				}
			}
			terms.push_back(std::move(cursor.predicate));
		}
		auto &outputs = cursor.final_columns;
		while (outputs.size() < parent.GetOutputBindings().size()) {
			auto input = scan_column(parent.GetOutputBindings()[outputs.size()]);
			if (!input.IsValid()) {
				return nullptr;
			}
			outputs.push_back(input.GetIndex());
		}
		auto &facts = get.function.get_scan_work ? scan_work_states[get.function.get_scan_work]
		                                         : staged_filter_states[get.function.get_staged_filter];
		work.budget.CheckInterrupt();
		auto program = get.function.get_staged_filter(context, get, terms, outputs, facts);
		work.budget.CheckInterrupt();
		return program;
	}

	struct FinalizationProgress {
		CostContextId id;
		optional_ptr<SearchBudget> budget;
		shared_ptr<const NativeCandidateParameters> base;
		shared_ptr<const NativeStatisticsSnapshot> statistics;
		shared_ptr<const NativeStatisticsSnapshot> baseline;
		vector<shared_ptr<const CostContext>> children;
		FinalizedCandidate result;
		ProjectionCostProgress projection;
		unique_ptr<ProjectionLayoutProgress> layout;
		unique_ptr<ColumnDataProgress> collection;
		unique_ptr<CTEDeliveryProgress> delivery;
		unique_ptr<AggregateCostProgress> aggregate;
		unique_ptr<SetOperationProgress> setop;
		unique_ptr<LimitedDistinctProgress> limited;
		unique_ptr<SampleCostProgress> sample;
		unique_ptr<FilterProgress> filter;
		unique_ptr<CorrelatedMarkProgress> mark;
		Memo::SlotMappingProgress delim_mapping;
		unique_ptr<CTEOrderProgress> consumer;
		unique_ptr<PipelineProgress> pipelines;
		unique_ptr<PipelineProgress> uncached;
		bool has_uncached = false;
		idx_t cache_column = 0;
		bool cache_supported = true;
		unique_ptr<TopKeySourceProgress> top_key;
		NativeCandidateProgram program;
		RegistrationProgress registration;
		idx_t next_child = 0;
		bool started = false;
		bool ready = false;
	};

	void PrepareCrossProduct(CostInput &cost, GroupExpressionId expression, NativeCandidateWork &work,
	                         FinalizationProgress &cursor) {
		const auto &left = cost.inputs[0];
		const auto &right = cost.inputs[1];
		if (left.has_unknown_rows || right.has_unknown_rows || left.local_rows <= 0 || right.local_rows <= 0) {
			return;
		}
		if (native_threads != 1) {
			const auto width = MaxValue(left.local_rows, right.local_rows);
			if (left.local_rows <= double(left.batch_rows) && right.local_rows <= double(right.batch_rows) &&
			    width > CachingPhysicalOperator::CACHE_THRESHOLD) {
				cost.output.batch_rows = idx_t(std::ceil(width));
			}
			return;
		}
		const bool uneven =
		    left.local_rows > double(left.batch_rows) && std::fmod(left.local_rows, double(left.batch_rows)) != 0;
		const auto build_tail = std::fmod(right.local_rows, double(STANDARD_VECTOR_SIZE));
		const bool small =
		    build_tail > 0 && build_tail <= CachingPhysicalOperator::CACHE_THRESHOLD &&
		    (left.pipelines || uneven ||
		     MinValue(left.local_rows, double(left.batch_rows)) <= CachingPhysicalOperator::CACHE_THRESHOLD);
		if (small && cache_operators && cursor.cache_supported) {
			// PhysicalCrossProduct checks its complete output before a parent projection can drop columns.
			const auto &types = memo.GetOperatorSnapshot(expression).GetOperator().types;
			for (auto &i = cursor.cache_column; i < types.size(); i++) {
				work.Step();
				if (!CachingPhysicalOperator::CanCacheType(types[i])) {
					cursor.cache_supported = false;
					break;
				}
			}
		}
		const bool cache = cache_operators && cursor.cache_supported;
		if (left.pipelines || uneven || right.local_rows > STANDARD_VECTOR_SIZE) {
			PreparePipelines(cost, 0, work, cursor.pipelines, CrossProductInput {right.local_rows, cache});
		} else {
			cost.output.batch_rows = CrossProductBatch(left.local_rows, left.batch_rows, 0, right.local_rows, cache);
		}
		if ((small && cache) || left.uncached_pipelines) {
			PreparePipelines(cost, 0, work, cursor.uncached, CrossProductInput {right.local_rows, false}, true);
		}
	}

	void FinalizePlanCost(SearchCandidate &candidate, NativePhysicalImplementation implementation,
	                      double expression_work, const SearchEnvironment &environment, NativeCandidateWork &work,
	                      ProjectionCostInputs &&projection, shared_ptr<const NativeTopKeyMemory> top_key = nullptr,
	                      shared_ptr<const SampleLayout> sample = nullptr, NativeComparisonJoinWork join_work = {}) {
		work.Step();
		// SAMPLE derives both snapshots from the selected input and its physical sampling rate.
		candidate.derive_plan_statistics = !sample;
		const auto version = GetMemoVersion();
		auto base = candidate.native_parameters;
		auto cost = candidate.cost;
		auto derive = candidate.derive;
		candidate.finalize = [this, version, base, cost, derive, implementation, environment, expression_work,
		                      join_work, sample = std::move(sample), top_key = std::move(top_key),
		                      finalization = shared_ptr<FinalizationProgress>(), projection = std::move(projection)](
		                         const CostContext &owner, SearchBudget &budget,
		                         bool initial) mutable -> optional<FinalizedCandidate> {
			NativeCandidateWork work {budget, initial};
			const bool resumable =
			    !initial && owner.id.IsValid() && budget.HasLocalLimit() && !budget.HasThrowingWorkLimit();
			auto saved = initial ? nullptr : std::move(finalization);
			if (saved && (saved.use_count() != 1 || saved->id != owner.id || saved->budget.get() != &budget ||
			              saved->base != base || saved->statistics != owner.statistics ||
			              saved->baseline != owner.baseline_statistics || saved->children != owner.children ||
			              (saved->consumer && saved->consumer->bindings != owner.key.inputs.cte_plans))) {
				saved.reset();
			}
			FinalizationProgress scratch;
			auto &cursor = saved ? *saved : scratch;
			auto finish = [&](const NativeCandidateParameters &recipe) {
				auto &result = cursor.result;
				auto &program = cursor.program;
				const auto &estimate = result.statistics ? result.statistics->current : owner.statistics;
				BindNativeParameters(result, Register(recipe.expression, implementation, recipe.enforced_order,
				                                      estimate->GetCardinalityForPlan(), work, std::move(program),
				                                      IsAlternateNativePhysicalOperator(recipe.physical_operator),
				                                      cursor.registration));
				if (cursor.collection) {
					result.cost.column_data_block = std::move(cursor.collection->block);
					if (implementation == NativePhysicalImplementation::ASOF_LOOP_JOIN &&
					    result.cost.column_data_block && !result.cost.column_data_block->vector_bytes.empty()) {
						// The inverse loop appends a BIGINT row number to the materialized left input.
						result.cost.column_data_block->vector_bytes.push_back(
						    ColumnDataCollectionSegment::GetDataSize(sizeof(int64_t)) +
						    ValidityMask::STANDARD_MASK_SIZE);
					}
				}
				return std::move(result);
			};
			try {
				if (!cursor.started) {
					work.Step();
					cursor.result.cost = cost;
					cursor.started = true;
				} else {
					budget.CheckInterrupt();
					if (cursor.ready) {
						return finish(ValidateParameters(base, base->id));
					}
					auto inputs = std::move(cursor.result.cost.inputs);
					auto output = cursor.result.cost.output;
					cursor.result.cost = cost;
					cursor.result.cost.inputs = std::move(inputs);
					cursor.result.cost.output = output;
				}
				GetVersion();
				if (version != GetMemoVersion() || !owner.statistics || !owner.baseline_statistics ||
				    owner.children.size() != cost.inputs.size()) {
					throw InternalException("Stale or incomplete native cost statistics");
				}
				auto &result = cursor.result;
				if (!cursor.next_child) {
					result.cost.output = CostRelation::FromSingleHostStatistics(*owner.statistics);
				}
				auto rows = result.cost.output.global_rows;
				for (auto &i = cursor.next_child; i < owner.children.size(); i++) {
					work.Step();
					auto &child = owner.children[i];
					if (!child || !child->statistics || !child->baseline_statistics) {
						throw InternalException("Native cost statistics require the selected child pair");
					}
					if (implementation == NativePhysicalImplementation::RECURSIVE_KEY_JOIN && i == 1 &&
					    (child->expression !=
					         memo.GetRepresentativeExpressionId(memo.GetChildGroups(owner.expression)[1]) ||
					     Parameters(*child).implementation != NativePhysicalImplementation::COLUMN_DATA_SCAN)) {
						return nullopt;
					}
					if (!std::isfinite(child->cost.global_rows) || child->cost.global_rows < 0 ||
					    !std::isfinite(child->cost.local_rows) || child->cost.local_rows < 0) {
						throw InternalException("Invalid selected child row estimate");
					}
					result.cost.inputs[i] = SelectedInputRelation(*child);
					result.cost.output.has_unknown_rows =
					    result.cost.output.has_unknown_rows || result.cost.inputs[i].has_unknown_rows;
					if (implementation == NativePhysicalImplementation::UNION_ALL) {
						AddUnionBatch(result.cost.output, result.cost.inputs[i], i);
						cursor.has_uncached |= bool(result.cost.inputs[i].uncached_pipelines);
					}
				}
				if (!cursor.consumer) {
					vector<reference<const DerivedProperties>> properties;
					for (auto &child : owner.children) {
						properties.push_back(child->properties);
					}
					result.properties = derive(owner.key.required, properties);
					if (implementation == NativePhysicalImplementation::COLUMN_DATA_SCAN &&
					    memo.GetOperatorSnapshot(owner.expression).GetOperator().type ==
					        LogicalOperatorType::LOGICAL_CTE_REF) {
						cursor.consumer = make_uniq<CTEOrderProgress>();
					}
				}
				if (cursor.consumer) {
					DeriveCTEProperties(owner, result.properties, work, *cursor.consumer);
				}
				auto units = result.cost.inputs.empty() ? rows : result.cost.inputs[0].local_rows;
				if (implementation == NativePhysicalImplementation::ASOF_LOOP_JOIN) {
					const auto &probe = result.cost.inputs[0];
					const auto &join =
					    memo.GetOperatorSnapshot(owner.expression).GetOperator().Cast<LogicalComparisonJoin>();
					if (!join.HasArbitraryConditions() &&
					    (probe.has_unknown_rows ||
					     probe.global_rows >= double(Settings::Get<AsofLoopJoinThresholdSetting>(context)))) {
						return nullopt;
					}
				}
				if (implementation == NativePhysicalImplementation::BLOCKWISE_NL_JOIN) {
					units = result.cost.inputs[0].local_rows * result.cost.inputs[1].local_rows;
				}
				result.cost.extra_cpu_work =
				    (join_work.probe_nodes || join_work.build_nodes || join_work.residual_nodes)
				        ? join_work.Estimate(result.cost)
				        : MinValue(std::numeric_limits<double>::max(), expression_work * units);
				if (implementation == NativePhysicalImplementation::TABLE_SCAN && !expression_work) {
					// Pushed predicates are priced on source rows, independent of the selected output estimate.
					result.cost.extra_cpu_work = cost.extra_cpu_work;
				}
				AccountScanStart(result.cost, implementation);
				if (implementation == NativePhysicalImplementation::CROSS_PRODUCT) {
					PrepareCrossProduct(result.cost, owner.expression, work, cursor);
				}
				const bool cache_delim = result.cost.delim_producer.IsValid() && !result.cost.delim_producer.GetIndex();
				if (implementation == NativePhysicalImplementation::RECURSIVE_UNION ||
				    result.cost.recursive_using_key) {
					auto &rec = memo.GetOperatorSnapshot(owner.expression).GetOperator().Cast<LogicalRecursiveCTE>();
					vector<LogicalType> types;
					vector<AggregateObject> aggregates;
					vector<unique_ptr<Expression>> representatives;
					if (result.cost.recursive_using_key) {
						for (auto &payload : rec.payload_aggregates) {
							work.budget.CheckInterrupt();
							aggregates.emplace_back(payload->Cast<BoundAggregateExpression>());
						}
						for (auto &key : rec.key_targets) {
							work.budget.CheckInterrupt();
							unique_ptr<Expression> normalizer;
							auto index = key->Cast<BoundColumnRefExpression>().Binding().column_index.GetIndex();
							auto representative =
							    PrepareRecursiveKey(context, key->GetReturnType(), types.size(), index, normalizer);
							types.push_back(normalizer->GetReturnType());
							if (representative) {
								aggregates.emplace_back(representative->Cast<BoundAggregateExpression>());
								representatives.push_back(std::move(representative));
							}
						}
					} else {
						types = rec.internal_types;
					}
					types.push_back(LogicalType::HASH);
					TupleDataLayout layout;
					layout.Initialize(std::move(types), std::move(aggregates),
					                  TupleDataValidityType::CAN_HAVE_NULL_VALUES);
					auto memory =
					    GroupedJoinMemory(layout, result.cost.output.local_rows, result.cost.output.width_bytes, 0);
					if (!memory) {
						return nullopt;
					}
					result.cost.aggregate_memory_bytes = *memory;
				}
				if (cache_delim || implementation == NativePhysicalImplementation::RECURSIVE_UNION ||
				    implementation == NativePhysicalImplementation::RECURSIVE_UNION_ALL ||
				    implementation == NativePhysicalImplementation::CROSS_PRODUCT ||
				    implementation == NativePhysicalImplementation::POSITIONAL_JOIN ||
				    implementation == NativePhysicalImplementation::ASOF_LOOP_JOIN ||
				    implementation == NativePhysicalImplementation::BLOCKWISE_NL_JOIN) {
					if (!cursor.collection) {
						cursor.collection = make_uniq<ColumnDataProgress>();
					}
					const auto build = cache_delim ? 0 : result.cost.build_child;
					PrepareColumnDataLayout(owner.expression, build, *owner.children[build], work, *cursor.collection);
				}
				if (implementation == NativePhysicalImplementation::UNION_ALL && native_threads == 1) {
					PreparePipelines(result.cost, 0, work, cursor.pipelines);
					if (cursor.has_uncached) {
						PreparePipelines(result.cost, 0, work, cursor.uncached, nullopt, true);
					}
				}
				if (implementation == NativePhysicalImplementation::STREAMING_LIMIT ||
				    implementation == NativePhysicalImplementation::PROJECTION) {
					auto &input = result.cost.inputs[0];
					// Pipeline::CanStopSourceEarly disables caching along the streaming path.
					if (implementation == NativePhysicalImplementation::STREAMING_LIMIT && input.uncached_pipelines) {
						input.pipelines = std::move(input.uncached_pipelines);
						if (input.pipelines->Runs().size() == 1 && !input.pipelines->Runs().front().cycle.full_rows) {
							input.batch_rows = input.pipelines->Runs().front().batch_rows;
						}
					}
					result.cost.output.batch_rows = input.batch_rows;
					if (native_threads == 1 && implementation == NativePhysicalImplementation::STREAMING_LIMIT) {
						const auto &offset =
						    memo.GetOperatorSnapshot(owner.expression).GetOperator().Cast<LogicalLimit>().offset_val;
						if (offset.Type() == LimitNodeType::CONSTANT_VALUE || offset.Type() == LimitNodeType::UNSET) {
							const auto skip =
							    offset.Type() == LimitNodeType::UNSET ? 0 : double(offset.GetConstantValue());
							// Even an aligned limit changes caching for later operators in this pipeline.
							PreparePipelines(result.cost, skip, work, cursor.pipelines);
						}
					} else if (rows == input.local_rows) {
						result.cost.output.uncached_pipelines = input.uncached_pipelines;
						result.cost.output.pipelines = input.pipelines;
					}
				}
				if (implementation == NativePhysicalImplementation::PROJECTION) {
					if (projection.column_references_only && !cursor.layout) {
						cursor.layout = make_uniq<ProjectionLayoutProgress>();
					}
					if (cursor.layout && OmitsSelectedProjection(owner, work, *cursor.layout)) {
						result.cost.operation = CostOperation::PASS_THROUGH;
						result.cost.extra_cpu_work = 0;
						result.cost.projection_memory_bytes.reset();
					} else {
						PrepareProjectionWork(result.cost, owner.expression, expression_work, projection, environment,
						                      work, *owner.children[0], nullptr, cursor.projection);
					}
				}
				if (top_key) {
					if (!cursor.top_key) {
						cursor.top_key = make_uniq<TopKeySourceProgress>();
					}
					const auto capacity = TopKeyStateCapacity(owner, work, *cursor.top_key);
					result.cost.top_key_memory_bytes = top_key->PeakBytes(capacity);
				}
				const auto &recipe = ValidateParameters(base, base->id);
				auto &program = cursor.program;
				if (sample) {
					if (!cursor.sample) {
						cursor.sample = make_uniq<SampleCostProgress>();
					}
					if (!PrepareSampleCost(recipe, *sample, owner, work, result, *cursor.sample)) {
						return nullopt;
					}
					program = make_shared_ptr<const NativeSampleRecipe>(std::move(*cursor.sample->program));
					cursor.ready = true;
					return finish(recipe);
				}
				if (implementation == NativePhysicalImplementation::LIMITED_DISTINCT) {
					auto limited = recipe.GetProgram<NativeLimitedDistinctPlan>();
					if (!cursor.limited) {
						cursor.limited = make_uniq<LimitedDistinctProgress>();
					}
					if (!PrepareLimitedDistinctCost(recipe.expression, *limited, owner, work, result,
					                                *cursor.limited)) {
						return nullopt;
					}
					program = std::move(limited);
					cursor.ready = true;
					return finish(recipe);
				}
				const auto enforced = std::get_if<vector<BoundOrderByNode>>(&recipe.program);
				if (enforced) {
					if (recipe.estimated_cardinality == owner.statistics->GetCardinalityForPlan()) {
						BindNativeParameters(result, base);
						return std::move(result);
					}
					if (std::holds_alternative<std::monostate>(program)) {
						program = vector<BoundOrderByNode>();
					}
					auto &keys = std::get<vector<BoundOrderByNode>>(program);
					while (keys.size() < enforced->size()) {
						work.Step();
						keys.push_back((*enforced)[keys.size()].Copy());
					}
				}
				vector<shared_ptr<const BaseStatistics>> group_statistics;
				shared_ptr<const NativeAggregateRecipe> aggregate_program;
				if (implementation == NativePhysicalImplementation::MATERIALIZED_CTE) {
					if (!cursor.collection) {
						cursor.collection = make_uniq<ColumnDataProgress>();
					}
					if (std::holds_alternative<std::monostate>(program)) {
						auto &types = cursor.collection->types;
						const auto &outputs = memo.GetOperatorSnapshot(recipe.expression).GetChildOutputTypes()[0];
						while (types.size() < outputs.size()) {
							work.Step();
							types.push_back(outputs[types.size()]);
						}
						PrepareColumnDataLayout(recipe.expression, 0, *owner.children[0], work, *cursor.collection);
						auto &op =
						    memo.GetOperatorSnapshot(recipe.expression).GetOperator().Cast<LogicalMaterializedCTE>();
						if (result.cost.cte_policy == CTEExecutionPolicy::ADAPTIVE) {
							if (!cursor.delivery) {
								cursor.delivery = make_uniq<CTEDeliveryProgress>();
							}
							result.cost.cte_delivery =
							    EstimateCTEDelivery(owner, op.table_index, work, *cursor.delivery);
							const auto &delivery = result.cost.cte_delivery;
							if (delivery.direct && delivery.direct == cursor.delivery->grouped_readers &&
							    !delivery.buffered && !delivery.materialized) {
								result.cost.direct_grouped_consumers = delivery.direct;
							}
							if (delivery.buffered) {
								result.cost.consumed_rows = cursor.delivery->prefix_rows;
								if (native_threads > 1) {
									auto sources = NativeChildSourceCapabilities({owner.children[0]->properties});
									// Pending batches have their own watermark when the exchange restores order.
									const bool staged =
									    !sources || CTESourceCapabilities((*sources)[0], result.cost.cte_policy)
									                    .supports_batch_index;
									result.cost.cte_read_ahead_chunks =
									    PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS * (staged ? 2 : 1);
								}
							}
						}
						auto &producer = owner.children[0]->properties;
						auto batch_index = producer.native_source_batch_index;
						if (!batch_index && producer.source_batch_index) {
							batch_index = true;
						}
						program = NativeCTEParameters::Freeze(
						    context, std::move(types), op.materialize, producer.native_source_order, batch_index,
						    result.cost.cte_policy, result.cost.direct_grouped_consumers);
					}
					result.cost.cte_materialization_rows = owner.children[0]->baseline_statistics->max_cardinality;
				}
				if (implementation == NativePhysicalImplementation::DELIM_HASH_JOIN &&
				    !PrepareDelimCost(recipe.expression, *owner.children[result.cost.delim_producer.GetIndex()], work,
				                      result.cost, cursor.delim_mapping)) {
					return nullopt;
				}
				if ((implementation == NativePhysicalImplementation::HASH_JOIN ||
				     implementation == NativePhysicalImplementation::DELIM_HASH_JOIN) &&
				    !PrepareCorrelatedMarkCost(recipe.expression, *owner.children[1], work, result.cost, cursor.mark)) {
					return nullopt;
				}
				if (implementation == NativePhysicalImplementation::HASH_AGGREGATE ||
				    implementation == NativePhysicalImplementation::UNGROUPED_AGGREGATE ||
				    implementation == NativePhysicalImplementation::PERFECT_HASH_AGGREGATE ||
				    implementation == NativePhysicalImplementation::PARTITIONED_AGGREGATE) {
					if (resumable && !cursor.aggregate) {
						cursor.aggregate = make_uniq<AggregateCostProgress>();
					}
					aggregate_program =
					    PrepareAggregateCost(recipe.expression, implementation, environment, *owner.children[0],
					                         owner.statistics->GetGroupingSetRows(), work, result.cost,
					                         group_statistics, nullptr, cursor.aggregate.get());
					if (!aggregate_program) {
						return nullopt;
					}
				}
				switch (result.cost.operation) {
				case CostOperation::UNION_ALL:
				case CostOperation::UNION_DISTINCT:
				case CostOperation::EXCEPT_ALL:
				case CostOperation::EXCEPT_DISTINCT:
				case CostOperation::INTERSECT_ALL:
				case CostOperation::INTERSECT_DISTINCT:
					PrepareSetOperationCost(recipe.expression, implementation, expression_work, work, result.cost,
					                        cursor.setop);
					break;
				default:
					break;
				}
				if (implementation != NativePhysicalImplementation::MATERIALIZED_CTE && !enforced) {
					program = AggregateOrSourceProgram(std::move(group_statistics), std::move(aggregate_program),
					                                   recipe.GetProgram<TableScanPlan>(),
					                                   recipe.GetProgram<NativeTableInOutInputPlan>());
				}
				if (implementation == NativePhysicalImplementation::ASOF_LOOP_JOIN) {
					const auto &snapshot = memo.GetOperatorSnapshot(recipe.expression);
					auto bound =
					    BindAsOfLoopPlan(context, snapshot.GetOperator().Cast<LogicalComparisonJoin>(),
					                     snapshot.GetChildOutputTypes()[0].size(), result.cost.group_state_bytes);
					if (!bound) {
						return nullopt;
					}
					program = std::move(bound);
				}
				if (implementation == NativePhysicalImplementation::STAGED_FILTER) {
					if (!cursor.filter) {
						cursor.filter = make_uniq<FilterProgress>();
					}
					auto &child = *owner.children[0];
					auto staged = PrepareStagedFilter(recipe.expression, child, work, *cursor.filter);
					if (!staged) {
						return nullopt;
					}
					result.cost.operation = CostOperation::FILTER_SCAN;
					result.cost.scan_work = staged->work;
					result.cost.extra_cpu_work = child.input.extra_cpu_work;
					program = std::move(staged);
				}
				// Fixed kernels preserve all filter properties. Only expression work competes.
				if (implementation == NativePhysicalImplementation::FILTER && result.cost.inputs.size() == 1) {
					if (!projection.scans.empty()) {
						PrepareProjectionWork(result.cost, owner.expression, expression_work, projection, environment,
						                      work, *owner.children[0], nullptr, cursor.projection);
					}
					auto offer = selfevol::FilterExperiment::Prices(context);
					if (offer) {
						const auto &snapshot = memo.GetOperatorSnapshot(owner.expression);
						const auto &filter = snapshot.GetOperator().Cast<LogicalFilter>();
						if (!filter.expressions.empty() && filter.expressions.size() <= 16) {
							if (!cursor.filter) {
								cursor.filter = make_uniq<FilterProgress>();
							}
							auto &terms = cursor.filter->terms;
							while (terms.size() < filter.expressions.size()) {
								work.Step();
								terms.push_back(filter.expressions[terms.size()]->Copy());
							}
							auto predicate =
							    BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(terms));
							auto bindings = snapshot.GetChildOutputBindings()[0];
							ColumnBindingResolver resolver(std::move(bindings), snapshot.GetChildOutputTypes()[0]);
							resolver.VisitExpression(&predicate);
							if (auto choice = offer(*predicate)) {
								const auto &input = result.cost.inputs[0];
								if (auto price = choice->Price(result.cost.extra_cpu_work, input.local_rows,
								                               input.has_unknown_rows)) {
									result.cost.extra_cpu_work = *price;
									program = make_shared_ptr<const selfevol::FilterChoice>(*choice);
								}
							}
						}
					}
				}
				// Registration may suspend after the parameter program has taken ownership of the expressions.
				cursor.ready = true;
				return finish(recipe);
			} catch (const NativeCandidateBudgetExhausted &) {
				if (resumable) {
					if (!saved) {
						saved = make_shared_ptr<FinalizationProgress>(std::move(scratch));
						saved->id = owner.id;
						saved->budget = budget;
						saved->base = base;
						saved->statistics = owner.statistics;
						saved->baseline = owner.baseline_statistics;
						saved->children = owner.children;
					}
					if (saved->consumer && saved->consumer->bindings.empty()) {
						saved->consumer->bindings = owner.key.inputs.cte_plans;
					}
					finalization = std::move(saved);
				}
				return nullopt;
			}
		};
	}

	struct SortProgress {
		vector<PropertyColumn> columns;
		double collation_functions = 0;
		unique_ptr<Expression> expression;
		vector<reference<const Expression>> pending;
		NativeCandidateProgram program = vector<BoundOrderByNode>();
		SortCostProgress cost;
		RegistrationProgress registration;
		optional<SearchCandidate> candidate;
		idx_t estimated_rows = 0;
	};

	struct OrderProgress {
		BindingPrefixIndex partition_outputs;
		OrderSpec order;
		bool key_paid = false;
		bool prefix_complete = false;
		SortCostProgress cost;
	};

	struct CandidateCompletion {
		CandidateCompletion(SearchCandidate &&candidate, idx_t estimated_rows)
		    : candidate(std::move(candidate)), estimated_rows(estimated_rows) {
		}

		SearchCandidate candidate;
		NativeCandidateProgram program;
		ProjectionCostInputs projection;
		RegistrationProgress registration;
		idx_t estimated_rows;
		idx_t expression_count = 0;
		NativeComparisonJoinWork join_work;
		shared_ptr<const SampleLayout> sample;
		shared_ptr<const NativeTopKeyMemory> top_key;
		bool cost_ready = false;
	};

	struct CandidateLayout {
		vector<PropertyColumn> published_input;
		bool started = false;
		vector<CostRelation> cost_inputs;
		shared_ptr<const NativeStatisticsSnapshot> representative_input;
		unique_ptr<CandidateCompletion> completion;
		unique_ptr<NativeTopKeyMemoryBuilder> top_key;
		unique_ptr<OrderProgress> ordered;
		optional<bool> window_passthrough;
		unique_ptr<WindowDescriptionProgress> window;
		unique_ptr<AggregateCostProgress> aggregate;
		unique_ptr<SetOperationProgress> setop;
		unique_ptr<SortProgress> sort;
		optional<MemoSlotMapping> outputs;
		optional<MemoSlotMapping> child_slots;
		vector<optional_idx> partition_slots;
		vector<idx_t> partition_input;
		bool partitions_checked = false;
		Memo::SlotMappingProgress walk;
		vector<PropertyColumn> columns;
		vector<optional_idx> partitions;
		idx_t partition = 0;
		vector<RequiredProperties> requests;
		idx_t child = 0;
		InputSlots inputs;
		ProjectionCostInputs projection;
		ProjectionCostProgress projection_cost;
		unique_ptr<ScanStringProgress> scan_strings;
		unique_ptr<ScanPruningProgress> scan_pruning;
		vector<optional_idx> output_to_input;
		vector<optional_idx> input_to_output;
		idx_t output = 0;
		bool output_paid = false;
	};

	struct Preparation {
		GroupId group;
		idx_t version;
		GroupExpressionId physical;
		RequiredProperties required;
		SearchEnvironment environment;
		optional_ptr<SearchBudget> budget;
		idx_t validated = 0;
		CandidateLayout layout;
	};
	unique_ptr<Preparation> suspended;

	optional<ImplementationTemplate> Publish(const shared_ptr<const cbo::UnaryPublication> &snapshot_rule,
	                                         idx_t version_index, GroupExpressionId expression,
	                                         NativeCandidateWork &work) {
		const auto &rule = *snapshot_rule;
		if (!rule.versions[version_index].model) {
			return nullopt;
		}
		vector<GroupExpressionId> path;
		vector<shared_ptr<const NativeOperatorSnapshot>> semantics;
		vector<reference<const LogicalOperator>> operators;
		auto current = expression;
		for (auto type : rule.pattern) {
			auto snapshot = memo.GetOperatorSnapshotOwner(current);
			const auto &logical = snapshot->GetOperator();
			const auto &inputs = memo.GetChildGroups(current);
			if (logical.type != type || inputs.size() != 1 || inputs[0] != memo.ResolveGroup(inputs[0]) ||
			    logical.HasLocalSideEffects() ||
			    memo.GetExpressionGroup(current) != memo.ResolveGroup(memo.GetExpressionGroup(current))) {
				return nullopt;
			}
			const auto &scalar = snapshot->GetScalarProperties([&]() { work.Step(); });
			if (!scalar.supported_bindings || !scalar.can_push_order || scalar.has_expression_barrier ||
			    scalar.requires_ordered_execution) {
				return nullopt;
			}
			// This ABI accepts transparent interior layouts only.
			if (!path.empty() && (snapshot->GetOutputBindings() != snapshot->GetChildOutputBindings()[0] ||
			                      semantics.back()->GetChildOutputBindings()[0] != snapshot->GetOutputBindings() ||
			                      logical.types != snapshot->GetChildOutputTypes()[0])) {
				return nullopt;
			}
			path.push_back(current);
			semantics.push_back(snapshot);
			operators.emplace_back(logical);
			current = memo.GetRepresentativeExpressionId(inputs[0]);
		}
		if (!rule.supports(operators)) {
			return nullopt;
		}
		auto op = make_shared_ptr<const cbo::PublishedOperator>(snapshot_rule, version_index, std::move(path),
		                                                        std::move(semantics));
		ImplementationTemplate result;
		result.children = {op->Input(memo, expression)};
		result.physical.op = op;
		result.physical.origin = expression;
		result.physical.implementation = rule.family;
		result.physical.implementation_version = GetVersion();
		return result;
	}

	SearchCandidate PreparePublication(const PhysicalExpressionDescriptor &descriptor, NativeCandidateWork &work,
	                                   CandidateLayout &layout, const RequiredProperties &required) {
		const auto &op = *descriptor.op->TryCast<cbo::PublishedOperator>();
		const auto group = memo.GetExpressionGroup(descriptor.origin);
		const auto input = op.Input(memo, descriptor.origin);
		const auto &rules = registry.Implementations();
		if (std::none_of(rules.begin(), rules.end(), [&](const cbo::ImplementationRule &rule) {
			    return rule.publication == op.snapshot && rule.family == descriptor.implementation;
		    })) {
			throw InternalException("Foreign published implementation snapshot");
		}
		AppendColumns(group, work, layout.columns);
		AppendColumns(input, work, layout.published_input);
		SearchCandidate result;
		result.expression = descriptor.origin;
		result.physical_operator = descriptor.implementation;
		result.op = descriptor.op;
		result.executable = true;
		result.children = {input};
		result.derive_plan_statistics = true;
		RequiredProperties child;
		child.columns = std::move(layout.published_input);
		op.RequireInput(0, required, child);
		result.child_request = [child](idx_t, const OptimizationContextKey &,
		                               const vector<shared_ptr<const CostContext>> &) {
			return ChildOptimizationRequest(child);
		};
		auto output = NativeCandidateProperties(std::move(layout.columns));
		if (registered_implementations >= 100000) {
			throw InvalidInputException("Physical implementation limit exceeded");
		}
		const auto estimate = statistics.GetExpressionEstimate(descriptor.origin);
		auto parameters = make_shared_ptr<const NativeCandidateParameters>(
		    NativeCandidateParameters {ImplementationId(registered_implementations++),
		                               descriptor.origin,
		                               NativePhysicalImplementation::PUBLISHED,
		                               descriptor.implementation,
		                               {},
		                               estimate.estimated_rows,
		                               GetVersion(),
		                               memo.GetVersion(),
		                               memo.GetRevision(),
		                               {},
		                               descriptor.op});
		BindNativeParameters(result, parameters);
		result.finalize = [parameters, output](const CostContext &owner, SearchBudget &,
		                                       bool) -> optional<FinalizedCandidate> {
			FinalizedCandidate fixed;
			BindNativeParameters(fixed, parameters);
			fixed.properties = output;
			const auto &source = *owner.children.at(0);
			parameters->publication->DeriveProperties({source.properties}, fixed.properties);
			fixed.cost.operation = CostOperation::PROVIDER;
			fixed.cost.output = CostRelation::FromSingleHostStatistics(*owner.statistics);
			fixed.cost.inputs = {SelectedInputRelation(source)};
			return fixed;
		};
		return result;
	}

	ImplementationTemplate Implement(GroupExpressionId expression, PhysicalOperatorId implementation) const {
		for (const auto &rule : registry.Implementations()) {
			if (rule.family == implementation) {
				return rule.Apply(memo, expression);
			}
		}
		ImplementationTemplate result;
		result.physical.origin = expression;
		result.physical.implementation = implementation;
		result.children = memo.GetChildGroups(expression);
		return result;
	}

	optional<SearchCandidate> Build(GroupExpressionId expression, NativePhysicalImplementation implementation,
	                                const RequiredProperties &required, const SearchEnvironment &environment,
	                                NativeCandidateWork &work, optional<bool> implementation_variant = nullopt,
	                                optional_ptr<CandidateLayout> resume = nullptr,
	                                GroupExpressionId physical = GroupExpressionId()) {
		if (resume && resume->completion) {
			return CompleteCandidate(*resume->completion, implementation, required, environment, work, resume->walk);
		}
		if (!resume || !resume->started) {
			work.Step();
			if (resume) {
				resume->started = true;
			}
		} else {
			work.budget.CheckInterrupt();
		}
		const auto version = GetMemoVersion();
		const auto &snapshot = memo.GetOperatorSnapshot(expression);
		const auto &op = snapshot.GetOperator();
		ImplementationTemplate seed;
		if (!physical.IsValid()) {
			seed = Implement(expression,
			                 EncodeNativePhysicalOperator(implementation, implementation_variant.value_or(false)));
		}
		const auto &children = physical.IsValid() ? memo.GetChildGroups(physical) : seed.children;
		auto definition = physical.IsValid() ? memo.GetPhysicalExpression(physical).op : seed.physical.op;
		auto properties = NativeCandidateProperties({});
		if (definition) {
			if (!definition->AcceptsArity(children.size())) {
				throw InternalException("Invalid native physical input count");
			}
			definition->DeriveLocalProperties(properties);
		}
		const auto &scalar = snapshot.GetScalarProperties([&]() { work.Step(); });
		auto expression_count = scalar.node_count;
		const auto can_push_order = scalar.can_push_order;
		if (!scalar.supported_bindings ||
		    !NativePhysicalPlanBuilder::IsSupported(op, implementation, children.size())) {
			return nullopt;
		}
		auto positional = PositionalInput::NONE;
		if (implementation == NativePhysicalImplementation::POSITIONAL_SCAN) {
			positional = PositionalInput::SCAN;
		} else if (implementation == NativePhysicalImplementation::TABLE_SCAN &&
		           required.positional_input != PositionalInput::NONE) {
			positional = PositionalScanCapability(op.Cast<LogicalGet>());
		} else if (implementation == NativePhysicalImplementation::PROJECTION && !scalar.requires_ordered_execution &&
		           required.positional_input == PositionalInput::SCAN_OR_PROJECTION) {
			positional = PositionalInput::SCAN_OR_PROJECTION;
		}
		if (required.positional_input != PositionalInput::NONE && positional != PositionalInput::SCAN &&
		    positional != required.positional_input) {
			return nullopt;
		}
		if (implementation == NativePhysicalImplementation::LIMITED_DISTINCT) {
			return LimitedDistinct(expression, definition, required, environment, work, resume);
		}
		if (implementation == NativePhysicalImplementation::WINDOW) {
			return Window(expression, definition, required, environment, work, resume);
		}
		if (required.sample_scan_input && !properties.sample_scan_input) {
			return nullopt;
		}
		if (implementation == NativePhysicalImplementation::SAMPLE ||
		    implementation == NativePhysicalImplementation::SAMPLE_SCAN) {
			return Sample(expression, implementation, required, environment, work, definition, resume);
		}
		if (required.filter_scan_input && !properties.filter_scan_input) {
			return nullopt;
		}
		const bool staged_filter = implementation == NativePhysicalImplementation::STAGED_FILTER;
		if (staged_filter && environment.topology.hosts != 1) {
			return nullopt;
		}
		shared_ptr<const NativeTableInOutInputPlan> table_in_out_program;
		if (implementation == NativePhysicalImplementation::TABLE_IN_OUT) {
			table_in_out_program =
			    NativeTableInOutInputPlan::Prepare(context, snapshot.GetChildOutputTypes()[0],
			                                       op.Cast<LogicalGet>().input_table_types, [&]() { work.Step(); });
			expression_count += table_in_out_program->expression_work;
		}
		const bool staged_scan = implementation == NativePhysicalImplementation::STAGED_TABLE_SCAN ||
		                         implementation == NativePhysicalImplementation::LOOKUP_TABLE_SCAN;
		shared_ptr<const TableScanPlan> scan_program;
		if (staged_scan) {
			const auto &get = op.Cast<LogicalGet>();
			const auto callback = implementation == NativePhysicalImplementation::LOOKUP_TABLE_SCAN
			                          ? get.function.get_lookup_scan
			                          : get.function.get_staged_scan;
			if (required.sample_scan_input || environment.topology.hosts != 1 || !callback || !get.bind_data) {
				return nullopt;
			}
			work.budget.CheckInterrupt();
			auto &facts = get.function.get_scan_work ? scan_work_states[get.function.get_scan_work]
			                                         : staged_scan_states[callback];
			scan_program = callback(context, get, facts);
			work.budget.CheckInterrupt();
			if (!scan_program) {
				return nullopt;
			}
		}
		const auto source_kind = definition ? definition->Sources() : NativeSources(op, implementation);
		const bool cte = implementation == NativePhysicalImplementation::MATERIALIZED_CTE;
		const bool recursive = op.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE;
		const bool required_materialization = cte && RequiresCTEMaterialization(environment);
		const bool materialize_cte = cte && implementation_variant.value_or(required_materialization);
		if (required_materialization && !materialize_cte) {
			return nullopt;
		}
		const auto cte_policy =
		    (materialize_cte || recursive) ? CTEExecutionPolicy::MATERIALIZE : CTEExecutionPolicy::ADAPTIVE;
		const bool cte_scan = op.type == LogicalOperatorType::LOGICAL_CTE_REF;
		const idx_t source_child = cte ? 1 : 0;
		const auto cte_id = (cte || recursive) ? op.Cast<LogicalCTE>().table_index : TableIndex();
		if (required.single_source && source_kind == NativeSourceKind::MULTIPLE) {
			return nullopt;
		}
		vector<shared_ptr<const BaseStatistics>> group_statistics;
		shared_ptr<const NativeAggregateRecipe> aggregate_program;
		SearchCandidate result;
		result.physical_operator = EncodeNativePhysicalOperator(implementation, materialize_cte);
		result.expression = expression;
		result.op = definition;
		result.children = children;
		vector<TableIndex> delim_scans;
		if (cte || recursive) {
			result.child_optimization_order = {0, 1};
		} else if (implementation == NativePhysicalImplementation::DELIM_HASH_JOIN) {
			const idx_t producer = op.Cast<LogicalComparisonJoin>().delim_flipped ? 1 : 0;
			result.child_optimization_order = {producer, 1 - producer};
			result.cost.delim_producer = producer;
			delim_scans = statistics.GetDelimScans(expression);
		}
		CandidateLayout scratch;
		auto &layout = resume ? *resume : scratch;
		PrepareOutputLayout(expression, layout, work);
		auto &output_slots = *layout.outputs;
		properties.positional_input = positional;
		if ((implementation == NativePhysicalImplementation::TABLE_SCAN || staged_scan) &&
		    (op.Cast<LogicalGet>().function.get_partition_info ||
		     (implementation == NativePhysicalImplementation::TABLE_SCAN &&
		      NativeRowGroupWorkers(op.Cast<LogicalGet>()) > 1))) {
			properties.partition_source.source = optional_idx(expression.index);
			layout.partitions.resize(layout.columns.size());
			for (auto &i = layout.partition; i < output_slots.GetColumnCount(); i++) {
				work.Step();
				layout.partitions[output_slots.GetTarget(i)] = optional_idx(i);
			}
		}
		PrepareChildRequests(children, layout, work);
		const bool transparent = (definition && definition->PreservesOrder()) || cte;
		const bool partition_transparent = definition && definition->PreservesPartitions();
		const bool partitioned = implementation == NativePhysicalImplementation::PARTITIONED_AGGREGATE;
		if (!required.single_value_partitions.empty() && !partition_transparent) {
			if (implementation != NativePhysicalImplementation::TABLE_SCAN) {
				return nullopt;
			}
			const auto &get = op.Cast<LogicalGet>();
			if (!get.function.get_partition_data) {
				return nullopt;
			}
			auto &positions = layout.partition_input;
			while (positions.size() < required.single_value_partitions.size()) {
				auto slot = required.single_value_partitions[positions.size()];
				work.Step();
				auto position = output_slots.FindSource(slot);
				if (!position.IsValid()) {
					return nullopt;
				}
				positions.push_back(position.GetIndex());
			}
			if (!layout.partitions_checked &&
			    !PhysicalPlanGenerator::HasSingleValuePartitions(context, get, positions)) {
				return nullopt;
			}
			work.budget.CheckInterrupt();
			layout.partitions_checked = true;
			properties.single_value_partitions = required.single_value_partitions;
		}
		const bool ordered = implementation == NativePhysicalImplementation::ORDER ||
		                     implementation == NativePhysicalImplementation::TOP_N;
		auto &input_slots = layout.inputs;
		auto &child_slots = layout.child_slots;
		if ((transparent || ordered) && (children.size() == 1 || cte)) {
			const auto &outputs = snapshot.GetOutputBindings();
			D_ASSERT(child_slots && source_child + 1 == children.size());
			const bool is_projection = implementation == NativePhysicalImplementation::PROJECTION;
			if (transparent) {
				layout.output_to_input.resize(layout.columns.size());
			}
			layout.input_to_output.resize(layout.requests[source_child].columns.size());
			if (is_projection || implementation == NativePhysicalImplementation::FILTER) {
				while (layout.projection.scans.size() < scalar.string_scan_inputs.size()) {
					const auto &scan = scalar.string_scan_inputs[layout.projection.scans.size()];
					const auto slot = input_slots.Require(snapshot, source_child, scan.binding, work);
					layout.projection.scans.push_back(slot);
					if (scan.materializes) {
						layout.projection.materializations.push_back(slot);
					}
				}
			}
			for (auto &i = layout.output; i < outputs.size(); i++) {
				if (!layout.output_paid) {
					work.Step();
					layout.output_paid = true;
				}
				optional_idx raw;
				if (is_projection) {
					const auto &item = *op.expressions[i];
					raw = input_slots.Resolve(snapshot, item, work);
					layout.projection.AddExpression(item);
				} else {
					raw = input_slots.Find(snapshot, source_child, outputs[i], work);
				}
				layout.output_paid = false;
				if (!raw.IsValid()) {
					continue;
				}
				const auto target = output_slots.GetTarget(i);
				if (transparent) {
					layout.output_to_input[target] = raw;
				}
				// Repeated columns use the first canonical output, even after a group permutation.
				auto &output = layout.input_to_output[child_slots->GetTarget(raw.GetIndex())];
				if (!output.IsValid() || target < output.GetIndex()) {
					output = target;
				}
			}
		}

		if (partition_transparent) {
			while (layout.partition_input.size() < required.single_value_partitions.size()) {
				work.Step();
				auto slot = required.single_value_partitions[layout.partition_input.size()];
				if (slot >= layout.output_to_input.size() || !layout.output_to_input[slot].IsValid()) {
					return nullopt;
				}
				const auto raw = layout.output_to_input[slot].GetIndex();
				layout.requests[0].single_value_partitions.push_back(raw);
				layout.partition_input.push_back(child_slots->GetTarget(raw));
			}
		}
		if (partitioned) {
			const auto &groups = op.Cast<LogicalAggregate>().groups;
			auto &keys = layout.requests[0].single_value_partitions;
			while (keys.size() < groups.size()) {
				auto slot = input_slots.Resolve(snapshot, *groups[keys.size()], work);
				if (!slot.IsValid()) {
					return nullopt;
				}
				keys.push_back(slot.GetIndex());
			}
		}

		// Later costing and statistics work can still pause. Keep the original layout for that retry.
		properties.columns = resume ? layout.columns : std::move(layout.columns);
		properties.partition_source.columns = resume ? layout.partitions : std::move(layout.partitions);
		auto child_requests = resume ? layout.requests : std::move(layout.requests);
		auto projection = resume ? layout.projection : std::move(layout.projection);
		auto output_to_input = resume ? layout.output_to_input : std::move(layout.output_to_input);
		auto input_to_output = resume ? layout.input_to_output : std::move(layout.input_to_output);
		if (definition) {
			for (idx_t slot = 0; slot < child_requests.size(); slot++) {
				definition->RequireInput(slot, required, child_requests[slot]);
				if (definition->Role(slot) == cbo::InputRole::BUILD) {
					result.cost.build_child = slot;
				}
			}
		}
		if (source_kind == NativeSourceKind::PROBE &&
		    (!definition || definition->Role(source_child) == cbo::InputRole::INPUT)) {
			child_requests[source_child].single_source = required.single_source;
		}
		vector<idx_t> partition_input;
		if (partition_transparent) {
			partition_input = resume ? layout.partition_input : std::move(layout.partition_input);
		}
		const auto partition_source = memo.GetPartitionedOrderSource(expression);
		if (ordered || partition_source.IsValid()) {
			if (!layout.ordered) {
				layout.ordered = make_uniq<OrderProgress>();
			}
			auto &cursor = *layout.ordered;
			cursor.order.scope = PropertyScope::GLOBAL;
			const auto &source = partition_source.IsValid() ? memo.GetOperatorSnapshot(partition_source) : snapshot;
			const auto &orders = implementation == NativePhysicalImplementation::TOP_N
			                         ? op.Cast<LogicalTopN>().orders
			                         : source.GetOperator().Cast<LogicalOrder>().orders;
			while (!cursor.prefix_complete && cursor.order.keys.size() < orders.size()) {
				auto &key = orders[cursor.order.keys.size()];
				if (!cursor.key_paid) {
					work.Step();
					cursor.key_paid = true;
				}
				optional_idx output;
				if (partition_source.IsValid()) {
					// The partition UNION inherits the visible prefix of its original ORDER.
					if (key.expression->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
						auto binding = key.expression->Cast<BoundColumnRefExpression>().Binding();
						auto slot =
						    cursor.partition_outputs.Find(source.GetOutputBindings(), binding, [&]() { work.Step(); });
						if (slot.IsValid()) {
							output = output_slots.GetTarget(slot.GetIndex());
						}
					}
				} else {
					auto slot = input_slots.Resolve(snapshot, *key.expression, work);
					if (slot.IsValid() && slot.GetIndex() < input_to_output.size()) {
						output = input_to_output[child_slots->GetTarget(slot.GetIndex())];
					}
				}
				cursor.key_paid = false;
				if (!output.IsValid()) {
					cursor.prefix_complete = true;
					break;
				}
				const auto &type = key.expression->GetReturnType();
				cursor.order.keys.push_back(
				    {output.GetIndex(), key.type, key.null_order,
				     type.id() == LogicalTypeId::VARCHAR ? StringType::GetCollation(type) : ""});
			}
			properties.order = resume ? cursor.order : std::move(cursor.order);
		}
		const bool push_order = transparent && can_push_order;
		vector<optional_idx> order_inputs;
		if (push_order) {
			if (partition_transparent) {
				order_inputs = output_to_input;
			} else {
				order_inputs = std::move(output_to_input);
			}
		}
		// Selected children deliver properties in canonical coordinates.
		if (partition_transparent && child_slots && !child_slots->IsIdentity()) {
			auto &mapped = layout.partition_slots;
			mapped.reserve(output_to_input.size());
			while (mapped.size() < output_to_input.size()) {
				work.Step();
				auto slot = output_to_input[mapped.size()];
				mapped.push_back(slot.IsValid() ? optional_idx(child_slots->GetTarget(slot.GetIndex())) : slot);
			}
			output_to_input = resume ? mapped : std::move(mapped);
		}
		result.derive = [this, expression, implementation, definition, arity = children.size(),
		                 properties = std::move(properties), input_to_output = std::move(input_to_output),
		                 output_to_input = std::move(output_to_input), transparent, partition_transparent,
		                 partition_input = std::move(partition_input), source_kind, source_child, cte, cte_scan,
		                 partition_output = required.single_value_partitions](
		                    const RequiredProperties &, const vector<reference<const DerivedProperties>> &selected) {
			auto derived = properties;
			if (definition) {
				definition->DeriveProperties(selected, derived);
			}

			auto sources = NativeChildSourceCapabilities(selected);
			if (!cte && !cte_scan && (sources || source_kind == NativeSourceKind::SINGLE) && selected.size() == arity) {
				SetNativeSourceProperties(
				    derived,
				    DescribeNativeSourceCapabilities(memo.GetOperatorSnapshot(expression).GetOperator(), implementation,
				                                     sources ? *sources : vector<NativePhysicalSourceCapabilities>()),
				    preserve_insertion_order);
			}
			if (cte && selected.size() == 2) {
				auto &query = selected[1].get();
				derived.source_batch_index = query.source_batch_index;
				derived.preserve_source_order = query.preserve_source_order;
				derived.native_source_order = query.native_source_order;
				derived.native_source_batch_index = query.native_source_batch_index;
			}
			if (partition_transparent && !selected.empty() && selected[0].get().partition_source.source.IsValid()) {
				auto &source = selected[0].get().partition_source;
				derived.partition_source.source = source.source;
				derived.partition_source.columns.resize(properties.columns.size());
				bool mapped = false;
				for (idx_t i = 0; i < output_to_input.size(); i++) {
					if (!output_to_input[i].IsValid()) {
						continue;
					}
					auto input = output_to_input[i].GetIndex();
					if (input >= source.columns.size()) {
						throw InternalException("Native partition source lost an input slot");
					}
					derived.partition_source.columns[i] = source.columns[input];
					mapped = mapped || source.columns[input].IsValid();
				}
				if (!mapped) {
					derived.partition_source = NativePartitionSource();
				}
			}
			derived.single_source = source_kind == NativeSourceKind::SINGLE ||
			                        (source_kind == NativeSourceKind::PROBE && selected.size() > source_child &&
			                         selected[source_child].get().single_source);
			if (source_kind == NativeSourceKind::SINGLE) {
				derived.native_single_source = true;
			} else if (source_kind == NativeSourceKind::MULTIPLE) {
				derived.native_single_source = false;
			} else if (selected.size() > source_child) {
				derived.native_single_source = NativeSingleSourceProof(selected[source_child]);
			}
			if (!partition_input.empty() && !selected.empty() &&
			    selected[0].get().single_value_partitions == partition_input) {
				derived.single_value_partitions = partition_output;
			}
			if (transparent && selected.size() > source_child) {
				derived.order.scope = selected[source_child].get().order.scope;
				for (auto key : selected[source_child].get().order.keys) {
					optional_idx output;
					if (key.slot < input_to_output.size()) {
						output = input_to_output[key.slot];
					}
					if (!output.IsValid()) {
						break;
					}
					key.slot = output.GetIndex();
					derived.order.keys.push_back(std::move(key));
				}
			}
			return derived;
		};
		auto estimate = statistics.GetExpressionEstimate(expression);
		result.cost.output = EstimateRelation(estimate);
		const auto rows = result.cost.output.global_rows;
		result.cost.topology = environment.topology;
		auto &cost_inputs = resume ? layout.cost_inputs : result.cost.inputs;
		while (cost_inputs.size() < children.size()) {
			auto child = children[cost_inputs.size()];
			work.Step();
			if (op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY || !projection.scans.empty()) {
				layout.representative_input = statistics.GetGroupStatisticsSnapshot(child);
				const auto child_rows = double(layout.representative_input->estimated_rows);
				cost_inputs.push_back({child_rows, child_rows, layout.representative_input->width_bytes,
				                       !layout.representative_input->rows.IsValid(),
				                       layout.representative_input->has_variable_width});
			} else {
				cost_inputs.push_back(RepresentativeRelation(child));
			}
		}

		if (resume) {
			result.cost.inputs = cost_inputs;
		}
		auto representative_input = resume ? layout.representative_input : std::move(layout.representative_input);
		result.cost.extra_cpu_work =
		    MinValue(std::numeric_limits<double>::max(),
		             double(expression_count) * (result.cost.inputs.empty() ? result.cost.output.local_rows
		                                                                    : result.cost.inputs[0].local_rows));
		shared_ptr<const NativeTopKeyMemory> top_key;
		NativeComparisonJoinWork join_work;
		switch (implementation) {
		case NativePhysicalImplementation::UNION_ALL:
		case NativePhysicalImplementation::UNION_DISTINCT:
		case NativePhysicalImplementation::EXCEPT_ALL:
		case NativePhysicalImplementation::EXCEPT_DISTINCT:
		case NativePhysicalImplementation::INTERSECT_ALL:
		case NativePhysicalImplementation::INTERSECT_DISTINCT: {
			PrepareSetOperationCost(expression, implementation, double(expression_count), work, result.cost,
			                        layout.setop);
			break;
		}
		case NativePhysicalImplementation::RECURSIVE_UNION_ALL:
		case NativePhysicalImplementation::RECURSIVE_UNION:
			result.cost.operation = op.Cast<LogicalRecursiveCTE>().union_all ? CostOperation::RECURSIVE_UNION_ALL
			                                                                 : CostOperation::RECURSIVE_UNION;
			result.cost.cte_policy = cte_policy;
			result.cost.ref_recurring = op.Cast<LogicalRecursiveCTE>().ref_recurring;
			result.cost.recursive_using_key = !op.Cast<LogicalRecursiveCTE>().key_targets.empty();
			if (implementation == NativePhysicalImplementation::RECURSIVE_UNION || result.cost.recursive_using_key) {
				result.cost.aggregate_memory_bytes = 0;
			}
			break;
		case NativePhysicalImplementation::MATERIALIZED_CTE:
			result.cost.operation = CostOperation::CTE;
			result.cost.cte_policy = cte_policy;
			result.cost.memory_check_deferred = cte_policy == CTEExecutionPolicy::ADAPTIVE;
			break;
		case NativePhysicalImplementation::TABLE_SCAN:
		case NativePhysicalImplementation::LOOKUP_TABLE_SCAN:
		case NativePhysicalImplementation::STAGED_TABLE_SCAN: {
			result.cost.operation = CostOperation::SCAN;
			const auto &get = op.Cast<LogicalGet>();
			result.cost.memory_check_deferred = get.function.in_out_function != nullptr;
			if (scan_program) {
				result.cost.scan_work = scan_program->work;
			} else if (environment.topology.hosts == 1 && get.function.get_scan_work && get.bind_data) {
				work.budget.CheckInterrupt();
				auto observed = get.function.get_scan_work(context, get, scan_work_states[get.function.get_scan_work]);
				work.budget.CheckInterrupt();
				if (observed) {
					result.cost.scan_work = *observed;
				}
			}
			if (implementation == NativePhysicalImplementation::TABLE_SCAN && !result.cost.scan_work) {
				PrepareScanStringWork(result.cost, expression, get, environment, work, layout.scan_strings);
				PrepareOptionalScanWork(result.cost, get, work, layout.scan_pruning);
			}
			AccountScanStart(result.cost, implementation);
			break;
		}
		case NativePhysicalImplementation::TABLE_IN_OUT:
			result.cost.operation = CostOperation::TABLE_IN_OUT;
			result.cost.memory_check_deferred = true;
			break;
		case NativePhysicalImplementation::EXPRESSION_SCAN: {
			result.cost.operation = CostOperation::RUNTIME_VALUES;
			result.cost.memory_check_deferred = true;
			const auto workers = HasDummyValuesInput(expression) ? idx_t(1)
			                                                     : MinValue(environment.resources.max_threads,
			                                                                environment.topology.workers_per_host);
			result.cost.fixed_memory_bytes =
			    2 * double(STANDARD_VECTOR_SIZE) * result.cost.output.width_bytes * double(workers);
			break;
		}
		case NativePhysicalImplementation::COLUMN_DATA_SCAN:
			if (op.type == LogicalOperatorType::LOGICAL_EXPRESSION_GET) {
				result.cost.operation = CostOperation::FOLDED_VALUES;
				result.cost.memory_check_deferred = true;
				result.cost.can_spill = true;
				result.cost.fixed_memory_bytes = 2 * double(STANDARD_VECTOR_SIZE) * result.cost.output.width_bytes;
				break;
			}
			DUCKDB_EXPLICIT_FALLTHROUGH;
		case NativePhysicalImplementation::DELIM_SCAN:
		case NativePhysicalImplementation::DUMMY_SCAN:
		case NativePhysicalImplementation::EMPTY_RESULT:
			result.cost.operation = CostOperation::SCAN;
			break;
		case NativePhysicalImplementation::POSITIONAL_SCAN:
			result.cost.operation = CostOperation::POSITIONAL_SCAN;
			break;
		case NativePhysicalImplementation::POSITIONAL_JOIN:
			result.cost.operation = CostOperation::POSITIONAL_JOIN;
			result.cost.variable_state = true;
			break;
		case NativePhysicalImplementation::BLOCKWISE_NL_JOIN:
			result.cost.extra_cpu_work = MinValue(std::numeric_limits<double>::max(),
			                                      result.cost.extra_cpu_work * result.cost.inputs[1].local_rows);
			DUCKDB_EXPLICIT_FALLTHROUGH;
		case NativePhysicalImplementation::CROSS_PRODUCT:
			result.cost.operation = CostOperation::NESTED_LOOP_JOIN;
			result.cost.variable_state = true;
			break;
		case NativePhysicalImplementation::STAGED_FILTER:
		case NativePhysicalImplementation::FILTER:
			result.cost.operation = CostOperation::FILTER;
			if (!projection.scans.empty()) {
				PrepareProjectionWork(result.cost, expression, double(expression_count), projection, environment, work,
				                      nullptr, std::move(representative_input), layout.projection_cost);
			}
			break;
		case NativePhysicalImplementation::PROJECTION: {
			projection.vector_expressions = scalar.batch_projection_nodes;
			projection.fixed_result_bytes = double(scalar.fixed_projection_width) * STANDARD_VECTOR_SIZE;
			result.cost.operation = projection.vector_expressions == scalar.node_count
			                            ? CostOperation::VECTOR_PROJECTION
			                            : CostOperation::PROJECTION;
			PrepareProjectionWork(result.cost, expression, double(expression_count), projection, environment, work,
			                      nullptr, std::move(representative_input), layout.projection_cost);
			break;
		}
		case NativePhysicalImplementation::SECURE_VIEW:
			result.cost.operation = CostOperation::PASS_THROUGH;
			break;
		case NativePhysicalImplementation::PIVOT: {
			const auto &info = op.Cast<LogicalPivot>().bound_pivot;
			result.cost.operation = CostOperation::PIVOT;
			result.cost.pivot_columns = info.pivot_values.size();
			const auto workers = MinValue(
			    native_threads, MinValue(environment.resources.max_threads, environment.topology.workers_per_host));
			auto checkpoint = [&]() {
				work.budget.CheckInterrupt();
			};
			double bytes = 0;
			for (idx_t i = 0; i < info.pivot_values.size(); i++) {
				checkpoint();
				const auto &type = info.types[info.group_count + i];
				auto width = NativeStatisticsView::EstimateTypeWidth(type, result.cost.variable_state, checkpoint);
				bytes = NativeCandidateAdd(bytes, double(info.pivot_values[i].size() + sizeof(idx_t) + sizeof(string)) +
				                                      double(workers) * (width * double(STANDARD_VECTOR_SIZE) +
				                                                         double(ValidityMask::STANDARD_MASK_SIZE)));
			}
			result.cost.fixed_memory_bytes = bytes;
			break;
		}
		case NativePhysicalImplementation::UNNEST:
			result.cost.operation = CostOperation::UNNEST;
			break;
		case NativePhysicalImplementation::RECURSIVE_KEY_JOIN: {
			auto match = MatchRecursiveKeys(expression, work);
			if (environment.topology.hosts != 1 || !match) {
				return nullopt;
			}
			result.cost.operation = CostOperation::RECURSIVE_KEY_JOIN;
			result.cost.recursive_partial_key = match->partial;
			result.cost.can_spill = false;
			// State keys are already normalized. Only the probe extracts keys from each input chunk.
			D_ASSERT(scalar.left_batch_keys >= match->residuals);
			join_work.probe_nodes = scalar.left_key_nodes - match->residuals;
			join_work.probe_batch_keys = scalar.left_batch_keys - match->residuals;
			// Each remaining column comparison runs after the lookup, once per matching pair.
			join_work.residual_nodes = match->residuals;
			result.cost.extra_cpu_work = join_work.Estimate(result.cost);
			break;
		}
		case NativePhysicalImplementation::DELIM_HASH_JOIN:
		case NativePhysicalImplementation::HASH_JOIN: {
			const auto &join = op.Cast<LogicalComparisonJoin>();
			join_work.SetKeys(scalar);
			const auto key_nodes =
			    join_work.probe_nodes + join_work.build_nodes + join.duplicate_eliminated_columns.size();
			D_ASSERT(expression_count >= key_nodes);
			join_work.residual_nodes = expression_count - key_nodes;
			result.cost.operation = CostOperation::HASH_JOIN;
			result.cost.variable_state = true;
			result.cost.extra_cpu_work = join_work.Estimate(result.cost);
			break;
		}
		case NativePhysicalImplementation::ASOF_LOOP_JOIN:
			if (!op.Cast<LogicalComparisonJoin>().HasArbitraryConditions() &&
			    !Settings::Get<AsofLoopJoinThresholdSetting>(context)) {
				return nullopt;
			}
			result.cost.operation = CostOperation::ASOF_LOOP_JOIN;
			join_work.SetKeys(scalar);
			join_work.residual_nodes = expression_count - scalar.left_key_nodes - scalar.right_key_nodes +
			                           op.Cast<LogicalComparisonJoin>().conditions.size();
			result.cost.extra_cpu_work = join_work.Estimate(result.cost);
			result.cost.variable_state = true;
			result.cost.can_spill = false;
			break;
		case NativePhysicalImplementation::ASOF_JOIN:
		case NativePhysicalImplementation::IE_JOIN:
		case NativePhysicalImplementation::PIECEWISE_MERGE_JOIN:
		case NativePhysicalImplementation::NESTED_LOOP_JOIN:
			if (implementation == NativePhysicalImplementation::ASOF_JOIN) {
				result.cost.operation = CostOperation::ASOF_JOIN;
				result.cost.can_spill = false;
			} else if (implementation == NativePhysicalImplementation::PIECEWISE_MERGE_JOIN ||
			           implementation == NativePhysicalImplementation::IE_JOIN) {
				const bool ie = implementation == NativePhysicalImplementation::IE_JOIN;
				result.cost.operation = ie ? CostOperation::IE_JOIN : CostOperation::PIECEWISE_MERGE_JOIN;
				result.cost.range_join_residuals = op.Cast<LogicalComparisonJoin>().conditions.size() - (ie ? 2 : 1);
				result.cost.can_spill = false;
			} else {
				result.cost.operation = CostOperation::NESTED_LOOP_JOIN;
			}
			result.cost.variable_state = true;
			join_work.SetKeys(scalar);
			result.cost.extra_cpu_work = join_work.Estimate(result.cost);
			break;
		case NativePhysicalImplementation::PARTITIONED_AGGREGATE:
		case NativePhysicalImplementation::PERFECT_HASH_AGGREGATE:
		case NativePhysicalImplementation::LIMITED_DISTINCT:
		case NativePhysicalImplementation::HASH_AGGREGATE:
		case NativePhysicalImplementation::UNGROUPED_AGGREGATE: {
			if (resume && !layout.aggregate) {
				layout.aggregate = make_uniq<AggregateCostProgress>();
			}
			aggregate_program = PrepareAggregateCost(expression, implementation, environment, nullptr,
			                                         estimate.grouping_set_rows, work, result.cost, group_statistics,
			                                         std::move(representative_input), layout.aggregate.get());
			if (!aggregate_program) {
				// Selected function and range metadata can differ from the group representative.
				result.cost.memory_check_deferred = true;
				group_statistics.clear();
			}
			break;
		}
		case NativePhysicalImplementation::ORDER: {
			result.cost.operation = CostOperation::SORT;
			auto &order = op.Cast<LogicalOrder>();
			const auto &raw_bindings = snapshot.GetChildOutputBindings()[0];
			auto &cost = layout.ordered->cost;
			if (!cost.ready && !cost.resolver) {
				while (cost.bindings.size() < raw_bindings.size()) {
					work.Step();
					cost.bindings.push_back(raw_bindings[cost.bindings.size()]);
				}
				while (cost.projections.size() < order.projection_map.size()) {
					work.Step();
					cost.projections.push_back(order.projection_map[cost.projections.size()]);
				}
			}
			PrepareSortCost(order.orders, child_requests[0].columns, work, result.cost, cost);
			break;
		}
		case NativePhysicalImplementation::TOP_KEY_FILTER: {
			auto &filter = op.Cast<LogicalTopKeyFilter>();
			if (!layout.top_key) {
				layout.top_key = make_uniq<NativeTopKeyMemoryBuilder>();
			}
			auto &builder = *layout.top_key;
			while (builder.KeyCount() < filter.orders.size()) {
				work.Step();
				builder.AddKey(filter.orders[builder.KeyCount()].expression->GetReturnType());
			}
			top_key = make_shared_ptr<const NativeTopKeyMemory>(
			    builder.Describe(filter.limit, TopKeyWorkers(environment), [&]() { work.Step(); }));
			auto &memory = *top_key;
			result.cost.operation = CostOperation::TOP_KEY_FILTER;
			result.cost.parallel = true;
			result.cost.retained_rows = double(filter.limit);
			result.cost.sort_key_bytes = memory.key_bytes;
			result.cost.fixed_memory_bytes = memory.initial_bytes;
			result.cost.top_key_memory_bytes = memory.peak_bytes;
			result.cost.variable_state = memory.variable_width;
			break;
		}

		case NativePhysicalImplementation::TOP_N: {
			auto &topn = op.Cast<LogicalTopN>();
			result.cost.operation = CostOperation::TOP_N;
			result.cost.retained_rows = NativeCandidateAdd(double(topn.limit), double(topn.offset));
			result.cost.variable_state = true;
			break;
		}
		case NativePhysicalImplementation::STREAMING_LIMIT:
			result.cost.operation = CostOperation::LIMIT;
			break;
		default:
			throw InternalException("Unregistered native physical cost operation");
		}
		result.child_request = [child_requests = std::move(child_requests), output_to_input = std::move(order_inputs),
		                        source_child, cte_id, cte_policy, recursive, delim_scans = std::move(delim_scans),
		                        delim_producer = result.cost.delim_producer,
		                        push_order](idx_t index, const OptimizationContextKey &context_key,
		                                    const vector<shared_ptr<const CostContext>> &previous) {
			const auto &required = context_key.required;
			if (index >= child_requests.size()) {
				throw InternalException("Invalid native physical child request");
			}
			auto request = child_requests[index];
			if (push_order && index == source_child) {
				request.order.scope = required.order.scope;
				for (auto key : required.order.keys) {
					if (key.slot >= output_to_input.size() || !output_to_input[key.slot].IsValid()) {
						request.order = OrderSpec();
						break;
					}
					key.slot = output_to_input[key.slot].GetIndex();
					request.order.keys.push_back(std::move(key));
				}
			}
			ChildOptimizationRequest result(std::move(request));
			if (delim_producer.IsValid() && index != delim_producer.GetIndex()) {
				auto &producer = previous.at(delim_producer.GetIndex());
				if (!producer || !producer->statistics || !producer->baseline_statistics) {
					throw InternalException("Delim consumer needs selected producer statistics");
				}
				auto inputs = context_key.inputs;
				// PrepareStatisticsRequests maps join output slots onto the consumer child.
				inputs.relational = {};
				for (auto scan : delim_scans) {
					inputs.cte_statistics.push_back({scan, producer->statistics, producer->baseline_statistics});
				}
				result.inputs = std::move(inputs);
			}
			if (cte_id.IsValid() && index == 1) {
				if (previous.size() != 2 || !previous[0] || !previous[0]->statistics ||
				    !previous[0]->baseline_statistics) {
					throw InternalException("Native CTE query requires its selected producer statistics pair");
				}
				auto inputs = context_key.inputs;
				if (recursive) {
					inputs.relational = {};
				}
				inputs.cte_statistics.push_back({cte_id, previous[0]->statistics, previous[0]->baseline_statistics});
				inputs.cte_plans.push_back({cte_id, previous[0], cte_policy});
				result.inputs = std::move(inputs);
			}
			return result;
		};
		if (version != GetMemoVersion()) {
			throw InternalException("Memo changed during native physical candidate registration");
		}
		CandidateCompletion completion(std::move(result), estimate.estimated_rows);
		completion.program = AggregateOrSourceProgram(std::move(group_statistics), std::move(aggregate_program),
		                                              scan_program, table_in_out_program);
		completion.projection = std::move(projection);
		completion.expression_count = expression_count;
		completion.join_work = join_work;
		completion.top_key = std::move(top_key);
		return CompleteCandidate(std::move(completion), implementation, required, environment, work, resume);
	}

	SearchCandidate CompleteCandidate(CandidateCompletion &&completion, NativePhysicalImplementation implementation,
	                                  const RequiredProperties &required, const SearchEnvironment &environment,
	                                  NativeCandidateWork &work, optional_ptr<CandidateLayout> resume) {
		try {
			return CompleteCandidate(completion, implementation, required, environment, work,
			                         resume ? &resume->walk : nullptr);
		} catch (const NativeCandidateBudgetExhausted &) {
			if (resume) {
				resume->completion = make_uniq<CandidateCompletion>(std::move(completion));
			}
			throw;
		}
	}

	SearchCandidate CompleteCandidate(CandidateCompletion &cursor, NativePhysicalImplementation implementation,
	                                  const RequiredProperties &required, const SearchEnvironment &environment,
	                                  NativeCandidateWork &work, optional_ptr<Memo::SlotMappingProgress> walk) {
		auto &result = cursor.candidate;
		const auto expression = result.expression;
		const auto &op = memo.GetOperatorSnapshot(expression).GetOperator();
		if (!result.native_parameters) {
			BindNativeParameters(
			    result, Register(expression, implementation, {}, cursor.estimated_rows, work, std::move(cursor.program),
			                     IsAlternateNativePhysicalOperator(result.physical_operator), cursor.registration));
		}
		if (!cursor.cost_ready) {
			// Window supplies its own selected-input cost callback.
			if (!result.finalize) {
				auto units = op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN &&
				                     implementation != NativePhysicalImplementation::BLOCKWISE_NL_JOIN
				                 ? double(op.Cast<LogicalComparisonJoin>().conditions.size())
				                 : double(cursor.expression_count);
				FinalizePlanCost(result, implementation, units, environment, work, std::move(cursor.projection),
				                 cursor.top_key, cursor.sample, cursor.join_work);
			}
			cursor.cost_ready = true;
		}
		// All earlier mappings are complete. Reuse the walk for the reverse statistics coordinates.
		PrepareStatisticsRequests(result, work, walk);
		result.complete_for_template =
		    !HasNativeSourceRequest(required) && (implementation == NativePhysicalImplementation::PROJECTION ||
		                                          implementation == NativePhysicalImplementation::FILTER);
		result.executable = true;
		return std::move(result);
	}

	enum class SourceRequestRouting : uint8_t {
		OWN,
		PASS,
		CTE_QUERY,
		ALL,
		PROBE,
		SAMPLE_BATCH,
		SAMPLE_ORDERED,
		SAMPLE_PARALLEL
	};
	struct SourceRequestVariant {
		SourceRequestRouting routing;
		optional<OrderPreservationType> order;
		optional_idx first_non_insertion;
		optional<bool> single_source;
		optional_idx no_batch_child;
		optional<NativePhysicalSourceCapabilities> cte_producer = nullopt;
		bool materialized_cte = false;
	};

	vector<SourceRequestVariant> SourceVariants(GroupExpressionId expression, const SearchCandidate &candidate,
	                                            NativePhysicalImplementation implementation,
	                                            const RequiredProperties &required,
	                                            const SearchEnvironment &environment, NativeCandidateWork &work) {
		work.Step();
		auto &op = memo.GetOperatorSnapshot(expression).GetOperator();
		auto routing = SourceRequestRouting::OWN;
		switch (implementation) {
		case NativePhysicalImplementation::MATERIALIZED_CTE: {
			vector<SourceRequestVariant> result {
			    {SourceRequestRouting::CTE_QUERY, nullopt, optional_idx(), nullopt, optional_idx()}};
			if (required.native_source_order || required.native_source_batch_index || required.source_batch_index ||
			    required.preserve_source_order) {
				for (auto order : {OrderPreservationType::NO_ORDER, OrderPreservationType::INSERTION_ORDER,
				                   OrderPreservationType::FIXED_ORDER}) {
					for (auto batch : {false, true}) {
						work.Step();
						auto variant = result[0];
						variant.cte_producer = NativePhysicalSourceCapabilities {order, batch};
						result.push_back(std::move(variant));
					}
				}
			}
			if (!RequiresCTEMaterialization(environment)) {
				const auto adaptive_count = result.size();
				for (idx_t index = 0; index < adaptive_count; index++) {
					work.Step();
					auto variant = result[index];
					variant.materialized_cte = true;
					result.push_back(std::move(variant));
				}
			}
			return result;
		}
		case NativePhysicalImplementation::COLUMN_DATA_SCAN:
			if (op.type == LogicalOperatorType::LOGICAL_CTE_REF) {
				return {{routing, nullopt, optional_idx(), nullopt, optional_idx()}};
			}
			break;
		case NativePhysicalImplementation::TOP_KEY_FILTER:
		case NativePhysicalImplementation::STAGED_FILTER:
		case NativePhysicalImplementation::FILTER:
		case NativePhysicalImplementation::PROJECTION:
		case NativePhysicalImplementation::STREAMING_LIMIT:
		case NativePhysicalImplementation::TABLE_IN_OUT:
		case NativePhysicalImplementation::SECURE_VIEW:
		case NativePhysicalImplementation::PIVOT:
		case NativePhysicalImplementation::UNNEST:
		case NativePhysicalImplementation::EXPRESSION_SCAN:
			routing = SourceRequestRouting::PASS;
			break;
		case NativePhysicalImplementation::UNION_ALL:
			routing = SourceRequestRouting::ALL;
			break;
		case NativePhysicalImplementation::RECURSIVE_KEY_JOIN:
		case NativePhysicalImplementation::CROSS_PRODUCT:
			routing = SourceRequestRouting::PROBE;
			break;
		case NativePhysicalImplementation::NESTED_LOOP_JOIN:
			if (candidate.op && candidate.op->Sources() == NativeSourceKind::PROBE) {
				routing = SourceRequestRouting::PROBE;
			}
			break;
		case NativePhysicalImplementation::PIECEWISE_MERGE_JOIN:
		case NativePhysicalImplementation::BLOCKWISE_NL_JOIN:
			if (!PropagatesBuildSide(op.Cast<LogicalJoin>().join_type)) {
				routing = SourceRequestRouting::PROBE;
			}
			break;
		case NativePhysicalImplementation::SAMPLE_SCAN:
		case NativePhysicalImplementation::SAMPLE: {
			auto &options = *op.Cast<LogicalSample>().sample_options;
			if (options.method != SampleMethod::RESERVOIR_SAMPLE &&
			    !(options.method == SampleMethod::SYSTEM_SAMPLE && !options.is_percentage)) {
				return {{SourceRequestRouting::PASS, nullopt, optional_idx(), nullopt, optional_idx()}};
			}
			DerivedProperties facts;
			SetNativeSourceProperties(facts, {OrderPreservationType::INSERTION_ORDER, false}, preserve_insertion_order);
			facts.single_source = true;
			facts.native_single_source = true;
			const bool own_ok = facts.Satisfies(NativeSourceRequest(required), environment.topology);
			if (options.method == SampleMethod::RESERVOIR_SAMPLE) {
				return own_ok ? vector<SourceRequestVariant> {{SourceRequestRouting::OWN, nullopt, optional_idx(),
				                                               nullopt, optional_idx()}}
				              : vector<SourceRequestVariant> {};
			}
			vector<SourceRequestVariant> result;
			if (native_threads > 1 && own_ok) {
				result.push_back(
				    {SourceRequestRouting::SAMPLE_BATCH, nullopt, optional_idx(), nullopt, optional_idx()});
			}
			result.push_back({SourceRequestRouting::SAMPLE_ORDERED, nullopt, optional_idx(), nullopt, optional_idx()});
			if (!required.preserve_source_order) {
				for (auto order : {OrderPreservationType::NO_ORDER, OrderPreservationType::INSERTION_ORDER}) {
					if ((order == OrderPreservationType::INSERTION_ORDER && preserve_insertion_order) ||
					    (required.native_source_order && *required.native_source_order != order)) {
						continue;
					}
					result.push_back(
					    {SourceRequestRouting::SAMPLE_PARALLEL, order, optional_idx(), nullopt, optional_idx()});
				}
			}
			return result;
		}
		case NativePhysicalImplementation::WINDOW: {
			auto program = DescribeWindow(expression, nullptr, work);
			bool blocking = false;
			for (auto &group : program.groups) {
				work.Step();
				blocking = blocking || group.mode != NativeWindowMode::STREAMING;
			}
			if (!blocking) {
				return {{SourceRequestRouting::PASS, nullopt, optional_idx(), nullopt, optional_idx()}};
			}
			DerivedProperties facts;
			SetNativeSourceProperties(facts,
			                          DescribeNativeSourceCapabilities(
			                              op, implementation, {NativePhysicalSourceCapabilities()}, program, work),
			                          preserve_insertion_order);
			facts.single_source = true;
			facts.native_single_source = true;
			vector<SourceRequestVariant> result;
			if (facts.Satisfies(NativeSourceRequest(required), environment.topology)) {
				result.push_back({SourceRequestRouting::OWN, nullopt, optional_idx(), nullopt, optional_idx()});
				result.push_back({SourceRequestRouting::OWN, nullopt, optional_idx(), false, optional_idx()});
			}
			result.push_back({SourceRequestRouting::PASS, nullopt, optional_idx(), true, optional_idx()});
			return result;
		}
		default:
			break;
		}
		if (routing == SourceRequestRouting::PASS) {
			return {{routing, nullopt, optional_idx(), nullopt, optional_idx()}};
		}
		if (routing == SourceRequestRouting::OWN) {
			DerivedProperties facts;
			SetNativeSourceProperties(facts, DescribeNativeSourceCapabilities(op, implementation, {}),
			                          preserve_insertion_order);
			facts.single_source = (candidate.op ? candidate.op->Sources() : NativeSources(op, implementation)) ==
			                      NativeSourceKind::SINGLE;
			facts.native_single_source = facts.single_source;
			return facts.Satisfies(NativeSourceRequest(required), environment.topology)
			           ? vector<SourceRequestVariant> {{routing, nullopt, optional_idx(), nullopt, optional_idx()}}
			           : vector<SourceRequestVariant> {};
		}
		if (routing == SourceRequestRouting::ALL && required.native_single_source && *required.native_single_source) {
			return {};
		}
		vector<OrderPreservationType> orders;
		if (required.native_source_order) {
			orders.push_back(*required.native_source_order);
		} else if (required.preserve_source_order) {
			orders.push_back(OrderPreservationType::FIXED_ORDER);
			if (preserve_insertion_order) {
				orders.push_back(OrderPreservationType::INSERTION_ORDER);
			}
		} else {
			return {{routing, nullopt, optional_idx(), nullopt, optional_idx()}};
		}
		vector<SourceRequestVariant> result;
		auto order_request = NativeSourceRequest(required);
		order_request.native_source_batch_index = nullopt;
		order_request.native_single_source = nullopt;
		for (auto order : orders) {
			work.Step();
			DerivedProperties facts;
			SetNativeSourceProperties(facts, {order, true}, preserve_insertion_order);
			if (!facts.Satisfies(order_request, environment.topology)) {
				continue;
			}
			if (order == OrderPreservationType::INSERTION_ORDER) {
				result.push_back({routing, order, optional_idx(), nullopt, optional_idx()});
			} else {
				for (idx_t i = 0; i < memo.GetChildGroups(expression).size(); i++) {
					work.Step();
					result.push_back({routing, order, optional_idx(i), nullopt, optional_idx()});
				}
			}
		}
		return result;
	}

	vector<SearchCandidate> SourceSeedCandidates(GroupId group, const RequiredProperties &required,
	                                             const SearchEnvironment &environment, NativeCandidateWork &work) {
		vector<SearchCandidate> result;
		if (!SupportsRequest(group, required, environment, work)) {
			return result;
		}
		idx_t descriptors = 0;
		idx_t position = 0;
		while (auto member = work.NextMember(memo, group, position)) {
			const auto expression = *member;
			for (auto implementation : Implementations(expression, work)) {
				idx_t optimization_requests[] = {1, 1};
				auto candidate = Build(expression, implementation, required, environment, work);
				if (!candidate) {
					continue;
				}
				optional<SearchCandidate> materialized_cte;
				if (implementation == NativePhysicalImplementation::MATERIALIZED_CTE &&
				    !RequiresCTEMaterialization(environment)) {
					materialized_cte = Build(expression, implementation, required, environment, work, true);
				}
				for (const auto &variant :
				     SourceVariants(expression, *candidate, implementation, required, environment, work)) {
					const auto &base = variant.materialized_cte ? materialized_cte : candidate;
					if (!base) {
						continue;
					}
					const bool negative_batch =
					    required.native_source_batch_index && !*required.native_source_batch_index;
					auto branches = negative_batch && variant.routing == SourceRequestRouting::ALL
					                    ? base->children.size()
					                    : idx_t(1);
					for (idx_t branch = 0; branch < branches; branch++) {
						work.Step();
						auto size = MaxValue<idx_t>(base->children.size(), 1);
						if (size > 100000 - descriptors) {
							throw InvalidInputException("Native source request alternatives exceed their limit");
						}
						descriptors += size;
						auto selection = variant;
						if (negative_batch && (variant.routing == SourceRequestRouting::ALL ||
						                       variant.routing == SourceRequestRouting::PROBE)) {
							selection.no_batch_child =
							    optional_idx(variant.routing == SourceRequestRouting::ALL ? branch : 0);
						}
						auto choice = *base;
						if (variant.routing == SourceRequestRouting::SAMPLE_ORDERED) {
							auto streaming = Build(expression, implementation, required, environment, work, true);
							if (!streaming) {
								continue;
							}
							choice = std::move(*streaming);
						}
						auto child_request = choice.child_request;
						choice.child_request = [child_request,
						                        selection](idx_t index, const OptimizationContextKey &context_key,
						                                   const vector<shared_ptr<const CostContext>> &previous) {
							const auto &required = context_key.required;
							auto result = child_request(index, context_key, previous);
							auto &request = result.required;
							if (selection.cte_producer && index == 0) {
								request.native_source_order = selection.cte_producer->source_order;
								request.native_source_batch_index = selection.cte_producer->supports_batch_index;
							} else if (selection.routing == SourceRequestRouting::SAMPLE_BATCH) {
								request.preserve_source_order = true;
								request.source_batch_index = true;
								request.native_source_batch_index = true;
							} else if (selection.routing == SourceRequestRouting::SAMPLE_ORDERED ||
							           selection.routing == SourceRequestRouting::SAMPLE_PARALLEL) {
								request.single_source = required.single_source;
								request.source_batch_index = required.source_batch_index;
								request.native_source_batch_index = required.native_source_batch_index;
								request.native_single_source = required.native_single_source;
								request.native_source_order = required.native_source_order;
								if (selection.routing == SourceRequestRouting::SAMPLE_ORDERED) {
									request.preserve_source_order = true;
								} else {
									request.native_source_order = selection.order;
								}
							} else if (selection.routing == SourceRequestRouting::PASS ||
							           (selection.routing == SourceRequestRouting::CTE_QUERY && index == 1)) {
								request.single_source = request.single_source || required.single_source;

								request.source_batch_index = required.source_batch_index;
								request.preserve_source_order = required.preserve_source_order;
								request.native_source_order = required.native_source_order;
								request.native_source_batch_index = required.native_source_batch_index;
								request.native_single_source = required.native_single_source;
							} else if (selection.routing != SourceRequestRouting::OWN &&
							           selection.routing != SourceRequestRouting::CTE_QUERY) {
								const bool batch =
								    required.source_batch_index || required.native_source_batch_index.value_or(false);
								const bool relevant = selection.routing == SourceRequestRouting::ALL || index == 0;
								request.source_batch_index = batch && relevant;
								if (batch && relevant && required.native_source_batch_index) {
									request.native_source_batch_index = true;
								}
								if (selection.routing == SourceRequestRouting::PROBE && index == 0) {
									request.native_single_source = required.native_single_source;
								}
								if (selection.order && (!selection.first_non_insertion.IsValid() ||
								                        index <= selection.first_non_insertion.GetIndex())) {
									request.native_source_order =
									    selection.first_non_insertion.IsValid() &&
									            index == selection.first_non_insertion.GetIndex()
									        ? *selection.order
									        : OrderPreservationType::INSERTION_ORDER;
								}
							}
							if (selection.single_source) {
								if (*selection.single_source) {
									request.single_source = true;
									if (!request.native_single_source) {
										request.native_single_source = true;
									}
								} else {
									request.native_single_source = false;
								}
							}
							if (selection.no_batch_child.IsValid() && index == selection.no_batch_child.GetIndex()) {
								request.native_source_batch_index = false;
							}
							return result;
						};
						choice.optimization_request = optimization_requests[variant.materialized_cte]++;
						result.push_back(std::move(choice));
					}
				}
			}
		}
		auto sort = Sort(group, required, environment, work);
		if (sort) {
			if (descriptors >= 100000) {
				throw InvalidInputException("Native source request alternatives exceed their limit");
			}
			result.push_back(std::move(*sort));
		}
		return result;
	}

	optional<SearchCandidate> Sort(GroupId group, const RequiredProperties &required,
	                               const SearchEnvironment &environment, NativeCandidateWork &work,
	                               optional_ptr<CandidateLayout> resume = nullptr) {
		if (required.order.keys.empty() || !required.single_value_partitions.empty()) {
			return nullopt;
		}

		SortProgress scratch;
		if (resume && !resume->sort)
			resume->sort = make_uniq<SortProgress>();
		auto &cursor = resume ? *resume->sort : scratch;
		auto &columns = cursor.columns;
		auto &collation_functions = cursor.collation_functions;
		if (!cursor.candidate) {
			AppendColumns(group, work, columns);
			auto &enforced_keys = std::get<vector<BoundOrderByNode>>(cursor.program);
			while (enforced_keys.size() < required.order.keys.size()) {
				auto &key = required.order.keys[enforced_keys.size()];
				auto &expression = cursor.expression;
				auto &pending = cursor.pending;
				if (!expression) {
					work.Step();
					if (key.slot >= columns.size()) {
						return nullopt;
					}
					auto comparison_type = columns[key.slot].type;
					if (!key.collation.empty()) {
						if (comparison_type.id() != LogicalTypeId::VARCHAR) {
							return nullopt;
						}
						comparison_type = LogicalType::VARCHAR_COLLATION(key.collation);
					}
					expression = make_uniq<BoundColumnRefExpression>(
					    columns[key.slot].type, ColumnBinding(TableIndex(0), ProjectionIndex(key.slot)));
					ExpressionBinder::PushCollation(context, expression, comparison_type);
					pending.emplace_back(*expression);
				}
				while (!pending.empty()) {
					work.Step();
					auto &current = pending.back().get();
					pending.pop_back();
					if (current.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
						collation_functions = NativeCandidateAdd(collation_functions, 1);
					}
					ExpressionIterator::EnumerateChildren(
					    current, [&](const Expression &child) { pending.emplace_back(child); });
				}
				enforced_keys.emplace_back(key.direction, key.null_order, std::move(expression));
			}
			auto properties = NativeCandidateProperties(columns);
			auto definition = make_shared_ptr<cbo::PhysicalOrderEnforcer>(
			    EncodeNativePhysicalOperator(NativePhysicalImplementation::ORDER), required.order);
			definition->DeriveLocalProperties(properties);
			SetNativeSourceProperties(properties, {OrderPreservationType::FIXED_ORDER, true}, preserve_insertion_order);
			if (!properties.Satisfies(required, environment.topology)) {
				return nullopt;
			}
			cursor.candidate.emplace();
			auto &result = *cursor.candidate;
			result.physical_operator = EncodeNativePhysicalOperator(NativePhysicalImplementation::ORDER);
			result.expression = memo.GetRepresentativeExpressionId(group);
			result.children = {group};
			result.enforcer = true;
			result.op = definition;
			RequiredProperties child;
			definition->RequireInput(0, required, child);
			child.columns = columns;
			result.child_request = [child](idx_t index, const OptimizationContextKey &,
			                               const vector<shared_ptr<const CostContext>> &) {
				if (index) {
					throw InternalException("Invalid native sort enforcer child");
				}
				return ChildOptimizationRequest(child);
			};
			result.derive = [properties](const RequiredProperties &,
			                             const vector<reference<const DerivedProperties>> &) {
				return properties;
			};
			auto estimate = statistics.GetExpressionEstimate(result.expression);
			result.cost.operation = CostOperation::SORT;
			result.cost.output = EstimateRelation(estimate);
			result.cost.extra_cpu_work =
			    MinValue(std::numeric_limits<double>::max(), collation_functions * result.cost.output.global_rows);
			result.cost.inputs = {result.cost.output};

			cursor.estimated_rows = estimate.estimated_rows;
		}
		auto &result = *cursor.candidate;
		if (!cursor.cost.ready) {
			if (!cursor.cost.resolver) {
				while (cursor.cost.bindings.size() < columns.size()) {
					work.Step();
					cursor.cost.bindings.emplace_back(TableIndex(0), ProjectionIndex(cursor.cost.bindings.size()));
				}
			}
			PrepareSortCost(std::get<vector<BoundOrderByNode>>(cursor.program), columns, work, result.cost,
			                cursor.cost);
			result.cost.topology = environment.topology;
		}
		if (!result.native_parameters) {
			BindNativeParameters(result, Register(result.expression, NativePhysicalImplementation::ORDER,
			                                      required.order, cursor.estimated_rows, work,
			                                      std::move(cursor.program), false, cursor.registration));
		}
		FinalizePlanCost(result, NativePhysicalImplementation::ORDER, collation_functions, environment, work, {});
		PrepareStatisticsRequests(result, work);
		result.executable = true;
		return std::move(result);
	}

	bool SupportsRequest(GroupId group, const RequiredProperties &required, const SearchEnvironment &environment,
	                     NativeCandidateWork &work, optional_ptr<idx_t> validated = nullptr) const {
		work.budget.CheckInterrupt();
		if (!validated || !*validated) {
			required.Validate(environment.topology);
		}
		const auto properties = NativeCandidateProperties({});
		if (environment.topology.hosts != 1 || !properties.rewindability.Satisfies(required.rewindability) ||
		    !properties.distribution.Satisfies(required.distribution)) {
			return false;
		}
		const auto layout = memo.GetOutputLayout(group, [&] { work.Step(); });
		idx_t local = 0;
		auto &position = validated ? *validated : local;
		for (; position < required.columns.size(); position++) {
			auto &column = required.columns[position];
			work.Step();
			if (column.slot >= layout.GetColumnCount() ||
			    !column.type.EqualsIncludingCollation(layout.GetType(column.slot))) {
				return false;
			}
		}
		return true;
	}
	SearchCandidateBatch Prepare(GroupId group, GroupExpressionId physical_expression,
	                             const RequiredProperties &required, const SearchEnvironment &environment,
	                             SearchBudget &budget);
};

bool NativePhysicalCandidateProvider::HasImplementation(const LogicalOperator &op) {
	for (auto implementation : NativeImplementations(DefaultImplementationRules(), op, op.children.size())) {
		if (NativePhysicalPlanBuilder::IsSupported(op, implementation, op.children.size())) {
			return true;
		}
	}
	return false;
}

NativePhysicalCandidateProvider::NativePhysicalCandidateProvider(ClientContext &context, const Memo &memo,
                                                                 NativeStatisticsProvider &statistics)
    : NativePhysicalCandidateProvider(context, memo, statistics, DefaultImplementationRules()) {
}

NativePhysicalCandidateProvider::NativePhysicalCandidateProvider(ClientContext &context, const Memo &memo,
                                                                 NativeStatisticsProvider &statistics,
                                                                 const NativeRuleRegistry &registry)
    : state(make_uniq<State>(context, memo, statistics, registry)) {
}
NativePhysicalCandidateProvider::~NativePhysicalCandidateProvider() {
}
idx_t NativePhysicalCandidateProvider::GetVersion() const {
	return state->GetVersion();
}
OptimizationLevel NativePhysicalCandidateProvider::GetOptimizationLevel(GroupExpressionId expression,
                                                                        PhysicalOperatorId implementation) const {
	if (implementation.index >= cbo::UnaryPublication::FIRST_FAMILY) {
		return OptimizationLevel::LOW;
	}
	auto kind = DecodeNativePhysicalOperator(implementation);
	if (kind == NativePhysicalImplementation::DELIM_HASH_JOIN || kind == NativePhysicalImplementation::HASH_JOIN ||
	    kind == NativePhysicalImplementation::HASH_AGGREGATE ||
	    kind == NativePhysicalImplementation::PERFECT_HASH_AGGREGATE) {
		return OptimizationLevel::HIGH;
	}
	return OptimizationLevel::LOW;
}
StatisticsVersion NativePhysicalCandidateProvider::GetStatisticsVersion() const {
	return state->statistics.GetVersion();
}
vector<PropertyColumn> NativePhysicalCandidateProvider::GetOutputColumns(GroupId group, SearchBudget &budget) {
	NativeCandidateWork work {budget, true};
	return state->Columns(state->memo.ResolveGroup(group), work);
}
const NativeCandidateParameters &
NativePhysicalCandidateProvider::GetParameters(const SearchCandidate &candidate) const {
	const auto &parameters = state->ValidateParameters(candidate.native_parameters, candidate.implementation);
	if (parameters.expression != candidate.expression || parameters.physical_operator != candidate.physical_operator) {
		throw InternalException("Native candidate belongs to different implementation parameters");
	}
	return parameters;
}

const NativeCandidateParameters &
NativePhysicalCandidateProvider::GetParameters(const FinalizedCandidate &candidate) const {
	return state->ValidateParameters(candidate.native_parameters, candidate.implementation);
}

const NativeCandidateParameters &NativePhysicalCandidateProvider::GetParameters(const CostContext &selected) const {
	return state->Parameters(selected);
}

optional<SearchCandidate> NativePhysicalCandidateProvider::GetSeedCandidate(GroupId group,
                                                                            const RequiredProperties &required,
                                                                            const SearchEnvironment &environment,
                                                                            SearchBudget &budget) {
	NativeCandidateWork work {budget, true};
	group = state->memo.ResolveGroup(group);
	if (!state->SupportsRequest(group, required, environment, work)) {
		return nullopt;
	}
	if (HasNativeSourceRequest(required)) {
		auto candidates = state->SourceSeedCandidates(group, required, environment, work);
		return candidates.empty() ? nullopt : optional<SearchCandidate>(std::move(candidates[0]));
	}
	auto expression = state->memo.GetRepresentativeExpressionId(group);
	for (auto implementation : state->Implementations(expression, work)) {
		auto candidate = state->Build(expression, implementation, required, environment, work);
		if (candidate &&
		    (state->memo.GetOperatorSnapshot(expression).GetOperator().type == LogicalOperatorType::LOGICAL_CTE_REF ||
		     required.order.keys.empty() ||
		     candidate->derive(required, {}).Satisfies(required, environment.topology))) {
			return candidate;
		}
	}
	return state->Sort(group, required, environment, work);
}
vector<SearchCandidate> NativePhysicalCandidateProvider::GetSeedCandidates(GroupId group,
                                                                           const RequiredProperties &required,
                                                                           const SearchEnvironment &environment,
                                                                           SearchBudget &budget) {
	vector<SearchCandidate> result;
	if (HasNativeSourceRequest(required)) {
		NativeCandidateWork work {budget, true};
		return state->SourceSeedCandidates(state->memo.ResolveGroup(group), required, environment, work);
	}
	auto first = GetSeedCandidate(group, required, environment, budget);
	if (!first) {
		return result;
	}
	const auto first_kind = GetParameters(*first).implementation;
	const auto first_expression = state->memo.GetRepresentativeExpressionId(state->memo.ResolveGroup(group));
	if (state->memo.GetOperatorSnapshot(first_expression).GetOperator().type == LogicalOperatorType::LOGICAL_CTE_REF) {
		result.push_back(std::move(*first));
		NativeCandidateWork work {budget, true};
		auto sort = state->Sort(group, required, environment, work);
		if (sort) {
			result.push_back(std::move(*sort));
		}
		return result;
	}
	const bool adaptive_cte = first_kind == NativePhysicalImplementation::MATERIALIZED_CTE &&
	                          first->cost.cte_policy == CTEExecutionPolicy::ADAPTIVE;
	const bool needs_alternatives =
	    first->cost.memory_check_deferred || first_kind == NativePhysicalImplementation::LIMITED_DISTINCT ||
	    first_kind == NativePhysicalImplementation::SAMPLE_SCAN || first_kind == NativePhysicalImplementation::SAMPLE ||
	    first_kind == NativePhysicalImplementation::POSITIONAL_SCAN;
	result.push_back(std::move(*first));
	if (!needs_alternatives) {
		return result;
	}
	NativeCandidateWork work {budget, true};
	group = state->memo.ResolveGroup(group);
	auto expression = state->memo.GetRepresentativeExpressionId(group);
	for (auto implementation : state->Implementations(expression, work)) {
		work.Step();
		if (implementation == NativePhysicalImplementation::SAMPLE ||
		    implementation == NativePhysicalImplementation::SAMPLE_SCAN) {
			auto streaming = state->Build(expression, implementation, required, environment, work, true);
			if (streaming) {
				result.push_back(std::move(*streaming));
			}
		}
		const bool materialized_cte = implementation == first_kind && adaptive_cte;
		if (implementation == first_kind && !materialized_cte) {
			continue;
		}
		auto candidate = state->Build(expression, implementation, required, environment, work,
		                              materialized_cte ? optional<bool>(true) : nullopt);
		if (candidate && (required.order.keys.empty() ||
		                  candidate->derive(required, {}).Satisfies(required, environment.topology))) {
			result.push_back(std::move(*candidate));
		}
	}
	return result;
}

shared_ptr<const cbo::PhysicalOperator>
NativePhysicalCandidateProvider::CreateOperator(GroupExpressionId expression, PhysicalOperatorId implementation) const {
	return state->Implement(expression, implementation).physical.op;
}

bool NativePhysicalCandidateProvider::AppendImplementationTemplates(GroupExpressionId expression, SearchBudget &budget,
                                                                    ImplementationTemplateCursor &cursor) {
	idx_t position = 0;
	NativeCandidateWork work {budget, false};
	try {
		const auto version = state->GetVersion();
		for (auto implementation : state->Implementations(expression, work)) {
			const auto variants = implementation == NativePhysicalImplementation::SAMPLE ||
			                              implementation == NativePhysicalImplementation::SAMPLE_SCAN ||
			                              implementation == NativePhysicalImplementation::MATERIALIZED_CTE
			                          ? idx_t(2)
			                          : idx_t(1);
			for (idx_t variant = 0; variant < variants; variant++) {
				if (position++ < cursor.expressions.size()) {
					continue;
				}
				work.Step();
				auto alternative = state->Implement(expression, EncodeNativePhysicalOperator(implementation, variant));
				auto &physical = alternative.physical;
				physical.implementation_version = version;
				physical.optimization_level = GetOptimizationLevel(expression, physical.implementation);
				cursor.expressions.push_back(std::move(alternative));
			}
		}
		idx_t published = 0;
		for (const auto &rule : state->registry.Implementations()) {
			if (!rule.publication || !rule.Matches(state->memo.GetOperatorSnapshot(expression).GetOperator(),
			                                       state->memo.GetChildGroups(expression).size())) {
				continue;
			}
			for (idx_t index = 0; index < rule.publication->versions.size(); index++) {
				if (published++ < cursor.next_input) {
					continue;
				}
				auto alternative = state->Publish(rule.publication, index, expression, work);
				work.Step();
				if (alternative) {
					cursor.expressions.push_back(std::move(*alternative));
				}
				cursor.next_input++;
			}
		}
	} catch (const NativeCandidateBudgetExhausted &) {
		return false;
	}
	return true;
}

SearchCandidateBatch NativePhysicalCandidateProvider::State::Prepare(GroupId group,
                                                                     GroupExpressionId physical_expression,
                                                                     const RequiredProperties &required,
                                                                     const SearchEnvironment &environment,
                                                                     SearchBudget &budget) {
	NativeCandidateWork work {budget, false};
	SearchCandidateBatch result;
	auto saved = std::move(suspended);
	const auto version = GetVersion();
	if (saved &&
	    (saved->group != group || saved->version != version || saved->physical != physical_expression ||
	     saved->budget.get() != &budget || !(saved->required == required) || !(saved->environment == environment))) {
		saved.reset();
	}
	const bool resumable = budget.HasLocalLimit() && !budget.HasThrowingWorkLimit();
	idx_t validated = saved ? saved->validated : 0;
	optional<CandidateLayout> scratch;
	optional_ptr<CandidateLayout> progress;
	if (saved) {
		progress = saved->layout;
	} else if (resumable) {
		scratch.emplace();
		progress = *scratch;
	}
	try {
		optional_ptr<const PhysicalExpressionDescriptor> physical;
		if (physical_expression.IsValid()) {
			physical = memo.GetPhysicalExpression(physical_expression);
			if (physical->implementation_version != version) {
				throw InternalException("Invalid native implementation template");
			}
		}
		if (!SupportsRequest(group, required, environment, work, validated)) {
			return result;
		}
		optional<SearchCandidate> candidate;

		if (physical && physical->op && physical->op->TryCast<cbo::PublishedOperator>()) {
			CandidateLayout temporary;
			candidate = PreparePublication(*physical, work, progress ? *progress : temporary, required);
		} else if (!physical || physical->enforcer) {
			if (physical &&
			    (DecodeNativePhysicalOperator(physical->implementation) != NativePhysicalImplementation::ORDER ||
			     !(physical->order == required.order))) {
				throw InternalException("Foreign native enforcer template");
			}
			candidate = Sort(group, required, environment, work, progress);
			if (candidate && physical) {
				if (!physical->op || !candidate->op->Matches(*physical->op)) {
					throw InternalException("Foreign native order definition");
				}
				candidate->op = physical->op;
			}
		} else {
			auto expression = physical->origin;
			auto implementation = DecodeNativePhysicalOperator(physical->implementation);
			auto alternatives = Implementations(expression, work);
			if (std::find(alternatives.begin(), alternatives.end(), implementation) == alternatives.end()) {
				throw InternalException("Foreign native implementation template");
			}
			candidate =
			    Build(expression, implementation, required, environment, work,
			          IsAlternateNativePhysicalOperator(physical->implementation), progress, physical_expression);
		}
		if (candidate) {
			if (physical) {
				if (candidate->enforcer != physical->enforcer ||
				    candidate->physical_operator != physical->implementation ||
				    candidate->children != memo.GetChildGroups(physical_expression)) {
					throw InternalException("Native recipe differs from its implementation template");
				}
				candidate->physical_expression = physical_expression;
			}
			result.candidates.push_back(std::move(*candidate));
		}
	} catch (const NativeCandidateBudgetExhausted &) {
		if (resumable) {
			if (!saved) {
				saved = make_uniq<Preparation>();
				saved->group = group;
				saved->version = version;
				saved->physical = physical_expression;
				saved->budget = budget;
				saved->required = required;
				saved->environment = environment;
				saved->layout = std::move(*scratch);
			}
			saved->validated = validated;
			suspended = std::move(saved);
		}
		result.complete = false;
	}
	return result;
}

SearchCandidateBatch NativePhysicalCandidateProvider::PrepareCandidate(GroupExpressionId physical_expression,
                                                                       const RequiredProperties &required,
                                                                       const SearchEnvironment &environment,
                                                                       SearchBudget &budget) {
	auto origin = state->memo.GetPhysicalExpression(physical_expression).origin;
	auto group = state->memo.ResolveGroup(state->memo.GetExpressionGroup(origin));
	return state->Prepare(group, physical_expression, required, environment, budget);
}

SearchCandidateBatch NativePhysicalCandidateProvider::GetEnforcers(const CostContext &selected, SearchBudget &budget) {
	auto group = selected.key.group;
	auto &required = selected.key.required;
	auto &environment = selected.key.environment;
	if (selected.properties.Satisfies(required, environment.topology)) {
		return {};
	}
	return state->Prepare(state->memo.ResolveGroup(group), GroupExpressionId(), required, environment, budget);
}
vector<vector<idx_t>> NativePhysicalCandidateProvider::GetUniqueSets(GroupId group, SearchBudget &budget) {
	state->GetVersion();
	state->statistics.GetVersion();
	NativeCandidateWork work {budget, true};
	State::UniqueWalk walk;
	return state->UniqueSets(group, work, 0, walk, walk.root);
}

optional<vector<column_t>> NativePhysicalCandidateProvider::GetSingleValuePartitionColumns(const CostContext &input,
                                                                                           const vector<idx_t> &columns,
                                                                                           SearchBudget &budget) {
	return state->PartitionColumns(input, columns, budget);
}

NativePhysicalSourceCapabilities NativePhysicalCandidateProvider::GetSourceCapabilities(const CostContext &input,
                                                                                        SearchBudget &budget,
                                                                                        bool initial) const {
	NativeCandidateWork work {budget, initial};
	const auto implementation_version = state->GetVersion();
	const auto statistics_version = state->statistics.GetVersion();
	idx_t nodes = 0;
	std::function<NativePhysicalSourceCapabilities(const CostContext &, idx_t)> describe;
	describe = [&](const CostContext &selected, idx_t depth) -> NativePhysicalSourceCapabilities {
		work.Step();
		if (depth >= 1000 || ++nodes > 100000) {
			throw InvalidInputException("Selected native source graph exceeds its limit");
		}
		if (selected.key.implementations != implementation_version ||
		    !(selected.key.statistics == statistics_version)) {
			throw InternalException("Stale native source selection");
		}
		auto &recipe = GetParameters(selected);
		const auto expected_children =
		    selected.enforcer ? idx_t(1) : state->memo.GetChildGroups(recipe.expression).size();
		if (selected.children.size() != expected_children || selected.expression != recipe.expression) {
			throw InternalException("Selected native source graph has a different recipe or arity");
		}
		vector<NativePhysicalSourceCapabilities> children;
		for (auto &child : selected.children) {
			if (!child) {
				throw InternalException("Selected native source graph has a missing child");
			}
			children.push_back(describe(*child, depth + 1));
		}
		if (selected.enforcer) {
			if (recipe.implementation != NativePhysicalImplementation::ORDER) {
				throw InternalException("Selected native source enforcer is not a sort");
			}
			return {OrderPreservationType::FIXED_ORDER, true};
		}
		auto &op = state->memo.GetOperatorSnapshot(recipe.expression).GetOperator();
		if (op.type == LogicalOperatorType::LOGICAL_CTE_REF) {
			auto cte = state->CTEBinding(selected);
			if (!cte) {
				throw InvalidInputException("Native CTE source capabilities require a selected producer");
			}
			if (state->statistics.IsRecursiveCTEReference(recipe.expression)) {
				return {OrderPreservationType::INSERTION_ORDER, false};
			}
			return state->CTESourceCapabilities(describe(*cte->producer, depth + 1), cte->execution_policy);
		}
		if (recipe.publication) {
			return children.at(0);
		}
		if (auto window = recipe.GetProgram<NativeWindowRecipe>()) {
			auto program = window->Copy();
			return DescribeNativeSourceCapabilities(op, recipe.implementation, children, program, work);
		}
		if (auto sample = recipe.GetProgram<NativeSampleRecipe>()) {
			auto program = sample->Copy();
			return DescribeNativeSourceCapabilities(op, recipe.implementation, children, nullptr, work, program);
		}
		return DescribeNativeSourceCapabilities(op, recipe.implementation, children);
	};
	auto result = describe(input, 0);
	if (state->GetVersion() != implementation_version || !(state->statistics.GetVersion() == statistics_version)) {
		throw InternalException("Stale native source metadata");
	}
	return result;
}

} // namespace duckdb

namespace duckdb {
optional<RequiredProperties> NativePhysicalCandidateProvider::GetCTEProducerRequest(const CostContext &selected,
                                                                                    SearchBudget &budget) {
	if (selected.enforcer || state->memo.GetOperatorSnapshot(selected.expression).GetOperator().type !=
	                             LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
		return nullopt;
	}
	NativeCandidateWork work {budget, false};
	const auto version = state->GetVersion();
	auto saved = std::move(state->cte_request);
	if (saved && (saved->budget.get() != &budget || saved->version != version || saved->id != selected.id ||
	              saved->expression != selected.expression || saved->physical != selected.physical_expression ||
	              saved->children != selected.children)) {
		saved.reset();
	}
	State::CTERequestProgress scratch;
	try {
		return state->CTEProducerRequest(selected, work, saved ? *saved : scratch);
	} catch (const NativeCandidateBudgetExhausted &) {
		if (selected.id.IsValid() && budget.HasLocalLimit() && !budget.HasThrowingWorkLimit()) {
			if (!saved) {
				saved = make_uniq<State::CTERequestProgress>(std::move(scratch));
				saved->budget = budget;
				saved->version = version;
				saved->id = selected.id;
				saved->expression = selected.expression;
				saved->physical = selected.physical_expression;
			}
			state->cte_request = std::move(saved);
		}
		return nullopt;
	}
}
} // namespace duckdb
