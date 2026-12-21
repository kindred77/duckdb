#include "region_emitter.hpp"

namespace duckdb {
namespace selfevol {
namespace llvm_backend {

void RegionEmitter::NarrowLoop(const Request &r, bool simd, bool accumulate) {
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

RegionEmitter::RegionEmitter(const Request &r) : IRModule("region") {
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

void RegionEmitter::Build(const Request &r, bool fast, bool mapped, bool residual) {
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
			auto index = mapped ? LLVMBuildLoad2(b, word, Index(word, Pointer(LLVMGetParam(fn, 0), 1), row), "") : row;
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
			auto target = direct ? Index(LLVMTypeOf(value.value), Pointer(out, i), row) : Index(wide, out, Offset(i));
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

} // namespace llvm_backend
} // namespace selfevol
} // namespace duckdb
