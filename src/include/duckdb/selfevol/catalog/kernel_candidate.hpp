#pragma once

#include "duckdb/common/vector_size.hpp"
#include "duckdb/selfevol/feedback/workload_profile.hpp"

namespace duckdb {
namespace selfevol {

enum class FilterPolicy : uint8_t { FIXED_EAGER };
enum class FilterLayout : uint8_t { FLAT_INT32_ALL_VALID, SMALLINT_FLAT_OR_DICTIONARY };
enum class FilterFallback : uint8_t { NATIVE_BATCH };

//! Process-local planning evidence. Validation times cover the same number
//! of synthetic rows per arm. They are not optimizer cost units.
struct KernelEvidence {
	FilterWork native_window;
	idx_t validation_rows;
	double validation_native_ns;
	double validation_fixed_ns;
};

//! Published read-only. Contains no binding, executable address or lease.
struct KernelCandidate {
	Program graph;
	idx_t version;
	KernelEvidence evidence;
	idx_t abi_version = graph.IsSmallIntSet() ? 2U : 1U;
	FilterPolicy policy = FilterPolicy::FIXED_EAGER;
	FilterLayout layout =
	    graph.IsSmallIntSet() ? FilterLayout::SMALLINT_FLAT_OR_DICTIONARY : FilterLayout::FLAT_INT32_ALL_VALID;
	FilterFallback fallback = FilterFallback::NATIVE_BATCH;
	idx_t max_batch_rows = STANDARD_VECTOR_SIZE;
};

struct KernelVersion;
class KernelCatalog;

//! Capture once per planning attempt and retain through physical binding.
//! An empty snapshot stays empty. Quarantine overrides snapshot visibility.
class KernelSnapshot {
	friend class KernelCatalog;
	shared_ptr<KernelVersion> version;
	idx_t generation;
	KernelSnapshot(shared_ptr<KernelVersion> version_p, idx_t generation_p)
	    : version(std::move(version_p)), generation(generation_p) {
	}

public:
	idx_t Generation() const {
		return generation;
	}
	shared_ptr<const KernelCandidate> Lookup(const Program &graph) const;
};

} // namespace selfevol
} // namespace duckdb
