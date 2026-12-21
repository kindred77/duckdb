#include "region_emitter.hpp"

namespace duckdb {
namespace selfevol {
namespace llvm_backend {

void RegionEmitter::StringSelection() {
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

void RegionEmitter::PackedSelection(const Request &r) {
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
	auto gather = [&](LLVMTypeRef type, LLVMValueRef data, LLVMValueRef rows, LLVMValueRef active, uint32_t alignment) {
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
				auto shifts = LLVMBuildZExt(b, LLVMBuildAnd(b, rows, splat(word, Word(63)), ""), LLVMTypeOf(words), "");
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

} // namespace llvm_backend
} // namespace selfevol
} // namespace duckdb
