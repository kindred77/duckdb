#pragma once
#include "duckdb/optimizer/cbo/operators/physical_plan.hpp"

namespace duckdb {
namespace cbo {

// The provider may keep search-only metadata. Only immutable construction data crosses extraction.
class FamilyParameters : public PhysicalBinding {
public:
	virtual unique_ptr<PhysicalBinding> Extract() const = 0;
};

template <class T>
struct SelectedParameters final : TypedPhysicalBinding<SelectedParameters<T>> {
	explicit SelectedParameters(shared_ptr<const T> value) : value(std::move(value)) {
	}
	const shared_ptr<const T> value;
};

template <class T, bool EXECUTION>
class FrozenParameters final : public FamilyParameters {
public:
	explicit FrozenParameters(shared_ptr<const T> value) : value(std::move(value)) {
		if (!this->value) {
			throw InternalException("Missing physical family parameters");
		}
	}
	const shared_ptr<const T> value;
	unique_ptr<PhysicalBinding> Extract() const override {
		if constexpr (EXECUTION) {
			return make_uniq<SelectedParameters<T>>(value);
		}
		return nullptr;
	}

private:
	const uint8_t &BindingType() const override {
		return Tag<FrozenParameters>();
	}
};

template <bool EXECUTION = true, class T>
shared_ptr<const FamilyParameters> FreezeParameters(shared_ptr<T> value) {
	using Parameter = typename std::remove_const<T>::type;
	return make_shared_ptr<const FrozenParameters<Parameter, EXECUTION>>(std::move(value));
}

template <class T, bool EXECUTION = true>
shared_ptr<const T> ReadParameters(const shared_ptr<const FamilyParameters> &parameters) {
	if (!parameters) {
		return nullptr;
	}
	auto typed = parameters->TryGet<FrozenParameters<T, EXECUTION>>();
	return typed ? typed->value : nullptr;
}

} // namespace cbo
} // namespace duckdb
