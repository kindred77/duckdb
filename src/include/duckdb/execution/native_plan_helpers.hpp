//===----------------------------------------------------------------------===//
//
//                         DuckDB
//
// duckdb/execution/native_plan_helpers.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/arena_linked_list.hpp"
#include "duckdb/common/helper.hpp"
#include "duckdb/planner/logical_tokens.hpp"

namespace duckdb {
class ClientContext;
class LogicalOperator;
class PhysicalOperator;
class PhysicalPlan;
class PhysicalPlanGenerator;

void ResolveNativePlanBindings(ClientContext &context, LogicalOperator &logical);
unique_ptr<PhysicalPlan> FinishNativePlan(ClientContext &context, unique_ptr<PhysicalPlan> plan, PhysicalOperator &root,
                                          idx_t cardinality);

PhysicalOperator &BuildNativeProjection(PhysicalPlanGenerator &generator, LogicalProjection &op,
                                        PhysicalOperator &child);
PhysicalOperator &BuildNativeFilter(PhysicalPlanGenerator &generator, LogicalFilter &op, PhysicalOperator &child);
PhysicalOperator &BuildNativeOrder(PhysicalPlanGenerator &generator, LogicalOrder &op, PhysicalOperator &child);
PhysicalOperator &BuildNativeUnnest(PhysicalPlanGenerator &generator, LogicalUnnest &op, PhysicalOperator &child);
PhysicalOperator &BuildNativeCrossProduct(PhysicalPlanGenerator &generator, LogicalCrossProduct &op,
                                          PhysicalOperator &left, PhysicalOperator &right);
PhysicalOperator &BuildNativeSetOperation(ClientContext &context, PhysicalPlanGenerator &generator,
                                          LogicalSetOperation &op,
                                          const ArenaLinkedList<reference<PhysicalOperator>> &children);
} // namespace duckdb
