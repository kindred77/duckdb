#pragma once
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/profiler.hpp"
#include <cstdint>
#include <optional>

namespace duckdb {
namespace rocks_storage {

// Logical data work only; independent synopsis/meta probes stay in the total.
struct ScanDataReadWork {
	std::uint64_t base_gets {0}, base_bytes {0}, delta_gets {0}, delta_bytes {0};
	std::uint64_t base_pages_decoded {0}, base_rows_decoded {0};
	std::uint64_t delta_pages_decoded {0}, delta_rows_decoded {0};
};
struct ScanStageReadMetrics {
	ScanDataReadWork early, late;
	std::uint64_t candidate_batches {0}, candidate_rows {0};
	std::uint64_t selected_batches {0}, empty_selections {0};
};

// Cursor-local, single-caller exact cumulative work counters. Disabled reads
// expose no metrics object, rather than presenting unmeasured work as zero.
// Values describe work already performed, including failed/partial Next calls.
struct ScanReadMetrics {
	// Present only after entering the candidate API with metrics enabled.
	std::optional<ScanStageReadMetrics> stages;
	// Opening a cursor on an already bound snapshot, before the first group is read.
	std::uint64_t cursor_open_ns {0};
	std::uint64_t groups_considered {0};
	std::uint64_t pages_considered {0};
	std::uint64_t candidate_rows {0};        // physical directory rows, before visibility
	std::uint64_t visible_rows {0};          // rows materialized after delete visibility
	std::uint64_t predicate_rows {0};        // rows entering the first AND conjunct
	std::uint64_t predicate_evaluations {0}; // row predicate evaluations (native vector kernels)
	std::uint64_t predicate_null_checks {0}; // checked NULL tests under a value-range proof
	// Visible source-value validation attempts, distinct from predicate evaluation.
	std::uint64_t predicate_source_utf8_checks {0};
	std::uint64_t predicate_source_null_checks {0};
	std::uint64_t filter_project_ns {0};
	std::uint64_t predicate_utf8_ns {0}; // Included in filter_project_ns.
	std::uint64_t matched_rows {0}; // successful precise filtering, before slicing
	std::uint64_t returned_rows {0};
	std::uint64_t output_batches {0};
	// Logical source attempts include repeated requests and
	// NotFound/errors; bytes count successful encoded values, including repeat
	// reads. Base counts external payload reads; file metadata is excluded.
	// These are not physical device IO or unique on-disk byte counts.
	std::uint64_t base_gets {0};
	std::uint64_t base_bytes {0};
	std::uint64_t delta_gets {0};
	std::uint64_t delta_bytes {0};
	// Successful codec decodes only; delta rows are sparse override cells,
	// distinct from physical Base rows or final selected result rows.
	std::uint64_t base_pages_decoded {0};
	std::uint64_t base_rows_decoded {0};
	std::uint64_t delta_pages_decoded {0};
	std::uint64_t delta_rows_decoded {0};
	std::uint64_t group_synopsis_checks {0}; // logical Group probes, not columns
	// Original logical directory validation attempts, including failed/partial work.
	std::uint64_t base_directory_validations {0};
	std::uint64_t base_directory_entries_examined {0};
	std::uint64_t base_directory_validation_ns {0};
	std::uint64_t base_directory_proof_checks {0};
	std::uint64_t base_directory_proof_entries_compared {0};
	std::uint64_t base_directory_proof_ns {0};
	// Inclusive ReadData time; the Base phases below are disjoint subsets.
	std::uint64_t read_data_ns {0};
	// Disjoint ReadData phases; Base payload timings below are subsets of read_base_ns.
	std::uint64_t read_prepare_ns {0};
	std::uint64_t read_base_ns {0};
	std::uint64_t read_delta_ns {0};
	std::uint64_t read_visibility_ns {0};
	// Target construction is a visibility subset; capacity/preflight/encode-build timings are disjoint subsets of it.
	std::uint64_t read_targets_ns {0};
	std::uint64_t read_target_capacity_ns {0}, read_target_preflight_ns {0}, read_target_encode_build_ns {0};
	std::uint64_t target_keys_encoded {0}, targets_constructed {0};
	std::uint64_t read_output_ns {0};
	std::uint64_t read_cleanup_ns {0};
	std::uint64_t output_cells_copied {0};
	// Manifest/coverage is a prepare subset; bind/fetch are Base subsets.
	std::uint64_t read_manifest_ns {0};
	// Manifest fetch includes snapshot lookup/locking and the returned value copy.
	std::uint64_t read_manifest_fetch_ns {0}, read_coverage_ns {0};
	// Snapshot manifest calls include transfer probes. Coverage is counted separately.
	std::uint64_t base_manifest_fetches {0}, base_coverage_checks {0};
	std::uint64_t base_manifest_entries_copied {0};
	std::uint64_t base_coverage_pages_examined {0}, base_coverage_entries_examined {0};
	std::uint64_t read_policy_ns {0};
	std::uint64_t read_staging_init_ns {0};
	std::uint64_t read_order_init_ns {0};
	std::uint64_t read_selection_order_ns {0};
	std::uint64_t read_base_bind_ns {0};
	std::uint64_t read_base_fetch_ns {0};
	std::uint64_t base_payload_read_ns {0};
	// Disjoint payload-read subsets; the file call includes the filesystem and kernel, not only disk IO.
	std::uint64_t base_io_grant_ns {0}, base_payload_file_read_ns {0};
	std::uint64_t base_payload_auth_ns {0};
	std::uint64_t base_cached_pages {0}, base_cached_bytes {0}, base_hashed_bytes {0};
	std::uint64_t base_packed_hits {0};
	std::uint64_t base_decode_ns {0};
	std::uint64_t base_copy_ns {0};
	// Delta fetch/record/index include preflight; positions/value/scatter are ReadData subsets.
	std::uint64_t delta_get_ns {0};
	std::uint64_t delta_record_decode_ns {0};
	std::uint64_t delta_index_build_ns {0};
	std::uint64_t delta_positions_ns {0};
	std::uint64_t delta_value_decode_ns {0};
	std::uint64_t delta_scatter_ns {0};
	// ReadData ordinal traversal only; cached index construction is excluded.
	std::uint64_t delta_position_ordinals_examined {0};
	std::uint64_t delta_position_selects {0};
	// Non-indexed Delta-to-selection search comparisons; excludes equal-match output visits.
	std::uint64_t delta_selection_comparisons {0};
	// Decoded physical page cells transferred or copied into Base read output.
	std::uint64_t base_page_cells_copied {0}, base_page_cells_reused {0}, base_page_cells_decoded_direct {0};
	// External Base selected reads: directory lookups per same-page run and grouping time (fetch subset).
	std::uint64_t base_selection_page_probes {0};
	std::uint64_t base_selection_plan_ns {0};
	std::uint64_t base_scatter_ns {0};
	// Completed whole-chunk transfers and completed fallback scatter cells.
	std::uint64_t base_chunks_reused {0};
	std::uint64_t base_cells_reused {0};
	std::uint64_t base_cells_scattered {0};
	std::uint64_t page_synopsis_checks {0};
	std::uint64_t synopsis_gets {0};  // independent meta values, including errors
	std::uint64_t synopsis_bytes {0}; // successful logical value bytes
	std::uint64_t synopsis_decodes {0};
	// An iterator memory limit can cause both an iterator attempt and a pinned Get for one logical read.
	std::uint64_t synopsis_pinned_gets {0}, synopsis_iterator_attempts {0}, synopsis_private_hits {0};
	std::uint64_t synopsis_fetch_ns {0}, synopsis_decode_ns {0};
	std::uint64_t groups_skipped {0};
	std::uint64_t pages_skipped {0};                // incremental, excludes skipped groups' pages
	std::uint64_t rows_pruned {0};                  // disjoint directory rows from both levels
	std::uint64_t candidate_rows_after_pruning {0}; // physical rows in admitted pages
};

class ScanReadTimer {
public:
	ScanReadTimer(optional_ptr<ScanReadMetrics> metrics, std::uint64_t ScanReadMetrics::*counter)
	    : target(metrics ? &((*metrics).*counter) : nullptr) {
		if (target) {
			profiler.emplace();
			profiler->Start();
		}
	}
	ScanReadTimer(const ScanReadTimer &) = delete;
	ScanReadTimer &operator=(const ScanReadTimer &) = delete;
	~ScanReadTimer() {
		if (profiler) {
			*target += profiler->ElapsedNanos();
		}
	}

private:
	optional_ptr<std::uint64_t> target;
	std::optional<Profiler> profiler;
};
} // namespace rocks_storage
} // namespace duckdb
