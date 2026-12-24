#pragma once
#include "duckdb/optimizer/cbo/engine/native_plan_selection.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"

namespace duckdb {
inline unique_ptr<PhysicalPlan> SealAndTranslate(ClientContext &context, unique_ptr<cbo::PhysicalExpression> root,
                                                 optional_ptr<LogicalDependencyList> dependencies = nullptr) {
	cbo::PhysicalPlan plan;
	plan.root = std::move(root);
	return CBOPlanTranslator::Translate(context, NativePlanSelection::Seal(context, std::move(plan)), dependencies);
}
} // namespace duckdb
