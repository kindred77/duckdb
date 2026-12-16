#include "duckdb/rocksdb/rocks_transaction_manager.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/rocksdb/rocks_statement.hpp"
#include "duckdb/logging/logger.hpp"
#include <chrono>

namespace duckdb {
namespace rocks_storage {

RocksTransactionManager::RocksTransactionManager(AttachedDatabase &database, shared_ptr<StorageDomain> domain)
    : TransactionManager(database), domain(std::move(domain)) {
	if (!this->domain) {
		throw InvalidInputException("Rocks transaction manager requires a storage domain");
	}
}
RocksTransactionManager::~RocksTransactionManager() = default;
Transaction &RocksTransactionManager::StartTransaction(Context &context, MetaTransaction &) {
	auto transaction = make_uniq<RocksTransaction>(*this, context, *domain);
	auto &result = *transaction;
	lock_guard<mutex> guard(transaction_lock);
	transactions.emplace(result, std::move(transaction));
	return result;
}
unique_ptr<RocksTransaction> RocksTransactionManager::Take(Transaction &transaction) {
	if (&transaction.manager != this) {
		throw InvalidInputException("Rocks transaction belongs to a different manager");
	}
	lock_guard<mutex> guard(transaction_lock);
	const auto found = transactions.find(transaction);
	if (found == transactions.end()) {
		throw InvalidInputException("Rocks transaction is not active in this manager");
	}
	auto result = std::move(found->second);
	transactions.erase(found);
	return result;
}
ErrorData RocksTransactionManager::CommitTransaction(ClientContext &context, Transaction &transaction) {
	auto owner = Take(transaction);
	auto &storage = owner->Storage();
	try {
		if (!storage.HasWrites()) {
			storage.FinishRead();
			return {};
		}
		const auto deadline = owner->Statement(context)->TakeCommitDeadline();
		if (owner->IsReadOnly()) {
			throw InternalException("Rocks transaction contains writes without native modification registration");
		}
		auto &logger = Logger::Get(context);
		const bool trace = logger.ShouldLog(DefaultLogType::NAME, LogLevel::LOG_DEBUG);
		const auto started = trace ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point();
		auto prepared = storage.PrepareCommit();
		const auto prepared_at = trace ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point();
		const auto id = std::to_string(prepared->TransactionId());
		ErrorData unknown(ExceptionType::IO, "Storage commit outcome is UNKNOWN (transaction_id=" + id +
		                                         "); reopen the catalog and resolve its receipt before retrying");
		unknown.SetExtraInfo("transaction_id", id);
		unknown.SetExtraInfo("commit_state", "UNKNOWN");
		const auto outcome = storage.Commit(*prepared, {}, [&] {
			context.InterruptCheck();
			if (deadline.IsValid()) {
				const auto now = NumericCast<idx_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
				                                        std::chrono::steady_clock::now().time_since_epoch())
				                                        .count());
				if (now >= deadline.GetIndex()) {
					throw InterruptException(ClientContext::QUERY_DEADLINE_ERROR);
				}
			}
		});
		if (trace) {
			try {
				const auto ended = std::chrono::steady_clock::now();
				const auto metrics = prepared->Metrics();
				logger.WriteLog(DefaultLogType::NAME, LogLevel::LOG_DEBUG,
				                "Rocks SQL commit prepare_us=%lld commit_us=%lld mutations=%llu bytes=%llu state=%u",
				                std::chrono::duration_cast<std::chrono::microseconds>(prepared_at - started).count(),
				                std::chrono::duration_cast<std::chrono::microseconds>(ended - prepared_at).count(),
				                metrics.mutation_count, metrics.serialized_bytes, uint32_t(outcome.state));
			} catch (...) {
			}
		}
		if (outcome.state == CommitState::COMMITTED) {
			return {};
		}
		if (outcome.state == CommitState::REJECTED) {
			storage.Rollback();
			const string reason = prepared->RejectionReason();
			ErrorData rejected(ExceptionType::TRANSACTION,
			                   "Storage transaction rejected by conflict validation (transaction_id=" + id +
			                       "); reason=" + reason);
			rejected.SetExtraInfo("transaction_id", id);
			rejected.SetExtraInfo("commit_state", "REJECTED");
			rejected.SetExtraInfo("conflict_reason", reason);
			return rejected;
		}
		return unknown;
	} catch (const std::exception &ex) {
		storage.Rollback();
		return ErrorData(ex);
	}
}
void RocksTransactionManager::RollbackTransaction(ClientContext &, Transaction &transaction) {
	auto owner = Take(transaction);
	owner->Storage().Rollback();
}
void RocksTransactionManager::Checkpoint(ClientContext &, bool) {
	domain->Flush();
}
idx_t RocksTransactionManager::ActiveTransactionCount() const {
	lock_guard<mutex> guard(transaction_lock);
	return transactions.size();
}

} // namespace rocks_storage
} // namespace duckdb
