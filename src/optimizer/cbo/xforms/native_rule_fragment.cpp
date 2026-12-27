#include "duckdb/planner/operator/logical_secure_view.hpp"
#include "duckdb/planner/operator/logical_pivot.hpp"
#include "duckdb/planner/operator/logical_column_data_get.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_fragment.hpp"
#include "duckdb/optimizer/cbo/base/native_filter_properties.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_recursive_cte.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/planner/operator/logical_expression_get.hpp"
#include "duckdb/planner/operator/logical_extension_operator.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_unnest.hpp"
#include "duckdb/planner/operator/logical_window.hpp"
#include "duckdb/planner/operator/logical_delim_get.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"

namespace duckdb {
namespace {
struct FragmentBudgetExhausted {};
struct FragmentCoverageUnavailable {};

class NativeFragmentInput final : public LogicalExtensionOperator {
public:
	NativeFragmentInput(vector<LogicalType> types_p, vector<ColumnBinding> bindings_p)
	    : input_types(std::move(types_p)), bindings(std::move(bindings_p)) {
	}

	vector<ColumnBinding> GetColumnBindings() override {
		return bindings;
	}

	vector<TableIndex> GetTableIndex() const override {
		vector<TableIndex> result;
		unordered_set<TableIndex> seen;
		for (auto &binding : bindings) {
			if (seen.insert(binding.table_index).second) {
				result.push_back(binding.table_index);
			}
		}
		return result;
	}

	string GetName() const override {
		return "OPAQUE_INPUT";
	}

	optional_ptr<const string> GetTypeBindingVerificationIdentifier() const noexcept override {
		return identifier;
	}

	idx_t EstimateCardinality(ClientContext &) override {
		throw InternalException("Cannot estimate an opaque native fragment input");
	}

	PhysicalOperator &CreatePlan(ClientContext &, PhysicalPlanGenerator &) override {
		throw InternalException("Cannot execute an opaque native fragment input");
	}

protected:
	void ResolveTypes() override {
		types = input_types;
	}

private:
	vector<LogicalType> input_types;
	vector<ColumnBinding> bindings;
	const string identifier = "cbo_fragment_input";
};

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
	case LogicalOperatorType::LOGICAL_PIVOT:
		rebind(op.Cast<LogicalPivot>().pivot_index);
		break;
	case LogicalOperatorType::LOGICAL_PROJECTION:
		rebind(op.Cast<LogicalProjection>().table_index);
		break;
	case LogicalOperatorType::LOGICAL_EXPRESSION_GET:
		rebind(op.Cast<LogicalExpressionGet>().table_index);
		break;
	case LogicalOperatorType::LOGICAL_CTE_REF:
		rebind(op.Cast<LogicalCTERef>().table_index);
		break;
	case LogicalOperatorType::LOGICAL_GET:
		rebind(op.Cast<LogicalGet>().table_index);
		break;
	case LogicalOperatorType::LOGICAL_DELIM_GET:
		rebind(op.Cast<LogicalDelimGet>().table_index);
		break;
	case LogicalOperatorType::LOGICAL_CHUNK_GET:
		rebind(op.Cast<LogicalColumnDataGet>().table_index);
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
	case LogicalOperatorType::LOGICAL_DELIM_JOIN:
	case LogicalOperatorType::LOGICAL_ASOF_JOIN:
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
	return type == LogicalOperatorType::LOGICAL_PIVOT || type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE ||
	       type == LogicalOperatorType::LOGICAL_PROJECTION || type == LogicalOperatorType::LOGICAL_EXPRESSION_GET ||
	       type == LogicalOperatorType::LOGICAL_DELIM_GET || type == LogicalOperatorType::LOGICAL_CHUNK_GET ||
	       type == LogicalOperatorType::LOGICAL_DUMMY_SCAN || type == LogicalOperatorType::LOGICAL_UNION ||
	       type == LogicalOperatorType::LOGICAL_EXCEPT || type == LogicalOperatorType::LOGICAL_INTERSECT ||
	       type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY || type == LogicalOperatorType::LOGICAL_CTE_REF;
}

} // namespace

NativeRuleFragment::NativeRuleFragment(const Memo &memo_p, SearchBudget &budget_p, Binder &binder_p,
                                       idx_t maximum_nodes_p, idx_t maximum_depth_p, bool mandatory_p)
    : memo(memo_p), budget(budget_p), binder(binder_p), version(memo.GetVersion()), revision(memo.GetRevision()),
      maximum_nodes(maximum_nodes_p), maximum_depth(maximum_depth_p), mandatory(mandatory_p) {
	if (!maximum_nodes || !maximum_depth || maximum_nodes > 100000 || maximum_depth > 1000) {
		throw InvalidInputException("Native rule fragment limits are outside supported bounds");
	}
}

void NativeRuleFragment::CheckCurrent() const {
	budget.CheckInterrupt();
	if (memo.GetVersion() != version || memo.GetRevision() != revision) {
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

void NativeRuleFragment::FinishCopy(CopiedNode copied) {
	const auto &actual = copied.output_bindings;
	output_mapping.resize(actual.size());
	for (idx_t i = 0; i < copied.OutputCount(); i++) {
		auto position = copied.OutputPosition(i);
		output_bindings.push_back(actual[position]);
		output_mapping[position] = i;
	}
	plan = std::move(copied.plan);
}

unique_ptr<NativeRuleFragment>
NativeRuleFragment::ResumeBindingCopy(const Memo &memo, const MemoBinding &binding, SearchBudget &budget,
                                      Binder &binder, CopyProgress &progress, bool preserve_partition_estimates,
                                      optional_idx maximum_nodes, optional_idx maximum_depth, bool rewrite_scans,
                                      const CopyNodeObserver &observe_copy) {
	const auto nodes = maximum_nodes.IsValid() ? maximum_nodes.GetIndex() : memo.GetMaximumNodes();
	const auto depth = maximum_depth.IsValid() ? maximum_depth.GetIndex() : memo.GetMaximumDepth();
	auto &fragment = progress.fragment;
	if (!fragment) {
		if (!binding.expression.IsValid()) {
			throw NotImplementedException("Cannot copy an opaque group as a native rule fragment root");
		}
		NativeRuleFragment result(memo, budget, binder, nodes, depth);
		result.root_partition_estimate = memo.GetPartitionEstimate(binding.expression);
		result.rewrite_scans = rewrite_scans;
		result.preserve_partition_estimates = preserve_partition_estimates;
		fragment = make_uniq<NativeRuleFragment>(std::move(result));
	}
	fragment->CheckCurrent();
	if (&fragment->memo != &memo || &fragment->budget != &budget || &fragment->binder != &binder ||
	    fragment->maximum_nodes != nodes || fragment->maximum_depth != depth ||
	    fragment->rewrite_scans != rewrite_scans ||
	    fragment->preserve_partition_estimates != preserve_partition_estimates) {
		throw InternalException("Resumable fragment copy changed search context");
	}
	try {
		fragment->FinishCopy(fragment->CopyNode(binding, 0, progress.nodes, observe_copy, progress));
		progress.nodes = 0;
		return std::move(fragment);
	} catch (const FragmentBudgetExhausted &) {
		return nullptr;
	} catch (const FragmentCoverageUnavailable &) {
		return nullptr;
	}
}

optional<NativeRuleFragment> NativeRuleFragment::CopyBinding(const Memo &memo, const MemoBinding &binding,
                                                             SearchBudget &budget, Binder &binder, idx_t maximum_nodes,
                                                             idx_t maximum_depth, bool rewrite_scans,
                                                             bool preserve_partition_estimates,
                                                             const CopyNodeObserver &observe_copy) {
	NativeRuleFragment result(memo, budget, binder, maximum_nodes, maximum_depth);
	result.rewrite_scans = rewrite_scans;
	result.preserve_partition_estimates = preserve_partition_estimates;
	if (binding.expression.IsValid()) {
		result.root_partition_estimate = memo.GetPartitionEstimate(binding.expression);
	}
	try {
		idx_t nodes = 0;
		result.FinishCopy(result.CopyNode(binding, 0, nodes, observe_copy));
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
                                                                   SearchBudget &budget, Binder &binder) {
	NativeRuleFragment extractor(memo, budget, binder, MinValue<idx_t>(100000, memo.GetMaximumNodes()),
	                             MinValue<idx_t>(1000, memo.GetMaximumDepth()), true);
	idx_t nodes = 0;
	auto result = extractor.CopyNode(binding, 0, nodes);
	bool identity = result.OutputCount() == result.output_bindings.size();
	if (result.output_positions) {
		for (idx_t i = 0; i < result.OutputCount(); i++) {
			identity = identity && (*result.output_positions)[i] == i;
		}
	}
	if (identity) {
		return std::move(result.plan);
	}
	if (++nodes > extractor.maximum_nodes) {
		throw InvalidInputException("Native rule fragment layout node limit exceeded");
	}
	auto projection = CreateLayoutProjection(binder, result.plan->types, result.output_bindings,
	                                         *result.output_positions, [&]() { extractor.ConsumeWork(); });
	projection->children.push_back(std::move(result.plan));
	projection->ResolveOperatorTypesFromChildren();
	return std::move(projection);
}

unique_ptr<LogicalProjection> NativeRuleFragment::CreateLayoutProjection(Binder &binder,
                                                                         const vector<LogicalType> &types,
                                                                         const vector<ColumnBinding> &bindings,
                                                                         const vector<idx_t> &positions,
                                                                         const std::function<void()> &checkpoint) {
	if (types.size() != bindings.size()) {
		throw InternalException("Native layout projection has different binding and type counts");
	}
	vector<unique_ptr<Expression>> expressions;
	for (auto position : positions) {
		checkpoint();
		if (position >= bindings.size()) {
			throw InternalException("Native layout projection has an invalid input position");
		}
		expressions.push_back(make_uniq<BoundColumnRefExpression>(types[position], bindings[position]));
	}
	return make_uniq<LogicalProjection>(binder.GenerateTableIndex(), std::move(expressions));
}

vector<idx_t> NativeRuleFragment::ResolveOutputPositions(
    const vector<ColumnBinding> &original, const vector<ColumnBinding> &actual, bool may_preserve_bindings,
    const std::function<ColumnBinding(ColumnBinding)> &remap_binding, const std::function<void()> &checkpoint) {
	return PositionProgress().Resolve(original, actual, may_preserve_bindings, remap_binding, checkpoint);
}

vector<idx_t> NativeRuleFragment::PositionProgress::Resolve(
    const vector<ColumnBinding> &original, const vector<ColumnBinding> &actual, bool may_preserve_bindings,
    const std::function<ColumnBinding(ColumnBinding)> &remap_binding, const std::function<void()> &checkpoint) {
	if (!mismatch && may_preserve_bindings && actual.size() == original.size()) {
		for (idx_t i = positions.size(); i < actual.size(); i++) {
			checkpoint();
			if (actual[i] != original[i]) {
				mismatch = true;
				break;
			}
			positions.push_back(i);
		}
		if (!mismatch) {
			return std::move(positions);
		}
		positions.clear();
	}
	for (; indexed < actual.size(); indexed++) {
		checkpoint();
		actual_positions[actual[indexed]].push_back(indexed);
	}
	while (positions.size() < original.size()) {
		checkpoint();
		auto remapped = remap_binding(original[positions.size()]);
		auto occurrence = actual_positions.find(remapped);
		auto offset = used[remapped]++;
		if (occurrence == actual_positions.end() || offset >= occurrence->second.size()) {
			throw InternalException("Native fragment lost an output binding");
		}
		positions.push_back(occurrence->second[offset]);
	}
	return std::move(positions);
}

unordered_map<TableIndex, TableIndex>
NativeRuleFragment::RebindLocalOperator(LogicalOperator &node, optional_ptr<Binder> binder,
                                        const column_binding_map_t<ColumnBinding> &replacements, bool unchanged_inputs,
                                        const std::function<void()> &checkpoint, optional_ptr<idx_t> rebound) {
	idx_t visited = 0;
	auto instances = binder ? RebindFragmentInstance(node, *binder) : unordered_map<TableIndex, TableIndex>();
	if (unchanged_inputs && instances.empty()) {
		return instances;
	}
	if (node.type == LogicalOperatorType::LOGICAL_SECURE_VIEW) {
		// Export expressions refer to the original positional schema. Only the live bindings change.
		for (auto &binding : node.Cast<LogicalSecureView>().output_bindings) {
			if (rebound && visited++ < *rebound) {
				continue;
			}
			checkpoint();
			auto found = replacements.find(binding);
			if (found != replacements.end()) {
				binding = found->second;
			}
			if (rebound) {
				(*rebound)++;
			}
		}
	}
	LogicalOperatorVisitor::EnumerateExpressions(node, [&](optional_ptr<unique_ptr<Expression>> expression) {
		ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
		    *expression, [&](BoundColumnRefExpression &ref, unique_ptr<Expression> &slot) {
			    if (rebound && visited++ < *rebound) {
				    return;
			    }
			    checkpoint();
			    if (rebound) {
				    (*rebound)++;
			    }
			    if (ref.Depth()) {
				    return;
			    }
			    auto replacement = replacements.find(ref.Binding());
			    if (replacement != replacements.end()) {
				    slot = ref.WithBinding(replacement->second);
				    return;
			    }
			    auto instance = instances.find(ref.Binding().table_index);
			    if (instance != instances.end()) {
				    slot = ref.WithBinding(ColumnBinding(instance->second, ref.Binding().column_index));
			    }
		    });
	});
	return instances;
}

ColumnBinding NativeRuleFragment::RemapOutputBinding(LogicalOperatorType type, ColumnBinding original,
                                                     const column_binding_map_t<ColumnBinding> &replacements,
                                                     const unordered_map<TableIndex, TableIndex> &instance_bindings) {
	auto instance = instance_bindings.find(original.table_index);
	if (instance != instance_bindings.end()) {
		original.table_index = instance->second;
	} else if (!OwnsFragmentOutputs(type)) {
		auto found = replacements.find(original);
		if (found != replacements.end()) {
			original = found->second;
		}
	}
	return original;
}

void NativeRuleFragment::RebindProjectionMap(LogicalOperator &node, idx_t input, const vector<idx_t> &positions,
                                             bool preserves_order) {
	RebindProjectionMap(node, input, positions, positions.size(), preserves_order);
}

void NativeRuleFragment::RebindProjectionMap(LogicalOperator &node, idx_t input,
                                             optional_ptr<const vector<idx_t>> positions, idx_t count,
                                             bool preserves_order) {
	auto projection = LogicalOperatorVisitor::GetProjectionMap(node, input);
	if (!projection || (node.type == LogicalOperatorType::LOGICAL_FILTER && node.Cast<LogicalFilter>().project_none)) {
		return;
	}
	if (projection->empty()) {
		if (!preserves_order) {
			for (auto position : *positions) {
				projection->emplace_back(position);
			}
		}
		return;
	}
	for (auto &position : *projection) {
		if (position.GetIndex() >= count) {
			throw InternalException("Invalid native fragment projection map");
		}
		if (positions) {
			position = ProjectionIndex((*positions)[position.GetIndex()]);
		}
	}
}

vector<ColumnBinding> NativeRuleFragment::ResolveLocalLayout(LogicalOperator &node,
                                                             const vector<LocalInputLayout> &inputs) {
	idx_t arity;
	switch (node.type) {
	case LogicalOperatorType::LOGICAL_CHUNK_GET:
	case LogicalOperatorType::LOGICAL_DELIM_GET:
	case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
	case LogicalOperatorType::LOGICAL_EMPTY_RESULT:
	case LogicalOperatorType::LOGICAL_CTE_REF:
		arity = 0;
		break;
	case LogicalOperatorType::LOGICAL_GET:
		arity = inputs.empty() ? 0 : 1;
		break;
	case LogicalOperatorType::LOGICAL_FILTER:
	case LogicalOperatorType::LOGICAL_PROJECTION:
	case LogicalOperatorType::LOGICAL_EXPRESSION_GET:
	case LogicalOperatorType::LOGICAL_ORDER_BY:
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
	case LogicalOperatorType::LOGICAL_LIMIT:
	case LogicalOperatorType::LOGICAL_SAMPLE:
	case LogicalOperatorType::LOGICAL_SECURE_VIEW:
	case LogicalOperatorType::LOGICAL_PIVOT:
	case LogicalOperatorType::LOGICAL_UNNEST:
	case LogicalOperatorType::LOGICAL_WINDOW:
	case LogicalOperatorType::LOGICAL_TOP_N:
	case LogicalOperatorType::LOGICAL_TOP_KEY_FILTER:
		arity = 1;
		break;
	case LogicalOperatorType::LOGICAL_ANY_JOIN:
	case LogicalOperatorType::LOGICAL_DELIM_JOIN:
	case LogicalOperatorType::LOGICAL_ASOF_JOIN:
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
	case LogicalOperatorType::LOGICAL_POSITIONAL_JOIN:
	case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
	case LogicalOperatorType::LOGICAL_RECURSIVE_CTE:
	case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE:
	case LogicalOperatorType::LOGICAL_EXCEPT:
	case LogicalOperatorType::LOGICAL_INTERSECT:
		arity = 2;
		break;
	case LogicalOperatorType::LOGICAL_UNION:
		if (inputs.size() < 2) {
			throw InternalException("Native UNION layout needs at least two inputs");
		}
		arity = inputs.size();
		break;
	default:
		throw NotImplementedException("Native operator needs a complete input to resolve its layout");
	}
	if (!node.children.empty() || inputs.size() != arity) {
		throw InternalException("Native local layout has an invalid input count");
	}
	try {
		for (const auto &input : inputs) {
			if (input.types.size() != input.bindings.size()) {
				throw InternalException("Native local layout has different binding and type counts");
			}
			auto carrier = make_uniq<NativeFragmentInput>(input.types, input.bindings);
			carrier->ResolveOperatorTypesFromChildren();
			node.children.push_back(std::move(carrier));
		}
		node.ResolveOperatorTypesFromChildren();
		auto bindings = node.GetColumnBindings();
		node.children.clear();
		return bindings;
	} catch (...) {
		node.children.clear();
		throw;
	}
}

NativeRuleFragment::CopiedNode NativeRuleFragment::CopyNode(const MemoBinding &binding, idx_t depth, idx_t &nodes,
                                                            const CopyNodeObserver &observe_copy,
                                                            optional_ptr<CopyProgress> progress) {
	optional_ptr<CopyProgress::Frame> frame;
	if (!progress || depth == progress->frames.size()) {
		ConsumeWork();
		if (depth >= maximum_depth || ++nodes > maximum_nodes) {
			throw InvalidInputException("Native rule fragment node limit or depth limit exceeded");
		}
		if (progress) {
			auto &next = progress->frames.emplace_back();
			next.group = binding.group;
			next.expression = binding.expression;
		}
	}
	if (progress) {
		frame = progress->frames.at(depth);
		if (frame->group != binding.group || frame->expression != binding.expression) {
			throw InternalException("Resumable fragment copy changed binding");
		}
	}
	if (binding.memo_version != version) {
		throw InternalException("stale native rule fragment binding");
	}
	if (!binding.expression.IsValid()) {
		if (depth == 0) {
			throw NotImplementedException("Cannot copy an opaque group as a native rule fragment root");
		}
		// Native passes may inspect the layout, but must not infer an empty relation.
		optional<MemoOutputLayout> local_layout;
		auto &layout = progress ? progress->opaque_layout : local_layout;
		if (!layout) {
			layout = memo.GetOutputLayout(
			    binding.group, [&]() { ConsumeWork(); }, progress ? &progress->mapping : nullptr);
		}
		vector<LogicalType> local_types;
		auto &types = progress ? progress->opaque_types : local_types;
		types.reserve(layout->GetColumnCount());
		for (idx_t i = types.size(); i < layout->GetColumnCount(); i++) {
			ConsumeWork();
			types.push_back(layout->GetType(i));
		}
		auto bindings = memo.GetOriginalOutputBindings(binding.group);
		auto carrier = make_uniq<NativeFragmentInput>(types, bindings);
		carrier->ResolveOperatorTypesFromChildren();
		boundaries.emplace(reinterpret_cast<uintptr_t>(carrier.get()),
		                   Boundary {binding.group, carrier->type, bindings, std::move(types)});
		if (progress) {
			progress->frames.pop_back();
			progress->opaque_layout = nullopt;
			progress->opaque_types.clear();
			progress->mapping = Memo::SlotMappingProgress();
		}
		return {std::move(carrier), std::move(bindings), nullopt};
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
	const auto type = snapshot.GetOperator().type;
	const bool recursive = type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE;
	const bool materialized = type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE;
	const bool positional_inputs =
	    recursive || type == LogicalOperatorType::LOGICAL_PIVOT || type == LogicalOperatorType::LOGICAL_UNION ||
	    type == LogicalOperatorType::LOGICAL_EXCEPT || type == LogicalOperatorType::LOGICAL_INTERSECT;
	unique_ptr<LogicalOperator> local_node;
	auto &node = frame ? frame->node : local_node;
	if (!node) {
		using ScanBinding = NativeOperatorSnapshot::ScanBinding;
		const auto mode = rewrite_scans && child_groups.empty() ? ScanBinding::COPY_ON_WRITE : ScanBinding::ISOLATED;
		node = snapshot.CopyOperatorWithoutChildren(mode);
		CheckCurrent();
		if (frame && positional_inputs) {
			frame->unchanged = false;
		}
		// A window over an opaque group retains the binding's exact input positions.
		if (frame &&
		    ((node->type == LogicalOperatorType::LOGICAL_WINDOW &&
		      (binding.children.size() != 1 || binding.children.front().expression.IsValid())) ||
		     (binding.children.size() >= 2 && node->type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN &&
		      node->type != LogicalOperatorType::LOGICAL_ANY_JOIN &&
		      node->type != LogicalOperatorType::LOGICAL_DELIM_JOIN &&
		      node->type != LogicalOperatorType::LOGICAL_ASOF_JOIN &&
		      node->type != LogicalOperatorType::LOGICAL_CROSS_PRODUCT &&
		      node->type != LogicalOperatorType::LOGICAL_POSITIONAL_JOIN && !materialized && !positional_inputs))) {
			throw InternalException("Resumable fragment copy cannot restore this input layout");
		}
	}
	TableIndex original_cte;
	if (mandatory && (recursive || materialized)) {
		auto &cte = node->Cast<LogicalCTE>();
		original_cte = cte.table_index;
		cte.table_index = binder.GenerateTableIndex();
		if (!recursive) {
			node->Cast<LogicalMaterializedCTE>().filter_dependency.reset();
		}
	} else if (mandatory && node->type == LogicalOperatorType::LOGICAL_CTE_REF) {
		auto &ref = node->Cast<LogicalCTERef>();
		auto producer = cte_instances.find(ref.cte_index);
		if (producer == cte_instances.end()) {
			throw InternalException("Native fragment CTE consumer has no visible producer");
		}
		ref.cte_index = producer->second;
	}
	const bool restore_input_layout = positional_inputs || type == LogicalOperatorType::LOGICAL_SECURE_VIEW ||
	                                  node->type == LogicalOperatorType::LOGICAL_WINDOW;
	if (positional_inputs && !node->expressions.empty()) {
		throw InternalException("Native set operation has unexpected scalar expressions");
	}
	column_binding_map_t<ColumnBinding> local_replacements;
	auto &replacements = frame ? frame->replacements : local_replacements;
	auto add_replacement = [&](ColumnBinding original, ColumnBinding target) {
		ConsumeWork();
		auto inserted = replacements.emplace(original, target);
		if (!inserted.second && inserted.first->second != target) {
			throw InternalException("Ambiguous native fragment input binding");
		}
	};
	bool unchanged_inputs = frame ? frame->unchanged : !restore_input_layout && !original_cte.IsValid();
	for (idx_t i = frame ? node->children.size() : 0; i < binding.children.size(); i++) {
		if (binding.children[i].group != child_groups[i]) {
			throw InternalException("Native fragment child group does not match its expression");
		}
		if (original_cte.IsValid() && i == 1) {
			auto inserted = cte_instances.emplace(original_cte, node->Cast<LogicalCTE>().table_index);
			if (!inserted.second) {
				throw InternalException("Native fragment has ambiguous CTE producer identity");
			}
		}
		CopiedNode local_child;
		auto &child = frame ? frame->child : local_child;
		if (!child.plan) {
			child = CopyNode(binding.children[i], depth + 1, nodes, observe_copy, progress);
		}
		if (original_cte.IsValid() && i == 1) {
			cte_instances.erase(original_cte);
		}
		auto &actual = child.output_bindings;
		auto &original = snapshot.GetChildOutputBindings()[i];
		if (original.size() != child.OutputCount()) {
			throw InternalException("Native fragment child output arity changed");
		}
		bool ordered = true;
		bool unchanged = unchanged_inputs;
		idx_t checked = 0;
		auto &preserves_order = frame ? frame->preserves_order : ordered;
		auto &unchanged_child = frame ? frame->unchanged_child : unchanged;
		auto &slot = frame ? frame->checked : checked;
		for (; slot < original.size(); slot++) {
			ConsumeWork();
			const auto position = child.OutputPosition(slot);
			preserves_order = preserves_order && position == slot;
			if (position >= actual.size() ||
			    !child.plan->types[position].EqualsIncludingCollation(snapshot.GetChildOutputTypes()[i][slot])) {
				throw InternalException("Native fragment child output type or position changed");
			}
			unchanged_child = unchanged_child && original[slot] == actual[position];
		}
		// CTE readers address producer columns by position even when copying an optional rule binding.
		if ((restore_input_layout || (materialized && i == 0)) &&
		    (!preserves_order || actual.size() != original.size())) {
			if (nodes >= maximum_nodes) {
				throw InvalidInputException("Native rule fragment layout node limit exceeded");
			}
			if (frame) {
				while (frame->layout_paid < child.OutputCount()) {
					ConsumeWork();
					frame->layout_paid++;
				}
				frame->layout_paid = 0;
			}
			nodes++;
			auto projection = CreateLayoutProjection(binder, child.plan->types, actual, *child.output_positions, [&]() {
				if (frame) {
					CheckCurrent();
				} else {
					ConsumeWork();
				}
			});
			projection->estimated_cardinality = child.plan->estimated_cardinality;
			projection->has_estimated_cardinality = child.plan->has_estimated_cardinality;
			projection->children.push_back(std::move(child.plan));
			projection->ResolveOperatorTypesFromChildren();
			child.plan = std::move(projection);
			actual = child.plan->GetColumnBindings();
			child.output_positions.reset();
			preserves_order = true;
		}
		if (!positional_inputs) {
			if (unchanged_inputs && !unchanged_child) {
				for (idx_t previous = 0; previous < i; previous++) {
					// A resumable binary operator can have one previously attached input.
					const auto &bindings = snapshot.GetChildOutputBindings()[previous];
					idx_t start = 0;
					auto &next = frame ? frame->backfilled : start;
					for (; next < bindings.size(); next++) {
						add_replacement(bindings[next], bindings[next]);
					}
				}
				unchanged_inputs = false;
			}
			if (!unchanged_inputs) {
				idx_t local_next = 0;
				auto &next = progress ? progress->replaced : local_next;
				for (; next < original.size(); next++) {
					add_replacement(original[next], actual[child.OutputPosition(next)]);
				}
			}
		}
		RebindProjectionMap(*node, i, child.output_positions ? &*child.output_positions : nullptr, child.OutputCount(),
		                    preserves_order);
		node->children.push_back(std::move(child.plan));
		if (frame) {
			frame->unchanged = unchanged_inputs;
			frame->unchanged_child = true;
			progress->replaced = 0;
			frame->checked = 0;
			frame->preserves_order = true;
		}
	}
	// Table functions can also pass through bindings owned by their child.
	const bool owns_outputs = node->type == LogicalOperatorType::LOGICAL_GET
	                              ? node->Cast<LogicalGet>().projected_input.empty()
	                              : OwnsFragmentOutputs(node->type);
	unordered_map<TableIndex, TableIndex> instance_bindings;
	optional<vector<ColumnBinding>> local_actual;
	auto &actual = progress ? progress->actual : local_actual;
	if (!actual) {
		if (recursive && original_cte.IsValid()) {
			// Keys and payload expressions bind to the recursive output, not either positional input.
			auto &cte = node->Cast<LogicalRecursiveCTE>();
			for (auto column : ProjectionIndex::GetIndexes(cte.column_count)) {
				add_replacement(ColumnBinding(original_cte, column), ColumnBinding(cte.table_index, column));
			}
		}
		instance_bindings = RebindLocalOperator(
		    *node, mandatory ? optional_ptr<Binder>(binder) : nullptr, replacements, unchanged_inputs,
		    [&]() { ConsumeWork(); }, progress ? &progress->rebound : nullptr);
		if (recursive && original_cte.IsValid()) {
			instance_bindings.emplace(original_cte, node->Cast<LogicalRecursiveCTE>().table_index);
		}
		node->ResolveOperatorTypesFromChildren();
	}
	// Instance rebinding is exclusive to mandatory extraction, which never suspends.
	const bool same_outputs = owns_outputs && instance_bindings.empty();
	if (!actual) {
		actual = same_outputs ? snapshot.GetOutputBindings() : node->GetColumnBindings();
	}
	optional<vector<idx_t>> local_positions;
	auto &positions = progress ? progress->resolved : local_positions;
	if (!same_outputs && !positions) {
		PositionProgress local;
		auto &outputs = progress ? progress->outputs : local;
		positions = outputs.Resolve(
		    snapshot.GetOutputBindings(), *actual, (owns_outputs || unchanged_inputs) && instance_bindings.empty(),
		    [&](ColumnBinding original) {
			    return RemapOutputBinding(node->type, original, replacements, instance_bindings);
		    },
		    [&]() { ConsumeWork(); });
	}
	if (binding.group != owner) {
		auto mapping = memo.GetSlotMapping(
		    binding.group, owner, [&]() { ConsumeWork(); }, progress ? &progress->mapping : nullptr);
		if (!mapping.IsIdentity()) {
			vector<idx_t> remapped;
			remapped.reserve(mapping.GetColumnCount());
			for (idx_t i = 0; i < mapping.GetColumnCount(); i++) {
				auto slot = mapping.GetTarget(i);
				remapped.push_back(positions ? (*positions)[slot] : slot);
			}
			positions = std::move(remapped);
		}
	}
	if (node->children.empty()) {
		auto scan_source =
		    rewrite_scans && node->type == LogicalOperatorType::LOGICAL_GET ? binding.expression : GroupExpressionId();
		boundaries.emplace(reinterpret_cast<uintptr_t>(node.get()),
		                   Boundary {owner, node->type, *actual, node->types, false, scan_source});
	}
	if (observe_copy) {
		observe_copy(binding, *node, unchanged_inputs && instance_bindings.empty());
		CheckCurrent();
	}
	if (preserve_partition_estimates) {
		auto estimate = memo.GetPartitionEstimate(binding.expression);
		if (estimate) {
			partition_nodes.emplace(reinterpret_cast<uintptr_t>(node.get()), PartitionNode {node->type, *estimate});
		}
	}
	CopiedNode copied {std::move(node), std::move(*actual), std::move(positions)};
	if (progress) {
		progress->frames.pop_back();
		progress->replaced = 0;
		progress->rebound = 0;
		progress->mapping = Memo::SlotMappingProgress();
		progress->actual = nullopt;
		progress->outputs = PositionProgress();
		progress->resolved = nullopt;
	}
	return copied;
}

unique_ptr<LogicalOperator> &NativeRuleFragment::GetPlan() {
	CheckCurrent();
	return plan;
}

optional<GroupId> NativeRuleFragment::GetInputGroup(const LogicalOperator &input) const {
	CheckCurrent();
	auto boundary = boundaries.find(reinterpret_cast<uintptr_t>(&input));
	return boundary == boundaries.end() ? optional<GroupId>() : optional<GroupId>(boundary->second.group);
}

const vector<ColumnBinding> &NativeRuleFragment::GetOutputBindings() const {
	CheckCurrent();
	return output_bindings;
}

const vector<idx_t> &NativeRuleFragment::GetOutputMapping() const {
	CheckCurrent();
	return output_mapping;
}

optional<NativeCandidatePlan> NativeRuleFragment::ResumeScanPushdownCapture() {
	CheckCurrent();
	if (!scan_estimate_ready) {
		if (!rewrite_scans || boundaries.size() != 1 || !boundaries.begin()->second.scan_source.IsValid() ||
		    preserve_partition_estimates) {
			throw InternalException("Resumable scan pushdown requires one scan boundary");
		}
		if (!scan_cursor) {
			scan_cursor = *plan;
		}
		while (!GetInputGroup(*scan_cursor)) {
			if (!budget.TryConsumeWork(SearchWork::GENERATE) || scan_cursor->children.size() != 1) {
				return nullopt;
			}
			projection_only = projection_only && scan_cursor->type == LogicalOperatorType::LOGICAL_PROJECTION;
			scan_cursor = *scan_cursor->children[0];
		}
		auto &get = scan_cursor->Cast<LogicalGet>();
		const auto &source =
		    memo.GetOperatorSnapshot(boundaries.begin()->second.scan_source).GetOperator().Cast<LogicalGet>();
		if (NativeScanFiltersEqual(get.table_filters, source.table_filters, [&]() { budget.CheckInterrupt(); }) &&
		    get.extra_info.file_filters == source.extra_info.file_filters &&
		    get.extra_info.total_files == source.extra_info.total_files &&
		    get.extra_info.filtered_files == source.extra_info.filtered_files) {
			return nullopt;
		}
		propagate_partition_to_scan = projection_only && root_partition_estimate && get.children.empty();
		boundaries.begin()->second.reuse_scan = false;
		scan_estimate_ready = true;
		scan_cursor = nullptr;
	}
	return ResumeCandidateCapture();
}

void NativeRuleFragment::PrepareScanEstimate() {
	if (scan_estimate_ready || !rewrite_scans || !root_partition_estimate) {
		return;
	}
	if (!scan_cursor) {
		scan_cursor = *plan;
	}
	while (scan_cursor->type == LogicalOperatorType::LOGICAL_PROJECTION && scan_cursor->children.size() == 1) {
		ConsumeWork();
		scan_cursor = *scan_cursor->children[0];
	}
	propagate_partition_to_scan =
	    scan_cursor->type == LogicalOperatorType::LOGICAL_GET && scan_cursor->children.empty();
	scan_cursor = nullptr;
	scan_estimate_ready = true;
}

bool NativeRuleFragment::CanReuseScan(const LogicalOperator &node, GroupExpressionId source,
                                      const std::function<void()> &checkpoint) const {
	if (propagate_partition_to_scan) {
		auto estimate = memo.GetPartitionEstimate(source);
		if (!estimate || !root_partition_estimate || !(*estimate == *root_partition_estimate)) {
			return false;
		}
	}
	return NativeScansEqual(node.Cast<LogicalGet>(), memo.GetOperatorSnapshot(source).GetOperator().Cast<LogicalGet>(),
	                        checkpoint);
}

void NativeRuleFragment::ReleaseEliminatedDelimScans() {
	CheckCurrent();
	// Delim scans are local to the removed owner. Every external input must still be captured once.
	for (auto it = boundaries.begin(); it != boundaries.end();) {
		if (it->second.type == LogicalOperatorType::LOGICAL_DELIM_GET) {
			it = boundaries.erase(it);
		} else {
			++it;
		}
	}
}

optional<NativeCandidatePlan> NativeRuleFragment::ResumeCandidateCapture() {
	CheckCurrent();
	if (boundaries.empty()) {
		throw InternalException("Resumable capture requires fragment boundaries");
	}
	try {
		PrepareScanEstimate();
	} catch (const FragmentBudgetExhausted &) {
		return nullopt;
	}
	// CaptureNode consumes ownership. Finish charging the fixed tree before moving any children.
	if (capture_pending.empty()) {
		capture_pending.emplace_back(*plan);
	}
	while (!capture_pending.empty()) {
		auto &node = capture_pending.back().get();
		idx_t work = 2;
		auto boundary = boundaries.find(reinterpret_cast<uintptr_t>(&node));
		if (boundary == boundaries.end()) {
			if (node.type == LogicalOperatorType::LOGICAL_CTE_REF) {
				work += node.Cast<LogicalCTERef>().chunk_types.size();
			} else if (!propagate_partition_to_scan && !partition_nodes.empty()) {
				work++;
			}
		} else if (boundary->second.scan_source.IsValid()) {
			auto &input = boundary->second;
			if (node.type != input.type || !node.children.empty()) {
				throw InternalException("Native pass changed a fragment boundary");
			}
			if (!input.reuse_scan) {
				input.reuse_scan = &node != plan.get() && CanReuseScan(node, input.scan_source, [&]() {
					CheckCurrent();
					scan_work++;
				});
			}
			if (!*input.reuse_scan && !propagate_partition_to_scan && !partition_nodes.empty()) {
				work++;
			}
		}
		while (scan_work) {
			if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
				return nullopt;
			}
			scan_work--;
		}
		while (node_paid < work) {
			if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
				return nullopt;
			}
			node_paid++;
			capture_paid++;
		}
		capture_pending.pop_back();
		node_paid = 0;
		for (auto child = node.children.rbegin(); child != node.children.rend(); ++child) {
			capture_pending.emplace_back(**child);
		}
	}
	return CreateCandidatePlan();
}

NativeCandidateInput NativeRuleFragment::CaptureNode(unique_ptr<LogicalOperator> node, NativeCandidatePlan &candidate,
                                                     idx_t depth, idx_t &nodes,
                                                     unordered_map<TableIndex, vector<LogicalType>> &generated_ctes) {
	auto charge = [&]() {
		if (capture_paid) {
			CheckCurrent();
			capture_paid--;
		} else {
			ConsumeWork();
		}
	};
	charge();
	if (!node || depth >= maximum_depth || ++nodes > maximum_nodes * 4) {
		throw InvalidInputException("Native rule fragment result limit exceeded");
	}
	const auto identity = reinterpret_cast<uintptr_t>(node.get());
	const auto type = node->type;
	auto inherit_estimate = [&](CandidateExpressionId expression) {
		if (propagate_partition_to_scan) {
			candidate.SetPartitionEstimate(expression, *root_partition_estimate, memo);
		} else if (!partition_nodes.empty()) {
			charge();
			auto partition = partition_nodes.find(identity);
			if (partition != partition_nodes.end() && partition->second.type == type) {
				candidate.SetPartitionEstimate(expression, partition->second.estimate, memo);
			}
		}
		return NativeCandidateInput::NewExpression(expression);
	};
	if (!boundaries.empty()) {
		charge();
	}
	auto found = boundaries.find(identity);
	if (found != boundaries.end()) {
		auto &boundary = found->second;
		if (boundary.seen || !node->children.empty() || type != boundary.type || node->types != boundary.types ||
		    node->GetColumnBindings() != boundary.bindings) {
			throw InternalException("Native pass changed a fragment boundary");
		}
		boundary.seen = true;
		if (!boundary.group.IsValid() && type == LogicalOperatorType::LOGICAL_GET) {
			// Both leaves of a late fetch are sealed together before publication.
			auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(node));
			return inherit_estimate(candidate.AddExpression(std::move(captured.snapshot), {}));
		}
		if (boundary.scan_source.IsValid()) {
			if (depth && (boundary.reuse_scan ? *boundary.reuse_scan
			                                  : CanReuseScan(*node, boundary.scan_source, [&]() { ConsumeWork(); }))) {
				return NativeCandidateInput::ExistingGroup(boundary.group);
			}
			auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(node));
			return inherit_estimate(candidate.AddScanExpression(std::move(captured.snapshot), boundary.scan_source));
		}
		return NativeCandidateInput::ExistingGroup(boundary.group);
	}
	if (node->children.empty() && node->type == LogicalOperatorType::LOGICAL_CTE_REF) {
		auto &ref = node->Cast<LogicalCTERef>();
		auto producer = generated_ctes.find(ref.cte_index);
		if (producer == generated_ctes.end() || ref.is_recurring || ref.correlated_columns ||
		    ref.chunk_types.size() != producer->second.size() || ref.bound_columns.size() != ref.chunk_types.size()) {
			throw InternalException("Native fragment CTE consumer has no compatible generated producer");
		}
		for (idx_t i = 0; i < ref.chunk_types.size(); i++) {
			charge();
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
	// Column pruning may leave a projection-only filter with no remaining map.
	if (depth && type == LogicalOperatorType::LOGICAL_FILTER && node->children.size() == 1 &&
	    node->expressions.empty() && partition_nodes.empty() && !propagate_partition_to_scan) {
		auto &filter = node->Cast<LogicalFilter>();
		auto &child = node->children.front();
		if (filter.projection_map.empty() && (!filter.project_none || child->types.empty())) {
			return CaptureNode(std::move(child), candidate, depth + 1, nodes, generated_ctes);
		}
	}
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
	// New literal VALUES introduce a cardinality anchor, never a new external scan.
	if (type == LogicalOperatorType::LOGICAL_EXPRESSION_GET && node->children.size() == 1 &&
	    node->children[0]->type == LogicalOperatorType::LOGICAL_DUMMY_SCAN && node->children[0]->children.empty() &&
	    !GetInputGroup(*node->children[0]) && node->Cast<LogicalExpressionGet>().IsFoldable()) {
		charge();
		if (!boundaries.empty()) {
			charge();
		}
		if (depth + 1 >= maximum_depth || ++nodes > maximum_nodes * 4) {
			throw InvalidInputException("Native rule fragment result limit exceeded");
		}
		auto values = NativeOperatorSnapshot::CaptureOperator(std::move(node));
		auto dummy = NativeOperatorSnapshot::CaptureOperator(std::move(values.children[0]));
		auto input = candidate.AddExpression(std::move(dummy.snapshot), {});
		return inherit_estimate(
		    candidate.AddExpression(std::move(values.snapshot), {NativeCandidateInput::NewExpression(input)}));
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
	return inherit_estimate(candidate.AddExpression(std::move(captured.snapshot), std::move(children)));
}

optional<NativeCandidatePlan> NativeRuleFragment::CreateCandidatePlan() {
	CheckCurrent();
	try {
		NativeCandidatePlan result;
		PrepareScanEstimate();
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
			if (!boundary.second.seen) {
				throw InternalException("Native pass discarded a fragment boundary");
			}
		}
		return result;
	} catch (const FragmentBudgetExhausted &) {
		return nullopt;
	}
}

} // namespace duckdb
