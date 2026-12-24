#include "binding_validation.hpp"
#include "duckdb/optimizer/cbo/operators/physical_statement.hpp"
#include "duckdb/optimizer/cbo/operators/native_implementation.hpp"
#include "duckdb/planner/logical_operator_repeatability.hpp"
#include "duckdb/planner/operator/logical_recursive_cte.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/common/unordered_set.hpp"

namespace duckdb {
void cbo::ValidateCTEScopes(ClientContext &context, LogicalOperator &logical) {
	vector<pair<reference<LogicalCTE>, optional_idx>> scopes;
	vector<pair<reference<LogicalOperator>, optional_idx>> pending {{logical, optional_idx()}};
	unordered_set<TableIndex> producers;
	while (!pending.empty()) {
		context.InterruptCheck();
		auto entry = pending.back();
		pending.pop_back();
		auto &op = entry.first.get();
		if (op.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE ||
		    op.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE) {
			auto &cte = op.Cast<LogicalCTE>();
			if (!cte.table_index.IsValid() || !producers.insert(cte.table_index).second ||
			    cte.column_count != cte.children[0]->types.size()) {
				throw InvalidInputException("Invalid or duplicate native CTE producer");
			}
			if (op.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE) {
				NativeOperatorSnapshot::ValidateSupportedOperator(op);
				auto &rec = op.Cast<LogicalRecursiveCTE>();
				if (rec.types.size() != rec.column_count || rec.children[1]->types.size() != rec.column_count) {
					throw InvalidInputException("Invalid recursive CTE column count");
				}
				for (idx_t i = 0; i < rec.column_count; i++) {
					context.InterruptCheck();
					if ((rec.key_targets.empty() && !rec.types[i].EqualsIncludingCollation(rec.internal_types[i])) ||
					    !rec.internal_types[i].EqualsIncludingCollation(rec.children[0]->types[i]) ||
					    !rec.internal_types[i].EqualsIncludingCollation(rec.children[1]->types[i])) {
						throw InvalidInputException("Invalid recursive CTE column type");
					}
				}
			}
			auto scope = scopes.size();
			scopes.emplace_back(cte, entry.second);
			pending.emplace_back(*cte.children[1], scope);
			// A nonrecursive producer can read ancestors, but cannot read itself.
			pending.emplace_back(*cte.children[0], entry.second);
			continue;
		}
		if (op.type == LogicalOperatorType::LOGICAL_CTE_REF) {
			auto &consumer = op.Cast<LogicalCTERef>();
			auto scope = entry.second;
			while (scope.IsValid() && scopes[scope.GetIndex()].first.get().table_index != consumer.cte_index) {
				context.InterruptCheck();
				scope = scopes[scope.GetIndex()].second;
			}
			if (!scope.IsValid()) {
				throw InvalidInputException("Native CTE consumer has no visible producer");
			}
			auto &producer = scopes[scope.GetIndex()].first.get();
			if (producer.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE &&
			    consumer.correlated_columns != producer.correlated_columns.size()) {
				throw InvalidInputException("Invalid recursive CTE correlation count");
			}
			if (consumer.is_recurring && (producer.type != LogicalOperatorType::LOGICAL_RECURSIVE_CTE ||
			                              !producer.Cast<LogicalRecursiveCTE>().ref_recurring)) {
				throw InvalidInputException("Invalid recurring CTE reference");
			}
			const auto &types = producer.type == LogicalOperatorType::LOGICAL_RECURSIVE_CTE
			                        ? producer.Cast<LogicalRecursiveCTE>().ReferenceTypes(consumer.is_recurring)
			                        : producer.children[0]->types;
			if (consumer.chunk_types.size() != types.size()) {
				throw InvalidInputException("Native CTE consumer changes its producer layout");
			}
			for (idx_t i = 0; i < types.size(); i++) {
				context.InterruptCheck();
				if (!consumer.chunk_types[i].EqualsIncludingCollation(types[i])) {
					throw InvalidInputException("Native CTE consumer changes its producer column type");
				}
			}
		}
		for (auto &child : op.children) {
			pending.emplace_back(*child, entry.second);
		}
	}
}

void cbo::ValidateDelimScopes(ClientContext &context, LogicalOperator &logical) {
	if (!NativeAdmission::HasValidDelimScopes(context, logical)) {
		throw InvalidInputException("Selected Delim scan is outside its producer scope");
	}
}
void cbo::NativeExecutionMapping::ValidateOrigin(PhysicalExpression &node, LogicalOperator &logical) {
	auto &binding = NativeBinding(node);
	if (!binding.covered.empty()) {
		throw InternalException("Unexpected physical coverage on a native operator");
	}

	if (auto rejection = NativeAdmission::Rejection(logical, binding.implementation, node.children.size())) {
		throw NotImplementedException("%s", rejection);
	}
	// Statement rules own their primary family outside the relational registry.
	if ((node.op->family != NativeFamily(binding.implementation) &&
	     NativeImplementation(node.op->family) != binding.implementation) ||
	    !node.op->AcceptsArity(node.children.size())) {
		throw InternalException("Selected physical operator changed before sealing");
	}
}
void cbo::NativeExecutionMapping::Validate(BindingValidation &preflight, PhysicalExpression &node,
                                           LogicalOperator &logical) const {
	ValidateOrigin(node, logical);
	ValidateLocal(preflight, node, logical);
}

namespace {
bool PreflightSelectedNode(ClientContext &context, cbo::PhysicalExpression &node, LogicalOperator &logical,
                           cbo::BindingValidation &preflight) {
	auto &binding = NativeBinding(node);
	context.InterruptCheck();
	if (!node.op || node.op->family != binding.physical_operator) {
		throw InternalException("Selected physical operator changed before sealing");
	}
	if (auto layout = node.op->TryCast<cbo::PhysicalLayout>()) {
		if (!node.layout || node.children.size() != 1 || layout->positions != node.children[0]->output_positions) {
			throw InternalException("Selected output mapping changed before sealing");
		}
	}
	if (binding.covered.empty() && logical.children.size() != node.children.size()) {
		throw InternalException("Selected physical layout changed during preflight");
	}
	if (!node.mapping) {
		throw InternalException("Missing selected physical mapping");
	}
	node.mapping->Validate(preflight, node, logical);
	bool has_side_effects = false;
	bool repeatable = true;
	reference<LogicalOperator> current(logical);
	for (idx_t depth = 0;; depth++) {
		auto &part = current.get();
		has_side_effects |= part.HasLocalSideEffects();
		repeatable &= ClassifyLogicalOperatorLocalRepeatability(part) == LogicalOperatorRepeatability::REPEATABLE;
		if (depth == binding.covered.size()) {
			break;
		}
		if (part.children.size() != 1) {
			throw InternalException("Invalid physical coverage path");
		}
		current = *part.children.at(0);
	}
	if (current.get().children.size() != node.children.size()) {
		throw InternalException("Selected physical coverage changed before sealing");
	}
	preflight.ancestors.push_back({node, logical});
	for (idx_t slot = 0; slot < node.children.size(); slot++) {
		has_side_effects |=
		    PreflightSelectedNode(context, *node.children[slot], *current.get().children[slot], preflight);
	}
	preflight.ancestors.pop_back();
	node.subtree_has_side_effects = has_side_effects;
	node.repeatable = repeatable && !has_side_effects;
	return has_side_effects;
}
} // namespace

void cbo::BindingValidation::Resolve(LogicalOperator &logical) {
	for (auto check : checks) {
		check.get()(context, logical);
	}
	for (auto &bind : bindings) {
		context.InterruptCheck();
		bind();
	}
	ResolveNativePlanBindings(context, logical);
	for (auto &input : independent_inputs) {
		context.InterruptCheck();
		ResolveNativePlanColumns(context, input.get());
		input.get().estimated_cardinality = input.get().EstimateCardinality(context);
	}
	for (auto &input : prepared_inputs) {
		context.InterruptCheck();
		input.get().estimated_cardinality = input.get().EstimateCardinality(context);
	}
	logical.estimated_cardinality = logical.EstimateCardinality(context);
}

static void FreezeSelectedBindings(ClientContext &context, cbo::PhysicalExpression &node) {
	context.InterruptCheck();
	if (!node.mapping->CoversInputs()) {
		for (auto &child : node.children) {
			FreezeSelectedBindings(context, *child);
		}
	}
	node.mapping->Seal(context, node);
}

cbo::SealedPhysicalPlan NativePlanSelection::Seal(ClientContext &context, cbo::PhysicalPlan plan) {
	auto &selected = plan.root;
	selected = NativePlanSelection::WithLogicalView(
	    std::move(selected),
	    [&](cbo::PhysicalExpression &root, LogicalOperator &logical) {
		    cbo::BindingValidation preflight(context);
		    PreflightSelectedNode(context, root, logical, preflight);
		    preflight.Resolve(logical);
	    },
	    [&]() { context.InterruptCheck(); });
	FreezeSelectedBindings(context, *selected);
	return cbo::SealedPhysicalPlan(context, std::move(plan), NativeRootVerification(context));
}

} // namespace duckdb
