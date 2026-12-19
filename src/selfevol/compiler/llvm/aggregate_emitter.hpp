#pragma once

#include "llvm_module.hpp"
#include "duckdb/selfevol/runtime/aggregate_experiment.hpp"

namespace duckdb {
namespace selfevol {
namespace llvm_backend {
struct AggregateEmitter : IRModule {
	using Request = BigIntReduction;
	static constexpr const char *FORMAT = "bigint-reduction-v11";
	static bool ValidRequest(Request op) {
		return op == Request::SUM || op == Request::MIN || op == Request::MAX || op == Request::COUNT ||
		       op == Request::TOP_KEYS;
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
	void TopKeys() {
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
	void GroupBatch(bool count_only) {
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
			auto loop = dictionary ? a : d;
			auto done = LLVMAppendBasicBlockInContext(context, fn, "done");
			LLVMPositionBuilderAtEnd(b, loop);
			auto row = LLVMBuildPhi(b, word, "row"), used = LLVMBuildPhi(b, word, "used"),
			     bad = LLVMBuildPhi(b, word, "bad");
			LLVMAddIncoming(row, &zero, &start, 1);
			LLVMAddIncoming(used, &zero, &start, 1);
			LLVMAddIncoming(bad, &zero, &start, 1);
			auto load = [&](LLVMTypeRef type, LLVMValueRef data, LLVMValueRef pos) {
				return LLVMBuildLoad2(b, type, Index(type, data, pos), "");
			};
			auto gid = dictionary ? LLVMBuildZExt(b, load(word, dict, row), wide, "") : load(wide, ht, row);
			auto ok = LLVMBuildICmp(b, LLVMIntULT, gid, LLVMBuildZExt(b, LLVMGetParam(fn, 8), wide, ""), "");
			auto safe = LLVMBuildSelect(b, ok, gid, c(0), "");
			auto id = load(word, LLVMGetParam(fn, 2), row);
			auto mask = load(wide, LLVMGetParam(fn, 1), LLVMBuildLShr(b, id, Word(6), ""));
			auto shift = LLVMBuildZExt(b, LLVMBuildAnd(b, id, Word(63), ""), wide, "");
			auto valid = LLVMBuildAnd(b, LLVMBuildLShr(b, mask, shift, ""), c(1), "");
			auto add = LLVMBuildAdd(b, c(1), LLVMBuildShl(b, valid, c(12), ""), "");
			if (!count_only) {
				auto value = load(wide, LLVMGetParam(fn, 0), id);
				value = LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntEQ, valid, c(1), ""), value, c(0), "");
				auto fits = LLVMBuildICmp(b, LLVMIntULT, LLVMBuildAdd(b, value, c(1ULL << 28), ""), c(1ULL << 29), "");
				ok = LLVMBuildAnd(b, ok, fits, "");
				add = LLVMBuildAdd(b, add, LLVMBuildShl(b, value, c(24), ""), "");
			}
			auto slot = Index(wide, LLVMGetParam(fn, 5), safe);
			auto old = LLVMBuildLoad2(b, wide, slot, "");
			LLVMBuildStore(b, LLVMBuildAdd(b, old, add, ""), slot);
			LLVMBuildStore(b, LLVMBuildTrunc(b, safe, word, ""), Index(word, LLVMGetParam(fn, 6), used));
			auto n = LLVMBuildAdd(b, used, LLVMBuildZExt(b, LLVMBuildICmp(b, LLVMIntEQ, old, c(0), ""), word, ""), "");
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
		LLVMBuildCondBr(b, LLVMBuildIsNull(b, LLVMGetParam(fn, 2), ""), flat, indexed);
		for (auto loop : {flat, indexed}) {
			LLVMPositionBuilderAtEnd(b, loop);
			auto pos = LLVMBuildPhi(b, word, "row");
			LLVMAddIncoming(pos, &zero, &start, 1);
			auto combined = LLVMBuildPhi(b, key, "range");
			LLVMAddIncoming(combined, &blank, &start, 1);
			LLVMValueRef sums[2], updated[2];
			for (auto &sum : sums) {
				sum = LLVMBuildPhi(b, key, "sum");
				LLVMAddIncoming(sum, &blank, &start, 1);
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
