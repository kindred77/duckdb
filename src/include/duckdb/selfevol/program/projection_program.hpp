#pragma once

#include "duckdb/selfevol/program/program.hpp"
#include "duckdb/common/types/value.hpp"

namespace duckdb {
namespace selfevol {

enum class ProjectionKind : uint8_t {
	PRODUCT = 1,
	MONTH,
	WIDEN,
	DATE_DIFFERENCE,
	REGION,
	QUARTER,
	DAY_OF_WEEK,
	PACKED_BANDS,
	WIDE_PRODUCT,
	DOUBLE_BANDS,
	DATE_BANDS,
	TEXT_EQUAL,
	PAIRED_BANDS
};

struct ProjectionPlan {
	vector<idx_t> slots;
	idx_t output = 0;
	optional_idx masked_payload;
	vector<idx_t> native_outputs;
	vector<idx_t> outputs;
	vector<Value> constants;
	std::optional<Program> region;
	ProjectionKind kind = ProjectionKind::PRODUCT;
	DUCKDB_API Program Graph() const;
	vector<std::pair<idx_t, idx_t>> references;
	vector<std::pair<idx_t, Value>> literal_outputs;
};

class ProjectionPrograms {
public:
	DUCKDB_API static Program Product();
	DUCKDB_API static Program Month();
	DUCKDB_API static Program Quarter();
	DUCKDB_API static Program DayOfWeek();
	DUCKDB_API static Program PackedBands(LogicalTypeId input_type = LogicalTypeId::BIGINT, idx_t count = 4);
	DUCKDB_API static Program WideProduct();
	DUCKDB_API static Program TextEqual();
	DUCKDB_API static Program PairedBands();
	DUCKDB_API static ProjectionKind Classify(const Program &graph);
	DUCKDB_API static Program Widen();
	DUCKDB_API static Program DateDifference();
};

} // namespace selfevol
} // namespace duckdb
