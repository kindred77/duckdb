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
	static PhysicalOperator &BuildSelectedJoin(PhysicalPlanGenerator &generator, LogicalComparisonJoin &join,
	                                           NativePhysicalImplementation implementation, PhysicalOperator &left,
	                                           PhysicalOperator &right);
	static PhysicalOperator &BuildSelectedAggregate(PhysicalPlanGenerator &generator, LogicalAggregate &aggregate,
	                                                NativePhysicalImplementation implementation,
	                                                PhysicalOperator &child,
	                                                optional_ptr<const NativeLimitedDistinctPlan> limited = nullptr,
	                                                vector<idx_t> required_bits = {},
	                                                vector<column_t> partition_columns = {});
};
} // namespace duckdb
