#pragma once

#include "../storage/storage_reservation.hpp"
#include "duckdb/common/exception/transaction_exception.hpp"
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
	std::mutex lock;
	Tables tables;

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

		void SetOwner(const shared_ptr<RocksWriteCoordinator> &coordinator) {
			std::lock_guard<std::mutex> guard(queue.lock);
			D_ASSERT(position == group->second.begin() && !owner);
			owner = coordinator;
		}

		// Report contention so callers can refresh search-path decisions after waiting.
		template <class CHECK>
		bool Wait(CHECK check) {
			bool waited = false;
			for (;;) {
				check();
				std::unique_lock<std::mutex> guard(queue.lock);
				if (position == group->second.begin()) {
					return waited;
				}
				const auto &head = group->second.front().get();
				if (head.owner) {
					std::lock_guard<std::mutex> owner_guard(head.owner->lock);
					head.owner->CheckNestedWrite();
				}
				waited = true;
				ready.wait_for(guard, std::chrono::milliseconds(25));
			}
		}

	private:
		static idx_t Charge(const string &schema, const string &table) {
			// Include both container nodes, allocator overhead and key storage even after the head exits.
			constexpr idx_t fixed = sizeof(Ticket) + sizeof(Tables::value_type) + 256;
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
