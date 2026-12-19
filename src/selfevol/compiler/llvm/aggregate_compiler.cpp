#include "duckdb/selfevol/runtime/aggregate_experiment.hpp"
#include "duckdb/selfevol/runtime/nullable_input.hpp"
#include "llvm_module.hpp"

namespace duckdb {
namespace selfevol {
namespace {
using namespace llvm_backend;
using SumEntry = uint32_t (*)(const int64_t *, const validity_t *, uint32_t, int64_t *);

struct SumEmitter : IRModule {
	SumEmitter() : IRModule("sum") {
		auto wide = LLVMInt64TypeInContext(context);
		auto huge = LLVMInt128TypeInContext(context);
		LLVMTypeRef args[] = {ptr, ptr, word, ptr};
		auto fn = LLVMAddFunction(ir, "sum_batch", LLVMFunctionType(word, args, 4, false));
		auto block = [&](const char *name) {
			return LLVMAppendBasicBlockInContext(context, fn, name);
		};
		auto entry = block("entry"), loop = block("loop"), mask = block("mask"), add = block("add");
		auto step = block("step"), done = block("done");
		LLVMPositionBuilderAtEnd(b, entry);
		auto bits = LLVMGetParam(fn, 1);
		auto valid = LLVMBuildIsNull(b, bits, "");
		LLVMBuildBr(b, loop);
		LLVMPositionBuilderAtEnd(b, loop);
		auto row = LLVMBuildPhi(b, word, "row");
		auto sum = LLVMBuildPhi(b, huge, "sum");
		auto zero = Word(0), init = LLVMConstNull(huge);
		LLVMAddIncoming(row, &zero, &entry, 1);
		LLVMAddIncoming(sum, &init, &entry, 1);
		LLVMBuildCondBr(b, valid, add, mask);
		LLVMPositionBuilderAtEnd(b, mask);
		auto offset = LLVMBuildLShr(b, row, Word(6), "");
		auto flags = LLVMBuildLoad2(b, wide, Index(wide, bits, offset), "");
		auto shift = LLVMBuildZExt(b, LLVMBuildAnd(b, row, Word(63), ""), wide, "");
		auto bit = LLVMBuildLShr(b, flags, shift, "");
		LLVMBuildCondBr(b, LLVMBuildTrunc(b, bit, LLVMInt1TypeInContext(context), ""), add, step);
		LLVMPositionBuilderAtEnd(b, add);
		auto input = LLVMBuildLoad2(b, wide, Index(wide, LLVMGetParam(fn, 0), row), "");
		auto updated = LLVMBuildAdd(b, sum, LLVMBuildSExt(b, input, huge, ""), "");
		LLVMBuildBr(b, step);
		LLVMPositionBuilderAtEnd(b, step);
		auto total = LLVMBuildPhi(b, huge, "total");
		LLVMAddIncoming(total, &sum, &mask, 1);
		LLVMAddIncoming(total, &updated, &add, 1);
		auto next = LLVMBuildAdd(b, row, Word(1), "");
		LLVMAddIncoming(row, &next, &step, 1);
		LLVMAddIncoming(sum, &total, &step, 1);
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, next, LLVMGetParam(fn, 2), ""), done, loop);
		LLVMPositionBuilderAtEnd(b, done);
		auto partial = LLVMBuildTrunc(b, total, wide, "");
		LLVMBuildStore(b, partial, LLVMGetParam(fn, 3));
		auto fits = LLVMBuildICmp(b, LLVMIntEQ, total, LLVMBuildSExt(b, partial, huge, ""), "");
		LLVMBuildRet(b, LLVMBuildZExt(b, fits, word, ""));
	}
};

class SumKernel final : public BigIntSumKernel, private JitOwner {
public:
	explicit SumKernel(shared_ptr<JitPageBudget> budget) : JitOwner(std::move(budget)) {
		SumEmitter emitter;
		emitter.Install(*this);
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
