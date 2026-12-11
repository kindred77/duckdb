#include "duckdb/optimizer/cbo/native_rule_fragment.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_unnest.hpp"
#include "duckdb/planner/operator/logical_window.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"

namespace duckdb {
namespace {
struct FragmentBudgetExhausted {};
struct FragmentCoverageUnavailable {};

unordered_map<TableIndex, TableIndex> RebindFragmentInstance(LogicalOperator &op, Binder &binder) {
	unordered_map<TableIndex, TableIndex> bindings;
	auto rebind = [&](TableIndex &index) {
		if (!index.IsValid()) {
			return;
		}
		auto found = bindings.find(index);
		if (found == bindings.end()) {
			found = bindings.emplace(index, binder.GenerateTableIndex()).first;
		}
		index = found->second;
	};
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_PROJECTION:
		rebind(op.Cast<LogicalProjection>().table_index);
		break;
	case LogicalOperatorType::LOGICAL_CTE_REF:
		rebind(op.Cast<LogicalCTERef>().table_index);
		break;
	case LogicalOperatorType::LOGICAL_GET:
		rebind(op.Cast<LogicalGet>().table_index);
		break;
	case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
		rebind(op.Cast<LogicalDummyScan>().table_index);
		break;
	case LogicalOperatorType::LOGICAL_UNNEST:
		rebind(op.Cast<LogicalUnnest>().unnest_index);
		break;
	case LogicalOperatorType::LOGICAL_WINDOW:
		rebind(op.Cast<LogicalWindow>().window_index);
		break;
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY: {
		auto &aggregate = op.Cast<LogicalAggregate>();
		rebind(aggregate.group_index);
		rebind(aggregate.aggregate_index);
		rebind(aggregate.groupings_index);
		break;
	}
	case LogicalOperatorType::LOGICAL_UNION:
	case LogicalOperatorType::LOGICAL_EXCEPT:
	case LogicalOperatorType::LOGICAL_INTERSECT:
		rebind(op.Cast<LogicalSetOperation>().table_index);
		break;
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
		if (op.Cast<LogicalComparisonJoin>().join_type == JoinType::MARK) {
			rebind(op.Cast<LogicalComparisonJoin>().mark_index);
		}
		break;
	case LogicalOperatorType::LOGICAL_EMPTY_RESULT:
		for (auto &column : op.Cast<LogicalEmptyResult>().bindings) {
			rebind(column.table_index);
		}
		break;
	default:
		break;
	}
	return bindings;
}

bool OwnsFragmentOutputs(LogicalOperatorType type) {
	return type == LogicalOperatorType::LOGICAL_PROJECTION || type == LogicalOperatorType::LOGICAL_DUMMY_SCAN ||
	       type == LogicalOperatorType::LOGICAL_UNION || type == LogicalOperatorType::LOGICAL_EXCEPT ||
	       type == LogicalOperatorType::LOGICAL_INTERSECT || type == LogicalOperatorType::LOGICAL_GET ||
	       type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY || type == LogicalOperatorType::LOGICAL_CTE_REF;
}

bool SameFragmentScanTypes(const vector<LogicalType> &left, const vector<LogicalType> &right,
                           const std::function<void()> &checkpoint) {
	if (left.size() != right.size()) {
		return false;
	}
	for (idx_t i = 0; i < left.size(); i++) {
		checkpoint();
		if (!left[i].EqualsIncludingCollation(right[i])) {
			return false;
		}
	}
	return true;
}

bool SameFragmentScanFilters(const TableFilterSet &left, const TableFilterSet &right,
                             const std::function<void()> &checkpoint) {
	const auto &left_multi = left.GetMultiColumnFilters();
	const auto &right_multi = right.GetMultiColumnFilters();
	if (left.ColumnFilterCount() != right.ColumnFilterCount() || left_multi.size() != right_multi.size()) {
		return false;
	}
	for (auto &entry : left.ColumnFilters()) {
		checkpoint();
		auto other = right.TryGetFilterByColumnIndex(entry.GetIndex());
		if (!other || !entry.Filter().Cast<ExpressionFilter>().Equals(other->Cast<ExpressionFilter>())) {
			return false;
		}
	}
	for (idx_t i = 0; i < left_multi.size(); i++) {
		checkpoint();
		if (!left_multi[i]->Cast<ExpressionFilter>().Equals(right_multi[i]->Cast<ExpressionFilter>())) {
			return false;
		}
	}
	return true;
}

bool SameFragmentScan(const LogicalGet &left, const LogicalGet &right, const std::function<void()> &checkpoint) {
	checkpoint();
	if (!left.bind_data.shares_with(right.bind_data) || left.table_index != right.table_index ||
	    left.function != right.function || left.names != right.names || left.bind_info || right.bind_info ||
	    left.dynamic_filters || right.dynamic_filters || left.projection_ids != right.projection_ids ||
	    left.GetColumnIds() != right.GetColumnIds() ||
	    !SameFragmentScanFilters(left.table_filters, right.table_filters, checkpoint) ||
	    left.parameters != right.parameters || left.named_parameters != right.named_parameters ||
	    left.source_ordinality != right.source_ordinality || left.ordinality_idx != right.ordinality_idx ||
	    left.input_table_names != right.input_table_names || left.projected_input != right.projected_input ||
	    left.has_pushed_projection != right.has_pushed_projection ||
	    left.scan_partition_indices != right.scan_partition_indices ||
	    left.extra_info.file_filters != right.extra_info.file_filters ||
	    left.extra_info.total_files != right.extra_info.total_files ||
	    left.extra_info.filtered_files != right.extra_info.filtered_files ||
	    left.virtual_columns.size() != right.virtual_columns.size() ||
	    left.expressions.size() != right.expressions.size()) {
		return false;
	}
	if (!SameFragmentScanTypes(left.types, right.types, checkpoint) ||
	    !SameFragmentScanTypes(left.returned_types, right.returned_types, checkpoint) ||
	    !SameFragmentScanTypes(left.input_table_types, right.input_table_types, checkpoint)) {
		return false;
	}
	for (auto &column : left.virtual_columns) {
		checkpoint();
		auto found = right.virtual_columns.find(column.first);
		if (found == right.virtual_columns.end() || column.second.name != found->second.name ||
		    !column.second.type.EqualsIncludingCollation(found->second.type)) {
			return false;
		}
	}
	for (idx_t i = 0; i < left.expressions.size(); i++) {
		checkpoint();
		if (!left.expressions[i]->Equals(*right.expressions[i])) {
			return false;
		}
	}
	const auto &a = left.extra_info.file_filter_expressions;
	const auto &b = right.extra_info.file_filter_expressions;
	if (bool(a) != bool(b) || (a && a->size() != b->size())) {
		return false;
	}
	if (a) {
		for (idx_t i = 0; i < a->size(); i++) {
			checkpoint();
			if (!(*a)[i]->Equals(*(*b)[i])) {
				return false;
			}
		}
	}
	const auto &a_sample = left.extra_info.sample_options;
	const auto &b_sample = right.extra_info.sample_options;
	if (bool(a_sample) != bool(b_sample) ||
	    (a_sample && (!a_sample->sample_size.type().EqualsIncludingCollation(b_sample->sample_size.type()) ||
	                  !Value::NotDistinctFrom(a_sample->sample_size, b_sample->sample_size) ||
	                  a_sample->is_percentage != b_sample->is_percentage || a_sample->method != b_sample->method ||
	                  a_sample->seed != b_sample->seed || a_sample->repeatable != b_sample->repeatable ||
	                  a_sample->sample_rate != b_sample->sample_rate))) {
		return false;
	}
	if (bool(left.at_clause) != bool(right.at_clause) ||
	    (left.at_clause &&
	     (left.at_clause->Unit() != right.at_clause->Unit() ||
	      !left.at_clause->GetValue().type().EqualsIncludingCollation(right.at_clause->GetValue().type()) ||
	      !Value::NotDistinctFrom(left.at_clause->GetValue(), right.at_clause->GetValue())))) {
		return false;
	}
	const auto &a_order = left.row_group_order_options;
	const auto &b_order = right.row_group_order_options;
	return bool(a_order) == bool(b_order) &&
	       (!a_order || (a_order->column_idx == b_order->column_idx && a_order->order_by == b_order->order_by &&
	                     a_order->order_type == b_order->order_type && a_order->null_order == b_order->null_order &&
	                     a_order->column_type == b_order->column_type && a_order->row_limit == b_order->row_limit &&
	                     a_order->row_group_offset == b_order->row_group_offset &&
	                     a_order->leading_null_group_offset == b_order->leading_null_group_offset));
}

} // namespace

NativeRuleFragment::NativeRuleFragment(const Memo &memo_p, SearchBudget &budget_p, Binder &binder_p,
                                       idx_t maximum_nodes_p, idx_t maximum_depth_p, bool mandatory_p)
    : memo(memo_p), budget(budget_p), binder(binder_p), version(memo.GetVersion()), maximum_nodes(maximum_nodes_p),
      maximum_depth(maximum_depth_p), mandatory(mandatory_p) {
	if (!maximum_nodes || !maximum_depth || maximum_nodes > 100000 || maximum_depth > 1000) {
		throw InvalidInputException("Native rule fragment limits are outside supported bounds");
	}
}

void NativeRuleFragment::CheckCurrent() const {
	budget.CheckInterrupt();
	if (memo.GetVersion() != version) {
		throw InternalException("stale native rule fragment");
	}
}

void NativeRuleFragment::ConsumeWork() {
	CheckCurrent();
	if (mandatory) {
		budget.RecordMandatoryWork();
		return;
	}
	if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
		throw FragmentBudgetExhausted();
	}
}

optional<NativeRuleFragment> NativeRuleFragment::CopyBinding(const Memo &memo, const MemoBinding &binding,
                                                             SearchBudget &budget, Binder &binder, idx_t maximum_nodes,
                                                             idx_t maximum_depth, bool rewrite_scans,
                                                             ExtractNodeCallback on_copy,
                                                             bool preserve_partition_estimates) {
	NativeRuleFragment result(memo, budget, binder, maximum_nodes, maximum_depth);
	result.rewrite_scans = rewrite_scans;
	result.preserve_partition_estimates = preserve_partition_estimates;
	if (binding.expression.IsValid()) {
		result.root_partition_estimate = memo.GetPartitionEstimate(binding.expression);
	}
	result.on_extract = std::move(on_copy);
	try {
		idx_t nodes = 0;
		auto copied = result.CopyNode(binding, 0, nodes);
		auto actual = copied.plan->GetColumnBindings();
		result.output_mapping.resize(actual.size());
		for (idx_t i = 0; i < copied.output_positions.size(); i++) {
			auto position = copied.output_positions[i];
			result.output_bindings.push_back(actual[position]);
			result.output_mapping[position] = i;
		}
		result.plan = std::move(copied.plan);
		return result;
	} catch (const FragmentBudgetExhausted &) {
		return nullopt;
	} catch (const FragmentCoverageUnavailable &) {
		return nullopt;
	}
}

unique_ptr<LogicalOperator>
NativeRuleFragment::ExtractLogicalPlan(const Memo &memo, GroupId root,
                                       const std::function<GroupExpressionId(GroupId)> &select, SearchBudget &budget,
                                       Binder &binder) {
	const auto version = memo.GetVersion();
	const auto maximum_depth = MinValue<idx_t>(1000, memo.GetMaximumDepth());
	const auto maximum_nodes = MinValue<idx_t>(100000, memo.GetMaximumNodes());
	idx_t nodes = 0;
	std::function<MemoBinding(GroupId, idx_t)> bind = [&](GroupId group, idx_t depth) {
		budget.RecordMandatoryWork();
		if (memo.GetVersion() != version || depth >= maximum_depth || ++nodes > maximum_nodes) {
			throw InvalidInputException("CBO logical selection changed or exceeded extraction limits");
		}
		auto canonical = memo.ResolveGroup(group);
		auto expression = select ? select(canonical) : GroupExpressionId();
		if (memo.GetVersion() != version) {
			throw InternalException("Memo changed during logical selection");
		}
		if (!expression.IsValid()) {
			expression = memo.GetRepresentativeExpressionId(canonical);
		}
		if (memo.ResolveGroup(memo.GetExpressionGroup(expression)) != canonical) {
			throw InternalException("Logical selection does not belong to the requested group");
		}
		MemoBinding binding;
		binding.group = group;
		binding.expression = expression;
		binding.memo_version = version;
		for (auto child : memo.GetChildGroups(expression)) {
			binding.children.push_back(bind(child, depth + 1));
		}
		return binding;
	};
	auto binding = bind(root, 0);
	return ExtractLogicalPlan(memo, binding, budget, binder);
}

unique_ptr<LogicalOperator> NativeRuleFragment::ExtractLogicalPlan(const Memo &memo, const MemoBinding &binding,
                                                                   SearchBudget &budget, Binder &binder,
                                                                   ExtractNodeCallback on_extract,
                                                                   ExtractLayoutCallback on_layout) {
	NativeRuleFragment extractor(memo, budget, binder, MinValue<idx_t>(100000, memo.GetMaximumNodes()),
	                             MinValue<idx_t>(1000, memo.GetMaximumDepth()), true);
	extractor.on_extract = std::move(on_extract);
	extractor.on_layout = std::move(on_layout);
	idx_t nodes = 0;
	auto result = extractor.CopyNode(binding, 0, nodes);
	bool identity = true;
	for (idx_t i = 0; i < result.output_positions.size(); i++) {
		identity = identity && result.output_positions[i] == i;
	}
	if (identity) {
		return std::move(result.plan);
	}
	if (++nodes > extractor.maximum_nodes) {
		throw InvalidInputException("Native rule fragment layout node limit exceeded");
	}
	auto bindings = result.plan->GetColumnBindings();
	vector<unique_ptr<Expression>> expressions;
	for (auto position : result.output_positions) {
		extractor.ConsumeWork();
		expressions.push_back(make_uniq<BoundColumnRefExpression>(result.plan->types[position], bindings[position]));
	}
	auto projection = make_uniq<LogicalProjection>(binder.GenerateTableIndex(), std::move(expressions));
	projection->children.push_back(std::move(result.plan));
	projection->ResolveOperatorTypes();
	return std::move(projection);
}

NativeRuleFragment::CopiedNode NativeRuleFragment::CopyNode(const MemoBinding &binding, idx_t depth, idx_t &nodes) {
	ConsumeWork();
	if (depth >= maximum_depth || ++nodes > maximum_nodes) {
		throw InvalidInputException("Native rule fragment node limit or depth limit exceeded");
	}
	if (binding.memo_version != version) {
		throw InternalException("stale native rule fragment binding");
	}
	if (!binding.expression.IsValid()) {
		if (depth == 0) {
			throw NotImplementedException("Cannot copy an opaque group as a native rule fragment root");
		}
		// This carrier exposes only the group's layout; it is never an executable empty relation.
		auto representative = memo.GetRepresentativeExpressionId(binding.group);
		auto &source_types = memo.GetOperatorSnapshot(representative).GetOperator().types;
		auto slots =
		    memo.GetGroupSlotMapping(binding.group, memo.GetExpressionGroup(representative), [&]() { ConsumeWork(); });
		auto bindings = memo.GetOriginalOutputBindings(binding.group);
		vector<LogicalType> types;
		vector<idx_t> positions;
		for (idx_t i = 0; i < slots.size(); i++) {
			ConsumeWork();
			types.push_back(source_types[slots[i]]);
			positions.push_back(i);
		}
		auto carrier = make_uniq<LogicalEmptyResult>(types, bindings);
		carrier->ResolveOperatorTypes();
		boundaries.push_back({*carrier, binding.group, carrier->type, bindings, types});
		return {std::move(carrier), std::move(positions)};
	}
	if (!mandatory && memo.GetPartitionedSource(binding.expression).IsValid()) {
		throw FragmentCoverageUnavailable();
	}
	auto owner = memo.GetExpressionGroup(binding.expression);
	auto &snapshot = memo.GetOperatorSnapshot(binding.expression);
	auto &child_groups = memo.GetChildGroups(binding.expression);
	if (binding.children.size() != child_groups.size()) {
		throw InternalException("Native fragment binding has incompatible arity");
	}
	auto node = snapshot.CopyOperatorWithoutChildren();
	CheckCurrent();
	if (rewrite_scans && child_groups.empty() && node->type == LogicalOperatorType::LOGICAL_GET) {
		// Writes detach from this fragment's frozen invocation before changing bind data.
		node->Cast<LogicalGet>().bind_data = snapshot.GetOperator().Cast<LogicalGet>().bind_data;
	}
	TableIndex original_cte;
	if (mandatory && node->type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
		auto &cte = node->Cast<LogicalMaterializedCTE>();
		original_cte = cte.table_index;
		cte.table_index = binder.GenerateTableIndex();
		cte.filter_dependency.reset();
	} else if (mandatory && node->type == LogicalOperatorType::LOGICAL_CTE_REF) {
		auto &ref = node->Cast<LogicalCTERef>();
		auto producer = cte_instances.find(ref.cte_index);
		if (producer == cte_instances.end()) {
			throw InternalException("Native fragment CTE consumer has no visible producer");
		}
		ref.cte_index = producer->second;
	}
	const bool positional_inputs = node->type == LogicalOperatorType::LOGICAL_UNION ||
	                               node->type == LogicalOperatorType::LOGICAL_EXCEPT ||
	                               node->type == LogicalOperatorType::LOGICAL_INTERSECT;
	const bool restore_input_layout = positional_inputs || node->type == LogicalOperatorType::LOGICAL_WINDOW;
	if (positional_inputs && !node->expressions.empty()) {
		throw InternalException("Native set operation has unexpected scalar expressions");
	}
	column_binding_map_t<ColumnBinding> replacements;
	for (idx_t i = 0; i < binding.children.size(); i++) {
		if (binding.children[i].group != child_groups[i]) {
			throw InternalException("Native fragment child group does not match its expression");
		}
		if (original_cte.IsValid() && i == 1) {
			auto inserted = cte_instances.emplace(original_cte, node->Cast<LogicalMaterializedCTE>().table_index);
			if (!inserted.second) {
				throw InternalException("Native fragment has ambiguous CTE producer identity");
			}
		}
		auto child = CopyNode(binding.children[i], depth + 1, nodes);
		if (original_cte.IsValid() && i == 1) {
			cte_instances.erase(original_cte);
		}
		auto actual = child.plan->GetColumnBindings();
		auto &original = snapshot.GetChildOutputBindings()[i];
		if (original.size() != child.output_positions.size()) {
			throw InternalException("Native fragment child output arity changed");
		}
		bool preserves_order = true;
		for (idx_t slot = 0; slot < original.size(); slot++) {
			preserves_order = preserves_order && child.output_positions[slot] == slot;
			ConsumeWork();
			if (child.output_positions[slot] >= actual.size() ||
			    !child.plan->types[child.output_positions[slot]].EqualsIncludingCollation(
			        snapshot.GetChildOutputTypes()[i][slot])) {
				throw InternalException("Native fragment child output type or position changed");
			}
		}
		if ((restore_input_layout || (original_cte.IsValid() && i == 0)) &&
		    (!preserves_order || actual.size() != original.size())) {
			if (++nodes > maximum_nodes) {
				throw InvalidInputException("Native rule fragment layout node limit exceeded");
			}
			vector<unique_ptr<Expression>> expressions;
			for (auto position : child.output_positions) {
				ConsumeWork();
				expressions.push_back(
				    make_uniq<BoundColumnRefExpression>(child.plan->types[position], actual[position]));
			}
			auto projection = make_uniq<LogicalProjection>(binder.GenerateTableIndex(), std::move(expressions));
			projection->estimated_cardinality = child.plan->estimated_cardinality;
			projection->has_estimated_cardinality = child.plan->has_estimated_cardinality;
			projection->children.push_back(std::move(child.plan));
			projection->ResolveOperatorTypes();
			if (on_layout) {
				on_layout(*projection);
				CheckCurrent();
			}
			child.plan = std::move(projection);
			actual = child.plan->GetColumnBindings();
			for (idx_t slot = 0; slot < child.output_positions.size(); slot++) {
				ConsumeWork();
				child.output_positions[slot] = slot;
			}
			preserves_order = true;
		}
		if (!positional_inputs) {
			for (idx_t slot = 0; slot < original.size(); slot++) {
				ConsumeWork();
				auto target = actual[child.output_positions[slot]];
				auto inserted = replacements.emplace(original[slot], target);
				if (!inserted.second && inserted.first->second != target) {
					throw InternalException("Ambiguous native fragment input binding");
				}
			}
		}
		auto projection = LogicalOperatorVisitor::GetProjectionMap(*node, i);
		if (projection &&
		    !(node->type == LogicalOperatorType::LOGICAL_FILTER && node->Cast<LogicalFilter>().project_none)) {
			if (projection->empty()) {
				if (!preserves_order) {
					for (auto position : child.output_positions) {
						projection->emplace_back(position);
					}
				}
			} else {
				for (auto &position : *projection) {
					if (position.GetIndex() >= child.output_positions.size()) {
						throw InternalException("Invalid native fragment projection map");
					}
					position = ProjectionIndex(child.output_positions[position.GetIndex()]);
				}
			}
		}
		node->children.push_back(std::move(child.plan));
	}
	auto instance_bindings =
	    mandatory ? RebindFragmentInstance(*node, binder) : unordered_map<TableIndex, TableIndex>();
	LogicalOperatorVisitor::EnumerateExpressions(*node, [&](optional_ptr<unique_ptr<Expression>> expression) {
		ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
		    *expression, [&](BoundColumnRefExpression &ref, unique_ptr<Expression> &slot) {
			    ConsumeWork();
			    auto found = replacements.find(ref.Binding());
			    if (!ref.Depth() && found != replacements.end()) {
				    slot = ref.WithBinding(found->second);
			    } else if (!ref.Depth()) {
				    auto instance = instance_bindings.find(ref.Binding().table_index);
				    if (instance != instance_bindings.end()) {
					    slot = ref.WithBinding(ColumnBinding(instance->second, ref.Binding().column_index));
				    }
			    }
		    });
	});
	node->ResolveOperatorTypes();
	auto actual = node->GetColumnBindings();
	vector<idx_t> owner_positions;
	column_binding_map_t<vector<idx_t>> actual_positions;
	for (idx_t i = 0; i < actual.size(); i++) {
		ConsumeWork();
		actual_positions[actual[i]].push_back(i);
	}
	column_binding_map_t<idx_t> used;
	for (auto original : snapshot.GetOutputBindings()) {
		ConsumeWork();
		auto found = replacements.find(original);
		auto instance = instance_bindings.find(original.table_index);
		if (instance != instance_bindings.end()) {
			original.table_index = instance->second;
		} else if (!OwnsFragmentOutputs(node->type) && found != replacements.end()) {
			original = found->second;
		}
		auto positions = actual_positions.find(original);
		auto offset = used[original]++;
		if (positions == actual_positions.end() || offset >= positions->second.size()) {
			throw InternalException("Native fragment lost an output binding");
		}
		owner_positions.push_back(positions->second[offset]);
	}
	auto mapping = memo.GetGroupSlotMapping(binding.group, owner, [&]() { ConsumeWork(); });
	vector<idx_t> positions;
	for (auto slot : mapping) {
		positions.push_back(owner_positions[slot]);
	}
	if (node->children.empty()) {
		boundaries.push_back({*node, owner, node->type, actual, node->types, false,
		                      rewrite_scans && node->type == LogicalOperatorType::LOGICAL_GET ? binding.expression
		                                                                                      : GroupExpressionId()});
	}
	if (on_extract) {
		auto bindings_before = node->GetColumnBindings();
		auto types_before = node->types;
		on_extract(binding, node, positions);
		CheckCurrent();
		if (!node || node->GetColumnBindings() != bindings_before || node->types.size() != types_before.size()) {
			throw InternalException("Native extraction callback changed output layout");
		}
		for (idx_t i = 0; i < types_before.size(); i++) {
			ConsumeWork();
			if (!node->types[i].EqualsIncludingCollation(types_before[i])) {
				throw InternalException("Native extraction callback changed output types");
			}
		}
	}
	if (preserve_partition_estimates) {
		auto estimate = memo.GetPartitionEstimate(binding.expression);
		if (estimate) {
			partition_nodes.push_back({*node, node->type, *estimate});
		}
	}
	return {std::move(node), std::move(positions)};
}

unique_ptr<LogicalOperator> &NativeRuleFragment::GetPlan() {
	CheckCurrent();
	return plan;
}

const vector<ColumnBinding> &NativeRuleFragment::GetOutputBindings() const {
	CheckCurrent();
	return output_bindings;
}

const vector<idx_t> &NativeRuleFragment::GetOutputMapping() const {
	CheckCurrent();
	return output_mapping;
}

NativeCandidateInput NativeRuleFragment::CaptureNode(unique_ptr<LogicalOperator> node, NativeCandidatePlan &candidate,
                                                     idx_t depth, idx_t &nodes,
                                                     unordered_map<TableIndex, vector<LogicalType>> &generated_ctes) {
	ConsumeWork();
	if (!node || depth >= maximum_depth || ++nodes > maximum_nodes * 4) {
		throw InvalidInputException("Native rule fragment result limit exceeded");
	}
	auto inherit_estimate = [&](CandidateExpressionId expression, optional_ptr<LogicalOperator> original,
	                            LogicalOperatorType type) {
		if (propagate_partition_to_scan) {
			candidate.SetPartitionEstimate(expression, *root_partition_estimate, memo);
		} else {
			for (auto &entry : partition_nodes) {
				ConsumeWork();
				if (entry.node == original && entry.type == type) {
					candidate.SetPartitionEstimate(expression, entry.estimate, memo);
					break;
				}
			}
		}
		return NativeCandidateInput::NewExpression(expression);
	};
	for (auto &boundary : boundaries) {
		ConsumeWork();
		if (boundary.node == optional_ptr<LogicalOperator>(*node)) {
			if (boundary.seen || !node->children.empty() || node->type != boundary.type ||
			    node->types != boundary.types || node->GetColumnBindings() != boundary.bindings) {
				throw InternalException("Native pass changed a fragment boundary");
			}
			boundary.seen = true;
			if (boundary.scan_source.IsValid()) {
				const auto &source = memo.GetOperatorSnapshot(boundary.scan_source).GetOperator().Cast<LogicalGet>();
				auto estimate = memo.GetPartitionEstimate(boundary.scan_source);
				const bool same_estimate = !propagate_partition_to_scan || (estimate && root_partition_estimate &&
				                                                            *estimate == *root_partition_estimate);
				if (depth && same_estimate &&
				    SameFragmentScan(node->Cast<LogicalGet>(), source, [&]() { ConsumeWork(); })) {
					return NativeCandidateInput::ExistingGroup(boundary.group);
				}
				optional_ptr<LogicalOperator> original = *node;
				auto type = node->type;
				auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(node));
				return inherit_estimate(candidate.AddScanExpression(std::move(captured.snapshot), boundary.scan_source),
				                        original, type);
			}
			return NativeCandidateInput::ExistingGroup(boundary.group);
		}
	}
	if (node->children.empty() && node->type == LogicalOperatorType::LOGICAL_CTE_REF) {
		auto &ref = node->Cast<LogicalCTERef>();
		auto producer = generated_ctes.find(ref.cte_index);
		if (producer == generated_ctes.end() || ref.is_recurring || ref.correlated_columns ||
		    ref.chunk_types.size() != producer->second.size() || ref.bound_columns.size() != ref.chunk_types.size()) {
			throw InternalException("Native fragment CTE consumer has no compatible generated producer");
		}
		for (idx_t i = 0; i < ref.chunk_types.size(); i++) {
			ConsumeWork();
			if (!ref.chunk_types[i].EqualsIncludingCollation(producer->second[i])) {
				throw InternalException("Native fragment CTE consumer differs from its generated producer layout");
			}
		}
		auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(node));
		return NativeCandidateInput::NewExpression(candidate.AddExpression(std::move(captured.snapshot), {}));
	}
	if (node->children.empty()) {
		throw InternalException("Native pass created an unregistered fragment boundary");
	}
	for (auto &child : node->children) {
		if (!child) {
			throw InternalException("Native pass left an empty fragment child");
		}
	}
	optional_ptr<LogicalOperator> original = *node;
	auto type = node->type;
	TableIndex cte_index;
	vector<LogicalType> cte_types;
	if (type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
		auto &cte = node->Cast<LogicalMaterializedCTE>();
		if (node->children.size() != 2 || cte.column_count != node->children[0]->types.size()) {
			throw InternalException("Native fragment generated CTE has an invalid producer layout");
		}
		cte_index = cte.table_index;
		cte_types = node->children[0]->types;
	}
	auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(node));
	vector<NativeCandidateInput> children;
	for (idx_t i = 0; i < captured.children.size(); i++) {
		if (cte_index.IsValid() && i == 1 && !generated_ctes.emplace(cte_index, cte_types).second) {
			throw InternalException("Native fragment generated CTE has an ambiguous producer identity");
		}
		children.push_back(CaptureNode(std::move(captured.children[i]), candidate, depth + 1, nodes, generated_ctes));
		if (cte_index.IsValid() && i == 1) {
			generated_ctes.erase(cte_index);
		}
	}
	return inherit_estimate(candidate.AddExpression(std::move(captured.snapshot), std::move(children)), original, type);
}

optional<NativeCandidatePlan> NativeRuleFragment::CreateCandidatePlan() {
	CheckCurrent();
	try {
		NativeCandidatePlan result;
		if (rewrite_scans && root_partition_estimate) {
			optional_ptr<LogicalOperator> current = *plan;
			while (current->type == LogicalOperatorType::LOGICAL_PROJECTION && current->children.size() == 1) {
				ConsumeWork();
				current = *current->children[0];
			}
			propagate_partition_to_scan =
			    current->type == LogicalOperatorType::LOGICAL_GET && current->children.empty();
		}
		idx_t nodes = 0;
		unordered_map<TableIndex, vector<LogicalType>> generated_ctes;
		auto root = CaptureNode(std::move(plan), result, 0, nodes, generated_ctes);
		if (!root.expression.IsValid()) {
			throw InternalException("A fragment candidate root must contain a new expression");
		}
		if (root_partition_estimate &&
		    result.GetRootSnapshot().GetOperator().type != LogicalOperatorType::LOGICAL_EMPTY_RESULT) {
			result.SetPartitionEstimate(root.expression, *root_partition_estimate, memo);
		}
		for (auto &boundary : boundaries) {
			if (!boundary.seen) {
				throw InternalException("Native pass discarded a fragment boundary");
			}
		}
		return result;
	} catch (const FragmentBudgetExhausted &) {
		return nullopt;
	}
}

} // namespace duckdb
