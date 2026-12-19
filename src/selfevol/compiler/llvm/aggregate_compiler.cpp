#include "duckdb/selfevol/runtime/aggregate_experiment.hpp"
#include "duckdb/selfevol/runtime/nullable_input.hpp"
#include "aggregate_emitter.hpp"

namespace duckdb {
namespace selfevol {
namespace {
using namespace llvm_backend;
using AggregateEntry = uint32_t (*)(const int64_t *, const validity_t *, uint32_t, int64_t *, const sel_t *);

class HostCountStar final : public BigIntAggregateKernel {
public:
	HostCountStar() : BigIntAggregateKernel(BigIntReduction::HOST_COUNT_STAR) {
	}
	std::optional<int64_t> Partial(const Vector &, optional_ptr<idx_t>) const override {
		return std::nullopt;
	}
};
class AggregateKernel final : public BigIntAggregateKernel, private JitOwner {
public:
	explicit AggregateKernel(BigIntReduction op, shared_ptr<JitPageBudget> budget)
	    : BigIntAggregateKernel(op), JitOwner(std::move(budget)) {
		CompileKernel<AggregateEmitter>(*this, op);
		entry = reinterpret_cast<AggregateEntry>(Lookup("aggregate_batch"));
	}
	std::optional<int64_t> Partial(const Vector &input, optional_ptr<idx_t> valid) const override {
		auto n = input.size();
		auto view = BigIntInput::TryBorrowProjection(input, n);
		if (!view || n > STANDARD_VECTOR_SIZE) {
			return std::nullopt;
		}
		if (operation == BigIntReduction::COUNT && !view->validity) {
			return NumericCast<int64_t>(n);
		}
		if (operation == BigIntReduction::COUNT && input.GetVectorType() == VectorType::FLAT_VECTOR) {
			return NumericCast<int64_t>(FlatVector::Validity(input).CountValid(n));
		}
		int64_t result;
		auto rows = entry(view->data, view->validity, NumericCast<uint32_t>(n), &result, view->indices);
		if (!rows || rows > n) {
			return std::nullopt;
		}
		if (valid && operation != BigIntReduction::COUNT) {
			*valid = rows;
		}
		return result;
	}

private:
	AggregateEntry entry;
};
} // namespace

shared_ptr<BigIntAggregateKernel> CompileBigIntAggregate(BigIntReduction operation, shared_ptr<JitPageBudget> budget) {
#ifdef SELFEVOL_JITLINK_BUDGET
	if (!budget) {
		budget = make_shared_ptr<JitPageBudget>(1 << 20);
	}
#endif
	if (operation == BigIntReduction::HOST_COUNT_STAR) {
		return make_shared_ptr<HostCountStar>();
	}
	return make_shared_ptr<AggregateKernel>(operation, std::move(budget));
}
} // namespace selfevol
} // namespace duckdb
