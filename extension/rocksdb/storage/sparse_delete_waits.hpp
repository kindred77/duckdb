#pragma once

#include "duckdb/rocksdb/storage_domain.hpp"
#include <array>
#include <chrono>

namespace duckdb::rocks_storage {

// Only the domain's maintenance worker touches the slots. No transaction or snapshot is retained.
class SparseDeleteWaits {
public:
	using Clock = std::chrono::steady_clock;
	using Time = Clock::time_point;
	static constexpr idx_t CAPACITY = 64;

	void BeginCandidate(TableId table, Time now) {
		yield = table == yield_table && now < yield_until;
		deferred = false;
	}

	void ContendedRewrite(TableId table, Time now) {
		yield_table = table;
		yield_until = now + std::chrono::milliseconds(150);
	}

	bool YieldRewrite() {
		deferred = yield;
		return deferred;
	}

	Time RetryAt() const {
		return deferred ? yield_until : Time::max();
	}

	bool Defer(const RowGroupCompactionCandidate &key, uint64_t rows, uint64_t deleted, Time now) {
		if (!deleted || deleted >= rows / 100 + (rows % 100 != 0)) {
			return false;
		}
		optional_ptr<Slot> free_slot;
		for (auto &slot : slots) {
			if (Matches(slot, key)) {
				slot.seen = true;
				slot.revisit = false;
				return now < slot.deadline;
			}
			if (!free_slot && !slot.key.row_group_id) {
				free_slot = &slot;
			}
		}
		if (!free_slot) {
			return false;
		}
		*free_slot = {key, now + std::chrono::seconds(10), true};
		return true;
	}

	void Published(const RowGroupCompactionCandidate &key) {
		for (auto &slot : slots) {
			if (Matches(slot, key)) {
				slot = {};
				return;
			}
		}
	}

	bool EndPass() {
		bool revisit = false;
		for (auto &slot : slots) {
			if (!slot.seen) {
				slot = {};
			} else if (slot.revisit) {
				// The slot expired after the cursor had already passed this group.
				revisit = true;
			}
			slot.seen = false;
		}
		return revisit;
	}

	// Expired entries stay eligible even if the pass resumes partway through the directory.
	void Expire(Time now) {
		for (auto &slot : slots) {
			if (slot.deadline != Time {} && slot.deadline <= now) {
				slot.revisit = slot.seen;
				slot.deadline = {};
			}
		}
	}

	Time NextWake() const {
		auto next = Time::max();
		for (const auto &slot : slots) {
			if (slot.deadline != Time {} && slot.deadline < next) {
				next = slot.deadline;
			}
		}
		return next;
	}

private:
	TableId yield_table = 0;
	Time yield_until {};
	bool yield = false;
	bool deferred = false;
	struct Slot {
		RowGroupCompactionCandidate key {};
		Time deadline {};
		bool seen = false;
		bool revisit = false;
	};
	static bool Matches(const Slot &slot, const RowGroupCompactionCandidate &key) {
		return slot.key.table_id == key.table_id && slot.key.tablet_id == key.tablet_id &&
		       slot.key.row_group_id == key.row_group_id;
	}
	std::array<Slot, CAPACITY> slots {};
};

} // namespace duckdb::rocks_storage
