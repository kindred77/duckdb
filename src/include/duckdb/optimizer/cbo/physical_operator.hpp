#pragma once

#include "duckdb/common/typed_index.hpp"
#include "duckdb/common/types/hash.hpp"
#include "duckdb/optimizer/cbo/properties.hpp"

namespace duckdb {

struct PhysicalOperatorId : public TypedIndex<PhysicalOperatorId> {
	using TypedIndex::TypedIndex;
};

namespace cbo {
class LocalCostModel;

enum class InputRole : uint8_t { INPUT, PROBE, BUILD };
enum class SourceBehavior : uint8_t { SINGLE, PROBE, MULTIPLE };

//! Immutable implementation semantics. The enclosing expression owns its input slots.
class PhysicalOperator {
public:
	explicit PhysicalOperator(PhysicalOperatorId family_p) : family(family_p) {
	}
	virtual ~PhysicalOperator() = default;

	const PhysicalOperatorId family;

public:
	virtual optional_ptr<const LocalCostModel> CostModel() const {
		return nullptr;
	}

	virtual bool AcceptsArity(idx_t arity) const {
		return true;
	}

	virtual InputRole Role(idx_t slot) const {
		return InputRole::INPUT;
	}

	virtual vector<idx_t> ChildOptimizationOrder() const {
		return {};
	}

	virtual SourceBehavior Sources() const {
		return SourceBehavior::MULTIPLE;
	}

	virtual optional_ptr<const OrderSpec> EnforcedOrder() const {
		return nullptr;
	}

	virtual bool PreservesOrder() const {
		return false;
	}

	virtual bool PreservesPartitions() const {
		return false;
	}

	virtual void RequireInput(idx_t slot, const RequiredProperties &parent, RequiredProperties &input) const {
	}

	virtual void DeriveLocalProperties(DerivedProperties &output) const {
	}

	virtual void DeriveProperties(const vector<reference<const DerivedProperties>> &inputs,
	                              DerivedProperties &output) const {
	}

	hash_t HashValue() const {
		return CombineHash(Hash(family.index), HashParameters());
	}

	bool Matches(const PhysicalOperator &other) const {
		return family == other.family && &ParameterType() == &other.ParameterType() && MatchesParameters(other);
	}

protected:
	virtual const uint8_t &ParameterType() const = 0;
	virtual hash_t HashParameters() const = 0;
	virtual bool MatchesParameters(const PhysicalOperator &other) const = 0;
};

//! Local cast guard for parameter comparison, independent of the plan's stable family ID.
template <class OP>
class TypedPhysicalOperator : public PhysicalOperator {
protected:
	using PhysicalOperator::PhysicalOperator;

private:
	const uint8_t &ParameterType() const final {
		static constexpr uint8_t tag = 0;
		return tag;
	}

	bool MatchesParameters(const PhysicalOperator &other) const final {
		return static_cast<const OP &>(*this).Equals(static_cast<const OP &>(other));
	}
};

} // namespace cbo
} // namespace duckdb
