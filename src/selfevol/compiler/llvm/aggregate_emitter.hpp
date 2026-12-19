#pragma once

#include "llvm_module.hpp"

namespace duckdb {
namespace selfevol {
namespace llvm_backend {
struct SumEmitter : IRModule {
	using Request = uint8_t;
	static constexpr const char *FORMAT = "bigint-sum-v1";
	static bool ValidRequest(Request reserved) {
		return reserved == 0;
	}
	explicit SumEmitter(Request) : IRModule("sum") {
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

} // namespace llvm_backend
} // namespace selfevol
} // namespace duckdb
