#include "duckdb/rocksdb/rocks_transaction.hpp"
#include "duckdb/rocksdb/rocks_transaction_manager.hpp"

namespace duckdb {
namespace rocks_storage {

RocksTransaction::RocksTransaction(RocksTransactionManager &manager, Context &context, StorageDomain &domain)
    : Transaction(manager, context), storage(domain.Begin()) {
}
RocksTransaction::~RocksTransaction() = default;
StorageTransaction &RocksTransaction::Storage() {
	return *storage;
}

} // namespace rocks_storage
} // namespace duckdb
