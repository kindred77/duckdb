#pragma once

#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/storage/buffer/buffer_pool.hpp"

namespace duckdb {
namespace rocks_storage {

// Explicit storage workspace exhaustion, distinct from host OOM and invalid persisted data.
class StorageWorkspaceCapacityException : public InvalidInputException {
public:
	using InvalidInputException::InvalidInputException;
};

inline void RequireStorageCapacity(bool fits, const char *message) {
	if (!fits) {
		throw StorageWorkspaceCapacityException(message);
	}
}

struct StorageReservation {
	StorageReservation(BufferManager &manager, idx_t bytes) : manager(manager), bytes(bytes) {
		Acquire(manager, bytes);
	}
	~StorageReservation() {
		manager.FreeReservedMemory(bytes);
	}
	StorageReservation(const StorageReservation &) = delete;
	StorageReservation &operator=(const StorageReservation &) = delete;
	void Take(idx_t amount) {
		if (used > bytes || amount > bytes - used) {
			throw StorageWorkspaceCapacityException("Storage resource budget exceeded");
		}
		used += amount;
	}
	bool TryGrow(idx_t amount) {
		if (amount <= bytes) {
			return true;
		}
		if (!manager.GetBufferPool().TryReserveMemory(MemoryTag::EXTENSION, amount - bytes, 0)) {
			return false;
		}
		bytes = amount;
		return true;
	}
	void Resize(idx_t amount) {
		if (amount < used) {
			throw InvalidInputException("Cannot release live storage reservation bytes");
		}
		if (amount > bytes) {
			Acquire(manager, amount - bytes);
		} else if (amount < bytes) {
			manager.FreeReservedMemory(bytes - amount);
		}
		bytes = amount;
	}
	BufferManager &manager;
	idx_t bytes;
	idx_t used = 0;

private:
	static void Acquire(BufferManager &manager, idx_t amount) {
		if (amount == 0 || manager.GetBufferPool().TryReserveMemory(MemoryTag::EXTENSION, amount, 0)) {
			return;
		}
		manager.ReserveMemory(amount);
		// Mandatory reservation may evict, but cached small charges must also fit.
		if (manager.GetUsedMemory() > manager.GetMaxMemory()) {
			manager.FreeReservedMemory(amount);
			throw OutOfMemoryException("Storage reservation exceeds the host memory limit");
		}
	}
};

} // namespace rocks_storage
} // namespace duckdb
