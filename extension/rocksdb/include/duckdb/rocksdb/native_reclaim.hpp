#pragma once

#include "duckdb/common/string.hpp"
#include <cstdint>
#include <optional>
#include <stop_token>

namespace duckdb {
namespace rocks_storage {

uint32_t DefaultNativeReclaimMaxClosures();

struct NativeReclaimCursor {
	string db_session_id;
	uint32_t column_family = 0;
	uint64_t initial_max_file_number = 0;
	uint64_t last_seed_file_number = 0;
};

struct NativeReclaimOptions {
	uint64_t max_workspace_bytes = 64ULL << 20;
	uint32_t start_column_family = 0;
	uint32_t max_column_families = 1;
	uint64_t max_input_bytes = 128ULL << 20;
	uint32_t max_closures = DefaultNativeReclaimMaxClosures();
	std::optional<NativeReclaimCursor> continuation;
	std::stop_token stop_token;
};

struct NativeReclaimStats {
	uint64_t input_bytes = 0;
	uint32_t column_families_examined = 0;
	uint32_t closures_compacted = 0;
	// Planning exclusions, not unique files or measured IO savings.
	uint64_t clean_seed_candidates_skipped = 0;
	std::optional<NativeReclaimCursor> continuation;
	bool has_more = false;
};

} // namespace rocks_storage
} // namespace duckdb
