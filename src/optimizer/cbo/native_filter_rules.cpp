#include "duckdb/optimizer/cbo/native_rules.hpp"
#include "duckdb/optimizer/cbo/native_rule_fragment.hpp"
#include "duckdb/optimizer/cbo/native_filter_properties.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/expression_barrier.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/optimizer/filter_pullup.hpp"
#include "duckdb/optimizer/filter_pushdown.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/column_lifetime_analyzer.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/logging/planning_callback_profiler.hpp"

namespace duckdb {
namespace {
bool SameFilterRegionScan(const LogicalGet &left, const LogicalGet &right) {
	return NativeScanFiltersEqual(left.table_filters, right.table_filters) &&
	       left.extra_info.file_filters == right.extra_info.file_filters &&
	       left.extra_info.total_files == right.extra_info.total_files &&
	       left.extra_info.filtered_files == right.extra_info.filtered_files;
}

bool MayChangeFilterRegion(const LogicalOperator &op, bool leaf, SearchBudget &budget) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_PROJECTION:
	case LogicalOperatorType::LOGICAL_ORDER_BY:
	case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
		return false;
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY: {
		// PushdownAggregate asks AggregateFilterExtractor for a predicate covering every aggregate.
		const auto &aggregate = op.Cast<LogicalAggregate>();
		if (!aggregate.groups.empty() || aggregate.grouping_sets.size() > 1) {
			return false;
		}
		for (auto &expr : aggregate.expressions) {
			if (!budget.TryConsumeWork(SearchWork::GENERATE) || !expr->Cast<BoundAggregateExpression>().GetFilter()) {
				return false;
			}
		}
		return !aggregate.expressions.empty();
	}
	case LogicalOperatorType::LOGICAL_GET: {
		const auto &get = op.Cast<LogicalGet>();
		// Existing scan filters alone stay in place. A complex callback can still change the scan.
		return !leaf || get.function.pushdown_complex_filter;
	}
	default:
		return true;
	}
}

bool IsRegionLegal(const MemoBinding &binding, NativeRuleContext &context, bool require_filter_rewrite = false) {
	vector<pair<reference<const MemoBinding>, idx_t>> pending {{binding, 0}};
	idx_t nodes = 0;
	bool may_rewrite = !require_filter_rewrite;
	while (!pending.empty()) {
		if (!context.budget.TryConsumeWork(SearchWork::GENERATE) || ++nodes > 64) {
			return false;
		}
		auto entry = pending.back();
		pending.pop_back();
		if (entry.second >= 48) {
			return false;
		}
		const auto &node = entry.first.get();
		if (!node.expression.IsValid()) {
			if (context.filter_properties && !context.filter_properties->IsRewriteSafe(node.group)) {
				return false;
			}
			// Opaque children may supply predicates through Memo properties.
			may_rewrite = true;
			continue;
		}
		auto &snapshot = context.memo.GetOperatorSnapshot(node.expression);
		if (!snapshot.IsLocalRewriteSafe([&]() { return context.budget.TryConsumeWork(SearchWork::GENERATE); })) {
			return false;
		}
		auto &op = snapshot.GetOperator();
		may_rewrite = may_rewrite || MayChangeFilterRegion(op, node.children.empty(), context.budget);
		for (auto &child : node.children) {
			pending.emplace_back(child, entry.second + 1);
		}
	}
	return may_rewrite;
}

struct ColumnLifetimeWorkStopped {};

struct ColumnLifetimeProjection {
	vector<vector<ProjectionIndex>> maps;
	bool project_none = false;
};

struct ColumnLifetimeVisit {
	ColumnLifetimeProjection original;
	vector<column_binding_set_t> unused;
	idx_t input = 0;
	idx_t position = 0;
	vector<reference<const Expression>> pending;
	bool references_started = false;
	idx_t child = 0;
	bool changed = false;
};

struct ColumnLifetimeBuild {
	vector<NativeCandidateInput> inputs;
	vector<vector<ColumnBinding>> bindings;
	vector<vector<LogicalType>> types;
	idx_t child = 0;
	idx_t verified = 0;
	idx_t remaps = 0;
	Memo::SlotMappingProgress walk;
	optional<MemoSlotMapping> opaque_slots;
};

struct ColumnLifetimeLayout {
	explicit ColumnLifetimeLayout(const MemoBinding &binding) : binding(binding) {
	}

	const MemoBinding &binding;
	optional_ptr<const LogicalOperator> op;
	vector<ColumnLifetimeLayout> children;
	optional_ptr<const vector<ColumnBinding>> original_outputs;
	optional<vector<ColumnBinding>> projected_outputs;
	//! Empty positions denote identity in the requested group's layout.
	vector<idx_t> positions;
	vector<idx_t> owner_slots;
	bool matches_group_layout = false;
	column_binding_map_t<ColumnBinding> replacements;
	ColumnLifetimeProjection projection;
	idx_t read_children = 0;
	unique_ptr<ColumnLifetimeVisit> visit;
	optional<bool> changed;
	idx_t references = 0;
	bool references_counted = false;
	unique_ptr<ColumnLifetimeBuild> build;
	CandidateExpressionId built;
	optional_ptr<const vector<LogicalType>> built_types;

	const vector<ColumnBinding> &Outputs() const {
		return projected_outputs ? *projected_outputs : *original_outputs;
	}

	idx_t Position(idx_t slot) const {
		return positions.empty() ? slot : positions[slot];
	}

	void RefreshOutputs() {
		// A changed descendant needs a new candidate path even if this node keeps the same output columns.
		matches_group_layout = false;
		switch (op->type) {
		case LogicalOperatorType::LOGICAL_FILTER:
			projected_outputs = projection.project_none
			                        ? vector<ColumnBinding>()
			                        : LogicalOperator::MapBindings(children[0].Outputs(), projection.maps[0]);
			break;
		case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
			projected_outputs = op->Cast<LogicalComparisonJoin>().GetColumnBindings(
			    children[0].Outputs(), children[1].Outputs(), projection.maps[0], projection.maps[1]);
			break;
		case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
			projected_outputs = children[0].Outputs();
			projected_outputs->insert(projected_outputs->end(), children[1].Outputs().begin(),
			                          children[1].Outputs().end());
			break;
		default:
			break;
		}
	}
};

class ColumnLifetimeBindingAnalysis {
public:
	ColumnLifetimeBindingAnalysis(const MemoBinding &binding, NativeRuleContext &context)
	    : memo(context.memo), budget(context.budget), client(context.optimizer.context), version(memo.GetVersion()),
	      revision(memo.GetRevision()), root(binding) {
	}

	void Generate(NativeCandidateEmitter &emit) {
		try {
			CheckCurrent();
			if (!read) {
				ReadLayout(root, 0);
				read = true;
			}
			if (!Visit(root)) {
				return;
			}
			if (!root.built.IsValid()) {
				Build(root);
				candidate.InheritRootPartitionEstimate(memo, root.binding.expression);
				output_mapping.resize(root.positions.size());
			}
			while (mapped < root.positions.size()) {
				Step();
				output_mapping[root.positions[mapped]] = mapped;
				mapped++;
			}
			CheckCurrent();
			emit.TryEmitPreparedPlan(candidate, output_mapping);
		} catch (const ColumnLifetimeWorkStopped &) {
		}
	}

private:
	const Memo &memo;
	SearchBudget &budget;
	ClientContext &client;
	const idx_t version;
	const idx_t revision;
	ColumnLifetimeLayout root;
	idx_t nodes = 0;
	bool read = false;
	column_binding_set_t required;
	NativeCandidatePlan candidate;
	vector<idx_t> output_mapping;
	idx_t mapped = 0;

	void CheckCurrent() {
		budget.CheckInterrupt();
		if (version != memo.GetVersion() || revision != memo.GetRevision()) {
			throw InternalException("Memo changed during column lifetime candidate construction");
		}
	}

	void Step() {
		if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
			throw ColumnLifetimeWorkStopped();
		}
	}

	void Build(ColumnLifetimeLayout &layout) {
		if (!layout.build) {
			Step();
			// A subtree skipped by the lifetime visitor can still need rebinding beneath a changed parent.
			if (!layout.replacements.empty() && !layout.references_counted) {
				LogicalOperatorVisitor::EnumerateExpressions(*layout.op, [&](const unique_ptr<Expression> *expression) {
					ExpressionIterator::VisitExpression<BoundColumnRefExpression>(
					    **expression, [&](const BoundColumnRefExpression &) { layout.references++; });
				});
			}
			layout.build = make_uniq<ColumnLifetimeBuild>();
			layout.build->bindings.resize(layout.children.size());
			layout.build->types.resize(layout.children.size());
		}
		auto &state = *layout.build;
		auto &source = memo.GetOperatorSnapshot(layout.binding.expression);
		for (auto &i = state.child; i < layout.children.size(); i++) {
			auto &child = layout.children[i];
			auto &expected = source.GetChildOutputTypes()[i];
			auto &bindings = state.bindings[i];
			auto &types = state.types[i];
			const bool reuse = child.children.empty() || child.matches_group_layout;
			auto owner =
			    child.op ? memo.GetExpressionGroup(child.binding.expression) : memo.ResolveGroup(child.binding.group);
			if (!child.op && !state.opaque_slots) {
				state.opaque_slots = memo.GetSlotMapping(
				    child.binding.group, owner, [&]() { Step(); }, state.walk);
			}
			const auto &owner_types =
			    child.op ? child.op->types
			             : memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(owner)).GetOperator().types;
			const auto &outputs = child.Outputs();
			if (owner_types.size() != expected.size() || (reuse && outputs.size() != owner_types.size())) {
				throw InternalException("Native column lifetime input layout arity changed");
			}
			for (auto &slot = state.verified; slot < expected.size(); slot++) {
				Step();
				auto owner_slot = child.owner_slots.empty() ? slot : child.owner_slots.at(slot);
				if (!child.op) {
					owner_slot = state.opaque_slots->GetTarget(slot);
				}
				if (!expected[slot].EqualsIncludingCollation(owner_types.at(owner_slot))) {
					throw InternalException("Native column lifetime child output type changed");
				}
				if (reuse) {
					bindings.push_back(outputs[slot]);
					types.push_back(owner_types[child.op ? slot : owner_slot]);
				}
			}
			if (reuse) {
				state.inputs.push_back(NativeCandidateInput::ExistingGroup(child.op ? owner : child.binding.group));
			} else {
				if (!child.built.IsValid()) {
					Build(child);
				}
				if (child.built_types->size() != outputs.size()) {
					throw InternalException("Native column lifetime input layout arity changed");
				}
				while (bindings.size() < outputs.size()) {
					Step();
					types.push_back(child.built_types->at(bindings.size()));
					bindings.push_back(outputs[bindings.size()]);
				}
				state.inputs.push_back(NativeCandidateInput::NewExpression(child.built));
			}
			state.verified = 0;
			state.opaque_slots = nullopt;
		}
		// Charge the references counted during analysis before mutating the private copy.
		while (!layout.replacements.empty() && state.remaps < layout.references) {
			Step();
			state.remaps++;
		}
		auto node = source.CopyOperatorWithoutChildren();
		CheckCurrent();
		if (!layout.replacements.empty()) {
			LogicalOperatorVisitor::EnumerateExpressions(*node, [&](unique_ptr<Expression> *expression) {
				ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
				    *expression, [&](BoundColumnRefExpression &column, unique_ptr<Expression> &slot) {
					    budget.CheckInterrupt();
					    auto found = layout.replacements.find(column.Binding());
					    if (!column.Depth() && found != layout.replacements.end() &&
					        found->second != column.Binding()) {
						    slot = column.WithBinding(found->second);
					    }
				    });
			});
		}
		if (node->type == LogicalOperatorType::LOGICAL_FILTER) {
			node->Cast<LogicalFilter>().project_none = layout.projection.project_none;
		}
		for (idx_t i = 0; i < layout.projection.maps.size(); i++) {
			*LogicalOperatorVisitor::GetProjectionMap(*node, i) = layout.projection.maps[i];
		}
		auto snapshot = NativeOperatorSnapshot::CaptureColumnLifetimeOperator(
		    std::move(node), layout.Outputs(), std::move(state.bindings), std::move(state.types));
		layout.built_types = snapshot->GetOperator().types;
		layout.built = candidate.AddExpression(std::move(snapshot), std::move(state.inputs));
		layout.build.reset();
	}

	// Only one node can be remapping its inputs after all its children have been read.
	struct ReadProgress {
		bool started = false;
		bool map_inputs = false;
		bool unchanged = true;
		idx_t child = 0;
		idx_t slot = 0;
		idx_t entry = 0;
		vector<ProjectionIndex> map;
		column_binding_map_t<vector<idx_t>> positions;
		column_binding_map_t<idx_t> used;
		vector<idx_t> owner_positions;
		idx_t indexed = 0;
		Memo::SlotMappingProgress walk;
	} reading;

	void ReadLayout(ColumnLifetimeLayout &layout, idx_t depth) {
		const auto &binding = layout.binding;
		if (!layout.original_outputs) {
			Step();
			if (binding.memo_version != version) {
				throw InternalException("Stale native column lifetime binding");
			}
			if (depth >= 64 || ++nodes > 64) {
				throw InvalidInputException("Native rule fragment node limit or depth limit exceeded");
			}
			if (!binding.expression.IsValid()) {
				layout.original_outputs = memo.GetOriginalOutputBindings(binding.group);
				layout.matches_group_layout = true;
				return;
			}
			if (memo.GetPartitionedSource(binding.expression).IsValid()) {
				throw ColumnLifetimeWorkStopped();
			}
			auto &snapshot = memo.GetOperatorSnapshot(binding.expression);
			layout.op = snapshot.GetOperator();
			layout.original_outputs = snapshot.GetOutputBindings();
			layout.children.reserve(binding.children.size());
			for (auto &child : binding.children) {
				layout.children.emplace_back(child);
			}
		}
		while (layout.read_children < layout.children.size()) {
			ReadLayout(layout.children[layout.read_children], depth + 1);
			layout.read_children++;
		}
		auto &snapshot = memo.GetOperatorSnapshot(binding.expression);
		auto &state = reading;
		auto type = layout.op->type;
		if (!state.started) {
			if (type == LogicalOperatorType::LOGICAL_FILTER) {
				auto &filter = layout.op->Cast<LogicalFilter>();
				layout.projection.project_none = filter.project_none;
				layout.projection.maps = {filter.projection_map};
			} else if (type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
				auto &join = layout.op->Cast<LogicalComparisonJoin>();
				layout.projection.maps = {join.left_projection_map, join.right_projection_map};
			}
			for (auto &child : layout.children) {
				state.map_inputs |= !child.matches_group_layout;
			}
			state.started = true;
		}
		if (state.map_inputs) {
			for (auto &i = state.child; i < layout.children.size(); i++) {
				auto &child = layout.children[i];
				auto &original = snapshot.GetChildOutputBindings()[i];
				for (auto &slot = state.slot; slot < original.size(); slot++) {
					Step();
					auto target = child.Outputs()[child.Position(slot)];
					state.unchanged = state.unchanged && original[slot] == target;
					auto inserted = layout.replacements.emplace(original[slot], target);
					if (!inserted.second && inserted.first->second != target) {
						throw InternalException("Ambiguous native column lifetime binding");
					}
				}
				if (!child.positions.empty() && !layout.projection.maps.empty() && !layout.projection.project_none) {
					auto &map = layout.projection.maps[i];
					auto count = map.empty() ? child.positions.size() : map.size();
					for (auto &entry = state.entry; entry < count; entry++) {
						Step();
						state.map.emplace_back(child.positions.at(map.empty() ? entry : map[entry].GetIndex()));
					}
					map.swap(state.map);
					state.map.clear();
					state.entry = 0;
				}
				state.slot = 0;
			}
			if (!layout.projected_outputs) {
				layout.RefreshOutputs();
			}
		}
		const auto &original_outputs = snapshot.GetOutputBindings();
		auto &owner_positions = state.owner_positions;
		const bool forwards = type == LogicalOperatorType::LOGICAL_FILTER ||
		                      type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
		                      type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT;
		if ((forwards && !state.unchanged) ||
		    (layout.projected_outputs && *layout.projected_outputs != original_outputs)) {
			auto &positions = state.positions;
			for (auto &i = state.indexed; i < layout.Outputs().size(); i++) {
				Step();
				positions[layout.Outputs()[i]].push_back(i);
			}
			auto &used = state.used;
			while (owner_positions.size() < original_outputs.size()) {
				auto original = original_outputs[owner_positions.size()];
				Step();
				auto found = layout.replacements.find(original);
				if (forwards && found != layout.replacements.end()) {
					original = found->second;
				}
				auto &occurrences = positions[original];
				const auto offset = used[original]++;
				if (offset >= occurrences.size()) {
					throw InternalException("Native column lifetime lost an output binding");
				}
				owner_positions.push_back(occurrences[offset]);
			}
		}
		auto owner = memo.GetExpressionGroup(binding.expression);
		if (binding.group == owner) {
			layout.positions = std::move(owner_positions);
			// A snapshot's output layout is the original layout of its owner.
			layout.matches_group_layout = !layout.projected_outputs;
		} else {
			auto mapping = memo.GetSlotMapping(
			    binding.group, owner, [&] { Step(); }, state.walk);
			for (idx_t i = 0; i < mapping.GetColumnCount(); i++) {
				auto slot = mapping.GetTarget(i);
				layout.owner_slots.push_back(slot);
				layout.positions.push_back(owner_positions.empty() ? slot : owner_positions[slot]);
			}
		}
		bool identity = true;
		for (idx_t i = 0; i < layout.positions.size(); i++) {
			if (layout.positions[i] != i) {
				identity = false;
				break;
			}
		}
		if (identity) {
			layout.positions.clear();
		}
		reading = ReadProgress();
	}

	void CollectReferences(ColumnLifetimeLayout &layout, ColumnLifetimeVisit &state) {
		if (!state.references_started) {
			LogicalOperatorVisitor::EnumerateExpressions(*layout.op, [&](const unique_ptr<Expression> *expression) {
				state.pending.emplace_back(**expression);
			});
			state.references_started = true;
		}
		while (!state.pending.empty()) {
			Step();
			const auto &value = state.pending.back().get();
			state.pending.pop_back();
			if (value.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
				layout.references++;
				auto &column = value.Cast<BoundColumnRefExpression>();
				auto found = layout.replacements.find(column.Binding());
				if (layout.op->type != LogicalOperatorType::LOGICAL_GET) {
					required.insert(!column.Depth() && found != layout.replacements.end() ? found->second
					                                                                      : column.Binding());
				}
			} else if (value.GetExpressionClass() == ExpressionClass::BOUND_REF) {
				throw InternalException("BoundReferenceExpression should not be used here yet!");
			}
			ExpressionIterator::EnumerateChildren(value,
			                                      [&](const Expression &child) { state.pending.emplace_back(child); });
		}
	}

	bool Visit(ColumnLifetimeLayout &layout) {
		if (!layout.op) {
			return false;
		}
		if (layout.changed) {
			return *layout.changed;
		}
		auto type = layout.op->type;
		auto &projection = layout.projection;
		if (!layout.visit) {
			Step();
			if (type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN &&
			    !ColumnLifetimeAnalyzer::CanProjectJoin(layout.op->Cast<LogicalComparisonJoin>(), client)) {
				layout.changed = false;
				return false;
			}
			layout.visit = make_uniq<ColumnLifetimeVisit>();
			layout.visit->original = projection;
			layout.visit->unused.resize(projection.maps.size());
		}
		auto &state = *layout.visit;
		auto checkpoint = [&]() {
			Step();
		};
		if (!state.references_started && !projection.project_none) {
			for (auto &i = state.input; i < state.unused.size(); i++) {
				ColumnLifetimeAnalyzer::ExtractUnusedColumnBindings(layout.children[i].Outputs(), required,
				                                                    state.unused[i], checkpoint, state.position);
				state.position = 0;
			}
			if (type == LogicalOperatorType::LOGICAL_FILTER && !layout.children[0].Outputs().empty() &&
			    state.unused[0].size() == layout.children[0].Outputs().size()) {
				projection.project_none = true;
			}
		}
		CollectReferences(layout, state);
		layout.references_counted = true;
		if (type == LogicalOperatorType::LOGICAL_GET) {
			layout.changed = false;
			layout.visit.reset();
			return false;
		}
		for (auto &i = state.child; i < layout.children.size(); i++) {
			state.changed |= Visit(layout.children[i]);
			if (projection.maps.empty()) {
				continue;
			}
			if (projection.project_none) {
				projection.maps[i].clear();
			} else {
				ColumnLifetimeAnalyzer::GenerateProjectionMap(layout.children[i].Outputs(), state.unused[i],
				                                              projection.maps[i], checkpoint, state.position);
				state.position = 0;
			}
		}
		layout.changed = state.changed || projection.maps != state.original.maps ||
		                 projection.project_none != state.original.project_none;
		if (*layout.changed) {
			layout.RefreshOutputs();
		}
		layout.visit.reset();
		return *layout.changed;
	}
};
} // namespace

void RegisterNativeFilterRules(NativeRuleRegistry &registry) {
	NativeRuleDefinition rule;
	rule.name = "native_relation_filter_pushdown";
	rule.dependency = NativeRuleDependency::BINDING_FILTER_PROPERTIES;
	rule.option = OptimizerType::FILTER_PUSHDOWN;
	rule.pattern = MemoPattern::CreateFilterLocalPattern();
	rule.filter_input_parent_type = LogicalOperatorType::LOGICAL_FILTER;
	rule.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		return IsRegionLegal(binding, context, true);
	};
	rule.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		PlanningCallbackProfiler<5> profile(context.optimizer.context, "relation_filter", "CBO callback");
		struct OriginalNode {
			optional_ptr<const LogicalOperator> source;
			LogicalOperatorType type;
			vector<uintptr_t> children;
			vector<reference<const Expression>> expressions;
			vector<unique_ptr<Expression>> remapped_expressions;
			optional<JoinType> join_type;
			bool frozen_expressions = false;
			bool seen = false;
		};
		// Like fragment boundaries, these identities are local to this rewrite.
		unordered_map<uintptr_t, OriginalNode> original_nodes;
		auto observe_copy = [&](const MemoBinding &input, const LogicalOperator &copy, bool unchanged_inputs) {
			auto &original = original_nodes[reinterpret_cast<uintptr_t>(&copy)];
			original.source = context.memo.GetOperatorSnapshot(input.expression).GetOperator();
			// These operators copy their entire scalar list verbatim unless the fragment rebinds inputs.
			original.frozen_expressions = unchanged_inputs && (copy.type == LogicalOperatorType::LOGICAL_PROJECTION ||
			                                                   copy.type == LogicalOperatorType::LOGICAL_FILTER);
		};
		auto fragment = NativeRuleFragment::CopyBinding(context.memo, binding, context.budget, context.optimizer.binder,
		                                                64, 64, true, false, observe_copy);
		profile.Mark(0);
		if (!fragment) {
			return;
		}
		bool removed_implied = false;
		auto &original_root = context.memo.GetOperatorSnapshot(binding.expression).GetOperator();
		if (original_root.type == LogicalOperatorType::LOGICAL_FILTER) {
			auto &copied_root = *fragment->GetPlan();
			D_ASSERT(copied_root.type == LogicalOperatorType::LOGICAL_FILTER);
			D_ASSERT(original_root.expressions.size() == copied_root.expressions.size());
			auto input = context.memo.GetChildGroups(binding.expression)[0];
			vector<unique_ptr<Expression>> retained;
			for (idx_t i = 0; i < original_root.expressions.size(); i++) {
				if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
					return;
				}
				auto &predicate = original_root.expressions[i];
				if (!predicate->CanThrow() && !predicate->IsVolatile() && !ExpressionBarrier::Contains(*predicate) &&
				    context.filter_properties->IsFilterImplied(input, *predicate)) {
					removed_implied = true;
				} else {
					retained.push_back(std::move(copied_root.expressions[i]));
				}
			}
			copied_root.expressions = std::move(retained);
		}
		const bool pull_up = !context.OptimizerDisabled(OptimizerType::FILTER_PULLUP);
		idx_t original_cross_products = 0;
		idx_t missing_leaves = 0;
		vector<reference<unique_ptr<LogicalOperator>>> pending {fragment->GetPlan()};
		while (!pending.empty()) {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				return;
			}
			auto &input = pending.back().get();
			auto &op = *input;
			pending.pop_back();
			original_cross_products += op.type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT;
			auto &original = original_nodes[reinterpret_cast<uintptr_t>(&op)];
			original.type = op.type;
			for (auto &child : op.children) {
				original.children.push_back(reinterpret_cast<uintptr_t>(child.get()));
				pending.emplace_back(child);
			}
			if (!removed_implied && !original.frozen_expressions) {
				vector<reference<const Expression>> frozen;
				if (original.source) {
					LogicalOperatorVisitor::EnumerateExpressions(
					    *original.source, [&](const unique_ptr<Expression> *value) { frozen.emplace_back(**value); });
				}
				LogicalOperatorVisitor::EnumerateExpressions(op, [&](const unique_ptr<Expression> *value) {
					const auto index = original.expressions.size();
					if (index < frozen.size() && frozen[index].get().Equals(**value)) {
						original.expressions.emplace_back(frozen[index].get());
					} else {
						original.remapped_expressions.push_back((*value)->Copy());
						original.expressions.emplace_back(*original.remapped_expressions.back());
					}
				});
			}
			if (op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
				original.join_type = op.Cast<LogicalComparisonJoin>().join_type;
			}
			if (!op.children.empty()) {
				continue;
			}
			missing_leaves++;
			if (op.type == LogicalOperatorType::LOGICAL_GET) {
				if (!original.source) {
					throw InternalException("Missing frozen source for a filter rewrite scan");
				}
				D_ASSERT(SameFilterRegionScan(op.Cast<LogicalGet>(), original.source->Cast<LogicalGet>()));
			}
			if (pull_up && op.type == LogicalOperatorType::LOGICAL_EXTENSION_OPERATOR) {
				auto group = fragment->GetInputGroup(op);
				if (group) {
					vector<unique_ptr<Expression>> constraints;
					auto bindings = input->GetColumnBindings();
					for (idx_t i = 0; i < bindings.size(); i++) {
						BoundColumnRefExpression column(input->types[i], bindings[i]);
						if (!context.filter_properties->CollectGuaranteedFilters(*group, column, constraints)) {
							return;
						}
					}
					FilterCombiner::DeduplicateFilters(constraints);
					if (!constraints.empty()) {
						auto filter = make_uniq<LogicalFilter>();
						filter->expressions = std::move(constraints);
						filter->children.push_back(std::move(input));
						filter->ResolveOperatorTypes();
						input = std::move(filter);
					}
				}
			}
		}
		profile.Mark(1);
		if (pull_up) {
			FilterPullup pullup(context.optimizer.context);
			fragment->GetPlan() = pullup.Rewrite(std::move(fragment->GetPlan()));
		}
		profile.Mark(2);
		context.budget.CheckInterrupt();
		FilterPushdown pushdown(context.optimizer, FilterPushdown::ProjectionMode::PRESERVE_COMPUTED_EXPRESSIONS);
		bool properties_complete = true;
		fragment->GetPlan() = pushdown.RewriteWithProperties(
		    std::move(fragment->GetPlan()),
		    [&](LogicalOperator &op, const BoundColumnRefExpression &column, vector<unique_ptr<Expression>> &filters) {
			    auto input = fragment->GetInputGroup(op);
			    if (!input || op.type != LogicalOperatorType::LOGICAL_EXTENSION_OPERATOR) {
				    return false;
			    }
			    properties_complete =
			        context.filter_properties->CollectGuaranteedFilters(*input, column, filters) && properties_complete;
			    return true;
		    },
		    [&](const LogicalOperator &op) -> optional<bool> {
			    auto input = fragment->GetInputGroup(op);
			    if (!input || op.type != LogicalOperatorType::LOGICAL_EXTENSION_OPERATOR) {
				    return nullopt;
			    }
			    return !context.filter_properties->IsRewriteSafe(*input);
		    });
		profile.Mark(3);
		if (!properties_complete || context.budget.IsExhausted()) {
			return;
		}
		bool changed = removed_implied;
		bool changed_scan = false;
		idx_t remaining_cross_products = 0;
		idx_t remaining_nodes = 0;
		struct RewriteNode {
			reference<unique_ptr<LogicalOperator>> slot;
			uintptr_t expected;
		};
		vector<RewriteNode> rewritten {{fragment->GetPlan(), 0}};
		while (!rewritten.empty()) {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				return;
			}
			auto entry = rewritten.back();
			rewritten.pop_back();
			auto &node = entry.slot.get();
			if (node->type == LogicalOperatorType::LOGICAL_FILTER && node->children.size() == 1 &&
			    node->children[0]->type == LogicalOperatorType::LOGICAL_EXTENSION_OPERATOR &&
			    !node->Cast<LogicalFilter>().HasProjectionMap()) {
				auto group = fragment->GetInputGroup(*node->children[0]);
				if (group) {
					vector<unique_ptr<Expression>> retained;
					for (auto &filter : node->expressions) {
						if (!context.filter_properties->IsFilterImplied(*group, *filter) &&
						    !context.filter_properties->HasAppliedOptionalFilter(*group, *filter)) {
							retained.push_back(std::move(filter));
						}
					}
					node->expressions = std::move(retained);
					if (node->expressions.empty()) {
						auto input = std::move(node->children[0]);
						node = std::move(input);
					}
				}
			}
			// Compare the parent's edge only after removing any temporary filter on that edge.
			auto &op = *node;
			const auto id = reinterpret_cast<uintptr_t>(&op);
			changed = changed || (entry.expected && entry.expected != id);
			remaining_cross_products += op.type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT;
			remaining_nodes++;
			auto found = original_nodes.find(id);
			optional_ptr<OriginalNode> original;
			if (found != original_nodes.end()) {
				original = found->second;
			}
			if (!original || original->type != op.type || original->children.size() != op.children.size()) {
				changed = true;
			} else if (original->frozen_expressions) {
				changed = changed || !Expression::ListEquals(original->source->expressions, op.expressions);
			} else {
				idx_t index = 0;
				LogicalOperatorVisitor::EnumerateExpressions(op, [&](const unique_ptr<Expression> *value) {
					changed = changed || index >= original->expressions.size() ||
					          !original->expressions[index].get().Equals(**value);
					index++;
				});
				changed = changed || index != original->expressions.size();
				if (original->join_type && op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
					changed = changed || *original->join_type != op.Cast<LogicalComparisonJoin>().join_type;
				}
			}
			try {
				if (!fragment->GetInputGroup(op) || op.type != LogicalOperatorType::LOGICAL_EXTENSION_OPERATOR) {
					NativeOperatorSnapshot::ValidateSupportedOperator(op);
				}
			} catch (NotImplementedException &) {
				return;
			}
			for (idx_t i = 0; i < op.children.size(); i++) {
				rewritten.push_back({op.children[i], changed ? 0 : original->children[i]});
			}
			if (!op.children.empty()) {
				continue;
			}
			if (!original || original->type != op.type || !original->children.empty() || original->seen) {
				return;
			}
			original->seen = true;
			missing_leaves--;
			if (op.type == LogicalOperatorType::LOGICAL_GET) {
				const bool scan_changed =
				    !SameFilterRegionScan(op.Cast<LogicalGet>(), original->source->Cast<LogicalGet>());
				changed_scan = changed_scan || scan_changed;
				changed = changed || scan_changed;
			}
		}
		context.budget.CheckInterrupt();
		profile.Mark(4);
		if (missing_leaves) {
			return;
		}
		changed =
		    changed || remaining_cross_products != original_cross_products || remaining_nodes != original_nodes.size();
		if (!changed ||
		    (fragment->GetPlan()->children.empty() && fragment->GetInputGroup(*fragment->GetPlan()) && !changed_scan)) {
			return;
		}
		fragment->GetPlan()->ResolveOperatorTypes();
		auto candidate = fragment->CreateCandidatePlan();
		if (candidate) {
			emit.EmitPlanCandidate(std::move(*candidate), fragment->GetOutputMapping());
		}
	};
	registry.RegisterRule(std::move(rule));

	NativeRuleDefinition columns;
	columns.name = "native_filter_output_columns";
	columns.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	columns.option = OptimizerType::COLUMN_LIFETIME;
	columns.pattern = MemoPattern::CreateColumnLifetimePattern();
	columns.root_types = {LogicalOperatorType::LOGICAL_PROJECTION, LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY};
	columns.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		return IsRegionLegal(binding, context);
	};
	columns.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		if (!Settings::Get<DebugVerificationProjectionSetting>(context.optimizer.context)) {
			ColumnLifetimeBindingAnalysis analysis(binding, context);
			analysis.Generate(emit);
			if (context.budget.IsExhausted()) {
				auto saved = make_shared_ptr<ColumnLifetimeBindingAnalysis>(std::move(analysis));
				emit.Suspend([saved](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &out) {
					saved->Generate(out);
				});
			}
			return;
		}
		auto fragment = NativeRuleFragment::CopyBinding(context.memo, binding, context.budget, context.optimizer.binder,
		                                                64, 64, true);
		if (!fragment) {
			return;
		}
		// Projection verification inserts synthetic nodes and rebinds their callers.
		vector<pair<reference<LogicalFilter>, bool>> filters;
		vector<pair<reference<vector<ProjectionIndex>>, vector<ProjectionIndex>>> maps;
		vector<reference<LogicalOperator>> pending {*fragment->GetPlan()};
		while (!pending.empty()) {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				return;
			}
			auto &op = pending.back().get();
			pending.pop_back();
			if (op.type == LogicalOperatorType::LOGICAL_FILTER) {
				auto &filter = op.Cast<LogicalFilter>();
				filters.emplace_back(filter, filter.project_none);
			}
			for (idx_t i = 0; i < op.children.size(); i++) {
				auto projection = LogicalOperatorVisitor::GetProjectionMap(op, i);
				if (projection) {
					maps.emplace_back(*projection, *projection);
				}
				pending.emplace_back(*op.children[i]);
			}
		}
		ColumnLifetimeAnalyzer analyzer(context.optimizer, *fragment->GetPlan(), true, true);
		analyzer.VisitOperator(*fragment->GetPlan());
		context.budget.CheckInterrupt();
		bool changed = false;
		for (auto &filter : filters) {
			changed = changed || filter.first.get().project_none != filter.second;
		}
		for (auto &map : maps) {
			changed = changed || map.first.get() != map.second;
		}
		if (!changed) {
			return;
		}
		fragment->GetPlan()->ResolveOperatorTypes();
		auto candidate = fragment->CreateCandidatePlan();
		if (candidate) {
			emit.EmitPlanCandidate(std::move(*candidate), fragment->GetOutputMapping());
		}
	};
	registry.RegisterRule(std::move(columns));
}
} // namespace duckdb
