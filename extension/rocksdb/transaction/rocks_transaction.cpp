#include "duckdb/planner/binder.hpp"
#include "../execution/rocks_planning_facts.hpp"
#include "duckdb/rocksdb/rocks_transaction.hpp"
#include "duckdb/rocksdb/rocks_transaction_manager.hpp"
#include "duckdb/rocksdb/rocks_statement.hpp"
#include "duckdb/rocksdb/rocks_catalog.hpp"
#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/parser/query_node/update_query_node.hpp"
#include "duckdb/parser/query_node/insert_query_node.hpp"
#include "duckdb/parser/query_node/delete_query_node.hpp"
#include "duckdb/parser/query_node/merge_query_node.hpp"
#include "duckdb/parser/query_node/statement_node.hpp"
#include "duckdb/parser/statement/copy_statement.hpp"
#include "duckdb/parser/statement/update_statement.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/statement/delete_statement.hpp"
#include "duckdb/parser/statement/merge_into_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/statement/explain_statement.hpp"
#include "duckdb/parser/statement/prepare_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/parser/statement/execute_statement.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/main/valid_checker.hpp"
#include "../storage/storage_reservation.hpp"
#include "rocks_write_queue.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include <map>
#include <chrono>

namespace duckdb {
namespace rocks_storage {

struct RocksWriteAdmission {
	RocksWriteAdmission(RocksCatalog &catalog, BufferManager &manager, const Identifier &schema, const Identifier &table)
	    : ticket(catalog.WriteQueue(), manager, StringUtil::Lower(schema.GetIdentifierName()),
	             StringUtil::Lower(table.GetIdentifierName())) {
	}
	RocksWriteQueue::Ticket ticket;
};

void RocksTransaction::HoldAdmission(unique_ptr<RocksWriteAdmission> ticket) {
	D_ASSERT(!admission);
	ticket->ticket.SetOwner(write_coordinator);
	admission = std::move(ticket);
}

static constexpr idx_t THREAD_NODE_BYTES = 128 + sizeof(std::thread::id) + sizeof(idx_t);

RocksWriteLease::RocksWriteLease(shared_ptr<RocksWriteCoordinator> coordinator, ClientContext &context)
    : coordinator(std::move(coordinator)) {
	std::unique_lock<std::mutex> guard(this->coordinator->lock);
	const auto thread = std::this_thread::get_id();
	while (this->coordinator->active) {
		this->coordinator->CheckNestedWrite();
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
void RocksStatementState::Admit(RocksTransaction &transaction, ClientContext &context) {
	lock_guard<mutex> guard(lock);
	auto owner = transaction.StorageOwner();
	if (admitted) {
		if (admitted != owner) {
			throw TransactionException("A Rocks statement cannot write multiple catalogs");
		}
		return;
	}
	auto permit = transaction.AcquireWrite(context);
	for (auto read = reads.begin(); read != reads.end();) {
		read = read->owner == owner ? reads.erase(read) : read + 1;
	}
	for (const auto &thread : task_threads) {
		for (idx_t i = 0; i < thread.second; ++i) {
			permit->AddThread(thread.first);
		}
	}
	admitted = std::move(owner);
	writer = std::move(permit);
}
void RocksStatementState::Begin(RocksTransaction &transaction, ClientContext &context) {
	Admit(transaction, context);
	lock_guard<mutex> guard(lock);
	if (!storage) {
		admitted->BeginStatement();
		storage = admitted;
	}
}
RebindQueryInfo RocksStatementState::OnRebindPreparedStatement(ClientContext &, BindPreparedStatementCallbackInfo &,
                                                               RebindQueryInfo) {
	lock_guard<mutex> guard(lock);
	return admitted ? RebindQueryInfo::ATTEMPT_TO_REBIND : RebindQueryInfo::DO_NOT_REBIND;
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
optional_idx RocksStatementState::TakeCommitDeadline() {
	lock_guard<mutex> guard(lock);
	auto result = commit_deadline;
	commit_deadline.SetInvalid();
	return result;
}
void RocksStatementState::StatementEnd(ClientContext &context, optional_ptr<ErrorData> error) {
	lock_guard<mutex> guard(lock);
	commit_deadline.SetInvalid();
	// Query teardown clears the deadline before implicit commit begins.
	if (!error && context.transaction.IsAutoCommit()) {
		commit_deadline = context.query_deadline;
	}
	auto owner = std::move(storage);
	auto permit = std::move(writer);
	admitted.reset();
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

namespace {
struct WriteQueueTarget {
	optional_ptr<Catalog> catalog;
	Identifier schema;
	bool searched = false;
};

WriteQueueTarget FindWriteQueueTarget(ClientContext &context, const QualifiedName &name) {
	const auto &path = *ClientData::Get(context).catalog_search_path;
	// Checking a two-part name for schema ambiguity can already open the target snapshot.
	auto candidate = name.Path().size() == 2 ? Catalog::GetCatalogEntry(context, name.Schema()) : nullptr;
	const bool qualified = candidate || !name.Catalog().empty();
	const auto schema = candidate ? Identifier::InvalidSchema() : name.Schema();
	if (!candidate) {
		candidate = Catalog::GetCatalogEntry(context, name.Catalog());
	}
	const auto &entries = path.GetSetPaths();
	if (!candidate || candidate->GetCatalogType() != "rocksdb") {
		if (qualified || entries.size() < 2) {
			return {};
		}
		bool has_rocks = false;
		for (const auto &entry : entries) {
			if (entry.GetCatalog().empty() || (!schema.empty() && schema != entry.GetSchema())) {
				continue;
			}
			auto catalog = Catalog::GetCatalogEntry(context, entry.GetCatalog());
			if (catalog && catalog->GetCatalogType() == "rocksdb") {
				has_rocks = true;
				break;
			}
		}
		if (!has_rocks) {
			return {};
		}
	}
	if (!qualified && (schema.empty() || schema == Identifier::DefaultSchema())) {
		QualifiedName temporary(Identifier::TempCatalog(), Identifier::DefaultSchema(), name.Name());
		if (Catalog::GetEntry(context, EntryLookupInfo(CatalogType::TABLE_ENTRY, temporary),
		                      OnEntryNotFound::RETURN_NULL)) {
			return {};
		}
	}
	if ((qualified && !schema.empty()) || entries.empty() ||
	    (entries.size() == 1 && (qualified || !schema.empty() || entries.front().GetSchema() == DEFAULT_SCHEMA))) {
		return {candidate, schema.empty() && candidate ? path.GetDefaultSchema(candidate->GetName()) : schema};
	}
	// Keep at most one catalog view, and release it before waiting for the actual transaction.
	optional_ptr<Catalog> owner;
	unique_ptr<StorageSnapshot> view;
	for (const auto &entry : entries) {
		if (entry.IsNested() || entry.GetSchema().empty() || (!schema.empty() && schema != entry.GetSchema()) ||
		    (qualified && (!candidate || entry.GetCatalog() != candidate->GetName()))) {
			continue;
		}
		auto catalog = Catalog::GetCatalogEntry(context, entry.GetCatalog());
		if (!catalog || catalog->CatalogTypeLookupRule(CatalogType::TABLE_ENTRY) != CatalogLookupBehavior::STANDARD) {
			continue;
		}
		if (catalog->GetCatalogType() != "rocksdb") {
			QualifiedName target(catalog->GetName(), entry.GetSchema(), name.Name());
			if (Catalog::GetEntry(context, EntryLookupInfo(CatalogType::TABLE_ENTRY, target),
			                      OnEntryNotFound::RETURN_NULL)) {
				return {};
			}
			continue;
		}
		if (context.ActiveTransaction().TryGetTransaction(catalog->GetAttached())) {
			return {};
		}
		if (owner.get() != catalog.get()) {
			view.reset();
			view = catalog->Cast<RocksCatalog>().Domain()->CaptureSnapshot();
			owner = catalog;
		}
		const auto id = view->CatalogName(0, entry.GetSchema());
		if (id && view->CatalogName(*id, name.Name())) {
			return {catalog, entry.GetSchema(), true};
		}
	}
	// Unqualified names can still fall back to the default database's main schema.
	if (qualified) {
		return {candidate, path.GetDefaultSchema(candidate->GetName()), true};
	}
	return {candidate, schema.empty() ? Identifier::DefaultSchema() : schema, true};
}

void AdmitWriteTarget(ClientContext &context, const QualifiedName &name, bool queue = false) {
	if (name.Name().empty()) {
		return;
	}
	unique_ptr<RocksWriteAdmission> ticket;
	if (queue && !context.transaction.IsAutoCommit()) {
		// A shared participant can open the snapshot while we wait. Never queue a second written database.
		auto &transaction = context.ActiveTransaction();
		queue = !transaction.IsShared() && !transaction.IsReadOnly() && !transaction.ModifiedDatabase();
	}
	const auto resolve = queue && name.Path().size() == 2;
	if (queue && name.Path().size() <= 3) {
		auto target = FindWriteQueueTarget(context, name);
		while (target.catalog && target.catalog->GetCatalogType() == "rocksdb" &&
		       !context.ActiveTransaction().TryGetTransaction(target.catalog->GetAttached())) {
			auto candidate = target.catalog;
			ticket = make_uniq<RocksWriteAdmission>(candidate->Cast<RocksCatalog>(),
			                                        BufferManager::GetBufferManager(*context.db), target.schema,
			                                        name.Name());
			const bool waited = ticket->ticket.Wait([&] { context.InterruptCheck(); });
			if (!waited || !target.searched) {
				break;
			}
			auto current = FindWriteQueueTarget(context, name);
			if (current.catalog.get() == candidate.get() && current.schema == target.schema) {
				break;
			}
			// DDL changed the target. Never hold one queue while joining another.
			ticket.reset();
			target = std::move(current);
		}
	}
	QualifiedName resolved;
	if (resolve) {
		resolved = name;
		Binder::BindSchemaOrCatalog(context, resolved);
	}
	const auto &target = resolve ? resolved : name;
	auto entry =
	    Catalog::GetEntry(context, EntryLookupInfo(CatalogType::TABLE_ENTRY, target), OnEntryNotFound::RETURN_NULL);
	if (!entry || entry->ParentCatalog().GetCatalogType() != "rocksdb") {
		return;
	}
	auto &catalog = entry->ParentCatalog().Cast<RocksCatalog>();
	if (ticket) {
		// Lookup has opened the snapshot. A different target cannot safely rejoin another queue here.
		ticket->ticket.CheckTarget(catalog.WriteQueue(), entry->ParentSchema().name.GetIdentifierName(),
		                           entry->name.GetIdentifierName());
	}
	auto &transaction = catalog.TransactionFor(context);
	if (ticket) {
		transaction.HoldAdmission(std::move(ticket));
	}
	transaction.Statement(context)->Admit(transaction, context);
}
void AdmitWriteTarget(ClientContext &context, const unique_ptr<TableRef> &target, bool queue = false) {
	if (target && target->type == TableReferenceType::BASE_TABLE) {
		AdmitWriteTarget(context, target->Cast<BaseTableRef>().GetQualifiedName(), queue);
	}
}
void AdmitStatementWrites(ClientContext &context, SQLStatement &statement, bool direct = false);
void AdmitQueryWrites(ClientContext &context, QueryNode &node, bool direct = false) {
	context.InterruptCheck();
	switch (node.type) {
	case QueryNodeType::INSERT_QUERY_NODE:
		AdmitWriteTarget(context, node.Cast<InsertQueryNode>().qualified_name, direct && node.cte_map.map.empty());
		break;
	case QueryNodeType::UPDATE_QUERY_NODE:
		AdmitWriteTarget(context, node.Cast<UpdateQueryNode>().table, direct && node.cte_map.map.empty());
		break;
	case QueryNodeType::DELETE_QUERY_NODE:
		AdmitWriteTarget(context, node.Cast<DeleteQueryNode>().table, direct && node.cte_map.map.empty());
		break;
	case QueryNodeType::MERGE_QUERY_NODE:
		AdmitWriteTarget(context, node.Cast<MergeQueryNode>().target);
		break;
	case QueryNodeType::STATEMENT_NODE:
		AdmitStatementWrites(context, node.Cast<StatementNode>().stmt);
		break;
	default:
		break;
	}
	// Native binding only allows data-modifying CTEs at the top level.
	for (const auto &cte : node.cte_map.map) {
		if (cte.second->query_node) {
			AdmitQueryWrites(context, *cte.second->query_node);
		}
	}
}
void AdmitStatementWrites(ClientContext &context, SQLStatement &statement, bool direct) {
	switch (statement.type) {
	case StatementType::SELECT_STATEMENT:
		AdmitQueryWrites(context, *statement.Cast<SelectStatement>().node);
		break;
	case StatementType::INSERT_STATEMENT:
		AdmitQueryWrites(context, *statement.Cast<InsertStatement>().node, direct);
		break;
	case StatementType::UPDATE_STATEMENT:
		AdmitQueryWrites(context, *statement.Cast<UpdateStatement>().node, direct);
		break;
	case StatementType::DELETE_STATEMENT:
		AdmitQueryWrites(context, *statement.Cast<DeleteStatement>().node, direct);
		break;
	case StatementType::MERGE_INTO_STATEMENT:
		AdmitQueryWrites(context, *statement.Cast<MergeIntoStatement>().node);
		break;
	case StatementType::COPY_STATEMENT: {
		auto &copy = *statement.Cast<CopyStatement>().info;
		if (copy.is_from) {
			AdmitWriteTarget(context, copy.GetQualifiedName());
		} else if (copy.select_statement) {
			AdmitQueryWrites(context, *copy.select_statement);
		}
		break;
	}
	case StatementType::EXECUTE_STATEMENT: {
		auto &statements = ClientData::Get(context).prepared_statements;
		const auto found = statements.find(statement.Cast<ExecuteStatement>().name);
		if (found != statements.end()) {
			AdmitStatementWrites(context, *found->second->unbound_statement, direct);
		}
		break;
	}
	case StatementType::PREPARE_STATEMENT:
		AdmitStatementWrites(context, *statement.Cast<PrepareStatement>().statement);
		break;
	case StatementType::EXPLAIN_STATEMENT:
		AdmitStatementWrites(context, *statement.Cast<ExplainStatement>().stmt,
		                     direct && statement.Cast<ExplainStatement>().explain_type == ExplainType::EXPLAIN_ANALYZE);
		break;
	default:
		break;
	}
}

} // namespace
void RegisterRocksStatementPlanning(DBConfig &config) {
	PlannerExtension planning;
	planning.pre_bind_function = [](PlannerExtensionInput &input, SQLStatement &statement) {
		AdmitStatementWrites(input.context, statement, true);
	};
	planning.post_bind_function = [](PlannerExtensionInput &input, BoundStatement &statement) {
		if (statement.plan) {
			PrepareRocksPlanningDependencies(input.context, *statement.plan);
		}
	};
	PlannerExtension::Register(config, std::move(planning));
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
