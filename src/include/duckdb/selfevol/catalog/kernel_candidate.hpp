#pragma once

#include "duckdb/selfevol/runtime/kernel_contract.hpp"
#include "duckdb/selfevol/feedback/workload_profile.hpp"

namespace duckdb {
namespace selfevol {

enum class FilterPolicy : uint8_t { FIXED_EAGER };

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
	KernelABI abi;
	KernelContract contract {graph};
	FilterPolicy policy = FilterPolicy::FIXED_EAGER;
	bool dictionary_scan = false;
	bool small_direct = false;
	bool integer_heads = false;

	bool SupportsFilter(const Program &requested) const {
		auto expected = KernelABI::PublishedFilter(requested, requested.IsBigIntThreshold() &&
		                                                          abi.layout == KernelLayout::FLAT_ALL_VALID);
		return version != 0 && expected && abi.Matches(*expected) && policy == FilterPolicy::FIXED_EAGER &&
		       contract.output == KernelOutput::SELECTION && graph.Matches(requested);
	}
};

class FilterBinding;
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
	shared_ptr<const KernelCandidate> LookupBinding(FilterBinding &binding) const;
};

} // namespace selfevol
} // namespace duckdb
