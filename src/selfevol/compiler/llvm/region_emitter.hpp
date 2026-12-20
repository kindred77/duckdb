#pragma once
#include "filter_emitter.hpp"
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
	static constexpr const char *FORMAT = "scalar-region-v27";
	static bool ValidRequest(const Request &r) {
		if (r.small_direct > 1 || (r.small_direct && (!CanChain(r) || r.nodes[0].bytes != 4)) || r.selection > 1 ||
		    (r.selection && r.outputs != 1)) {
			return false;
		}
		if (!r.count || r.count > sizeof(r.nodes) / sizeof(r.nodes[0]) || !r.inputs || r.inputs > Program::MAX_INPUTS ||
		    !r.outputs || r.outputs > Program::MAX_OUTPUTS) {
			return false;
		}
		// CASE is expanded into branches. Bound expansion even for a shared DAG.
		idx_t cost[Program::MAX_TERMS * 3 + 1] = {};
		for (idx_t i = 0; i < r.count; i++) {
			auto &node = r.nodes[i];
			if (node.double_compare && (node.double_compare != 1 || node.kind != Kind::COMPARE)) {
				return false;
			}
			if (!node.bytes && node.kind != Kind::LOAD_COLUMN && node.kind != Kind::LOAD_CONSTANT &&
			    node.kind != Kind::DECOMPRESS_TEXT && node.kind != Kind::CASE_WHEN) {
				return false;
			}
			if (node.bytes && node.bytes != 1 && node.bytes != 2 && node.bytes != 4 && node.bytes != 8 &&
			    node.bytes != 16) {
				return false;
			}
			if (node.label && (node.label != 1 || r.selection || node.bytes != 16 ||
			                   (node.kind != Kind::LOAD_CONSTANT && node.kind != Kind::CASE_WHEN))) {
				return false;
			}
			if (node.bytes == 16 && !node.label && node.kind != Kind::BIGINT_TO_HUGEINT &&
			    node.kind != Kind::CASE_WHEN && node.kind != Kind::LOAD_COLUMN && node.kind != Kind::LOAD_CONSTANT) {
				return false;
			}
			cost[i] = 1;
			idx_t arity = 0;
			switch (node.kind) {
			case Kind::LOAD_COLUMN:
			case Kind::LOAD_CONSTANT:
				if (node.args[0] >= r.inputs) {
					return false;
				}
				break;
			case Kind::COMPRESS_TEXT:
			case Kind::DECOMPRESS_TEXT:
				if (r.selection || node.args[0] >= i) {
					return false;
				}
				if (node.kind == Kind::COMPRESS_TEXT
				        ? (r.nodes[node.args[0]].bytes || (node.bytes != 4 && node.bytes != 8))
				        : (node.bytes || (r.nodes[node.args[0]].bytes != 4 && r.nodes[node.args[0]].bytes != 8))) {
					return false;
				}
				arity = 1;
				break;
			case Kind::COMPRESS_INTEGER:
			case Kind::DECOMPRESS_INTEGER:
				if (r.selection || node.args[0] >= i || node.args[1] >= i || r.nodes[node.args[1]].bytes != 8 ||
				    (node.kind == Kind::COMPRESS_INTEGER
				         ? (r.nodes[node.args[0]].bytes != 8 || (node.bytes != 1 && node.bytes != 2))
				         : (node.bytes != 8 ||
				            (r.nodes[node.args[0]].bytes != 1 && r.nodes[node.args[0]].bytes != 2)))) {
					return false;
				}
				arity = 2;
				break;
			case Kind::SCALE_DECIMAL:
				if (!node.width || node.width > 18 || node.args[2] > 2 || (node.args[2] != 1 && !node.args[1]) ||
				    node.args[1] > (node.args[2] == 2 ? 18 : node.width)) {
					return false;
				}
				arity = 1;
				break;
			case Kind::BOOLEAN_NOT:
			case Kind::FLOAT_TO_DOUBLE:
			case Kind::BIGINT_TO_HUGEINT:
			case Kind::HUGEINT_TO_BIGINT:
			case Kind::SIGNED_CAST:
			case Kind::TIMESTAMP_TO_DATE:
			case Kind::CHECKED_INT32_CAST:
			case Kind::WIDEN_DECIMAL:
			case Kind::INTEGER_TO_BIGINT:
			case Kind::BIGINT_TO_DOUBLE:
			case Kind::IS_NULL:
			case Kind::IS_NOT_NULL:
			case Kind::TEXT_BYTES:
			case Kind::INTEGER_SIGN:
			case Kind::DATE_YEAR:
			case Kind::DATE_MONTH:
			case Kind::DATE_DAY:
			case Kind::DAY_OF_WEEK:
			case Kind::DATE_TRUNC_MONTH:
			case Kind::DATE_TRUNC_QUARTER:
				arity = 1;
				break;
			case Kind::CASE_WHEN:
				arity = 3;
				break;
			case Kind::COMPARE:
				if (!Predicate(node.op)) {
					return false;
				}
				arity = 2;
				break;
			case Kind::CONJUNCTION:
				if (node.op != ExpressionType::CONJUNCTION_AND && node.op != ExpressionType::CONJUNCTION_OR) {
					return false;
				}
				arity = 2;
				break;
			case Kind::ADD_DECIMAL:
			case Kind::SUBTRACT_DECIMAL:
			case Kind::MULTIPLY_DECIMAL:
				if (!node.width || node.width > 18) {
					return false;
				}
				arity = 2;
				break;
			case Kind::TEXT_CONTAINS:
			case Kind::TEXT_EQUAL:
			case Kind::TEXT_PREFIX:
			case Kind::ADD_SIGNED:
			case Kind::SUBTRACT_SIGNED:
			case Kind::MULTIPLY_SIGNED:
			case Kind::DATE_DIFFERENCE:
			case Kind::MULTIPLY_DOUBLE:
			case Kind::ADD_DOUBLE:
			case Kind::SUBTRACT_DOUBLE:
			case Kind::DIVIDE_DOUBLE:
				arity = 2;
				break;
			default:
				return false;
			}
			for (idx_t j = 0; j < arity; j++) {
				if (node.args[j] >= i) {
					return false;
				}
				auto want_label = node.label && node.kind == Kind::CASE_WHEN && j > 0;
				if (bool(r.nodes[node.args[j]].label) != want_label) {
					return false;
				}
				cost[i] += cost[node.args[j]];
			}
			if ((node.kind == Kind::TEXT_CONTAINS || (node.kind == Kind::COMPARE && !r.nodes[node.args[0]].bytes)) &&
			    ((!r.selection && node.kind != Kind::TEXT_CONTAINS) ||
			     r.nodes[node.args[0]].kind != Kind::LOAD_COLUMN ||
			     r.nodes[node.args[1]].kind != Kind::LOAD_CONSTANT)) {
				return false;
			}
			if (cost[i] > 256) {
				return false;
			}
		}
		idx_t total = 0;
		for (idx_t i = 0; i < r.outputs; i++) {
			if (r.roots[i] >= r.count) {
				return false;
			}
			total += cost[r.roots[i]];
		}
		return total <= 256;
	}
	struct Lane {
		LLVMValueRef value, valid;
	};
	LLVMTypeRef wide = LLVMInt64TypeInContext(context);
	LLVMTypeRef bit = LLVMInt1TypeInContext(context);
	bool direct = false;
	bool all_valid = false;
	static bool CheckedComparison(const Request &r) {
		if (r.selection || r.outputs != 1 || r.nodes[r.roots[0]].kind != Kind::COMPARE) {
			return false;
		}
		bool product = false;
		for (idx_t i = 0; i < r.count; i++) {
			auto &node = r.nodes[i];
			switch (node.kind) {
			case Kind::LOAD_COLUMN:
			case Kind::LOAD_CONSTANT:
				if (node.bytes != 8 && node.bytes != 16) {
					return false;
				}
				break;
			case Kind::BIGINT_TO_HUGEINT:
			case Kind::HUGEINT_TO_BIGINT:
			case Kind::COMPARE:
				break;
			case Kind::MULTIPLY_SIGNED:
				product = true;
				break;
			default:
				return false;
			}
		}
		return product;
	}
	LLVMValueRef fn, row, n;
	static bool Direct(const Request &r) {
		for (idx_t i = 0; i < r.count; i++) {
			if (!r.nodes[i].bytes ||
			    (r.nodes[i].bytes == 16 && !r.nodes[i].label && r.nodes[i].kind != Kind::BIGINT_TO_HUGEINT)) {
				return false;
			}
			switch (r.nodes[i].kind) {
			case Kind::COMPRESS_INTEGER:
			case Kind::DECOMPRESS_INTEGER:
			case Kind::COMPRESS_TEXT:
			case Kind::DECOMPRESS_TEXT:
			case Kind::TEXT_CONTAINS:
			case Kind::TEXT_EQUAL:
			case Kind::TEXT_PREFIX:
			case Kind::ADD_SIGNED:
			case Kind::SUBTRACT_SIGNED:
			case Kind::MULTIPLY_SIGNED:
			case Kind::SCALE_DECIMAL:
			case Kind::HUGEINT_TO_BIGINT:
			case Kind::SIGNED_CAST:
			case Kind::CHECKED_INT32_CAST:
			case Kind::DIVIDE_DOUBLE:
			case Kind::ADD_DECIMAL:
			case Kind::SUBTRACT_DECIMAL:
			case Kind::MULTIPLY_DECIMAL:
			case Kind::TEXT_BYTES:
			case Kind::INTEGER_SIGN:
			case Kind::DATE_YEAR:
			case Kind::DATE_MONTH:
			case Kind::DATE_DAY:
			case Kind::DAY_OF_WEEK:
			case Kind::DATE_TRUNC_MONTH:
			case Kind::DATE_TRUNC_QUARTER:
				return false;
			default:
				break;
			}
		}
		return true;
	}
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
	void Guard(LLVMValueRef valid, LLVMValueRef bad) {
		auto next = Block("safe");
		LLVMBuildCondBr(b, LLVMBuildAnd(b, valid, bad, ""), fail, next);
		LLVMPositionBuilderAtEnd(b, next);
	}
	std::array<Lane, Program::MAX_TERMS * 3 + 1> cache {};
	Lane Emit(const Request &r, uint8_t id) {
		if (!cache[id].value) {
			cache[id] = Compute(r, id);
		}
		return cache[id];
	}
	Lane Compute(const Request &r, uint8_t id) {
		auto &node = r.nodes[id];
		auto kind = node.kind;
		auto yes = LLVMConstInt(bit, 1, false);
		if (kind == Kind::LOAD_COLUMN || kind == Kind::LOAD_CONSTANT) {
			auto base = LLVMGetParam(fn, 0);
			auto slot = 3 * node.args[0];
			auto data = Pointer(base, slot);
			if (node.label) {
				auto key = LLVMBuildLoad2(b, LLVMIntTypeInContext(context, 128), data, "");
				LLVMSetAlignment(key, 8);
				return {key, yes};
			}
			if (!node.bytes && r.selection) {
				auto byte = LLVMInt8TypeInContext(context);
				auto value = LLVMBuildLoad2(b, byte, Index(byte, data, row), "");
				return {Number(0), LLVMBuildICmp(b, LLVMIntNE, value, LLVMConstInt(byte, 254, false), "")};
			}
			auto id = kind == Kind::LOAD_CONSTANT ? Word(0)
			          : direct                    ? row
			                   : LLVMBuildLoad2(b, word, Index(word, Pointer(base, slot + 1), row), "");
			if (!node.bytes) {
				auto packed = LLVMBuildLoad2(b, wide, Index(wide, data, id), "");
				return {packed, LLVMBuildICmp(b, LLVMIntNE, packed, Number(-1), "")};
			}
			// HUGEINT stores the low word first. Check sign extension before publishing any output.
			static_assert(sizeof(hugeint_t) == 16 && offsetof(hugeint_t, upper) == 8, "Invalid HUGEINT layout");
			auto type = LLVMIntTypeInContext(context, node.bytes == 16 ? 64 : node.bytes * 8);
			auto offset = node.bytes == 16 ? LLVMBuildShl(b, LLVMBuildZExt(b, id, wide, ""), Number(1), "") : id;
			auto raw = LLVMBuildLoad2(b, type, Index(type, data, offset), "");
			auto value = node.bytes >= 8 ? raw : LLVMBuildSExt(b, raw, wide, "");
			if (direct) {
				return {value, yes};
			}
			if (all_valid) {
				if (node.bytes == 16) {
					auto upper = LLVMBuildLoad2(b, wide, Index(wide, data, LLVMBuildAdd(b, offset, Number(1), "")), "");
					Guard(yes, LLVMBuildICmp(b, LLVMIntNE, upper, LLVMBuildAShr(b, raw, Number(63), ""), ""));
				}
				return {value, yes};
			}
			auto mask = Pointer(base, slot + 2);
			auto absent = LLVMBuildIsNull(b, mask, "");
			auto index = LLVMBuildSelect(b, absent, Word(0), id, "");
			auto safe = LLVMBuildSelect(b, absent, LLVMGetParam(fn, 5), mask, "");
			auto bits = LLVMBuildLoad2(b, wide, Index(wide, safe, LLVMBuildLShr(b, index, Word(6), "")), "");
			auto shift = LLVMBuildZExt(b, LLVMBuildAnd(b, index, Word(63), ""), wide, "");
			auto valid = LLVMBuildTrunc(b, LLVMBuildLShr(b, bits, shift, ""), bit, "");
			if (node.bytes == 16) {
				auto upper = LLVMBuildLoad2(b, wide, Index(wide, data, LLVMBuildAdd(b, offset, Number(1), "")), "");
				Guard(valid, LLVMBuildICmp(b, LLVMIntNE, upper, LLVMBuildAShr(b, raw, Number(63), ""), ""));
			}
			return {LLVMBuildSelect(b, valid, value, Number(0), ""), valid};
		}
		if (kind == Kind::TEXT_CONTAINS || (kind == Kind::COMPARE && !r.nodes[node.args[0]].bytes)) {
			auto slot = r.nodes[node.args[1]].args[0];
			auto mask = Pointer(LLVMGetParam(fn, 0), 3 * slot);
			auto byte = LLVMInt8TypeInContext(context);
			auto value = LLVMBuildLoad2(b, byte, Index(byte, mask, row), "");
			auto match = LLVMBuildICmp(b, kind == Kind::TEXT_CONTAINS ? LLVMIntSGT : Predicate(node.op), value,
			                           LLVMConstNull(byte), "");
			return {LLVMBuildZExt(b, match, wide, ""),
			        LLVMBuildICmp(b, LLVMIntNE, value, LLVMConstInt(byte, 254, false), "")};
		}
		auto a = Emit(r, node.args[0]);
		if (kind == Kind::TEXT_BYTES) {
			auto len = LLVMBuildAnd(b, a.value, Number(255), "");
			Guard(a.valid, LLVMBuildICmp(b, LLVMIntUGT, len, Number(7), ""));
			return {len, a.valid};
		}
		if (kind == Kind::INTEGER_SIGN) {
			auto pos = LLVMBuildICmp(b, LLVMIntSGT, a.value, Number(0), "");
			auto neg = LLVMBuildICmp(b, LLVMIntSLT, a.value, Number(0), "");
			return {LLVMBuildSub(b, LLVMBuildZExt(b, pos, wide, ""), LLVMBuildZExt(b, neg, wide, ""), ""), a.valid};
		}
		if (kind == Kind::COMPRESS_TEXT || kind == Kind::DECOMPRESS_TEXT) {
			// The region packs length first and bytes in ascending order. Host keys sort the bytes most significant
			// first.
			auto width = kind == Kind::COMPRESS_TEXT ? node.bytes : r.nodes[node.args[0]].bytes;
			auto length = LLVMBuildAnd(b, a.value, Number(255), "");
			Guard(a.valid, LLVMBuildICmp(b, LLVMIntUGE, length, Number(width), ""));
			auto packed = length;
			for (idx_t i = 1; i < width; i++) {
				auto byte = LLVMBuildAnd(b, LLVMBuildLShr(b, a.value, Number(8 * i), ""), Number(255), "");
				packed = LLVMBuildOr(b, packed, LLVMBuildShl(b, byte, Number(8 * (width - i)), ""), "");
			}
			return {packed, a.valid};
		}
		if (kind == Kind::CASE_WHEN) {
			auto left = Block("then"), right = Block("else"), join = Block("merge");
			LLVMBuildCondBr(b, Truth(a), left, right);
			LLVMPositionBuilderAtEnd(b, left);
			auto dominating = cache;
			auto x = Emit(r, node.args[1]);
			cache = dominating;
			left = LLVMGetInsertBlock(b);
			LLVMBuildBr(b, join);
			LLVMPositionBuilderAtEnd(b, right);
			auto y = Emit(r, node.args[2]);
			cache = dominating;
			right = LLVMGetInsertBlock(b);
			LLVMBuildBr(b, join);
			LLVMPositionBuilderAtEnd(b, join);
			Lane result {LLVMBuildPhi(b, LLVMTypeOf(x.value), ""), LLVMBuildPhi(b, bit, "")};
			LLVMAddIncoming(result.value, &x.value, &left, 1);
			LLVMAddIncoming(result.value, &y.value, &right, 1);
			LLVMAddIncoming(result.valid, &x.valid, &left, 1);
			LLVMAddIncoming(result.valid, &y.valid, &right, 1);
			return result;
		}
		if (kind == Kind::IS_NULL || kind == Kind::IS_NOT_NULL) {
			auto v = kind == Kind::IS_NULL ? LLVMBuildNot(b, a.valid, "") : a.valid;
			return {LLVMBuildZExt(b, v, wide, ""), yes};
		}
		if (kind == Kind::BOOLEAN_NOT) {
			return {LLVMBuildZExt(b, LLVMBuildNot(b, Truth(a), ""), wide, ""), a.valid};
		}
		if (kind == Kind::BIGINT_TO_HUGEINT || kind == Kind::HUGEINT_TO_BIGINT) {
			return a;
		}
		if (kind == Kind::SIGNED_CAST) {
			if (node.bytes < 8) {
				auto small = LLVMBuildTrunc(b, a.value, LLVMIntTypeInContext(context, 8 * node.bytes), "");
				Guard(a.valid, LLVMBuildICmp(b, LLVMIntNE, a.value, LLVMBuildSExt(b, small, wide, ""), ""));
			}
			return a;
		}
		if (kind == Kind::FLOAT_TO_DOUBLE) {
			auto f = LLVMBuildBitCast(b, LLVMBuildTrunc(b, a.value, word, ""), LLVMFloatTypeInContext(context), "");
			return {LLVMBuildBitCast(b, LLVMBuildFPExt(b, f, LLVMDoubleTypeInContext(context), ""), wide, ""), a.valid};
		}
		if (kind == Kind::TIMESTAMP_TO_DATE) {
			auto unit = Number(Interval::MICROS_PER_DAY);
			auto days = LLVMBuildSDiv(b, a.value, unit, "");
			auto before = LLVMBuildICmp(b, LLVMIntSLT, LLVMBuildSRem(b, a.value, unit, ""), Number(0), "");
			days = LLVMBuildSub(b, days, LLVMBuildZExt(b, before, wide, ""), "");
			auto pos = LLVMBuildICmp(b, LLVMIntEQ, a.value, Number(timestamp_t::infinity().value), "");
			auto neg = LLVMBuildICmp(b, LLVMIntEQ, a.value, Number(timestamp_t::ninfinity().value), "");
			days = LLVMBuildSelect(b, pos, Number(date_t::infinity().days), days, "");
			return {LLVMBuildSelect(b, neg, Number(date_t::ninfinity().days), days, ""), a.valid};
		}
		if (kind == Kind::SCALE_DECIMAL) {
			int64_t factor = 1, limit = 1;
			if (node.args[2] == 2) {
				// Preserve ties away from zero using the unscaled integer, including negative halves.
				for (idx_t i = 0; i < node.width; i++) {
					limit *= 10;
				}
				for (idx_t i = 0; i < node.args[1]; i++) {
					factor *= 10;
				}
				auto bias = LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntSLT, a.value, Number(0), ""),
				                            Number(-factor / 2), Number(factor / 2), "");
				auto rounded = LLVMBuildSDiv(b, LLVMBuildAdd(b, a.value, bias, ""), Number(factor), "");
				Guard(a.valid, LLVMBuildICmp(b, LLVMIntUGT, LLVMBuildAdd(b, rounded, Number(limit - 1), ""),
				                             Number(2 * (limit - 1)), ""));
				return {rounded, a.valid};
			}
			for (idx_t i = 0; i < node.width; i++) {
				if (i < node.args[1]) {
					factor *= 10;
				} else {
					limit *= 10;
				}
			}
			if (node.args[2]) {
				auto real = LLVMDoubleTypeInContext(context);
				limit *= factor;
				auto scaled = LLVMBuildFMul(b, LLVMBuildBitCast(b, a.value, real, ""), LLVMConstReal(real, factor), "");
				auto ok = LLVMBuildAnd(b, LLVMBuildFCmp(b, LLVMRealOGT, scaled, LLVMConstReal(real, -limit), ""),
				                       LLVMBuildFCmp(b, LLVMRealOLT, scaled, LLVMConstReal(real, limit), ""), "");
				Guard(a.valid, LLVMBuildNot(b, ok, ""));
				// Avoid poison on nonfinite and out-of-range input even in an inactive CASE arm.
				scaled = LLVMBuildSelect(b, ok, scaled, LLVMConstReal(real, 0), "");
				auto whole = LLVMBuildFPToSI(b, scaled, wide, "");
				auto frac = LLVMBuildFSub(b, scaled, LLVMBuildSIToFP(b, whole, real, ""), "");
				auto up = LLVMBuildFCmp(b, LLVMRealOGE, frac, LLVMConstReal(real, 0.5), "");
				auto down = LLVMBuildFCmp(b, LLVMRealOLE, frac, LLVMConstReal(real, -0.5), "");
				auto delta = LLVMBuildSub(b, LLVMBuildZExt(b, up, wide, ""), LLVMBuildZExt(b, down, wide, ""), "");
				auto rounded = LLVMBuildAdd(b, whole, delta, "");
				Guard(a.valid, LLVMBuildICmp(b, LLVMIntUGT, LLVMBuildAdd(b, rounded, Number(limit - 1), ""),
				                             Number(2 * (limit - 1)), ""));
				return {rounded, a.valid};
			}
			Guard(a.valid, LLVMBuildICmp(b, LLVMIntUGT, LLVMBuildAdd(b, a.value, Number(limit - 1), ""),
			                             Number(2 * (limit - 1)), ""));
			return {LLVMBuildMul(b, a.value, Number(factor), ""), a.valid};
		}
		if (kind == Kind::INTEGER_TO_BIGINT || kind == Kind::WIDEN_DECIMAL) {
			return a;
		}
		if (kind == Kind::CHECKED_INT32_CAST) {
			auto narrow = LLVMBuildTrunc(b, a.value, word, "");
			Guard(a.valid, LLVMBuildICmp(b, LLVMIntNE, a.value, LLVMBuildSExt(b, narrow, wide, ""), ""));
			return a;
		}
		auto real = LLVMDoubleTypeInContext(context);
		if (kind == Kind::BIGINT_TO_DOUBLE) {
			return {LLVMBuildBitCast(b, LLVMBuildSIToFP(b, a.value, real, ""), wide, ""), a.valid};
		}
		bool extract = kind == Kind::DATE_YEAR || kind == Kind::DATE_MONTH || kind == Kind::DATE_DAY;
		if (extract || kind == Kind::DAY_OF_WEEK || kind == Kind::DATE_TRUNC_MONTH ||
		    kind == Kind::DATE_TRUNC_QUARTER) {
			auto pos = LLVMBuildICmp(b, LLVMIntEQ, a.value, Number(date_t::infinity().days), "");
			auto neg = LLVMBuildICmp(b, LLVMIntEQ, a.value, Number(date_t::ninfinity().days), "");
			auto finite = LLVMBuildNot(b, LLVMBuildOr(b, pos, neg, ""), "");
			if (extract) {
				// March-based Gregorian eras. Shift by complete 400-year cycles to keep division unsigned.
				auto add = [&](LLVMValueRef x, LLVMValueRef y) {
					return LLVMBuildAdd(b, x, y, "");
				};
				auto sub = [&](LLVMValueRef x, LLVMValueRef y) {
					return LLVMBuildSub(b, x, y, "");
				};
				auto mul = [&](LLVMValueRef x, int64_t n) {
					return LLVMBuildMul(b, x, Number(n), "");
				};
				auto div = [&](LLVMValueRef x, int64_t n) {
					return LLVMBuildUDiv(b, x, Number(n), "");
				};
				constexpr int64_t cycle = Date::DAYS_PER_YEAR_INTERVAL;
				auto shifted = add(a.value, Number(719468 + cycle * 16000));
				auto era = div(shifted, cycle);
				auto day = sub(shifted, mul(era, cycle));
				auto year = div(sub(add(sub(day, div(day, 1460)), div(day, 36524)), div(day, 146096)), 365);
				auto doy = sub(day, sub(add(mul(year, 365), div(year, 4)), div(year, 100)));
				auto mp = div(add(mul(doy, 5), Number(2)), 153);
				auto winter = LLVMBuildICmp(b, LLVMIntUGE, mp, Number(10), "");
				LLVMValueRef result;
				if (kind == Kind::DATE_YEAR) {
					result = add(add(mul(sub(era, Number(16000)), 400), year), LLVMBuildZExt(b, winter, wide, ""));
				} else if (kind == Kind::DATE_MONTH) {
					result = add(mp, LLVMBuildSelect(b, winter, Number(-9), Number(3), ""));
				} else {
					result = sub(add(doy, Number(1)), div(add(mul(mp, 153), Number(2)), 5));
				}
				return {result, LLVMBuildAnd(b, finite, a.valid, "")};
			}
			if (kind == Kind::DAY_OF_WEEK) {
				auto shifted = LLVMBuildAdd(b, a.value, Number(4 + 7LL * 400000000), "");
				return {LLVMBuildURem(b, shifted, Number(7), ""), LLVMBuildAnd(b, finite, a.valid, "")};
			}
			constexpr int64_t cycle = Date::DAYS_PER_YEAR_INTERVAL;
			auto index = LLVMBuildURem(b, LLVMBuildAdd(b, a.value, Number(cycle * 16000), ""), Number(cycle), "");
			auto byte = LLVMInt8TypeInContext(context);
			auto calendar = LLVMGetParam(fn, kind == Kind::DATE_TRUNC_MONTH ? 3 : 4);
			auto delta = LLVMBuildLoad2(b, byte, Index(byte, calendar, index), "");
			auto day = LLVMBuildSub(b, a.value, LLVMBuildZExt(b, delta, wide, ""), "");
			constexpr int64_t limit = INT64_MAX / Interval::MICROS_PER_DAY;
			auto outside = LLVMBuildICmp(b, LLVMIntUGT, LLVMBuildAdd(b, day, Number(limit), ""), Number(2 * limit), "");
			Guard(LLVMBuildAnd(b, finite, a.valid, ""), outside);
			auto stamp = LLVMBuildMul(b, day, Number(Interval::MICROS_PER_DAY), "");
			stamp = LLVMBuildSelect(b, pos, Number(timestamp_t::infinity().value), stamp, "");
			return {LLVMBuildSelect(b, neg, Number(timestamp_t::ninfinity().value), stamp, ""), a.valid};
		}
		auto c = Emit(r, node.args[1]);
		auto valid = LLVMBuildAnd(b, a.valid, c.valid, "");
		if (kind == Kind::COMPRESS_INTEGER) {
			auto delta = LLVMBuildSub(b, a.value, c.value, "");
			auto under = LLVMBuildICmp(b, LLVMIntSLT, a.value, c.value, "");
			Guard(valid,
			      LLVMBuildOr(b, under, LLVMBuildICmp(b, LLVMIntUGT, delta, Number(node.bytes == 2 ? 65535 : 255), ""),
			                  ""));
			return {delta, valid};
		}
		if (kind == Kind::DECOMPRESS_INTEGER) {
			auto value = LLVMBuildAdd(
			    b, LLVMBuildAnd(b, a.value, Number(r.nodes[node.args[0]].bytes == 2 ? 65535 : 255), ""), c.value, "");
			Guard(valid, LLVMBuildICmp(b, LLVMIntSLT, value, c.value, ""));
			return {value, valid};
		}
		if (kind == Kind::TEXT_EQUAL || kind == Kind::TEXT_PREFIX) {
			auto equal = LLVMBuildICmp(b, LLVMIntEQ, a.value, c.value, "");
			if (kind == Kind::TEXT_PREFIX) {
				auto length = LLVMBuildAnd(b, c.value, Number(7), "");
				auto bytes = LLVMBuildMul(b, length, Number(8), "");
				auto mask = LLVMBuildSub(b, LLVMBuildShl(b, Number(1), bytes, ""), Number(1), "");
				auto diff = LLVMBuildLShr(b, LLVMBuildXor(b, a.value, c.value, ""), Number(8), "");
				auto matched = LLVMBuildICmp(b, LLVMIntEQ, LLVMBuildAnd(b, diff, mask, ""), Number(0), "");
				auto enough = LLVMBuildICmp(b, LLVMIntUGE, LLVMBuildAnd(b, a.value, Number(255), ""), length, "");
				equal = LLVMBuildAnd(b, matched, enough, "");
			}
			return {LLVMBuildZExt(b, equal, wide, ""), valid};
		}
		if (kind == Kind::DATE_DIFFERENCE) {
			return {LLVMBuildSub(b, a.value, c.value, ""), valid};
		}
		if (kind == Kind::COMPARE) {
			auto key = [&](LLVMValueRef bits) {
				return OrderedKey(node, bits);
			};
			return {LLVMBuildZExt(b, LLVMBuildICmp(b, Predicate(node.op), key(a.value), key(c.value), ""), wide, ""),
			        valid};
		}
		if (kind == Kind::CONJUNCTION) {
			auto disjunction = node.op == ExpressionType::CONJUNCTION_OR;
			auto decisive = [&](Lane x) {
				auto t = Truth(x);
				return disjunction ? t : LLVMBuildAnd(b, x.valid, LLVMBuildNot(b, t, ""), "");
			};
			auto known = LLVMBuildOr(b, valid, LLVMBuildOr(b, decisive(a), decisive(c), ""), "");
			auto v = node.op == ExpressionType::CONJUNCTION_AND ? LLVMBuildAnd(b, Truth(a), Truth(c), "")
			                                                    : LLVMBuildOr(b, Truth(a), Truth(c), "");
			return {LLVMBuildZExt(b, v, wide, ""), known};
		}
		if (kind == Kind::ADD_SIGNED || kind == Kind::SUBTRACT_SIGNED || kind == Kind::MULTIPLY_SIGNED) {
			auto huge = LLVMInt128TypeInContext(context);
			auto x = LLVMBuildSExt(b, a.value, huge, ""), y = LLVMBuildSExt(b, c.value, huge, "");
			auto z = kind == Kind::ADD_SIGNED        ? LLVMBuildAdd(b, x, y, "")
			         : kind == Kind::SUBTRACT_SIGNED ? LLVMBuildSub(b, x, y, "")
			                                         : LLVMBuildMul(b, x, y, "");
			auto small = LLVMBuildTrunc(b, z, LLVMIntTypeInContext(context, node.bytes * 8), "");
			Guard(valid, LLVMBuildICmp(b, LLVMIntNE, z, LLVMBuildSExt(b, small, huge, ""), ""));
			return {LLVMBuildTrunc(b, z, wide, ""), valid};
		}
		if (kind == Kind::ADD_DECIMAL || kind == Kind::SUBTRACT_DECIMAL || kind == Kind::MULTIPLY_DECIMAL) {
			auto huge = LLVMInt128TypeInContext(context);
			auto left = LLVMBuildSExt(b, a.value, huge, ""), right = LLVMBuildSExt(b, c.value, huge, "");
			auto value = kind == Kind::ADD_DECIMAL        ? LLVMBuildAdd(b, left, right, "")
			             : kind == Kind::SUBTRACT_DECIMAL ? LLVMBuildSub(b, left, right, "")
			                                              : LLVMBuildMul(b, left, right, "");
			uint64_t power = 1;
			for (uint8_t i = 0; i < node.width; i++) {
				power *= 10;
			}
			auto max = LLVMConstInt(huge, power - 1, false);
			Guard(valid, LLVMBuildICmp(b, LLVMIntUGT, LLVMBuildAdd(b, value, max, ""),
			                           LLVMConstInt(huge, 2 * (power - 1), false), ""));
			return {LLVMBuildTrunc(b, value, wide, ""), valid};
		}
		auto x = LLVMBuildBitCast(b, a.value, real, ""), y = LLVMBuildBitCast(b, c.value, real, "");
		LLVMValueRef value;
		switch (kind) {
		case Kind::ADD_DOUBLE:
			value = LLVMBuildFAdd(b, x, y, "");
			break;
		case Kind::SUBTRACT_DOUBLE:
			value = LLVMBuildFSub(b, x, y, "");
			break;
		case Kind::MULTIPLY_DOUBLE:
			value = LLVMBuildFMul(b, x, y, "");
			break;
		default:
			Guard(valid, LLVMBuildFCmp(b, LLVMRealOEQ, y, LLVMConstReal(real, 0), ""));
			value = LLVMBuildFDiv(b, x, LLVMBuildSelect(b, valid, y, LLVMConstReal(real, 1), ""), "");
			break;
		}
		return {LLVMBuildBitCast(b, value, wide, ""), valid};
	}
	static bool Narrow(const Request &r) {
		for (idx_t i = 0; i < r.outputs; i++) {
			auto &root = r.nodes[r.roots[i]];
			if ((root.kind != Kind::CHECKED_INT32_CAST && root.kind != Kind::HUGEINT_TO_BIGINT) ||
			    r.nodes[root.args[0]].kind != Kind::LOAD_COLUMN ||
			    r.nodes[root.args[0]].bytes != (root.kind == Kind::HUGEINT_TO_BIGINT ? 16 : 8)) {
				return false;
			}
		}
		return true;
	}
	// Validate all columns before committing any lane, including the final short vector.
	void NarrowLoop(const Request &r, bool simd, bool accumulate = false) {
		LLVMTypeRef args[] = {ptr, ptr, word, ptr, ptr, ptr};
		fn = LLVMAddFunction(ir,
		                     accumulate ? "project_indexed_masked"
		                     : simd     ? "project_masked"
		                                : "project_indexed",
		                     LLVMFunctionType(word, args, 6, false));
		auto start = Block("start"), invalid = Block("invalid");
		LLVMPositionBuilderAtEnd(b, invalid);
		LLVMBuildRet(b, Word(0));
		LLVMPositionBuilderAtEnd(b, start);
		n = LLVMGetParam(fn, 2);
		auto stride = Word(simd ? 4 : 1);
		auto last = LLVMBuildSub(b, n, stride, "");
		auto source = simd ? LLVMVectorType(wide, 4) : wide;
		auto target = simd ? LLVMVectorType(word, 4) : word;
		auto flags = simd ? LLVMVectorType(bit, 4) : bit;
		for (bool commit : {false, true}) {
			auto loop = Block("loop"), done = Block("done"), before = LLVMGetInsertBlock(b);
			LLVMBuildBr(b, loop);
			LLVMPositionBuilderAtEnd(b, loop);
			auto pos = LLVMBuildPhi(b, word, "position");
			LLVMValueRef pending = nullptr;
			if (accumulate && !commit) {
				pending = LLVMBuildPhi(b, flags, "pending");
				auto clear = LLVMConstNull(flags);
				LLVMAddIncoming(pending, &clear, &before, 1);
			}
			auto zero = Word(0);
			LLVMAddIncoming(pos, &zero, &before, 1);
			auto final = LLVMBuildICmp(b, LLVMIntUGE, pos, last, "");
			auto offset = LLVMBuildSelect(b, final, last, pos, "");
			auto bad = pending ? pending : LLVMConstNull(flags);
			for (idx_t i = 0; i < r.outputs; i++) {
				auto &load = r.nodes[r.nodes[r.roots[i]].args[0]];
				auto column = Pointer(LLVMGetParam(fn, 0), 3 * load.args[0]);
				if (load.bytes == 16) {
					// Verify sign extension of every upper word before either output is published.
					auto base = Index(wide, column, LLVMBuildShl(b, offset, Word(1), ""));
					auto pair = LLVMBuildLoad2(b, LLVMVectorType(wide, simd ? 8 : 2), base, "");
					LLVMSetAlignment(pair, 8);
					auto half = [&](uint32_t start) {
						if (!simd) {
							return LLVMBuildExtractElement(b, pair, Word(start), "");
						}
						LLVMValueRef indices[] = {Word(start), Word(start + 2), Word(start + 4), Word(start + 6)};
						return LLVMBuildShuffleVector(b, pair, pair, LLVMConstVector(indices, 4), "");
					};
					auto low = half(0);
					if (commit) {
						auto dest = Pointer(LLVMGetParam(fn, 1), i);
						LLVMSetAlignment(LLVMBuildStore(b, low, Index(wide, dest, offset)), 8);
					} else {
						auto sign =
						    LLVMBuildSExt(b, LLVMBuildICmp(b, LLVMIntSLT, low, LLVMConstNull(source), ""), source, "");
						bad = LLVMBuildOr(b, bad, LLVMBuildICmp(b, LLVMIntNE, half(1), sign, ""), "");
					}
					continue;
				}
				auto x = LLVMBuildLoad2(b, source, Index(wide, column, offset), "");
				LLVMSetAlignment(x, 8);
				auto y = LLVMBuildTrunc(b, x, target, "");
				if (commit) {
					auto dest = Pointer(LLVMGetParam(fn, 1), i);
					LLVMSetAlignment(LLVMBuildStore(b, y, Index(word, dest, offset)), 4);
				} else {
					bad = LLVMBuildOr(b, bad, LLVMBuildICmp(b, LLVMIntNE, x, LLVMBuildSExt(b, y, source, ""), ""), "");
				}
			}
			if (pending) {
				LLVMAddIncoming(pending, &bad, &loop, 1);
			} else if (!commit) {
				auto good = Block("good");
				auto check = bad;
				if (simd) {
					auto bits = LLVMIntTypeInContext(context, 4);
					check = LLVMBuildICmp(b, LLVMIntNE, LLVMBuildBitCast(b, bad, bits, ""), LLVMConstNull(bits), "");
				}
				LLVMBuildCondBr(b, check, invalid, good);
				LLVMPositionBuilderAtEnd(b, good);
			}
			auto next = LLVMBuildAdd(b, pos, stride, "");
			auto end = LLVMGetInsertBlock(b);
			LLVMAddIncoming(pos, &next, &end, 1);
			LLVMBuildCondBr(b, final, done, loop);
			LLVMPositionBuilderAtEnd(b, done);
			if (pending) {
				auto safe = Block("safe");
				LLVMBuildCondBr(b, bad, invalid, safe);
				LLVMPositionBuilderAtEnd(b, safe);
			}
		}
		LLVMBuildRet(b, Word(1));
	}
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
	static bool CanChain(const Request &r) {
		return r.selection && r.count == 3 && r.inputs == 2 && r.roots[0] == 2 &&
		       r.nodes[0].kind == Kind::LOAD_COLUMN && r.nodes[1].kind == Kind::LOAD_COLUMN &&
		       r.nodes[0].args[0] == 0 && r.nodes[1].args[0] == 1 && r.nodes[2].kind == Kind::COMPARE &&
		       r.nodes[2].args[0] == 0 && r.nodes[2].args[1] == 1 && (r.nodes[0].bytes == 4 || r.nodes[0].bytes == 8) &&
		       r.nodes[1].bytes == r.nodes[0].bytes;
	}
	// Probe the native open-addressed directory. Each hit owns the full chain for one equality key.
	void DirectProbe(bool dict, bool bitmap = false) {
		LLVMTypeRef args[] = {ptr, ptr, wide, wide, word, ptr, ptr, word};
		auto f = LLVMAddFunction(ir,
		                         bitmap ? "join_bitmap"
		                         : dict ? "join_direct_dict"
		                                : "join_direct",
		                         LLVMFunctionType(word, args, 8, false));
		auto start = LLVMAppendBasicBlockInContext(context, f, "start");
		auto rows = LLVMAppendBasicBlockInContext(context, f, "rows");
		auto done = LLVMAppendBasicBlockInContext(context, f, "done");
		LLVMPositionBuilderAtEnd(b, start);
		auto zero = Word(0);
		auto first_row = zero, first_count = zero;
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
		if (__builtin_cpu_supports("avx512f") &&
		    LLVMLookupIntrinsicID("llvm.x86.avx512.mask.compress", sizeof("llvm.x86.avx512.mask.compress") - 1)) {
			constexpr uint32_t lanes = 16;
			auto packed = LLVMAppendBasicBlockInContext(context, f, "packed");
			auto end = LLVMAppendBasicBlockInContext(context, f, "packed_end");
			auto scalar = LLVMAppendBasicBlockInContext(context, f, "tail_batch");
			auto n = LLVMGetParam(f, 4);
			auto prefix = LLVMBuildAnd(b, n, Word(~(lanes - 1)), "");
			auto aligned = LLVMBuildICmp(b, LLVMIntNE, prefix, zero, "");
			LLVMBuildCondBr(b, aligned, packed, scalar);
			LLVMPositionBuilderAtEnd(b, packed);
			auto base = LLVMBuildPhi(b, word, "base");
			auto used = LLVMBuildPhi(b, word, "used");
			LLVMAddIncoming(base, &zero, &start, 1);
			LLVMAddIncoming(used, &zero, &start, 1);
			auto ids = LLVMVectorType(word, lanes);
			auto values = LLVMVectorType(wide, lanes);
			auto splat = [&](LLVMValueRef v, LLVMTypeRef type) {
				auto empty = LLVMGetUndef(type);
				return LLVMBuildShuffleVector(b, LLVMBuildInsertElement(b, empty, v, zero, ""), empty,
				                              LLVMConstNull(ids), "");
			};
			auto input = LLVMBuildLoad2(b, ids, Index(word, LLVMGetParam(f, 0), base), "");
			LLVMSetAlignment(input, sizeof(int32_t));
			// Dictionary slots are one-based 32-bit positions in eight-byte entries.
			auto width = dict ? ids : values;
			auto offset = [&](unsigned arg) {
				auto value = LLVMGetParam(f, arg);
				return splat(dict ? LLVMBuildTrunc(b, value, word, "") : value, width);
			};
			auto delta = LLVMBuildSub(b, dict ? input : LLVMBuildSExt(b, input, values, ""), offset(2), "");
			LLVMValueRef seq[lanes];
			for (uint32_t j = 0; j < lanes; j++) {
				seq[j] = Word(j);
			}
			auto indices = LLVMBuildAdd(b, LLVMConstVector(seq, lanes), splat(base, ids), "");
			auto advance = packed;
			auto lookup = packed;
			LLVMBasicBlockRef linear = nullptr;
			LLVMValueRef full = nullptr;
			if (dict) {
				// A verified prefix can skip both the gather and selection compression.
				linear = LLVMAppendBasicBlockInContext(context, f, "linear");
				lookup = LLVMAppendBasicBlockInContext(context, f, "lookup");
				advance = LLVMAppendBasicBlockInContext(context, f, "advance");
				auto bound = splat(LLVMGetParam(f, 7), ids);
				auto mask = LLVMBuildICmp(b, LLVMIntUGE, delta, bound, "");
				auto bits = LLVMBuildBitCast(b, mask, LLVMIntTypeInContext(context, lanes), "");
				LLVMBuildCondBr(b, LLVMBuildIsNull(b, bits, ""), linear, lookup);
				LLVMPositionBuilderAtEnd(b, linear);
				LLVMSetAlignment(LLVMBuildStore(b, delta, Index(word, LLVMGetParam(f, 5), used)), sizeof(uint32_t));
				LLVMSetAlignment(LLVMBuildStore(b, indices, Index(word, LLVMGetParam(f, 6), used)), sizeof(uint32_t));
				full = LLVMBuildAdd(b, used, Word(lanes), "");
				LLVMBuildBr(b, advance);
				LLVMPositionBuilderAtEnd(b, lookup);
			}
			auto limit = offset(3);
			auto valid = LLVMBuildICmp(b, LLVMIntULT, delta, limit, "");
			auto offsets = LLVMBuildSelect(b, valid, delta, limit, "");
			if (bitmap) {
				offsets = LLVMBuildLShr(b, offsets, splat(Number(6), values), "");
			}
			auto addresses = LLVMBuildGEP2(b, wide, LLVMGetParam(f, 1), &offsets, 1, "");
			LLVMTypeRef types[] = {width, LLVMTypeOf(addresses)};
			constexpr char gather[] = "llvm.masked.gather";
			auto fn = LLVMGetIntrinsicDeclaration(ir, LLVMLookupIntrinsicID(gather, sizeof(gather) - 1), types, 2);
			LLVMValueRef args[] = {addresses, Word(8), LLVMConstAllOnes(LLVMTypeOf(valid)), LLVMConstNull(width)};
			auto pointers = LLVMBuildCall2(b, LLVMGlobalGetValueType(fn), fn, args, 4, "");
			if (bitmap) {
				auto bits = LLVMBuildAnd(b, delta, splat(Number(63), values), "");
				pointers = LLVMBuildAnd(b, LLVMBuildLShr(b, pointers, bits, ""), splat(Number(1), values), "");
				pointers = LLVMBuildSelect(b, valid, pointers, LLVMConstNull(values), "");
			}
			auto present = LLVMBuildICmp(b, LLVMIntNE, pointers, LLVMConstNull(width), "");
			auto compress = [&](LLVMValueRef seq, LLVMValueRef output) {
				constexpr char name[] = "llvm.x86.avx512.mask.compress";
				auto intrinsic =
				    LLVMGetIntrinsicDeclaration(ir, LLVMLookupIntrinsicID(name, sizeof(name) - 1), &ids, 1);
				LLVMValueRef args[] = {seq, LLVMConstNull(ids), present};
				auto result = LLVMBuildCall2(b, LLVMGlobalGetValueType(intrinsic), intrinsic, args, 3, "");
				LLVMSetAlignment(LLVMBuildStore(b, result, Index(word, output, used)), sizeof(uint32_t));
			};
			if (bitmap) {
				auto byte = LLVMInt8TypeInContext(context);
				auto flags = LLVMBuildZExt(b, present, LLVMVectorType(byte, lanes), "");
				LLVMSetAlignment(LLVMBuildStore(b, flags, Index(byte, LLVMGetParam(f, 5), base)), 1);
			} else if (dict) {
				auto positions = LLVMBuildSub(b, pointers, splat(Word(1), ids), "");
				compress(positions, LLVMGetParam(f, 5));
			} else {
				LLVMSetAlignment(LLVMBuildStore(b, pointers, Index(wide, LLVMGetParam(f, 5), base)), sizeof(uint64_t));
			}
			compress(indices, LLVMGetParam(f, 6));
			auto bits = LLVMIntTypeInContext(context, lanes);
			auto mask = LLVMBuildBitCast(b, present, bits, "");
			auto pop = LLVMGetIntrinsicDeclaration(ir, LLVMLookupIntrinsicID("llvm.ctpop", 10), &bits, 1);
			auto hits = LLVMBuildCall2(b, LLVMGlobalGetValueType(pop), pop, &mask, 1, "");
			auto total = LLVMBuildAdd(b, used, LLVMBuildZExt(b, hits, word, ""), "");
			if (dict) {
				LLVMBuildBr(b, advance);
				LLVMPositionBuilderAtEnd(b, advance);
				auto merged = LLVMBuildPhi(b, word, "selected");
				LLVMAddIncoming(merged, &full, &linear, 1);
				LLVMAddIncoming(merged, &total, &lookup, 1);
				total = merged;
			}
			auto next = LLVMBuildAdd(b, base, Word(lanes), "");
			LLVMAddIncoming(used, &total, &advance, 1);
			LLVMAddIncoming(base, &next, &advance, 1);
			LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, next, prefix, ""), packed, end);
			LLVMPositionBuilderAtEnd(b, end);
			auto complete = LLVMAppendBasicBlockInContext(context, f, "complete");
			LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, prefix, n, ""), complete, scalar);
			LLVMPositionBuilderAtEnd(b, complete);
			LLVMBuildRet(b, total);
			LLVMPositionBuilderAtEnd(b, scalar);
			first_row = LLVMBuildPhi(b, word, "first_row");
			first_count = LLVMBuildPhi(b, word, "first_count");
			LLVMAddIncoming(first_row, &zero, &start, 1);
			LLVMAddIncoming(first_count, &zero, &start, 1);
			LLVMAddIncoming(first_row, &prefix, &end, 1);
			LLVMAddIncoming(first_count, &total, &end, 1);
			start = scalar;
		}
#endif
		LLVMBuildBr(b, rows);
		LLVMPositionBuilderAtEnd(b, rows);
		auto row = LLVMBuildPhi(b, word, "row"), count = LLVMBuildPhi(b, word, "count");
		LLVMAddIncoming(row, &first_row, &start, 1);
		LLVMAddIncoming(count, &first_count, &start, 1);
		auto key = LLVMBuildLoad2(b, word, Index(word, LLVMGetParam(f, 0), row), "");
		auto index = LLVMBuildSub(b, LLVMBuildSExt(b, key, wide, ""), LLVMGetParam(f, 2), "");
		auto size = LLVMGetParam(f, 3);
		auto in_range = LLVMBuildICmp(b, LLVMIntULT, index, size, "");
		auto slot = LLVMBuildSelect(b, in_range, index, size, "");
		if (bitmap) {
			slot = LLVMBuildLShr(b, slot, Number(6), "");
		}
		auto pointer = LLVMBuildLoad2(b, wide, Index(wide, LLVMGetParam(f, 1), slot), "");
		if (bitmap) {
			pointer =
			    LLVMBuildAnd(b, LLVMBuildLShr(b, pointer, LLVMBuildAnd(b, index, Number(63), ""), ""), Number(1), "");
			pointer = LLVMBuildSelect(b, in_range, pointer, Number(0), "");
			auto byte = LLVMInt8TypeInContext(context);
			LLVMBuildStore(b, LLVMBuildTrunc(b, pointer, byte, ""), Index(byte, LLVMGetParam(f, 5), row));
		} else if (dict) {
			LLVMBuildStore(b, LLVMBuildTrunc(b, LLVMBuildSub(b, pointer, Number(1), ""), word, ""),
			               Index(word, LLVMGetParam(f, 5), count));
		} else {
			LLVMBuildStore(b, pointer, Index(wide, LLVMGetParam(f, 5), row));
		}
		LLVMBuildStore(b, row, Index(word, LLVMGetParam(f, 6), count));
		auto hit = LLVMBuildICmp(b, LLVMIntNE, pointer, Number(0), "");
		auto updated = LLVMBuildAdd(b, count, LLVMBuildZExt(b, hit, word, ""), "");
		auto next = LLVMBuildAdd(b, row, Word(1), "");
		LLVMAddIncoming(count, &updated, &rows, 1);
		LLVMAddIncoming(row, &next, &rows, 1);
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, next, LLVMGetParam(f, 4), ""), rows, done);
		LLVMPositionBuilderAtEnd(b, done);
		LLVMBuildRet(b, updated);
	}
	void JoinHeads(bool text, bool narrow = false) {
		auto byte = LLVMInt8TypeInContext(context);
		LLVMTypeRef args[] = {ptr, ptr, ptr, wide, wide, wide, wide, word, ptr, ptr, ptr, wide};
		auto fn = LLVMAddFunction(ir, text ? "join_text" : "join_number", LLVMFunctionType(word, args, 12, false));
		auto block = [&](const char *name) {
			return LLVMAppendBasicBlockInContext(context, fn, name);
		};
		auto start = block("start"), rows = block("rows"), probe = block("probe"), occupied = block("occupied");
		auto retry = block("retry"), hit = block("hit"), advance = block("advance"), done = block("done");
		auto zero = Word(0);
		auto load = [&](LLVMTypeRef type, LLVMValueRef addr) {
			auto value = LLVMBuildLoad2(b, type, addr, "");
			LLVMSetAlignment(value, 1);
			return value;
		};
		auto key = LLVMGetParam(fn, 0), directory = LLVMGetParam(fn, 2), mask = LLVMGetParam(fn, 3);
		LLVMPositionBuilderAtEnd(b, start);
		LLVMBuildBr(b, rows);
		LLVMPositionBuilderAtEnd(b, rows);
		auto row = LLVMBuildPhi(b, word, "row"), n = LLVMBuildPhi(b, word, "matches");
		LLVMAddIncoming(row, &zero, &start, 1);
		LLVMAddIncoming(n, &zero, &start, 1);
		auto hash = load(wide, Index(wide, LLVMGetParam(fn, 1), row));
		if (narrow) {
			// Overlap directory reads across independent probes without touching a tail beyond the vector.
			auto next = LLVMBuildAdd(b, row, Word(32), "");
			auto ahead = LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntULT, next, LLVMGetParam(fn, 7), ""), next, row, "");
			auto future = load(wide, Index(wide, LLVMGetParam(fn, 1), ahead));
			auto bucket = LLVMBuildLShr(b, future, LLVMGetParam(fn, 4), "");
			auto address = Index(wide, directory, LLVMBuildAnd(b, bucket, mask, ""));
			constexpr char name[] = "llvm.prefetch";
			auto pointer_type = ptr;
			auto intrinsic =
			    LLVMGetIntrinsicDeclaration(ir, LLVMLookupIntrinsicID(name, sizeof(name) - 1), &pointer_type, 1);
			LLVMValueRef inputs[] = {address, zero, Word(3), Word(1)};
			LLVMBuildCall2(b, LLVMGlobalGetValueType(intrinsic), intrinsic, inputs, 4, "");
		}
		auto initial = LLVMBuildLShr(b, hash, LLVMGetParam(fn, 4), "");
		auto lhs = Index(byte, key, LLVMBuildMul(b, row, Word(text ? 16 : narrow ? 4 : 8), ""));
		LLVMBuildBr(b, probe);
		LLVMPositionBuilderAtEnd(b, probe);
		auto slot = LLVMBuildPhi(b, wide, "slot");
		LLVMAddIncoming(slot, &initial, &rows, 1);
		auto entry = load(wide, Index(wide, directory, LLVMBuildAnd(b, slot, mask, "")));
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, entry, LLVMConstNull(wide), ""), advance, occupied);
		LLVMPositionBuilderAtEnd(b, occupied);
		if (narrow) {
			auto check = block("check_key");
			auto pointer_mask = LLVMGetParam(fn, 5);
			auto same = LLVMBuildICmp(b, LLVMIntEQ, LLVMBuildOr(b, entry, pointer_mask, ""),
			                          LLVMBuildOr(b, hash, pointer_mask, ""), "");
			LLVMBuildCondBr(b, same, check, retry);
			LLVMPositionBuilderAtEnd(b, check);
		}
		auto address = LLVMBuildIntToPtr(b, LLVMBuildAnd(b, entry, LLVMGetParam(fn, 5), ""), ptr, "");
		auto rhs = Index(byte, address, LLVMGetParam(fn, 6));
		if (!text) {
			auto type = narrow ? word : wide;
			LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, load(type, lhs), load(type, rhs), ""), hit, retry);
		} else {
			auto check_number = block("check_number"), compare_text = block("compare_text");
			auto extra = LLVMGetParam(fn, 10);
			LLVMBuildCondBr(b, LLVMBuildIsNull(b, extra, ""), compare_text, check_number);
			LLVMPositionBuilderAtEnd(b, check_number);
			auto akey = load(wide, Index(wide, extra, row));
			auto bkey = load(wide, Index(byte, address, LLVMGetParam(fn, 11)));
			LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, akey, bkey, ""), compare_text, retry);
			LLVMPositionBuilderAtEnd(b, compare_text);
			auto begin = block("begin"), scan = block("scan"), read = block("read"), step = block("step");
			auto len = load(word, lhs);
			LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, len, load(word, rhs), ""), begin, retry);
			LLVMPositionBuilderAtEnd(b, begin);
			auto small = LLVMBuildICmp(b, LLVMIntULE, len, Word(12), "");
			auto bytes = [&](LLVMValueRef str) {
				return LLVMBuildSelect(b, small, Index(byte, str, Word(4)), load(ptr, Index(byte, str, Word(8))), "");
			};
			auto a = bytes(lhs), c = bytes(rhs);
			LLVMBuildBr(b, scan);
			LLVMPositionBuilderAtEnd(b, scan);
			auto pos = LLVMBuildPhi(b, word, "position");
			LLVMAddIncoming(pos, &zero, &begin, 1);
			LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, pos, len, ""), hit, read);
			LLVMPositionBuilderAtEnd(b, read);
			auto equal =
			    LLVMBuildICmp(b, LLVMIntEQ, load(byte, Index(byte, a, pos)), load(byte, Index(byte, c, pos)), "");
			LLVMBuildCondBr(b, equal, step, retry);
			LLVMPositionBuilderAtEnd(b, step);
			auto inc = LLVMBuildAdd(b, pos, Word(1), "");
			LLVMAddIncoming(pos, &inc, &step, 1);
			LLVMBuildBr(b, scan);
		}
		LLVMPositionBuilderAtEnd(b, retry);
		auto later = LLVMBuildAdd(b, slot, LLVMConstInt(wide, 1, false), "");
		LLVMAddIncoming(slot, &later, &retry, 1);
		auto exhausted = block("exhausted");
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntUGT, LLVMBuildSub(b, later, initial, ""), mask, ""), exhausted,
		                probe);
		LLVMPositionBuilderAtEnd(b, exhausted);
		LLVMBuildRet(b, Word(UINT32_MAX));
		LLVMPositionBuilderAtEnd(b, hit);
		LLVMBuildStore(b, address, Index(ptr, LLVMGetParam(fn, 8), row));
		LLVMBuildStore(b, row, Index(word, LLVMGetParam(fn, 9), n));
		auto hits = LLVMBuildAdd(b, n, Word(1), "");
		LLVMBuildBr(b, advance);
		LLVMPositionBuilderAtEnd(b, advance);
		auto count = LLVMBuildPhi(b, word, "count");
		LLVMAddIncoming(count, &hits, &hit, 1);
		LLVMAddIncoming(count, &n, &probe, 1);
		auto next = LLVMBuildAdd(b, row, Word(1), "");
		LLVMAddIncoming(n, &count, &advance, 1);
		LLVMAddIncoming(row, &next, &advance, 1);
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, next, LLVMGetParam(fn, 7), ""), done, rows);
		LLVMPositionBuilderAtEnd(b, done);
		LLVMBuildRet(b, count);
	}
	void Chain(const Request &r) {
		DirectProbe(false);
		DirectProbe(true);
		if (r.small_direct) {
			return;
		}
		DirectProbe(false, true);
		JoinHeads(false, r.nodes[0].bytes == 4);
		JoinHeads(true);
		LLVMTypeRef args[] = {ptr, ptr, ptr, word, word, word, ptr, ptr, ptr};
		auto fn = LLVMAddFunction(ir, "chain_select", LLVMFunctionType(word, args, 9, false));
		auto start = LLVMAppendBasicBlockInContext(context, fn, "start"),
		     loop = LLVMAppendBasicBlockInContext(context, fn, "loop"),
		     end = LLVMAppendBasicBlockInContext(context, fn, "end");
		LLVMPositionBuilderAtEnd(b, start);
		auto zero = Word(0);
		auto byte = LLVMInt8TypeInContext(context);
		auto column = LLVMGetParam(fn, 5);
		auto byte_id = LLVMBuildLShr(b, column, Word(3), "");
		auto bit = LLVMBuildTrunc(b, LLVMBuildShl(b, Word(1), LLVMBuildAnd(b, column, Word(7), ""), ""), byte, "");
		LLVMBuildBr(b, loop);
		LLVMPositionBuilderAtEnd(b, loop);
		auto pos = LLVMBuildPhi(b, word, "pos"), n = LLVMBuildPhi(b, word, "selected");
		LLVMAddIncoming(pos, &zero, &start, 1);
		LLVMAddIncoming(n, &zero, &start, 1);
		auto row = LLVMBuildLoad2(b, word, Index(word, LLVMGetParam(fn, 2), pos), "");
		auto tuple = LLVMBuildLoad2(b, ptr, Index(ptr, LLVMGetParam(fn, 1), row), "");
		auto bits = LLVMBuildLoad2(b, byte, Index(byte, tuple, byte_id), "");
		auto valid = LLVMBuildICmp(b, LLVMIntNE, LLVMBuildAnd(b, bits, bit, ""), LLVMConstNull(byte), "");
		auto type = r.nodes[0].bytes == 4 ? word : wide;
		auto id = LLVMBuildLoad2(b, word, Index(word, LLVMGetParam(fn, 7), row), "");
		auto present = LLVMGetParam(fn, 8);
		auto safe = LLVMBuildSelect(b, LLVMBuildIsNull(b, present, ""), LLVMGetParam(fn, 1), present, "");
		auto index = LLVMBuildSelect(b, LLVMBuildIsNull(b, present, ""), zero, LLVMBuildLShr(b, id, Word(6), ""), "");
		auto mask = LLVMBuildLoad2(b, wide, Index(wide, safe, index), "");
		LLVMSetAlignment(mask, 1);
		auto flag = LLVMBuildLShr(b, mask, LLVMBuildZExt(b, LLVMBuildAnd(b, id, Word(63), ""), wide, ""), "");
		valid = LLVMBuildAnd(b, valid,
		                     LLVMBuildOr(b, LLVMBuildIsNull(b, present, ""),
		                                 LLVMBuildTrunc(b, flag, LLVMInt1TypeInContext(context), ""), ""),
		                     "");
		auto lhs = LLVMBuildLoad2(b, type, Index(type, LLVMGetParam(fn, 0), id), "");
		auto rhs = LLVMBuildLoad2(b, type, Index(byte, tuple, LLVMGetParam(fn, 4)), "");
		LLVMSetAlignment(rhs, 1);
		auto &cmp = r.nodes[2];
		auto compare = LLVMBuildICmp(b, Predicate(cmp.op), OrderedKey(cmp, LLVMBuildSExtOrBitCast(b, lhs, wide, "")),
		                             OrderedKey(cmp, LLVMBuildSExtOrBitCast(b, rhs, wide, "")), "");
		auto take = LLVMBuildSelect(b, valid, compare, LLVMConstNull(LLVMInt1TypeInContext(context)), "");
		LLVMBuildStore(b, pos, Index(word, LLVMGetParam(fn, 6), n));
		auto hits = LLVMBuildAdd(b, n, LLVMBuildZExt(b, take, word, ""), "");
		auto next = LLVMBuildAdd(b, pos, Word(1), "");
		LLVMAddIncoming(pos, &next, &loop, 1);
		LLVMAddIncoming(n, &hits, &loop, 1);
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, next, LLVMGetParam(fn, 3), ""), end, loop);
		LLVMPositionBuilderAtEnd(b, end);
		LLVMBuildRet(b, hits);
	}
	static bool Residual(const Request &r) {
		if (r.selection || r.outputs != 1) {
			return false;
		}
		auto kind = r.nodes[r.roots[0]].kind;
		return kind == Kind::COMPARE || kind == Kind::CONJUNCTION;
	}
	static bool StringCase(const Request &r) {
		return !r.selection && r.outputs == 1 && r.nodes[r.roots[0]].kind == Kind::TEXT_EQUAL;
	}
	// Compile CASE WHEN match THEN string ELSE NULL into payload IDs or a fresh validity mask.
	void StringSelection() {
		auto byte = LLVMInt8TypeInContext(context);
		LLVMTypeRef args[] = {ptr, ptr, ptr, ptr, word, word, ptr};
		auto fn = LLVMAddFunction(ir, "case_string", LLVMFunctionType(LLVMVoidTypeInContext(context), args, 7, false));
		auto start = LLVMAppendBasicBlockInContext(context, fn, "start");
		auto done = LLVMAppendBasicBlockInContext(context, fn, "done");
		auto flat = LLVMAppendBasicBlockInContext(context, fn, "flat"),
		     dict = LLVMAppendBasicBlockInContext(context, fn, "dict");
		LLVMPositionBuilderAtEnd(b, start);
		auto zero = Word(0), ids = LLVMGetParam(fn, 3), output = LLVMGetParam(fn, 6);
		LLVMBuildCondBr(b, LLVMBuildIsNull(b, ids, ""), flat, dict);
		for (auto loop : {flat, dict}) {
			LLVMPositionBuilderAtEnd(b, loop);
			auto row = LLVMBuildPhi(b, word, "row");
			LLVMAddIncoming(row, &zero, &start, 1);
			auto index = LLVMBuildLoad2(b, word, Index(word, LLVMGetParam(fn, 1), row), "");
			auto bit = LLVMBuildLoad2(b, byte, Index(byte, LLVMGetParam(fn, 0), index), "");
			auto valid =
			    LLVMBuildLoad2(b, wide, Index(wide, LLVMGetParam(fn, 2), LLVMBuildLShr(b, index, Word(6), "")), "");
			auto offset = [&](LLVMValueRef j) {
				return LLVMBuildZExt(b, LLVMBuildAnd(b, j, Word(63), ""), wide, "");
			};
			auto present =
			    LLVMBuildTrunc(b, LLVMBuildLShr(b, valid, offset(index), ""), LLVMInt1TypeInContext(context), "");
			auto keep = LLVMBuildSelect(b, present, LLVMBuildICmp(b, LLVMIntNE, bit, LLVMConstNull(byte), ""),
			                            LLVMConstNull(LLVMInt1TypeInContext(context)), "");
			if (loop == dict) {
				auto id = LLVMBuildLoad2(b, word, Index(word, ids, row), "");
				LLVMBuildStore(b, LLVMBuildSelect(b, keep, id, LLVMGetParam(fn, 4), ""), Index(word, output, row));
			} else {
				auto slot = Index(wide, output, LLVMBuildLShr(b, row, Word(6), ""));
				auto old = LLVMBuildLoad2(b, wide, slot, "");
				auto clear = LLVMBuildShl(b, LLVMBuildZExt(b, LLVMBuildNot(b, keep, ""), wide, ""), offset(row), "");
				LLVMBuildStore(b, LLVMBuildAnd(b, old, LLVMBuildNot(b, clear, ""), ""), slot);
			}
			auto next = LLVMBuildAdd(b, row, Word(1), "");
			LLVMAddIncoming(row, &next, &loop, 1);
			LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, next, LLVMGetParam(fn, 5), ""), done, loop);
		}
		LLVMPositionBuilderAtEnd(b, done);
		LLVMBuildRetVoid(b);
	}
	explicit RegionEmitter(const Request &r) : IRModule("region") {
		if (StringCase(r)) {
			StringSelection();
		}
		if (Residual(r)) {
			Build(r, false, false, true);
		}
		if (CanChain(r)) {
			Chain(r);
		}
		Build(r, false);
		if (CheckedComparison(r)) {
			all_valid = true;
			Build(r, false, true);
			return;
		}
		if (r.selection) {
			if (Direct(r)) {
				Build(r, false, true);
				Build(r, true);
			}
			return;
		}
		if (Narrow(r)) {
			NarrowLoop(r, true);
			NarrowLoop(r, false);
			NarrowLoop(r, false, true);
		} else if (Direct(r)) {
			Build(r, true);
		}
	}
	static bool CanPack(const Request &r) {
#if defined(__x86_64__) || defined(_M_X64)
		for (idx_t i = 0; i < r.count; i++) {
			auto &x = r.nodes[i];
			if (x.kind == Kind::LOAD_COLUMN || x.kind == Kind::LOAD_CONSTANT) {
				if (x.bytes != 4 && x.bytes != 8) {
					return false;
				}
			} else if (x.kind == Kind::COMPARE) {
				auto &a = r.nodes[x.args[0]], &c = r.nodes[x.args[1]];
				if (a.kind != Kind::LOAD_COLUMN || c.kind != Kind::LOAD_CONSTANT || a.bytes != c.bytes ||
				    (x.double_compare && a.bytes != 8)) {
					return false;
				}
			} else if (x.kind == Kind::CONJUNCTION) {
				for (idx_t j = 0; j < 2; j++) {
					auto k = r.nodes[x.args[j]].kind;
					if (k != Kind::COMPARE && k != Kind::CONJUNCTION) {
						return false;
					}
				}
			} else {
				return false;
			}
		}
		auto root = r.nodes[r.roots[0]].kind;
		return root == Kind::COMPARE || root == Kind::CONJUNCTION;
#else
		return false;
#endif
	}

	// Compress only matching lane numbers. Partial vectors keep the scalar path.
	void PackedSelection(const Request &r) {
		constexpr uint32_t lanes = 16;
		auto ids = LLVMVectorType(word, lanes);
		auto zeros = LLVMConstNull(ids);
		auto splat = [&](LLVMTypeRef type, LLVMValueRef x) {
			auto v = LLVMGetUndef(LLVMVectorType(type, lanes));
			return LLVMBuildShuffleVector(b, LLVMBuildInsertElement(b, v, x, Word(0), ""), v, zeros, "");
		};
		auto start = LLVMGetInsertBlock(b);
		auto loop = Block("pack"), done = Block("finished"), scalar = Block("scalar");
		auto aligned = LLVMBuildICmp(b, LLVMIntEQ, LLVMBuildAnd(b, n, Word(lanes - 1), ""), Word(0), "");
		if (!direct) {
			for (idx_t i = 0; i < r.count; i++) {
				auto &node = r.nodes[i];
				if (node.kind == Kind::LOAD_CONSTANT) {
					auto valid = Pointer(LLVMGetParam(fn, 0), 3 * node.args[0] + 2);
					aligned = LLVMBuildAnd(b, aligned, LLVMBuildIsNull(b, valid, ""), "");
				}
			}
		}
		LLVMBuildCondBr(b, LLVMBuildAnd(b, aligned, LLVMBuildICmp(b, LLVMIntNE, n, Word(0), ""), ""), loop, scalar);
		LLVMPositionBuilderAtEnd(b, loop);
		auto base = LLVMBuildPhi(b, word, "base"), count = LLVMBuildPhi(b, word, "count");
		auto zero = Word(0);
		LLVMAddIncoming(base, &zero, &start, 1);
		LLVMAddIncoming(count, &zero, &start, 1);
		auto gather = [&](LLVMTypeRef type, LLVMValueRef data, LLVMValueRef rows, LLVMValueRef active,
		                  uint32_t alignment) {
			auto addresses = LLVMBuildGEP2(b, type, data, &rows, 1, "");
			LLVMTypeRef types[] = {LLVMVectorType(type, lanes), LLVMTypeOf(addresses)};
			constexpr char name[] = "llvm.masked.gather";
			auto callee = LLVMGetIntrinsicDeclaration(ir, LLVMLookupIntrinsicID(name, sizeof(name) - 1), types, 2);
			LLVMValueRef args[] = {addresses, Word(alignment), active, LLVMConstAllOnes(types[0])};
			return LLVMBuildCall2(b, LLVMGlobalGetValueType(callee), callee, args, 4, "");
		};
		LLVMValueRef validity[Program::MAX_TERMS * 3 + 1] = {};
		LLVMValueRef values[Program::MAX_TERMS * 3 + 1] = {};
		for (idx_t i = 0; i < r.count; i++) {
			auto &node = r.nodes[i];
			auto a = values[node.args[0]];
			if (node.kind == Kind::LOAD_COLUMN || node.kind == Kind::LOAD_CONSTANT) {
				auto data = Pointer(LLVMGetParam(fn, 0), 3 * node.args[0]);
				auto type = node.bytes == 4 ? word : wide;
				if (node.kind == Kind::LOAD_CONSTANT) {
					values[i] = splat(type, LLVMBuildLoad2(b, type, data, ""));
				} else if (!direct) {
					auto index = Pointer(LLVMGetParam(fn, 0), 3 * node.args[0] + 1);
					auto source = Pointer(LLVMGetParam(fn, 0), 3 * node.args[0] + 2);
					auto all = LLVMConstAllOnes(LLVMVectorType(bit, lanes));
					auto flat = Block("flat"), dict = Block("dictionary"), masked = Block("indexed_validity"),
					     ready = Block("ready");
					LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, index, LLVMGetParam(fn, 3), ""), flat, dict);
					LLVMPositionBuilderAtEnd(b, flat);
					auto raw = LLVMBuildLoad2(b, LLVMVectorType(type, lanes), Index(type, data, base), "");
					LLVMSetAlignment(raw, node.bytes);
					auto missing = LLVMBuildIsNull(b, source, "");
					auto safe = LLVMBuildSelect(b, missing, LLVMGetParam(fn, 5), source, "");
					auto slice = LLVMBuildSelect(b, missing, Word(0), LLVMBuildLShr(b, base, Word(4), ""), "");
					auto fragment = LLVMIntTypeInContext(context, lanes);
					auto flags = LLVMBuildLoad2(b, fragment, Index(fragment, safe, slice), "");
					auto present = LLVMBuildBitCast(b, flags, LLVMTypeOf(all), "");
					LLVMBuildBr(b, ready);
					LLVMPositionBuilderAtEnd(b, dict);
					auto rows = LLVMBuildLoad2(b, ids, Index(word, index, base), "");
					LLVMSetAlignment(rows, sizeof(sel_t));
					auto indirect = gather(type, data, rows, all, node.bytes);
					LLVMBuildCondBr(b, LLVMBuildIsNull(b, source, ""), ready, masked);
					LLVMPositionBuilderAtEnd(b, masked);
					auto offsets = LLVMBuildLShr(b, rows, splat(word, Word(6)), "");
					auto words = gather(wide, source, offsets, all, 8);
					auto shifts =
					    LLVMBuildZExt(b, LLVMBuildAnd(b, rows, splat(word, Word(63)), ""), LLVMTypeOf(words), "");
					auto valid = LLVMBuildTrunc(b, LLVMBuildLShr(b, words, shifts, ""), LLVMTypeOf(all), "");
					LLVMBuildBr(b, ready);
					LLVMPositionBuilderAtEnd(b, ready);
					LLVMBasicBlockRef blocks[] = {flat, dict, masked};
					LLVMValueRef payloads[] = {raw, indirect, indirect};
					LLVMValueRef masks[] = {present, all, valid};
					auto payload = LLVMBuildPhi(b, LLVMTypeOf(raw), "payload");
					validity[i] = LLVMBuildPhi(b, LLVMTypeOf(all), "valid");
					LLVMAddIncoming(payload, payloads, blocks, 3);
					LLVMAddIncoming(validity[i], masks, blocks, 3);
					values[i] = LLVMBuildFreeze(b, payload, "");
				} else {
					values[i] = LLVMBuildLoad2(b, LLVMVectorType(type, lanes), Index(type, data, base), "");
					LLVMSetAlignment(values[i], node.bytes);
				}
				continue;
			}
			auto c = values[node.args[1]];
			if (node.kind == Kind::CONJUNCTION) {
				values[i] =
				    node.op == ExpressionType::CONJUNCTION_AND ? LLVMBuildAnd(b, a, c, "") : LLVMBuildOr(b, a, c, "");
			} else if (!node.double_compare) {
				values[i] = LLVMBuildICmp(b, Predicate(node.op), a, c, "");
			} else {
				// DuckDB orders NaNs last, with all NaNs equal.
				auto fp = LLVMVectorType(LLVMDoubleTypeInContext(context), lanes);
				a = LLVMBuildBitCast(b, a, fp, "");
				c = LLVMBuildBitCast(b, c, fp, "");
				auto less = [&](LLVMValueRef x, LLVMValueRef y) {
					auto ordinary = LLVMBuildFCmp(b, LLVMRealOLT, x, y, "");
					auto nan = LLVMBuildAnd(b, LLVMBuildFCmp(b, LLVMRealORD, x, x, ""),
					                        LLVMBuildFCmp(b, LLVMRealUNO, y, y, ""), "");
					return LLVMBuildOr(b, ordinary, nan, "");
				};
				switch (Predicate(node.op)) {
				case LLVMIntSLT:
					values[i] = less(a, c);
					break;
				case LLVMIntSGT:
					values[i] = less(c, a);
					break;
				case LLVMIntSLE:
					values[i] = LLVMBuildNot(b, less(c, a), "");
					break;
				case LLVMIntSGE:
					values[i] = LLVMBuildNot(b, less(a, c), "");
					break;
				default:
					values[i] = LLVMBuildNot(b, LLVMBuildOr(b, less(a, c), less(c, a), ""), "");
					break;
				}
			}
			// For a positive AND/OR tree only true leaves can produce a selected row.
			if (!direct && node.kind == Kind::COMPARE) {
				values[i] = LLVMBuildAnd(b, values[i], validity[node.args[0]], "");
			}
		}
		auto mask = values[r.roots[0]];
		LLVMValueRef offsets[lanes];
		for (uint32_t j = 0; j < lanes; j++) {
			offsets[j] = Word(j);
		}
		auto seq = LLVMBuildAdd(b, splat(word, base), LLVMConstVector(offsets, lanes), "");
		auto intrinsic = [&](const char *name, LLVMTypeRef type, LLVMValueRef *args, unsigned argc) {
			auto id = LLVMLookupIntrinsicID(name, std::strlen(name));
			auto callee = LLVMGetIntrinsicDeclaration(ir, id, &type, 1);
			return LLVMBuildCall2(b, LLVMGlobalGetValueType(callee), callee, args, argc, "");
		};
		LLVMValueRef args[] = {seq, Index(word, LLVMGetParam(fn, 1), count), mask};
		// A complete block always fits because count <= base and base + lanes <= n.
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
		constexpr char compress[] = "llvm.x86.avx512.mask.compress";
		if (__builtin_cpu_supports("avx512f") && LLVMLookupIntrinsicID(compress, sizeof(compress) - 1)) {
			LLVMValueRef packed[] = {seq, zeros, mask};
			auto indices = intrinsic(compress, ids, packed, 3);
			LLVMSetAlignment(LLVMBuildStore(b, indices, args[1]), sizeof(uint32_t));
		} else
#endif
		{
			intrinsic("llvm.masked.compressstore", ids, args, 3);
		}
		auto bits = LLVMIntTypeInContext(context, lanes);
		auto flags = LLVMBuildBitCast(b, mask, bits, "");
		auto hits = intrinsic("llvm.ctpop", bits, &flags, 1);
		auto updated = LLVMBuildAdd(b, count, LLVMBuildZExt(b, hits, word, ""), "");
		auto next = LLVMBuildAdd(b, base, Word(lanes), "");
		auto end = LLVMGetInsertBlock(b);
		LLVMAddIncoming(count, &updated, &end, 1);
		LLVMAddIncoming(base, &next, &end, 1);
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, next, n, ""), loop, done);
		LLVMPositionBuilderAtEnd(b, done);
		LLVMBuildRet(b, LLVMBuildAdd(b, updated, Word(1), ""));
		LLVMPositionBuilderAtEnd(b, scalar);
	}

	void Build(const Request &r, bool fast, bool mapped = false, bool residual = false) {
		cache = {};
		direct = fast;
		LLVMTypeRef args[] = {ptr, ptr, word, ptr, ptr, ptr};
		fn = LLVMAddFunction(ir,
		                     residual ? "project_indexed_masked"
		                     : mapped ? "project_indexed"
		                     : direct ? "project_masked"
		                              : "project",
		                     LLVMFunctionType(word, args, 6, false));
		auto entry = Block("entry"), loop = Block("loop"), done = Block("done");
		fail = Block("refuse");
		n = LLVMGetParam(fn, 2);
		LLVMPositionBuilderAtEnd(b, entry);
		if (!mapped && r.selection && CanPack(r)) {
			PackedSelection(r);
			entry = LLVMGetInsertBlock(b);
		}
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, n, Word(0), ""), done, loop);
		LLVMPositionBuilderAtEnd(b, loop);
		row = LLVMBuildPhi(b, word, "row");
		auto zero = Word(0);
		LLVMAddIncoming(row, &zero, &entry, 1);
		auto out = LLVMGetParam(fn, 1);
		LLVMValueRef count = nullptr, updated = nullptr;
		if (r.selection || residual) {
			count = LLVMBuildPhi(b, word, "selected");
			LLVMAddIncoming(count, &zero, &entry, 1);
		}
		for (idx_t i = 0; i < r.outputs; i++) {
			auto value = Emit(r, r.roots[i]);
			if (r.selection || residual) {
				auto index =
				    mapped ? LLVMBuildLoad2(b, word, Index(word, Pointer(LLVMGetParam(fn, 0), 1), row), "") : row;
				LLVMBuildStore(b, index, Index(word, out, count));
				updated = LLVMBuildAdd(b, count, LLVMBuildZExt(b, Truth(value), word, ""), "");
				continue;
			}
			if (all_valid) {
				auto byte = LLVMInt8TypeInContext(context);
				LLVMBuildStore(b, LLVMBuildTrunc(b, value.value, byte, ""), Index(byte, out, row));
				continue;
			}
			if (r.nodes[r.roots[i]].label) {
				// Non-null labels occupy the complete two-word scratch slot.
				auto target =
				    direct ? Index(LLVMTypeOf(value.value), Pointer(out, i), row) : Index(wide, out, Offset(i));
				LLVMSetAlignment(LLVMBuildStore(b, value.value, target), 8);
				continue;
			}
			if (direct) {
				auto bytes = r.nodes[r.roots[i]].bytes;
				if (bytes == 16) {
					auto base = Pointer(out, i);
					auto low = LLVMBuildShl(b, row, Word(1), "");
					LLVMBuildStore(b, value.value, Index(wide, base, low));
					LLVMBuildStore(b, LLVMBuildAShr(b, value.value, Number(63), ""),
					               Index(wide, base, LLVMBuildAdd(b, low, Word(1), "")));
					continue;
				}
				auto type = LLVMIntTypeInContext(context, 8 * bytes);
				auto payload = bytes == 8 ? value.value : LLVMBuildTrunc(b, value.value, type, "");
				LLVMBuildStore(b, payload, Index(type, Pointer(out, i), row));
				continue;
			}
			auto offset = Offset(i);
			LLVMBuildStore(b, value.value, Index(wide, out, offset));
			LLVMBuildStore(b, LLVMBuildZExt(b, value.valid, wide, ""),
			               Index(wide, out, LLVMBuildAdd(b, offset, Word(1), "")));
		}
		auto next = LLVMBuildAdd(b, row, Word(1), "");
		auto end = LLVMGetInsertBlock(b);
		LLVMAddIncoming(row, &next, &end, 1);
		if (r.selection || residual) {
			LLVMAddIncoming(count, &updated, &end, 1);
		}
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, next, n, ""), loop, done);
		LLVMPositionBuilderAtEnd(b, done);
		if (r.selection || residual) {
			auto hits = LLVMBuildPhi(b, word, "hits");
			LLVMAddIncoming(hits, &zero, &entry, 1);
			LLVMAddIncoming(hits, &updated, &end, 1);
			// Zero is reserved for refusing the batch.
			LLVMBuildRet(b, LLVMBuildAdd(b, hits, Word(1), ""));
		} else {
			LLVMBuildRet(b, Word(1));
		}
		LLVMPositionBuilderAtEnd(b, fail);
		LLVMBuildRet(b, Word(0));
	}
};

} // namespace llvm_backend
} // namespace selfevol
} // namespace duckdb
