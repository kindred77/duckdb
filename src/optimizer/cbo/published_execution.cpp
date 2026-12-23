#include "duckdb/optimizer/cbo/operators/published.hpp"
#include "duckdb/common/no_destructor.hpp"
#include "duckdb/optimizer/cbo/execution_mapping.hpp"
#include "duckdb/optimizer/cbo/native_plan_selection.hpp"

namespace duckdb {
namespace cbo {
namespace {
struct PublishedExecution final : TypedPhysicalBinding<PublishedExecution> {
	UnaryFactory factory;
};

class PublicationMapping final : public ExecutionMapping {
public:
	void Seal(ClientContext &context, PhysicalExpression &node) const override {
		auto &binding = NativeBinding(node);
		const auto &version = node.op->TryCast<PublishedOperator>()->version;
		auto factory = version.bind(context, *binding.local_operator, binding.covered);
		if (!factory) {
			throw InvalidInputException("Selected publication version unavailable");
		}
		binding.Prepare<PublishedExecution>().factory = std::move(factory);
	}

	duckdb::PhysicalOperator &Translate(ClientContext &, PhysicalPlanGenerator &generator, PhysicalBinding &state,
	                                    const Inputs &inputs) const override {
		auto &fixed = state.Get<NativePlanBinding>().Execution<PublishedExecution>();
		return fixed.factory(generator, inputs.at(0));
	}
};
} // namespace

optional_ptr<const ExecutionMapping> PublishedOperator::Mapping() const {
	static const NoDestructor<PublicationMapping> mapping;
	return *mapping;
}

} // namespace cbo
} // namespace duckdb
