#include "duckdb/rocksdb/rocks_transaction.hpp"
#include "duckdb/rocksdb/rocks_transaction_manager.hpp"
#include "duckdb/main/context.hpp"
#include "../storage/storage_reservation.hpp"
#include <map>

namespace duckdb {
namespace rocks_storage {

struct RocksTransaction::CatalogState {
	CatalogState(BufferManager &manager, idx_t limit) : manager(manager), limit(limit) {
	}
	BufferManager &manager;
	idx_t limit;
	shared_ptr<StorageReservation> budget;
	std::map<ObjectId, shared_ptr<CatalogEntry>> entries;
};

RocksTransaction::RocksTransaction(RocksTransactionManager &manager, Context &context, StorageDomain &domain)
    : Transaction(manager, context), storage(domain.Begin()),
      catalog_state(make_uniq<CatalogState>(BufferManager::GetBufferManager(context.GetDatabase()),
                                            domain.Options().max_metadata_bytes)) {
}
RocksTransaction::~RocksTransaction() = default;
StorageTransaction &RocksTransaction::Storage() {
	return *storage;
}
shared_ptr<CatalogEntry> RocksTransaction::CachedEntry(ObjectId object) const {
	const auto found = catalog_state->entries.find(object);
	return found == catalog_state->entries.end() ? nullptr : found->second;
}
void RocksTransaction::CacheEntry(const shared_ptr<CatalogEntry> &entry) {
	catalog_state->entries.emplace(entry->oid, entry);
}
shared_ptr<StorageReservation> RocksTransaction::EntryBudget() {
	if (!catalog_state->budget) {
		catalog_state->budget = make_shared_ptr<StorageReservation>(catalog_state->manager, catalog_state->limit);
	}
	return catalog_state->budget;
}

} // namespace rocks_storage
} // namespace duckdb
