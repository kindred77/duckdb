#pragma once

#include "llvm_module.hpp"
#include "duckdb/selfevol/runtime/aggregate_experiment.hpp"

namespace duckdb {
namespace selfevol {
namespace llvm_backend {
struct AggregateEmitter : IRModule {
	using Request = BigIntReduction;
	static constexpr const char *FORMAT = "bigint-reduction-v3";
	static bool ValidRequest(Request op) {
		return op == Request::SUM || op == Request::MIN || op == Request::MAX || op == Request::COUNT;
	}
	explicit AggregateEmitter(Request op) : IRModule("aggregate") {
		auto wide = LLVMInt64TypeInContext(context);
		auto huge = LLVMInt128TypeInContext(context);
		LLVMTypeRef args[] = {ptr, ptr, word, ptr, ptr};
		auto fn = LLVMAddFunction(ir, "aggregate_batch", LLVMFunctionType(word, args, 5, false));
		auto block = [&](const char *name) {
			return LLVMAppendBasicBlockInContext(context, fn, name);
		};
		auto entry = block("entry"), loop = block("loop"), mask = block("mask"), add = block("add");
		auto step = block("step"), done = block("done");
		LLVMPositionBuilderAtEnd(b, entry);
		auto indices = LLVMGetParam(fn, 4);
		auto indexed = block("indexed"), read = block("read");

		auto bits = LLVMGetParam(fn, 1);
		auto valid = LLVMBuildIsNull(b, bits, "");
		LLVMBuildBr(b, loop);
		LLVMPositionBuilderAtEnd(b, loop);
		auto row = LLVMBuildPhi(b, word, "row");
		auto acc = LLVMBuildPhi(b, huge, "acc");
		auto seen = LLVMBuildPhi(b, word, "seen");
		auto no = Word(0);
		LLVMAddIncoming(seen, &no, &entry, 1);
		auto zero = Word(0), init = LLVMConstNull(huge);
		LLVMAddIncoming(row, &zero, &entry, 1);
		LLVMAddIncoming(acc, &init, &entry, 1);
		LLVMBuildCondBr(b, LLVMBuildIsNull(b, indices, ""), read, indexed);
		LLVMPositionBuilderAtEnd(b, indexed);
		auto physical = LLVMBuildLoad2(b, word, Index(word, indices, row), "");
		LLVMBuildBr(b, read);
		LLVMPositionBuilderAtEnd(b, read);
		auto index = LLVMBuildPhi(b, word, "index");
		LLVMAddIncoming(index, &row, &loop, 1);
		LLVMAddIncoming(index, &physical, &indexed, 1);
		LLVMBuildCondBr(b, valid, add, mask);
		LLVMPositionBuilderAtEnd(b, mask);
		auto offset = LLVMBuildLShr(b, index, Word(6), "");
		auto flags = LLVMBuildLoad2(b, wide, Index(wide, bits, offset), "");
		auto shift = LLVMBuildZExt(b, LLVMBuildAnd(b, index, Word(63), ""), wide, "");
		auto bit = LLVMBuildLShr(b, flags, shift, "");
		LLVMBuildCondBr(b, LLVMBuildTrunc(b, bit, LLVMInt1TypeInContext(context), ""), add, step);
		LLVMPositionBuilderAtEnd(b, add);
		LLVMValueRef updated;
		if (op == Request::COUNT) {
			updated = LLVMBuildAdd(b, acc, LLVMConstInt(huge, 1, false), "");
		} else {
			auto input = LLVMBuildLoad2(b, wide, Index(wide, LLVMGetParam(fn, 0), index), "");
			auto value = LLVMBuildSExt(b, input, huge, "");
			if (op == Request::SUM) {
				updated = LLVMBuildAdd(b, acc, value, "");
			} else {
				auto better = LLVMBuildICmp(b, op == Request::MIN ? LLVMIntSLT : LLVMIntSGT, value, acc, "");
				updated = LLVMBuildSelect(b, LLVMBuildOr(b, LLVMBuildICmp(b, LLVMIntEQ, seen, no, ""), better, ""),
				                          value, acc, "");
			}
		}
		auto incremented = LLVMBuildAdd(b, seen, Word(1), "");
		LLVMBuildBr(b, step);
		LLVMPositionBuilderAtEnd(b, step);
		auto total = LLVMBuildPhi(b, huge, "total");
		auto any = LLVMBuildPhi(b, word, "any");
		LLVMAddIncoming(any, &seen, &mask, 1);
		LLVMAddIncoming(any, &incremented, &add, 1);
		LLVMAddIncoming(seen, &any, &step, 1);
		LLVMAddIncoming(total, &acc, &mask, 1);
		LLVMAddIncoming(total, &updated, &add, 1);
		auto next = LLVMBuildAdd(b, row, Word(1), "");
		LLVMAddIncoming(row, &next, &step, 1);
		LLVMAddIncoming(acc, &total, &step, 1);
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, next, LLVMGetParam(fn, 2), ""), done, loop);
		LLVMPositionBuilderAtEnd(b, done);
		auto partial = LLVMBuildTrunc(b, total, wide, "");
		LLVMBuildStore(b, partial, LLVMGetParam(fn, 3));
		auto fits = LLVMBuildICmp(b, LLVMIntEQ, total, LLVMBuildSExt(b, partial, huge, ""), "");
		// Non-count reductions return the valid cardinality. Zero refuses an all-NULL partial.
		LLVMBuildRet(b, LLVMBuildSelect(b, fits, op == Request::COUNT ? Word(1) : any, zero, ""));
	}
};

} // namespace llvm_backend
} // namespace selfevol
} // namespace duckdb
