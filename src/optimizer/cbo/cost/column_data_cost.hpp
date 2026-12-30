#pragma once
#include "duckdb/optimizer/cbo/cost/cost_preparation.hpp"
namespace duckdb {
namespace cbo {
struct ColumnDataProgress {
	void Prepare(CostMetadata &metadata, GroupExpressionId expression, idx_t child_index,
	             optional_ptr<const CostContext> producer, NativeCandidateWork &work);
	void Materialize(const SelectedCostInputs &inputs, CostInput &cost, idx_t slot);
	optional<CostColumnDataBlock> block;
	optional<NativeStatisticsColumns> columns;
	Memo::SlotMappingProgress mapping;
	optional_ptr<const CostContext> scan;
	optional<bool> use_totals;
	idx_t slot = 0;
	bool descriptor = false;
	idx_t heap_length = 0;
	idx_t remaining = 0;
};

} // namespace cbo
} // namespace duckdb
