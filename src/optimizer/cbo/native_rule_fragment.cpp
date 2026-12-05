#include "duckdb/optimizer/cbo/native_rule_fragment.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"

namespace duckdb {
namespace {
struct FragmentBudgetExhausted {};

bool OwnsFragmentOutputs(LogicalOperatorType type) {
	return type == LogicalOperatorType::LOGICAL_PROJECTION || type == LogicalOperatorType::LOGICAL_DUMMY_SCAN ||
	       type == LogicalOperatorType::LOGICAL_GET || type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY;
}
} // namespace

NativeRuleFragment::NativeRuleFragment(const Memo &memo_p, SearchBudget &budget_p, idx_t maximum_nodes_p,
                                       idx_t maximum_depth_p, bool mandatory_p)
    : memo(memo_p), budget(budget_p), version(memo.GetVersion()), maximum_nodes(maximum_nodes_p),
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
                                                             SearchBudget &budget, idx_t maximum_nodes,
                                                             idx_t maximum_depth) {
	NativeRuleFragment result(memo, budget, maximum_nodes, maximum_depth);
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
	}
}

unique_ptr<LogicalOperator>
NativeRuleFragment::ExtractLogicalPlan(const Memo &memo, GroupId root,
                                       const std::function<GroupExpressionId(GroupId)> &select, SearchBudget &budget,
                                       Binder &binder) {
	const auto version = memo.GetVersion();
	idx_t nodes = 0;
	std::function<MemoBinding(GroupId, idx_t)> bind = [&](GroupId group, idx_t depth) {
		budget.RecordMandatoryWork();
		if (memo.GetVersion() != version || depth >= 1000 || ++nodes > 100000) {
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
                                                                   ExtractNodeCallback on_extract) {
	NativeRuleFragment extractor(memo, budget, 100000, 1000, true);
	extractor.on_extract = std::move(on_extract);
	idx_t nodes = 0;
	auto result = extractor.CopyNode(binding, 0, nodes);
	bool identity = true;
	for (idx_t i = 0; i < result.output_positions.size(); i++) {
		identity = identity && result.output_positions[i] == i;
	}
	if (identity) {
		return std::move(result.plan);
	}
	auto bindings = result.plan->GetColumnBindings();
	vector<unique_ptr<Expression>> expressions;
	for (auto position : result.output_positions) {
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
		throw NotImplementedException("Cannot copy an opaque group as a native rule fragment");
	}
	auto owner = memo.GetExpressionGroup(binding.expression);
	auto &snapshot = memo.GetOperatorSnapshot(binding.expression);
	auto &child_groups = memo.GetChildGroups(binding.expression);
	if (binding.children.size() != child_groups.size()) {
		throw InternalException("Native fragment binding has incompatible arity");
	}
	auto node = snapshot.CopyOperatorWithoutChildren();
	CheckCurrent();
	column_binding_map_t<ColumnBinding> replacements;
	for (idx_t i = 0; i < binding.children.size(); i++) {
		if (binding.children[i].group != child_groups[i]) {
			throw InternalException("Native fragment child group does not match its expression");
		}
		auto child = CopyNode(binding.children[i], depth + 1, nodes);
		auto actual = child.plan->GetColumnBindings();
		auto &original = snapshot.GetChildOutputBindings()[i];
		if (original.size() != child.output_positions.size()) {
			throw InternalException("Native fragment child output arity changed");
		}
		bool preserves_order = true;
		for (idx_t slot = 0; slot < original.size(); slot++) {
			preserves_order = preserves_order && child.output_positions[slot] == slot;
			ConsumeWork();
			auto target = actual[child.output_positions[slot]];
			auto inserted = replacements.emplace(original[slot], target);
			if (!inserted.second && inserted.first->second != target) {
				throw InternalException("Ambiguous native fragment input binding");
			}
		}
		auto projection = LogicalOperatorVisitor::GetProjectionMap(*node, i);
		if (projection) {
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
	LogicalOperatorVisitor::EnumerateExpressions(*node, [&](optional_ptr<unique_ptr<Expression>> expression) {
		ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
		    *expression, [&](BoundColumnRefExpression &ref, unique_ptr<Expression> &slot) {
			    ConsumeWork();
			    auto found = replacements.find(ref.Binding());
			    if (!ref.Depth() && found != replacements.end()) {
				    slot = ref.WithBinding(found->second);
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
		if (!OwnsFragmentOutputs(node->type) && found != replacements.end()) {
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
		boundaries.push_back({*node, owner, node->type, actual, node->types});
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
                                                     idx_t depth, idx_t &nodes) {
	ConsumeWork();
	if (!node || depth >= maximum_depth || ++nodes > maximum_nodes * 4) {
		throw InvalidInputException("Native rule fragment result limit exceeded");
	}
	for (auto &boundary : boundaries) {
		ConsumeWork();
		if (boundary.node == optional_ptr<LogicalOperator>(*node)) {
			if (boundary.seen || !node->children.empty() || node->type != boundary.type ||
			    node->types != boundary.types || node->GetColumnBindings() != boundary.bindings) {
				throw InternalException("Native pass changed a fragment boundary");
			}
			boundary.seen = true;
			return NativeCandidateInput::ExistingGroup(boundary.group);
		}
	}
	if (node->children.empty()) {
		throw InternalException("Native pass created an unregistered fragment boundary");
	}
	for (auto &child : node->children) {
		if (!child) {
			throw InternalException("Native pass left an empty fragment child");
		}
	}
	auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(node));
	vector<NativeCandidateInput> children;
	for (auto &child : captured.children) {
		children.push_back(CaptureNode(std::move(child), candidate, depth + 1, nodes));
	}
	return NativeCandidateInput::NewExpression(
	    candidate.AddExpression(std::move(captured.snapshot), std::move(children)));
}

optional<NativeCandidatePlan> NativeRuleFragment::CreateCandidatePlan() {
	CheckCurrent();
	try {
		NativeCandidatePlan result;
		idx_t nodes = 0;
		auto root = CaptureNode(std::move(plan), result, 0, nodes);
		if (!root.expression.IsValid()) {
			throw InternalException("A fragment candidate root must contain a new expression");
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
