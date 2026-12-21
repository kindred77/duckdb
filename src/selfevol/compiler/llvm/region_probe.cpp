#include "region_emitter.hpp"

namespace duckdb {
namespace selfevol {
namespace llvm_backend {

void RegionEmitter::DirectProbe(bool dict, bool bitmap) {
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
			return LLVMBuildShuffleVector(b, LLVMBuildInsertElement(b, empty, v, zero, ""), empty, LLVMConstNull(ids),
			                              "");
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
			auto intrinsic = LLVMGetIntrinsicDeclaration(ir, LLVMLookupIntrinsicID(name, sizeof(name) - 1), &ids, 1);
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
		pointer = LLVMBuildAnd(b, LLVMBuildLShr(b, pointer, LLVMBuildAnd(b, index, Number(63), ""), ""), Number(1), "");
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

void RegionEmitter::JoinHeads(bool text, bool narrow) {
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
		auto equal = LLVMBuildICmp(b, LLVMIntEQ, load(byte, Index(byte, a, pos)), load(byte, Index(byte, c, pos)), "");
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
	LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntUGT, LLVMBuildSub(b, later, initial, ""), mask, ""), exhausted, probe);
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

void RegionEmitter::Chain(const Request &r) {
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

} // namespace llvm_backend
} // namespace selfevol
} // namespace duckdb
