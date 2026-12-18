#pragma once

#include "duckdb/selfevol/feedback/computation_pattern.hpp"
#include "duckdb/selfevol/program/filter_program.hpp"

namespace duckdb {
class ClientContext;
class DataChunk;
namespace selfevol {

struct FilterWindow {
	WorkloadProfile profile;
	PatternProfile patterns;
	idx_t unsupported_rows = 0;
	idx_t unsupported_blocks = 0;
	idx_t dropped_local = 0;
};

struct PendingFilters;

//! Opt in between queries on one connection. Take drains the database window.
class FilterObservation {
public:
	DUCKDB_API static void Enable(ClientContext &context);
	//! Separate diagnostic mode. Zero budget counts only. Disable before changing modes.
	DUCKDB_API static void EnableDiscovery(ClientContext &context, idx_t timed_blocks);
	DUCKDB_API static void Disable(ClientContext &context);
	DUCKDB_API static FilterWindow Take(ClientContext &context);
	static unique_ptr<FilterObservation> Create(ClientContext &context, const Expression &expr);
	bool Eligible(const DataChunk &input) const;
	bool ShouldTime(bool eligible);
	void Record(idx_t rows, idx_t hits, bool eligible, uint64_t nanos, bool timed);
	void Finalize(idx_t version);
	void Reset();

private:
	FilterObservation(shared_ptr<PendingFilters> pending_p, const Expression &expr);
	shared_ptr<PendingFilters> pending;
	std::optional<FilterBinding> binding;
	unique_ptr<ComputationPattern> pattern;
	PatternWork local;
};
} // namespace selfevol
} // namespace duckdb
