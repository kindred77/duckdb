#include "duckdb/execution/native_filter_binding.hpp"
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
                                         NativeFilterBinding &binding, optional_ptr<ClientContext> experiment,
                                         optional_ptr<const selfevol::FilterChoice> choice = nullptr);

NativeFilterBinding PrepareNativeFilter(LogicalFilter &op, bool chosen) {
	for (idx_t i = 0; i < op.expressions.size(); i++) {
		if (ExpressionFilter::IsOptionalExpression(*op.expressions[i])) {
			op.expressions.erase_at(i--);
		}
	}
	if (chosen && op.expressions.empty()) {
		throw InternalException("Selected filter predicate changed");
	}
	NativeFilterBinding result;
	result.project = op.HasProjectionMap();
	if (result.project) {
		for (idx_t i = 0; i < op.projection_map.size(); i++) {
			result.projection.push_back(make_uniq<BoundReferenceExpression>(op.types.at(i), op.projection_map[i]));
		}
	}
	return result;
}

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalFilter &op) {
	D_ASSERT(op.children.size() == 1);
	auto &input = CreatePlanRecursive(*op.children[0]);
	auto binding = PrepareNativeFilter(op, false);
	return BuildFilterImpl(*this, op, input, binding, &context);
}

PhysicalOperator &BuildNativeFilter(ClientContext &context, PhysicalPlanGenerator &generator, LogicalFilter &op,
                                    PhysicalOperator &child, NativeFilterBinding &binding,
                                    optional_ptr<const selfevol::FilterChoice> choice) {
	// CBO-selected plans must execute exactly their approved implementation.
	return BuildFilterImpl(generator, op, child, binding, choice ? &context : nullptr, choice);
}

static PhysicalOperator &BuildFilterImpl(PhysicalPlanGenerator &generator, LogicalFilter &op, PhysicalOperator &child,
                                         NativeFilterBinding &binding, optional_ptr<ClientContext> experiment,
                                         optional_ptr<const selfevol::FilterChoice> choice) {
	reference<PhysicalOperator> plan = child;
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
	if (binding.project) {
		auto &proj =
		    generator.Make<PhysicalProjection>(op.types, std::move(binding.projection), op.estimated_cardinality);
		proj.children.push_back(plan);
		plan = proj;
	}
	return plan;
}

} // namespace duckdb
