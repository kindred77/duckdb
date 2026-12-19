#include "duckdb/selfevol/runtime/aggregate_experiment.hpp"
#include "duckdb/selfevol/runtime/nullable_input.hpp"
#include "aggregate_emitter.hpp"

namespace duckdb {
namespace selfevol {
namespace {
using namespace llvm_backend;
using SumEntry = uint32_t (*)(const int64_t *, const validity_t *, uint32_t, int64_t *);

class SumKernel final : public BigIntSumKernel, private JitOwner {
public:
	explicit SumKernel(shared_ptr<JitPageBudget> budget) : JitOwner(std::move(budget)) {
		CompileKernel<SumEmitter>(*this, 0);
		LLVMOrcExecutorAddress address = 0;
		CheckLookup(LLVMOrcLLJITLookup(jit, &address, "sum_batch"));
		entry = reinterpret_cast<SumEntry>(address);
	}
	std::optional<int64_t> Partial(const Vector &input) const override {
		auto n = input.size();
		auto view = BigIntInput::TryBorrow(input, n);
		if (!view || n > STANDARD_VECTOR_SIZE || (view->validity && !FlatVector::Validity(input).CountValid(n))) {
			return std::nullopt;
		}
		int64_t result;
		if (!entry(view->data, view->validity, NumericCast<uint32_t>(n), &result)) {
			return std::nullopt;
		}
		return result;
	}

private:
	SumEntry entry;
};
} // namespace

shared_ptr<BigIntSumKernel> CompileBigIntSum() {
#ifdef SELFEVOL_JITLINK_BUDGET
	return make_shared_ptr<SumKernel>(make_shared_ptr<JitPageBudget>(1 << 20));
#else
	return make_shared_ptr<SumKernel>(nullptr);
#endif
}
} // namespace selfevol
} // namespace duckdb
