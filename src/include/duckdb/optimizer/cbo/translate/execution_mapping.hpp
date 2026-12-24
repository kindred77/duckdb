#pragma once

#include "duckdb/optimizer/cbo/operators/physical_plan.hpp"

namespace duckdb {
class ClientContext;
class LogicalOperator;
class PhysicalOperator;
class PhysicalPlan;
class PhysicalPlanGenerator;

namespace cbo {

class SelectionBindings;
struct ExtractedOccurrence;
struct EnforcedOccurrence;
struct ReboundOccurrence;
class BindingValidation;

//! Scoped mappings open inputs only after installing producer state in the target arena.
struct TranslationInputs {
	idx_t arity;
	std::function<duckdb::PhysicalOperator &(idx_t)> child;
	std::function<unique_ptr<duckdb::PhysicalPlan>(idx_t)> independent;
};
//! One mapping per implementation. Occurrence state is owned by the sealed binding.
class ExecutionMapping {
public:
	using Inputs = vector<reference<duckdb::PhysicalOperator>>;
	virtual ~ExecutionMapping() = default;
	//! Fused inputs describe coverage but have no separate execution objects.
	virtual bool CoversInputs() const {
		return false;
	}

	//! Attach local decisions before visiting children, then install expressions in rebound coordinates.
	virtual void Extract(const ExtractedOccurrence &) const {
	}
	virtual void BindEnforcer(const EnforcedOccurrence &) const {
		throw InternalException("Selected operator has no enforcer mapping");
	}
	virtual void Rebind(const ReboundOccurrence &) const {
	}
	virtual bool RequiresInputLayout() const {
		return false;
	}

	//! Validate the complete logical view before binding any occurrence.
	virtual void Validate(BindingValidation &validation, PhysicalExpression &node, LogicalOperator &logical) const = 0;
	virtual void Seal(ClientContext &context, PhysicalExpression &expression) const = 0;
	virtual duckdb::PhysicalOperator &Construct(ClientContext &context, PhysicalPlanGenerator &generator,
	                                            PhysicalBinding &binding, const TranslationInputs &inputs) const = 0;
};

class DirectExecutionMapping : public ExecutionMapping {
public:
	duckdb::PhysicalOperator &Construct(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &binding, const TranslationInputs &source) const final {
		Inputs inputs;
		if (!CoversInputs()) {
			inputs.reserve(source.arity);
			for (idx_t i = 0; i < source.arity; i++) {
				inputs.emplace_back(source.child(i));
			}
		}
		return Translate(context, generator, binding, inputs);
	}

protected:
	virtual duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                            PhysicalBinding &binding, const Inputs &inputs) const = 0;
};

} // namespace cbo
} // namespace duckdb
