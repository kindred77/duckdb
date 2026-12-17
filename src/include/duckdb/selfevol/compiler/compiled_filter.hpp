#pragma once
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/selfevol/program/filter_program.hpp"

namespace duckdb {
namespace selfevol {

class CompiledFilter {
public:
	explicit CompiledFilter(FilterProgram program);
	~CompiledFilter();
	CompiledFilter(const CompiledFilter &) = delete;
	CompiledFilter &operator=(const CompiledFilter &) = delete;

	//! Empty optional means no kernel was called. The caller may use native
	//! selection.
	std::optional<idx_t> TrySelect(const DataChunk &input, SelectionVector &output, bool eager) const;

private:
	struct Module;
	unique_ptr<Module> module;
	FilterProgram program;
};
} // namespace selfevol
} // namespace duckdb
