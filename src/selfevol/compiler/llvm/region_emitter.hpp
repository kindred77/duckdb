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
	};
	uint8_t count;
	uint8_t inputs;
	uint8_t outputs;
	Node nodes[Program::MAX_TERMS * 3 + 1];
	uint8_t roots[Program::MAX_OUTPUTS];
};

struct RegionEmitter : IRModule {
	using Request = RegionRequest;
	using Kind = SuboperatorType;
	static constexpr const char *FORMAT = "scalar-region-v2";
	static bool ValidRequest(const Request &r) {
		if (!r.count || r.count > sizeof(r.nodes) / sizeof(r.nodes[0]) || !r.inputs || r.inputs > Program::MAX_INPUTS ||
		    !r.outputs || r.outputs > Program::MAX_OUTPUTS) {
			return false;
		}
		// CASE is expanded into branches. Bound expansion even for a shared DAG.
		idx_t cost[Program::MAX_TERMS * 3 + 1] = {};
		for (idx_t i = 0; i < r.count; i++) {
			auto &node = r.nodes[i];
			if (node.bytes != 1 && node.bytes != 2 && node.bytes != 4 && node.bytes != 8) {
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
			case Kind::CHECKED_INT32_CAST:
			case Kind::WIDEN_DECIMAL:
			case Kind::INTEGER_TO_BIGINT:
			case Kind::BIGINT_TO_DOUBLE:
			case Kind::IS_NULL:
			case Kind::IS_NOT_NULL:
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
				cost[i] += cost[node.args[j]];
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
	LLVMValueRef fn, row, n;
	static bool Direct(const Request &r) {
		for (idx_t i = 0; i < r.count; i++) {
			switch (r.nodes[i].kind) {
			case Kind::CHECKED_INT32_CAST:
			case Kind::DIVIDE_DOUBLE:
			case Kind::ADD_DECIMAL:
			case Kind::SUBTRACT_DECIMAL:
			case Kind::MULTIPLY_DECIMAL:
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
			auto id = kind == Kind::LOAD_CONSTANT ? Word(0)
			          : direct                    ? row
			                   : LLVMBuildLoad2(b, word, Index(word, Pointer(base, slot + 1), row), "");
			auto type = LLVMIntTypeInContext(context, node.bytes * 8);
			auto raw = LLVMBuildLoad2(b, type, Index(type, data, id), "");
			auto value = node.bytes == 8 ? raw : LLVMBuildSExt(b, raw, wide, "");
			if (direct) {
				return {value, yes};
			}
			auto mask = Pointer(base, slot + 2);
			auto absent = LLVMBuildIsNull(b, mask, "");
			auto index = LLVMBuildSelect(b, absent, Word(0), id, "");
			auto safe = LLVMBuildSelect(b, absent, LLVMGetParam(fn, 5), mask, "");
			auto bits = LLVMBuildLoad2(b, wide, Index(wide, safe, LLVMBuildLShr(b, index, Word(6), "")), "");
			auto shift = LLVMBuildZExt(b, LLVMBuildAnd(b, index, Word(63), ""), wide, "");
			auto valid = LLVMBuildTrunc(b, LLVMBuildLShr(b, bits, shift, ""), bit, "");
			return {LLVMBuildSelect(b, valid, value, Number(0), ""), valid};
		}
		auto a = Emit(r, node.args[0]);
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
			Lane result {LLVMBuildPhi(b, wide, ""), LLVMBuildPhi(b, bit, "")};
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
		if (kind == Kind::DAY_OF_WEEK || kind == Kind::DATE_TRUNC_MONTH || kind == Kind::DATE_TRUNC_QUARTER) {
			auto pos = LLVMBuildICmp(b, LLVMIntEQ, a.value, Number(date_t::infinity().days), "");
			auto neg = LLVMBuildICmp(b, LLVMIntEQ, a.value, Number(date_t::ninfinity().days), "");
			auto finite = LLVMBuildNot(b, LLVMBuildOr(b, pos, neg, ""), "");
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
		if (kind == Kind::DATE_DIFFERENCE) {
			return {LLVMBuildSub(b, a.value, c.value, ""), valid};
		}
		if (kind == Kind::COMPARE) {
			return {LLVMBuildZExt(b, LLVMBuildICmp(b, Predicate(node.op), a.value, c.value, ""), wide, ""), valid};
		}
		if (kind == Kind::CONJUNCTION) {
			// Filter sinks observe only TRUE.
			auto v = node.op == ExpressionType::CONJUNCTION_AND ? LLVMBuildAnd(b, Truth(a), Truth(c), "")
			                                                    : LLVMBuildOr(b, Truth(a), Truth(c), "");
			return {LLVMBuildZExt(b, v, wide, ""), yes};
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
			if (root.kind != Kind::CHECKED_INT32_CAST || r.nodes[root.args[0]].kind != Kind::LOAD_COLUMN) {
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
	explicit RegionEmitter(const Request &r) : IRModule("region") {
		Build(r, false);
		if (Narrow(r)) {
			NarrowLoop(r, true);
			NarrowLoop(r, false);
			NarrowLoop(r, false, true);
		} else if (Direct(r)) {
			Build(r, true);
		}
	}
	void Build(const Request &r, bool fast) {
		cache = {};
		direct = fast;
		LLVMTypeRef args[] = {ptr, ptr, word, ptr, ptr, ptr};
		fn = LLVMAddFunction(ir, direct ? "project_masked" : "project", LLVMFunctionType(word, args, 6, false));
		auto entry = Block("entry"), loop = Block("loop"), done = Block("done");
		fail = Block("refuse");
		n = LLVMGetParam(fn, 2);
		LLVMPositionBuilderAtEnd(b, entry);
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, n, Word(0), ""), done, loop);
		LLVMPositionBuilderAtEnd(b, loop);
		row = LLVMBuildPhi(b, word, "row");
		auto zero = Word(0);
		LLVMAddIncoming(row, &zero, &entry, 1);
		auto out = LLVMGetParam(fn, 1);
		for (idx_t i = 0; i < r.outputs; i++) {
			auto value = Emit(r, r.roots[i]);
			if (direct) {
				auto bytes = r.nodes[r.roots[i]].bytes;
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
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, next, n, ""), loop, done);
		LLVMPositionBuilderAtEnd(b, done);
		LLVMBuildRet(b, Word(1));
		LLVMPositionBuilderAtEnd(b, fail);
		LLVMBuildRet(b, Word(0));
	}
};

} // namespace llvm_backend
} // namespace selfevol
} // namespace duckdb
