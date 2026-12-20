#pragma once
#include "llvm_module.hpp"

namespace duckdb {
namespace selfevol {
namespace llvm_backend {
// Compare complete blocks, overlapping the last one for nonmultiples of 64.
struct ByteEqualityEmitter : IRModule {
	using Request = uint32_t;
	static constexpr const char *FORMAT = "scan-byte-equality-v1";
	static bool ValidRequest(Request width) {
		return width == 64;
	}
	explicit ByteEqualityEmitter(Request width) : IRModule("scan_guard") {
		LLVMTypeRef args[] = {ptr, ptr, word};
		auto f = LLVMAddFunction(ir, "scan_equal", LLVMFunctionType(word, args, 3, false));
		auto start = LLVMAppendBasicBlockInContext(context, f, "start");
		auto loop = LLVMAppendBasicBlockInContext(context, f, "compare");
		auto advance = LLVMAppendBasicBlockInContext(context, f, "advance");
		auto equal = LLVMAppendBasicBlockInContext(context, f, "equal");
		auto different = LLVMAppendBasicBlockInContext(context, f, "different");
		LLVMPositionBuilderAtEnd(b, start);
		auto size = LLVMGetParam(f, 2);
		auto last = LLVMBuildSub(b, size, Word(width), "");
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntUGE, size, Word(width), ""), loop, different);
		LLVMPositionBuilderAtEnd(b, loop);
		auto offset = LLVMBuildPhi(b, word, "offset");
		auto zero = Word(0);
		LLVMAddIncoming(offset, &zero, &start, 1);
		auto byte = LLVMInt8TypeInContext(context);
		auto lanes = LLVMVectorType(LLVMInt64TypeInContext(context), width / 8);
		auto load = [&](uint32_t arg) {
			auto data = LLVMBuildLoad2(b, lanes, Index(byte, LLVMGetParam(f, arg), offset), "");
			LLVMSetAlignment(data, 1);
			return data;
		};
		auto mismatch = LLVMBuildICmp(b, LLVMIntNE, load(0), load(1), "");
		auto mask = LLVMBuildBitCast(b, mismatch, byte, "");
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, mask, LLVMConstNull(byte), ""), advance, different);
		LLVMPositionBuilderAtEnd(b, advance);
		auto next = LLVMBuildAdd(b, offset, Word(width), "");
		auto bounded = LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntULT, next, last, ""), next, last, "");
		LLVMAddIncoming(offset, &bounded, &advance, 1);
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, offset, last, ""), equal, loop);
		LLVMPositionBuilderAtEnd(b, equal);
		LLVMBuildRet(b, Word(1));
		LLVMPositionBuilderAtEnd(b, different);
		LLVMBuildRet(b, zero);
	}
};
} // namespace llvm_backend
} // namespace selfevol
} // namespace duckdb
