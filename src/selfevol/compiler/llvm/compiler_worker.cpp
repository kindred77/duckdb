// Linux test-bundle helper. Input and output are private anonymous files.
#include "projection_emitter.hpp"
#include <cstring>
#include <optional>
#include <llvm-c/Core.h>
#include <llvm-c/Analysis.h>
#include <llvm-c/BitReader.h>
#include <llvm-c/TargetMachine.h>
#include <llvm-c/Transforms/PassBuilder.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdlib>
#include <vector>

namespace {
bool Limit(int resource, rlim_t bytes) {
	rlimit limit {bytes, bytes};
	return setrlimit(resource, &limit) == 0;
}
bool Valid(LLVMModuleRef module) {
	return !LLVMVerifyModule(module, LLVMReturnStatusAction, nullptr);
}
} // namespace

int main(int argc, char **argv) {
	alarm(15);
	constexpr size_t max_bytes = 1024 * 1024;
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
	std::vector<char> data(info.st_size);
	if (pread(STDIN_FILENO, data.data(), data.size(), 0) != info.st_size) {
		return 4;
	}
	using namespace duckdb::selfevol;
	LLVMModuleRef module = nullptr;
	std::optional<llvm_backend::ProjectionEmitter> projection;
	if (std::strcmp(argv[2], "projection-v1") == 0) {
		if (data.size() != 1) {
			return 3;
		}
		auto operation = static_cast<SuboperatorType>(static_cast<uint8_t>(data.front()));
		if (operation != SuboperatorType::DATE_TRUNC_MONTH && operation != SuboperatorType::MULTIPLY_DOUBLE) {
			return 3;
		}
		projection.emplace(operation);
		module = projection->ir;
		LLVMSetTarget(module, argv[3]);
		LLVMSetDataLayout(module, argv[4]);
	} else if (std::strcmp(argv[2], "bitcode-v1") == 0) {
		auto buffer = LLVMCreateMemoryBufferWithMemoryRange(data.data(), data.size(), "kernel", false);
		if (LLVMParseBitcode2(buffer, &module)) {
			return 5;
		}
	} else {
		return 3;
	}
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
