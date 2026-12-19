#include "duckdb/selfevol/compiler/jit_page_budget.hpp"
#include <llvm-c/LLJIT.h>
#include <llvm/ExecutionEngine/Orc/ObjectLinkingLayer.h>
#include <llvm/Support/Process.h>

namespace duckdb {
namespace selfevol {
namespace llvm_backend {
namespace {
class BudgetedMemoryManager final : public llvm::jitlink::InProcessMemoryManager {
public:
	BudgetedMemoryManager(JitPageReservation &reservation_p, uint64_t page_size_p)
	    : InProcessMemoryManager(page_size_p), reservation(reservation_p), page_size(page_size_p) {
	}
	void allocate(const llvm::jitlink::JITLinkDylib *dylib, llvm::jitlink::LinkGraph &graph,
	              OnAllocatedFunction done) override {
		llvm::jitlink::BasicLayout layout(graph);
		auto sizes = layout.getContiguousPageBasedLayoutSizes(page_size);
		if (!sizes) {
			done(sizes.takeError());
			return;
		}
		if (!reservation.Reserve(sizes->StandardSegs, sizes->FinalizeSegs)) {
			done(llvm::make_error<llvm::StringError>("JIT page budget exhausted", llvm::inconvertibleErrorCode()));
			return;
		}
		InProcessMemoryManager::allocate(dylib, graph, std::move(done));
	}

private:
	JitPageReservation &reservation;
	uint64_t page_size;
};
} // namespace

LLVMOrcLLJITBuilderRef BudgetedBuilder(JitPageReservation &reservation) {
	auto builder = LLVMOrcCreateLLJITBuilder();
	LLVMOrcLLJITBuilderSetObjectLinkingLayerCreator(
	    builder,
	    [](void *opaque, LLVMOrcExecutionSessionRef session, const char *) {
		    auto &pages = *static_cast<JitPageReservation *>(opaque);
		    auto manager = std::make_unique<BudgetedMemoryManager>(pages, llvm::sys::Process::getPageSizeEstimate());
		    auto &es = *reinterpret_cast<llvm::orc::ExecutionSession *>(session);
		    return reinterpret_cast<LLVMOrcObjectLayerRef>(new llvm::orc::ObjectLinkingLayer(es, std::move(manager)));
	    },
	    &reservation);
	return builder;
}
} // namespace llvm_backend
} // namespace selfevol
} // namespace duckdb
