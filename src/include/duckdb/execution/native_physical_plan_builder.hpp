//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/execution/native_physical_plan_builder.hpp
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/optimizer/cbo/operators/native_implementation.hpp"

namespace duckdb {
enum class DebugVectorVerification : uint8_t;
//! Constructs an already selected graph using the native planner's arena and lifecycle.
class NativePhysicalPlanBuilder {
	friend class CBOPlanTranslator;

private:
	explicit NativePhysicalPlanBuilder(DebugVectorVerification verification) : verification(verification) {
	}
	const DebugVectorVerification verification;
	unique_ptr<PhysicalPlan> Finish(PhysicalPlanGenerator &generator, PhysicalOperator &root, idx_t cardinality);
	PhysicalOperator &CreateSelectedPlan(PhysicalPlanGenerator &generator, cbo::PhysicalExpression &node);
	PhysicalOperator &CreateSelectedPlanInternal(PhysicalPlanGenerator &generator, cbo::PhysicalExpression &node);
};
} // namespace duckdb
