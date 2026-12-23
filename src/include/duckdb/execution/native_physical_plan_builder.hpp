//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/execution/native_physical_plan_builder.hpp
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/optimizer/cbo/native_implementation.hpp"

namespace duckdb {
//! Constructs an already selected graph using the native planner's arena and lifecycle.
class NativePhysicalPlanBuilder {
	friend class CBOPlanTranslator;

private:
	static unique_ptr<PhysicalPlan> Finish(PhysicalPlanGenerator &generator, PhysicalOperator &root, idx_t cardinality);
	static PhysicalOperator &CreateSelectedPlan(PhysicalPlanGenerator &generator, cbo::PhysicalExpression &node);
	static PhysicalOperator &CreateSelectedPlanInternal(PhysicalPlanGenerator &generator,
	                                                    cbo::PhysicalExpression &node);
};
} // namespace duckdb
