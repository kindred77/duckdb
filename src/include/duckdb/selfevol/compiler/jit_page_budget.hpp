#pragma once
#include "duckdb/common/common.hpp"
#include <atomic>

namespace duckdb {
namespace selfevol {

//! Host mappings and constant data share a per-instance byte limit.
struct JitPageBudget {
	explicit JitPageBudget(idx_t limit_p, idx_t compiler_limit = 512ULL << 20, idx_t request_limit = 1 << 20)
	    : limit(limit_p), compiler_bytes(compiler_limit), request_bytes(request_limit) {
	}
	const idx_t limit;
	const idx_t compiler_bytes;
	const idx_t request_bytes;
	std::atomic<idx_t> last_worker_rss {0};
	std::atomic<uint64_t> worker_cpu_ns {0};
	std::atomic<idx_t> reserved {0};
};

struct JitPageReservation {
	explicit JitPageReservation(shared_ptr<JitPageBudget> budget_p) : budget(std::move(budget_p)) {
	}
	void Release(idx_t bytes) {
		held -= bytes;
		budget->reserved -= bytes;
	}
	bool Reserve(idx_t bytes) {
		auto current = budget->reserved.load();
		do {
			if (bytes > budget->limit - current) {
				return false;
			}
		} while (!budget->reserved.compare_exchange_weak(current, current + bytes));
		held += bytes;
		return true;
	}
	shared_ptr<JitPageBudget> budget;
	std::atomic<idx_t> held {0};
};
} // namespace selfevol
} // namespace duckdb
