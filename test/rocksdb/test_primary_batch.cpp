#include "storage_test_helpers.hpp"
#include "../../extension/rocksdb/storage/storage_domain_internal.hpp"
#include "rocksdb/perf_context.h"
#include "rocksdb/perf_level.h"

using namespace duckdb;
using namespace duckdb::rocks_storage;
using namespace duckdb::rocks_storage::test_support;

namespace {
struct NativeReadCounts {
	NativeReadCounts() : previous(rocksdb::GetPerfLevel()) {
		rocksdb::SetPerfLevel(rocksdb::kEnableCount);
		rocksdb::get_perf_context()->Reset();
	}
	~NativeReadCounts() {
		rocksdb::SetPerfLevel(previous);
	}
	rocksdb::PerfLevel previous;
};
} // namespace

TEST_CASE("Mutation batches restore original native MultiGet across interleaved groups", "[rocks_primary_batch]") {
	bool remove = false;
	SECTION("UPDATE") {
	}
	SECTION("DELETE") {
		remove = true;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 8;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("primary-batch-groups"), 1,
	                     options);
	const auto table = Seed(domain);
	for (int64_t first = 1; first <= 64; first += 8) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk values;
		values.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::BIGINT});
		{
			auto keys = FlatVector::Writer<int64_t>(values.data[0], 8);
			auto data = FlatVector::Writer<int64_t>(values.data[1], 8);
			for (int64_t id = first; id < first + 8; ++id) {
				keys.WriteValue(id);
				data.WriteValue(id * 10);
			}
		}
		insert->Stage(table, 1, MutationKind::INSERT, values, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	auto before = domain.CaptureSnapshot();
	auto writer = domain.Begin();
	vector<RowTarget> targets;
	DataChunk updated;
	updated.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
	{
		auto values = FlatVector::Writer<int64_t>(updated.data[0], 64);
		for (int64_t ordinal = 0; ordinal < 8; ++ordinal) {
			for (int64_t group = 0; group < 8; ++group) {
				const auto id = group * 8 + ordinal + 1;
				targets.push_back(*writer->Lookup(table, 1, EncodePrimaryKey(id)));
				values.WriteValue(id * 100);
			}
		}
	}
	writer->BeginStatement();
	uint64_t multiget_bytes;
	{
		NativeReadCounts counts;
		if (remove) {
			DataChunk empty;
			writer->Stage(table, 1, MutationKind::DELETE, empty, {}, targets);
		} else {
			writer->Stage(table, 1, MutationKind::UPDATE, updated, VALUE_ONLY, targets);
		}
		multiget_bytes = rocksdb::get_perf_context()->multiget_read_bytes;
	}
	REQUIRE(multiget_bytes == 64 * 8);
	writer->FinishStatement();
	REQUIRE(Commit(*writer).state == CommitState::COMMITTED);
	auto current = domain.CaptureSnapshot();
	for (const auto &target : targets) {
		const auto id = before->Read(table, 1, target.location.row_group_id, target.location.ordinal, 1, BOTH)
		                    .data.GetValue(0, 0)
		                    .GetValue<int64_t>();
		if (remove) {
			REQUIRE_FALSE(current->Lookup(table, 1, target.identity.encoded_primary_key));
			REQUIRE(current->Read(table, 1, target.location.row_group_id, target.location.ordinal, 1, VALUE_ONLY)
			            .data.size() == 0);
		} else {
			REQUIRE(current->Read(table, 1, target.location.row_group_id, target.location.ordinal, 1, VALUE_ONLY)
			            .data.GetValue(0, 0)
			            .GetValue<int64_t>() == id * 100);
		}
		REQUIRE(before->Read(table, 1, target.location.row_group_id, target.location.ordinal, 1, VALUE_ONLY)
		            .data.GetValue(0, 0)
		            .GetValue<int64_t>() == id * 10);
	}
}

TEST_CASE("Primary batch locations decode before native values expire in memtables and SSTs",
          "[rocks_primary_pinned_reads]") {
	using namespace domain_detail;
	const bool flushed = GENERATE(false, true);
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath(flushed ? "primary-pins-sst" : "primary-pins-memtable");
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::BIGINT}, 64);
		{
			auto keys = FlatVector::Writer<int64_t>(input.data[0], 64);
			auto values = FlatVector::Writer<int64_t>(input.data[1], 64);
			for (int64_t id = 1; id <= 64; ++id) {
				keys.WriteValue(id);
				if (id % 13 == 0) {
					values.WriteNull();
				} else {
					values.WriteValue(id * 10);
				}
			}
		}
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
	rocksdb::WriteBatch refresh;
	for (int64_t id = 1; id <= 64; ++id) {
		const auto key = EncodePrimaryIndexKey({KeyDomain::PRIMARY_KEY, 1, table, 1}, EncodePrimaryKey(id));
		string value;
		Check(core->db->Get(rocksdb::ReadOptions {}, key, &value));
		Check(refresh.Put(key, value));
	}
	Check(core->db->Write(migration::ForegroundWriteOptions(true), &refresh));
	uint64_t entries = 0;
	REQUIRE(core->db->GetIntProperty("rocksdb.num-entries-active-mem-table", &entries));
	REQUIRE(entries >= 64);
	if (flushed) {
		rocksdb::FlushOptions flush;
		flush.wait = true;
		Check(core->db->Flush(flush));
		uint64_t bytes = 0;
		REQUIRE(core->db->GetIntProperty("rocksdb.total-sst-files-size", &bytes));
		REQUIRE(bytes > 0);
	}
	SnapshotCore snapshot(core);
	unique_ptr<Reservation> held_charge;
	ColumnLookupResult held;
	auto probe_key = [](idx_t probe) {
		return probe % 5 == 4 ? int64_t(1000 + probe) : int64_t(probe * 7 % 64 + 1);
	};
	for (idx_t count : {idx_t(0), idx_t(1), idx_t(4), idx_t(32), idx_t(33), idx_t(64), idx_t(129)}) {
		CAPTURE(flushed, count);
		Vector keys(LogicalType::BIGINT, MaxValue<idx_t>(count, 1));
		{
			auto writer = FlatVector::Writer<int64_t>(keys, count);
			for (idx_t probe = 0; probe < count; ++probe) {
				writer.WriteValue(probe_key(probe));
			}
		}
		ReadRequestOptions limits;
		auto charge = make_uniq<Reservation>(manager, limits.max_workspace_bytes);
		ColumnLookupResult result;
		vector<idx_t> expected;
		for (idx_t probe = 0; probe < count; ++probe) {
			if (probe_key(probe) <= 64) {
				expected.push_back(probe);
			}
		}
		{
			NativeReadCounts counts;
			LookupColumnsData(snapshot, nullptr, snapshot.Table(table), 1, keys, VALUE_ONLY, limits, result, *charge);
			REQUIRE(rocksdb::get_perf_context()->multiget_read_bytes == expected.size() * 8);
		}
		REQUIRE(result.positions == expected);
		REQUIRE(result.batch.size() == expected.size());
		for (idx_t row = 0; row < expected.size(); ++row) {
			const auto id = probe_key(expected[row]);
			REQUIRE(result.batch.GetValue(0, row).GetValue<int64_t>() == id);
			const auto value = result.batch.GetValue(1, row);
			REQUIRE(value.IsNull() == (id % 13 == 0));
			if (!value.IsNull()) {
				REQUIRE(value.GetValue<int64_t>() == id * 10);
			}
		}
		if (count == 33) {
			held = std::move(result);
			held_charge = std::move(charge);
		}
	}
	REQUIRE(held.batch.GetValue(0, 0).GetValue<int64_t>() == 1);
	REQUIRE(held.batch.GetValue(1, 0).GetValue<int64_t>() == 10);
}

TEST_CASE("Strict insert checks a complete batch using original MultiGet before publishing", "[rocks_primary_batch]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("primary-batch-insert"), 1);
	const auto table = Seed(domain);
	auto seed = domain.Begin();
	seed->BeginStatement();
	DataChunk one;
	Rows(one, manager.GetBufferAllocator(), {{1, 10}});
	seed->Stage(table, 1, MutationKind::INSERT, one, BOTH);
	seed->FinishStatement();
	REQUIRE(Commit(*seed).state == CommitState::COMMITTED);
	auto duplicate = domain.Begin();
	duplicate->TransactionId();
	duplicate->BeginStatement();
	DataChunk input;
	Rows(input, manager.GetBufferAllocator(), {{99, 990}, {1, 100}});
	const auto attempts = domain.Metrics().write_attempts;
	uint64_t multiget_bytes;
	{
		NativeReadCounts counts;
		REQUIRE_THROWS(duplicate->Stage(table, 1, MutationKind::INSERT, input, BOTH));
		multiget_bytes = rocksdb::get_perf_context()->multiget_read_bytes;
	}
	REQUIRE(multiget_bytes == 8);
	REQUIRE_THROWS(duplicate->FinishStatement());
	duplicate->Rollback();
	REQUIRE(domain.Metrics().write_attempts == attempts);
	const auto current = domain.CaptureSnapshot();
	REQUIRE_FALSE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(99))));
	REQUIRE(current->RowGroup(table, 1).row_count == 1);
}

TEST_CASE("Private primary locations use the original shared bitmap visibility decision", "[rocks_primary_batch]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("primary-batch-private-visibility");
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
	SnapshotCore snapshot(core);
	const auto key = EncodePrimaryKey(int64_t(1));
	const auto index_key = EncodePrimaryIndexKey({KeyDomain::PRIMARY_KEY, 1, table, 1}, key);
	{
		NativeReadCounts counts;
		std::vector<rocksdb::ColumnFamilyHandle *> handles {core->db->DefaultColumnFamily()};
		std::vector<rocksdb::Slice> keys {index_key};
		std::vector<string> values;
		const auto statuses = core->db->MultiGet(snapshot.Reads(), handles, keys, &values);
		REQUIRE(statuses[0].ok());
		REQUIRE(values[0].size() == 8);
		REQUIRE(rocksdb::get_perf_context()->multiget_read_bytes == 8);
	}
	MetadataChanges private_state;
	private_state.primary[index_key] = migration::codec::RowLocation {1, 0};
	SECTION("private baseline respects the bitmap") {
		migration::DeleteBitmap bitmap(1, 2);
		const std::array<uint32_t, 1> removed {0};
		REQUIRE(bitmap.AddDeleted(removed).ok());
		private_state.deleted[{table, 1, 1}].push_back(
		    make_shared_ptr<const string>(migration::codec::EncodeDeleteBitmap(bitmap)));
		REQUIRE_FALSE(LookupPrimary(snapshot, &private_state, nullptr, table, 1, key));
	}
	SECTION("current statement bitmap combines with completed statements") {
		MetadataChanges pending;
		pending.primary[index_key] = migration::codec::RowLocation {1, 0};
		const auto second_key = EncodePrimaryKey(int64_t(2));
		pending.primary[EncodePrimaryIndexKey({KeyDomain::PRIMARY_KEY, 1, table, 1}, second_key)] =
		    migration::codec::RowLocation {1, 1};
		migration::DeleteBitmap first(1, 2), second(1, 2);
		const std::array<uint32_t, 1> zero {0}, one {1};
		REQUIRE(first.AddDeleted(zero).ok());
		REQUIRE(second.AddDeleted(one).ok());
		private_state.deleted[{table, 1, 1}].push_back(
		    make_shared_ptr<const string>(migration::codec::EncodeDeleteBitmap(first)));
		pending.deleted[{table, 1, 1}].push_back(
		    make_shared_ptr<const string>(migration::codec::EncodeDeleteBitmap(second)));
		REQUIRE_FALSE(LookupPrimary(snapshot, &private_state, &pending, table, 1, key));
		REQUIRE_FALSE(LookupPrimary(snapshot, &private_state, &pending, table, 1, second_key));
	}
	SECTION("private ordinal must remain in the group") {
		private_state.primary[index_key]->row_ordinal = 2;
		REQUIRE_THROWS(LookupPrimary(snapshot, &private_state, nullptr, table, 1, key));
	}
}

TEST_CASE("A corrupt late primary value rejects the entire native mutation batch", "[rocks_primary_batch]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	idx_t bad_size = 7;
	SECTION("short value") {
	}
	SECTION("long value") {
		bad_size = 9;
	}
	const auto root = TestCreatePath("primary-batch-corrupt-" + std::to_string(bad_size));
	TableId table;
	vector<RowTarget> targets;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		const auto snapshot = domain.CaptureSnapshot();
		targets = {*snapshot->Lookup(table, 1, EncodePrimaryKey(int64_t(1))),
		           *snapshot->Lookup(table, 1, EncodePrimaryKey(int64_t(2)))};
	}
	{
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		const auto key = EncodePrimaryIndexKey({KeyDomain::PRIMARY_KEY, 1, table, 1}, EncodePrimaryKey(int64_t(2)));
		Check(core->db->Put(migration::ForegroundWriteOptions(true), key, string(bad_size, 'x')));
	}
	StorageDomain domain(fs, manager, root, 1);
	auto writer = domain.Begin();
	writer->TransactionId();
	writer->BeginStatement();
	DataChunk values;
	values.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
	{
		auto output = FlatVector::Writer<int64_t>(values.data[0], 2);
		output.WriteValue(100);
		output.WriteValue(200);
	}
	const auto attempts = domain.Metrics().write_attempts;
	{
		NativeReadCounts counts;
		REQUIRE_THROWS(writer->Stage(table, 1, MutationKind::UPDATE, values, VALUE_ONLY, targets));
		REQUIRE(rocksdb::get_perf_context()->multiget_read_bytes == 8 + bad_size);
	}
	REQUIRE_THROWS(writer->FinishStatement());
	REQUIRE_THROWS(writer->PrepareCommit());
	writer->Rollback();
	REQUIRE(domain.Metrics().write_attempts == attempts);
	const auto actual = domain.CaptureSnapshot()->Read(table, 1, 1, 0, 2, VALUE_ONLY);
	REQUIRE(actual.data.GetValue(0, 0).GetValue<int64_t>() == 10);
	REQUIRE(actual.data.GetValue(0, 1).GetValue<int64_t>() == 20);
}

TEST_CASE("Original batch visibility checks precede every grouped mutation", "[rocks_primary_batch_preflight]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	uint32_t mode = 0;
	SECTION("late missing target") {
	}
	SECTION("late NULL violates the original schema") {
		mode = 1;
	}
	SECTION("late target belongs to another table") {
		mode = 2;
	}
	SECTION("duplicate target in the input batch") {
		mode = 3;
	}
	const auto root = TestCreatePath("primary-batch-preflight-" + std::to_string(mode));
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	TableId table;
	vector<RowTarget> targets;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		auto create = domain.Begin();
		create->BeginStatement();
		auto definition = Definition();
		definition.columns[1].nullable = false;
		table = create->CreateTable(definition);
		create->FinishStatement();
		REQUIRE(Commit(*create).state == CommitState::COMMITTED);
		for (int64_t id = 1; id <= 2; ++id) {
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk input;
			Rows(input, manager.GetBufferAllocator(), {{id, id * 10}});
			insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		auto view = domain.CaptureSnapshot();
		targets = {*view->Lookup(table, 1, EncodePrimaryKey(int64_t(1))),
		           *view->Lookup(table, 1, EncodePrimaryKey(int64_t(2)))};
		if (mode == 0) {
			auto remove = domain.Begin();
			remove->BeginStatement();
			DataChunk empty;
			remove->Stage(table, 1, MutationKind::DELETE, empty, {}, {&targets[1], 1});
			remove->FinishStatement();
			REQUIRE(Commit(*remove).state == CommitState::COMMITTED);
		}
	}
	if (mode == 2) {
		targets[1].identity.table_id = table + 1;
	}
	if (mode == 3) {
		targets[1] = targets[0];
	}
	auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, options, NativeDeltaOptions {});
	TransactionCore transaction(core);
	transaction.statement = true;
	DataChunk values;
	values.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
	{
		auto writer = FlatVector::Writer<int64_t>(values.data[0], 2);
		writer.WriteValue(100);
		if (mode == 1) {
			writer.WriteNull();
		} else {
			writer.WriteValue(200);
		}
	}
	REQUIRE_THROWS(StageData(transaction, table, 1, MutationKind::UPDATE, values, VALUE_ONLY, targets));
	REQUIRE(transaction.pending.deltas.empty());
	REQUIRE(transaction.pending.row_groups.empty());
	REQUIRE(transaction.pending.statement_targets.empty());
}
