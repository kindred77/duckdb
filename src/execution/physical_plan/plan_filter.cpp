#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/execution/operator/filter/physical_filter.hpp"
#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/optimizer/matcher/expression_matcher.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

namespace duckdb {

static PhysicalOperator &BuildFilterImpl(PhysicalPlanGenerator &generator, LogicalFilter &op, PhysicalOperator &child,
                                         optional_ptr<ClientContext> experiment,
                                         optional_ptr<const selfevol::FilterChoice> choice = nullptr);

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalFilter &op) {
	D_ASSERT(op.children.size() == 1);
	return BuildFilterImpl(*this, op, CreatePlanRecursive(*op.children[0]), &context);
}

PhysicalOperator &BuildNativeFilter(ClientContext &context, PhysicalPlanGenerator &generator, LogicalFilter &op,
                                    PhysicalOperator &child, optional_ptr<const selfevol::FilterChoice> choice) {
	// CBO-selected plans must execute exactly their approved implementation.
	return BuildFilterImpl(generator, op, child, choice ? &context : nullptr, choice);
}

static PhysicalOperator &BuildFilterImpl(PhysicalPlanGenerator &generator, LogicalFilter &op, PhysicalOperator &child,
                                         optional_ptr<ClientContext> experiment,
                                         optional_ptr<const selfevol::FilterChoice> choice) {
	reference<PhysicalOperator> plan = child;
	for (idx_t i = 0; i < op.expressions.size(); i++) {
		if (ExpressionFilter::IsOptionalExpression(*op.expressions[i])) {
			op.expressions.erase_at(i--);
		}
	}
	if (choice && op.expressions.empty()) {
		throw InternalException("Selected filter predicate changed");
	}
	if (!op.expressions.empty()) {
		// create a filter if there is anything to filter
		auto &filter =
		    generator.Make<PhysicalFilter>(plan.get().GetTypes(), std::move(op.expressions), op.estimated_cardinality);
		if (choice) {
			auto &physical = filter.Cast<PhysicalFilter>();
			physical.kernel = selfevol::FilterExperiment::BindChosen(*experiment, *physical.expression, *choice);
		} else if (experiment) {
			auto &physical = filter.Cast<PhysicalFilter>();
			physical.kernel = selfevol::FilterExperiment::Bind(*experiment, *physical.expression);
		}
		filter.children.push_back(plan);
		plan = filter;
	}
	if (op.HasProjectionMap()) {
		// there is a projection map, generate a physical projection
		vector<unique_ptr<Expression>> select_list;
		for (idx_t i = 0; i < op.projection_map.size(); i++) {
			select_list.push_back(make_uniq<BoundReferenceExpression>(op.types[i], op.projection_map[i]));
		}
		auto &proj = generator.Make<PhysicalProjection>(op.types, std::move(select_list), op.estimated_cardinality);
		proj.children.push_back(plan);
		plan = proj;
	}
	return plan;
}

} // namespace duckdb
