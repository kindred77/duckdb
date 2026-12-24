#include "duckdb/optimizer/cbo/translate/hash_join_execution.hpp"
#include "duckdb/common/no_destructor.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "binding_validation.hpp"
#include "duckdb/optimizer/cbo/engine/native_plan_selection.hpp"
#include "duckdb/optimizer/cbo/operators/physical_join.hpp"

namespace duckdb {
namespace cbo {
namespace {
class HashMapping final : public NativeExecutionMapping {
public:
	void ValidateLocal(BindingValidation &validation, PhysicalExpression &node,
	                   LogicalOperator &logical) const override {
		NativeExecutionMapping::ValidateLocal(validation, node, logical);
		if (logical.type == LogicalOperatorType::LOGICAL_DELIM_JOIN) {
			validation.CheckGraph(ValidateDelimScopes);
		}
	}
	void Seal(ClientContext &context, PhysicalExpression &node) const override {
		auto &binding = NativeBinding(node);
		auto &join = binding.local_operator->Cast<LogicalComparisonJoin>();
		const auto &probe = *node.children.at(0);
		const auto &build = *node.children.at(1);
		cbo::ExecutionRegistration registration;
		if (binding.implementation == NativePhysicalImplementation::HASH_JOIN) {
			auto rows = probe.known_rows;
			registration = cbo::BindHashJoin(context, join,
			                                 rows.IsValid() ? std::optional<double>(rows.GetIndex()) : std::nullopt);
		}
		const auto &probe_types = NativeBinding(probe).local_operator->types;
		const auto &build_types = NativeBinding(build).local_operator->types;
		PreparedHashJoin layout(probe_types, build_types, std::move(join.conditions), join.join_type,
		                        join.left_projection_map, join.right_projection_map, std::move(join.mark_types),
		                        std::move(join.filter_pushdown));
		binding.Prepare<cbo::HashJoinExecution>(std::move(layout), std::move(registration), probe_types, build_types);
	}

	duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &state, const Inputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();
		auto &local = *binding.local_operator;
		auto &probe = inputs.at(0).get();
		auto &build = inputs.at(1).get();
		auto &fixed = binding.Execution<cbo::HashJoinExecution>();
		if (probe.GetTypes() != fixed.probe_types || build.GetTypes() != fixed.build_types) {
			throw InternalException("Sealed hash join input schema changed");
		}
		auto &join = local.Cast<LogicalComparisonJoin>();
		auto &hash = generator.Make<duckdb::PhysicalHashJoin>(join, probe, build, std::move(fixed.layout),
		                                                      join.estimated_cardinality);
		if (binding.implementation == NativePhysicalImplementation::DELIM_HASH_JOIN) {
			return BuildDelimJoin(context, generator, join, hash, ++generator.delim_index);
		}
		if (fixed.register_operator) {
			fixed.register_operator(context, hash);
		}
		return hash;
	}
};
} // namespace

const ExecutionMapping &HashJoinMapping() {
	static const NoDestructor<HashMapping> mapping;
	return *mapping;
}

} // namespace cbo
} // namespace duckdb
