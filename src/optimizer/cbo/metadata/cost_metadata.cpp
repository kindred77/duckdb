#include "duckdb/execution/physical_plan_generator.hpp"
#include "cost_metadata.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/storage/buffer_manager.hpp"

namespace duckdb {
namespace cbo {

NativeMemoryLimits::NativeMemoryLimits(ClientContext &context) {
	auto &buffers = BufferManager::GetBufferManager(context);
	global = buffers.GetMaxMemory();
	per_operator = buffers.GetOperatorMemoryLimit();
}

void NativeMemoryLimits::Validate(ClientContext &context) const {
	const NativeMemoryLimits current(context);
	if (global != current.global || per_operator != current.per_operator) {
		throw InternalException("CBO memory limits changed during query planning");
	}
}

const NativeStatisticsSnapshot &CostMetadata::SelectedFunctionInput(GroupId child, const CostContext &selected) {
	if (!selected.statistics || !selected.baseline_statistics ||
	    !(selected.statistics->version == statistics.GetVersion()) ||
	    memo.ResolveGroup(selected.statistics->group) != memo.ResolveGroup(child)) {
		throw InternalException("Native function metadata requires current selected child statistics");
	}
	return *selected.statistics;
}

NativeStatisticsColumns CostMetadata::GetFunctionInputColumns(GroupExpressionId expression, NativeCandidateWork &work,
                                                              optional_ptr<const CostContext> selected_input,
                                                              optional_ptr<Memo::SlotMappingProgress> progress,
                                                              idx_t child_index) {
	const auto child = memo.GetChildGroups(expression)[child_index];
	if (!selected_input) {
		return statistics.GetGroupColumns(child);
	}
	const auto &selected = SelectedFunctionInput(child, *selected_input);
	auto mapping = memo.GetSlotMapping(
	    child, selected.group, [&]() { work.Step(); }, progress);
	const auto &bindings = memo.GetOperatorSnapshot(expression).GetChildOutputBindings()[child_index];
	if (selected.GetColumns().size() != mapping.GetColumnCount() || selected.bindings.size() != bindings.size() ||
	    mapping.GetColumnCount() != bindings.size()) {
		throw InvalidInputException("CBO plan statistics have an invalid output layout");
	}
	return NativeStatisticsColumns(selected_input->statistics, std::move(mapping),
	                               selected_input->cost.statistics_unknown);
}

RelationStats CostMetadata::FunctionInputRelation(GroupExpressionId expression, NativeCandidateWork &work,
                                                  optional_ptr<const CostContext> selected_input, idx_t child_index,
                                                  optional_ptr<Memo::SlotMappingProgress> progress) {
	const auto child = memo.GetChildGroups(expression)[child_index];
	if (!selected_input) {
		return statistics.CopyGroupRelation(child);
	}
	const auto &selected = SelectedFunctionInput(child, *selected_input);
	auto mapping = memo.GetSlotMapping(
	    child, selected.group, [&]() { work.Step(); }, progress);
	return selected.CopyRelationStatistics(
	    mapping, memo.GetOperatorSnapshot(expression).GetChildOutputBindings()[child_index], work.budget);
}

unique_ptr<LogicalOperator> CostMetadata::PrepareFunctionMetadata(GroupExpressionId expression,
                                                                  NativeCandidateWork &work,
                                                                  optional_ptr<const CostContext> selected_input,
                                                                  optional<NativeStatisticsColumns> &child_columns,
                                                                  optional_ptr<FunctionMetadataProgress> resume) {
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
	if (!sources.statistics_enabled) {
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
	// Applying an impossible predicate to an empty input can discard valid source bounds.
	// Only an input in the same slot coordinates can supply scan predicates for these bindings.
	optional_ptr<const LogicalGet> scan;
	if (bindings.size() < read_slots.size() && input.max_cardinality != optional_idx(0) && selected_input &&
	    !selected_input->enforcer && selected_input->statistics && selected_input->statistics->group == children[0]) {
		auto &source = memo.GetOperatorSnapshot(selected_input->expression).GetOperator();
		if (source.type == LogicalOperatorType::LOGICAL_GET) {
			scan = source.Cast<LogicalGet>();
		}
	}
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
			// Refine the function input without changing shared source ranges or sibling candidates.
			auto stats = column.statistics->ToUnique();
			if (scan && binding.table_index == scan->table_index) {
				auto filter = scan->table_filters.TryGetFilterByColumnIndex(binding.column_index);
				if (filter && !ExpressionFilter::IsOptionalFilter(*filter)) {
					StatisticsPropagator::UpdateFilterStatistics(*stats, *filter);
				}
			}
			columns.emplace(binding, std::move(stats));
		}
	}
	if (!cursor.propagated) {
		if (cursor.propagator) {
			cursor.propagator->ResumeOperatorExpressions(*cursor.progress);
		} else {
			auto rows =
			    input.rows.IsValid() ? make_uniq<NodeStatistics>(input.rows.GetIndex()) : make_uniq<NodeStatistics>();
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
				propagator.PropagateOperatorExpressions(*node, bindings, types, std::move(columns), std::move(rows));
			}
		}
		cursor.propagated = true;
		if (cursor.propagator && common_subexpressions_enabled &&
		    node->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			cursor.columns = cursor.propagator->GetStatisticsMap();
		}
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
		if (!node->expressions[i]->GetReturnType().EqualsIncludingCollation(original.expressions[i]->GetReturnType())) {
			throw InternalException("Native function metadata changed its output type");
		}
	}
	return std::move(node);
}

optional<vector<column_t>> CostMetadata::PartitionColumns(const CostContext &input, const vector<idx_t> &columns,
                                                          SearchBudget &budget) {
	budget.RecordMandatoryWork();
	const auto implementation_version = GetVersion();
	const auto statistics_version = statistics.GetVersion();
	if (input.key->implementations != implementation_version || !(input.key->statistics == statistics_version)) {
		throw InternalException("Stale native partition source selection");
	}
	input.properties.Validate(input.key->environment.topology);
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

} // namespace cbo
} // namespace duckdb
