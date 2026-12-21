#pragma once
#include "module_pipeline.hpp"
#include <llvm-c/Core.h>
#include <llvm-c/TargetMachine.h>
#include <memory>

namespace duckdb {
namespace selfevol {
namespace llvm_backend {

using WorkerObject = std::unique_ptr<LLVMOpaqueMemoryBuffer, decltype(&LLVMDisposeMemoryBuffer)>;

//! Preserve worker exit codes. Publish an object only after both verification passes and the size check.
inline int EmitWorkerObject(LLVMModuleRef module, const char *pipeline, size_t limit, WorkerObject &result) {
	using Message = std::unique_ptr<char, decltype(&LLVMDisposeMessage)>;
	result.reset();
	Message triple(LLVMGetDefaultTargetTriple(), LLVMDisposeMessage);
	LLVMSetTarget(module, triple.get());
	if (!ValidModule(module) || LLVMInitializeNativeTarget() || LLVMInitializeNativeAsmPrinter()) {
		return 5;
	}
	LLVMTargetRef target = nullptr;

	char *message = nullptr;
	if (LLVMGetTargetFromTriple(triple.get(), &target, &message)) {
		LLVMDisposeMessage(message);
		return 6;
	}
	Message cpu(LLVMGetHostCPUName(), LLVMDisposeMessage);
	Message features(LLVMGetHostCPUFeatures(), LLVMDisposeMessage);
	std::unique_ptr<LLVMOpaqueTargetMachine, decltype(&LLVMDisposeTargetMachine)> machine(
	    LLVMCreateTargetMachine(target, triple.get(), cpu.get(), features.get(), LLVMCodeGenLevelDefault, LLVMRelocPIC,
	                            LLVMCodeModelJITDefault),
	    LLVMDisposeTargetMachine);
	if (!machine) {
		return 6;
	}
	auto layout = LLVMCreateTargetDataLayout(machine.get());
	LLVMSetModuleDataLayout(module, layout);
	LLVMDisposeTargetData(layout);
	if (auto error = RunPipeline(module, pipeline)) {
		LLVMConsumeError(error);
		return 7;
	}
	if (!ValidModule(module)) {
		return 7;
	}
	LLVMMemoryBufferRef object = nullptr;
	if (LLVMTargetMachineEmitToMemoryBuffer(machine.get(), module, LLVMObjectFile, &message, &object)) {
		LLVMDisposeMessage(message);
		return 8;
	}
	WorkerObject buffer(object, LLVMDisposeMemoryBuffer);
	auto size = LLVMGetBufferSize(object);
	if (!size || size > limit) {
		return 9;
	}
	result = std::move(buffer);
	return 0;
}

} // namespace llvm_backend
} // namespace selfevol
} // namespace duckdb
