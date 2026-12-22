#pragma once
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/selfevol/program/filter_program.hpp"

namespace duckdb {
namespace selfevol {

enum class SetVariant : uint8_t { LINEAR, BITMAP, DICTIONARY_LOOKUP };

struct JoinDirectory;
//! Callers supply the count decision. Calibration stays outside the compiler.
class CountPolicy {
public:
	enum class Path : uint8_t { NATIVE, GENERIC, LLVM };
	virtual Path SelectCount(const FilterBinding &binding, idx_t rows, idx_t entries,
	                         std::optional<idx_t> selected) const = 0;

	virtual ~CountPolicy() = default;
};

//! An already built executable. The catalog can bind and invoke it, never compile it.
class FilterExecutable {
public:
	virtual ~FilterExecutable() = default;
	virtual SetVariant Variant() const = 0;
	virtual const Program &Graph() const = 0;
	virtual unique_ptr<FilterExecutable> BindCode(FilterBinding other) const = 0;
	virtual std::optional<idx_t> TrySelect(const DataChunk &input, SelectionVector &output, bool eager) const = 0;
	virtual std::optional<idx_t> TryCount(const DataChunk &input, optional_ptr<const CountPolicy> model = nullptr,
	                                      std::optional<idx_t> selected = {},
	                                      optional_ptr<bool> generic = nullptr) const = 0;
	virtual std::optional<idx_t> TryDirect(const Vector &, array_ptr<const uint64_t>, int32_t, Vector &,
	                                       SelectionVector &, optional_ptr<SelectionVector>,
	                                       std::optional<array_ptr<bool>> flags = std::nullopt,
	                                       idx_t domain = 0) const = 0;
	virtual std::optional<idx_t> TryHeads(const Vector &keys, const Vector &hashes, const JoinDirectory &table,
	                                      Vector &pointers, SelectionVector &out,
	                                      optional_ptr<idx_t> compacted = nullptr) const = 0;
	virtual std::optional<idx_t> TryChain(const Vector &probe, const Vector &pointers, const SelectionVector &sel,
	                                      idx_t n, idx_t offset, idx_t column, SelectionVector &out) const = 0;
	virtual std::optional<idx_t> TryScan(const Vector &column, const SelectionVector &sel, idx_t count,
	                                     SelectionVector &output) const = 0;
};
} // namespace selfevol
} // namespace duckdb
