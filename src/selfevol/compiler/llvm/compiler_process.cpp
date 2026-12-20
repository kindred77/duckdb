#include "llvm_module.hpp"
#include "duckdb/common/optional_idx.hpp"
#include <spawn.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cerrno>
#include <chrono>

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
void RunCompiler(const PrivateFile &input, const PrivateFile &output, JitPageBudget &budget, string format) {
	string executable = SELFEVOL_COMPILER_PATH;
	auto limit = std::to_string(budget.compiler_bytes);
	string protocol = "linked-v17";
	char *args[] = {executable.data(), limit.data(), format.data(), protocol.data(), nullptr};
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
	auto nanos = [](const timeval &value) {
		return uint64_t(value.tv_sec) * 1000000000ULL + uint64_t(value.tv_usec) * 1000ULL;
	};
	budget.worker_cpu_ns += nanos(usage.ru_utime) + nanos(usage.ru_stime);
	auto rss = idx_t(usage.ru_maxrss) * 1024;
	budget.last_worker_rss = MaxValue<idx_t>(rss, budget.last_worker_rss.load());
	if (!WIFEXITED(status) || WEXITSTATUS(status) == 2) {
		throw OutOfMemoryException("LLVM compiler budget or worker failure (status %d)", status);
	}
	if (WEXITSTATUS(status) == 11) {
		throw OutOfMemoryException("JIT page budget exhausted");
	}
	if (WEXITSTATUS(status)) {
		throw IOException("Isolated kernel link failed (status %d)", status);
	}
}
} // namespace

// Keep two small images or one large image. Link fixups are specific to the original address.
struct CachedImage {
	LinkTarget location {};
	LinkedImage header;
	idx_t key_size = 0;
	char format[64] {};
};
struct ImageCache {
	struct Contrast {
		idx_t arity = 0;
		double gain = 0;
		std::chrono::steady_clock::time_point sampled;
	};
	Contrast contrasts[2];
	const bool incremental;
	explicit ImageCache(shared_ptr<JitPageBudget> budget, bool incremental_p)
	    : incremental(incremental_p), charge(std::move(budget)) {
		if (!charge.Reserve(sizeof(ImageCache))) {
			throw OutOfMemoryException("JIT cache budget exhausted");
		}
	}
	~ImageCache() {
		charge.Release(sizeof(ImageCache));
	}
	JitPageReservation charge;
	static constexpr idx_t HALF = 16 * 1024;
	CachedImage slots[2];
	char bytes[2 * HALF];
	idx_t victim = 0;

	optional_idx Find(const char *format, const void *request, idx_t size) const {
		for (idx_t i = 0; i < 2; i++) {
			auto &slot = slots[i];
			if (slot.key_size && slot.key_size == size && std::strcmp(format, slot.format) == 0 &&
			    std::memcmp(request, bytes + i * HALF, size) == 0) {
				return i;
			}
		}
		return optional_idx();
	}
	void Remember(const char *format, const void *request, idx_t size, LinkTarget location, const LinkedImage &header,
	              const void *base) {
		if (size > sizeof(bytes) || header.size > sizeof(bytes) - size ||
		    std::strlen(format) >= sizeof(slots[0].format)) {
			return;
		}
		auto match = Find(format, request, size);
		auto index = match.IsValid() ? match.GetIndex() : victim;
		if (size + header.size > HALF) {
			index = 0;
			slots[1].key_size = 0;
			victim = 0;
		} else {
			victim = 1 - index;
		}
		auto &slot = slots[index];
		auto data = bytes + index * HALF;
		std::memcpy(slot.format, format, std::strlen(format) + 1);
		std::memcpy(data, request, size);
		std::memcpy(data + size, base, header.size);
		slot.key_size = size;
		slot.location = location;
		slot.header = header;
	}
};

} // namespace llvm_backend

shared_ptr<llvm_backend::ImageCache> JitPageBudget::BeginBatch(const shared_ptr<JitPageBudget> &budget,
                                                               bool incremental) {
	lock_guard<mutex> lock(budget->cache_guard);
	if (budget->cache.lock()) {
		throw InvalidInputException("Overlapping compilation batches");
	}
	auto batch = make_shared_ptr<llvm_backend::ImageCache>(budget, incremental);
	budget->cache = batch;
	return batch;
}

shared_ptr<llvm_backend::ImageCache> JitPageBudget::ContrastBatch() {
	lock_guard<mutex> lock(cache_guard);
	auto batch = cache.lock();
	if (!batch || !batch->incremental) {
		return nullptr;
	}
	return batch;
}

bool JitPageBudget::TakeContrast(llvm_backend::ImageCache &batch, idx_t arity, double &gain) {
	lock_guard<mutex> lock(batch.charge.budget->cache_guard);
	for (auto &sample : batch.contrasts) {
		if (sample.arity != arity || !arity) {
			continue;
		}
		sample.arity = 0;
		if (std::chrono::steady_clock::now() - sample.sampled > std::chrono::seconds(30)) {
			return false;
		}
		gain = sample.gain;
		return true;
	}
	return false;
}

void JitPageBudget::StoreContrast(llvm_backend::ImageCache &batch, idx_t arity, double gain) {
	lock_guard<mutex> lock(batch.charge.budget->cache_guard);
	auto &a = batch.contrasts[0];
	auto &b = batch.contrasts[1];
	auto &target = a.arity == arity || (b.arity != arity && (!a.arity || (b.arity && a.sampled <= b.sampled))) ? a : b;
	target.arity = arity;
	target.gain = gain;
	target.sampled = std::chrono::steady_clock::now();
}

namespace llvm_backend {

static void ProtectImage(void *base, const LinkedImage &header) {
	auto data = static_cast<char *>(base);
	__builtin___clear_cache(data, data + header.executable);
	if ((header.size > header.executable &&
	     mprotect(data + header.executable, header.size - header.executable, PROT_READ)) ||
	    mprotect(base, header.executable, PROT_READ | PROT_EXEC)) {
		throw IOException("Cannot finalize isolated kernel image");
	}
}

void JitOwner::ReleaseImage() noexcept {
	if (mapping.capacity && munmap(reinterpret_cast<void *>(mapping.address), mapping.capacity)) {
		// Keep the charge if the OS could not release this mapping.
		return;
	}
	pages.Release(pages.held.load());
}

void JitOwner::InstallIsolated(const void *request, idx_t size, const char *format) {
	auto &budget = *pages.budget;
	if (!size || size > budget.request_bytes || size > LinkTarget::LIMIT - sizeof(mapping)) {
		throw IOException("Cannot transfer bounded compiler request");
	}
	if (mapping.capacity) {
		throw InternalException("Kernel image already installed");
	}
	// Reserve before spawning. JITLink fixes up for this address, never for a worker pointer.
	const idx_t page = getpagesize();
	unique_lock<mutex> lock(budget.cache_guard);
	auto cache = budget.cache.lock();
	auto match = cache ? cache->Find(format, request, size) : optional_idx();
	if (!cache) {
		lock.unlock();
	} else if (match.IsValid()) {
		auto index = match.GetIndex();
		auto &slot = cache->slots[index];
		if (!slot.header.Valid(slot.location.capacity, page)) {
			throw InternalException("Invalid cached kernel");
		}
		auto target = reinterpret_cast<void *>(slot.location.address);
		auto bytes = slot.header.size;
		if (!pages.Reserve(bytes)) {
			throw OutOfMemoryException("JIT page budget exhausted");
		}
		// Never replace another mapping. A busy address requires a fresh link.
		auto mapped = mmap(target, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (mapped == target) {
			mapping = slot.location;
			std::memcpy(mapped, cache->bytes + index * ImageCache::HALF + size, bytes);
			ProtectImage(mapped, slot.header);
			image = slot.header;
			budget.image_hits++;
			return;
		}
		if (mapped != MAP_FAILED && munmap(mapped, bytes)) {
			mapping = {reinterpret_cast<uintptr_t>(mapped), bytes};
			throw IOException("Cannot release unused JIT mapping");
		}
		pages.Release(bytes);
	}
	auto available = MinValue<idx_t>(budget.limit - budget.reserved.load(), LinkTarget::LIMIT);
	auto capacity = available - available % page;
	if (!capacity || !pages.Reserve(capacity)) {
		throw OutOfMemoryException("JIT page budget exhausted");
	}
	auto base = mmap(nullptr, capacity, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (base == MAP_FAILED) {
		throw OutOfMemoryException("Cannot reserve JIT address range");
	}
	mapping = {reinterpret_cast<uintptr_t>(base), capacity};
	PrivateFile input, output;
	if (write(input.fd, &mapping, sizeof(mapping)) != sizeof(mapping) ||
	    write(input.fd, request, size) != ssize_t(size)) {
		throw IOException("Cannot transfer bounded compiler request");
	}
	budget.compilations++;
	RunCompiler(input, output, budget, format);
	struct stat info {};
	LinkedImage header;
	if (fstat(output.fd, &info) || pread(output.fd, &header, sizeof(header), 0) != sizeof(header) ||
	    !header.Valid(capacity, page) || info.st_size != ssize_t(sizeof(header) + header.size)) {
		throw IOException("Invalid isolated kernel image");
	}
	auto data = static_cast<char *>(base);
	if (capacity > header.size) {
		if (munmap(data + header.size, capacity - header.size)) {
			throw IOException("Cannot trim JIT address range");
		}
		mapping.capacity = header.size;
		pages.Release(capacity - header.size);
	}
	if (mprotect(base, header.size, PROT_READ | PROT_WRITE) ||
	    pread(output.fd, base, header.size, sizeof(header)) != header.size) {
		throw IOException("Cannot load isolated kernel image");
	}
	ProtectImage(base, header);
	if (cache) {
		cache->Remember(format, request, size, mapping, header, base);
	}
	image = header;
}
} // namespace llvm_backend
} // namespace selfevol
} // namespace duckdb
