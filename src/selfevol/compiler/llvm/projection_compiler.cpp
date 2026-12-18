#include "duckdb/selfevol/compiler/compiled_projection.hpp"
#include "duckdb/selfevol/runtime/bigint_input.hpp"
#include "duckdb/common/vector_size.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "llvm_module.hpp"

namespace duckdb {
namespace selfevol {
namespace {
using namespace llvm_backend;
using ProductEntry = void (*)(const int64_t *, const double *, const validity_t *, uint32_t, double *);

struct ProductEmitter : IRModule {
	ProductEmitter() : IRModule("projection") {
	}
	void Emit(bool nullable) {
		auto wide = LLVMInt64TypeInContext(context);
		auto real = LLVMDoubleTypeInContext(context);
		LLVMTypeRef args[] = {ptr, ptr, ptr, word, ptr};
		auto fn = LLVMAddFunction(ir, nullable ? "product_masked" : "product",
		                          LLVMFunctionType(LLVMVoidTypeInContext(context), args, 5, false));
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
		auto left = LLVMBuildLoad2(b, wide, Index(wide, LLVMGetParam(fn, 0), row), "");
		auto right = LLVMBuildLoad2(b, real, Index(real, LLVMGetParam(fn, 1), row), "");
		auto value = LLVMBuildFMul(b, LLVMBuildSIToFP(b, left, real, ""), right, "");
		LLVMBuildStore(b, value, Index(real, LLVMGetParam(fn, 4), row));
		LLVMBuildBr(b, step);
		LLVMPositionBuilderAtEnd(b, step);
		auto next = LLVMBuildAdd(b, row, Word(1), "");
		LLVMAddIncoming(row, &next, &step, 1);
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, next, n, ""), loop, done);
		LLVMPositionBuilderAtEnd(b, done);
		LLVMBuildRetVoid(b);
	}
};

class ProductKernel final : public ProjectionKernel, private JitOwner {
public:
	explicit ProductKernel(Program program) : graph(std::move(program)) {
		ProductEmitter emitter;
		emitter.Emit(false);
		emitter.Emit(true);
		emitter.Install(jit);
		for (unsigned i = 0; i < 2; i++) {
			LLVMOrcExecutorAddress address = 0;
			CheckLLVM(LLVMOrcLLJITLookup(jit, &address, i ? "product_masked" : "product"));
			entries[i] = reinterpret_cast<ProductEntry>(address);
		}
	}
	const Program &Graph() const override {
		return graph;
	}
	bool TryProject(const DataChunk &input, const vector<idx_t> &slots, Vector &result) const override {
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
		auto &mask = FlatVector::ValidityMutable(result);
		mask.Copy(left->validity ? lm : rm, n);
		if (left->validity && rm.GetData()) {
			mask.Combine(rm, n);
		}
		entries[mask.GetData() != nullptr](left->data, right, mask.GetData(), static_cast<uint32_t>(n), data);
		FlatVector::SetSize(result, n);
		return true;
	}

private:
	Program graph;
	ProductEntry entries[2] = {};
};
} // namespace

shared_ptr<const ProjectionKernel> CompileProjection(Program program) {
	if (!program.Matches(ProjectionExperiment::Product())) {
		throw InvalidInputException("Unsupported LLVM projection");
	}
	return make_shared_ptr<ProductKernel>(std::move(program));
}
} // namespace selfevol
} // namespace duckdb
