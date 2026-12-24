#include "duckdb/execution/recursive_union_plan.hpp"
#include "binding_validation.hpp"
#include "duckdb/common/no_destructor.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/operator/set/physical_cte.hpp"
#include "duckdb/optimizer/cbo/operators/physical_scope.hpp"
#include "duckdb/optimizer/cbo/operators/physical_statement.hpp"
#include "duckdb/optimizer/cbo/operators/native_family.hpp"
#include "duckdb/planner/operator/logical_prepare.hpp"
#include "duckdb/main/prepared_statement_data.hpp"

namespace duckdb {
namespace cbo {
namespace {
class DelimScanEmitter final : public NativeExecutionMapping {
public:
	void ValidateLocal(BindingValidation &validation, PhysicalExpression &node,
	                   LogicalOperator &logical) const override {
		NativeExecutionMapping::ValidateLocal(validation, node, logical);
		validation.CheckGraph(ValidateDelimScopes);
	}
	void Seal(ClientContext &, PhysicalExpression &) const override {
	}
	duckdb::PhysicalOperator &Translate(ClientContext &, PhysicalPlanGenerator &generator, PhysicalBinding &state,
	                                    const Inputs &) const override {
		return generator.BindDelimScan(state.Get<NativePlanBinding>().local_operator->Cast<LogicalDelimGet>());
	}
};
struct RecursiveExecution final : TypedPhysicalBinding<RecursiveExecution> {
	RecursiveExecution(ClientContext &context, LogicalRecursiveCTE &op, idx_t columns) : plan(context, op, columns) {
	}
	PreparedRecursiveUnion plan;
};
class RecursiveEmitter final : public ExecutionMapping {
public:
	void Validate(BindingValidation &, PhysicalExpression &node, LogicalOperator &logical) const override {
		NativeExecutionMapping::ValidateOrigin(node, logical);
		if (NativeBinding(node).parameters) {
			throw InternalException("Unexpected frozen program on recursive UNION");
		}
	}
	void Seal(ClientContext &context, PhysicalExpression &node) const override {
		auto &binding = NativeBinding(node);
		binding.Prepare<RecursiveExecution>(context, binding.local_operator->Cast<LogicalRecursiveCTE>(),
		                                    NativeBinding(*node.children.at(0)).local_operator->types.size());
	}
	duckdb::PhysicalOperator &Construct(ClientContext &, PhysicalPlanGenerator &generator, PhysicalBinding &state,
	                                    const TranslationInputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();
		return generator.BuildRecursiveUnion(binding.local_operator->Cast<LogicalRecursiveCTE>(),
		                                     binding.Execution<RecursiveExecution>().plan, inputs.child);
	}
};

struct MaterializedExecution final : TypedPhysicalBinding<MaterializedExecution> {
	CTEProducerPlan producer;
	bool run_to_completion = false;
};
class MaterializedEmitter final : public ExecutionMapping {
public:
	void Validate(BindingValidation &validation, PhysicalExpression &node, LogicalOperator &logical) const override {
		NativeExecutionMapping::ValidateOrigin(node, logical);
		const auto &program = SelectedProgram<NativeCTEParameters>(node, "Missing frozen native CTE parameters");
		const auto &binding = NativeBinding(node);
		const bool materialized = binding.physical_operator.index == native_family::MATERIALIZED;
		const auto policy = materialized ? CTEExecutionPolicy::MATERIALIZE : CTEExecutionPolicy::ADAPTIVE;
		if ((!materialized && binding.physical_operator != NativeFamily(binding.implementation)) ||
		    program.execution_policy != policy) {
			throw InternalException("Frozen native CTE program differs from the selected CTE execution policy");
		}
		program.Validate(validation.context, logical.Cast<LogicalMaterializedCTE>());
		validation.CheckGraph(ValidateCTEScopes);
	}
	void Seal(ClientContext &, PhysicalExpression &node) const override {
		auto &binding = NativeBinding(node);
		auto &fixed = binding.Prepare<MaterializedExecution>();
		const auto &program = *binding.Require<NativeCTEParameters>();
		const auto &input = *node.children.at(0);
		if (!input.sources ||
		    (program.producer_source_order && *program.producer_source_order != input.sources->source_order) ||
		    (program.producer_batch_index && *program.producer_batch_index != input.sources->supports_batch_index)) {
			throw InvalidInputException("Native CTE producer source declarations differ from the selected plan");
		}
		fixed.run_to_completion = input.subtree_has_side_effects;
		fixed.producer = CTEProducerPlan::Bind(input.sources->source_order, input.sources->supports_batch_index,
		                                       program.preserve_insertion_order, program.threads);
	}
	duckdb::PhysicalOperator &Construct(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &state, const TranslationInputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();
		const auto &program = *binding.Require<NativeCTEParameters>();
		const auto &fixed = binding.Execution<MaterializedExecution>();
		auto &result = BuildNativeMaterializedCTE(
		    context, generator, binding.local_operator->Cast<LogicalMaterializedCTE>(), program.producer_types,
		    fixed.run_to_completion, program.execution_policy,
		    [&](duckdb::PhysicalOperator &producer) {
			    program.ValidateProducer(producer);
			    return fixed.producer;
		    },
		    inputs.child);
		auto &cte = result.Cast<duckdb::PhysicalCTE>();
		if (program.direct_grouped_consumers &&
		    (!cte.exchange || cte.cte_scans.size() != program.direct_grouped_consumers)) {
			throw InternalException("Fixed grouped CTE reader count changed during construction");
		}
		cte.direct_grouped_consumers = program.direct_grouped_consumers;
		return result;
	}
};

struct PrepareExecution final : TypedPhysicalBinding<PrepareExecution> {
	bool bind_plan = false;
};
class PrepareEmitter final : public ExecutionMapping {
public:
	void Validate(BindingValidation &validation, PhysicalExpression &node, LogicalOperator &logical) const override {
		NativeExecutionMapping::ValidateOrigin(node, logical);
		auto &binding = NativeBinding(node);
		if (binding.parameters) {
			throw InternalException("Unexpected frozen program on PREPARE");
		}
		auto &properties = logical.Cast<LogicalPrepare>().prepared->properties;
		auto &fixed = binding.Prepare<PrepareExecution>();
		fixed.bind_plan = properties.bound_all_parameters && !properties.always_require_rebind;
		if (fixed.bind_plan) {
			validation.prepared_inputs.emplace_back(*logical.children.at(0));
		}
	}
	void Seal(ClientContext &, PhysicalExpression &) const override {
	}
	duckdb::PhysicalOperator &Construct(ClientContext &, PhysicalPlanGenerator &generator, PhysicalBinding &state,
	                                    const TranslationInputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();
		auto &prepare = binding.local_operator->Cast<LogicalPrepare>();
		if (binding.Execution<PrepareExecution>().bind_plan) {
			prepare.prepared->physical_plan = inputs.independent(0);
			prepare.prepared->types = prepare.prepared->physical_plan->Root().types;
		}
		return BuildNativePrepare(generator, prepare);
	}
};
} // namespace
const ExecutionMapping &DelimScanMapping() {
	static const NoDestructor<DelimScanEmitter> mapping;
	return *mapping;
}
const ExecutionMapping &RecursiveMapping() {
	static const NoDestructor<RecursiveEmitter> mapping;
	return *mapping;
}
const ExecutionMapping &MaterializedMapping() {
	static const NoDestructor<MaterializedEmitter> mapping;
	return *mapping;
}
const ExecutionMapping &PrepareMapping() {
	static const NoDestructor<PrepareEmitter> mapping;
	return *mapping;
}

} // namespace cbo
} // namespace duckdb
