#include "duckdb/selfevol/runtime/filter_experiment.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/common/vector/constant_vector.hpp"
#include "duckdb/common/vector/dictionary_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include <algorithm>
#include <chrono>

namespace duckdb {
namespace selfevol {
idx_t CountDispatch::Execute(DataChunk &input, ExpressionExecutor &native, SelectionVector &scratch,
                             const CountKernel &kernel) {
	auto n = input.size();
	auto base = [&]() {
		return native.SelectExpression(input, scratch);
	};
	if (!n || n > STANDARD_VECTOR_SIZE || column >= input.ColumnCount()) {
		return base();
	}
	auto &v = input.data[column];
	idx_t layout;
	bool nullable;
	switch (v.GetVectorType()) {
	case VectorType::FLAT_VECTOR:
		layout = 0;
		nullable = !FlatVector::Validity(v).CannotHaveNull();
		break;
	case VectorType::DICTIONARY_VECTOR: {
		auto &child = DictionaryVector::Child(v);
		if (child.GetVectorType() != VectorType::FLAT_VECTOR) {
			return base();
		}
		layout = child.size() <= 32 ? 1 : 2;
		nullable = !FlatVector::Validity(child).CannotHaveNull();
		break;
	}
	case VectorType::CONSTANT_VECTOR:
		layout = 3;
		nullable = ConstantVector::IsNull(v);
		break;
	default:
		return base();
	}
	std::optional<idx_t> selected;
	if (rows) {
		selected = hits * n / rows;
	}
	auto generic = [&]() -> idx_t {
		auto values = v.Values<int16_t>();
		auto matches = [&](idx_t j) {
			auto entry = values[j];
			return entry.IsValid() && std::find(keys.begin(), keys.end(), int32_t(entry.GetValue())) != keys.end();
		};
		if (layout == 3) {
			return matches(0) ? n : 0;
		}
		idx_t count = 0;
		for (idx_t j = 0; j < n; j++) {
			count += matches(j);
		}
		return count;
	};
	auto run = [&](idx_t arm) -> std::optional<idx_t> {
		if (arm == 0) {
			return base();
		}
		if (arm == 1) {
			return generic();
		}
		return kernel.TryCount(input, selected);
	};
	auto key = layout * 8 + idx_t(nullable) * 4 + idx_t(n < 256) * 2 + idx_t(selected && *selected > n / 2);
	auto &cost = costs[key];
	// Retrain on a bounded interval. Reversed pairs keep the reference off the timed candidate path.
	auto step = cost.visits++ % 1024;
	if (step < 2) {
		if (!step) {
			cost.nanos = {};
		}
		std::array<std::optional<idx_t>, 3> results;
		for (idx_t j = 0; j < 3; j++) {
			auto arm = step ? 2 - j : j;
			auto start = std::chrono::steady_clock::now();
			results[arm] = run(arm);
			auto ns =
			    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
			if (!results[arm]) {
				cost.nanos[arm] = UINT64_MAX;
			} else if (cost.nanos[arm] != UINT64_MAX) {
				cost.nanos[arm] += ns;
			}
		}
		if (results[0] != results[1] || (results[2] && results[0] != results[2])) {
			throw InternalException("Membership count differential failed");
		}
		cost.best = 0;
		for (idx_t j = 1; j < 3; j++) {
			if (cost.nanos[j] < cost.nanos[cost.best]) {
				cost.best = j;
			}
		}
		samples++;
		hits = *results[0];
	} else {
		auto result = run(cost.best);
		if (!result) {
			cost.best = 0;
			hits = base();
		} else {
			hits = *result;
		}
		calls[cost.best]++;
	}
	rows = n;
	return hits;
}

} // namespace selfevol
} // namespace duckdb
