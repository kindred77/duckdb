#include "duckdb/optimizer/cbo/native_rules.hpp"
#include "duckdb/optimizer/cbo/native_rule_fragment.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/join_order/query_graph_manager.hpp"
#include "duckdb/optimizer/join_order/query_graph.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics_extractor.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"

namespace duckdb {
namespace {
struct NativeJoinBudgetExhausted {};

bool IsFullJoinMap(const vector<ProjectionIndex> &map, idx_t width) {
	if (map.empty()) {
		return true;
	}
	if (map.size() != width) {
		return false;
	}
	vector<bool> seen(width, false);
	for (auto slot : map) {
		if (slot.GetIndex() >= width || seen[slot.GetIndex()]) {
			return false;
		}
		seen[slot.GetIndex()] = true;
	}
	return true;
}

class NativeJoinEnumeration {
public:
	NativeJoinEnumeration(const MemoBinding &binding_p, NativeRuleContext &context_p, NativeCandidateEmitter &emit_p)
	    : binding(binding_p), context(context_p), emit(emit_p), graph(context.optimizer.context),
	      extractor(context.optimizer.context) {
	}

	void GenerateAlternatives() {
		try {
			GenerateAlternativesInternal();
		} catch (const NativeJoinBudgetExhausted &) {
		}
	}

private:
	void GenerateAlternativesInternal() {
		auto fragment =
		    NativeRuleFragment::CopyBinding(context.memo, binding, context.budget, context.optimizer.binder);
		if (!fragment || !IsSupportedJoinRegion(*fragment->GetPlan()) ||
		    !graph.BuildForEnumeration(extractor, *fragment->GetPlan())) {
			return;
		}
		auto count = graph.relation_manager.NumRelations();
		if (count < 2 || count > 8) {
			return;
		}
		leaves.resize(count);
		CollectLeaves(*fragment, *fragment->GetPlan());
		const auto &original = fragment->GetOutputBindings();
		for (idx_t i = 0; i < original.size(); i++) {
			ConsumeWork();
			if (!original_positions.emplace(original[i], i).second) {
				return;
			}
		}
		for (auto &op : graph.GetJoinOperators()) {
			if (op->type != JoinOrderOperatorType::INNER || JoinOrderConflictDetector::MustApplyAsOperator(*op)) {
				return;
			}
			for (auto &condition : op->conditions) {
				if (!TryConsumeWork()) {
					return;
				}
				auto left = GetExpressionRelationMask(condition.GetLHS());
				auto right = GetExpressionRelationMask(condition.GetRHS());
				if (!left || !right || (left & right)) {
					return;
				}
				auto copy = condition.Copy();
				if (left > right) {
					std::swap(left, right);
					copy.Swap();
				}
				predicates.push_back({std::move(copy), left, right});
			}
		}
		std::stable_sort(predicates.begin(), predicates.end(), [this](const Predicate &a, const Predicate &b) {
			ConsumeWork();
			if (a.left != b.left) {
				return a.left < b.left;
			}
			if (a.right != b.right) {
				return a.right < b.right;
			}
			auto ah = a.condition.GetLHS().Hash();
			auto bh = b.condition.GetLHS().Hash();
			return ah != bh ? ah < bh : a.condition.GetRHS().Hash() < b.condition.GetRHS().Hash();
		});
		auto full = (idx_t(1) << count) - 1;
		vector<vector<idx_t>> subsets(full + 1);
		for (idx_t r = 0; r < count; r++) {
			auto mask = idx_t(1) << r;
			subsets[mask].push_back(shapes.size());
			shapes.push_back({mask, optional_idx(), optional_idx(), {}});
		}
		for (idx_t mask = 1; mask <= full; mask++) {
			if (!(mask & (mask - 1))) {
				continue;
			}
			for (idx_t left = (mask - 1) & mask; left; left = (left - 1) & mask) {
				if (!TryConsumeWork()) {
					return;
				}
				auto right = mask ^ left;
				if (subsets[left].empty() || subsets[right].empty() || !IsValidJoinSplit(left, right)) {
					continue;
				}
				vector<idx_t> at_node;
				bool has_comparison = false;
				for (idx_t p = 0; p < predicates.size(); p++) {
					if (!TryConsumeWork()) {
						return;
					}
					auto &predicate = predicates[p];
					auto total = predicate.left | predicate.right;
					if ((total & mask) == total && (total & left) && (total & right)) {
						at_node.push_back(p);
						has_comparison |=
						    CanOrientPredicate(predicate, left, right) || CanOrientPredicate(predicate, right, left);
					}
				}
				if (!has_comparison) {
					continue;
				}
				const auto split = split_predicates.size();
				split_predicates.push_back(std::move(at_node));
				for (auto l : subsets[left]) {
					for (auto r : subsets[right]) {
						if (!TryConsumeWork()) {
							return;
						}
						auto recipe = shapes.size();
						shapes.push_back({mask, l, r, split});
						if (mask == full) {
							if (!EmitRecipe(recipe)) {
								return;
							}
							shapes.pop_back();
						} else {
							subsets[mask].push_back(recipe);
						}
					}
				}
			}
		}
	}

	bool EmitRecipe(idx_t recipe) {
		ConsumeWork();
		NativeCandidatePlan plan;
		BuildJoinPlan(recipe, plan);
		plan.InheritRootPartitionEstimate(context.memo, binding.expression);
		const auto &actual = plan.GetRootOutputBindings();
		vector<idx_t> mapping;
		mapping.reserve(actual.size());
		for (auto column : actual) {
			ConsumeWork();
			auto found = original_positions.find(column);
			if (found == original_positions.end()) {
				throw InternalException("Native join candidate introduced an output binding");
			}
			mapping.push_back(found->second);
		}
		return emit.EmitPlanCandidate(std::move(plan), std::move(mapping));
	}

private:
	struct Predicate {
		JoinCondition condition;
		idx_t left;
		idx_t right;
	};
	struct Shape {
		idx_t mask;
		optional_idx left;
		optional_idx right;
		idx_t split;
	};
	struct Leaf {
		GroupId group;
		vector<ColumnBinding> bindings;
		vector<LogicalType> types;
	};
	struct Input {
		NativeCandidateInput input;
		const vector<ColumnBinding> &bindings;
		const vector<LogicalType> &types;
	};
	bool TryConsumeWork() {
		return context.budget.TryConsumeWork(SearchWork::GENERATE);
	}
	void ConsumeWork() {
		if (!TryConsumeWork()) {
			throw NativeJoinBudgetExhausted();
		}
	}
	bool IsSupportedJoinRegion(LogicalOperator &op) {
		if (!TryConsumeWork() || op.HasSideEffects() || op.HasVolatileExpressions()) {
			return false;
		}
		if (op.type == LogicalOperatorType::LOGICAL_GET) {
			return op.children.empty();
		}
		if (op.type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN || op.children.size() != 2) {
			return false;
		}
		auto &join = op.Cast<LogicalComparisonJoin>();
		if (join.join_type != JoinType::INNER || join.HasArbitraryConditions() || join.conditions.empty() ||
		    join.mark_index.IsValid() || !join.mark_types.empty() || !join.duplicate_eliminated_columns.empty() ||
		    join.delim_flipped || !join.expressions.empty() ||
		    !IsFullJoinMap(join.left_projection_map, join.children[0]->types.size()) ||
		    !IsFullJoinMap(join.right_projection_map, join.children[1]->types.size())) {
			return false;
		}
		for (auto &condition : join.conditions) {
			if (!TryConsumeWork() || condition.GetLHS().CanThrow() || condition.GetRHS().CanThrow()) {
				return false;
			}
		}
		return IsSupportedJoinRegion(*op.children[0]) && IsSupportedJoinRegion(*op.children[1]);
	}
	idx_t GetExpressionRelationMask(const Expression &expr) {
		unordered_set<RelationIndex> bindings;
		if (!graph.relation_manager.ExtractBindings(expr, bindings)) {
			return 0;
		}
		idx_t result = 0;
		for (auto relation : bindings) {
			result |= idx_t(1) << relation.index;
		}
		return result;
	}
	JoinRelationSet &GetRelationSet(idx_t mask) {
		unordered_set<RelationIndex> relations;
		for (idx_t r = 0; r < graph.relation_manager.NumRelations(); r++) {
			if (mask & (idx_t(1) << r)) {
				relations.insert(RelationIndex(r));
			}
		}
		return graph.set_manager.GetJoinRelation(relations);
	}
	bool IsValidJoinSplit(idx_t left, idx_t right) {
		auto &l = GetRelationSet(left);
		auto &r = GetRelationSet(right);
		for (auto connection : graph.GetQueryGraphEdges().GetConnections(l, r)) {
			if (graph.IsConnectionApplicable(connection, l, r) &&
			    graph.IsJoinOrderCandidate(connection.get().join_operator, connection.get().generated_cross_product, l,
			                               r)) {
				return true;
			}
		}
		return false;
	}
	static bool CanOrientPredicate(const Predicate &p, idx_t left, idx_t right) {
		return (p.left & left) == p.left && (p.right & right) == p.right;
	}
	void CollectLeaves(const NativeRuleFragment &fragment, LogicalOperator &node) {
		ConsumeWork();
		if (node.type == LogicalOperatorType::LOGICAL_GET) {
			auto index = graph.relation_manager.relation_mapping.at(node.Cast<LogicalGet>().table_index).index;
			auto group = fragment.GetInputGroup(node);
			if (!group || leaves.at(index).group.IsValid()) {
				throw InternalException("Native join fragment requires distinct frozen source relations");
			}
			leaves[index] = {*group, node.GetColumnBindings(), node.types};
			return;
		}
		for (auto &child : node.children) {
			CollectLeaves(fragment, *child);
		}
	}
	Input BuildJoinPlan(idx_t recipe, NativeCandidatePlan &plan) {
		ConsumeWork();
		auto &shape = shapes[recipe];
		if (!shape.left.IsValid()) {
			// Singleton shapes were inserted in graph relation order.
			const auto &leaf = leaves.at(recipe);
			return {NativeCandidateInput::ExistingGroup(leaf.group), leaf.bindings, leaf.types};
		}
		auto left_mask = shapes[shape.left.GetIndex()].mask;
		auto right_mask = shapes[shape.right.GetIndex()].mask;
		auto join = make_uniq<LogicalComparisonJoin>(JoinType::INNER);
		auto left = BuildJoinPlan(shape.left.GetIndex(), plan);
		auto right = BuildJoinPlan(shape.right.GetIndex(), plan);
		vector<unique_ptr<Expression>> residuals;
		for (auto p : split_predicates[shape.split]) {
			ConsumeWork();
			auto &predicate = predicates[p];
			if (CanOrientPredicate(predicate, left_mask, right_mask)) {
				join->conditions.push_back(predicate.condition.Copy());
			} else if (CanOrientPredicate(predicate, right_mask, left_mask)) {
				auto condition = predicate.condition.Copy();
				condition.Swap();
				join->conditions.push_back(std::move(condition));
			} else {
				auto &condition = predicate.condition;
				residuals.push_back(BoundComparisonExpression::Create(
				    condition.GetComparisonType(), condition.GetLHS().Copy(), condition.GetRHS().Copy()));
			}
		}
		vector<vector<ColumnBinding>> bindings;
		vector<vector<LogicalType>> types;
		for (auto &child : {left, right}) {
			for (idx_t i = 0; i < child.bindings.size(); i++) {
				ConsumeWork();
			}
			bindings.push_back(child.bindings);
			types.push_back(child.types);
		}
		auto outputs = join->GetColumnBindings(left.bindings, right.bindings);
		auto snapshot = NativeOperatorSnapshot::CaptureColumnLifetimeOperator(std::move(join), std::move(outputs),
		                                                                      std::move(bindings), std::move(types));
		auto id = plan.AddExpression(std::move(snapshot), {left.input, right.input});
		if (!residuals.empty()) {
			ConsumeWork();
			auto filter = make_uniq<LogicalFilter>();
			filter->expressions = std::move(residuals);
			const auto &source = plan.GetRootSnapshot();
			auto residual = NativeOperatorSnapshot::CaptureColumnLifetimeOperator(
			    std::move(filter), source.GetOutputBindings(), {source.GetOutputBindings()},
			    {source.GetOperator().types});
			id = plan.AddExpression(std::move(residual), {NativeCandidateInput::NewExpression(id)});
		}
		const auto &root = plan.GetRootSnapshot();
		return {NativeCandidateInput::NewExpression(id), root.GetOutputBindings(), root.GetOperator().types};
	}

private:
	const MemoBinding &binding;
	NativeRuleContext &context;
	NativeCandidateEmitter &emit;
	QueryGraphManager graph;
	RelationStatsExtractor extractor;
	vector<Predicate> predicates;
	vector<Shape> shapes;
	vector<vector<idx_t>> split_predicates;
	vector<Leaf> leaves;
	column_binding_map_t<idx_t> original_positions;
};
} // namespace

void RegisterNativeJoinRules(NativeRuleRegistry &registry) {
	NativeRuleDefinition rule;
	rule.name = "native_join_graph_alternatives";
	rule.option = OptimizerType::JOIN_ORDER;
	rule.binding_limit = 32;
	rule.work_limit = 65536;
	rule.remaining_work_divisor = 4;
	rule.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	rule.pattern = MemoPattern::CreateJoinRegionPattern();
	rule.root_predicate = [](const LogicalOperator &op) {
		return op.Cast<LogicalComparisonJoin>().join_type == JoinType::INNER;
	};
	rule.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		idx_t leaves = 0;
		vector<reference<const MemoBinding>> pending {binding};
		while (!pending.empty()) {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				return false;
			}
			auto &current = pending.back().get();
			pending.pop_back();
			if (current.children.empty()) {
				if (++leaves > 8) {
					return false;
				}
			}
			for (auto &child : current.children) {
				pending.push_back(child);
			}
		}
		return leaves >= 2;
	};
	rule.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		NativeJoinEnumeration enumeration(binding, context, emit);
		enumeration.GenerateAlternatives();
	};
	registry.RegisterRule(std::move(rule));
}

} // namespace duckdb
