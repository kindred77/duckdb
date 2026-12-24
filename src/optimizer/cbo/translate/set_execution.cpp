#include "duckdb/optimizer/cbo/operators/physical_multi.hpp"
#include "duckdb/common/no_destructor.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/prepared_set_operation.hpp"
#include "binding_validation.hpp"
#include "duckdb/optimizer/cbo/engine/native_plan_selection.hpp"

namespace duckdb {
namespace cbo {
namespace {
struct SetExecution final : TypedPhysicalBinding<SetExecution> {
	SetExecution(ClientContext &context, const LogicalSetOperation &op, const PreparedSetOperation::InputTypes &inputs)
	    : plan(context, op, inputs) {
	}
	PreparedSetOperation plan;
};
class SetEmitter final : public NativeExecutionMapping {
public:
	void ValidateLocal(BindingValidation &preflight, PhysicalExpression &node,
	                   LogicalOperator &logical) const override {
		auto &binding = NativeBinding(node);

		if (binding.parameters) {
			throw InternalException("Unexpected frozen program on a selected set operation");
		}
		for (auto &child : logical.children) {
			if (child->types != logical.children[0]->types) {
				throw InvalidInputException("Type mismatch for SET OPERATION");
			}
		}
	}

	void Seal(ClientContext &context, PhysicalExpression &node) const override {
		auto &binding = NativeBinding(node);
		PreparedSetOperation::InputTypes inputs;
		for (auto &child : node.children) {
			inputs.push_back(NativeBinding(*child).local_operator->types);
		}
		binding.Prepare<SetExecution>(context, binding.local_operator->Cast<LogicalSetOperation>(), inputs);
	}
	duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &state, const Inputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();
		ArenaLinkedList<reference<duckdb::PhysicalOperator>> children(generator.ArenaRef());
		for (auto &child : inputs) {
			children.push_back(child);
		}
		return binding.Execution<SetExecution>().plan.Build(
		    context, generator, binding.local_operator->Cast<LogicalSetOperation>(), children);
	}
};
} // namespace
const ExecutionMapping &SetOperationMapping() {
	static const NoDestructor<SetEmitter> mapping;
	return *mapping;
}
} // namespace cbo
} // namespace duckdb
