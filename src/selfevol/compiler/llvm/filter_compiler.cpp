#include "duckdb/selfevol/maintenance/set_cost.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/selfevol/compiler/compiled_filter.hpp"
#include "duckdb/selfevol/runtime/smallint_set_input.hpp"
#include "duckdb/selfevol/runtime/nullable_input.hpp"
#include "duckdb/selfevol/runtime/kernel_contract.hpp"
#include "duckdb/selfevol/runtime/kernel_trial.hpp"

#include <algorithm>
#include "duckdb/execution/ht_entry.hpp"
#include "duckdb/selfevol/runtime/filter_experiment.hpp"
#include "filter_emitter.hpp"
#include "byte_equality_emitter.hpp"
#include "duckdb/selfevol/runtime/scan_decode.hpp"
#include "region_kernel.hpp"

namespace duckdb {
namespace selfevol {
unique_ptr<ByteEquality> ByteEquality::Compile(shared_ptr<JitPageBudget> budget) {
	class CompiledEquality final : public ByteEquality, private llvm_backend::JitOwner {
		using Entry = uint32_t (*)(const_data_ptr_t, const_data_ptr_t, uint32_t);
		Entry equal;

	public:
		explicit CompiledEquality(shared_ptr<JitPageBudget> pages_p) : JitOwner(std::move(pages_p)) {
			llvm_backend::CompileKernel<llvm_backend::ByteEqualityEmitter>(*this, 64);
			equal = reinterpret_cast<Entry>(Lookup("scan_equal"));
		}
		bool Equal(array_ptr<const uint8_t> left, array_ptr<const uint8_t> right) const override {
			return left.size() >= 64 && left.size() <= ScanDecode::MAX_BYTES && left.size() == right.size() &&
			       left.data() && right.data() && equal(left.data(), right.data(), NumericCast<uint32_t>(left.size()));
		}
	};
	return make_uniq<CompiledEquality>(std::move(budget));
}
namespace {
using Kernel = uint32_t (*)(const void *const *, const void *, uint32_t, uint32_t *);

using namespace llvm_backend;
FilterRequest DescribeFilter(const Program &program, bool eager_only, SetVariant variant) {
	using Shape = FilterRequest::Shape;
	FilterRequest request {};
	request.eager_only = eager_only;
	request.variant = variant;
	auto &region = program.GetRegion();
	auto &nodes = region.nodes;
	auto &root = nodes[nodes.size() - 2];
	if (program.IsSmallIntSet() || program.IsBigIntSet()) {
		// Verified membership loads every constant exactly once in dense slot order.
		request.shape = program.IsSmallIntSet() ? Shape::SMALL_SET : Shape::BIG_SET;
		request.count = NumericCast<uint8_t>(region.constant_count);
	} else if (program.IsBigIntPredicate()) {
		request.shape = Shape::BIG_PREDICATE;
		vector<uint8_t> ids(nodes.size());
		for (idx_t i = 1; i + 1 < nodes.size(); i++) {
			auto &node = nodes[i];
			if (node.kind == SuboperatorType::LOAD_CONSTANT) {
				continue;
			}
			ids[i] = request.count;
			auto &term = request.terms[request.count++];
			if (node.kind == SuboperatorType::CONJUNCTION) {
				term = {node.operation, ids[node.inputs[0].index], ids[node.inputs[1].index]};
			} else if (node.kind == SuboperatorType::COMPARE) {
				term = {node.operation, 0, NumericCast<uint8_t>(nodes[node.inputs[1].index].slot)};
			} else {
				term.comparison = node.kind == SuboperatorType::IS_NULL ? ExpressionType::OPERATOR_IS_NULL
				                                                        : ExpressionType::OPERATOR_IS_NOT_NULL;
			}
		}
	} else if (program.IsCheckedCastComparison()) {
		request.shape = Shape::CHECKED_CAST;
		request.count = 1;
		request.terms[0].comparison = root.operation;
	} else {
		request.shape = Shape::CONJUNCTION;
		auto slot = [&](IUId id) {
			auto &node = nodes[id.index];
			return NumericCast<uint8_t>(node.slot +
			                            (node.kind == SuboperatorType::LOAD_CONSTANT ? FilterRequest::CONSTANT : 0));
		};
		for (auto id : root.inputs) {
			auto &term = nodes[id.index];
			request.terms[request.count++] = {term.operation, slot(term.inputs[0]), slot(term.inputs[1])};
		}
	}
	return request;
}
} // namespace

struct CompiledFilter::Module : llvm_backend::JitOwner {
	explicit Module(const Program &graph, shared_ptr<JitPageBudget> pages)
	    : JitOwner(std::move(pages)), contract(graph), checked_cast(graph.IsCheckedCastComparison()),
	      indexed_bigint(graph.IsBigIntSet() || graph.IsBigIntPredicate()), ordered_pair(graph.IsOrderedPair()) {
	}
	KernelContract contract;
	unique_ptr<RegionKernel> region;
	bool checked_cast;
	bool indexed_bigint;
	bool ordered_pair;

	SetVariant variant = SetVariant::LINEAR;
	Kernel kernels[2] = {};
	Kernel dictionary[2] = {};
	Kernel cardinality[2] = {};
	Kernel mask_count = nullptr;
};

CompiledFilter::~CompiledFilter() = default;
CompiledFilter::CompiledFilter(shared_ptr<Module> module_p, FilterBinding binding_p)
    : module(std::move(module_p)), binding(std::move(binding_p)) {
	BindBitmap();
}

SetVariant CompiledFilter::Variant() const {
	return module->variant;
}

bool CompiledFilter::Supports(const FilterBinding &input, SetVariant variant) {
	if (variant == SetVariant::LINEAR) {
		return true;
	}
	if (!input.IsSmallIntSet()) {
		return false;
	}
	if (variant == SetVariant::BITMAP) {
		auto &keys = input.Constants();
		auto bounds = std::minmax_element(keys.begin(), keys.end());
		return *bounds.second - *bounds.first < 64;
	}
	return variant == SetVariant::DICTIONARY_LOOKUP;
}

void CompiledFilter::BindBitmap() {
	if (Variant() != SetVariant::BITMAP) {
		return;
	}
	auto &keys = binding.Constants();
	minimum = *std::min_element(keys.begin(), keys.end());
	for (auto key : keys) {
		bits |= uint64_t(1) << (key - minimum);
	}
}

unique_ptr<CompiledFilter> CompiledFilter::Rebind(FilterBinding other) const {
	if (!binding.Graph().Matches(other.Graph()) || !Supports(other, Variant())) {
		return nullptr;
	}
	return unique_ptr<CompiledFilter>(new CompiledFilter(module, std::move(other)));
}

CompiledFilter::CompiledFilter(FilterBinding binding_p, bool eager_only, SetVariant variant,
                               shared_ptr<JitPageBudget> pages, bool small_direct)
    : module(make_shared_ptr<Module>(binding_p.Graph(), std::move(pages))), binding(std::move(binding_p)) {
	if ((eager_only && binding.Graph().IsBigIntThreshold()) || !binding.ScanKeys().empty() ||
	    binding.Graph().IsDirectProbe() || binding.Graph().IsMultiBigIntPredicate() ||
	    (module->contract.constants.empty() && !module->indexed_bigint &&
	     (module->contract.columns.size() == 1 ||
	      (module->contract.columns.size() == 4 ||
	       (module->contract.columns.size() == 2 && (module->contract.columns[0] == LogicalType::DATE ||
	                                                 module->contract.columns[0] == LogicalType::DOUBLE)))))) {
		if (variant != SetVariant::LINEAR) {
			throw InvalidInputException("Invalid predicate variant");
		}
		module->region = make_uniq<RegionKernel>(*module, binding.Graph(), small_direct);
		return;
	}
	if (!module->checked_cast && !module->indexed_bigint &&
	    !(binding.IsSmallIntSet() ? binding.Graph().IsSmallIntSet() : binding.Graph().IsInt32Conjunction())) {
		throw InvalidInputException("Unsupported LLVM filter shape");
	}
	if (!Supports(binding, variant) || (variant != SetVariant::LINEAR && !eager_only)) {
		throw InvalidInputException("Unsupported fixed membership variant or key span");
	}
	module->variant = variant;
	BindBitmap();
	CompileKernel<FilterEmitter>(*module, DescribeFilter(binding.Graph(), eager_only, variant));
	if (binding.IsSmallIntSet() && variant == SetVariant::LINEAR) {
		module->cardinality[0] = reinterpret_cast<Kernel>(module->Lookup("flat_count"));
		module->cardinality[1] = reinterpret_cast<Kernel>(module->Lookup("dict_count"));
		module->mask_count = reinterpret_cast<Kernel>(module->Lookup("mask_count"));
	}
	for (unsigned i = eager_only ? 1 : 0; i < 2; i++) {
		if (variant != SetVariant::DICTIONARY_LOOKUP) {
			module->kernels[i] = reinterpret_cast<Kernel>(module->Lookup(i ? "filter_eager" : "filter_short"));
		}
		if (binding.IsSmallIntSet() || module->indexed_bigint || module->checked_cast) {
			module->dictionary[i] = reinterpret_cast<Kernel>(module->Lookup(i ? "dict_eager" : "dict_short"));
		}
	}
}

std::optional<idx_t> CompiledFilter::TrySelect(const DataChunk &input, SelectionVector &output, bool eager) const {
	return Select(input, output, eager, nullptr);
}

std::optional<idx_t> CompiledFilter::TrySelect(const DataChunk &input, SelectionVector &output,
                                               KernelTrial &trial) const {
	auto result = Select(input, output, false, &trial);
	if (!result || !input.size()) {
		trial.Skip();
	}
	return result;
}

static idx_t GenericMembership(const FilterBinding &binding, const SmallIntSetInput &small, idx_t n, idx_t entries) {
	auto &keys = binding.Constants();
	auto member = [&](int32_t value) {
		return std::find(keys.begin(), keys.end(), value) != keys.end();
	};
	idx_t result = 0;
	if (!entries) {
		for (idx_t j = 0; j < n; j++) {
			result += member(small.flat[j]);
		}
	} else {
		uint8_t present[SmallIntSetInput::MAX_ENTRIES];
		for (idx_t j = 0; j < entries; j++) {
			present[j] = member(small.dictionary[j]);
		}
		for (idx_t j = 0; j < n; j++) {
			result += present[small.indices[j]];
		}
	}
	return result;
}
std::optional<idx_t> CompiledFilter::GenericCount(const DataChunk &input) const {
	if (!module->cardinality[0] || !input.size() || input.size() > STANDARD_VECTOR_SIZE ||
	    binding.Columns().size() != 1 || binding.Columns()[0] >= input.ColumnCount()) {
		return std::nullopt;
	}
	SmallIntSetInput small;
	auto &v = input.data[binding.Columns()[0]];
	if (!small.Bind(v, input.size())) {
		return std::nullopt;
	}
	return GenericMembership(binding, small, input.size(), small.indices ? DictionaryVector::Child(v).size() : 0);
}
std::optional<idx_t> CompiledFilter::TryCount(const DataChunk &input, optional_ptr<const SetCostModel> model,
                                              std::optional<idx_t> selected, optional_ptr<bool> generic) const {
	const auto n = input.size();
	if (!module->cardinality[0] || !n || n > STANDARD_VECTOR_SIZE || binding.Columns().size() != 1 ||
	    binding.Columns()[0] >= input.ColumnCount()) {
		return std::nullopt;
	}
	SmallIntSetInput small;
	if (!small.Bind(input.data[binding.Columns()[0]], n)) {
		return std::nullopt;
	}
	auto size = small.indices ? DictionaryVector::Child(input.data[binding.Columns()[0]]).size() : 0;
	if (model) {
		auto path = model->SelectCount(binding, n, size, selected);
		if (path == SetCostModel::Path::NATIVE) {
			return std::nullopt;
		}
		if (path == SetCostModel::Path::GENERIC) {
			if (generic) {
				*generic = true;
			}
			return GenericMembership(binding, small, n, size);
		}
	}
	const void *columns[] = {small.indices ? static_cast<const void *>(small.dictionary.data()) : small.flat,
	                         small.indices};
	auto &keys = binding.Constants();
	auto run = module->cardinality[small.indices != nullptr];
	const void *arguments = keys.data();
	uint32_t mask = 0;
	if (size && size <= 32) {
		for (idx_t j = 0; j < size; j++) {
			if (std::find(keys.begin(), keys.end(), small.dictionary[j]) != keys.end()) {
				mask |= uint32_t(1) << j;
			}
		}
		arguments = &mask;
		run = module->mask_count;
	}
	auto count = run(columns, arguments, NumericCast<uint32_t>(n), nullptr);
	if (count > n) {
		throw InternalException("Invalid membership cardinality");
	}
	return count;
}

std::optional<idx_t> CompiledFilter::TryDirect(const Vector &keys, array_ptr<const uint64_t> directory, int32_t lower,
                                               Vector &pointers, SelectionVector &out,
                                               optional_ptr<SelectionVector> mapping,
                                               std::optional<array_ptr<bool>> flags, idx_t domain) const {
	auto n = keys.size();
	if (!module->region || !module->region->direct_probe || !n || n > STANDARD_VECTOR_SIZE ||
	    keys.GetType() != LogicalType::INTEGER || !keys.GetBufferRef() ||
	    (!flags ? (directory.size() < 2 || directory[directory.size() - 1] != 0)
	            : (mapping || sizeof(bool) != 1 || flags->size() < n || domain / 64 >= directory.size())) ||
	    sizeof(data_ptr_t) != 8 || pointers.GetType() != LogicalType::POINTER || !pointers.GetBufferRef() ||
	    pointers.GetVectorType() != VectorType::FLAT_VECTOR || FlatVector::GetCapacity(pointers) < n || !out.data() ||
	    out.Capacity() < n) {
		return std::nullopt;
	}
	if (mapping && (directory.size() - 1 > INT32_MAX || int64_t(lower) + int64_t(directory.size() - 2) > INT32_MAX)) {
		return std::nullopt;
	}
	auto fn = flags     ? module->region->bitmap_probe
	          : mapping ? module->region->direct_dict
	                    : module->region->direct_probe;
	if (!fn || (mapping && (!mapping->data() || mapping->Capacity() < n))) {
		return std::nullopt;
	}
	void *target = flags     ? static_cast<void *>(flags->data())
	               : mapping ? static_cast<void *>(mapping->data())
	                         : static_cast<void *>(FlatVector::GetDataMutable<data_ptr_t>(pointers));
	int32_t materialized[STANDARD_VECTOR_SIZE];
	auto view = IntegerInput::TryBorrowIndexed(keys, n, true);
	if (!view) {
		return std::nullopt;
	}
	auto data = view->data;
	if (view->indices || (view->validity && !FlatVector::Validity(keys).CheckAllValid(n))) {
		for (auto value : keys.Values<int32_t>()) {
			if (!value.IsValid()) {
				return std::nullopt;
			}
			materialized[value.GetIndex()] = value.GetValue();
		}
		data = materialized;
	}
	// Only the verified one-based prefix can be addressed by subtraction.
	auto prefix = mapping && domain < directory.size() ? NumericCast<uint32_t>(domain) : 0;
#ifdef DEBUG
	for (idx_t i = 0; i < prefix; i++) {
		D_ASSERT(directory[i] == i + 1);
	}
#endif
	auto result = fn(data, directory.data(), lower, !flags ? directory.size() - 1 : domain, NumericCast<uint32_t>(n),
	                 target, out.data(), prefix);
	FlatVector::SetSize(pointers, n);
	return result;
}
std::optional<idx_t> CompiledFilter::TryHeads(const Vector &keys, const Vector &hashes, const JoinDirectory &table,
                                              Vector &pointers, SelectionVector &out,
                                              optional_ptr<idx_t> compacted) const {
	if (compacted) {
		*compacted = 0;
	}
	auto n = keys.size();
	auto size = table.entries.size();
	bool text = keys.GetType() == LogicalType::VARCHAR;
	const bool narrow = keys.GetType() == LogicalType::INTEGER;
	if (!text && (module->contract.columns.empty() || module->contract.columns[0] != keys.GetType())) {
		return std::nullopt;
	}
	if (!module->region || !n || n > STANDARD_VECTOR_SIZE || hashes.size() != n ||
	    hashes.GetType() != LogicalType::HASH || pointers.GetType() != LogicalType::POINTER ||
	    pointers.GetVectorType() != VectorType::FLAT_VECTOR || FlatVector::GetCapacity(pointers) < n || !out.data() ||
	    out.Capacity() < n || size < 2 || (size & (size - 1)) || table.shift >= 64 || table.key_offset > INT32_MAX ||
	    sizeof(ht_entry_t) != 8 || sizeof(data_ptr_t) != 8 ||
	    (text ? (sizeof(string_t) != 16 || string_t::INLINE_LENGTH != 12)
	          : (!narrow && keys.GetType() != LogicalType::BIGINT))) {
		return std::nullopt;
	}
	int64_t numbers[STANDARD_VECTOR_SIZE];
	bool valid[STANDARD_VECTOR_SIZE];
	if (table.number) {
		if (!text || table.number->GetType() != LogicalType::BIGINT || table.number->size() != n ||
		    table.number_offset > INT32_MAX) {
			return std::nullopt;
		}
		auto values = table.number->Values<int64_t>();
		for (auto item : values) {
			valid[item.GetIndex()] = item.IsValid();
			if (item.IsValid()) {
				numbers[item.GetIndex()] = item.GetValue();
			}
		}
	}
	auto entry = text ? module->region->text_heads : module->region->number;
	if (!entry) {
		return std::nullopt;
	}
	if (narrow) {
		auto data = IntegerInput::TryBorrow(keys, n);
		if (data && (!data->validity || FlatVector::Validity(keys).CheckAllValid(n)) &&
		    hashes.GetVectorType() == VectorType::FLAT_VECTOR && FlatVector::Validity(hashes).CheckAllValid(n)) {
			auto addresses = FlatVector::GetDataMutable<data_ptr_t>(pointers);
			auto hash = FlatVector::GetData<hash_t>(hashes);
			// Compact repeated keys locally. Never carry head pointers into the next hash partition.
			if (n >= 256 && size >= 8192) {
				constexpr idx_t slots = 256;
				uint16_t index[slots] {};
				int32_t compact[slots + 1];
				hash_t codes[slots + 1];
				data_ptr_t heads[slots] {};
				sel_t source[STANDARD_VECTOR_SIZE];
				idx_t used = 0, j = 0;
				for (; j < n; j++) {
					if (j == 32 && used > 24) {
						break;
					}
					auto key = data->data[j];
					auto &id = index[hash[j] & (slots - 1)];
					if (!id || compact[id] != key) {
						if (used == slots) {
							break;
						}
						id = UnsafeNumericCast<uint16_t>(++used);
						compact[id] = key;
						codes[id] = hash[j];
					}
					source[j] = id - 1;
				}
				if (j == n) {
					if (compacted) {
						*compacted = n - used;
					}
					auto hits = entry(compact + 1, codes + 1, table.entries.data(), size - 1, table.shift,
					                  ht_entry_t::POINTER_MASK, table.key_offset, NumericCast<uint32_t>(used), heads,
					                  out.data(), nullptr, 0);
					if (hits > used) {
						throw InternalException("Invalid compact probe result");
					}
					idx_t count = 0;
					for (idx_t row = 0; row < n; row++) {
						auto address = heads[source[row]];
						addresses[row] = address;
						out.set_index(count, NumericCast<sel_t>(row));
						count += address != nullptr;
					}
					FlatVector::SetSize(pointers, n);
					return count;
				}
			}
			auto count = entry(data->data, hash, table.entries.data(), size - 1, table.shift, ht_entry_t::POINTER_MASK,
			                   table.key_offset, NumericCast<uint32_t>(n), addresses, out.data(), nullptr, 0);
			if (count > n) {
				throw InternalException("Invalid integer head count");
			}
			FlatVector::SetSize(pointers, n);
			return count;
		}
	}
	auto run = [&](auto type) -> std::optional<idx_t> {
		using T = decltype(type);
		auto data = keys.Values<T>();
		auto hash = hashes.Values<hash_t>();
		T input[STANDARD_VECTOR_SIZE];
		hash_t positions[STANDARD_VECTOR_SIZE];
		sel_t source[STANDARD_VECTOR_SIZE];
		idx_t kept = 0;
		for (idx_t j = 0; j < n; j++) {
			if ((table.number && !valid[j]) || !data[j].IsValid()) {
				continue;
			}
			if (!hash[j].IsValid()) {
				return std::nullopt;
			}
			if (table.number) {
				numbers[kept] = numbers[j];
			}
			source[kept] = NumericCast<sel_t>(j);
			input[kept] = data[j].GetValue();
			positions[kept++] = hash[j].GetValue();
		}
		if (!kept) {
			return 0;
		}
		auto addresses = FlatVector::GetDataMutable<data_ptr_t>(pointers);
		auto count = entry(input, positions, table.entries.data(), size - 1, table.shift, ht_entry_t::POINTER_MASK,
		                   table.key_offset, NumericCast<uint32_t>(kept), addresses, out.data(),
		                   table.number ? numbers : nullptr, table.number_offset);
		if (count > kept) {
			throw InternalException("Invalid join head count");
		}
		// Reverse order preserves unread compacted pointer slots.
		if (kept != n) {
			for (idx_t j = count; j > 0; j--) {
				auto row = out.get_index(j - 1);
				addresses[source[row]] = addresses[row];
				out.set_index(j - 1, source[row]);
			}
		}
		return count;
	};
	return text ? run(string_t()) : narrow ? run(int32_t(0)) : run(int64_t(0));
}
std::optional<idx_t> CompiledFilter::TryChain(const Vector &probe, const Vector &pointers, const SelectionVector &sel,
                                              idx_t n, idx_t offset, idx_t column, SelectionVector &out) const {
	if (!module->region || !module->region->chain || !n || n > STANDARD_VECTOR_SIZE || probe.size() == 0 ||
	    probe.size() > STANDARD_VECTOR_SIZE || probe.GetType() != module->contract.columns[0] ||
	    pointers.GetType() != LogicalType::POINTER || pointers.GetVectorType() != VectorType::FLAT_VECTOR ||
	    !sel.data() || sel.Capacity() < n || !out.data() || out.Capacity() < n || offset > INT32_MAX ||
	    column > INT32_MAX) {
		return std::nullopt;
	}
	auto bound = MinValue<idx_t>(FlatVector::GetCapacity(pointers), probe.size());
	idx_t high = 0;
	for (idx_t j = 0; j < n; j++) {
		high = MaxValue(high, sel.get_index(j));
	}
	if (high >= bound) {
		return std::nullopt;
	}
	RegionKernel::Batch batch;
	if (!batch.Borrow(probe, probe.GetType(), probe.size(), 0, false)) {
		return std::nullopt;
	}
	return module->region->chain(batch.inputs[0], FlatVector::GetData<data_ptr_t>(pointers), sel.data(),
	                             NumericCast<uint32_t>(n), NumericCast<uint32_t>(offset), NumericCast<uint32_t>(column),
	                             out.data(), batch.inputs[1], batch.inputs[2]);
}
std::optional<idx_t> CompiledFilter::TryScan(const Vector &column, const SelectionVector &sel, idx_t count,
                                             SelectionVector &output) const {
	auto &contract = module->contract;
	if (!module->region || !module->region->mapped || contract.columns.size() != 1 || binding.Columns().size() != 1 ||
	    binding.Columns().front() != 0 || !column.GetBufferRef() || column.GetVectorType() != VectorType::FLAT_VECTOR ||
	    column.size() > STANDARD_VECTOR_SIZE || !count || count > column.size() || !sel.data() ||
	    sel.Capacity() < count || !output.data() || !contract.AcceptsSelection(count, output.Capacity()) ||
	    reinterpret_cast<uintptr_t>(sel.data()) % alignof(sel_t) ||
	    reinterpret_cast<uintptr_t>(output.data()) % alignof(sel_t)) {
		return std::nullopt;
	}
	auto src = reinterpret_cast<uintptr_t>(sel.data());
	auto dst = reinterpret_cast<uintptr_t>(output.data());
	if ((src < dst ? dst - src : src - dst) < count * sizeof(sel_t)) {
		return std::nullopt;
	}
	sel_t last = 0;
	for (idx_t i = 0; i < count; i++) {
		last = MaxValue(last, sel.data()[i]);
	}
	if (last >= column.size()) {
		return std::nullopt;
	}
	llvm_backend::RegionKernel::Batch batch;
	if (!batch.Borrow(column, contract.columns.front(), column.size(), 0, false)) {
		return std::nullopt;
	}
	batch.inputs[1] = sel.data();
	if (!batch.PrepareConstants(contract, binding.ScanKeys(), count)) {
		return std::nullopt;
	}
	return module->region->Select(batch, count, output, true);
}

std::optional<idx_t> CompiledFilter::Select(const DataChunk &input, SelectionVector &output, bool eager,
                                            KernelTrial *trial) const {
	auto n = input.size();
	if (!n) {
		return 0;
	}
	if ((trial && module->checked_cast) || n > STANDARD_VECTOR_SIZE || !output.data() ||
	    !module->contract.AcceptsSelection(n, output.Capacity())) {
		return std::nullopt;
	}
	if (module->region) {
		if (trial) {
			return std::nullopt;
		}
		llvm_backend::RegionKernel::Batch batch;
		if (!binding.BigIntKeys().empty()) {
			auto &contract = module->contract;
			if (binding.Columns().size() != contract.columns.size() ||
			    binding.BigIntKeys().size() != contract.constants.size()) {
				return std::nullopt;
			}
			for (idx_t i = 0; i < contract.columns.size(); i++) {
				auto slot = binding.Columns()[i];
				if (slot >= input.ColumnCount()) {
					return std::nullopt;
				}
				auto &column = input.data[slot];
				if (module->ordered_pair && column.GetVectorType() != VectorType::FLAT_VECTOR &&
				    column.GetVectorType() != VectorType::DICTIONARY_VECTOR) {
					return std::nullopt;
				}
				if (!batch.Borrow(column, contract.columns[i], n, i, false)) {
					return std::nullopt;
				}
			}
			for (idx_t i = 0; i < contract.constants.size(); i++) {
				auto slot = 3 * (contract.columns.size() + i);
				batch.inputs[slot] = &binding.BigIntKeys()[i];
				batch.inputs[slot + 1] = ConstantVector::ZeroSelectionVector()->data();
				batch.inputs[slot + 2] = nullptr;
			}
			return module->region->Select(batch, n, output);
		}
		auto &keys = binding.ScanKeys();
		if (!module->contract.columns.empty() && module->contract.columns.front() == LogicalType::VARCHAR) {
			if (binding.Columns().size() != module->contract.columns.size() ||
			    binding.Columns().front() >= input.ColumnCount() || input.data[binding.Columns().front()].size() != n ||
			    !batch.Borrow(input.data[binding.Columns().front()], LogicalType::VARCHAR, n, 0, false, true)) {
				return std::nullopt;
			}
			for (idx_t j = 1; j < binding.Columns().size(); j++) {
				auto col = binding.Columns()[j];
				if (col >= input.ColumnCount() ||
				    !batch.Borrow(input.data[col], module->contract.columns[j], n, j, false)) {
					return std::nullopt;
				}
			}
			vector<vector<int8_t>> masks(MaxValue<idx_t>(1, keys.size()));
			optional_idx first;
			for (idx_t i = 0; i < keys.size(); i++) {
				auto slot = binding.Columns().size() + i;
				if (keys[i].type() != LogicalType::VARCHAR) {
					batch.literals.emplace_back(keys[i], count_t(n));
					if (!batch.Borrow(batch.literals.back(), module->contract.constants[i], n, slot, true)) {
						return std::nullopt;
					}
					continue;
				}
				if (!first.IsValid()) {
					first = i;
				}
				if (!binding.SearchText(input.data[binding.Columns().front()], i, masks[i])) {
					return std::nullopt;
				}
				batch.inputs[3 * slot] = masks[i].data();
			}
			if (!first.IsValid()) {
				masks[0].resize(n);
				for (auto v : input.data[binding.Columns().front()].Values<string_t>()) {
					masks[0][v.GetIndex()] = v.IsValid() ? 0 : -2;
				}
			}
			// Every comparison of the same column has the same NULL positions.
			batch.inputs[0] = masks[first.IsValid() ? first.GetIndex() : 0].data();
			return module->region->Select(batch, n, output);
		} else if (!batch.Prepare(module->contract, input, binding.Columns(), keys)) {
			return std::nullopt;
		}
		return module->region->Select(batch, n, output);
	}
	const void *columns[Program::MAX_INPUTS];
	SmallIntSetInput small;
	auto kernels = module->kernels;
	bool constant = false;
	idx_t slot = 0;
	for (auto column : binding.Columns()) {
		if (column >= input.ColumnCount() || slot >= Program::MAX_INPUTS) {
			return std::nullopt;
		}
		if (module->checked_cast || module->indexed_bigint) {
			auto &vector = input.data[column];
			auto view = (module->checked_cast || binding.IsBigIntSet()) ? BigIntInput::TryBorrowIndexed(vector, n)
			                                                            : BorrowBigIntPredicate(vector, n);
			constant = vector.GetVectorType() == VectorType::CONSTANT_VECTOR;
			if (!view) {
				return std::nullopt;
			}
			columns[0] = view->data;
			columns[1] = view->validity;
			if (view->indices) {
				columns[2] = view->indices;
				kernels = module->dictionary;
			}
			continue;
		}
		if (binding.IsSmallIntSet()) {
			if (!small.Bind(input.data[column], n)) {
				return std::nullopt;
			}
			if (small.indices) {
				if (Variant() == SetVariant::DICTIONARY_LOOKUP) {
					// The scratch dictionary belongs to this invocation, never the source vector.
					auto &keys = binding.Constants();
					auto size = DictionaryVector::Child(input.data[column]).size();
					for (idx_t j = 0; j < size; j++) {
						auto value = small.dictionary[j];
						small.dictionary[j] = std::find(keys.begin(), keys.end(), value) != keys.end();
					}
				}
				columns[0] = small.dictionary.data();
				columns[1] = small.indices;
				kernels = module->dictionary;
			} else {
				if (Variant() == SetVariant::DICTIONARY_LOOKUP) {
					return std::nullopt;
				}
				columns[0] = small.flat;
			}
			continue;
		}
		auto view = Int32ColumnView::TryBorrow(input.data[column], n);
		if (!view) {
			return std::nullopt;
		}
		columns[slot++] = view->data;
	}
	if (Variant() == SetVariant::BITMAP) {
		columns[2] = &minimum;
		columns[3] = &bits;
	}
	auto run = [&](bool arm) {
		if (!kernels[arm]) {
			throw InternalException("Unavailable LLVM filter entry");
		}
		const void *keys = module->indexed_bigint ? static_cast<const void *>(binding.BigIntKeys().data())
		                                          : binding.Constants().data();
		auto selected = kernels[arm](columns, keys, constant ? 1U : static_cast<uint32_t>(n), output.data());
		if (constant && selected == 1) {
			// The kernel already wrote logical row zero.
			for (idx_t i = 1; i < n; i++) {
				output.set_index(i, i);
			}
			return static_cast<uint32_t>(n);
		}
		return selected;
	};
	auto hits = trial ? trial->Run(n, run, [] { return std::chrono::steady_clock::now(); }) : run(eager);
	if (module->checked_cast && hits == CAST_OVERFLOW) {
		return std::nullopt;
	}
	if (hits > n) {
		throw InternalException("Invalid selection count from LLVM");
	}
	return hits;
}
} // namespace selfevol
} // namespace duckdb
