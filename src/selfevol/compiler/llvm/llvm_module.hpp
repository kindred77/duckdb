#pragma once
#include "duckdb/common/exception.hpp"
#include "module_pipeline.hpp"
#include <llvm-c/Core.h>
#include <llvm-c/Orc.h>

namespace duckdb {
namespace selfevol {
namespace llvm_backend {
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
		auto failed = !ValidModule(ir, &message);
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
};
} // namespace llvm_backend
} // namespace selfevol
} // namespace duckdb
