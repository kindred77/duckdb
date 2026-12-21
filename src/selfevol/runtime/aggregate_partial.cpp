#include "duckdb/selfevol/runtime/aggregate_experiment.hpp"
#include "duckdb/execution/operator/aggregate/aggregate_object.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/vector/constant_vector.hpp"
#include "duckdb/common/vector/dictionary_vector.hpp"
#include "duckdb/selfevol/kernel/input/nullable_input.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"

namespace duckdb {
namespace selfevol {

static std::optional<idx_t> TextExtreme(AggregatePartial &part, const Vector &source) {
	using Strings = NullableInput<string_t, LogicalTypeId::VARCHAR>;
	if (source.GetVectorType() != VectorType::DICTIONARY_VECTOR || DictionaryVector::Child(source).size() > 64) {
		return std::nullopt;
	}
	auto view = Strings::TryBorrowIndexed(source, source.size());
	if (!view) {
		return std::nullopt;
	}
	auto mask = part.code->Present(array_ptr<const sel_t>(view->indices, source.size()));
	if (!mask) {
		return std::nullopt;
	}
	auto &child = DictionaryVector::Child(source);
	auto values = child.Values<string_t>();
	optional_idx best;
	for (auto item : values) {
		if (!item.IsValid() || !(*mask & (uint64_t(1) << item.GetIndex()))) {
			continue;
		}
		if (!best.IsValid() ||
		    (part.operation == BigIntReduction::MIN ? item.GetValue() < values[best.GetIndex()].GetValue()
		                                            : item.GetValue() > values[best.GetIndex()].GetValue())) {
			best = item.GetIndex();
		}
	}
	if (!best.IsValid()) {
		return std::nullopt;
	}
	part.partial.data[0].Reference(child.GetValue(best.GetIndex()), count_t(1));
	part.partial.CheckCardinality(1);
	return 1;
}

std::optional<idx_t> AggregatePartial::PreparePartial(DataChunk &chunk, std::optional<idx_t> shared_count) {
	if (!selected || code->operation == BigIntReduction::HOST_COUNT_STAR ||
	    code->operation == BigIntReduction::COUNT_STAR) {
		return selected;
	}
	if (partial.data[0].GetType() == LogicalType::VARCHAR) {
		if (filter && !filter->all_selected) {
			Vector slice(chunk.data[column], filter->true_sel, selected);
			return TextExtreme(*this, slice);
		}
		return TextExtreme(*this, chunk.data[column]);
	}
	auto compute = [&](Vector &source) {
		if (source.GetType() == LogicalType::BIGINT) {
			return code->Partial(source, valid);
		}
		Vector widened(LogicalType::BIGINT, selected);
		if (source.GetType() == LogicalType::DATE) {
			auto writer = FlatVector::Writer<int64_t>(widened, selected);
			for (auto date : source.Values<date_t>()) {
				if (date.IsValid()) {
					writer.WriteValue(date.GetValue().days);
				} else {
					writer.WriteNull();
				}
			}
		} else {
			VectorOperations::DefaultCast(source, widened, selected);
		}
		return code->Partial(widened, valid);
	};
	std::optional<int64_t> value;
	if (shared_count) {
		value = NumericCast<int64_t>(*shared_count);
	} else if (filter && !filter->all_selected) {
		Vector slice(chunk.data[column], filter->true_sel, selected);
		value = compute(slice);
	} else {
		auto &source = chunk.data[column];
		value = compute(source);
	}
	if (!value) {
		return std::nullopt;
	}
	return Store(*value);
}
std::optional<idx_t> AggregatePartial::Store(int64_t value) {
	// COUNT consumes one non-null constant run of exactly the valid input cardinality.
	auto count = operation == BigIntReduction::COUNT ? NumericCast<idx_t>(value) : 1;
	if (count > selected) {
		throw InternalException("Invalid aggregate partial count");
	}
	if (count) {
		if (operation == BigIntReduction::COUNT) {
			partial.data[0].BufferMutable().SetVectorSize(count);
		} else if (partial.data[0].GetType() == LogicalType::DATE) {
			partial.data[0].Reference(Value::DATE(date_t(NumericCast<int32_t>(value))), count_t(1));
		} else if (partial.data[0].GetType() != LogicalType::BIGINT) {
			auto typed = Value::BIGINT(value).DefaultTryCastAs(partial.data[0].GetType());
			if (!typed) {
				return std::nullopt;
			}
			partial.data[0].Reference(*typed, count_t(1));
		} else {
			auto writer = FlatVector::Writer<int64_t>(partial.data[0], 1);
			writer.WriteValue(value);
		}
		partial.CheckCardinality(count);
	}
	return count;
}

} // namespace selfevol
} // namespace duckdb
