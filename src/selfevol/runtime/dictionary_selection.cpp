#include "duckdb/selfevol/runtime/dictionary_selection.hpp"
#include "duckdb/common/vector_size.hpp"
#include "duckdb/common/exception.hpp"
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#endif

namespace duckdb {
namespace selfevol {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
template <bool SINGLE>
__attribute__((target("avx512f"))) static idx_t SelectSparse(std::array<sel_t, SparseSelection::CAPACITY> keys,
                                                             const SelectionVector &values, SelectionVector &result,
                                                             idx_t count) {
	static_assert(sizeof(sel_t) == 4, "Dictionary positions must be 32 bits");
	auto offsets = _mm512_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
	idx_t selected = 0;
	idx_t i = 0;
	for (; i + 16 <= count; i += 16) {
		auto ids = _mm512_loadu_si512(values.data() + i);
		__mmask16 hits = _mm512_cmpeq_epi32_mask(ids, _mm512_set1_epi32(static_cast<int32_t>(keys[0])));
		if (!SINGLE) {
			for (idx_t k = 1; k < keys.size(); k++) {
				hits =
				    _kor_mask16(hits, _mm512_cmpeq_epi32_mask(ids, _mm512_set1_epi32(static_cast<int32_t>(keys[k]))));
			}
		}
		// A full input group guarantees room for all lanes, even when the mask is empty.
		_mm512_storeu_si512(result.data() + selected, _mm512_maskz_compress_epi32(hits, offsets));
		selected += __builtin_popcount(hits);
		offsets = _mm512_add_epi32(offsets, _mm512_set1_epi32(16));
	}
	for (; i < count; i++) {
		for (auto key : keys) {
			if (values.get_index(i) == key) {
				result.set_index(selected++, i);
				break;
			}
		}
	}
	return selected;
}
#endif

bool SparseSelection::Available() {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
	return __builtin_cpu_supports("avx512f");
#else
	return false;
#endif
}

idx_t SparseSelection::Select(const SelectionVector &values, SelectionVector &result, idx_t count) const {
	if (!values.IsSet() || values.Capacity() < count || !result.IsSet() || result.Capacity() < count ||
	    count > STANDARD_VECTOR_SIZE) {
		throw InternalException("Invalid dictionary selection bounds");
	}
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
	if (Available()) {
		bool single = keys[0] == keys[1] && keys[0] == keys[2] && keys[0] == keys[3];
		return single ? SelectSparse<true>(keys, values, result, count)
		              : SelectSparse<false>(keys, values, result, count);
	}
#endif
	idx_t hits = 0;
	for (idx_t i = 0; i < count; i++) {
		for (auto key : keys) {
			if (values.get_index(i) == key) {
				result.set_index(hits++, i);
				break;
			}
		}
	}
	return hits;
}

} // namespace selfevol
} // namespace duckdb
