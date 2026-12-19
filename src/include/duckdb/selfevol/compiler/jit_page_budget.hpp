#pragma once
#include "duckdb/common/common.hpp"
#include <atomic>

namespace duckdb {
namespace selfevol {

//! Page-rounded JITLink segment reservations. Finalization scratch stays charged until module disposal.
struct JitPageBudget {
	explicit JitPageBudget(idx_t limit_p, idx_t compiler_limit = 512ULL << 20, idx_t request_limit = 1 << 20)
	    : limit(limit_p), compiler_bytes(compiler_limit), request_bytes(request_limit) {
	}
	const idx_t limit;
	const idx_t compiler_bytes;
	const idx_t request_bytes;
	std::atomic<idx_t> last_worker_rss {0};
	std::atomic<idx_t> reserved {0};
};

struct JitPageReservation {
	explicit JitPageReservation(shared_ptr<JitPageBudget> budget_p) : budget(std::move(budget_p)) {
	}
	bool Reserve(idx_t permanent, idx_t temporary) {
		auto current = budget->reserved.load();
		do {
			if (permanent > budget->limit - current || temporary > budget->limit - current - permanent) {
				denied = true;
				return false;
			}
		} while (!budget->reserved.compare_exchange_weak(current, current + permanent + temporary));
		held += permanent + temporary;
		return true;
	}
	shared_ptr<JitPageBudget> budget;
	std::atomic<idx_t> held {0};
	std::atomic<bool> denied {false};
};
} // namespace selfevol
} // namespace duckdb
