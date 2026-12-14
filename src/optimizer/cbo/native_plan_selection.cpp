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
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"

namespace duckdb {
namespace {
using NativeViewNodeObserver = std::function<void(NativeSelectedPhysicalNode &, LogicalOperator &)>;

struct NativeLogicalViewEntry {
	optional_ptr<const LogicalOperator> logical;
	LogicalOperatorType type;
};

unique_ptr<LogicalOperator> TakeLogicalTree(NativeSelectedPhysicalNode &selected, idx_t depth, idx_t &nodes,
                                            const std::function<void()> &checkpoint,
                                            optional_ptr<vector<NativeLogicalViewEntry>> entries = nullptr,
                                            const NativeViewNodeObserver &observe = {}) {
	checkpoint();
	if (depth >= 1000 || ++nodes > 100000) {
		throw InvalidInputException("Native selected logical view limit exceeded");
	}
	auto logical = std::move(selected.local_operator);
	if (!logical || !logical->children.empty()) {
		throw InternalException("Native selected node has no available local operator");
	}
	if (entries) {
		entries->push_back({*logical, logical->type});
	}
	if (observe) {
		observe(selected, *logical);
	}
	logical->children.reserve(selected.children.size());
	for (auto &child : selected.children) {
		if (!child) {
			throw InternalException("Native selected logical view has a missing child");
		}
		logical->children.push_back(TakeLogicalTree(*child, depth + 1, nodes, checkpoint, entries, observe));
	}
	return logical;
}

void RestoreLogicalView(NativeSelectedPhysicalNode &selected, unique_ptr<LogicalOperator> logical,
                        const vector<NativeLogicalViewEntry> &entries, idx_t &position,
                        const std::function<void()> &checkpoint) {
	checkpoint();
	const auto &entry = entries.at(position++);
	if (!logical || logical.get() != entry.logical.get() || logical->type != entry.type ||
	    logical->children.size() != selected.children.size()) {
		throw InternalException("Native selected logical view changed operator structure");
	}
	for (idx_t slot = 0; slot < selected.children.size(); slot++) {
		RestoreLogicalView(*selected.children[slot], std::move(logical->children[slot]), entries, position, checkpoint);
	}
	logical->children.clear();
	selected.local_operator = std::move(logical);
}

unique_ptr<NativeSelectedPhysicalNode> RunNativeLogicalView(unique_ptr<NativeSelectedPhysicalNode> root,
                                                            const std::function<void(LogicalOperator &)> &inspect,
                                                            const std::function<void()> &checkpoint,
                                                            const NativeViewNodeObserver &observe = {}) {
	if (!root) {
		throw InternalException("Native selected logical view has no root");
	}
	idx_t nodes = 0;
	vector<NativeLogicalViewEntry> entries;
	auto logical = TakeLogicalTree(*root, 0, nodes, checkpoint, entries, observe);
	inspect(*logical);
	idx_t position = 0;
	RestoreLogicalView(*root, std::move(logical), entries, position, checkpoint);
	return root;
}

struct SelectedBoundaryNode {
	reference<NativeSelectedPhysicalNode> selected;
	reference<LogicalOperator> logical;
};

struct NativeSelectedCTEBinding {
	CTEPlanInput selection;
	TableIndex instance;
};

class NativeSelectedCTEScope {
public:
	NativeSelectedCTEScope(unordered_map<TableIndex, NativeSelectedCTEBinding> &bindings, CTEPlanInput producer,
	                       TableIndex instance)
	    : bindings(bindings), original(producer.cte) {
		if (!bindings.emplace(original, NativeSelectedCTEBinding {std::move(producer), instance}).second) {
			throw InternalException("Native selection has ambiguous CTE producers");
		}
	}
	~NativeSelectedCTEScope() {
		bindings.erase(original);
	}
	NativeSelectedCTEScope(const NativeSelectedCTEScope &) = delete;
	NativeSelectedCTEScope &operator=(const NativeSelectedCTEScope &) = delete;

private:
	unordered_map<TableIndex, NativeSelectedCTEBinding> &bindings;
	TableIndex original;
};

NativeSelectedProgram CopySelectedProgram(const NativePhysicalCandidateRecipe &recipe) {
	switch (recipe.implementation) {
	case NativePhysicalImplementation::TABLE_SCAN:
		return recipe.scan_program;
	case NativePhysicalImplementation::STAGED_TABLE_SCAN:
	case NativePhysicalImplementation::STAGED_FILTER:
		if (!recipe.scan_program) {
			throw InternalException("Missing frozen staged source program");
		}
		return recipe.scan_program;
	case NativePhysicalImplementation::MATERIALIZED_CTE:
		return recipe.cte_parameters;
	case NativePhysicalImplementation::WINDOW:
		if (!recipe.window_program) {
			throw InternalException("Selected Window has no frozen native program");
		}
		return recipe.window_program;
	case NativePhysicalImplementation::SAMPLE:
	case NativePhysicalImplementation::SAMPLE_SCAN:
		if (!recipe.sample_program) {
			throw InternalException("Selected SAMPLE has no frozen native program");
		}
		return recipe.sample_program;
	case NativePhysicalImplementation::TABLE_IN_OUT:
		if (!recipe.table_in_out_program) {
			throw InternalException("Missing frozen native table-in-out program");
		}
		return recipe.table_in_out_program;
	case NativePhysicalImplementation::LIMITED_DISTINCT:
		if (!recipe.limited_distinct_program) {
			throw InternalException("Missing frozen native LimitedDistinct program");
		}
		return recipe.limited_distinct_program;
	default:
		return std::monostate();
	}
}

bool UsesSetInputPositions(LogicalOperatorType type) {
	return type == LogicalOperatorType::LOGICAL_UNION || type == LogicalOperatorType::LOGICAL_EXCEPT ||
	       type == LogicalOperatorType::LOGICAL_INTERSECT;
}

void InstallAggregateProgram(LogicalOperator &logical, const NativePhysicalCandidateRecipe &recipe,
                             const column_binding_map_t<ColumnBinding> &replacements, SearchBudget &budget) {
	if (recipe.aggregate_program) {
		if (logical.type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			throw InternalException("Selected aggregate metadata has a different operator layout");
		}
		auto expressions = recipe.aggregate_program->Copy();
		if (expressions.size() != logical.expressions.size()) {
			throw InternalException("Selected aggregate metadata has a different expression count");
		}
		for (idx_t i = 0; i < expressions.size(); i++) {
			budget.RecordMandatoryWork();
			if (!expressions[i]->GetReturnType().EqualsIncludingCollation(logical.expressions[i]->GetReturnType())) {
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
		logical.expressions = std::move(expressions);
	}
	if (recipe.implementation == NativePhysicalImplementation::PERFECT_HASH_AGGREGATE) {
		auto &aggregate = logical.Cast<LogicalAggregate>();
		if (aggregate.groups.size() != recipe.group_statistics.size()) {
			throw InternalException("Selected perfect hash group statistics mismatch");
		}
		aggregate.group_stats.clear();
		for (auto &stats : recipe.group_statistics) {
			budget.RecordMandatoryWork();
			aggregate.group_stats.push_back(make_uniq<BaseStatistics>(stats->Copy()));
		}
	}
}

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

	unique_ptr<NativeSelectedPhysicalNode> ExtractPhysicalTree(GroupId root, const CostContext &selected,
	                                                           optional_ptr<Binder> binder) {
		stage = selected.key.stage;
		if (!stage.IsValid()) {
			throw InternalException("Native selection has an invalid search stage");
		}
		idx_t deepest_node = 0;
		auto tree = ExtractPhysicalNode(root, selected, 0, deepest_node, binder);
		if (binder) {
			tree = RestoreLayout(std::move(tree), *binder, deepest_node);
			if (needs_boundary_programs) {
				tree = BindSelectedBoundaries(binder->context, std::move(tree));
			}
		}
		CheckCurrent();
		return tree;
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
	bool needs_boundary_programs = false;
	reference_set_t<const CostContext> active;
	unordered_map<TableIndex, CTEPlanInput> cte_producers;
	unordered_map<TableIndex, NativeSelectedCTEBinding> physical_cte_producers;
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

	unique_ptr<NativeSelectedPhysicalNode> ExtractPhysicalNode(GroupId raw_group, const CostContext &plan, idx_t depth,
	                                                           idx_t &deepest_node, optional_ptr<Binder> binder) {
		const auto &recipe = CheckPlan(raw_group, plan);
		if (depth >= selection_depth_limit || ++nodes > selection_node_limit) {
			throw InvalidInputException("Native selection extraction limit exceeded");
		}
		if (!active.insert(plan).second) {
			throw InternalException("Cyclic native selection");
		}
		deepest_node = depth;
		auto result = make_uniq<NativeSelectedPhysicalNode>();
		result->implementation = recipe.implementation;
		result->physical_operator = recipe.physical_operator;
		result->source_stage = plan.key.stage.index;
		result->source_cost_context = plan.id.index;
		result->estimated_cardinality = recipe.estimated_cardinality;
		result->selected_cost = plan.cost.total;
		result->enforcer = plan.enforcer;
		result->single_source = plan.properties.single_source;
		if (plan.enforcer) {
			for (const auto &key : recipe.enforced_keys) {
				budget.RecordMandatoryWork();
				result->enforced_keys.push_back(key.Copy());
			}
		} else {
			result->local_operator = memo.GetOperatorSnapshot(plan.expression).CopyOperatorWithoutChildren();
			result->program = CopySelectedProgram(recipe);
		}
		TableIndex cte_id;
		TableIndex cte_instance;
		optional_ptr<const NativeCTEParameters> cte_parameters;
		bool positional_input = false;
		if (result->local_operator) {
			auto &logical = *result->local_operator;
			positional_input = UsesSetInputPositions(logical.type) ||
			                   logical.type == LogicalOperatorType::LOGICAL_WINDOW ||
			                   recipe.implementation == NativePhysicalImplementation::TABLE_IN_OUT;
			if (logical.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
				auto &cte = logical.Cast<LogicalMaterializedCTE>();
				cte_parameters = std::get<shared_ptr<const NativeCTEParameters>>(result->program);
				if (!cte_parameters || cte_parameters->execution_policy != plan.input.cte_policy) {
					throw InternalException("Native selection has inconsistent CTE execution policy");
				}
				cte_id = cte.table_index;
				if (!cte_id.IsValid()) {
					throw InternalException("Native selected CTE has no producer identity");
				}
				cte_instance = binder ? binder->GenerateTableIndex() : cte_id;
				cte.table_index = cte_instance;
				cte.filter_dependency.reset();
			} else if (logical.type == LogicalOperatorType::LOGICAL_CTE_REF) {
				BindSelectedCTEReference(plan, logical.Cast<LogicalCTERef>());
			} else if (logical.type == LogicalOperatorType::LOGICAL_LIMIT) {
				if (plan.children.size() != 1 || !plan.children[0]) {
					throw InternalException("Selected LIMIT diagnostic has an invalid child");
				}
				result->warn_unordered_offset = logical.Cast<LogicalLimit>().RequiresOffsetOrderWarning(
				    plan.children[0]->properties.preserve_source_order);
			} else if (logical.type == LogicalOperatorType::LOGICAL_TOP_N) {
				needs_boundary_programs = true;
				result->warn_unordered_offset = logical.Cast<LogicalTopN>().warn_unordered_offset;
			} else if (logical.type == LogicalOperatorType::LOGICAL_TOP_KEY_FILTER) {
				needs_boundary_programs = true;
			}
		}
		const auto &groups = memo.GetChildGroups(plan.physical_expression);
		if (groups.size() != plan.children.size()) {
			throw InternalException("Native physical selection child arity does not match its expression");
		}
		for (idx_t i = 0; i < groups.size(); i++) {
			if (!plan.children[i]) {
				throw InternalException("Missing native selection child");
			}
			idx_t child_depth;
			auto take_child = [&]() {
				return ExtractPhysicalNode(plan.enforcer ? raw_group : groups[i], *plan.children[i], depth + 1,
				                           child_depth, binder);
			};
			unique_ptr<NativeSelectedPhysicalNode> child;
			if (cte_id.IsValid() && i == 1) {
				NativeSelectedCTEScope scope(physical_cte_producers, {cte_id, plan.children[0], plan.input.cte_policy},
				                             cte_instance);
				child = take_child();
			} else {
				child = take_child();
			}
			if (binder && (positional_input || (cte_parameters && i == 0))) {
				child = RestoreLayout(std::move(child), *binder, child_depth);
			}
			if (binder && cte_parameters && i == 0) {
				const auto &types = child->local_operator->types;
				const auto &frozen = cte_parameters->producer_types;
				if (types.size() != frozen.size()) {
					throw InternalException("Native selected CTE changed its producer column count");
				}
				for (idx_t slot = 0; slot < types.size(); slot++) {
					budget.RecordMandatoryWork();
					if (!types[slot].EqualsIncludingCollation(frozen[slot])) {
						throw InternalException("Native selected CTE changed a producer output type");
					}
				}
			}
			deepest_node = MaxValue(deepest_node, child_depth);
			result->children.push_back(std::move(child));
		}
		const auto output = memo.GetOutputLayout(raw_group, [&] { budget.RecordMandatoryWork(); });
		for (idx_t slot = 0; slot < output.GetColumnCount(); slot++) {
			budget.RecordMandatoryWork();
			result->output_bindings.push_back(output.GetBinding(slot));
			result->output_types.push_back(output.GetType(slot));
		}
		if (binder) {
			if (plan.enforcer) {
				BindSelectedOrder(*result, plan.key.group, raw_group, recipe.enforced_order);
			} else {
				BindSelectedLayout(*result, plan.expression, raw_group, recipe, *binder);
			}
			CheckOutputLayout(*result);
		}
		active.erase(plan);
		CheckCurrent();
		return result;
	}

	unique_ptr<NativeSelectedPhysicalNode> BindSelectedBoundaries(ClientContext &context,
	                                                              unique_ptr<NativeSelectedPhysicalNode> root) {
		reference_map_t<const LogicalTopKeyFilter, SelectedBoundaryNode> top_keys;
		vector<SelectedBoundaryNode> top_ns;
		auto record = [&](NativeSelectedPhysicalNode &selected, LogicalOperator &logical) {
			if (logical.type == LogicalOperatorType::LOGICAL_TOP_KEY_FILTER) {
				top_keys.emplace(logical.Cast<LogicalTopKeyFilter>(), SelectedBoundaryNode {selected, logical});
			} else if (logical.type == LogicalOperatorType::LOGICAL_TOP_N) {
				top_ns.push_back({selected, logical});
			}
		};
		auto checkpoint = [&]() {
			budget.RecordMandatoryWork();
		};
		auto bind = [&](LogicalOperator &logical) {
			if (!top_keys.empty()) {
				vector<NativeTopKeyPair> pairs;
				if (!GroupByTopKey::DescribeExistingPairs(logical, pairs, checkpoint, false)) {
					throw InternalException("Selected native graph contains an unpaired TopKey filter");
				}
				for (auto &pair : pairs) {
					checkpoint();
					auto &entry = top_keys.at(*pair.filter);
					auto &filter = entry.logical.get().Cast<LogicalTopKeyFilter>();
					auto program = make_shared_ptr<NativeTopKeyRecipe>(context, filter, pair.dynamic_filter_candidate);
					program->Bind(context, filter);
					entry.selected.get().program = std::move(program);
				}
			}
			for (auto &entry : top_ns) {
				checkpoint();
				auto &top = entry.logical.get().Cast<LogicalTopN>();
				auto program = make_shared_ptr<NativeTopNRecipe>(context, top);
				program->Bind(context, top);
				entry.selected.get().program = std::move(program);
			}
		};
		return RunNativeLogicalView(std::move(root), bind, checkpoint, record);
	}

	void BindSelectedCTEReference(const CostContext &plan, LogicalCTERef &reference) {
		auto producer = physical_cte_producers.find(reference.cte_index);
		if (producer != physical_cte_producers.end()) {
			for (const auto &input : plan.key.inputs.cte_plans) {
				budget.RecordMandatoryWork();
				if (input == producer->second.selection) {
					reference.cte_index = producer->second.instance;
					return;
				}
			}
		}
		throw InternalException("Native CTE query retained a different selected producer");
	}

	void BindSelectedOrder(NativeSelectedPhysicalNode &node, GroupId canonical, GroupId raw_group,
	                       const OrderSpec &specification) {
		if (node.implementation != NativePhysicalImplementation::ORDER ||
		    specification.keys.size() != node.enforced_keys.size()) {
			throw InternalException("Native selected order has invalid keys");
		}
		const auto &input = *node.children[0];
		const auto mapping = memo.GetSlotMapping(canonical, raw_group, [&]() { budget.RecordMandatoryWork(); });
		for (idx_t i = 0; i < node.enforced_keys.size(); i++) {
			budget.RecordMandatoryWork();
			auto &key = node.enforced_keys[i];
			const auto source_slot = specification.keys[i].slot;
			const auto position = input.output_positions.at(mapping.GetTarget(source_slot));
			ExpressionIterator::VisitExpressionClassMutable(
			    key.expression, ExpressionClass::BOUND_COLUMN_REF, [&](unique_ptr<Expression> &expression) {
				    budget.RecordMandatoryWork();
				    auto &column = expression->Cast<BoundColumnRefExpression>();
				    if (column.Depth() ||
				        column.Binding() != ColumnBinding(TableIndex(0), ProjectionIndex(source_slot))) {
					    throw InternalException("Invalid normalized native selection sort binding");
				    }
				    expression = column.WithBinding(input.bound_outputs.at(position));
			    });
		}
		node.local_operator = make_uniq<LogicalOrder>(std::move(node.enforced_keys));
		node.bound_outputs = NativeRuleFragment::ResolveLocalLayout(
		    *node.local_operator, {{input.local_operator->types, input.bound_outputs}});
		node.output_positions = input.output_positions;
		node.local_operator->SetEstimatedCardinality(node.estimated_cardinality);
	}

	void BindSelectedLayout(NativeSelectedPhysicalNode &node, GroupExpressionId expression, GroupId raw_group,
	                        const NativePhysicalCandidateRecipe &recipe, Binder &binder) {
		const auto &snapshot = memo.GetOperatorSnapshot(expression);
		auto &logical = *node.local_operator;
		const bool set_positions = UsesSetInputPositions(logical.type);
		if (set_positions && !logical.expressions.empty()) {
			throw InternalException("Native set operation has unexpected scalar expressions");
		}
		column_binding_map_t<ColumnBinding> replacements;
		vector<NativeRuleFragment::LocalInputLayout> inputs;
		for (idx_t input = 0; input < node.children.size(); input++) {
			const auto &child = *node.children[input];
			const auto &expected = snapshot.GetChildOutputBindings()[input];
			const auto &expected_types = snapshot.GetChildOutputTypes()[input];
			if (expected.size() != child.output_positions.size() || expected_types.size() != expected.size()) {
				throw InternalException("Native selected input has a different number of output columns");
			}
			bool preserves_order = true;
			for (idx_t slot = 0; slot < expected.size(); slot++) {
				budget.RecordMandatoryWork();
				auto position = child.output_positions[slot];
				if (!child.local_operator->types.at(position).EqualsIncludingCollation(expected_types[slot])) {
					throw InternalException("Native selected input changed its output type");
				}
				if (!set_positions) {
					const auto binding = child.bound_outputs.at(position);
					const auto inserted = replacements.emplace(expected[slot], binding);
					if (!inserted.second && inserted.first->second != binding) {
						throw InternalException("Native selected input has ambiguous column bindings");
					}
				}
				preserves_order = preserves_order && position == slot;
			}
			NativeRuleFragment::RebindProjectionMap(logical, input, child.output_positions, preserves_order);
			inputs.push_back({child.local_operator->types, child.bound_outputs});
		}
		auto checkpoint = [&]() {
			budget.RecordMandatoryWork();
		};
		const auto instances =
		    NativeRuleFragment::RebindLocalOperator(logical, binder, replacements, inputs.empty(), checkpoint);
		InstallAggregateProgram(logical, recipe, replacements, budget);
		node.bound_outputs = NativeRuleFragment::ResolveLocalLayout(logical, inputs);
		const auto positions = NativeRuleFragment::ResolveOutputPositions(
		    snapshot.GetOutputBindings(), node.bound_outputs, false,
		    [&](ColumnBinding original) {
			    return NativeRuleFragment::RemapOutputBinding(logical.type, original, replacements, instances);
		    },
		    checkpoint);
		const auto owner = memo.GetExpressionGroup(expression);
		const auto mapping = memo.GetSlotMapping(raw_group, owner, checkpoint);
		for (idx_t slot = 0; slot < node.output_bindings.size(); slot++) {
			checkpoint();
			node.output_positions.push_back(positions.at(mapping.GetTarget(slot)));
		}
		logical.SetEstimatedCardinality(node.estimated_cardinality);
	}

	void CheckOutputLayout(const NativeSelectedPhysicalNode &node) {
		const auto &types = node.local_operator->types;
		if (types.size() != node.bound_outputs.size() || node.output_positions.size() != node.output_types.size()) {
			throw InternalException("Native selected layout has an invalid column count");
		}
		for (idx_t slot = 0; slot < node.output_positions.size(); slot++) {
			budget.RecordMandatoryWork();
			if (!node.output_types[slot].EqualsIncludingCollation(types.at(node.output_positions[slot]))) {
				throw InternalException("Native selected layout changed an output type");
			}
		}
	}

	unique_ptr<NativeSelectedPhysicalNode> RestoreLayout(unique_ptr<NativeSelectedPhysicalNode> root, Binder &binder,
	                                                     idx_t &deepest_node) {
		bool identity = root->output_positions.size() == root->bound_outputs.size();
		for (idx_t slot = 0; identity && slot < root->output_positions.size(); slot++) {
			budget.RecordMandatoryWork();
			identity = root->output_positions[slot] == slot;
		}
		if (identity) {
			return root;
		}
		if (++nodes > selection_node_limit || ++deepest_node >= selection_depth_limit) {
			throw InvalidInputException("Native selection layout limit exceeded");
		}
		auto layout = make_uniq<NativeSelectedPhysicalNode>();
		layout->implementation = NativePhysicalImplementation::PROJECTION;
		layout->layout = true;
		layout->enforcer = false;
		layout->source_stage = root->source_stage;
		layout->source_cost_context = DConstants::INVALID_INDEX;
		layout->estimated_cardinality = root->estimated_cardinality;
		layout->selected_cost = root->selected_cost;
		layout->single_source = root->single_source;
		layout->local_operator =
		    NativeRuleFragment::CreateLayoutProjection(binder, root->local_operator->types, root->bound_outputs,
		                                               root->output_positions, [&]() { budget.RecordMandatoryWork(); });
		layout->bound_outputs = NativeRuleFragment::ResolveLocalLayout(
		    *layout->local_operator, {{root->local_operator->types, root->bound_outputs}});
		layout->output_bindings = root->output_bindings;
		layout->output_types = root->output_types;
		for (idx_t slot = 0; slot < layout->output_types.size(); slot++) {
			budget.RecordMandatoryWork();
			layout->output_positions.push_back(slot);
		}
		layout->local_operator->SetEstimatedCardinality(layout->estimated_cardinality);
		layout->children.push_back(std::move(root));
		CheckOutputLayout(*layout);
		return layout;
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
		column_binding_map_t<ColumnBinding> aggregate_inputs;
		if (base_recipe.aggregate_program) {
			if (binding.children.size() != 1) {
				throw InternalException("Selected aggregate metadata has a different operator layout");
			}
			auto child = selected_outputs.find(binding.children[0]);
			const auto &original = memo.GetOperatorSnapshot(base.get().expression).GetChildOutputBindings()[0];
			if (child == selected_outputs.end() || child->second.size() != original.size()) {
				throw InternalException("Selected aggregate metadata lost its child output mapping");
			}
			for (idx_t i = 0; i < original.size(); i++) {
				budget.RecordMandatoryWork();
				aggregate_inputs.emplace(original[i], child->second[i]);
			}
		}
		InstallAggregateProgram(*logical, base_recipe, aggregate_inputs, budget);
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
                                         const NativePhysicalCandidateProvider &provider, SearchBudget &budget,
                                         optional_ptr<Binder> binder) {
	NativeSelectionExtractor extractor(memo, provider, budget);
	return extractor.ExtractPhysicalTree(root, selected, binder);
}

unique_ptr<LogicalOperator> NativePlanSelection::ConsumeLogicalTree(unique_ptr<NativeSelectedPhysicalNode> root,
                                                                    const std::function<void()> &checkpoint) {
	if (!root) {
		throw InternalException("Native selected logical tree has no root");
	}
	idx_t nodes = 0;
	return TakeLogicalTree(*root, 0, nodes, checkpoint);
}

unique_ptr<NativeSelectedPhysicalNode>
NativePlanSelection::WithLogicalView(unique_ptr<NativeSelectedPhysicalNode> root,
                                     const std::function<void(LogicalOperator &)> &inspect,
                                     const std::function<void()> &checkpoint) {
	return RunNativeLogicalView(std::move(root), inspect, checkpoint);
}

unique_ptr<NativeSelectedPhysicalNode> NativePlanSelection::WithLogicalView(
    unique_ptr<NativeSelectedPhysicalNode> root,
    const std::function<void(NativeSelectedPhysicalNode &, LogicalOperator &)> &inspect,
    const std::function<void()> &checkpoint) {
	if (!root) {
		throw InternalException("Native selected logical view has no root");
	}
	auto &selected = *root;
	return RunNativeLogicalView(
	    std::move(root), [&](LogicalOperator &op) { inspect(selected, op); }, checkpoint);
}

NativeSelectedPlan NativePlanSelection::Extract(const Memo &memo, GroupId root, const CostContext &selected,
                                                const NativePhysicalCandidateProvider &provider, SearchBudget &budget,
                                                Binder &binder) {
	NativeSelectionExtractor extractor(memo, provider, budget);
	return extractor.Extract(root, selected, binder);
}
} // namespace duckdb
