#pragma once

#include "duckdb/common/enums/expression_type.hpp"
#include "duckdb/common/types.hpp"
#include <optional>

namespace duckdb {
namespace selfevol {

struct IUId {
	idx_t index;
};

struct IU {
	IUId id;
	LogicalType type;
};

enum class SuboperatorType : uint8_t { LOAD_COLUMN, LOAD_CONSTANT, COMPARE, CONJUNCTION, EMIT_SELECTION };

//! Single-result nodes define IU #i at node #i. The final sink defines no
//! value.
struct Suboperator {
	SuboperatorType kind;
	vector<IUId> inputs;
	idx_t slot = 0;
	ExpressionType comparison = ExpressionType::INVALID;
};

struct Region {
	vector<Suboperator> nodes;
	idx_t column_count = 0;
	idx_t constant_count = 0;
};

class ProgramBuilder;

//! A verified single-region program. Addresses, physical columns and literals
//! live in FilterBinding.
class Program {
public:
	static constexpr idx_t MAX_TERMS = 32;
	static constexpr idx_t MAX_INPUTS = 2 * MAX_TERMS;
	const Region &GetRegion() const {
		return region;
	}
	const vector<IU> &Values() const {
		return values;
	}
	uint64_t Fingerprint() const {
		return fingerprint;
	}
	DUCKDB_API bool Matches(const Program &other) const;

private:
	friend class ProgramBuilder;
	Program() = default;
	Region region;
	vector<IU> values;
	uint64_t fingerprint = 0;
};

class ProgramBuilder {
public:
	DUCKDB_API IUId Append(Suboperator node);
	//! Freeze only a complete filter. expected_terms comes from the bound
	//! conjunction.
	DUCKDB_API std::optional<Program> Finish(idx_t expected_terms) &&;

private:
	vector<Suboperator> nodes;
};

} // namespace selfevol
} // namespace duckdb
