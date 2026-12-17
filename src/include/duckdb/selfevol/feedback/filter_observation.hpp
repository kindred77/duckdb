#pragma once

#include "duckdb/selfevol/feedback/workload_profile.hpp"
#include "duckdb/selfevol/program/filter_program.hpp"

namespace duckdb {
class ClientContext;
class DataChunk;
namespace selfevol {

struct FilterWindow {
	WorkloadProfile profile;
	idx_t unsupported_rows = 0;
	idx_t unsupported_blocks = 0;
	idx_t dropped_local = 0;
};

struct PendingFilters;

//! Opt in between queries on one connection. Take drains the database window.
class FilterObservation {
public:
	DUCKDB_API static void Enable(ClientContext &context);
	DUCKDB_API static void Disable(ClientContext &context);
	DUCKDB_API static FilterWindow Take(ClientContext &context);
	static unique_ptr<FilterObservation> Create(ClientContext &context, const Expression &expr);
	bool Eligible(const DataChunk &input) const;
	void Record(idx_t rows, idx_t hits, bool eligible, uint64_t nanos);
	void Finalize(idx_t version);
	void Reset();

private:
	FilterObservation(shared_ptr<PendingFilters> pending_p, const Expression &expr);
	shared_ptr<PendingFilters> pending;
	std::optional<FilterBinding> binding;
	FilterWork local;
};
} // namespace selfevol
} // namespace duckdb
