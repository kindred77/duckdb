#pragma once

#include "duckdb/common/types/value.hpp"
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>

namespace duckdb::rocks_storage {
struct AnalyzeOptions {
	uint64_t max_workspace_bytes = 128ULL << 20;
	uint64_t max_rows = UINT64_MAX;
	uint32_t distinct_bytes_per_column = 65536;
	uint32_t batch_rows = 1024;
	std::stop_token stop_token;
};
struct ColumnStatistics {
	uint32_t column = 0;
	uint64_t null_count = 0, value_bytes = 0;
	std::optional<uint64_t> distinct_count;
	bool bounds_complete = false;
	std::optional<Value> minimum, maximum;
};
struct AnalyzedStatistics {
	std::shared_ptr<const void> owner;
	uint64_t snapshot_sequence = 0, source_sequence = 0;
	uint64_t publication_revision = 0, row_count = 0;
	std::span<const ColumnStatistics> columns;
};
namespace migration::storage_common {
class WorkspaceMemoryAdmission;
}
struct StatsOptions {
	uint64_t max_workspace_bytes = 128ULL << 20;
	uint32_t max_groups = 64;
	uint64_t max_input_bytes = 64ULL << 20;
	uint32_t after_group_id = 0;
	uint32_t through_group_id = UINT32_MAX;
	std::stop_token stop_token;
	bool collect_base_layout = false;
	bool collect_delta_layout = false;
	bool collect_visible_rows = false;
	bool collect_synopsis = false;
};
struct BaseScanPageLayout {
	uint32_t group_id = 0, column_ordinal = 0, page_ordinal = 0;
	uint32_t first_row_ordinal = 0, row_count = 0, encoded_bytes = 0;
};
struct BaseScanLayout {
	uint64_t publication_revision = 0;
	uint32_t delta_page_rows = 0;
	std::shared_ptr<const void> owner;
	std::span<const BaseScanPageLayout> pages;
};
struct DeltaScanChunkLayout {
	uint32_t group_id = 0, column_ordinal = 0, chunk_ordinal = 0;
	uint32_t first_row_ordinal = 0, covered_rows = 0;
	uint64_t encoded_bytes = 0;
};
struct DeltaScanLayout {
	uint64_t publication_revision = 0;
	uint32_t delta_page_rows = 0;
	std::shared_ptr<const void> owner;
	// Stored chunks only; empty does not imply zero missing-key probes.
	std::span<const DeltaScanChunkLayout> chunks;
};
struct ScanSynopsisRange {
	uint32_t group_id = 0, column_ordinal = 0, page_ordinal = UINT32_MAX, row_count = 0;
	LogicalType type;
	bool nullable = false;
	struct Values {
		bool has_null = false;
		std::optional<Value> minimum, maximum;
	};
	// Physical slots before deletes/predicates; unknown coverage has no values.
	std::optional<Values> values;
};
struct ScanSynopsisLayout {
	uint64_t publication_revision = 0;
	uint64_t snapshot_sequence = 0; // Local replica token, not global MVCC.
	std::shared_ptr<const void> owner;
	std::span<const ScanSynopsisRange> ranges;
};
struct TabletStats {
	uint64_t input_bytes = 0;
	uint32_t next_group_id = 0, through_group_id = 0;
	bool has_more = false;
	uint64_t group_count = 0, page_count = 0, row_count = 0, page_bytes = 0;
	std::optional<BaseScanLayout> base_layout;
	std::optional<DeltaScanLayout> delta_layout;
	// Visible slots before predicates; not matching rows, NDV or count(*) authority.
	std::optional<uint64_t> visible_row_count;
	std::optional<ScanSynopsisLayout> synopsis_layout;
};
} // namespace duckdb::rocks_storage
