#include "duckdb/selfevol/runtime/scan_selection.hpp"
#include "duckdb/selfevol/runtime/dictionary_selection.hpp"
#include "duckdb/planner/table_filter_state.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include <array>
#include <cstring>

namespace duckdb {
namespace selfevol {
namespace {
class ScanSelection final : public ExpressionFilterExecutor {
public:
	ScanSelection(unique_ptr<FilterKernel> kernel_p, ExpressionFilterState &state_p)
	    : kernel(std::move(kernel_p)), state(state_p), native(std::move(state_p.fast_executor)) {
	}
	unique_ptr<TableFilterCache> CreateCache(Vector &values, idx_t count) override {
		return CreateScanCache(*this, values, count);
	}
	idx_t FilterSelection(SelectionVector &sel, Vector &column, idx_t scanned, idx_t &approved) override {
		auto fallback = [&]() {
			return native ? native->FilterSelection(sel, column, scanned, approved)
			              : state.ExecuteGeneric(sel, column, scanned, approved);
		};
		if (!approved || approved > STANDARD_VECTOR_SIZE || approved > scanned || scanned > column.size() ||
		    (sel.IsSet() && sel.Capacity() < approved)) {
			return fallback();
		}
		static constexpr auto consecutive = [] {
			std::array<sel_t, STANDARD_VECTOR_SIZE> ids {};
			for (sel_t i = 0; i < STANDARD_VECTOR_SIZE; i++) {
				ids[i] = i;
			}
			return ids;
		}();
		bool identity = approved == column.size() &&
		                (!sel.IsSet() || std::memcmp(sel.data(), consecutive.data(), approved * sizeof(sel_t)) == 0);
		if (!identity && sel.IsSet()) {
			sel_t last = 0;
			for (idx_t i = 0; i < approved; i++) {
				last = MaxValue(last, sel.data()[i]);
			}
			if (last >= scanned) {
				return fallback();
			}
		}
		SelectionVector hits(STANDARD_VECTOR_SIZE);
		std::optional<idx_t> count;
		if (!identity && sel.IsSet()) {
			count = mapped_kernel.TryScan(column, sel, approved, hits);
		}
		const bool mapped = count.has_value();
		if (!mapped) {
			DataChunk input;
			if (identity) {
				input.data.emplace_back(Vector::Ref(column));
			} else if (sel.IsSet()) {
				input.data.emplace_back(column, sel, approved);
			} else {
				return fallback();
			}
			input.CheckCardinality(approved);

			count = selection.TrySelect(input, hits);
		}
		if (!count) {
			return fallback();
		}
		if (*count > approved) {
			throw InternalException("Invalid scan selection size");
		}
		sel_t last = 0;
		for (idx_t i = 0; i < *count; i++) {
			last = MaxValue(last, hits.data()[i]);
		}
		if (last >= (mapped ? scanned : approved)) {
			throw InternalException("Invalid scan selection index");
		}
		if (!identity && !mapped && *count != approved) {
			for (idx_t i = 0; i < *count; i++) {
				hits.set_index(i, sel.get_index(hits.get_index(i)));
			}
		}
		if (*count != approved) {
			sel.Initialize(hits);
		}
		approved = *count;
		return approved;
	}

private:
	unique_ptr<FilterKernel> kernel;
	const ScanKernel &mapped_kernel = *kernel;
	const SelectionKernel &selection = *kernel;
	ExpressionFilterState &state;
	unique_ptr<ExpressionFilterExecutor> native;
};
} // namespace

void InstallScanSelection(ExpressionFilterState &state, unique_ptr<FilterKernel> code) {
	state.fast_executor = make_uniq<ScanSelection>(std::move(code), state);
	// Only pure expressions can replace the native result cache. Adaptive feedback must stay live.
	state.can_cache = state.can_cache_result;
	state.can_cache_result = false;
}
} // namespace selfevol
} // namespace duckdb
