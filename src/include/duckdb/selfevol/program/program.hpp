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

enum class SuboperatorType : uint8_t {
	LOAD_COLUMN,
	LOAD_CONSTANT,
	COMPARE,
	CONJUNCTION,
	EMIT_SELECTION,
	IS_NULL,
	IS_NOT_NULL,
	SET_CONTAINS,
	CHECKED_INT32_CAST,
	BIGINT_TO_DOUBLE,
	MULTIPLY_DOUBLE,
	DATE_TRUNC_MONTH,
	EMIT_VALUES,
	INTEGER_TO_BIGINT,
	DATE_DIFFERENCE,
	CASE_WHEN,
	ADD_DOUBLE,
	SUBTRACT_DOUBLE,
	DIVIDE_DOUBLE,
	ADD_DECIMAL,
	SUBTRACT_DECIMAL,
	MULTIPLY_DECIMAL,
	DAY_OF_WEEK,
	DATE_TRUNC_QUARTER,
	WIDEN_DECIMAL,
	BOOLEAN_NOT,
	SIGNED_CAST,
	FLOAT_TO_DOUBLE,
	TIMESTAMP_TO_DATE,
	ADD_SIGNED,
	SUBTRACT_SIGNED,
	MULTIPLY_SIGNED,
	SCALE_DECIMAL,
	TEXT_EQUAL,
	TEXT_PREFIX,
	TEXT_CONTAINS,
	BIGINT_TO_HUGEINT,
	HUGEINT_TO_BIGINT,
	COMPRESS_INTEGER,
	DECOMPRESS_INTEGER,
	COMPRESS_TEXT,
	DECOMPRESS_TEXT,
	DATE_YEAR,
	DATE_MONTH,
	DATE_DAY,
	TEXT_BYTES,
	INTEGER_SIGN,
	REDUCE_DICTIONARY,
	RANK_KEYS,
	GROUP_SUM,
	GROUP_COUNT
};

//! Single-result nodes define IU #i at node #i. The final sink defines no
//! value.
struct Suboperator {
	SuboperatorType kind;
	vector<IUId> inputs;
	idx_t slot = 0;
	//! Comparison predicate or AND/OR for CONJUNCTION.
	ExpressionType operation = ExpressionType::INVALID;
	//! Loads, casts and compression nodes declare the result type.
	LogicalTypeId source_type = LogicalTypeId::INVALID;
	uint8_t width = 0;
	uint8_t scale = 0;
};

inline bool IsRegionInteger(LogicalTypeId type) {
	return type == LogicalTypeId::TINYINT || type == LogicalTypeId::SMALLINT || type == LogicalTypeId::INTEGER ||
	       type == LogicalTypeId::BIGINT;
}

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
	static constexpr idx_t MAX_OUTPUTS = 16;
	DUCKDB_API bool IsScalarRegion() const;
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
	bool IsGroupedCount() const {
		return region.nodes.back().kind == SuboperatorType::GROUP_COUNT;
	}
	bool IsGroupedReduction() const {
		return IsGroupedCount() || region.nodes.back().kind == SuboperatorType::GROUP_SUM;
	}
	bool IsRankedKeys() const {
		return region.nodes.back().kind == SuboperatorType::RANK_KEYS;
	}
	bool IsDictionarySummary() const {
		return region.nodes.back().kind == SuboperatorType::REDUCE_DICTIONARY;
	}
	bool EmitsSelection() const {
		return region.nodes.back().kind == SuboperatorType::EMIT_SELECTION;
	}
	//! Shape only. Execution also requires compatible non-null bindings and vectors.
	DUCKDB_API bool IsInt32Conjunction() const;
	DUCKDB_API bool IsIntegerSet(LogicalTypeId type) const;
	bool IsSmallIntSet() const {
		return IsIntegerSet(LogicalTypeId::SMALLINT);
	}
	bool IsBigIntSet() const {
		return IsIntegerSet(LogicalTypeId::BIGINT);
	}
	DUCKDB_API bool IsBigIntPredicate() const;
	DUCKDB_API bool IsMultiBigIntPredicate() const;
	DUCKDB_API bool IsOrderedPair() const;
	DUCKDB_API bool IsDateRange() const;
	DUCKDB_API bool IsIndexedComparison() const;
	bool IsVarcharEquality() const {
		auto &n = region.nodes;
		return EmitsSelection() && n.size() == 4 && n[0].kind == SuboperatorType::LOAD_COLUMN &&
		       n[0].source_type == LogicalTypeId::VARCHAR && n[1].kind == SuboperatorType::LOAD_CONSTANT &&
		       n[2].kind == SuboperatorType::COMPARE && n[2].operation == ExpressionType::COMPARE_EQUAL &&
		       n[2].inputs[0].index == 0 && n[2].inputs[1].index == 1 && n[3].inputs[0].index == 2;
	}
	bool IsDirectProbe() const {
		auto &n = region.nodes;
		return EmitsSelection() && n.size() == 4 && region.column_count == 2 &&
		       n[0].kind == SuboperatorType::LOAD_COLUMN && n[1].kind == SuboperatorType::LOAD_COLUMN &&
		       n[0].source_type == LogicalTypeId::INTEGER && n[1].source_type == LogicalTypeId::INTEGER &&
		       n[0].slot == 0 && n[1].slot == 1 && n[2].kind == SuboperatorType::COMPARE &&
		       n[2].operation == ExpressionType::COMPARE_EQUAL && n[2].inputs[0].index == 0 &&
		       n[2].inputs[1].index == 1 && n[3].inputs[0].index == 2;
	}
	bool IsBigIntThreshold() const {
		auto &n = region.nodes;
		return n.size() == 4 && IsBigIntPredicate() && n[1].kind == SuboperatorType::LOAD_CONSTANT &&
		       n[2].kind == SuboperatorType::COMPARE &&
		       (n[2].operation == ExpressionType::COMPARE_LESSTHANOREQUALTO ||
		        n[2].operation == ExpressionType::COMPARE_LESSTHAN ||
		        n[2].operation == ExpressionType::COMPARE_GREATERTHAN);
	}
	bool IsDoubleThreshold() const {
		auto &n = region.nodes;
		return EmitsSelection() && n.size() == 4 && n[0].kind == SuboperatorType::LOAD_COLUMN &&
		       n[0].source_type == LogicalTypeId::DOUBLE && n[1].kind == SuboperatorType::LOAD_CONSTANT &&
		       n[2].kind == SuboperatorType::COMPARE && n[2].operation == ExpressionType::COMPARE_GREATERTHAN &&
		       n[2].inputs[0].index == 0 && n[2].inputs[1].index == 1 && n[3].inputs[0].index == 2;
	}
	bool IsContains() const {
		auto &nodes = region.nodes;
		return EmitsSelection() && nodes.size() == 4 && nodes[0].kind == SuboperatorType::LOAD_COLUMN &&
		       nodes[1].kind == SuboperatorType::LOAD_CONSTANT && nodes[2].kind == SuboperatorType::TEXT_CONTAINS &&
		       nodes[2].inputs[0].index == 0 && nodes[2].inputs[1].index == 1 && nodes[3].inputs[0].index == 2;
	}
	bool IsDictionaryPredicate() const {
		return IsDateRange() || IsContains() || IsVarcharEquality();
	}
	DUCKDB_API bool IsCheckedCastComparison() const;
	DUCKDB_API bool AcceptsBindings(const vector<LogicalType> &columns, const vector<Value> &constants) const;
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
	IUId Intern(Suboperator node) {
		for (idx_t i = 0; i < nodes.size(); i++) {
			auto &old = nodes[i];
			if (old.kind != node.kind || old.slot != node.slot || old.operation != node.operation ||
			    old.source_type != node.source_type || old.width != node.width || old.scale != node.scale ||
			    old.inputs.size() != node.inputs.size()) {
				continue;
			}
			idx_t j = 0;
			while (j < node.inputs.size() && old.inputs[j].index == node.inputs[j].index) {
				j++;
			}
			if (j == node.inputs.size()) {
				return {i};
			}
		}
		return Append(std::move(node));
	}
	IUId LoadColumn(idx_t slot, LogicalTypeId type) {
		return Append({SuboperatorType::LOAD_COLUMN, {}, slot, ExpressionType::INVALID, type});
	}
	IUId LoadConstant(idx_t slot, LogicalTypeId type) {
		return Append({SuboperatorType::LOAD_CONSTANT, {}, slot, ExpressionType::INVALID, type});
	}
	//! Verify the typed graph without claiming equivalence to a bound SQL expression.
	DUCKDB_API static Program GroupedSum();
	DUCKDB_API static Program GroupedCount();
	DUCKDB_API static Program RankedKeys();
	DUCKDB_API static Program DictionarySummary(LogicalTypeId type = LogicalTypeId::BIGINT);
	DUCKDB_API std::optional<Program> FinishFilter() &&;
	//! Ordered result IUs, including duplicates. Each retains its SQL validity.
	DUCKDB_API std::optional<Program> FinishProjection() &&;
	//! The existing int32 lowering additionally requires every original conjunct in order.
	DUCKDB_API std::optional<Program> Finish(idx_t expected_terms) &&;

private:
	std::optional<Program> FinishWithSink(SuboperatorType sink) &&;
	vector<Suboperator> nodes;
};

} // namespace selfevol
} // namespace duckdb
