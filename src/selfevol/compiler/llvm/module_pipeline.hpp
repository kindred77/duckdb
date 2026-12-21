#pragma once
#include <llvm-c/Analysis.h>
#include <llvm-c/Transforms/PassBuilder.h>

namespace duckdb {
namespace selfevol {
namespace llvm_backend {

//! Both backends verify before and after optimization. Only the host needs diagnostics.
inline bool ValidModule(LLVMModuleRef module, char **message = nullptr) {
	return !LLVMVerifyModule(module, LLVMReturnStatusAction, message);
}

//! Caller consumes the returned error, including on the worker's early exit path.
inline LLVMErrorRef RunPipeline(LLVMModuleRef module, const char *pipeline) {
	auto options = LLVMCreatePassBuilderOptions();
	auto error = LLVMRunPasses(module, pipeline, nullptr, options);
	LLVMDisposePassBuilderOptions(options);
	return error;
}

} // namespace llvm_backend
} // namespace selfevol
} // namespace duckdb
