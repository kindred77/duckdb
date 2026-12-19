#include "duckdb/selfevol/compiler/compiled_projection.hpp"
#include "duckdb/selfevol/runtime/nullable_input.hpp"
#include "duckdb/selfevol/runtime/month_input.hpp"
#include "duckdb/common/vector_size.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "projection_emitter.hpp"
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

// One immutable Gregorian cycle shared by all leases of a month kernel.
struct MonthOffsets {
	std::array<uint8_t, CALENDAR_DAYS> days;
	MonthOffsets() {
		for (int32_t i = 0; i < CALENDAR_DAYS; i++) {
			days[i] = static_cast<uint8_t>(Date::ExtractDay(date_t(i)) - 1);
		}
	}
};

template <class ENTRY, unsigned COUNT = 2>
class ValueKernel : public CompiledProjection, private JitOwner {
public:
	explicit ValueKernel(Program program, shared_ptr<JitPageBudget> pages)
	    : JitOwner(std::move(pages)), graph(std::move(program)) {
		auto &nodes = graph.GetRegion().nodes;
		auto operation = nodes[nodes.back().inputs.front().index].kind;
#ifdef SELFEVOL_JITLINK_BUDGET
		if (this->pages.budget) {
			InstallProjection(jit, operation, *this->pages.budget);
		} else
#endif
		{
			ProjectionEmitter emitter(operation);
			emitter.Install(*this);
		}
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
