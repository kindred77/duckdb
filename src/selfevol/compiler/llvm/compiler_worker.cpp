// Linux test-bundle helper. Input and output are private anonymous files.
#include "aggregate_emitter.hpp"
#include "byte_equality_emitter.hpp"
#include "linked_image.hpp"
#include "filter_emitter.hpp"
#include "projection_emitter.hpp"
#include "region_emitter.hpp"
#include <cstring>
#include <type_traits>
#include <llvm-c/Core.h>
#include <llvm-c/Analysis.h>
#include <llvm-c/TargetMachine.h>
#include <llvm-c/Transforms/PassBuilder.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdlib>

namespace {
using namespace duckdb::selfevol::llvm_backend;
constexpr size_t max_bytes = LinkTarget::LIMIT;
bool Limit(int resource, rlim_t bytes) {
	rlimit limit {bytes, bytes};
	return setrlimit(resource, &limit) == 0;
}
bool Valid(LLVMModuleRef module) {
	return !LLVMVerifyModule(module, LLVMReturnStatusAction, nullptr);
}
template <class EMITTER>
int CompileRequest(const struct stat &info, const LinkTarget &destination) {
	typename EMITTER::Request request {};
	if (size_t(info.st_size) != sizeof(destination) + sizeof(request) ||
	    pread(STDIN_FILENO, &request, sizeof(request), sizeof(destination)) != sizeof(request) ||
	    !EMITTER::ValidRequest(request)) {
		return 3;
	}
	EMITTER emitter(request);
	auto module = emitter.ir;
	auto triple = LLVMGetDefaultTargetTriple();
	LLVMSetTarget(module, triple);
	if (!Valid(module) || LLVMInitializeNativeTarget() || LLVMInitializeNativeAsmPrinter()) {
		return 5;
	}
	LLVMTargetRef target = nullptr;

	char *message = nullptr;
	if (LLVMGetTargetFromTriple(triple, &target, &message)) {
		return 6;
	}
	auto machine = LLVMCreateTargetMachine(target, triple, LLVMGetHostCPUName(), LLVMGetHostCPUFeatures(),
	                                       LLVMCodeGenLevelDefault, LLVMRelocPIC, LLVMCodeModelJITDefault);
	if (!machine) {
		return 6;
	}
	LLVMSetModuleDataLayout(module, LLVMCreateTargetDataLayout(machine));
	// These emitters already supply their own compact loops. Skip the extra loop pipeline.
	const char *pipeline = "default<O2>";
	if constexpr (std::is_same_v<EMITTER, FilterEmitter>) {
		if (request.shape == FilterRequest::Shape::SMALL_SET && request.eager_only &&
		    request.variant == duckdb::selfevol::SetVariant::LINEAR) {
			pipeline = "function(mem2reg,simplifycfg,loop-mssa(licm),loop-vectorize)";
		}
	}
	if constexpr (std::is_same_v<EMITTER, AggregateEmitter>) {
		if (request == AggregateEmitter::Request::TOP_KEYS) {
			pipeline = "function(instcombine,simplifycfg,early-cse,loop-vectorize)";
		}
	}
	if constexpr (std::is_same_v<EMITTER, RegionEmitter>) {
		if (!request.selection && request.outputs == 1 &&
		    request.nodes[request.roots[0]].kind == RegionRequest::Kind::CASE_WHEN) {
			pipeline = "function(instcombine,simplifycfg,early-cse)";
		}
	}
	if (LLVMRunPasses(module, pipeline, nullptr, LLVMCreatePassBuilderOptions()) || !Valid(module)) {
		return 7;
	}
	LLVMMemoryBufferRef object = nullptr;
	if (LLVMTargetMachineEmitToMemoryBuffer(machine, module, LLVMObjectFile, &message, &object)) {
		return 8;
	}
	auto size = LLVMGetBufferSize(object);
	if (!size || size > max_bytes) {
		return 9;
	}
	// The one-shot process owns the entire LLVM arena.
	return LinkKernel(destination, LLVMGetBufferStart(object), size);
}
} // namespace

int main(int argc, char **argv) {
	alarm(15);
	if (argc != 4 || std::strcmp(argv[3], "linked-v17") != 0 || !Limit(RLIMIT_CORE, 0) ||
	    !Limit(RLIMIT_FSIZE, max_bytes + sizeof(LinkedImage))) {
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
	LinkTarget destination {};
	if (pread(STDIN_FILENO, &destination, sizeof(destination), 0) != sizeof(destination) || !destination.address ||
	    destination.address % getpagesize() || !destination.capacity || destination.capacity > max_bytes ||
	    destination.capacity % getpagesize() || destination.address > UINT64_MAX - destination.capacity) {
		return 3;
	}
	if (std::strcmp(argv[2], ByteEqualityEmitter::FORMAT) == 0) {
		return CompileRequest<ByteEqualityEmitter>(info, destination);
	}
	if (std::strcmp(argv[2], RegionEmitter::FORMAT) == 0) {
		return CompileRequest<RegionEmitter>(info, destination);
	}
	if (std::strcmp(argv[2], ProjectionEmitter::FORMAT) == 0) {
		return CompileRequest<ProjectionEmitter>(info, destination);
	}
	if (std::strcmp(argv[2], FilterEmitter::FORMAT) == 0) {
		return CompileRequest<FilterEmitter>(info, destination);
	}
	if (std::strcmp(argv[2], AggregateEmitter::FORMAT) == 0) {
		return CompileRequest<AggregateEmitter>(info, destination);
	}
	return 3;
}
