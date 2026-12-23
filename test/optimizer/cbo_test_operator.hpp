#pragma once

#include "duckdb/optimizer/cbo/physical_operator.hpp"

namespace duckdb {

// Parameterless definition for tests that supply their own scheduling and costs.
class TestPhysicalOperator final : public cbo::TypedPhysicalOperator<TestPhysicalOperator> {
public:
	explicit TestPhysicalOperator(PhysicalOperatorId family) : TypedPhysicalOperator(family) {
	}

	bool Equals(const TestPhysicalOperator &) const {
		return true;
	}

	hash_t HashParameters() const override {
		return 0;
	}
};

} // namespace duckdb
