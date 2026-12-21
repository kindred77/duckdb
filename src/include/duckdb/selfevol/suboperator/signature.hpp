#pragma once

#include "duckdb/selfevol/suboperator/type.hpp"
#include <optional>

namespace duckdb {
namespace selfevol {

//! Types are borrowed only while verifying one instruction.
struct OperandType {
	SuboperatorType producer;
	reference<const LogicalType> type;
};

struct OperatorSignature {
	SuboperatorType kind;
	const vector<OperandType> &inputs;
	ExpressionType operation;
	LogicalTypeId source_type;
	uint8_t width;
	uint8_t scale;

	bool IsDecimal() const;
};

DUCKDB_API std::optional<LogicalType> InferResult(const OperatorSignature &node, SuboperatorType sink);

} // namespace selfevol
} // namespace duckdb
