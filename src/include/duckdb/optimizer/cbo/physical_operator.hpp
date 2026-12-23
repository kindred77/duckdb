#pragma once

#include "duckdb/common/typed_index.hpp"
#include "duckdb/common/types/hash.hpp"

namespace duckdb {

struct PhysicalOperatorId : public TypedIndex<PhysicalOperatorId> {
	using TypedIndex::TypedIndex;
};

namespace cbo {

//! Immutable implementation semantics. The enclosing expression owns its input slots.
class PhysicalOperator {
public:
	explicit PhysicalOperator(PhysicalOperatorId family_p) : family(family_p) {
	}
	virtual ~PhysicalOperator() = default;

	const PhysicalOperatorId family;

public:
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
