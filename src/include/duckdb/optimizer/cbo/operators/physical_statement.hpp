#pragma once
#include "duckdb/optimizer/cbo/operators/access_mapping.hpp"
#include "duckdb/optimizer/cbo/physical_operator.hpp"
#include "duckdb/common/enums/logical_operator_type.hpp"

namespace duckdb {
namespace cbo {

const ExecutionMapping &SetOperationMapping();

// Statement payloads belong to a single occurrence and are never memo alternatives.
class PhysicalStatement final : public TypedPhysicalOperator<PhysicalStatement> {
public:
	PhysicalStatement(PhysicalOperatorId family, LogicalOperatorType type, idx_t inputs)
	    : TypedPhysicalOperator(family), type(type), inputs(inputs) {
	}
	optional_ptr<const ExecutionMapping> Mapping() const override {
		if (type == LogicalOperatorType::LOGICAL_UNION) {
			return SetOperationMapping();
		}
		if (type == LogicalOperatorType::LOGICAL_CHUNK_GET) {
			return ColumnScanMapping();
		}
		if (type == LogicalOperatorType::LOGICAL_PROJECTION) {
			return ProjectionMapping();
		}
		return nullptr;
	}
	const LogicalOperatorType type;
	const idx_t inputs;
	bool AcceptsArity(idx_t arity) const override {
		return inputs == arity;
	}
	bool Equals(const PhysicalStatement &other) const {
		return type == other.type && inputs == other.inputs;
	}
	hash_t HashParameters() const override {
		return CombineHash(Hash(static_cast<idx_t>(type)), Hash(inputs));
	}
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
