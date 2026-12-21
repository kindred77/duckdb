#include "duckdb/common/bit_utils.hpp"
#include "duckdb/selfevol/runtime/aggregate_experiment.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/common/vector/constant_vector.hpp"
#include "duckdb/common/vector/dictionary_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/types/hash.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/context.hpp"

namespace duckdb {
namespace selfevol {

namespace {
constexpr const char *KEY_NAME = "selfevol.experimental_keys.v1";
const char KEY_TAG = 0;
class KeyState final : public ClientContextState {
public:
	const void *GetStateTag() const override {
		return &KEY_TAG;
	}
	shared_ptr<KeyExperiment> metrics = make_shared_ptr<KeyExperiment>();
};
} // namespace
shared_ptr<KeyExperiment> KeyExperiment::Enable(ClientContext &context) {
	auto state = make_shared_ptr<KeyState>();
	if (context.GetContext().GetRegisteredState().GetOrInsert(KEY_NAME, state) != state) {
		throw InvalidInputException("Duplicate key experiment");
	}
	return state->metrics;
}
void KeyExperiment::Disable(ClientContext &context) {
	context.GetContext().GetRegisteredState().RemoveIf(
	    KEY_NAME, [](ClientContextState &s) { return s.GetStateTag() == &KEY_TAG; });
}
shared_ptr<KeyExperiment> KeyExperiment::Capture(ClientContext &context) {
	shared_ptr<KeyExperiment> metrics;
	context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &s) {
		if (s.GetStateTag() == &KEY_TAG) {
			metrics = s.Cast<KeyState>().metrics;
		}
	});
	return metrics;
}
idx_t KeyExperiment::Encode(Vector &column) {
	auto n = column.size();
	if (column.GetType() != LogicalType::BIGINT || column.GetVectorType() != VectorType::FLAT_VECTOR || n < 3 ||
	    n > STANDARD_VECTOR_SIZE) {
		return 0;
	}
	constexpr idx_t LIMIT = 256;
	unordered_map<int64_t, idx_t> index;
	int64_t keys[LIMIT];
	optional_idx null_id;
	idx_t count = 0;
	SelectionVector ids(n);
	auto values = column.Values<int64_t>();
	for (idx_t row = 0; row < n; row++) {
		auto entry = values[row];
		idx_t id;
		if (!entry.IsValid()) {
			if (!null_id.IsValid()) {
				null_id = count++;
			}
			id = null_id.GetIndex();
		} else {
			auto inserted = index.emplace(entry.GetValue(), count);
			if (inserted.second) {
				count++;
			}
			id = inserted.first->second;
		}
		if (count > LIMIT || count * 2 >= n) {
			return 0;
		}
		if (entry.IsValid()) {
			keys[id] = entry.GetValue();
		}
		ids.set_index(row, NumericCast<sel_t>(id));
	}
	Vector child(LogicalType::BIGINT, count);
	{
		auto writer = FlatVector::Writer<int64_t>(child, count);
		for (idx_t j = 0; j < count; j++) {
			if (null_id.IsValid() && j == null_id.GetIndex()) {
				writer.WriteNull();
			} else {
				writer.WriteValue(keys[j]);
			}
		}
	}
	// A fresh, anonymous dictionary prevents address reuse across batches.
	column.Dictionary(child, count, ids, n);
	return count;
}

} // namespace selfevol
} // namespace duckdb
