#include "duckdb/selfevol/compiler/compiled_projection.hpp"
#include "duckdb/selfevol/runtime/nullable_input.hpp"
#include "duckdb/selfevol/runtime/month_input.hpp"
#include "duckdb/common/vector_size.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "llvm_module.hpp"
#include <array>
#include <chrono>

namespace duckdb {
namespace selfevol {
namespace {
using namespace llvm_backend;
using ProductEntry = void (*)(const int64_t *, const double *, const validity_t *, uint32_t, double *);

using MonthEntry = void (*)(const date_t *, const uint8_t *, const validity_t *, uint32_t, timestamp_t *,
                            const sel_t *);

constexpr int32_t CALENDAR_DAYS = Date::DAYS_PER_YEAR_INTERVAL;
constexpr int32_t MAX_DAYS = INT64_MAX / Interval::MICROS_PER_DAY;

// One immutable Gregorian cycle shared by all leases of a month kernel.
struct MonthOffsets {
	std::array<uint8_t, CALENDAR_DAYS> days;
	MonthOffsets() {
		for (int32_t i = 0; i < CALENDAR_DAYS; i++) {
			days[i] = static_cast<uint8_t>(Date::ExtractDay(date_t(i)) - 1);
		}
	}
};

struct ProjectionEmitter : IRModule {
	ProjectionEmitter() : IRModule("projection") {
	}
	void EmitMonth(LLVMValueRef fn, LLVMValueRef row, bool indexed) {
		auto wide = LLVMInt64TypeInContext(context);
		auto byte = LLVMInt8TypeInContext(context);
		auto physical = indexed ? LLVMBuildLoad2(b, word, Index(word, LLVMGetParam(fn, 5), row), "") : row;
		auto day = LLVMBuildLoad2(b, word, Index(word, LLVMGetParam(fn, 0), physical), "");
		// Add complete cycles so even negative finite inputs use unsigned remainder.
		// Sentinel lanes also index within the table, then select the timestamp sentinel.
		constexpr int32_t bias = (MAX_DAYS / CALENDAR_DAYS + 1) * CALENDAR_DAYS;
		auto index = LLVMBuildURem(b, LLVMBuildAdd(b, day, Word(bias), ""), Word(CALENDAR_DAYS), "");
		auto delta = LLVMBuildLoad2(b, byte, Index(byte, LLVMGetParam(fn, 1), index), "");
		auto first = LLVMBuildSub(b, day, LLVMBuildZExt(b, delta, word, ""), "");
		auto micros =
		    LLVMBuildMul(b, LLVMBuildSExt(b, first, wide, ""), LLVMConstInt(wide, Interval::MICROS_PER_DAY, false), "");
		auto pos = LLVMBuildICmp(b, LLVMIntEQ, day, Word(date_t::infinity().days), "");
		auto neg = LLVMBuildICmp(b, LLVMIntEQ, day, Word(static_cast<uint32_t>(date_t::ninfinity().days)), "");
		auto value = LLVMBuildSelect(b, pos, LLVMConstInt(wide, timestamp_t::infinity().value, false), micros, "");
		value = LLVMBuildSelect(
		    b, neg, LLVMConstInt(wide, static_cast<uint64_t>(timestamp_t::ninfinity().value), false), value, "");
		LLVMBuildStore(b, value, Index(wide, LLVMGetParam(fn, 4), row));
	}
	static const char *Name(unsigned variant) {
		static const char *names[] = {"project", "project_masked", "project_indexed", "project_indexed_masked"};
		return names[variant];
	}
	void Emit(unsigned variant, SuboperatorType operation) {
		bool nullable = (variant & 1) != 0;
		bool indexed = (variant & 2) != 0;
		auto wide = LLVMInt64TypeInContext(context);
		auto real = LLVMDoubleTypeInContext(context);
		LLVMTypeRef args[] = {ptr, ptr, ptr, word, ptr, ptr};
		auto fn = LLVMAddFunction(ir, Name(variant),
		                          LLVMFunctionType(LLVMVoidTypeInContext(context), args,
		                                           operation == SuboperatorType::DATE_TRUNC_MONTH ? 6 : 5, false));
		auto block = [&](const char *name) {
			return LLVMAppendBasicBlockInContext(context, fn, name);
		};
		auto entry = block("entry"), loop = block("loop"), step = block("step"), done = block("done");
		LLVMPositionBuilderAtEnd(b, entry);
		auto n = LLVMGetParam(fn, 3);
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, n, Word(0), ""), done, loop);
		LLVMPositionBuilderAtEnd(b, loop);
		auto row = LLVMBuildPhi(b, word, "row");
		auto zero = Word(0);
		LLVMAddIncoming(row, &zero, &entry, 1);
		if (nullable) {
			// Never load payload bytes from an invalid lane.
			auto offset = LLVMBuildLShr(b, row, Word(6), "");
			auto bits = LLVMBuildLoad2(b, wide, Index(wide, LLVMGetParam(fn, 2), offset), "");
			auto shift = LLVMBuildZExt(b, LLVMBuildAnd(b, row, Word(63), ""), wide, "");
			auto valid = LLVMBuildTrunc(b, LLVMBuildLShr(b, bits, shift, ""), LLVMInt1TypeInContext(context), "");
			auto compute = block("compute");
			LLVMBuildCondBr(b, valid, compute, step);
			LLVMPositionBuilderAtEnd(b, compute);
		}
		if (operation == SuboperatorType::DATE_TRUNC_MONTH) {
			EmitMonth(fn, row, indexed);
		} else {
			auto left = LLVMBuildLoad2(b, wide, Index(wide, LLVMGetParam(fn, 0), row), "");
			auto right = LLVMBuildLoad2(b, real, Index(real, LLVMGetParam(fn, 1), row), "");
			auto value = LLVMBuildFMul(b, LLVMBuildSIToFP(b, left, real, ""), right, "");
			LLVMBuildStore(b, value, Index(real, LLVMGetParam(fn, 4), row));
		}
		LLVMBuildBr(b, step);
		LLVMPositionBuilderAtEnd(b, step);
		auto next = LLVMBuildAdd(b, row, Word(1), "");
		LLVMAddIncoming(row, &next, &step, 1);
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, next, n, ""), loop, done);
		LLVMPositionBuilderAtEnd(b, done);
		LLVMBuildRetVoid(b);
	}
};

template <class ENTRY, unsigned COUNT = 2>
class ValueKernel : public CompiledProjection, private JitOwner {
public:
	explicit ValueKernel(Program program, shared_ptr<JitPageBudget> pages)
	    : JitOwner(std::move(pages)), graph(std::move(program)) {
		ProjectionEmitter emitter;
		auto &nodes = graph.GetRegion().nodes;
		auto operation = nodes[nodes.back().inputs.front().index].kind;
		for (unsigned i = 0; i < COUNT; i++) {
			emitter.Emit(i, operation);
		}
		emitter.Install(*this);
		for (unsigned i = 0; i < COUNT; i++) {
			LLVMOrcExecutorAddress address = 0;
			CheckLookup(LLVMOrcLLJITLookup(jit, &address, ProjectionEmitter::Name(i)));
			entries[i] = reinterpret_cast<ENTRY>(address);
		}
	}
	const Program &Graph() const override {
		return graph;
	}

protected:
	void ReserveData(idx_t bytes) {
		if (pages.budget && !pages.Reserve(bytes, 0)) {
			throw OutOfMemoryException("JIT page budget exhausted by constant data");
		}
	}
	ENTRY entries[COUNT] = {};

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

class ProductKernel final : public ValueKernel<ProductEntry> {
public:
	using ValueKernel<ProductEntry>::ValueKernel;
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
		auto left = BigIntInput::TryBorrow(lhs, n);
		if (!left || !rhs.GetBufferRef() || rhs.GetType() != LogicalType::DOUBLE ||
		    rhs.GetVectorType() != VectorType::FLAT_VECTOR || rhs.size() != n ||
		    result.GetType() != LogicalType::DOUBLE || !result.GetBufferRef() ||
		    result.GetVectorType() != VectorType::FLAT_VECTOR || FlatVector::GetCapacity(result) < n ||
		    result.GetBufferRef().get() == rhs.GetBufferRef().get() ||
		    result.GetBufferRef().get() == lhs.GetBufferRef().get()) {
			return false;
		}
		auto right = FlatVector::GetData<double>(rhs);
		auto &rm = FlatVector::Validity(rhs);
		if (!right || reinterpret_cast<uintptr_t>(right) % alignof(double) || (rm.GetData() && rm.Capacity() < n)) {
			return false;
		}
		// DuckDB owns a fresh computed column. Copy the mask before combining to avoid aliasing borrowed input.
		auto &lm = FlatVector::Validity(lhs);
		auto data = FlatVector::GetDataMutable<double>(result);
		if (!data || reinterpret_cast<uintptr_t>(data) % alignof(double) || data == right) {
			return false;
		}
		if (MEASURE) {
			timer->Mark(diagnostic->adapt_ns);
		}
		auto &mask = FlatVector::ValidityMutable(result);
		mask.Copy(left->validity ? lm : rm, n);
		if (left->validity && rm.GetData()) {
			mask.Combine(rm, n);
		}
		if (MEASURE) {
			timer->Mark(diagnostic->validity_ns);
		}
		entries[mask.GetData() != nullptr](left->data, right, mask.GetData(), static_cast<uint32_t>(n), data);
		FlatVector::SetSize(result, n);
		if (MEASURE) {
			timer->Mark(diagnostic->compute_store_ns);
		}
		return true;
	}
};

class MonthKernel final : public ValueKernel<MonthEntry, 4> {
public:
	explicit MonthKernel(Program program, shared_ptr<JitPageBudget> pages)
	    : ValueKernel<MonthEntry, 4>(std::move(program), std::move(pages)) {
		ReserveData(sizeof(MonthOffsets));
		calendar = make_uniq<MonthOffsets>();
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
		              "Invalid month ABI");
		auto n = input.size();
		if (!n || n > STANDARD_VECTOR_SIZE || slots.size() != 1 || slots[0] >= input.ColumnCount()) {
			return false;
		}
		auto &column = input.data[slots[0]];
		auto view = DateInput::TryBorrowIndexed(column, n);
		if (!view || !result.GetBufferRef() || result.GetType() != LogicalType::TIMESTAMP ||
		    result.GetVectorType() != VectorType::FLAT_VECTOR || FlatVector::GetCapacity(result) < n) {
			return false;
		}
		const auto &source = view->indices ? DictionaryVector::Child(column) : column;
		if (source.GetBufferRef() == result.GetBufferRef()) {
			return false;
		}
		const auto &mask = FlatVector::Validity(source);
		if (!MonthInputRange(column)) {
			return false;
		}
		auto data = FlatVector::GetDataMutable<timestamp_t>(result);
		if (!data || reinterpret_cast<uintptr_t>(data) % alignof(timestamp_t)) {
			return false;
		}
		if (MEASURE) {
			timer->Mark(diagnostic->adapt_ns);
		}
		auto &validity = FlatVector::ValidityMutable(result);
		if (view->indices) {
			validity.Reset(n);
			validity.CopySel(mask, DictionaryVector::SelVector(column), 0, 0, n);
		} else {
			validity.Copy(mask, n);
		}
		unsigned variant = (view->indices ? 2 : 0) + (validity.GetData() ? 1 : 0);
		if (MEASURE) {
			timer->Mark(diagnostic->validity_ns);
		}
		entries[variant](view->data, calendar->days.data(), validity.GetData(), static_cast<uint32_t>(n), data,
		                 view->indices);
		FlatVector::SetSize(result, n);
		if (MEASURE) {
			timer->Mark(diagnostic->compute_store_ns);
		}
		return true;
	}

private:
	unique_ptr<MonthOffsets> calendar;
};
} // namespace

shared_ptr<const CompiledProjection> CompileProjection(Program program, shared_ptr<JitPageBudget> pages) {
	if (program.Matches(ProjectionExperiment::Month())) {
		return make_shared_ptr<MonthKernel>(std::move(program), std::move(pages));
	}
	if (!program.Matches(ProjectionExperiment::Product())) {
		throw InvalidInputException("Unsupported LLVM projection");
	}
	return make_shared_ptr<ProductKernel>(std::move(program), std::move(pages));
}
} // namespace selfevol
} // namespace duckdb
