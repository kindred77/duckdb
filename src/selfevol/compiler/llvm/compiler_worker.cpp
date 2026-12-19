// Linux test-bundle helper. Input and output are private anonymous files.
#include "aggregate_emitter.hpp"
#include "filter_emitter.hpp"
#include "projection_emitter.hpp"
#include <cstring>
#include <llvm-c/Core.h>
#include <llvm-c/Analysis.h>
#include <llvm-c/TargetMachine.h>
#include <llvm-c/Transforms/PassBuilder.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdlib>

namespace {
constexpr size_t max_bytes = 1024 * 1024;
bool Limit(int resource, rlim_t bytes) {
	rlimit limit {bytes, bytes};
	return setrlimit(resource, &limit) == 0;
}
bool Valid(LLVMModuleRef module) {
	return !LLVMVerifyModule(module, LLVMReturnStatusAction, nullptr);
}
template <class EMITTER>
int CompileRequest(const struct stat &info, char **argv) {
	typename EMITTER::Request request {};
	if (size_t(info.st_size) != sizeof(request) || pread(STDIN_FILENO, &request, sizeof(request), 0) != info.st_size ||
	    !EMITTER::ValidRequest(request)) {
		return 3;
	}
	EMITTER emitter(request);
	auto module = emitter.ir;
	LLVMSetTarget(module, argv[3]);
	LLVMSetDataLayout(module, argv[4]);
	if (!Valid(module) || LLVMInitializeNativeTarget() || LLVMInitializeNativeAsmPrinter()) {
		return 5;
	}
	LLVMTargetRef target = nullptr;
	auto triple = LLVMGetTarget(module);
	char *message = nullptr;
	if (LLVMGetTargetFromTriple(triple, &target, &message)) {
		return 6;
	}
	auto machine = LLVMCreateTargetMachine(target, triple, LLVMGetHostCPUName(), LLVMGetHostCPUFeatures(),
	                                       LLVMCodeGenLevelDefault, LLVMRelocPIC, LLVMCodeModelJITDefault);
	if (!machine || LLVMRunPasses(module, "default<O2>", nullptr, LLVMCreatePassBuilderOptions()) || !Valid(module)) {
		return 7;
	}
	LLVMMemoryBufferRef object = nullptr;
	if (LLVMTargetMachineEmitToMemoryBuffer(machine, module, LLVMObjectFile, &message, &object)) {
		return 8;
	}
	auto size = LLVMGetBufferSize(object);
	if (!size || size > max_bytes || write(STDOUT_FILENO, LLVMGetBufferStart(object), size) != ssize_t(size)) {
		return 9;
	}
	// The one-shot process owns the entire LLVM arena.
	return 0;
}
} // namespace

int main(int argc, char **argv) {
	alarm(15);
	if (argc != 5 || !Limit(RLIMIT_CORE, 0) || !Limit(RLIMIT_FSIZE, max_bytes)) {
		return 1;
	}
	auto bytes = std::strtoull(argv[1], nullptr, 10);
	if (!Limit(RLIMIT_AS, bytes) || bytes < max_bytes) {
		return 2;
	}
	struct stat info {};
	if (fstat(STDIN_FILENO, &info) || info.st_size <= 0 || size_t(info.st_size) > max_bytes) {
		return 3;
	}
	using namespace duckdb::selfevol::llvm_backend;
	if (std::strcmp(argv[2], ProjectionEmitter::FORMAT) == 0) {
		return CompileRequest<ProjectionEmitter>(info, argv);
	}
	if (std::strcmp(argv[2], FilterEmitter::FORMAT) == 0) {
		return CompileRequest<FilterEmitter>(info, argv);
	}
	if (std::strcmp(argv[2], SumEmitter::FORMAT) == 0) {
		return CompileRequest<SumEmitter>(info, argv);
	}
	return 3;
}
