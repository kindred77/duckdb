#include "linked_image.hpp"
#include <llvm/ExecutionEngine/JITLink/JITLink.h>
#include <llvm/ExecutionEngine/JITLink/JITLinkMemoryManager.h>
#include <llvm/Support/MathExtras.h>
#include <unistd.h>

namespace duckdb {
namespace selfevol {
namespace llvm_backend {
namespace {
using namespace llvm;
using namespace llvm::jitlink;
using namespace llvm::orc;

Error LinkError(const char *message) {
	return make_error<StringError>(message, inconvertibleErrorCode());
}

class ImageMemory final : public JITLinkMemoryManager {
public:
	explicit ImageMemory(LinkTarget target) : target(target) {
	}
	struct Pending final : InFlightAlloc {
		explicit Pending(LinkGraph &graph) : graph(graph) {
		}
		void abandon(OnAbandonedFunction done) override {
			done(Error::success());
		}
		void finalize(OnFinalizedFunction done) override {
			if (!graph.allocActions().empty()) {
				done(LinkError("Unexpected kernel allocation action"));
				return;
			}
			done(FinalizedAlloc());
		}
		LinkGraph &graph;
	};

	void allocate(const JITLinkDylib *, LinkGraph &graph, OnAllocatedFunction done) override {
		BasicLayout layout(graph);
		auto sizes = layout.getContiguousPageBasedLayoutSizes(page);
		if (!sizes) {
			done(sizes.takeError());
			return;
		}
		if (sizes->total() > target.capacity || sizes->FinalizeSegs || !sizes->total()) {
			over_limit = sizes->total() > target.capacity;
			done(LinkError("Invalid kernel layout size"));
			return;
		}
		data.resize(sizes->total());
		// All fixups use the reserved executor address. Working memory stays in this process.
		const auto rx = MemProt::Read | MemProt::Exec;
		for (auto permissions : {rx, MemProt::Read}) {
			for (auto &item : layout.segments()) {
				auto &segment = item.second;
				if (item.first.getMemProt() != permissions) {
					continue;
				}
				auto size = alignTo(segment.ContentSize + segment.ZeroFillSize, page);
				if (size > data.size() - image.size) {
					done(LinkError("Invalid kernel segment"));
					return;
				}
				segment.Addr = ExecutorAddr(target.address + image.size);
				segment.WorkingMem = data.data() + image.size;
				image.size += size;
			}
			if (permissions == rx) {
				image.executable = image.size;
			}
		}
		if (image.size != data.size() || !image.executable) {
			done(LinkError("Unsupported kernel page permissions"));
			return;
		}
		if (auto error = layout.apply()) {
			done(std::move(error));
			return;
		}
		done(std::make_unique<Pending>(graph));
	}

	void deallocate(std::vector<FinalizedAlloc>, OnDeallocatedFunction done) override {
		done(Error::success());
	}

	const LinkTarget target;
	const uint64_t page = getpagesize();
	LinkedImage image;
	std::vector<char> data;
	bool finished = false;
	bool over_limit = false;
};

class ImageContext final : public JITLinkContext {
public:
	explicit ImageContext(ImageMemory &memory) : JITLinkContext(nullptr), memory(memory) {
	}
	JITLinkMemoryManager &getMemoryManager() override {
		return memory;
	}
	void notifyFailed(Error error) override {
		logAllUnhandledErrors(std::move(error), errs(), "Kernel link failed: ");
	}
	void lookup(const LookupMap &, std::unique_ptr<JITLinkAsyncLookupContinuation> continuation) override {
		continuation->run(LinkError("External kernel symbols are unsupported"));
	}
	Error notifyResolved(LinkGraph &graph) override {
		for (auto symbol : graph.defined_symbols()) {
			if (!symbol->hasName() || !symbol->isCallable()) {
				continue;
			}
			for (uint32_t i = 0; i < LinkedImage::COUNT; i++) {
				if (symbol->getName() != LinkedImage::NAMES[i]) {
					continue;
				}
				auto offset = symbol->getAddress().getValue() - memory.target.address;
				if (offset >= memory.image.executable || symbol->getSize() > memory.image.executable - offset ||
				    memory.image.entries[i]) {
					return LinkError("Invalid kernel symbol extent");
				}
				memory.image.entries[i] = offset + 1;
			}
		}
		return Error::success();
	}
	void notifyFinalized(JITLinkMemoryManager::FinalizedAlloc) override {
		memory.finished = true;
	}

private:
	ImageMemory &memory;
};
} // namespace

int32_t LinkKernel(const LinkTarget &target, const char *bytes, uint64_t size) {
	auto graph = createLinkGraphFromObject(MemoryBufferRef(StringRef(bytes, size), "kernel"));
	if (!graph) {
		consumeError(graph.takeError());
		return 10;
	}
	ImageMemory memory(target);
	link(std::move(*graph), std::make_unique<ImageContext>(memory));
	if (!memory.finished || !memory.image.Valid(target.capacity, memory.page)) {
		return memory.over_limit ? 11 : 10;
	}
	if (write(STDOUT_FILENO, &memory.image, sizeof(memory.image)) != sizeof(memory.image) ||
	    write(STDOUT_FILENO, memory.data.data(), memory.image.size) != memory.image.size) {
		return 9;
	}
	return 0;
}
} // namespace llvm_backend
} // namespace selfevol
} // namespace duckdb
