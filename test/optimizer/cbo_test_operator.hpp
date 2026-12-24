#pragma once

#include "duckdb/optimizer/cbo/operators/physical_operator.hpp"

namespace duckdb {

// Parameterless definition for tests that supply their own scheduling and costs.
class TestPhysicalOperator final : public cbo::TypedPhysicalOperator<TestPhysicalOperator> {
public:
	explicit TestPhysicalOperator(PhysicalOperatorId family, OptimizationLevel level = OptimizationLevel::LOW)
	    : TypedPhysicalOperator(family), level(level) {
	}

	OptimizationLevel Priority() const override {
		return level;
	}

	bool Equals(const TestPhysicalOperator &other) const {
		return level == other.level;
	}

	hash_t HashParameters() const override {
		return static_cast<hash_t>(level);
	}

private:
	const OptimizationLevel level;
};

} // namespace duckdb
