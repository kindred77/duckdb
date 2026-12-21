#include "duckdb/selfevol/program/projection_program.hpp"
#include "duckdb/selfevol/compiler/compiled_projection.hpp"
#include "duckdb/selfevol/program/filter_program.hpp"
#include "duckdb/selfevol/kernel/input/nullable_input.hpp"
#include "duckdb/selfevol/kernel/input/month_input.hpp"
#include "duckdb/common/vector_size.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "jit_artifact.hpp"
#include "projection_emitter.hpp"
#include "region_kernel.hpp"
#include <array>
#include "duckdb/common/vector/vector_writer.hpp"
#include <chrono>

namespace duckdb {
namespace selfevol {
namespace {
using namespace llvm_backend;
using DifferenceEntry = void (*)(const date_t *, const date_t *, validity_t *, uint32_t, int64_t *, const sel_t *,
                                 const sel_t *, const validity_t *, const validity_t *);
using WidenEntry = void (*)(const int32_t *, const uint8_t *, const validity_t *, uint32_t, int64_t *, const sel_t *);
using ProductEntry = void (*)(const int64_t *, const double *, validity_t *, uint32_t, double *, const sel_t *,
                              const sel_t *, const validity_t *, const validity_t *);

using WeekdayEntry = void (*)(const date_t *, const uint8_t *, validity_t *, uint32_t, int64_t *, const sel_t *);
using CalendarEntry = void (*)(const date_t *, const uint8_t *, const validity_t *, uint32_t, timestamp_t *,
                               const sel_t *);

constexpr int32_t CALENDAR_DAYS = Date::DAYS_PER_YEAR_INTERVAL;

// One immutable Gregorian cycle shared by all leases of a calendar kernel.
struct CalendarOffsets {
	std::array<uint8_t, CALENDAR_DAYS + 3> days {};
	const bool quarter;
	explicit CalendarOffsets(bool quarter_p) : quarter(quarter_p) {
		for (int32_t i = 0; i < CALENDAR_DAYS; i++) {
			days[i] = CalendarOffset(i, quarter);
		}
	}
};

template <class ENTRY>
class ValueKernel : public CompiledProjection, private JitOwner {
public:
	explicit ValueKernel(Program program, shared_ptr<JitPageBudget> pages)
	    : JitOwner(std::move(pages)), graph(std::move(program)) {
		auto &nodes = graph.GetRegion().nodes;
		auto operation = nodes[nodes.back().inputs.front().index].kind;
		CompileKernel<ProjectionEmitter>(*this, operation);
		for (uint32_t i = 0; i < ProjectionEmitter::VARIANTS; i++) {
			entries[i] = reinterpret_cast<ENTRY>(Lookup(ProjectionEmitter::Name(i)));
		}
	}
	const Program &Graph() const override {
		return graph;
	}

protected:
	void ReserveData(idx_t bytes) {
		if (pages.budget && !pages.Reserve(bytes)) {
			throw OutOfMemoryException("JIT page budget exhausted by constant data");
		}
	}
	ENTRY entries[ProjectionEmitter::VARIANTS] = {};

private:
	Program graph;
};

struct ProjectionTimer {
	using Clock = std::chrono::steady_clock;
	Clock::time_point previous = Clock::now();
	void Mark(uint64_t &total) {
		auto now = Clock::now();
		total += std::chrono::duration_cast<std::chrono::nanoseconds>(now - previous).count();
		previous = now;
	}
};

template <class ENTRY, class INPUT, class OUTPUT, LogicalTypeId TYPE>
class BinaryKernel final : public ValueKernel<ENTRY> {
public:
	using ValueKernel<ENTRY>::ValueKernel;
	bool TryProject(const DataChunk &input, const vector<idx_t> &slots, Vector &result) const override {
		return Project<false>(input, slots, result, nullptr);
	}
	bool Measure(const DataChunk &input, const vector<idx_t> &slots, Vector &result,
	             ProjectionDiagnostic &diagnostic) const override {
		return Project<true>(input, slots, result, &diagnostic);
	}

private:
	template <bool MEASURE>
	bool Project(const DataChunk &input, const vector<idx_t> &slots, Vector &result,
	             optional_ptr<ProjectionDiagnostic> diagnostic) const {
		std::optional<ProjectionTimer> timer;
		if (MEASURE) {
			timer.emplace();
		}
		auto n = input.size();
		if (!n || n > STANDARD_VECTOR_SIZE || slots.size() != 2 || slots[0] >= input.ColumnCount() ||
		    slots[1] >= input.ColumnCount()) {
			return false;
		}
		auto &lhs = input.data[slots[0]];
		auto &rhs = input.data[slots[1]];
		auto view = INPUT::TryBorrow(lhs, rhs, n);
		if (!view || result.GetType() != LogicalType(TYPE) || !result.GetBufferRef() ||
		    result.GetVectorType() != VectorType::FLAT_VECTOR || FlatVector::GetCapacity(result) < n) {
			return false;
		}
		const bool indexed = view->left.indices != nullptr;
		auto &a = lhs.GetVectorType() == VectorType::DICTIONARY_VECTOR ? DictionaryVector::Child(lhs) : lhs;
		auto &b = rhs.GetVectorType() == VectorType::DICTIONARY_VECTOR ? DictionaryVector::Child(rhs) : rhs;
		if (result.GetBufferRef() == a.GetBufferRef() || result.GetBufferRef() == b.GetBufferRef()) {
			return false;
		}
		auto data = FlatVector::GetDataMutable<OUTPUT>(result);
		if (!data || reinterpret_cast<uintptr_t>(data) % alignof(OUTPUT) ||
		    reinterpret_cast<const void *>(data) == view->right.data ||
		    reinterpret_cast<const void *>(data) == view->left.data) {
			return false;
		}
		if (MEASURE) {
			timer->Mark(diagnostic->adapt_ns);
		}
		auto &mask = FlatVector::ValidityMutable(result);
		if (indexed) {
			mask.Reset(n);
			if (view->left.validity || view->right.validity) {
				mask.EnsureWritable();
			}
		} else {
			mask.Copy(view->left.validity ? FlatVector::Validity(lhs) : FlatVector::Validity(rhs), n);
			if (view->left.validity && view->right.validity) {
				mask.Combine(FlatVector::Validity(rhs), n);
			}
		}
		if (MEASURE) {
			timer->Mark(diagnostic->validity_ns);
		}
		auto variant = (indexed ? 2 : 0) + (mask.GetData() ? 1 : 0);
		this->entries[variant](view->left.data, view->right.data, mask.GetData(), static_cast<uint32_t>(n), data,
		                       view->left.indices, view->right.indices, view->left.validity, view->right.validity);
		FlatVector::SetSize(result, n);
		if (MEASURE) {
			timer->Mark(diagnostic->compute_store_ns);
		}
		return true;
	}
};

template <class ENTRY, class INPUT, class OUTPUT, LogicalTypeId TYPE>
class UnaryKernel final : public ValueKernel<ENTRY> {
public:
	explicit UnaryKernel(Program program, shared_ptr<JitPageBudget> pages)
	    : ValueKernel<ENTRY>(std::move(program), std::move(pages)) {
		if constexpr (TYPE == LogicalTypeId::TIMESTAMP) {
			this->ReserveData(sizeof(CalendarOffsets));
			calendar = make_uniq<CalendarOffsets>(this->Graph().Matches(ProjectionPrograms::Quarter()));
		}
	}
	bool TryProject(const DataChunk &input, const vector<idx_t> &slots, Vector &result) const override {
		return Project<false>(input, slots, result, nullptr);
	}
	bool Measure(const DataChunk &input, const vector<idx_t> &slots, Vector &result,
	             ProjectionDiagnostic &diagnostic) const override {
		return Project<true>(input, slots, result, &diagnostic);
	}

private:
	template <bool MEASURE>
	bool Project(const DataChunk &input, const vector<idx_t> &slots, Vector &result,
	             optional_ptr<ProjectionDiagnostic> diagnostic) const {
		std::optional<ProjectionTimer> timer;
		if (MEASURE) {
			timer.emplace();
		}
		static_assert(sizeof(date_t) == 4 && sizeof(timestamp_t) == 8 && ValidityMask::BITS_PER_VALUE == 64,
		              "Invalid calendar ABI");
		auto n = input.size();
		if (!n || n > STANDARD_VECTOR_SIZE || slots.size() != 1 || slots[0] >= input.ColumnCount()) {
			return false;
		}
		auto &column = input.data[slots[0]];
		auto view = INPUT::TryBorrowProjection(column, n);
		if (!view || !result.GetBufferRef() || result.GetType() != LogicalType(TYPE) ||
		    result.GetVectorType() != VectorType::FLAT_VECTOR || FlatVector::GetCapacity(result) < n) {
			return false;
		}
		const auto &source =
		    column.GetVectorType() == VectorType::DICTIONARY_VECTOR ? DictionaryVector::Child(column) : column;
		if (source.GetBufferRef() == result.GetBufferRef()) {
			return false;
		}
		const bool constant = source.GetVectorType() == VectorType::CONSTANT_VECTOR;
		const auto &mask = constant ? ConstantVector::Validity(source) : FlatVector::Validity(source);
		if constexpr (TYPE == LogicalTypeId::TIMESTAMP) {
			// Prove the complete source range once. Unused dictionary entries may be out of range.
			constexpr int32_t limit = INT64_MAX / Interval::MICROS_PER_DAY;
			bool safe = false;
			if (!view->validity && !constant && source.size() <= n) {
				uint32_t invalid = 0;
				for (idx_t i = 0; i < source.size(); i++) {
					auto days = view->data[i].days;
					invalid |= uint32_t(days > limit || days < -limit + 91);
				}
				safe = invalid == 0;
			}
			if (!safe && !MonthInputRange(column, calendar->quarter)) {
				return false;
			}
		}
		auto data = FlatVector::GetDataMutable<OUTPUT>(result);
		if (!data || reinterpret_cast<uintptr_t>(data) % alignof(OUTPUT)) {
			return false;
		}
		if (MEASURE) {
			timer->Mark(diagnostic->adapt_ns);
		}
		auto &validity = FlatVector::ValidityMutable(result);
		if (view->indices) {
			validity.Reset(n);
			validity.CopySel(
			    mask, constant ? *ConstantVector::ZeroSelectionVector() : DictionaryVector::SelVector(column), 0, 0, n);
		} else {
			validity.Copy(mask, n);
		}
		unsigned variant = (view->indices ? 2 : 0) + (validity.GetData() ? 1 : 0);
		if (MEASURE) {
			timer->Mark(diagnostic->validity_ns);
		}
		if constexpr (std::is_same<ENTRY, WeekdayEntry>::value) {
			validity.EnsureWritable();
		}
		this->entries[variant](view->data, calendar ? calendar->days.data() : nullptr, validity.GetData(),
		                       static_cast<uint32_t>(n), data, view->indices);
		FlatVector::SetSize(result, n);
		if (MEASURE) {
			timer->Mark(diagnostic->compute_store_ns);
		}
		return true;
	}

private:
	unique_ptr<CalendarOffsets> calendar;
};
class ScalarProjection final : public CompiledProjection, private JitOwner {
	Program graph;
	KernelContract contract;
	RegionKernel code;
	bool contains = false;
	bool literal_tuple = true;

public:
	ScalarProjection(Program graph_p, shared_ptr<JitPageBudget> budget)
	    : JitOwner(std::move(budget)), graph(std::move(graph_p)), contract(graph), code(*this, graph) {
		for (auto &node : graph.GetRegion().nodes) {
			literal_tuple &= node.kind == SuboperatorType::LOAD_CONSTANT || node.kind == SuboperatorType::EMIT_VALUES;
			contains |= node.kind == SuboperatorType::TEXT_CONTAINS;
		}
	}
	const Program &Graph() const override {
		return graph;
	}
	bool TryProject(const DataChunk &input, const vector<idx_t> &slots, Vector &result) const override {
		return TryProjectBatch(input, slots, {}, {result});
	}
	bool Measure(const DataChunk &input, const vector<idx_t> &slots, Vector &result,
	             ProjectionDiagnostic &diagnostic) const override {
		ProjectionTimer timer;
		auto success = TryProject(input, slots, result);
		timer.Mark(diagnostic.compute_store_ns);
		return success;
	}

private:
	bool MapPayload(const Vector &mask, const Vector &values, Vector &out) const override {
		auto n = mask.size();
		if (!code.strings || !n || values.size() != n || out.GetType() != values.GetType() ||
		    n > STANDARD_VECTOR_SIZE) {
			return false;
		}
		auto flags = NullableInput<bool, LogicalTypeId::BOOLEAN>::TryBorrowProjection(mask, n);
		const sel_t *indices = nullptr;
		if (values.GetType() == LogicalType::VARCHAR) {
			auto payload = NullableInput<string_t, LogicalTypeId::VARCHAR>::TryBorrowProjection(values, n);
			if (!payload) {
				return false;
			}
			indices = payload->indices;
		} else {
			auto payload = BigIntInput::TryBorrowProjection(values, n);
			if (!payload) {
				return false;
			}
			indices = payload->indices;
		}
		if (!flags || (mask.GetVectorType() == VectorType::DICTIONARY_VECTOR &&
		               DictionaryVector::Child(mask).size() > STANDARD_VECTOR_SIZE)) {
			return false;
		}
		static constexpr auto identity = [] {
			std::array<sel_t, STANDARD_VECTOR_SIZE> ids {};
			for (sel_t j = 0; j < ids.size(); j++) {
				ids[j] = j;
			}
			return ids;
		}();
		std::array<validity_t, (STANDARD_VECTOR_SIZE + 63) / 64> all;
		if (!flags->validity) {
			all.fill(UINT64_MAX);
		}
		auto run = [&](void *result, idx_t sentinel) {
			code.strings(flags->data, flags->indices ? flags->indices : identity.data(),
			             flags->validity ? flags->validity : all.data(), indices, NumericCast<uint32_t>(sentinel),
			             NumericCast<uint32_t>(n), result);
		};
		if (!indices) {
			ValidityMask valid;
			valid.Initialize(n);
			run(valid.GetData(), 0);
			valid.Combine(FlatVector::Validity(values), n);
			out.Slice(values, 0, n);
			FlatVector::SetValidity(out, valid);
			return true;
		}
		bool constant = values.GetVectorType() == VectorType::CONSTANT_VECTOR;
		auto &child = constant ? values : DictionaryVector::Child(values);
		auto size = constant ? 1 : child.size();
		if (!size || size > STANDARD_VECTOR_SIZE) {
			return false;
		}
		SelectionVector mapping(n);
		run(mapping.data(), size);
		Vector extended(values.GetType(), size + 1);
		if (values.GetType() == LogicalType::BIGINT) {
			extended.Append(child, size);
			extended.Append(Value(LogicalType::BIGINT));
		} else {
			StringVector::AddHeapReference(extended, child);
			auto writer = FlatVector::Writer<string_t>(extended, size + 1);
			auto strings = child.Values<string_t>();
			for (idx_t j = 0; j < size; j++) {
				auto value = strings[j];
				if (value.IsValid()) {
					writer.WriteStringRef(value.GetValue());
				} else {
					writer.WriteNull();
				}
			}
			writer.WriteNull();
		}
		out.Dictionary(extended, size + 1, mapping, n);
		return true;
	}
	// Evaluate a single text input once per dictionary entry, including its NULL slot.
	bool TryTextDictionary(const DataChunk &input, const vector<idx_t> &slots, const vector<Value> &constants,
	                       const vector<reference<Vector>> &outputs) const {
		auto n = input.size();
		if (!n || n > STANDARD_VECTOR_SIZE || slots.size() != 1 || slots[0] >= input.ColumnCount() ||
		    contract.columns.size() != 1 || contract.columns[0] != LogicalType::VARCHAR) {
			return false;
		}
		auto &column = input.data[slots[0]];
		if (!column.GetBufferRef() || column.GetType() != LogicalType::VARCHAR || column.size() != n ||
		    column.GetVectorType() != VectorType::DICTIONARY_VECTOR) {
			return false;
		}
		auto &child = DictionaryVector::Child(column);
		auto size = child.size();
		if (!child.GetBufferRef() || child.GetType() != LogicalType::VARCHAR ||
		    child.GetVectorType() != VectorType::FLAT_VECTOR || !size || size > 256 || size * 2 >= n) {
			return false;
		}
		auto &sel = DictionaryVector::SelVector(column);
		if (!sel.data() || sel.Capacity() < n || reinterpret_cast<uintptr_t>(sel.data()) % alignof(sel_t)) {
			return false;
		}
		sel_t maximum = 0;
		for (idx_t row = 0; row < n; row++) {
			maximum = MaxValue(maximum, sel.data()[row]);
		}
		if (maximum >= size) {
			return false;
		}
		SelectionVector ids(n);
		std::memcpy(ids.data(), sel.data(), n * sizeof(sel_t));
		DataChunk compact;
		compact.InitializeEmpty(contract.columns);
		compact.data[0].Reference(child);
		compact.CheckCardinality(size);
		RegionKernel::Batch batch;
		if (!batch.Prepare(contract, compact, {0}, constants)) {
			return false;
		}
		vector<int64_t> scratch(2 * size * outputs.size());
		if (!code.Execute(batch, size, scratch.data())) {
			return false;
		}
		for (idx_t i = 0; i < outputs.size(); i++) {
			auto &target = outputs[i].get();
			Vector values(target.GetType(), size);
			RegionKernel::Visit(target.GetType(), [&](auto tag) {
				RegionKernel::Write<decltype(tag)>(values, scratch.data() + 2 * i * size, size);
			});
			target.Dictionary(values, size, ids, n);
		}
		return true;
	}

public:
	std::optional<idx_t> TryResidual(const DataChunk &input, const vector<idx_t> &slots, const vector<Value> &constants,
	                                 SelectionVector &out) const override {
		auto n = input.size();
		if (contains || !code.residual || !out.data() || out.Capacity() < n) {
			return std::nullopt;
		}
		RegionKernel::Batch batch;
		if (!batch.Prepare(contract, input, slots, constants)) {
			return std::nullopt;
		}
		constexpr validity_t valid = ~validity_t(0);
		auto hits = code.residual(batch.inputs, out.data(), NumericCast<uint32_t>(n), code.months.data(),
		                          code.quarters.data(), &valid);
		if (!hits || hits - 1 > n) {
			return std::nullopt;
		}
		return hits - 1;
	}
	bool TryProjectBatch(const DataChunk &input, const vector<idx_t> &slots, const vector<Value> &constants,
	                     const vector<reference<Vector>> &outputs) const override {
		auto n = input.size();
		if (outputs.size() != contract.values.size()) {
			return false;
		}
		for (idx_t i = 0; i < outputs.size(); i++) {
			auto &target = outputs[i].get();
			if (!target.GetBufferRef() || target.GetType() != contract.values[i] ||
			    target.GetVectorType() != VectorType::FLAT_VECTOR || FlatVector::GetCapacity(target) < n ||
			    (target.GetType() != LogicalType::UHUGEINT && !RegionKernel::Visit(target.GetType(), [](auto) {}))) {
				return false;
			}
			for (idx_t j = 0; j < i; j++) {
				if (outputs[j].get().GetBufferRef() == target.GetBufferRef()) {
					return false;
				}
			}
			for (auto &column : input.data) {
				if (column.GetBufferRef() == target.GetBufferRef() ||
				    (column.GetBufferRef() && column.GetVectorType() == VectorType::DICTIONARY_VECTOR &&
				     DictionaryVector::Child(column).GetBufferRef() == target.GetBufferRef())) {
					return false;
				}
			}
		}
		if (!contains &&
		    std::find(contract.values.begin(), contract.values.end(), LogicalType::UHUGEINT) == contract.values.end() &&
		    TryTextDictionary(input, slots, constants, outputs)) {
			return true;
		}
		RegionKernel::Batch batch;
		batch.literal_tuple = literal_tuple;
		vector<int8_t> mask;
		if (contains) {
			if (!n || n > STANDARD_VECTOR_SIZE || slots.size() != 1 || slots.front() >= input.ColumnCount() ||
			    constants.size() != 1 || constants.front().type() != LogicalType::VARCHAR ||
			    constants.front().IsNull() || StringValue::Get(constants.front()).size() > 64 ||
			    input.data[slots.front()].size() != n ||
			    !FilterBinding::MatchText(input.data[slots.front()], StringValue::Get(constants.front()), true, mask) ||
			    !batch.Borrow(input.data[slots.front()], LogicalType::VARCHAR, n, 0, false)) {
				return false;
			}
			batch.inputs[3] = mask.data();
			batch.all_valid = false;
			batch.flat = false;
		} else if (!batch.Prepare(contract, input, slots, constants)) {
			return false;
		}
		if (code.checked_boolean && batch.all_valid) {
			// Stage one byte per row until both products and all narrowing checks have succeeded.
			bool staged[STANDARD_VECTOR_SIZE];
			if (!code.checked_boolean(batch.inputs, staged, NumericCast<uint32_t>(n), nullptr, nullptr, nullptr)) {
				return false;
			}
			auto &target = outputs.front().get();
			std::memcpy(FlatVector::GetDataMutable<bool>(target), staged, n * sizeof(bool));
			FlatVector::ValidityMutable(target).Reset(n);
			FlatVector::SetSize(target, n);
			return true;
		}
		if (code.direct && batch.flat) {
			data_ptr_t targets[Program::MAX_OUTPUTS];
			for (idx_t i = 0; i < outputs.size(); i++) {
				auto &target = outputs[i].get();
				targets[i] = FlatVector::GetDataMutable(target);
				if (!targets[i] ||
				    reinterpret_cast<uintptr_t>(targets[i]) %
				        ((target.GetType() == LogicalType::HUGEINT || target.GetType() == LogicalType::UHUGEINT)
				             ? alignof(hugeint_t)
				             : GetTypeIdSize(target.GetType().InternalType()))) {
					return false;
				}
			}
			if (!code.Execute(batch, n, targets, true)) {
				return false;
			}
			for (auto &output : outputs) {
				FlatVector::ValidityMutable(output.get()).Reset(n);
				FlatVector::SetSize(output.get(), n);
			}
			return true;
		}
		// Grouped results often contain just a handful of keys.
		int64_t local[64];
		vector<int64_t> storage;
		auto words = 2 * n * outputs.size();
		if (words > 64) {
			storage.resize(words);
		}
		auto scratch = words <= 64 ? local : storage.data();
		if (!code.Execute(batch, n, scratch)) {
			return false;
		}
		for (idx_t i = 0; i < outputs.size(); i++) {
			auto &target = outputs[i].get();
			FlatVector::ValidityMutable(target).Reset(n);
			// Only a pure literal graph may return string dictionary indices.
			if (literal_tuple && target.GetType() == LogicalType::VARCHAR) {
				auto writer = FlatVector::Writer<string_t>(target, n);
				for (idx_t row = 0; row < n; row++) {
					auto value = scratch + 2 * (i * n + row);
					if (!value[1]) {
						writer.WriteNull();
						continue;
					}
					auto slot = NumericCast<idx_t>(value[0]);
					if (slot >= constants.size() || constants[slot].type() != LogicalType::VARCHAR ||
					    constants[slot].IsNull()) {
						throw InternalException("Invalid string literal index");
					}
					writer.WriteValue(string_t(StringValue::Get(constants[slot])));
				}
				continue;
			}
			if (target.GetType() == LogicalType::UHUGEINT) {
				static_assert(sizeof(uhugeint_t) == 2 * sizeof(int64_t), "Packed key width");
				std::memcpy(FlatVector::GetDataMutable(target), scratch + 2 * i * n, n * sizeof(uhugeint_t));
				FlatVector::SetSize(target, n);
				continue;
			}
			RegionKernel::Visit(target.GetType(),
			                    [&](auto tag) { RegionKernel::Write<decltype(tag)>(target, scratch + 2 * i * n, n); });
		}
		return true;
	}
};
} // namespace

shared_ptr<const CompiledProjection> CompileProjection(Program program, shared_ptr<JitPageBudget> pages) {
	using CalendarKernel = UnaryKernel<CalendarEntry, DateInput, timestamp_t, LogicalTypeId::TIMESTAMP>;
	using WidenKernel = UnaryKernel<WidenEntry, IntegerInput, int64_t, LogicalTypeId::BIGINT>;
	using ProductKernel = BinaryKernel<ProductEntry, ProductInput, double, LogicalTypeId::DOUBLE>;
	using DifferenceKernel = BinaryKernel<DifferenceEntry, DatePairInput, int64_t, LogicalTypeId::BIGINT>;
	auto kind = ProjectionPrograms::Classify(program);
	if (kind == ProjectionKind::DAY_OF_WEEK) {
		using WeekdayKernel = UnaryKernel<WeekdayEntry, DateInput, int64_t, LogicalTypeId::BIGINT>;
		return make_shared_ptr<WeekdayKernel>(std::move(program), std::move(pages));
	}
	if (kind == ProjectionKind::WIDEN) {
		return make_shared_ptr<WidenKernel>(std::move(program), std::move(pages));
	}
	if (kind == ProjectionKind::DATE_DIFFERENCE) {
		return make_shared_ptr<DifferenceKernel>(std::move(program), std::move(pages));
	}
	if (kind == ProjectionKind::MONTH || kind == ProjectionKind::QUARTER) {
		return make_shared_ptr<CalendarKernel>(std::move(program), std::move(pages));
	}
	if (kind != ProjectionKind::PRODUCT) {
		if (program.IsScalarRegion()) {
			return make_shared_ptr<ScalarProjection>(std::move(program), std::move(pages));
		}
		throw InvalidInputException("Unsupported LLVM projection");
	}
	return make_shared_ptr<ProductKernel>(std::move(program), std::move(pages));
}
} // namespace selfevol
} // namespace duckdb
