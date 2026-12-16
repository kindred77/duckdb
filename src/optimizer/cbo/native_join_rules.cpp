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
	explicit NativeJoinEnumeration(NativeRuleContext &context)
	    : memo(context.memo), budget(context.budget), graph(context.optimizer.context),
	      extractor(context.optimizer.context) {
	}

	static void Generate(const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit,
	                     shared_ptr<NativeJoinEnumeration> state = nullptr) {
		try {
			if (!state) {
				state = make_shared_ptr<NativeJoinEnumeration>(context);
				if (!state->Prepare(binding, context.optimizer.binder)) {
					return;
				}
			}
			state->Enumerate(emit);
		} catch (const NativeJoinBudgetExhausted &) {
			if (emit.CanResumeBatch() && state->prepared) {
				emit.Suspend([state](const MemoBinding &next, NativeRuleContext &ctx, NativeCandidateEmitter &out) {
					Generate(next, ctx, out, state);
				});
			}
		}
	}

private:
	bool Prepare(const MemoBinding &binding, Binder &binder) {
		source = binding.expression;
		auto copy = NativeRuleFragment::CopyBinding(memo, binding, budget, binder);
		if (!copy) {
			return false;
		}
		// Graph relations borrow from this fragment across scheduler slices.
		fragment = make_uniq<NativeRuleFragment>(std::move(*copy));
		if (!IsSupportedJoinRegion(*fragment->GetPlan()) ||
		    !graph.BuildForEnumeration(extractor, *fragment->GetPlan())) {
			return false;
		}
		auto count = graph.relation_manager.NumRelations();
		if (count < 2 || count > 8) {
			return false;
		}
		leaves.resize(count);
		CollectLeaves(*fragment, *fragment->GetPlan());
		const auto &original = fragment->GetOutputBindings();
		for (idx_t i = 0; i < original.size(); i++) {
			ConsumeWork();
			if (!original_positions.emplace(original[i], i).second) {
				return false;
			}
		}
		for (auto &op : graph.GetJoinOperators()) {
			if (op->type != JoinOrderOperatorType::INNER || JoinOrderConflictDetector::MustApplyAsOperator(*op)) {
				return false;
			}
			for (auto &condition : op->conditions) {
				if (!TryConsumeWork()) {
					return false;
				}
				auto left = GetExpressionRelationMask(condition.GetLHS());
				auto right = GetExpressionRelationMask(condition.GetRHS());
				if (!left || !right || (left & right)) {
					return false;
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
		full = (idx_t(1) << count) - 1;
		subsets.resize(full + 1);
		frames.resize(count);
		for (idx_t r = 0; r < count; r++) {
			auto singleton = idx_t(1) << r;
			subsets[singleton].push_back(shapes.size());
			shapes.push_back({singleton, optional_idx(), optional_idx(), {}});
		}
		prepared = true;
		return true;
	}

	void Enumerate(NativeCandidateEmitter &emit) {
		for (; mask <= full; mask++) {
			if (!split_left) {
				split_left = (mask - 1) & mask;
			}
			for (; split_left; split_left = (split_left - 1) & mask) {
				const auto right = mask ^ split_left;
				if (!split_started) {
					ConsumeWork();
					if (subsets[split_left].empty() || subsets[right].empty() || !IsValidJoinSplit(split_left, right)) {
						continue;
					}
					split_started = true;
				}
				if (!split.IsValid()) {
					for (; predicate_index < predicates.size(); predicate_index++) {
						ConsumeWork();
						auto &predicate = predicates[predicate_index];
						auto total = predicate.left | predicate.right;
						if ((total & mask) == total && (total & split_left) && (total & right)) {
							at_node.push_back(predicate_index);
							has_comparison |= CanOrientPredicate(predicate, split_left, right) ||
							                  CanOrientPredicate(predicate, right, split_left);
						}
					}
					if (!has_comparison) {
						FinishSplit();
						continue;
					}
					split = split_predicates.size();
					split_predicates.push_back(std::move(at_node));
				}
				for (; left_index < subsets[split_left].size(); left_index++) {
					for (; right_index < subsets[right].size(); right_index++) {
						if (!pending_root) {
							ConsumeWork();
							shapes.push_back(
							    {mask, subsets[split_left][left_index], subsets[right][right_index], split.GetIndex()});
							if (mask != full) {
								subsets[mask].push_back(shapes.size() - 1);
								continue;
							}
							pending_root = true;
						}
						EmitRecipe(emit);
						shapes.pop_back();
						pending_root = false;
					}
					right_index = 0;
				}
				FinishSplit();
			}
		}
	}

	void FinishSplit() {
		split_started = false;
		split = optional_idx();
		predicate_index = left_index = 0;
		has_comparison = false;
		at_node.clear();
	}

	void EmitRecipe(NativeCandidateEmitter &emit) {
		if (!plan) {
			ConsumeWork();
			plan.emplace();
		}
		if (!built) {
			BuildJoinPlan(shapes.size() - 1, 0);
			plan->InheritRootPartitionEstimate(memo, source);
			mapping.reserve(plan->GetRootOutputBindings().size());
			built = true;
		}
		const auto &actual = plan->GetRootOutputBindings();
		while (mapping.size() < actual.size()) {
			ConsumeWork();
			auto found = original_positions.find(actual[mapping.size()]);
			if (found == original_positions.end()) {
				throw InternalException("Native join candidate introduced an output binding");
			}
			mapping.push_back(found->second);
		}
		if (!emit.TryEmitPreparedPlan(*plan, mapping)) {
			throw NativeJoinBudgetExhausted();
		}
		plan.reset();
		mapping.clear();
		built = false;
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
	struct Frame {
		unique_ptr<LogicalComparisonJoin> join;
		optional<Input> left;
		optional<Input> right;
		vector<unique_ptr<Expression>> residuals;
		idx_t predicate_index = 0;
		idx_t columns = 0;
	};
	bool TryConsumeWork() {
		return budget.TryConsumeWork(SearchWork::GENERATE);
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
	Input BuildJoinPlan(idx_t recipe, idx_t depth) {
		auto &shape = shapes[recipe];
		if (!shape.left.IsValid()) {
			ConsumeWork();
			// Singleton shapes were inserted in graph relation order.
			const auto &leaf = leaves.at(recipe);
			return {NativeCandidateInput::ExistingGroup(leaf.group), leaf.bindings, leaf.types};
		}
		auto &frame = frames.at(depth);
		if (!frame.join) {
			ConsumeWork();
			frame.join = make_uniq<LogicalComparisonJoin>(JoinType::INNER);
		}
		if (!frame.left) {
			frame.left.emplace(BuildJoinPlan(shape.left.GetIndex(), depth + 1));
		}
		if (!frame.right) {
			frame.right.emplace(BuildJoinPlan(shape.right.GetIndex(), depth + 1));
		}
		auto &join = frame.join;
		auto &residuals = frame.residuals;
		const auto left_mask = shapes[shape.left.GetIndex()].mask;
		const auto right_mask = shapes[shape.right.GetIndex()].mask;
		const auto &indices = split_predicates[shape.split];
		for (; frame.predicate_index < indices.size(); frame.predicate_index++) {
			ConsumeWork();
			auto p = indices[frame.predicate_index];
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
		auto &left = *frame.left;
		auto &right = *frame.right;
		const auto width = left.bindings.size() + right.bindings.size();
		while (frame.columns < width) {
			ConsumeWork();
			frame.columns++;
		}
		// Charge the residual before handing either node to the candidate.
		if (!residuals.empty()) {
			ConsumeWork();
		}
		vector<vector<ColumnBinding>> bindings;
		vector<vector<LogicalType>> types;
		for (auto &child : {left, right}) {
			bindings.push_back(child.bindings);
			types.push_back(child.types);
		}
		auto outputs = join->GetColumnBindings(left.bindings, right.bindings);
		auto snapshot = NativeOperatorSnapshot::CaptureColumnLifetimeOperator(std::move(join), std::move(outputs),
		                                                                      std::move(bindings), std::move(types));
		auto id = plan->AddExpression(std::move(snapshot), {left.input, right.input});
		if (!residuals.empty()) {
			auto filter = make_uniq<LogicalFilter>();
			filter->expressions = std::move(residuals);
			const auto &input = plan->GetRootSnapshot();
			auto residual = NativeOperatorSnapshot::CaptureColumnLifetimeOperator(
			    std::move(filter), input.GetOutputBindings(), {input.GetOutputBindings()}, {input.GetOperator().types});
			id = plan->AddExpression(std::move(residual), {NativeCandidateInput::NewExpression(id)});
		}
		frame.left.reset();
		frame.right.reset();
		frame.predicate_index = frame.columns = 0;
		residuals.clear();
		const auto &root = plan->GetRootSnapshot();
		return {NativeCandidateInput::NewExpression(id), root.GetOutputBindings(), root.GetOperator().types};
	}

private:
	const Memo &memo;
	SearchBudget &budget;
	GroupExpressionId source;
	unique_ptr<NativeRuleFragment> fragment;
	QueryGraphManager graph;
	RelationStatsExtractor extractor;
	vector<Predicate> predicates;
	vector<Shape> shapes;
	vector<vector<idx_t>> split_predicates;
	vector<Leaf> leaves;
	column_binding_map_t<idx_t> original_positions;

	bool prepared = false;
	idx_t full = 0;
	vector<vector<idx_t>> subsets;
	idx_t mask = 3;
	idx_t split_left = 0;
	bool split_started = false;
	optional_idx split;
	vector<idx_t> at_node;
	idx_t predicate_index = 0;
	bool has_comparison = false;
	idx_t left_index = 0;
	idx_t right_index = 0;

	bool pending_root = false;
	vector<Frame> frames;
	optional<NativeCandidatePlan> plan;
	bool built = false;
	vector<idx_t> mapping;
};
} // namespace

NativeRuleDefinition CreateNativeJoinRule() {
	NativeRuleDefinition rule;
	rule.name = "native_join_graph_alternatives";
	rule.option = OptimizerType::JOIN_ORDER;
	rule.binding_limit = 32;
	rule.work_limit = 65536;
	rule.resumable_batch = true;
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
		NativeJoinEnumeration::Generate(binding, context, emit);
	};
	return rule;
}

void RegisterNativeJoinRules(NativeRuleRegistry &registry) {
	registry.RegisterRule(CreateNativeJoinRule());
}

} // namespace duckdb
