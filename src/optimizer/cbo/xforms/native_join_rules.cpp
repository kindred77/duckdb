#include "duckdb/optimizer/cbo/metadata/statistics_provider.hpp"
#include "duckdb/optimizer/projection_placement.hpp"
#include "duckdb/optimizer/statistics_propagator.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rules.hpp"
#include "duckdb/optimizer/cbo/xforms/rule_registry.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_fragment.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/deliminator.hpp"
#include "duckdb/optimizer/join_simplification.hpp"
#include "duckdb/optimizer/join_to_semi_join.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/optimizer/disjunctive_join_rewriter.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/operator/logical_any_join.hpp"
#include "duckdb/optimizer/join_order/query_graph_manager.hpp"
#include "duckdb/optimizer/join_order/query_graph.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"

namespace duckdb {
namespace {
struct NativeJoinBudgetExhausted {};

constexpr idx_t JOIN_ENUMERATION_WORK = 65536;

// Each nonempty proper subset of size k visits 2^k - 2 ordered splits before the first root recipe.
constexpr idx_t MaxJoinLeaves() {
	idx_t binary = 2, ternary = 3;
	idx_t leaves = 1;
	while (ternary + 3 - 3 * binary <= JOIN_ENUMERATION_WORK) {
		binary *= 2;
		ternary *= 3;
		leaves++;
	}
	return leaves - 1;
}

struct JoinRegionCheck {
	vector<reference<const MemoBinding>> pending;
	idx_t leaves = 0;
	bool checking = false;
	idx_t side = 0;
	idx_t map_index = 0;
	vector<bool> seen;
	idx_t condition_index = 0;

	bool IsFullJoinMap(SearchBudget &budget, const vector<ProjectionIndex> &map, idx_t width) {
		if (map.empty()) {
			return true;
		}
		if (map.size() != width) {
			return false;
		}
		seen.resize(width, false);
		for (; map_index < width; map_index++) {
			if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
				return false;
			}
			auto slot = map[map_index].GetIndex();
			if (slot >= width || seen[slot]) {
				return false;
			}
			seen[slot] = true;
		}
		seen.clear();
		map_index = 0;
		return true;
	}

	bool operator()(NativeRuleContext &context) {
		auto &budget = context.budget;
		while (!pending.empty()) {
			if (!checking && !budget.TryConsumeWork(SearchWork::GENERATE)) {
				return false;
			}
			auto &node = pending.back().get();
			auto &snapshot = context.memo.GetOperatorSnapshot(node.expression);
			auto &op = snapshot.GetOperator();
			if (!checking) {
				if (op.type == LogicalOperatorType::LOGICAL_GET && node.children.empty()) {
					if (++leaves > MaxJoinLeaves()) {
						return false;
					}
					pending.pop_back();
					continue;
				}
				if (op.type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN || node.children.size() != 2) {
					return false;
				}
				auto &join = op.Cast<LogicalComparisonJoin>();
				if (join.join_type != JoinType::INNER || join.HasArbitraryConditions() || join.conditions.empty() ||
				    join.mark_index.IsValid() || !join.mark_types.empty() ||
				    !join.duplicate_eliminated_columns.empty() || join.delim_flipped || !join.expressions.empty()) {
					return false;
				}
				checking = true;
			}
			auto &join = op.Cast<LogicalComparisonJoin>();
			for (; side < 2; side++) {
				if (!IsFullJoinMap(budget, side ? join.right_projection_map : join.left_projection_map,
				                   snapshot.GetChildOutputTypes()[side].size())) {
					return false;
				}
			}
			for (; condition_index < join.conditions.size(); condition_index++) {
				if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
					return false;
				}
				auto &condition = join.conditions[condition_index];
				if (condition.GetLHS().CanThrow() || condition.GetRHS().CanThrow()) {
					return false;
				}
			}
			condition_index = side = 0;
			checking = false;
			pending.pop_back();
			pending.push_back(node.children[1]);
			pending.push_back(node.children[0]);
		}
		return leaves >= 2;
	}
};

class NativeJoinEnumeration {
public:
	explicit NativeJoinEnumeration(NativeRuleContext &context)
	    : memo(context.memo), budget(context.budget), graph(context.optimizer.context),
	      graph_progress([this] { ConsumeWork(); }) {
	}

	static void Generate(const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit,
	                     shared_ptr<NativeJoinEnumeration> state = nullptr) {
		try {
			if (!state) {
				state = make_shared_ptr<NativeJoinEnumeration>(context);
			}
			if (!state->prepared && !state->Prepare(binding, context.optimizer.binder)) {
				return;
			}
			state->Enumerate(emit);
		} catch (const NativeJoinBudgetExhausted &) {
			if (emit.CanResumeBatch()) {
				emit.Suspend([state](const MemoBinding &next, NativeRuleContext &ctx, NativeCandidateEmitter &out) {
					Generate(next, ctx, out, state);
				});
			}
		}
	}

private:
	bool Prepare(const MemoBinding &binding, Binder &binder) {
		if (!fragment) {
			source = binding.expression;
			if (!copy_progress) {
				copy_progress = make_uniq<NativeRuleFragment::CopyProgress>();
			}
			fragment = NativeRuleFragment::ResumeBindingCopy(
			    memo, binding, budget, binder, *copy_progress, false, 64, 64, false,
			    [this](const MemoBinding &, const LogicalOperator &node, bool) {
				    if (node.type == LogicalOperatorType::LOGICAL_GET) {
					    scans.push_back(node.Cast<LogicalGet>());
				    }
			    });
			if (!fragment && budget.IsExhausted()) {
				throw NativeJoinBudgetExhausted();
			}
			copy_progress.reset();
			if (!fragment || fragment->GetPlan()->HasSideEffects() || fragment->GetPlan()->HasVolatileExpressions()) {
				return false;
			}
		}
		// Graph relations borrow from this fragment across scheduler slices.
		if (leaves.empty()) {
			if (!graph.BuildForEnumeration(*fragment->GetPlan(), graph_progress)) {
				return false;
			}
			const auto count = graph.relation_manager.NumRelations();
			if (count != scans.size()) {
				return false;
			}
			leaves.resize(count);
		}
		for (; leaf_index < scans.size(); leaf_index++) {
			ConsumeWork();
			auto &node = scans[leaf_index].get();
			auto index = graph.relation_manager.relation_mapping.at(node.table_index).index;
			auto group = fragment->GetInputGroup(node);
			if (!group || leaves.at(index).group.IsValid()) {
				throw InternalException("Native join fragment requires distinct frozen source relations");
			}
			leaves[index] = {*group, graph_progress.TakeBindings(RelationIndex(index)), node.types};
		}
		const auto &original = fragment->GetOutputBindings();
		while (original_positions.size() < original.size()) {
			ConsumeWork();
			auto i = original_positions.size();
			if (!original_positions.emplace(original[i], i).second) {
				return false;
			}
		}
		const auto &operators = graph.GetJoinOperators();
		for (; operator_index < operators.size(); operator_index++) {
			auto &op = operators[operator_index];
			if (op->type != JoinOrderOperatorType::INNER || JoinOrderConflictDetector::MustApplyAsOperator(*op)) {
				return false;
			}
			for (; condition_index < op->conditions.size(); condition_index++) {
				ConsumeWork();
				auto &condition = op->conditions[condition_index];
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
				predicates.push_back({std::move(copy), left, right, nullopt, nullopt});
				if (ordered && predicates.size() > 1) {
					ordered = !Before(predicates.back(), predicates[predicates.size() - 2]);
				}
			}
			condition_index = 0;
		}
		if (!ordered) {
			SortPredicates();
		}
		const auto count = leaves.size();
		full = (idx_t(1) << count) - 1;
		subsets.resize(full + 1);
		frames.resize(count);
		for (idx_t r = 0; r < count; r++) {
			auto singleton = idx_t(1) << r;
			auto &subset = subsets[singleton];
			subset.relations = graph.set_manager.GetJoinRelation(RelationIndex(r));
			subset.recipes.push_back(shapes.size());
			shapes.push_back({optional_idx(), optional_idx(), 0, 0});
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
				auto &lhs = subsets[split_left];
				auto &rhs = subsets[right];
				if (!split_started) {
					ConsumeWork();
					if (!lhs.relations || !rhs.relations || !IsValidJoinSplit(*lhs.relations, *rhs.relations)) {
						continue;
					}
					split_begin = split_predicates.size();
					split_started = true;
				}
				for (; predicate_index < predicates.size(); predicate_index++) {
					ConsumeWork();
					auto &predicate = predicates[predicate_index];
					auto total = predicate.left | predicate.right;
					if ((total & mask) != total || !(total & split_left) || !(total & right)) {
						continue;
					}
					auto direction = Orientation::RESIDUAL;
					if (CanOrientPredicate(predicate, split_left, right)) {
						direction = Orientation::FORWARD;
					} else if (CanOrientPredicate(predicate, right, split_left)) {
						direction = Orientation::REVERSED;
					}
					split_predicates.push_back({predicate_index, direction});
					has_comparison |= direction != Orientation::RESIDUAL;
				}
				if (!has_comparison) {
					FinishSplit();
					continue;
				}
				for (; left_index < lhs.recipes.size(); left_index++) {
					for (; right_index < rhs.recipes.size(); right_index++) {
						if (!pending_root) {
							ConsumeWork();
							shapes.push_back({lhs.recipes[left_index], rhs.recipes[right_index], split_begin,
							                  split_predicates.size()});
							if (mask != full) {
								auto &subset = subsets[mask];
								if (!subset.relations) {
									subset.relations = graph.set_manager.Union(*lhs.relations, *rhs.relations);
								}
								subset.recipes.push_back(shapes.size() - 1);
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
		// Only non-root recipes can be referenced by a later split.
		if (!has_comparison || mask == full) {
			split_predicates.resize(split_begin);
		}
		predicate_index = left_index = 0;
		has_comparison = false;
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
		optional<hash_t> lhs_hash;
		optional<hash_t> rhs_hash;

		hash_t Hash(bool lhs) {
			auto &hash = lhs ? lhs_hash : rhs_hash;
			if (!hash) {
				hash = (lhs ? condition.GetLHS() : condition.GetRHS()).Hash();
			}
			return *hash;
		}
	};

	static bool Before(Predicate &a, Predicate &b) {
		if (a.left != b.left) {
			return a.left < b.left;
		}
		if (a.right != b.right) {
			return a.right < b.right;
		}
		auto left = a.Hash(true);
		auto right = b.Hash(true);
		return left != right ? left < right : a.Hash(false) < b.Hash(false);
	}

	// A paused merge owns both runs. Equal keys retain their original occurrence order.
	void SortPredicates() {
		const auto count = predicates.size();
		while (merge_width < count) {
			merged.reserve(count);
			while (merge_start < count) {
				const auto mid = MinValue(merge_start + merge_width, count);
				const auto end = MinValue(mid + merge_width, count);
				while (merged.size() < end) {
					ConsumeWork();
					const bool take_right = merge_left == mid || (merge_right < end && Before(predicates[merge_right],
					                                                                          predicates[merge_left]));
					merged.push_back(std::move(predicates[take_right ? merge_right++ : merge_left++]));
				}
				merge_start = merge_left = end;
				merge_right = end + merge_width;
			}
			predicates.swap(merged);
			merged.clear();
			merge_width *= 2;
			merge_left = merge_start = 0;
			merge_right = merge_width;
		}
		vector<Predicate>().swap(merged);
	}
	enum class Orientation : uint8_t { FORWARD, REVERSED, RESIDUAL };
	struct SplitPredicate {
		idx_t index;
		Orientation direction;
	};
	struct Shape {
		optional_idx left;
		optional_idx right;
		idx_t begin;
		idx_t end;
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
	void ConsumeWork() {
		if (!budget.TryConsumeWork(SearchWork::GENERATE)) {
			throw NativeJoinBudgetExhausted();
		}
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
	bool IsValidJoinSplit(JoinRelationSet &l, JoinRelationSet &r) {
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
		for (; frame.predicate_index < shape.end - shape.begin; frame.predicate_index++) {
			ConsumeWork();
			const auto &entry = split_predicates[shape.begin + frame.predicate_index];
			auto &predicate = predicates[entry.index];
			if (entry.direction == Orientation::FORWARD) {
				join->conditions.push_back(predicate.condition.Copy());
			} else if (entry.direction == Orientation::REVERSED) {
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
	QueryGraphManager::BuildProgress graph_progress;
	vector<Predicate> predicates;
	vector<Shape> shapes;
	vector<SplitPredicate> split_predicates;
	vector<Leaf> leaves;
	column_binding_map_t<idx_t> original_positions;

	unique_ptr<NativeRuleFragment::CopyProgress> copy_progress;
	vector<reference<const LogicalGet>> scans;
	idx_t condition_index = 0;
	idx_t leaf_index = 0;
	idx_t operator_index = 0;
	bool ordered = true;
	vector<Predicate> merged;
	idx_t merge_width = 1;
	idx_t merge_start = 0;
	idx_t merge_left = 0;
	idx_t merge_right = 1;

	bool prepared = false;
	idx_t full = 0;
	// The graph owns the interned relation set shared by all recipes for this subset.
	struct Subset {
		optional_ptr<JoinRelationSet> relations;
		vector<idx_t> recipes;
	};
	vector<Subset> subsets;
	idx_t mask = 3;
	idx_t split_left = 0;
	bool split_started = false;
	idx_t split_begin = 0;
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
	rule.work_limit = JOIN_ENUMERATION_WORK;
	rule.resumable_batch = true;
	rule.remaining_work_divisor = 4;
	rule.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	rule.pattern = MemoPattern::CreateJoinRegionPattern();
	rule.root_predicate = [](const LogicalOperator &op) {
		return op.Cast<LogicalComparisonJoin>().join_type == JoinType::INNER;
	};
	rule.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		// The application owns the binding until this check and its generator dispatch finish.
		return CheckNativeBinding(context, JoinRegionCheck {{binding}});
	};
	rule.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		NativeJoinEnumeration::Generate(binding, context, emit);
	};
	return rule;
}

static bool PrepareDelimInput(Optimizer &optimizer, unique_ptr<LogicalOperator> &node) {
	optimizer.context.InterruptCheck();
	bool safe = !node->HasLocalSideEffects();
	LogicalOperatorVisitor::EnumerateExpressions(*node, [&](const unique_ptr<Expression> *expr) {
		safe = safe && !(*expr)->CanThrow() && !(*expr)->IsVolatile() && !(*expr)->HasParameter();
	});
	if (!safe || (node->type == LogicalOperatorType::LOGICAL_GET &&
	              node->Cast<LogicalGet>().function.stability == FunctionStability::VOLATILE)) {
		return false;
	}
	for (auto &child : node->children) {
		if (!PrepareDelimInput(optimizer, child)) {
			return false;
		}
	}
	if (node->type == LogicalOperatorType::LOGICAL_FILTER &&
	    node->children[0]->type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT) {
		auto &inputs = node->children[0]->children;
		if (inputs[0]->type != LogicalOperatorType::LOGICAL_DELIM_GET &&
		    inputs[1]->type != LogicalOperatorType::LOGICAL_DELIM_GET) {
			return true;
		}
		if (node->HasProjectionMap() || optimizer.OptimizerDisabled(OptimizerType::FILTER_PUSHDOWN)) {
			return false;
		}
		vector<JoinCondition> conditions;
		LogicalComparisonJoin::ExtractJoinConditions(optimizer.context, JoinType::INNER, JoinRefType::REGULAR,
		                                             inputs[0], inputs[1], node->expressions, conditions);
		if (conditions.empty()) {
			return false;
		}
		node = LogicalComparisonJoin::CreateJoin(JoinType::INNER, JoinRefType::REGULAR, std::move(inputs[0]),
		                                         std::move(inputs[1]), std::move(conditions));
		if (node->type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
			return false;
		}
	}
	return true;
}

static NativeRuleDefinition CreateDeliminatorRule() {
	NativeRuleDefinition rule;
	rule.name = "eliminate_redundant_delim_scans";
	rule.option = OptimizerType::DELIMINATOR;
	rule.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	rule.pattern = MemoPattern::CreateOperatorPattern(
	    LogicalOperatorType::LOGICAL_DELIM_JOIN,
	    {MemoPattern::CreateFilterRegionPattern(), MemoPattern::CreateDelimRegionPattern()});
	rule.root_predicate = [](const LogicalOperator &op) {
		return !op.Cast<LogicalComparisonJoin>().delim_flipped;
	};
	rule.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		auto check = [pending = vector<reference<const MemoBinding>> {binding}, nodes = idx_t(0),
		              has_scan = false](NativeRuleContext &ctx) mutable {
			while (!pending.empty()) {
				if (!ctx.budget.TryConsumeWork(SearchWork::GENERATE)) {
					return false;
				}
				auto &current = pending.back().get();
				pending.pop_back();
				has_scan |= ctx.memo.GetOperatorSnapshot(current.expression).GetOperator().type ==
				            LogicalOperatorType::LOGICAL_DELIM_GET;
				if (++nodes + pending.size() + current.children.size() > 64) {
					return false;
				}
				for (auto &child : current.children) {
					pending.push_back(child);
				}
			}
			return has_scan;
		};
		return CheckNativeBinding(context, std::move(check));
	};
	rule.generate = CreateFrozenFragmentGenerator(
	    [](Optimizer &optimizer, unique_ptr<LogicalOperator> &plan) {
		    auto bindings = plan->GetColumnBindings();
		    auto types = plan->types;
		    if (!PrepareDelimInput(optimizer, plan->children[1])) {
			    return false;
		    }
		    Deliminator deliminator(optimizer.context);
		    plan = deliminator.Optimize(std::move(plan));
		    optimizer.context.InterruptCheck();
		    if (plan->type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN || plan->GetColumnBindings() != bindings) {
			    return false;
		    }
		    plan->ResolveOperatorTypes();
		    return plan->types == types && DefaultImplementationRules().CanImplement(*plan);
	    },
	    128, 128);
	return rule;
}

static NativeRuleDefinition CreateSemiJoinRule(LogicalOperatorType type) {
	NativeRuleDefinition rule;
	rule.name = "join_to_semi_" + LogicalOperatorToString(type);
	rule.option = OptimizerType::JOIN_TO_SEMI_JOIN;
	rule.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	// The native proof inspects both leaves for volatile functions and singleton inputs.
	auto scan = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_GET);
	auto region = MemoPattern::CreateOperatorPattern(type, {scan, scan});
	if (type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT) {
		region = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER, {region});
	}
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY, {region});
	rule.root_predicate = [](const LogicalOperator &op) {
		if (!op.Cast<LogicalAggregate>().IgnoresDuplicates()) {
			return false;
		}
		// With two scan leaves at most one may supply columns above the join.
		unordered_set<TableIndex> required;
		JoinToSemiJoin::AddReadTables(op, required);
		return required.size() <= 1;
	};
	rule.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		auto &memo = context.memo;
		const auto &input = memo.GetOperatorSnapshot(binding.children[0].expression).GetOperator();
		return (input.type == LogicalOperatorType::LOGICAL_FILTER ||
		        input.Cast<LogicalJoin>().join_type == JoinType::INNER) &&
		       !memo.GetPartitionedSource(binding.expression).IsValid() &&
		       !memo.GetAuxiliarySource(binding.expression).IsValid();
	};
	rule.generate = CreateFrozenFragmentGenerator(
	    [](Optimizer &optimizer, unique_ptr<LogicalOperator> &plan) {
		    JoinSimplification rewrite(optimizer.context, JoinSimplificationPhase::BEFORE_FILTER_PUSHDOWN);
		    rewrite.Optimize(plan);
		    optimizer.context.InterruptCheck();
		    auto &join = *plan->children.front();
		    if ((join.type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN &&
		         join.type != LogicalOperatorType::LOGICAL_ANY_JOIN) ||
		        join.Cast<LogicalJoin>().join_type != JoinType::SEMI) {
			    return false;
		    }
		    plan->ResolveOperatorTypes();
		    return DefaultImplementationRules().CanImplement(join);
	    },
	    64, 64);
	return rule;
}

namespace {
bool HasPlacementExpression(const LogicalOperator &projection, SearchBudget &budget) {
	for (auto &expr : projection.expressions) {
		budget.CheckInterrupt();
		if (expr->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			return true;
		}
	}
	return false;
}

struct PlacementGeneration {
	static constexpr idx_t MAX_FRAGMENT_NODES = 64;
	optional<MemoBinding> prefix;
	NativeRuleFragment::CopyProgress copy;
	unique_ptr<NativeRuleFragment> fragment;
	optional<NativeCandidatePlan> candidate;
	vector<idx_t> mapping;
	column_binding_map_t<unique_ptr<BaseStatistics>> columns;
	struct Input {
		reference<LogicalOperator> op;
		GroupId group;
	};
	vector<Input> inputs;
	optional<NativeStatisticsColumns> view;
	vector<ColumnBinding> bindings;
	idx_t input = 0;
	idx_t column = 0;
	bool placed = false;

	void Collect(LogicalOperator &node, const MemoBinding &binding) {
		for (idx_t i = 0; i < binding.children.size(); i++) {
			Collect(*node.children[i], binding.children[i]);
		}
		inputs.push_back({node, binding.group});
	}

	bool Prepare(NativeRuleContext &context) {
		for (; input < inputs.size(); input++) {
			auto &op = inputs[input].op.get();
			auto group = inputs[input].group;
			if (!view) {
				view.emplace(context.GetStatistics().GetGroupColumns(group));
				bindings = op.GetColumnBindings();
				if (!view->rows.IsValid() || bindings != context.memo.GetOriginalOutputBindings(group) ||
				    bindings.size() != view->GetColumnCount()) {
					return false;
				}
				op.SetEstimatedCardinality(view->estimated_rows);
			}
			for (; column < bindings.size(); column++) {
				if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
					return false;
				}
				auto &metadata = view->GetColumn(column);
				auto key = bindings[column];
				if (!metadata.type.EqualsIncludingCollation(op.types[column])) {
					return false;
				}
				if (columns.count(key)) {
					continue;
				}
				if (metadata.type.InternalType() == PhysicalType::VARCHAR &&
				    op.type == LogicalOperatorType::LOGICAL_PROJECTION) {
					// Derive the output width on a copy. Statistics callbacks may replace expressions.
					auto expr = op.expressions[column]->Copy();
					StatisticsPropagator propagator(context.optimizer.context,
					                                [&] { context.budget.CheckInterrupt(); });
					auto stats = propagator.PropagateExpressionStatistics(expr, std::move(columns));
					columns = propagator.GetStatisticsMap();
					if (stats) {
						// Only a proof from below the join covers every original input row.
						if (&op != fragment->GetPlan().get() && !expr->CanThrow()) {
							op.expressions[column] = std::move(expr);
						}
						columns.emplace(key, std::move(stats));
						continue;
					}
				}
				if (metadata.statistics) {
					columns.emplace(key, metadata.statistics->ToUnique());
				}
			}
			view = nullopt;
			column = 0;
		}
		return true;
	}

	bool Bind(const MemoBinding &source, NativeRuleContext &context) {
		auto &memo = context.memo;
		if (memo.GetOperatorSnapshot(source.expression).GetOperator().type !=
		    LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
			return true;
		}
		// A lift binds one unary path. Only its trailing column aliases can stay behind the group boundary.
		const idx_t side = source.children.front().expression.IsValid() ? 0 : 1;
		auto &input_binding = source.children[side];
		reference<const MemoBinding> current = input_binding;
		idx_t length = 0;
		idx_t keep = 0;
		while (current.get().children.size() == 1) {
			context.budget.CheckInterrupt();
			auto &op = memo.GetOperatorSnapshot(current.get().expression).GetOperator();
			++length;
			if (op.type != LogicalOperatorType::LOGICAL_PROJECTION || HasPlacementExpression(op, context.budget)) {
				keep = length;
			}
			current = current.get().children.front();
		}
		// Each retained unary operator adds one input to the join and its group leaves.
		if (1 + source.children.size() + keep > MAX_FRAGMENT_NODES) {
			return false;
		}
		if (keep == length) {
			return true;
		}
		prefix = MemoBinding::BindGroupLeaves(memo, source.expression);
		prefix->group = source.group;
		reference<MemoBinding> dest = prefix->children[side];
		current = input_binding;
		for (idx_t i = 0; i < keep; i++) {
			auto &slot = dest.get();
			slot = MemoBinding::BindGroupLeaves(memo, current.get().expression);
			slot.group = current.get().group;
			dest = slot.children.front();
			current = current.get().children.front();
		}
		return true;
	}

	void Run(const MemoBinding &source, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		auto &binding = prefix ? *prefix : source;
		if (!fragment) {
			fragment = NativeRuleFragment::ResumeBindingCopy(
			    context.memo, binding, context.budget, context.optimizer.binder, copy, false, MAX_FRAGMENT_NODES, 128);
			if (!fragment) {
				return;
			}
			Collect(*fragment->GetPlan(), binding);
		}
		if (!placed) {
			if (!Prepare(context)) {
				return;
			}
			inputs.clear();
			ProjectionPlacementOptimizer placement(context.optimizer, columns);
			if (!placement.Optimize(fragment->GetPlan())) {
				return;
			}
			mapping = fragment->GetOutputMapping();
			placed = true;
		}
		if (!candidate) {
			candidate = fragment->ResumeCandidateCapture();
			if (!candidate) {
				return;
			}
		}
		emit.TryEmitPreparedPlan(*candidate, mapping);
	}
};

void RegisterPlacementRules(NativeRuleRegistry &registry) {
	auto leaf = MemoPattern::CreateGroupPattern();
	auto project = [](MemoPattern input) {
		return MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION, {std::move(input)});
	};
	auto join = [](MemoPattern left, MemoPattern right) {
		return MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_COMPARISON_JOIN,
		                                          {std::move(left), std::move(right)});
	};
	auto add = [&](const string &name, MemoPattern pattern) {
		NativeRuleDefinition rule;
		rule.name = name;
		rule.pattern = std::move(pattern);
		rule.option = OptimizerType::PROJECTION_PLACEMENT;
		rule.pattern.input_origin = MemoPattern::InputOrigin::ORIGINAL_OR_SCAN;
		rule.dependency = NativeRuleDependency::BINDING_STATISTICS;
		rule.root_predicate = [](const LogicalOperator &op) {
			if (op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
				return op.Cast<LogicalComparisonJoin>().join_type == JoinType::INNER;
			}
			for (auto &expr : op.expressions) {
				if (expr->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
					return true;
				}
			}
			return false;
		};
		rule.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
			if (context.OptimizerDisabled(OptimizerType::STATISTICS_PROPAGATION) ||
			    context.GetStatistics().HasRecursiveCTE()) {
				return false;
			}
			vector<reference<const MemoBinding>> pending {binding};
			bool computed = false;
			while (!pending.empty()) {
				auto &node = pending.back().get();
				pending.pop_back();
				context.budget.CheckInterrupt();
				if (!node.expression.IsValid()) {
					continue;
				}
				auto &snapshot = context.memo.GetOperatorSnapshot(node.expression);
				auto &op = snapshot.GetOperator();
				if (op.type == LogicalOperatorType::LOGICAL_GET) {
					// The scan is a reused fragment boundary, never a new evaluation.
					continue;
				}
				if (snapshot.RequiresSeparateEvaluation() ||
				    (op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN &&
				     op.Cast<LogicalComparisonJoin>().join_type != JoinType::INNER)) {
					return false;
				}
				if (!computed && op.type == LogicalOperatorType::LOGICAL_PROJECTION) {
					computed = HasPlacementExpression(op, context.budget);
				}
				for (auto &child : node.children) {
					pending.emplace_back(child);
				}
			}
			return computed;
		};
		rule.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
			auto state = make_shared_ptr<PlacementGeneration>();
			if (!state->Bind(binding, context)) {
				return;
			}
			state->Run(binding, context, emit);
			if (context.budget.IsExhausted()) {
				emit.Suspend([state](const MemoBinding &next, NativeRuleContext &ctx, NativeCandidateEmitter &out) {
					state->Run(next, ctx, out);
				});
			}
		};
		registry.RegisterBuiltin(std::move(rule));
	};
	add("lower_join_projection", project(join(leaf, leaf)));
	auto source = project(MemoPattern::CreateAggregateInputPattern());
	add("lift_left_projection", join(source, leaf));
	add("lift_right_projection", join(leaf, source));
}
} // namespace

void RegisterNativeJoinRules(NativeRuleRegistry &registry) {
	registry.RegisterBuiltin(CreateNativeJoinRule());

	NativeRuleDefinition split;
	split.name = "disjunctive_join_to_shared_branches";
	split.option = OptimizerType::DISJUNCTIVE_JOIN_REWRITER;
	split.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	split.pattern = MemoPattern::CreateOperatorPattern(
	    LogicalOperatorType::LOGICAL_ANY_JOIN, {MemoPattern::CreateGroupPattern(), MemoPattern::CreateGroupPattern()});
	split.root_predicate = [](const LogicalOperator &op) {
		return op.Cast<LogicalAnyJoin>().condition->GetExpressionType() == ExpressionType::CONJUNCTION_OR;
	};
	split.legal = [](const MemoBinding &, NativeRuleContext &) {
		return true;
	};
	split.generate = CreateFrozenFragmentGenerator(
	    [](Optimizer &optimizer, unique_ptr<LogicalOperator> &plan) {
		    if (DisjunctiveJoinRewriter::Classify(*plan) != DisjunctiveJoinRewriter::SplitKind::COLUMN_KEYS) {
			    return false;
		    }
		    DisjunctiveJoinRewriter rewriter(optimizer.binder);
		    plan = rewriter.Optimize(std::move(plan));
		    optimizer.context.InterruptCheck();
		    return plan->type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE;
	    },
	    64, 64);
	registry.RegisterBuiltin(std::move(split));
	registry.RegisterBuiltin(CreateDeliminatorRule());
	for (auto type : {LogicalOperatorType::LOGICAL_COMPARISON_JOIN, LogicalOperatorType::LOGICAL_ANY_JOIN,
	                  LogicalOperatorType::LOGICAL_CROSS_PRODUCT}) {
		for (bool left : {true, false}) {
			NativeRuleDefinition empty;
			empty.name = "empty_result_" + LogicalOperatorToString(type) + (left ? "_left" : "_right");
			empty.option = OptimizerType::EMPTY_RESULT_PULLUP;
			empty.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
			auto proof = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_EMPTY_RESULT);
			auto scan = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_GET);
			empty.pattern = MemoPattern::CreateOperatorPattern(type, {left ? proof : scan, left ? scan : proof});
			empty.legal = [](const MemoBinding &, NativeRuleContext &) {
				return true;
			};
			empty.generate = NativeCandidatePlan::GenerateEmptyJoin;
			registry.RegisterBuiltin(std::move(empty));
		}
	}
	for (auto type : {LogicalOperatorType::LOGICAL_COMPARISON_JOIN, LogicalOperatorType::LOGICAL_ANY_JOIN,
	                  LogicalOperatorType::LOGICAL_CROSS_PRODUCT}) {
		registry.RegisterBuiltin(CreateSemiJoinRule(type));
	}
	RegisterNativeFilteringJoinRules(registry);
	registry.RegisterBuiltin(CreateJoinOrientationRule());
	RegisterPlacementRules(registry);
}

} // namespace duckdb
