#include "base_test_file_system.hpp"
#include "bound_file_system.hpp"
#include "storage_test_helpers.hpp"
#include "test_exception_matcher.hpp"
#include "duckdb/rocksdb/base_file.hpp"
#include "duckdb/rocksdb/rocks_catalog.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "../../extension/rocksdb/storage/storage_domain_internal.hpp"
#include "rocksdb/perf_context.h"
#include "rocksdb/perf_level.h"
#include "../../extension/rocksdb/storage/group_descriptor.hpp"
#include "../../extension/rocksdb/execution/rocks_lookup_batch.hpp"
#include "../../extension/rocksdb/transaction/rocks_write_queue.hpp"

#include <chrono>
#include <future>

using namespace duckdb;
using namespace duckdb::rocks_storage;
using namespace duckdb::rocks_storage::test_support;

static unique_ptr<QueryResult> RunFifoQuery(Connection &connection, const string &sql) {
	auto result = connection.Query(sql);
	result->Complete();
	INFO(sql);
	REQUIRE_FALSE(result->HasError());
	return result;
}

TEST_CASE("Client prepared writes respect queue deadlines and bind after same-name table replacement",
          "[rocks_write_fifo_client]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection control(db);
	RunFifoQuery(control,
	             "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	RunFifoQuery(control, "ATTACH " + SQLString::ToString(TestCreatePath("fifo-client")) + " AS rocks (TYPE rocksdb)");
	RunFifoQuery(control, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY)");
	control.BeginTransaction();
	auto &queue = Catalog::GetCatalog(*control.context, "rocks").Cast<RocksCatalog>().WriteQueue();
	control.Commit();
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto hold = [&] {
		return make_uniq<RocksWriteQueue::Ticket>(queue, manager, "main", "t");
	};
	auto head = hold();
	auto writer = make_uniq<Connection>(db);
	RunFifoQuery(*writer, "SET max_execution_time=200");
	auto prepared = writer->Prepare("INSERT INTO rocks.main.t(id) VALUES (?)");
	REQUIRE_FALSE(prepared->HasError());
	auto check_deadline = [&](int64_t key) {
		auto pending = std::async(std::launch::async, [&] { return prepared->Execute(key); });
		const auto status = pending.wait_for(std::chrono::seconds(3));
		if (status != std::future_status::ready) {
			head.reset();
		}
		REQUIRE(status == std::future_status::ready);
		auto result = pending.get();
		REQUIRE(result->HasError());
		REQUIRE(result->GetError().find("Query exceeded maximum execution time") != string::npos);
	};
	check_deadline(1);
	head.reset();
	REQUIRE_FALSE(prepared->Execute(int64_t(2))->HasError());
	head = hold();
	check_deadline(3);
	REQUIRE(
	    RunFifoQuery(control, "SELECT sum(id) FROM rocks.main.t")->Collection().GetValue(0, 0).GetValue<int64_t>() ==
	    2);
	RunFifoQuery(*writer, "SET max_execution_time=5000");
	auto pending = std::async(std::launch::async, [&] { return prepared->Execute(int64_t(4)); });
	const auto blocked = pending.wait_for(std::chrono::milliseconds(150));
	RunFifoQuery(control, "DROP TABLE rocks.main.t");
	RunFifoQuery(control, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, v BIGINT)");
	head.reset();
	REQUIRE(blocked == std::future_status::timeout);
	auto result = pending.get();
	REQUIRE_FALSE(result->HasError());
	result.reset();
	REQUIRE(RunFifoQuery(control, "SELECT id FROM rocks.main.t WHERE v IS NULL")
	            ->Collection()
	            .GetValue(0, 0)
	            .GetValue<int64_t>() == 4);
	writer.reset();
	auto closed = prepared->Execute(int64_t(5));
	REQUIRE(closed->HasError());
	REQUIRE(closed->GetError().find("connection was closed") != string::npos);
	RunFifoQuery(control, "INSERT INTO rocks.main.t(id) VALUES (6)");
	REQUIRE(
	    RunFifoQuery(control, "SELECT sum(id) FROM rocks.main.t")->Collection().GetValue(0, 0).GetValue<int64_t>() ==
	    10);
}

TEST_CASE("An in-flight prepared write outlives its connection until admission or deadline",
          "[rocks_write_fifo_close]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection control(db);
	RunFifoQuery(control,
	             "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	RunFifoQuery(control, "ATTACH " + SQLString::ToString(TestCreatePath("fifo-close")) + " AS rocks (TYPE rocksdb)");
	RunFifoQuery(control, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY)");
	control.BeginTransaction();
	auto &queue = Catalog::GetCatalog(*control.context, "rocks").Cast<RocksCatalog>().WriteQueue();
	control.Commit();
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	RunFifoQuery(control, "SET max_execution_time=3000");
	for (bool expire : {false, true}) {
		auto writer = make_uniq<Connection>(db);
		RunFifoQuery(*writer, expire ? "SET max_execution_time=1000" : "SET max_execution_time=5000");
		auto prepared = writer->Prepare("INSERT INTO rocks.main.t VALUES (?)");
		REQUIRE_FALSE(prepared->HasError());
		auto head = make_uniq<RocksWriteQueue::Ticket>(queue, manager, "main", "t");
		const auto owners = writer->context.use_count();
		auto pending = std::async(std::launch::async, [&] { return prepared->Execute(int64_t(expire ? 2 : 1)); });
		const auto blocked = pending.wait_for(std::chrono::milliseconds(150));
		REQUIRE(blocked == std::future_status::timeout);
		REQUIRE(writer->context.use_count() > owners);
		writer.reset();
		REQUIRE(pending.wait_for(std::chrono::milliseconds(100)) == std::future_status::timeout);
		if (!expire) {
			head.reset();
		}
		auto result = pending.get();
		REQUIRE(result->HasError() == expire);
		if (expire) {
			REQUIRE(result->GetError().find("Query exceeded maximum execution time") != string::npos);
		}
		result.reset();
		head.reset();
		REQUIRE_FALSE(prepared->TryGetContext());
		RunFifoQuery(control, expire ? "INSERT INTO rocks.main.t VALUES (4)" : "INSERT INTO rocks.main.t VALUES (3)");
	}
	auto rows = RunFifoQuery(control, "SELECT count(*),sum(id) FROM rocks.main.t");
	REQUIRE(rows->Collection().GetValue(0, 0).GetValue<int64_t>() == 3);
	REQUIRE(rows->Collection().GetValue(1, 0).GetValue<int64_t>() == 8);
}

TEST_CASE("Explicit first writes hand off the table before the next writer takes a snapshot",
          "[rocks_write_fifo_explicit]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection owner(db), next(db);
	RunFifoQuery(owner,
	             "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	RunFifoQuery(owner, "ATTACH " + SQLString::ToString(TestCreatePath("fifo-explicit")) + " AS rocks (TYPE rocksdb)");
	RunFifoQuery(owner, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, v BIGINT)");
	RunFifoQuery(owner, "CREATE TABLE rocks.main.u(id BIGINT PRIMARY KEY)");
	RunFifoQuery(owner, "INSERT INTO rocks.main.t VALUES (1,0),(2,0)");
	for (auto connection : {std::ref(owner), std::ref(next)}) {
		RunFifoQuery(connection.get(), "SET max_execution_time=3000");
	}
	for (bool commit : {false, true}) {
		owner.BeginTransaction();
		RunFifoQuery(owner, "UPDATE rocks.main.t SET v=v+1 WHERE id=1");
		RunFifoQuery(owner, "DELETE FROM rocks.main.t WHERE id=2");
		next.BeginTransaction();
		auto update =
		    std::async(std::launch::async, [&] { return next.Query("UPDATE rocks.t SET v=v+10 WHERE id=1"); });
		const auto blocked = update.wait_for(std::chrono::milliseconds(150));
		if (commit) {
			owner.Commit();
		} else {
			owner.Rollback();
		}
		auto result = update.get();
		REQUIRE(blocked == std::future_status::timeout);
		REQUIRE_FALSE(result->HasError());
		auto rows = RunFifoQuery(next, "SELECT count(*),sum(v) FROM rocks.main.t");
		REQUIRE(rows->Collection().GetValue(0, 0).GetValue<int64_t>() == (commit ? 1 : 2));
		REQUIRE(rows->Collection().GetValue(1, 0).GetValue<int64_t>() == (commit ? 11 : 10));
		next.Rollback();
	}
	// Neither transaction may wait for another ticket after taking its snapshot.
	owner.BeginTransaction();
	next.BeginTransaction();
	RunFifoQuery(owner, "INSERT INTO rocks.main.t VALUES (3,0)");
	RunFifoQuery(next, "INSERT INTO rocks.main.u VALUES (1)");
	RunFifoQuery(owner, "INSERT INTO rocks.main.u VALUES (2)");
	RunFifoQuery(next, "INSERT INTO rocks.main.t VALUES (4,0)");
	next.Rollback();
	owner.Rollback();
	RunFifoQuery(next, "INSERT INTO rocks.main.t VALUES (3,0)");
}

TEST_CASE("Joined Rocks writers retain explicit transaction visibility while a table ticket is held",
          "[rocks_write_fifo_shared]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection control(db), owner(db), member(db);
	RunFifoQuery(control,
	             "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	RunFifoQuery(control, "ATTACH " + SQLString::ToString(TestCreatePath("fifo-shared")) + " AS rocks (TYPE rocksdb)");
	RunFifoQuery(control, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY)");
	control.BeginTransaction();
	auto &queue = Catalog::GetCatalog(*control.context, "rocks").Cast<RocksCatalog>().WriteQueue();
	control.Commit();
	auto head = make_uniq<RocksWriteQueue::Ticket>(queue, BufferManager::GetBufferManager(*db.instance), "main", "t");
	for (auto connection : {std::ref(owner), std::ref(member), std::ref(control)}) {
		RunFifoQuery(connection.get(), "SET max_execution_time=3000");
	}
	auto count = [](Connection &connection) {
		return RunFifoQuery(connection, "SELECT count(*) FROM rocks.main.t")
		    ->Collection()
		    .GetValue(0, 0)
		    .GetValue<int64_t>();
	};
	for (bool commit : {false, true}) {
		owner.BeginTransaction();
		const auto id = RunFifoQuery(owner, "SELECT share_transaction()")->Collection().GetValue(0, 0).ToString();
		RunFifoQuery(member, "JOIN TRANSACTION " + SQLString::ToString(id));
		RunFifoQuery(member, "INSERT INTO rocks.main.t VALUES (1)");
		REQUIRE(count(owner) == 1);
		RunFifoQuery(owner, "INSERT INTO rocks.main.t VALUES (2)");
		REQUIRE(count(member) == 2);
		member.Commit();
		REQUIRE(count(control) == 0);
		if (commit) {
			owner.Commit();
		} else {
			owner.Rollback();
		}
		REQUIRE(count(control) == (commit ? 2 : 0));
	}
	head.reset();
	RunFifoQuery(control, "INSERT INTO rocks.main.t VALUES (3)");
	REQUIRE(count(control) == 3);
}

TEST_CASE("Queued writes follow a newly visible earlier schema before binding", "[rocks_write_fifo_ddl]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection control(db), writer(db);
	RunFifoQuery(control,
	             "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	RunFifoQuery(control, "ATTACH " + SQLString::ToString(TestCreatePath("fifo-ddl")) + " AS rocks (TYPE rocksdb)");
	RunFifoQuery(control, "CREATE SCHEMA rocks.alt");
	RunFifoQuery(control, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY)");
	RunFifoQuery(writer, "SET search_path='rocks.alt,rocks.main'");
	RunFifoQuery(writer, "SET max_execution_time=5000");
	control.BeginTransaction();
	auto &queue = Catalog::GetCatalog(*control.context, "rocks").Cast<RocksCatalog>().WriteQueue();
	control.Commit();
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto main_head = make_uniq<RocksWriteQueue::Ticket>(queue, manager, "main", "t");
	auto pending = std::async(std::launch::async, [&] { return writer.Query("INSERT INTO t VALUES (7)"); });
	const auto before = pending.wait_for(std::chrono::milliseconds(150));
	RunFifoQuery(control, "CREATE TABLE rocks.alt.t(id BIGINT PRIMARY KEY)");
	auto alt_head = make_uniq<RocksWriteQueue::Ticket>(queue, manager, "alt", "t");
	main_head.reset();
	const auto after = pending.wait_for(std::chrono::milliseconds(200));
	RunFifoQuery(control, "SET max_execution_time=2000");
	RunFifoQuery(control, "INSERT INTO rocks.main.t VALUES (8)");
	alt_head.reset();
	auto result = pending.get();
	REQUIRE(before == std::future_status::timeout);
	REQUIRE(after == std::future_status::timeout);
	REQUIRE_FALSE(result->HasError());
	REQUIRE(
	    RunFifoQuery(control, "SELECT sum(id) FROM rocks.main.t")->Collection().GetValue(0, 0).GetValue<int64_t>() ==
	    8);
	REQUIRE(RunFifoQuery(control, "SELECT sum(id) FROM rocks.alt.t")->Collection().GetValue(0, 0).GetValue<int64_t>() ==
	        7);
}

TEST_CASE("Short write tickets preserve table order across cancellation and release", "[rocks_write_fifo]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	RocksWriteQueue queue;
	using Ticket = RocksWriteQueue::Ticket;
	const auto baseline = manager.GetUsedMemory();
	{
		auto first = make_uniq<Ticket>(queue, manager, "main", "t");
		first->Wait([] {});
		auto cancelled = make_uniq<Ticket>(queue, manager, "main", "t");
		auto next = make_uniq<Ticket>(queue, manager, "main", "t");
		Ticket last(queue, manager, "main", "t");
		Ticket other(queue, manager, "main", "u");
		Ticket schema(queue, manager, "other", "t");
		auto once = [calls = idx_t(0)]() mutable {
			if (++calls > 1) {
				throw InterruptException("queue cancelled");
			}
		};
		other.Wait(once);
		schema.Wait(once);
		REQUIRE_THROWS_MATCHES(cancelled->Wait(once), std::exception,
		                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("queue cancelled")));
		cancelled.reset();
		REQUIRE_THROWS_MATCHES(next->Wait(once), std::exception,
		                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("queue cancelled")));
		first.reset();
		next->Wait(once);
		REQUIRE_THROWS_MATCHES(last.Wait(once), std::exception,
		                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("queue cancelled")));
		next.reset();
		last.Wait(once);
		REQUIRE(manager.GetUsedMemory() > baseline);
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
}

TEST_CASE("Rocks FIFO rejects changed targets and hands off the original ticket", "[rocks_write_fifo_target]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto baseline = manager.GetUsedMemory();
	RocksWriteQueue queue, other;
	using Ticket = RocksWriteQueue::Ticket;
	{
		auto head = make_uniq<Ticket>(queue, manager, "main", "t");
		Ticket next(queue, manager, "main", "t");
		head->CheckTarget(queue, "Main", "T");
		const auto changed = ExceptionMatches(ExceptionType::TRANSACTION, Catch::Contains("write target changed"));
		REQUIRE_THROWS_MATCHES(head->CheckTarget(queue, "alt", "t"), std::exception, changed);
		REQUIRE_THROWS_MATCHES(head->CheckTarget(queue, "main", "u"), std::exception, changed);
		REQUIRE_THROWS_MATCHES(head->CheckTarget(other, "main", "t"), std::exception, changed);
		head.reset();
		REQUIRE_FALSE(next.Wait([] {}));
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
}

TEST_CASE("Rocks FIFO breaks cross-table nested wait cycles without rejecting unblocked owners",
          "[rocks_write_fifo_cycle]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto baseline = manager.GetUsedMemory();
	RocksWriteQueue queue;
	using Ticket = RocksWriteQueue::Ticket;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	std::promise<void> ready[3];
	std::shared_future<void> arrived[3];
	for (idx_t i = 0; i < 3; ++i) {
		arrived[i] = ready[i].get_future().share();
	}
	auto worker = [&](idx_t i) {
		auto owner = make_shared_ptr<RocksWriteCoordinator>(manager);
		owner->executing_threads.emplace(std::this_thread::get_id(), 1);
		Ticket head(queue, manager, "main", std::to_string(i));
		head.SetOwner(owner);
		ready[i].set_value();
		for (auto &other : arrived) {
			if (other.wait_until(deadline) != std::future_status::ready) {
				return string("startup timeout");
			}
		}
		try {
			Ticket nested(queue, manager, "main", std::to_string((i + 1) % 3));
			nested.Wait([&] {
				if (std::chrono::steady_clock::now() >= deadline) {
					throw InterruptException("nested queue timeout");
				}
			});
			return string();
		} catch (std::exception &ex) {
			return string(ex.what());
		}
	};
	std::future<string> workers[3];
	for (idx_t i = 0; i < 3; ++i) {
		workers[i] = std::async(std::launch::async, worker, i);
	}
	idx_t rejected = 0;
	for (auto &worker_result : workers) {
		const auto result = worker_result.get();
		INFO(result);
		if (!result.empty()) {
			REQUIRE(result.find("own active statement") != string::npos);
			++rejected;
		}
	}
	REQUIRE(rejected == 1);
	REQUIRE(manager.GetUsedMemory() == baseline);
}

TEST_CASE("Concurrent write tickets obey enqueue order even when waits start in reverse", "[rocks_write_fifo]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	RocksWriteQueue queue;
	using Ticket = RocksWriteQueue::Ticket;
	auto head = make_uniq<Ticket>(queue, manager, "main", "t");
	auto second = make_uniq<Ticket>(queue, manager, "main", "t");
	auto third = make_uniq<Ticket>(queue, manager, "main", "t");
	std::atomic<idx_t> order {0};
	std::promise<void> waiting;
	auto started = waiting.get_future();
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	auto check = [&] {
		if (std::chrono::steady_clock::now() >= deadline) {
			throw InterruptException("FIFO handoff timeout");
		}
	};
	auto last = std::async(std::launch::async, [&, ticket = std::move(third)]() mutable {
		bool first = true;
		ticket->Wait([&] {
			check();
			if (first) {
				waiting.set_value();
				first = false;
			}
		});
		const auto rank = ++order;
		ticket.reset();
		return rank;
	});
	REQUIRE(started.wait_until(deadline) == std::future_status::ready);
	head.reset();
	second->Wait(check);
	const auto rank = ++order;
	second.reset();
	REQUIRE(last.get() == 2);
	REQUIRE(rank == 1);
}

TEST_CASE("Insert retains destination index keys across private deletes and native probes",
          "[rocks_lookup_columns][rocks_insert_keys]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &allocator = manager.GetBufferAllocator();
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("insert-index-keys"), 1);
	const auto table = Seed(domain, true);
	// A key above the private maximum can precede a duplicate of that maximum.
	for (bool finished : {false, true}) {
		auto conflict = domain.Begin();
		conflict->BeginStatement();
		DataChunk seed, probes;
		Rows(seed, allocator, {{1, 10}, {7, 70}});
		Rows(probes, allocator, {{9, 90}, {7, 70}, {5, 50}});
		conflict->Stage(table, 1, MutationKind::INSERT, seed, BOTH);
		if (finished) {
			conflict->FinishStatement();
			conflict->BeginStatement();
		}
		REQUIRE_THROWS_MATCHES(
		    conflict->Stage(table, 1, MutationKind::INSERT, probes, BOTH), std::exception,
		    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("Duplicate storage primary key")));
		conflict->Rollback();
	}
	// A cross-tablet batch must still see a pending key in the same statement.
	for (TabletId source : {TabletId(1), TabletId(2)}) {
		CAPTURE(source);
		auto conflict = domain.Begin();
		conflict->BeginStatement();
		DataChunk seed, probes;
		Rows(seed, allocator, {{7, 70}});
		Rows(probes, allocator, {{5, 50}, {7, 70}, {9, 90}});
		conflict->Stage(table, source, MutationKind::INSERT, seed, BOTH);
		REQUIRE_THROWS_MATCHES(
		    conflict->Stage(table, 3 - source, MutationKind::INSERT, probes, BOTH), std::exception,
		    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("Duplicate storage primary key")));
		conflict->Rollback();
	}
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk first, second;
	Rows(first, allocator, {{2, 20}});
	Rows(second, allocator, {{4, 40}, {6, 60}, {7, 70}, {8, 80}, {9, 90}, {10, 100}});
	insert->Stage(table, 1, MutationKind::INSERT, first, BOTH);
	insert->Stage(table, 2, MutationKind::INSERT, second, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	// Probe a committed key at either bound or in the middle, including the other tablet.
	for (int64_t start : {0, 1, 2, 3, 4}) {
		CAPTURE(start);
		auto conflict = domain.Begin();
		conflict->BeginStatement();
		DataChunk batch;
		Rows(batch, allocator, {{start, 10}, {start + 1, 20}, {start + 2, 30}});
		REQUIRE_THROWS_MATCHES(
		    conflict->Stage(table, 1, MutationKind::INSERT, batch, BOTH), std::exception,
		    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("Duplicate storage primary key")));
		conflict->Rollback();
	}
	// Keys between successive probes must not be mistaken for matches.
	auto sparse = domain.Begin();
	sparse->BeginStatement();
	DataChunk gaps;
	Rows(gaps, allocator, {{1, 10}, {3, 30}, {5, 50}});
	sparse->Stage(table, 1, MutationKind::INSERT, gaps, BOTH);
	sparse->FinishStatement();
	sparse->Rollback();
	// A later duplicate must survive both a short gap and a gap exceeding the iterator budget.
	for (int64_t stride : {3, 7}) {
		CAPTURE(stride);
		auto conflict = domain.Begin();
		conflict->BeginStatement();
		DataChunk batch;
		Rows(batch, allocator, {{3 - stride, 10}, {3, 30}, {3 + stride, 50}});
		REQUIRE_THROWS_MATCHES(
		    conflict->Stage(table, 1, MutationKind::INSERT, batch, BOTH), std::exception,
		    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("Duplicate storage primary key")));
		conflict->Rollback();
	}
	auto old = domain.CaptureSnapshot();
	const auto key = EncodePrimaryKey(int64_t(2));
	const auto original = old->Lookup(table, 1, key);
	REQUIRE(original);
	const auto &target = *original;
	auto change = domain.Begin();
	change->BeginStatement();
	DataChunk empty;
	change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&target, 1});
	change->FinishStatement();
	change->BeginStatement();
	DataChunk mixed;
	Rows(mixed, allocator, {{3, 30}, {2, 200}, {1, 10}});
	change->Stage(table, 1, MutationKind::INSERT, mixed, BOTH);
	change->FinishStatement();
	REQUIRE(Commit(*change).state == CommitState::COMMITTED);
	auto current = domain.CaptureSnapshot();
	const auto previous = old->Lookup(table, 1, key);
	const auto replacement = current->Lookup(table, 1, key);
	REQUIRE(previous);
	REQUIRE(replacement);
	REQUIRE(previous->location == target.location);
	REQUIRE_FALSE(replacement->location == target.location);
	auto result = current->LookupColumns(table, 1, mixed.data[0], VALUE_ONLY);
	REQUIRE(result.positions == vector<idx_t>({0, 1, 2}));
	for (idx_t row = 0; row < 3; ++row) {
		REQUIRE(result.batch.GetValue(1, row) == mixed.GetValue(1, row));
	}
	REQUIRE_FALSE(current->Lookup(table, 2, key));
	// Mix an uncommitted insert with committed probes on either side of it.
	auto remove = domain.Begin();
	DataChunk extra;
	Rows(extra, allocator, {{5, 50}});
	remove->BeginStatement();
	remove->Stage(table, 1, MutationKind::INSERT, extra, BOTH);
	remove->FinishStatement();
	vector<RowTarget> targets;
	for (int64_t id : {3, 5, 2}) {
		auto row = remove->Lookup(table, 1, EncodePrimaryKey(id));
		REQUIRE(row);
		targets.push_back(*row);
	}
	remove->BeginStatement();
	remove->Stage(table, 1, MutationKind::DELETE, empty, {}, targets);
	remove->FinishStatement();
	for (const auto &row : targets) {
		REQUIRE_FALSE(remove->Lookup(table, 1, row.identity.encoded_primary_key));
	}
	REQUIRE(remove->Lookup(table, 1, EncodePrimaryKey(int64_t(1))));
	remove->Rollback();
	auto restored = domain.CaptureSnapshot();
	REQUIRE(restored->LookupColumns(table, 1, mixed.data[0], VALUE_ONLY).positions == result.positions);
	REQUIRE_FALSE(restored->Lookup(table, 1, EncodePrimaryKey(int64_t(5))));
	auto duplicate = domain.Begin();
	duplicate->BeginStatement();
	REQUIRE_THROWS_MATCHES(
	    duplicate->Stage(table, 1, MutationKind::INSERT, second, BOTH), std::exception,
	    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("Duplicate storage primary key")));
	REQUIRE_THROWS(duplicate->PrepareCommit());
	duplicate->Rollback();
}

TEST_CASE("Ordered mutation targets handle intervening keys and iterator pressure", "[rocks_mutation_targets]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	migration::NativeResourceOptions limits;
	limits.max_iterators = 1;
	NativeDeltaOptions backend;
	auto native = domain_detail::CreateHostNativeResources(manager, limits);
	backend.native_resources = native;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("ordered-targets"), 1,
	                     StorageOptions {}, backend);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk rows;
	Rows(rows, manager.GetBufferAllocator(), {{-2, 1}, {-1, 2}, {0, 3}, {1, 4}});
	insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto old = domain.CaptureSnapshot();
	for (bool pressure : {false, true}) {
		auto change = domain.Begin();
		vector<RowTarget> targets;
		for (int64_t id : {-2, 0, 1}) {
			auto row = old->Lookup(table, 1, EncodePrimaryKey(id));
			REQUIRE(row);
			targets.push_back(*row);
		}
		change->BeginStatement();
		if (pressure) {
			REQUIRE(native->TryAcquireIterator());
		}
		DataChunk empty;
		change->Stage(table, 1, MutationKind::DELETE, empty, {}, targets);
		if (pressure) {
			native->ReleaseIterator();
		}
		change->FinishStatement();
		REQUIRE_FALSE(change->Lookup(table, 1, EncodePrimaryKey(int64_t(0))));
		REQUIRE(change->Lookup(table, 1, EncodePrimaryKey(int64_t(-1))));
		change->Rollback();
		REQUIRE(old->Lookup(table, 1, EncodePrimaryKey(int64_t(0))));
	}
}

TEST_CASE("Mutation target encodings follow interleaved row groups and survive caller release",
          "[rocks_mutation_targets][rocks_lookup_columns]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &allocator = manager.GetBufferAllocator();
	StorageOptions options;
	options.rowgroup_max_rows = 2;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("interleaved-targets"), 1,
	                     options);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk first, second;
	Rows(first, allocator, {{1, 10}, {2, 20}});
	Rows(second, allocator, {{3, 30}, {4, 40}});
	insert->Stage(table, 1, MutationKind::INSERT, first, BOTH);
	insert->Stage(table, 1, MutationKind::INSERT, second, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto old = domain.CaptureSnapshot();
	REQUIRE(old->RowGroups(table, 1).size() == 2);
	vector<RowTarget> targets;
	for (int64_t id : {2, 3, 1}) {
		auto target = old->Lookup(table, 1, EncodePrimaryKey(id));
		REQUIRE(target);
		targets.push_back(*target);
	}
	DataChunk values;
	values.Initialize(allocator, {LogicalType::BIGINT}, 3);
	{
		auto writer = FlatVector::Writer<int64_t>(values.data[0], 3);
		for (auto value : {200, 300, 100}) {
			writer.WriteValue(value);
		}
	}
	auto change = domain.Begin();
	change->BeginStatement();
	{
		auto batch = targets;
		change->Stage(table, 1, MutationKind::UPDATE, values, VALUE_ONLY, batch);
	}
	const auto encoded = targets.size() * (ROW_TARGET_FIXED_BYTES + 8);
	REQUIRE(change->WriteMetrics().primary_target_encoded_bytes == encoded);
	change->FinishStatement();
	REQUIRE(Commit(*change).state == CommitState::COMMITTED);
	auto updated = domain.CaptureSnapshot();
	auto rows = updated->LookupColumns(table, 1, first.data[0], VALUE_ONLY);
	REQUIRE(rows.batch.GetValue(1, 0) == Value::BIGINT(100));
	REQUIRE(rows.batch.GetValue(1, 1) == Value::BIGINT(200));
	DataChunk empty;
	auto duplicate = domain.Begin();
	duplicate->BeginStatement();
	{
		auto batch = targets;
		duplicate->Stage(table, 1, MutationKind::UPDATE, values, VALUE_ONLY, batch);
	}
	REQUIRE_THROWS_MATCHES(duplicate->Stage(table, 1, MutationKind::DELETE, empty, {}, {&targets[1], 1}),
	                       std::exception, ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("same row")));
	duplicate->Rollback();
	auto remove = domain.Begin();
	remove->BeginStatement();
	remove->Stage(table, 1, MutationKind::DELETE, empty, {}, targets);
	targets.clear();
	REQUIRE(remove->WriteMetrics().primary_target_encoded_bytes == encoded);
	remove->FinishStatement();
	REQUIRE(Commit(*remove).state == CommitState::COMMITTED);
	auto current = domain.CaptureSnapshot();
	REQUIRE(current->LookupColumns(table, 1, first.data[0], VALUE_ONLY).positions.empty());
	REQUIRE(current->LookupColumns(table, 1, second.data[0], VALUE_ONLY).positions == vector<idx_t> {1});
	REQUIRE(updated->LookupColumns(table, 1, second.data[0], VALUE_ONLY).batch.GetValue(1, 0) == Value::BIGINT(300));
}

TEST_CASE("Read workspace follows original page boundaries and rejects truncated ordinals",
          "[rocks_workspace_page_directory]") {
	using domain_detail::ReadPageWorkspaceBound;
	StorageTableInfo table;
	table.definition.columns = {{11, LogicalType::BIGINT, false}, {22, LogicalType::VARCHAR, true}};
	table.definition.primary_key_column = 11;
	StorageRowGroupInfo group;
	group.row_group_id = 1;
	group.row_count = 5;
	group.page_set_count = 2;
	group.delta_rows_per_range = 4;
	group.pages = {{0, 0, 0, 2, 80}, {1, 0, 0, 2, 88}, {0, 1, 2, 3, 88}, {1, 1, 2, 3, 100}};
	group.bytes = 356;
	REQUIRE(migration::codec::ValidateGroup(2, group).ok());
	auto invalid = group;
	invalid.pages[3] = invalid.pages[2];
	invalid.bytes -= 12;
	REQUIRE_FALSE(migration::codec::ValidateGroup(2, invalid).ok());
	invalid = group;
	invalid.pages[3].row_count--;
	REQUIRE_FALSE(migration::codec::ValidateGroup(2, invalid).ok());
	invalid = group;
	invalid.pages[3].first_row_ordinal--;
	REQUIRE_FALSE(migration::codec::ValidateGroup(2, invalid).ok());
	invalid = group;
	std::swap(invalid.pages[0], invalid.pages[1]);
	REQUIRE_FALSE(migration::codec::ValidateGroup(2, invalid).ok());
	const vector<uint32_t> projected {22};
	for (idx_t first : {idx_t(0), idx_t(1)}) {
		REQUIRE(ReadPageWorkspaceBound(table, group, first, projected, false, 2, 3, 1 << 20) == 69536);
	}
	for (idx_t first : {idx_t(2), idx_t(3), idx_t(4)}) {
		REQUIRE(ReadPageWorkspaceBound(table, group, first, projected, false, 2, 3, 70640) == 70640);
		REQUIRE_THROWS_WITH(ReadPageWorkspaceBound(table, group, first, projected, false, 2, 3, 70639),
		                    Catch::Contains("Read page exceeds workspace"));
		REQUIRE(ReadPageWorkspaceBound(table, group, first, projected, true, 2, 3, 75408) == 75408);
		REQUIRE(ReadPageWorkspaceBound(table, group, first, {}, true, 2, 3, 70304) == 70304);
	}
	for (const vector<uint32_t> projection : {vector<uint32_t> {11, 22}, {22, 11}}) {
		REQUIRE(ReadPageWorkspaceBound(table, group, 2, projection, false, 2, 3, 75408) == 75408);
		REQUIRE(ReadPageWorkspaceBound(table, group, 2, projection, true, 2, 3, 75408) == 75408);
		REQUIRE_THROWS_WITH(ReadPageWorkspaceBound(table, group, 2, projection, false, 2, 3, 75407),
		                    Catch::Contains("Read page exceeds workspace"));
	}
	REQUIRE(ReadPageWorkspaceBound(table, group, 2, vector<uint32_t> {22, 22}, false, 2, 3, 1 << 20) == 75744);
	REQUIRE_THROWS_WITH(ReadPageWorkspaceBound(table, group, 2, vector<uint32_t> {22, 33}, false, 2, 3, 1 << 20),
	                    Catch::Contains("Unknown page column"));
	for (idx_t first : {idx_t(5), idx_t(UINT32_MAX) + 1, idx_t(UINT64_MAX)}) {
		REQUIRE_THROWS_WITH(ReadPageWorkspaceBound(table, group, first, projected, false, 2, 3, 1 << 20),
		                    Catch::Contains("Read has no original primary page"));
	}
}

TEST_CASE("Read workspace page directory cost includes the original budget calculation",
          "[.][rocks_workspace_page_cost]") {
	using domain_detail::ReadPageWorkspaceBound;
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto path = FileSystem::GetEnvVariable("DUCKDB_ROCKS_BASE_SCALE_PROOF");
	REQUIRE_FALSE(path.empty());
	auto file =
	    fs.OpenFile(path + ".page_workspace.csv", FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
	string text = "columns,pages,projection,path,sample,probes,duration_ns,checksum\n";
	constexpr idx_t probes = 4096, limit = 1ULL << 30;
	for (const auto dimensions : {std::pair<uint32_t, uint32_t> {2, 256}, {32, 256}, {128, 256}, {32, 2048}}) {
		const auto columns = dimensions.first, pages = dimensions.second;
		const uint32_t rows_per_page = 524288 / pages;
		StorageTableInfo table;
		table.definition.primary_key_column = 11;
		vector<uint32_t> full_projection;
		for (uint32_t column = 0; column < columns; ++column) {
			const auto id = 11 + column * 7;
			table.definition.columns.push_back({id, LogicalType::BIGINT, column != 0});
			full_projection.push_back(id);
		}
		StorageRowGroupInfo group;
		group.row_group_id = 1;
		group.row_count = 524288;
		group.page_set_count = pages;
		group.delta_rows_per_range = 4096;
		for (uint32_t page = 0; page < pages; ++page) {
			for (uint32_t column = 0; column < columns; ++column) {
				group.pages.push_back({column, page, page * rows_per_page, rows_per_page, 64 + rows_per_page * 8});
				group.bytes += group.pages.back().page_bytes;
			}
		}
		REQUIRE(migration::codec::ValidateGroup(columns, group).ok());
		vector<uint32_t> rows;
		uint64_t expected_page = 0;
		for (idx_t i = 0; i < probes; ++i) {
			rows.push_back((i * 104729) % group.row_count);
			expected_page += rows.back() / rows_per_page + 1;
		}
		for (idx_t layout = 0; layout < 3; ++layout) {
			const bool targets = layout == 1;
			auto projection = targets ? vector<uint32_t> {18} : full_projection;
			if (layout == 2) {
				std::reverse(projection.begin(), projection.end());
			}
			const auto expected_work = ReadPageWorkspaceBound(table, group, 0, projection, targets, 17, 1, limit);
			for (auto row : rows) {
				REQUIRE(ReadPageWorkspaceBound(table, group, row, projection, targets, 17, 1, limit) == expected_work);
			}
			for (idx_t pass = 0; pass < 10; ++pass) {
				for (idx_t offset = 0; offset < 2; ++offset) {
					const bool control = (pass + offset) % 2;
					uint64_t checksum = 0;
					const auto begin = std::chrono::steady_clock::now();
					for (auto row : rows) {
						if (control) {
							const auto page = migration::codec::FindGroupPrimaryPage(group, row);
							checksum += page ? page->page_ordinal + 1 : 0;
						} else {
							checksum += ReadPageWorkspaceBound(table, group, row, projection, targets, 17, 1, limit);
						}
					}
					const auto duration =
					    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - begin)
					        .count();
					REQUIRE(checksum == (control ? expected_page : expected_work * probes));
					if (pass >= 2) {
						text += std::to_string(columns) + "," + std::to_string(pages) + "," +
						        (targets       ? "targets"
						         : layout == 2 ? "reverse"
						                       : "all") +
						        "," + (control ? "page_control" : "workspace") + "," + std::to_string(pass - 2) + "," +
						        std::to_string(probes) + "," + std::to_string(duration) + "," +
						        std::to_string(checksum) + "\n";
					}
				}
			}
		}
	}
	fs.Write(*file, text.data(), text.size(), 0);
	file->Sync();
}

TEST_CASE("Original primary page lookup respects uneven page boundaries", "[rocks_lookup_page_directory]") {
	for (uint32_t columns : {1, 2, 17}) {
		StorageRowGroupInfo group;
		group.row_group_id = 1;
		for (uint32_t rows : {1, 7, 4, 9, 2, 5}) {
			for (uint32_t column = 0; column < columns; ++column) {
				group.pages.push_back({column, group.page_set_count, uint32_t(group.row_count), rows, 64 + rows * 8});
				group.bytes += group.pages.back().page_bytes;
			}
			group.row_count += rows;
			++group.page_set_count;
		}
		REQUIRE(migration::codec::ValidateGroup(columns, group).ok());
		for (uint32_t row = 0; row < group.row_count; ++row) {
			const auto page = migration::codec::FindGroupPrimaryPage(group, row);
			REQUIRE(page);
			REQUIRE(page->column_id == 0);
			REQUIRE(row >= page->first_row_ordinal);
			REQUIRE(row - page->first_row_ordinal < page->row_count);
			REQUIRE(page.get() == migration::codec::FindGroupPage(group, 0, page->page_ordinal));
		}
		REQUIRE_FALSE(migration::codec::FindGroupPrimaryPage(group, group.row_count));
		REQUIRE_FALSE(migration::codec::FindGroupPrimaryPage(group, UINT32_MAX));
	}
	REQUIRE_FALSE(migration::codec::FindGroupPrimaryPage(StorageRowGroupInfo {}, 0));
}

TEST_CASE("Original primary page directory lookup cost is isolated from data IO", "[.][rocks_lookup_page_cost]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto path = FileSystem::GetEnvVariable("DUCKDB_ROCKS_BASE_SCALE_PROOF");
	REQUIRE_FALSE(path.empty());
	auto file =
	    fs.OpenFile(path + ".lookup_page.csv", FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
	string text = "columns,pages,pattern,path,sample,probes,duration_ns,checksum\n";
	constexpr idx_t probes = 4096;
	for (const auto dimensions : {std::pair<uint32_t, uint32_t> {2, 256}, {32, 256}, {128, 256}, {32, 2048}}) {
		const auto columns = dimensions.first, pages = dimensions.second;
		const uint32_t rows_per_page = 524288 / pages;
		StorageRowGroupInfo group;
		group.row_group_id = 1;
		group.row_count = 524288;
		group.page_set_count = pages;
		for (uint32_t page = 0; page < pages; ++page) {
			for (uint32_t column = 0; column < columns; ++column) {
				group.pages.push_back({column, page, page * rows_per_page, rows_per_page, 64 + rows_per_page * 8});
				group.bytes += group.pages.back().page_bytes;
			}
		}
		REQUIRE(migration::codec::ValidateGroup(columns, group).ok());
		for (bool first_page : {false, true}) {
			vector<uint32_t> rows;
			uint64_t expected = 0;
			for (idx_t i = 0; i < probes; ++i) {
				const uint32_t row = first_page ? i % rows_per_page : (i * 104729) % group.row_count;
				rows.push_back(row);
				expected += row / rows_per_page + 1;
				const auto page = migration::codec::FindGroupPrimaryPage(group, row);
				REQUIRE(page);
				REQUIRE(page->page_ordinal == row / rows_per_page);
			}
			for (idx_t pass = 0; pass < 10; ++pass) {
				for (idx_t offset = 0; offset < 2; ++offset) {
					const bool direct = (pass + offset) % 2;
					uint64_t checksum = 0;
					const auto begin = std::chrono::steady_clock::now();
					for (auto row : rows) {
						const auto page = direct ? migration::codec::FindGroupPage(group, 0, row / rows_per_page)
						                         : migration::codec::FindGroupPrimaryPage(group, row).get();
						checksum += page ? page->page_ordinal + 1 : 0;
					}
					const auto duration =
					    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - begin)
					        .count();
					REQUIRE(checksum == expected);
					if (pass >= 2) {
						text += std::to_string(columns) + "," + std::to_string(pages) + "," +
						        (first_page ? "first" : "spread") + "," + (direct ? "direct" : "row") + "," +
						        std::to_string(pass - 2) + "," + std::to_string(probes) + "," +
						        std::to_string(duration) + "," + std::to_string(checksum) + "\n";
					}
				}
			}
		}
	}
	fs.Write(*file, text.data(), text.size(), 0);
	file->Sync();
}

TEST_CASE("Column lookup gathers original page boundaries before and after Base landing",
          "[rocks_lookup_page_directory][rocks_lookup_columns]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("lookup-page-boundaries"), 1);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	for (idx_t batch = 0; batch < 16; ++batch) {
		DataChunk input;
		input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::BIGINT}, 17);
		{
			auto keys = FlatVector::Writer<int64_t>(input.data[0], 17);
			auto values = FlatVector::Writer<int64_t>(input.data[1], 17);
			for (idx_t row = 0; row < 17; ++row) {
				const auto key = int64_t(batch * 17 + row + 1);
				keys.WriteValue(key);
				if (key % 7) {
					values.WriteValue(key * 10);
				} else {
					values.WriteNull();
				}
			}
		}
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	}
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	insert.reset();
	const vector<int64_t> ids {272, 1, 18, 17, 137, 272, -1, 999, 7};
	Vector keys(LogicalType::BIGINT, ids.size());
	{
		auto writer = FlatVector::Writer<int64_t>(keys, ids.size());
		for (auto id : ids) {
			writer.WriteValue(id);
		}
	}
	for (bool landed : {false, true}) {
		if (landed) {
			FlushBase(domain, table);
		}
		auto view = domain.CaptureSnapshot();
		REQUIRE(view->RowGroups(table, 1).size() == 1);
		REQUIRE(view->RowGroup(table, 1).page_set_count == 16);
		const auto result = view->LookupColumns(table, 1, keys, VALUE_ONLY);
		REQUIRE(result.positions == vector<idx_t>({0, 1, 2, 3, 4, 5, 8}));
		for (idx_t row = 0; row < result.positions.size(); ++row) {
			const auto id = ids[result.positions[row]];
			REQUIRE(result.batch.GetValue(0, row).GetValue<int64_t>() == id);
			const auto value = result.batch.GetValue(1, row);
			REQUIRE(value.IsNull() == (id % 7 == 0));
			if (id % 7) {
				REQUIRE(value.GetValue<int64_t>() == id * 10);
			}
		}
	}
	auto old = domain.CaptureSnapshot();
	REQUIRE(old->RowGroup(table, 1).delta_rows_per_range >= 272);
	auto change = domain.Begin();
	const auto target = *change->Lookup(table, 1, EncodePrimaryKey(int64_t(272)));
	change->BeginStatement();
	DataChunk value;
	value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
	FlatVector::Writer<int64_t>(value.data[0], 1).WriteNull();
	change->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
	change->FinishStatement();
	auto check = [&](auto &view) {
		const auto result = view.LookupColumns(table, 1, keys, VALUE_ONLY);
		REQUIRE(result.positions == vector<idx_t>({0, 1, 2, 3, 4, 5, 8}));
		REQUIRE(result.metrics.delta_ranges == 1);
		REQUIRE(result.metrics.delta_records == 1);
		REQUIRE(result.metrics.delta_decoded_pages == 1);
		REQUIRE(result.metrics.delta_scattered_values == 2);
		REQUIRE(result.batch.GetValue(1, 0).IsNull());
		REQUIRE(result.batch.GetValue(1, 5).IsNull());
		REQUIRE(result.batch.GetValue(1, 1) == Value::BIGINT(10));
	};
	check(*change);
	REQUIRE(Commit(*change).state == CommitState::COMMITTED);
	auto current = domain.CaptureSnapshot();
	check(*current);
	const auto previous = old->LookupColumns(table, 1, keys, VALUE_ONLY);
	REQUIRE(previous.batch.GetValue(1, 0) == Value::BIGINT(2720));
	REQUIRE(previous.metrics.delta_records == 0);
}

TEST_CASE("Original column lookup preserves probe positions duplicates and snapshot values", "[rocks_lookup_columns]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 2;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("original-column-lookup"), 1,
	                     options);
	const auto table = Seed(domain);
	for (int64_t id = 1; id <= 3; ++id) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{id, id * 10}});
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	auto old = domain.CaptureSnapshot();
	auto change = domain.Begin();
	const auto second = *change->Lookup(table, 1, EncodePrimaryKey(int64_t(2)));
	const auto third = *change->Lookup(table, 1, EncodePrimaryKey(int64_t(3)));
	change->BeginStatement();
	DataChunk empty, value;
	value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
	FlatVector::Writer<int64_t>(value.data[0], 1).WriteNull();
	change->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&third, 1});
	change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&second, 1});
	change->FinishStatement();
	REQUIRE(Commit(*change).state == CommitState::COMMITTED);
	Vector keys(LogicalType::BIGINT);
	{
		auto writer = FlatVector::Writer<int64_t>(keys, 5);
		for (int64_t id : {3, 999, 1, 3, 2}) {
			writer.WriteValue(id);
		}
	}
	auto verify = [&]<class VIEW>(VIEW &view, bool previous) {
		auto result = view.LookupColumns(table, 1, keys, VALUE_ONLY);
		REQUIRE(result.projection == vector<uint32_t> {2});
		REQUIRE(result.positions == (previous ? vector<idx_t> {0, 2, 3, 4} : vector<idx_t> {0, 2, 3}));
		REQUIRE(result.metrics.lookup_values_copied == result.positions.size() * 2);
		REQUIRE(result.batch.ColumnCount() == 2);
		REQUIRE(result.batch.GetValue(0, 0).template GetValue<int64_t>() == 3);
		REQUIRE(result.batch.GetValue(0, 1).template GetValue<int64_t>() == 1);
		REQUIRE(result.batch.GetValue(0, 2).template GetValue<int64_t>() == 3);
		REQUIRE(result.batch.GetValue(1, 0).IsNull() == !previous);
		REQUIRE(result.batch.GetValue(1, 1).template GetValue<int64_t>() == 10);
	};
	verify(*old, true);
	auto current = domain.CaptureSnapshot();
	verify(*current, false);
	auto transaction = domain.Begin();
	verify(*transaction, false);
}

TEST_CASE("Selected Base reads decode each physical page once for duplicate probes", "[rocks_selected_base]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("selected-base-probes");
	fs.CreateDirectory(root);
	BaseFileOptions options;
	options.page_rows = 3;
	DataChunk input;
	input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
	{
		auto writer = FlatVector::Writer<int64_t>(input.data[0], 10);
		for (int64_t id = 7; id < 17; ++id) {
			writer.WriteValue(id * 10);
		}
	}
	BaseSegmentWriter writer(fs, manager, root, {1, 2, 3, 1, 7, 7}, {{1, LogicalType::BIGINT}}, options);
	writer.Append(input);
	auto prepared = writer.Finish();
	BaseSegmentReader reader(fs, manager, root, prepared.Reference(), {7, 10, 7}, {{1, LogicalType::BIGINT}}, options);
	const std::array<uint32_t, 4> probes {16, 7, 16, 10};
	auto check = [&]<class READER>(READER &source) {
		DataChunk result;
		ScanReadMetrics metrics;
		source.ReadSelected(probes, result, &metrics);
		REQUIRE(metrics.base_io_grant_ns == 0);
		REQUIRE(metrics.base_payload_file_read_ns > 0);
		REQUIRE(metrics.base_payload_file_read_ns <= metrics.base_payload_read_ns);
		REQUIRE(result.size() == 4);
		REQUIRE(result.GetValue(0, 0).GetValue<int64_t>() == 160);
		REQUIRE(result.GetValue(0, 1).GetValue<int64_t>() == 70);
		REQUIRE(result.GetValue(0, 2).GetValue<int64_t>() == 160);
		REQUIRE(result.GetValue(0, 3).GetValue<int64_t>() == 100);
		REQUIRE(source.Metrics().pages_decoded == 3);
		const std::array<uint32_t, 1> invalid {17};
		REQUIRE_THROWS(source.ReadSelected(invalid, result));
		REQUIRE(result.GetValue(0, 0).GetValue<int64_t>() == 160);
	};
	check(reader);
	const std::array<uint32_t, 4> matching_bounds[] {{7, 9, 8, 10}, {7, 8, 8, 10}};
	for (const auto &edge_probes : matching_bounds) {
		DataChunk result;
		reader.ReadSelected(edge_probes, result);
		REQUIRE(result.size() == edge_probes.size());
		for (idx_t row = 0; row < edge_probes.size(); ++row) {
			REQUIRE(result.GetValue(0, row).GetValue<int64_t>() == int64_t(edge_probes[row]) * 10);
		}
	}
}

TEST_CASE("Column lookup shares one bitmap decision for all probes in a group", "[rocks_lookup_bitmap_once]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("lookup-one-bitmap");
	TableId table;
	RowGroupId deleted_group;
	{
		StorageOptions options;
		options.rowgroup_max_rows = 2;
		StorageDomain domain(fs, manager, root, 1, options);
		table = Seed(domain);
		for (int64_t id = 1; id <= 3; ++id) {
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk input;
			Rows(input, manager.GetBufferAllocator(), {{id, id * 10}});
			insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		auto remove = domain.Begin();
		const auto target = *remove->Lookup(table, 1, EncodePrimaryKey(int64_t(2)));
		deleted_group = target.location.row_group_id;
		remove->BeginStatement();
		DataChunk empty;
		remove->Stage(table, 1, MutationKind::DELETE, empty, {}, {&target, 1});
		remove->FinishStatement();
		REQUIRE(Commit(*remove).state == CommitState::COMMITTED);
	}
	auto read = [&]() {
		StorageDomain domain(fs, manager, root, 1);
		auto snapshot = domain.CaptureSnapshot();
		REQUIRE(snapshot->Lookup(table, 1, EncodePrimaryKey(int64_t(1))));
		REQUIRE(snapshot->Lookup(table, 1, EncodePrimaryKey(int64_t(3))));
		Vector keys(LogicalType::BIGINT);
		{
			auto writer = FlatVector::Writer<int64_t>(keys, 3);
			for (int64_t id : {1, 3, 3}) {
				writer.WriteValue(id);
			}
		}
		const auto previous = rocksdb::GetPerfLevel();
		struct Restore {
			rocksdb::PerfLevel level;
			~Restore() {
				rocksdb::SetPerfLevel(level);
			}
		} restore {previous};
		rocksdb::SetPerfLevel(rocksdb::kEnableCount);
		rocksdb::get_perf_context()->Reset();
		const auto result = snapshot->LookupColumns(table, 1, keys, VALUE_ONLY);
		const auto bytes = rocksdb::get_perf_context()->get_read_bytes;
		REQUIRE(result.batch.size() == 3);
		REQUIRE(result.batch.GetValue(1, 0).GetValue<int64_t>() == 10);
		return bytes;
	};
	const auto with_bitmap = read();
	idx_t bitmap_bytes;
	{
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		const auto key = BitmapKey(1, table, 1, deleted_group);
		bitmap_bytes = core->GetRequired(migration::ForegroundReadOptions(), key).size();
		Check(core->db->Delete(migration::ForegroundWriteOptions(true), key));
	}
	const auto without_bitmap = read();
	REQUIRE(with_bitmap - without_bitmap == bitmap_bytes);
}

TEST_CASE("Column lookup owns projected values after private rollback and Base source release",
          "[rocks_lookup_columns]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto payload = string(8192, 'x') + string("\0tail", 5);
	for (const bool published : {false, true}) {
		ColumnLookupResult retained;
		{
			StorageOptions options;
			options.rowgroup_max_rows = 1;
			auto domain = make_uniq<StorageDomain>(
			    fs, manager, TestCreatePath(published ? "lookup-base-owner" : "lookup-private-owner"), 1, options);
			auto writer = domain->Begin();
			writer->BeginStatement();
			const auto table = writer->CreateTable({{{1, LogicalType::BIGINT, false},
			                                         {2, LogicalType::VARCHAR, true},
			                                         {3, LogicalType::DOUBLE, true},
			                                         {4, LogicalType::BOOLEAN, true}},
			                                        1,
			                                        {1}});
			writer->FinishStatement();
			writer->BeginStatement();
			DataChunk input;
			input.Initialize(manager.GetBufferAllocator(),
			                 {LogicalType::BIGINT, LogicalType::VARCHAR, LogicalType::DOUBLE, LogicalType::BOOLEAN});
			FlatVector::Writer<int64_t>(input.data[0], 1).WriteValue(7);
			FlatVector::Writer<string_t>(input.data[1], 1).WriteValue(string_t(payload));
			FlatVector::Writer<double>(input.data[2], 1).WriteValue(2.5);
			FlatVector::Writer<bool>(input.data[3], 1).WriteValue(true);
			const std::array<uint32_t, 4> all {1, 2, 3, 4};
			writer->Stage(table, 1, MutationKind::INSERT, input, all);
			Vector keys(LogicalType::BIGINT);
			{
				auto values = FlatVector::Writer<int64_t>(keys, 3);
				values.WriteValue(7);
				values.WriteValue(999);
				values.WriteValue(7);
			}
			REQUIRE(writer->LookupColumns(table, 1, keys).positions.empty());
			writer->FinishStatement();
			unique_ptr<StorageSnapshot> frozen;
			if (published) {
				REQUIRE(Commit(*writer).state == CommitState::COMMITTED);
				writer.reset();
				FlushBase(*domain, table);
				frozen = domain->CaptureSnapshot();
			} else {
				frozen = make_uniq<StorageSnapshot>(*writer);
			}
			const std::array<uint32_t, 3> projection {4, 2, 3};
			retained = frozen->LookupColumns(table, 1, keys, projection);
			REQUIRE(retained.metrics.lookup_values_copied == 0);
			REQUIRE((retained.metrics.base_payload_bytes > 0) == published);
			REQUIRE(retained.projection == vector<uint32_t>({4, 2, 3}));
			REQUIRE(retained.positions == vector<idx_t>({0, 2}));
			const std::array<uint32_t, 1> primary {1}, unknown {99};
			const std::array<uint32_t, 2> duplicate {2, 2};
			REQUIRE_THROWS(frozen->LookupColumns(table, 1, keys, primary));
			REQUIRE_THROWS(frozen->LookupColumns(table, 1, keys, unknown));
			REQUIRE_THROWS(frozen->LookupColumns(table, 1, keys, duplicate));
			Vector empty(LogicalType::BIGINT);
			const auto missing = frozen->LookupColumns(table, 1, empty);
			REQUIRE(missing.batch.size() == 0);
			REQUIRE(missing.batch.ColumnCount() == 4);
			ReadRequestOptions small;
			small.max_workspace_bytes = 1024;
			REQUIRE_THROWS(frozen->LookupColumns(table, 1, keys, {}, small));
			if (writer) {
				writer->Rollback();
			}
			writer.reset();
			frozen.reset();
			domain.reset();
		}
		REQUIRE(retained.batch.ColumnCount() == 4);
		for (idx_t row = 0; row < 2; ++row) {
			REQUIRE(retained.batch.GetValue(0, row).GetValue<int64_t>() == 7);
			REQUIRE(retained.batch.GetValue(1, row).GetValue<bool>());
			REQUIRE(retained.batch.GetValue(2, row).GetValue<string>() == payload);
			REQUIRE(retained.batch.GetValue(3, row).GetValue<double>() == 2.5);
		}
		const auto charged = manager.GetUsedMemory();
		retained = ColumnLookupResult {};
		REQUIRE(manager.GetUsedMemory() < charged);
	}
}

TEST_CASE("Column lookup distinguishes aggregate capacity from a valid single probe", "[rocks_lookup_batch_capacity]") {
	bool landed = false;
	SECTION("pending") {
	}
	SECTION("landed") {
		landed = true;
	}
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB db(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	BaseWorkFileSystem local;
	BoundFileSystem fs(local, db.instance->GetContext());
	StorageOptions storage_options;
	storage_options.rowgroup_max_rows = 1;
	StorageDomain domain(fs, manager, TestCreatePath(landed ? "lookup-landed-capacity" : "lookup-batch-capacity"), 1,
	                     storage_options);
	const auto table = Seed(domain);
	for (int64_t id : {1, 2}) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk rows;
		Rows(rows, manager.GetBufferAllocator(), {{id, id * 10}});
		insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	if (landed) {
		FlushBase(domain, table);
	}
	auto snapshot = domain.CaptureSnapshot();
	REQUIRE(snapshot->RowGroups(table, 1).size() == 2);
	REQUIRE((snapshot->GetPendingBaseBytes(table) == 0) == landed);
	ReadRequestOptions options;
	options.max_workspace_bytes = 300 * 1024;
	local.ResetReadWork();
	for (int64_t id : {1, 2}) {
		Vector key(LogicalType::BIGINT);
		FlatVector::Writer<int64_t>(key, 1).WriteValue(id);
		const auto result = snapshot->LookupColumns(table, 1, key, VALUE_ONLY, options);
		REQUIRE(result.batch.GetValue(1, 0).GetValue<int64_t>() == id * 10);
	}
	Vector keys(LogicalType::BIGINT);
	{
		auto writer = FlatVector::Writer<int64_t>(keys, 2);
		writer.WriteValue(1);
		writer.WriteValue(2);
	}
	const auto single_reads = local.reads;
	const auto single_bytes = local.read_bytes;
	REQUIRE((single_reads > 0) == landed);
	local.ResetReadWork();
	for (const idx_t kib : {300, 360}) {
		auto constrained = options;
		constrained.max_workspace_bytes = kib * 1024;
		bool capacity = false;
		try {
			snapshot->LookupColumns(table, 1, keys, VALUE_ONLY, constrained);
		} catch (const StorageWorkspaceCapacityException &) {
			capacity = true;
		}
		REQUIRE(capacity);
		REQUIRE(local.reads == 0);
		REQUIRE(local.read_bytes == 0);
	}
	auto roomy = options;
	roomy.max_workspace_bytes = 512 * 1024;
	{
		auto both = snapshot->LookupColumns(table, 1, keys, VALUE_ONLY, roomy);
		REQUIRE(both.batch.size() == 2);
		REQUIRE(both.batch.GetValue(1, 0) == Value::BIGINT(10));
		REQUIRE(both.batch.GetValue(1, 1) == Value::BIGINT(20));
	}
	// Start both read counts with an empty snapshot-local Base layout cache.
	snapshot = domain.CaptureSnapshot();
	local.ResetReadWork();
	const vector<Value> captured {Value::BIGINT(1), Value::BIGINT(2)};
	idx_t checks = 0;
	auto first =
	    ReadPrimaryLookupBatch(*snapshot, manager, table, 1, captured, 0, 2, VALUE_ONLY, options, [&]() { ++checks; });
	REQUIRE(first.probes == 1);
	REQUIRE(first.capacity_splits == 1);
	REQUIRE(checks == 2);
	REQUIRE(first.result.batch.GetValue(1, 0) == Value::BIGINT(10));
	auto second = ReadPrimaryLookupBatch(*snapshot, manager, table, 1, captured, 1, 2, VALUE_ONLY, options, []() {});
	REQUIRE(second.probes == 1);
	REQUIRE(second.capacity_splits == 0);
	REQUIRE(second.result.batch.GetValue(1, 0) == Value::BIGINT(20));
	REQUIRE(first.result.batch.GetValue(1, 0) == Value::BIGINT(10));
	REQUIRE(local.reads == single_reads);
	REQUIRE(local.read_bytes == single_bytes);
	checks = 0;
	const vector<Value> invalid {Value(LogicalType::BIGINT), Value::BIGINT(2)};
	REQUIRE_THROWS_MATCHES(
	    ReadPrimaryLookupBatch(*snapshot, manager, table, 1, invalid, 0, 2, VALUE_ONLY, options, [&]() { ++checks; }),
	    std::exception, ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("cannot be NULL")));
	REQUIRE(checks == 1);
	const auto memory_limit = manager.GetMaxMemory();
	try {
		manager.SetMemoryLimit(manager.GetUsedMemory() + 16 * 1024 * 1024);
		checks = 0;
		auto minimum = ReadPrimaryLookupBatch(*snapshot, manager, table, 1, captured, 0, 2, VALUE_ONLY,
		                                      ReadRequestOptions {}, [&]() { ++checks; });
		REQUIRE(minimum.probes == 1);
		REQUIRE(minimum.capacity_splits == 0);
		REQUIRE(minimum.result.batch.GetValue(1, 0) == Value::BIGINT(10));
		REQUIRE(checks == 1);
		manager.SetMemoryLimit(memory_limit);
		manager.SetMemoryLimit(manager.GetUsedMemory() + 32768);
		checks = 0;
		REQUIRE_THROWS_MATCHES(ReadPrimaryLookupBatch(*snapshot, manager, table, 1, captured, 0, 2, VALUE_ONLY, options,
		                                              [&]() { ++checks; }),
		                       std::exception,
		                       ExceptionMatches(ExceptionType::OUT_OF_MEMORY, Catch::Contains("memory")));
		REQUIRE(checks == 1);
	} catch (...) {
		manager.SetMemoryLimit(memory_limit);
		throw;
	}
	manager.SetMemoryLimit(memory_limit);
	std::stop_source cancellation;
	cancellation.request_stop();
	options.stop_token = cancellation.get_token();
	checks = 0;
	REQUIRE_THROWS_MATCHES(
	    ReadPrimaryLookupBatch(*snapshot, manager, table, 1, captured, 0, 2, VALUE_ONLY, options, [&]() { ++checks; }),
	    std::exception, ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("cancelled")));
	REQUIRE(checks == 1);
}

TEST_CASE("Column lookup compacts obsolete Base strings after a small Delta overwrite", "[rocks_lookup_columns]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	for (const bool committed : {false, true}) {
		StorageDomain domain(
		    fs, manager,
		    TestCreatePath(committed ? "lookup-retired-string-committed" : "lookup-retired-string-private"), 1);
		auto insert = domain.Begin();
		insert->BeginStatement();
		const auto table =
		    insert->CreateTable({{{1, LogicalType::BIGINT, false}, {2, LogicalType::VARCHAR, true}}, 1, {1}});
		insert->FinishStatement();
		insert->BeginStatement();
		DataChunk input;
		input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR});
		const string large(262144, 'x');
		FlatVector::Writer<int64_t>(input.data[0], 1).WriteValue(7);
		FlatVector::Writer<string_t>(input.data[1], 1).WriteValue(string_t(large));
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		insert.reset();
		input.Destroy();
		FlushBase(domain, table);
		auto previous = domain.CaptureSnapshot();
		auto update = domain.Begin();
		const auto target = *update->Lookup(table, 1, EncodePrimaryKey(int64_t(7)));
		update->BeginStatement();
		DataChunk changed;
		changed.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR});
		FlatVector::Writer<string_t>(changed.data[0], 1).WriteValue(string_t("small"));
		update->Stage(table, 1, MutationKind::UPDATE, changed, VALUE_ONLY, {&target, 1});
		update->FinishStatement();
		unique_ptr<StorageSnapshot> current;
		if (committed) {
			REQUIRE(Commit(*update).state == CommitState::COMMITTED);
			update.reset();
			current = domain.CaptureSnapshot();
		} else {
			current = make_uniq<StorageSnapshot>(*update);
		}
		Vector keys(LogicalType::BIGINT);
		FlatVector::Writer<int64_t>(keys, 1).WriteValue(7);
		auto result = current->LookupColumns(table, 1, keys, VALUE_ONLY);
		REQUIRE(result.batch.GetValue(1, 0).GetValue<string>() == "small");
		REQUIRE(result.metrics.delta_scattered_values > 0);
		REQUIRE(result.batch.data[1].GetAllocationSize() < 65536);
		REQUIRE(result.metrics.lookup_values_copied == 2);
		REQUIRE(previous->LookupColumns(table, 1, keys, VALUE_ONLY).batch.GetValue(1, 0).GetValue<string>() == large);
		if (update) {
			update->Rollback();
		}
		current.reset();
		REQUIRE(result.batch.GetValue(1, 0).GetValue<string>() == "small");
	}
}

TEST_CASE("Column lookup selects more than a vector from one original 65536 row page",
          "[rocks_lookup_columns_large][rocks_scan_cursor_large]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.max_transaction_bytes = 128ULL << 20;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("lookup-original-large-page"),
	                     1, options);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk input;
	input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::BIGINT}, 65536);
	{
		auto keys = FlatVector::Writer<int64_t>(input.data[0], 65536);
		auto values = FlatVector::Writer<int64_t>(input.data[1], 65536);
		for (int64_t id = 1; id <= 65536; ++id) {
			keys.WriteValue(id);
			if (id % 7) {
				values.WriteValue(-id);
			} else {
				values.WriteNull();
			}
		}
	}
	insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	input.Destroy();
	insert.reset();
	auto snapshot = domain.CaptureSnapshot();
	REQUIRE(snapshot->RowGroup(table, 1).page_set_count == 1);
	Vector probes(LogicalType::BIGINT, 4098);
	{
		auto keys = FlatVector::Writer<int64_t>(probes, 4098);
		for (int64_t i = 0; i < 4096; ++i) {
			keys.WriteValue((i * 17) % 65536 + 1);
		}
		keys.WriteValue(1);
		keys.WriteValue(65536);
	}
	const auto result = snapshot->LookupColumns(table, 1, probes, VALUE_ONLY);
	REQUIRE(result.batch.size() == 4098);
	REQUIRE(result.metrics.base_ranges == 1);
	REQUIRE(result.metrics.base_decoded_pages == 2);
	REQUIRE(result.metrics.base_payload_bytes > 0);
	for (idx_t row = 0; row < 4098; ++row) {
		const auto id = row < 4096 ? int64_t((row * 17) % 65536 + 1) : row == 4096 ? 1 : 65536;
		REQUIRE(result.positions[row] == row);
		REQUIRE(result.batch.GetValue(0, row).GetValue<int64_t>() == id);
		const auto value = result.batch.GetValue(1, row);
		REQUIRE(value.IsNull() == (id % 7 == 0));
		if (id % 7) {
			REQUIRE(value.GetValue<int64_t>() == -id);
		}
	}
	ScanReadPlan plan;
	plan.project_all_when_empty = false;
	ReadRequestOptions limits;
	limits.max_workspace_bytes = 8 << 20;
	auto cursor = snapshot->OpenColumnScan(table, 1, plan, limits);
	idx_t seen = 0;
	while (auto candidate = cursor->NextCandidates()) {
		REQUIRE(candidate->early.data.ColumnCount() == 0);
		REQUIRE(candidate->row_ordinals.front() == seen);
		seen += candidate->row_ordinals.size();
		cursor->ReadSelected(candidate->token, {});
	}
	REQUIRE(seen == 65536);
	ScanReadPlan projected;
	projected.output_columns = {1};
	auto ordinary = snapshot->OpenColumnScan(table, 1, projected);
	auto first = ordinary->Next();
	REQUIRE(first);
	REQUIRE(first->data.size() == 4096);
	REQUIRE(first->data.GetValue(0, 0).GetValue<int64_t>() == 1);
	REQUIRE(first->data.GetValue(0, 4095).GetValue<int64_t>() == 4096);
	ScanReadPlan late_plan;
	late_plan.output_columns = {2};
	late_plan.early_columns = {1};
	auto late_cursor = snapshot->OpenColumnScan(table, 1, late_plan);
	auto first_candidate = late_cursor->NextCandidates();
	REQUIRE(first_candidate);
	REQUIRE(first_candidate->early.data.size() == 4096);
	auto first_selected = late_cursor->ReadSelected(first_candidate->token, first_candidate->row_ordinals);
	REQUIRE(first_selected.data.size() == 4096);
	REQUIRE(first_selected.data.GetValue(0, 0).GetValue<int64_t>() == -1);
	REQUIRE(first_selected.data.GetValue(0, 6).IsNull());
	REQUIRE(first_selected.data.GetValue(0, 4095).GetValue<int64_t>() == -4096);
	REQUIRE(first_selected.metrics.base_decoded_pages == 1);
	REQUIRE(first_selected.metrics.delta_ranges ==
	        (65536 + options.delta_rows_per_range - 1) / options.delta_rows_per_range);
	auto second_candidate = late_cursor->NextCandidates();
	REQUIRE(second_candidate);
	REQUIRE(second_candidate->row_ordinals.front() == 4096);
	auto second_selected = late_cursor->ReadSelected(second_candidate->token, second_candidate->row_ordinals);
	REQUIRE(second_selected.data.size() == 4096);
	REQUIRE(second_selected.metrics.base_decoded_pages == 0);
	REQUIRE(second_selected.metrics.delta_ranges == 0);
	late_cursor.reset();
	REQUIRE(second_selected.data.GetValue(0, 0).GetValue<int64_t>() == -4097);
	REQUIRE(first_selected.data.GetValue(0, 4095).GetValue<int64_t>() == -4096);
	ScanReadPlan filtered;
	filtered.output_columns = {2};
	filtered.predicates = {{1, PredicateOperator::GREATER_OR_EQUAL, Value::BIGINT(65530)}};
	auto predicate_cursor = snapshot->OpenColumnScan(table, 1, filtered);
	auto matching = predicate_cursor->Next();
	REQUIRE(matching);
	REQUIRE(matching->data.ColumnCount() == 1);
	REQUIRE(matching->data.size() == 7);
	REQUIRE(matching->data.GetValue(0, 0).GetValue<int64_t>() == -65530);
	REQUIRE(matching->data.GetValue(0, 4).IsNull());
	REQUIRE(matching->data.GetValue(0, 6).GetValue<int64_t>() == -65536);
	REQUIRE_FALSE(predicate_cursor->Next());
	filtered.output_columns.clear();
	filtered.project_all_when_empty = false;
	filtered.predicates = {{2, PredicateOperator::IS_NULL, std::nullopt}};
	auto null_cursor = snapshot->OpenColumnScan(table, 1, filtered);
	idx_t nulls = 0;
	while (auto batch = null_cursor->Next()) {
		REQUIRE(batch->data.ColumnCount() == 0);
		nulls += batch->data.size();
	}
	REQUIRE(nulls == 65536 / 7);
}

TEST_CASE("Cancelled column lookup performs no table metadata reads", "[rocks_lookup_cancel]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("lookup-pre-cancel"), 1);
	const auto table = Seed(domain);
	auto view = domain.CaptureSnapshot();
	Vector keys(LogicalType::BIGINT);
	FlatVector::Writer<int64_t>(keys, 1).WriteValue(1);
	std::stop_source stop;
	ReadRequestOptions options;
	options.stop_token = stop.get_token();
	stop.request_stop();
	const auto previous = rocksdb::GetPerfLevel();
	struct Restore {
		rocksdb::PerfLevel level;
		~Restore() {
			rocksdb::SetPerfLevel(level);
		}
	} restore {previous};
	rocksdb::SetPerfLevel(rocksdb::kEnableCount);
	rocksdb::get_perf_context()->Reset();
	REQUIRE_THROWS_MATCHES(view->LookupColumns(table, 1, keys, {}, options), std::exception,
	                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("cancelled")));
	REQUIRE(rocksdb::get_perf_context()->get_read_bytes == 0);
}

TEST_CASE("Column lookup preserves string primary probes and typed Delta values", "[rocks_lookup_columns]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.base.page_rows = 2;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("lookup-string-primary"), 1,
	                     options);
	const string embedded("a\0z", 3), long_key(1024, 'k');
	auto insert = domain.Begin();
	insert->BeginStatement();
	const auto table = insert->CreateTable({{{1, LogicalType::VARCHAR, false},
	                                         {2, LogicalType::VARCHAR, true},
	                                         {3, LogicalType::DOUBLE, true},
	                                         {4, LogicalType::BOOLEAN, true}},
	                                        1,
	                                        {1}});
	insert->FinishStatement();
	insert->BeginStatement();
	DataChunk input;
	input.Initialize(manager.GetBufferAllocator(),
	                 {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::DOUBLE, LogicalType::BOOLEAN});
	{
		auto keys = FlatVector::Writer<string_t>(input.data[0], 3);
		auto texts = FlatVector::Writer<string_t>(input.data[1], 3);
		auto numbers = FlatVector::Writer<double>(input.data[2], 3);
		auto flags = FlatVector::Writer<bool>(input.data[3], 3);
		for (const auto &key : vector<string> {"", embedded, long_key}) {
			keys.WriteValue(string_t(key));
			texts.WriteValue(string_t("old"));
			numbers.WriteValue(1.0);
			flags.WriteValue(false);
		}
	}
	const std::array<uint32_t, 4> all {1, 2, 3, 4};
	insert->Stage(table, 1, MutationKind::INSERT, input, all);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto old = domain.CaptureSnapshot();
	auto update = domain.Begin();
	const auto target = *update->Lookup(table, 1, EncodePrimaryKey(std::string_view(embedded)));
	update->BeginStatement();
	DataChunk changed;
	changed.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR, LogicalType::DOUBLE, LogicalType::BOOLEAN});
	FlatVector::Writer<string_t>(changed.data[0], 1).WriteValue(string_t("n\0w", 3));
	FlatVector::Writer<double>(changed.data[1], 1).WriteNull();
	FlatVector::Writer<bool>(changed.data[2], 1).WriteValue(true);
	const std::array<uint32_t, 3> changed_columns {2, 3, 4};
	update->Stage(table, 1, MutationKind::UPDATE, changed, changed_columns, {&target, 1});
	update->FinishStatement();
	REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	Vector probes(LogicalType::VARCHAR);
	{
		auto keys = FlatVector::Writer<string_t>(probes, 5);
		for (const auto &key : vector<string> {embedded, "missing", long_key, "", embedded}) {
			keys.WriteValue(string_t(key));
		}
	}
	auto current = domain.CaptureSnapshot();
	const auto result = current->LookupColumns(table, 1, probes);
	REQUIRE(result.positions == vector<idx_t>({0, 2, 3, 4}));
	REQUIRE(result.batch.GetValue(0, 0).GetValue<string>() == embedded);
	REQUIRE(result.batch.GetValue(0, 1).GetValue<string>() == long_key);
	REQUIRE(result.batch.GetValue(0, 2).GetValue<string>().empty());
	for (idx_t row : {idx_t(0), idx_t(3)}) {
		REQUIRE(result.batch.GetValue(1, row).GetValue<string>() == string("n\0w", 3));
		REQUIRE(result.batch.GetValue(2, row).IsNull());
		REQUIRE(result.batch.GetValue(3, row).GetValue<bool>());
	}
	REQUIRE(result.metrics.delta_decoded_pages == 3);
	REQUIRE(result.metrics.delta_scattered_values == 6);
	const auto previous = old->LookupColumns(table, 1, probes);
	REQUIRE(previous.batch.GetValue(1, 0).GetValue<string>() == "old");
	Vector nulls(LogicalType::VARCHAR), wrong(LogicalType::BIGINT), too_long(LogicalType::VARCHAR);
	FlatVector::Writer<string_t>(nulls, 1).WriteNull();
	FlatVector::Writer<int64_t>(wrong, 1).WriteValue(1);
	const string invalid(1025, 'k');
	FlatVector::Writer<string_t>(too_long, 1).WriteValue(string_t(invalid));
	REQUIRE_THROWS(current->LookupColumns(table, 1, nulls));
	REQUIRE_THROWS(current->LookupColumns(table, 1, wrong));
	REQUIRE_THROWS(current->LookupColumns(table, 1, too_long));
	// Preflight and encoding must visit the same dictionary entries.
	Vector source(LogicalType::VARCHAR);
	{
		auto writer = FlatVector::Writer<string_t>(source, 4);
		writer.WriteNull();
		writer.WriteValue(string_t(embedded));
		writer.WriteValue(string_t(invalid));
		writer.WriteValue(string_t(long_key));
	}
	SelectionVector selection(3);
	selection.set_index(0, 3);
	selection.set_index(1, 1);
	selection.set_index(2, 3);
	Vector valid(source, selection, 3);
	auto selected = current->LookupColumns(table, 1, valid);
	REQUIRE(selected.positions == vector<idx_t>({0, 1, 2}));
	REQUIRE(selected.batch.GetValue(0, 0).GetValue<string>() == long_key);
	REQUIRE(selected.batch.GetValue(0, 1).GetValue<string>() == embedded);
	REQUIRE(selected.batch.GetValue(0, 2).GetValue<string>() == long_key);
	for (idx_t bad : {0, 2}) {
		SelectionVector rejected(2);
		rejected.set_index(0, 1);
		rejected.set_index(1, bad);
		Vector malformed(source, rejected, 2);
		REQUIRE_THROWS(current->LookupColumns(table, 1, malformed));
	}
}

TEST_CASE("Original UTF8 and NUL string bytes survive grouped lookup Base Delta rewrite and reopen",
          "[rocks_lookup_string_bytes]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("lookup-original-string-bytes");
	string bytes;
	for (idx_t byte = 0; byte < 128; ++byte) {
		bytes.push_back(char(byte));
	}
	bytes += "\xc2\x80\xdf\xbf\xe0\xa0\x80\xef\xbf\xbf\xf0\x90\x80\x80\xf4\x8f\xbf\xbf";
	const string old_value = bytes + bytes;
	const string changed = "changed" + bytes + "tail";
	string long_key;
	while (long_key.size() + bytes.size() <= 1024) {
		long_key += bytes;
	}
	long_key.resize(1024, 'k');
	const vector<string> keys {"", string("\xc2\x80\0", 3), long_key};
	Vector probes(LogicalType::VARCHAR);
	{
		auto writer = FlatVector::Writer<string_t>(probes, 5);
		for (const auto &key : vector<string> {keys[1], "missing", keys[1], keys[0], keys[2]}) {
			writer.WriteValue(string_t(key));
		}
	}
	const auto verify = [&](StorageSnapshot &view, TableId table, bool previous) {
		auto result = view.LookupColumns(table, 1, probes, VALUE_ONLY);
		const vector<idx_t> positions = previous ? vector<idx_t> {0, 2, 3, 4} : vector<idx_t> {0, 2, 4};
		REQUIRE(result.positions == positions);
		auto primary = result.batch.data[0].Values<string_t>();
		auto values = result.batch.data[1].Values<string_t>();
		for (idx_t row = 0; row < positions.size(); ++row) {
			const auto &key = positions[row] == 4 ? keys[2] : positions[row] == 3 ? keys[0] : keys[1];
			REQUIRE(primary[row].GetValue().GetString() == key);
			REQUIRE(values[row].GetValue().GetString() == (!previous && positions[row] < 3 ? changed : old_value));
		}
		REQUIRE(bool(view.Lookup(table, 1, EncodePrimaryKey(std::string_view(keys[0])))) == previous);
	};
	TableId table;
	StorageOptions options;
	options.rowgroup_max_rows = 2;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		auto insert = domain.Begin();
		insert->BeginStatement();
		table = insert->CreateTable({{{1, LogicalType::VARCHAR, false}, {2, LogicalType::VARCHAR, true}}, 1, {1}});
		insert->FinishStatement();
		insert->BeginStatement();
		for (const auto &key : keys) {
			DataChunk input;
			input.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR, LogicalType::VARCHAR});
			FlatVector::Writer<string_t>(input.data[0], 1).WriteValue(string_t(key));
			FlatVector::Writer<string_t>(input.data[1], 1).WriteValue(string_t(old_value));
			insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		}
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		FlushBase(domain, table);
		auto old = domain.CaptureSnapshot();
		REQUIRE(old->RowGroups(table, 1).size() == 2);
		verify(*old, table, true);
		auto update = domain.Begin();
		const auto target = *update->Lookup(table, 1, EncodePrimaryKey(std::string_view(keys[1])));
		const auto removed = *update->Lookup(table, 1, EncodePrimaryKey(std::string_view(keys[0])));
		update->BeginStatement();
		DataChunk value, empty;
		value.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR});
		FlatVector::Writer<string_t>(value.data[0], 1).WriteValue(string_t(changed));
		update->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
		update->Stage(table, 1, MutationKind::DELETE, empty, {}, {&removed, 1});
		update->FinishStatement();
		REQUIRE(Commit(*update).state == CommitState::COMMITTED);
		verify(*domain.CaptureSnapshot(), table, false);
		verify(*old, table, true);
		for (const bool primary : {false, true}) {
			for (const auto &bad : vector<string> {string("\xff\0", 2), string(512, char(0xff))}) {
				INFO("invalid text byte count " << bad.size());
				auto invalid = domain.Begin();
				invalid->BeginStatement();
				DataChunk rejected;
				rejected.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR, LogicalType::VARCHAR});
				INFO("invalid primary column " << primary);
				FlatVector::Writer<string_t>(rejected.data[0], 1).WriteValue(string_t(primary ? bad : "invalid"));
				FlatVector::Writer<string_t>(rejected.data[1], 1).WriteValue(string_t(primary ? "valid" : bad));
				REQUIRE_THROWS_MATCHES(invalid->Stage(table, 1, MutationKind::INSERT, rejected, BOTH), std::exception,
				                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("unicode")));
				invalid->Rollback();
				REQUIRE_FALSE(
				    domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(std::string_view("invalid"))));
			}
		}
		{
			auto invalid = domain.Begin();
			invalid->BeginStatement();
			DataChunk value;
			value.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR});
			const string bad(512, char(0xff));
			FlatVector::Writer<string_t>(value.data[0], 1).WriteValue(string_t(bad));
			REQUIRE_THROWS_MATCHES(invalid->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1}),
			                       std::exception,
			                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("unicode")));
			invalid->Rollback();
			verify(*domain.CaptureSnapshot(), table, false);
		}
		const auto groups = domain.CaptureSnapshot()->RowGroups(table, 1);
		auto rewrite = domain.Begin();
		rewrite->BeginStatement();
		CompactionOptions compaction;
		compaction.mode = CompactionMode::kRewriteRows;
		compaction.max_groups = uint32_t(groups.size());
		rewrite->StageCompaction(table, 1, groups, compaction);
		rewrite->FinishStatement();
		REQUIRE(Commit(*rewrite).state == CommitState::COMMITTED);
		verify(*domain.CaptureSnapshot(), table, false);
		verify(*old, table, true);
	}
	StorageDomain reopened(fs, manager, root, 1, options);
	verify(*reopened.CaptureSnapshot(), table, false);
}

TEST_CASE("Primary probe preflight rejects selected NULLs and preserves dictionary misses", "[rocks_pk_preflight]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("pk-null-preflight"), 1);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk input;
	Rows(input, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
	insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto snapshot = domain.CaptureSnapshot();
	Vector keys(LogicalType::BIGINT);
	{
		auto writer = FlatVector::Writer<int64_t>(keys, 4);
		writer.WriteValue(1);
		writer.WriteNull();
		writer.WriteValue(2);
		writer.WriteValue(NumericLimits<int64_t>::Minimum());
	}
	REQUIRE_THROWS(snapshot->LookupColumns(table, 1, keys, VALUE_ONLY));
	SelectionVector selected(4);
	selected.set_index(0, 0);
	selected.set_index(1, 2);
	selected.set_index(2, 3);
	selected.set_index(3, 3);
	Vector dictionary(keys, selected, 4);
	auto result = snapshot->LookupColumns(table, 1, dictionary, VALUE_ONLY);
	REQUIRE(result.positions == vector<idx_t>({0, 1}));
	REQUIRE(result.batch.GetValue(1, 0).GetValue<int64_t>() == 10);
	REQUIRE(result.batch.GetValue(1, 1).GetValue<int64_t>() == 20);
	selected.set_index(1, 1);
	Vector with_null(keys, selected, 2);
	REQUIRE_THROWS(snapshot->LookupColumns(table, 1, with_null, VALUE_ONLY));
	Vector empty(LogicalType::BIGINT);
	REQUIRE(snapshot->LookupColumns(table, 1, empty, VALUE_ONLY).positions.empty());
}
