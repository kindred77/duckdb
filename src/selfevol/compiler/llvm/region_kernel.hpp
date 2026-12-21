#pragma once
#include "jit_artifact.hpp"
#include "region_emitter.hpp"
#include "duckdb/selfevol/kernel/input/month_input.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/selfevol/kernel/kernel_contract.hpp"
#include "duckdb/selfevol/kernel/input/nullable_input.hpp"
#include "duckdb/common/operator/add.hpp"
#include "duckdb/common/vector/sequence_vector.hpp"
#include <cstring>

namespace duckdb {
namespace selfevol {
namespace llvm_backend {

// Synchronous, non-owning descriptors. Only widths and slot numbers cross the worker boundary.
struct RegionKernel {
	using Entry = uint32_t (*)(const void *const *, void *, uint32_t, const uint8_t *, const uint8_t *,
	                           const validity_t *);
	using ChainEntry = uint32_t (*)(const void *, const data_ptr_t *, const sel_t *, uint32_t, uint32_t, uint32_t,
	                                sel_t *, const void *, const void *);
	using HeadsEntry = uint32_t (*)(const void *, const hash_t *, const void *, uint64_t, uint64_t, uint64_t, uint64_t,
	                                uint32_t, data_ptr_t *, sel_t *, const int64_t *, uint64_t);
	HeadsEntry number = nullptr, text_heads = nullptr;
	using DirectEntry = uint32_t (*)(const int32_t *, const uint64_t *, int64_t, uint64_t, uint32_t, void *, sel_t *,
	                                 uint32_t);
	DirectEntry direct_probe = nullptr, direct_dict = nullptr, bitmap_probe = nullptr;
	using StringEntry = void (*)(const bool *, const sel_t *, const validity_t *, const sel_t *, uint32_t, uint32_t,
	                             void *);
	StringEntry strings = nullptr;
	ChainEntry chain = nullptr;
	Entry entry;
	Entry direct = nullptr;
	Entry scalar = nullptr;
	Entry mapped = nullptr;
	Entry checked_boolean = nullptr;
	Entry residual = nullptr;
	vector<uint8_t> months, quarters;
	explicit RegionKernel(JitOwner &owner, const Program &graph, bool small_direct = false) {
		RegionRequest request {};
		request.selection = graph.EmitsSelection();
		request.small_direct = small_direct;
		auto &region = graph.GetRegion();
		request.inputs = NumericCast<uint8_t>(region.column_count + region.constant_count);
		request.count = NumericCast<uint8_t>(graph.Values().size());
		for (idx_t i = 0; i < request.count; i++) {
			auto &src = region.nodes[i];
			auto &dest = request.nodes[i];
			dest.kind = src.kind;
			dest.label = graph.Values()[i].type == LogicalType::UHUGEINT;
			dest.op = src.operation;
			dest.double_compare =
			    src.kind == SuboperatorType::COMPARE && graph.Values()[src.inputs[0].index].type == LogicalType::DOUBLE;
			dest.width = src.width;
			if (src.kind == SuboperatorType::SCALE_DECIMAL) {
				auto &source = graph.Values()[src.inputs[0].index].type;
				if (source == LogicalType::DOUBLE) {
					dest.args[2] = 1;
					dest.args[1] = src.scale;
				} else {
					auto scale = DecimalType::GetScale(source);
					dest.args[2] = scale > src.scale ? 2 : 0;
					dest.args[1] = scale > src.scale ? scale - src.scale : src.scale - scale;
				}
			}
			dest.bytes = graph.Values()[i].type == LogicalType::VARCHAR
			                 ? 0
			                 : NumericCast<uint8_t>(GetTypeIdSize(graph.Values()[i].type.InternalType()));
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
					calendar[day] = CalendarOffset(day, !month);
				}
			}
		}
		for (auto root : region.nodes.back().inputs) {
			request.roots[request.outputs++] = NumericCast<uint8_t>(root.index);
		}
		CompileKernel<RegionEmitter>(owner, request);
		if (RegionEmitter::StringCase(request)) {
			strings = reinterpret_cast<StringEntry>(owner.Lookup("case_string"));
		}
		if (RegionEmitter::CanChain(request)) {
			direct_dict = reinterpret_cast<DirectEntry>(owner.Lookup("join_direct_dict"));
			direct_probe = reinterpret_cast<DirectEntry>(owner.Lookup("join_direct"));
			if (!request.small_direct) {
				bitmap_probe = reinterpret_cast<DirectEntry>(owner.Lookup("join_bitmap"));
				number = reinterpret_cast<HeadsEntry>(owner.Lookup("join_number"));
				text_heads = reinterpret_cast<HeadsEntry>(owner.Lookup("join_text"));
				chain = reinterpret_cast<ChainEntry>(owner.Lookup("chain_select"));
			}
		}
		entry = reinterpret_cast<Entry>(owner.Lookup("project"));
		if (RegionEmitter::Residual(request)) {
			residual = reinterpret_cast<Entry>(owner.Lookup("project_indexed_masked"));
		}
		if (RegionEmitter::CheckedComparison(request)) {
			checked_boolean = reinterpret_cast<Entry>(owner.Lookup("project_indexed"));
		}
		if (RegionEmitter::Narrow(request)) {
			scalar = reinterpret_cast<Entry>(owner.Lookup("project_indexed"));
		}
		if (scalar || RegionEmitter::Direct(request)) {
			direct = reinterpret_cast<Entry>(owner.Lookup("project_masked"));
			if (request.selection) {
				mapped = reinterpret_cast<Entry>(owner.Lookup("project_indexed"));
			}
		}
	}

	template <class T>
	static T Decode(int64_t value) {
		if constexpr (std::is_same<T, string_t>::value) {
			auto bits = static_cast<uint64_t>(value);
			char bytes[7];
			auto len = bits & 255;
			if (len > 7) {
				throw InternalException("Invalid short string length");
			}
			for (idx_t i = 0; i < len; i++) {
				bytes[i] = static_cast<char>(bits >> (8 * (i + 1)));
			}
			return string_t(bytes, NumericCast<uint32_t>(len));
		} else if constexpr (std::is_same<T, float>::value) {
			auto bits = static_cast<uint32_t>(value);
			float result;
			std::memcpy(&result, &bits, sizeof(result));
			return result;
		} else if constexpr (std::is_same<T, double>::value) {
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
		case PhysicalType::VARCHAR:
			function(string_t());
			break;
		case PhysicalType::UINT16:
			function(uint16_t(0));
			break;
		case PhysicalType::UINT8:
			function(uint8_t(0));
			break;
		case PhysicalType::UINT32:
			function(uint32_t(0));
			break;
		case PhysicalType::UINT64:
			function(uint64_t(0));
			break;
		case PhysicalType::INT8:
			function(int8_t(0));
			break;
		case PhysicalType::FLOAT:
			function(float(0));
			break;
		case PhysicalType::BOOL:
			function(false);
			break;
		case PhysicalType::INT16:
			function(int16_t(0));
			break;
		case PhysicalType::INT32:
			function(int32_t(0));
			break;
		case PhysicalType::INT128:
			function(hugeint_t(0));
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
	struct Batch {
		bool literal_tuple = false;
		static constexpr auto identity = [] {
			std::array<sel_t, STANDARD_VECTOR_SIZE> result {};
			for (sel_t i = 0; i < STANDARD_VECTOR_SIZE; i++) {
				result[i] = i;
			}
			return result;
		}();

		const void *inputs[3 * Program::MAX_INPUTS];
		hugeint_t wide_key;
		int32_t narrow_keys[Program::MAX_INPUTS];
		double double_keys[Program::MAX_INPUTS];
		vector<Vector> literals;
		vector<vector<int64_t>> scratch;
		bool flat = true;
		bool all_valid = true;
		bool Borrow(const Vector &column, const LogicalType &type, idx_t n, idx_t slot, bool literal,
		            bool validate_only = false) {
			if (!column.GetBufferRef() || column.GetType() != type || column.size() != n) {
				return false;
			}
			if (column.GetVectorType() == VectorType::SEQUENCE_VECTOR && type == LogicalType::BIGINT) {
				scratch.emplace_back(n);
				auto &values = scratch.back();
				if (!ExpandSequence(column, {values.data(), values.size()})) {
					return false;
				}
				flat = false;
				inputs[3 * slot] = values.data();
				inputs[3 * slot + 1] = identity.data();
				inputs[3 * slot + 2] = nullptr;
				return true;
			}
			if (!validate_only && column.GetVectorType() == VectorType::FSST_VECTOR && type == LogicalType::VARCHAR) {
				// Packing copies every byte needed by the region before this reference expires.
				Vector decoded(type, 0);
				decoded.Reference(column);
				decoded.Flatten();
				return decoded.GetVectorType() == VectorType::FLAT_VECTOR && Borrow(decoded, type, n, slot, literal);
			}
			auto &source =
			    column.GetVectorType() == VectorType::DICTIONARY_VECTOR ? DictionaryVector::Child(column) : column;
			if (!source.GetBufferRef() || source.GetType() != type) {
				return false;
			}
			auto constant = source.GetVectorType() == VectorType::CONSTANT_VECTOR;
			if (!constant && source.GetVectorType() != VectorType::FLAT_VECTOR) {
				return false;
			}
			auto data = constant ? ConstantVector::GetData(source) : FlatVector::GetData(source);
			auto &mask = constant ? ConstantVector::Validity(source) : FlatVector::Validity(source);
			auto bits = mask.GetData();
			if (!data ||
			    reinterpret_cast<uintptr_t>(data) % (type == LogicalType::VARCHAR ? alignof(string_t)
			                                         : (type == LogicalType::HUGEINT || type == LogicalType::UHUGEINT)
			                                             ? alignof(hugeint_t)
			                                             : GetTypeIdSize(type.InternalType())) ||
			    (bits && (mask.Capacity() < (constant ? 1 : source.size()) ||
			              reinterpret_cast<uintptr_t>(bits) % alignof(validity_t)))) {
				return false;
			}
			const sel_t *ids = identity.data();
			if (column.GetVectorType() == VectorType::DICTIONARY_VECTOR) {
				auto &sel = DictionaryVector::SelVector(column);
				if (constant || !sel.data() || sel.Capacity() < n ||
				    reinterpret_cast<uintptr_t>(sel.data()) % alignof(sel_t)) {
					return false;
				}
				ids = sel.data();
				sel_t maximum = 0;
				for (idx_t i = 0; i < n; i++) {
					maximum = MaxValue(maximum, ids[i]);
				}
				if (maximum >= source.size() || maximum > INT32_MAX) {
					return false;
				}
			} else if (constant) {
				ids = ConstantVector::ZeroSelectionVector()->data();
			}
			if (type == LogicalType::VARCHAR) {
				flat = false;
				if (validate_only) {
					return true;
				}
				auto count = literal ? 1 : n;
				scratch.emplace_back(count);
				auto &encoded = scratch.back();
				auto values = column.Values<string_t>();
				for (idx_t i = 0; i < count; i++) {
					auto value = values[i];
					if (!value.IsValid()) {
						encoded[i] = -1;
						continue;
					}
					auto &str = value.GetValue();
					if (literal && literal_tuple) {
						if (str.GetSize() > 64) {
							return false;
						}
						encoded[i] = NumericCast<int64_t>(slot);
						continue;
					}
					if (literal && str.GetSize() > 7) {
						return false;
					}
					uint64_t packed = MinValue<idx_t>(8, str.GetSize());
					for (idx_t j = 0; j < MinValue<idx_t>(7, str.GetSize()); j++) {
						packed |= uint64_t(static_cast<uint8_t>(str.GetData()[j])) << (8 * (j + 1));
					}
					std::memcpy(&encoded[i], &packed, sizeof(packed));
				}
				inputs[3 * slot] = encoded.data();
				inputs[3 * slot + 1] = identity.data();
				inputs[3 * slot + 2] = nullptr;
				return true;
			}
			if (bits && (type == LogicalType::HUGEINT || type == LogicalType::BIGINT) &&
			    source.size() <= STANDARD_VECTOR_SIZE && mask.CheckAllValid(constant ? 1 : source.size())) {
				bits = nullptr;
			}
			all_valid = all_valid && !bits;
			flat = flat && !bits && (literal || column.GetVectorType() == VectorType::FLAT_VECTOR);
			inputs[slot * 3] = data;
			inputs[slot * 3 + 1] = ids;
			inputs[slot * 3 + 2] = bits;
			return true;
		}
		bool Prepare(const KernelContract &contract, const DataChunk &input, const vector<idx_t> &slots,
		             const vector<Value> &constants) {
			auto n = input.size();
			if (!n || n > STANDARD_VECTOR_SIZE || slots.size() != contract.columns.size() ||
			    constants.size() != contract.constants.size()) {
				return false;
			}
			for (idx_t i = 0; i < slots.size(); i++) {
				if (slots[i] >= input.ColumnCount() ||
				    !Borrow(input.data[slots[i]], contract.columns[i], n, i, false)) {
					return false;
				}
			}
			return PrepareConstants(contract, constants, n);
		}
		bool PrepareConstants(const KernelContract &contract, const vector<Value> &constants, idx_t n) {
			if (constants.size() != contract.constants.size()) {
				return false;
			}
			if (!constants.empty() && (contract.constants.front() == LogicalType::DATE ||
			                           contract.constants.front() == LogicalType::DOUBLE)) {
				bool simple = true;
				for (idx_t i = 0; i < constants.size(); i++) {
					auto &key = constants[i];
					if (key.IsNull() || key.type() != contract.constants.front() ||
					    key.type() != contract.constants[i]) {
						simple = false;
						break;
					}
					auto slot = 3 * (contract.columns.size() + i);
					if (key.type() == LogicalType::DATE) {
						narrow_keys[i] = key.GetValueUnsafe<date_t>().days;
						inputs[slot] = &narrow_keys[i];
					} else {
						double_keys[i] = key.GetValueUnsafe<double>();
						inputs[slot] = &double_keys[i];
					}
					inputs[slot + 1] = ConstantVector::ZeroSelectionVector()->data();
					inputs[slot + 2] = nullptr;
				}
				if (simple) {
					return true;
				}
			}
			if (constants.size() == 1 && contract.constants.front() == LogicalType::HUGEINT &&
			    constants.front().type() == LogicalType::HUGEINT && !constants.front().IsNull()) {
				auto slot = 3 * contract.columns.size();
				wide_key = constants.front().GetValueUnsafe<hugeint_t>();
				inputs[slot] = &wide_key;
				inputs[slot + 1] = ConstantVector::ZeroSelectionVector()->data();
				inputs[slot + 2] = nullptr;
				return true;
			}
			literals.reserve(constants.size());
			for (idx_t i = 0; i < constants.size(); i++) {
				if (contract.constants[i] == LogicalType::UHUGEINT && constants[i].IsNull()) {
					return false;
				}
				literals.emplace_back(constants[i], count_t(n));
				if (!Borrow(literals.back(), contract.constants[i], n, contract.columns.size() + i, true)) {
					return false;
				}
			}
			return true;
		}
	};
	std::optional<idx_t> Select(const Batch &batch, idx_t n, SelectionVector &hits,
	                            bool original_indices = false) const {
		static_assert(sizeof(sel_t) == sizeof(uint32_t), "Selection width");
		constexpr validity_t valid = ~validity_t(0);
		auto kernel = original_indices ? mapped : batch.flat && direct ? direct : entry;
		if (!kernel) {
			return std::nullopt;
		}
		auto result = kernel(batch.inputs, hits.data(), NumericCast<uint32_t>(n),
		                     reinterpret_cast<const uint8_t *>(Batch::identity.data()), nullptr, &valid);
		if (!result || result - 1 > n) {
			return std::nullopt;
		}
		return result - 1;
	}
	bool Execute(const Batch &batch, idx_t n, void *output, bool fast = false) const {
		constexpr validity_t valid = ~validity_t(0);
		auto kernel = fast ? (scalar && n < 4 ? scalar : direct) : entry;
		return kernel(batch.inputs, output, NumericCast<uint32_t>(n), months.data(), quarters.data(), &valid) != 0;
	}
};
} // namespace llvm_backend
} // namespace selfevol
} // namespace duckdb
