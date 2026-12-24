#pragma once

#include "duckdb/optimizer/cbo/operators/physical_operator.hpp"
#include "duckdb/planner/column_binding.hpp"
#include "duckdb/common/types.hpp"

namespace duckdb {
namespace cbo {

//! Provider-owned, occurrence-local state. It must outlive the search session.
class PhysicalBinding {
public:
	virtual ~PhysicalBinding() = default;
	template <class T>
	optional_ptr<const T> TryGet() const {
		if (&BindingType() != &Tag<T>()) {
			return nullptr;
		}
		return static_cast<const T &>(*this);
	}

	template <class T>
	T &Get() {
		Check<T>();
		return static_cast<T &>(*this);
	}

	template <class T>
	const T &Get() const {
		Check<T>();
		return static_cast<const T &>(*this);
	}

protected:
	template <class T>
	static const uint8_t &Tag() {
		static constexpr uint8_t tag = 0;
		return tag;
	}

private:
	virtual const uint8_t &BindingType() const = 0;

	template <class T>
	void Check() const {
		if (&BindingType() != &Tag<T>()) {
			throw InternalException("Physical expression binding type mismatch");
		}
	}
};

template <class T>
class TypedPhysicalBinding : public PhysicalBinding {
private:
	const uint8_t &BindingType() const final {
		return Tag<T>();
	}
};

//! One use of a selected implementation, with its own bindings and ordered child instances.
class PhysicalExpression {
public:
	PhysicalExpression(shared_ptr<const PhysicalOperator> op_p, unique_ptr<PhysicalBinding> binding_p, idx_t version_p)
	    : op(std::move(op_p)), mapping(op ? op->Mapping() : optional_ptr<const ExecutionMapping>()),
	      implementation_version(version_p), binding(std::move(binding_p)) {
		if (!binding) {
			throw InternalException("Missing physical expression binding");
		}
	}

	template <class T>
	T &Binding() {
		return binding->Get<T>();
	}

	template <class T>
	const T &Binding() const {
		const PhysicalBinding &state = *binding;
		return state.Get<T>();
	}

	const shared_ptr<const PhysicalOperator> op;
	//! Fixed at extraction. Its lifetime is covered by the immutable operator definition.
	const optional_ptr<const ExecutionMapping> mapping;
	const idx_t implementation_version;
	vector<unique_ptr<PhysicalExpression>> children;
	vector<ColumnBinding> output_bindings;
	vector<LogicalType> output_types;
	vector<ColumnBinding> bound_outputs;
	vector<idx_t> output_positions;
	optional<PhysicalSourceCapabilities> sources;
	bool single_source = false;
	bool layout = false;
	bool warn_unordered_offset = false;
	bool repeatable = false;
	bool subtree_has_side_effects = false;
	idx_t source_stage = 0;
	idx_t source_cost_context = 0;
	idx_t estimated_cardinality = 0;
	optional_idx known_rows;
	double selected_cost = 0;
	bool enforcer = false;

private:
	unique_ptr<PhysicalBinding> binding;
};

struct PhysicalPlan {
	unique_ptr<PhysicalExpression> root;
	idx_t unordered_offset_warnings = 0;
};

} // namespace cbo
} // namespace duckdb
