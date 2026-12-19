#include "llvm_module.hpp"
#include <spawn.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cerrno>

namespace duckdb {
namespace selfevol {
namespace llvm_backend {
namespace {
struct PrivateFile {
	PrivateFile() : fd(memfd_create("selfevol", MFD_CLOEXEC)) {
		if (fd < 3) {
			if (fd >= 0) {
				close(fd);
			}
			throw IOException("Cannot allocate private LLVM transfer file");
		}
	}
	~PrivateFile() {
		close(fd);
	}
	PrivateFile(const PrivateFile &) = delete;
	const int32_t fd;
};
void RunCompiler(LLVMOrcLLJITRef jit, const PrivateFile &input, JitPageBudget &budget, string format) {
	constexpr idx_t max_bytes = 1024 * 1024;
	PrivateFile output;
	string executable = SELFEVOL_COMPILER_PATH;
	auto limit = std::to_string(budget.compiler_bytes);
	string triple = LLVMOrcLLJITGetTripleString(jit);
	string layout = LLVMOrcLLJITGetDataLayoutStr(jit);
	char *args[] = {executable.data(), limit.data(), format.data(), triple.data(), layout.data(), nullptr};
	char *environment[] = {nullptr};
	posix_spawn_file_actions_t actions;
	if (posix_spawn_file_actions_init(&actions)) {
		throw IOException("Cannot initialize LLVM worker descriptors");
	}
	pid_t pid;
	auto failed = posix_spawn_file_actions_adddup2(&actions, input.fd, STDIN_FILENO) ||
	              posix_spawn_file_actions_adddup2(&actions, output.fd, STDOUT_FILENO) ||
	              posix_spawn_file_actions_addclosefrom_np(&actions, 3) ||
	              posix_spawn(&pid, executable.c_str(), &actions, nullptr, args, environment);
	posix_spawn_file_actions_destroy(&actions);
	if (failed) {
		throw IOException("Cannot start isolated LLVM compiler");
	}
	int32_t status = 0;
	struct rusage usage {};
	pid_t result;
	do {
		result = wait4(pid, &status, 0, &usage);
	} while (result < 0 && errno == EINTR);
	if (result != pid) {
		throw IOException("Cannot collect isolated LLVM compiler");
	}
	budget.last_worker_rss = idx_t(usage.ru_maxrss) * 1024;
	if (!WIFEXITED(status) || WEXITSTATUS(status) == 2) {
		throw OutOfMemoryException("LLVM compiler budget or worker failure (status %d)", status);
	}
	struct stat info {};
	if (WEXITSTATUS(status) || fstat(output.fd, &info) || info.st_size <= 0 || idx_t(info.st_size) > max_bytes) {
		throw IOException("Invalid isolated LLVM output (status %d)", status);
	}
	string object(info.st_size, '\0');
	if (pread(output.fd, object.data(), object.size(), 0) != info.st_size) {
		throw IOException("Incomplete LLVM object");
	}
	auto buffer = LLVMCreateMemoryBufferWithMemoryRangeCopy(object.data(), object.size(), "kernel");
	CheckLLVM(LLVMOrcLLJITAddObjectFile(jit, LLVMOrcLLJITGetMainJITDylib(jit), buffer));
}
} // namespace

void InstallIsolated(LLVMOrcLLJITRef jit, const void *request, idx_t size, const char *format, JitPageBudget &budget) {
	PrivateFile input;
	if (!size || size > budget.request_bytes || size > (1 << 20) || write(input.fd, request, size) != ssize_t(size)) {
		throw IOException("Cannot transfer bounded compiler request");
	}
	RunCompiler(jit, input, budget, format);
}
} // namespace llvm_backend
} // namespace selfevol
} // namespace duckdb
