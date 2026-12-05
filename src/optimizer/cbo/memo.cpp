#include "duckdb/optimizer/cbo/memo.hpp"
#include "duckdb/optimizer/cbo/native_candidate_plan.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"

#include "duckdb/common/types/hash.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"

namespace duckdb {

Memo::Memo(idx_t maximum_depth_p, idx_t maximum_nodes_p)
    : maximum_depth(maximum_depth_p), maximum_nodes(maximum_nodes_p) {
	if (!maximum_depth || !maximum_nodes) {
		throw InvalidInputException("Memo limits must be positive");
	}
}

void Memo::CheckDepthLimit(idx_t depth) const {
	if (depth >= maximum_depth) {
		throw InvalidInputException("Memo depth limit exceeded");
	}
}

GroupId Memo::ResolveGroup(GroupId group) const {
	if (!group.IsValid() || group.index >= groups.size()) {
		throw InternalException("Group ID does not belong to this Memo");
	}
	idx_t steps = 0;
	while (groups[group.index]->parent != group) {
		group = groups[group.index]->parent;
		if (++steps > groups.size()) {
			throw InternalException("Cycle in Memo group parents");
		}
	}
	return group;
}

vector<idx_t> Memo::GetGroupSlotMapping(GroupId from, GroupId to, const std::function<void()> &checkpoint) const {
	if (ResolveGroup(from) != ResolveGroup(to)) {
		throw InternalException("Cannot map outputs between unrelated Memo groups");
	}
	auto root_slots = [&](GroupId group) {
		vector<idx_t> slots;
		for (idx_t i = 0; i < groups[group.index]->types.size(); i++) {
			if (checkpoint) {
				checkpoint();
			}
			slots.push_back(i);
		}
		while (groups[group.index]->parent != group) {
			if (checkpoint) {
				checkpoint();
			}
			auto &entry = *groups[group.index];
			for (auto &slot : slots) {
				if (checkpoint) {
					checkpoint();
				}
				slot = entry.parent_slots[slot];
			}
			group = entry.parent;
		}
		return slots;
	};
	auto source = root_slots(from);
	auto target = root_slots(to);
	vector<idx_t> inverse(target.size());
	for (idx_t i = 0; i < target.size(); i++) {
		inverse[target[i]] = i;
	}
	for (auto &slot : source) {
		slot = inverse[slot];
	}
	return source;
}

GroupExpressionId Memo::GetRepresentativeExpressionId(GroupId group) const {
	group = ResolveGroup(group);
	auto id = groups[group.index]->representative;
	if (!id.IsValid() || id.index >= expressions.size() || expressions[id.index]->group != group) {
		throw InternalException("Memo group has no representative");
	}
	return id;
}

const vector<ColumnBinding> &Memo::GetOriginalOutputBindings(GroupId group) const {
	ResolveGroup(group);
	return groups[group.index]->original_bindings;
}

const Memo::GroupExpression &Memo::GetRepresentativeExpression(GroupId group) const {
	return *expressions[GetRepresentativeExpressionId(group).index];
}

vector<idx_t> Memo::GetOutputSlotMapping(GroupId group) const {
	auto canonical = ResolveGroup(group);
	GetOutputBindings(canonical);
	vector<idx_t> slots;
	for (idx_t i = 0; i < groups[group.index]->types.size(); i++) {
		slots.push_back(i);
	}
	while (group != canonical) {
		auto &entry = *groups[group.index];
		for (auto &slot : slots) {
			slot = entry.parent_slots[slot];
		}
		group = entry.parent;
	}
	for (auto &slot : slots) {
		slot = groups[canonical.index]->cached_slots[slot];
	}
	return slots;
}

vector<ColumnBinding> Memo::GetOutputBindings(GroupId group) const {
	auto canonical = ResolveGroup(group);
	auto &entry = *groups[canonical.index];
	if (entry.cache_epoch != binding_epoch) {
		idx_t remaining = maximum_nodes;
		ExtractGroupPlan(canonical, 0, remaining);
	}
	return entry.cached_bindings;
}

void Memo::ValidateLogicalPlan(const LogicalOperator &node, idx_t depth) const {
	CheckDepthLimit(depth);
	NativeOperatorSnapshot::ValidateSupportedOperator(node);
	for (auto &child : node.children) {
		if (!child) {
			throw InternalException("Null child in Memo input");
		}
		ValidateLogicalPlan(*child, depth + 1);
	}
}

GroupId Memo::InsertLogicalPlan(unique_ptr<LogicalOperator> plan) {
	if (!plan) {
		throw InternalException("Null Memo input");
	}
	ValidateLogicalPlan(*plan, 0);
	plan->ResolveOperatorTypes();
	auto old_groups = groups.size();
	auto old_expressions = expressions.size();
	auto old_version = version;
	auto old_index = index;
	try {
		return ResolveGroup(InsertLogicalPlanInternal(std::move(plan), 0));
	} catch (...) {
		groups.resize(old_groups);
		expressions.resize(old_expressions);
		index = std::move(old_index);
		version = old_version;
		throw;
	}
}

GroupId Memo::InsertLogicalPlanInternal(unique_ptr<LogicalOperator> plan, idx_t depth) {
	CheckDepthLimit(depth);
	auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(plan));
	vector<GroupId> children;
	for (auto &child : captured.children) {
		children.push_back(InsertLogicalPlanInternal(std::move(child), depth + 1));
	}
	return InsertGroupExpressionInternal(std::move(captured.snapshot), std::move(children)).group;
}

MemoInsertion Memo::InsertGroupExpression(unique_ptr<NativeOperatorSnapshot> snapshot, vector<GroupId> children) {
	auto result = InsertGroupExpressionInternal(std::move(snapshot), std::move(children));
	result.group = ResolveGroup(result.group);
	return result;
}

MemoInsertion Memo::InsertEquivalentExpression(GroupId target, unique_ptr<NativeOperatorSnapshot> snapshot,
                                               vector<GroupId> children, vector<idx_t> output_mapping) {
	ResolveGroup(target);
	auto old_groups = groups.size();
	auto old_expressions = expressions.size();
	auto old_version = version;
	auto old_index = index;
	try {
		auto result = InsertGroupExpressionInternal(std::move(snapshot), std::move(children));
		MergeGroups(target, result.group, std::move(output_mapping));
		result.group = ResolveGroup(target);
		return result;
	} catch (...) {
		groups.resize(old_groups);
		expressions.resize(old_expressions);
		index = std::move(old_index);
		version = old_version;
		binding_epoch++;
		throw;
	}
}

optional<MemoInsertion> Memo::InsertEquivalentPlan(GroupId target, NativeCandidatePlan candidate,
                                                   vector<idx_t> output_mapping,
                                                   const std::function<bool()> &permit_insert,
                                                   const std::function<void()> &check_interrupt) {
	ResolveGroup(target);
	candidate.GetRootSnapshot();
	if (candidate.expressions.size() > maximum_nodes) {
		throw InvalidInputException("Memo candidate node limit exceeded");
	}
	vector<bool> reached(candidate.expressions.size(), false);
	vector<idx_t> pending {candidate.expressions.size() - 1};
	while (!pending.empty()) {
		if (check_interrupt) {
			check_interrupt();
		}
		auto current = pending.back();
		pending.pop_back();
		if (reached[current]) {
			continue;
		}
		reached[current] = true;
		for (auto &child : candidate.expressions[current].children) {
			if (child.expression.IsValid()) {
				pending.push_back(child.expression.index);
			} else {
				ResolveGroup(child.group);
			}
		}
	}
	if (std::find(reached.begin(), reached.end(), false) != reached.end()) {
		throw InvalidInputException("Native candidate contains an unused expression");
	}
	auto old_groups = groups.size();
	auto old_expressions = expressions.size();
	auto old_version = version;
	auto old_index = index;
	auto restore = [&]() {
		groups.resize(old_groups);
		expressions.resize(old_expressions);
		index = std::move(old_index);
		version = old_version;
		binding_epoch++;
	};
	try {
		vector<GroupId> inserted;
		vector<idx_t> depths;
		MemoInsertion result;
		for (auto &expression : candidate.expressions) {
			if (check_interrupt) {
				check_interrupt();
			}
			if (permit_insert && !permit_insert()) {
				restore();
				return nullopt;
			}
			vector<GroupId> children;
			idx_t depth = 0;
			for (auto &child : expression.children) {
				if (child.expression.IsValid()) {
					children.push_back(inserted[child.expression.index]);
					depth = MaxValue(depth, depths[child.expression.index] + 1);
				} else {
					children.push_back(child.group);
				}
			}
			CheckDepthLimit(depth);
			result = InsertGroupExpressionInternal(std::move(expression.snapshot), std::move(children));
			inserted.push_back(result.group);
			depths.push_back(depth);
		}
		MergeGroups(target, result.group, std::move(output_mapping));
		result.group = ResolveGroup(target);
		return result;
	} catch (...) {
		restore();
		throw;
	}
}

MemoInsertion Memo::InsertGroupExpressionInternal(unique_ptr<NativeOperatorSnapshot> snapshot,
                                                  vector<GroupId> children) {
	if (!snapshot || snapshot->GetChildOutputBindings().size() != children.size()) {
		throw InternalException("Memo child arity mismatch");
	}
	for (idx_t i = 0; i < children.size(); i++) {
		ResolveGroup(children[i]);
		if (groups[children[i].index]->original_bindings != snapshot->GetChildOutputBindings()[i]) {
			throw InternalException("Memo child output boundary mismatch");
		}
		if (groups[children[i].index]->types != snapshot->GetChildOutputTypes()[i]) {
			throw InternalException("Memo child output type mismatch");
		}
	}
	auto expression = make_uniq<GroupExpression>();
	expression->snapshot = std::move(snapshot);
	expression->children = std::move(children);
	expression->occurrence = expression->snapshot->RequiresSeparateEvaluation() ? expressions.size() + 1 : 0;
	auto hash = HashGroupExpression(*expression);
	auto bucket = index.find(hash);
	if (bucket != index.end()) {
		for (auto id : bucket->second) {
			if (GroupExpressionsEqual(*expression, *expressions[id.index])) {
				return {expressions[id.index]->group, id};
			}
		}
	}
	if (groups.size() >= maximum_nodes) {
		throw InvalidInputException("Memo group limit exceeded");
	}
	auto group = make_uniq<Group>();
	group->parent = GroupId(groups.size());
	group->representative = GroupExpressionId(expressions.size());
	group->original_bindings = expression->snapshot->GetOutputBindings();
	group->types = expression->snapshot->GetOperator().types;
	if (group->types.size() != group->original_bindings.size()) {
		throw InternalException("Memo output type count mismatch");
	}
	for (idx_t i = 0; i < group->types.size(); i++) {
		group->parent_slots.push_back(i);
	}
	if (binding_epoch == 0) {
		group->cache_epoch = binding_epoch;
		group->cached_bindings = group->original_bindings;
		group->cached_types = group->types;
		group->cached_slots = group->parent_slots;
	}
	expression->group = group->parent;
	auto result = expression->group;
	auto old_groups = groups.size();
	auto old_expressions = expressions.size();
	try {
		groups.push_back(std::move(group));
		expressions.push_back(std::move(expression));
		index[hash].push_back(GroupExpressionId(old_expressions));
	} catch (...) {
		groups.resize(old_groups);
		expressions.resize(old_expressions);
		throw;
	}
	version++;
	return {result, GroupExpressionId(old_expressions)};
}

void Memo::RemapInputBindings(const GroupExpression &expression, LogicalOperator &node) const {
	column_binding_map_t<ColumnBinding> replacements;
	for (idx_t i = 0; i < expression.children.size(); i++) {
		auto bindings = GetOutputBindings(expression.children[i]);
		auto slots = GetOutputSlotMapping(expression.children[i]);
		auto &original = expression.snapshot->GetChildOutputBindings()[i];
		for (idx_t j = 0; j < original.size(); j++) {
			auto target = bindings[slots[j]];
			auto inserted = replacements.emplace(original[j], target);
			if (!inserted.second && inserted.first->second != target) {
				throw InternalException("Ambiguous Memo input binding mapping");
			}
		}
		auto projection = LogicalOperatorVisitor::GetProjectionMap(node, i);
		if (projection) {
			if (projection->empty()) {
				for (idx_t j = 0; j < slots.size(); j++) {
					projection->emplace_back(slots[j]);
				}
			} else {
				for (auto &slot : *projection) {
					if (slot.GetIndex() >= slots.size()) {
						throw InternalException("Invalid Memo projection map");
					}
					slot = ProjectionIndex(slots[slot.GetIndex()]);
				}
			}
		}
	}
	LogicalOperatorVisitor::EnumerateExpressions(node, [&](optional_ptr<unique_ptr<Expression>> expr) {
		ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
		    *expr, [&](BoundColumnRefExpression &reference, unique_ptr<Expression> &slot) {
			    if (reference.Depth() != 0) {
				    return;
			    }
			    auto entry = replacements.find(reference.Binding());
			    if (entry != replacements.end()) {
				    slot = reference.WithBinding(entry->second);
			    }
		    });
	});
}

unique_ptr<LogicalOperator> Memo::CopyOperatorWithRemappedInputs(const GroupExpression &expression) const {
	auto result = expression.snapshot->CopyOperatorWithoutChildren();
	RemapInputBindings(expression, *result);
	return result;
}

static vector<reference<const Expression>> CollectOperatorExpressions(const LogicalOperator &node) {
	vector<reference<const Expression>> result;
	LogicalOperatorVisitor::EnumerateExpressions(
	    node, [&](optional_ptr<const unique_ptr<Expression>> expression) { result.emplace_back(**expression); });
	return result;
}

static bool LimitParametersEqual(const BoundLimitNode &left, const BoundLimitNode &right) {
	if (left.Type() != right.Type()) {
		return false;
	}
	if (left.Type() == LimitNodeType::CONSTANT_VALUE) {
		return left.GetConstantValue() == right.GetConstantValue();
	}
	if (left.Type() == LimitNodeType::CONSTANT_PERCENTAGE) {
		return left.GetConstantPercentage() == right.GetConstantPercentage();
	}
	return true;
}

static bool OperatorParametersEqual(const LogicalOperator &left, const LogicalOperator &right) {
	if (left.type != right.type || left.types != right.types) {
		return false;
	}
	auto l = CollectOperatorExpressions(left);
	auto r = CollectOperatorExpressions(right);
	if (l.size() != r.size()) {
		return false;
	}
	for (idx_t i = 0; i < l.size(); i++) {
		if (!l[i].get().Equals(r[i].get())) {
			return false;
		}
	}
	switch (left.type) {
	case LogicalOperatorType::LOGICAL_PROJECTION:
		return left.Cast<LogicalProjection>().table_index == right.Cast<LogicalProjection>().table_index;
	case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
		return left.Cast<LogicalDummyScan>().table_index == right.Cast<LogicalDummyScan>().table_index;
	case LogicalOperatorType::LOGICAL_FILTER:
		return left.Cast<LogicalFilter>().projection_map == right.Cast<LogicalFilter>().projection_map;
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY: {
		auto &a = left.Cast<LogicalAggregate>();
		auto &b = right.Cast<LogicalAggregate>();
		return a.group_index == b.group_index && a.aggregate_index == b.aggregate_index &&
		       a.groupings_index == b.groupings_index && a.groups.size() == b.groups.size() &&
		       a.expressions.size() == b.expressions.size() && a.grouping_sets == b.grouping_sets &&
		       a.grouping_functions == b.grouping_functions && a.distinct_validity == b.distinct_validity &&
		       a.preserve_input_order == b.preserve_input_order;
	}
	case LogicalOperatorType::LOGICAL_ORDER_BY: {
		auto &a = left.Cast<LogicalOrder>();
		auto &b = right.Cast<LogicalOrder>();
		if (a.projection_map != b.projection_map || a.orders.size() != b.orders.size()) {
			return false;
		}
		for (idx_t i = 0; i < a.orders.size(); i++) {
			if (a.orders[i].type != b.orders[i].type || a.orders[i].null_order != b.orders[i].null_order) {
				return false;
			}
		}
		return true;
	}
	case LogicalOperatorType::LOGICAL_LIMIT: {
		auto &a = left.Cast<LogicalLimit>();
		auto &b = right.Cast<LogicalLimit>();
		return LimitParametersEqual(a.limit_val, b.limit_val) && LimitParametersEqual(a.offset_val, b.offset_val) &&
		       a.unpruned_offset == b.unpruned_offset;
	}
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN: {
		auto &a = left.Cast<LogicalComparisonJoin>();
		auto &b = right.Cast<LogicalComparisonJoin>();
		if (a.join_type != b.join_type || a.mark_index != b.mark_index || a.mark_types != b.mark_types ||
		    a.delim_flipped != b.delim_flipped || a.left_projection_map != b.left_projection_map ||
		    a.right_projection_map != b.right_projection_map || a.conditions.size() != b.conditions.size()) {
			return false;
		}
		for (idx_t i = 0; i < a.conditions.size(); i++) {
			if (a.conditions[i].IsComparison() != b.conditions[i].IsComparison()) {
				return false;
			}
			if (a.conditions[i].IsComparison() &&
			    a.conditions[i].GetComparisonType() != b.conditions[i].GetComparisonType()) {
				return false;
			}
		}
		return true;
	}
	default:
		return true;
	}
}

hash_t Memo::HashGroupExpression(const GroupExpression &expression) const {
	hash_t hash = CombineHash(static_cast<hash_t>(expression.snapshot->GetOperator().type), expression.occurrence);
	for (auto child : expression.children) {
		hash = CombineHash(hash, ResolveGroup(child).index);
	}
	if (!expression.occurrence) {
		auto normalized = CopyOperatorWithRemappedInputs(expression);
		if (normalized->type == LogicalOperatorType::LOGICAL_PROJECTION) {
			hash = CombineHash(hash, normalized->Cast<LogicalProjection>().table_index.index);
		} else if (normalized->type == LogicalOperatorType::LOGICAL_DUMMY_SCAN) {
			hash = CombineHash(hash, normalized->Cast<LogicalDummyScan>().table_index.index);
		}
		switch (normalized->type) {
		case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY: {
			auto &aggregate = normalized->Cast<LogicalAggregate>();
			hash = CombineHash(hash, aggregate.group_index.index);
			hash = CombineHash(hash, aggregate.aggregate_index.index);
			hash = CombineHash(hash, aggregate.groupings_index.index);
			hash = CombineHash(hash, aggregate.groups.size());
			hash = CombineHash(hash, aggregate.preserve_input_order);
			hash = CombineHash(hash, static_cast<hash_t>(aggregate.distinct_validity));
			for (auto &set : aggregate.grouping_sets) {
				hash = CombineHash(hash, set.size());
				for (auto group : set) {
					hash = CombineHash(hash, group.GetIndex());
				}
			}
			for (auto &function : aggregate.grouping_functions) {
				hash = CombineHash(hash, function.size());
				for (auto group : function) {
					hash = CombineHash(hash, group.GetIndex());
				}
			}
			break;
		}
		case LogicalOperatorType::LOGICAL_ORDER_BY: {
			auto &order = normalized->Cast<LogicalOrder>();
			for (auto &key : order.orders) {
				hash = CombineHash(hash, static_cast<hash_t>(key.type));
				hash = CombineHash(hash, static_cast<hash_t>(key.null_order));
			}
			for (auto slot : order.projection_map) {
				hash = CombineHash(hash, slot.GetIndex());
			}
			break;
		}
		case LogicalOperatorType::LOGICAL_LIMIT: {
			auto &limit = normalized->Cast<LogicalLimit>();
			for (auto item : {&limit.limit_val, &limit.offset_val}) {
				hash = CombineHash(hash, static_cast<hash_t>(item->Type()));
				if (item->Type() == LimitNodeType::CONSTANT_VALUE) {
					hash = CombineHash(hash, item->GetConstantValue());
				} else if (item->Type() == LimitNodeType::CONSTANT_PERCENTAGE) {
					hash = CombineHash(hash, Value::DOUBLE(item->GetConstantPercentage()).Hash());
				}
			}
			break;
		}
		default:
			break;
		}
		for (auto &expr : CollectOperatorExpressions(*normalized)) {
			hash = CombineHash(hash, expr.get().Hash());
		}
	}
	return hash;
}

bool Memo::GroupExpressionsEqual(const GroupExpression &left, const GroupExpression &right) const {
	if (left.occurrence || right.occurrence) {
		return false;
	}
	if (left.children.size() != right.children.size()) {
		return false;
	}
	for (idx_t i = 0; i < left.children.size(); i++) {
		if (ResolveGroup(left.children[i]) != ResolveGroup(right.children[i])) {
			return false;
		}
	}
	return OperatorParametersEqual(*CopyOperatorWithRemappedInputs(left), *CopyOperatorWithRemappedInputs(right));
}

unique_ptr<LogicalOperator> Memo::ExtractGroupPlan(GroupId group, idx_t depth, idx_t &remaining) const {
	group = ResolveGroup(group);
	vector<idx_t> slots;
	auto node = ExtractExpressionPlan(GetRepresentativeExpression(group), depth, remaining, slots);
	auto &entry = *groups[group.index];
	entry.cached_bindings = node->GetColumnBindings();
	entry.cached_types = node->types;
	entry.cached_slots = std::move(slots);
	entry.cache_epoch = binding_epoch;
	return node;
}

unique_ptr<LogicalOperator> Memo::ExtractExpressionPlan(const GroupExpression &expression, idx_t depth,
                                                        idx_t &remaining, vector<idx_t> &slots) const {
	CheckDepthLimit(depth);
	if (!remaining) {
		throw InvalidInputException("Memo materialization node limit exceeded");
	}
	remaining--;
	vector<unique_ptr<LogicalOperator>> children;
	for (auto child : expression.children) {
		children.push_back(ExtractGroupPlan(child, depth + 1, remaining));
	}
	auto node = CopyOperatorWithRemappedInputs(expression);
	column_binding_map_t<ColumnBinding> replacement;
	for (idx_t i = 0; i < children.size(); i++) {
		auto actual = children[i]->GetColumnBindings();
		auto slots = GetOutputSlotMapping(expression.children[i]);
		auto &original = expression.snapshot->GetChildOutputBindings()[i];
		for (idx_t j = 0; j < original.size(); j++) {
			replacement.emplace(original[j], actual[slots[j]]);
		}
	}
	node->children = std::move(children);
	node->ResolveOperatorTypes();
	auto actual = node->GetColumnBindings();
	vector<bool> used(actual.size(), false);
	slots.clear();
	for (auto binding : expression.snapshot->GetOutputBindings()) {
		auto mapped = replacement.find(binding);
		if (mapped != replacement.end() && node->type != LogicalOperatorType::LOGICAL_PROJECTION &&
		    node->type != LogicalOperatorType::LOGICAL_GET && node->type != LogicalOperatorType::LOGICAL_DUMMY_SCAN &&
		    node->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			binding = mapped->second;
		}
		idx_t found = actual.size();
		for (idx_t i = 0; i < actual.size(); i++) {
			if (!used[i] && actual[i] == binding) {
				found = i;
				break;
			}
		}
		if (found == actual.size()) {
			throw InternalException("Memo materialization lost an output slot");
		}
		used[found] = true;
		slots.push_back(found);
	}
	return node;
}

unique_ptr<LogicalOperator> Memo::ExtractLogicalPlan(GroupId group) const {
	idx_t remaining = maximum_nodes;
	return ExtractGroupPlan(group, 0, remaining);
}

unique_ptr<LogicalOperator> Memo::ExtractLogicalPlan(GroupExpressionId expression) const {
	GetOperatorSnapshot(expression);
	idx_t remaining = maximum_nodes;
	vector<idx_t> slots;
	return ExtractExpressionPlan(*expressions[expression.index], 0, remaining, slots);
}

bool Memo::CanReachGroup(GroupId from, GroupId target, vector<bool> &visited, idx_t depth) const {
	CheckDepthLimit(depth);
	from = ResolveGroup(from);
	if (from == target) {
		return true;
	}
	if (visited[from.index]) {
		return false;
	}
	visited[from.index] = true;
	for (auto &expression : expressions) {
		if (ResolveGroup(expression->group) != from) {
			continue;
		}
		for (auto child : expression->children) {
			if (CanReachGroup(child, target, visited, depth + 1)) {
				return true;
			}
		}
	}
	return false;
}

vector<idx_t> Memo::CollectEvaluationOccurrences(GroupId group, idx_t depth) const {
	struct Summary {
		idx_t expanded_nodes = 1;
		vector<idx_t> occurrences;
	};
	unordered_map<idx_t, Summary> cache;
	std::function<const Summary &(GroupId, idx_t)> collect = [&](GroupId current, idx_t level) -> const Summary & {
		CheckDepthLimit(level);
		current = ResolveGroup(current);
		auto entry = cache.find(current.index);
		if (entry != cache.end()) {
			return entry->second;
		}
		Summary result;
		auto &expression = GetRepresentativeExpression(current);
		if (expression.occurrence) {
			result.occurrences.push_back(expression.occurrence);
		}
		for (auto child : expression.children) {
			auto &child_summary = collect(child, level + 1);
			if (child_summary.expanded_nodes > maximum_nodes - result.expanded_nodes) {
				throw InvalidInputException("Memo occurrence traversal limit exceeded");
			}
			result.expanded_nodes += child_summary.expanded_nodes;
			if (child_summary.occurrences.size() > maximum_nodes - result.occurrences.size()) {
				throw InvalidInputException("Memo occurrence limit exceeded");
			}
			result.occurrences.insert(result.occurrences.end(), child_summary.occurrences.begin(),
			                          child_summary.occurrences.end());
		}
		std::sort(result.occurrences.begin(), result.occurrences.end());
		return cache.emplace(current.index, std::move(result)).first->second;
	};
	return collect(group, depth).occurrences;
}

vector<reference<const Expression>> Memo::CollectCorrelatedReferences(GroupId group) const {
	vector<reference<const Expression>> result;
	vector<bool> visited(groups.size(), false);
	std::function<void(GroupId, idx_t)> visit = [&](GroupId current, idx_t depth) {
		CheckDepthLimit(depth);
		current = ResolveGroup(current);
		if (visited[current.index]) {
			return;
		}
		visited[current.index] = true;
		auto &expression = GetRepresentativeExpression(current);
		for (auto &expr : CollectOperatorExpressions(expression.snapshot->GetOperator())) {
			ExpressionIterator::VisitExpression<BoundColumnRefExpression>(
			    expr.get(), [&](const BoundColumnRefExpression &ref) {
				    if (ref.Depth() &&
				        std::none_of(result.begin(), result.end(), [&](const reference<const Expression> &other) {
					        return ref.Equals(other.get());
				        })) {
					    result.emplace_back(ref);
				    }
			    });
		}
		for (auto child : expression.children) {
			visit(child, depth + 1);
		}
	};
	visit(group, 0);
	return result;
}

void Memo::MergeGroupRepresentatives(GroupId left, GroupId right, const vector<idx_t> &mapping_p) {
	left = ResolveGroup(left);
	right = ResolveGroup(right);
	if (left == right) {
		return;
	}
	vector<bool> visited(groups.size(), false);
	if (CanReachGroup(left, right, visited, 0)) {
		throw InvalidInputException("Memo merge would create a cycle");
	}
	std::fill(visited.begin(), visited.end(), false);
	if (CanReachGroup(right, left, visited, 0)) {
		throw InvalidInputException("Memo merge would create a cycle");
	}
	if (CollectEvaluationOccurrences(left, 0) != CollectEvaluationOccurrences(right, 0)) {
		throw InvalidInputException("Memo merge changes evaluation occurrences");
	}
	auto left_scope = CollectCorrelatedReferences(left);
	auto right_scope = CollectCorrelatedReferences(right);
	if (left_scope.size() != right_scope.size() ||
	    std::any_of(left_scope.begin(), left_scope.end(), [&](const reference<const Expression> &ref) {
		    return std::none_of(right_scope.begin(), right_scope.end(), [&](const reference<const Expression> &other) {
			    return ref.get().Equals(other.get());
		    });
	    })) {
		throw InvalidInputException("Memo merge changes correlation scope");
	}
	GetOutputBindings(left);
	GetOutputBindings(right);
	auto &a = *groups[left.index];
	auto &b = *groups[right.index];
	auto mapping = mapping_p;
	if (mapping.empty()) {
		for (idx_t i = 0; i < b.cached_types.size(); i++) {
			mapping.push_back(i);
		}
	}
	if (mapping.size() != b.cached_types.size() || mapping.size() != a.cached_types.size()) {
		throw InvalidInputException("Memo merge output arity mismatch");
	}
	vector<bool> seen(mapping.size(), false);
	column_binding_map_t<ColumnBinding> bindings;
	for (idx_t i = 0; i < mapping.size(); i++) {
		if (mapping[i] >= mapping.size() || seen[mapping[i]] || a.cached_types[mapping[i]] != b.cached_types[i]) {
			throw InvalidInputException("Memo merge requires a type-preserving output bijection");
		}
		seen[mapping[i]] = true;
		auto inserted = bindings.emplace(b.cached_bindings[i], a.cached_bindings[mapping[i]]);
		if (!inserted.second && inserted.first->second != a.cached_bindings[mapping[i]]) {
			throw InvalidInputException("Memo merge maps a repeated binding inconsistently");
		}
	}
	vector<idx_t> inverse(mapping.size());
	for (idx_t i = 0; i < a.cached_slots.size(); i++) {
		inverse[a.cached_slots[i]] = i;
	}
	vector<idx_t> parent_slots;
	for (auto slot : b.cached_slots) {
		parent_slots.push_back(inverse[mapping[slot]]);
	}
	b.parent = left;
	b.parent_slots = std::move(parent_slots);
	binding_epoch++;
}

void Memo::MergeGroupsWithOutputMapping(GroupId left, GroupId right, vector<idx_t> mapping) {
	auto left_root = ResolveGroup(left);
	auto right_root = ResolveGroup(right);
	auto &a = *groups[left.index];
	auto &b = *groups[right.index];
	if (mapping.empty()) {
		for (idx_t i = 0; i < b.types.size(); i++) {
			mapping.push_back(i);
		}
	}
	if (mapping.size() != b.types.size() || mapping.size() != a.types.size()) {
		throw InvalidInputException("Memo merge output arity mismatch");
	}
	vector<bool> used(mapping.size(), false);
	column_binding_map_t<ColumnBinding> bindings;
	for (idx_t i = 0; i < mapping.size(); i++) {
		if (mapping[i] >= mapping.size() || used[mapping[i]] || b.types[i] != a.types[mapping[i]]) {
			throw InvalidInputException("Memo merge requires a type-preserving output bijection");
		}
		used[mapping[i]] = true;
		auto inserted = bindings.emplace(b.original_bindings[i], a.original_bindings[mapping[i]]);
		if (!inserted.second && inserted.first->second != a.original_bindings[mapping[i]]) {
			throw InvalidInputException("Memo merge maps a repeated binding inconsistently");
		}
	}
	auto left_slots = GetOutputSlotMapping(left);
	auto right_slots = GetOutputSlotMapping(right);
	vector<idx_t> actual_mapping(mapping.size());
	for (idx_t i = 0; i < mapping.size(); i++) {
		actual_mapping[right_slots[i]] = left_slots[mapping[i]];
	}
	if (left_root == right_root) {
		for (idx_t i = 0; i < actual_mapping.size(); i++) {
			if (actual_mapping[i] != i) {
				throw InvalidInputException("Memo merge conflicts with an existing output mapping");
			}
		}
		return;
	}
	MergeGroupRepresentatives(left_root, right_root, actual_mapping);
}

void Memo::RebuildExpressionIndex() {
	for (;;) {
		unordered_map<hash_t, vector<GroupExpressionId>> rebuilt;
		bool merged = false;
		for (idx_t i = 0; i < expressions.size() && !merged; i++) {
			auto hash = HashGroupExpression(*expressions[i]);
			auto &bucket = rebuilt[hash];
			for (auto other : bucket) {
				if (ResolveGroup(expressions[i]->group) != ResolveGroup(expressions[other.index]->group) &&
				    GroupExpressionsEqual(*expressions[i], *expressions[other.index])) {
					vector<idx_t> left_slots;
					vector<idx_t> right_slots;
					idx_t remaining = maximum_nodes;
					auto left = ExtractExpressionPlan(*expressions[other.index], 0, remaining, left_slots);
					remaining = maximum_nodes;
					auto right = ExtractExpressionPlan(*expressions[i], 0, remaining, right_slots);
					if (left->types != right->types || left->GetColumnBindings() != right->GetColumnBindings()) {
						throw InternalException("Congruent Memo expressions have incompatible native outputs");
					}
					vector<idx_t> inverse(left_slots.size());
					for (idx_t slot = 0; slot < left_slots.size(); slot++) {
						inverse[left_slots[slot]] = slot;
					}
					vector<idx_t> mapping;
					for (auto slot : right_slots) {
						mapping.push_back(inverse[slot]);
					}
					MergeGroupsWithOutputMapping(expressions[other.index]->group, expressions[i]->group,
					                             std::move(mapping));
					merged = true;
					break;
				}
			}
			bucket.push_back(GroupExpressionId(i));
		}
		if (!merged) {
			index = std::move(rebuilt);
			return;
		}
	}
}

void Memo::MergeGroups(GroupId left, GroupId right, vector<idx_t> mapping) {
	ResolveGroup(left);
	ResolveGroup(right);
	vector<GroupId> parents;
	vector<vector<idx_t>> slots;
	for (auto &group : groups) {
		parents.push_back(group->parent);
		slots.push_back(group->parent_slots);
	}
	auto old_index = index;
	auto old_epoch = binding_epoch;
	try {
		MergeGroupsWithOutputMapping(left, right, std::move(mapping));
		if (old_epoch == binding_epoch) {
			return;
		}
		RebuildExpressionIndex();
	} catch (...) {
		for (idx_t i = 0; i < groups.size(); i++) {
			groups[i]->parent = parents[i];
			groups[i]->parent_slots = std::move(slots[i]);
		}
		binding_epoch++;
		index = std::move(old_index);
		throw;
	}
	version++;
}

vector<GroupExpressionId> Memo::GetGroupExpressions(GroupId group) const {
	group = ResolveGroup(group);
	vector<GroupExpressionId> result;
	for (idx_t i = 0; i < expressions.size(); i++) {
		if (ResolveGroup(expressions[i]->group) == group) {
			result.push_back(GroupExpressionId(i));
		}
	}
	return result;
}

const NativeOperatorSnapshot &Memo::GetOperatorSnapshot(GroupExpressionId expression) const {
	if (!expression.IsValid() || expression.index >= expressions.size()) {
		throw InternalException("Expression ID does not belong to this Memo");
	}
	return *expressions[expression.index]->snapshot;
}

const vector<GroupId> &Memo::GetChildGroups(GroupExpressionId expression) const {
	GetOperatorSnapshot(expression);
	return expressions[expression.index]->children;
}

GroupId Memo::GetExpressionGroup(GroupExpressionId expression) const {
	GetOperatorSnapshot(expression);
	return expressions[expression.index]->group;
}

idx_t Memo::GetGroupCount() const {
	return groups.size();
}

idx_t Memo::GetExpressionCount() const {
	return expressions.size();
}

idx_t Memo::GetVersion() const {
	return version;
}

} // namespace duckdb
