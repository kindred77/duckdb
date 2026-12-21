#include "region_emitter.hpp"

namespace duckdb {
namespace selfevol {
namespace llvm_backend {

void RegionEmitter::Guard(LLVMValueRef valid, LLVMValueRef bad) {
	auto next = Block("safe");
	LLVMBuildCondBr(b, LLVMBuildAnd(b, valid, bad, ""), fail, next);
	LLVMPositionBuilderAtEnd(b, next);
}

RegionEmitter::Lane RegionEmitter::Emit(const Request &r, uint8_t id) {
	if (!cache[id].value) {
		cache[id] = Compute(r, id);
	}
	return cache[id];
}

RegionEmitter::Lane RegionEmitter::Compute(const Request &r, uint8_t id) {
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
			auto bias = LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntSLT, a.value, Number(0), ""), Number(-factor / 2),
			                            Number(factor / 2), "");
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
	if (extract || kind == Kind::DAY_OF_WEEK || kind == Kind::DATE_TRUNC_MONTH || kind == Kind::DATE_TRUNC_QUARTER) {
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
		Guard(valid, LLVMBuildOr(b, under,
		                         LLVMBuildICmp(b, LLVMIntUGT, delta, Number(node.bytes == 2 ? 65535 : 255), ""), ""));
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

} // namespace llvm_backend
} // namespace selfevol
} // namespace duckdb
