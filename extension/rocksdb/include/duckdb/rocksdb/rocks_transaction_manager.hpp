#pragma once

#include "duckdb/common/reference_map.hpp"
#include "duckdb/rocksdb/rocks_transaction.hpp"
#include "duckdb/transaction/transaction_manager.hpp"

namespace duckdb {
namespace rocks_storage {

class RocksTransactionManager final : public TransactionManager {
public:
	RocksTransactionManager(AttachedDatabase &database, shared_ptr<StorageDomain> domain);
	~RocksTransactionManager() override;
	Transaction &StartTransaction(Context &context, MetaTransaction &meta_transaction) override;
	ErrorData CommitTransaction(ClientContext &context, Transaction &transaction) override;
	void RollbackTransaction(ClientContext &context, Transaction &transaction) override;
	void Checkpoint(ClientContext &context, bool force = false) override;
	idx_t ActiveTransactionCount() const;

private:
	unique_ptr<RocksTransaction> Take(Transaction &transaction);
	shared_ptr<StorageDomain> domain;
	mutable mutex transaction_lock;
	reference_map_t<Transaction, unique_ptr<RocksTransaction>> transactions;
};

} // namespace rocks_storage
} // namespace duckdb
