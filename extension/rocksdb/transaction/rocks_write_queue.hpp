#pragma once

#include "../storage/storage_reservation.hpp"
#include "duckdb/common/exception/transaction_exception.hpp"
#include "duckdb/common/string_util.hpp"
#include <chrono>
#include <condition_variable>
#include <list>
#include <map>
#include <mutex>
#include <thread>

namespace duckdb {
namespace rocks_storage {

struct RocksWriteCoordinator {
	explicit RocksWriteCoordinator(BufferManager &manager) : metadata(manager, 0) {
	}
	void CheckNestedWrite() const {
		if (executing_threads.count(std::this_thread::get_id())) {
			throw TransactionException("A nested Rocks write cannot wait for its own active statement");
		}
	}
	std::mutex lock;
	std::condition_variable changed;
	bool active = false;
	StorageReservation metadata;
	std::map<std::thread::id, idx_t> executing_threads;
};

// One queue registry per storage domain. Keys must already be resolved and normalized.
class RocksWriteQueue {
public:
	class Ticket;

private:
	using Key = std::pair<string, string>;
	using Waiters = std::list<reference<Ticket>>;
	using Tables = std::map<Key, Waiters>;
	struct BlockedWriter {
		Ticket &ticket;
		idx_t visited = 0;
		optional_ptr<BlockedWriter> next;
	};
	using Blocked = std::map<std::thread::id, BlockedWriter>;
	std::mutex lock;
	Tables tables;
	Blocked blocked;
	idx_t traversal = 0;

public:
	class Ticket {
	public:
		Ticket(RocksWriteQueue &queue, BufferManager &manager, const string &schema, const string &table)
		    : budget(manager, Charge(schema, table)), queue(queue) {
			std::lock_guard<std::mutex> guard(queue.lock);
			group = queue.tables.try_emplace(Key(schema, table)).first;
			auto &waiters = group->second;
			try {
				position = waiters.emplace(waiters.end(), *this);
			} catch (...) {
				if (waiters.empty()) {
					queue.tables.erase(group);
				}
				throw;
			}
		}
		Ticket(const Ticket &) = delete;
		Ticket &operator=(const Ticket &) = delete;
		~Ticket() {
			std::lock_guard<std::mutex> guard(queue.lock);
			auto &waiters = group->second;
			const bool head = position == waiters.begin();
			waiters.erase(position);
			if (waiters.empty()) {
				queue.tables.erase(group);
			} else if (head) {
				waiters.front().get().ready.notify_one();
			}
		}

		void CheckTarget(const RocksWriteQueue &target, const string &schema, const string &table) const {
			if (&target != &queue || !StringUtil::CIEquals(group->first.first, schema) ||
			    !StringUtil::CIEquals(group->first.second, table)) {
				throw TransactionException("Rocks write target changed during table admission");
			}
		}

		void SetOwner(const shared_ptr<RocksWriteCoordinator> &coordinator) {
			std::lock_guard<std::mutex> guard(queue.lock);
			D_ASSERT(position == group->second.begin() && !owner);
			owner = coordinator;
		}

		// Report contention so callers can refresh search-path decisions after waiting.
		template <class CHECK>
		bool Wait(CHECK check) {
			check();
			std::unique_lock<std::mutex> guard(queue.lock);
			if (position == group->second.begin()) {
				return false;
			}
			const auto entry = queue.blocked.emplace(std::this_thread::get_id(), BlockedWriter {*this});
			if (!entry.second) {
				throw TransactionException("A nested Rocks write cannot wait for its own active statement");
			}
			try {
				while (position != group->second.begin()) {
					CheckDependencies();
					ready.wait_for(guard, std::chrono::milliseconds(25));
					guard.unlock();
					check();
					guard.lock();
				}
			} catch (...) {
				if (!guard.owns_lock()) {
					guard.lock();
				}
				queue.blocked.erase(entry.first);
				throw;
			}
			queue.blocked.erase(entry.first);
			return true;
		}

	private:
		// The queue lock pins the waiters. Follow only active owners, taking one coordinator lock at a time.
		void CheckDependencies() {
			if (++queue.traversal == 0) {
				for (auto &entry : queue.blocked) {
					entry.second.visited = 0;
				}
				++queue.traversal;
			}
			BlockedWriter root {*this};
			optional_ptr<BlockedWriter> tail = root;
			for (optional_ptr<BlockedWriter> current = root; current; current = current->next) {
				auto &owner = current->ticket.group->second.front().get().owner;
				if (!owner) {
					continue;
				}
				std::lock_guard<std::mutex> owner_guard(owner->lock);
				owner->CheckNestedWrite();
				for (const auto &thread : owner->executing_threads) {
					auto found = queue.blocked.find(thread.first);
					if (found == queue.blocked.end() || found->second.visited == queue.traversal) {
						continue;
					}
					auto &dependency = found->second;
					dependency.visited = queue.traversal;
					dependency.next = nullptr;
					tail->next = dependency;
					tail = dependency;
				}
			}
		}

		static idx_t Charge(const string &schema, const string &table) {
			// Include the table, wait list and blocked thread nodes even after the head exits.
			constexpr idx_t fixed = sizeof(Ticket) + sizeof(Tables::value_type) + sizeof(Blocked::value_type) + 320;
			constexpr idx_t limit = (NumericLimits<idx_t>::Maximum() - fixed) / 2;
			RequireStorageCapacity(schema.size() <= limit && table.size() <= limit - schema.size(),
			                       "Write queue key exceeds storage capacity");
			return fixed + 2 * (schema.size() + table.size());
		}
		StorageReservation budget;
		RocksWriteQueue &queue;
		Tables::iterator group;
		Waiters::iterator position;
		std::condition_variable ready;
		shared_ptr<RocksWriteCoordinator> owner;
	};
};

} // namespace rocks_storage
} // namespace duckdb
