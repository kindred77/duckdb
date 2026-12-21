#include "image_cache.hpp"

namespace duckdb {
namespace selfevol {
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

} // namespace selfevol
} // namespace duckdb
