#include "duckdb/execution/native_physical_plan_builder.hpp"
#include "duckdb/optimizer/cbo/native_plan_selection.hpp"
#include "duckdb/main/query_profiler.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/optimizer/cbo/execution_mapping.hpp"
#include "duckdb/main/client_context.hpp"
namespace duckdb {
unique_ptr<PhysicalPlan> NativePhysicalPlanBuilder::Finish(PhysicalPlanGenerator &generator, PhysicalOperator &root,
                                                           idx_t cardinality) {
	return FinishNativePlan(generator.context, std::move(generator.physical_plan), root, cardinality);
}

unique_ptr<PhysicalPlan> CBOPlanTranslator::Translate(ClientContext &context, cbo::SealedPhysicalPlan sealed,
                                                      optional_ptr<LogicalDependencyList> dependencies) {
	auto &selected = sealed.plan.root;
	if (&sealed.context != &context || !selected) {
		throw InvalidInputException("Invalid or consumed CBO plan for this context");
	}
	PhysicalPlanGenerator generator(context);
	unique_ptr<PhysicalPlan> result;
	{
		auto timer = QueryProfiler::Get(context).StartTimer<MetricPhysicalPlannerCreatePlan>();
		generator.ArenaRef();
		auto &root = NativePhysicalPlanBuilder::CreateSelectedPlan(generator, *selected);
		result = NativePhysicalPlanBuilder::Finish(generator, root,
		                                           NativeBinding(*selected).local_operator->estimated_cardinality);
	}
	result->Root().Verify();
	if (dependencies) {
		for (const auto &dependency : generator.dependencies.Set()) {
			dependencies->AddDependency(dependency);
		}
	}
	return result;
}

PhysicalOperator &NativePhysicalPlanBuilder::CreateSelectedPlan(PhysicalPlanGenerator &generator,
                                                                cbo::PhysicalExpression &node) {
	generator.context.InterruptCheck();
	auto &physical = CreateSelectedPlanInternal(generator, node);
	if (!node.repeatable) {
		generator.non_repeatable_operators.insert(physical);
	}
	if (node.single_source && physical.GetSources().size() != 1) {
		throw InternalException("Selected native single source proof does not match the constructed graph");
	}
	return physical;
}

PhysicalOperator &NativePhysicalPlanBuilder::CreateSelectedPlanInternal(PhysicalPlanGenerator &generator,
                                                                        cbo::PhysicalExpression &node) {
	auto &binding = NativeBinding(node);
	auto &local = *binding.local_operator;
	auto child = [&](idx_t slot) -> PhysicalOperator & {
		return CreateSelectedPlan(generator, *node.children.at(slot));
	};
	const auto &mapping = *node.mapping;
	auto independent = [&](idx_t slot) {
		auto &input = *node.children.at(slot);
		PhysicalPlanGenerator inner(generator.context);
		inner.ArenaRef();
		auto &root = CreateSelectedPlan(inner, input);
		auto plan = Finish(inner, root, NativeBinding(input).local_operator->estimated_cardinality);
		plan->Root().Verify();
		return plan;
	};
	auto &result = mapping.Construct(generator.context, generator, binding, {node.children.size(), child, independent});
	if (result.GetTypes() != local.types) {
		throw InternalException("Mapped physical operator changed output layout");
	}
	return result;
}

} // namespace duckdb
