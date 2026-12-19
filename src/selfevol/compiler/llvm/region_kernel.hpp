#pragma once
#include "region_emitter.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/selfevol/runtime/kernel_contract.hpp"
#include "duckdb/selfevol/runtime/nullable_input.hpp"
#include <cstring>

namespace duckdb {
namespace selfevol {
namespace llvm_backend {

// A bounded batch of (payload, validity) pairs, with no borrowed host storage in the code.
struct RegionKernel {
	using Entry = uint32_t (*)(const int64_t *, int64_t *, uint32_t, const uint8_t *, const uint8_t *);
	Entry entry;
	vector<uint8_t> months, quarters;
	explicit RegionKernel(JitOwner &owner, const Program &graph) {
		RegionRequest request {};
		auto &region = graph.GetRegion();
		request.inputs = NumericCast<uint8_t>(region.column_count + region.constant_count);
		request.count = NumericCast<uint8_t>(graph.Values().size());
		for (idx_t i = 0; i < request.count; i++) {
			auto &src = region.nodes[i];
			auto &dest = request.nodes[i];
			dest.kind = src.kind;
			dest.op = src.operation;
			dest.width = src.width;
			if (src.kind == SuboperatorType::LOAD_COLUMN || src.kind == SuboperatorType::LOAD_CONSTANT) {
				dest.args[0] = NumericCast<uint8_t>(
				    src.slot + (src.kind == SuboperatorType::LOAD_COLUMN ? 0 : region.column_count));
			} else {
				if (src.inputs.size() > 3) {
					throw InvalidInputException("Unsupported region arity");
				}
				for (idx_t j = 0; j < src.inputs.size(); j++) {
					dest.args[j] = NumericCast<uint8_t>(src.inputs[j].index);
				}
			}
			if (src.kind == SuboperatorType::DATE_TRUNC_MONTH || src.kind == SuboperatorType::DATE_TRUNC_QUARTER) {
				bool month = src.kind == SuboperatorType::DATE_TRUNC_MONTH;
				auto &calendar = month ? months : quarters;
				if (!calendar.empty()) {
					continue;
				}
				constexpr idx_t days = Date::DAYS_PER_YEAR_INTERVAL;
				if (owner.pages.budget && !owner.pages.Reserve(days)) {
					throw OutOfMemoryException("JIT page budget exhausted by calendar");
				}
				calendar.resize(days);
				for (int32_t day = 0; day < Date::DAYS_PER_YEAR_INTERVAL; day++) {
					int32_t year, m, d;
					Date::Convert(date_t(day), year, m, d);
					auto first = month ? m : ((m - 1) / 3) * 3 + 1;
					calendar[day] = NumericCast<uint8_t>(day - Date::FromDate(year, first, 1).days);
				}
			}
		}
		for (auto root : region.nodes.back().inputs) {
			request.roots[request.outputs++] = NumericCast<uint8_t>(root.index);
		}
		CompileKernel<RegionEmitter>(owner, request);
		entry = reinterpret_cast<Entry>(owner.Lookup("project"));
	}

	template <class T>
	static int64_t Encode(T value) {
		if constexpr (std::is_same<T, double>::value) {
			int64_t result;
			std::memcpy(&result, &value, sizeof(result));
			return result;
		} else if constexpr (std::is_same<T, date_t>::value) {
			return value.days;
		} else if constexpr (std::is_same<T, timestamp_t>::value) {
			return value.value;
		} else {
			return static_cast<int64_t>(value);
		}
	}
	template <class T>
	static T Decode(int64_t value) {
		if constexpr (std::is_same<T, double>::value) {
			double result;
			std::memcpy(&result, &value, sizeof(result));
			return result;
		} else if constexpr (std::is_same<T, date_t>::value) {
			return date_t(static_cast<int32_t>(value));
		} else {
			return static_cast<T>(value);
		}
	}
	template <class T>
	static void Read(const Vector &column, int64_t *out) {
		for (auto item : column.Values<T>()) {
			*out++ = item.IsValid() ? Encode(item.GetValue()) : 0;
			*out++ = item.IsValid();
		}
	}
	template <class T>
	static void Write(Vector &output, const int64_t *src, idx_t n) {
		auto writer = FlatVector::Writer<T>(output, n);
		for (idx_t i = 0; i < n; i++) {
			if (src[2 * i + 1]) {
				writer.WriteValue(Decode<T>(src[2 * i]));
			} else {
				writer.WriteNull();
			}
		}
	}
	template <class FUNC>
	static bool Visit(const LogicalType &type, FUNC &&function) {
		if (type == LogicalType::DATE) {
			function(date_t(0));
			return true;
		}
		if (type == LogicalType::TIMESTAMP) {
			function(timestamp_t(0));
			return true;
		}
		switch (type.InternalType()) {
		case PhysicalType::BOOL:
			function(false);
			break;
		case PhysicalType::INT16:
			function(int16_t(0));
			break;
		case PhysicalType::INT32:
			function(int32_t(0));
			break;
		case PhysicalType::INT64:
			function(int64_t(0));
			break;
		case PhysicalType::DOUBLE:
			function(double(0));
			break;
		default:
			return false;
		}
		return true;
	}
	static bool Pack(const Vector &column, const LogicalType &type, idx_t n, int64_t *out) {
		if (column.GetType() != type || !column.GetBufferRef() || column.size() != n) {
			return false;
		}
		auto layout = column.GetVectorType();
		if (layout == VectorType::DICTIONARY_VECTOR) {
			auto &child = DictionaryVector::Child(column);
			auto &sel = DictionaryVector::SelVector(column);
			if (!child.GetBufferRef() || child.GetVectorType() != VectorType::FLAT_VECTOR || child.GetType() != type ||
			    !sel.data() || sel.Capacity() < n) {
				return false;
			}
			for (idx_t i = 0; i < n; i++) {
				if (sel.get_index(i) >= child.size()) {
					return false;
				}
			}
		} else if (layout != VectorType::FLAT_VECTOR && layout != VectorType::CONSTANT_VECTOR) {
			return false;
		}
		return Visit(type, [&](auto tag) { Read<decltype(tag)>(column, out); });
	}
	bool Run(const KernelContract &contract, const DataChunk &input, const vector<idx_t> &slots,
	         const vector<Value> &constants, vector<int64_t> &result) const {
		auto n = input.size();
		if (!n || n > STANDARD_VECTOR_SIZE || slots.size() != contract.columns.size() ||
		    constants.size() != contract.constants.size()) {
			return false;
		}
		vector<int64_t> packed(2 * n * (slots.size() + constants.size()));
		for (idx_t i = 0; i < slots.size(); i++) {
			if (slots[i] >= input.ColumnCount() ||
			    !Pack(input.data[slots[i]], contract.columns[i], n, packed.data() + 2 * i * n)) {
				return false;
			}
		}
		for (idx_t i = 0; i < constants.size(); i++) {
			Vector value(constants[i], count_t(n));
			if (!Pack(value, contract.constants[i], n, packed.data() + 2 * (slots.size() + i) * n)) {
				return false;
			}
		}
		result.resize(2 * n * MaxValue<idx_t>(1, contract.values.size()));
		return entry(packed.data(), result.data(), NumericCast<uint32_t>(n), months.data(), quarters.data()) != 0;
	}
};
} // namespace llvm_backend
} // namespace selfevol
} // namespace duckdb
