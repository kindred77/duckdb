#pragma once

#include "duckdb/optimizer/cbo/physical_plan.hpp"

namespace duckdb {
class ClientContext;
class LogicalOperator;
class PhysicalOperator;
class PhysicalPlanGenerator;

namespace cbo {

class BindingValidation;

//! One mapping per implementation. Occurrence state is owned by the sealed binding.
class ExecutionMapping {
public:
	using Inputs = vector<reference<duckdb::PhysicalOperator>>;
	virtual ~ExecutionMapping() = default;
	//! Fused inputs describe coverage but have no separate execution objects.
	virtual bool CoversInputs() const {
		return false;
	}

	//! Validate the complete logical view before binding any occurrence.
	virtual void Validate(BindingValidation &validation, PhysicalExpression &node, LogicalOperator &logical) const = 0;
	virtual void Seal(ClientContext &context, PhysicalExpression &expression) const = 0;
	virtual duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                            PhysicalBinding &binding, const Inputs &inputs) const = 0;
};

} // namespace cbo
} // namespace duckdb
