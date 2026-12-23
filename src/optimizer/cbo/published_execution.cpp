#include "duckdb/optimizer/cbo/operators/published.hpp"
#include "duckdb/common/no_destructor.hpp"
#include "binding_validation.hpp"
#include "duckdb/optimizer/cbo/native_plan_selection.hpp"

namespace duckdb {
namespace cbo {
namespace {
struct PublishedExecution final : TypedPhysicalBinding<PublishedExecution> {
	PublishedFactory factory;
};

class PublicationMapping final : public DirectExecutionMapping {
public:
	void Validate(BindingValidation &, PhysicalExpression &node, LogicalOperator &logical) const override {
		auto &binding = NativeBinding(node);
		if (binding.implementation != NativePhysicalImplementation::PUBLISHED ||
		    !node.op->AcceptsArity(node.children.size()) || !node.op->TryCast<PublishedOperator>()) {
			throw InternalException("Changed published physical operator before sealing");
		}
		const auto &pattern = node.op->TryCast<cbo::PublishedOperator>()->snapshot->pattern;
		if (pattern.size() != binding.covered.size() + 1) {
			throw InternalException("Changed published physical coverage");
		}
		reference<LogicalOperator> current(logical);

		for (idx_t i = 0; i < pattern.size(); i++) {
			auto &part = current.get();
			if (part.type != pattern[i] || part.children.size() != node.children.size() || part.HasLocalSideEffects()) {
				throw InternalException("Changed published operator layout");
			}

			if (i + 1 < pattern.size()) {
				current = *part.children.at(0);
			}
		}
	}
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
		return fixed.factory(generator, inputs);
	}
};
} // namespace

optional_ptr<const ExecutionMapping> PublishedOperator::Mapping() const {
	static const NoDestructor<PublicationMapping> mapping;
	return *mapping;
}

} // namespace cbo
} // namespace duckdb
