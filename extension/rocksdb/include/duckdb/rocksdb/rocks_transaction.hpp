#pragma once

#include "duckdb/rocksdb/storage_domain.hpp"
#include "duckdb/transaction/transaction.hpp"

namespace duckdb {
namespace rocks_storage {

class RocksTransactionManager;
struct StorageReservation;

class RocksTransaction final : public Transaction {
public:
	RocksTransaction(RocksTransactionManager &manager, Context &context, StorageDomain &domain);
	~RocksTransaction() override;
	StorageTransaction &Storage();
	shared_ptr<CatalogEntry> CachedEntry(ObjectId object) const;
	void CacheEntry(const shared_ptr<CatalogEntry> &entry);
	shared_ptr<StorageReservation> EntryBudget();

private:
	unique_ptr<StorageTransaction> storage;
	struct CatalogState;
	unique_ptr<CatalogState> catalog_state;
};

} // namespace rocks_storage
} // namespace duckdb
