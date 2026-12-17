#pragma once
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/selfevol/program/filter_program.hpp"

namespace duckdb {
namespace selfevol {

class KernelTrial;
class CompiledFilter {
public:
	explicit CompiledFilter(FilterBinding binding, bool eager_only = false);
	const Program &Graph() const {
		return binding.Graph();
	}
	//! Compare the full graph once at bind time. Both bindings retain the code.
	unique_ptr<CompiledFilter> Rebind(FilterBinding other) const;
	~CompiledFilter();
	CompiledFilter(const CompiledFilter &) = delete;
	CompiledFilter &operator=(const CompiledFilter &) = delete;

	//! Empty optional means no kernel was called. The caller may use native
	//! selection.
	std::optional<idx_t> TrySelect(const DataChunk &input, SelectionVector &output, bool eager) const;

	std::optional<idx_t> TrySelect(const DataChunk &input, SelectionVector &output, KernelTrial &trial) const;

private:
	std::optional<idx_t> Select(const DataChunk &input, SelectionVector &output, bool eager, KernelTrial *trial) const;
	struct Module;
	CompiledFilter(shared_ptr<Module> module, FilterBinding binding);
	shared_ptr<Module> module;
	FilterBinding binding;
};
} // namespace selfevol
} // namespace duckdb
