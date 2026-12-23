#pragma once

#include "duckdb/optimizer/cbo/physical_plan.hpp"

namespace duckdb {
class ClientContext;
class PhysicalOperator;
class PhysicalPlanGenerator;

namespace cbo {

//! One mapping per implementation. Occurrence state is owned by the sealed binding.
class ExecutionMapping {
public:
	using Inputs = vector<reference<duckdb::PhysicalOperator>>;
	virtual ~ExecutionMapping() = default;
	//! Fused inputs describe coverage but have no separate execution objects.
	virtual bool CoversInputs() const {
		return false;
	}

	virtual void Seal(ClientContext &context, PhysicalExpression &expression) const = 0;
	virtual duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                            PhysicalBinding &binding, const Inputs &inputs) const = 0;
};

} // namespace cbo
} // namespace duckdb
