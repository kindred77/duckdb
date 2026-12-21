#pragma once
#include "llvm_module.hpp"
#include "predicate.hpp"
#include "duckdb/selfevol/program/program.hpp"
#include <array>
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/common/types/timestamp.hpp"

namespace duckdb {
namespace selfevol {
namespace llvm_backend {

// No runtime pointers, literal values or host column numbers cross the worker boundary.
struct RegionRequest {
	using Kind = SuboperatorType;
	struct Node {
		Kind kind;
		ExpressionType op;
		uint8_t args[3];
		uint8_t width;
		uint8_t bytes = 8;
		uint8_t double_compare = 0;
		uint8_t label = 0;
	};
	uint8_t count;
	uint8_t inputs;
	uint8_t outputs;
	uint8_t selection = 0;
	uint8_t small_direct = 0;
	Node nodes[Program::MAX_TERMS * 3 + 1];
	uint8_t roots[Program::MAX_OUTPUTS];
};

struct RegionEmitter : IRModule {
	using Request = RegionRequest;
	using Kind = SuboperatorType;
	static constexpr const char *FORMAT = "scalar-region-v28";
	static bool ValidRequest(const Request &r);
	struct Lane {
		LLVMValueRef value, valid;
	};
	LLVMTypeRef wide = LLVMInt64TypeInContext(context);
	LLVMTypeRef bit = LLVMInt1TypeInContext(context);
	bool direct = false;
	bool all_valid = false;
	static bool CheckedComparison(const Request &r);
	LLVMValueRef fn, row, n;
	static bool Direct(const Request &r);
	LLVMValueRef Pointer(LLVMValueRef array, idx_t slot) {
		return LLVMBuildLoad2(b, ptr, Index(ptr, array, Word(slot)), "");
	}

	LLVMBasicBlockRef fail;
	LLVMValueRef Number(int64_t value) {
		return LLVMConstInt(wide, static_cast<uint64_t>(value), false);
	}
	LLVMBasicBlockRef Block(const char *name) {
		return LLVMAppendBasicBlockInContext(context, fn, name);
	}
	LLVMValueRef Offset(idx_t slot) {
		auto pos = LLVMBuildAdd(b, LLVMBuildMul(b, n, Word(slot), ""), row, "");
		return LLVMBuildShl(b, pos, Word(1), "");
	}
	LLVMValueRef Truth(Lane a) {
		return LLVMBuildAnd(b, a.valid, LLVMBuildICmp(b, LLVMIntNE, a.value, Number(0), ""), "");
	}
	void Guard(LLVMValueRef valid, LLVMValueRef bad);
	std::array<Lane, Program::MAX_TERMS * 3 + 1> cache {};
	Lane Emit(const Request &r, uint8_t id);
	Lane Compute(const Request &r, uint8_t id);
	static bool Narrow(const Request &r);
	// Validate all columns before committing any lane, including the final short vector.
	void NarrowLoop(const Request &r, bool simd, bool accumulate = false);
	LLVMValueRef OrderedKey(const RegionRequest::Node &node, LLVMValueRef bits) {
		// Signed keys put both zeros together and all NaNs above positive infinity.
		auto key = [&](LLVMValueRef bits) {
			if (!node.double_compare) {
				return bits;
			}
			auto magnitude = LLVMBuildAnd(b, bits, Number(INT64_MAX), "");
			auto nan = LLVMBuildICmp(b, LLVMIntUGT, magnitude, Number(0x7ff0000000000000LL), "");
			auto zero = LLVMBuildICmp(b, LLVMIntEQ, magnitude, Number(0), "");
			auto flip = LLVMBuildLShr(b, LLVMBuildAShr(b, bits, Number(63), ""), Number(1), "");
			auto ordered = LLVMBuildXor(b, bits, flip, "");
			return LLVMBuildSelect(b, nan, Number(INT64_MAX), LLVMBuildSelect(b, zero, Number(0), ordered, ""), "");
		};
		return key(bits);
	}
	static bool CanChain(const Request &r);
	// Probe the native open-addressed directory. Each hit owns the full chain for one equality key.
	void DirectProbe(bool dict, bool bitmap = false);
	void JoinHeads(bool text, bool narrow = false);
	void Chain(const Request &r);
	static bool Residual(const Request &r);
	static bool StringCase(const Request &r);
	// Compile CASE WHEN match THEN string ELSE NULL into payload IDs or a fresh validity mask.
	void StringSelection();
	explicit RegionEmitter(const Request &r);
	static bool CanPack(const Request &r);

	// Compress only matching lane numbers. Partial vectors keep the scalar path.
	void PackedSelection(const Request &r);

	void Build(const Request &r, bool fast, bool mapped = false, bool residual = false);
};

} // namespace llvm_backend
} // namespace selfevol
} // namespace duckdb
