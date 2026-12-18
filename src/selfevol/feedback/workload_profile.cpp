#include "duckdb/selfevol/feedback/workload_profile.hpp"
#include "duckdb/common/exception.hpp"
#include <algorithm>
#include <limits>

namespace duckdb {
namespace selfevol {
static uint64_t Sum(uint64_t a, uint64_t b) {
	return a + std::min(b, std::numeric_limits<uint64_t>::max() - a);
}

void FilterWork::Add(idx_t count, idx_t selected, bool eligible, uint64_t nanos) {
	if (selected > count) {
		throw InvalidInputException("Filter output exceeds input");
	}
	rows = Sum(rows, count);
	hits = Sum(hits, selected);
	blocks = Sum(blocks, 1);
	if (eligible && count) {
		eligible_blocks = Sum(eligible_blocks, 1);
		eligible_rows = Sum(eligible_rows, count);
		eligible_ns = Sum(eligible_ns, nanos);
	}
}

void FilterWork::Accumulate(const FilterWork &local) {
	executions = Sum(executions, local.executions);
	rows = Sum(rows, local.rows);
	hits = Sum(hits, local.hits);
	blocks = Sum(blocks, local.blocks);
	eligible_rows = Sum(eligible_rows, local.eligible_rows);
	eligible_blocks = Sum(eligible_blocks, local.eligible_blocks);
	eligible_ns = Sum(eligible_ns, local.eligible_ns);
}

void WorkloadProfile::Merge(const Program &graph, idx_t version, const FilterWork &local) {
	if (!local.rows) {
		return;
	}
	auto work = local;
	work.executions = 1;
	for (auto &entry : entries) {
		if (entry.version == version && graph.Matches(entry.graph)) {
			entry.work.Accumulate(work);
			return;
		}
	}
	if (entries.size() < CAPACITY) {
		entries.push_back({graph, version, work});
		return;
	}
	auto cold = std::min_element(entries.begin(), entries.end(), [](const HotFilter &a, const HotFilter &b) {
		return a.work.eligible_ns < b.work.eligible_ns;
	});
	dropped = Sum(dropped, 1);
	if (work.eligible_ns > cold->work.eligible_ns) {
		*cold = {graph, version, work};
	}
}

const HotFilter *WorkloadProfile::HottestNative() const {
	const HotFilter *best = nullptr;
	for (auto &entry : entries) {
		if (!entry.version && entry.work.executions >= 2 && entry.work.eligible_ns &&
		    (!best || entry.work.eligible_ns > best->work.eligible_ns)) {
			best = &entry;
		}
	}
	return best;
}
} // namespace selfevol
} // namespace duckdb
