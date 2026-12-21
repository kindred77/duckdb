#pragma once
#include "duckdb/selfevol/compiler/jit_page_budget.hpp"
#include "duckdb/common/exception.hpp"
#ifdef SELFEVOL_JITLINK_BUDGET
#include "linked_image.hpp"
#endif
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

struct JitOwner {
	JitPageReservation pages;
	LLVMOrcLLJITRef jit = nullptr;
#ifdef SELFEVOL_JITLINK_BUDGET
	LinkTarget mapping {};
	LinkedImage image;
	void InstallIsolated(const void *request, idx_t size, const char *format);
	void ReleaseImage() noexcept;
#endif

	explicit JitOwner(shared_ptr<JitPageBudget> budget) : pages(std::move(budget)) {
		if (pages.budget) {
#ifdef SELFEVOL_JITLINK_BUDGET
			return;
#else
			throw NotImplementedException("JIT page budget unavailable");
#endif
		}
		static const bool ready = !LLVMInitializeNativeTarget() && !LLVMInitializeNativeAsmPrinter();
		if (!ready) {
			throw InternalException("LLVM target unavailable");
		}
		CheckLLVM(LLVMOrcCreateLLJIT(&jit, nullptr));
	}

	LLVMOrcExecutorAddress Lookup(const char *name) const {
#ifdef SELFEVOL_JITLINK_BUDGET
		if (pages.budget) {
			for (idx_t i = 0; i < LinkedImage::COUNT; i++) {
				if (image.entries[i] && std::strcmp(name, LinkedImage::NAMES[i]) == 0) {
					return mapping.address + image.entries[i] - 1;
				}
			}
			throw InternalException("Missing linked kernel entry: %s", name);
		}
#endif
		LLVMOrcExecutorAddress address = 0;
		CheckLLVM(LLVMOrcLLJITLookup(jit, &address, name));
		return address;
	}
	JitOwner(const JitOwner &) = delete;
	JitOwner &operator=(const JitOwner &) = delete;
	~JitOwner() {
#ifdef SELFEVOL_JITLINK_BUDGET
		if (pages.budget) {
			ReleaseImage();
		}
#endif
		if (jit) {
			if (auto error = LLVMOrcDisposeLLJIT(jit)) {
				LLVMConsumeError(error);
			}
		}
	}
};

struct IRModule {
	explicit IRModule(const char *name) : ir(LLVMModuleCreateWithNameInContext(name, context)) {
	}
	IRModule(const IRModule &) = delete;
	IRModule &operator=(const IRModule &) = delete;
#ifdef SELFEVOL_LLVM_CONTEXT_TRANSFER
	LLVMContextRef context = LLVMContextCreate();
	LLVMOrcThreadSafeContextRef owner = LLVMOrcCreateNewThreadSafeContextFromLLVMContext(context);
#else
	LLVMOrcThreadSafeContextRef owner = LLVMOrcCreateNewThreadSafeContext();
	LLVMContextRef context = LLVMOrcThreadSafeContextGetContext(owner);
#endif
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
		if (target.pages.budget) {
			throw InternalException("Budgeted compilation requires an isolated worker");
		}
		auto jit = target.jit;
		LLVMSetTarget(ir, LLVMOrcLLJITGetTripleString(jit));
		LLVMSetDataLayout(ir, LLVMOrcLLJITGetDataLayoutStr(jit));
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

template <class EMITTER>
void CompileKernel(JitOwner &target, const typename EMITTER::Request &request) {
	if (!EMITTER::ValidRequest(request)) {
		throw InternalException("Invalid compiler request");
	}
#ifdef SELFEVOL_JITLINK_BUDGET
	static_assert(std::is_trivially_copyable<typename EMITTER::Request>::value, "Invalid compiler request");
	if (target.pages.budget) {
		target.InstallIsolated(&request, sizeof(request), EMITTER::FORMAT);
		return;
	}
#endif
	EMITTER emitter(request);
	emitter.Install(target);
}
} // namespace llvm_backend
} // namespace selfevol
} // namespace duckdb
