#include "storage_test_helpers.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/rocksdb/rocks_transaction_manager.hpp"
#include "duckdb/transaction/meta_transaction.hpp"

using namespace duckdb;
using namespace duckdb::rocks_storage;
using namespace duckdb::rocks_storage::test_support;

namespace {
struct Fixture {
	explicit Fixture(const string &name) : db(nullptr), connection(db) {
		connection.BeginTransaction();
		auto &context = *connection.context;
		auto attached = DatabaseManager::Get(context).GetDatabase(context, "memory");
		REQUIRE(attached);
		domain = make_shared_ptr<StorageDomain>(FileSystem::GetFileSystem(*db.instance),
		                                        BufferManager::GetBufferManager(*db.instance), TestCreatePath(name), 1);
		manager = make_uniq<RocksTransactionManager>(*attached, domain);
	}
	RocksTransaction &Start() {
		auto &context = *connection.context;
		return manager->StartTransaction(context.GetContext(), MetaTransaction::Get(context)).Cast<RocksTransaction>();
	}
	DuckDB db;
	Connection connection;
	shared_ptr<StorageDomain> domain;
	unique_ptr<RocksTransactionManager> manager;
};
} // namespace

TEST_CASE("Rocks native manager completes read-only transactions without allocating durable IDs or writing receipts",
          "[rocks_native_transaction]") {
	Fixture fixture("native-read-only");
	const auto sequence = fixture.domain->Metrics().native_sequence;
	auto &transaction = fixture.Start();
	REQUIRE(transaction.IsReadOnly());
	REQUIRE_FALSE(transaction.IsDuckTransaction());
	REQUIRE_FALSE(fixture.manager->IsDuckTransactionManager());
	REQUIRE(fixture.manager->ActiveTransactionCount() == 1);
	REQUIRE_FALSE(transaction.Storage().HasWrites());
	REQUIRE_FALSE(fixture.manager->CommitTransaction(*fixture.connection.context, transaction).HasError());
	REQUIRE(fixture.manager->ActiveTransactionCount() == 0);
	REQUIRE(fixture.domain->Metrics().native_sequence == sequence);
}

TEST_CASE("Rocks native manager shares the durable storage commit and rollback path", "[rocks_native_transaction]") {
	Fixture fixture("native-write");
	auto &transaction = fixture.Start();
	transaction.SetReadWrite();
	auto &storage = transaction.Storage();
	storage.BeginStatement();
	const auto table = storage.CreateTable(Definition());
	storage.SetCatalogRecord(table, string("native catalog payload"));
	storage.FinishStatement();
	const auto id = storage.TransactionId();
	REQUIRE_FALSE(fixture.manager->CommitTransaction(*fixture.connection.context, transaction).HasError());
	REQUIRE(fixture.domain->CaptureSnapshot()->Table(table).table_id == table);
	REQUIRE(fixture.domain->ResolveCommit(id).state == CommitState::COMMITTED);
	const auto memory = BufferManager::GetBufferManager(*fixture.db.instance).GetUsedMemory();
	auto &aborted = fixture.Start();
	aborted.SetReadWrite();
	aborted.Storage().BeginStatement();
	aborted.Storage().SetCatalogRecord(999, string("rolled back"));
	aborted.Storage().FinishStatement();
	fixture.manager->RollbackTransaction(*fixture.connection.context, aborted);
	REQUIRE(fixture.manager->ActiveTransactionCount() == 0);
	REQUIRE(BufferManager::GetBufferManager(*fixture.db.instance).GetUsedMemory() == memory);
	REQUIRE_FALSE(fixture.domain->CaptureSnapshot()->CatalogRecord(999).has_value());
	fixture.manager->Checkpoint(*fixture.connection.context);
}

TEST_CASE("Rocks native manager reports rejected commits and rejects ownership or modification flag violations",
          "[rocks_native_transaction]") {
	Fixture fixture("native-rejection");
	auto &a = fixture.Start();
	auto &b = fixture.Start();
	for (auto transaction : {&a, &b}) {
		transaction->SetReadWrite();
		transaction->Storage().BeginStatement();
		transaction->Storage().SetCatalogRecord(1, string("catalog"));
		transaction->Storage().FinishStatement();
	}
	REQUIRE_FALSE(fixture.manager->CommitTransaction(*fixture.connection.context, a).HasError());
	const auto rejection = fixture.manager->CommitTransaction(*fixture.connection.context, b);
	REQUIRE(rejection.HasError());
	REQUIRE(rejection.ExtraInfo().at("commit_state") == "REJECTED");
	REQUIRE(fixture.manager->ActiveTransactionCount() == 0);
	auto &unmarked = fixture.Start();
	unmarked.Storage().BeginStatement();
	unmarked.Storage().SetCatalogRecord(2, string("unmarked write"));
	unmarked.Storage().FinishStatement();
	REQUIRE(fixture.manager->CommitTransaction(*fixture.connection.context, unmarked).HasError());
	REQUIRE_FALSE(fixture.domain->CaptureSnapshot()->CatalogRecord(2).has_value());
	Fixture other("native-foreign");
	auto &foreign = other.Start();
	REQUIRE_THROWS(fixture.manager->CommitTransaction(*fixture.connection.context, foreign));
	other.manager->RollbackTransaction(*other.connection.context, foreign);
	REQUIRE(other.manager->ActiveTransactionCount() == 0);
}
