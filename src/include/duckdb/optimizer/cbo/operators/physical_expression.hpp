#pragma once

#include "duckdb/optimizer/cbo/engine/search_engine.hpp"
#include "duckdb/optimizer/cbo/operators/physical_plan.hpp"

namespace duckdb {
namespace cbo {

//! Borrow the actual physical inputs, which can differ from the logical origin.
class PhysicalExpressionHandle {
public:
	PhysicalExpressionHandle(const Memo &memo_p, GroupExpressionId expression_p)
	    : memo(memo_p), expression(expression_p), version(memo_p.GetPhysicalExpression(expression).memo_version) {
	}

	PhysicalExpressionHandle(const Memo &memo_p, const CostContext &selected)
	    : PhysicalExpressionHandle(memo_p, selected.physical_expression) {
		const auto &physical = Descriptor();
		if (!selected.IsExecutable() || selected.expression != physical.origin ||
		    selected.key->implementations != physical.implementation_version ||
		    selected.key->group != memo->ResolveGroup(memo->GetExpressionGroup(expression))) {
			throw InternalException("Invalid fixed physical selection");
		}
		if (selected.children.size() != ChildGroups().size()) {
			throw InternalException("Physical selection child arity does not match its expression");
		}
		selection = &selected;
	}

	explicit PhysicalExpressionHandle(const PhysicalExpression &instance_p) : instance(instance_p) {
	}

	const PhysicalOperator &Operator() const {
		const auto &op = instance ? instance->op : Descriptor().op;
		if (!op) {
			throw InternalException("Missing physical operator definition");
		}
		return *op;
	}

	idx_t Arity() const {
		return instance ? instance->children.size() : ChildGroups().size();
	}

	const PhysicalExpression &Instance() const {
		if (!instance) {
			throw InternalException("Expected an extracted physical expression");
		}
		return *instance;
	}

	const PhysicalExpression &Child(idx_t slot) const {
		const auto &children = Instance().children;
		if (slot >= children.size() || !children[slot]) {
			throw InternalException("Invalid physical expression child");
		}
		return *children[slot];
	}

	const CostContext &Selection() const {
		Descriptor();
		if (!selection) {
			throw InternalException("Physical expression has no fixed cost context");
		}
		return *selection;
	}

	const CostContext &SelectedChild(idx_t slot) const {
		const auto &children = Selection().children;
		if (slot >= children.size() || !children[slot] ||
		    children[slot]->key->group != memo->ResolveGroup(ChildGroups()[slot])) {
			throw InternalException("Invalid physical input selection");
		}
		return *children[slot];
	}

	const PhysicalExpressionDescriptor &Descriptor() const {
		if (!memo) {
			throw InternalException("Extracted expression has no Memo descriptor");
		}
		const auto &descriptor = memo->GetPhysicalExpression(expression);
		if (descriptor.memo_version != version) {
			throw InternalException("Stale physical expression handle");
		}
		return descriptor;
	}

	const vector<GroupId> &ChildGroups() const {
		Descriptor();
		return memo->GetChildGroups(expression);
	}

private:
	optional_ptr<const Memo> memo;
	optional_ptr<const PhysicalExpression> instance;
	GroupExpressionId expression;
	idx_t version = 0;
	optional_ptr<const CostContext> selection;
};

} // namespace cbo
} // namespace duckdb
