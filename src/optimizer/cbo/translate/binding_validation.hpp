#pragma once

#include "duckdb/optimizer/cbo/translate/execution_mapping.hpp"
#include "duckdb/optimizer/cbo/engine/native_plan_selection.hpp"
#include "duckdb/main/client_context.hpp"

namespace duckdb {
namespace cbo {

//! Ancestors and deferred bindings only live while the logical view is attached.
class BindingValidation {
public:
	using GraphCheck = void(ClientContext &, LogicalOperator &);
	struct Ancestor {
		reference<const PhysicalExpression> physical;
		reference<const LogicalOperator> logical;
	};
	explicit BindingValidation(ClientContext &context) : context(context) {
	}
	void CheckGraph(GraphCheck &check) {
		for (auto entry : checks) {
			if (&entry.get() == &check) {
				return;
			}
		}
		checks.emplace_back(check);
	}
	void BeforeResolution(std::function<void()> bind) {
		bindings.push_back(std::move(bind));
	}
	void Resolve(LogicalOperator &logical);
	ClientContext &context;
	vector<Ancestor> ancestors;
	vector<reference<LogicalOperator>> independent_inputs;
	vector<reference<LogicalOperator>> prepared_inputs;

private:
	vector<reference<GraphCheck>> checks;
	vector<std::function<void()>> bindings;
};

void ValidateCTEScopes(ClientContext &context, LogicalOperator &logical);
void ValidateDelimScopes(ClientContext &context, LogicalOperator &logical);

template <class Program>
const Program &SelectedProgram(const cbo::PhysicalExpression &node, const char *error) {
	const auto program = NativeBinding(node).Find<Program>();
	if (!program || !*program) {
		throw InternalException("%s", error);
	}
	return **program;
}

class NativeExecutionMapping : public DirectExecutionMapping {
public:
	static void ValidateOrigin(PhysicalExpression &node, LogicalOperator &logical);
	void Validate(BindingValidation &, PhysicalExpression &, LogicalOperator &) const final;

protected:
	virtual void ValidateLocal(BindingValidation &, PhysicalExpression &node, LogicalOperator &) const {
		if (NativeBinding(node).parameters) {
			throw InternalException("Unexpected frozen program on the selected implementation");
		}
	}
};
} // namespace cbo
} // namespace duckdb
