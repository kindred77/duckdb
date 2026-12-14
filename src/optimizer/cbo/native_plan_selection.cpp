#include "duckdb/execution/top_key_plan.hpp"
#include "duckdb/planner/operator/logical_top_key_filter.hpp"
#include "duckdb/execution/top_n_plan.hpp"
#include "duckdb/optimizer/group_by_top_key.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/execution/sample_plan.hpp"
#include "duckdb/optimizer/cbo/native_plan_selection.hpp"
#include "duckdb/execution/window_plan.hpp"
#include "duckdb/execution/aggregate_plan.hpp"
#include "duckdb/optimizer/cbo/native_rule_fragment.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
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
	      provider_version(provider.GetVersion()), statistics_version(provider.GetStatisticsVersion()),
	      selection_depth_limit(MinValue<idx_t>(1000, memo.GetMaximumDepth())),
	      selection_node_limit(MinValue<idx_t>(100000, memo.GetMaximumNodes())) {
	}

	NativeSelectedPlan Extract(GroupId root, const CostContext &selected, Binder &binder) {
		stage = selected.key.stage;
		if (!stage.IsValid()) {
			throw InternalException("Native selection has an invalid search stage");
		}
		auto binding = Bind(root, selected, 0);
		Index(binding, selected);
		NativeSelectedPlan result;
		result.logical = NativeRuleFragment::ExtractLogicalPlan(
		    memo, binding, budget, binder,
		    [&](const MemoBinding &node, unique_ptr<LogicalOperator> &logical, const vector<idx_t> &positions) {
			    Attach(node, logical, positions);
		    },
		    [&](const LogicalOperator &projection) {
			    implementations.emplace(projection, NativePhysicalImplementation::PROJECTION);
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
		FreezeBoundaryPrograms(binder.context, *result.logical);
		idx_t count = 0;
		Collect(*result.logical, {}, result.recipes, count, result.unordered_offset_warnings);
		CheckCurrent();
		return result;
	}

	unique_ptr<NativeSelectedPhysicalNode> ExtractPhysicalTree(GroupId root, const CostContext &selected) {
		stage = selected.key.stage;
		if (!stage.IsValid()) {
			throw InternalException("Native selection has an invalid search stage");
		}
		return ExtractPhysicalNode(root, selected, 0);
	}

private:
	const Memo &memo;
	const NativePhysicalCandidateProvider &provider;
	SearchBudget &budget;
	idx_t memo_version;
	idx_t provider_version;
	StatisticsVersion statistics_version;
	const idx_t selection_depth_limit;
	const idx_t selection_node_limit;
	SearchStageId stage;
	idx_t nodes = 0;
	reference_set_t<const CostContext> active;
	unordered_map<TableIndex, CTEPlanInput> cte_producers;
	reference_map_t<const MemoBinding, reference<const CostContext>> selected_nodes;
	reference_map_t<const MemoBinding, vector<ColumnBinding>> selected_outputs;
	reference_map_t<const LogicalOperator, NativePhysicalImplementation> implementations;
	reference_map_t<const LogicalOperator, bool> single_sources;
	reference_map_t<const LogicalOperator, bool> offset_warnings;
	reference_map_t<const LogicalOperator, shared_ptr<const NativeWindowRecipe>> window_programs;
	reference_map_t<const LogicalOperator, shared_ptr<const NativeSampleRecipe>> sample_programs;
	reference_map_t<const LogicalOperator, shared_ptr<const NativeTopNRecipe>> top_n_programs;
	reference_map_t<const LogicalOperator, shared_ptr<const NativeTopKeyRecipe>> top_key_programs;
	reference_map_t<const LogicalOperator, shared_ptr<const NativeCTEParameters>> cte_parameters;
	reference_map_t<const LogicalOperator, shared_ptr<const TableScanPlan>> scan_programs;
	reference_map_t<const LogicalOperator, shared_ptr<const NativeTableInOutInputPlan>> table_in_out_programs;
	reference_map_t<const LogicalOperator, shared_ptr<const NativeLimitedDistinctPlan>> limited_distinct_programs;

	void CheckCurrent() const {
		budget.CheckInterrupt();
		if (memo.GetVersion() != memo_version || provider.GetVersion() != provider_version ||
		    !(provider.GetStatisticsVersion() == statistics_version)) {
			throw InternalException("Stale native selection source or provider");
		}
	}

	const NativePhysicalCandidateRecipe &CheckPlan(GroupId raw_group, const CostContext &plan) {
		budget.RecordMandatoryWork();
		CheckCurrent();
		if (plan.key.group != memo.ResolveGroup(raw_group) || plan.key.implementations != provider_version ||
		    !(plan.key.statistics == statistics_version)) {
			throw InternalException("Native selection belongs to a different context or provider");
		}
		if (!plan.IsExecutable() || !plan.properties.Satisfies(plan.key.required, plan.key.environment.topology)) {
			throw InternalException("Infeasible native selection");
		}
		if (plan.key.stage != stage) {
			throw InternalException("Native selection mixes search stages");
		}
		for (auto &statistics : {plan.statistics, plan.baseline_statistics}) {
			budget.RecordMandatoryWork();
			if (!(statistics->version == statistics_version) || statistics->group != plan.key.group ||
			    !statistics->HasCurrentGroup(memo, budget) ||
			    statistics->bindings != memo.GetOriginalOutputBindings(plan.key.group)) {
				throw InternalException("Native selection statistics do not match their context");
			}
		}
		auto &recipe = provider.GetRecipe(plan.implementation);
		if (recipe.expression != plan.expression ||
		    memo.ResolveGroup(memo.GetExpressionGroup(plan.expression)) != plan.key.group ||
		    plan.enforcer != !recipe.enforced_order.keys.empty()) {
			throw InternalException("Native selection does not match its registered recipe");
		}
		auto &physical = memo.GetPhysicalExpression(plan.physical_expression);
		if (physical.origin != plan.expression || physical.implementation != recipe.physical_operator ||
		    physical.implementation_version != provider_version || physical.enforcer != plan.enforcer ||
		    !(physical.order == recipe.enforced_order) ||
		    memo.ResolveGroup(memo.GetExpressionGroup(plan.physical_expression)) != plan.key.group) {
			throw InternalException("Native selection does not match its physical Memo expression");
		}
		const auto &physical_children = memo.GetChildGroups(plan.physical_expression);
		if (plan.enforcer) {
			if (physical_children.size() != 1 || memo.ResolveGroup(physical_children[0]) != plan.key.group) {
				throw InternalException("Native enforcer has invalid physical Memo children");
			}
		} else if (physical_children != memo.GetChildGroups(plan.expression)) {
			throw InternalException("Native selection has different physical Memo children");
		}
		return recipe;
	}

	unique_ptr<NativeSelectedPhysicalNode> ExtractPhysicalNode(GroupId raw_group, const CostContext &plan,
	                                                           idx_t depth) {
		const auto &recipe = CheckPlan(raw_group, plan);
		if (depth >= selection_depth_limit || ++nodes > selection_node_limit) {
			throw InvalidInputException("Native selection extraction limit exceeded");
		}
		if (!active.insert(plan).second) {
			throw InternalException("Cyclic native selection");
		}
		auto result = make_uniq<NativeSelectedPhysicalNode>();
		result->implementation = recipe.implementation;
		result->physical_operator = recipe.physical_operator;
		result->source_stage = plan.key.stage.index;
		result->source_cost_context = plan.id.index;
		result->estimated_cardinality = recipe.estimated_cardinality;
		result->selected_cost = plan.cost.total;
		result->enforcer = plan.enforcer;
		if (plan.enforcer) {
			for (const auto &key : recipe.enforced_keys) {
				budget.RecordMandatoryWork();
				result->enforced_keys.push_back(key.Copy());
			}
		} else {
			switch (recipe.implementation) {
			case NativePhysicalImplementation::DUMMY_SCAN:
			case NativePhysicalImplementation::TABLE_SCAN:
			case NativePhysicalImplementation::FILTER:
			case NativePhysicalImplementation::PROJECTION:
			case NativePhysicalImplementation::HASH_JOIN:
			case NativePhysicalImplementation::NESTED_LOOP_JOIN:
			case NativePhysicalImplementation::CROSS_PRODUCT:
				break;
			default:
				throw NotImplementedException("Native implementation has no direct physical extraction yet");
			}
			result->local_operator = memo.GetOperatorSnapshot(plan.expression).CopyOperatorWithoutChildren();
			result->scan_program = recipe.scan_program;
		}
		const auto &groups = memo.GetChildGroups(plan.physical_expression);
		if (groups.size() != plan.children.size()) {
			throw InternalException("Native physical selection child arity does not match its expression");
		}
		for (idx_t i = 0; i < groups.size(); i++) {
			if (!plan.children[i]) {
				throw InternalException("Missing native selection child");
			}
			result->children.push_back(
			    ExtractPhysicalNode(plan.enforcer ? raw_group : groups[i], *plan.children[i], depth + 1));
		}
		const auto output = memo.GetOutputLayout(raw_group, [&] { budget.RecordMandatoryWork(); });
		for (idx_t slot = 0; slot < output.GetColumnCount(); slot++) {
			budget.RecordMandatoryWork();
			result->output_bindings.push_back(output.GetBinding(slot));
			result->output_types.push_back(output.GetType(slot));
		}
		active.erase(plan);
		CheckCurrent();
		return result;
	}

	MemoBinding Bind(GroupId raw_group, const CostContext &plan, idx_t depth) {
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
		auto &op = memo.GetOperatorSnapshot(plan.expression).GetOperator();
		TableIndex cte;
		if (op.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
			cte = op.Cast<LogicalMaterializedCTE>().table_index;
		} else if (op.type == LogicalOperatorType::LOGICAL_CTE_REF) {
			auto id = op.Cast<LogicalCTERef>().cte_index;
			auto owner = cte_producers.find(id);
			auto input = std::find_if(plan.key.inputs.cte_plans.begin(), plan.key.inputs.cte_plans.end(),
			                          [&](const CTEPlanInput &entry) { return entry.cte == id; });
			if (owner == cte_producers.end() || input == plan.key.inputs.cte_plans.end() ||
			    !(owner->second == *input)) {
				throw InternalException("Native CTE query retained a different selected producer");
			}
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
			if (cte.IsValid() && i == 1) {
				if (!cte_producers.emplace(cte, CTEPlanInput {cte, plan.children[0], plan.input.cte_policy}).second) {
					throw InternalException("Native selection has ambiguous CTE producers");
				}
			}
			binding.children.push_back(Bind(groups[i], *plan.children[i], depth + 1));
			if (cte.IsValid() && i == 1) {
				cte_producers.erase(cte);
			}
		}
		active.erase(plan);
		return binding;
	}

	void Index(const MemoBinding &binding, const CostContext &plan) {
		budget.RecordMandatoryWork();
		selected_nodes.emplace(binding, plan);
		reference<const CostContext> base(plan);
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
		reference<const CostContext> base = entry->second;
		vector<reference<const CostContext>> enforcers;
		while (base.get().enforcer) {
			budget.RecordMandatoryWork();
			enforcers.push_back(base);
			base = *base.get().children[0];
		}
		const auto &base_recipe = provider.GetRecipe(base.get().implementation);
		if (base_recipe.limited_distinct_program) {
			limited_distinct_programs.emplace(*logical, base_recipe.limited_distinct_program);
		}
		if (base_recipe.table_in_out_program) {
			table_in_out_programs.emplace(*logical, base_recipe.table_in_out_program);
		}
		if (base_recipe.scan_program) {
			scan_programs.emplace(*logical, base_recipe.scan_program);
		}
		if (logical->type == LogicalOperatorType::LOGICAL_LIMIT) {
			if (base.get().children.size() != 1 || !base.get().children[0]) {
				throw InternalException("Selected LIMIT diagnostic has an invalid child");
			}
			offset_warnings.emplace(*logical, logical->Cast<LogicalLimit>().RequiresOffsetOrderWarning(
			                                      base.get().children[0]->properties.preserve_source_order));
		}
		logical->estimated_cardinality = base_recipe.estimated_cardinality;
		logical->has_estimated_cardinality = true;
		if (base_recipe.aggregate_program) {
			if (logical->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY || binding.children.size() != 1) {
				throw InternalException("Selected aggregate metadata has a different operator layout");
			}
			auto child = selected_outputs.find(binding.children[0]);
			const auto &original = memo.GetOperatorSnapshot(base.get().expression).GetChildOutputBindings()[0];
			if (child == selected_outputs.end() || child->second.size() != original.size()) {
				throw InternalException("Selected aggregate metadata lost its child output mapping");
			}
			column_binding_map_t<ColumnBinding> replacements;
			for (idx_t i = 0; i < original.size(); i++) {
				budget.RecordMandatoryWork();
				replacements.emplace(original[i], child->second[i]);
			}
			auto expressions = base_recipe.aggregate_program->Copy();
			if (expressions.size() != logical->expressions.size()) {
				throw InternalException("Selected aggregate metadata has a different expression count");
			}
			for (idx_t i = 0; i < expressions.size(); i++) {
				budget.RecordMandatoryWork();
				if (!expressions[i]->GetReturnType().EqualsIncludingCollation(
				        logical->expressions[i]->GetReturnType())) {
					throw InternalException("Selected aggregate metadata changed its return type");
				}
				ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
				    expressions[i], [&](BoundColumnRefExpression &reference, unique_ptr<Expression> &slot) {
					    budget.RecordMandatoryWork();
					    auto found = replacements.find(reference.Binding());
					    if (reference.Depth() || found == replacements.end()) {
						    throw InternalException("Selected aggregate metadata contains a foreign input binding");
					    }
					    slot = reference.WithBinding(found->second);
				    });
			}
			logical->expressions = std::move(expressions);
		}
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
		if (base_recipe.implementation == NativePhysicalImplementation::WINDOW) {
			if (!base_recipe.window_program) {
				throw InternalException("Selected Window has no frozen native program");
			}
			window_programs.emplace(*logical, base_recipe.window_program);
		}
		if (base_recipe.implementation == NativePhysicalImplementation::SAMPLE ||
		    base_recipe.implementation == NativePhysicalImplementation::SAMPLE_SCAN) {
			if (!base_recipe.sample_program) {
				throw InternalException("Selected SAMPLE has no frozen native program");
			}
			sample_programs.emplace(*logical, base_recipe.sample_program);
		}
		if (base_recipe.implementation == NativePhysicalImplementation::MATERIALIZED_CTE) {
			if (!base_recipe.cte_parameters ||
			    base_recipe.cte_parameters->execution_policy != base.get().input.cte_policy) {
				throw InternalException("Selected CTE has inconsistent frozen execution policy");
			}
			cte_parameters.emplace(*logical, base_recipe.cte_parameters);
		}
		implementations.emplace(*logical, base_recipe.implementation);
		single_sources.emplace(*logical, base.get().properties.single_source);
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
			single_sources.emplace(*order, plan.properties.single_source);
			logical = std::move(order);
		}
		auto bindings = logical->GetColumnBindings();
		vector<ColumnBinding> outputs;
		for (auto position : positions) {
			budget.RecordMandatoryWork();
			if (position >= bindings.size()) {
				throw InternalException("Selected node has an invalid output position");
			}
			outputs.push_back(bindings[position]);
		}
		selected_outputs.emplace(binding, std::move(outputs));
	}

	void FreezeBoundaryPrograms(ClientContext &context, LogicalOperator &logical) {
		vector<NativeTopKeyPair> pairs;
		if (!GroupByTopKey::DescribeExistingPairs(logical, pairs, [&]() { budget.RecordMandatoryWork(); })) {
			throw InternalException("Selected native graph contains an unpaired TopKey filter");
		}
		for (auto &pair : pairs) {
			reference<LogicalOperator> node = logical;
			for (auto index : pair.filter_path) {
				budget.RecordMandatoryWork();
				node = *node.get().children[index];
			}
			auto &filter = node.get().Cast<LogicalTopKeyFilter>();
			auto program = make_shared_ptr<NativeTopKeyRecipe>(context, filter, pair.dynamic_filter_candidate);
			program->Bind(context, filter);
			top_key_programs.emplace(node, std::move(program));
		}
		vector<pair<reference<LogicalOperator>, idx_t>> pending {{logical, 0}};
		idx_t count = 0;
		while (!pending.empty()) {
			budget.RecordMandatoryWork();
			auto entry = pending.back();
			pending.pop_back();
			if (++count > 100000 || entry.second >= 1000) {
				throw InvalidInputException("Native boundary program freezing limit exceeded");
			}
			auto &node = entry.first.get();
			if (node.type == LogicalOperatorType::LOGICAL_TOP_N) {
				auto &topn = node.Cast<LogicalTopN>();
				auto program = make_shared_ptr<NativeTopNRecipe>(context, topn);
				program->Bind(context, topn);
				top_n_programs.emplace(node, std::move(program));
			}
			for (auto &child : node.children) {
				pending.emplace_back(*child, entry.second + 1);
			}
		}
	}

	bool Collect(LogicalOperator &logical, vector<idx_t> path, vector<NativePhysicalPlanRecipe> &recipes, idx_t &count,
	             idx_t &warning_count) {
		budget.RecordMandatoryWork();
		if (path.size() >= 1000 || ++count > 100000) {
			throw InvalidInputException("Native selection construction graph limit exceeded");
		}
		auto entry = implementations.find(logical);
		if (entry == implementations.end()) {
			throw InternalException("Missing native selection construction recipe");
		}
		auto recipe_index = recipes.size();
		recipes.push_back({path, entry->second});
		auto warning = offset_warnings.find(logical);
		if ((warning != offset_warnings.end() && warning->second) ||
		    (logical.type == LogicalOperatorType::LOGICAL_TOP_N && logical.Cast<LogicalTopN>().warn_unordered_offset)) {
			warning_count++;
		}
		auto program = window_programs.find(logical);
		if (program != window_programs.end()) {
			recipes.back().window_program = program->second;
		}
		auto top_key = top_key_programs.find(logical);
		if (top_key != top_key_programs.end()) {
			recipes.back().top_key_program = top_key->second;
		}
		auto topn = top_n_programs.find(logical);
		if (topn != top_n_programs.end()) {
			recipes.back().top_n_program = topn->second;
		}
		auto sample = sample_programs.find(logical);
		if (sample != sample_programs.end()) {
			recipes.back().sample_program = sample->second;
		}
		auto limited = limited_distinct_programs.find(logical);
		if (limited != limited_distinct_programs.end()) {
			recipes.back().limited_distinct_program = limited->second;
		}
		auto table_in_out = table_in_out_programs.find(logical);
		if (table_in_out != table_in_out_programs.end()) {
			recipes.back().table_in_out_program = table_in_out->second;
		}
		auto scan = scan_programs.find(logical);
		if (scan != scan_programs.end()) {
			recipes.back().scan_program = scan->second;
		}
		auto cte = cte_parameters.find(logical);
		if (cte != cte_parameters.end()) {
			recipes.back().cte_parameters = cte->second;
		}
		bool child_single_source = false;
		for (idx_t i = 0; i < logical.children.size(); i++) {
			auto child_path = path;
			child_path.push_back(i);
			auto single_source = Collect(*logical.children[i], std::move(child_path), recipes, count, warning_count);
			if (!i) {
				child_single_source = single_source;
			}
		}
		auto proof = single_sources.find(logical);
		if (proof != single_sources.end()) {
			recipes[recipe_index].single_source = proof->second;
		} else if (entry->second == NativePhysicalImplementation::PROJECTION && logical.children.size() == 1) {
			recipes[recipe_index].single_source = child_single_source;
		} else {
			throw InternalException("Missing native selection source capability");
		}
		return recipes[recipe_index].single_source;
	}
};
} // namespace

unique_ptr<NativeSelectedPhysicalNode>
NativePlanSelection::ExtractPhysicalTree(const Memo &memo, GroupId root, const CostContext &selected,
                                         const NativePhysicalCandidateProvider &provider, SearchBudget &budget) {
	NativeSelectionExtractor extractor(memo, provider, budget);
	return extractor.ExtractPhysicalTree(root, selected);
}

NativeSelectedPlan NativePlanSelection::Extract(const Memo &memo, GroupId root, const CostContext &selected,
                                                const NativePhysicalCandidateProvider &provider, SearchBudget &budget,
                                                Binder &binder) {
	NativeSelectionExtractor extractor(memo, provider, budget);
	return extractor.Extract(root, selected, binder);
}
} // namespace duckdb
