#include "duckdb/optimizer/cbo/search/memo.hpp"
#include "duckdb/logging/planning_callback_profiler.hpp"
#include "duckdb/optimizer/cbo/search/search_scheduler.hpp"
#include "duckdb/parser/expression_map.hpp"
#include "duckdb/planner/expression/expression_barrier.hpp"
#include "duckdb/planner/expression/shared_expression_equality.hpp"
#include <algorithm>
#include <queue>

#include "duckdb/optimizer/cbo/xforms/native_rule_fragment.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_adapter.hpp"
#include "duckdb/optimizer/cbo/xforms/native_candidate_plan.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/planner/operator/logical_unnest.hpp"
#include "duckdb/planner/operator/logical_window.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"

#include "duckdb/common/types/hash.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_recursive_cte.hpp"
#include "duckdb/planner/operator/logical_delim_get.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"

#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/planner/operator/logical_expression_get.hpp"

namespace duckdb {

static bool OperatorParametersEqual(const LogicalOperator &left, const LogicalOperator &right,
                                    bool renamed_projection = false);

Memo::Memo(idx_t maximum_depth_p, idx_t maximum_nodes_p, optional_ptr<MemoProfile> profile)
    : maximum_depth(maximum_depth_p), maximum_nodes(maximum_nodes_p), profile(profile) {
	if (!maximum_depth || !maximum_nodes) {
		throw InvalidInputException("Memo limits must be positive");
	}
	if (profile) {
		profile->scalar_cache_entry_bytes = sizeof(decltype(GroupExpression::frozen_single_expression_hash));
	}
}

optional_ptr<PlanningCallbackCounter> Memo::ProfileCounter(MemoProfileKind kind) const {
	if (!profile) {
		return nullptr;
	}
	return profile->counters[static_cast<idx_t>(kind)];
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

GroupExpressionId Memo::ResolveExpression(GroupExpressionId expression, const std::function<void()> &checkpoint,
                                          optional_ptr<ResolutionProgress> progress) const {
	if (!GetExpression(expression).duplicate.IsValid()) {
		return expression;
	}
	ResolutionProgress local;
	auto &state = progress ? *progress : local;
	if (state.source != expression || state.revision != GetRevision()) {
		state.source = expression;
		state.current = expression;
		state.revision = GetRevision();
		state.steps = 0;
	}
	while (GetExpression(state.current).duplicate.IsValid()) {
		if (checkpoint) {
			checkpoint();
		}
		state.current = GetExpression(state.current).duplicate;
		if (++state.steps > expressions.size()) {
			throw InternalException("Cycle in Memo duplicate expressions");
		}
	}
	return state.current;
}

idx_t Memo::GetNormalizationVersion() const {
	return normalization_version;
}

bool Memo::HasSameOutputCoordinates(GroupId left, GroupId right, const std::function<void()> &checkpoint) const {
	if (ResolveGroup(left) != ResolveGroup(right)) {
		return false;
	}
	return GetSlotMapping(left, right, checkpoint).IsIdentity();
}

void Memo::ComposeSlots(SlotMappingProgress &state, const std::function<void()> &checkpoint) const {
	const auto width = groups[state.from.index]->types.size();
	// Resolve one slot at a time so a stop inside a parent chain retains both coordinates.
	auto resolve = [&](GroupId group, idx_t column) {
		if (!state.slot_started) {
			if (checkpoint) {
				checkpoint();
			}
			state.cursor = group;
			state.column = column;
			state.slot_started = true;
		}
		while (groups[state.cursor.index]->parent != state.cursor) {
			if (checkpoint) {
				checkpoint();
			}
			auto &entry = *groups[state.cursor.index];
			state.column = entry.parent_slots.at(state.column);
			state.cursor = entry.parent;
		}
		state.slot_started = false;
		return state.column;
	};
	while (state.source.size() < width) {
		state.source.push_back(resolve(state.from, state.source.size()));
		state.inverse.push_back(0);
	}
	while (state.inverted < width) {
		auto target = resolve(state.to, state.inverted);
		state.inverse.at(target) = state.inverted++;
	}
	while (state.composed < width) {
		if (checkpoint) {
			checkpoint();
		}
		auto &slot = state.source[state.composed];
		slot = state.inverse.at(slot);
		state.identity = state.identity && slot == state.composed;
		state.composed++;
	}
}

vector<idx_t> Memo::GetGroupSlotMapping(GroupId from, GroupId to, const std::function<void()> &checkpoint) const {
	auto mapping = GetSlotMapping(from, to, checkpoint);
	if (!mapping.IsIdentity()) {
		return std::move(mapping.slots);
	}
	vector<idx_t> slots;
	slots.reserve(mapping.GetColumnCount());
	for (idx_t i = 0; i < mapping.GetColumnCount(); i++) {
		if (checkpoint) {
			checkpoint();
		}
		slots.push_back(i);
	}
	return slots;
}

MemoSlotMapping::MemoSlotMapping(idx_t column_count_p) : column_count(column_count_p) {
}

MemoSlotMapping::MemoSlotMapping(vector<idx_t> slots_p) : column_count(slots_p.size()), slots(std::move(slots_p)) {
}

idx_t MemoSlotMapping::GetColumnCount() const {
	return column_count;
}

bool MemoSlotMapping::IsIdentity() const {
	return slots.empty();
}

idx_t MemoSlotMapping::GetTarget(idx_t source) const {
	D_ASSERT(source < column_count);
	return slots.empty() ? source : slots[source];
}

optional_idx MemoSlotMapping::FindSource(idx_t target) const {
	if (target >= column_count) {
		return optional_idx();
	}
	if (slots.empty()) {
		return optional_idx(target);
	}
	auto found = std::find(slots.begin(), slots.end(), target);
	D_ASSERT(found != slots.end());
	return optional_idx(idx_t(found - slots.begin()));
}

MemoSlotMapping Memo::GetSlotMapping(GroupId from, GroupId to, const std::function<void()> &checkpoint,
                                     optional_ptr<SlotMappingProgress> progress) const {
	const auto root = ResolveGroup(from);
	if (from == to) {
		return MemoSlotMapping(groups[from.index]->types.size());
	}
	if (root != ResolveGroup(to)) {
		throw InternalException("Cannot map outputs between unrelated Memo groups");
	}
	SlotMappingProgress local;
	auto &state = progress ? *progress : local;
	if (state.revision != GetRevision() || state.from != from || state.to != to) {
		state = SlotMappingProgress();
		state.revision = GetRevision();
		state.from = from;
		state.to = to;
		state.cursor = from;
	}
	while (!state.permutation) {
		if (state.cursor == root) {
			if (state.checked_from) {
				if (progress) {
					state = SlotMappingProgress();
				}
				return MemoSlotMapping(groups[from.index]->types.size());
			}
			state.checked_from = true;
			state.cursor = to;
			continue;
		}
		if (checkpoint) {
			checkpoint();
		}
		auto &entry = *groups[state.cursor.index];
		state.permutation = !entry.parent_slots_identity;
		state.cursor = entry.parent;
	}
	ComposeSlots(state, checkpoint);
	auto result = state.identity ? MemoSlotMapping(state.source.size()) : MemoSlotMapping(std::move(state.source));
	if (progress) {
		state = SlotMappingProgress();
	}
	return result;
}

optional<MemoSlotMapping> Memo::TryGetSlotMapping(GroupId from, GroupId to, SlotMappingProgress &progress,
                                                  SearchBudget &budget, SearchWork work) const {
	struct Incomplete {};
	auto checkpoint = [&]() {
		if (!budget.TryConsumeWork(work)) {
			throw Incomplete();
		}
	};
	try {
		return GetSlotMapping(from, to, checkpoint, progress);
	} catch (const Incomplete &) {
		return nullopt;
	}
}

GroupExpressionId Memo::GetRepresentativeExpressionId(GroupId group) const {
	return GetOriginalRepresentativeExpressionId(ResolveGroup(group));
}

GroupExpressionId Memo::GetOriginalRepresentativeExpressionId(GroupId group) const {
	auto id = TryGetOriginalRepresentativeExpressionId(group);
	if (!id.IsValid()) {
		throw InternalException("Memo group has no representative");
	}
	return id;
}

GroupExpressionId Memo::TryGetOriginalRepresentativeExpressionId(GroupId group) const {
	if (!group.IsValid() || group.index >= groups.size()) {
		throw InternalException("Group ID does not belong to this Memo");
	}
	auto id = groups[group.index]->representative;
	if (!id.IsValid() && groups[group.index]->parent != group) {
		return id;
	}
	if (!id.IsValid() || id.index >= expressions.size() || expressions[id.index]->group != group) {
		throw InternalException("Memo group has no representative");
	}
	return id;
}

bool Memo::IsOriginalSharingPath(GroupId group) const {
	return TryGetOriginalRepresentativeExpressionId(group).IsValid() && groups[group.index]->original_sharing_path;
}

bool Memo::IsOriginalProjectedAggregate(GroupId group) const {
	auto id = TryGetOriginalRepresentativeExpressionId(group);
	return id.IsValid() && groups[group.index]->original_aggregate_path &&
	       GetOperatorSnapshot(id).GetOperator().type == LogicalOperatorType::LOGICAL_PROJECTION;
}

const vector<ColumnBinding> &Memo::GetOriginalOutputBindings(GroupId group) const {
	ResolveGroup(group);
	return groups[group.index]->original_bindings;
}

MemoOutputLayout::MemoOutputLayout(const vector<LogicalType> &types_p, const vector<ColumnBinding> &bindings_p,
                                   vector<idx_t> slots_p)
    : types(types_p), bindings(bindings_p), slots(std::move(slots_p)) {
	if (types_p.size() != bindings_p.size() || (!slots.empty() && slots.size() != types_p.size())) {
		throw InternalException("Memo output layout arity changed");
	}
}

idx_t MemoOutputLayout::GetColumnCount() const {
	return bindings.get().size();
}

const LogicalType &MemoOutputLayout::GetType(idx_t slot) const {
	return types.get().at(slots.empty() ? slot : slots.at(slot));
}

const ColumnBinding &MemoOutputLayout::GetBinding(idx_t slot) const {
	return bindings.get().at(slot);
}

MemoOutputLayout Memo::GetOutputLayout(GroupId group, const std::function<void()> &checkpoint,
                                       optional_ptr<SlotMappingProgress> progress) const {
	auto owner = ResolveGroup(group);
	auto expression = GetOriginalRepresentativeExpressionId(owner);
	auto mapping = GetSlotMapping(group, owner, checkpoint, progress);
	return MemoOutputLayout(GetOperatorSnapshot(expression).GetOperator().types, GetOriginalOutputBindings(group),
	                        std::move(mapping.slots));
}

const Memo::GroupExpression &Memo::GetRepresentativeExpression(GroupId group) const {
	return *expressions[GetRepresentativeExpressionId(group).index];
}

const vector<idx_t> &Memo::OutputSlots(GroupId group, vector<idx_t> &scratch) const {
	if (group != ResolveGroup(group)) {
		scratch = GetOutputSlotMapping(group);
		return scratch;
	}
	GetCachedOutputBindings(group);
	return groups[group.index]->cached_slots;
}

vector<idx_t> Memo::GetOutputSlotMapping(GroupId group) const {
	auto canonical = ResolveGroup(group);
	GetCachedOutputBindings(canonical);
	if (group == canonical) {
		return groups[canonical.index]->cached_slots;
	}
	vector<idx_t> slots;
	slots.reserve(groups[group.index]->types.size());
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
	return GetCachedOutputBindings(group);
}

const vector<ColumnBinding> &Memo::GetCachedOutputBindings(GroupId group) const {
	auto canonical = ResolveGroup(group);
	auto &entry = *groups[canonical.index];
	if (entry.cache_epoch != entry.logical_properties_version) {
		idx_t remaining = maximum_nodes;
		ExtractGroupPlan(canonical, 0, remaining, true);
	}
	return entry.cached_bindings;
}

static bool SameRecursiveTypes(const vector<LogicalType> &left, const vector<LogicalType> &right) {
	if (left.size() != right.size()) {
		return false;
	}
	for (idx_t i = 0; i < left.size(); i++) {
		if (!left[i].EqualsIncludingCollation(right[i])) {
			return false;
		}
	}
	return true;
}

void Memo::PrepareLogicalPlan(LogicalOperator &root) const {
	struct Scope {
		bool visible = false;
		bool recurring = false;
		vector<reference<const LogicalCTERef>> inputs;
	};
	unordered_map<TableIndex, Scope> scopes;
	auto prepare = [&](auto &visit, LogicalOperator &node, idx_t depth) -> void {
		CheckDepthLimit(depth);
		NativeOperatorSnapshot::ValidateSupportedOperator(node);
		optional_ptr<LogicalRecursiveCTE> owner;
		if (node.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE) {
			owner = node.Cast<LogicalRecursiveCTE>();
			if (!scopes.emplace(owner->table_index, Scope {}).second) {
				throw NotImplementedException("Duplicate recursive CTE owner");
			}
		} else if (node.type == LogicalOperatorType::LOGICAL_CTE_REF) {
			auto &ref = node.Cast<LogicalCTERef>();
			auto scope = scopes.find(ref.cte_index);
			if (scope != scopes.end()) {
				if (!scope->second.visible) {
					throw NotImplementedException("Recursive CTE reference outside its step");
				}
				scope->second.inputs.emplace_back(ref);
				scope->second.recurring |= ref.is_recurring;
			} else if (ref.is_recurring) {
				throw NotImplementedException("Recurring reference without a recursive CTE owner");
			}
		}
		for (idx_t i = 0; i < node.children.size(); i++) {
			if (!node.children[i]) {
				throw InternalException("Null child in Memo input");
			}
			if (owner && i == 1) {
				scopes.at(owner->table_index).visible = true;
			}
			visit(visit, *node.children[i], depth + 1);
			if (owner && !SameRecursiveTypes(node.children[i]->types, owner->internal_types)) {
				throw NotImplementedException("Recursive CTE input layout differs from its internal types");
			}
		}
		if (node.type == LogicalOperatorType::LOGICAL_PIVOT) {
			// The child layout may have been unresolved at admission.
			NativeOperatorSnapshot::ValidateSupportedOperator(node);
			if (node.children[0]->types.empty()) {
				throw NotImplementedException("Missing PIVOT input lists");
			}
		}
		node.ResolveOperatorTypesFromChildren();
		if (owner) {
			auto &scope = scopes.at(owner->table_index);
			scope.visible = false;
			if (scope.inputs.empty() || scope.recurring != owner->ref_recurring) {
				throw NotImplementedException("Recursive CTE input scope does not match its declaration");
			}
			for (auto &input : scope.inputs) {
				auto &ref = input.get();
				if (ref.correlated_columns != owner->correlated_columns.size() ||
				    !SameRecursiveTypes(ref.chunk_types, owner->ReferenceTypes(ref.is_recurring))) {
					throw NotImplementedException("Recursive CTE reference has an incompatible state layout");
				}
			}
			scope.inputs.clear();
		}
	};
	prepare(prepare, root, 0);
}

MemoSearchRegistry::MemoSearchRegistry(Memo &memo, optional_ptr<SearchBudget> budget) : memo(memo), budget(budget) {
	if (memo.next_search_session == DConstants::INVALID_INDEX) {
		throw InvalidInputException("Memo exploration session identity exhausted");
	}
	session = memo.next_search_session++;
}

MemoSearchRegistry::~MemoSearchRegistry() {
	Clear();
}

MemoState MemoSearchRegistry::ReadState(const unordered_map<idx_t, Memo::SearchState> &states, GroupId group,
                                        bool local) const {
	auto entry = states.find(session);
	if (entry == states.end() || !(entry->second.properties == memo.GetLogicalPropertiesVersion(group)) ||
	    !DependenciesAreCurrent(entry->second)) {
		return MemoState::UNEXPLORED;
	}
	if (entry->second.memo_version == memo.version && entry->second.memo_revision == memo.GetRevision()) {
		return entry->second.state;
	}
	if (local && entry->second.exploration_complete && !entry->second.global_exploration) {
		return MemoState::EXPLORED;
	}
	return MemoState::UNEXPLORED;
}

bool MemoSearchRegistry::DependenciesAreCurrent(const Memo::SearchState &state) const {
	const auto epoch = memo.GetLogicalPropertiesEpoch();
	const bool same_epoch = state.dependencies_epoch == epoch;
	if (same_epoch && !state.next_dependency.IsValid()) {
		return state.dependencies_current;
	}
	auto &dependencies = state.exploration_dependencies;
	auto next = same_epoch ? dependencies.lower_bound(state.next_dependency.GetIndex()) : dependencies.begin();
	bool current = true;
	for (; next != dependencies.end(); ++next) {
		if (budget && !budget->TryConsumeWork(SearchWork::CONTEXT)) {
			state.dependencies_epoch = epoch;
			state.next_dependency = optional_idx(next->first);
			return false;
		}
		if (next->first >= memo.GetGroupCount() ||
		    !(next->second == memo.GetLogicalPropertiesVersion(GroupId(next->first)))) {
			current = false;
			break;
		}
	}
	state.dependencies_epoch = epoch;
	state.next_dependency = optional_idx();
	state.dependencies_current = current;
	return current;
}

void MemoSearchRegistry::WriteState(unordered_map<idx_t, Memo::SearchState> &states, MemoState state, MemoState current,
                                    GroupPropertyVersion properties) {
	const bool begin_exploration = state == MemoState::EXPLORING && current <= MemoState::EXPLORING;
	const bool finish_exploration = state == MemoState::EXPLORED && current == MemoState::EXPLORING;
	const bool begin_implementation =
	    state == MemoState::IMPLEMENTING && (current == MemoState::EXPLORED || current == MemoState::IMPLEMENTING);
	const bool finish_implementation = state == MemoState::IMPLEMENTED && current == MemoState::IMPLEMENTING;
	const bool begin_optimization = state == MemoState::OPTIMIZING && current == MemoState::IMPLEMENTED;
	const bool finish_optimization = state == MemoState::OPTIMIZED && current == MemoState::OPTIMIZING;
	if (!begin_exploration && !finish_exploration && !begin_implementation && !finish_implementation &&
	    !begin_optimization && !finish_optimization) {
		throw InternalException("Invalid Memo search state transition");
	}
	auto &entry = states[session];
	entry.memo_version = memo.version;
	entry.memo_revision = memo.GetRevision();
	entry.state = state;
	entry.properties = properties;
	if (begin_exploration || finish_exploration) {
		entry.exploration_complete = finish_exploration;
		entry.global_exploration = true;
		entry.exploration_dependencies.clear();
		entry.dependencies_epoch = DConstants::INVALID_INDEX;
		entry.next_dependency = optional_idx();
	}
}

MemoState MemoSearchRegistry::GetState(GroupId group) const {
	group = memo.ResolveGroup(group);
	return ReadState(memo.groups[group.index]->search_states, group, true);
}

MemoState MemoSearchRegistry::GetState(GroupExpressionId expression) const {
	auto &states = memo.GetExpression(expression).search_states;
	auto group = memo.GetExpressionGroup(expression);
	auto state = ReadState(states, group, false);
	if (state != MemoState::UNEXPLORED) {
		return state;
	}
	auto entry = states.find(session);
	if (entry != states.end() && entry->second.exploration_complete &&
	    entry->second.properties == memo.GetLogicalPropertiesVersion(group) && DependenciesAreCurrent(entry->second) &&
	    GetState(group) >= MemoState::EXPLORED) {
		return MemoState::EXPLORED;
	}
	return MemoState::UNEXPLORED;
}

bool MemoSearchRegistry::HasCurrentExpressionExploration(GroupExpressionId expression) const {
	const bool local = !budget || !budget->HasThrowingWorkLimit();
	return ReadState(memo.GetExpression(expression).search_states, memo.GetExpressionGroup(expression), local) >=
	       MemoState::EXPLORED;
}

void MemoSearchRegistry::SetState(GroupId group, MemoState state) {
	group = memo.ResolveGroup(group);
	registered_groups.insert(group.index);
	WriteState(memo.groups[group.index]->search_states, state, GetState(group),
	           memo.GetLogicalPropertiesVersion(group));
}

void MemoSearchRegistry::SetState(GroupExpressionId expression, MemoState state) {
	if (!memo.IsLogicalExpression(expression) || state > MemoState::IMPLEMENTED) {
		throw InternalException("Cannot explore a physical Memo expression");
	}
	registered_expressions.insert(expression.index);
	WriteState(memo.expressions[expression.index]->search_states, state, GetState(expression),
	           memo.GetLogicalPropertiesVersion(memo.GetExpressionGroup(expression)));
}

void MemoSearchRegistry::CompleteExploration(GroupId group, bool global_dependency,
                                             map<idx_t, GroupPropertyVersion> dependencies) {
	SetState(group, MemoState::EXPLORED);
	auto &state = memo.groups[memo.ResolveGroup(group).index]->search_states.at(session);
	state.global_exploration = global_dependency;
	state.exploration_dependencies = std::move(dependencies);
}

void MemoSearchRegistry::CompleteExploration(GroupExpressionId expression, bool global_dependency,
                                             map<idx_t, GroupPropertyVersion> dependencies) {
	SetState(expression, MemoState::EXPLORED);
	auto &state = memo.expressions[expression.index]->search_states.at(session);
	state.global_exploration = global_dependency;
	state.exploration_dependencies = std::move(dependencies);
}

bool MemoSearchRegistry::AppendExplorationDependencies(const unordered_map<idx_t, Memo::SearchState> &states,
                                                       GroupId group, map<idx_t, GroupPropertyVersion> &dependencies,
                                                       optional_idx &next_dependency) const {
	auto found = states.find(session);
	if (found == states.end() || !found->second.exploration_complete ||
	    !(found->second.properties == memo.GetLogicalPropertiesVersion(group)) ||
	    !DependenciesAreCurrent(found->second)) {
		return false;
	}
	const auto &source = found->second.exploration_dependencies;
	auto next = next_dependency.IsValid() ? source.lower_bound(next_dependency.GetIndex()) : source.begin();
	for (; next != source.end(); ++next) {
		if (budget && !budget->TryConsumeWork(SearchWork::CONTEXT)) {
			next_dependency = optional_idx(next->first);
			return false;
		}
		dependencies.insert(*next);
	}
	next_dependency = optional_idx();
	return true;
}

bool MemoSearchRegistry::AppendExplorationDependencies(GroupId group, map<idx_t, GroupPropertyVersion> &dependencies,
                                                       optional_idx &next_dependency) const {
	group = memo.ResolveGroup(group);
	return AppendExplorationDependencies(memo.groups[group.index]->search_states, group, dependencies, next_dependency);
}

bool MemoSearchRegistry::AppendExplorationDependencies(GroupExpressionId expression,
                                                       map<idx_t, GroupPropertyVersion> &dependencies,
                                                       optional_idx &next_dependency) const {
	return AppendExplorationDependencies(memo.GetExpression(expression).search_states,
	                                     memo.GetExpressionGroup(expression), dependencies, next_dependency);
}

bool MemoSearchRegistry::HasGlobalExplorationDependency(const unordered_map<idx_t, Memo::SearchState> &states,
                                                        GroupId group) const {
	auto entry = states.find(session);
	return entry == states.end() || !entry->second.exploration_complete ||
	       !(entry->second.properties == memo.GetLogicalPropertiesVersion(group)) || entry->second.global_exploration;
}

bool MemoSearchRegistry::HasGlobalExplorationDependency(GroupId group) const {
	group = memo.ResolveGroup(group);
	return HasGlobalExplorationDependency(memo.groups[group.index]->search_states, group);
}

bool MemoSearchRegistry::HasGlobalExplorationDependency(GroupExpressionId expression) const {
	return HasGlobalExplorationDependency(memo.GetExpression(expression).search_states,
	                                      memo.GetExpressionGroup(expression));
}

void MemoSearchRegistry::Clear() noexcept {
	for (auto group : registered_groups) {
		if (group < memo.groups.size()) {
			memo.groups[group]->search_states.erase(session);
		}
	}
	for (auto expression : registered_expressions) {
		if (expression < memo.expressions.size()) {
			memo.expressions[expression]->search_states.erase(session);
		}
	}
	registered_groups.clear();
	registered_expressions.clear();
}

MemoRequestRegistry::MemoRequestRegistry(Memo &memo) : memo(memo) {
	if (memo.next_request_session == DConstants::INVALID_INDEX) {
		throw InvalidInputException("Memo request session identity exhausted");
	}
	session = memo.next_request_session++;
}

MemoRequestRegistry::~MemoRequestRegistry() {
	Clear();
}

const vector<OptimizationContextId> &MemoRequestRegistry::Lookup(GroupId group, hash_t hash) const {
	const auto &sessions = memo.groups[memo.ResolveGroup(group).index]->requests;
	auto entry = sessions.find(session);
	if (entry == sessions.end() || entry->second.memo_version != memo.version ||
	    entry->second.memo_revision != memo.GetRevision()) {
		return empty_bucket;
	}
	auto bucket = entry->second.index.find(hash);
	return bucket == entry->second.index.end() ? empty_bucket : bucket->second;
}

void MemoRequestRegistry::Insert(GroupId group, hash_t hash, OptimizationContextId request) {
	group = memo.ResolveGroup(group);
	if (!request.IsValid()) {
		throw InternalException("Cannot register an invalid optimization context");
	}
	auto &sessions = memo.groups[group.index]->requests;
	auto entry = sessions.find(session);
	if (entry == sessions.end()) {
		auto tracked = registered_groups.insert(group.index).second;
		try {
			entry = sessions.emplace(session, Memo::RequestTable()).first;
		} catch (...) {
			if (tracked) {
				registered_groups.erase(group.index);
			}
			throw;
		}
	}
	auto &table = entry->second;
	if (table.memo_version != memo.version || table.memo_revision != memo.GetRevision()) {
		table.index.clear();
		table.memo_version = memo.version;
		table.memo_revision = memo.GetRevision();
	}
	auto &bucket = table.index[hash];
	if (std::find(bucket.begin(), bucket.end(), request) == bucket.end()) {
		bucket.push_back(request);
	}
}

void MemoRequestRegistry::Clear() noexcept {
	for (auto group : registered_groups) {
		if (group < memo.groups.size()) {
			memo.groups[group]->requests.erase(session);
		}
	}
	registered_groups.clear();
}

idx_t Memo::GetOptimizationContextCount(GroupId group) const {
	idx_t count = 0;
	for (auto &session : groups[ResolveGroup(group).index]->requests) {
		if (session.second.memo_version == version && session.second.memo_revision == GetRevision()) {
			for (auto &bucket : session.second.index) {
				count += bucket.second.size();
			}
		}
	}
	return count;
}

template <typename Index, typename IsAppended>
static void DiscardIndexAppends(Index &index, IsAppended is_appended) {
	for (auto it = index.begin(); it != index.end();) {
		auto &entries = it->second;
		entries.erase(std::remove_if(entries.begin(), entries.end(), is_appended), entries.end());
		if (entries.empty()) {
			it = index.erase(it);
		} else {
			++it;
		}
	}
}

static void RollbackLogicalIndexAppends(unordered_map<hash_t, vector<GroupExpressionId>> &index,
                                        unordered_map<hash_t, vector<GroupExpressionId>> &projection_results,
                                        unordered_map<hash_t, vector<pair<GroupId, GroupId>>> &alias_index,
                                        idx_t first_expression, idx_t first_group) {
	// Insertions append entries. Group merging rolls back its own index changes before unwinding here.
	auto appended = [&](GroupExpressionId expression) {
		return expression.index >= first_expression;
	};
	DiscardIndexAppends(index, appended);
	DiscardIndexAppends(projection_results, appended);
	DiscardIndexAppends(alias_index,
	                    [&](const pair<GroupId, GroupId> &alias) { return alias.second.index >= first_group; });
}

GroupId Memo::InsertLogicalPlan(unique_ptr<LogicalOperator> plan) {
	if (!plan) {
		throw InternalException("Null Memo input");
	}
	PrepareLogicalPlan(*plan);
	auto old_groups = groups.size();
	auto old_expressions = expressions.size();
	auto old_version = version;
	auto old_revision = logical_revision;
	try {
		return ResolveGroup(InsertLogicalPlanInternal(std::move(plan), 0));
	} catch (...) {
		RemoveLogicalParents(old_groups);
		groups.resize(old_groups);
		TruncateStatisticsSources(old_expressions);
		expressions.resize(old_expressions);
		RollbackLogicalIndexAppends(index, projection_results, alias_index, old_expressions, old_groups);
		version = old_version;
		logical_revision = old_revision;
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

void Memo::ValidateExpressionOrigin(GroupId target, const optional<ExpressionOrigin> &origin) const {
	if (origin && (!origin->rule.IsValid() || !IsLogicalExpression(origin->source) ||
	               ResolveGroup(GetExpressionGroup(origin->source)) != ResolveGroup(target))) {
		throw InternalException("Memo origin requires a rule and logical source in the target group");
	}
}

optional<ExpressionOrigin> Memo::GetExpressionOrigin(GroupExpressionId expression) const {
	return GetExpression(expression).origin;
}

GroupId Memo::GetInsertionTarget(GroupId target, const NativeOperatorSnapshot &snapshot,
                                 const vector<idx_t> &output_mapping) const {
	const auto &group = *groups[target.index];
	const auto &types = snapshot.GetOperator().types;
	if (group.parent != target ||
	    (snapshot.GetOperator().type != LogicalProjection::TYPE &&
	     group.original_bindings != snapshot.GetOutputBindings()) ||
	    group.types.size() != types.size() || (!output_mapping.empty() && output_mapping.size() != types.size())) {
		return GroupId();
	}
	for (idx_t i = 0; i < types.size(); i++) {
		if ((!output_mapping.empty() && output_mapping[i] != i) || !group.types[i].EqualsIncludingCollation(types[i])) {
			return GroupId();
		}
	}
	return target;
}

MemoInsertion Memo::InsertEquivalentExpression(GroupId target, unique_ptr<NativeOperatorSnapshot> snapshot,
                                               vector<GroupId> children, vector<idx_t> output_mapping,
                                               optional<ExpressionOrigin> origin,
                                               const std::function<void()> &check_interrupt) {
	ResolveGroup(target);
	ValidateExpressionOrigin(target, origin);
	if (origin) {
		origin->intermediate = false;
	}
	auto insertion_target = snapshot ? GetInsertionTarget(target, *snapshot, output_mapping) : GroupId();
	auto old_groups = groups.size();
	auto old_expressions = expressions.size();
	auto old_version = version;
	auto old_revision = logical_revision;
	try {
		auto result = InsertGroupExpressionInternal(std::move(snapshot), std::move(children), GroupExpressionId(),
		                                            GroupExpressionId(), nullopt, false, GroupExpressionId(), 0, origin,
		                                            insertion_target);
		if (result.group != insertion_target) {
			MergeGroups(target, result.group, std::move(output_mapping), check_interrupt);
		}
		result.group = ResolveGroup(target);
		return result;
	} catch (...) {
		RemoveLogicalParents(old_groups);
		groups.resize(old_groups);
		TruncateStatisticsSources(old_expressions);
		expressions.resize(old_expressions);
		RollbackLogicalIndexAppends(index, projection_results, alias_index, old_expressions, old_groups);
		version = old_version;
		logical_revision = old_revision;
		binding_epoch++;
		throw;
	}
}

optional<MemoInsertion> Memo::InsertEquivalentPlan(GroupId target, NativeCandidatePlan candidate,
                                                   vector<idx_t> output_mapping,
                                                   const std::function<bool()> &permit_insert,
                                                   const std::function<void()> &check_interrupt,
                                                   optional<ExpressionOrigin> origin) {
	PlanningCallbackProfiler<0> timer(ProfileCounter(MemoProfileKind::INSERT_PLAN));
	ResolveGroup(target);
	ValidateExpressionOrigin(target, origin);
	candidate.GetRootOutputBindings();
	const auto insertion_target = GetInsertionTarget(target, candidate.RootSnapshot(), output_mapping);
	GroupExpressionId empty_join_source;
	if (candidate.empty_join) {
		const auto &proof = *candidate.empty_join;
		if (&proof.memo.get() != this || !IsCurrentLogicalExpression(proof.source, proof.source_identity) ||
		    (origin && origin->source != proof.source) ||
		    ResolveGroup(GetExpressionGroup(proof.source)) != ResolveGroup(target) ||
		    candidate.expressions.size() != 1 ||
		    GetOperatorSnapshot(proof.source).GetOutputBindings() != candidate.GetRootOutputBindings()) {
			throw InvalidInputException("Stale or unrelated empty join source");
		}
		const auto &children = GetChildGroups(proof.source);
		for (idx_t i = 0; i < 2; i++) {
			if (!IsCurrentLogicalExpression(proof.inputs[i], proof.identities[i]) ||
			    ResolveGroup(GetExpressionGroup(proof.inputs[i])) != ResolveGroup(children.at(i))) {
				throw InvalidInputException("Empty join input no longer matches its source");
			}
		}
		empty_join_source = proof.source;
	}
	vector<idx_t> merged_occurrences;
	if (candidate.scan_pair) {
		const auto &proof = *candidate.scan_pair;
		if (&proof.memo.get() != this || (origin && origin->source != proof.source) ||
		    !IsCurrentLogicalExpression(proof.source, proof.source_identity) || proof.matches.empty() ||
		    ResolveGroup(GetExpressionGroup(proof.source)) != ResolveGroup(target)) {
			throw InvalidInputException("Stale or unrelated aggregate scan pair");
		}
		merged_occurrences.resize(candidate.expressions.size());
		unordered_set<idx_t> seen;
		for (const auto &match : proof.matches) {
			if (!IsCurrentLogicalExpression(match.retained, match.retained_identity) ||
			    !IsCurrentLogicalExpression(match.removed, match.removed_identity) || HasMergedScan(match.retained) ||
			    HasMergedScan(match.removed)) {
				throw InvalidInputException("Stale aggregate scan identity");
			}
			const auto &removed = GetExpression(match.removed);
			const auto &retained = GetExpression(match.retained);
			if (!removed.occurrence || !retained.occurrence || !removed.children.empty() ||
			    !retained.children.empty() || !seen.insert(removed.occurrence).second ||
			    !seen.insert(retained.occurrence).second ||
			    removed.snapshot->GetOperator().type != LogicalOperatorType::LOGICAL_GET ||
			    retained.snapshot->GetOperator().type != LogicalOperatorType::LOGICAL_GET) {
				throw InvalidInputException("Missing or repeated aggregate scan occurrence");
			}
			idx_t matches = 0;
			for (idx_t i = 0; i < candidate.expressions.size(); i++) {
				const auto scan = candidate.expressions[i].scan_source;
				if (scan == match.removed) {
					throw InvalidInputException("Aggregate scan pair still contains its removed scan");
				}
				if (scan == match.retained) {
					merged_occurrences[i] = removed.occurrence;
					matches++;
				}
			}
			if (matches != 1) {
				throw InvalidInputException("Aggregate scan pair requires exactly one retained scan");
			}
		}
	}
	idx_t literal_occurrence = 0;
	if (candidate.partition_aggregate) {
		const auto &proof = *candidate.partition_aggregate;
		if (&proof.memo.get() != this || !IsCurrentLogicalExpression(proof.source, proof.source_identity) ||
		    !IsCurrentLogicalExpression(proof.scan, proof.scan_identity) ||
		    (origin && origin->source != proof.source) ||
		    ResolveGroup(GetExpressionGroup(proof.source)) != ResolveGroup(target) ||
		    GetOperatorSnapshot(proof.source).GetOutputBindings() != candidate.GetRootOutputBindings() ||
		    candidate.expressions.size() != 2 ||
		    candidate.RootSnapshot().GetOperator().type != LogicalOperatorType::LOGICAL_PROJECTION) {
			throw InvalidInputException("Stale or unrelated partition aggregate");
		}
		const auto &scan = *expressions[proof.scan.index];
		if (!scan.occurrence || scan.merged_scan_occurrence || !scan.children.empty() ||
		    scan.snapshot->GetOperator().type != LogicalOperatorType::LOGICAL_GET ||
		    CollectEvaluationOccurrences(*expressions[proof.source.index], nullptr) !=
		        vector<idx_t> {scan.occurrence}) {
			throw InvalidInputException("Partition aggregate requires a single source scan");
		}
		// The literal row accounts for the scan evaluated from its partition metadata.
		literal_occurrence = scan.occurrence;
	}
	idx_t projection_occurrence = 0;
	if (candidate.volatile_projection) {
		const auto &proof = *candidate.volatile_projection;
		if (&proof.memo.get() != this || !IsCurrentLogicalExpression(proof.source, proof.source_identity) ||
		    (origin && origin->source != proof.source) ||
		    ResolveGroup(GetExpressionGroup(proof.source)) != ResolveGroup(target)) {
			throw InvalidInputException("Stale or unrelated volatile projection source");
		}
		const auto &source = *expressions[proof.source.index];
		const auto &input = candidate.expressions.front();
		if (!source.occurrence || source.children.size() != 1 || candidate.expressions.size() != 2 ||
		    input.children.size() != 1 || input.children.front().group != source.children.front() ||
		    source.snapshot->GetOutputBindings() != candidate.GetRootOutputBindings()) {
			throw InvalidInputException("Common expression rewrite changed the volatile projection boundary");
		}
		projection_occurrence = source.occurrence;
	}
	const auto &shared = candidate.shared_aggregate;
	if (shared) {
		const auto &members = shared->consumers;
		const auto &mappings = shared->consumer_slots;
		if (&shared->memo.get() != this || insertion_target != target || (origin && origin->source != shared->source) ||
		    !IsCurrentLogicalExpression(shared->source, shared->source_identity) ||
		    GetExpressionGroup(shared->source) != target || !(GetLogicalPropertiesVersion(target) == shared->version) ||
		    GetRepresentativeExpressionId(target) != shared->source || candidate.expressions.size() < 4) {
			throw InvalidInputException("Shared aggregate has a different Memo, source, target or mapping");
		}
		auto &branches = GetChildGroups(shared->source);
		auto &root = candidate.expressions.back();
		const auto body_index = candidate.expressions.size() - 2;
		auto &body = candidate.expressions[body_index];
		auto &cte = root.snapshot->GetOperator().Cast<LogicalMaterializedCTE>();
		const auto &source = GetOperatorSnapshot(shared->source);
		const bool set_root = MemoPattern::MatchesSetOperation(source.GetOperator().type, branches.size());
		if (members.size() < 2 || mappings.size() != members.size() || !mappings[0].empty() ||
		    root.children.size() != 2 || root.children[1].expression != CandidateExpressionId(body_index) ||
		    body.children.size() != branches.size() || !MemoPattern::MatchesSharedRoot(*this, shared->source) ||
		    !OperatorParametersEqual(body.snapshot->GetOperator(), source.GetOperator()) ||
		    (!set_root && (source.GetChildOutputBindings() != body.snapshot->GetChildOutputBindings() ||
		                   source.GetOutputBindings() != body.snapshot->GetOutputBindings())) ||
		    cte.materialize != CTEMaterialize::CTE_MATERIALIZE_ALWAYS) {
			throw InvalidInputException("Shared aggregate has an incompatible producer or consumer plan");
		}
		bool aggregate_output = false;
		unordered_set<TableIndex> references;
		idx_t member = 0;
		idx_t next = 0;
		idx_t ordinal = 0;
		struct SharingFrame {
			GroupExpressionId original;
			idx_t replacement;
			idx_t slot;
			idx_t first_member;
		};
		vector<SharingFrame> stack {{shared->source, body_index, 0, 0}};
		while (!stack.empty()) {
			if (check_interrupt) {
				check_interrupt();
			}
			auto &frame = stack.back();
			const auto &inputs = GetChildGroups(frame.original);
			if (frame.slot == inputs.size()) {
				if (frame.replacement != next++ || frame.first_member == member) {
					throw InvalidInputException("Shared aggregate changed an ancestor path");
				}
				stack.pop_back();
				continue;
			}
			auto slot_index = frame.slot++;
			auto branch = inputs[slot_index];
			const auto &input = candidate.expressions[frame.replacement].children[slot_index];
			if (input.expression.IsValid() && IsOriginalSharingPath(branch)) {
				const auto id = GetOriginalRepresentativeExpressionId(branch);
				const auto &snapshot = GetOperatorSnapshot(id);
				const auto &op = snapshot.GetOperator();
				auto &nested = candidate.expressions.at(input.expression.index);
				if (input.expression.index >= frame.replacement ||
				    nested.children.size() != GetChildGroups(id).size() ||
				    !OperatorParametersEqual(op, nested.snapshot->GetOperator())) {
					throw InvalidInputException("Shared aggregate changed a nested ancestor");
				}
				if (!MemoPattern::MatchesSetOperation(op.type, nested.children.size())) {
					if (snapshot.GetChildOutputBindings() != nested.snapshot->GetChildOutputBindings() ||
					    snapshot.GetOutputBindings() != nested.snapshot->GetOutputBindings()) {
						throw InvalidInputException("Shared aggregate changed an ancestor binding");
					}
				} else {
					const auto &set = op.Cast<LogicalSetOperation>();
					if (!set.setop_all || set.correlated_column_count) {
						throw InvalidInputException("Shared aggregate crossed an unsupported set operation");
					}
				}
				stack.push_back({id, input.expression.index, 0, member});
				continue;
			}
			auto i = ordinal++;
			if (member == members.size() || members[member] != i) {
				if (input.group != branch || input.expression.IsValid()) {
					throw InvalidInputException("Shared aggregate changed an independent branch");
				}
				continue;
			}
			if (!member) {
				aggregate_output = root.children[0].group != branch;
			}
			const auto &parent = GetOperatorSnapshot(frame.original);
			const auto &branch_types = parent.GetChildOutputTypes()[slot_index];
			const bool preserve_output = !MemoPattern::MatchesSetOperation(parent.GetOperator().type, inputs.size());
			if (preserve_output &&
			    (!aggregate_output || !MemoPattern::MatchesSharedJoin(parent.GetOperator(), inputs.size()) ||
			     !IsOriginalProjectedAggregate(branch))) {
				throw InvalidInputException("Shared join input requires a retained projection");
			}
			const auto width =
			    preserve_output ? branch_types.size() : parent.GetOperator().Cast<LogicalSetOperation>().column_count;
			const auto &slots = mappings[member++];
			if (!slots.empty() && slots.size() != cte.column_count) {
				throw InvalidInputException("Shared aggregate has an incompatible consumer width");
			}
			vector<idx_t> inverse(slots.size(), DConstants::INVALID_INDEX);
			for (idx_t col = 0; col < slots.size(); col++) {
				if (slots[col] >= slots.size() || inverse[slots[col]] != DConstants::INVALID_INDEX) {
					throw InvalidInputException("Shared aggregate requires a producer slot bijection");
				}
				inverse[slots[col]] = col;
			}
			const auto ref_index = next++;
			auto &ref = candidate.expressions.at(ref_index).snapshot->GetOperator().Cast<LogicalCTERef>();
			const bool projected = aggregate_output || !slots.empty();
			if (ref.cte_index != cte.table_index || ref.is_recurring || ref.correlated_columns ||
			    ref.types != root.snapshot->GetChildOutputTypes()[0] || ref.types.size() != cte.column_count ||
			    branch_types.size() != width || !references.insert(ref.table_index).second) {
				throw InvalidInputException("Shared aggregate has an invalid consumer mapping");
			}
			optional<NativeCandidatePlan::SharedProjection> original;
			if (aggregate_output) {
				original = NativeCandidatePlan::ResolveSharedProjection(*this, branch, preserve_output, [&]() {
					if (check_interrupt) {
						check_interrupt();
					}
					return true;
				});
				if (!original || (preserve_output && !original->retained_projection) ||
				    (!original->retained_projection && original->slots.size() != width) ||
				    GetOriginalOutputBindings(original->producer).size() != cte.column_count) {
					throw InvalidInputException("Shared aggregate lost its source projection");
				}
			}
			auto input_index = ref_index;
			if (original) {
				for (auto &layer : original->layers) {
					auto expected = layer.Rebind(*this, ref.table_index, ref.types, slots, [&]() {
						if (check_interrupt) {
							check_interrupt();
						}
					});
					auto &node = candidate.expressions.at(next);
					if (node.children.size() != 1 ||
					    node.children[0].expression != CandidateExpressionId(input_index) ||
					    !OperatorParametersEqual(*expected, node.snapshot->GetOperator())) {
						throw InvalidInputException("Shared aggregate changed a consumer layer");
					}
					input_index = next++;
				}
			}
			const bool retained = original && original->retained_projection;
			const auto consumer = retained ? input_index : projected ? next++ : ref_index;
			if (input.expression != CandidateExpressionId(consumer)) {
				throw InvalidInputException("Shared aggregate changed a consumer edge");
			}
			if (i == members[0] && root.children[0].group != (aggregate_output ? original->producer : branch)) {
				throw InvalidInputException("Shared aggregate changed its producer");
			}
			if (retained) {
				if (candidate.expressions.at(consumer).snapshot->GetOutputBindings() !=
				    GetOriginalOutputBindings(branch)) {
					throw InvalidInputException("Shared aggregate changed computed output bindings");
				}
				continue;
			}
			if (!projected) {
				if (ref.types != branch_types) {
					throw InvalidInputException("Shared aggregate changed its direct consumer layout");
				}
				continue;
			}
			auto &projection = candidate.expressions.at(consumer);
			auto &op = projection.snapshot->GetOperator().Cast<LogicalProjection>();
			if (projection.children.size() != 1 ||
			    projection.children[0].expression != CandidateExpressionId(input_index) ||
			    op.expressions.size() != width) {
				throw InvalidInputException("Shared aggregate has an invalid consumer projection");
			}
			for (idx_t col = 0; col < op.expressions.size(); col++) {
				if (check_interrupt) {
					check_interrupt();
				}
				auto &column = op.expressions[col]->Cast<BoundColumnRefExpression>();
				auto binding = column.Binding();
				auto slot = binding.column_index.GetIndex();
				if (slot >= cte.column_count || column.Depth() || binding.table_index != ref.table_index ||
				    !column.GetReturnType().EqualsIncludingCollation(ref.chunk_types.at(slot)) ||
				    !column.GetReturnType().EqualsIncludingCollation(branch_types[col])) {
					throw InvalidInputException("Shared aggregate has an invalid consumer slot");
				}
				auto original_slot = inverse.empty() ? slot : inverse[slot];
				if (aggregate_output) {
					// A repeated slot is legal only at the exact positions that read it in the source projection.
					if (original->slots[col] != original_slot) {
						throw InvalidInputException("Shared aggregate changed an original column read");
					}
				} else if (original_slot != col) {
					throw InvalidInputException("Shared aggregate changed its output permutation");
				}
			}
		}
		if (member != members.size() || next != body_index + 1) {
			throw InvalidInputException("Shared aggregate has unexpected consumer expressions");
		}
		// Another group can consume space without invalidating this sharing certificate.
		const auto added = candidate.expressions.size();
		if (!HasLogicalAlternativeCapacity(added)) {
			return nullopt;
		}
		// New ancestors do not change the target's input properties.
		if (shared->revision != GetRevision() && groups.size() + added - 1 > maximum_depth) {
			AlternativeDepthProgress progress;
			if (!FitsAlternativeDepth(target, shared->height, progress, {}, check_interrupt)) {
				return nullopt;
			}
		}
	}

	const auto &row_number = candidate.row_number;
	if (row_number) {
		if (&row_number->memo.get() != this ||
		    !IsCurrentLogicalExpression(row_number->window, row_number->window_identity) ||
		    !IsCurrentLogicalExpression(row_number->scan, row_number->scan_identity) ||
		    ResolveGroup(GetExpressionGroup(row_number->window)) != ResolveGroup(target) ||
		    ResolveGroup(GetChildGroups(row_number->window)[0]) != ResolveGroup(GetExpressionGroup(row_number->scan)) ||
		    candidate.expressions.size() != 2 || candidate.expressions[0].scan_source != row_number->scan ||
		    candidate.expressions[0].snapshot->GetOperator().type != LogicalOperatorType::LOGICAL_GET ||
		    !candidate.expressions[0].children.empty() || candidate.expressions[1].children.size() != 1 ||
		    candidate.expressions[1].children[0].expression != CandidateExpressionId(0) ||
		    candidate.RootSnapshot().GetOperator().type != LogicalOperatorType::LOGICAL_PROJECTION) {
			throw InvalidInputException("Native row-number candidate has a different Memo, source, target or root");
		}
		auto expected = GetSlotMapping(GetExpressionGroup(row_number->window), target, check_interrupt);
		if (!output_mapping.empty() && output_mapping.size() != expected.GetColumnCount()) {
			throw InvalidInputException("Native row-number candidate has an incompatible output mapping");
		}
		for (idx_t i = 0; i < expected.GetColumnCount(); i++) {
			if (check_interrupt) {
				check_interrupt();
			}
			if (expected.GetTarget(i) != (output_mapping.empty() ? i : output_mapping[i])) {
				throw InvalidInputException("Native row-number candidate has an incompatible output mapping");
			}
		}
	}

	const auto &auxiliary = candidate.auxiliary;
	idx_t selection_occurrence = 0;
	if (auxiliary) {
		const auto &proof = *auxiliary;
		const bool fetch = proof.scan.IsValid();
		const auto expected = fetch ? LogicalOperatorType::LOGICAL_GET : LogicalOperatorType::LOGICAL_TOP_KEY_FILTER;
		if (&proof.memo.get() != this || proof.target != target ||
		    GetLogicalMembersVersion(target).group_identity != proof.target_identity ||
		    !IsCurrentLogicalExpression(proof.source, proof.source_identity) ||
		    ResolveGroup(GetExpressionGroup(proof.source)) != ResolveGroup(target) ||
		    proof.input.index >= groups.size() ||
		    GetLogicalMembersVersion(proof.input).group_identity != proof.input_identity || !proof.extra.IsValid() ||
		    proof.extra.index >= candidate.expressions.size() - 1 ||
		    candidate.expressions[proof.extra.index].snapshot->GetOperator().type != expected ||
		    proof.mapping != output_mapping || row_number || candidate.partitioned_cover_source.IsValid()) {
			throw InvalidInputException("Native %s certificate has a different Memo, source, target, input or mapping",
			                            fetch ? "late fetch" : "TopKey");
		}
		if (fetch) {
			if ((origin && origin->source != proof.source) ||
			    !IsCurrentLogicalExpression(proof.scan, proof.scan_identity) ||
			    GetExpressionGroup(proof.scan) != proof.input || HasMergedScan(proof.scan) || proof.extra.index != 0 ||
			    candidate.expressions.size() < 5 ||
			    candidate.expressions[1].snapshot->GetOperator().type != LogicalOperatorType::LOGICAL_GET) {
				throw InvalidInputException("Stale or unrelated late fetch scan");
			}
			const auto &original = GetOperatorSnapshot(proof.scan).GetOperator().Cast<LogicalGet>();
			for (idx_t i = 0; i < 2; i++) {
				auto &leaf = candidate.expressions[i];
				auto &scan = leaf.snapshot->GetOperator().Cast<LogicalGet>();
				if (!leaf.children.empty() || leaf.scan_source.IsValid() || scan.function != original.function ||
				    !original.GetTable() || scan.GetTable().get() != original.GetTable().get()) {
					throw InvalidInputException("Late fetch changed its source table");
				}
			}
			selection_occurrence = GetExpression(proof.scan).occurrence;
		}
	}

	if (candidate.partitioned_cover_source.IsValid()) {
		if (candidate.partitioned_cover_memo != optional_ptr<const Memo>(*this) ||
		    candidate.partitioned_cover_source.index >= expressions.size() ||
		    candidate.partitioned_cover_root.index != candidate.expressions.size() - 1 ||
		    ResolveGroup(GetExpressionGroup(candidate.partitioned_cover_source)) != ResolveGroup(target)) {
			throw InvalidInputException("Native partition cover has a different Memo, target or changed root");
		}
	}
	for (auto &expression : candidate.expressions) {
		if (expression.partition_estimate) {
			if (candidate.partition_statistics_memo != optional_ptr<const Memo>(*this)) {
				throw InvalidInputException("Native partition estimate belongs to another Memo");
			}
			ResolveGroup(expression.partition_estimate->source);
		}
		if (expression.scan_source.IsValid() && expression.scan_source.index >= expressions.size()) {
			throw InvalidInputException("Native scan candidate source is not in the source Memo");
		}
	}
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
	auto old_revision = logical_revision;
	auto restore = [&]() {
		RemoveLogicalParents(old_groups);
		groups.resize(old_groups);
		TruncateStatisticsSources(old_expressions);
		expressions.resize(old_expressions);
		RollbackLogicalIndexAppends(index, projection_results, alias_index, old_expressions, old_groups);
		version = old_version;
		logical_revision = old_revision;
		binding_epoch++;
	};
	try {
		vector<GroupId> inserted;
		vector<GroupExpressionId> inserted_expressions;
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
			auto partition_source = inserted.size() == candidate.partitioned_cover_root.index
			                            ? candidate.partitioned_cover_source
			                            : GroupExpressionId();
			GroupExpressionId auxiliary_source;
			idx_t auxiliary_occurrence = 0;
			if (auxiliary && inserted.size() + 1 == candidate.expressions.size()) {
				auxiliary_source = auxiliary->source;
				auxiliary_occurrence = expressions[inserted_expressions[auxiliary->extra.index].index]->occurrence;
			}
			const bool root = inserted.size() + 1 == candidate.expressions.size();
			if (origin) {
				origin->intermediate = !root;
			}
			result = InsertGroupExpressionInternal(
			    std::move(expression.snapshot), std::move(children), expression.scan_source, partition_source,
			    expression.partition_estimate, row_number && inserted.empty(), auxiliary_source, auxiliary_occurrence,
			    origin, root ? insertion_target : GroupId(), root && shared ? shared->source : GroupExpressionId(),
			    root ? projection_occurrence
			         : (inserted.empty() ? literal_occurrence : (inserted.size() == 1 ? selection_occurrence : 0)),
			    empty_join_source, candidate.scan_pair ? merged_occurrences[inserted.size()] : 0);
			if (root && result.group == insertion_target) {
				return result;
			}
			inserted.push_back(result.group);
			inserted_expressions.push_back(result.expression);
			depths.push_back(depth);
		}
		if (ResolveGroup(result.group).index < ResolveGroup(target).index) {
			vector<idx_t> inverse(output_mapping.size());
			vector<bool> used(output_mapping.size(), false);
			for (idx_t i = 0; i < output_mapping.size(); i++) {
				if (output_mapping[i] >= output_mapping.size() || used[output_mapping[i]]) {
					throw InvalidInputException("Memo merge requires a type-preserving output bijection");
				}
				used[output_mapping[i]] = true;
				inverse[output_mapping[i]] = i;
			}
			// Reuse the earlier interned group when a transformation rediscovers it.
			MergeGroups(result.group, target, std::move(inverse), check_interrupt);
		} else {
			MergeGroups(target, result.group, std::move(output_mapping), check_interrupt);
		}
		result.group = ResolveGroup(target);
		return result;
	} catch (...) {
		restore();
		throw;
	}
}

static bool IsStatisticsSource(LogicalOperatorType type) {
	return type == LogicalOperatorType::LOGICAL_DELIM_JOIN || type == LogicalOperatorType::LOGICAL_DELIM_GET ||
	       type == LogicalOperatorType::LOGICAL_GET || type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE ||
	       type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE || type == LogicalOperatorType::LOGICAL_CTE_REF;
}

MemoInsertion Memo::InsertNewGroupMember(GroupId group, unique_ptr<GroupExpression> expression, hash_t hash) {
	const auto id = GroupExpressionId(expressions.size());
	auto &members = groups[group.index]->expressions;
	vector<GroupId> new_parents;
	new_parents.reserve(expression->children.size());
	if (members.size() == members.capacity()) {
		members.reserve(MaxValue<idx_t>(1, members.size() * 2));
	}
	const bool statistics_source = IsStatisticsSource(expression->snapshot->GetOperator().type);
	expression->group = group;
	try {
		for (auto child : expression->children) {
			auto owner = ResolveGroup(child);
			if (groups[owner.index]->logical_parents.insert(group.index).second) {
				new_parents.push_back(owner);
			}
		}
		expressions.push_back(std::move(expression));
		if (statistics_source) {
			statistics_sources.push_back(id);
			statistics_sources_version++;
		}
		index[hash].push_back(id);
		InvalidateLogicalProperties(group);
		expressions.back()->logical_identity = logical_revision;
	} catch (...) {
		for (auto child : new_parents) {
			groups[child.index]->logical_parents.erase(group.index);
		}
		// The equivalent insertion owns rollback for the index, expressions and statistics sources.
		throw;
	}
	members.push_back(id);
	version++;
	return {group, id};
}

MemoInsertion Memo::InsertGroupExpressionInternal(
    unique_ptr<NativeOperatorSnapshot> snapshot, vector<GroupId> children, GroupExpressionId scan_source,
    GroupExpressionId partitioned_cover_source, optional<NativePartitionEstimate> partition_estimate,
    bool row_number_output, GroupExpressionId auxiliary_cover_source, idx_t auxiliary_cover_occurrence,
    optional<ExpressionOrigin> origin, GroupId insertion_target, GroupExpressionId shared_aggregate_source,
    idx_t source_occurrence, GroupExpressionId empty_join_source, idx_t merged_scan_occurrence) {
	if (!snapshot || snapshot->GetChildOutputBindings().size() != children.size()) {
		throw InternalException("Memo child arity mismatch");
	}
	for (idx_t i = 0; i < children.size(); i++) {
		ResolveGroup(children[i]);
		if (groups[children[i].index]->original_bindings != snapshot->GetChildOutputBindings()[i]) {
			throw InternalException("Memo child output boundary mismatch");
		}
		if (groups[children[i].index]->types != snapshot->GetChildOutputTypes()[i]) {
			throw InternalException("Memo child output type mismatch in %s child %llu: %s vs %s",
			                        snapshot->GetOperator().GetName(), i,
			                        StringUtil::Join(groups[children[i].index]->types, ", ",
			                                         [](const LogicalType &type) { return type.ToString(); }),
			                        StringUtil::Join(snapshot->GetChildOutputTypes()[i], ", ",
			                                         [](const LogicalType &type) { return type.ToString(); }));
		}
	}
	if (scan_source.IsValid()) {
		if (scan_source.index >= expressions.size() || !children.empty() ||
		    (snapshot->GetOperator().type != LogicalOperatorType::LOGICAL_GET &&
		     snapshot->GetOperator().type != LogicalOperatorType::LOGICAL_EMPTY_RESULT)) {
			throw InvalidInputException("Native scan candidate has an invalid source expression");
		}
		const auto &source = *expressions[scan_source.index];
		if (!source.snapshot || source.snapshot->GetOperator().type != LogicalOperatorType::LOGICAL_GET ||
		    !source.children.empty() || !source.occurrence) {
			throw InvalidInputException("Native scan candidate source is not a leaf scan");
		}
		const auto &original = source.snapshot->GetOperator().Cast<LogicalGet>();
		if (!row_number_output && (source.snapshot->GetOutputBindings() != snapshot->GetOutputBindings() ||
		                           original.types != snapshot->GetOperator().types)) {
			throw InvalidInputException("Native scan candidate changes its source output layout");
		}
		if (snapshot->GetOperator().type == LogicalOperatorType::LOGICAL_GET) {
			const auto &replacement = snapshot->GetOperator().Cast<LogicalGet>();
			if (original.table_index != replacement.table_index || original.function != replacement.function ||
			    original.returned_types != replacement.returned_types || original.names != replacement.names ||
			    original.source_ordinality != replacement.source_ordinality ||
			    original.ordinality_idx != replacement.ordinality_idx ||
			    original.parameters != replacement.parameters ||
			    original.named_parameters != replacement.named_parameters ||
			    (!row_number_output && (original.GetColumnIds() != replacement.GetColumnIds() ||
			                            original.projection_ids != replacement.projection_ids ||
			                            source.snapshot->GetOutputBindings() != snapshot->GetOutputBindings() ||
			                            original.types != replacement.types))) {
				throw InvalidInputException("Native scan candidate changes its source invocation or output layout");
			}
		}
		source_occurrence = source.occurrence;
		if (!merged_scan_occurrence) {
			merged_scan_occurrence = source.merged_scan_occurrence;
		}
	}
	auto expression = make_uniq<GroupExpression>();
	expression->origin = origin;
	expression->snapshot = std::move(snapshot);
	expression->children = std::move(children);
	expression->partitioned_cover_source = partitioned_cover_source;
	expression->shared_aggregate_source = shared_aggregate_source;
	expression->empty_join_source = empty_join_source;
	expression->merged_scan_occurrence = merged_scan_occurrence;
	expression->auxiliary_cover_source = auxiliary_cover_source;
	expression->auxiliary_cover_occurrence = auxiliary_cover_occurrence;
	expression->partition_estimate = partition_estimate;
	expression->occurrence = source_occurrence
	                             ? source_occurrence
	                             : (expression->snapshot->RequiresSeparateEvaluation() ? expressions.size() + 1 : 0);
	auto hash = HashGroupExpression(*expression);
	expression->indexed_hash = hash;
	auto bucket = index.find(hash);
	if (bucket != index.end()) {
		for (auto id : bucket->second) {
			if (GroupExpressionsEqual(*expression, *expressions[id.index])) {
				auto owner = expressions[id.index]->group;
				const auto &bindings = expression->snapshot->GetOutputBindings();
				if (groups[owner.index]->original_bindings == bindings) {
					return {owner, id};
				}
				hash_t alias_hash = CombineHash(owner.index, bindings.size());
				for (auto &binding : bindings) {
					alias_hash = CombineHash(alias_hash, binding.table_index.index);
					alias_hash = CombineHash(alias_hash, binding.column_index.GetIndex());
				}
				auto known = alias_index.find(alias_hash);
				if (known != alias_index.end()) {
					for (auto &entry : known->second) {
						if (entry.first == owner && entry.second.index < groups.size() &&
						    groups[entry.second.index]->original_bindings == bindings &&
						    ResolveGroup(entry.second) == ResolveGroup(owner) &&
						    GetOutputSlotMapping(entry.second) == GetOutputSlotMapping(owner)) {
							return {entry.second, id};
						}
					}
				}
				if (groups.size() >= maximum_nodes) {
					throw InvalidInputException("Memo group limit exceeded");
				}
				// Equal normalized expressions share values, while their raw binding names can differ.
				auto alias = make_uniq<Group>();
				alias->logical_identity = AdvanceLogicalRevision();
				alias->logical_properties_version = alias->logical_identity;
				alias->logical_members_version = alias->logical_identity;
				alias->parent = owner;
				alias->original_bindings = bindings;
				alias->types = expression->snapshot->GetOperator().types;
				for (idx_t i = 0; i < alias->types.size(); i++) {
					alias->parent_slots.push_back(i);
				}
				auto result = GroupId(groups.size());
				auto &aliases = alias_index[alias_hash];
				aliases.reserve(aliases.size() + 1);
				groups.push_back(std::move(alias));
				aliases.emplace_back(owner, result);
				version++;
				return {result, id};
			}
		}
	}
	// A rule can allocate fresh output names each time it rediscovers a projection.
	// Index only private roots by their original inputs. Merging groups never changes this key.
	if (insertion_target.IsValid() && origin && !origin->intermediate && !expression->occurrence &&
	    expression->snapshot->GetOperator().type == LogicalProjection::TYPE && expression->children.size() == 1 &&
	    groups[insertion_target.index]->original_bindings != expression->snapshot->GetOutputBindings()) {
		auto key = CombineHash(origin->source.index, origin->rule.index);
		key = CombineHash(key, expression->children.front().index);
		for (auto &item : expression->snapshot->GetOperator().expressions) {
			key = CombineHash(key, item->Hash());
		}
		auto &published = projection_results[key];
		for (auto id : published) {
			auto &previous = *expressions[id.index];
			if (!previous.duplicate.IsValid() && previous.origin->source == origin->source &&
			    previous.origin->rule == origin->rule && previous.children == expression->children &&
			    HasSameOutputCoordinates(insertion_target, previous.group) &&
			    GroupExpressionsEqual(*expression, previous, true)) {
				return {insertion_target, id};
			}
		}
		published.emplace_back(expressions.size());
	}
	if (insertion_target.IsValid() &&
	    groups[insertion_target.index]->original_bindings == expression->snapshot->GetOutputBindings()) {
		vector<bool> visited(groups.size(), false);
		const bool creates_cycle =
		    std::any_of(expression->children.begin(), expression->children.end(),
		                [&](GroupId child) { return CanReachGroup(child, insertion_target, visited, 1); });
		if (!creates_cycle) {
			if (expressions.size() - physical_expression_count >= maximum_nodes) {
				throw InvalidInputException("Memo logical expression limit exceeded");
			}
			ValidateEquivalentEvaluation(GetRepresentativeExpression(insertion_target), *expression);
			return InsertNewGroupMember(insertion_target, std::move(expression), hash);
		}
	}
	if (groups.size() >= maximum_nodes) {
		throw InvalidInputException("Memo group limit exceeded");
	}
	if (expressions.size() - physical_expression_count >= maximum_nodes) {
		throw InvalidInputException("Memo logical expression limit exceeded");
	}
	auto group = make_uniq<Group>();
	group->logical_identity = AdvanceLogicalRevision();
	group->logical_properties_version = group->logical_identity;
	group->logical_members_version = group->logical_identity;
	group->parent = GroupId(groups.size());
	group->representative = GroupExpressionId(expressions.size());
	const auto type = expression->snapshot->GetOperator().type;
	// Classify the original input once so join dispatch need not walk either projection chain.
	const bool layer = type == LogicalOperatorType::LOGICAL_PROJECTION || type == LogicalOperatorType::LOGICAL_FILTER;
	group->original_aggregate_path = type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY ||
	                                 (layer && expression->children.size() == 1 &&
	                                  groups.at(expression->children[0].index)->original_aggregate_path);
	// This is a structural path. The sharing rule checks each aggregate before descending.
	group->original_sharing_path =
	    MemoPattern::MatchesSetOperation(type, expression->children.size()) ||
	    (MemoPattern::MatchesSharedJoin(expression->snapshot->GetOperator(), expression->children.size()) &&
	     (IsOriginalSharingInput(expression->children[0]) || IsOriginalSharingInput(expression->children[1]))) ||
	    ((type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY || layer) && expression->children.size() == 1 &&
	     IsOriginalSharingPath(expression->children[0]));
	group->expressions.push_back(group->representative);
	group->original_bindings = expression->snapshot->GetOutputBindings();
	group->types = expression->snapshot->GetOperator().types;
	if (group->types.size() != group->original_bindings.size()) {
		throw InternalException("Memo output type count mismatch");
	}
	for (idx_t i = 0; i < group->types.size(); i++) {
		group->parent_slots.push_back(i);
	}
	// A merge elsewhere does not change the captured layout of a new expression.
	auto unchanged = [&](GroupId child) {
		const auto &input = *groups[child.index];
		return input.parent == child && input.cache_epoch == input.logical_properties_version &&
		       input.cached_slots == input.parent_slots && input.cached_bindings == input.original_bindings &&
		       SameRecursiveTypes(input.cached_types, input.types);
	};
	if (binding_epoch == 0 || std::all_of(expression->children.begin(), expression->children.end(), unchanged)) {
		group->cache_epoch = group->logical_properties_version;
		group->cached_bindings = group->original_bindings;
		group->cached_types = group->types;
		group->cached_slots = group->parent_slots;
	}
	expression->group = group->parent;
	expression->logical_identity = group->logical_identity;
	auto result = expression->group;
	auto old_groups = groups.size();
	auto old_expressions = expressions.size();
	try {
		groups.push_back(std::move(group));
		expressions.push_back(std::move(expression));
		for (auto child : expressions.back()->children) {
			groups[ResolveGroup(child).index]->logical_parents.insert(result.index);
		}
		auto type = expressions.back()->snapshot->GetOperator().type;
		if (IsStatisticsSource(type)) {
			statistics_sources.emplace_back(old_expressions);
			statistics_sources_version++;
		}
		index[hash].push_back(GroupExpressionId(old_expressions));
	} catch (...) {
		RemoveLogicalParents(old_groups);
		groups.resize(old_groups);
		TruncateStatisticsSources(old_expressions);
		expressions.resize(old_expressions);
		throw;
	}
	version++;
	return {result, GroupExpressionId(old_expressions)};
}

class MemoInputRemap {
public:
	void Add(ColumnBinding from, ColumnBinding to) {
		auto inserted = replacements.emplace(from, to);
		if (!inserted.second && inserted.first->second != to) {
			throw InternalException("Ambiguous Memo input binding mapping");
		}
	}

	void Apply(unique_ptr<Expression> &expr) const {
		ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
		    expr, [&](BoundColumnRefExpression &reference, unique_ptr<Expression> &slot) {
			    if (auto target = Lookup(reference)) {
				    slot = reference.WithBinding(*target);
			    }
		    });
	}

	hash_t HashProjectionItem(const Expression &expr, const std::function<void()> &step) const {
		if (expr.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
			auto &ref = expr.Cast<BoundColumnRefExpression>();
			auto target = Lookup(ref);
			return target ? ref.WithBinding(*target)->Hash() : expr.Hash();
		}
		bool changed = false;
		ExpressionIterator::VisitExpression<BoundColumnRefExpression>(expr, [&](const BoundColumnRefExpression &ref) {
			step();
			if (Lookup(ref)) {
				changed = true;
			}
		});
		if (!changed) {
			return expr.Hash();
		}
		auto copy = expr.Copy();
		Apply(copy);
		return copy->Hash();
	}

private:
	optional_ptr<const ColumnBinding> Lookup(const BoundColumnRefExpression &ref) const {
		if (ref.Depth()) {
			return nullptr;
		}
		auto entry = replacements.find(ref.Binding());
		if (entry == replacements.end() || entry->second == ref.Binding()) {
			return nullptr;
		}
		return entry->second;
	}

	column_binding_map_t<ColumnBinding> replacements;
};

void Memo::RemapInputBindings(const GroupExpression &expression, LogicalOperator &node) const {
	MemoInputRemap remap;
	for (idx_t i = 0; i < expression.children.size(); i++) {
		const auto &bindings = GetCachedOutputBindings(expression.children[i]);
		vector<idx_t> scratch;
		const auto &slots = OutputSlots(expression.children[i], scratch);
		auto &original = expression.snapshot->GetChildOutputBindings()[i];
		for (idx_t j = 0; j < original.size(); j++) {
			remap.Add(original[j], bindings[slots[j]]);
		}
		auto projection = LogicalOperatorVisitor::GetProjectionMap(node, i);
		if (projection &&
		    !(node.type == LogicalOperatorType::LOGICAL_FILTER && node.Cast<LogicalFilter>().project_none)) {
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
	LogicalOperatorVisitor::EnumerateExpressions(
	    node, [&](optional_ptr<unique_ptr<Expression>> expr) { remap.Apply(*expr); });
}

unique_ptr<LogicalOperator> Memo::CopyOperatorWithRemappedInputs(const GroupExpression &expression) const {
	PlanningCallbackProfiler<0> timer(ProfileCounter(MemoProfileKind::REMAP));
	auto result = expression.snapshot->CopyOperatorWithoutChildren();
	RemapInputBindings(expression, *result);
	return result;
}

static vector<reference<const Expression>> CollectOperatorExpressions(const LogicalOperator &node,
                                                                      const std::function<void()> &step = {}) {
	vector<reference<const Expression>> result;
	LogicalOperatorVisitor::EnumerateExpressions(node, [&](optional_ptr<const unique_ptr<Expression>> expression) {
		if (step) {
			step();
		}
		result.emplace_back(**expression);
	});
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

static bool FilterExpressionsCanCommute(const LogicalOperator &op) {
	if (op.type != LogicalOperatorType::LOGICAL_FILTER) {
		return false;
	}
	for (auto &expression : op.expressions) {
		if (expression->CanThrow() || expression->IsVolatile() || ExpressionBarrier::Contains(*expression)) {
			return false;
		}
	}
	return true;
}

static bool OperatorParametersEqual(const LogicalOperator &left, const LogicalOperator &right,
                                    bool renamed_projection) {
	if (left.type != right.type || left.types != right.types) {
		return false;
	}
	auto l = CollectOperatorExpressions(left);
	auto r = CollectOperatorExpressions(right);
	if (l.size() != r.size()) {
		return false;
	}
	const auto commute = FilterExpressionsCanCommute(left);
	if (commute != FilterExpressionsCanCommute(right)) {
		return false;
	}
	if (commute && l.size() > 1) {
		unordered_map<const_reference<Expression>, idx_t, ExpressionHashFunction<Expression>, SharedExpressionEquality>
		    counts;
		for (auto &expression : l) {
			counts[expression.get()]++;
		}
		for (auto &expression : r) {
			auto found = counts.find(expression.get());
			if (found == counts.end() || !found->second) {
				return false;
			}
			found->second--;
		}
	} else {
		for (idx_t i = 0; i < l.size(); i++) {
			if (!SharedExpressionEquality {nullptr}(l[i].get(), r[i].get())) {
				return false;
			}
		}
	}
	if (left.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE ||
	    left.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
		auto &a = left.Cast<LogicalCTE>();
		auto &b = right.Cast<LogicalCTE>();
		if (a.correlated_columns.size() != b.correlated_columns.size() ||
		    a.correlated_columns.GetDelimIndex() != b.correlated_columns.GetDelimIndex()) {
			return false;
		}
		for (idx_t i = 0; i < a.correlated_columns.size(); i++) {
			auto &l = a.correlated_columns[i];
			auto &r = b.correlated_columns[i];
			if (l.binding != r.binding || l.depth != r.depth || l.name != r.name ||
			    !l.type.EqualsIncludingCollation(r.type)) {
				return false;
			}
		}
	}
	switch (left.type) {
	case LogicalOperatorType::LOGICAL_RECURSIVE_CTE: {
		auto &a = left.Cast<LogicalRecursiveCTE>();
		auto &b = right.Cast<LogicalRecursiveCTE>();
		return a.table_index == b.table_index && a.ctename == b.ctename && a.column_count == b.column_count &&
		       a.union_all == b.union_all && a.ref_recurring == b.ref_recurring &&
		       a.key_targets.size() == b.key_targets.size() && SameRecursiveTypes(a.internal_types, b.internal_types);
	}
	case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE: {
		auto &a = left.Cast<LogicalMaterializedCTE>();
		auto &b = right.Cast<LogicalMaterializedCTE>();
		if (a.table_index != b.table_index || a.ctename != b.ctename || a.column_count != b.column_count ||
		    a.materialize != b.materialize || bool(a.filter_dependency) != bool(b.filter_dependency)) {
			return false;
		}
		if (a.filter_dependency && (a.filter_dependency->row_scan != b.filter_dependency->row_scan ||
		                            a.filter_dependency->domain_scan != b.filter_dependency->domain_scan)) {
			return false;
		}
		return true;
	}
	case LogicalOperatorType::LOGICAL_CTE_REF: {
		auto &a = left.Cast<LogicalCTERef>();
		auto &b = right.Cast<LogicalCTERef>();
		return a.table_index == b.table_index && a.cte_index == b.cte_index && a.bound_columns == b.bound_columns &&
		       a.correlated_columns == b.correlated_columns && a.is_recurring == b.is_recurring;
	}
	case LogicalOperatorType::LOGICAL_EMPTY_RESULT:
		return left.Cast<LogicalEmptyResult>().bindings == right.Cast<LogicalEmptyResult>().bindings;
	case LogicalOperatorType::LOGICAL_UNION:
	case LogicalOperatorType::LOGICAL_EXCEPT:
	case LogicalOperatorType::LOGICAL_INTERSECT: {
		auto &a = left.Cast<LogicalSetOperation>();
		auto &b = right.Cast<LogicalSetOperation>();
		if (a.table_index != b.table_index || a.column_count != b.column_count || a.setop_all != b.setop_all ||
		    a.allow_out_of_order != b.allow_out_of_order || a.correlated_column_count != b.correlated_column_count ||
		    a.comparison_types.size() != b.comparison_types.size()) {
			return false;
		}
		for (idx_t i = 0; i < a.comparison_types.size(); i++) {
			if (!a.comparison_types[i].EqualsIncludingCollation(b.comparison_types[i])) {
				return false;
			}
		}
		return true;
	}
	case LogicalOperatorType::LOGICAL_PROJECTION:
		return renamed_projection ||
		       left.Cast<LogicalProjection>().table_index == right.Cast<LogicalProjection>().table_index;
	case LogicalOperatorType::LOGICAL_EXPRESSION_GET: {
		auto &a = left.Cast<LogicalExpressionGet>();
		auto &b = right.Cast<LogicalExpressionGet>();
		return a.table_index == b.table_index && a.expressions.size() == b.expressions.size();
	}
	case LogicalOperatorType::LOGICAL_DELIM_GET:
		return left.Cast<LogicalDelimGet>().table_index == right.Cast<LogicalDelimGet>().table_index &&
		       left.Cast<LogicalDelimGet>().chunk_types == right.Cast<LogicalDelimGet>().chunk_types;
	case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
		return left.Cast<LogicalDummyScan>().table_index == right.Cast<LogicalDummyScan>().table_index;
	case LogicalOperatorType::LOGICAL_UNNEST:
		return left.Cast<LogicalUnnest>().unnest_index == right.Cast<LogicalUnnest>().unnest_index;
	case LogicalOperatorType::LOGICAL_WINDOW: {
		auto &a = left.Cast<LogicalWindow>();
		auto &b = right.Cast<LogicalWindow>();
		return a.window_index == b.window_index && a.partition_limit == b.partition_limit;
	}
	case LogicalOperatorType::LOGICAL_FILTER:
		return left.Cast<LogicalFilter>().projection_map == right.Cast<LogicalFilter>().projection_map &&
		       left.Cast<LogicalFilter>().project_none == right.Cast<LogicalFilter>().project_none;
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
	case LogicalOperatorType::LOGICAL_TOP_N: {
		auto &a = left.Cast<LogicalTopN>();
		auto &b = right.Cast<LogicalTopN>();
		if (a.limit != b.limit || a.offset != b.offset || a.unpruned_offset != b.unpruned_offset ||
		    a.warn_unordered_offset != b.warn_unordered_offset || a.orders.size() != b.orders.size()) {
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
	case LogicalOperatorType::LOGICAL_ANY_JOIN: {
		auto &a = left.Cast<LogicalJoin>();
		auto &b = right.Cast<LogicalJoin>();
		return a.join_type == b.join_type && a.mark_index == b.mark_index &&
		       a.left_projection_map == b.left_projection_map && a.right_projection_map == b.right_projection_map;
	}
	case LogicalOperatorType::LOGICAL_DELIM_JOIN:
	case LogicalOperatorType::LOGICAL_ASOF_JOIN:
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN: {
		auto &a = left.Cast<LogicalComparisonJoin>();
		auto &b = right.Cast<LogicalComparisonJoin>();
		if (a.join_type != b.join_type || a.mark_index != b.mark_index || a.mark_types != b.mark_types ||
		    a.duplicate_eliminated_columns.size() != b.duplicate_eliminated_columns.size() ||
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

bool NativeOperatorSnapshot::MatchesParameters(const NativeOperatorSnapshot &other) const {
	const auto &left = GetOperator();
	const auto &right = other.GetOperator();
	if (GetOutputBindings() != other.GetOutputBindings() ||
	    GetChildOutputBindings() != other.GetChildOutputBindings() || left.types.size() != right.types.size()) {
		return false;
	}
	for (idx_t i = 0; i < left.types.size(); i++) {
		if (!left.types[i].EqualsIncludingCollation(right.types[i])) {
			return false;
		}
	}
	return OperatorParametersEqual(left, right);
}

struct Memo::MergeState {
	MergeState(const std::function<void()> &check_interrupt, idx_t groups)
	    : check_interrupt(check_interrupt), affected_parents(groups, false) {
	}

	void Step() {
		if (check_interrupt && work++ % 64 == 0) {
			check_interrupt();
		}
	}

	// A representative can participate in several rounds of congruence closure.
	void SaveRepresentative(GroupId id, Group &group) {
		auto entry = representatives.try_emplace(id.index);
		if (entry.second) {
			auto &saved = entry.first->second;
			saved.parents.swap(group.logical_parents);
			if (members.find(id.index) == members.end()) {
				members[id.index].swap(group.expressions);
			}
		}
	}

	struct Representative {
		unordered_set<idx_t> parents;
		vector<idx_t> slots;
		bool absorbed = false;
		bool identity = true;
	};
	struct Versions {
		idx_t properties;
		idx_t members;
	};
	const std::function<void()> &check_interrupt;
	idx_t work = 0;
	unordered_map<idx_t, Representative> representatives;
	unordered_map<idx_t, vector<GroupExpressionId>> members;
	unordered_map<idx_t, Versions> versions;
	vector<bool> affected_parents;
	idx_t first_parent_member = DConstants::INVALID_INDEX;
	vector<pair<GroupExpressionId, GroupExpressionId>> duplicate_changes;
};

hash_t Memo::HashGroupExpression(const GroupExpression &expression, optional_ptr<MergeState> merge) const {
	PlanningCallbackProfiler<0> timer(ProfileCounter(MemoProfileKind::HASH));
	auto step = [&]() {
		if (merge) {
			merge->Step();
		}
	};
	hash_t hash = CombineHash(static_cast<hash_t>(expression.snapshot->GetOperator().type), expression.occurrence);
	if (expression.snapshot->GetOperator().type == LogicalOperatorType::LOGICAL_TOP_N) {
		hash = CombineHash(hash, expression.snapshot->GetOperator().Cast<LogicalTopN>().warn_unordered_offset);
	}
	if (expression.merged_scan_occurrence) {
		hash = CombineHash(hash, expression.merged_scan_occurrence);
	}
	if (expression.empty_join_source.IsValid()) {
		hash = CombineHash(hash, expression.empty_join_source.index);
	}
	if (expression.shared_aggregate_source.IsValid()) {
		hash = CombineHash(hash, expression.shared_aggregate_source.index);
	}
	if (expression.partitioned_cover_source.IsValid()) {
		hash = CombineHash(hash, expression.partitioned_cover_source.index);
	}
	if (expression.auxiliary_cover_source.IsValid()) {
		hash = CombineHash(hash, expression.auxiliary_cover_source.index);
		hash = CombineHash(hash, expression.auxiliary_cover_occurrence);
	}
	if (expression.partition_estimate) {
		auto &estimate = *expression.partition_estimate;
		hash = CombineHash(hash, estimate.source.index);
		hash = CombineHash(hash, estimate.lower_rows);
		hash = CombineHash(hash, estimate.upper_rows);
		hash = CombineHash(hash, estimate.total_rows);
		hash = CombineHash(hash, estimate.overlap_rows);
	}
	for (auto child : expression.children) {
		step();
		hash = CombineHash(hash, ResolveGroup(child).index);
	}
	if (!expression.occurrence) {
		const auto &captured = expression.snapshot->GetOperator();
		unique_ptr<LogicalOperator> remapped;
		optional_ptr<const LogicalOperator> normalized;
		optional<MemoInputRemap> projection_remap;
		// The filter hash uses the predicates but does not read the projection map.
		// Projections and aggregates have no input projection maps to normalize.
		if ((captured.type == LogicalOperatorType::LOGICAL_FILTER ||
		     captured.type == LogicalOperatorType::LOGICAL_PROJECTION ||
		     captured.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) &&
		    expression.children.size() == 1) {
			auto child = expression.children[0];
			const auto &bindings = GetCachedOutputBindings(child);
			vector<idx_t> scratch;
			const auto &slots = OutputSlots(child, scratch);
			auto &original = expression.snapshot->GetChildOutputBindings()[0];
			D_ASSERT(original.size() == slots.size());
			bool unchanged = true;
			for (idx_t i = 0; i < original.size(); i++) {
				step();
				if (original[i] != bindings[slots[i]]) {
					unchanged = false;
					break;
				}
			}
			if (unchanged && captured.type == LogicalOperatorType::LOGICAL_FILTER) {
				const auto &filter = captured.Cast<LogicalFilter>();
				if (!filter.project_none) {
					for (const auto &slot : filter.projection_map) {
						step();
						if (slot.GetIndex() >= slots.size()) {
							unchanged = false;
							break;
						}
					}
				}
			}
			if (unchanged) {
				normalized = captured;
			} else if (captured.type == LogicalOperatorType::LOGICAL_PROJECTION) {
				// The projection hash only needs scalar values and the original table index.
				projection_remap.emplace();
				for (idx_t i = 0; i < original.size(); i++) {
					step();
					projection_remap->Add(original[i], bindings[slots[i]]);
				}
				normalized = captured;
			}
		}
		if (!normalized) {
			remapped = CopyOperatorWithRemappedInputs(expression);
			normalized = remapped.get();
		}
		if (normalized->type == LogicalOperatorType::LOGICAL_PROJECTION) {
			hash = CombineHash(hash, normalized->Cast<LogicalProjection>().table_index.index);
		} else if (normalized->type == LogicalOperatorType::LOGICAL_DUMMY_SCAN) {
			hash = CombineHash(hash, normalized->Cast<LogicalDummyScan>().table_index.index);
		} else if (normalized->type == LogicalOperatorType::LOGICAL_UNNEST) {
			hash = CombineHash(hash, normalized->Cast<LogicalUnnest>().unnest_index.index);
		}
		switch (normalized->type) {
		case LogicalOperatorType::LOGICAL_DELIM_GET:
			hash = CombineHash(hash, normalized->Cast<LogicalDelimGet>().table_index.index);
			break;
		case LogicalOperatorType::LOGICAL_DELIM_JOIN: {
			auto &join = normalized->Cast<LogicalComparisonJoin>();
			hash = CombineHash(hash, join.delim_flipped);
			hash = CombineHash(hash, join.duplicate_eliminated_columns.size());
			break;
		}
		case LogicalOperatorType::LOGICAL_EXPRESSION_GET: {
			auto &values = normalized->Cast<LogicalExpressionGet>();
			hash = CombineHash(hash, values.table_index.index);
			hash = CombineHash(hash, values.expressions.size());
			break;
		}
		case LogicalOperatorType::LOGICAL_RECURSIVE_CTE: {
			auto &cte = normalized->Cast<LogicalRecursiveCTE>();
			hash = CombineHash(hash, cte.table_index.index);
			hash = CombineHash(hash, cte.union_all);
			hash = CombineHash(hash, cte.ref_recurring);
			hash = CombineHash(hash, cte.correlated_columns.size());
			hash = CombineHash(hash, cte.key_targets.size());
			for (auto &type : cte.internal_types) {
				step();
				hash = CombineHash(hash, type.Hash());
			}
			break;
		}
		case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE: {
			auto &cte = normalized->Cast<LogicalMaterializedCTE>();
			hash = CombineHash(hash, cte.table_index.index);
			hash = CombineHash(hash, cte.column_count);
			hash = CombineHash(hash, static_cast<hash_t>(cte.materialize));
			break;
		}
		case LogicalOperatorType::LOGICAL_CTE_REF: {
			auto &ref = normalized->Cast<LogicalCTERef>();
			hash = CombineHash(hash, ref.table_index.index);
			hash = CombineHash(hash, ref.cte_index.index);
			hash = CombineHash(hash, ref.correlated_columns);
			hash = CombineHash(hash, ref.is_recurring);
			break;
		}
		case LogicalOperatorType::LOGICAL_WINDOW: {
			auto &window = normalized->Cast<LogicalWindow>();
			hash = CombineHash(hash, window.window_index.index);
			hash = CombineHash(hash, window.partition_limit.IsValid());
			if (window.partition_limit.IsValid()) {
				hash = CombineHash(hash, window.partition_limit.GetIndex());
			}
			break;
		}
		case LogicalOperatorType::LOGICAL_EMPTY_RESULT:
			for (auto binding : normalized->Cast<LogicalEmptyResult>().bindings) {
				step();
				hash = CombineHash(hash, binding.table_index.index);
				hash = CombineHash(hash, binding.column_index.GetIndex());
			}
			break;
		case LogicalOperatorType::LOGICAL_UNION:
		case LogicalOperatorType::LOGICAL_EXCEPT:
		case LogicalOperatorType::LOGICAL_INTERSECT: {
			auto &setop = normalized->Cast<LogicalSetOperation>();
			hash = CombineHash(hash, setop.table_index.index);
			hash = CombineHash(hash, setop.column_count);
			hash = CombineHash(hash, setop.setop_all);
			hash = CombineHash(hash, setop.allow_out_of_order);
			hash = CombineHash(hash, setop.correlated_column_count);
			for (auto &type : setop.comparison_types) {
				step();
				hash = CombineHash(hash, type.Hash());
			}
			break;
		}
		case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY: {
			auto &aggregate = normalized->Cast<LogicalAggregate>();
			hash = CombineHash(hash, aggregate.group_index.index);
			hash = CombineHash(hash, aggregate.aggregate_index.index);
			hash = CombineHash(hash, aggregate.groupings_index.index);
			hash = CombineHash(hash, aggregate.groups.size());
			hash = CombineHash(hash, aggregate.preserve_input_order);
			hash = CombineHash(hash, static_cast<hash_t>(aggregate.distinct_validity));
			for (auto &set : aggregate.grouping_sets) {
				step();
				hash = CombineHash(hash, set.size());
				for (auto group : set) {
					step();
					hash = CombineHash(hash, group.GetIndex());
				}
			}
			for (auto &function : aggregate.grouping_functions) {
				step();
				hash = CombineHash(hash, function.size());
				for (auto group : function) {
					step();
					hash = CombineHash(hash, group.GetIndex());
				}
			}
			break;
		}
		case LogicalOperatorType::LOGICAL_ORDER_BY: {
			auto &order = normalized->Cast<LogicalOrder>();
			for (auto &key : order.orders) {
				step();
				hash = CombineHash(hash, static_cast<hash_t>(key.type));
				hash = CombineHash(hash, static_cast<hash_t>(key.null_order));
			}
			for (auto slot : order.projection_map) {
				step();
				hash = CombineHash(hash, slot.GetIndex());
			}
			break;
		}
		case LogicalOperatorType::LOGICAL_TOP_N: {
			auto &topn = normalized->Cast<LogicalTopN>();
			hash = CombineHash(hash, topn.limit);
			hash = CombineHash(hash, topn.offset);
			for (auto &key : topn.orders) {
				step();
				hash = CombineHash(hash, static_cast<hash_t>(key.type));
				hash = CombineHash(hash, static_cast<hash_t>(key.null_order));
			}
			break;
		}
		case LogicalOperatorType::LOGICAL_LIMIT: {
			auto &limit = normalized->Cast<LogicalLimit>();
			for (auto item : {&limit.limit_val, &limit.offset_val}) {
				step();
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
		if (projection_remap) {
			for (auto &expr : captured.expressions) {
				step();
				hash = CombineHash(hash, projection_remap->HashProjectionItem(*expr, step));
			}
			return hash;
		}
		auto expressions = CollectOperatorExpressions(*normalized, step);
		if (normalized.get() == &captured && expressions.size() == 1) {
			auto &cached = expression.frozen_single_expression_hash;
			if (!cached) {
				if (auto counter = ProfileCounter(MemoProfileKind::SCALAR_HASH_COMPUTE)) {
					counter->calls++;
				}
				const auto commute = FilterExpressionsCanCommute(captured);
				const auto scalar_hash = expressions[0].get().Hash();
				cached = make_pair(commute, scalar_hash);
			} else if (auto counter = ProfileCounter(MemoProfileKind::SCALAR_HASH_REUSE)) {
				counter->calls++;
			}
			if (captured.type == LogicalOperatorType::LOGICAL_FILTER) {
				hash = CombineHash(hash, cached->first);
			}
			return CombineHash(hash, cached->second);
		}
		const auto commute = FilterExpressionsCanCommute(*normalized);
		if (normalized->type == LogicalOperatorType::LOGICAL_FILTER) {
			hash = CombineHash(hash, commute);
		}
		if (commute) {
			vector<hash_t> expression_hashes;
			for (auto &expr : expressions) {
				step();
				expression_hashes.push_back(expr.get().Hash());
			}
			std::sort(expression_hashes.begin(), expression_hashes.end());
			for (auto expression_hash : expression_hashes) {
				step();
				hash = CombineHash(hash, expression_hash);
			}
		} else {
			for (auto &expr : expressions) {
				step();
				hash = CombineHash(hash, expr.get().Hash());
			}
		}
	}
	return hash;
}

vector<ColumnBinding> Memo::GetNormalizedOutputBindings(const GroupExpression &expression) const {
	auto bindings = expression.snapshot->GetOutputBindings();
	switch (expression.snapshot->GetOperator().type) {
	case LogicalOperatorType::LOGICAL_PROJECTION:
	case LogicalOperatorType::LOGICAL_EXPRESSION_GET:
	case LogicalOperatorType::LOGICAL_GET:
	case LogicalOperatorType::LOGICAL_PIVOT:
	case LogicalOperatorType::LOGICAL_CHUNK_GET:
	case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
	case LogicalOperatorType::LOGICAL_DELIM_GET:
	case LogicalOperatorType::LOGICAL_RECURSIVE_CTE:
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
	case LogicalOperatorType::LOGICAL_UNION:
	case LogicalOperatorType::LOGICAL_EXCEPT:
	case LogicalOperatorType::LOGICAL_INTERSECT:
		return bindings;
	default:
		break;
	}
	column_binding_map_t<ColumnBinding> replacements;
	for (idx_t i = 0; i < expression.children.size(); i++) {
		const auto &actual = GetCachedOutputBindings(expression.children[i]);
		vector<idx_t> scratch;
		const auto &slots = OutputSlots(expression.children[i], scratch);
		auto &original = expression.snapshot->GetChildOutputBindings()[i];
		for (idx_t j = 0; j < original.size(); j++) {
			auto value = actual[slots[j]];
			auto inserted = replacements.emplace(original[j], value);
			if (!inserted.second && inserted.first->second != value) {
				throw InternalException("Ambiguous Memo output binding mapping");
			}
		}
	}
	for (auto &binding : bindings) {
		auto found = replacements.find(binding);
		if (found != replacements.end()) {
			binding = found->second;
		}
	}
	return bindings;
}

bool Memo::HasIdentityUnaryInputs(const GroupExpression &expression) const {
	const auto &op = expression.snapshot->GetOperator();
	if (expression.children.size() != 1 ||
	    (op.type != LogicalOperatorType::LOGICAL_FILTER && op.type != LogicalOperatorType::LOGICAL_PROJECTION &&
	     op.type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY)) {
		return false;
	}
	const auto child = expression.children[0];
	const auto &bindings = GetCachedOutputBindings(child);
	vector<idx_t> scratch;
	const auto &slots = OutputSlots(child, scratch);
	if (expression.snapshot->GetChildOutputBindings()[0] != bindings || slots.size() != bindings.size()) {
		return false;
	}
	for (idx_t i = 0; i < slots.size(); ++i) {
		if (slots[i] != i) {
			return false;
		}
	}
	if (op.type == LogicalOperatorType::LOGICAL_FILTER) {
		for (auto slot : op.Cast<LogicalFilter>().projection_map) {
			if (slot.GetIndex() >= slots.size()) {
				return false;
			}
		}
	}
	return true;
}

bool Memo::GroupExpressionsEqual(const GroupExpression &left, const GroupExpression &right,
                                 bool renamed_projection) const {
	PlanningCallbackProfiler<0> timer(ProfileCounter(MemoProfileKind::EQUAL));
	if (bool(left.partition_estimate) != bool(right.partition_estimate) ||
	    (left.partition_estimate && !(*left.partition_estimate == *right.partition_estimate))) {
		return false;
	}
	if (left.partitioned_cover_source != right.partitioned_cover_source ||
	    left.shared_aggregate_source != right.shared_aggregate_source ||
	    left.empty_join_source != right.empty_join_source ||
	    left.merged_scan_occurrence != right.merged_scan_occurrence) {
		return false;
	}
	if (left.auxiliary_cover_source != right.auxiliary_cover_source ||
	    left.auxiliary_cover_occurrence != right.auxiliary_cover_occurrence) {
		return false;
	}
	if (left.occurrence || right.occurrence) {
		if (left.occurrence != right.occurrence || !left.children.empty() || !right.children.empty() ||
		    left.snapshot->GetOperator().type != LogicalOperatorType::LOGICAL_GET ||
		    right.snapshot->GetOperator().type != LogicalOperatorType::LOGICAL_GET) {
			return false;
		}
		return NativeScansEqual(left.snapshot->GetOperator().Cast<LogicalGet>(),
		                        right.snapshot->GetOperator().Cast<LogicalGet>(), []() {});
	}
	if (left.children.size() != right.children.size()) {
		return false;
	}
	for (idx_t i = 0; i < left.children.size(); i++) {
		if (ResolveGroup(left.children[i]) != ResolveGroup(right.children[i])) {
			return false;
		}
	}
	const auto &left_types = left.snapshot->GetOperator().types;
	const auto &right_types = right.snapshot->GetOperator().types;
	if (left_types.size() != right_types.size()) {
		return false;
	}
	for (idx_t i = 0; i < left_types.size(); i++) {
		if (!left_types[i].EqualsIncludingCollation(right_types[i])) {
			return false;
		}
	}
	auto &a = left.snapshot->GetOperator();
	auto &b = right.snapshot->GetOperator();
	if (renamed_projection) {
		// Identical child groups have identical input coordinates.
		D_ASSERT(left.children == right.children && a.type == LogicalProjection::TYPE && b.type == a.type);
		return OperatorParametersEqual(a, b, true);
	}
	if (a.type == b.type &&
	    (a.type != LogicalOperatorType::LOGICAL_FILTER ||
	     a.Cast<LogicalFilter>().projection_map.empty() == b.Cast<LogicalFilter>().projection_map.empty()) &&
	    HasIdentityUnaryInputs(left) && HasIdentityUnaryInputs(right)) {
		return OperatorParametersEqual(a, b) &&
		       left.snapshot->GetOutputBindings() == right.snapshot->GetOutputBindings();
	}
	return OperatorParametersEqual(*CopyOperatorWithRemappedInputs(left), *CopyOperatorWithRemappedInputs(right)) &&
	       GetNormalizedOutputBindings(left) == GetNormalizedOutputBindings(right);
}

unique_ptr<LogicalOperator> Memo::ExtractGroupPlan(GroupId group, idx_t depth, idx_t &remaining,
                                                   bool layout_only) const {
	group = ResolveGroup(group);
	vector<idx_t> slots;
	auto node = ExtractExpressionPlan(GetRepresentativeExpression(group), depth, remaining, slots, layout_only);
	auto &entry = *groups[group.index];
	if (layout_only && entry.cache_epoch == entry.logical_properties_version) {
		return node;
	}
	entry.cached_bindings = node->GetColumnBindings();
	entry.cached_types = node->types;
	entry.cached_slots = std::move(slots);
	entry.cache_epoch = entry.logical_properties_version;
	return node;
}

unique_ptr<LogicalOperator> Memo::ExtractExpressionPlan(const GroupExpression &expression, idx_t depth,
                                                        idx_t &remaining, vector<idx_t> &slots,
                                                        bool layout_only) const {
	CheckDepthLimit(depth);
	if (ContainsCircularDependencies(expression)) {
		throw InvalidInputException("Cannot materialize a circular Memo expression");
	}
	if (!remaining) {
		throw InvalidInputException("Memo materialization node limit exceeded");
	}
	remaining--;
	vector<unique_ptr<LogicalOperator>> children;
	for (auto child : expression.children) {
		children.push_back(ExtractGroupPlan(child, depth + 1, remaining, layout_only));
	}
	// During layout refresh, reuse current outputs after checking the entire representative tree.
	if (layout_only) {
		const auto &entry = *groups[ResolveGroup(expression.group).index];
		if (entry.cache_epoch == entry.logical_properties_version) {
			slots = entry.cached_slots;
			auto layout = make_uniq<LogicalEmptyResult>(entry.cached_types, entry.cached_bindings);
			layout->ResolveOperatorTypesFromChildren();
			return std::move(layout);
		}
	}
	auto node = CopyOperatorWithRemappedInputs(expression);
	column_binding_map_t<ColumnBinding> replacement;
	for (idx_t i = 0; i < children.size(); i++) {
		auto actual = children[i]->GetColumnBindings();
		vector<idx_t> scratch;
		const auto &slots = OutputSlots(expression.children[i], scratch);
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
		    node->type != LogicalOperatorType::LOGICAL_EXPRESSION_GET &&
		    node->type != LogicalOperatorType::LOGICAL_PIVOT && node->type != LogicalOperatorType::LOGICAL_CHUNK_GET &&
		    node->type != LogicalOperatorType::LOGICAL_GET && node->type != LogicalOperatorType::LOGICAL_DUMMY_SCAN &&
		    node->type != LogicalOperatorType::LOGICAL_RECURSIVE_CTE &&
		    node->type != LogicalOperatorType::LOGICAL_DELIM_GET && node->type != LogicalOperatorType::LOGICAL_UNION &&
		    node->type != LogicalOperatorType::LOGICAL_EXCEPT && node->type != LogicalOperatorType::LOGICAL_INTERSECT &&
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

unique_ptr<LogicalOperator> Memo::CopyRepresentativePlan(GroupId group) const {
	idx_t remaining = maximum_nodes;
	return ExtractGroupPlan(group, 0, remaining);
}

unique_ptr<LogicalOperator> Memo::CopyRepresentativePlan(GroupExpressionId expression) const {
	GetOperatorSnapshot(expression);
	idx_t remaining = maximum_nodes;
	vector<idx_t> slots;
	return ExtractExpressionPlan(*expressions[expression.index], 0, remaining, slots);
}

unique_ptr<LogicalOperator> Memo::ExtractLogicalPlan(GroupId group, Binder &binder, SearchBudget &budget) const {
	return NativeRuleFragment::ExtractLogicalPlan(*this, group, {}, budget, binder);
}

unique_ptr<LogicalOperator> Memo::ExtractLogicalPlan(GroupExpressionId expression, Binder &binder,
                                                     SearchBudget &budget) const {
	auto owner = GetExpressionGroup(expression);
	auto canonical = ResolveGroup(owner);
	return NativeRuleFragment::ExtractLogicalPlan(
	    *this, owner, [&](GroupId group) { return group == canonical ? expression : GroupExpressionId(); }, budget,
	    binder);
}

idx_t Memo::GetMaximumDepth() const {
	return maximum_depth;
}

idx_t Memo::GetMaximumNodes() const {
	return maximum_nodes;
}

bool Memo::HasLogicalAlternativeCapacity(idx_t count) const {
	return count && count - 1 <= maximum_nodes - groups.size() &&
	       count <= maximum_nodes - (expressions.size() - physical_expression_count);
}

bool Memo::FitsAlternativeDepth(GroupId target, idx_t height, AlternativeDepthProgress &progress,
                                const std::function<bool()> &step, const std::function<void()> &check_interrupt) const {
	if (height > maximum_depth) {
		return false;
	}
	if (progress.heights.empty()) {
		auto root = ResolveGroup(target).index;
		progress.heights.emplace(root, height);
		progress.pending.push_back(root);
	}
	while (!progress.pending.empty()) {
		if (step && !step()) {
			return false;
		}
		const auto group = progress.pending.back();
		progress.pending.pop_back();
		const auto current = progress.heights.at(group);
		for (auto parent : groups[group]->logical_parents) {
			if (check_interrupt) {
				check_interrupt();
			}
			if (current >= maximum_depth) {
				return false;
			}
			const auto owner = ResolveGroup(GroupId(parent)).index;
			auto &known = progress.heights[owner];
			if (known < current + 1) {
				known = current + 1;
				progress.pending.push_back(owner);
			}
		}
	}
	return true;
}

bool Memo::CanReachGroup(GroupId from, GroupId target, vector<bool> &visited, idx_t depth,
                         optional_ptr<MergeState> merge) const {
	CheckDepthLimit(depth);
	from = ResolveGroup(from);
	if (from == target) {
		return true;
	}
	if (visited[from.index]) {
		return false;
	}
	visited[from.index] = true;
	for (auto id : groups[from.index]->expressions) {
		if (merge) {
			merge->Step();
		}
		auto &expression = expressions[id.index];
		if (!expression->snapshot || ContainsCircularDependencies(*expression)) {
			continue;
		}
		for (auto child : expression->children) {
			if (CanReachGroup(child, target, visited, depth + 1, merge)) {
				return true;
			}
		}
	}
	return false;
}

vector<idx_t> Memo::CollectEvaluationOccurrences(const GroupExpression &root, optional_ptr<MergeState> merge) const {
	struct Summary {
		idx_t expanded_nodes = 1;
		vector<idx_t> occurrences;
	};
	unordered_map<idx_t, Summary> cache;
	std::function<const Summary &(GroupId, idx_t)> collect;
	auto summarize = [&](const GroupExpression &expression, idx_t level) {
		Summary result;
		if (expression.occurrence) {
			result.occurrences.push_back(expression.occurrence);
			if (expression.merged_scan_occurrence) {
				result.occurrences.push_back(expression.merged_scan_occurrence);
			}
		}
		// A proven empty join has no executable children, but retains the source scan lineage.
		const auto &children =
		    expression.empty_join_source.IsValid() ? GetChildGroups(expression.empty_join_source) : expression.children;
		for (auto child : children) {
			if (merge) {
				merge->Step();
			}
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
		if (expression.shared_aggregate_source.IsValid()) {
			auto &source = *expressions[expression.shared_aggregate_source.index];
			const auto &producer = collect(expression.children[0], level + 1).occurrences;
			const auto &body = GetChildGroups(GetOriginalRepresentativeExpressionId(expression.children[1]));
			if (producer.empty() || source.occurrence || source.children.size() > maximum_nodes ||
			    body.size() != source.children.size()) {
				throw InvalidInputException("Memo shared aggregate changed evaluation coverage");
			}
			// Independent edges retain all their original occurrences. Only CTE consumers share the producer scans.
			vector<idx_t> expected = producer;
			idx_t consumers = 0;
			vector<idx_t> covered;
			struct Edge {
				GroupId before;
				GroupId after;
				idx_t depth;
			};
			vector<Edge> pending;
			auto push = [&](const vector<GroupId> &before, const vector<GroupId> &after, idx_t depth) {
				if (before.size() != after.size() || before.size() > maximum_nodes - pending.size()) {
					throw InvalidInputException("Memo shared aggregate changed set operation arity");
				}
				for (idx_t i = before.size(); i > 0; i--) {
					pending.push_back({before[i - 1], after[i - 1], depth});
				}
			};
			push(source.children, body, level + 1);
			idx_t visited = 0;
			while (!pending.empty()) {
				if (merge) {
					merge->Step();
				}
				auto edge = pending.back();
				pending.pop_back();
				CheckDepthLimit(edge.depth);
				if (++visited > maximum_nodes) {
					throw InvalidInputException("Memo occurrence traversal limit exceeded");
				}
				if (edge.before != edge.after && IsOriginalSharingPath(edge.before)) {
					auto before = GetOriginalRepresentativeExpressionId(edge.before);
					auto &op = GetOperatorSnapshot(before).GetOperator();
					auto after = GetOriginalRepresentativeExpressionId(edge.after);
					if (!OperatorParametersEqual(op, GetOperatorSnapshot(after).GetOperator())) {
						throw InvalidInputException("Memo shared aggregate changed ancestor semantics");
					}
					push(GetChildGroups(before), GetChildGroups(after), edge.depth + 1);
					continue;
				}
				const auto &original = collect(edge.before, edge.depth).occurrences;
				if (original.size() > maximum_nodes - covered.size()) {
					throw InvalidInputException("Memo occurrence limit exceeded");
				}
				if (edge.before == edge.after) {
					expected.insert(expected.end(), original.begin(), original.end());
				} else {
					if (original.size() != producer.size() || (!consumers && original != producer)) {
						throw InvalidInputException("Memo shared aggregate changed its producer scan");
					}
					consumers++;
				}
				covered.insert(covered.end(), original.begin(), original.end());
			}
			std::sort(expected.begin(), expected.end());
			if (consumers < 2 || result.occurrences != expected) {
				throw InvalidInputException("Memo shared aggregate changed independent scan coverage");
			}
			result.occurrences = std::move(covered);
			std::sort(result.occurrences.begin(), result.occurrences.end());
			if (std::adjacent_find(result.occurrences.begin(), result.occurrences.end()) != result.occurrences.end()) {
				throw InvalidInputException("Memo shared aggregate repeated a scan occurrence");
			}
		}
		if (expression.partitioned_cover_source.IsValid()) {
			const auto &source = *expressions[expression.partitioned_cover_source.index];
			const auto &original = collect(source.children[0], level + 1).occurrences;
			vector<idx_t> expected;
			for (auto occurrence : original) {
				if (expression.children.size() > maximum_nodes - expected.size()) {
					throw InvalidInputException("Memo partition coverage occurrence limit exceeded");
				}
				expected.insert(expected.end(), expression.children.size(), occurrence);
			}
			if (expected != result.occurrences) {
				throw InvalidInputException("Memo partition coverage changed evaluation occurrences");
			}
			result.occurrences = original;
		}
		if (expression.auxiliary_cover_source.IsValid()) {
			const auto &source = *expressions[expression.auxiliary_cover_source.index];
			vector<idx_t> original;
			if (source.occurrence) {
				original.push_back(source.occurrence);
			}
			for (auto child : source.children) {
				const auto &summary = collect(child, level + 1);
				if (summary.occurrences.size() > maximum_nodes - original.size()) {
					throw InvalidInputException("Memo auxiliary occurrence limit exceeded");
				}
				original.insert(original.end(), summary.occurrences.begin(), summary.occurrences.end());
			}
			std::sort(original.begin(), original.end());
			auto expected = original;
			if (!expression.auxiliary_cover_occurrence || expected.size() >= maximum_nodes) {
				throw InvalidInputException("Memo certificate has no bounded auxiliary occurrence");
			}
			expected.push_back(expression.auxiliary_cover_occurrence);
			std::sort(expected.begin(), expected.end());
			if (result.occurrences != expected) {
				throw InvalidInputException("Memo auxiliary root changed evaluation occurrences");
			}
			result.occurrences = std::move(original);
		}
		return result;
	};
	collect = [&](GroupId current, idx_t level) -> const Summary & {
		CheckDepthLimit(level);
		current = ResolveGroup(current);
		auto entry = cache.find(current.index);
		if (entry != cache.end()) {
			return entry->second;
		}
		return cache.emplace(current.index, summarize(GetRepresentativeExpression(current), level)).first->second;
	};
	return summarize(root, 0).occurrences;
}

bool Memo::HasMergedScan(GroupExpressionId expression) const {
	return GetExpression(expression).merged_scan_occurrence != 0;
}

GroupExpressionId Memo::GetAuxiliarySource(GroupExpressionId expression) const {
	GetOperatorSnapshot(expression);
	return expressions[expression.index]->auxiliary_cover_source;
}

GroupExpressionId Memo::GetPartitionedSource(GroupExpressionId expression) const {
	GetOperatorSnapshot(expression);
	return expressions[expression.index]->partitioned_cover_source;
}

GroupExpressionId Memo::GetPartitionedOrderSource(GroupExpressionId expression) const {
	auto source = GetPartitionedSource(expression);
	return source.IsValid() && GetOperatorSnapshot(source).GetOperator().type == LogicalOperatorType::LOGICAL_ORDER_BY
	           ? source
	           : GroupExpressionId();
}

optional<NativePartitionEstimate> Memo::GetPartitionEstimate(GroupExpressionId expression) const {
	for (idx_t depth = 0;; depth++) {
		CheckDepthLimit(depth);
		GetOperatorSnapshot(expression);
		if (expressions[expression.index]->partition_estimate) {
			return expressions[expression.index]->partition_estimate;
		}
		const auto &representative = GetRepresentativeExpression(GetExpressionGroup(expression));
		if (representative.partition_estimate) {
			return representative.partition_estimate;
		}
		auto type = representative.snapshot->GetOperator().type;
		if (representative.children.size() != 1 ||
		    (type != LogicalOperatorType::LOGICAL_PROJECTION && type != LogicalOperatorType::LOGICAL_ORDER_BY)) {
			return nullopt;
		}
		expression = GetRepresentativeExpressionId(representative.children[0]);
	}
}

struct Memo::CorrelationScope {
	struct Hash {
		hash_t operator()(const CorrelatedColumn &column) const {
			auto binding = ColumnBindingHashFunction {}(column.binding);
			return CombineHash(CombineHash(binding, column.depth), column.type.Hash());
		}
	};
	unordered_set<CorrelatedColumn, Hash> columns;
};

vector<CorrelatedColumn> Memo::GetCorrelatedColumns(GroupId group) const {
	vector<CorrelatedColumn> result;
	CollectCorrelatedReferences(GetRepresentativeExpression(group), nullptr, result);
	return result;
}

Memo::CorrelationScope Memo::CollectCorrelatedReferences(const GroupExpression &root, optional_ptr<MergeState> merge,
                                                         optional_ptr<vector<CorrelatedColumn>> ordered) const {
	CorrelationScope result;
	vector<bool> visited(groups.size(), false);
	std::function<void(const Expression &)> visit_scalar;
	visit_scalar = [&](const Expression &expr) {
		if (merge) {
			merge->Step();
		}
		if (expr.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			ExpressionIterator::EnumerateChildren(expr, visit_scalar);
			return;
		}
		auto &ref = expr.Cast<BoundColumnRefExpression>();
		if (ref.Depth()) {
			CorrelatedColumn column {ref.Binding(), ref.Depth(), ref.GetReturnType()};
			if (result.columns.insert(column).second && ordered) {
				ordered->push_back(std::move(column));
			}
		}
	};
	std::function<void(const GroupExpression &, idx_t)> collect;
	collect = [&](const GroupExpression &expression, idx_t depth) {
		LogicalOperatorVisitor::EnumerateExpressions(
		    expression.snapshot->GetOperator(),
		    [&](optional_ptr<const unique_ptr<Expression>> expr) { visit_scalar(**expr); });
		for (auto child : expression.children) {
			if (merge) {
				merge->Step();
			}
			CheckDepthLimit(depth + 1);
			auto current = ResolveGroup(child);
			if (!visited[current.index]) {
				visited[current.index] = true;
				collect(GetRepresentativeExpression(current), depth + 1);
			}
		}
	};
	collect(root, 0);
	return result;
}

void Memo::ValidateEquivalentEvaluation(const GroupExpression &left, const GroupExpression &right,
                                        optional_ptr<MergeState> merge) const {
	if (CollectEvaluationOccurrences(left, merge) != CollectEvaluationOccurrences(right, merge)) {
		throw InvalidInputException("Memo merge changes evaluation occurrences");
	}
	auto left_scope = CollectCorrelatedReferences(left, merge);
	auto right_scope = CollectCorrelatedReferences(right, merge);
	if (left_scope.columns.size() != right_scope.columns.size()) {
		throw InvalidInputException("Memo merge changes correlation scope");
	}
	for (auto &column : left_scope.columns) {
		if (merge) {
			merge->Step();
		}
		if (!right_scope.columns.count(column)) {
			throw InvalidInputException("Memo merge changes correlation scope");
		}
	}
}

void Memo::MergeGroupRepresentatives(GroupId left, GroupId right, const vector<idx_t> &mapping_p, MergeState &merge) {
	left = ResolveGroup(left);
	right = ResolveGroup(right);
	if (left == right) {
		return;
	}
	vector<bool> visited(groups.size(), false);
	const bool left_reaches_right = CanReachGroup(left, right, visited, 0, merge);
	std::fill(visited.begin(), visited.end(), false);
	const bool right_reaches_left = CanReachGroup(right, left, visited, 0, merge);
	auto has_indirect_path = [&](GroupId from, GroupId target) {
		for (auto id : groups[from.index]->expressions) {
			merge.Step();
			if (!IsLogicalExpression(id) || ContainsCircularDependencies(id)) {
				continue;
			}
			for (auto child : GetChildGroups(id)) {
				if (ResolveGroup(child) == target) {
					continue;
				}
				vector<bool> visited(groups.size(), false);
				if (CanReachGroup(child, target, visited, 0, merge)) {
					return true;
				}
			}
		}
		return false;
	};
	if ((left_reaches_right && has_indirect_path(left, right)) ||
	    (right_reaches_left && has_indirect_path(right, left))) {
		throw MemoIndirectCycleException();
	}
	ValidateEquivalentEvaluation(GetRepresentativeExpression(left), GetRepresentativeExpression(right), merge);
	GetCachedOutputBindings(left);
	GetCachedOutputBindings(right);
	auto &a = *groups[left.index];
	auto &b = *groups[right.index];
	auto mapping = mapping_p;
	if (mapping.empty()) {
		for (idx_t i = 0; i < b.cached_types.size(); i++) {
			merge.Step();
			mapping.push_back(i);
		}
	}
	if (mapping.size() != b.cached_types.size() || mapping.size() != a.cached_types.size()) {
		throw InvalidInputException("Memo merge output arity mismatch");
	}
	vector<bool> seen(mapping.size(), false);
	column_binding_map_t<ColumnBinding> bindings;
	for (idx_t i = 0; i < mapping.size(); i++) {
		merge.Step();
		if (mapping[i] >= mapping.size() || seen[mapping[i]] || a.cached_types[mapping[i]] != b.cached_types[i]) {
			throw InvalidInputException("Memo merge requires a type-preserving output bijection");
		}
		seen[mapping[i]] = true;
		auto inserted = bindings.emplace(b.cached_bindings[i], a.cached_bindings[mapping[i]]);
		if (!inserted.second && inserted.first->second != a.cached_bindings[mapping[i]]) {
			throw InvalidInputException("Memo merge maps a repeated binding inconsistently");
		}
	}
	const auto &representative = GetRepresentativeExpression(left);
	if (std::any_of(representative.children.begin(), representative.children.end(),
	                [&](GroupId child) { return ResolveGroup(child) == right; })) {
		vector<idx_t> inverse_mapping(mapping.size());
		for (idx_t i = 0; i < mapping.size(); i++) {
			merge.Step();
			inverse_mapping[mapping[i]] = i;
		}
		// Keep the finite input representative when the parent becomes self-dependent.
		MergeGroupRepresentatives(right, left, inverse_mapping, merge);
		return;
	}
	vector<idx_t> inverse(mapping.size());
	for (idx_t i = 0; i < a.cached_slots.size(); i++) {
		merge.Step();
		inverse[a.cached_slots[i]] = i;
	}
	vector<idx_t> parent_slots;
	bool parent_slots_identity = true;
	for (auto slot : b.cached_slots) {
		merge.Step();
		auto position = inverse[mapping[slot]];
		parent_slots_identity = parent_slots_identity && position == parent_slots.size();
		parent_slots.push_back(position);
	}
	vector<GroupExpressionId> combined;
	combined.reserve(a.expressions.size() + b.expressions.size());
	idx_t next = 0;
	for (auto member : a.expressions) {
		while (next < b.expressions.size() && b.expressions[next].index < member.index) {
			merge.Step();
			combined.push_back(b.expressions[next++]);
		}
		merge.Step();
		combined.push_back(member);
	}
	while (next < b.expressions.size()) {
		merge.Step();
		combined.push_back(b.expressions[next++]);
	}
	unordered_set<idx_t> logical_parents;
	for (auto group : {left, right}) {
		for (auto parent : groups[group.index]->logical_parents) {
			merge.Step();
			logical_parents.insert(parent);
		}
	}
	if (merge.affected_parents[right.index]) {
		merge.affected_parents[right.index] = false;
		merge.affected_parents[left.index] = true;
	}
	merge.SaveRepresentative(left, a);
	merge.SaveRepresentative(right, b);
	auto &absorbed = merge.representatives.at(right.index);
	absorbed.absorbed = true;
	absorbed.identity = b.parent_slots_identity;
	absorbed.slots.swap(b.parent_slots);
	a.expressions = std::move(combined);
	a.logical_parents = std::move(logical_parents);
	b.expressions.clear();
	b.logical_parents.clear();
	b.parent = left;
	b.parent_slots = std::move(parent_slots);
	b.parent_slots_identity = parent_slots_identity;
	binding_epoch++;
	InvalidateLogicalProperties(left, merge);
}

void Memo::MergeGroupsWithOutputMapping(GroupId left, GroupId right, vector<idx_t> mapping, MergeState &merge) {
	auto left_root = ResolveGroup(left);
	auto right_root = ResolveGroup(right);
	auto &a = *groups[left.index];
	auto &b = *groups[right.index];
	if (mapping.empty()) {
		for (idx_t i = 0; i < b.types.size(); i++) {
			merge.Step();
			mapping.push_back(i);
		}
	}
	if (mapping.size() != b.types.size() || mapping.size() != a.types.size()) {
		throw InvalidInputException("Memo merge output arity mismatch");
	}
	vector<bool> used(mapping.size(), false);
	column_binding_map_t<ColumnBinding> bindings;
	for (idx_t i = 0; i < mapping.size(); i++) {
		merge.Step();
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
		merge.Step();
		actual_mapping[right_slots[i]] = left_slots[mapping[i]];
	}
	if (left_root == right_root) {
		for (idx_t i = 0; i < actual_mapping.size(); i++) {
			merge.Step();
			if (actual_mapping[i] != i) {
				throw InvalidInputException("Memo merge conflicts with an existing output mapping");
			}
		}
		return;
	}
	MergeGroupRepresentatives(left_root, right_root, actual_mapping, merge);
}

void Memo::PublishExpressionBuckets(unordered_map<hash_t, vector<GroupExpressionId>> &buckets, MergeState &merge) {
	// Allocate missing buckets before replacing any published entries.
	vector<hash_t> added;
	added.reserve(buckets.size());
	try {
		for (auto &entry : buckets) {
			merge.Step();
			if (!entry.second.empty() && index.try_emplace(entry.first).second) {
				added.push_back(entry.first);
			}
		}
		if (merge.check_interrupt) {
			merge.check_interrupt();
		}
	} catch (...) {
		for (auto hash : added) {
			index.erase(hash);
		}
		throw;
	}
	for (auto &entry : buckets) {
		if (entry.second.empty()) {
			index.erase(entry.first);
			continue;
		}
		for (auto id : entry.second) {
			expressions[id.index]->indexed_hash = entry.first;
		}
		index.at(entry.first).swap(entry.second);
	}
}

void Memo::ReindexParents(MergeState &merge) {
	auto &check_interrupt = merge.check_interrupt;
	PlanningCallbackProfiler<0> timer(ProfileCounter(MemoProfileKind::REBUILD));
	for (;;) {
		// Only a changed input can alter an expression's normalized key. Parent links also cover passthrough ancestors.
		// Use the size of the invalidation journal to choose between queued members and a sequential scan.
		const bool dense = merge.versions.size() * 2 >= expressions.size();
		unordered_map<hash_t, vector<GroupExpressionId>> rebuilt;
		vector<pair<idx_t, hash_t>> changed_keys;
		std::priority_queue<idx_t, vector<idx_t>, std::greater<idx_t>> pending;
		auto stage_bucket = [&](hash_t hash, idx_t cursor) -> vector<GroupExpressionId> & {
			auto entry = rebuilt.try_emplace(hash);
			auto &bucket = entry.first->second;
			if (!entry.second) {
				return bucket;
			}
			auto original = index.find(hash);
			if (original == index.end()) {
				return bucket;
			}
			// A newly reached destination can contain unchanged collisions on either side of the cursor.
			for (auto member : original->second) {
				merge.Step();
				if (expressions[member.index]->duplicate.IsValid()) {
					continue;
				}
				if (member.index < cursor) {
					bucket.push_back(member);
				} else {
					pending.push(member.index);
				}
			}
			return bucket;
		};
		if (dense) {
			rebuilt.reserve(index.size());
			changed_keys.reserve(expressions.size());
		} else {
			rebuilt.reserve(merge.versions.size());
			// Seed every affected source bucket once. Compute its members' destinations only when visited.
			for (auto &entry : merge.versions) {
				merge.Step();
				const auto parent = entry.first;
				if (!merge.affected_parents[parent]) {
					continue;
				}
				D_ASSERT(groups[parent]->parent == GroupId(parent));
				for (auto id : groups[parent]->expressions) {
					merge.Step();
					auto &expression = *expressions[id.index];
					if (expression.snapshot) {
						stage_bucket(expression.indexed_hash, 0);
					}
				}
			}
			for (auto &entry : merge.duplicate_changes) {
				merge.Step();
				stage_bucket(expressions[entry.first.index]->indexed_hash, 0);
			}
		}
		bool restart = false;
		idx_t pos = 0;
		while (dense ? pos < expressions.size() : !pending.empty()) {
			merge.Step();
			const auto i = dense ? pos++ : pending.top();
			if (!dense) {
				pending.pop();
			}
			auto &expression = *expressions[i];
			if (dense && (!expression.snapshot || expression.duplicate.IsValid())) {
				continue;
			}
			auto id = GroupExpressionId(i);
			auto group = ResolveGroup(expression.group);
			auto hash = expression.indexed_hash;
			if (merge.affected_parents[group.index]) {
				hash = HashGroupExpression(expression, merge);
				if (dense && hash != expression.indexed_hash) {
					changed_keys.emplace_back(i, hash);
				}
			}
			auto &bucket = dense ? rebuilt[hash] : stage_bucket(hash, i);
			bool duplicate = false;
			idx_t comparisons = 0;
			for (auto &other : bucket) {
				if (check_interrupt && ++comparisons % 64 == 0) {
					check_interrupt();
				}
				auto &previous = *expressions[other.index];
				if (!GroupExpressionsEqual(expression, previous)) {
					continue;
				}
				if (ResolveGroup(previous.group) != group) {
					if (ContainsCircularDependencies(GroupExpressionId(i)) || ContainsCircularDependencies(other)) {
						// Equal normalized outputs are in each expression's original slot order.
						vector<idx_t> mapping;
						for (idx_t slot = 0; slot < expressions[i]->snapshot->GetOutputBindings().size(); slot++) {
							mapping.push_back(slot);
						}
						MergeGroupsWithOutputMapping(expressions[other.index]->group, expressions[i]->group,
						                             std::move(mapping), merge);
						restart = true;
						break;
					}
					merge.first_parent_member = DConstants::INVALID_INDEX;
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
					                             std::move(mapping), merge);
					// A previously visited parent can invalidate an entry already staged for publication.
					if (merge.first_parent_member <= i) {
						restart = true;
						break;
					}
					group = ResolveGroup(expression.group);
				}
				if (!HasSameOutputCoordinates(expression.group, previous.group)) {
					continue;
				}
				auto removed = id;
				if (groups[group.index]->representative == id) {
					removed = other;
					other = id;
				}
				auto &members = groups[group.index]->expressions;
				if (merge.members.find(group.index) == merge.members.end()) {
					// Retirement may precede the first merge of this group.
					vector<GroupExpressionId> original;
					original.reserve(members.size());
					for (auto current : members) {
						merge.Step();
						original.push_back(current);
					}
					merge.members.emplace(group.index, std::move(original));
				}
				auto member =
				    std::lower_bound(members.begin(), members.end(), removed,
				                     [](GroupExpressionId a, GroupExpressionId b) { return a.index < b.index; });
				D_ASSERT(member != members.end() && *member == removed);
				members.erase(member);
				merge.duplicate_changes.emplace_back(removed, expressions[removed.index]->duplicate);
				expressions[removed.index]->duplicate = other;
				normalization_version++;
				InvalidateLogicalProperties(group, merge);
				duplicate = true;
				break;
			}
			if (restart) {
				break;
			}
			if (!duplicate) {
				bucket.push_back(id);
			}
		}
		if (restart) {
			continue;
		}
		if (!dense) {
			PublishExpressionBuckets(rebuilt, merge);
			return;
		}
		if (check_interrupt) {
			check_interrupt();
		}
		for (auto &item : changed_keys) {
			expressions[item.first]->indexed_hash = item.second;
		}
		index.swap(rebuilt);
		return;
	}
}

void Memo::MergeGroups(GroupId left, GroupId right, vector<idx_t> mapping,
                       const std::function<void()> &check_interrupt) {
	PlanningCallbackProfiler<0> timer(ProfileCounter(MemoProfileKind::MERGE));
	MergeState merge(check_interrupt, groups.size());
	if (ResolveGroup(left) == ResolveGroup(right)) {
		MergeGroupsWithOutputMapping(left, right, std::move(mapping), merge);
		return;
	}
	auto old_epoch = binding_epoch;
	auto old_revision = logical_revision;
	try {
		MergeGroupsWithOutputMapping(left, right, std::move(mapping), merge);
		if (old_epoch == binding_epoch) {
			return;
		}
		ReindexParents(merge);
	} catch (...) {
		for (auto entry = merge.duplicate_changes.rbegin(); entry != merge.duplicate_changes.rend(); entry++) {
			expressions[entry->first.index]->duplicate = entry->second;
		}
		for (auto &entry : merge.representatives) {
			auto &group = *groups[entry.first];
			auto &saved = entry.second;
			group.logical_parents.swap(saved.parents);
			if (saved.absorbed) {
				group.parent = GroupId(entry.first);
				group.parent_slots.swap(saved.slots);
				group.parent_slots_identity = saved.identity;
			}
		}
		for (auto &entry : merge.members) {
			groups[entry.first]->expressions.swap(entry.second);
		}
		for (auto &entry : merge.versions) {
			groups[entry.first]->logical_properties_version = entry.second.properties;
			groups[entry.first]->logical_members_version = entry.second.members;
		}
		binding_epoch++;
		// Invalidate readers that observed a provisional merge.
		next_logical_properties_version++;
		logical_revision = old_revision;
		throw;
	}
	version++;
}

const vector<GroupExpressionId> &Memo::GetStatisticsSources() const {
	return statistics_sources;
}

idx_t Memo::GetStatisticsSourcesVersion() const {
	return statistics_sources_version;
}

void Memo::TruncateStatisticsSources(idx_t first_expression) {
	auto count = statistics_sources.size();
	while (!statistics_sources.empty() && statistics_sources.back().index >= first_expression) {
		statistics_sources.pop_back();
	}
	if (count != statistics_sources.size()) {
		statistics_sources_version++;
	}
}

idx_t Memo::GetRevision() const {
	return logical_revision;
}

idx_t Memo::AdvanceLogicalRevision() {
	logical_revision = ++next_logical_properties_version;
	return logical_revision;
}

idx_t Memo::GetLogicalPropertiesEpoch() const {
	return next_logical_properties_version;
}

GroupPropertyVersion Memo::GetLogicalPropertiesVersion(GroupId group) const {
	auto owner = ResolveGroup(group);
	return {groups[group.index]->logical_identity, groups[owner.index]->logical_properties_version};
}

GroupPropertyVersion Memo::GetLogicalMembersVersion(GroupId group) const {
	auto owner = ResolveGroup(group);
	return {groups[group.index]->logical_identity, groups[owner.index]->logical_members_version};
}

void Memo::InvalidateLogicalProperties(GroupId group, optional_ptr<MergeState> merge) {
	group = ResolveGroup(group);
	auto save_version = [&](GroupId current) {
		merge->Step();
		auto &original = *groups[current.index];
		merge->versions.try_emplace(current.index, MergeState::Versions {original.logical_properties_version,
		                                                                 original.logical_members_version});
	};
	if (merge) {
		save_version(group);
	}
	auto update_properties = [&](Group &entry, idx_t revision) {
		// Adding a member preserves the representative layout. A merge can remap any ancestor.
		if (!merge && entry.cache_epoch == entry.logical_properties_version) {
			entry.cache_epoch = revision;
		}
		entry.logical_properties_version = revision;
	};
	auto &root = *groups[group.index];
	if (root.logical_parents.empty()) {
		const auto revision = AdvanceLogicalRevision();
		root.logical_members_version = revision;
		update_properties(root, revision);
		return;
	}
	vector<GroupId> affected {group};
	vector<bool> visited(groups.size(), false);
	visited[group.index] = true;
	for (idx_t i = 0; i < affected.size(); i++) {
		for (auto parent : groups[affected[i].index]->logical_parents) {
			if (merge) {
				merge->Step();
			}
			auto owner = ResolveGroup(GroupId(parent));
			if (merge) {
				// Newly exposed dependencies may be absent from the current sparse queue.
				if (!merge->affected_parents[owner.index]) {
					merge->first_parent_member = 0;
					merge->affected_parents[owner.index] = true;
				}
				const auto &members = groups[owner.index]->expressions;
				if (!members.empty()) {
					merge->first_parent_member = MinValue(merge->first_parent_member, members.front().index);
				}
			}
			if (!visited[owner.index]) {
				if (merge) {
					save_version(owner);
				}
				visited[owner.index] = true;
				affected.push_back(owner);
			}
		}
	}
	const auto revision = AdvanceLogicalRevision();
	root.logical_members_version = revision;
	for (auto current : affected) {
		update_properties(*groups[current.index], revision);
	}
}

void Memo::RemoveLogicalParents(idx_t first_group) {
	for (idx_t i = first_group; i < groups.size(); i++) {
		for (auto expression : groups[i]->expressions) {
			if (expression.index >= expressions.size() || !expressions[expression.index]->snapshot) {
				continue;
			}
			for (auto child : expressions[expression.index]->children) {
				groups[ResolveGroup(child).index]->logical_parents.erase(i);
			}
		}
	}
}

optional<MemoInsertion> Memo::InsertPhysicalExpression(PhysicalExpressionDescriptor physical, vector<GroupId> children,
                                                       const std::function<bool()> &permit_insert) {
	GetOperatorSnapshot(physical.origin);
	if (!physical.implementation.IsValid()) {
		throw InternalException("Memo physical expression has no implementation template");
	}
	if (children.size() > maximum_nodes) {
		throw InvalidInputException("Memo physical child limit exceeded");
	}
	auto permit = [&]() {
		return !permit_insert || permit_insert();
	};
	if (!permit()) {
		return nullopt;
	}
	auto group = ResolveGroup(GetExpressionGroup(physical.origin));
	physical.memo_version = version;
	RequiredProperties properties;
	properties.order = physical.order;
	properties.Validate(LocalTopology());
	if (!physical.op) {
		throw InternalException("Memo physical expression has no operator definition");
	}
	physical.optimization_level = physical.op->Priority();
	if (physical.optimization_level > OptimizationLevel::HIGH) {
		throw InvalidInputException("Invalid physical optimization level");
	}
	if (physical.op->family != physical.implementation) {
		throw InternalException("Physical operator family differs from the implementation template");
	}
	if (!physical.op->AcceptsArity(children.size())) {
		throw InternalException("Invalid physical operator input arity");
	}
	if (physical.op->EnforcedOrder() && (!physical.enforcer || !(*physical.op->EnforcedOrder() == physical.order) ||
	                                     ResolveGroup(children.at(0)) != group)) {
		throw InternalException("Invalid physical order enforcement");
	}
	if (physical.op->RequiresOriginalInputs() && (physical.enforcer || children != GetChildGroups(physical.origin))) {
		throw InternalException("Physical implementation changed its original input slots");
	}
	if (physical.op->UnaryCoverage()) {
		const auto &path = *physical.op->UnaryCoverage();
		if (physical.enforcer || children.size() != 1 || path.empty() || path.front() != physical.origin) {
			throw InternalException("Invalid unary coverage root");
		}
		auto expected = group;
		unordered_set<idx_t> seen;
		for (auto step : path) {
			if (!permit()) {
				return nullopt;
			}
			GetOperatorSnapshot(step);
			const auto &inputs = GetChildGroups(step);
			if (inputs.size() != 1 || !HasSameOutputCoordinates(GetExpressionGroup(step), expected) ||
			    !seen.insert(ResolveGroup(expected).index).second) {
				throw InternalException("Invalid unary coverage path");
			}
			expected = inputs[0];
		}
		if (expected != children[0] || seen.count(ResolveGroup(expected).index)) {
			throw InternalException("Invalid unary coverage input");
		}
	}
	auto operator_hash = physical.op->HashValue();
	auto hash = CombineHash(Hash(physical.origin.index), operator_hash);
	hash = CombineHash(hash, Hash(physical.implementation_version));
	hash = CombineHash(hash, Hash(static_cast<uint8_t>(physical.optimization_level)));
	hash = CombineHash(hash, Hash(version));
	hash = CombineHash(hash, Hash(physical.enforcer));
	for (auto child : children) {
		if (!permit()) {
			return nullopt;
		}
		ResolveGroup(child);
		hash = CombineHash(hash, Hash(child.index));
	}
	for (auto &key : physical.order.keys) {
		if (!permit()) {
			return nullopt;
		}
		if (key.slot >= groups[group.index]->types.size()) {
			throw InvalidInputException("Memo physical order refers to an invalid output slot");
		}
		hash = CombineHash(hash, Hash(key.slot));
		hash = CombineHash(hash, Hash(static_cast<uint8_t>(key.direction)));
		hash = CombineHash(hash, Hash(static_cast<uint8_t>(key.null_order)));
		hash = CombineHash(hash, Hash(key.collation.c_str(), key.collation.size()));
	}
	if (!physical.order.keys.empty()) {
		hash = CombineHash(hash, Hash(static_cast<uint8_t>(physical.order.scope)));
	}
	auto found = physical_index.find(hash);
	if (found != physical_index.end()) {
		for (auto id : found->second) {
			if (!permit()) {
				return nullopt;
			}
			auto &expression = GetExpression(id);
			auto &other = *expression.physical;
			if (other.origin == physical.origin && other.implementation == physical.implementation &&
			    other.implementation_version == physical.implementation_version && other.memo_version == version &&
			    other.enforcer == physical.enforcer && other.optimization_level == physical.optimization_level &&
			    other.order == physical.order && expression.children == children &&
			    (other.op == physical.op || other.op->Matches(*physical.op))) {
				return MemoInsertion {group, id};
			}
		}
	}
	if (physical_expression_count >= maximum_nodes) {
		throw InvalidInputException("Memo physical expression limit exceeded");
	}
	if (!permit()) {
		return nullopt;
	}
	auto expression = make_uniq<GroupExpression>();
	expression->group = group;
	expression->physical = make_uniq<PhysicalExpressionDescriptor>(std::move(physical));
	expression->children = std::move(children);
	auto id = GroupExpressionId(expressions.size());
	if (expressions.size() == expressions.capacity()) {
		expressions.reserve(MaxValue<idx_t>(1, expressions.size() * 2));
	}
	auto &members = groups[group.index]->expressions;
	if (members.size() == members.capacity()) {
		members.reserve(MaxValue<idx_t>(1, members.size() * 2));
	}
	physical_index[hash].push_back(id);
	if (!expression->physical->enforcer) {
		auto &tail = expressions[expression->physical->origin.index]->implementation_link;
		if (tail.IsValid() && expressions[tail.index]->physical->memo_version == version) {
			auto &head = expressions[tail.index]->implementation_link;
			expression->implementation_link = head;
			head = id;
		} else {
			expression->implementation_link = id;
		}
		tail = id;
	}
	expressions.push_back(std::move(expression));
	members.push_back(id);
	physical_expression_count++;
	return MemoInsertion {group, id};
}

optional<GroupExpressionId> Memo::NextImplementation(GroupExpressionId origin, GroupExpressionId previous) const {
	const auto &logical = GetExpression(origin);
	if (!logical.snapshot) {
		throw InternalException("Memo implementation lookup requires a logical origin");
	}
	const auto tail = logical.implementation_link;
	if (!previous.IsValid()) {
		if (!tail.IsValid() || expressions[tail.index]->physical->memo_version != version) {
			return nullopt;
		}
		return expressions[tail.index]->implementation_link;
	}
	const auto &member = GetExpression(previous);
	if (!member.physical || member.physical->origin != origin || member.physical->enforcer ||
	    member.physical->memo_version != version) {
		throw InternalException("Invalid Memo implementation cursor");
	}
	if (previous == tail) {
		return nullopt;
	}
	return member.implementation_link;
}

optional<GroupExpressionId> Memo::NextGroupExpression(GroupId group, idx_t &position) const {
	const auto &members = groups[ResolveGroup(group).index]->expressions;
	while (position < members.size()) {
		auto id = members[position++];
		const auto &expression = GetExpression(id);
		if ((!expression.physical || expression.physical->memo_version == version) &&
		    !ContainsCircularDependencies(expression)) {
			return id;
		}
	}
	return nullopt;
}

optional<GroupExpressionId> Memo::NextLogicalGroupExpression(GroupId group, idx_t &position, SearchBudget &budget,
                                                             optional<SearchWork> work) const {
	const auto &owner = *groups[ResolveGroup(group).index];
	const auto &members = owner.expressions;
	// Before any logical insertion or merge, only the first member is logical.
	const auto end = owner.logical_members_version == owner.logical_identity ? 1 : members.size();
	while (position < end) {
		auto id = members[position];
		const auto &expression = *expressions[id.index];
		if (!work) {
			budget.RecordMandatoryWork();
		} else if (!budget.TryConsumeWork(expression.snapshot ? *work : SearchWork::CONTEXT)) {
			return nullopt;
		}
		position++;
		if (expression.snapshot && !ContainsCircularDependencies(expression)) {
			return id;
		}
	}
	return nullopt;
}

optional<GroupExpressionId> Memo::NextPhysicalGroupExpression(GroupId group, idx_t &position,
                                                              SearchBudget &budget) const {
	const auto &members = groups[ResolveGroup(group).index]->expressions;
	while (position < members.size()) {
		if (!budget.TryConsumeWork(SearchWork::CONTEXT)) {
			return nullopt;
		}
		auto id = members[position++];
		const auto &physical = expressions[id.index]->physical;
		if (physical && physical->memo_version == version) {
			return id;
		}
	}
	return nullopt;
}

vector<GroupExpressionId> Memo::GetGroupExpressions(GroupId group) const {
	group = ResolveGroup(group);
	vector<GroupExpressionId> result;
	idx_t position = 0;
	while (auto id = NextGroupExpression(group, position)) {
		result.push_back(*id);
	}
	return result;
}

vector<GroupExpressionId> Memo::GetLogicalGroupExpressions(GroupId group) const {
	auto result = GetGroupExpressions(group);
	result.erase(
	    std::remove_if(result.begin(), result.end(), [&](GroupExpressionId id) { return !IsLogicalExpression(id); }),
	    result.end());
	return result;
}

const Memo::GroupExpression &Memo::GetExpression(GroupExpressionId expression) const {
	if (!expression.IsValid() || expression.index >= expressions.size()) {
		throw InternalException("Expression ID does not belong to this Memo");
	}
	return *expressions[expression.index];
}

bool Memo::IsLogicalExpression(GroupExpressionId expression) const {
	return bool(GetExpression(expression).snapshot);
}

idx_t Memo::GetLogicalExpressionIdentity(GroupExpressionId expression) const {
	auto &entry = GetExpression(expression);
	if (!entry.snapshot) {
		throw InternalException("Physical Memo expression has no logical identity");
	}
	return entry.logical_identity;
}

bool Memo::IsCurrentLogicalExpression(GroupExpressionId expression, idx_t identity) const {
	if (!expression.IsValid() || expression.index >= expressions.size()) {
		return false;
	}
	auto &entry = *expressions[expression.index];
	return entry.snapshot && entry.logical_identity == identity && !entry.duplicate.IsValid() &&
	       !ContainsCircularDependencies(entry);
}

bool Memo::ContainsCircularDependencies(const GroupExpression &expression) const {
	if (!expression.snapshot) {
		return false;
	}
	auto owner = ResolveGroup(expression.group);
	for (auto child : expression.children) {
		if (ResolveGroup(child) == owner) {
			return true;
		}
	}
	return false;
}

bool Memo::ContainsCircularDependencies(GroupExpressionId expression) const {
	return ContainsCircularDependencies(GetExpression(expression));
}

const PhysicalExpressionDescriptor &Memo::GetPhysicalExpression(GroupExpressionId expression) const {
	auto &entry = GetExpression(expression);
	if (!entry.physical) {
		throw InternalException("Logical Memo expression has no physical descriptor");
	}
	if (entry.physical->memo_version != version) {
		throw InternalException("Stale physical Memo expression");
	}
	return *entry.physical;
}

const NativeOperatorSnapshot &Memo::GetOperatorSnapshot(GroupExpressionId expression) const {
	return *GetOperatorSnapshotOwner(expression);
}

const shared_ptr<const NativeOperatorSnapshot> &Memo::GetOperatorSnapshotOwner(GroupExpressionId expression) const {
	auto &entry = GetExpression(expression);
	if (!entry.snapshot) {
		throw InternalException("Physical Memo expression has no logical operator snapshot");
	}
	return entry.snapshot;
}

const vector<GroupId> &Memo::GetChildGroups(GroupExpressionId expression) const {
	return GetExpression(expression).children;
}

GroupId Memo::GetExpressionGroup(GroupExpressionId expression) const {
	return GetExpression(expression).group;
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
