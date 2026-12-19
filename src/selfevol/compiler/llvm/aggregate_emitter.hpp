#pragma once

#include "llvm_module.hpp"
#include "duckdb/selfevol/runtime/aggregate_experiment.hpp"

namespace duckdb {
namespace selfevol {
namespace llvm_backend {
struct AggregateEmitter : IRModule {
	using Request = BigIntReduction;
	static constexpr const char *FORMAT = "bigint-reduction-v18";
	static bool ValidRequest(Request op) {
		return op == Request::SUM || op == Request::MIN || op == Request::MAX || op == Request::COUNT ||
		       op == Request::TOP_KEYS || op == Request::COUNT_STAR;
	}
	// High and low word sums fit independently for a standard batch.
	void PackedSum(LLVMValueRef fn, LLVMBasicBlockRef start, bool indexed, bool summary = false,
	               bool presence_only = false) {
		auto wide = LLVMInt64TypeInContext(context);
		auto huge = LLVMInt128TypeInContext(context);
		auto lanes = LLVMVectorType(wide, 8);
		auto loop = LLVMAppendBasicBlockInContext(context, fn, "packed_sum");
		auto finish = LLVMAppendBasicBlockInContext(context, fn, "check_sum");
		LLVMPositionBuilderAtEnd(b, start);
		LLVMBuildBr(b, loop);
		LLVMPositionBuilderAtEnd(b, loop);
		auto row = LLVMBuildPhi(b, word, "row");
		auto low = LLVMBuildPhi(b, lanes, "lo");
		auto high = LLVMBuildPhi(b, lanes, "hi");
		auto zero = Word(0);
		auto zeros = LLVMConstNull(lanes);
		LLVMAddIncoming(row, &zero, &start, 1);
		LLVMAddIncoming(low, &zeros, &start, 1);
		LLVMAddIncoming(high, &zeros, &start, 1);
		auto data = LLVMGetParam(fn, 0);
		LLVMValueRef values, positions = nullptr;
		if (indexed) {
			auto ids = LLVMBuildLoad2(b, LLVMVectorType(word, 8), Index(word, LLVMGetParam(fn, 4), row), "");
			LLVMSetAlignment(ids, sizeof(sel_t));
			if (summary) {
				// All positions have already been checked against a dictionary of at most 64 entries.
				LLVMValueRef ones[8];
				for (auto &one : ones) {
					one = LLVMConstInt(wide, 1, false);
				}
				positions = LLVMBuildShl(b, LLVMConstVector(ones, 8), LLVMBuildZExt(b, ids, lanes, ""), "");
			}
			if (presence_only) {
				values = zeros;
			} else {
				auto addresses = Index(wide, data, ids);
				LLVMTypeRef types[] = {lanes, LLVMTypeOf(addresses)};
				constexpr char gather[] = "llvm.masked.gather";
				auto callee =
				    LLVMGetIntrinsicDeclaration(ir, LLVMLookupIntrinsicID(gather, sizeof(gather) - 1), types, 2);
				LLVMValueRef args[] = {addresses, Word(8),
				                       LLVMConstAllOnes(LLVMVectorType(LLVMInt1TypeInContext(context), 8)), zeros};
				values = LLVMBuildCall2(b, LLVMGlobalGetValueType(callee), callee, args, 4, "");
			}
		} else {
			values = LLVMBuildLoad2(b, lanes, Index(wide, data, row), "");
			LLVMSetAlignment(values, 8);
		}
		LLVMValueRef shifts[8];
		for (auto &shift : shifts) {
			shift = LLVMConstInt(wide, 32, false);
		}
		auto lo = LLVMBuildZExt(b, LLVMBuildTrunc(b, values, LLVMVectorType(word, 8), ""), lanes, "");
		auto hi = LLVMBuildAShr(b, values, LLVMConstVector(shifts, 8), "");
		auto lower = LLVMBuildAdd(b, low, summary ? values : lo, "");
		auto upper = summary ? LLVMBuildOr(b, high, positions, "") : LLVMBuildAdd(b, high, hi, "");
		auto next = LLVMBuildAdd(b, row, Word(8), "");
		LLVMAddIncoming(row, &next, &loop, 1);
		LLVMAddIncoming(low, &lower, &loop, 1);
		LLVMAddIncoming(high, &upper, &loop, 1);
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, next, LLVMGetParam(fn, 2), ""), finish, loop);
		LLVMPositionBuilderAtEnd(b, finish);
		constexpr char sum[] = "llvm.vector.reduce.add";
		auto reduce = LLVMGetIntrinsicDeclaration(ir, LLVMLookupIntrinsicID(sum, sizeof(sum) - 1), &lanes, 1);
		auto horizontal = [&](LLVMValueRef v) {
			return LLVMBuildCall2(b, LLVMGlobalGetValueType(reduce), reduce, &v, 1, "");
		};
		if (summary) {
			constexpr char combine[] = "llvm.vector.reduce.or";
			auto used = LLVMGetIntrinsicDeclaration(ir, LLVMLookupIntrinsicID(combine, sizeof(combine) - 1), &lanes, 1);
			auto bits = LLVMBuildCall2(b, LLVMGlobalGetValueType(used), used, &upper, 1, "");
			LLVMBuildStore(b, bits, LLVMGetParam(fn, 5));
			if (!presence_only) {
				LLVMBuildStore(b, horizontal(lower), LLVMGetParam(fn, 3));
			}
			LLVMBuildRet(b, LLVMGetParam(fn, 2));
			return;
		}
		auto upper_sum = LLVMBuildSExt(b, horizontal(upper), huge, "");
		auto lower_sum = LLVMBuildZExt(b, horizontal(lower), huge, "");
		auto total = LLVMBuildAdd(b, LLVMBuildShl(b, upper_sum, LLVMConstInt(huge, 32, false), ""), lower_sum, "");
		auto narrowed = LLVMBuildTrunc(b, total, wide, "");
		LLVMBuildStore(b, narrowed, LLVMGetParam(fn, 3));
		auto fits = LLVMBuildICmp(b, LLVMIntEQ, total, LLVMBuildSExt(b, narrowed, huge, ""), "");
		LLVMBuildRet(b, LLVMBuildSelect(b, fits, LLVMGetParam(fn, 2), Word(0), ""));
	}
	// Keep a sorted prefix of at most sixteen keys. The caller seeds unused slots with the worst key.
	// Sign-extend each ordered field into a separate 32-bit lane before applying the order mask.
	void PackKeys(const char *name, bool first_small, bool second_small) {
		auto wide = LLVMInt64TypeInContext(context);
		auto byte = LLVMInt8TypeInContext(context);
		LLVMTypeRef args[] = {ptr, ptr, wide, ptr, word};
		auto fn = LLVMAddFunction(ir, name, LLVMFunctionType(LLVMVoidTypeInContext(context), args, 5, false));
		auto start = LLVMAppendBasicBlockInContext(context, fn, "start");
		auto loop = LLVMAppendBasicBlockInContext(context, fn, "pack");
		auto end = LLVMAppendBasicBlockInContext(context, fn, "end");
		LLVMPositionBuilderAtEnd(b, start);
		LLVMBuildBr(b, loop);
		LLVMPositionBuilderAtEnd(b, loop);
		auto row = LLVMBuildPhi(b, word, "row");
		auto zero = Word(0);
		LLVMAddIncoming(row, &zero, &start, 1);
		auto load = [&](uint32_t col, bool small) {
			auto type = small ? byte : word;
			auto value = LLVMBuildLoad2(b, type, Index(type, LLVMGetParam(fn, col), row), "");
			if (small) {
				value = LLVMBuildSExt(b, value, word, "");
			}
			return LLVMBuildZExt(b, value, wide, "");
		};
		auto high = LLVMBuildShl(b, load(0, first_small), LLVMConstInt(wide, 32, false), "");
		auto both = LLVMBuildOr(b, high, load(1, second_small), "");
		auto packed = LLVMBuildXor(b, both, LLVMGetParam(fn, 2), "");
		LLVMBuildStore(b, packed, Index(wide, LLVMGetParam(fn, 3), row));
		auto next = LLVMBuildAdd(b, row, Word(1), "");
		LLVMAddIncoming(row, &next, &loop, 1);
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, next, LLVMGetParam(fn, 4), ""), end, loop);
		LLVMPositionBuilderAtEnd(b, end);
		LLVMBuildRetVoid(b);
	}
	// Keep stable row references to the best K native binary sort keys.
	void WindowIndex(const char *name, ExpressionType type) {
		auto wide = LLVMInt64TypeInContext(context);
		LLVMTypeRef args[] = {wide, ptr, ptr, wide, ptr, word};
		auto fn = LLVMAddFunction(ir, name, LLVMFunctionType(LLVMVoidTypeInContext(context), args, 6, false));
		auto param = [&](uint32_t j) {
			return LLVMGetParam(fn, j);
		};
		auto start = LLVMAppendBasicBlockInContext(context, fn, "start");
		auto loop = LLVMAppendBasicBlockInContext(context, fn, "rows");
		auto done = LLVMAppendBasicBlockInContext(context, fn, "done");
		LLVMPositionBuilderAtEnd(b, start);
		LLVMBuildBr(b, loop);
		LLVMPositionBuilderAtEnd(b, loop);
		auto row = LLVMBuildPhi(b, word, "row"), zero = Word(0);
		LLVMAddIncoming(row, &zero, &start, 1);
		auto one = LLVMConstInt(wide, 1, false);
		auto add = [&](LLVMValueRef a, LLVMValueRef c) {
			return LLVMBuildAdd(b, a, c, "");
		};
		auto sub = [&](LLVMValueRef a, LLVMValueRef c) {
			return LLVMBuildSub(b, a, c, "");
		};
		auto at = add(param(0), LLVMBuildZExt(b, row, wide, ""));
		auto begin = LLVMBuildLoad2(b, wide, Index(wide, param(1), row), "");
		auto pos = sub(at, begin);
		auto value = add(pos, one);
		if (type == ExpressionType::WINDOW_LAG) {
			auto absent = LLVMBuildICmp(b, LLVMIntULT, pos, param(3), "");
			value = LLVMBuildSelect(b, absent, LLVMConstAllOnes(wide), sub(at, param(3)), "");
		} else if (type == ExpressionType::WINDOW_NTILE) {
			auto end = LLVMBuildLoad2(b, wide, Index(wide, param(2), row), "");
			auto size = sub(end, begin);
			auto buckets = LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntULT, size, param(3), ""), size, param(3), "");
			auto width = LLVMBuildUDiv(b, size, buckets, "");
			auto extra = LLVMBuildURem(b, size, buckets, "");
			auto large = add(width, one);
			auto split = LLVMBuildMul(b, large, extra, "");
			auto early = LLVMBuildUDiv(b, pos, large, "");
			auto late = add(extra, LLVMBuildUDiv(b, sub(pos, split), width, ""));
			value = add(one, LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntULT, pos, split, ""), early, late, ""));
		}
		LLVMBuildStore(b, value, Index(wide, param(4), row));
		auto next = add(row, Word(1));
		LLVMAddIncoming(row, &next, &loop, 1);
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, next, param(5), ""), loop, done);
		LLVMPositionBuilderAtEnd(b, done);
		LLVMBuildRetVoid(b);
	}
	void RankEncoded() {
		auto byte = LLVMInt8TypeInContext(context);
		LLVMTypeRef args[] = {ptr, ptr, word, word, word, ptr};
		auto fn = LLVMAddFunction(ir, "rank_encoded", LLVMFunctionType(word, args, 6, false));
		auto block = [&](const char *name) {
			return LLVMAppendBasicBlockInContext(context, fn, name);
		};
		auto start = block("start"), row_loop = block("row"), insert = block("insert"), compare = block("compare");
		auto scan = block("scan"), read = block("read"), mismatch = block("mismatch"), advance = block("advance");
		auto prefix = block("prefix"), shift = block("shift"), write = block("write"), end = block("end");
		auto initial = LLVMGetParam(fn, 2), total = LLVMGetParam(fn, 3), cap = LLVMGetParam(fn, 4),
		     ids = LLVMGetParam(fn, 5);
		auto load = [&](LLVMTypeRef type, LLVMValueRef base, LLVMValueRef idx) {
			return LLVMBuildLoad2(b, type, Index(type, base, idx), "");
		};
		auto less = [&](LLVMValueRef x, LLVMValueRef y) {
			return LLVMBuildICmp(b, LLVMIntULT, x, y, "");
		};
		auto zero = Word(0);
		LLVMPositionBuilderAtEnd(b, start);
		LLVMBuildBr(b, row_loop);
		LLVMPositionBuilderAtEnd(b, row_loop);
		auto row = LLVMBuildPhi(b, word, "row_id"), used = LLVMBuildPhi(b, word, "used");
		LLVMAddIncoming(row, &initial, &start, 1);
		LLVMAddIncoming(used, &initial, &start, 1);
		auto key = load(ptr, LLVMGetParam(fn, 0), row), len = load(word, LLVMGetParam(fn, 1), row);
		LLVMBuildBr(b, insert);
		LLVMPositionBuilderAtEnd(b, insert);
		auto pos = LLVMBuildPhi(b, word, "position");
		LLVMAddIncoming(pos, &used, &row_loop, 1);
		LLVMBuildCondBr(b, less(zero, pos), compare, write);
		LLVMPositionBuilderAtEnd(b, compare);
		auto prev = LLVMBuildSub(b, pos, Word(1), "");
		auto id = load(word, ids, prev);
		auto rhs = load(ptr, LLVMGetParam(fn, 0), id), n = load(word, LLVMGetParam(fn, 1), id);
		auto common = LLVMBuildSelect(b, less(n, len), n, len, "");
		LLVMBuildBr(b, scan);
		LLVMPositionBuilderAtEnd(b, scan);
		auto offset = LLVMBuildPhi(b, word, "offset");
		LLVMAddIncoming(offset, &zero, &compare, 1);
		LLVMBuildCondBr(b, less(offset, common), read, prefix);
		LLVMPositionBuilderAtEnd(b, read);
		auto x = load(byte, key, offset), y = load(byte, rhs, offset);
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, x, y, ""), advance, mismatch);
		LLVMPositionBuilderAtEnd(b, advance);
		auto next = LLVMBuildAdd(b, offset, Word(1), "");
		LLVMAddIncoming(offset, &next, &advance, 1);
		LLVMBuildBr(b, scan);
		LLVMPositionBuilderAtEnd(b, mismatch);
		LLVMBuildCondBr(b, less(x, y), shift, write);
		LLVMPositionBuilderAtEnd(b, prefix);
		LLVMBuildCondBr(b, less(len, n), shift, write);
		LLVMPositionBuilderAtEnd(b, shift);
		LLVMBuildStore(b, id, Index(word, ids, pos));
		LLVMAddIncoming(pos, &prev, &shift, 1);
		LLVMBuildBr(b, insert);
		LLVMPositionBuilderAtEnd(b, write);
		LLVMBuildStore(b, row, Index(word, ids, pos));
		auto count = LLVMBuildSelect(b, less(used, cap), LLVMBuildAdd(b, used, Word(1), ""), cap, "");
		auto step = LLVMBuildAdd(b, row, Word(1), "");
		LLVMAddIncoming(row, &step, &write, 1);
		LLVMAddIncoming(used, &count, &write, 1);
		LLVMBuildCondBr(b, less(step, total), row_loop, end);
		LLVMPositionBuilderAtEnd(b, end);
		LLVMBuildRet(b, count);
	}
	// Use the local Kth tuple as a strict cutoff before encoding any payload.
	void PairBoundary() {
		auto wide = LLVMInt64TypeInContext(context);
		LLVMTypeRef args[] = {ptr, ptr, ptr, ptr, wide, wide, wide, wide, ptr, word, ptr, word, word};
		auto fn = LLVMAddFunction(ir, "rank_before_pair", LLVMFunctionType(word, args, 13, false));
		auto block = [&](const char *name) {
			return LLVMAppendBasicBlockInContext(context, fn, name);
		};
		auto start = block("start"), loop = block("loop"), end = block("end");
		auto param = [&](uint32_t j) {
			return LLVMGetParam(fn, j);
		};
		LLVMPositionBuilderAtEnd(b, start);
		auto zero = Word(0);
		auto left = LLVMBuildXor(b, param(4), param(6), "");
		auto right = LLVMBuildXor(b, param(5), param(7), "");
		LLVMBuildBr(b, loop);
		LLVMPositionBuilderAtEnd(b, loop);
		auto row = LLVMBuildPhi(b, word, "row"), n = LLVMBuildPhi(b, word, "matches");
		LLVMAddIncoming(row, &zero, &start, 1);
		LLVMAddIncoming(n, &zero, &start, 1);
		auto value = [&](uint32_t col) {
			auto index = LLVMBuildLoad2(b, word, Index(word, param(2 + col), row), "");
			return LLVMBuildXor(b, LLVMBuildLoad2(b, wide, Index(wide, param(col), index), ""), param(6 + col), "");
		};
		auto x = value(0), y = value(1);
		auto before = LLVMBuildICmp(b, LLVMIntSLT, x, left, "");
		auto tied = LLVMBuildICmp(b, LLVMIntEQ, x, left, "");
		auto tie_break = LLVMBuildICmp(b, LLVMIntSLT, y, right, "");
		auto ordinary = LLVMBuildOr(b, before, LLVMBuildAnd(b, tied, tie_break, ""), "");
		auto idx = LLVMBuildLoad2(b, word, Index(word, param(2), row), "");
		auto bits = LLVMBuildLoad2(b, wide, Index(wide, param(10), LLVMBuildLShr(b, idx, Word(6), "")), "");
		auto bit = LLVMBuildZExt(b, LLVMBuildAnd(b, idx, Word(63), ""), wide, "");
		auto one = LLVMConstInt(wide, 1, false);
		auto valid = LLVMBuildICmp(b, LLVMIntNE, LLVMBuildAnd(b, bits, LLVMBuildShl(b, one, bit, ""), ""),
		                           LLVMConstNull(wide), "");
		auto null_first = LLVMBuildICmp(b, LLVMIntNE, param(11), zero, "");
		auto cutoff_null = LLVMBuildICmp(b, LLVMIntNE, param(12), zero, "");
		auto when_valid = LLVMBuildSelect(b, cutoff_null, LLVMBuildNot(b, null_first, ""), ordinary, "");
		auto when_null = LLVMBuildSelect(b, cutoff_null, tie_break, null_first, "");
		auto keep = LLVMBuildSelect(b, valid, when_valid, when_null, "");
		LLVMBuildStore(b, row, Index(word, param(8), n));
		auto count = LLVMBuildAdd(b, n, LLVMBuildZExt(b, keep, word, ""), "");
		auto step = LLVMBuildAdd(b, row, Word(1), "");
		LLVMAddIncoming(row, &step, &loop, 1);
		LLVMAddIncoming(n, &count, &loop, 1);
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, step, param(9), ""), loop, end);
		LLVMPositionBuilderAtEnd(b, end);
		LLVMBuildRet(b, count);
	}
	void TopKeys() {
		PairBoundary();
		WindowIndex("row_number", ExpressionType::WINDOW_ROW_NUMBER);
		WindowIndex("tile_number", ExpressionType::WINDOW_NTILE);
		WindowIndex("lag_index", ExpressionType::WINDOW_LAG);
		RankEncoded();
		PackKeys("rank_ii", false, false);
		PackKeys("rank_it", false, true);
		PackKeys("rank_ti", true, false);
		auto key = LLVMInt64TypeInContext(context);
		LLVMTypeRef args[] = {ptr, ptr, word, ptr, word, word, key};
		auto fn = LLVMAddFunction(ir, "top_keys", LLVMFunctionType(word, args, 7, false));
		auto block = [&](const char *name) {
			return LLVMAppendBasicBlockInContext(context, fn, name);
		};
		auto entry = block("entry"), loop = block("loop"), indexed = block("indexed"), read = block("read");
		auto insert = block("insert"), shift = block("shift"), write = block("write"), next = block("next"),
		     done = block("done");
		auto values = LLVMGetParam(fn, 0), indices = LLVMGetParam(fn, 1), count = LLVMGetParam(fn, 2);
		auto keys = LLVMGetParam(fn, 3), capacity = LLVMGetParam(fn, 4);
		LLVMPositionBuilderAtEnd(b, entry);
		auto zero = Word(0), last = LLVMBuildSub(b, capacity, Word(1), "");
		auto flat = LLVMBuildIsNull(b, indices, "");
		auto descending = LLVMBuildICmp(b, LLVMIntNE, LLVMGetParam(fn, 5), zero, "");
		auto better = [&](LLVMValueRef x, LLVMValueRef y) {
			auto lt = LLVMBuildICmp(b, LLVMIntSLT, x, y, "");
			auto gt = LLVMBuildICmp(b, LLVMIntSGT, x, y, "");
			return LLVMBuildSelect(b, descending, gt, lt, "");
		};
		// Buffered rank keeps candidates at least as good as the last certified cutoff.
		auto compact = block("compact");
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, capacity, zero, ""), compact, loop);
		LLVMPositionBuilderAtEnd(b, compact);
		auto linear = block("linear"), indirect = block("indirect");
		LLVMBuildCondBr(b, flat, linear, indirect);
		for (auto scan : {linear, indirect}) {
			LLVMPositionBuilderAtEnd(b, scan);
			auto pos = LLVMBuildPhi(b, word, "pos"), kept = LLVMBuildPhi(b, word, "kept");
			LLVMAddIncoming(pos, &zero, &compact, 1);
			LLVMAddIncoming(kept, &zero, &compact, 1);
			auto id = scan == linear ? pos : LLVMBuildLoad2(b, word, Index(word, indices, pos), "");
			auto value = LLVMBuildLoad2(b, key, Index(key, values, id), "");
			LLVMBuildStore(b, value, Index(key, keys, kept));
			auto choose = LLVMBuildNot(b, better(LLVMGetParam(fn, 6), value), "");
			auto size = LLVMBuildAdd(b, kept, LLVMBuildZExt(b, choose, word, ""), "");
			auto step = LLVMBuildAdd(b, pos, Word(1), "");
			LLVMAddIncoming(pos, &step, &scan, 1);
			LLVMAddIncoming(kept, &size, &scan, 1);
			auto finish = block("finish");
			LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, step, count, ""), finish, scan);
			LLVMPositionBuilderAtEnd(b, finish);
			LLVMBuildRet(b, size);
		}
		LLVMPositionBuilderAtEnd(b, loop);
		auto row = LLVMBuildPhi(b, word, "row");
		LLVMAddIncoming(row, &zero, &entry, 1);
		LLVMBuildCondBr(b, flat, read, indexed);
		LLVMPositionBuilderAtEnd(b, indexed);
		auto index = LLVMBuildLoad2(b, word, Index(word, indices, row), "");
		LLVMBuildBr(b, read);
		LLVMPositionBuilderAtEnd(b, read);
		auto source = LLVMBuildPhi(b, word, "source");
		LLVMAddIncoming(source, &row, &loop, 1);
		LLVMAddIncoming(source, &index, &indexed, 1);
		auto x = LLVMBuildLoad2(b, key, Index(key, values, source), "");
		auto worst = LLVMBuildLoad2(b, key, Index(key, keys, last), "");
		LLVMBuildCondBr(b, better(x, worst), insert, next);
		LLVMPositionBuilderAtEnd(b, insert);
		auto pos = LLVMBuildPhi(b, word, "pos");
		LLVMAddIncoming(pos, &last, &read, 1);
		auto prev = LLVMBuildSub(b, pos, Word(1), "");
		auto first = LLVMBuildICmp(b, LLVMIntEQ, pos, zero, "");
		auto y = LLVMBuildLoad2(b, key, Index(key, keys, LLVMBuildSelect(b, first, zero, prev, "")), "");
		LLVMBuildCondBr(b, LLVMBuildOr(b, first, LLVMBuildNot(b, better(x, y), ""), ""), write, shift);
		LLVMPositionBuilderAtEnd(b, shift);
		LLVMBuildStore(b, y, Index(key, keys, pos));
		LLVMAddIncoming(pos, &prev, &shift, 1);
		LLVMBuildBr(b, insert);
		LLVMPositionBuilderAtEnd(b, write);
		LLVMBuildStore(b, x, Index(key, keys, pos));
		LLVMBuildBr(b, next);
		LLVMPositionBuilderAtEnd(b, next);
		auto following = LLVMBuildAdd(b, row, Word(1), "");
		LLVMAddIncoming(row, &following, &next, 1);
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, following, count, ""), loop, done);
		LLVMPositionBuilderAtEnd(b, done);
		LLVMBuildRet(b, count);
	}

	// Pack row count, non-null count and signed sum into disjoint 12/12/40-bit fields.
	// Assign dense IDs in first-seen order. The caller verifies equality before committing a batch.
	void GroupProbe() {
		auto wide = LLVMInt64TypeInContext(context);
		LLVMTypeRef args[] = {ptr, ptr, ptr, ptr, word};
		auto fn = LLVMAddFunction(ir, "group_probe", LLVMFunctionType(word, args, 5, false));
		auto block = [&](const char *s) {
			return LLVMAppendBasicBlockInContext(context, fn, s);
		};
		auto start = block("start"), rows = block("rows"), probe = block("probe"), check = block("check");
		auto next = block("next"), add = block("add"), save = block("save"), emit = block("emit"), done = block("done"),
		     reject = block("reject");
		auto zero = Word(0), keys = LLVMGetParam(fn, 0), table = LLVMGetParam(fn, 1), reps = LLVMGetParam(fn, 2);
		auto read = [&](LLVMTypeRef type, LLVMValueRef base, LLVMValueRef j) {
			return LLVMBuildLoad2(b, type, Index(type, base, j), "");
		};
		LLVMPositionBuilderAtEnd(b, start);
		LLVMBuildBr(b, rows);
		LLVMPositionBuilderAtEnd(b, rows);
		auto row = LLVMBuildPhi(b, word, "row"), used = LLVMBuildPhi(b, word, "used");
		LLVMAddIncoming(row, &zero, &start, 1);
		LLVMAddIncoming(used, &zero, &start, 1);
		auto key = read(wide, keys, row);
		auto hi = LLVMBuildTrunc(b, LLVMBuildLShr(b, key, LLVMConstInt(wide, 32, false), ""), word, "");
		auto hash = LLVMBuildAdd(b, LLVMBuildMul(b, hi, Word(31), ""), LLVMBuildTrunc(b, key, word, ""), "");
		LLVMBuildBr(b, probe);
		LLVMPositionBuilderAtEnd(b, probe);
		auto slot = LLVMBuildPhi(b, word, "slot");
		LLVMAddIncoming(slot, &hash, &rows, 1);
		auto location = Index(word, table, LLVMBuildAnd(b, slot, Word(2 * STANDARD_VECTOR_SIZE - 1), ""));
		auto value = LLVMBuildLoad2(b, word, location, "");
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, value, zero, ""), add, check);
		LLVMPositionBuilderAtEnd(b, check);
		auto existing = LLVMBuildSub(b, value, Word(1), "");
		auto same = LLVMBuildICmp(b, LLVMIntEQ, key, read(wide, keys, read(word, reps, existing)), "");
		LLVMBuildCondBr(b, same, emit, next);
		LLVMPositionBuilderAtEnd(b, next);
		auto step = LLVMBuildAdd(b, slot, Word(1), "");
		LLVMAddIncoming(slot, &step, &next, 1);
		LLVMBuildBr(b, probe);
		LLVMPositionBuilderAtEnd(b, add);
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, used, Word(STANDARD_VECTOR_SIZE), ""), save, reject);
		LLVMPositionBuilderAtEnd(b, save);
		auto more = LLVMBuildAdd(b, used, Word(1), "");
		LLVMBuildStore(b, more, location);
		LLVMBuildStore(b, row, Index(word, reps, used));
		LLVMBuildBr(b, emit);
		LLVMPositionBuilderAtEnd(b, emit);
		auto id = LLVMBuildPhi(b, word, "id"), num = LLVMBuildPhi(b, word, "num");
		LLVMAddIncoming(id, &existing, &check, 1);
		LLVMAddIncoming(id, &used, &save, 1);
		LLVMAddIncoming(num, &used, &check, 1);
		LLVMAddIncoming(num, &more, &save, 1);
		LLVMBuildStore(b, id, Index(word, LLVMGetParam(fn, 3), row));
		auto inc = LLVMBuildAdd(b, row, Word(1), "");
		LLVMAddIncoming(row, &inc, &emit, 1);
		LLVMAddIncoming(used, &num, &emit, 1);
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, inc, LLVMGetParam(fn, 4), ""), rows, done);
		LLVMPositionBuilderAtEnd(b, done);
		LLVMBuildRet(b, num);
		LLVMPositionBuilderAtEnd(b, reject);
		LLVMBuildRet(b, zero);
	}
	void GroupBatch(bool count_only) {
		GroupProbe();
		static_assert(STANDARD_VECTOR_SIZE <= 2048);
		auto wide = LLVMInt64TypeInContext(context);
		LLVMTypeRef args[] = {ptr, ptr, ptr, ptr, ptr, ptr, ptr, word, word};
		auto fn = LLVMAddFunction(ir, "group_batch", LLVMFunctionType(word, args, 9, false));
		auto start = LLVMAppendBasicBlockInContext(context, fn, "start");
		LLVMPositionBuilderAtEnd(b, start);
		auto dict = LLVMGetParam(fn, 3), ht = LLVMGetParam(fn, 4);
		auto zero = Word(0);
		auto c = [&](uint64_t x) {
			return LLVMConstInt(wide, x, false);
		};
		auto a = LLVMAppendBasicBlockInContext(context, fn, "dict"),
		     d = LLVMAppendBasicBlockInContext(context, fn, "ht");
		LLVMBuildCondBr(b, LLVMBuildIsNull(b, dict, ""), d, a);
		for (bool dictionary : {true, false}) {
			auto dispatch = dictionary ? a : d;
			LLVMPositionBuilderAtEnd(b, dispatch);
			auto dense = LLVMAppendBasicBlockInContext(context, fn, "all_valid");
			auto nullable = LLVMAppendBasicBlockInContext(context, fn, "nullable");
			auto sparse = LLVMAppendBasicBlockInContext(context, fn, "sparse");
			auto split = LLVMAppendBasicBlockInContext(context, fn, "layout");
			LLVMBuildCondBr(b, LLVMBuildIsNull(b, LLVMGetParam(fn, 6), ""), dense, split);
			LLVMPositionBuilderAtEnd(b, split);
			LLVMBuildCondBr(b, LLVMBuildIsNull(b, LLVMGetParam(fn, 1), ""), sparse, nullable);
			for (auto loop : {dense, sparse, nullable}) {
				auto all_valid = loop != nullable;
				auto predecessor = loop == dense ? dispatch : split;
				auto done = LLVMAppendBasicBlockInContext(context, fn, "done");
				LLVMPositionBuilderAtEnd(b, loop);
				auto row = LLVMBuildPhi(b, word, "row"), used = LLVMBuildPhi(b, word, "used"),
				     bad = LLVMBuildPhi(b, word, "bad");
				LLVMAddIncoming(row, &zero, &predecessor, 1);
				LLVMAddIncoming(used, &zero, &predecessor, 1);
				LLVMAddIncoming(bad, &zero, &predecessor, 1);
				auto load = [&](LLVMTypeRef type, LLVMValueRef data, LLVMValueRef pos) {
					return LLVMBuildLoad2(b, type, Index(type, data, pos), "");
				};
				auto gid = dictionary ? LLVMBuildZExt(b, load(word, dict, row), wide, "") : load(wide, ht, row);
				auto ok = LLVMBuildICmp(b, LLVMIntULT, gid, LLVMBuildZExt(b, LLVMGetParam(fn, 8), wide, ""), "");
				auto safe = LLVMBuildSelect(b, ok, gid, c(0), "");
				auto id = load(word, LLVMGetParam(fn, 2), row);
				auto valid = c(1);
				if (!all_valid) {
					auto mask = load(wide, LLVMGetParam(fn, 1), LLVMBuildLShr(b, id, Word(6), ""));
					auto shift = LLVMBuildZExt(b, LLVMBuildAnd(b, id, Word(63), ""), wide, "");
					valid = LLVMBuildAnd(b, LLVMBuildLShr(b, mask, shift, ""), c(1), "");
				}
				auto add = LLVMBuildAdd(b, c(1), LLVMBuildShl(b, valid, c(12), ""), "");
				if (!count_only) {
					auto value = load(wide, LLVMGetParam(fn, 0), id);
					value = LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntEQ, valid, c(1), ""), value, c(0), "");
					auto fits =
					    LLVMBuildICmp(b, LLVMIntULT, LLVMBuildAdd(b, value, c(1ULL << 28), ""), c(1ULL << 29), "");
					ok = LLVMBuildAnd(b, ok, fits, "");
					add = LLVMBuildAdd(b, add, LLVMBuildShl(b, value, c(24), ""), "");
				}
				auto slot = Index(wide, LLVMGetParam(fn, 5), safe);
				auto old = LLVMBuildLoad2(b, wide, slot, "");
				LLVMBuildStore(b, LLVMBuildAdd(b, old, add, ""), slot);
				// Small dictionaries enumerate touched slots once after the batch.
				auto n = Word(1);
				if (loop != dense) {
					LLVMBuildStore(b, LLVMBuildTrunc(b, safe, word, ""), Index(word, LLVMGetParam(fn, 6), used));
					n = LLVMBuildAdd(b, used, LLVMBuildZExt(b, LLVMBuildICmp(b, LLVMIntEQ, old, c(0), ""), word, ""),
					                 "");
				}
				auto error = LLVMBuildOr(b, bad, LLVMBuildZExt(b, LLVMBuildNot(b, ok, ""), word, ""), "");
				auto next = LLVMBuildAdd(b, row, Word(1), "");
				LLVMAddIncoming(row, &next, &loop, 1);
				LLVMAddIncoming(used, &n, &loop, 1);
				LLVMAddIncoming(bad, &error, &loop, 1);
				LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, next, LLVMGetParam(fn, 7), ""), done, loop);
				LLVMPositionBuilderAtEnd(b, done);
				LLVMBuildRet(b, LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntEQ, error, zero, ""), n, zero, ""));
			}
		}
	}
	// Accumulate both columns before publishing either partial. Reject any value outside the per-batch bound.
	void PairSums() {
		auto key = LLVMInt64TypeInContext(context);
		LLVMTypeRef args[] = {ptr, ptr, ptr, ptr, word, ptr};
		auto fn = LLVMAddFunction(ir, "pair_sums", LLVMFunctionType(word, args, 6, false));
		auto start = LLVMAppendBasicBlockInContext(context, fn, "start");
		LLVMPositionBuilderAtEnd(b, start);
		auto zero = Word(0), blank = LLVMConstNull(key);
		auto flat = LLVMAppendBasicBlockInContext(context, fn, "flat"),
		     indexed = LLVMAppendBasicBlockInContext(context, fn, "indexed");
		auto lanes = LLVMVectorType(key, 8);
		auto zeros = LLVMConstNull(lanes);
		auto scalar = LLVMAppendBasicBlockInContext(context, fn, "scalar");
		auto vectors = LLVMAppendBasicBlockInContext(context, fn, "vectors");
		auto plain = LLVMBuildIsNull(b, LLVMGetParam(fn, 2), "");
		auto tail = LLVMBuildAnd(b, LLVMGetParam(fn, 4), Word(7), "");
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, tail, zero, ""), vectors, scalar);
		LLVMPositionBuilderAtEnd(b, vectors);
		auto contiguous = LLVMAppendBasicBlockInContext(context, fn, "contiguous");
		auto gather = LLVMAppendBasicBlockInContext(context, fn, "gather");
		LLVMBuildCondBr(b, plain, contiguous, gather);
		auto limit = (uint64_t(1) << 63) / STANDARD_VECTOR_SIZE;
		LLVMValueRef offsets[8];
		for (auto &offset : offsets) {
			offset = LLVMConstInt(key, limit, false);
		}
		for (auto loop : {contiguous, gather}) {
			LLVMPositionBuilderAtEnd(b, loop);
			auto pos = LLVMBuildPhi(b, word, "row");
			LLVMAddIncoming(pos, &zero, &vectors, 1);
			auto range = LLVMBuildPhi(b, lanes, "range");
			LLVMAddIncoming(range, &zeros, &vectors, 1);
			auto check = range;
			LLVMValueRef sums[2], updated[2];
			for (auto &sum : sums) {
				sum = LLVMBuildPhi(b, lanes, "sum");
				LLVMAddIncoming(sum, &zeros, &vectors, 1);
			}
			for (uint32_t k = 0; k < 2; k++) {
				auto base = LLVMGetParam(fn, k);
				LLVMValueRef values;
				if (loop == contiguous) {
					values = LLVMBuildLoad2(b, lanes, Index(key, base, pos), "");
					LLVMSetAlignment(values, sizeof(int64_t));
				} else {
					auto ids =
					    LLVMBuildLoad2(b, LLVMVectorType(word, 8), Index(word, LLVMGetParam(fn, 2 + k), pos), "");
					LLVMSetAlignment(ids, sizeof(sel_t));
					auto addresses = Index(key, base, ids);
					LLVMTypeRef types[] = {lanes, LLVMTypeOf(addresses)};
					constexpr char name[] = "llvm.masked.gather";
					auto callee =
					    LLVMGetIntrinsicDeclaration(ir, LLVMLookupIntrinsicID(name, sizeof(name) - 1), types, 2);
					LLVMValueRef params[] = {
					    addresses, Word(8), LLVMConstAllOnes(LLVMVectorType(LLVMInt1TypeInContext(context), 8)), zeros};
					values = LLVMBuildCall2(b, LLVMGlobalGetValueType(callee), callee, params, 4, "");
				}
				check = LLVMBuildOr(b, check, LLVMBuildAdd(b, values, LLVMConstVector(offsets, 8), ""), "");
				updated[k] = LLVMBuildAdd(b, sums[k], values, "");
				LLVMAddIncoming(sums[k], &updated[k], &loop, 1);
			}
			auto next = LLVMBuildAdd(b, pos, Word(8), "");
			LLVMAddIncoming(pos, &next, &loop, 1);
			LLVMAddIncoming(range, &check, &loop, 1);
			auto finish = LLVMAppendBasicBlockInContext(context, fn, "reduce");
			LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, next, LLVMGetParam(fn, 4), ""), finish, loop);
			LLVMPositionBuilderAtEnd(b, finish);
			auto reduce = [&](LLVMValueRef value, bool sum) {
				auto name = sum ? "llvm.vector.reduce.add" : "llvm.vector.reduce.or";
				auto callee = LLVMGetIntrinsicDeclaration(ir, LLVMLookupIntrinsicID(name, strlen(name)), &lanes, 1);
				return LLVMBuildCall2(b, LLVMGlobalGetValueType(callee), callee, &value, 1, "");
			};
			for (uint32_t k = 0; k < 2; k++) {
				LLVMBuildStore(b, reduce(updated[k], true), Index(key, LLVMGetParam(fn, 5), Word(k)));
			}
			auto fits = LLVMBuildICmp(b, LLVMIntULT, reduce(check, false), LLVMConstInt(key, 2 * limit, false), "");
			LLVMBuildRet(b, LLVMBuildZExt(b, fits, word, ""));
		}
		LLVMPositionBuilderAtEnd(b, scalar);
		LLVMBuildCondBr(b, plain, flat, indexed);
		for (auto loop : {flat, indexed}) {
			LLVMPositionBuilderAtEnd(b, loop);
			auto pos = LLVMBuildPhi(b, word, "row");
			LLVMAddIncoming(pos, &zero, &scalar, 1);
			auto combined = LLVMBuildPhi(b, key, "range");
			LLVMAddIncoming(combined, &blank, &scalar, 1);
			LLVMValueRef sums[2], updated[2];
			for (auto &sum : sums) {
				sum = LLVMBuildPhi(b, key, "sum");
				LLVMAddIncoming(sum, &blank, &scalar, 1);
			}
			auto check = combined;
			for (uint32_t k = 0; k < 2; k++) {
				auto id = loop == flat ? pos : LLVMBuildLoad2(b, word, Index(word, LLVMGetParam(fn, 2 + k), pos), "");
				auto val = LLVMBuildLoad2(b, key, Index(key, LLVMGetParam(fn, k), id), "");
				auto magnitude = LLVMBuildXor(b, val, LLVMBuildAShr(b, val, LLVMConstInt(key, 63, false), ""), "");
				check = LLVMBuildOr(b, check, magnitude, "");
				updated[k] = LLVMBuildAdd(b, sums[k], val, "");
				LLVMAddIncoming(sums[k], &updated[k], &loop, 1);
			}
			auto next = LLVMBuildAdd(b, pos, Word(1), "");
			LLVMAddIncoming(pos, &next, &loop, 1);
			LLVMAddIncoming(combined, &check, &loop, 1);
			auto finish = LLVMAppendBasicBlockInContext(context, fn, "finish");
			LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, next, LLVMGetParam(fn, 4), ""), finish, loop);
			LLVMPositionBuilderAtEnd(b, finish);
			for (uint32_t k = 0; k < 2; k++) {
				LLVMBuildStore(b, updated[k], Index(key, LLVMGetParam(fn, 5), Word(k)));
			}
			auto limit = LLVMConstInt(key, (uint64_t(1) << 63) / STANDARD_VECTOR_SIZE, false);
			LLVMBuildRet(b, LLVMBuildZExt(b, LLVMBuildICmp(b, LLVMIntULT, check, limit, ""), word, ""));
		}
	}
	explicit AggregateEmitter(Request op) : IRModule("aggregate") {
		if (op == Request::SUM) {
			PairSums();
		}
		if (op == Request::SUM || op == Request::COUNT) {
			GroupBatch(op == Request::COUNT);
		}
		if (op == Request::TOP_KEYS) {
			TopKeys();
			return;
		}
		auto wide = LLVMInt64TypeInContext(context);
		auto huge = LLVMInt128TypeInContext(context);
		LLVMTypeRef args[] = {ptr, ptr, word, ptr, ptr, ptr};
		auto fn = LLVMAddFunction(ir, "aggregate_batch", LLVMFunctionType(word, args, 6, false));
		if (op == Request::COUNT_STAR) {
			LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(context, fn, "update"));
			auto state = LLVMGetParam(fn, 3);
			auto total = LLVMBuildLoad2(b, wide, state, "");
			auto rows = LLVMBuildZExt(b, LLVMGetParam(fn, 2), wide, "");
			LLVMBuildStore(b, LLVMBuildAdd(b, total, rows, ""), state);
			LLVMBuildRet(b, Word(1));
			return;
		}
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
		if (op == Request::SUM) {
			auto dispatch = block("dispatch"), flat = block("flat"), dict = block("dictionary"),
			     fallback = block("fallback");
			auto aligned = LLVMBuildICmp(b, LLVMIntEQ, LLVMBuildAnd(b, LLVMGetParam(fn, 2), Word(7), ""), Word(0), "");
			LLVMBuildCondBr(b, LLVMBuildAnd(b, valid, aligned, ""), dispatch, fallback);
			LLVMPositionBuilderAtEnd(b, dispatch);
			LLVMBuildCondBr(b, LLVMBuildIsNull(b, indices, ""), flat, dict);
			PackedSum(fn, flat, false);
			auto ordinary = block("ordinary"), summary = block("summary");
			LLVMPositionBuilderAtEnd(b, dict);
			LLVMBuildCondBr(b, LLVMBuildIsNull(b, LLVMGetParam(fn, 5), ""), ordinary, summary);
			PackedSum(fn, ordinary, true);
			PackedSum(fn, summary, true, true);
			LLVMPositionBuilderAtEnd(b, fallback);
			entry = fallback;
		} else if (op == Request::MIN || op == Request::MAX) {
			auto ordinary = block("ordinary"), presence = block("presence");
			LLVMBuildCondBr(b, LLVMBuildIsNull(b, LLVMGetParam(fn, 5), ""), ordinary, presence);
			PackedSum(fn, presence, true, true, true);
			LLVMPositionBuilderAtEnd(b, ordinary);
			entry = ordinary;
		}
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
