#include "duckdb/optimizer/cbo/operators/physical_statement.hpp"
#include "duckdb/planner/operator/logical_recursive_cte.hpp"
#include "duckdb/execution/top_key_plan.hpp"
#include "duckdb/planner/operator/logical_top_key_filter.hpp"
#include "duckdb/execution/top_n_plan.hpp"
#include "duckdb/optimizer/group_by_top_key.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/execution/sample_plan.hpp"
#include "duckdb/optimizer/cbo/native_plan_selection.hpp"
#include "duckdb/optimizer/cbo/physical_expression.hpp"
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
using NativeViewNodeObserver = std::function<void(cbo::PhysicalExpression &, LogicalOperator &)>;

struct NativeLogicalViewEntry {
	optional_ptr<const LogicalOperator> logical;
	LogicalOperatorType type;
};

unique_ptr<LogicalOperator> TakeLogicalTree(cbo::PhysicalExpression &selected, idx_t depth, idx_t &nodes,
                                            const std::function<void()> &checkpoint,
                                            optional_ptr<vector<NativeLogicalViewEntry>> entries = nullptr,
                                            const NativeViewNodeObserver &observe = {}) {
	checkpoint();
	if (depth >= 1000 || ++nodes > 100000) {
		throw InvalidInputException("Native selected logical view limit exceeded");
	}
	auto logical = std::move(NativeBinding(selected).local_operator);
	if (!logical || !logical->children.empty()) {
		throw InternalException("Native selected node has no available local operator");
	}
	if (entries) {
		entries->push_back({*logical, logical->type});
	}
	if (observe) {
		observe(selected, *logical);
	}
	reference<LogicalOperator> leaf(*logical);
	for (auto &covered : NativeBinding(selected).covered) {
		checkpoint();
		if (!covered || !covered->children.empty() || ++depth >= 1000 || ++nodes > 100000) {
			throw InternalException("Invalid covered logical operator");
		}
		if (entries) {
			entries->push_back({*covered, covered->type});
		}
		leaf.get().children.push_back(std::move(covered));
		leaf = *leaf.get().children[0];
	}
	leaf.get().children.reserve(selected.children.size());
	for (auto &child : selected.children) {
		if (!child) {
			throw InternalException("Native selected logical view has a missing child");
		}
		leaf.get().children.push_back(TakeLogicalTree(*child, depth + 1, nodes, checkpoint, entries, observe));
	}
	return logical;
}

void RestoreLogicalView(cbo::PhysicalExpression &selected, unique_ptr<LogicalOperator> logical,
                        const vector<NativeLogicalViewEntry> &entries, idx_t &position,
                        const std::function<void()> &checkpoint) {
	checkpoint();
	const auto &entry = entries.at(position++);
	if (!logical || logical.get() != entry.logical.get() || logical->type != entry.type ||
	    logical->children.size() != selected.children.size()) {
		throw InternalException("Native selected logical view changed operator structure");
	}
	reference<LogicalOperator> leaf(*logical);
	for (auto &covered : NativeBinding(selected).covered) {
		checkpoint();
		const auto &item = entries.at(position++);
		covered = std::move(leaf.get().children.at(0));
		leaf.get().children.clear();
		if (!covered || covered.get() != item.logical.get() || covered->type != item.type ||
		    covered->children.size() != 1) {
			throw InternalException("Changed covered logical operator");
		}
		leaf = *covered;
	}
	for (idx_t slot = 0; slot < selected.children.size(); slot++) {
		RestoreLogicalView(*selected.children[slot], std::move(leaf.get().children[slot]), entries, position,
		                   checkpoint);
	}
	leaf.get().children.clear();
	NativeBinding(selected).local_operator = std::move(logical);
}

unique_ptr<cbo::PhysicalExpression> RunNativeLogicalView(unique_ptr<cbo::PhysicalExpression> root,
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
	reference<cbo::PhysicalExpression> selected;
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

NativeSelectedProgram CopySelectedProgram(const NativeCandidateParameters &parameters) {
	switch (parameters.implementation) {
	case NativePhysicalImplementation::FILTER:
		if (auto choice = parameters.GetProgram<cbo::FilterImplementation>()) {
			return choice;
		}
		return std::monostate();
	case NativePhysicalImplementation::TABLE_SCAN:
		return parameters.GetProgram<TableScanPlan>();
	case NativePhysicalImplementation::LOOKUP_TABLE_SCAN:
	case NativePhysicalImplementation::STAGED_TABLE_SCAN:
	case NativePhysicalImplementation::STAGED_FILTER: {
		auto program = parameters.GetProgram<TableScanPlan>();
		if (!program) {
			throw InternalException("Missing frozen staged source program");
		}
		return program;
	}
	case NativePhysicalImplementation::MATERIALIZED_CTE:
		return parameters.GetProgram<NativeCTEParameters>();
	case NativePhysicalImplementation::ASOF_LOOP_JOIN: {
		auto program = parameters.GetProgram<NativeAsOfLoopPlan>();
		if (!program) {
			throw InternalException("Selected ASOF loop has no bound aggregates");
		}
		return program;
	}
	case NativePhysicalImplementation::WINDOW: {
		auto program = parameters.GetProgram<NativeWindowRecipe>();
		if (!program) {
			throw InternalException("Selected Window has no frozen native program");
		}
		return program;
	}
	case NativePhysicalImplementation::SAMPLE:
	case NativePhysicalImplementation::SAMPLE_SCAN: {
		auto program = parameters.GetProgram<NativeSampleRecipe>();
		if (!program) {
			throw InternalException("Selected SAMPLE has no frozen native program");
		}
		return program;
	}
	case NativePhysicalImplementation::TABLE_IN_OUT: {
		auto program = parameters.GetProgram<NativeTableInOutInputPlan>();
		if (!program) {
			throw InternalException("Missing frozen native table-in-out program");
		}
		return program;
	}
	case NativePhysicalImplementation::LIMITED_DISTINCT: {
		auto program = parameters.GetProgram<NativeLimitedDistinctPlan>();
		if (!program) {
			throw InternalException("Missing frozen native LimitedDistinct program");
		}
		return program;
	}
	default:
		return std::monostate();
	}
}

bool UsesSetInputPositions(LogicalOperatorType type) {
	return type == LogicalOperatorType::LOGICAL_PIVOT || type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE ||
	       type == LogicalOperatorType::LOGICAL_UNION || type == LogicalOperatorType::LOGICAL_EXCEPT ||
	       type == LogicalOperatorType::LOGICAL_INTERSECT;
}

void InstallAggregateProgram(LogicalOperator &logical, const NativeCandidateParameters &recipe,
                             const column_binding_map_t<ColumnBinding> &replacements, SearchBudget &budget) {
	const auto program = std::get_if<NativeAggregateCandidateProgram>(&recipe.program);
	if (program && program->expressions) {
		if (logical.type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			throw InternalException("Selected aggregate metadata has a different operator layout");
		}
		auto expressions = program->expressions->Copy();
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
		if (!program || aggregate.groups.size() != program->group_statistics.size()) {
			throw InternalException("Selected perfect hash group statistics mismatch");
		}
		aggregate.group_stats.clear();
		for (auto &stats : program->group_statistics) {
			budget.RecordMandatoryWork();
			aggregate.group_stats.push_back(make_uniq<BaseStatistics>(stats->Copy()));
		}
	}
}

class NativeSelectionExtractor {
public:
	NativeSelectionExtractor(const Memo &memo, const NativePhysicalCandidateProvider &provider, SearchBudget &budget,
	                         NativeSelectionPurpose purpose)
	    : memo(memo), provider(provider), budget(budget), purpose(purpose), memo_version(memo.GetVersion()),
	      provider_version(provider.GetVersion()), statistics_version(provider.GetStatisticsVersion()),
	      selection_depth_limit(MinValue<idx_t>(1000, memo.GetMaximumDepth())),
	      selection_node_limit(MinValue<idx_t>(100000, memo.GetMaximumNodes())) {
	}

	unique_ptr<cbo::PhysicalExpression> ExtractPhysicalTree(GroupId root, const CostContext &selected,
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
	const NativeSelectionPurpose purpose;
	idx_t memo_version;
	idx_t provider_version;
	StatisticsVersion statistics_version;
	const idx_t selection_depth_limit;
	const idx_t selection_node_limit;
	SearchStageId stage;
	idx_t nodes = 0;
	bool needs_boundary_programs = false;
	reference_set_t<const CostContext> active;
	unordered_map<TableIndex, NativeSelectedCTEBinding> physical_cte_producers;

	void CheckCurrent() const {
		budget.CheckInterrupt();
		if (memo.GetVersion() != memo_version || provider.GetVersion() != provider_version ||
		    !(provider.GetStatisticsVersion() == statistics_version)) {
			throw InternalException("Stale native selection source or provider");
		}
	}

	const NativeCandidateParameters &CheckPlan(GroupId raw_group, const CostContext &plan) {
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
		auto &recipe = provider.GetParameters(plan);
		if (recipe.expression != plan.expression ||
		    memo.ResolveGroup(memo.GetExpressionGroup(plan.expression)) != plan.key.group ||
		    plan.enforcer != !recipe.enforced_order.keys.empty()) {
			throw InternalException("Native selection does not match its frozen implementation parameters");
		}
		cbo::PhysicalExpressionHandle handle(memo, plan.physical_expression);
		auto &physical = handle.Descriptor();
		if (physical.origin != plan.expression || physical.implementation != recipe.physical_operator ||
		    physical.implementation_version != provider_version || physical.enforcer != plan.enforcer ||
		    !(physical.order == recipe.enforced_order) ||
		    memo.ResolveGroup(memo.GetExpressionGroup(plan.physical_expression)) != plan.key.group) {
			throw InternalException("Native selection does not match its physical Memo expression");
		}
		const auto &physical_children = handle.ChildGroups();
		if (plan.enforcer) {
			if (physical_children.size() != 1 || memo.ResolveGroup(physical_children[0]) != plan.key.group) {
				throw InternalException("Native enforcer has invalid physical Memo children");
			}
		} else if (recipe.publication) {
			if (recipe.publication != physical.op || !physical.op->TryCast<cbo::PublishedOperator>() ||
			    physical_children.size() != 1 ||
			    physical_children[0] != physical.op->TryCast<cbo::PublishedOperator>()->Input(memo, plan.expression)) {
				throw InternalException("Changed physical publication or coverage");
			}
		} else if (physical_children != memo.GetChildGroups(plan.expression)) {
			throw InternalException("Native selection has different physical Memo children");
		}
		return recipe;
	}

	unique_ptr<cbo::PhysicalExpression> ExtractPhysicalNode(GroupId raw_group, const CostContext &plan, idx_t depth,
	                                                        idx_t &deepest_node, optional_ptr<Binder> binder) {
		const auto &recipe = CheckPlan(raw_group, plan);
		if (depth >= selection_depth_limit || ++nodes > selection_node_limit) {
			throw InvalidInputException("Native selection extraction limit exceeded");
		}
		if (!active.insert(plan).second) {
			throw InternalException("Cyclic native selection");
		}
		deepest_node = depth;
		const auto &physical = memo.GetPhysicalExpression(plan.physical_expression);
		auto result = MakeNativeExpression(physical.op, physical.implementation_version);
		NativeBinding(*result).implementation = recipe.implementation;
		NativeBinding(*result).physical_operator = recipe.physical_operator;
		if (recipe.implementation == NativePhysicalImplementation::PROJECTION) {
			NativeBinding(*result).omit_projection = plan.input.operation == CostOperation::PASS_THROUGH;
		}
		result->source_stage = plan.key.stage.index;
		result->source_cost_context = plan.id.index;
		result->estimated_cardinality = recipe.estimated_cardinality;
		result->known_rows = plan.statistics->rows;
		result->selected_cost = plan.cost.total;
		result->enforcer = plan.enforcer;
		result->single_source = plan.properties.single_source;
		if (plan.enforcer) {
			const auto keys = std::get_if<vector<BoundOrderByNode>>(&recipe.program);
			if (!keys || keys->size() != recipe.enforced_order.keys.size()) {
				throw InternalException("Selected native ORDER lost its normalized keys");
			}
			for (const auto &key : *keys) {
				budget.RecordMandatoryWork();
				NativeBinding(*result).enforced_keys.push_back(key.Copy());
			}
		} else {
			NativeBinding(*result).local_operator =
			    memo.GetOperatorSnapshot(plan.expression).CopyOperatorWithoutChildren();
			if (recipe.publication) {
				const auto &path = recipe.publication->TryCast<cbo::PublishedOperator>()->path;
				for (idx_t i = 1; i < path.size(); i++) {
					budget.RecordMandatoryWork();
					NativeBinding(*result).covered.push_back(
					    memo.GetOperatorSnapshot(path[i]).CopyOperatorWithoutChildren());
				}
			}
			NativeBinding(*result).program = CopySelectedProgram(recipe);
		}
		TableIndex cte_id;
		TableIndex cte_instance;
		optional_ptr<const NativeCTEParameters> cte_parameters;
		bool positional_input = false;
		if (NativeBinding(*result).local_operator) {
			auto &logical = *NativeBinding(*result).local_operator;
			positional_input = UsesSetInputPositions(logical.type) ||
			                   logical.type == LogicalOperatorType::LOGICAL_SECURE_VIEW ||
			                   logical.type == LogicalOperatorType::LOGICAL_WINDOW ||
			                   recipe.implementation == NativePhysicalImplementation::TABLE_IN_OUT;
			if (logical.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
				auto &cte = logical.Cast<LogicalMaterializedCTE>();
				cte_parameters = std::get<shared_ptr<const NativeCTEParameters>>(NativeBinding(*result).program);
				if (!cte_parameters || cte_parameters->execution_policy != plan.input.cte_policy ||
				    cte_parameters->direct_grouped_consumers != plan.input.direct_grouped_consumers) {
					throw InternalException("Native selection has inconsistent CTE execution policy");
				}
				cte_id = cte.table_index;
				if (!cte_id.IsValid()) {
					throw InternalException("Native selected CTE has no producer identity");
				}
				cte_instance = binder ? binder->GenerateTableIndex() : cte_id;
				cte.table_index = cte_instance;
				cte.filter_dependency.reset();
			} else if (logical.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE) {
				cte_id = logical.Cast<LogicalRecursiveCTE>().table_index;
				cte_instance = binder ? binder->GenerateTableIndex() : cte_id;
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
		cbo::PhysicalExpressionHandle handle(memo, plan);
		const auto &groups = handle.ChildGroups();
		for (idx_t i = 0; i < groups.size(); i++) {
			if (!plan.children[i]) {
				throw InternalException("Missing native selection child");
			}
			const auto &selected_child = handle.SelectedChild(i);
			idx_t child_depth;
			auto take_child = [&]() {
				return ExtractPhysicalNode(plan.enforcer ? raw_group : groups[i], selected_child, depth + 1,
				                           child_depth, binder);
			};
			unique_ptr<cbo::PhysicalExpression> child;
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
				const auto &types = NativeBinding(*child).local_operator->types;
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
				BindSelectedLayout(*result, plan.expression, raw_group, recipe, *binder, cte_instance);
			}
			CheckOutputLayout(*result);
		}
		active.erase(plan);
		CheckCurrent();
		return result;
	}

	unique_ptr<cbo::PhysicalExpression> BindSelectedBoundaries(ClientContext &context,
	                                                           unique_ptr<cbo::PhysicalExpression> root) {
		reference_map_t<const LogicalTopKeyFilter, SelectedBoundaryNode> top_keys;
		vector<SelectedBoundaryNode> top_ns;
		auto record = [&](cbo::PhysicalExpression &selected, LogicalOperator &logical) {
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
					NativeBinding(entry.selected.get()).program = std::move(program);
				}
			}
			for (auto &entry : top_ns) {
				checkpoint();
				auto &top = entry.logical.get().Cast<LogicalTopN>();
				auto program = make_shared_ptr<NativeTopNRecipe>(context, top);
				program->Bind(context, top);
				NativeBinding(entry.selected.get()).program = std::move(program);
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

	void BindSelectedOrder(cbo::PhysicalExpression &node, GroupId canonical, GroupId raw_group,
	                       const OrderSpec &specification) {
		if (NativeBinding(node).implementation != NativePhysicalImplementation::ORDER ||
		    specification.keys.size() != NativeBinding(node).enforced_keys.size()) {
			throw InternalException("Native selected order has invalid keys");
		}
		const auto &input = *node.children[0];
		const auto mapping = memo.GetSlotMapping(canonical, raw_group, [&]() { budget.RecordMandatoryWork(); });
		for (idx_t i = 0; i < NativeBinding(node).enforced_keys.size(); i++) {
			budget.RecordMandatoryWork();
			auto &key = NativeBinding(node).enforced_keys[i];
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
		NativeBinding(node).local_operator = make_uniq<LogicalOrder>(std::move(NativeBinding(node).enforced_keys));
		node.bound_outputs = NativeRuleFragment::ResolveLocalLayout(
		    *NativeBinding(node).local_operator, {{NativeBinding(input).local_operator->types, input.bound_outputs}});
		node.output_positions = input.output_positions;
		NativeBinding(node).local_operator->SetEstimatedCardinality(node.estimated_cardinality);
	}

	void BindSelectedLayout(cbo::PhysicalExpression &node, GroupExpressionId expression, GroupId raw_group,
	                        const NativeCandidateParameters &recipe, Binder &binder, TableIndex cte_instance) {
		const auto &snapshot = memo.GetOperatorSnapshot(expression);
		auto &logical = *NativeBinding(node).local_operator;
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
				if (!NativeBinding(child).local_operator->types.at(position).EqualsIncludingCollation(
				        expected_types[slot])) {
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
			inputs.push_back({NativeBinding(child).local_operator->types, child.bound_outputs});
		}
		auto checkpoint = [&]() {
			budget.RecordMandatoryWork();
		};
		if (logical.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE) {
			auto &rec = logical.Cast<LogicalRecursiveCTE>();
			for (auto column : ProjectionIndex::GetIndexes(rec.column_count)) {
				checkpoint();
				replacements.emplace(ColumnBinding(rec.table_index, column), ColumnBinding(cte_instance, column));
			}
		}
		for (auto &covered : NativeBinding(node).covered) {
			NativeRuleFragment::RebindLocalOperator(*covered, binder, replacements, false, checkpoint);
			NativeRuleFragment::ResolveLocalLayout(*covered, inputs);
		}
		auto instances =
		    NativeRuleFragment::RebindLocalOperator(logical, binder, replacements, inputs.empty(), checkpoint);
		if (logical.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE) {
			auto &rec = logical.Cast<LogicalRecursiveCTE>();
			instances.emplace(rec.table_index, cte_instance);
			rec.table_index = cte_instance;
		}
		// Sorted execution wrappers flatten ORDER BY into physical arguments that cannot be rebound as SQL.
		if (purpose == NativeSelectionPurpose::EXECUTION) {
			InstallAggregateProgram(logical, recipe, replacements, budget);
		}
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

	void CheckOutputLayout(const cbo::PhysicalExpression &node) {
		const auto &types = NativeBinding(node).local_operator->types;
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

	unique_ptr<cbo::PhysicalExpression> RestoreLayout(unique_ptr<cbo::PhysicalExpression> root, Binder &binder,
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
		const auto family = EncodeNativePhysicalOperator(NativePhysicalImplementation::PROJECTION);
		auto layout = MakeNativeExpression(make_shared_ptr<cbo::PhysicalLayout>(family, root->output_positions));
		NativeBinding(*layout).physical_operator = family;
		NativeBinding(*layout).implementation = NativePhysicalImplementation::PROJECTION;
		layout->layout = true;
		layout->enforcer = false;
		layout->source_stage = root->source_stage;
		layout->source_cost_context = DConstants::INVALID_INDEX;
		layout->estimated_cardinality = root->estimated_cardinality;
		layout->selected_cost = root->selected_cost;
		layout->single_source = root->single_source;
		NativeBinding(*layout).local_operator = NativeRuleFragment::CreateLayoutProjection(
		    binder, NativeBinding(*root).local_operator->types, root->bound_outputs, root->output_positions,
		    [&]() { budget.RecordMandatoryWork(); });
		layout->bound_outputs =
		    NativeRuleFragment::ResolveLocalLayout(*NativeBinding(*layout).local_operator,
		                                           {{NativeBinding(*root).local_operator->types, root->bound_outputs}});
		layout->output_bindings = root->output_bindings;
		layout->output_types = root->output_types;
		for (idx_t slot = 0; slot < layout->output_types.size(); slot++) {
			budget.RecordMandatoryWork();
			layout->output_positions.push_back(slot);
		}
		NativeBinding(*layout).local_operator->SetEstimatedCardinality(layout->estimated_cardinality);
		layout->children.push_back(std::move(root));
		CheckOutputLayout(*layout);
		return layout;
	}
};
} // namespace

unique_ptr<cbo::PhysicalExpression>
NativePlanSelection::ExtractPhysicalTree(const Memo &memo, GroupId root, const CostContext &selected,
                                         const NativePhysicalCandidateProvider &provider, SearchBudget &budget,
                                         optional_ptr<Binder> binder, NativeSelectionPurpose purpose) {
	NativeSelectionExtractor extractor(memo, provider, budget, purpose);
	return extractor.ExtractPhysicalTree(root, selected, binder);
}

unique_ptr<LogicalOperator> NativePlanSelection::ConsumeLogicalTree(unique_ptr<cbo::PhysicalExpression> root,
                                                                    const std::function<void()> &checkpoint) {
	if (!root) {
		throw InternalException("Native selected logical tree has no root");
	}
	idx_t nodes = 0;
	return TakeLogicalTree(*root, 0, nodes, checkpoint);
}

unique_ptr<cbo::PhysicalExpression>
NativePlanSelection::WithLogicalView(unique_ptr<cbo::PhysicalExpression> root,
                                     const std::function<void(LogicalOperator &)> &inspect,
                                     const std::function<void()> &checkpoint) {
	return RunNativeLogicalView(std::move(root), inspect, checkpoint);
}

unique_ptr<cbo::PhysicalExpression>
NativePlanSelection::WithLogicalView(unique_ptr<cbo::PhysicalExpression> root,
                                     const std::function<void(cbo::PhysicalExpression &, LogicalOperator &)> &inspect,
                                     const std::function<void()> &checkpoint) {
	if (!root) {
		throw InternalException("Native selected logical view has no root");
	}
	auto &selected = *root;
	return RunNativeLogicalView(
	    std::move(root), [&](LogicalOperator &op) { inspect(selected, op); }, checkpoint);
}

} // namespace duckdb
