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
				for (auto l : subsets[left]) {
					for (auto r : subsets[right]) {
						if (!TryConsumeWork()) {
							return;
						}
						auto recipe = shapes.size();
						shapes.push_back({mask, l, r, at_node});
						if (mask == full) {
							if (!EmitRecipe(recipe, count)) {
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

	bool EmitRecipe(idx_t recipe, idx_t count) {
		if (!TryConsumeWork()) {
			return false;
		}
		auto candidate =
		    NativeRuleFragment::CopyBinding(context.memo, binding, context.budget, context.optimizer.binder);
		if (!candidate) {
			return false;
		}
		auto original = candidate->GetOutputBindings();
		vector<unique_ptr<LogicalOperator>> leaves(count);
		CollectLeaves(std::move(candidate->GetPlan()), leaves);
		candidate->GetPlan() = BuildJoinPlan(recipe, leaves);
		auto actual = candidate->GetPlan()->GetColumnBindings();
		column_binding_map_t<idx_t> original_positions;
		for (idx_t i = 0; i < original.size(); i++) {
			ConsumeWork();
			if (!original_positions.emplace(original[i], i).second) {
				return false;
			}
		}
		vector<idx_t> mapping;
		for (auto column : actual) {
			ConsumeWork();
			auto found = original_positions.find(column);
			if (found == original_positions.end()) {
				throw InternalException("Native join candidate introduced an output binding");
			}
			mapping.push_back(found->second);
		}
		auto plan = candidate->CreateCandidatePlan();
		return plan && emit.EmitPlanCandidate(std::move(*plan), std::move(mapping));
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
		vector<idx_t> predicates;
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
	void CollectLeaves(unique_ptr<LogicalOperator> node, vector<unique_ptr<LogicalOperator>> &leaves) {
		ConsumeWork();
		if (node->type == LogicalOperatorType::LOGICAL_GET) {
			auto index = graph.relation_manager.relation_mapping.at(node->Cast<LogicalGet>().table_index).index;
			if (leaves[index]) {
				throw InternalException("Native join fragment repeats a source relation");
			}
			leaves[index] = std::move(node);
			return;
		}
		for (auto &child : node->children) {
			CollectLeaves(std::move(child), leaves);
		}
	}
	unique_ptr<LogicalOperator> BuildJoinPlan(idx_t recipe, vector<unique_ptr<LogicalOperator>> &leaves) {
		ConsumeWork();
		auto &shape = shapes[recipe];
		if (!shape.left.IsValid()) {
			for (idx_t r = 0; r < leaves.size(); r++) {
				if (shape.mask == (idx_t(1) << r)) {
					return std::move(leaves[r]);
				}
			}
			throw InternalException("Native join recipe has no leaf relation");
		}
		auto left_mask = shapes[shape.left.GetIndex()].mask;
		auto right_mask = shapes[shape.right.GetIndex()].mask;
		auto join = make_uniq<LogicalComparisonJoin>(JoinType::INNER);
		join->children.push_back(BuildJoinPlan(shape.left.GetIndex(), leaves));
		join->children.push_back(BuildJoinPlan(shape.right.GetIndex(), leaves));
		vector<unique_ptr<Expression>> residuals;
		for (auto p : shape.predicates) {
			ConsumeWork();
			auto &predicate = predicates[p];
			auto condition = predicate.condition.Copy();
			if (CanOrientPredicate(predicate, left_mask, right_mask)) {
				join->conditions.push_back(std::move(condition));
			} else if (CanOrientPredicate(predicate, right_mask, left_mask)) {
				condition.Swap();
				join->conditions.push_back(std::move(condition));
			} else {
				residuals.push_back(BoundComparisonExpression::Create(
				    condition.GetComparisonType(), condition.GetLHS().Copy(), condition.GetRHS().Copy()));
			}
		}
		join->ResolveOperatorTypes();
		if (residuals.empty()) {
			return std::move(join);
		}
		auto filter = make_uniq<LogicalFilter>();
		filter->expressions = std::move(residuals);
		filter->children.push_back(std::move(join));
		filter->ResolveOperatorTypes();
		return std::move(filter);
	}

private:
	const MemoBinding &binding;
	NativeRuleContext &context;
	NativeCandidateEmitter &emit;
	QueryGraphManager graph;
	RelationStatsExtractor extractor;
	vector<Predicate> predicates;
	vector<Shape> shapes;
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
	rule.promise = [](GroupExpressionId expression, NativeRuleContext &context) {
		return context.memo.GetOperatorSnapshot(expression).GetOperator().Cast<LogicalComparisonJoin>().join_type ==
		       JoinType::INNER;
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
