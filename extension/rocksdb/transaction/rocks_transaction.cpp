#include "duckdb/rocksdb/rocks_transaction.hpp"
#include "duckdb/rocksdb/rocks_transaction_manager.hpp"
#include "duckdb/rocksdb/rocks_statement.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/main/valid_checker.hpp"
#include "../storage/storage_reservation.hpp"
#include <map>
#include <condition_variable>
#include <chrono>

namespace duckdb {
namespace rocks_storage {

static constexpr idx_t THREAD_NODE_BYTES = 128 + sizeof(std::thread::id) + sizeof(idx_t);

struct RocksWriteCoordinator {
	explicit RocksWriteCoordinator(BufferManager &manager) : metadata(manager, 0) {
	}
	std::mutex lock;
	std::condition_variable changed;
	bool active = false;
	StorageReservation metadata;
	std::map<std::thread::id, idx_t> executing_threads;
};

RocksWriteLease::RocksWriteLease(shared_ptr<RocksWriteCoordinator> coordinator, ClientContext &context)
    : coordinator(std::move(coordinator)) {
	std::unique_lock<std::mutex> guard(this->coordinator->lock);
	const auto thread = std::this_thread::get_id();
	while (this->coordinator->active) {
		if (this->coordinator->executing_threads.count(thread)) {
			throw TransactionException("A nested Rocks write cannot wait for its own active statement");
		}
		context.InterruptCheck();
		this->coordinator->changed.wait_for(guard, std::chrono::milliseconds(25));
	}
	context.InterruptCheck();
	this->coordinator->metadata.Resize(THREAD_NODE_BYTES);
	this->coordinator->executing_threads.emplace(thread, 1);
	this->coordinator->active = true;
}
RocksWriteLease::~RocksWriteLease() {
	{
		std::lock_guard<std::mutex> guard(coordinator->lock);
		coordinator->executing_threads.clear();
		coordinator->metadata.Resize(0);
		coordinator->active = false;
	}
	coordinator->changed.notify_all();
}
void RocksWriteLease::AddThread(std::thread::id thread) {
	std::lock_guard<std::mutex> guard(coordinator->lock);
	if (!coordinator->executing_threads.count(thread)) {
		coordinator->metadata.Resize((coordinator->executing_threads.size() + 1) * THREAD_NODE_BYTES);
	}
	++coordinator->executing_threads[thread];
}
void RocksWriteLease::RemoveThread(std::thread::id thread) {
	std::lock_guard<std::mutex> guard(coordinator->lock);
	auto found = coordinator->executing_threads.find(thread);
	if (found != coordinator->executing_threads.end() && --found->second == 0) {
		coordinator->executing_threads.erase(found);
		coordinator->metadata.Resize(coordinator->executing_threads.size() * THREAD_NODE_BYTES);
	}
}

RocksStatementState::RocksStatementState(BufferManager &manager)
    : read_metadata(make_uniq<StorageReservation>(manager, 0)),
      thread_metadata(make_uniq<StorageReservation>(manager, 0)) {
}
RocksStatementState::~RocksStatementState() = default;
void RocksStatementState::Begin(RocksTransaction &transaction, ClientContext &context) {
	lock_guard<mutex> guard(lock);
	auto owner = transaction.StorageOwner();
	if (storage) {
		if (storage != owner) {
			throw TransactionException("A Rocks statement cannot write multiple catalogs");
		}
		return;
	}
	auto permit = transaction.AcquireWrite(context);
	owner->BeginStatement();
	writer = std::move(permit);
	storage = owner;
	for (auto read = reads.begin(); read != reads.end();) {
		read = read->owner == owner ? reads.erase(read) : read + 1;
	}
	for (const auto &thread : task_threads) {
		for (idx_t i = 0; i < thread.second; ++i) {
			writer->AddThread(thread.first);
		}
	}
}
shared_ptr<StorageSnapshot> RocksStatementState::ReadView(const shared_ptr<StorageTransaction> &owner) {
	lock_guard<mutex> guard(lock);
	for (const auto &entry : reads) {
		if (entry.owner == owner) {
			return entry.snapshot;
		}
	}
	const auto capacity = MaxValue<idx_t>(reads.capacity(), (reads.size() + 1) * 2);
	read_metadata->Resize(MaxValue(read_metadata->bytes, capacity * (sizeof(ReadEntry) + 256)));
	auto snapshot = make_shared_ptr<StorageSnapshot>(*owner);
	reads.push_back({owner, snapshot});
	return snapshot;
}
void RocksStatementState::RefreshReadView(const shared_ptr<StorageTransaction> &owner) {
	lock_guard<mutex> guard(lock);
	for (auto read = reads.begin(); read != reads.end();) {
		read = read->owner == owner ? reads.erase(read) : read + 1;
	}
}
void RocksStatementState::StatementEnd(ClientContext &context, optional_ptr<ErrorData> error) {
	lock_guard<mutex> guard(lock);
	auto owner = std::move(storage);
	auto permit = std::move(writer);
	reads.clear();
	vector<ReadEntry>().swap(reads);
	read_metadata->Resize(0);
	if (!owner) {
		return;
	}
	try {
		if (error) {
			owner->Rollback();
			ValidChecker::Invalidate(context.ActiveTransaction(), "Rocks write statement failed; ROLLBACK required");
		} else {
			owner->FinishStatement();
		}
	} catch (...) {
		owner->Rollback();
		ValidChecker::Invalidate(context.ActiveTransaction(), "Rocks statement finalization failed; ROLLBACK required");
		throw;
	}
}
void RocksStatementState::OnTaskStart(Context &) {
	lock_guard<mutex> guard(lock);
	const auto thread = std::this_thread::get_id();
	if (!task_threads.count(thread)) {
		thread_metadata->Resize((task_threads.size() + 1) * THREAD_NODE_BYTES);
	}
	++task_threads[thread];
	if (writer) {
		writer->AddThread(thread);
	}
}
void RocksStatementState::OnTaskStop(Context &) {
	lock_guard<mutex> guard(lock);
	auto found = task_threads.find(std::this_thread::get_id());
	if (found != task_threads.end()) {
		if (writer) {
			writer->RemoveThread(found->first);
		}
		if (--found->second == 0) {
			task_threads.erase(found);
			thread_metadata->Resize(task_threads.size() * THREAD_NODE_BYTES);
		}
	}
}

struct RocksTransaction::CatalogState {
	CatalogState(BufferManager &manager, idx_t limit) : manager(manager), limit(limit) {
	}
	BufferManager &manager;
	idx_t limit;
	shared_ptr<StorageReservation> budget;
	std::map<ObjectId, shared_ptr<CatalogEntry>> entries;
	vector<shared_ptr<CatalogEntry>> previous_entries;
	std::recursive_mutex lock;
};

RocksTransaction::RocksTransaction(RocksTransactionManager &manager, Context &context, StorageDomain &domain)
    : Transaction(manager, context), storage(domain.Begin()),
      catalog_state(make_uniq<CatalogState>(BufferManager::GetBufferManager(context.GetDatabase()),
                                            domain.Options().max_metadata_bytes)),
      write_coordinator(
          make_shared_ptr<RocksWriteCoordinator>(BufferManager::GetBufferManager(context.GetDatabase()))) {
}
RocksTransaction::~RocksTransaction() = default;
StorageTransaction &RocksTransaction::Storage() {
	return *storage;
}
shared_ptr<StorageTransaction> RocksTransaction::StorageOwner() const {
	return storage;
}
shared_ptr<RocksStatementState> RocksTransaction::Statement(ClientContext &context) {
	return context.GetContext().GetRegisteredState().GetOrCreate<RocksStatementState>(
	    "rocks_storage_statement", BufferManager::GetBufferManager(*context.db));
}
shared_ptr<StorageSnapshot> RocksTransaction::ReadView(ClientContext &context) {
	if (ValidChecker::IsInvalidated(context.ActiveTransaction())) {
		throw TransactionException("Current transaction is aborted (please ROLLBACK)");
	}
	return Statement(context)->ReadView(storage);
}
void RocksTransaction::RefreshReadView(ClientContext &context) {
	Statement(context)->RefreshReadView(storage);
}
unique_ptr<RocksWriteLease> RocksTransaction::AcquireWrite(ClientContext &context) {
	return make_uniq<RocksWriteLease>(write_coordinator, context);
}
std::unique_lock<std::recursive_mutex> RocksTransaction::LockCatalog() {
	return std::unique_lock<std::recursive_mutex>(catalog_state->lock);
}
shared_ptr<CatalogEntry> RocksTransaction::CachedEntry(ObjectId object) const {
	std::lock_guard<std::recursive_mutex> guard(catalog_state->lock);
	const auto found = catalog_state->entries.find(object);
	return found == catalog_state->entries.end() ? nullptr : found->second;
}
void RocksTransaction::CacheEntry(const shared_ptr<CatalogEntry> &entry) {
	std::lock_guard<std::recursive_mutex> guard(catalog_state->lock);
	catalog_state->entries.emplace(entry->oid, entry);
}
void RocksTransaction::InvalidateEntry(ObjectId object) {
	std::lock_guard<std::recursive_mutex> guard(catalog_state->lock);
	const auto found = catalog_state->entries.find(object);
	if (found != catalog_state->entries.end()) {
		catalog_state->budget->Take(64);
		catalog_state->previous_entries.push_back(found->second);
		catalog_state->entries.erase(found);
	}
}

shared_ptr<StorageReservation> RocksTransaction::EntryBudget() {
	std::lock_guard<std::recursive_mutex> guard(catalog_state->lock);
	if (!catalog_state->budget) {
		catalog_state->budget = make_shared_ptr<StorageReservation>(catalog_state->manager, catalog_state->limit);
	}
	return catalog_state->budget;
}

} // namespace rocks_storage
} // namespace duckdb
