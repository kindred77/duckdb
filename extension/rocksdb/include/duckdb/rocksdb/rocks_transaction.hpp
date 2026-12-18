#pragma once

#include "duckdb/rocksdb/storage_domain.hpp"
#include "duckdb/transaction/transaction.hpp"
#include <mutex>

namespace duckdb {
namespace rocks_storage {

class RocksTransactionManager;
struct StorageReservation;
class RocksStatementState;
class RocksWriteLease;
struct RocksWriteAdmission;
struct RocksWriteCoordinator;

class RocksTransaction final : public Transaction {
public:
	RocksTransaction(RocksTransactionManager &manager, Context &context, StorageDomain &domain);
	~RocksTransaction() override;
	void HoldAdmission(unique_ptr<RocksWriteAdmission> admission);
	StorageTransaction &Storage();
	shared_ptr<StorageTransaction> StorageOwner() const;
	shared_ptr<RocksStatementState> Statement(ClientContext &context);
	shared_ptr<StorageSnapshot> ReadView(ClientContext &context);
	void RefreshReadView(ClientContext &context);
	unique_ptr<RocksWriteLease> AcquireWrite(ClientContext &context);
	std::unique_lock<std::recursive_mutex> LockCatalog();
	shared_ptr<CatalogEntry> CachedEntry(ObjectId object) const;
	void CacheEntry(const shared_ptr<CatalogEntry> &entry);
	void InvalidateEntry(ObjectId object);
	shared_ptr<StorageReservation> EntryBudget();

private:
	unique_ptr<RocksWriteAdmission> admission;
	shared_ptr<StorageTransaction> storage;
	struct CatalogState;
	unique_ptr<CatalogState> catalog_state;
	shared_ptr<RocksWriteCoordinator> write_coordinator;
};

} // namespace rocks_storage
} // namespace duckdb
