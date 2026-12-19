#pragma once
#include "duckdb/selfevol/compiler/jit_page_budget.hpp"
#include "duckdb/common/exception.hpp"
#include <llvm-c/Analysis.h>
#include <llvm-c/Core.h>
#include <llvm-c/LLJIT.h>
#include <llvm-c/Target.h>
#include <llvm-c/Transforms/PassBuilder.h>

namespace duckdb {
namespace selfevol {
namespace llvm_backend {
inline void CheckLLVM(LLVMErrorRef error) {
	if (error) {
		auto message = LLVMGetErrorMessage(error);
		string reason(message);
		LLVMDisposeErrorMessage(message);
		throw InternalException("LLVM kernel: %s", reason);
	}
}

#ifdef SELFEVOL_JITLINK_BUDGET
void InstallIsolated(LLVMOrcLLJITRef jit, const void *request, idx_t size, const char *format, JitPageBudget &budget);
LLVMOrcLLJITBuilderRef BudgetedBuilder(JitPageReservation &reservation);
#endif
struct JitOwner {
	JitPageReservation pages;
	LLVMOrcLLJITRef jit = nullptr;
	explicit JitOwner(shared_ptr<JitPageBudget> budget) : pages(std::move(budget)) {
		static const bool ready = !LLVMInitializeNativeTarget() && !LLVMInitializeNativeAsmPrinter();
		if (!ready) {
			throw InternalException("LLVM target unavailable");
		}
		LLVMOrcLLJITBuilderRef builder = nullptr;
		if (pages.budget) {
#ifdef SELFEVOL_JITLINK_BUDGET
			builder = BudgetedBuilder(pages);
#else
			throw NotImplementedException("JIT page budget unavailable");
#endif
		}
		CheckLLVM(LLVMOrcCreateLLJIT(&jit, builder));
	}
	void CheckLookup(LLVMErrorRef error) {
		if (error && pages.denied) {
			LLVMConsumeError(error);
			throw OutOfMemoryException("JIT page budget exhausted");
		}
		CheckLLVM(error);
	}
	JitOwner(const JitOwner &) = delete;
	JitOwner &operator=(const JitOwner &) = delete;
	~JitOwner() {
		if (jit) {
			if (auto error = LLVMOrcDisposeLLJIT(jit)) {
				LLVMConsumeError(error);
				return;
			}
			if (pages.budget) {
				pages.budget->reserved -= pages.held.load();
			}
		}
	}
};

struct IRModule {
	explicit IRModule(const char *name) : ir(LLVMModuleCreateWithNameInContext(name, context)) {
	}
	IRModule(const IRModule &) = delete;
	IRModule &operator=(const IRModule &) = delete;
	LLVMOrcThreadSafeContextRef owner = LLVMOrcCreateNewThreadSafeContext();
	LLVMContextRef context = LLVMOrcThreadSafeContextGetContext(owner);
	LLVMModuleRef ir;
	LLVMBuilderRef b = LLVMCreateBuilderInContext(context);
	LLVMTypeRef word = LLVMInt32TypeInContext(context);
	LLVMTypeRef ptr = LLVMPointerTypeInContext(context, 0);

	~IRModule() {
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
			throw InternalException("Invalid LLVM kernel: %s", reason);
		}
	}

	LLVMValueRef Index(LLVMTypeRef type, LLVMValueRef base, LLVMValueRef offset) {
		return LLVMBuildGEP2(b, type, base, &offset, 1, "");
	}
	LLVMValueRef Word(idx_t value) {
		return LLVMConstInt(word, value, false);
	}

	void Install(JitOwner &target) {
		auto jit = target.jit;
		LLVMSetTarget(ir, LLVMOrcLLJITGetTripleString(jit));
		LLVMSetDataLayout(ir, LLVMOrcLLJITGetDataLayoutStr(jit));
		Verify();
		if (target.pages.budget) {
			throw InternalException("Budgeted compilation requires an isolated worker");
		}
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

template <class EMITTER>
void CompileKernel(JitOwner &target, const typename EMITTER::Request &request) {
	if (!EMITTER::ValidRequest(request)) {
		throw InternalException("Invalid compiler request");
	}
#ifdef SELFEVOL_JITLINK_BUDGET
	static_assert(std::is_trivially_copyable<typename EMITTER::Request>::value, "Invalid compiler request");
	if (target.pages.budget) {
		InstallIsolated(target.jit, &request, sizeof(request), EMITTER::FORMAT, *target.pages.budget);
		return;
	}
#endif
	EMITTER emitter(request);
	emitter.Install(target);
}
} // namespace llvm_backend
} // namespace selfevol
} // namespace duckdb
