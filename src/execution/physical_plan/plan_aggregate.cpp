#include "duckdb/main/settings.hpp"
#include "duckdb/execution/operator/filter/physical_filter.hpp"
#include "duckdb/selfevol/runtime/projection_experiment.hpp"
#include "duckdb/function/partition_stats.hpp"

#include "duckdb/execution/operator/aggregate/physical_hash_aggregate.hpp"
#include "duckdb/execution/operator/aggregate/physical_perfecthash_aggregate.hpp"
#include "duckdb/execution/operator/aggregate/physical_ungrouped_aggregate.hpp"
#include "duckdb/execution/operator/aggregate/physical_partitioned_aggregate.hpp"
#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/execution/operator/scan/physical_table_scan.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/function/aggregate_state_serialization.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/function/scalar/generic_common.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/execution/aggregate_plan.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

namespace duckdb {

static uint32_t RequiredBitsForValue(uint32_t n) {
	idx_t required_bits = 0;
	while (n > 0) {
		n >>= 1;
		required_bits++;
	}
	return UnsafeNumericCast<uint32_t>(required_bits);
}

template <class T>
hugeint_t GetRangeHugeint(const BaseStatistics &nstats) {
	return Hugeint::Convert(NumericStats::GetMax<T>(nstats)) - Hugeint::Convert(NumericStats::GetMin<T>(nstats));
}

bool PhysicalPlanGenerator::CanUsePartitionedAggregate(const LogicalAggregate &op) {
	if (op.groups.empty() || op.grouping_sets.size() > 1 || !op.grouping_functions.empty()) {
		return false;
	}
	for (auto &expression : op.expressions) {
		auto &aggregate = expression->Cast<BoundAggregateExpression>();
		if (aggregate.IsDistinct() || !aggregate.Function().GetStateClusterUpdateCallback()) {
			return false;
		}
	}
	return true;
}

static bool CheckSingleValuePartitions(ClientContext &context, const BaseTableFunction &function,
                                       optional_ptr<const FunctionData> bind_data,
                                       const vector<ColumnIndex> &column_ids, const vector<idx_t> &projection_ids,
                                       vector<column_t> &partition_columns) {
	if (!function.get_partition_info) {
		return false;
	}
	vector<column_t> base_columns;
	if (!function.projection_pushdown) {
		base_columns = partition_columns;
	} else {
		for (auto &column : partition_columns) {
			if (!projection_ids.empty()) {
				if (column >= projection_ids.size()) {
					return false;
				}
				column = projection_ids[column];
			}
			if (column >= column_ids.size()) {
				return false;
			}
			base_columns.push_back(column_ids[column].GetPrimaryIndex());
		}
	}
	TableFunctionPartitionInput input(bind_data, base_columns);
	return function.get_partition_info(context, input) == TablePartitionInfo::SINGLE_VALUE_PARTITIONS;
}

bool PhysicalPlanGenerator::HasSingleValuePartitions(ClientContext &context, const LogicalGet &get,
                                                     const vector<idx_t> &output_columns) {
	vector<column_t> source_columns;
	return HasSingleValuePartitions(context, get, output_columns, source_columns);
}

bool PhysicalPlanGenerator::HasSingleValuePartitions(ClientContext &context,
                                                     const vector<unique_ptr<Expression>> &partitions,
                                                     PhysicalOperator &child, vector<column_t> &partition_columns) {
	// check if the source is partitioned by the aggregate columns
	// figure out the columns we are grouping by
	for (auto &group_expr : partitions) {
		// only support bound reference here
		if (group_expr->GetExpressionType() != ExpressionType::BOUND_REF) {
			return false;
		}
		auto &ref = group_expr->Cast<BoundReferenceExpression>();
		partition_columns.push_back(ref.Index());
	}
	// traverse the children of the aggregate to find the source operator
	reference<PhysicalOperator> child_ref(child);
	while (child_ref.get().type != PhysicalOperatorType::TABLE_SCAN) {
		auto &child_op = child_ref.get();
		switch (child_op.type) {
		case PhysicalOperatorType::PROJECTION: {
			// recompute partition columns
			auto &projection = child_op.Cast<PhysicalProjection>();
			vector<column_t> new_columns;
			for (auto &partition_col : partition_columns) {
				// we only support bound reference here
				auto &expr = projection.select_list[partition_col];
				if (expr->GetExpressionType() != ExpressionType::BOUND_REF) {
					return false;
				}
				auto &ref = expr->Cast<BoundReferenceExpression>();
				new_columns.push_back(ref.Index());
			}
			// continue into child node with new columns
			partition_columns = std::move(new_columns);
			child_ref = child_op.children[0];
			break;
		}
		case PhysicalOperatorType::FILTER:
		case PhysicalOperatorType::TOP_KEY_FILTER:
			// these operators only remove rows and forward every column: continue into child operators
			child_ref = child_op.children[0];
			break;
		default:
			// unsupported operator for partition pass-through
			return false;
		}
	}
	auto &table_scan = child_ref.get().Cast<PhysicalTableScan>();
	return CheckSingleValuePartitions(context, table_scan.function, table_scan.bind_data.get(), table_scan.column_ids,
	                                  table_scan.projection_ids, partition_columns);
}

bool PhysicalPlanGenerator::CanUsePerfectHashAggregate(ClientContext &context, LogicalAggregate &op,
                                                       vector<idx_t> &bits_per_group) {
	op.group_stats.resize(op.groups.size());
	bits_per_group.clear();
	if (op.grouping_sets.size() > 1 || !op.grouping_functions.empty()) {
		return false;
	}
	idx_t perfect_hash_bits = 0;
	for (idx_t group_idx = 0; group_idx < op.groups.size(); group_idx++) {
		auto &group = op.groups[group_idx];
		auto &stats = op.group_stats[group_idx];

		switch (group->GetReturnType().InternalType()) {
		case PhysicalType::INT8:
		case PhysicalType::INT16:
		case PhysicalType::INT32:
		case PhysicalType::INT64:
		case PhysicalType::UINT8:
		case PhysicalType::UINT16:
		case PhysicalType::UINT32:
		case PhysicalType::UINT64:
			break;
		default:
			// we only support simple integer types for perfect hashing
			return false;
		}
		// check if the group has stats available
		auto &group_type = group->GetReturnType();
		if (!stats) {
			// no stats, but we might still be able to use perfect hashing if the type is small enough
			// for small types we can just set the stats to [type_min, type_max]
			switch (group_type.InternalType()) {
			case PhysicalType::INT8:
			case PhysicalType::INT16:
			case PhysicalType::UINT8:
			case PhysicalType::UINT16:
				break;
			default:
				// type is too large and there are no stats: skip perfect hashing
				return false;
			}
			// construct stats with the min and max value of the type
			stats = NumericStats::CreateUnknown(group_type).ToUnique();
			NumericStats::SetMin(*stats, Value::MinimumValue(group_type));
			NumericStats::SetMax(*stats, Value::MaximumValue(group_type));
		}
		auto &nstats = *stats;

		if (!NumericStats::HasMinMax(nstats)) {
			return false;
		}

		if (NumericStats::Max(*stats) < NumericStats::Min(*stats)) {
			// May result in underflow
			return false;
		}

		// we have a min and a max value for the stats: use that to figure out how many bits we have
		// we add two here, one for the NULL value, and one to make the computation one-indexed
		// (e.g. if min and max are the same, we still need one entry in total)
		hugeint_t range_h;
		switch (group_type.InternalType()) {
		case PhysicalType::INT8:
			range_h = GetRangeHugeint<int8_t>(nstats);
			break;
		case PhysicalType::INT16:
			range_h = GetRangeHugeint<int16_t>(nstats);
			break;
		case PhysicalType::INT32:
			range_h = GetRangeHugeint<int32_t>(nstats);
			break;
		case PhysicalType::INT64:
			range_h = GetRangeHugeint<int64_t>(nstats);
			break;
		case PhysicalType::UINT8:
			range_h = GetRangeHugeint<uint8_t>(nstats);
			break;
		case PhysicalType::UINT16:
			range_h = GetRangeHugeint<uint16_t>(nstats);
			break;
		case PhysicalType::UINT32:
			range_h = GetRangeHugeint<uint32_t>(nstats);
			break;
		case PhysicalType::UINT64:
			range_h = GetRangeHugeint<uint64_t>(nstats);
			break;
		default:
			throw InternalException("Unsupported type for perfect hash (should be caught before)");
		}

		uint64_t range;
		if (!Hugeint::TryCast(range_h, range)) {
			return false;
		}

		// bail out on any range bigger than 2^32
		if (range >= NumericLimits<int32_t>::Maximum()) {
			return false;
		}

		range += 2;
		// figure out how many bits we need
		idx_t required_bits = RequiredBitsForValue(UnsafeNumericCast<uint32_t>(range));
		bits_per_group.push_back(required_bits);
		perfect_hash_bits += required_bits;
		// check if we have exceeded the bits for the hash
		if (perfect_hash_bits > Settings::Get<PerfectHtThresholdSetting>(context)) {
			// too many bits for perfect hash
			return false;
		}
	}
	for (auto &expression : op.expressions) {
		auto &aggregate = expression->Cast<BoundAggregateExpression>();
		const auto &function = aggregate.Function();
		if (aggregate.IsDistinct() || !function.HasStateCombineCallback()) {
			return false;
		}
		if (function.HasStateDestructorCallback()) {
			return false;
		}
		if (!function.HasGetStateTypeCallback()) {
			// A bound combine_aggr accumulates the state of the exporting aggregate.
			auto combined =
			    ExportAggregateFunction::TryGetCombinedStateSerializer(function, aggregate.BindInfo().get());
			if (!combined || combined->function.HasExportAggregateStateCallback() ||
			    combined->function.HasImportAggregateStateCallback() || combined->layout.spill_opaque_arena_memory ||
			    !combined->layout.field.IsFixedSize(combined->layout.type)) {
				return false;
			}
			continue;
		}
		const auto layout = function.GetStateType(aggregate.BindInfo().get());
		// Preserve min/max and fixed-size sketch fast paths, excluding sorted aggregate buffers.
		const auto &name = function.GetName();
		if (function.GetArguments().size() == 1 && layout.field.kind != AggregateFieldKind::LIST &&
		    (name == "min" || name == "max" || name == "approx_count_distinct")) {
			continue;
		}
		if (function.HasExportAggregateStateCallback() || function.HasImportAggregateStateCallback() ||
		    !layout.field.IsFixedSize(layout.type)) {
			return false;
		}
	}
	return true;
}

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalAggregate &op) {
	D_ASSERT(op.children.size() == 1);

	reference<PhysicalOperator> plan = CreatePlanRecursive(*op.children[0]);
	// the ungrouped aggregate evaluates its filters directly; grouped aggregates need them as payload columns
	const bool ungrouped = op.groups.empty() && op.grouping_sets.size() <= 1;
	plan = ExtractAggregateExpressions(plan, op.expressions, op.groups, op.grouping_sets, !ungrouped);

	// Check if all groups are valid
	if (op.group_stats.empty()) {
		op.group_stats.resize(op.groups.size());
	}
	auto group_validity = TupleDataValidityType::CANNOT_HAVE_NULL_VALUES;
	for (const auto &stats : op.group_stats) {
		if (stats && !stats->CanHaveNull()) {
			continue;
		}
		group_validity = TupleDataValidityType::CAN_HAVE_NULL_VALUES;
		break;
	}

	if (op.groups.empty() && op.grouping_sets.size() <= 1) {
		if (plan.get().type == PhysicalOperatorType::PROJECTION) {
			auto fused = selfevol::ProjectionExperiment::TryFuseReduction(context, *this, plan, op.expressions);
			if (fused) {
				plan = *fused;
			}
		}
		// no groups: use the dedicated ungrouped aggregate path
		auto &group_by = Make<PhysicalUngroupedAggregate>(op.types, std::move(op.expressions), op.estimated_cardinality,
		                                                  op.distinct_validity);
		auto &ungrouped = group_by.Cast<PhysicalUngroupedAggregate>();
		ungrouped.scan_count = selfevol::ProjectionExperiment::ScanCount(context, plan, ungrouped.aggregates);
		if (ungrouped.scan_count) {
			group_by.children.push_back(ungrouped.scan_count->children[0]);
		} else {
			group_by.children.push_back(plan);
		}
		return group_by;
	}
	// groups! create a GROUP BY aggregator
	// use a partitioned or perfect hash aggregate if possible
	vector<column_t> partition_columns;
	vector<idx_t> required_bits;
	if (CanUsePartitionedAggregate(op) && HasSingleValuePartitions(context, op.groups, plan, partition_columns)) {
		auto &group_by =
		    Make<PhysicalPartitionedAggregate>(context, op.types, std::move(op.expressions), std::move(op.groups),
		                                       std::move(partition_columns), op.estimated_cardinality);
		group_by.children.push_back(plan);
		return group_by;
	}

	if (CanUsePerfectHashAggregate(context, op, required_bits)) {
		auto &group_by = Make<PhysicalPerfectHashAggregate>(context, op.types, std::move(op.expressions),
		                                                    std::move(op.groups), std::move(op.group_stats),
		                                                    std::move(required_bits), op.estimated_cardinality);
		group_by.children.push_back(plan);
		return group_by;
	}

	auto &group_by = Make<PhysicalHashAggregate>(context, op.types, std::move(op.expressions), std::move(op.groups),
	                                             std::move(op.grouping_sets), std::move(op.grouping_functions),
	                                             op.estimated_cardinality, group_validity, op.distinct_validity);
	group_by.children.push_back(plan);
	return group_by;
}

AggregateProjection PrepareAggregateProjection(ClientContext &context, vector<unique_ptr<Expression>> &aggregates,
                                               vector<unique_ptr<Expression>> &groups,
                                               optional_ptr<vector<GroupingSet>> grouping_sets, bool extract_filters) {
	vector<unique_ptr<Expression>> expressions;
	vector<LogicalType> types;

	// bind sorted aggregates
	for (auto &aggr : aggregates) {
		auto &bound_aggr = aggr->Cast<BoundAggregateExpression>();
		if (bound_aggr.GetOrderBys()) {
			// sorted aggregate!
			FunctionBinder::BindSortedAggregate(context, bound_aggr, groups, grouping_sets);
		}
	}
	for (auto &group : groups) {
		auto ref = make_uniq<BoundReferenceExpression>(group->GetReturnType(), expressions.size());
		types.push_back(group->GetReturnType());
		expressions.push_back(std::move(group));
		group = std::move(ref);
	}
	// children and filters that several aggregates share are projected (and later evaluated) once
	// distinct aggregates keep their own columns: their distinct hash tables are keyed on them
	AggregateExpressionSlots bindings;
	auto extract = [&](unique_ptr<Expression> &expr, bool share) {
		auto type = expr->GetReturnType();
		const auto index = bindings.BindProjection(*expr, share, expressions.size());
		if (index == expressions.size()) {
			types.push_back(type);
			expressions.push_back(std::move(expr));
		}
		expr = make_uniq<BoundReferenceExpression>(type, index);
	};
	for (auto &aggr : aggregates) {
		auto &bound_aggr = aggr->Cast<BoundAggregateExpression>();
		for (auto &child_expr : bound_aggr.GetChildrenMutable()) {
			extract(child_expr, !bound_aggr.IsDistinct());
		}
		if (bound_aggr.GetFilter()) {
			auto &filter = bound_aggr.GetFilterMutable();
			// volatile filters stay in the projection: evaluated per aggregate, and in order for nextval
			if (ProjectAggregateFilter(*filter, extract_filters)) {
				extract(filter, true);
			} else {
				// the filter stays with the aggregate: only the columns it reads are projected
				ExpressionIterator::VisitExpressionMutable<BoundReferenceExpression>(
				    filter, [&](BoundReferenceExpression &, unique_ptr<Expression> &ref) { extract(ref, true); });
			}
		}
	}
	return {std::move(expressions), std::move(types)};
}
PhysicalOperator &PhysicalPlanGenerator::ExtractAggregateExpressions(PhysicalOperator &child,
                                                                     vector<unique_ptr<Expression>> &aggregates,
                                                                     vector<unique_ptr<Expression>> &groups,
                                                                     optional_ptr<vector<GroupingSet>> grouping_sets,
                                                                     bool extract_filters) {
	auto projection = PrepareAggregateProjection(context, aggregates, groups, grouping_sets, extract_filters);
	auto &expressions = projection.expressions;
	auto &types = projection.types;
	if (expressions.empty()) {
		return child;
	}
	auto &proj = Make<PhysicalProjection>(std::move(types), std::move(expressions), child.estimated_cardinality);
	proj.children.push_back(child);
	return proj;
}

bool PhysicalPlanGenerator::HasSingleValuePartitions(ClientContext &context, const LogicalGet &get,
                                                     const vector<idx_t> &output_columns,
                                                     vector<column_t> &source_columns) {
	source_columns.clear();
	vector<idx_t> projections;
	for (auto projection : get.projection_ids) {
		projections.push_back(projection.GetIndex());
	}
	vector<column_t> columns(output_columns.begin(), output_columns.end());
	if (!get.function.projection_pushdown) {
		for (auto &column : columns) {
			auto position = idx_t(column);
			if (!projections.empty()) {
				if (position >= projections.size()) {
					return false;
				}
				position = projections[position];
			}
			if (position >= get.GetColumnIds().size() || get.GetColumnIds()[position].IsVirtualColumn()) {
				return false;
			}
			column = get.GetColumnIds()[position].GetPrimaryIndex();
		}
	}
	if (!CheckSingleValuePartitions(context, get.function, get.bind_data.get(), get.GetColumnIds(), projections,
	                                columns)) {
		return false;
	}
	source_columns = std::move(columns);
	return true;
}

} // namespace duckdb
