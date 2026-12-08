#pragma once

#include "duckdb/rocksdb/storage_domain.hpp"
#include "duckdb/transaction/transaction.hpp"

namespace duckdb {
namespace rocks_storage {

class RocksTransactionManager;

class RocksTransaction final : public Transaction {
public:
	RocksTransaction(RocksTransactionManager &manager, Context &context, StorageDomain &domain);
	~RocksTransaction() override;
	StorageTransaction &Storage();

private:
	unique_ptr<StorageTransaction> storage;
};

} // namespace rocks_storage
} // namespace duckdb
