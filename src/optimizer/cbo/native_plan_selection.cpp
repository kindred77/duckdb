#include "duckdb/optimizer/cbo/native_plan_selection.hpp"
#include "duckdb/optimizer/cbo/native_rule_fragment.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"

namespace duckdb {
namespace {
class NativeSelectionExtractor {
public:
	NativeSelectionExtractor(const Memo &memo, const NativePhysicalCandidateProvider &provider, SearchBudget &budget)
	    : memo(memo), provider(provider), budget(budget), memo_version(memo.GetVersion()),
	      provider_version(provider.GetVersion()), statistics_version(provider.GetStatisticsVersion()) {
	}

	NativeSelectedPlan Extract(GroupId root, const BestPlan &selected, Binder &binder) {
		auto binding = Bind(root, selected, 0);
		Index(binding, selected);
		NativeSelectedPlan result;
		result.logical = NativeRuleFragment::ExtractLogicalPlan(
		    memo, binding, budget, binder,
		    [&](const MemoBinding &node, unique_ptr<LogicalOperator> &logical, const vector<idx_t> &positions) {
			    Attach(node, logical, positions);
		    });
		if (implementations.find(*result.logical) == implementations.end()) {
			if (result.logical->type != LogicalOperatorType::LOGICAL_PROJECTION ||
			    result.logical->children.size() != 1) {
				throw InternalException("Unregistered native selection layout wrapper");
			}
			implementations.emplace(*result.logical, NativePhysicalImplementation::PROJECTION);
			result.logical->estimated_cardinality = result.logical->children[0]->estimated_cardinality;
			result.logical->has_estimated_cardinality = true;
		}
		idx_t count = 0;
		Collect(*result.logical, {}, result.recipes, count);
		CheckCurrent();
		return result;
	}

private:
	const Memo &memo;
	const NativePhysicalCandidateProvider &provider;
	SearchBudget &budget;
	idx_t memo_version;
	idx_t provider_version;
	StatisticsVersion statistics_version;
	idx_t nodes = 0;
	reference_set_t<const BestPlan> active;
	reference_map_t<const MemoBinding, reference<const BestPlan>> selected_nodes;
	reference_map_t<LogicalOperator, NativePhysicalImplementation> implementations;

	void CheckCurrent() const {
		budget.CheckInterrupt();
		if (memo.GetVersion() != memo_version || provider.GetVersion() != provider_version ||
		    !(provider.GetStatisticsVersion() == statistics_version)) {
			throw InternalException("Stale native selection source or provider");
		}
	}

	const NativePhysicalCandidateRecipe &CheckPlan(GroupId raw_group, const BestPlan &plan) {
		budget.RecordMandatoryWork();
		CheckCurrent();
		if (plan.key.group != memo.ResolveGroup(raw_group) || plan.key.implementations != provider_version ||
		    !(plan.key.statistics == statistics_version)) {
			throw InternalException("Native selection belongs to a different context or provider");
		}
		if (!plan.cost.feasible || !plan.properties.Satisfies(plan.key.required, plan.key.environment.topology)) {
			throw InternalException("Infeasible native selection");
		}
		auto &recipe = provider.GetRecipe(plan.implementation);
		if (recipe.expression != plan.expression ||
		    memo.ResolveGroup(memo.GetExpressionGroup(plan.expression)) != plan.key.group ||
		    plan.enforcer != !recipe.enforced_order.keys.empty()) {
			throw InternalException("Native selection does not match its registered recipe");
		}
		return recipe;
	}

	MemoBinding Bind(GroupId raw_group, const BestPlan &plan, idx_t depth) {
		CheckPlan(raw_group, plan);
		if (depth >= 1000 || ++nodes > 100000) {
			throw InvalidInputException("Native selection extraction limit exceeded");
		}
		if (!active.insert(plan).second) {
			throw InternalException("Cyclic native selection");
		}
		if (plan.enforcer) {
			if (plan.children.size() != 1 || !plan.children[0]) {
				throw InternalException("Native enforcer selection has an invalid child");
			}
			auto binding = Bind(raw_group, *plan.children[0], depth + 1);
			active.erase(plan);
			return binding;
		}
		const auto &groups = memo.GetChildGroups(plan.expression);
		if (groups.size() != plan.children.size()) {
			throw InternalException("Native selection child arity does not match its expression");
		}
		MemoBinding binding;
		binding.group = raw_group;
		binding.expression = plan.expression;
		binding.memo_version = memo_version;
		binding.children.reserve(groups.size());
		for (idx_t i = 0; i < groups.size(); i++) {
			if (!plan.children[i]) {
				throw InternalException("Missing native selection child");
			}
			binding.children.push_back(Bind(groups[i], *plan.children[i], depth + 1));
		}
		active.erase(plan);
		return binding;
	}

	void Index(const MemoBinding &binding, const BestPlan &plan) {
		budget.RecordMandatoryWork();
		selected_nodes.emplace(binding, plan);
		reference<const BestPlan> base(plan);
		while (base.get().enforcer) {
			budget.RecordMandatoryWork();
			base = *base.get().children[0];
		}
		for (idx_t i = 0; i < binding.children.size(); i++) {
			Index(binding.children[i], *base.get().children[i]);
		}
	}

	void Attach(const MemoBinding &binding, unique_ptr<LogicalOperator> &logical, const vector<idx_t> &positions) {
		budget.RecordMandatoryWork();
		auto entry = selected_nodes.find(binding);
		if (entry == selected_nodes.end()) {
			throw InternalException("Missing fixed native selection node");
		}
		reference<const BestPlan> base = entry->second;
		vector<reference<const BestPlan>> enforcers;
		while (base.get().enforcer) {
			budget.RecordMandatoryWork();
			enforcers.push_back(base);
			base = *base.get().children[0];
		}
		const auto &base_recipe = provider.GetRecipe(base.get().implementation);
		logical->estimated_cardinality = base_recipe.estimated_cardinality;
		logical->has_estimated_cardinality = true;
		if (base_recipe.implementation == NativePhysicalImplementation::PERFECT_HASH_AGGREGATE) {
			auto &aggregate = logical->Cast<LogicalAggregate>();
			if (aggregate.groups.size() != base_recipe.group_statistics.size()) {
				throw InternalException("Selected perfect hash group statistics mismatch");
			}
			aggregate.group_stats.clear();
			for (auto &stats : base_recipe.group_statistics) {
				budget.RecordMandatoryWork();
				aggregate.group_stats.push_back(make_uniq<BaseStatistics>(stats->Copy()));
			}
		}
		implementations.emplace(*logical, base_recipe.implementation);
		for (auto it = enforcers.rbegin(); it != enforcers.rend(); ++it) {
			budget.RecordMandatoryWork();
			auto &plan = it->get();
			auto &recipe = provider.GetRecipe(plan.implementation);
			if (recipe.implementation != NativePhysicalImplementation::ORDER) {
				throw InternalException("Unregistered native selection enforcer");
			}
			auto mapping =
			    memo.GetGroupSlotMapping(plan.key.group, binding.group, [&]() { budget.RecordMandatoryWork(); });
			auto bindings = logical->GetColumnBindings();
			vector<BoundOrderByNode> orders;
			if (recipe.enforced_keys.size() != recipe.enforced_order.keys.size()) {
				throw InternalException("Missing normalized native selection sort keys");
			}
			for (idx_t index = 0; index < recipe.enforced_keys.size(); index++) {
				budget.RecordMandatoryWork();
				auto &key = recipe.enforced_order.keys[index];
				if (key.slot >= mapping.size() || mapping[key.slot] >= positions.size() ||
				    positions[mapping[key.slot]] >= logical->types.size()) {
					throw InternalException("Invalid native selection sort key");
				}
				auto position = positions[mapping[key.slot]];
				auto order = recipe.enforced_keys[index].Copy();
				ExpressionIterator::VisitExpressionClassMutable(
				    order.expression, ExpressionClass::BOUND_COLUMN_REF, [&](unique_ptr<Expression> &expression) {
					    budget.RecordMandatoryWork();
					    auto &reference = expression->Cast<BoundColumnRefExpression>();
					    if (reference.Depth() ||
					        reference.Binding() != ColumnBinding(TableIndex(0), ProjectionIndex(key.slot))) {
						    throw InternalException("Invalid normalized native selection sort binding");
					    }
					    expression = reference.WithBinding(bindings[position]);
				    });
				orders.push_back(std::move(order));
			}
			auto order = make_uniq<LogicalOrder>(std::move(orders));
			order->children.push_back(std::move(logical));
			order->ResolveOperatorTypes();
			order->estimated_cardinality = recipe.estimated_cardinality;
			order->has_estimated_cardinality = true;
			implementations.emplace(*order, NativePhysicalImplementation::ORDER);
			logical = std::move(order);
		}
	}

	void Collect(LogicalOperator &logical, vector<idx_t> path, vector<NativePhysicalPlanRecipe> &recipes,
	             idx_t &count) {
		budget.RecordMandatoryWork();
		if (path.size() >= 1000 || ++count > 100000) {
			throw InvalidInputException("Native selection construction graph limit exceeded");
		}
		auto entry = implementations.find(logical);
		if (entry == implementations.end()) {
			throw InternalException("Missing native selection construction recipe");
		}
		recipes.push_back({path, entry->second});
		for (idx_t i = 0; i < logical.children.size(); i++) {
			auto child_path = path;
			child_path.push_back(i);
			Collect(*logical.children[i], std::move(child_path), recipes, count);
		}
	}
};
} // namespace

NativeSelectedPlan NativePlanSelection::Extract(const Memo &memo, GroupId root, const BestPlan &selected,
                                                const NativePhysicalCandidateProvider &provider, SearchBudget &budget,
                                                Binder &binder) {
	NativeSelectionExtractor extractor(memo, provider, budget);
	return extractor.Extract(root, selected, binder);
}
} // namespace duckdb
