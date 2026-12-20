#pragma once
#include <cstdint>
#include <cstring>

namespace duckdb {
namespace selfevol {
namespace llvm_backend {
//! Same-build protocol for the private compiler process.
struct LinkTarget {
	static constexpr uint64_t LIMIT = 1 << 20;
	uint64_t address;
	uint64_t capacity;
};

struct LinkedImage {
	static constexpr const char *NAMES[] = {
	    "project",          "project_masked", "project_indexed",  "project_indexed_masked",
	    "filter_short",     "filter_eager",   "dict_short",       "dict_eager",
	    "aggregate_batch",  "flat_count",     "dict_count",       "mask_count",
	    "top_keys",         "group_batch",    "chain_select",     "pair_sums",
	    "rank_ii",          "rank_it",        "rank_ti",          "rank_encoded",
	    "rank_before_pair", "group_probe",    "join_number",      "join_text",
	    "case_string",      "join_direct",    "join_direct_dict", "join_bitmap",
	    "row_number",       "tile_number",    "lag_index",        "scan_equal"};
	static constexpr uint32_t COUNT = sizeof(NAMES) / sizeof(NAMES[0]);
	uint32_t size = 0;
	uint32_t executable = 0;
	//! Zero means absent. Add one so a function may start at offset zero.
	uint32_t entries[COUNT] = {};

	bool Valid(uint64_t capacity, uint64_t page) const {
		if (!executable || executable > size || size > capacity || size > LinkTarget::LIMIT || !page || size % page ||
		    executable % page) {
			return false;
		}
		bool found = false;
		for (auto entry : entries) {
			if (entry > executable) {
				return false;
			}
			found |= entry != 0;
		}
		return found;
	}
};
int32_t LinkKernel(const LinkTarget &target, const char *bytes, uint64_t size);
} // namespace llvm_backend
} // namespace selfevol
} // namespace duckdb
