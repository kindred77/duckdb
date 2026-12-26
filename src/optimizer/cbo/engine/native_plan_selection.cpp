#include "duckdb/optimizer/join_filter_pushdown_optimizer.hpp"
#include "duckdb/planner/logical_plan_verifier.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/common/enums/physical_operator_type.hpp"
#include "../translate/selection_bindings.hpp"
#include "duckdb/optimizer/cbo/translate/execution_mapping.hpp"
#include "duckdb/optimizer/cbo/operators/physical_statement.hpp"
#include "duckdb/planner/operator/logical_recursive_cte.hpp"
#include "duckdb/optimizer/cbo/engine/native_plan_selection.hpp"
#include "duckdb/optimizer/cbo/operators/physical_expression.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_fragment.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/binder.hpp"

namespace duckdb {
namespace {
void PlanGroupedPrefixFilter(LogicalComparisonJoin &join, SearchBudget &budget) {
	if (!join.filter_pushdown || join.join_type != JoinType::INNER || join.conditions.size() != 1 ||
	    !join.conditions[0].IsComparison() || join.conditions[0].GetComparisonType() != ExpressionType::COMPARE_EQUAL ||
	    !join.conditions[0].GetRHS().GetReturnType().IsIntegral() ||
	    join.children[0]->type != LogicalOperatorType::LOGICAL_GET) {
		return;
	}
	reference<LogicalOperator> input = *join.children[1];
	while (input.get().type == LogicalOperatorType::LOGICAL_PROJECTION && input.get().children.size() == 1) {
		budget.RecordMandatoryWork();
		input = *input.get().children.front();
	}
	auto &build = input.get();
	if (build.type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY || build.children.size() != 1 ||
	    !build.has_estimated_cardinality || !build.estimated_cardinality ||
	    !build.children[0]->has_estimated_cardinality) {
		return;
	}
	// For a dense probe key, allow at most one extra key per eliminated build row.
	auto rows_per_group = build.children[0]->estimated_cardinality / build.estimated_cardinality;
	while (rows_per_group > 1) {
		join.filter_pushdown->max_prefix_shift++;
		rows_per_group >>= 1;
	}
}

struct NativeLogicalViewEntry {
	optional_ptr<const LogicalOperator> logical;
	LogicalOperatorType type;
};

unique_ptr<LogicalOperator> TakeLogicalTree(cbo::PhysicalExpression &selected, idx_t depth, idx_t &nodes,
                                            const std::function<void()> &checkpoint,
                                            optional_ptr<vector<NativeLogicalViewEntry>> entries = nullptr) {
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
		leaf.get().children.push_back(TakeLogicalTree(*child, depth + 1, nodes, checkpoint, entries));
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

bool UsesSetInputPositions(LogicalOperatorType type) {
	return type == LogicalOperatorType::LOGICAL_PIVOT || type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE ||
	       type == LogicalOperatorType::LOGICAL_UNION || type == LogicalOperatorType::LOGICAL_EXCEPT ||
	       type == LogicalOperatorType::LOGICAL_INTERSECT;
}

class NativeSelectionExtractor {
public:
	NativeSelectionExtractor(const Memo &memo, const SelectionCatalog &provider, SearchBudget &budget,
	                         NativeSelectionPurpose purpose)
	    : memo(memo), provider(provider), budget(budget), purpose(purpose), memo_version(memo.GetVersion()),
	      provider_version(provider.GetVersion()), statistics_version(provider.GetStatisticsVersion()),
	      selection_depth_limit(MinValue<idx_t>(1000, memo.GetMaximumDepth())),
	      selection_node_limit(MinValue<idx_t>(100000, memo.GetMaximumNodes())) {
	}

	unique_ptr<cbo::PhysicalExpression> ExtractPhysicalTree(GroupId root, const CostContext &selected,
	                                                        optional_ptr<Binder> binder,
	                                                        optional_ptr<Optimizer> join_filters, bool verify) {
		if (binder && purpose == NativeSelectionPurpose::EXECUTION) {
			offer = cbo::GetOperatorOffer(binder->context);
		}
		stage = selected.key->stage;
		if (!stage.IsValid()) {
			throw InternalException("Native selection has an invalid search stage");
		}
		idx_t deepest_node = 0;
		JoinFilterPushdownOptimizer::SelectedTargets endpoints;
		auto tree = ExtractPhysicalNode(root, selected, 0, deepest_node, binder, join_filters ? &endpoints : nullptr);
		if (binder) {
			tree = RestoreLayout(std::move(tree), *binder, deepest_node);
			if (!bounds.Empty() || has_join || verify) {
				auto checkpoint = [&]() {
					budget.RecordMandatoryWork();
				};
				tree = NativePlanSelection::WithLogicalView(
				    std::move(tree),
				    [&](LogicalOperator &logical) {
					    bounds.Bind(binder->context, logical, checkpoint);
					    if (has_join) {
						    JoinFilterPushdownOptimizer pushdown(*join_filters, endpoints);
						    pushdown.Optimize(logical);
						    for (auto &entry : endpoints) {
							    checkpoint();
							    if (entry.first.get().type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
								    PlanGroupedPrefixFilter(entry.first.get().Cast<LogicalComparisonJoin>(), budget);
							    }
						    }
					    }
					    if (verify) {
						    LogicalPlanVerifier::Verify(binder->context, logical);
					    }
				    },
				    checkpoint);
			}
		}
		CheckCurrent();
		return tree;
	}

private:
	const Memo &memo;
	const SelectionCatalog &provider;
	SearchBudget &budget;
	const NativeSelectionPurpose purpose;
	idx_t memo_version;
	idx_t provider_version;
	StatisticsVersion statistics_version;
	const idx_t selection_depth_limit;
	const idx_t selection_node_limit;
	SearchStageId stage;
	idx_t nodes = 0;
	cbo::SelectedBounds bounds;
	cbo::OperatorOffer offer;
	bool has_join = false;
	reference_set_t<const CostContext> active;
	unordered_map<TableIndex, NativeSelectedCTEBinding> physical_cte_producers;

	// Trial pricing is local to the winning operation. It cannot change the selected physical tree.
	void SelectTrial(cbo::PhysicalExpression &node, const CostContext &plan) const {
		if (!offer.registration || node.children.empty() || !node.children[0]->known_rows.IsValid()) {
			return;
		}
		auto &binding = NativeBinding(node);
		using Implementation = NativePhysicalImplementation;
		const auto target = offer.registration->type;
		switch (binding.implementation) {
		case Implementation::HASH_JOIN: {
			const auto &conditions = binding.local_operator->Cast<LogicalComparisonJoin>().conditions;
			if (target != PhysicalOperatorType::HASH_JOIN || conditions.size() != 1 || !conditions[0].IsComparison() ||
			    conditions[0].GetComparisonType() != ExpressionType::COMPARE_EQUAL ||
			    conditions[0].GetLHS().GetReturnType() != LogicalType::INTEGER) {
				return;
			}
			break;
		}
		case Implementation::PROJECTION:
			if (plan.input.operation == CostOperation::PASS_THROUGH || target != PhysicalOperatorType::PROJECTION) {
				return;
			}
			break;
		case Implementation::UNGROUPED_AGGREGATE:
		case Implementation::HASH_AGGREGATE:
		case Implementation::PERFECT_HASH_AGGREGATE:
		case Implementation::PARTITIONED_AGGREGATE:
			if (target != PhysicalOperatorType::PROJECTION &&
			    !(target == PhysicalOperatorType::UNGROUPED_AGGREGATE &&
			      binding.implementation == Implementation::UNGROUPED_AGGREGATE)) {
				return;
			}
			break;
		default:
			return;
		}
		if (offer.cheaper(node.children[0]->known_rows.GetIndex())) {
			binding.registration = offer.registration;
		}
	}

	void CheckCurrent() const {
		budget.CheckInterrupt();
		if (memo.GetVersion() != memo_version || provider.GetVersion() != provider_version ||
		    !(provider.GetStatisticsVersion() == statistics_version)) {
			throw InternalException("Stale native selection source or provider");
		}
	}

	cbo::PhysicalExpressionHandle ValidateSelection(GroupId raw_group, const CostContext &plan) {
		budget.RecordMandatoryWork();
		CheckCurrent();
		if (plan.key->group != memo.ResolveGroup(raw_group) || plan.key->implementations != provider_version ||
		    !(plan.key->statistics == statistics_version)) {
			throw InternalException("Native selection belongs to a different context or provider");
		}
		if (!plan.IsExecutable() || !plan.properties.Satisfies(plan.key->required, plan.key->environment.topology)) {
			throw InternalException("Infeasible native selection");
		}
		if (plan.key->stage != stage) {
			throw InternalException("Native selection mixes search stages");
		}
		auto validate = [&](const NativeStatisticsSnapshot &statistics) {
			budget.RecordMandatoryWork();
			if (!(statistics.version == statistics_version) || statistics.group != plan.key->group ||
			    !statistics.HasCurrentGroup(memo, budget) ||
			    statistics.bindings != memo.GetOriginalOutputBindings(plan.key->group)) {
				throw InternalException("Native selection statistics do not match their context");
			}
		};
		validate(*plan.statistics);
		if (plan.baseline_statistics != plan.statistics) {
			validate(*plan.baseline_statistics);
		}
		return cbo::PhysicalExpressionHandle(memo, plan);
	}

	const NativeCandidateParameters &ValidateImplementation(const CostContext &plan,
	                                                        const PhysicalExpressionDescriptor &physical,
	                                                        const vector<GroupId> &groups) {
		auto &recipe = provider.GetParameters(plan);
		if (recipe.expression != plan.expression ||
		    memo.ResolveGroup(memo.GetExpressionGroup(plan.expression)) != plan.key->group ||
		    plan.enforcer != !recipe.enforced_order.keys.empty()) {
			throw InternalException("Native selection does not match its frozen implementation parameters");
		}
		if (physical.implementation != recipe.physical_operator || physical.enforcer != plan.enforcer ||
		    !(physical.order == recipe.enforced_order)) {
			throw InternalException("Native selection does not match its physical Memo expression");
		}
		if (plan.enforcer) {
			if (groups.size() != 1 || memo.ResolveGroup(groups[0]) != plan.key->group) {
				throw InternalException("Native enforcer has invalid physical Memo children");
			}
		} else if (recipe.implementation == NativePhysicalImplementation::PUBLISHED) {
			if (recipe.definition != physical.op || !physical.op->TryCast<cbo::PublishedOperator>() ||
			    groups != physical.op->TryCast<cbo::PublishedOperator>()->Inputs(memo, plan.expression)) {
				throw InternalException("Changed physical publication or coverage");
			}
		} else if (!recipe.definition ||
		           (recipe.definition != physical.op && !recipe.definition->Matches(*physical.op))) {
			throw InternalException("Native selection has different physical operator parameters");
		} else if (groups != memo.GetChildGroups(plan.expression)) {
			throw InternalException("Native selection has different physical Memo children");
		}
		return recipe;
	}

	unique_ptr<cbo::PhysicalExpression>
	ExtractPhysicalNode(GroupId raw_group, const CostContext &plan, idx_t depth, idx_t &deepest_node,
	                    optional_ptr<Binder> binder,
	                    optional_ptr<JoinFilterPushdownOptimizer::SelectedTargets> endpoints) {
		const auto handle = ValidateSelection(raw_group, plan);
		const auto &physical = handle.Descriptor();
		const auto &groups = handle.ChildGroups();
		const auto &recipe = ValidateImplementation(plan, physical, groups);
		if (depth >= selection_depth_limit || ++nodes > selection_node_limit) {
			throw InvalidInputException("Native selection extraction limit exceeded");
		}
		if (!active.insert(plan).second) {
			throw InternalException("Cyclic native selection");
		}
		deepest_node = depth;
		auto result = MakeNativeExpression(physical.op, physical.implementation_version);
		auto &binding = NativeBinding(*result);
		binding.implementation = recipe.implementation;
		binding.physical_operator = recipe.physical_operator;
		result->source_stage = plan.key->stage.index;
		result->source_cost_context = plan.id.index;
		result->estimated_cardinality = recipe.estimated_cardinality;
		result->known_rows = plan.statistics->rows;
		result->selected_cost = plan.cost.total;
		result->enforcer = plan.enforcer;
		if (plan.properties.native_source_order &&
		    (plan.properties.native_source_batch_index || plan.properties.source_batch_index)) {
			result->sources =
			    PhysicalSourceCapabilities {*plan.properties.native_source_order, plan.properties.source_batch_index};
		}
		result->single_source = plan.properties.single_source;
		if (!plan.enforcer) {
			binding.local_operator = memo.GetOperatorSnapshot(plan.expression).CopyOperatorWithoutChildren();
			if (recipe.implementation == NativePhysicalImplementation::PUBLISHED) {
				const auto &path = recipe.definition->TryCast<cbo::PublishedOperator>()->path;
				for (idx_t i = 1; i < path.size(); i++) {
					budget.RecordMandatoryWork();
					binding.covered.push_back(memo.GetOperatorSnapshot(path[i]).CopyOperatorWithoutChildren());
				}
			}
			if (recipe.parameters) {
				binding.parameters = recipe.parameters->Extract();
			}
		}
		if (!result->mapping) {
			throw InternalException("Missing selected physical mapping");
		}
		result->mapping->Extract({*result, plan, recipe, bounds, purpose, budget});
		if (binding.implementation == NativePhysicalImplementation::STAGED_FILTER) {
			endpoints = nullptr;
		}
		TableIndex cte_id;
		TableIndex cte_instance;
		optional_ptr<const NativeCTEParameters> cte_parameters;
		bool positional_input = false;
		if (binding.local_operator) {
			auto &logical = *binding.local_operator;
			positional_input =
			    UsesSetInputPositions(logical.type) || logical.type == LogicalOperatorType::LOGICAL_SECURE_VIEW ||
			    logical.type == LogicalOperatorType::LOGICAL_WINDOW || result->mapping->RequiresInputLayout();
			if (logical.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
				auto &cte = logical.Cast<LogicalMaterializedCTE>();
				cte_parameters = binding.Require<NativeCTEParameters>();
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
			}
		}
		for (idx_t i = 0; i < groups.size(); i++) {
			if (!plan.children[i]) {
				throw InternalException("Missing native selection child");
			}
			const auto &selected_child = handle.SelectedChild(i);
			idx_t child_depth;
			auto take_child = [&]() {
				return ExtractPhysicalNode(plan.enforcer ? raw_group : groups[i], selected_child, depth + 1,
				                           child_depth, binder, endpoints);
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
				const auto mapping =
				    memo.GetSlotMapping(plan.key->group, raw_group, [&]() { budget.RecordMandatoryWork(); });
				result->mapping->BindEnforcer({*result, recipe, mapping, budget});
			} else {
				BindSelectedLayout(*result, plan.expression, raw_group, recipe, *binder, cte_instance);
			}
			CheckOutputLayout(*result);
			SelectTrial(*result, plan);
			if (endpoints) {
				auto &op = *binding.local_operator;
				switch (binding.implementation) {
				case NativePhysicalImplementation::TABLE_SCAN:
					if (!op.Cast<LogicalGet>().has_pushed_projection) {
						const auto &source = memo.GetOperatorSnapshot(plan.expression).GetOperator();
						endpoints->emplace(op, source.has_estimated_cardinality ? source.estimated_cardinality : 0);
					}
					break;
				case NativePhysicalImplementation::HASH_JOIN:
				case NativePhysicalImplementation::IE_JOIN:
				case NativePhysicalImplementation::PIECEWISE_MERGE_JOIN:
				case NativePhysicalImplementation::NESTED_LOOP_JOIN:
					endpoints->emplace(op, 0);
					has_join = true;
					break;
				default:
					break;
				}
			}
		}
		active.erase(plan);
		CheckCurrent();
		return result;
	}

	void BindSelectedCTEReference(const CostContext &plan, LogicalCTERef &reference) {
		auto producer = physical_cte_producers.find(reference.cte_index);
		if (producer != physical_cte_producers.end()) {
			for (const auto &input : plan.key->inputs.cte_plans) {
				budget.RecordMandatoryWork();
				if (input == producer->second.selection) {
					reference.cte_index = producer->second.instance;
					return;
				}
			}
		}
		throw InternalException("Native CTE query retained a different selected producer");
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
			node.mapping->Rebind({logical, recipe, replacements, budget});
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
		const auto family = NativeFamily(NativePhysicalImplementation::PROJECTION);
		auto layout = MakeNativeExpression(make_shared_ptr<cbo::PhysicalLayout>(family, root->output_positions));
		NativeBinding(*layout).physical_operator = family;
		NativeBinding(*layout).implementation = NativePhysicalImplementation::PROJECTION;
		layout->layout = true;
		layout->enforcer = false;
		layout->source_stage = root->source_stage;
		layout->source_cost_context = DConstants::INVALID_INDEX;
		layout->estimated_cardinality = root->estimated_cardinality;
		layout->selected_cost = root->selected_cost;
		layout->sources = root->sources;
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

unique_ptr<cbo::PhysicalExpression> NativePlanSelection::ExtractPhysicalTree(
    const Memo &memo, GroupId root, const CostContext &selected, const SelectionCatalog &provider, SearchBudget &budget,
    optional_ptr<Binder> binder, NativeSelectionPurpose purpose, optional_ptr<Optimizer> join_filters, bool verify) {
	NativeSelectionExtractor extractor(memo, provider, budget, purpose);
	return extractor.ExtractPhysicalTree(root, selected, binder, join_filters, verify);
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
	if (!root) {
		throw InternalException("Native selected logical view has no root");
	}
	idx_t nodes = 0;
	vector<NativeLogicalViewEntry> entries;
	auto logical = TakeLogicalTree(*root, 0, nodes, checkpoint, entries);
	inspect(*logical);
	idx_t position = 0;
	RestoreLogicalView(*root, std::move(logical), entries, position, checkpoint);
	return root;
}

} // namespace duckdb
