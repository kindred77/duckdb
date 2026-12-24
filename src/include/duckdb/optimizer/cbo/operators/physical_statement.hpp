#pragma once
#include "duckdb/optimizer/cbo/operators/native_implementation.hpp"
#include "duckdb/optimizer/cbo/translate/access_mapping.hpp"
#include "duckdb/optimizer/cbo/operators/physical_operator.hpp"
#include "duckdb/common/enums/logical_operator_type.hpp"

namespace duckdb {
namespace cbo {

const ExecutionMapping &PrepareMapping();
const ExecutionMapping &SetOperationMapping();

//! One fixed root per statement, outside relational Memo competition.
struct StatementRule {
	using Factory = shared_ptr<const PhysicalOperator>(PhysicalOperatorId, idx_t);
	NativePhysicalImplementation implementation;
	bool sink;
	reference<Factory> create;
	static optional<StatementRule> Lookup(LogicalOperatorType type);
};
class PhysicalLayout final : public TypedPhysicalOperator<PhysicalLayout> {
public:
	PhysicalLayout(PhysicalOperatorId family, vector<idx_t> positions)
	    : TypedPhysicalOperator(family), positions(std::move(positions)) {
	}
	optional_ptr<const ExecutionMapping> Mapping() const override {
		return ProjectionMapping();
	}
	const vector<idx_t> positions;
	bool AcceptsArity(idx_t count) const override {
		return count == 1;
	}
	bool Equals(const PhysicalLayout &other) const {
		return positions == other.positions;
	}
	hash_t HashParameters() const override {
		auto result = Hash(positions.size());
		for (auto slot : positions) {
			result = CombineHash(result, Hash(slot));
		}
		return result;
	}
};
} // namespace cbo
} // namespace duckdb
