#pragma once
#include "duckdb/selfevol/kernel/filter_executable.hpp"
#include "duckdb/selfevol/kernel/jit_page_budget.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/selfevol/program/filter_program.hpp"

namespace duckdb {
namespace selfevol {

class FilterTrial;
class CompiledFilter final : public FilterExecutable {
public:
	explicit CompiledFilter(FilterBinding binding, bool eager_only = false, SetVariant variant = SetVariant::LINEAR,
	                        shared_ptr<JitPageBudget> pages = nullptr, bool small_direct = false);
	static bool Supports(const FilterBinding &binding, SetVariant variant);
	SetVariant Variant() const override;
	const Program &Graph() const override {
		return binding.Graph();
	}
	//! Compare the full graph once at bind time. Both bindings retain the code.
	unique_ptr<CompiledFilter> Rebind(FilterBinding other) const;
	unique_ptr<FilterExecutable> BindCode(FilterBinding other) const override {
		return Rebind(std::move(other));
	}
	~CompiledFilter() override;
	CompiledFilter(const CompiledFilter &) = delete;
	CompiledFilter &operator=(const CompiledFilter &) = delete;

	//! Empty optional discards any scratch selection. Re-evaluate the untouched input natively.
	std::optional<idx_t> TrySelect(const DataChunk &input, SelectionVector &output, bool eager) const override;
	std::optional<idx_t> GenericCount(const DataChunk &input) const;
	std::optional<idx_t> TryCount(const DataChunk &input, optional_ptr<const CountPolicy> model = nullptr,
	                              std::optional<idx_t> selected = {},
	                              optional_ptr<bool> generic = nullptr) const override;
	std::optional<idx_t> TryDirect(const Vector &, array_ptr<const uint64_t>, int32_t, Vector &, SelectionVector &,
	                               optional_ptr<SelectionVector>, std::optional<array_ptr<bool>> flags = std::nullopt,
	                               idx_t domain = 0) const override;
	std::optional<idx_t> TryHeads(const Vector &keys, const Vector &hashes, const JoinDirectory &table,
	                              Vector &pointers, SelectionVector &out,
	                              optional_ptr<idx_t> compacted = nullptr) const override;
	std::optional<idx_t> TryChain(const Vector &probe, const Vector &pointers, const SelectionVector &sel, idx_t n,
	                              idx_t offset, idx_t column, SelectionVector &out) const override;
	std::optional<idx_t> TryScan(const Vector &column, const SelectionVector &sel, idx_t count,
	                             SelectionVector &output) const override;

	std::optional<idx_t> TrySelect(const DataChunk &input, SelectionVector &output, FilterTrial &trial) const;

private:
	std::optional<idx_t> Select(const DataChunk &input, SelectionVector &output, bool eager, FilterTrial *trial) const;
	struct Module;
	CompiledFilter(shared_ptr<Module> module, FilterBinding binding);
	shared_ptr<Module> module;
	FilterBinding binding;
	void BindBitmap();
	int32_t minimum = 0;
	uint64_t bits = 0;
};
} // namespace selfevol
} // namespace duckdb
