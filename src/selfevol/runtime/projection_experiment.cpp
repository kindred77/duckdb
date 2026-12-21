#include "duckdb/selfevol/runtime/projection_experiment.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "duckdb/selfevol/kernel/input/nullable_input.hpp"

namespace duckdb {
namespace selfevol {

bool ProjectionBinding::TryExecute(const DataChunk &input, DataChunk &result) const {
	if (result.ColumnCount() != references.size() + outputs.size() + literal_outputs.size() + native_outputs.size() ||
	    input.size() > result.GetCapacity()) {
		return false;
	}
	for (auto &ref : references) {
		if (ref.second >= input.ColumnCount() || result.data[ref.first].GetType() != input.data[ref.second].GetType()) {
			return false;
		}
	}
	if (masked_payload.IsValid()) {
		auto col = masked_payload.GetIndex();
		using Strings = NullableInput<string_t, LogicalTypeId::VARCHAR>;
		if (col >= input.ColumnCount() || result.data[output].GetType() != input.data[col].GetType() ||
		    input.size() > STANDARD_VECTOR_SIZE) {
			return false;
		}
		auto &values = input.data[col];
		if (values.GetType() == LogicalType::VARCHAR ? !Strings::TryBorrowProjection(values, input.size())
		                                             : !BigIntInput::TryBorrowProjection(values, input.size())) {
			return false;
		}
		Vector mask(LogicalType::BOOLEAN, input.size());
		if (!kernel->TryProjectBatch(input, slots, constants, {mask})) {
			return false;
		}
		if (!kernel->MapPayload(mask, input.data[col], result.data[output])) {
			return false;
		}
	} else if (region) {
		vector<reference<Vector>> targets;
		for (auto pos : outputs) {
			targets.emplace_back(result.data[pos]);
		}
		if (slots.empty()) {
			// Evaluate one tuple of bound literals and preserve constant vector layout.
			DataChunk single;
			single.SetChildCardinality(1);
			if (!input.size() || !kernel->TryProjectBatch(single, slots, constants, targets)) {
				return false;
			}
			for (auto &target : targets) {
				auto value = target.get().GetValue(0);
				target.get().Reference(value, count_t(input.size()));
			}
		} else if (!kernel->TryProjectBatch(input, slots, constants, targets)) {
			return false;
		}
	} else if (!kernel->TryProject(input, slots, result.data[output])) {
		return false;
	}
	for (auto &ref : references) {
		result.data[ref.first].Reference(input.data[ref.second]);
	}
	for (auto &literal : literal_outputs) {
		result.data[literal.first].Reference(literal.second, count_t(input.size()));
	}
	if (native_outputs.empty()) {
		result.CheckCardinality(input.size());
	}
	return true;
}
} // namespace selfevol
} // namespace duckdb
