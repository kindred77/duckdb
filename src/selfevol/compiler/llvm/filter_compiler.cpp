#include "duckdb/common/exception.hpp"
#include "duckdb/selfevol/compiler/compiled_filter.hpp"
#include "duckdb/selfevol/runtime/int32_column_view.hpp"

#include <llvm-c/Analysis.h>
#include <llvm-c/Core.h>
#include <llvm-c/LLJIT.h>
#include <llvm-c/Target.h>
#include <llvm-c/Transforms/PassBuilder.h>

namespace duckdb {
namespace selfevol {
namespace {
using Kernel = uint32_t (*)(const int32_t *const *, const int32_t *, uint32_t, uint32_t *);

void CheckLLVM(LLVMErrorRef error) {
	if (error) {
		auto message = LLVMGetErrorMessage(error);
		string reason(message);
		LLVMDisposeErrorMessage(message);
		throw InternalException("LLVM filter: %s", reason);
	}
}

LLVMIntPredicate Predicate(ExpressionType type) {
	switch (type) {
	case ExpressionType::COMPARE_LESSTHAN:
		return LLVMIntSLT;
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		return LLVMIntSLE;
	case ExpressionType::COMPARE_GREATERTHAN:
		return LLVMIntSGT;
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		return LLVMIntSGE;
	case ExpressionType::COMPARE_EQUAL:
		return LLVMIntEQ;
	default:
		throw InternalException("Unsupported integer comparison");
	}
}

struct FilterEmitter {
	LLVMContextRef context = LLVMContextCreate();
	LLVMOrcThreadSafeContextRef owner = LLVMOrcCreateNewThreadSafeContextFromLLVMContext(context);
	LLVMModuleRef ir = LLVMModuleCreateWithNameInContext("filter", context);
	LLVMBuilderRef b = LLVMCreateBuilderInContext(context);
	LLVMTypeRef word = LLVMInt32TypeInContext(context);
	LLVMTypeRef ptr = LLVMPointerTypeInContext(context, 0);

	~FilterEmitter() {
		LLVMDisposeBuilder(b);
		if (ir) {
			LLVMDisposeModule(ir);
		}
		LLVMOrcDisposeThreadSafeContext(owner);
	}

	void Verify() {
		char *message = nullptr;
		auto failed = LLVMVerifyModule(ir, LLVMReturnStatusAction, &message);
		string reason = message ? message : "";
		LLVMDisposeMessage(message);
		if (failed) {
			throw InternalException("Invalid LLVM filter: %s", reason);
		}
	}

	LLVMValueRef Index(LLVMTypeRef type, LLVMValueRef base, LLVMValueRef offset) {
		return LLVMBuildGEP2(b, type, base, &offset, 1, "");
	}
	LLVMValueRef Word(idx_t value) {
		return LLVMConstInt(word, value, false);
	}

	void Emit(const FilterProgram &program, bool eager) {
		LLVMTypeRef args[] = {ptr, ptr, word, ptr};
		auto fn = LLVMAddFunction(ir, eager ? "filter_eager" : "filter_short", LLVMFunctionType(word, args, 4, false));
		auto block = [&](const char *name) {
			return LLVMAppendBasicBlockInContext(context, fn, name);
		};
		auto entry = block("entry"), loop = block("loop"), step = block("step"), done = block("done");
		LLVMPositionBuilderAtEnd(b, entry);
		auto cursor = LLVMBuildAlloca(b, word, "row");
		auto count = LLVMBuildAlloca(b, word, "hits");
		LLVMBuildStore(b, Word(0), cursor);
		LLVMBuildStore(b, Word(0), count);
		auto n = LLVMGetParam(fn, 2);
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, n, Word(0), ""), done, loop);
		LLVMPositionBuilderAtEnd(b, loop);
		auto row = LLVMBuildLoad2(b, word, cursor, "");
		auto hits = LLVMBuildLoad2(b, word, count, "");
		auto read = [&](idx_t id) {
			auto &input = program.Inputs()[id];
			if (input.constant) {
				return LLVMBuildLoad2(b, word, Index(word, LLVMGetParam(fn, 1), Word(input.slot)), "");
			}
			auto col = LLVMBuildLoad2(b, ptr, Index(ptr, LLVMGetParam(fn, 0), Word(input.slot)), "");
			return LLVMBuildLoad2(b, word, Index(word, col, row), "");
		};
		auto keep = LLVMConstInt(LLVMInt1TypeInContext(context), 1, false);
		for (auto &term : program.Terms()) {
			auto left = read(term.left);
			auto right = read(term.right);
			auto match = LLVMBuildICmp(b, Predicate(term.type), left, right, "");
			if (eager) {
				keep = LLVMBuildAnd(b, keep, match, "");
			} else {
				auto next = block("matched");
				LLVMBuildCondBr(b, match, next, step);
				LLVMPositionBuilderAtEnd(b, next);
			}
		}
		// hits <= row < n, including speculative writes for rejected rows in eager
		// mode.
		LLVMBuildStore(b, row, Index(word, LLVMGetParam(fn, 3), hits));
		LLVMBuildStore(b, LLVMBuildAdd(b, hits, LLVMBuildZExt(b, keep, word, ""), ""), count);
		LLVMBuildBr(b, step);
		LLVMPositionBuilderAtEnd(b, step);
		auto next = LLVMBuildAdd(b, row, Word(1), "");
		LLVMBuildStore(b, next, cursor);
		LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, next, n, ""), loop, done);
		LLVMPositionBuilderAtEnd(b, done);
		LLVMBuildRet(b, LLVMBuildLoad2(b, word, count, ""));
	}

	void Compile(LLVMOrcLLJITRef jit, const FilterProgram &program) {
		LLVMSetTarget(ir, LLVMOrcLLJITGetTripleString(jit));
		LLVMSetDataLayout(ir, LLVMOrcLLJITGetDataLayoutStr(jit));
		Emit(program, false);
		Emit(program, true);
		Verify();
		auto options = LLVMCreatePassBuilderOptions();
		auto error = LLVMRunPasses(ir, "default<O2>", nullptr, options);
		LLVMDisposePassBuilderOptions(options);
		CheckLLVM(error);
		Verify();
		auto module = LLVMOrcCreateNewThreadSafeModule(ir, owner);
		ir = nullptr;
		CheckLLVM(LLVMOrcLLJITAddLLVMIRModule(jit, LLVMOrcLLJITGetMainJITDylib(jit), module));
	}
};
} // namespace

struct CompiledFilter::Module {
	LLVMOrcLLJITRef jit = nullptr;
	Kernel kernels[2] = {};
	~Module() {
		if (jit) {
			if (auto error = LLVMOrcDisposeLLJIT(jit)) {
				LLVMConsumeError(error);
			}
		}
	}
};

CompiledFilter::~CompiledFilter() = default;
CompiledFilter::CompiledFilter(FilterProgram program_p) : module(make_uniq<Module>()), program(std::move(program_p)) {
	static const bool ready = !LLVMInitializeNativeTarget() && !LLVMInitializeNativeAsmPrinter();
	if (!ready) {
		throw InternalException("LLVM target unavailable");
	}
	CheckLLVM(LLVMOrcCreateLLJIT(&module->jit, nullptr));
	FilterEmitter().Compile(module->jit, program);
	for (unsigned i = 0; i < 2; i++) {
		LLVMOrcExecutorAddress address = 0;
		CheckLLVM(LLVMOrcLLJITLookup(module->jit, &address, i ? "filter_eager" : "filter_short"));
		module->kernels[i] = reinterpret_cast<Kernel>(address);
	}
}

std::optional<idx_t> CompiledFilter::TrySelect(const DataChunk &input, SelectionVector &output, bool eager) const {
	auto n = input.size();
	if (!n) {
		return 0;
	}
	if (n > STANDARD_VECTOR_SIZE || !output.data() || output.Capacity() < n) {
		return std::nullopt;
	}
	const int32_t *columns[64];
	idx_t slot = 0;
	for (auto column : program.Columns()) {
		if (column >= input.ColumnCount() || slot >= 64) {
			return std::nullopt;
		}
		auto view = Int32ColumnView::TryBorrow(input.data[column], n);
		if (!view) {
			return std::nullopt;
		}
		columns[slot++] = view->data;
	}
	auto hits = module->kernels[eager](columns, program.Constants().data(), static_cast<uint32_t>(n), output.data());
	if (hits > n) {
		throw InternalException("Invalid selection count from LLVM");
	}
	return hits;
}
} // namespace selfevol
} // namespace duckdb
