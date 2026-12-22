#pragma once
#include "duckdb/selfevol/program/work_sample.hpp"

namespace duckdb {
namespace selfevol {
//! Synchronization belongs to the instance catalog. Version zero is native.
class WorkloadProfile {
public:
	static constexpr idx_t CAPACITY = 16;
	DUCKDB_API void Merge(const Program &graph, idx_t version, const FilterWork &local);
	idx_t Dropped() const {
		return dropped;
	}
	const vector<HotFilter> &Entries() const {
		return entries;
	}

private:
	vector<HotFilter> entries;
	idx_t dropped = 0;
};
} // namespace selfevol
} // namespace duckdb
