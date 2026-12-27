#include "storage_test_helpers.hpp"
#include "test_exception_matcher.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "../../extension/rocksdb/storage/storage_domain_internal.hpp"
#include "../../extension/rocksdb/storage/reclamation.hpp"
#include "../../extension/rocksdb/storage/bitmap_codec.h"
#include "../../extension/rocksdb/storage/prepared_batch.hpp"
#include "duckdb/rocksdb/column_page_codec.hpp"

#include <chrono>
#include <atomic>
#include "../../third_party/rocksdb/env/composite_env_wrapper.h"
#include "rocksdb/system_clock.h"
#include "rocksdb/utilities/stackable_db.h"

using namespace duckdb;
using namespace duckdb::rocks_storage;
using namespace duckdb::rocks_storage::test_support;

namespace {
class MaintenanceSpaceEnv final : public rocksdb::EnvWrapper {
public:
	MaintenanceSpaceEnv() : EnvWrapper(rocksdb::Env::Default()) {
	}
	rocksdb::Status GetFreeSpace(const std::string &path, uint64_t *bytes) override {
		if (available.load() == UINT64_MAX) {
			return target()->GetFreeSpace(path, bytes);
		}
		*bytes = available.load();
		return rocksdb::Status::OK();
	}
	std::atomic<uint64_t> available {UINT64_MAX};
};
class PendingCommitClock final : public rocksdb::SystemClockWrapper {
public:
	PendingCommitClock()
	    : SystemClockWrapper(rocksdb::SystemClock::Default()),
	      millis(rocksdb::SystemClock::Default()->NowMicros() / 1000) {
	}
	const char *Name() const override {
		return "PendingCommitClock";
	}
	uint64_t NowMicros() override {
		return millis.load() * 1000;
	}
	std::atomic<uint64_t> millis;
};
std::map<RowGroupId, vector<ObjectId>> InstallTestPendingSources(FileSystem &fs, BufferManager &manager,
                                                                 const string &root, TableId table, TabletId tablet,
                                                                 std::span<const RowGroupId> groups,
                                                                 uint32_t damage = 0) {
	using namespace domain_detail;
	std::map<RowGroupId, vector<ObjectId>> installed;
	std::map<ObjectId, BaseFileRef> originals;
	{
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		SnapshotCore source(core);
		const auto info = source.Table(table);
		Reservation buffer(manager, 0), metadata(manager, 0);
		PreparedWriteBatch batch(buffer, metadata, 0, 65536, 1ULL << 20);
		BaseReferenceUpdates references(source, core->options.max_transaction_bytes);
		uint64_t before_bytes = 0, after_bytes = 0;
		for (auto group_id : groups) {
			const auto group = source.RowGroup(table, tablet, group_id);
			auto entries = DecodeManifest(core->GetRequired(source.Reads(), ManifestKey(1, table, tablet, group_id)));
			before_bytes += PendingBytes(entries);
			for (auto &entry : entries) {
				if (!entry.pending) {
					originals.emplace(entry.reference.object_id, entry.reference);
					references.Remove(entry, tablet);
				} else {
					batch.DeleteRangeRecords(PendingBaseRange(1, table, tablet, group_id, entry.Object()));
				}
				const auto id = core->Allocate(false);
				installed[group_id].push_back(id);
				PendingBaseRef pending {1, table, id, info.schema_version};
				pending.commit_ms = 1;
				Reservation workspace(manager, 4ULL << 20);
				StorageReadBatch data;
				ReadData(source, nullptr, info, tablet, group, entry.scope.first_row, entry.scope.row_count,
				         entry.columns, false, data, workspace, true, std::nullopt, {}, false, false, nullptr, nullptr,
				         true);
				for (idx_t column = 0; column < entry.columns.size(); ++column) {
					const auto spec =
					    std::find_if(info.definition.columns.begin(), info.definition.columns.end(),
					                 [&](const StorageColumn &c) { return c.column_id == entry.columns[column]; });
					REQUIRE(spec != info.definition.columns.end());
					const auto ordinal = uint32_t(spec - info.definition.columns.begin());
					const auto page =
					    std::find_if(group.pages.begin(), group.pages.end(), [&](const StoragePageEntry &p) {
						    return p.column_id == ordinal && p.first_row_ordinal == entry.scope.first_row;
					    });
					REQUIRE(page != group.pages.end());
					auto encoded = EncodeColumnPage(data.data.data[column], 0, data.data.size(),
					                                manager.GetBufferAllocator(), 65536, false);
					string bytes(64 + encoded.decoded_length, '\0');
					WriteOriginalColumnPage(std::span<char>(bytes.data(), bytes.size()),
					                        damage == 3 && column == 1 ? uint32_t(group_id + 1) : uint32_t(group_id),
					                        ordinal, page->page_ordinal, encoded);
					pending.pages.push_back({spec->column_id, ordinal, page->page_ordinal, bytes.size()});
					if (damage == 2 && column == 1) {
						bytes.pop_back();
					}
					if (damage != 1 || column != 1) {
						batch.PutPayloadRecord(PendingBaseKey(1, table, tablet, group_id, id, spec->column_id), bytes);
					}
				}
				entry.reference = {};
				entry.pending = std::move(pending);
			}
			after_bytes += PendingBytes(entries);
			batch.PutRecord(ManifestKey(1, table, tablet, group_id), EncodeManifest(entries));
		}
		references.WriteLevelUpdates(batch);
		std::map<TabletId, uint64_t> removed_files;
		for (const auto &file : originals) {
			batch.DeleteRecord(BaseReferenceKey(1, file.first));
			++removed_files[tablet];
		}
		for (const auto &removed : removed_files) {
			const auto current = core->CurrentBaseFileCount(table, removed.first);
			REQUIRE(current >= removed.second);
			batch.PutRecord(BaseFileCountKey(1, table, removed.first), Number(current - removed.second));
		}
		for (const auto &key : {PendingBytesKey(1), PendingBytesKey(1, table), PendingBytesKey(1, table, tablet)}) {
			const auto current = DecodePendingBytes(core->GetRequired(source.Reads(), key));
			REQUIRE(current >= before_bytes);
			batch.PutRecord(key, Number(current - before_bytes + after_bytes));
		}
		batch.Freeze();
		Check(core->Write(batch));
	}
	for (const auto &file : originals) {
		fs.RemoveFile(fs.JoinPath(root, file.second.relative_locator));
	}
	return installed;
}
} // namespace

TEST_CASE("Pending byte counters share atomic publication across tablets independent tables flush drop and reopen",
          "[rocks_pending_bytes]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("pending-byte-counters");
	TableId other;
	uint64_t other_bytes;
	{
		StorageDomain domain(fs, manager, root, 1);
		const auto table = Seed(domain, true);
		other = Seed(domain);
		REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes() == 0);
		REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes(table) == 0);
		REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes(table, 2) == 0);
		{
			auto insert = domain.Begin();
			insert->BeginStatement();
			for (TabletId tablet : {TabletId(1), TabletId(2)}) {
				DataChunk data;
				Rows(data, manager.GetBufferAllocator(), {{int64_t(tablet), int64_t(tablet * 10)}});
				insert->Stage(table, tablet, MutationKind::INSERT, data, BOTH);
			}
			insert->FinishStatement();
			StorageSnapshot private_view(*insert);
			REQUIRE_THROWS(private_view.GetPendingBaseBytes());
			REQUIRE_THROWS(private_view.GetPendingBaseBytes(table, 1));
			auto prepared = insert->PrepareCommit();
			REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes() == 0);
			REQUIRE(insert->Commit(*prepared).state == CommitState::COMMITTED);
		}
		auto old = domain.CaptureSnapshot();
		const auto one = old->GetPendingBaseStats(table, 1, 1).bytes;
		const auto two = old->GetPendingBaseStats(table, 2, 1).bytes;
		REQUIRE(one > 0);
		REQUIRE(two > 0);
		REQUIRE(old->GetPendingBaseBytes(table, 1) == one);
		REQUIRE(old->GetPendingBaseBytes(table, 2) == two);
		REQUIRE(old->GetPendingBaseBytes(table) == one + two);
		REQUIRE(old->GetPendingBaseBytes() == one + two);
		{
			auto first = domain.Begin();
			auto second = domain.Begin();
			first->BeginStatement();
			second->BeginStatement();
			DataChunk data;
			Rows(data, manager.GetBufferAllocator(), {{3, 30}});
			first->Stage(table, 1, MutationKind::INSERT, data, BOTH);
			second->Stage(other, 1, MutationKind::INSERT, data, BOTH);
			first->FinishStatement();
			second->FinishStatement();
			auto first_batch = first->PrepareCommit();
			auto second_batch = second->PrepareCommit();
			REQUIRE(first->Commit(*first_batch).state == CommitState::COMMITTED);
			REQUIRE(second->Commit(*second_batch).state == CommitState::COMMITTED);
		}
		{
			auto view = domain.CaptureSnapshot();
			other_bytes = view->GetPendingBaseStats(other, 1, 1).bytes;
			REQUIRE(other_bytes > 0);
			REQUIRE(view->GetPendingBaseBytes(table, 1) == one * 2);
			REQUIRE(view->GetPendingBaseBytes(other) == other_bytes);
			REQUIRE(view->GetPendingBaseBytes() == one * 2 + two + other_bytes);
		}
		FlushBase(domain, table, 1);
		REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes(table, 1) == 0);
		REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes(table) == two);
		REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes() == two + other_bytes);
		{
			auto drop = domain.Begin();
			drop->BeginStatement();
			drop->DropTable(table);
			drop->FinishStatement();
			REQUIRE(Commit(*drop).state == CommitState::COMMITTED);
		}
		REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes() == other_bytes);
		REQUIRE_THROWS(domain.CaptureSnapshot()->GetPendingBaseBytes(table));
		REQUIRE_THROWS(domain.CaptureSnapshot()->GetPendingBaseBytes(other, 99));
		REQUIRE(old->GetPendingBaseBytes() == one + two);
		REQUIRE(old->GetPendingBaseBytes(table, 1) == one);
	}
	{
		StorageDomain domain(fs, manager, root, 1);
		REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes() == other_bytes);
		REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes(other, 1) == other_bytes);
		FlushBase(domain, other);
		REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes() == 0);
	}
}

TEST_CASE("Pending counters validate their canonical byte scope and refuse missing or malformed tablet state",
          "[rocks_pending_bytes_guards]") {
	using namespace domain_detail;
	REQUIRE(DecodePendingBytes(Number(0)) == 0);
	REQUIRE(DecodePendingBytes(Number(INT64_MAX)) == uint64_t(INT64_MAX));
	REQUIRE_THROWS(DecodePendingBytes(string(7, '\0')));
	REQUIRE_THROWS(DecodePendingBytes(Number(UINT64_MAX)));
	REQUIRE_THROWS(PendingBytesKey(1, 0, 1));
	uint32_t mode = 0;
	SECTION("missing tablet counter") {
	}
	SECTION("truncated tablet counter") {
		mode = 1;
	}
	SECTION("unaddressable tablet counter") {
		mode = 2;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("pending-counter-guards-" + std::to_string(mode));
	TableId table;
	uint64_t expected;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(), {{1, 10}});
		insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		expected = domain.CaptureSnapshot()->GetPendingBaseBytes();
	}
	{
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		rocksdb::WriteBatch corrupt;
		const auto key = PendingBytesKey(1, table, 1);
		if (!mode) {
			Check(corrupt.Delete(key));
		} else {
			Check(corrupt.Put(key, mode == 1 ? string(7, '\0') : Number(UINT64_MAX)));
		}
		Check(core->Write(corrupt));
	}
	StorageDomain domain(fs, manager, root, 1);
	REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes() == expected);
	REQUIRE_THROWS(domain.CaptureSnapshot()->GetPendingBaseBytes(table, 1));
	{
		auto prime = domain.Begin();
		prime->TransactionId();
		prime->BeginStatement();
		prime->AllocateObjectId();
		prime->FinishStatement();
		prime->Rollback();
	}
	const auto attempts = domain.Metrics().write_attempts;
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk data;
	Rows(data, manager.GetBufferAllocator(), {{2, 20}});
	insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
	insert->FinishStatement();
	REQUIRE_THROWS(insert->PrepareCommit());
	insert->Rollback();
	REQUIRE(domain.Metrics().write_attempts == attempts);
	REQUIRE_FALSE(domain.NeedsRecovery());
	REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes() == expected);
	REQUIRE_FALSE(domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(2))));
}

TEST_CASE("Data rewrite retires pending counters and rejected preparations cannot subtract them twice",
          "[rocks_pending_bytes_rewrite]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("pending-counter-rewrite"),
	                     1);
	const auto table = Seed(domain);
	{
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
		insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	auto old = domain.CaptureSnapshot();
	const auto original = old->GetPendingBaseBytes();
	REQUIRE(original > 0);
	auto first = domain.Begin();
	auto stale = domain.Begin();
	for (const auto transaction : {first.get(), stale.get()}) {
		transaction->BeginStatement();
		transaction->StageCompaction(table, 1, 1, CompactionOptions {CompactionMode::kRewriteRows});
		transaction->FinishStatement();
	}
	auto first_batch = first->PrepareCommit();
	auto stale_batch = stale->PrepareCommit();
	REQUIRE(first->Commit(*first_batch).state == CommitState::COMMITTED);
	REQUIRE(stale->Commit(*stale_batch).state == CommitState::REJECTED);
	stale->Rollback();
	REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes() == 0);
	REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes(table) == 0);
	REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes(table, 1) == 0);
	REQUIRE(old->GetPendingBaseBytes() == original);
}

TEST_CASE("File fragmentation counts physical bytes of retired RGs and ignores logical bitmap holes",
          "[rocks_base_file_fragmentation]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("base-file-fragmentation");
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	options.base.compress_pages = false;
	TableId table;
	BaseFileRef file;
	uint64_t expected_dead;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		{
			auto create = domain.Begin();
			create->BeginStatement();
			auto definition = Definition();
			definition.columns[1].type = LogicalType::VARCHAR;
			table = create->CreateTable(definition);
			create->FinishStatement();
			REQUIRE(Commit(*create).state == CommitState::COMMITTED);
		}
		for (int64_t key = 1; key <= 3; ++key) {
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk data;
			data.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR});
			FlatVector::Writer<int64_t>(data.data[0], 1).WriteValue(key);
			const string text(key == 3 ? 2ULL << 20 : 1, char('a' + key));
			FlatVector::Writer<string_t>(data.data[1], 1).WriteValue(string_t(text));
			insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		FlushBase(domain, table);
		file = domain.CaptureSnapshot()->BaseFiles(table, 1, 1).at(0);
		auto before = domain.CaptureSnapshot();
		const auto intact = before->GetBaseFileFragmentation(file, 1);
		REQUIRE(intact.file_bytes == file.file_size);
		REQUIRE(intact.live_bytes == file.file_size);
		REQUIRE(intact.dead_bytes == 0);
		REQUIRE(intact.physical_groups == 3);
		REQUIRE(intact.live_groups == 3);
		REQUIRE(intact.reference_count == 3);
		REQUIRE(intact.metrics.directories_read == 6);
		REQUIRE(intact.metrics.payload_bytes == 0);
		REQUIRE(intact.input_bytes < file.file_size / 100);
		{
			BaseSegmentReader source(fs, manager, root, file, {3, 1},
			                         {{1, LogicalType::BIGINT}, {2, LogicalType::VARCHAR}});
			expected_dead = source.EncodedScopeBytes() - (112 + 80 * 6) + 80 * 2;
		}
		{
			auto remove = domain.Begin();
			const auto target = *remove->Lookup(table, 1, EncodePrimaryKey(int64_t(3)));
			remove->BeginStatement();
			DataChunk empty;
			remove->Stage(table, 1, MutationKind::DELETE, empty, {}, {&target, 1});
			remove->FinishStatement();
			REQUIRE(Commit(*remove).state == CommitState::COMMITTED);
		}
		auto deleted = domain.CaptureSnapshot();
		REQUIRE(deleted->GetBaseFileFragmentation(file, 1).dead_bytes == 0);
		{
			auto rewrite = domain.Begin();
			rewrite->BeginStatement();
			REQUIRE(rewrite->StageCompaction(table, 1, 3, {CompactionMode::kRewriteRows}).output_rows == 0);
			rewrite->FinishStatement();
			REQUIRE(Commit(*rewrite).state == CommitState::COMMITTED);
		}
		auto current = domain.CaptureSnapshot();
		const auto fragmented = current->GetBaseFileFragmentation(file, 1);
		REQUIRE(fragmented.physical_groups == 3);
		REQUIRE(fragmented.live_groups == 2);
		REQUIRE(fragmented.reference_count == 2);
		REQUIRE(fragmented.dead_bytes == expected_dead);
		REQUIRE(fragmented.live_bytes + fragmented.dead_bytes == file.file_size);
		REQUIRE(fragmented.dead_bytes > file.file_size / 2);
		REQUIRE(before->GetBaseFileFragmentation(file, 1).dead_bytes == 0);
		REQUIRE(deleted->GetBaseFileFragmentation(file, 1).dead_bytes == 0);
		const auto baseline = manager.GetUsedMemory();
		StatsOptions limits;
		limits.max_input_bytes = fragmented.input_bytes;
		REQUIRE(current->GetBaseFileFragmentation(file, 1, limits).dead_bytes == expected_dead);
		--limits.max_input_bytes;
		REQUIRE_THROWS(current->GetBaseFileFragmentation(file, 1, limits));
		limits = {};
		limits.max_groups = 2;
		REQUIRE_THROWS(current->GetBaseFileFragmentation(file, 1, limits));
		limits = {};
		limits.max_workspace_bytes = 65536;
		REQUIRE_THROWS(current->GetBaseFileFragmentation(file, 1, limits));
		std::stop_source stop;
		stop.request_stop();
		limits = {};
		limits.stop_token = stop.get_token();
		REQUIRE_THROWS(current->GetBaseFileFragmentation(file, 1, limits));
		REQUIRE(manager.GetUsedMemory() == baseline);
	}
	options.max_metadata_bytes = 4096;
	StorageDomain reopened(fs, manager, root, 1, options);
	const auto restored = reopened.CaptureSnapshot()->GetBaseFileFragmentation(file, 1);
	REQUIRE(restored.dead_bytes == expected_dead);
	REQUIRE(restored.live_groups == 2);
}

TEST_CASE("Base fragmentation refuses inconsistent durable references and authenticates directory metadata",
          "[rocks_base_file_fragmentation_guards]") {
	using namespace domain_detail;
	uint32_t mode = 0;
	SECTION("F count disagrees with current manifest references") {
	}
	SECTION("a required manifest is missing") {
		mode = 1;
	}
	SECTION("a manifest outlives its RG metadata") {
		mode = 2;
	}
	SECTION("column directory checksum is invalid") {
		mode = 3;
	}
	SECTION("payload remains unread and its health is not certified") {
		mode = 4;
	}
	SECTION("zero reference state is handled by original GC") {
		mode = 5;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("base-fragmentation-guards-" + std::to_string(mode));
	TableId table;
	BaseFileRef file;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(), {{1, 10}});
		insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		FlushBase(domain, table);
		file = domain.CaptureSnapshot()->BaseFiles(table, 1, 1).at(0);
	}
	if (mode < 3 || mode == 5) {
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		rocksdb::WriteBatch corrupt;
		if (mode == 0 || mode == 5) {
			const auto key = BaseReferenceKey(1, file.object_id);
			auto value = DecodeBaseReferences(core->GetRequired({}, key));
			value.count = mode == 0 ? 2 : 0;
			Check(corrupt.Put(key, EncodeBaseReferences(value)));
		} else if (mode == 1) {
			Check(corrupt.Delete(ManifestKey(1, table, 1, 1)));
		} else {
			Check(corrupt.Delete(RowGroupKey(1, table, 1, 1)));
		}
		Check(core->Write(corrupt));
	} else {
		auto handle = fs.OpenFile(fs.JoinPath(root, file.relative_locator),
		                          FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_WRITE);
		idx_t offset = 64;
		if (mode == 3) {
			std::array<char, 8> bytes;
			fs.Read(*handle, bytes.data(), bytes.size(), file.file_size - 32);
			const auto footer = migration::codec::GetLE64(bytes.data());
			fs.Read(*handle, bytes.data(), bytes.size(), footer + 16 + 24);
			offset = migration::codec::GetLE64(bytes.data());
		}
		uint8_t byte;
		fs.Read(*handle, &byte, 1, offset);
		byte ^= 0x80;
		fs.Write(*handle, &byte, 1, offset);
		handle->Sync();
	}
	StorageDomain domain(fs, manager, root, 1);
	auto view = domain.CaptureSnapshot();
	const auto baseline = manager.GetUsedMemory();
	const auto attempts = domain.Metrics().write_attempts;
	if (mode == 4) {
		const auto stats = view->GetBaseFileFragmentation(file, 1);
		REQUIRE(stats.dead_bytes == 0);
		REQUIRE(stats.metrics.payload_bytes == 0);
		REQUIRE(stats.metrics.pages_decoded == 0);
	} else {
		REQUIRE_THROWS(view->GetBaseFileFragmentation(file, 1));
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
	REQUIRE(domain.Metrics().write_attempts == attempts);
	REQUIRE(fs.FileExists(fs.JoinPath(root, file.relative_locator)));
	auto private_write = domain.Begin();
	private_write->BeginStatement();
	private_write->SetCatalogRecord(9001, "private");
	private_write->FinishStatement();
	StorageSnapshot private_view(*private_write);
	REQUIRE_THROWS(private_view.GetBaseFileFragmentation(file, 1));
}

TEST_CASE("Base file discovery streams durable F records with fixed state and logical continuation",
          "[rocks_base_file_discovery]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("base-file-discovery");
	TableId table;
	vector<ObjectId> objects;
	{
		StorageOptions options;
		options.rowgroup_max_rows = 1;
		StorageDomain domain(fs, manager, root, 1, options);
		table = Seed(domain);
		for (int64_t key = 1; key <= 32; ++key) {
			{
				auto insert = domain.Begin();
				insert->BeginStatement();
				DataChunk data;
				Rows(data, manager.GetBufferAllocator(), {{key, key * 10}});
				insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
				insert->FinishStatement();
				REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
			}
			auto flush = domain.Begin();
			flush->BeginStatement();
			flush->StageBaseFlush(table, 1, RowGroupId(key));
			flush->FinishStatement();
			REQUIRE(Commit(*flush).state == CommitState::COMMITTED);
			objects.push_back(domain.CaptureSnapshot()->BaseFiles(table, 1, key).at(0).object_id);
		}
	}
	StorageOptions options;
	options.max_metadata_bytes = 1024;
	StorageDomain domain(fs, manager, root, 1, options);
	auto view = domain.CaptureSnapshot();
	const auto baseline = manager.GetUsedMemory();
	auto cursor = view->OpenBaseFileScan({65536});
	BaseFileRef first_reference;
	const auto held = manager.GetUsedMemory();
	for (idx_t index = 0; index < objects.size(); ++index) {
		const auto file = cursor->Next();
		REQUIRE(file.has_value());
		REQUIRE(file->reference.object_id == objects[index]);
		REQUIRE(file->reference.table_id == table);
		REQUIRE(file->tablet == 1);
		REQUIRE(file->level == BaseFileLevel::L0);
		REQUIRE(file->references == 1);
		REQUIRE(file->commit_ms > 0);
		if (!index) {
			first_reference = file->reference;
		}
		if (index + 1 < objects.size()) {
			REQUIRE(manager.GetUsedMemory() == held);
		}
	}
	REQUIRE_FALSE(cursor->Next());
	REQUIRE_FALSE(cursor->Next());
	REQUIRE(manager.GetUsedMemory() == baseline);
	{
		auto groups = view->OpenBaseFileRowGroups(first_reference, 1, {65536 + 4096});
		REQUIRE(groups->Next() == RowGroupId(1));
		REQUIRE_FALSE(groups->Next());
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
	cursor = view->OpenBaseFileScan({65536}, objects[15]);
	for (idx_t index = 16; index < objects.size(); ++index) {
		REQUIRE(cursor->Next()->reference.object_id == objects[index]);
	}
	REQUIRE_FALSE(cursor->Next());
	REQUIRE_THROWS(view->OpenBaseFileScan({65535}));
	REQUIRE_THROWS(view->OpenBaseFileScan({}, UINT64_MAX));
	std::stop_source stop;
	ReadRequestOptions reads {65536, stop.get_token()};
	cursor = view->OpenBaseFileScan(reads);
	stop.request_stop();
	REQUIRE_THROWS(cursor->Next());
	REQUIRE_THROWS(cursor->Next());
	REQUIRE(manager.GetUsedMemory() == baseline);
	REQUIRE_THROWS(view->OpenBaseFileScan(reads));
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	transaction->SetCatalogRecord(9001, "private");
	transaction->FinishStatement();
	StorageSnapshot private_view(*transaction);
	REQUIRE_THROWS(private_view.OpenBaseFileScan());
}

TEST_CASE("Authenticated Base footer discovery yields physical RG candidates and retains the original snapshot",
          "[rocks_base_file_group_discovery]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("base-file-group-discovery");
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	StorageDomain domain(fs, manager, root, 1, options);
	const auto table = Seed(domain);
	for (int64_t key = 1; key <= 2; ++key) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(), {{key, key * 10}});
		insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	{
		auto flush = domain.Begin();
		flush->BeginStatement();
		CompactionOptions limits;
		limits.max_groups = 2;
		const std::array<RowGroupId, 2> selected {1, 2};
		flush->StageBaseFlush(table, 1, selected, limits);
		flush->FinishStatement();
		REQUIRE(Commit(*flush).state == CommitState::COMMITTED);
	}
	auto old = domain.CaptureSnapshot();
	const auto reference = old->BaseFiles(table, 1, 1).at(0);
	const auto baseline = manager.GetUsedMemory();
	auto cursor = old->OpenBaseFileRowGroups(reference, 1);
	REQUIRE(cursor->Metrics().metadata_bytes == 112 + 80 * 4);
	REQUIRE(cursor->Metrics().directories_read == 0);
	REQUIRE(cursor->Metrics().payload_bytes == 0);
	REQUIRE(cursor->Next() == RowGroupId(1));
	REQUIRE(cursor->Next() == RowGroupId(2));
	REQUIRE_FALSE(cursor->Next());
	REQUIRE(manager.GetUsedMemory() == baseline);
	cursor = old->OpenBaseFileRowGroups(reference, 1);
	auto pinned = old->OpenBaseFileRowGroups(reference, 1);
	{
		auto move = domain.Begin();
		move->BeginStatement();
		const std::array<RowGroupId, 1> selected {1};
		move->StageBaseRelocation(table, 1, selected);
		move->FinishStatement();
		REQUIRE(Commit(*move).state == CommitState::COMMITTED);
	}
	auto current = domain.CaptureSnapshot();
	REQUIRE(current->BaseFiles(table, 1, 1).at(0) != reference);
	REQUIRE(current->BaseFiles(table, 1, 2).at(0) == reference);
	auto physical = current->OpenBaseFileRowGroups(reference, 1);
	REQUIRE(physical->Next() == RowGroupId(1));
	REQUIRE(physical->Next() == RowGroupId(2));
	REQUIRE_FALSE(physical->Next());
	old.reset();
	REQUIRE(cursor->Next() == RowGroupId(1));
	REQUIRE(cursor->Next() == RowGroupId(2));
	REQUIRE_FALSE(cursor->Next());
	REQUIRE_THROWS(current->OpenBaseFileRowGroups(reference, 2));
	REQUIRE_THROWS(current->OpenBaseFileRowGroups(reference, 1, {65536}));
	const auto held = manager.GetUsedMemory();
	std::stop_source stop;
	cursor = current->OpenBaseFileRowGroups(reference, 1, {128ULL << 20, stop.get_token()});
	stop.request_stop();
	REQUIRE_THROWS(cursor->Next());
	REQUIRE_THROWS(cursor->Next());
	REQUIRE(manager.GetUsedMemory() == held);
	{
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		transaction->SetCatalogRecord(9001, "private");
		transaction->FinishStatement();
		StorageSnapshot private_view(*transaction);
		REQUIRE_THROWS(private_view.OpenBaseFileRowGroups(reference, 1));
		transaction->Rollback();
	}
	{
		auto move = domain.Begin();
		move->BeginStatement();
		const std::array<RowGroupId, 1> selected {2};
		move->StageBaseRelocation(table, 1, selected);
		move->FinishStatement();
		REQUIRE(Commit(*move).state == CommitState::COMMITTED);
	}
	current.reset();
	REQUIRE_THROWS(domain.CaptureSnapshot()->OpenBaseFileRowGroups(reference, 1));
	REQUIRE(domain.Reclaim() == 0);
	REQUIRE(fs.FileExists(fs.JoinPath(root, reference.relative_locator)));
	REQUIRE(pinned->Next() == RowGroupId(1));
	REQUIRE(pinned->Next() == RowGroupId(2));
	REQUIRE_FALSE(pinned->Next());
	REQUIRE(domain.Reclaim() == 1);
	REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, reference.relative_locator)));
}

TEST_CASE("F discovery rejects malformed identity and sticky failures release the original iterator",
          "[rocks_base_file_discovery_guards]") {
	using namespace domain_detail;
	uint32_t mode = 0;
	SECTION("zero committed file time") {
	}
	SECTION("key disagrees with the file object") {
		mode = 1;
	}
	SECTION("malformed F key length") {
		mode = 2;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("base-file-discovery-corrupt-" + std::to_string(mode));
	{
		StorageDomain domain(fs, manager, root, 1);
		const auto table = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(), {{1, 10}});
		insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		FlushBase(domain, table);
	}
	{
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		SnapshotCore view(core);
		const auto table = view.Tables().at(0);
		const auto reference = view.Bases({table, 1, 1}).at(0).reference;
		const auto key = BaseReferenceKey(1, reference.object_id);
		auto value = core->GetRequired({}, key);
		rocksdb::WriteBatch corrupt;
		if (mode == 0) {
			value.replace(23, 8, 8, char(0));
			Check(corrupt.Put(key, value));
		} else {
			Check(corrupt.Delete(key));
			Check(corrupt.Put(mode == 1 ? BaseReferenceKey(1, reference.object_id + 1) : BaseReferencePrefix(1) + 'x',
			                  value));
		}
		Check(core->Write(corrupt));
	}
	StorageDomain domain(fs, manager, root, 1);
	auto view = domain.CaptureSnapshot();
	const auto baseline = manager.GetUsedMemory();
	auto cursor = view->OpenBaseFileScan({65536});
	REQUIRE_THROWS(cursor->Next());
	REQUIRE_THROWS(cursor->Next());
	REQUIRE(manager.GetUsedMemory() == baseline);
}

TEST_CASE("F discovery alone retains the Native domain until EOF", "[rocks_base_file_discovery_owner]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("base-file-discovery-owner");
	auto domain = make_uniq<StorageDomain>(fs, manager, root, 1);
	const auto table = Seed(*domain);
	{
		auto insert = domain->Begin();
		insert->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(), {{1, 10}});
		insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	FlushBase(*domain, table);
	auto view = domain->CaptureSnapshot();
	auto cursor = view->OpenBaseFileScan({65536});
	view.reset();
	domain.reset();
	REQUIRE_THROWS(StorageDomain(fs, manager, root, 1));
	REQUIRE(cursor->Next()->reference.table_id == table);
	REQUIRE_FALSE(cursor->Next());
	StorageDomain reopened(fs, manager, root, 1);
	REQUIRE(reopened.CaptureSnapshot()->GetPendingBaseBytes() == 0);
}

TEST_CASE("File RG discovery authenticates only root metadata and releases failed open admission",
          "[rocks_base_file_group_guards]") {
	uint32_t mode = 0;
	SECTION("root checksum corruption refuses candidates") {
	}
	SECTION("payload corruption is not certified by root candidates") {
		mode = 1;
	}
	SECTION("missing physical file is not hidden by F discovery") {
		mode = 2;
	}
	SECTION("root metadata must fit the caller workspace") {
		mode = 3;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("base-file-group-guards-" + std::to_string(mode));
	StorageDomain domain(fs, manager, root, 1);
	const auto table = Seed(domain);
	{
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(), {{1, 10}});
		insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	FlushBase(domain, table);
	auto view = domain.CaptureSnapshot();
	const auto reference = view->BaseFiles(table, 1, 1).at(0);
	const auto path = fs.JoinPath(root, reference.relative_locator);
	if (mode < 2) {
		auto file = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_WRITE);
		const auto offset = mode == 0 ? reference.file_size - 33 : 64;
		uint8_t byte;
		fs.Read(*file, &byte, 1, offset);
		byte ^= 0x80;
		fs.Write(*file, &byte, 1, offset);
		file->Sync();
	} else if (mode == 2) {
		fs.RemoveFile(path);
	}
	const auto baseline = manager.GetUsedMemory();
	{
		auto files = view->OpenBaseFileScan();
		REQUIRE(files->Next()->reference == reference);
		REQUIRE_FALSE(files->Next());
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
	if (mode == 1) {
		auto groups = view->OpenBaseFileRowGroups(reference, 1);
		REQUIRE(groups->Next() == RowGroupId(1));
		REQUIRE_FALSE(groups->Next());
		REQUIRE(groups->Metrics().payload_bytes == 0);
		REQUIRE_THROWS(view->Read(table, 1, 1, 0, 1, BOTH));
	} else {
		ReadRequestOptions options;
		if (mode == 3) {
			options.max_workspace_bytes = 65536 + 128;
		}
		REQUIRE_THROWS(view->OpenBaseFileRowGroups(reference, 1, options));
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
}

TEST_CASE("Base file level and publication time survive partial retirement old snapshots and reopen",
          "[rocks_base_file_state]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("base-file-state");
	auto clock = std::make_shared<PendingCommitClock>();
	const auto first_time = clock->millis.load() + 1000;
	NativeDeltaOptions native;
	native.env = std::make_shared<rocksdb::CompositeEnvWrapper>(rocksdb::Env::Default(), clock);
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	TableId table;
	BaseFileRef original, replacement;
	{
		StorageDomain domain(fs, manager, root, 1, options, native);
		table = Seed(domain);
		for (int64_t key = 1; key <= 2; ++key) {
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk data;
			Rows(data, manager.GetBufferAllocator(), {{key, key * 10}});
			insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		{
			auto flush = domain.Begin();
			flush->BeginStatement();
			CompactionOptions limits;
			limits.max_groups = 2;
			const std::array<RowGroupId, 2> selected {1, 2};
			flush->StageBaseFlush(table, 1, selected, limits);
			flush->FinishStatement();
			original = flush->BaseFiles(table, 1, 1).back();
			REQUIRE_FALSE(domain.CaptureSnapshot()->GetBaseFileState(original, 1));
			StorageSnapshot private_view(*flush);
			REQUIRE_THROWS(private_view.GetBaseFileState(original, 1));
			auto prepared = flush->PrepareCommit();
			const auto attempts = domain.Metrics().write_attempts;
			clock->millis = 0;
			REQUIRE_THROWS(flush->Commit(*prepared));
			REQUIRE_FALSE(domain.NeedsRecovery());
			REQUIRE(domain.Metrics().write_attempts == attempts);
			REQUIRE_FALSE(domain.CaptureSnapshot()->GetBaseFileState(original, 1));
			clock->millis = first_time;
			REQUIRE(flush->Commit(*prepared).state == CommitState::COMMITTED);
		}
		auto old = domain.CaptureSnapshot();
		const auto first = old->GetBaseFileState(original, 1);
		REQUIRE(first.has_value());
		REQUIRE(first->references == 2);
		REQUIRE(first->level == BaseFileLevel::L0);
		REQUIRE(first->commit_ms == first_time);
		REQUIRE_THROWS(old->GetBaseFileState(original, 2));
		REQUIRE_THROWS(old->GetBaseFileState(original, 0));
		auto wrong_catalog = original;
		wrong_catalog.catalog_id = 2;
		REQUIRE_THROWS(old->GetBaseFileState(wrong_catalog, 1));
		auto absent = original;
		absent.object_id += 1000;
		absent.relative_locator = BaseObjectLocator(absent.object_id);
		REQUIRE_FALSE(old->GetBaseFileState(absent, 1));
		{
			auto move = domain.Begin();
			move->BeginStatement();
			const std::array<RowGroupId, 1> selected {1};
			move->StageBaseRelocation(table, 1, selected);
			move->FinishStatement();
			replacement = move->BaseFiles(table, 1, 1).back();
			auto prepared = move->PrepareCommit();
			clock->millis = first_time + 1000;
			REQUIRE(move->Commit(*prepared).state == CommitState::COMMITTED);
		}
		auto current = domain.CaptureSnapshot();
		const auto remaining = current->GetBaseFileState(original, 1);
		REQUIRE(remaining->references == 1);
		REQUIRE(remaining->level == BaseFileLevel::L0);
		REQUIRE(remaining->commit_ms == first_time);
		const auto moved = current->GetBaseFileState(replacement, 1);
		REQUIRE(moved->references == 1);
		REQUIRE(moved->level == BaseFileLevel::L1);
		REQUIRE(moved->commit_ms == first_time + 1000);
		REQUIRE(old->GetBaseFileState(original, 1)->references == 2);
		REQUIRE_FALSE(old->GetBaseFileState(replacement, 1));
		{
			auto move = domain.Begin();
			move->BeginStatement();
			const std::array<RowGroupId, 1> selected {2};
			move->StageBaseRelocation(table, 1, selected);
			move->FinishStatement();
			clock->millis = first_time + 2000;
			REQUIRE(Commit(*move).state == CommitState::COMMITTED);
		}
		const auto retired = domain.CaptureSnapshot()->GetBaseFileState(original, 1);
		REQUIRE(retired->references == 0);
		REQUIRE(retired->commit_ms == first_time);
		REQUIRE(current->GetBaseFileState(original, 1)->references == 1);
	}
	StorageDomain reopened(fs, manager, root, 1, options, native);
	const auto preserved = reopened.CaptureSnapshot()->GetBaseFileState(replacement, 1);
	REQUIRE(preserved->level == BaseFileLevel::L1);
	REQUIRE(preserved->commit_ms == first_time + 1000);
	REQUIRE(preserved->references == 1);
	REQUIRE(reopened.CaptureSnapshot()->Read(table, 1, 1, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
}

TEST_CASE("Pending Base commit age is stamped at publication and retained across append and reopen",
          "[rocks_pending_commit_age]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("pending-commit-age");
	auto clock = std::make_shared<PendingCommitClock>();
	NativeDeltaOptions native;
	native.env = std::make_shared<rocksdb::CompositeEnvWrapper>(rocksdb::Env::Default(), clock);
	const auto first_time = clock->millis.load() + 1234;
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1, StorageOptions {}, native);
		table = Seed(domain);
		{
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk data;
			Rows(data, manager.GetBufferAllocator(), {{1, 10}});
			insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
			insert->FinishStatement();
			auto prepared = insert->PrepareCommit();
			clock->millis = first_time;
			REQUIRE(insert->Commit(*prepared).state == CommitState::COMMITTED);
		}
		const auto first = domain.CaptureSnapshot()->GetPendingBaseStats(table, 1, 1);
		REQUIRE(first.source_count == 1);
		REQUIRE(first.bytes > 0);
		REQUIRE(first.oldest_commit_ms == first_time);
		auto old = domain.CaptureSnapshot();
		{
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk data;
			Rows(data, manager.GetBufferAllocator(), {{2, 20}});
			insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
			insert->FinishStatement();
			clock->millis = first_time + 25000;
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		const auto next = domain.CaptureSnapshot()->GetPendingBaseStats(table, 1, 1);
		REQUIRE(next.source_count == 2);
		REQUIRE(next.bytes == first.bytes * 2);
		REQUIRE(next.oldest_commit_ms == first_time);
		REQUIRE(old->GetPendingBaseStats(table, 1, 1).source_count == 1);
	}
	{
		StorageDomain domain(fs, manager, root, 1, StorageOptions {}, native);
		auto old = domain.CaptureSnapshot();
		REQUIRE(old->GetPendingBaseStats(table, 1, 1).oldest_commit_ms == first_time);
		FlushBase(domain, table);
		const auto flushed = domain.CaptureSnapshot()->GetPendingBaseStats(table, 1, 1);
		REQUIRE(flushed.source_count == 0);
		REQUIRE(flushed.bytes == 0);
		REQUIRE(flushed.oldest_commit_ms == 0);
		REQUIRE(old->GetPendingBaseStats(table, 1, 1).source_count == 2);
	}
}

TEST_CASE("Invalid pending commit clock does not submit a prepared batch and permits a fresh publication",
          "[rocks_pending_commit_clock]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto clock = std::make_shared<PendingCommitClock>();
	NativeDeltaOptions native;
	native.env = std::make_shared<rocksdb::CompositeEnvWrapper>(rocksdb::Env::Default(), clock);
	StorageDomain domain(fs, manager, TestCreatePath("pending-commit-clock"), 1, StorageOptions {}, native);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk data;
	Rows(data, manager.GetBufferAllocator(), {{1, 10}});
	insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
	insert->FinishStatement();
	{
		StorageSnapshot private_view(*insert);
		REQUIRE_THROWS(private_view.GetPendingBaseStats(table, 1, 1));
	}
	auto prepared = insert->PrepareCommit();
	const auto attempts = domain.Metrics().write_attempts;
	const auto good_time = clock->millis.load() + 7;
	clock->millis = 0;
	REQUIRE_THROWS(insert->Commit(*prepared));
	REQUIRE_FALSE(domain.NeedsRecovery());
	REQUIRE(domain.Metrics().write_attempts == attempts);
	REQUIRE_FALSE(domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(1))));
	clock->millis = good_time;
	REQUIRE(insert->Commit(*prepared).state == CommitState::COMMITTED);
	auto view = domain.CaptureSnapshot();
	REQUIRE(view->GetPendingBaseStats(table, 1, 1).oldest_commit_ms == good_time);
	REQUIRE_THROWS(view->GetPendingBaseStats(table, 1, 99));
	REQUIRE_THROWS(view->GetPendingBaseStats(table, 99, 1));
}

TEST_CASE("Due Base flush uses the oldest durable source without resetting its deadline", "[rocks_base_flush_due]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto clock = std::make_shared<PendingCommitClock>();
	NativeDeltaOptions native;
	native.env = std::make_shared<rocksdb::CompositeEnvWrapper>(rocksdb::Env::Default(), clock);
	const auto root = TestCreatePath("base-flush-due");
	const auto start = clock->millis.load();
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1, StorageOptions {}, native);
		table = Seed(domain, true);
		for (int64_t row = 1; row <= 2; ++row) {
			clock->millis = start + (row == 1 ? 0 : 25000);
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk data;
			Rows(data, manager.GetBufferAllocator(), {{row, row * 10}});
			insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
	}
	StorageDomain domain(fs, manager, root, 1, StorageOptions {}, native);
	for (const auto now : {start - 1, start + 29999}) {
		clock->millis = now;
		auto flush = domain.Begin();
		flush->BeginStatement();
		const auto stats = flush->StageDueBaseFlush(table, 1, CompactionOptions {});
		REQUIRE(stats.groups_examined == 1);
		REQUIRE(stats.row_groups == 0);
		flush->FinishStatement();
		REQUIRE_FALSE(flush->HasWrites());
		flush->FinishRead();
	}
	auto old = domain.CaptureSnapshot();
	const auto target = *old->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
	const auto removed = *old->Lookup(table, 1, EncodePrimaryKey(int64_t(2)));
	{
		auto update = domain.Begin();
		update->BeginStatement();
		DataChunk data;
		data.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
		FlatVector::Writer<int64_t>(data.data[0], 1).WriteValue(99);
		update->Stage(table, 1, MutationKind::UPDATE, data, VALUE_ONLY, {&target, 1});
		DataChunk empty;
		update->Stage(table, 1, MutationKind::DELETE, empty, {}, {&removed, 1});
		update->FinishStatement();
		REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	}
	clock->millis = start + 30000;
	auto flush = domain.Begin();
	flush->BeginStatement();
	const auto stats = flush->StageDueBaseFlush(table, 1, CompactionOptions {});
	REQUIRE(stats.row_groups == 1);
	REQUIRE(stats.pending_sources == 2);
	flush->FinishStatement();
	REQUIRE(Commit(*flush).state == CommitState::COMMITTED);
	auto current = domain.CaptureSnapshot();
	REQUIRE(current->RowGroup(table, 1, 1).sealed);
	REQUIRE(current->GetPendingBaseStats(table, 1, 1).source_count == 0);
	REQUIRE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location == target.location);
	REQUIRE(current->Read(table, 1, 1, 0, 2, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 99);
	REQUIRE(current->Read(table, 1, 1, 0, 2, BOTH).data.size() == 1);
	REQUIRE(current->RowGroup(table, 1, 1).row_count == 2);
	REQUIRE_FALSE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(2))));
	REQUIRE(old->Read(table, 1, 1, 0, 2, BOTH).data.size() == 2);
	REQUIRE(old->BaseFiles(table, 1, 1).empty());
	REQUIRE(old->GetPendingBaseStats(table, 1, 1).source_count == 2);
	REQUIRE(old->Read(table, 1, 1, 0, 2, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk data;
	Rows(data, manager.GetBufferAllocator(), {{3, 30}});
	insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	const auto next = domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(3)))->location;
	REQUIRE(next.row_group_id == 2);
	REQUIRE(next.ordinal == 0);
}

TEST_CASE("Due Base flush respects effective policy and sealed groups without cross tablet ageing",
          "[rocks_base_flush_due_policy]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto clock = std::make_shared<PendingCommitClock>();
	NativeDeltaOptions native;
	native.env = std::make_shared<rocksdb::CompositeEnvWrapper>(rocksdb::Env::Default(), clock);
	BaseStoragePolicy defaults;
	defaults.flush_wait_ms = 100;
	StorageOptions options;
	options.rowgroup_max_rows = 2;
	options.base_storage_source = [&] {
		return defaults;
	};
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("base-flush-due-policy"), 1,
	                     options, native);
	const auto table = Seed(domain, true);
	const auto start = clock->millis.load();
	for (const auto tablet : {TabletId(1), TabletId(2)}) {
		clock->millis = start + (tablet == 1 ? 0 : 100);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(), {{int64_t(tablet), 10}});
		insert->Stage(table, tablet, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	const auto select = [&](TabletId tablet, idx_t expected) {
		auto flush = domain.Begin();
		flush->BeginStatement();
		REQUIRE(flush->StageDueBaseFlush(table, tablet, CompactionOptions {}).row_groups == expected);
		flush->Rollback();
	};
	select(1, 1);
	select(2, 0);
	{
		auto alter = domain.Begin();
		alter->BeginStatement();
		BaseStorageOverrides overrides;
		overrides.flush_wait_ms = 200;
		alter->SetBaseStoragePolicy(table, overrides);
		alter->FinishStatement();
		REQUIRE(Commit(*alter).state == CommitState::COMMITTED);
	}
	select(1, 0);
	defaults.flush_wait_ms = 1;
	select(1, 0);
	clock->millis = start + 200;
	select(1, 1);
	select(2, 0);
	{
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(), {{3, 30}});
		insert->Stage(table, 2, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	REQUIRE(domain.CaptureSnapshot()->RowGroup(table, 2, 1).sealed);
	select(2, 1);
}

TEST_CASE("Due Base flush retains original cancellation and stale publication guards",
          "[rocks_base_flush_due_guards]") {
	uint32_t mode = 0;
	SECTION("invalid clock fails before staging") {
	}
	SECTION("cancel before selection") {
		mode = 1;
	}
	SECTION("cancel prepared output") {
		mode = 2;
	}
	SECTION("append after preparation rejects stale output") {
		mode = 3;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto clock = std::make_shared<PendingCommitClock>();
	NativeDeltaOptions native;
	native.env = std::make_shared<rocksdb::CompositeEnvWrapper>(rocksdb::Env::Default(), clock);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager,
	                     TestCreatePath("base-flush-due-guards-" + std::to_string(mode)), 1, StorageOptions {}, native);
	const auto table = Seed(domain);
	{
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(), {{1, 10}});
		insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	const auto original_time = clock->millis.load();
	clock->millis = mode == 0 ? 0 : original_time + 30000;
	std::stop_source stop;
	CompactionOptions limits;
	limits.stop_token = stop.get_token();
	if (mode == 1) {
		stop.request_stop();
	}
	const auto writes = domain.Metrics().write_attempts;
	auto flush = domain.Begin();
	flush->BeginStatement();
	if (mode <= 1) {
		REQUIRE_THROWS(flush->StageDueBaseFlush(table, 1, limits));
		REQUIRE(domain.Metrics().write_attempts == writes);
	} else {
		REQUIRE(flush->StageDueBaseFlush(table, 1, limits).row_groups == 1);
		flush->FinishStatement();
		auto prepared = flush->PrepareCommit();
		if (mode == 2) {
			stop.request_stop();
		} else {
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk data;
			Rows(data, manager.GetBufferAllocator(), {{2, 20}});
			insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		REQUIRE(flush->Commit(*prepared).state == CommitState::REJECTED);
	}
	flush->Rollback();
	REQUIRE_FALSE(domain.NeedsRecovery());
	auto view = domain.CaptureSnapshot();
	REQUIRE_FALSE(view->RowGroup(table, 1, 1).sealed);
	REQUIRE(view->BaseFiles(table, 1, 1).empty());
	REQUIRE(view->GetPendingBaseStats(table, 1, 1).source_count == (mode == 3 ? 2 : 1));
	REQUIRE(view->GetPendingBaseStats(table, 1, 1).oldest_commit_ms == original_time);
	REQUIRE(view->Read(table, 1, 1, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
}

TEST_CASE("Bounded Base flush resumes at complete input and examined boundaries",
          "[rocks_base_flush_selection_budget]") {
	uint32_t mode = 0;
	SECTION("exact input admits one RG and keeps the next cursor position") {
	}
	SECTION("examined limit admits one RG at a time") {
		mode = 1;
	}
	SECTION("through boundary leaves later groups untouched") {
		mode = 2;
	}
	SECTION("the first complete RG cannot fit") {
		mode = 3;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager,
	                     TestCreatePath("base-flush-selection-budget-" + std::to_string(mode)), 1, options);
	const auto table = Seed(domain);
	for (int64_t row = 1; row <= 3; ++row) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{row, row * 10}});
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	auto old = domain.CaptureSnapshot();
	auto probe = domain.Begin();
	probe->BeginStatement();
	const auto input_bytes = probe->StageBaseFlush(table, 1, RowGroupId(1)).input_bytes;
	probe->Rollback();
	CompactionOptions limits;
	limits.max_groups = 8;
	if (mode == 0 || mode == 3) {
		limits.max_input_bytes = input_bytes - (mode == 3);
	}
	if (mode == 1) {
		limits.max_groups_examined = 1;
	}
	if (mode == 2) {
		limits.through_group_id = 2;
	}
	auto flush = domain.Begin();
	flush->BeginStatement();
	if (mode == 3) {
		REQUIRE_THROWS(flush->StageBaseFlush(table, 1, limits));
		flush->Rollback();
		REQUIRE(domain.CaptureSnapshot()->BaseFiles(table, 1, 1).empty());
		return;
	}
	const auto first = flush->StageBaseFlush(table, 1, limits);
	REQUIRE(first.row_groups == (mode == 2 ? 2 : 1));
	REQUIRE(first.next_group_id == (mode == 2 ? 2 : 1));
	REQUIRE(first.through_group_id == (mode == 2 ? 2 : 3));
	REQUIRE(first.has_more == (mode != 2));
	REQUIRE(first.input_bytes == input_bytes * first.row_groups);
	flush->FinishStatement();
	REQUIRE(Commit(*flush).state == CommitState::COMMITTED);
	if (mode == 2) {
		REQUIRE(domain.CaptureSnapshot()->BaseFiles(table, 1, 3).empty());
	} else {
		for (uint32_t after = 1; after < 3; ++after) {
			limits.after_group_id = after;
			flush = domain.Begin();
			flush->BeginStatement();
			const auto next = flush->StageBaseFlush(table, 1, limits);
			REQUIRE(next.row_groups == 1);
			REQUIRE(next.next_group_id == after + 1);
			REQUIRE(next.has_more == (after == 1));
			flush->FinishStatement();
			REQUIRE(Commit(*flush).state == CommitState::COMMITTED);
		}
		REQUIRE(domain.CaptureSnapshot()->BaseFiles(table, 1, 1)[0].object_id !=
		        domain.CaptureSnapshot()->BaseFiles(table, 1, 2)[0].object_id);
	}
	REQUIRE(old->Read(table, 1, 1, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
}

TEST_CASE("Bounded Base flush keeps original cancellation conflict and mutation guards",
          "[rocks_base_flush_selection_guards]") {
	uint32_t mode = 0;
	SECTION("cancel before selection") {
	}
	SECTION("cancel after prepare") {
		mode = 1;
	}
	SECTION("concurrent update rejects old preparation") {
		mode = 2;
	}
	SECTION("private mutation cannot mix with maintenance") {
		mode = 3;
	}
	SECTION("zero selected group limit") {
		mode = 4;
	}
	SECTION("zero examined limit") {
		mode = 5;
	}
	SECTION("workspace cannot fit existing metadata") {
		mode = 6;
	}
	SECTION("rewrite mode is not Base-only flush") {
		mode = 7;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager,
	                     TestCreatePath("base-flush-selection-guards-" + std::to_string(mode)), 1, options);
	const auto table = Seed(domain);
	{
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{1, 10}});
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	std::stop_source stop;
	CompactionOptions limits;
	limits.stop_token = stop.get_token();
	if (mode == 0) {
		stop.request_stop();
	}
	if (mode == 4) {
		limits.max_groups = 0;
	}
	if (mode == 5) {
		limits.max_groups_examined = 0;
	}
	if (mode == 6) {
		limits.max_workspace_bytes = 65536;
	}
	if (mode == 7) {
		limits.mode = CompactionMode::kRewriteRows;
	}
	auto flush = domain.Begin();
	flush->BeginStatement();
	if (mode == 3) {
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{2, 20}});
		flush->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	}
	if (mode == 0 || mode >= 3) {
		REQUIRE_THROWS(flush->StageBaseFlush(table, 1, limits));
	} else {
		REQUIRE(flush->StageBaseFlush(table, 1, limits).row_groups == 1);
		flush->FinishStatement();
		auto prepared = flush->PrepareCommit();
		if (mode == 1) {
			stop.request_stop();
		}
		if (mode == 2) {
			auto change = domain.Begin();
			const auto target = *change->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
			change->BeginStatement();
			DataChunk value;
			value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
			FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(99);
			change->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
			change->FinishStatement();
			REQUIRE(Commit(*change).state == CommitState::COMMITTED);
		}
		REQUIRE(flush->Commit(*prepared).state == CommitState::REJECTED);
	}
	flush->Rollback();
	const auto view = domain.CaptureSnapshot();
	REQUIRE(view->BaseFiles(table, 1, 1).empty());
	REQUIRE_FALSE(view->Lookup(table, 1, EncodePrimaryKey(int64_t(2))));
	REQUIRE(view->Read(table, 1, 1, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == (mode == 2 ? 99 : 10));
}

TEST_CASE("Bounded Base flush selects sealed pending groups and preserves original overlays",
          "[rocks_base_flush_selection]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 2;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("base-flush-selection"), 1,
	                     options);
	const auto table = Seed(domain, true);
	for (int64_t row = 1; row <= 5; ++row) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(), {{row, row * 10}});
		insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	const auto other_table = Seed(domain);
	for (auto scope : {std::make_pair(table, TabletId(2)), std::make_pair(other_table, TabletId(1))}) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{101, 1010}, {102, 1020}});
		insert->Stage(scope.first, scope.second, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	auto old = domain.CaptureSnapshot();
	const auto target = *old->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
	const auto removed = *old->Lookup(table, 1, EncodePrimaryKey(int64_t(2)));
	{
		auto change = domain.Begin();
		change->BeginStatement();
		DataChunk value;
		value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
		FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(99);
		change->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
		DataChunk empty;
		change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&removed, 1});
		change->FinishStatement();
		REQUIRE(Commit(*change).state == CommitState::COMMITTED);
	}
	CompactionOptions limits;
	limits.max_groups = 2;
	auto flush = domain.Begin();
	flush->BeginStatement();
	const auto first = flush->StageBaseFlush(table, 1, limits);
	REQUIRE(first.row_groups == 2);
	REQUIRE(first.files == 1);
	REQUIRE(first.groups_examined == 2);
	REQUIRE(first.next_group_id == 2);
	REQUIRE(first.has_more);
	flush->FinishStatement();
	REQUIRE(Commit(*flush).state == CommitState::COMMITTED);
	auto view = domain.CaptureSnapshot();
	REQUIRE(view->BaseFiles(table, 1, 1)[0].object_id == view->BaseFiles(table, 1, 2)[0].object_id);
	REQUIRE(view->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location == target.location);
	REQUIRE(view->Read(table, 1, 1, 0, 2, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 99);
	REQUIRE(old->Read(table, 1, 1, 0, 2, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
	REQUIRE(view->RowGroup(table, 1, 1).row_count == 2);
	REQUIRE(view->Read(table, 1, 1, 0, 2, BOTH).data.size() == 1);
	REQUIRE(old->Read(table, 1, 1, 0, 2, BOTH).data.size() == 2);
	REQUIRE_FALSE(view->Lookup(table, 1, EncodePrimaryKey(int64_t(2))));
	REQUIRE(view->BaseFiles(table, 2, 1).empty());
	REQUIRE(view->BaseFiles(other_table, 1, 1).empty());
	REQUIRE(view->BaseFiles(table, 1, 3).empty());
	limits.after_group_id = first.next_group_id;
	flush = domain.Begin();
	flush->BeginStatement();
	const auto skipped = flush->StageBaseFlush(table, 1, limits);
	REQUIRE(skipped.row_groups == 0);
	REQUIRE(skipped.groups_examined == 1);
	REQUIRE(skipped.next_group_id == 3);
	REQUIRE_FALSE(skipped.has_more);
	flush->FinishStatement();
	REQUIRE_FALSE(flush->HasWrites());
	flush->FinishRead();
	limits.after_group_id = 0;
	flush = domain.Begin();
	flush->BeginStatement();
	const auto forced = flush->StageBaseFlush(table, 1, limits, true);
	REQUIRE(forced.row_groups == 1);
	flush->FinishStatement();
	REQUIRE(Commit(*flush).state == CommitState::COMMITTED);
	REQUIRE(domain.CaptureSnapshot()->RowGroup(table, 1, 3).sealed);
	{
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{6, 60}});
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		const auto location = domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(6)))->location;
		REQUIRE(location.row_group_id == 4);
		REQUIRE(location.ordinal == 0);
	}
	flush = domain.Begin();
	flush->BeginStatement();
	limits.after_group_id = UINT32_MAX;
	const auto empty = flush->StageBaseFlush(table, 2, limits, true);
	REQUIRE(empty.row_groups == 0);
	REQUIRE_FALSE(empty.has_more);
	flush->FinishStatement();
	flush->FinishRead();
}

TEST_CASE("Production small INSERT publishes pending pages without creating immutable Base files",
          "[rocks_pending_insert]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("production-pending-insert");
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
		auto old = domain.CaptureSnapshot();
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(), {{1, 10}, {2, std::nullopt}});
		insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		data.Reset();
		insert->FinishStatement();
		REQUIRE(insert->BaseFiles(table, 1, 1).empty());
		REQUIRE(insert->Read(table, 1, 1, 0, 2, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		REQUIRE(domain.CaptureSnapshot()->BaseFiles(table, 1, 1).empty());
		REQUIRE_FALSE(old->Lookup(table, 1, EncodePrimaryKey(int64_t(1))));
	}
	{
		StorageDomain reopened(fs, manager, root, 1);
		auto snapshot = reopened.CaptureSnapshot();
		REQUIRE(snapshot->BaseFiles(table, 1, 1).empty());
		REQUIRE(snapshot->Lookup(table, 1, EncodePrimaryKey(int64_t(2)))->location.ordinal == 1);
		REQUIRE(snapshot->Read(table, 1, 1, 0, 2, BOTH).data.GetValue(1, 1).IsNull());
		auto flush = reopened.Begin();
		flush->BeginStatement();
		REQUIRE(flush->StageBaseFlush(table, 1, 1).row_groups == 1);
		flush->FinishStatement();
		REQUIRE(Commit(*flush).state == CommitState::COMMITTED);
		REQUIRE(reopened.CaptureSnapshot()->BaseFiles(table, 1, 1).size() == 1);
		REQUIRE(snapshot->Read(table, 1, 1, 0, 2, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
	}
}

TEST_CASE("Production INSERT routing uses statement tablet bytes and publishes whole RG Base files",
          "[rocks_pending_insert_routing]") {
	uint32_t mode = 0;
	SECTION("large statement includes old pending Base and preserves Delta and old snapshot") {
	}
	SECTION("the same total split across tablets stays pending") {
		mode = 1;
	}
	SECTION("the same total split across statements stays pending") {
		mode = 2;
	}
	SECTION("large statement file failure publishes nothing") {
		mode = 3;
	}
	SECTION("new table and large INSERT publish atomically in one transaction") {
		mode = 4;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("pending-insert-route-" + std::to_string(mode));
	StorageOptions options;
	options.rowgroup_max_rows = 65536;
	options.rowgroup_max_bytes = 64ULL << 20;
	if (mode == 3) {
		options.base_storage.l0_target_bytes = 128;
		options.base_storage.l0_max_bytes = 256;
	}
	StorageDomain domain(fs, manager, root, 1, options);
	auto create = domain.Begin();
	create->BeginStatement();
	const auto table = create->CreateTable(
	    {{{1, LogicalType::BIGINT, false}, {2, LogicalType::VARCHAR, true}, {3, LogicalType::VARCHAR, true}},
	     1,
	     {1, 2}});
	create->FinishStatement();
	if (mode != 4) {
		REQUIRE(Commit(*create).state == CommitState::COMMITTED);
	}
	const std::array<uint32_t, 3> columns {1, 2, 3};
	if (mode != 4) {
		auto seed = domain.Begin();
		seed->BeginStatement();
		DataChunk data;
		data.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR, LogicalType::VARCHAR},
		                1);
		FlatVector::Writer<int64_t>(data.data[0], 1).WriteValue(1);
		FlatVector::Writer<string_t>(data.data[1], 1).WriteValue(string_t("old"));
		FlatVector::Writer<string_t>(data.data[2], 1).WriteNull();
		seed->Stage(table, 1, MutationKind::INSERT, data, columns);
		seed->FinishStatement();
		REQUIRE(Commit(*seed).state == CommitState::COMMITTED);
		auto update = domain.Begin();
		const auto target = *update->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
		update->BeginStatement();
		DataChunk value;
		value.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR}, 1);
		FlatVector::Writer<string_t>(value.data[0], 1).WriteValue(string_t("changed"));
		update->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
		update->FinishStatement();
		REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	}
	auto before = domain.CaptureSnapshot();
	const auto old_target =
	    mode == 4 ? std::optional<RowTarget>() : before->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
	auto insert = mode == 4 ? std::move(create) : domain.Begin();
	insert->BeginStatement();
	const string text(16384, 'x');
	for (idx_t batch = 0; batch < 17; ++batch) {
		DataChunk input;
		input.Initialize(manager.GetBufferAllocator(),
		                 {LogicalType::BIGINT, LogicalType::VARCHAR, LogicalType::VARCHAR}, 250);
		{
			auto keys = FlatVector::Writer<int64_t>(input.data[0], 250);
			auto first = FlatVector::Writer<string_t>(input.data[1], 250);
			auto second = FlatVector::Writer<string_t>(input.data[2], 250);
			for (idx_t row = 0; row < 250; ++row) {
				keys.WriteValue(int64_t(2 + batch * 250 + row));
				first.WriteValue(string_t(text));
				second.WriteValue(string_t(text));
			}
		}
		insert->Stage(table, mode == 1 && batch >= 9 ? 2 : 1, MutationKind::INSERT, input, columns);
		if (mode == 2 && batch == 15) {
			insert->FinishStatement();
			REQUIRE(insert->BaseFiles(table, 1, 1).empty());
			insert->BeginStatement();
		}
	}
	if (mode == 3) {
		REQUIRE_THROWS(insert->FinishStatement());
		insert->Rollback();
		REQUIRE_FALSE(domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(2))));
		REQUIRE(before->Read(table, 1, 1, 0, 1, columns).data.GetValue(1, 0).ToString() == "changed");
		bool empty = true;
		if (fs.DirectoryExists(fs.JoinPath(root, "base"))) {
			REQUIRE(fs.ListFiles(fs.JoinPath(root, "base"), [&](const string &, bool) { empty = false; }));
		}
		REQUIRE(empty);
		return;
	}
	insert->FinishStatement();
	if (mode == 1 || mode == 2) {
		for (RowGroupId group = 1; group <= (mode == 2 ? 3 : 2); ++group) {
			REQUIRE(insert->BaseFiles(table, 1, group).empty());
		}
		REQUIRE(insert->BaseFiles(table, 1, 2).empty());
		insert->Rollback();
		return;
	}
	const auto file = insert->BaseFiles(table, 1, 1).at(0);
	for (RowGroupId group = 1; group <= 3; ++group) {
		REQUIRE(insert->RowGroup(table, 1, group).sealed);
		REQUIRE(insert->BaseFiles(table, 1, group).at(0).object_id == file.object_id);
	}
	if (old_target) {
		REQUIRE(insert->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location == old_target->location);
	}
	insert->BeginStatement();
	DataChunk tail;
	tail.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR, LogicalType::VARCHAR}, 1);
	FlatVector::Writer<int64_t>(tail.data[0], 1).WriteValue(99999);
	FlatVector::Writer<string_t>(tail.data[1], 1).WriteValue(string_t("tail"));
	FlatVector::Writer<string_t>(tail.data[2], 1).WriteNull();
	insert->Stage(table, 1, MutationKind::INSERT, tail, columns);
	insert->FinishStatement();
	REQUIRE(insert->BaseFiles(table, 1, 4).empty());
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto current = domain.CaptureSnapshot();
	if (mode == 4) {
		REQUIRE(before->Tables().empty());
		REQUIRE(current->Read(table, 1, 1, 0, 1, columns).data.GetValue(1, 0).ToString() == text);
	} else {
		REQUIRE(current->Read(table, 1, 1, 0, 1, columns).data.GetValue(1, 0).ToString() == "changed");
		REQUIRE(before->Read(table, 1, 1, 0, 1, columns).data.GetValue(1, 0).ToString() == "changed");
		REQUIRE_FALSE(before->Lookup(table, 1, EncodePrimaryKey(int64_t(2))));
	}
	REQUIRE(current->Read(table, 1, 3, 0, 1, columns).data.GetValue(1, 0).ToString() == text);
	REQUIRE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(99999)))->location.row_group_id == 4);
}

TEST_CASE("Production direct INSERT streams beyond pending capacity and rolls back a late failed batch",
          "[rocks_pending_insert_stream]") {
	uint32_t mode = 0;
	SECTION("medium batches make bounded progress beyond the aggregate pending quota") {
	}
	SECTION("one large original batch writes its complete RG without pending copies") {
		mode = 1;
	}
	SECTION("late duplicate after private file generation publishes no prefix") {
		mode = 2;
	}
	SECTION("pressure keeps the prior finished statement visible until publication") {
		mode = 3;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("pending-insert-stream-" + std::to_string(mode));
	StorageOptions options;
	options.rowgroup_max_rows = 65536;
	options.rowgroup_max_bytes = 64ULL << 20;
	StorageDomain domain(fs, manager, root, 1, options);
	StorageTableDefinition definition;
	definition.primary_key_column = 1;
	definition.tablets = {1};
	definition.columns.push_back({1, LogicalType::BIGINT, false});
	const idx_t values = mode == 1 ? 66 : 8;
	vector<LogicalType> types {LogicalType::BIGINT};
	vector<uint32_t> columns {1};
	for (idx_t column = 0; column < values; ++column) {
		definition.columns.push_back({uint32_t(column + 2), LogicalType::VARCHAR, true});
		types.push_back(LogicalType::VARCHAR);
		columns.push_back(uint32_t(column + 2));
	}
	auto create = domain.Begin();
	create->BeginStatement();
	const auto table = create->CreateTable(definition);
	create->FinishStatement();
	REQUIRE(Commit(*create).state == CommitState::COMMITTED);
	auto fill = [&](DataChunk &input, idx_t count, int64_t first, const string &text) {
		input.Initialize(manager.GetBufferAllocator(), types, count);
		{
			auto keys = FlatVector::Writer<int64_t>(input.data[0], count);
			for (idx_t row = 0; row < count; ++row) {
				keys.WriteValue(first + int64_t(row));
			}
		}
		for (idx_t column = 1; column < types.size(); ++column) {
			auto data = FlatVector::Writer<string_t>(input.data[column], count);
			for (idx_t row = 0; row < count; ++row) {
				data.WriteValue(string_t(text));
			}
		}
	};
	unique_ptr<StorageTransaction> insert;
	{
		auto seed = domain.Begin();
		seed->BeginStatement();
		DataChunk input;
		fill(input, 1, 1, "old");
		seed->Stage(table, 1, MutationKind::INSERT, input, columns);
		seed->FinishStatement();
		if (mode == 3) {
			insert = std::move(seed);
		} else {
			REQUIRE(Commit(*seed).state == CommitState::COMMITTED);
		}
	}
	auto before = domain.CaptureSnapshot();
	if (!insert) {
		insert = domain.Begin();
	}
	const auto old = *insert->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
	insert->BeginStatement();
	const string text(4000, 'x');
	const idx_t batches = mode == 1 ? 1 : 9;
	for (idx_t batch = 0; batch < batches; ++batch) {
		DataChunk input;
		fill(input, 1024, mode == 2 && batch == 8 ? 2 : int64_t(2 + batch * 1024), text);
		if (mode == 2 && batch == 8) {
			REQUIRE_THROWS(insert->Stage(table, 1, MutationKind::INSERT, input, columns));
			bool generated = false;
			REQUIRE(fs.ListFiles(fs.JoinPath(root, "base"), [&](const string &, bool) { generated = true; }));
			REQUIRE(generated);
			insert->Rollback();
			REQUIRE_FALSE(domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(2))));
			bool empty = true;
			if (fs.DirectoryExists(fs.JoinPath(root, "base"))) {
				REQUIRE(fs.ListFiles(fs.JoinPath(root, "base"), [&](const string &, bool) { empty = false; }));
			}
			REQUIRE(empty);
			return;
		}
		insert->Stage(table, 1, MutationKind::INSERT, input, columns);
	}
	if (mode == 3) {
		REQUIRE(insert->Read(table, 1, 1, 0, 1, VALUE_ONLY).data.GetValue(0, 0).ToString() == "old");
	}
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto current = domain.CaptureSnapshot();
	const auto first = *current->Lookup(table, 1, EncodePrimaryKey(int64_t(2)));
	REQUIRE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location == old.location);
	REQUIRE(current->Read(table, 1, first.location.row_group_id, first.location.ordinal, 1, VALUE_ONLY)
	            .data.GetValue(0, 0)
	            .ToString() == text);
	REQUIRE_FALSE(before->Lookup(table, 1, EncodePrimaryKey(int64_t(2))));
	if (mode == 1) {
		REQUIRE(first.location.row_group_id != old.location.row_group_id);
		REQUIRE(current->RowGroup(table, 1, first.location.row_group_id).row_count == 1024);
		REQUIRE(current->BaseFiles(table, 1, first.location.row_group_id).at(0).file_size < (128ULL << 20));
	} else {
		const auto file = current->BaseFiles(table, 1, 1).at(0);
		for (RowGroupId group = 1; group <= 4; ++group) {
			REQUIRE(current->BaseFiles(table, 1, group).at(0).object_id == file.object_id);
		}
		REQUIRE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(9217)))->location.row_group_id == 5);
	}
}

TEST_CASE("Private pending Base sources feed original overlays and publish with PK in one atomic batch",
          "[rocks_pending_private_source]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	uint32_t failure = 0;
	SECTION("owned source commits with the original native publication") {
	}
	SECTION("missing private owner is rejected before publication") {
		failure = 1;
	}
	SECTION("private page length mismatch is rejected before publication") {
		failure = 2;
	}
	SECTION("private payload framing obeys its independent prepared quota") {
		failure = 3;
	}
	const auto root = TestCreatePath("private-pending-source-" + std::to_string(failure));
	TableId table;
	{
		StorageDomain storage(fs, manager, root, 1);
		table = Seed(storage);
	}
	{
		auto domain = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		TransactionCore transaction(domain);
		transaction.statement = true;
		transaction.statement_ordinal = 1;
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{1, 10}, {2, std::nullopt}});
		StageData(transaction, table, 1, MutationKind::INSERT, input, BOTH, {});
		auto &entry = transaction.pending.bases.at({table, 1, 1}).front();
		PendingBaseRef source {1, table, domain->Allocate(false), transaction.Table(table, true).schema_version};
		vector<string> encoded;
		for (idx_t column = 0; column < 2; ++column) {
			auto page = EncodeColumnPage(input.data[column], 0, 2, manager.GetBufferAllocator(), 65536, false);
			encoded.emplace_back(64 + page.decoded_length, '\0');
			WriteOriginalColumnPage({encoded.back().data(), encoded.back().size()}, 1, uint32_t(column), 0, page);
			source.pages.push_back({uint32_t(column + 1), uint32_t(column), 0, encoded.back().size()});
		}
		const std::array<std::string_view, 2> views {encoded[0], encoded[1]};
		entry.pending_data = make_shared_ptr<const PendingBaseData>(manager, views, 65536);
		entry.pending = std::move(source);
		entry.reference = {};
		entry.prepared.reset();
		transaction.private_base_bytes = 0;
		const auto object = entry.Object();
		encoded.clear();
		input.Reset();
		transaction.finished.Merge(transaction.pending);
		transaction.statement = false;
		const auto info = transaction.Table(table);
		const auto group = transaction.RowGroup(table, 1, 1);
		StorageReadBatch read;
		Reservation workspace(manager, 4ULL << 20);
		ScanReadMetrics scan;
		ReadData(*transaction.snapshot, &transaction.finished, info, 1, group, 0, 2, BOTH, true, read, workspace, false,
		         std::nullopt, {}, false, false, nullptr, &scan);
		REQUIRE(scan.base_gets == 0);
		REQUIRE(scan.base_bytes == 0);
		REQUIRE(scan.base_pages_decoded == 2);
		REQUIRE(scan.base_page_cells_reused == 4);
		REQUIRE(read.metrics.base_payload_bytes == 0);
		const std::array<uint32_t, 2> reordered {2, 1};
		const std::array<uint32_t, 1> selected {1};
		StorageReadBatch selection;
		Reservation selected_workspace(manager, 4ULL << 20);
		ReadData(*transaction.snapshot, &transaction.finished, info, 1, group, 0, 2, reordered, false, selection,
		         selected_workspace, false, std::span<const uint32_t>(selected));
		REQUIRE(selection.data.size() == 1);
		REQUIRE(selection.data.GetValue(0, 0).IsNull());
		REQUIRE(selection.data.GetValue(1, 0).GetValue<int64_t>() == 2);
		REQUIRE(read.data.GetValue(1, 0).GetValue<int64_t>() == 10);
		REQUIRE(read.data.GetValue(1, 1).IsNull());
		REQUIRE(read.targets[0].location.ordinal == 0);
		REQUIRE(
		    LookupPrimary(*transaction.snapshot, &transaction.finished, nullptr, table, 1, EncodePrimaryKey(int64_t(1)))
		        ->location.ordinal == 0);
		REQUIRE_FALSE(domain->Get({}, PendingBaseKey(1, table, 1, 1, object, 1)));
		const auto first = *LookupPrimary(*transaction.snapshot, &transaction.finished, nullptr, table, 1,
		                                  EncodePrimaryKey(int64_t(1)));
		const auto second = *LookupPrimary(*transaction.snapshot, &transaction.finished, nullptr, table, 1,
		                                   EncodePrimaryKey(int64_t(2)));
		transaction.statement = true;
		transaction.statement_ordinal = 2;
		DataChunk update;
		update.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT}, 1);
		FlatVector::Writer<int64_t>(update.data[0], 1).WriteValue(99);
		StageData(transaction, table, 1, MutationKind::UPDATE, update, VALUE_ONLY, {&first, 1});
		transaction.finished.Merge(transaction.pending);
		transaction.statement_ordinal = 3;
		DataChunk empty;
		StageData(transaction, table, 1, MutationKind::DELETE, empty, {}, {&second, 1});
		transaction.finished.Merge(transaction.pending);
		transaction.statement = false;
		StorageReadBatch changed;
		Reservation changed_workspace(manager, 4ULL << 20);
		ReadData(*transaction.snapshot, &transaction.finished, info, 1, transaction.RowGroup(table, 1, 1), 0, 2, BOTH,
		         true, changed, changed_workspace);
		REQUIRE(changed.data.size() == 1);
		REQUIRE(changed.data.GetValue(1, 0).GetValue<int64_t>() == 99);
		REQUIRE(changed.targets[0].location.ordinal == 0);
		REQUIRE(read.data.GetValue(1, 0).GetValue<int64_t>() == 10);
		const auto stamps = PublicationStampCount(transaction);
		const auto growth_slots = transaction.finished.tablet_heads.size();
		Reservation buffer(manager, 0),
		    metadata(manager, stamps * sizeof(PreparedWriteBatch::Stamp) * 2 + 128 +
		                          growth_slots * sizeof(PreparedWriteBatch::PendingGrowth) * 2);
		PreparedWriteBatch batch(buffer, metadata, stamps, transaction.BatchLimit(), failure == 3 ? 1 : 65536,
		                         growth_slots);
		if (failure) {
			auto &source = transaction.finished.bases.at({table, 1, 1}).front();
			if (failure == 1) {
				source.pending_data.reset();
			} else if (failure == 2) {
				++source.pending->pages[1].bytes;
			}
			const auto attempts = domain->write_attempts;
			REQUIRE_THROWS(BuildPreparedBatch(transaction, batch));
			REQUIRE_THROWS(domain->Write(batch));
			REQUIRE(domain->write_attempts == attempts);
			REQUIRE_FALSE(domain->recovery);
			REQUIRE_FALSE(domain->Get({}, PendingBaseKey(1, table, 1, 1, object, 1)));
			transaction.finished = {};
			REQUIRE(read.data.GetValue(1, 0).GetValue<int64_t>() == 10);
			REQUIRE(selection.data.GetValue(1, 0).GetValue<int64_t>() == 2);
			return;
		}
		BuildPreparedBatch(transaction, batch);
		REQUIRE(batch.PayloadBytes() > 128);
		const auto version = transaction.snapshot->descriptor.commit_version + 1;
		auto descriptor = transaction.snapshot->descriptor;
		descriptor.commit_version = version;
		++descriptor.manifest_version;
		REQUIRE_THROWS(batch.PublishVersions(descriptor, domain->env->NowMicros() / 1000));
		const auto current_bytes = DecodePendingBytes(domain->GetRequired({}, PendingBytesKey(1)));
		REQUIRE(current_bytes >= batch.PendingBytesRemoved());
		const auto next_bytes = current_bytes - batch.PendingBytesRemoved() + batch.PendingBytesAdded();
		REQUIRE(
		    domain
		        ->Write(batch, [&] { batch.PublishVersions(descriptor, domain->env->NowMicros() / 1000, next_bytes); })
		        .ok());
		SnapshotCore committed(domain);
		const auto entries = committed.Bases({table, 1, 1});
		REQUIRE(DecodePendingBytes(domain->GetRequired(committed.Reads(), PendingBytesKey(1))) ==
		        PendingBytes(entries));
		REQUIRE(entries.size() == 1);
		REQUIRE(entries[0].pending);
		REQUIRE_FALSE(entries[0].pending_data);
		REQUIRE_FALSE(entries[0].prepared);
		REQUIRE_FALSE(entries[0].pin);
		REQUIRE_FALSE(domain->Get({}, BaseReferenceKey(1, object)));
		transaction.finished = {};
		REQUIRE(read.data.GetValue(1, 0).GetValue<int64_t>() == 10);
		REQUIRE_FALSE(transaction.snapshot->domain->Get(transaction.snapshot->Reads(),
		                                                PendingBaseKey(1, table, 1, 1, object, 1)));
	}
	{
		StorageDomain reopened(fs, manager, root, 1);
		auto snapshot = reopened.CaptureSnapshot();
		REQUIRE(snapshot->BaseFiles(table, 1, 1).empty());
		auto rows = snapshot->Read(table, 1, 1, 0, 2, BOTH);
		REQUIRE(rows.data.size() == 1);
		REQUIRE(rows.data.GetValue(1, 0).GetValue<int64_t>() == 99);
		REQUIRE_FALSE(snapshot->Lookup(table, 1, EncodePrimaryKey(int64_t(2))));
		REQUIRE(snapshot->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location.ordinal == 0);
	}
}

TEST_CASE("Pending Base sources feed original reads mutations maintenance and snapshot retirement",
          "[rocks_pending_source]") {
	using namespace domain_detail;
	bool rewrite = false, drop = false, flush = false;
	bool conflict = false, tight_page = false, split_pages = false;
	uint32_t damage = 0;
	SECTION("column fold retains original row locations") {
	}
	SECTION("row rewrite retires pending data with old snapshots") {
		rewrite = true;
	}
	SECTION("DROP preserves the old pending snapshot") {
		drop = true;
	}
	SECTION("Base flush preserves RG positions Delta and bitmap") {
		flush = true;
	}
	SECTION("Base flush aggregates multiple committed page sets in the same RG") {
		flush = true;
		split_pages = true;
	}
	SECTION("Base flush rejects a concurrent update through the original fence") {
		flush = true;
		conflict = true;
	}
	SECTION("pending page headers count inside the original page limit") {
		tight_page = true;
	}
	SECTION("a missing pending page fails closed") {
		damage = 1;
	}
	SECTION("a truncated pending page fails closed") {
		damage = 2;
	}
	SECTION("a wrong pending page identity fails closed") {
		damage = 3;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath(damage        ? "pending-source-damaged-" + std::to_string(damage)
	                                 : conflict    ? "pending-source-flush-conflict"
	                                 : split_pages ? "pending-source-flush-split"
	                                 : tight_page  ? "pending-source-page-cap"
	                                 : flush       ? "pending-source-flush"
	                                 : drop        ? "pending-source-drop"
	                                 : rewrite     ? "pending-source-rewrite"
	                                               : "pending-source-fold");
	TableId table;
	{
		StorageOptions options;
		if (tight_page) {
			options.base.max_page_bytes = 81;
		}
		StorageDomain domain(fs, manager, root, 1, options);
		table = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(),
		     split_pages ? std::initializer_list<std::pair<int64_t, std::optional<int64_t>>> {{1, 10}}
		                 : std::initializer_list<std::pair<int64_t, std::optional<int64_t>>> {{1, 10}, {2, 20}});
		insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		if (split_pages) {
			DataChunk second;
			Rows(second, manager.GetBufferAllocator(), {{2, 20}});
			insert->Stage(table, 1, MutationKind::INSERT, second, BOTH);
		}
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	const std::array<RowGroupId, 1> selected_groups {1};
	const auto installed = InstallTestPendingSources(fs, manager, root, table, 1, selected_groups, damage);
	const auto &pending_objects = installed.at(1);
	{
		StorageDomain domain(fs, manager, root, 1);
		auto old = domain.CaptureSnapshot();
		REQUIRE(old->BaseFiles(table, 1, 1).empty());
		if (damage) {
			const std::array<uint32_t, 1> primary {1};
			auto valid = old->Read(table, 1, 1, 0, 2, primary);
			REQUIRE(valid.data.GetValue(0, 1).GetValue<int64_t>() == 2);
			REQUIRE_THROWS(old->Read(table, 1, 1, 0, 2, BOTH));
			REQUIRE(valid.data.GetValue(0, 1).GetValue<int64_t>() == 2);
			return;
		}
		REQUIRE(old->Read(table, 1, 1, 0, 2, BOTH).data.GetValue(1, 1).GetValue<int64_t>() == 20);
		if (tight_page) {
			return;
		}
		Vector probes(LogicalType::BIGINT);
		{
			auto writer = FlatVector::Writer<int64_t>(probes, 3);
			for (auto value : {2, 1, 2}) {
				writer.WriteValue(value);
			}
		}
		{
			auto found = old->LookupColumns(table, 1, probes, VALUE_ONLY);
			REQUIRE(found.positions == vector<idx_t> {0, 1, 2});
			REQUIRE(found.batch.GetValue(1, 0).GetValue<int64_t>() == 20);
			REQUIRE(found.batch.GetValue(1, 1).GetValue<int64_t>() == 10);
			REQUIRE(found.batch.GetValue(1, 2).GetValue<int64_t>() == 20);
		}
		{
			ScanReadPlan plan;
			plan.output_columns = {2};
			plan.early_columns = {1};
			plan.batch_rows = 1;
			auto cursor = old->OpenColumnScan(table, 1, plan);
			auto candidates = cursor->NextCandidates();
			REQUIRE(candidates);
			const std::array<uint32_t, 1> selected {0};
			auto data = cursor->ReadSelected(candidates->token, selected);
			REQUIRE(data.data.GetValue(0, 0).GetValue<int64_t>() == 10);
		}
		auto update = domain.Begin();
		const auto first = *update->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
		const auto second = *update->Lookup(table, 1, EncodePrimaryKey(int64_t(2)));
		update->BeginStatement();
		DataChunk values;
		values.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
		FlatVector::Writer<int64_t>(values.data[0], 1).WriteValue(99);
		update->Stage(table, 1, MutationKind::UPDATE, values, VALUE_ONLY, {&first, 1});
		update->FinishStatement();
		if (rewrite || drop || flush) {
			update->BeginStatement();
			DataChunk empty;
			update->Stage(table, 1, MutationKind::DELETE, empty, {}, {&second, 1});
			update->FinishStatement();
		}
		REQUIRE(Commit(*update).state == CommitState::COMMITTED);
		REQUIRE(domain.CaptureSnapshot()->Read(table, 1, 1, 0, 2, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 99);
		if (flush) {
			std::array<CompactionOptions, 4> rejected;
			rejected[0].max_input_bytes = 1;
			rejected[1].max_output_bytes = 64;
			rejected[2].max_workspace_bytes = 65536;
			std::stop_source cancelled;
			cancelled.request_stop();
			rejected[3].stop_token = cancelled.get_token();
			for (const auto &limits : rejected) {
				auto failed = domain.Begin();
				failed->BeginStatement();
				REQUIRE_THROWS(failed->StageBaseFlush(table, 1, 1, limits));
				failed->Rollback();
				REQUIRE(domain.CaptureSnapshot()->BaseFiles(table, 1, 1).empty());
			}
		}
		auto maintenance = domain.Begin();
		maintenance->BeginStatement();
		if (drop) {
			maintenance->DropTable(table);
		} else if (flush) {
			const auto stats = maintenance->StageBaseFlush(table, 1, 1);
			REQUIRE(stats.pending_sources == (split_pages ? 2 : 1));
			REQUIRE(stats.rows == 2);
		} else {
			const auto stats = maintenance->StageCompaction(
			    table, 1, 1, CompactionOptions {rewrite ? CompactionMode::kRewriteRows : CompactionMode::kAutomatic});
			REQUIRE(stats.column_folds == (rewrite ? 0 : 1));
			REQUIRE(stats.row_rewrites == (rewrite ? 1 : 0));
		}
		maintenance->FinishStatement();
		if (flush) {
			REQUIRE(maintenance->Read(table, 1, 1, 0, 2, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 99);
			REQUIRE(maintenance->Read(table, 1, 1, 0, 2, BOTH).data.size() == 1);
			const auto file = maintenance->BaseFiles(table, 1, 1).at(0);
			BaseSegmentReader raw(fs, manager, root, file, {1, 2},
			                      {{1, LogicalType::BIGINT}, {2, LogicalType::BIGINT}});
			DataChunk original_values;
			raw.ReadRange(0, 2, original_values);
			REQUIRE(original_values.GetValue(1, 0).GetValue<int64_t>() == 10);
			REQUIRE(original_values.GetValue(1, 1).GetValue<int64_t>() == 20);
			StorageSnapshot view(*maintenance);
			StatsOptions stats_options;
			stats_options.collect_delta_layout = true;
			stats_options.collect_visible_rows = true;
			const auto stats = view.GetStats(table, 1, stats_options);
			REQUIRE(stats.delta_layout);
			REQUIRE(stats.delta_layout->chunks.size() == 1);
			REQUIRE(stats.visible_row_count == 1);
		}
		if (conflict) {
			const auto unpublished = maintenance->BaseFiles(table, 1, 1).at(0);
			auto prepared = maintenance->PrepareCommit();
			auto changed = domain.Begin();
			changed->BeginStatement();
			FlatVector::Writer<int64_t>(values.data[0], 1).WriteValue(777);
			changed->Stage(table, 1, MutationKind::UPDATE, values, VALUE_ONLY, {&first, 1});
			changed->FinishStatement();
			REQUIRE(Commit(*changed).state == CommitState::COMMITTED);
			REQUIRE(maintenance->Commit(*prepared).state == CommitState::REJECTED);
			maintenance->Rollback();
			REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, unpublished.relative_locator)));
			REQUIRE(domain.CaptureSnapshot()->BaseFiles(table, 1, 1).empty());
			REQUIRE(domain.CaptureSnapshot()->Read(table, 1, 1, 0, 2, BOTH).data.GetValue(1, 0).GetValue<int64_t>() ==
			        777);
			return;
		}
		REQUIRE(Commit(*maintenance).state == CommitState::COMMITTED);
		REQUIRE(old->Read(table, 1, 1, 0, 2, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
		if (!drop) {
			auto current = domain.CaptureSnapshot();
			const auto group = current->RowGroups(table, 1)[0];
			REQUIRE(current->Read(table, 1, group, 0, rewrite ? 1 : 2, BOTH).data.GetValue(1, 0).GetValue<int64_t>() ==
			        99);
			if (flush) {
				REQUIRE(group == 1);
				REQUIRE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location == first.location);
				REQUIRE(current->RowGroup(table, 1, 1).sealed);
				REQUIRE(current->TabletHead(table, 1).active_group_id == 0);
				auto repeated = domain.Begin();
				repeated->BeginStatement();
				REQUIRE(repeated->StageBaseFlush(table, 1, 1).pending_sources == 0);
				repeated->FinishStatement();
				REQUIRE_FALSE(repeated->HasWrites());
				repeated->Rollback();
			}
		}
	}
	if (flush) {
		DomainCore core(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		for (auto id : pending_objects) {
			REQUIRE_FALSE(core.Get(migration::ForegroundReadOptions(), PendingBaseKey(1, table, 1, 1, id, 1)));
			REQUIRE_FALSE(core.Get(migration::ForegroundReadOptions(), PendingBaseKey(1, table, 1, 1, id, 2)));
		}
	}
}

TEST_CASE("Pure Base relocation packs selected RGs without absorbing Delta or bitmap", "[rocks_base_relocation]") {
	using namespace domain_detail;
	uint32_t mode = 0;
	SECTION("selected RGs share one new file and leave a sibling live in the old file") {
	}
	SECTION("L1 target closes files only between complete RGs") {
		mode = 1;
	}
	SECTION("a stale source rejects every new reference") {
		mode = 2;
	}
	SECTION("cancellation after prepare removes all private output") {
		mode = 3;
	}
	SECTION("L1 hard limit closes files between RGs") {
		mode = 4;
	}
	const bool rejected = mode == 2 || mode == 3;
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("base-relocation-" + std::to_string(mode));
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	if (mode == 1) {
		options.base_storage.l0_target_bytes = 400;
		options.base_storage.l0_max_bytes = 1000;
		options.base_storage.l1_target_bytes = 400;
		options.base_storage.l1_max_bytes = 1000;
	}
	if (mode == 4) {
		options.base_storage.l0_target_bytes = 600;
		options.base_storage.l0_max_bytes = 800;
		options.base_storage.l1_target_bytes = 600;
		options.base_storage.l1_max_bytes = 800;
	}
	TableId table;
	BaseFileRef shared, other, output;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		table = Seed(domain);
		for (int64_t key = 1; key <= 3; ++key) {
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk data;
			Rows(data, manager.GetBufferAllocator(), {{key, key * 10}});
			insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		const std::array<RowGroupId, 2> first_two {1, 2};
		{
			auto flush = domain.Begin();
			flush->BeginStatement();
			CompactionOptions limits;
			limits.max_groups = 2;
			flush->StageBaseFlush(table, 1, first_two, limits);
			flush->FinishStatement();
			REQUIRE(Commit(*flush).state == CommitState::COMMITTED);
		}
		{
			auto flush = domain.Begin();
			flush->BeginStatement();
			flush->StageBaseFlush(table, 1, RowGroupId(3));
			flush->FinishStatement();
			REQUIRE(Commit(*flush).state == CommitState::COMMITTED);
		}
		shared = domain.CaptureSnapshot()->BaseFiles(table, 1, 1).at(0);
		other = domain.CaptureSnapshot()->BaseFiles(table, 1, 3).at(0);
		{
			auto change = domain.Begin();
			const auto first = *change->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
			const auto third = *change->Lookup(table, 1, EncodePrimaryKey(int64_t(3)));
			change->BeginStatement();
			DataChunk value;
			value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
			FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(99);
			change->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&first, 1});
			DataChunk empty;
			change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&third, 1});
			change->FinishStatement();
			REQUIRE(Commit(*change).state == CommitState::COMMITTED);
		}
		auto old = domain.CaptureSnapshot();
		auto head = EncodeTabletMetadata(old->TabletHead(table, 1));
		const auto location = old->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location;
		const auto baseline = manager.GetUsedMemory();
		{
			auto relocation = domain.Begin();
			relocation->BeginStatement();
			CompactionOptions limits;
			limits.max_groups = 2;
			std::stop_source stop;
			limits.stop_token = stop.get_token();
			const std::array<RowGroupId, 2> selected {1, 3};
			const auto stats = relocation->StageBaseRelocation(table, 1, selected, limits);
			REQUIRE(stats.row_groups == 2);
			REQUIRE(stats.rows == 2);
			REQUIRE(stats.pending_sources == 0);
			REQUIRE(stats.files == (mode == 1 || mode == 4 ? 2 : 1));
			relocation->FinishStatement();
			output = relocation->BaseFiles(table, 1, 1).back();
			auto prepared = relocation->PrepareCommit();
			if (mode == 2) {
				auto newer = domain.Begin();
				newer->BeginStatement();
				DataChunk value;
				value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
				FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(100);
				const auto first = *newer->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
				newer->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&first, 1});
				newer->FinishStatement();
				REQUIRE(Commit(*newer).state == CommitState::COMMITTED);
				head = EncodeTabletMetadata(domain.CaptureSnapshot()->TabletHead(table, 1));
			}
			if (mode == 3) {
				stop.request_stop();
			}
			REQUIRE(relocation->Commit(*prepared).state == (rejected ? CommitState::REJECTED : CommitState::COMMITTED));
			if (rejected) {
				relocation->Rollback();
			}
		}
		REQUIRE(manager.GetUsedMemory() == baseline);
		auto current = domain.CaptureSnapshot();
		REQUIRE(EncodeTabletMetadata(current->TabletHead(table, 1)) == head);
		REQUIRE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location == location);
		REQUIRE(current->GetPendingBaseBytes() == 0);
		for (RowGroupId id : {1, 3}) {
			REQUIRE(EncodeRowGroup(current->RowGroup(table, 1, id)) == EncodeRowGroup(old->RowGroup(table, 1, id)));
		}
		REQUIRE(current->Read(table, 1, 1, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() ==
		        (mode == 2 ? 100 : 99));
		REQUIRE(current->Read(table, 1, 3, 0, 1, BOTH).data.size() == 0);
		REQUIRE(old->Read(table, 1, 1, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 99);
		REQUIRE(current->BaseFiles(table, 1, 2).at(0) == old->BaseFiles(table, 1, 2).at(0));
		if (rejected) {
			REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, output.relative_locator)));
			REQUIRE(current->BaseFiles(table, 1, 1).at(0) == shared);
			return;
		}
		REQUIRE(current->BaseFiles(table, 1, 1).at(0) == output);
		REQUIRE((current->BaseFiles(table, 1, 3).at(0) == output) == (mode != 1 && mode != 4));
		BaseSegmentReader raw(fs, manager, root, output, {1, 1}, {{1, LogicalType::BIGINT}, {2, LogicalType::BIGINT}});
		DataChunk stored;
		raw.ReadRange(0, 1, stored);
		REQUIRE(stored.GetValue(1, 0).GetValue<int64_t>() == 10);
		BaseSegmentReader deleted_raw(fs, manager, root, current->BaseFiles(table, 1, 3).at(0), {3, 1},
		                              {{1, LogicalType::BIGINT}, {2, LogicalType::BIGINT}});
		deleted_raw.ReadRange(0, 1, stored);
		REQUIRE(stored.GetValue(0, 0).GetValue<int64_t>() == 3);
		REQUIRE(stored.GetValue(1, 0).GetValue<int64_t>() == 30);
		REQUIRE(current->Read(table, 1, 1, 0, 1, BOTH).metrics.delta_records > 0);
		REQUIRE(domain.Reclaim() == 0);
	}
	StorageDomain reopened(fs, manager, root, 1, options);
	auto view = reopened.CaptureSnapshot();
	REQUIRE(view->BaseFiles(table, 1, 1).at(0) == output);
	REQUIRE(view->Read(table, 1, 1, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 99);
	REQUIRE(view->Read(table, 1, 3, 0, 1, BOTH).data.size() == 0);
	REQUIRE(reopened.Reclaim() >= 1);
	if (mode != 1 && mode != 4) {
		REQUIRE(fs.FileExists(fs.JoinPath(root, shared.relative_locator)));
	}
}

TEST_CASE("Pure Base relocation rejects invalid sources and bounded admissions before publication",
          "[rocks_base_relocation_guards]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	StorageDomain domain(fs, manager, TestCreatePath("base-relocation-guards"), 1, options);
	const auto table = Seed(domain);
	{
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(), {{1, 10}});
		insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	const std::array<RowGroupId, 1> selected {1};
	const auto reject = [&](TableId target_table, TabletId tablet, std::span<const RowGroupId> groups,
	                        const CompactionOptions &limits) {
		const auto attempts = domain.Metrics().write_attempts;
		const auto baseline = manager.GetUsedMemory();
		{
			auto relocation = domain.Begin();
			relocation->BeginStatement();
			REQUIRE_THROWS(relocation->StageBaseRelocation(target_table, tablet, groups, limits));
			REQUIRE_THROWS(relocation->FinishStatement());
			relocation->Rollback();
		}
		REQUIRE(domain.Metrics().write_attempts == attempts);
		REQUIRE(manager.GetUsedMemory() == baseline);
	};
	reject(table, 1, selected, {});
	REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes() == 146);
	{
		auto flush = domain.Begin();
		flush->BeginStatement();
		flush->StageBaseFlush(table, 1, selected);
		flush->FinishStatement();
		REQUIRE(Commit(*flush).state == CommitState::COMMITTED);
	}
	const auto source = domain.CaptureSnapshot()->BaseFiles(table, 1, 1).at(0);
	{
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(), {{2, 20}});
		insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	reject(table, 1, {}, {});
	reject(table + 1, 1, selected, {});
	reject(table, 2, selected, {});
	const std::array<RowGroupId, 2> duplicate {1, 1}, missing {1, 99}, mixed {1, 2};
	CompactionOptions limits;
	limits.max_groups = 2;
	reject(table, 1, duplicate, limits);
	reject(table, 1, missing, limits);
	reject(table, 1, mixed, limits);
	for (idx_t boundary = 0; boundary < 5; ++boundary) {
		limits = {};
		if (boundary == 0) {
			limits.max_groups = 0;
		} else if (boundary == 1) {
			limits.max_workspace_bytes = 1;
		} else if (boundary == 2) {
			limits.max_input_bytes = 1;
		} else if (boundary == 3) {
			limits.max_output_bytes = 1;
		} else {
			limits.mode = CompactionMode::kRewriteRows;
		}
		reject(table, 1, selected, limits);
	}
	std::stop_source stop;
	stop.request_stop();
	limits = {};
	limits.stop_token = stop.get_token();
	reject(table, 1, selected, limits);
	REQUIRE(domain.CaptureSnapshot()->BaseFiles(table, 1, 1).at(0) == source);
	REQUIRE(domain.CaptureSnapshot()->Read(table, 1, 1, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
}

TEST_CASE("Pure relocation preserves a folded column alongside newer Delta and deleted physical slots",
          "[rocks_base_relocation_fold]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("base-relocation-fold");
	StorageDomain domain(fs, manager, root, 1);
	TableId table;
	const std::array<uint32_t, 3> columns {1, 2, 3};
	{
		auto insert = domain.Begin();
		insert->BeginStatement();
		auto definition = Definition();
		definition.columns.push_back({3, LogicalType::BIGINT, true});
		table = insert->CreateTable(definition);
		DataChunk data;
		data.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::BIGINT});
		for (idx_t column = 0; column < 3; ++column) {
			auto writer = FlatVector::Writer<int64_t>(data.data[column], 2);
			writer.WriteValue(column == 0 ? 1 : column == 1 ? 10 : 1000);
			writer.WriteValue(column == 0 ? 2 : column == 1 ? 20 : 2000);
		}
		insert->Stage(table, 1, MutationKind::INSERT, data, columns);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	{
		auto flush = domain.Begin();
		flush->BeginStatement();
		flush->StageBaseFlush(table, 1, RowGroupId(1));
		flush->FinishStatement();
		REQUIRE(Commit(*flush).state == CommitState::COMMITTED);
	}
	const auto update = [&](uint32_t column, int64_t value, bool remove_second) {
		auto transaction = domain.Begin();
		const auto first = *transaction->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
		const auto second = *transaction->Lookup(table, 1, EncodePrimaryKey(int64_t(2)));
		transaction->BeginStatement();
		DataChunk data;
		data.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
		FlatVector::Writer<int64_t>(data.data[0], 1).WriteValue(value);
		transaction->Stage(table, 1, MutationKind::UPDATE, data, {&column, 1}, {&first, 1});
		if (remove_second) {
			DataChunk empty;
			transaction->Stage(table, 1, MutationKind::DELETE, empty, {}, {&second, 1});
		}
		transaction->FinishStatement();
		REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	};
	const auto original_file = domain.CaptureSnapshot()->BaseFiles(table, 1, 1).at(0);
	update(2, 11, false);
	{
		auto fold = domain.Begin();
		fold->BeginStatement();
		REQUIRE(fold->StageCompaction(table, 1, 1).column_folds == 1);
		fold->FinishStatement();
		REQUIRE(Commit(*fold).state == CommitState::COMMITTED);
	}
	update(3, 1111, true);
	auto old = domain.CaptureSnapshot();
	REQUIRE(old->BaseFiles(table, 1, 1).size() == 1);
	for (const auto &file : old->BaseFiles(table, 1, 1)) {
		const auto state = old->GetBaseFileState(file, 1);
		REQUIRE(state->level == (file == original_file ? BaseFileLevel::L0 : BaseFileLevel::L1));
		REQUIRE(state->commit_ms > 0);
	}
	{
		auto relocation = domain.Begin();
		relocation->BeginStatement();
		const std::array<RowGroupId, 1> selected {1};
		REQUIRE(relocation->StageBaseRelocation(table, 1, selected).row_groups == 1);
		relocation->FinishStatement();
		REQUIRE(Commit(*relocation).state == CommitState::COMMITTED);
	}
	auto view = domain.CaptureSnapshot();
	REQUIRE(view->BaseFiles(table, 1, 1).size() == 1);
	for (const auto &snapshot : {std::cref(*old), std::cref(*view)}) {
		auto logical = snapshot.get().Read(table, 1, 1, 0, 2, columns);
		REQUIRE(logical.data.size() == 1);
		REQUIRE(logical.data.GetValue(1, 0).GetValue<int64_t>() == 11);
		REQUIRE(logical.data.GetValue(2, 0).GetValue<int64_t>() == 1111);
		REQUIRE(logical.metrics.delta_records > 0);
	}
	BaseSegmentReader raw(fs, manager, root, view->BaseFiles(table, 1, 1).at(0), {1, 2},
	                      {{1, LogicalType::BIGINT}, {2, LogicalType::BIGINT}, {3, LogicalType::BIGINT}});
	DataChunk physical;
	raw.ReadRange(0, 2, physical);
	REQUIRE(physical.size() == 2);
	REQUIRE(physical.GetValue(1, 0).GetValue<int64_t>() == 11);
	REQUIRE(physical.GetValue(2, 0).GetValue<int64_t>() == 1000);
	REQUIRE(physical.GetValue(0, 1).GetValue<int64_t>() == 2);
}

TEST_CASE("One Base flush task packs complete RGs and atomically owns every output file", "[rocks_base_flush_groups]") {
	bool split = false, target = false, compressed = false, exhausted = false, conflict = false;
	SECTION("multiple RGs share one file") {
	}
	SECTION("the physical hard limit closes files between RGs") {
		split = true;
	}
	SECTION("the target closes a file after a complete RG") {
		target = true;
	}
	SECTION("compressed RGs fit by encoded bytes") {
		compressed = true;
	}
	SECTION("a later RG failure publishes none of the earlier output") {
		exhausted = true;
	}
	SECTION("one stale source rejects the whole task") {
		conflict = true;
	}
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath(target       ? "base-flush-target"
	                                 : split      ? "base-flush-split"
	                                 : compressed ? "base-flush-compressed"
	                                 : exhausted  ? "base-flush-exhausted"
	                                 : conflict   ? "base-flush-conflict"
	                                              : "base-flush-groups");
	TableId table;
	{
		StorageOptions options;
		options.rowgroup_max_rows = 1;
		StorageDomain domain(fs, manager, root, 1, options);
		auto definition = Definition();
		if (compressed) {
			definition.columns[1].type = LogicalType::VARCHAR;
			definition.base_storage.l0_target_bytes = 1500;
			definition.base_storage.l0_max_bytes = 1600;
		} else if (target) {
			definition.base_storage.l0_target_bytes = 400;
			definition.base_storage.l0_max_bytes = 1000;
		} else if (split) {
			definition.base_storage.l0_target_bytes = 600;
			definition.base_storage.l0_max_bytes = 800;
		}
		auto create = domain.Begin();
		create->BeginStatement();
		table = create->CreateTable(definition);
		create->FinishStatement();
		REQUIRE(Commit(*create).state == CommitState::COMMITTED);
		for (int64_t value = 1; value <= 3; ++value) {
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk data;
			if (compressed) {
				data.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR});
				FlatVector::Writer<int64_t>(data.data[0], 1).WriteValue(value);
				const string payload(3000, 'x');
				FlatVector::Writer<string_t>(data.data[1], 1).WriteValue(string_t(payload));
			} else {
				Rows(data, manager.GetBufferAllocator(), {{value, value * 10}});
			}
			insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
	}
	const std::array<RowGroupId, 3> all {1, 2, 3};
	InstallTestPendingSources(fs, manager, root, table, 1, all);
	BaseFileRef partially_retired {};
	{
		StorageDomain domain(fs, manager, root, 1);
		auto old = domain.CaptureSnapshot();
		const std::array<RowGroupId, 2> selected {1, 2};
		CompactionOptions limits;
		limits.max_groups = 2;
		const std::array<RowGroupId, 2> duplicate {1, 1}, absent {1, 99};
		for (const auto &invalid : {duplicate, absent}) {
			auto rejected = domain.Begin();
			rejected->BeginStatement();
			REQUIRE_THROWS(rejected->StageBaseFlush(table, 1, invalid, limits));
			rejected->Rollback();
		}
		if (exhausted) {
			limits.max_output_bytes = 800;
		}
		auto flush = domain.Begin();
		flush->BeginStatement();
		if (exhausted) {
			REQUIRE_THROWS(flush->StageBaseFlush(table, 1, selected, limits));
			flush->Rollback();
			for (auto id : selected) {
				REQUIRE(domain.CaptureSnapshot()->BaseFiles(table, 1, id).empty());
			}
			bool empty = true;
			if (fs.DirectoryExists(fs.JoinPath(root, "base"))) {
				REQUIRE(fs.ListFiles(fs.JoinPath(root, "base"), [&](const string &, bool) { empty = false; }));
			}
			REQUIRE(empty);
			return;
		}
		const auto stats = flush->StageBaseFlush(table, 1, selected, limits);
		REQUIRE(stats.row_groups == 2);
		REQUIRE(stats.files == (split || target ? 2 : 1));
		REQUIRE(stats.rows == 2);
		REQUIRE(stats.pending_sources == 2);
		if (compressed) {
			REQUIRE(stats.preview_rows > 0);
		}
		flush->FinishStatement();
		const auto first = flush->BaseFiles(table, 1, 1).at(0);
		const auto second = flush->BaseFiles(table, 1, 2).at(0);
		REQUIRE((first == second) == !(split || target));
		REQUIRE(stats.output_bytes == first.file_size + (first == second ? 0 : second.file_size));
		if (conflict) {
			auto change = domain.Begin();
			const auto target = *change->Lookup(table, 1, EncodePrimaryKey(int64_t(2)));
			change->BeginStatement();
			DataChunk value;
			value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
			FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(999);
			change->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
			change->FinishStatement();
			REQUIRE(Commit(*change).state == CommitState::COMMITTED);
			REQUIRE(Commit(*flush).state == CommitState::REJECTED);
			flush->Rollback();
			REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, first.relative_locator)));
			REQUIRE(domain.CaptureSnapshot()->BaseFiles(table, 1, 1).empty());
			REQUIRE(domain.CaptureSnapshot()->BaseFiles(table, 1, 2).empty());
			return;
		}
		REQUIRE(Commit(*flush).state == CommitState::COMMITTED);
		auto current = domain.CaptureSnapshot();
		REQUIRE(current->BaseFiles(table, 1, 1).at(0) == first);
		REQUIRE(current->BaseFiles(table, 1, 2).at(0) == second);
		REQUIRE(current->BaseFiles(table, 1, 3).empty());
		for (auto group : selected) {
			const auto before = old->Read(table, 1, group, 0, 1, BOTH);
			const auto after = current->Read(table, 1, group, 0, 1, BOTH);
			REQUIRE(before.data.GetValue(1, 0) == after.data.GetValue(1, 0));
		}
		auto independent = domain.Begin();
		independent->BeginStatement();
		REQUIRE(independent->StageBaseFlush(table, 1, 3).files == 1);
		independent->FinishStatement();
		const auto third = independent->BaseFiles(table, 1, 3).at(0);
		REQUIRE(third.object_id != first.object_id);
		REQUIRE(Commit(*independent).state == CommitState::COMMITTED);
		if (!split && !target && !compressed) {
			partially_retired = first;
			auto rewrite = domain.Begin();
			rewrite->BeginStatement();
			rewrite->StageCompaction(table, 1, 1, CompactionOptions {CompactionMode::kRewriteRows});
			rewrite->FinishStatement();
			REQUIRE(Commit(*rewrite).state == CommitState::COMMITTED);
			REQUIRE(domain.CaptureSnapshot()->Read(table, 1, 2, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() ==
			        20);
		}
	}
	if (partially_retired.object_id) {
		using namespace domain_detail;
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		SnapshotCore snapshot(core);
		const auto refs = ReadBaseReferences(snapshot, partially_retired, 1);
		REQUIRE(refs);
		REQUIRE(refs->count == 1);
		REQUIRE_FALSE(core->Get(snapshot.Reads(), RetiredBaseKey(1, partially_retired.object_id)));
		REQUIRE(fs.FileExists(fs.JoinPath(root, partially_retired.relative_locator)));
	}
}

TEST_CASE("A flush reads live node generation defaults when each output file starts",
          "[rocks_base_flush_live_policy]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("base-flush-live-policy");
	TableId table;
	{
		StorageOptions options;
		options.rowgroup_max_rows = 1;
		StorageDomain domain(fs, manager, root, 1, options);
		table = Seed(domain);
		for (int64_t value = 1; value <= 3; ++value) {
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk data;
			Rows(data, manager.GetBufferAllocator(), {{value, value * 10}});
			insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
	}
	const std::array<RowGroupId, 3> groups {1, 2, 3};
	InstallTestPendingSources(fs, manager, root, table, 1, groups);
	std::atomic<idx_t> reads {0};
	StorageOptions options;
	options.base_storage_source = [&] {
		BaseStoragePolicy policy;
		const auto first = reads.fetch_add(1) == 0;
		policy.l0_target_bytes = first ? 400 : 1500;
		policy.l0_max_bytes = first ? 1000 : 1600;
		return policy;
	};
	StorageDomain domain(fs, manager, root, 1, options);
	reads = 0;
	auto flush = domain.Begin();
	flush->BeginStatement();
	CompactionOptions limits;
	limits.max_groups = 3;
	const auto stats = flush->StageBaseFlush(table, 1, groups, limits);
	REQUIRE(stats.files == 2);
	flush->FinishStatement();
	const auto first = flush->BaseFiles(table, 1, 1).at(0);
	const auto second = flush->BaseFiles(table, 1, 2).at(0);
	const auto third = flush->BaseFiles(table, 1, 3).at(0);
	REQUIRE(first != second);
	REQUIRE(second == third);
	REQUIRE(Commit(*flush).state == CommitState::COMMITTED);
}

TEST_CASE("Pending source directories reject unknown and malformed identities and preserve key boundaries",
          "[rocks_pending_source_format]") {
	using namespace domain_detail;
	BaseEntry entry {};
	entry.scope = {3, 2, 0};
	entry.commit_version = 1;
	entry.columns = {1};
	entry.pending = PendingBaseRef {1, 2, 4, 1, {{1, 0, 0, 81}}};
	entry.pending->commit_ms = 1;
	const auto encoded = EncodeManifest({entry});
	const auto decoded = DecodeManifest(encoded);
	REQUIRE(decoded.size() == 1);
	REQUIRE(decoded[0].pending);
	REQUIRE(decoded[0].Object() == 4);
	REQUIRE(decoded[0].pending->pages[0].bytes == 81);
	REQUIRE(decoded[0].pending->commit_ms == 1);
	for (idx_t length = 0; length < encoded.size(); ++length) {
		REQUIRE_THROWS(DecodeManifest(std::string_view(encoded.data(), length)));
	}
	auto unknown = encoded;
	unknown[10] = 2;
	REQUIRE_THROWS(DecodeManifest(unknown));
	unknown = encoded;
	unknown[5] = 4;
	REQUIRE_THROWS(DecodeManifest(unknown));
	unknown = encoded;
	unknown[20] = 1;
	REQUIRE_THROWS(DecodeManifest(unknown));
	entry.pending->commit_ms = 0;
	REQUIRE_THROWS(DecodeManifest(EncodeManifest({entry})));
	entry.pending->commit_ms = UINT64_MAX;
	REQUIRE_THROWS(EncodeManifest({entry}));
	entry.pending->commit_ms = 1;
	entry.pending->object_id = 0;
	REQUIRE_THROWS(EncodeManifest({entry}));
	entry.pending->object_id = 4;
	entry.pending->pages[0].column_id = 2;
	REQUIRE_THROWS(EncodeManifest({entry}));
	entry.pending->pages[0].column_id = 1;
	entry.reference.catalog_id = 1;
	REQUIRE_THROWS(EncodeManifest({entry}));
	const auto range = PendingBaseRange(1, 2, 5, 3, UINT64_MAX - 1);
	const auto key = PendingBaseKey(1, 2, 5, 3, UINT64_MAX - 1, UINT32_MAX - 1);
	REQUIRE(range.lower < key);
	REQUIRE(key < range.upper);
	REQUIRE(PendingBaseKey(1, 2, 5, 3, UINT64_MAX - 2, 1) < range.lower);
}

TEST_CASE("Reclamation cannot use another tablet manifest as proof for a live file",
          "[rocks_reclamation_tablet_proof]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("reclamation-tablet-proof");
	TableId table;
	BaseFileRef live;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain, true);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk first, second;
		Rows(first, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
		Rows(second, manager.GetBufferAllocator(), {{3, 30}, {4, 40}});
		insert->Stage(table, 1, MutationKind::INSERT, first, BOTH);
		insert->Stage(table, 2, MutationKind::INSERT, second, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		FlushBase(domain, table, 1);
		FlushBase(domain, table, 2);
		live = domain.CaptureSnapshot()->BaseFiles(table, 1)[0];
	}
	auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
	rocksdb::WriteBatch forged;
	Check(forged.Put(RetiredBaseKey(1, live.object_id), EncodeRetiredBase({live, 2, {1, 2}, 2})));
	Check(core->Write(forged));
	REQUIRE_THROWS(ReclaimFiles(core, 64));
	REQUIRE(fs.FileExists(fs.JoinPath(root, live.relative_locator)));
	SnapshotCore snapshot(core);
	const auto group = snapshot.RowGroup(table, 1, 1);
	Reservation metadata(manager, core->options.max_metadata_bytes);
	StorageReadBatch data;
	ReadData(snapshot, nullptr, snapshot.Table(table), 1, group, 0, 2, BOTH, false, data, metadata);
	REQUIRE(data.data.GetValue(0, 1).GetValue<int64_t>() == 2);
}

TEST_CASE("Persistent Base reference records reject unknown truncated and reserved fields",
          "[rocks_base_reference_records]") {
	using namespace domain_detail;
	BaseFileRef reference {1, 2, 3, 1};
	reference.file_size = 112;
	reference.relative_locator = BaseObjectLocator(3);
	const auto encoded = EncodeBaseReferences({reference, 1, 2, BaseFileLevel::L1, 123});
	REQUIRE(encoded.substr(0, 6) == string("YHBU\0\2", 6));
	REQUIRE(ReadNumber(std::string_view(encoded).substr(6, 8)) == 1);
	REQUIRE(ReadNumber(std::string_view(encoded).substr(14, 8)) == 2);
	const auto decoded = DecodeBaseReferences(encoded);
	REQUIRE(decoded.reference == reference);
	REQUIRE(decoded.tablet == 1);
	REQUIRE(decoded.count == 2);
	REQUIRE(decoded.level == BaseFileLevel::L1);
	REQUIRE(decoded.commit_ms == 123);
	REQUIRE(DecodeBaseReferences(EncodeBaseReferences({reference, 1, 0, BaseFileLevel::L0, uint64_t(INT64_MAX)}))
	            .commit_ms == uint64_t(INT64_MAX));
	REQUIRE_THROWS(EncodeBaseReferences({reference, 1, 1, BaseFileLevel(2), 1}));
	REQUIRE_THROWS(EncodeBaseReferences({reference, 1, 1, BaseFileLevel::L0, UINT64_MAX}));
	REQUIRE(uint8_t(encoded[22]) == 1);
	REQUIRE(ReadNumber(std::string_view(encoded).substr(23, 8)) == 123);
	REQUIRE(DecodeBaseReferences(EncodeBaseReferences({reference, 1, 0, BaseFileLevel::L0, 1})).count == 0);
	for (idx_t length = 0; length < encoded.size(); ++length) {
		REQUIRE_THROWS(DecodeBaseReferences(std::string_view(encoded).substr(0, length)));
	}
	REQUIRE_THROWS(DecodeBaseReferences(encoded + 'x'));
	REQUIRE_THROWS(EncodeBaseReferences({reference, 0, 1, BaseFileLevel::L0, 1}));
	REQUIRE_THROWS(EncodeBaseReferences({reference, 1, UINT64_MAX, BaseFileLevel::L0, 1}));
	for (idx_t variant = 0; variant < 6; ++variant) {
		auto invalid = encoded;
		if (variant == 0) {
			invalid[5] = 1;
		} else if (variant == 1) {
			invalid.replace(6, 8, 8, '\0');
		} else if (variant == 2) {
			invalid.replace(14, 8, 8, char(0xff));
		} else if (variant == 3) {
			invalid[22] = 2;
		} else if (variant == 4) {
			invalid.replace(23, 8, 8, char(0));
		} else {
			invalid.replace(23, 8, 8, char(0xff));
		}
		REQUIRE_THROWS(DecodeBaseReferences(invalid));
	}
}

TEST_CASE("Base reference corruption prevents publication and reclamation", "[rocks_base_reference_records]") {
	using namespace domain_detail;
	idx_t variant = 0;
	SECTION("missing record") {
	}
	SECTION("zero references on a current file") {
		variant = 1;
	}
	SECTION("wrong tablet") {
		variant = 2;
	}
	SECTION("wrong file identity") {
		variant = 3;
	}
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("base-reference-corruption");
	TableId table;
	BaseFileRef base;
	CommitVersion version;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
		transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		transaction->FinishStatement();
		REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
		FlushBase(domain, table);
		const auto view = domain.CaptureSnapshot();
		base = view->BaseFiles(table, 1, 1)[0];
		version = view->Descriptor().commit_version;
	}
	{
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		rocksdb::WriteBatch invalid;
		const auto key = BaseReferenceKey(1, base.object_id);
		if (variant == 0) {
			Check(invalid.Delete(key));
		} else {
			auto reference = base;
			if (variant == 3) {
				++reference.file_size;
			}
			Check(invalid.Put(key,
			                  EncodeBaseReferences({reference, variant == 2 ? TabletId(2) : TabletId(1),
			                                        variant == 1 ? uint64_t(0) : uint64_t(1), BaseFileLevel::L0, 1})));
		}
		Check(invalid.Put(RetiredBaseKey(1, base.object_id), EncodeRetiredBase({base, 1, {1, 2}, version})));
		Check(core->Write(invalid));
	}
	StorageDomain domain(fs, manager, root, 1);
	{
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		transaction->StageCompaction(table, 1, 1, CompactionOptions {CompactionMode::kRewriteRows});
		transaction->FinishStatement();
		REQUIRE_THROWS(transaction->PrepareCommit());
		transaction->Rollback();
	}
	REQUIRE_THROWS(domain.Reclaim());
	REQUIRE(fs.FileExists(fs.JoinPath(root, base.relative_locator)));
	const auto view = domain.CaptureSnapshot();
	REQUIRE(view->BaseFiles(table, 1, 1)[0] == base);
	REQUIRE(view->Read(table, 1, 1, 0, 2, BOTH).data.GetValue(1, 1).GetValue<int64_t>() == 20);
}

TEST_CASE("Shared Base files retire only after their final manifest reference", "[rocks_shared_base_retirement]") {
	using namespace domain_detail;
	bool drop = false;
	bool conflict = false;
	bool bounded = false;
	SECTION("retire one RG at a time with old snapshot retention") {
	}
	SECTION("bounded DROP queues one physical file after all RG references leave") {
		drop = true;
	}
	SECTION("concurrent rewrites reject stale shared counts through the original table fence") {
		conflict = true;
	}
	SECTION("one RG compaction input excludes the other RG payload and directories") {
		bounded = true;
	}
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath(drop       ? "shared-base-drop"
	                                 : conflict ? "shared-base-conflict"
	                                 : bounded  ? "shared-base-input"
	                                            : "shared-base-retire");
	StorageOptions options;
	options.rowgroup_max_rows = 2;
	TableId table;
	ObjectId object;
	SchemaVersion schema;
	CommitVersion version;
	vector<BaseFileRef> originals;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		table = Seed(domain);
		for (idx_t batch = 0; batch < 2; ++batch) {
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk input;
			Rows(input, manager.GetBufferAllocator(),
			     batch ? std::initializer_list<std::pair<int64_t, std::optional<int64_t>>> {{3, 30}, {4, 40}}
			           : std::initializer_list<std::pair<int64_t, std::optional<int64_t>>> {{1, 10}, {2, 20}});
			insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		FlushBase(domain, table, 1, 1);
		FlushBase(domain, table, 1, 2);
		auto view = domain.CaptureSnapshot();
		originals.push_back(view->BaseFiles(table, 1, 1)[0]);
		originals.push_back(view->BaseFiles(table, 1, 2)[0]);
		schema = view->Table(table).schema_version;
		version = view->Descriptor().commit_version;
		auto ids = domain.Begin();
		ids->BeginStatement();
		object = ids->AllocateObjectId();
		ids->Rollback();
	}
	BaseFileRef shared;
	{
		BaseSegmentWriter writer(fs, manager, root, {1, table, object, schema, 1},
		                         {{1, LogicalType::BIGINT}, {2, LogicalType::BIGINT}});
		DataChunk first, second;
		Rows(first, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
		Rows(second, manager.GetBufferAllocator(), {{3, 30}, {4, 40}});
		writer.Append(first);
		writer.StartRowGroup(2, {{1, LogicalType::BIGINT}, {2, LogicalType::BIGINT}});
		writer.Append(second);
		auto prepared = writer.Finish();
		shared = prepared.Reference();
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, options, NativeDeltaOptions {});
		SnapshotCore source(core);
		BaseReferenceUpdates references(source, options.max_transaction_bytes);
		Reservation buffer(manager, 0), metadata(manager, 128);
		PreparedWriteBatch install(buffer, metadata, 1, options.max_transaction_bytes);
		auto owner = make_shared_ptr<PreparedBaseFile>(std::move(prepared));
		for (RowGroupId group = 1; group <= 2; ++group) {
			const auto key = ManifestKey(1, table, 1, group);
			auto entries = DecodeManifest(core->GetRequired(source.Reads(), key));
			REQUIRE(entries.size() == 1);
			references.Remove(entries[0], 1, version);
			entries[0].reference = shared;
			entries[0].prepared = owner;
			references.Add(entries[0], 1);
			install.PutRecord(key, EncodeManifest(entries));
		}
		WriteBaseReferenceUpdates(install, references);
		install.PutRecord(BaseFileCountKey(1, table, 1), Number(core->CurrentBaseFileCount(table, 1) + 1));
		install.Freeze();
		install.PublishVersions(source.descriptor, 1);
		Check(core->Write(install));
		owner->Retain();
	}
	{
		StorageDomain domain(fs, manager, root, 1, options);
		REQUIRE(domain.Reclaim() == 2);
		REQUIRE(domain.ManagedBaseFileCount(table, 1) == 1);
		REQUIRE(domain.CaptureSnapshot()->GetL0BaseFileUsage(table, 1).files == 1);
		REQUIRE(domain.CaptureSnapshot()->GetL0BaseFileUsage(table, 1).bytes == shared.file_size);
		REQUIRE_FALSE(domain.CaptureSnapshot()->OpenL0BaseCompactionScan()->Next());
		if (bounded) {
			CompactionOptions limits {CompactionMode::kRewriteRows};
			limits.max_input_bytes = shared.file_size - 1;
			uint64_t input_bytes;
			{
				auto preview = domain.Begin();
				preview->BeginStatement();
				input_bytes = preview->StageCompaction(table, 1, 1, limits).input_bytes;
				REQUIRE(input_bytes < shared.file_size);
				preview->Rollback();
			}
			limits.max_input_bytes = input_bytes - 1;
			{
				auto rejected = domain.Begin();
				rejected->BeginStatement();
				REQUIRE_THROWS(rejected->StageCompaction(table, 1, 1, limits));
				rejected->Rollback();
			}
			REQUIRE(domain.CaptureSnapshot()->BaseFiles(table, 1, 1)[0] == shared);
			REQUIRE(domain.CaptureSnapshot()->BaseFiles(table, 1, 2)[0] == shared);
		}
		if (drop) {
			{
				auto transaction = domain.Begin();
				transaction->BeginStatement();
				transaction->DropTable(table);
				transaction->FinishStatement();
				REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
			}
			idx_t reclaimed = 0;
			for (idx_t step = 0; step < 16; ++step) {
				reclaimed += domain.Reclaim(1);
			}
			REQUIRE(reclaimed == 1);
		} else {
			auto old = domain.CaptureSnapshot();
			REQUIRE(old->Read(table, 1, 1, 0, 2, BOTH).data.GetValue(1, 1).GetValue<int64_t>() == 20);
			auto stale = conflict ? domain.Begin() : nullptr;
			unique_ptr<PreparedCommit> stale_prepared;
			if (stale) {
				stale->BeginStatement();
				stale->StageCompaction(table, 1, 2, CompactionOptions {CompactionMode::kRewriteRows});
				stale->FinishStatement();
				stale_prepared = stale->PrepareCommit();
			}
			for (RowGroupId group = 1; group <= 2; ++group) {
				{
					auto maintenance = domain.Begin();
					maintenance->BeginStatement();
					CompactionOptions limits {CompactionMode::kRewriteRows};
					if (bounded) {
						limits.max_input_bytes = shared.file_size - 1;
					}
					maintenance->StageCompaction(table, 1, group, limits);
					maintenance->FinishStatement();
					REQUIRE(Commit(*maintenance).state == CommitState::COMMITTED);
				}
				if (stale) {
					REQUIRE(stale->Commit(*stale_prepared).state == CommitState::REJECTED);
					stale_prepared.reset();
					stale.reset();
				}
				REQUIRE(domain.Reclaim() == 0);
				REQUIRE(old->Read(table, 1, group, 0, 2, BOTH).data.size() == 2);
				old.reset();
				REQUIRE(domain.Reclaim() == (group == 1 ? 0 : 1));
				if (group == 1) {
					REQUIRE(domain.CaptureSnapshot()->BaseFiles(table, 1, 2)[0] == shared);
					REQUIRE(domain.CaptureSnapshot()->GetL0BaseFileUsage(table, 1).bytes == shared.file_size);
					REQUIRE(domain.CaptureSnapshot()->GetL0BaseFileUsage(table, 1).files == 1);
					REQUIRE(fs.FileExists(fs.JoinPath(root, shared.relative_locator)));
					old = domain.CaptureSnapshot();
				}
			}
		}
		REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, shared.relative_locator)));
		REQUIRE(domain.ManagedBaseFileCount(table, 1) == (drop ? 0 : 2 + uint64_t(bounded || conflict)));
	}
	auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, options, NativeDeltaOptions {});
	if (bounded || conflict) {
		REQUIRE(core->CurrentBaseFileCount(table, 1) == 3);
		REQUIRE(ReclaimFiles(core, 64) == 1);
	}
	REQUIRE(core->CurrentBaseFileCount(table, 1) == (drop ? 0 : 2));
	REQUIRE_FALSE(core->Get({}, RetiredBaseKey(1, object)).has_value());
	REQUIRE_FALSE(core->Get({}, BaseReferenceKey(1, object)).has_value());
	const auto prefix = Key(KeyDomain::CATALOG, 1) + 'F';
	const auto upper_key = Key(KeyDomain::CATALOG, 1) + 'G';
	rocksdb::Slice lower(prefix), upper(upper_key);
	rocksdb::ReadOptions reads;
	reads.iterate_lower_bound = &lower;
	reads.iterate_upper_bound = &upper;
	auto iterator = core->NewIterator(reads);
	idx_t live_files = 0;
	for (iterator->SeekToFirst(); iterator->Valid(); iterator->Next()) {
		const auto value = DecodeBaseReferences(iterator->value().ToStringView());
		REQUIRE(value.count == 1);
		REQUIRE(value.reference.table_id == table);
		REQUIRE(fs.FileExists(fs.JoinPath(root, value.reference.relative_locator)));
		++live_files;
	}
	CheckRead(iterator->status());
	REQUIRE(live_files == (drop ? 0 : 2));
}

TEST_CASE("Maintenance working set follows projected original pages rather than whole RG cells",
          "[rocks_maintenance_page_workspace]") {
	bool rewrite = false;
	SECTION("one updated column folds within64MiB") {
	}
	SECTION("row rewrite streams64columns within128MiB") {
		rewrite = true;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager,
	                     TestCreatePath(rewrite ? "maintenance-page-rewrite" : "maintenance-page-fold"), 1);
	StorageTableDefinition definition;
	definition.primary_key_column = 1;
	definition.tablets = {1};
	vector<LogicalType> types(64, LogicalType::BIGINT);
	vector<uint32_t> columns;
	for (uint32_t column = 0; column < 64; ++column) {
		definition.columns.push_back({column + 1, LogicalType::BIGINT, false});
		columns.push_back(column + 1);
	}
	auto create = domain.Begin();
	create->BeginStatement();
	const auto table = create->CreateTable(definition);
	create->FinishStatement();
	REQUIRE(Commit(*create).state == CommitState::COMMITTED);
	for (idx_t start = 0; start < 8192; start += 1024) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk data;
		data.Initialize(manager.GetBufferAllocator(), types, 1024);
		for (idx_t column = 0; column < 64; ++column) {
			auto writer = FlatVector::Writer<int64_t>(data.data[column], 1024);
			for (idx_t row = 0; row < 1024; ++row) {
				const auto key = int64_t(start + row + 1);
				writer.WriteValue(column ? key * 64 + int64_t(column) : key);
			}
		}
		insert->Stage(table, 1, MutationKind::INSERT, data, columns);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	auto old = domain.CaptureSnapshot();
	const auto target = *old->Lookup(table, 1, EncodePrimaryKey(int64_t(4097)));
	const auto removed = *old->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
	{
		auto change = domain.Begin();
		change->BeginStatement();
		DataChunk value;
		value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
		FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(9999);
		const std::array<uint32_t, 1> modified {64};
		change->Stage(table, 1, MutationKind::UPDATE, value, modified, {&target, 1});
		if (rewrite) {
			DataChunk empty;
			change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&removed, 1});
		}
		change->FinishStatement();
		REQUIRE(Commit(*change).state == CommitState::COMMITTED);
	}
	CompactionOptions limits;
	limits.max_workspace_bytes = (rewrite ? 128ULL : 64ULL) << 20;
	limits.mode = rewrite ? CompactionMode::kRewriteRows : CompactionMode::kAutomatic;
	auto maintenance = domain.Begin();
	maintenance->BeginStatement();
	const auto stats = maintenance->StageCompaction(table, 1, 1, limits);
	REQUIRE(stats.input_rows == 8192);
	REQUIRE(stats.output_rows == (rewrite ? 8191 : 8192));
	REQUIRE(stats.column_folds == (rewrite ? 0 : 1));
	REQUIRE(stats.row_rewrites == (rewrite ? 1 : 0));
	maintenance->FinishStatement();
	REQUIRE(Commit(*maintenance).state == CommitState::COMMITTED);
	auto view = domain.CaptureSnapshot();
	const auto current = *view->Lookup(table, 1, EncodePrimaryKey(int64_t(4097)));
	REQUIRE((current.location.row_group_id == target.location.row_group_id) == !rewrite);
	REQUIRE(current.location.ordinal == (rewrite ? 4095 : 4096));
	const std::array<uint32_t, 3> projection {1, 2, 64};
	const auto data = view->Read(table, 1, current.location.row_group_id, current.location.ordinal, 1, projection);
	REQUIRE(data.data.GetValue(0, 0).GetValue<int64_t>() == 4097);
	REQUIRE(data.data.GetValue(1, 0).GetValue<int64_t>() == 4097 * 64 + 1);
	REQUIRE(data.data.GetValue(2, 0).GetValue<int64_t>() == 9999);
	REQUIRE(old->Read(table, 1, 1, target.location.ordinal, 1, projection).data.GetValue(2, 0).GetValue<int64_t>() ==
	        4097 * 64 + 63);
	REQUIRE(bool(view->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))) == !rewrite);
}

TEST_CASE("Streaming rewrite keeps a large original page atomic under cumulative workspace and cancellation",
          "[rocks_maintenance_page_stream]") {
	uint32_t mode = 0;
	SECTION("8192 row original page streams through257row batches within64MiB") {
	}
	SECTION("cumulative PK state cannot borrow live page workspace") {
		mode = 1;
	}
	SECTION("prepared streaming output remains cancellable") {
		mode = 2;
	}
	SECTION("32MiB still cannot hold cumulative PK and the live original page") {
		mode = 3;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("maintenance-page-stream-" + std::to_string(mode));
	auto domain_owner = make_uniq<StorageDomain>(fs, manager, root, 1);
	auto &domain = *domain_owner;
	const auto table = Seed(domain);
	{
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk data;
		data.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::BIGINT}, 8192);
		{
			auto keys = FlatVector::Writer<int64_t>(data.data[0], 8192);
			auto values = FlatVector::Writer<int64_t>(data.data[1], 8192);
			for (int64_t key = 1; key <= 8192; ++key) {
				keys.WriteValue(key);
				values.WriteValue(-key);
			}
		}
		insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	auto old = domain.CaptureSnapshot();
	REQUIRE(old->RowGroup(table, 1, 1).page_set_count == 1);
	const auto first = *old->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
	const auto last = *old->Lookup(table, 1, EncodePrimaryKey(int64_t(8192)));
	{
		auto change = domain.Begin();
		change->BeginStatement();
		DataChunk value;
		value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
		FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(999);
		change->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&last, 1});
		DataChunk empty;
		change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&first, 1});
		change->FinishStatement();
		REQUIRE(Commit(*change).state == CommitState::COMMITTED);
	}
	const auto file_count = [&] {
		idx_t files = 0;
		const auto directory = fs.JoinPath(root, "base");
		if (fs.DirectoryExists(directory)) {
			REQUIRE(fs.ListFiles(directory, [&](const string &, bool is_directory) {
				if (!is_directory) {
					++files;
				}
			}));
		}
		return files;
	};
	const auto baseline = manager.GetUsedMemory();
	const auto attempts = domain.Metrics().write_attempts;
	uint64_t creator = 0;
	{
		std::stop_source stop;
		CompactionOptions limits;
		limits.max_workspace_bytes = (mode == 1 ? 26ULL : mode == 3 ? 32ULL : 64ULL) << 20;
		limits.rewrite_batch_rows = 257;
		limits.stop_token = stop.get_token();
		auto maintenance = domain.Begin();
		creator = maintenance->TransactionId();
		maintenance->BeginStatement();
		if (mode == 1 || mode == 3) {
			REQUIRE_THROWS(maintenance->StageCompaction(table, 1, 1, limits));
			REQUIRE(maintenance->WriteMetrics().primary_key_encoded_bytes > 257 * 8);
			REQUIRE(file_count() == 0);
			REQUIRE_THROWS(maintenance->FinishStatement());
			maintenance->Rollback();
		} else {
			CompactionStats stats;
			try {
				stats = maintenance->StageCompaction(table, 1, 1, limits);
			} catch (const std::exception &ex) {
				FAIL("Streaming stage failed after " + std::to_string(file_count()) + " private files and " +
				     std::to_string(maintenance->WriteMetrics().primary_key_encoded_bytes) +
				     " encoded PK bytes: " + ex.what());
			}
			REQUIRE(stats.row_rewrites == 1);
			REQUIRE(stats.input_rows == 8192);
			REQUIRE(stats.output_rows == 8191);
			maintenance->FinishStatement();
			if (mode == 2) {
				auto prepared = maintenance->PrepareCommit();
				stop.request_stop();
				REQUIRE(maintenance->Commit(*prepared).state == CommitState::REJECTED);
				maintenance->Rollback();
			} else {
				REQUIRE(Commit(*maintenance).state == CommitState::COMMITTED);
			}
		}
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
	if (mode) {
		CAPTURE(mode);
		REQUIRE(domain.Metrics().write_attempts == attempts + (mode == 2 ? 1 : 0));
		REQUIRE(file_count() == 0);
	}
	auto current = domain.CaptureSnapshot();
	const auto target = *current->Lookup(table, 1, EncodePrimaryKey(int64_t(8192)));
	REQUIRE((target.location.row_group_id == 1) == bool(mode));
	REQUIRE(target.location.ordinal == (mode ? 8191 : 8190));
	REQUIRE_FALSE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(1))));
	REQUIRE(current->Read(table, 1, target.location.row_group_id, target.location.ordinal, 1, BOTH)
	            .data.GetValue(1, 0)
	            .GetValue<int64_t>() == 999);
	REQUIRE(old->Read(table, 1, 1, 8191, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == -8192);
	if (mode) {
		current.reset();
		old.reset();
		domain_owner.reset();
		using namespace domain_detail;
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		const auto prefix = Key(KeyDomain::CATALOG, 1) + 'I';
		auto end_key = prefix;
		++end_key.back();
		rocksdb::Slice lower(prefix), upper(end_key);
		auto reads = migration::ForegroundReadOptions();
		reads.iterate_lower_bound = &lower;
		reads.iterate_upper_bound = &upper;
		auto cursor = core->NewIterator(reads);
		cursor->Seek(prefix);
		if (mode == 2) {
			REQUIRE(cursor->Valid());
			const auto record = DecodeUnpublishedBase(cursor->value().ToStringView());
			REQUIRE(cursor->key().ToString() == UnpublishedBaseKey(1, record.reference.object_id));
			REQUIRE(record.transaction == creator);
			REQUIRE_FALSE(record.discarded);
			REQUIRE_FALSE(core->Get({}, BaseReferenceKey(1, record.reference.object_id)));
			REQUIRE_FALSE(core->Get({}, TaggedKey(KeyDomain::COMMIT_RECEIPT, 1, 'R', creator)));
			REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, record.reference.relative_locator)));
			cursor->Next();
		}
		REQUIRE_FALSE(cursor->Valid());
		CheckRead(cursor->status());
	}
}

TEST_CASE("Original maintenance rewrites a configured 65536 row group", "[rocks_original_maintenance_large]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions original;
	original.rowgroup_max_rows = 65536;
	original.rowgroup_max_bytes = 64ULL << 20;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("original-default-rewrite"),
	                     1, original);
	const auto table = Seed(domain);
	for (idx_t start = 0; start < 65536; start += 1024) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::BIGINT});
		{
			auto keys = FlatVector::Writer<int64_t>(input.data[0], 1024);
			auto values = FlatVector::Writer<int64_t>(input.data[1], 1024);
			for (idx_t row = 0; row < 1024; ++row) {
				const auto id = int64_t(start + row + 1);
				keys.WriteValue(id);
				values.WriteValue(-id);
			}
		}
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	auto old = domain.CaptureSnapshot();
	REQUIRE(old->RowGroup(table, 1).row_count == 65536);
	const auto first = *old->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
	auto remove = domain.Begin();
	remove->BeginStatement();
	DataChunk empty;
	remove->Stage(table, 1, MutationKind::DELETE, empty, {}, {&first, 1});
	remove->FinishStatement();
	REQUIRE(Commit(*remove).state == CommitState::COMMITTED);
	auto maintenance = domain.Begin();
	maintenance->BeginStatement();
	const auto stats = maintenance->StageCompaction(table, 1, 1);
	REQUIRE(stats.input_rows == 65536);
	REQUIRE(stats.output_rows == 65535);
	REQUIRE(stats.row_rewrites == 1);
	maintenance->FinishStatement();
	auto frozen = make_uniq<StorageSnapshot>(*maintenance);
	const auto frozen_last = *frozen->Lookup(table, 1, EncodePrimaryKey(int64_t(65536)));
	REQUIRE(frozen_last.location.ordinal == 65534);
	REQUIRE(frozen->Read(table, 1, frozen_last.location.row_group_id, 65534, 1, BOTH)
	            .data.GetValue(1, 0)
	            .GetValue<int64_t>() == -65536);
	REQUIRE(Commit(*maintenance).state == CommitState::COMMITTED);
	auto current = domain.CaptureSnapshot();
	REQUIRE_FALSE(current->Lookup(table, 1, first.identity.encoded_primary_key));
	const auto last = *current->Lookup(table, 1, EncodePrimaryKey(int64_t(65536)));
	REQUIRE(last.location.row_group_id != 1);
	REQUIRE(last.location.ordinal == 65534);
	REQUIRE(current->RowGroup(table, 1, last.location.row_group_id).row_count == 65535);
	REQUIRE_THROWS(current->RowGroup(table, 1, 1));
	int64_t sum = 0;
	for (idx_t start = 0; start < 65535; start += 1024) {
		const auto count = MinValue<idx_t>(1024, 65535 - start);
		const auto actual = current->Read(table, 1, last.location.row_group_id, start, count, BOTH);
		const auto previous = old->Read(table, 1, 1, start, count, BOTH);
		REQUIRE(actual.data.size() == count);
		REQUIRE(previous.data.size() == count);
		for (idx_t row = 0; row < count; ++row) {
			const auto id = int64_t(start + row + 2);
			REQUIRE(actual.data.GetValue(0, row).GetValue<int64_t>() == id);
			REQUIRE(actual.data.GetValue(1, row).GetValue<int64_t>() == -id);
			REQUIRE(previous.data.GetValue(0, row).GetValue<int64_t>() == id - 1);
			sum += id;
		}
	}
	REQUIRE(old->Read(table, 1, 1, 65535, 1, BOTH).data.GetValue(0, 0).GetValue<int64_t>() == 65536);
	REQUIRE(sum == 2147516415LL);
}

TEST_CASE("Original all deleted rewrite permits a fresh nonreused append", "[rocks_original_maintenance]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("original-empty-rewrite"), 1);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk input;
	Rows(input, manager.GetBufferAllocator(), {{1, 10}});
	insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto old = domain.CaptureSnapshot();
	const auto target = *old->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
	auto remove = domain.Begin();
	remove->BeginStatement();
	DataChunk empty;
	remove->Stage(table, 1, MutationKind::DELETE, empty, {}, {&target, 1});
	remove->FinishStatement();
	REQUIRE(Commit(*remove).state == CommitState::COMMITTED);
	auto maintenance = domain.Begin();
	maintenance->BeginStatement();
	const auto stats = maintenance->StageCompaction(table, 1, 1);
	REQUIRE(stats.groups_retired == 1);
	REQUIRE(stats.output_rows == 0);
	maintenance->FinishStatement();
	StorageSnapshot private_view(*maintenance);
	REQUIRE(private_view.RowGroups(table, 1).empty());
	REQUIRE(Commit(*maintenance).state == CommitState::COMMITTED);
	REQUIRE(domain.CaptureSnapshot()->RowGroups(table, 1).empty());
	auto fresh = domain.Begin();
	fresh->BeginStatement();
	fresh->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	fresh->FinishStatement();
	REQUIRE(Commit(*fresh).state == CommitState::COMMITTED);
	auto current = domain.CaptureSnapshot();
	const auto new_target = *current->Lookup(table, 1, target.identity.encoded_primary_key);
	REQUIRE(new_target.location.row_group_id != target.location.row_group_id);
	REQUIRE(
	    current->Read(table, 1, new_target.location.row_group_id, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() ==
	    10);
	REQUIRE(old->Read(table, 1, 1, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
	auto stale = domain.Begin();
	stale->BeginStatement();
	REQUIRE_THROWS(stale->Stage(table, 1, MutationKind::DELETE, empty, {}, {&target, 1}));
}

TEST_CASE("Original rewrite cancellation preserves frozen owners and the public source",
          "[rocks_original_maintenance]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("original-cancel-rewrite");
	StorageDomain domain(fs, manager, root, 1);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk input;
	Rows(input, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
	insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	std::stop_source stop;
	CompactionOptions options;
	options.mode = CompactionMode::kRewriteRows;
	options.stop_token = stop.get_token();
	SECTION("Already cancelled preparation") {
		stop.request_stop();
		auto maintenance = domain.Begin();
		maintenance->BeginStatement();
		const auto attempts = domain.Metrics().write_attempts;
		REQUIRE_THROWS(maintenance->StageCompaction(table, 1, 1, options));
		REQUIRE(domain.Metrics().write_attempts == attempts);
	}
	SECTION("Cancellation before publication") {
		auto maintenance = domain.Begin();
		maintenance->BeginStatement();
		maintenance->StageCompaction(table, 1, 1, options);
		maintenance->FinishStatement();
		auto frozen = make_uniq<StorageSnapshot>(*maintenance);
		const auto target = *frozen->Lookup(table, 1, EncodePrimaryKey(int64_t(2)));
		REQUIRE(target.location.row_group_id != 1);
		REQUIRE_THROWS(frozen->RowGroup(table, 1, 1));
		const auto file = frozen->BaseFiles(table, 1, target.location.row_group_id)[0];
		const auto path = fs.JoinPath(root, file.relative_locator);
		auto prepared = maintenance->PrepareCommit();
		stop.request_stop();
		REQUIRE(maintenance->Commit(*prepared).state == CommitState::REJECTED);
		prepared.reset();
		maintenance.reset();
		REQUIRE(fs.FileExists(path));
		REQUIRE(
		    frozen->Read(table, 1, target.location.row_group_id, 0, 2, BOTH).data.GetValue(1, 1).GetValue<int64_t>() ==
		    20);
		frozen.reset();
		REQUIRE_FALSE(fs.FileExists(path));
	}
	const auto current = domain.CaptureSnapshot();
	REQUIRE(current->RowGroup(table, 1).row_count == 2);
	REQUIRE(current->Read(table, 1, 1, 0, 2, BOTH).data.GetValue(1, 1).GetValue<int64_t>() == 20);
}

TEST_CASE("Original rewrite rejects a visible PK locator mismatch", "[rocks_original_maintenance]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("original-rewrite-pk-mismatch");
	TableId table;
	BaseFileRef source;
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
		FlushBase(domain, table);
		source = domain.CaptureSnapshot()->BaseFiles(table, 1)[0];
	}
	{
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		rocksdb::WriteBatch corrupt;
		Check(corrupt.Put(EncodePrimaryIndexKey({KeyDomain::PRIMARY_KEY, 1, table, 1}, EncodePrimaryKey(int64_t(2))),
		                  string(8, '\0')));
		Check(core->Write(corrupt));
	}
	StorageDomain domain(fs, manager, root, 1);
	auto maintenance = domain.Begin();
	maintenance->BeginStatement();
	REQUIRE_THROWS(maintenance->StageCompaction(table, 1, 1, CompactionOptions {CompactionMode::kRewriteRows}));
	REQUIRE_THROWS(maintenance->PrepareCommit());
	maintenance.reset();
	REQUIRE(fs.FileExists(fs.JoinPath(root, source.relative_locator)));
	const auto current = domain.CaptureSnapshot();
	REQUIRE(current->RowGroup(table, 1).row_count == 2);
	REQUIRE(current->Read(table, 1, 1, 0, 2, BOTH).data.GetValue(1, 1).GetValue<int64_t>() == 20);
}

TEST_CASE("Aborting maintenance restores user transaction admission", "[rocks_maintenance_abort]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.max_transaction_bytes = 8192;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager,
	                     TestCreatePath("maintenance-abort-admission"), 1, options);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk input;
	Rows(input, manager.GetBufferAllocator(), {{1, 10}});
	insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	transaction->StageCompaction(table, 1, 1, CompactionOptions {CompactionMode::kRewriteRows});
	transaction->AbortStatement();
	REQUIRE_FALSE(transaction->HasWrites());
	transaction->BeginStatement();
	DataChunk oversized;
	oversized.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::BIGINT});
	{
		auto keys = FlatVector::Writer<int64_t>(oversized.data[0], 32);
		auto values = FlatVector::Writer<int64_t>(oversized.data[1], 32);
		for (int64_t id = 2; id < 34; ++id) {
			keys.WriteValue(id);
			values.WriteValue(id * 10);
		}
	}
	REQUIRE_THROWS(transaction->Stage(table, 1, MutationKind::INSERT, oversized, BOTH));
	REQUIRE(domain.CaptureSnapshot()->RowGroup(table, 1).row_count == 1);
}

TEST_CASE("Original automatic maintenance leaves a clean group untouched", "[rocks_original_maintenance]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("original-clean-maintenance"),
	                     1);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk rows;
	Rows(rows, manager.GetBufferAllocator(), {{1, 10}});
	insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto maintenance = domain.Begin();
	maintenance->BeginStatement();
	maintenance->StageCompaction(table, 1, 1);
	maintenance->FinishStatement();
	REQUIRE_FALSE(maintenance->HasWrites());
}

TEST_CASE("Original column fold retains page boundaries and recomputes directory bytes",
          "[rocks_original_maintenance]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("original-column-fold"), 1);
	auto create = domain.Begin();
	create->BeginStatement();
	const auto table =
	    create->CreateTable({{{1, LogicalType::BIGINT, false}, {2, LogicalType::VARCHAR, true}}, 1, {1}});
	create->FinishStatement();
	REQUIRE(Commit(*create).state == CommitState::COMMITTED);
	for (int64_t first : {1, 3}) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR});
		{
			auto writer = FlatVector::Writer<int64_t>(input.data[0], 2);
			writer.WriteValue(first);
			writer.WriteValue(first + 1);
		}
		{
			auto writer = FlatVector::Writer<string_t>(input.data[1], 2);
			writer.WriteValue(string_t("x"));
			writer.WriteValue(string_t("x"));
		}
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	auto old = domain.CaptureSnapshot();
	const auto target = *old->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
	auto update = domain.Begin();
	update->BeginStatement();
	DataChunk value;
	value.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR});
	FlatVector::Writer<string_t>(value.data[0], 1).WriteValue(string_t(string(200, 'a')));
	update->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
	update->FinishStatement();
	REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	auto maintenance = domain.Begin();
	maintenance->BeginStatement();
	maintenance->StageCompaction(table, 1, 1);
	maintenance->FinishStatement();
	REQUIRE(Commit(*maintenance).state == CommitState::COMMITTED);
	auto current = domain.CaptureSnapshot();
	const auto group = current->RowGroup(table, 1);
	REQUIRE(group.page_set_count == 2);
	REQUIRE(group.pages[0].page_bytes == 81);
	REQUIRE(group.pages[1].page_bytes == 278);
	REQUIRE(group.pages[2].page_bytes == 81);
	REQUIRE(group.pages[3].page_bytes == 79);
	REQUIRE(group.bytes == 519);
	REQUIRE(current->Lookup(table, 1, target.identity.encoded_primary_key)->location == target.location);
	const auto result = current->Read(table, 1, 1, 0, 4, VALUE_ONLY);
	REQUIRE(result.data.GetValue(0, 0).GetValue<string>() == string(200, 'a'));
	REQUIRE(result.metrics.delta_records == 0);
	REQUIRE(old->RowGroup(table, 1).bytes == 320);
	REQUIRE(old->Read(table, 1, 1, 0, 1, VALUE_ONLY).data.GetValue(0, 0).GetValue<string>() == "x");
}

TEST_CASE("Original delete maintenance rewrites visible rows and atomically retires the source",
          "[rocks_original_maintenance]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("original-row-rewrite"), 1);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk rows;
	Rows(rows, manager.GetBufferAllocator(), {{1, 10}, {2, 20}, {3, 30}});
	insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto original = domain.CaptureSnapshot();
	const auto deleted = *original->Lookup(table, 1, EncodePrimaryKey(int64_t(2)));
	auto remove = domain.Begin();
	remove->BeginStatement();
	DataChunk empty;
	remove->Stage(table, 1, MutationKind::DELETE, empty, {}, {&deleted, 1});
	remove->FinishStatement();
	REQUIRE(Commit(*remove).state == CommitState::COMMITTED);
	auto before = domain.CaptureSnapshot();
	auto maintenance = domain.Begin();
	maintenance->BeginStatement();
	maintenance->StageCompaction(table, 1, 1);
	maintenance->FinishStatement();
	REQUIRE(Commit(*maintenance).state == CommitState::COMMITTED);
	auto current = domain.CaptureSnapshot();
	const auto live = *current->Lookup(table, 1, EncodePrimaryKey(int64_t(3)));
	REQUIRE(live.location.row_group_id != 1);
	REQUIRE_THROWS(current->RowGroup(table, 1, 1));
	const auto group = current->RowGroup(table, 1, live.location.row_group_id);
	REQUIRE(group.row_count == 2);
	REQUIRE_FALSE(current->Lookup(table, 1, deleted.identity.encoded_primary_key));
	REQUIRE(current->Read(table, 1, group.row_group_id, 0, 2, BOTH).data.GetValue(0, 1).GetValue<int64_t>() == 3);
	REQUIRE(before->Read(table, 1, 1, 0, 3, BOTH).data.size() == 2);
	REQUIRE(original->Read(table, 1, 1, 0, 3, BOTH).data.size() == 3);
}

TEST_CASE("Original oversized column folds fall back to adaptive row rewrite", "[rocks_original_maintenance]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.base.max_page_bytes = 256;
	options.delta_rows_per_range = 1;
	options.rowgroup_max_rows = 3;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("original-fold-fallback"), 1,
	                     options);
	auto insert = domain.Begin();
	insert->BeginStatement();
	const auto table =
	    insert->CreateTable({{{1, LogicalType::BIGINT, false}, {2, LogicalType::VARCHAR, true}}, 1, {1}});
	insert->FinishStatement();
	insert->BeginStatement();
	DataChunk input;
	input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR});
	{
		auto writer = FlatVector::Writer<int64_t>(input.data[0], 4);
		for (int64_t id = 1; id <= 4; ++id)
			writer.WriteValue(id);
	}
	{
		auto writer = FlatVector::Writer<string_t>(input.data[1], 4);
		for (idx_t row = 0; row < 4; ++row)
			writer.WriteValue(string_t("x"));
	}
	insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	for (int64_t id = 1; id <= 4; ++id) {
		auto update = domain.Begin();
		const auto target = *update->Lookup(table, 1, EncodePrimaryKey(id));
		update->BeginStatement();
		DataChunk value;
		value.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR});
		FlatVector::Writer<string_t>(value.data[0], 1).WriteValue(string_t(string(100, 'a')));
		update->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
		update->FinishStatement();
		REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	}
	auto maintenance = domain.Begin();
	maintenance->BeginStatement();
	REQUIRE_NOTHROW(maintenance->StageCompaction(table, 1, 1));
	maintenance->FinishStatement();
	REQUIRE(Commit(*maintenance).state == CommitState::COMMITTED);
	auto snapshot = domain.CaptureSnapshot();
	REQUIRE_THROWS(snapshot->RowGroup(table, 1, 1));
	const auto groups = snapshot->RowGroups(table, 1);
	REQUIRE(groups.size() == 2);
	idx_t total = 0;
	for (auto id : groups) {
		const auto group = snapshot->RowGroup(table, 1, id);
		total += group.row_count;
		for (const auto &page : group.pages)
			REQUIRE(page.page_bytes <= 256);
		const auto result = snapshot->Read(table, 1, id, 0, group.row_count, VALUE_ONLY);
		for (idx_t row = 0; row < result.data.size(); ++row)
			REQUIRE(result.data.GetValue(0, row).GetValue<string>() == string(100, 'a'));
	}
	REQUIRE(total == 4);
}

TEST_CASE("Original physical schemas require their primary key in column zero", "[rocks_original_primary_schema]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("original-pk-first"), 1);
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	REQUIRE_THROWS(
	    transaction->CreateTable({{{1, LogicalType::VARCHAR, true}, {2, LogicalType::BIGINT, false}}, 2, {1}}));
	transaction->Rollback();
	REQUIRE(domain.CaptureSnapshot()->Tables().empty());
}

TEST_CASE("Committed Delta chunks retain one original fixed key and cumulative positions",
          "[rocks_original_delta_chunk]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("original-fixed-delta");
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk rows;
		Rows(rows, manager.GetBufferAllocator(), {{10, 100}, {20, 200}});
		insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		auto update = [&](int64_t id, int64_t value) {
			auto transaction = domain.Begin();
			const auto target = *transaction->Lookup(table, 1, EncodePrimaryKey(id));
			transaction->BeginStatement();
			DataChunk input;
			input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
			FlatVector::Writer<int64_t>(input.data[0], 1).WriteValue(value);
			transaction->Stage(table, 1, MutationKind::UPDATE, input, VALUE_ONLY, {&target, 1});
			transaction->FinishStatement();
			REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
		};
		update(10, 101);
		auto old = domain.CaptureSnapshot();
		update(20, 202);
		const auto before = old->Read(table, 1, 1, 0, 2, VALUE_ONLY);
		REQUIRE(before.data.GetValue(0, 0).GetValue<int64_t>() == 101);
		REQUIRE(before.data.GetValue(0, 1).GetValue<int64_t>() == 200);
		const auto after = domain.CaptureSnapshot()->Read(table, 1, 1, 0, 2, VALUE_ONLY);
		REQUIRE(after.data.GetValue(0, 0).GetValue<int64_t>() == 101);
		REQUIRE(after.data.GetValue(0, 1).GetValue<int64_t>() == 202);
	}
	auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
	const auto bounds = NamespaceRange({KeyDomain::DELTA, 1, table, 1});
	rocksdb::Slice lower(bounds.lower), upper(bounds.upper);
	auto reads = migration::ForegroundReadOptions();
	reads.iterate_lower_bound = &lower;
	reads.iterate_upper_bound = &upper;
	std::unique_ptr<rocksdb::Iterator> iterator(core->NewIterator(reads));
	idx_t count = 0;
	for (iterator->SeekToFirst(); iterator->Valid(); iterator->Next()) {
		++count;
		REQUIRE(iterator->key().size() == STORAGE_NAMESPACE_BYTES + 12);
		const auto key = DecodeDeltaKey(iterator->key().ToStringView());
		REQUIRE(key.column_id == 1);
		const auto record = DecodeDeltaRecord(key, iterator->value().ToStringView(), {4096, 2, 1}, 4 * 1024 * 1024);
		REQUIRE(record.Count() == 2);
		REQUIRE(record.Position(0).ordinal == 0);
		REQUIRE(record.Position(1).ordinal == 1);
	}
	REQUIRE(iterator->status().ok());
	REQUIRE(count == 1);
	iterator.reset();
	const DeltaKey key {{KeyDomain::DELTA, 1, table, 1}, 1, 1, 0};
	REQUIRE(core->db->Put(migration::ForegroundWriteOptions(true), EncodeDeltaKey(key), "").ok());
	TransactionCore transaction(core);
	transaction.statement = true;
	const auto target =
	    *LookupPrimary(*transaction.snapshot, nullptr, nullptr, table, 1, EncodePrimaryKey(int64_t(10)));
	DataChunk update;
	Rows(update, manager.GetBufferAllocator(), {{10, 303}});
	REQUIRE_THROWS(StageData(transaction, table, 1, MutationKind::UPDATE, update, BOTH, {&target, 1}));
}

TEST_CASE("Original Delta page limit includes cells accumulated across commits", "[rocks_original_delta_chunk]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.base.max_page_bytes = 512;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("original-delta-cap"), 1,
	                     options);
	auto insert = domain.Begin();
	insert->BeginStatement();
	const auto table =
	    insert->CreateTable({{{1, LogicalType::BIGINT, false}, {2, LogicalType::VARCHAR, true}}, 1, {1}});
	insert->FinishStatement();
	insert->BeginStatement();
	DataChunk input;
	input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR});
	{
		auto writer = FlatVector::Writer<int64_t>(input.data[0], 2);
		writer.WriteValue(10);
		writer.WriteValue(20);
	}
	{
		auto writer = FlatVector::Writer<string_t>(input.data[1], 2);
		writer.WriteValue(string_t(string(200, 'x')));
		writer.WriteValue(string_t(string(200, 'y')));
	}
	insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	for (idx_t row = 0; row < 2; ++row) {
		auto transaction = domain.Begin();
		const auto target = *transaction->Lookup(table, 1, EncodePrimaryKey(int64_t(row ? 20 : 10)));
		transaction->BeginStatement();
		DataChunk update;
		update.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR});
		FlatVector::Writer<string_t>(update.data[0], 1).WriteValue(string_t(string(200, row ? 'b' : 'a')));
		if (row) {
			REQUIRE_THROWS(transaction->Stage(table, 1, MutationKind::UPDATE, update, VALUE_ONLY, {&target, 1}));
			transaction->Rollback();
		} else {
			transaction->Stage(table, 1, MutationKind::UPDATE, update, VALUE_ONLY, {&target, 1});
			transaction->FinishStatement();
			REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
		}
	}
	const auto result = domain.CaptureSnapshot()->Read(table, 1, 1, 0, 2, VALUE_ONLY);
	REQUIRE(result.data.GetValue(0, 0).GetValue<string>() == string(200, 'a'));
	REQUIRE(result.data.GetValue(0, 1).GetValue<string>() == string(200, 'y'));
}

TEST_CASE("Maintenance rejects a source changed after preparing its fixed Delta chunk",
          "[rocks_original_delta_chunk]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("original-delta-fence"), 1);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk input;
	Rows(input, manager.GetBufferAllocator(), {{10, 100}});
	insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto maintenance = domain.Begin();
	maintenance->BeginStatement();
	maintenance->StageCompaction(table, 1, 1, CompactionOptions {CompactionMode::kRewriteRows});
	maintenance->FinishStatement();
	auto prepared = maintenance->PrepareCommit();
	auto writer = domain.Begin();
	const auto target = *writer->Lookup(table, 1, EncodePrimaryKey(int64_t(10)));
	writer->BeginStatement();
	DataChunk update;
	update.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
	FlatVector::Writer<int64_t>(update.data[0], 1).WriteValue(200);
	writer->Stage(table, 1, MutationKind::UPDATE, update, VALUE_ONLY, {&target, 1});
	writer->FinishStatement();
	REQUIRE(Commit(*writer).state == CommitState::COMMITTED);
	REQUIRE(maintenance->Commit(*prepared).state == CommitState::REJECTED);
	const auto result = domain.CaptureSnapshot()->Read(table, 1, 1, 0, 1, VALUE_ONLY);
	REQUIRE(result.data.GetValue(0, 0).GetValue<int64_t>() == 200);
}

TEST_CASE("Original binary primary keys persist without escaping and reject excess bytes before encoding",
          "[rocks_original_primary_key]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("original-primary-key");
	TableId table;
	const string key(1024, '\0');
	{
		StorageDomain domain(fs, manager, root, 1);
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		table = transaction->CreateTable({{{1, LogicalType::VARCHAR, false}, {2, LogicalType::BIGINT, true}}, 1, {1}});
		transaction->FinishStatement();
		transaction->BeginStatement();
		DataChunk input;
		input.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR, LogicalType::BIGINT});
		{
			auto writer = FlatVector::Writer<string_t>(input.data[0], 2);
			writer.WriteValue(string_t(key));
			writer.WriteValue(string_t(""));
		}
		{
			auto writer = FlatVector::Writer<int64_t>(input.data[1], 2);
			writer.WriteValue(42);
			writer.WriteValue(43);
		}
		transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		transaction->FinishStatement();
		REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	}
	StorageDomain domain(fs, manager, root, 1);
	REQUIRE(domain.CaptureSnapshot()->Lookup(table, 1, key).has_value());
	const auto empty = domain.CaptureSnapshot()->Lookup(table, 1, "");
	REQUIRE(empty.has_value());
	REQUIRE(empty->location.ordinal == 1);
	auto transaction = domain.Begin();
	transaction->TransactionId();
	const auto attempts = domain.Metrics().write_attempts;
	transaction->BeginStatement();
	DataChunk input;
	input.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR, LogicalType::BIGINT});
	FlatVector::Writer<string_t>(input.data[0], 1).WriteValue(string_t(string(1025, 'x')));
	FlatVector::Writer<int64_t>(input.data[1], 1).WriteValue(1);
	REQUIRE_THROWS(transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH));
	REQUIRE(transaction->WriteMetrics().primary_key_encoded_bytes == 0);
	transaction->Rollback();
	REQUIRE(domain.Metrics().write_attempts == attempts);
}

TEST_CASE("Approved RG creation defaults preserve original page and Delta geometry", "[rocks_original_tablet_policy]") {
	StorageOptions options;
	SECTION("Delta range") {
		REQUIRE(options.delta_rows_per_range == 4096);
	}
	SECTION("column page limit") {
		REQUIRE(options.base.max_page_bytes == 4ULL * 1024 * 1024);
	}
	REQUIRE(options.rowgroup_max_rows == 524288);
	REQUIRE(options.rowgroup_max_bytes == 128ULL * 1024 * 1024);
}

TEST_CASE("Original append moves a whole batch when either group limit would be exceeded",
          "[rocks_original_tablet_policy]") {
	StorageOptions options;
	SECTION("row threshold") {
		options.rowgroup_max_rows = 3;
	}
	SECTION("byte threshold") {
		// Two BIGINT columns: each two-row page is 64 + 1 + 16 bytes.
		options.rowgroup_max_bytes = 200;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("original-whole-append");
	auto domain = make_uniq<StorageDomain>(fs, manager, root, 1, options);
	const auto table = Seed(*domain);
	auto append = [&](int64_t first) {
		auto transaction = domain->Begin();
		transaction->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{first, 10}, {first + 1, 20}});
		transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		transaction->FinishStatement();
		REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	};
	append(1);
	domain.reset();
	domain = make_uniq<StorageDomain>(fs, manager, root, 1);
	append(3);
	auto snapshot = domain->CaptureSnapshot();
	const auto first = snapshot->Lookup(table, 1, EncodePrimaryKey(int64_t(3)));
	const auto second = snapshot->Lookup(table, 1, EncodePrimaryKey(int64_t(4)));
	REQUIRE(first);
	REQUIRE(second);
	REQUIRE(first->location.row_group_id != 1);
	REQUIRE(first->location.row_group_id == second->location.row_group_id);
	REQUIRE(first->location.ordinal == 0);
	REQUIRE(second->location.ordinal == 1);
	REQUIRE(snapshot->RowGroup(table, 1).row_count == 2);
	REQUIRE(snapshot->RowGroup(table, 1).sealed);
	REQUIRE(snapshot->RowGroup(table, 1).bytes == 162);
	REQUIRE(snapshot->RowGroup(table, 1, first->location.row_group_id).bytes == 162);
}

TEST_CASE("Persisted original page limit accepts its exact boundary and rejects one more byte after reopen",
          "[rocks_original_tablet_policy]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("original-page-boundary");
	StorageOptions options;
	options.base.max_page_bytes = 128;
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		auto create = domain.Begin();
		create->BeginStatement();
		table = create->CreateTable({{{1, LogicalType::BIGINT, false}, {2, LogicalType::VARCHAR, true}}, 1, {1}});
		create->FinishStatement();
		REQUIRE(Commit(*create).state == CommitState::COMMITTED);
	}
	StorageOptions runtime;
	runtime.base.max_page_bytes = 32;
	StorageDomain domain(fs, manager, root, 1, runtime);
	for (auto length : {55, 56}) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR}, 1);
		{
			auto key = FlatVector::Writer<int64_t>(input.data[0], 1);
			key.WriteValue(length);
		}
		{
			auto text = FlatVector::Writer<string_t>(input.data[1], 1);
			text.WriteValue(string_t(string(length, 'x')));
		}
		if (length == 55) {
			insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		} else {
			REQUIRE_THROWS(insert->Stage(table, 1, MutationKind::INSERT, input, BOTH));
			insert->Rollback();
		}
	}
	REQUIRE(domain.CaptureSnapshot()->RowGroup(table, 1).row_count == 1);
	REQUIRE(domain.CaptureSnapshot()->Read(table, 1, 1, 0, 1, BOTH).data.GetValue(1, 0).GetValue<string>().size() ==
	        55);
}

TEST_CASE("Reopened tablets retain their original creation page and rowgroup policy",
          "[rocks_original_tablet_policy]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("tablet-policy-base");
	StorageOptions options;
	options.rowgroup_max_rows = 2;
	options.delta_rows_per_range = 7;
	options.base.max_page_bytes = 128;
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		table = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	StorageDomain domain(fs, manager, root, 1);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk input;
	Rows(input, manager.GetBufferAllocator(), {{3, 30}});
	insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto snapshot = domain.CaptureSnapshot();
	const auto row = snapshot->Lookup(table, 1, EncodePrimaryKey(int64_t(3)));
	REQUIRE(row);
	REQUIRE(row->location.row_group_id != 1);
	REQUIRE(snapshot->RowGroup(table, 1, row->location.row_group_id).delta_rows_per_range == 7);
}

TEST_CASE("Append checks original uncompressed page bytes including its header before compression",
          "[rocks_original_tablet_policy]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.base.max_page_bytes = 128;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("page-limit-base"), 1,
	                     options);
	auto create = domain.Begin();
	create->BeginStatement();
	const auto table =
	    create->CreateTable({{{1, LogicalType::BIGINT, false}, {2, LogicalType::VARCHAR, true}}, 1, {1}});
	create->FinishStatement();
	REQUIRE(Commit(*create).state == CommitState::COMMITTED);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk input;
	input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR}, 1);
	{
		auto key = FlatVector::Writer<int64_t>(input.data[0], 1);
		key.WriteValue(1);
	}
	{
		auto text = FlatVector::Writer<string_t>(input.data[1], 1);
		text.WriteValue(string_t(string(80, 'x')));
	}
	// Original size: 64-byte header + 1 validity byte + 8 offset bytes + 80 data bytes.
	REQUIRE_THROWS(insert->Stage(table, 1, MutationKind::INSERT, input, BOTH));
	insert->Rollback();
	REQUIRE(domain.CaptureSnapshot()->RowGroups(table, 1).empty());
}

TEST_CASE("Update page admission follows target ranges rather than the entire input vector",
          "[rocks_original_tablet_policy]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.base.max_page_bytes = 128;
	options.delta_rows_per_range = 1;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("update-page-ranges"), 1,
	                     options);
	const auto table = Seed(domain);
	{
		auto insert = domain.Begin();
		insert->BeginStatement();
		for (int64_t key = 0; key < 10; ++key) {
			DataChunk input;
			Rows(input, manager.GetBufferAllocator(), {{key, key}});
			insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		}
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	auto before = domain.CaptureSnapshot();
	vector<RowTarget> targets;
	for (int64_t key = 0; key < 10; ++key) {
		targets.push_back(*before->Lookup(table, 1, EncodePrimaryKey(key)));
	}
	auto update = domain.Begin();
	update->BeginStatement();
	DataChunk input;
	input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT}, 10);
	{
		auto writer = FlatVector::Writer<int64_t>(input.data[0], 10);
		for (idx_t row = 0; row < 10; ++row) {
			writer.WriteValue(42);
		}
	}
	const vector<uint32_t> columns {2};
	update->Stage(table, 1, MutationKind::UPDATE, input, columns, targets);
	update->FinishStatement();
	REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	auto after = domain.CaptureSnapshot();
	REQUIRE(after->RowGroup(table, 1).bytes == before->RowGroup(table, 1).bytes);
	auto batch = after->Read(table, 1, 1, 0, 10, columns);
	REQUIRE(batch.data.size() == 10);
	for (auto value : batch.data.data[0].Values<int64_t>()) {
		REQUIRE(value.GetValue() == 42);
	}
}

TEST_CASE("Interleaved Delta ranges preserve value order across sorted and reversed targets",
          "[rocks_original_delta_positions]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.delta_rows_per_range = 3;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("delta-range-order"), 1,
	                     options);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk input;
	Rows(input, manager.GetBufferAllocator(), {{1, 10}, {2, 20}, {3, 30}, {4, 40}, {5, 50}, {6, 60}});
	insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto snapshot = domain.CaptureSnapshot();
	auto update = domain.Begin();
	update->BeginStatement();
	DataChunk changed;
	Rows(changed, manager.GetBufferAllocator(), {{3, 33}, {4, 44}, {1, 11}, {6, 66}});
	vector<RowTarget> targets;
	for (auto key : changed.data[0].ValidValues<int64_t>()) {
		targets.push_back(*snapshot->Lookup(table, 1, EncodePrimaryKey(key.GetValue())));
	}
	update->Stage(table, 1, MutationKind::UPDATE, changed, BOTH, targets);
	update->FinishStatement();
	REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	auto batch = domain.CaptureSnapshot()->Read(table, 1, 1, 0, 6, VALUE_ONLY);
	const std::array<int64_t, 6> expected {11, 20, 33, 44, 50, 66};
	REQUIRE(batch.data.size() == expected.size());
	auto values = batch.data.data[0].Values<int64_t>();
	for (idx_t i = 0; i < expected.size(); ++i) {
		REQUIRE(values[i].GetValue() == expected[i]);
	}
}

TEST_CASE("Later Delta ranges persist absolute ordinals across updates snapshots and reopen",
          "[rocks_original_delta_positions]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("absolute-delta-consumer");
	StorageOptions options;
	options.delta_rows_per_range = 2;
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		table = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{1, 10}, {2, 20}, {3, 30}, {4, 40}, {5, 50}});
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		auto before = domain.CaptureSnapshot();
		const auto target = *before->Lookup(table, 1, EncodePrimaryKey(int64_t(5)));
		REQUIRE(target.location.ordinal == 4);
		auto update = domain.Begin();
		update->BeginStatement();
		DataChunk changed;
		Rows(changed, manager.GetBufferAllocator(), {{5, 99}});
		update->Stage(table, 1, MutationKind::UPDATE, changed, BOTH, std::span<const RowTarget>(&target, 1));
		update->FinishStatement();
		REQUIRE(Commit(*update).state == CommitState::COMMITTED);
		REQUIRE(before->Read(table, 1, 1, 4, 1, VALUE_ONLY).data.data[0].Values<int64_t>()[0].GetValue() == 50);
	}
	{
		StorageDomain reopened(fs, manager, root, 1);
		auto snapshot = reopened.CaptureSnapshot();
		REQUIRE(snapshot->RowGroup(table, 1).delta_rows_per_range == 2);
		REQUIRE(snapshot->Read(table, 1, 1, 4, 1, VALUE_ONLY).data.data[0].Values<int64_t>()[0].GetValue() == 99);
	}
	auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
	const auto bounds = DeltaRange({KeyDomain::DELTA, 1, table, 1}, 1, 1, 2);
	auto iterator = core->NewIterator(migration::ForegroundReadOptions());
	idx_t records = 0;
	for (iterator->Seek(bounds.lower); iterator->Valid() && iterator->key().ToStringView() < bounds.upper;
	     iterator->Next()) {
		const auto bytes = iterator->value().ToStringView();
		const auto size = detail::LoadStorageUInt<detail::StorageByteOrder::LITTLE>(
		    reinterpret_cast<const uint8_t *>(bytes.data()) + 20, 4);
		auto positions = migration::DecodePositionSet(bytes.substr(32, size), 5);
		REQUIRE(positions.ok());
		REQUIRE(positions.value().cardinality() == 1);
		REQUIRE(positions.value().contains(4));
		++records;
	}
	REQUIRE(iterator->status().ok());
	REQUIRE(records == 1);
}

TEST_CASE("Primary index persists the original eight byte group and ordinal locator",
          "[rocks_original_primary_locator]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("original-primary-locator");
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{10, 100}, {20, 200}});
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
	const auto encoded_key = EncodePrimaryKey(int64_t(20));
	const auto key = EncodePrimaryIndexKey({KeyDomain::PRIMARY_KEY, 1, table, 1}, encoded_key);
	const auto bytes = core->GetRequired(migration::ForegroundReadOptions(), key);
	REQUIRE(bytes == string("\1\0\0\0\1\0\0\0", 8));
	SnapshotCore snapshot(core);
	const auto target = LookupPrimary(snapshot, nullptr, nullptr, table, 1, encoded_key);
	REQUIRE(target.has_value());
	REQUIRE(target->identity.catalog_id == 1);
	REQUIRE(target->identity.table_id == table);
	REQUIRE(target->identity.encoded_primary_key == encoded_key);
	REQUIRE(target->location.tablet_id == 1);
	REQUIRE(target->location.row_group_id == 1);
	REQUIRE(target->location.ordinal == 1);
}

TEST_CASE("Original primary locators reject malformed and out of group values", "[rocks_original_primary_locator]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("original-primary-corruption");
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{10, 100}});
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
	const auto encoded_key = EncodePrimaryKey(int64_t(10));
	const auto key = EncodePrimaryIndexKey({KeyDomain::PRIMARY_KEY, 1, table, 1}, encoded_key);
	string bytes(8, '\0');
	migration::codec::PutLE32(bytes.data(), 1);
	SECTION("empty") {
		bytes.clear();
	}
	SECTION("truncated") {
		bytes.resize(7);
	}
	SECTION("trailing bytes") {
		bytes.resize(9);
	}
	SECTION("old target envelope") {
		bytes = "YHP1" + string(64, '\0');
	}
	SECTION("zero group") {
		migration::codec::PutLE32(bytes.data(), 0);
	}
	SECTION("reserved group") {
		migration::codec::PutLE32(bytes.data(), UINT32_MAX);
	}
	SECTION("missing group") {
		migration::codec::PutLE32(bytes.data(), 2);
	}
	SECTION("ordinal outside group") {
		migration::codec::PutLE32(bytes.data() + 4, 1);
	}
	SECTION("maximum ordinal") {
		migration::codec::PutLE32(bytes.data() + 4, UINT32_MAX);
	}
	REQUIRE(core->db->Put(migration::ForegroundWriteOptions(true), key, bytes).ok());
	SnapshotCore snapshot(core);
	REQUIRE_THROWS(LookupPrimary(snapshot, nullptr, nullptr, table, 1, encoded_key));
}

TEST_CASE("Updating user columns does not stage primary index rewrites", "[rocks_original_primary_locator]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("original-primary-update");
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{10, 100}});
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
	TransactionCore transaction(core);
	transaction.statement = true;
	const auto target =
	    *LookupPrimary(*transaction.snapshot, nullptr, nullptr, table, 1, EncodePrimaryKey(int64_t(10)));
	DataChunk input;
	Rows(input, manager.GetBufferAllocator(), {{10, 101}});
	StageData(transaction, table, 1, MutationKind::UPDATE, input, BOTH, std::span<const RowTarget>(&target, 1));
	REQUIRE(transaction.pending.primary.empty());
	REQUIRE_FALSE(transaction.pending.deltas.empty());
}

TEST_CASE("Original Base page presence cannot be replaced by Delta coverage", "[rocks_base_directory_missing]") {
	using namespace domain_detail;
	uint32_t mode = 0;
	SECTION("automatic maintenance requires all original Base pages") {
	}
	SECTION("zero projection requires primary Base coverage") {
		mode = 1;
	}
	SECTION("complete Delta does not hide a missing projected Base column") {
		mode = 2;
	}
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("missing-original-base-" + std::to_string(mode));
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
		FlushBase(domain, table);
		if (mode == 2) {
			auto update = domain.Begin();
			const std::array<RowTarget, 2> targets {*update->Lookup(table, 1, EncodePrimaryKey(int64_t(1))),
			                                        *update->Lookup(table, 1, EncodePrimaryKey(int64_t(2)))};
			update->BeginStatement();
			DataChunk values;
			values.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
			{
				auto writer = FlatVector::Writer<int64_t>(values.data[0], 2);
				writer.WriteValue(100);
				writer.WriteValue(200);
			}
			update->Stage(table, 1, MutationKind::UPDATE, values, VALUE_ONLY, targets);
			update->FinishStatement();
			REQUIRE(Commit(*update).state == CommitState::COMMITTED);
		}
	}
	{
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		const auto key = ManifestKey(1, table, 1, 1);
		if (mode == 2) {
			auto entries = DecodeManifest(core->GetRequired(migration::ForegroundReadOptions(), key));
			entries[0].columns = {1};
			Check(core->db->Put(migration::ForegroundWriteOptions(true), key, EncodeManifest(entries)));
		} else {
			Check(core->db->Delete(migration::ForegroundWriteOptions(true), key));
		}
	}
	StorageDomain domain(fs, manager, root, 1);
	if (mode == 0) {
		auto maintenance = domain.Begin();
		maintenance->BeginStatement();
		REQUIRE_THROWS(maintenance->StageCompaction(table, 1, 1));
	} else {
		const auto snapshot = domain.CaptureSnapshot();
		if (mode == 1) {
			REQUIRE_THROWS(snapshot->Read(table, 1, 1, 0, 2, {}));
		} else {
			REQUIRE_THROWS(snapshot->Read(table, 1, 1, 0, 2, VALUE_ONLY));
		}
	}
}

TEST_CASE("Split Base pages preserve original logical lengths across column folds", "[rocks_base_directory_proof]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.base.page_rows = 3;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("split-original-page"), 1,
	                     options);
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	const auto table =
	    transaction->CreateTable({{{1, LogicalType::BIGINT, false}, {2, LogicalType::VARCHAR, true}}, 1, {1}});
	transaction->FinishStatement();
	transaction->BeginStatement();
	DataChunk input;
	input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR});
	{
		auto keys = FlatVector::Writer<int64_t>(input.data[0], 17);
		auto values = FlatVector::Writer<string_t>(input.data[1], 17);
		for (int64_t row = 0; row < 17; ++row) {
			keys.WriteValue(row + 1);
			if (row % 4 == 0) {
				values.WriteNull();
			} else {
				values.WriteValue(string_t("ab"));
			}
		}
	}
	transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	transaction->FinishStatement();
	REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	auto old = domain.CaptureSnapshot();
	REQUIRE(old->RowGroup(table, 1).pages[0].page_bytes == 203);
	REQUIRE(old->RowGroup(table, 1).pages[1].page_bytes == 163);
	REQUIRE(old->Read(table, 1, 1, 1, 1, VALUE_ONLY).data.GetValue(0, 0).GetValue<string>() == "ab");
	const auto target = *old->Lookup(table, 1, EncodePrimaryKey(int64_t(2)));
	auto update = domain.Begin();
	update->BeginStatement();
	DataChunk value;
	value.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR});
	FlatVector::Writer<string_t>(value.data[0], 1).WriteValue(string_t(string(100, 'x')));
	update->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
	update->FinishStatement();
	REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	auto maintenance = domain.Begin();
	maintenance->BeginStatement();
	REQUIRE(maintenance->StageCompaction(table, 1, 1).column_folds == 1);
	maintenance->FinishStatement();
	StorageSnapshot frozen(*maintenance);
	REQUIRE(frozen.RowGroup(table, 1).pages[1].page_bytes == 261);
	REQUIRE(frozen.Read(table, 1, 1, 1, 1, VALUE_ONLY).data.GetValue(0, 0).GetValue<string>() == string(100, 'x'));
	REQUIRE(Commit(*maintenance).state == CommitState::COMMITTED);
	const auto current = domain.CaptureSnapshot();
	REQUIRE(current->RowGroup(table, 1).bytes == 464);
	const auto actual = current->Read(table, 1, 1, 0, 17, BOTH);
	for (idx_t row = 0; row < 17; ++row) {
		REQUIRE(actual.data.GetValue(0, row).GetValue<int64_t>() == int64_t(row + 1));
		const auto value = actual.data.GetValue(1, row);
		if (row % 4 == 0) {
			REQUIRE(value.IsNull());
		} else {
			REQUIRE(value.GetValue<string>() == (row == 1 ? string(100, 'x') : "ab"));
		}
	}
	REQUIRE(old->Read(table, 1, 1, 1, 1, VALUE_ONLY).data.GetValue(0, 0).GetValue<string>() == "ab");
	REQUIRE(current->Read(table, 1, 1, 0, 17, {}).data.size() == 17);
}

TEST_CASE("Original page directories must agree with external Base metadata", "[rocks_base_directory_proof]") {
	using namespace domain_detail;
	using migration::codec::PutLE32;
	using migration::codec::PutLE64;
	uint32_t mode = 0;
	SECTION("projected value length mismatch") {
	}
	SECTION("zero projection still verifies primary page length") {
		mode = 1;
	}
	SECTION("forced rewrite rejects inconsistent input") {
		mode = 2;
	}
	SECTION("automatic clean maintenance rejects inconsistent input") {
		mode = 3;
	}
	SECTION("directory rows disagree with Base coverage") {
		mode = 4;
	}
	SECTION("unprojected corrupt value does not force payload or directory reads") {
		mode = 5;
	}
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("base-directory-proof-" + std::to_string(mode));
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{1, 10}, {2, std::nullopt}});
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	{
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		const auto key = RowGroupKey(1, table, 1, 1);
		auto bytes = core->GetRequired(migration::ForegroundReadOptions(), key);
		if (mode == 4) {
			PutLE32(bytes.data() + 12, 3);
			PutLE32(bytes.data() + 40 + 12, 3);
			PutLE32(bytes.data() + 60 + 12, 3);
		} else {
			const auto column = mode == 1 ? 0 : 1;
			PutLE32(bytes.data() + 40 + column * 20 + 16, 80);
			PutLE64(bytes.data() + 24, 161);
		}
		Check(core->db->Put(migration::ForegroundWriteOptions(true), key, bytes));
	}
	StorageDomain domain(fs, manager, root, 1);
	if (mode == 2 || mode == 3) {
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		CompactionOptions options;
		if (mode == 2) {
			options.mode = CompactionMode::kRewriteRows;
		}
		REQUIRE_THROWS(transaction->StageCompaction(table, 1, 1, options));
		REQUIRE_THROWS(transaction->FinishStatement());
	} else {
		auto snapshot = domain.CaptureSnapshot();
		if (mode == 1) {
			REQUIRE_THROWS(snapshot->Read(table, 1, 1, 0, 2, {}));
		} else if (mode == 5) {
			const std::array<uint32_t, 1> primary {1};
			const auto result = snapshot->Read(table, 1, 1, 0, 2, primary);
			REQUIRE(result.data.GetValue(0, 1).GetValue<int64_t>() == 2);
		} else {
			REQUIRE_THROWS(snapshot->Read(table, 1, 1, 0, 2, VALUE_ONLY));
		}
	}
}

TEST_CASE("Append persists the original canonical column page directory", "[rocks_original_group_directory]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("original-group-directory");
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk first;
		Rows(first, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
		insert->Stage(table, 1, MutationKind::INSERT, first, BOTH);
		DataChunk next;
		Rows(next, manager.GetBufferAllocator(), {{30, 3}});
		const std::array<uint32_t, 2> reversed {2, 1};
		insert->Stage(table, 1, MutationKind::INSERT, next, reversed);
		insert->FinishStatement();
		StorageSnapshot view(*insert);
		REQUIRE(view.RowGroup(table, 1).page_set_count == 2);
		REQUIRE(view.RowGroup(table, 1).pages.size() == 4);
		auto last = view.Read(table, 1, 1, 2, 1, BOTH);
		REQUIRE(last.data.GetValue(0, 0) == Value::BIGINT(3));
		REQUIRE(last.data.GetValue(1, 0) == Value::BIGINT(30));
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
	const auto bytes = core->GetRequired(migration::ForegroundReadOptions(), RowGroupKey(1, table, 1, 1));
	// Original descriptor: 40-byte header, two page sets with two 20-byte entries each.
	REQUIRE(bytes.size() == 120);
	REQUIRE(migration::codec::GetLE32(bytes.data()) == 0x59484731);
	REQUIRE(migration::codec::GetLE32(bytes.data() + 4) == 6);
	REQUIRE(migration::codec::GetLE32(bytes.data() + 8) == 1);
	REQUIRE(migration::codec::GetLE32(bytes.data() + 12) == 3);
	REQUIRE(migration::codec::GetLE32(bytes.data() + 16) == 2);
	REQUIRE(migration::codec::GetLE64(bytes.data() + 24) == 308);
	REQUIRE(migration::codec::GetLE32(bytes.data() + 32) == 4);
	for (uint32_t index = 0; index < 4; ++index) {
		const auto entry = bytes.data() + 40 + index * 20;
		REQUIRE(migration::codec::GetLE32(entry) == index % 2);
		REQUIRE(migration::codec::GetLE32(entry + 4) == index / 2);
		REQUIRE(migration::codec::GetLE32(entry + 8) == (index < 2 ? 0 : 2));
		REQUIRE(migration::codec::GetLE32(entry + 12) == (index < 2 ? 2 : 1));
		REQUIRE(migration::codec::GetLE32(entry + 16) == (index < 2 ? 81 : 73));
	}
	SnapshotCore snapshot(core);
	const auto group = snapshot.RowGroup(table, 1, 1);
	REQUIRE(group.page_set_count == 2);
	REQUIRE(group.pages.size() == 4);
	REQUIRE(group.bytes == 308);
}

TEST_CASE("Snapshots reject corrupt original group directories and admit their memory before decoding",
          "[rocks_original_group_directory]") {
	using namespace domain_detail;
	using migration::codec::PutLE32;
	using migration::codec::PutLE64;
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("original-directory-corruption");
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
	StorageOptions options;
	bool budget = false;
	auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, options, NativeDeltaOptions {});
	const auto key = RowGroupKey(1, table, 1, 1);
	auto bytes = core->GetRequired(migration::ForegroundReadOptions(), key);
	SECTION("truncated directory") {
		bytes.pop_back();
	}
	SECTION("oversized entry count") {
		PutLE32(bytes.data() + 32, UINT32_MAX);
	}
	SECTION("noncanonical page order") {
		PutLE32(bytes.data() + 44, 1);
	}
	SECTION("wrong group identity") {
		PutLE32(bytes.data() + 8, 2);
	}
	SECTION("column page alignment") {
		PutLE32(bytes.data() + 60 + 8, 1);
		PutLE32(bytes.data() + 60 + 12, 1);
	}
	SECTION("group byte total") {
		PutLE64(bytes.data() + 24, 1);
	}
	SECTION("group row continuity") {
		PutLE32(bytes.data() + 40 + 8, 1);
		PutLE32(bytes.data() + 40 + 12, 1);
	}
	SECTION("admission precedes directory allocation") {
		budget = true;
		core->options.max_metadata_bytes = 4096;
		bytes.resize(40 + 32 * 20, '\0');
		PutLE32(bytes.data() + 12, 16);
		PutLE32(bytes.data() + 16, 16);
		PutLE64(bytes.data() + 24, 16 * 146);
		PutLE32(bytes.data() + 32, 32);
		for (uint32_t index = 0; index < 32; ++index) {
			auto entry = bytes.data() + 40 + index * 20;
			PutLE32(entry, index % 2);
			PutLE32(entry + 4, index / 2);
			PutLE32(entry + 8, index / 2);
			PutLE32(entry + 12, 1);
			PutLE32(entry + 16, 73);
		}
	}
	REQUIRE(core->db->Put(migration::ForegroundWriteOptions(true), key, bytes).ok());
	SnapshotCore snapshot(core);
	snapshot.Table(table);
	const auto used = snapshot.metadata.used;
	const auto host = manager.GetUsedMemory();
	if (budget) {
		REQUIRE_THROWS_WITH(snapshot.RowGroup(table, 1, 1), Catch::Contains("budget"));
	} else {
		REQUIRE_THROWS(snapshot.RowGroup(table, 1, 1));
	}
	REQUIRE(snapshot.metadata.used == used);
	REQUIRE(manager.GetUsedMemory() == host);
}

TEST_CASE("Bitmap consumers reject corrupt persisted values before exposing rows and remain scoped",
          "[rocks_delete_bitmap_consumer]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("bitmap-corrupt-consumer");
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain, true);
	}
	StorageOptions options;
	options.max_metadata_bytes = 1024;
	auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, options, NativeDeltaOptions {});
	migration::DeleteBitmap bad(2, 8192);
	SECTION("wrong group envelope") {
	}
	SECTION("row outside the consumer bound") {
		bad = migration::DeleteBitmap(1, 8192);
		const std::array<uint32_t, 1> positions {2};
		REQUIRE(bad.AddDeleted(positions).ok());
	}
	SECTION("encoded input exceeds the request budget") {
		bad = migration::DeleteBitmap(1, 8192);
		vector<uint32_t> positions;
		for (uint32_t row = 0; row < 8192; row += 2) {
			positions.push_back(row);
		}
		REQUIRE(bad.AddDeleted(positions).ok());
	}
	const auto encoded = migration::codec::EncodeDeleteBitmap(bad);
	REQUIRE(core->db->Put({}, BitmapKey(1, table, 1, 1), encoded).ok());
	SnapshotCore snapshot(core);
	const auto baseline = manager.GetUsedMemory();
	{
		Reservation retained(manager, 1024);
		REQUIRE_THROWS(ReadDeleted(snapshot, nullptr, table, 1, {1, 2, 2048}, retained));
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
	{
		Reservation retained(manager, 1024);
		auto untouched = ReadDeleted(snapshot, nullptr, table, 2, {1, 2, 2048}, retained);
		REQUIRE(untouched.cardinality() == 0);
	}
}

TEST_CASE("Committed deletes persist the original bitmap and merge debt in the catalog atomic domain",
          "[rocks_delete_bitmap_consumer]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("original-delete-consumer");
	StorageOptions options;
	options.bitmap_merge_max_operands = 1;
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		table = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{10, 100}, {20, 200}, {30, 300}, {40, 400}});
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		auto before = domain.CaptureSnapshot();
		auto rows = before->Read(table, 1, 1, 0, 4, BOTH, true);
		const std::array<RowTarget, 2> targets {rows.targets[1], rows.targets[2]};
		auto remove = domain.Begin();
		remove->BeginStatement();
		DataChunk empty;
		remove->Stage(table, 1, MutationKind::DELETE, empty, {}, targets);
		remove->FinishStatement();
		REQUIRE(remove->Read(table, 1, 1, 0, 4, BOTH).data.size() == 2);
		REQUIRE(before->Read(table, 1, 1, 0, 4, BOTH).data.size() == 4);
		REQUIRE(Commit(*remove).state == CommitState::COMMITTED);
		REQUIRE(before->Read(table, 1, 1, 0, 4, BOTH).data.size() == 4);
	}
	using namespace domain_detail;
	auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
	const auto prefix = EncodeNamespace({KeyDomain::DELETE, 1, table, 1});
	std::string bytes;
	const auto status = core->db->Get({}, prefix + migration::codec::DeleteBitmapKey(1), &bytes);
	REQUIRE(status.ok());
	auto bitmap = migration::codec::DecodeDeleteBitmap(bytes, 1, 4);
	REQUIRE(bitmap.ok());
	REQUIRE(bitmap.value().cardinality() == 2);
	REQUIRE(bitmap.value().Contains(1));
	REQUIRE(bitmap.value().Contains(2));
	REQUIRE(core->db->Get({}, prefix + migration::codec::MergeDebtKey(1), &bytes).ok());
	auto debt = migration::codec::DecodeMergeDebt(bytes, 1);
	REQUIRE(debt.ok());
	REQUIRE(debt.value().chain_inputs == 1);
	const auto bounds = NamespaceRange({KeyDomain::DELETE, 1, table, 1});
	std::unique_ptr<rocksdb::Iterator> iterator(core->db->NewIterator({}));
	idx_t records = 0;
	for (iterator->Seek(bounds.lower); iterator->Valid() && iterator->key().ToStringView() < bounds.upper;
	     iterator->Next()) {
		++records;
	}
	REQUIRE(iterator->status().ok());
	REQUIRE(records == 2);
	iterator.reset();
	core.reset();
	for (idx_t phase = 0; phase < 2; ++phase) {
		{
			StorageDomain domain(fs, manager, root, 1);
			auto remove = domain.Begin();
			auto before = domain.CaptureSnapshot();
			const auto target = before->Lookup(table, 1, EncodePrimaryKey(int64_t(phase ? 40 : 10)));
			REQUIRE(target);
			remove->BeginStatement();
			DataChunk empty;
			const std::array<RowTarget, 1> selected {*target};
			remove->Stage(table, 1, MutationKind::DELETE, empty, {}, selected);
			remove->FinishStatement();
			StorageSnapshot fixed(*remove);
			REQUIRE(fixed.Read(table, 1, 1, 0, 4, BOTH).data.size() == 1 - phase);
			REQUIRE(Commit(*remove).state == CommitState::COMMITTED);
			REQUIRE(before->Read(table, 1, 1, 0, 4, BOTH).data.size() == 2 - phase);
			REQUIRE(fixed.Read(table, 1, 1, 0, 4, BOTH).data.size() == 1 - phase);
		}
		core = make_shared_ptr<DomainCore>(fs, manager, root, 1, options, NativeDeltaOptions {});
		REQUIRE(core->db->Get({}, prefix + migration::codec::DeleteBitmapKey(1), &bytes).ok());
		bitmap = migration::codec::DecodeDeleteBitmap(bytes, 1, 4);
		REQUIRE(bitmap.ok());
		REQUIRE(bitmap.value().cardinality() == 3 + phase);
		REQUIRE(core->db->Get({}, prefix + migration::codec::MergeDebtKey(1), &bytes).ok());
		debt = migration::codec::DecodeMergeDebt(bytes, 1);
		REQUIRE(debt.ok());
		REQUIRE(debt.value().operands == (phase ? 0 : 1));
		REQUIRE(debt.value().chain_inputs == (phase ? 1 : 2));
		core.reset();
	}
}

TEST_CASE("Full rowgroups seal and new inserts use independent ordinal spaces", "[rocks_rowgroups]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = STANDARD_VECTOR_SIZE;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("groups-base"), 1, options);
	const auto table = Seed(domain);
	{
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		DataChunk input;
		input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::BIGINT});
		for (idx_t column = 0; column < 2; ++column) {
			auto writer = FlatVector::Writer<int64_t>(input.data[column], STANDARD_VECTOR_SIZE);
			for (idx_t row = 0; row < STANDARD_VECTOR_SIZE; ++row) {
				writer.WriteValue(int64_t(row * (column ? 10 : 1)));
			}
		}
		transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		transaction->FinishStatement();
		REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	}
	auto before = domain.CaptureSnapshot();
	{
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{STANDARD_VECTOR_SIZE, 777}});
		transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		transaction->FinishStatement();
		REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	}
	auto snapshot = domain.CaptureSnapshot();
	const auto first = snapshot->Lookup(table, 1, EncodePrimaryKey(int64_t(0)));
	const auto next = snapshot->Lookup(table, 1, EncodePrimaryKey(int64_t(STANDARD_VECTOR_SIZE)));
	REQUIRE(first);
	REQUIRE(next);
	REQUIRE(first->location.row_group_id != next->location.row_group_id);
	REQUIRE(first->location.ordinal == 0);
	REQUIRE(next->location.ordinal == 0);
	REQUIRE(snapshot->RowGroups(table, 1).size() == 2);
	REQUIRE(snapshot->RowGroup(table, 1, first->location.row_group_id).sealed);
	REQUIRE_FALSE(snapshot->RowGroup(table, 1, next->location.row_group_id).sealed);
	REQUIRE_FALSE(before->Lookup(table, 1, EncodePrimaryKey(int64_t(STANDARD_VECTOR_SIZE))));
	REQUIRE(snapshot->Read(table, 1, next->location.row_group_id, 0, 1, BOTH)
	            .data.data[1]
	            .Values<int64_t>()[0]
	            .GetValue() == 777);
	{
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{0, 11}, {STANDARD_VECTOR_SIZE, 22}});
		const vector<RowTarget> targets {*first, *next};
		transaction->Stage(table, 1, MutationKind::UPDATE, input, BOTH, targets);
		transaction->FinishStatement();
		REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	}
	auto updated = domain.CaptureSnapshot();
	REQUIRE(updated->Read(table, 1, first->location.row_group_id, 0, 1, BOTH)
	            .data.data[1]
	            .Values<int64_t>()[0]
	            .GetValue() == 11);
	REQUIRE(
	    updated->Read(table, 1, next->location.row_group_id, 0, 1, BOTH).data.data[1].Values<int64_t>()[0].GetValue() ==
	    22);
	REQUIRE(
	    before->Read(table, 1, first->location.row_group_id, 0, 1, BOTH).data.data[1].Values<int64_t>()[0].GetValue() ==
	    0);
}

TEST_CASE("An oversized input batch remains whole in an empty rowgroup and private until commit", "[rocks_rowgroups]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 2;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("split-base"), 1, options);
	const auto table = Seed(domain);
	auto old = domain.CaptureSnapshot();
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	DataChunk input;
	Rows(input, manager.GetBufferAllocator(), {{1, 10}, {2, 20}, {3, 30}, {4, 40}, {5, 50}});
	transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	transaction->FinishStatement();
	{
		StorageSnapshot view(*transaction);
		REQUIRE(view.RowGroups(table, 1).size() == 1);
		REQUIRE(view.RowGroup(table, 1).row_count == 5);
		REQUIRE(view.RowGroup(table, 1).sealed);
		REQUIRE(domain.CaptureSnapshot()->RowGroups(table, 1).empty());
	}
	REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	auto snapshot = domain.CaptureSnapshot();
	const auto ids = snapshot->RowGroups(table, 1);
	REQUIRE(ids.size() == 1);
	idx_t count = 0;
	int64_t sum = 0;
	for (auto id : ids) {
		const auto group = snapshot->RowGroup(table, 1, id);
		auto batch = snapshot->Read(table, 1, id, 0, group.row_count, BOTH, true);
		for (auto entry : batch.data.data[1].Values<int64_t>()) {
			sum += entry.GetValue();
		}
		for (const auto &target : batch.targets) {
			REQUIRE(target.location.row_group_id == id);
			REQUIRE(target.location.ordinal < 5);
			++count;
		}
	}
	REQUIRE(count == 5);
	REQUIRE(sum == 150);
	REQUIRE(old->RowGroups(table, 1).empty());
}

TEST_CASE("Original unpublished group allocation rolls back while committed IDs remain stable across reopen",
          "[rocks_rowgroups]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("group-id-reopen");
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	RowGroupId abandoned;
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		table = Seed(domain);
		for (idx_t attempt = 0; attempt < 2; ++attempt) {
			auto transaction = domain.Begin();
			transaction->BeginStatement();
			DataChunk input;
			Rows(input, manager.GetBufferAllocator(), {{int64_t(attempt), 10}});
			transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH);
			transaction->FinishStatement();
			if (attempt == 0) {
				REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
			} else {
				abandoned = transaction->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location.row_group_id;
				transaction->Rollback();
			}
		}
	}
	StorageDomain domain(fs, manager, root, 1, options);
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	DataChunk input;
	Rows(input, manager.GetBufferAllocator(), {{1, 20}});
	transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	transaction->FinishStatement();
	const auto current = transaction->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
	REQUIRE(current);
	REQUIRE(current->location.row_group_id == abandoned);
	REQUIRE(current->location.row_group_id == 2);
	REQUIRE(current->location.ordinal == 0);
	REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	REQUIRE(domain.CaptureSnapshot()->RowGroups(table, 1).size() == 2);
	REQUIRE(domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(0)))->location.row_group_id == 1);
	REQUIRE(domain.CaptureSnapshot()->TabletHead(table, 1).next_group_id == 3);
	REQUIRE(domain.CaptureSnapshot()->TabletHead(table, 1).next_row_id == 2);
	REQUIRE(domain.CaptureSnapshot()->TabletHead(table, 1).publication_revision == 2);
}

TEST_CASE("DROP uses bounded range tombstones for a populated Delta table", "[rocks_drop_reclamation]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("drop-delta-range"), 1);
	const auto table = Seed(domain);
	{
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::BIGINT}, 4096);
		for (idx_t column = 0; column < 2; ++column) {
			auto writer = FlatVector::Writer<int64_t>(input.data[column], 4096);
			for (idx_t row = 0; row < 4096; ++row) {
				writer.WriteValue(int64_t(row * (column ? 10 : 1)));
			}
		}
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	auto old = domain.CaptureSnapshot();
	{
		auto dropping = domain.Begin();
		dropping->BeginStatement();
		dropping->DropTable(table);
		dropping->FinishStatement();
		auto prepared = dropping->PrepareCommit();
		REQUIRE(prepared->Metrics().mutation_count <= 12);
		REQUIRE(prepared->Metrics().serialized_bytes <= 2048);
		REQUIRE(dropping->Commit(*prepared).state == CommitState::COMMITTED);
	}
	REQUIRE(old->Read(table, 1, 1, 4095, 1, BOTH).data.data[1].Values<int64_t>()[0].GetValue() == 40950);
	REQUIRE(domain.CaptureSnapshot()->Tables().empty());
	REQUIRE(domain.Reclaim(1) == 0);
}

TEST_CASE("Create insert and DROP discard unpublished pending Base owners in one transaction",
          "[rocks_drop_reclamation]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("create-base-drop");
	StorageDomain domain(fs, manager, root, 1);
	{
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		const auto table = transaction->CreateTable(Definition());
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{1, 10}});
		transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		transaction->FinishStatement();
		REQUIRE(transaction->BaseFiles(table, 1).empty());
		transaction->BeginStatement();
		transaction->DropTable(table);
		transaction->FinishStatement();
		REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	}
	REQUIRE_FALSE(fs.DirectoryExists(fs.JoinPath(root, "base")));
	REQUIRE(domain.CaptureSnapshot()->Tables().empty());
	REQUIRE(domain.Reclaim() == 0);
}

TEST_CASE("Dropped manifest conversion and file cleanup progress in bounded calls", "[rocks_drop_reclamation]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("drop-bounded-manifest");
	StorageDomain domain(fs, manager, root, 1);
	const auto table = Seed(domain);
	vector<BaseFileRef> files;
	for (int64_t key = 1; key <= 3; ++key) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{key, key * 10}});
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		FlushBase(domain, table);
		files.push_back(domain.CaptureSnapshot()->BaseFiles(table, 1, uint64_t(key)).at(0));
	}
	{
		auto dropping = domain.Begin();
		dropping->BeginStatement();
		dropping->DropTable(table);
		dropping->FinishStatement();
		REQUIRE(Commit(*dropping).state == CommitState::COMMITTED);
	}
	idx_t reclaimed = 0;
	for (idx_t attempt = 0; attempt < 8; ++attempt) {
		const auto completed = domain.Reclaim(1);
		REQUIRE(completed <= 1);
		reclaimed += completed;
	}
	REQUIRE(reclaimed == 3);
	for (const auto &file : files) {
		REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, file.relative_locator)));
	}
}

TEST_CASE("DROP reclaims table namespaces and files while old and private snapshots remain valid",
          "[rocks_drop_reclamation]") {
	using namespace duckdb::rocks_storage::domain_detail;
	uint32_t mode = 0;
	SECTION("commit") {
	}
	SECTION("rollback") {
		mode = 1;
	}
	SECTION("row rewrite rejects stale DROP then a fresh DROP retires its output") {
		mode = 2;
	}
	SECTION("private Base followed by DROP") {
		mode = 3;
	}
	SECTION("private snapshot survives DROP") {
		mode = 4;
	}
	SECTION("concurrent user write rejects DROP") {
		mode = 5;
	}
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &allocator = manager.GetBufferAllocator();
	const auto root = TestCreatePath("drop-reclaim-" + std::to_string(mode));
	TableId table, keep;
	BaseFileRef original, secondary;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain, true);
		keep = Seed(domain);
		{
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk base, delta, other;
			Rows(base, allocator, {{1, 10}, {2, 20}});
			Rows(delta, allocator, {{3, 30}, {4, 40}});
			Rows(other, allocator, {{9, 90}});
			insert->Stage(table, 1, MutationKind::INSERT, base, BOTH);
			insert->Stage(table, 2, MutationKind::INSERT, delta, BOTH);
			insert->Stage(keep, 1, MutationKind::INSERT, other, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		{
			auto update = domain.Begin();
			const auto first = *update->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
			const auto second = *update->Lookup(table, 1, EncodePrimaryKey(int64_t(2)));
			update->BeginStatement();
			DataChunk value, empty;
			value.Initialize(allocator, {LogicalType::BIGINT});
			FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(100);
			update->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&first, 1});
			update->Stage(table, 1, MutationKind::DELETE, empty, {}, {&second, 1});
			update->FinishStatement();
			REQUIRE(Commit(*update).state == CommitState::COMMITTED);
		}
		FlushBase(domain, table, 1);
		FlushBase(domain, table, 2);
		FlushBase(domain, keep, 1);
		original = domain.CaptureSnapshot()->BaseFiles(table, 1)[0];
		secondary = domain.CaptureSnapshot()->BaseFiles(table, 2)[0];
		auto old = domain.CaptureSnapshot();
		unique_ptr<StorageSnapshot> private_view;
		{
			auto dropping = domain.Begin();
			if (mode == 3 || mode == 4) {
				dropping->BeginStatement();
				DataChunk extra;
				Rows(extra, allocator, {{5, 50}});
				dropping->Stage(table, 1, MutationKind::INSERT, extra, BOTH);
				dropping->FinishStatement();
				REQUIRE(dropping->BaseFiles(table, 1, 2).empty());
				if (mode == 4) {
					private_view = make_uniq<StorageSnapshot>(*dropping);
				}
			}
			dropping->BeginStatement();
			dropping->DropTable(table);
			dropping->FinishStatement();
			if (mode == 1) {
				dropping->Rollback();
			} else {
				auto prepared = dropping->PrepareCommit();
				if (mode == 2) {
					auto maintenance = domain.Begin();
					maintenance->BeginStatement();
					maintenance->StageCompaction(table, 1, 1, CompactionOptions {CompactionMode::kRewriteRows});
					maintenance->FinishStatement();
					REQUIRE(Commit(*maintenance).state == CommitState::COMMITTED);
				}
				if (mode == 5) {
					auto concurrent = domain.Begin();
					const auto target = *concurrent->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
					concurrent->BeginStatement();
					DataChunk value;
					value.Initialize(allocator, {LogicalType::BIGINT});
					FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(200);
					concurrent->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
					concurrent->FinishStatement();
					REQUIRE(Commit(*concurrent).state == CommitState::COMMITTED);
				}
				REQUIRE(dropping->Commit(*prepared).state ==
				        (mode == 2 || mode == 5 ? CommitState::REJECTED : CommitState::COMMITTED));
				if (mode == 2) {
					const auto live = domain.CaptureSnapshot();
					REQUIRE(live->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location.row_group_id != 1);
					auto fresh = domain.Begin();
					fresh->BeginStatement();
					fresh->DropTable(table);
					fresh->FinishStatement();
					REQUIRE(Commit(*fresh).state == CommitState::COMMITTED);
				}
			}
		}
		REQUIRE(domain.Reclaim() == 0);
		REQUIRE(old->Read(table, 1, 1, 0, 2, BOTH).data.data[1].Values<int64_t>()[0].GetValue() == 100);
		REQUIRE(old->Lookup(table, 2, EncodePrimaryKey(int64_t(3))).has_value());
		REQUIRE(domain.CaptureSnapshot()->Read(keep, 1, 1, 0, 1, BOTH).data.data[1].Values<int64_t>()[0].GetValue() ==
		        90);
		old.reset();
		if (mode == 4) {
			REQUIRE(domain.Reclaim() == 0);
			REQUIRE(private_view->Read(table, 1, 1, 0, 2, BOTH).data.size() == 1);
			REQUIRE(private_view->Read(table, 1, 2, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 50);
			private_view.reset();
		}
		REQUIRE(domain.Reclaim() == (mode == 1 || mode == 5 ? 0 : mode == 2 ? 3 : 2));
		REQUIRE(fs.FileExists(fs.JoinPath(root, original.relative_locator)) == (mode == 1 || mode == 5));
		REQUIRE(fs.FileExists(fs.JoinPath(root, secondary.relative_locator)) == (mode == 1 || mode == 5));
	}
	auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
	for (auto kind : {KeyDomain::PRIMARY_KEY, KeyDomain::DELTA, KeyDomain::DELETE, KeyDomain::ROW_GROUP_INDEX,
	                  KeyDomain::MANIFEST}) {
		idx_t keys = 0;
		for (auto tablet : {TabletId(1), TabletId(2)}) {
			const auto range = NamespaceRange({kind, 1, table, tablet});
			rocksdb::Slice lower(range.lower), upper(range.upper);
			rocksdb::ReadOptions reads;
			reads.iterate_lower_bound = &lower;
			reads.iterate_upper_bound = &upper;
			std::unique_ptr<rocksdb::Iterator> iterator(core->db->NewIterator(reads));
			for (iterator->SeekToFirst(); iterator->Valid(); iterator->Next()) {
				++keys;
			}
			Check(iterator->status());
		}
		CAPTURE(kind, keys);
		REQUIRE((keys > 0) == (mode == 1 || mode == 5));
	}
}

TEST_CASE("Reclamation checks pins current references and replay after file removal", "[rocks_reclamation]") {
	using namespace duckdb::rocks_storage::domain_detail;
	uint32_t mode = 0;
	SECTION("pin without an old snapshot") {
	}
	SECTION("retirement record still referenced by the current manifest") {
		mode = 1;
	}
	SECTION("missing unrelated current Base does not block safe target reclamation") {
		mode = 2;
	}
	SECTION("replay after physical deletion before record cleanup") {
		mode = 3;
	}
	SECTION("read only domain") {
		mode = 4;
	}
	SECTION("future retirement version") {
		mode = 5;
	}
	SECTION("retirement record has a different table from the physical file") {
		mode = 6;
	}
	SECTION("unrelated corrupt manifest is diagnosed by reads rather than target reclamation") {
		mode = 7;
	}
	SECTION("corrupt target scope manifest prevents reclamation") {
		mode = 8;
	}
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("reclamation-guards-" + std::to_string(mode));
	BaseFileRef old_file, live_file;
	RowGroupId live_group = 0;
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
		{
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk input;
			Rows(input, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
			insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		FlushBase(domain, table);
		old_file = domain.CaptureSnapshot()->BaseFiles(table, 1)[0];
		{
			auto maintenance = domain.Begin();
			maintenance->BeginStatement();
			maintenance->StageCompaction(table, 1, 1, CompactionOptions {CompactionMode::kRewriteRows});
			maintenance->FinishStatement();
			REQUIRE(Commit(*maintenance).state == CommitState::COMMITTED);
		}
		auto view = domain.CaptureSnapshot();
		live_group = view->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location.row_group_id;
		live_file = view->BaseFiles(table, 1, live_group)[0];
	}
	StorageOptions options;
	options.read_only = mode == 4;
	auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, options, NativeDeltaOptions {});
	if (mode == 0) {
		auto pin = make_shared_ptr<FilePin>();
		core->pins[old_file.object_id] = pin;
		REQUIRE(ReclaimFiles(core, 1) == 0);
		REQUIRE(fs.FileExists(fs.JoinPath(root, old_file.relative_locator)));
		pin.reset();
		REQUIRE(ReclaimFiles(core, 1) == 1);
	} else if (mode == 1 || mode == 5 || mode == 6) {
		if (mode != 5) {
			REQUIRE(ReclaimFiles(core, 1) == 1);
		}
		auto file = mode == 5 ? old_file : live_file;
		if (mode == 6) {
			file.table_id += 100;
		}
		rocksdb::WriteBatch batch;
		const auto current_version = DecodeSnapshot(core->GetRequired({}, Key(KeyDomain::CATALOG, 1))).commit_version;
		Check(batch.Put(RetiredBaseKey(1, file.object_id),
		                EncodeRetiredBase({file,
		                                   1,
		                                   {mode == 5 ? RowGroupId(1) : live_group, 2},
		                                   mode == 5 ? current_version + 1 : current_version})));
		if (mode == 1) {
			Check(batch.Put(BaseReferenceKey(1, file.object_id),
			                EncodeBaseReferences({file, 1, 0, BaseFileLevel::L0, 1})));
		}
		Check(core->Write(batch));
		REQUIRE_THROWS(ReclaimFiles(core, 64));
		REQUIRE(fs.FileExists(fs.JoinPath(root, file.relative_locator)));
	} else if (mode == 2) {
		fs.RemoveFile(fs.JoinPath(root, live_file.relative_locator));
		REQUIRE(ReclaimFiles(core, 64) == 1);
		REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, old_file.relative_locator)));
		SnapshotCore current(core);
		Reservation metadata(manager, core->options.max_metadata_bytes);
		StorageReadBatch data;
		REQUIRE_THROWS(ReadData(current, nullptr, current.Table(table), 1, current.RowGroup(table, 1, live_group), 0, 2,
		                        BOTH, false, data, metadata));
	} else if (mode == 3) {
		fs.RemoveFile(fs.JoinPath(root, old_file.relative_locator));
		REQUIRE(ReclaimFiles(core, 64) == 1);
		REQUIRE(ReclaimFiles(core, 64) == 0);
	} else if (mode == 7 || mode == 8) {
		rocksdb::WriteBatch invalid;
		Check(invalid.Put(ManifestKey(1, table, 1, mode == 7 ? live_group : RowGroupId(1)), "corrupt"));
		Check(core->Write(invalid));
		if (mode == 7) {
			REQUIRE(ReclaimFiles(core, 64) == 1);
			REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, old_file.relative_locator)));
			SnapshotCore current(core);
			Reservation metadata(manager, core->options.max_metadata_bytes);
			StorageReadBatch data;
			REQUIRE_THROWS(ReadData(current, nullptr, current.Table(table), 1, current.RowGroup(table, 1, live_group),
			                        0, 2, BOTH, false, data, metadata));
		} else {
			REQUIRE_THROWS(ReclaimFiles(core, 64));
			REQUIRE(fs.FileExists(fs.JoinPath(root, old_file.relative_locator)));
		}
	} else {
		REQUIRE_THROWS(ReclaimFiles(core, 64));
		REQUIRE(core->write_attempts == 0);
		REQUIRE(fs.FileExists(fs.JoinPath(root, old_file.relative_locator)));
	}
	if (mode != 2) {
		BaseSegmentReader reader(fs, manager, root, live_file, {live_group, 2}, {{2, LogicalType::BIGINT}});
		DataChunk data;
		reader.ReadRange(0, 2, data);
		REQUIRE(data.data[0].Values<int64_t>()[1].GetValue() == 20);
	}
}

TEST_CASE("Column folds retain PK locations and retire complete sources behind lazy snapshots", "[rocks_reclamation]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("retired-base-coverage");
	TableId table;
	vector<BaseFileRef> retired;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
		{
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk input;
			Rows(input, manager.GetBufferAllocator(),
			     {{1, 10}, {2, 20}, {3, 30}, {4, 40}, {5, 50}, {6, 60}, {7, 70}, {8, 80}});
			insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		FlushBase(domain, table);
		auto old = domain.CaptureSnapshot();
		const auto original = old->BaseFiles(table, 1)[0];
		auto update = [&](int64_t id, int64_t value) {
			auto writer = domain.Begin();
			const auto target = *writer->Lookup(table, 1, EncodePrimaryKey(id));
			writer->BeginStatement();
			DataChunk data;
			data.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
			FlatVector::Writer<int64_t>(data.data[0], 1).WriteValue(value);
			writer->Stage(table, 1, MutationKind::UPDATE, data, VALUE_ONLY, {&target, 1});
			writer->FinishStatement();
			REQUIRE(Commit(*writer).state == CommitState::COMMITTED);
		};
		auto compact = [&](CompactionMode mode) {
			auto maintenance = domain.Begin();
			maintenance->BeginStatement();
			maintenance->StageCompaction(table, 1, 1, CompactionOptions {mode});
			maintenance->FinishStatement();
			REQUIRE(Commit(*maintenance).state == CommitState::COMMITTED);
		};
		update(8, 800);
		compact(CompactionMode::kAutomatic);
		auto middle = domain.CaptureSnapshot();
		retired = middle->BaseFiles(table, 1);
		REQUIRE(retired.size() == 1);
		REQUIRE_FALSE(retired[0] == original);
		retired.push_back(original);
		update(7, 700);
		compact(CompactionMode::kAutomatic);
		{
			auto current = domain.CaptureSnapshot();
			const auto files = current->BaseFiles(table, 1);
			REQUIRE(files.size() == 1);
			REQUIRE_FALSE(files[0] == original);
			retired.push_back(files[0]);
		}
		compact(CompactionMode::kRewriteRows);
		auto current = domain.CaptureSnapshot();
		const auto group = current->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location.row_group_id;
		REQUIRE(group != 1);
		REQUIRE(current->BaseFiles(table, 1, group).size() == 1);
		REQUIRE(domain.Reclaim() == 0);
		REQUIRE(old->Read(table, 1, 1, 0, 8, BOTH).data.GetValue(1, 7).GetValue<int64_t>() == 80);
		old.reset();
		REQUIRE(domain.Reclaim() == 1);
		REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, original.relative_locator)));
		REQUIRE(middle->Read(table, 1, 1, 0, 8, BOTH).data.GetValue(1, 7).GetValue<int64_t>() == 800);
		middle.reset();
		string foreign = "unmanaged fixture bytes";
		auto file = fs.OpenFile(fs.JoinPath(root, BaseObjectLocator(65535)),
		                        FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE);
		fs.Write(*file, foreign.data(), foreign.size(), 0);
		file->Sync();
	}
	StorageDomain reopened(fs, manager, root, 1);
	idx_t reclaimed = reopened.Reclaim(1);
	REQUIRE(reclaimed == 1);
	for (idx_t attempt = 0; attempt < 8; ++attempt)
		reclaimed += reopened.Reclaim(1);
	REQUIRE(reclaimed == 2);
	for (const auto &file : retired)
		REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, file.relative_locator)));
	auto view = reopened.CaptureSnapshot();
	const auto group = view->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location.row_group_id;
	const auto result = view->Read(table, 1, group, 0, 8, BOTH);
	REQUIRE(result.data.size() == 8);
	REQUIRE(result.data.GetValue(1, 6).GetValue<int64_t>() == 700);
	REQUIRE(result.data.GetValue(1, 7).GetValue<int64_t>() == 800);
	REQUIRE(reopened.Reclaim() == 0);
	auto foreign_file = fs.OpenFile(fs.JoinPath(root, BaseObjectLocator(65535)), FileFlags::FILE_FLAGS_READ);
	string foreign(23, '\0');
	REQUIRE(foreign_file->GetFileSize() == int64_t(foreign.size()));
	foreign_file->Read(foreign.data(), foreign.size(), 0);
	REQUIRE(foreign == "unmanaged fixture bytes");
}

TEST_CASE("Column compaction publishes atomically without overwriting newer writes", "[rocks_compaction]") {
	uint32_t mode = 0;
	SECTION("publish and reopen") {
	}
	SECTION("new Delta update survives") {
		mode = 1;
	}
	SECTION("new pending RG rejects stale preparation") {
		mode = 2;
	}
	SECTION("another compaction rejects stale preparation") {
		mode = 3;
	}
	SECTION("rollback keeps the original manifest and Delta") {
		mode = 4;
	}
	SECTION("ordinary prepared Base writer cannot overwrite a newer compaction") {
		mode = 5;
	}
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &allocator = manager.GetBufferAllocator();
	const auto root = TestCreatePath("compaction-publish-" + std::to_string(mode));
	TableId table;
	{
		StorageOptions options;
		options.delta_rows_per_range = 4;
		StorageDomain domain(fs, manager, root, 1, options);
		table = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		Rows(input, allocator, {{1, 10}, {2, 20}, {3, 30}, {4, 40}, {5, 50}, {6, 60}});
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		auto original = domain.CaptureSnapshot();
		auto rows = original->Read(table, 1, 1, 0, 6, BOTH, true);
		auto update = domain.Begin();
		update->BeginStatement();
		DataChunk value;
		value.Initialize(allocator, {LogicalType::BIGINT});
		FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(100);
		update->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {rows.targets.data(), 1});
		DataChunk empty;
		update->Stage(table, 1, MutationKind::DELETE, empty, {}, {rows.targets.data() + 1, 1});
		FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(500);
		update->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {rows.targets.data() + 4, 1});
		update->FinishStatement();
		REQUIRE(Commit(*update).state == CommitState::COMMITTED);
		FlushBase(domain, table);
		auto before = domain.CaptureSnapshot();
		const auto old_file = before->BaseFiles(table, 1)[0];
		auto maintenance = domain.Begin();
		maintenance->BeginStatement();
		maintenance->StageCompaction(table, 1, 1, CompactionOptions {CompactionMode::kRewriteRows});
		maintenance->FinishStatement();
		auto prepared = maintenance->PrepareCommit();
		unique_ptr<StorageTransaction> older_writer;
		unique_ptr<PreparedCommit> older_prepared;
		if (mode == 5) {
			older_writer = domain.Begin();
			older_writer->BeginStatement();
			DataChunk extra;
			Rows(extra, allocator, {{7, 70}});
			older_writer->Stage(table, 1, MutationKind::INSERT, extra, BOTH);
			older_writer->FinishStatement();
			older_prepared = older_writer->PrepareCommit();
		}
		if (mode == 1 || mode == 2) {
			auto concurrent = domain.Begin();
			concurrent->BeginStatement();
			FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(200);
			concurrent->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {rows.targets.data(), 1});
			DataChunk extra;
			Rows(extra, allocator, {{7, 70}});
			if (mode == 2) {
				concurrent->Stage(table, 1, MutationKind::INSERT, extra, BOTH);
			}
			concurrent->FinishStatement();
			REQUIRE(Commit(*concurrent).state == CommitState::COMMITTED);
		}
		if (mode == 3) {
			auto concurrent = domain.Begin();
			concurrent->BeginStatement();
			concurrent->StageCompaction(table, 1, 1, CompactionOptions {CompactionMode::kRewriteRows});
			concurrent->FinishStatement();
			REQUIRE(Commit(*concurrent).state == CommitState::COMMITTED);
		}
		if (mode == 4) {
			maintenance->Rollback();
		} else {
			const auto outcome = maintenance->Commit(*prepared);
			REQUIRE(outcome.state ==
			        (mode == 1 || mode == 2 || mode == 3 ? CommitState::REJECTED : CommitState::COMMITTED));
		}
		if (mode == 5) {
			REQUIRE(older_writer->Commit(*older_prepared).state == CommitState::REJECTED);
		}
		auto current = domain.CaptureSnapshot();
		const auto location = current->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location;
		const bool rewritten = mode == 0 || mode == 3 || mode == 5;
		REQUIRE((location.row_group_id != 1) == rewritten);
		const auto info = current->RowGroup(table, 1, location.row_group_id);
		REQUIRE(info.row_count == (rewritten ? 5 : 6));
		auto result = current->Read(table, 1, location.row_group_id, 0, info.row_count, BOTH, true);
		REQUIRE(result.data.size() == 5);
		if (mode == 2) {
			const auto appended = *current->Lookup(table, 1, EncodePrimaryKey(int64_t(7)));
			REQUIRE(appended.location.row_group_id != 1);
			REQUIRE(current->Read(table, 1, appended.location.row_group_id, 0, 1, BOTH)
			            .data.GetValue(1, 0)
			            .GetValue<int64_t>() == 70);
		}
		REQUIRE(result.data.GetValue(0, 0).GetValue<int64_t>() == 1);
		REQUIRE(result.data.GetValue(0, 1).GetValue<int64_t>() == 3);
		REQUIRE(result.data.GetValue(1, 0).GetValue<int64_t>() == (mode == 1 || mode == 2 ? 200 : 100));
		REQUIRE(result.targets[1].identity == rows.targets[2].identity);
		REQUIRE(result.targets[1].location.ordinal == (rewritten ? 1 : 2));
		REQUIRE(current->Lookup(table, 1, result.targets[1].identity.encoded_primary_key)->location ==
		        result.targets[1].location);
		REQUIRE(fs.FileExists(fs.JoinPath(root, old_file.relative_locator)));
		REQUIRE(before->Read(table, 1, 1, 0, 4, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 100);
		REQUIRE(original->Read(table, 1, 1, 0, 4, BOTH).data.size() == 4);
		if (rewritten) {
			REQUIRE(result.metrics.delta_records == 0);
			REQUIRE(current->BaseFiles(table, 1, location.row_group_id).size() == 1);
			REQUIRE_THROWS(current->RowGroup(table, 1, 1));
		} else {
			REQUIRE(result.metrics.delta_records > 0);
		}
	}
	StorageDomain reopened(fs, manager, root, 1);
	auto current = reopened.CaptureSnapshot();
	for (int64_t id : {1, 5}) {
		const auto location = current->Lookup(table, 1, EncodePrimaryKey(id))->location;
		const auto value = current->Read(table, 1, location.row_group_id, location.ordinal, 1, VALUE_ONLY);
		REQUIRE(value.data.GetValue(0, 0).GetValue<int64_t>() ==
		        (id == 5 ? 500 : (mode == 1 || mode == 2 ? 200 : 100)));
	}
}

TEST_CASE("Original row rewrite removes holes across bounded read batches", "[rocks_compaction]") {
	bool shuffled = false;
	SECTION("ascending primary keys") {
	}
	SECTION("out of order primary keys across pages") {
		shuffled = true;
	}
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &allocator = manager.GetBufferAllocator();
	StorageOptions options;
	options.base.max_read_rows = 2;
	options.delta_rows_per_range = 8;
	StorageDomain domain(fs, manager, TestCreatePath(shuffled ? "compaction-shuffled" : "compaction-batches"), 1,
	                     options);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk input;
	if (shuffled) {
		Rows(input, allocator, {{1, 10}, {2, std::nullopt}, {6, 60}, {3, 30}, {5, 50}, {4, 40}});
	} else {
		Rows(input, allocator, {{1, 10}, {2, std::nullopt}, {3, 30}, {4, 40}, {5, 50}, {6, 60}});
	}
	insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto old = domain.CaptureSnapshot();
	auto deleting = domain.Begin();
	const auto target = *deleting->Lookup(table, 1, EncodePrimaryKey(int64_t(2)));
	deleting->BeginStatement();
	DataChunk empty;
	deleting->Stage(table, 1, MutationKind::DELETE, empty, {}, {&target, 1});
	deleting->FinishStatement();
	REQUIRE(Commit(*deleting).state == CommitState::COMMITTED);
	auto maintenance = domain.Begin();
	maintenance->BeginStatement();
	CompactionOptions rewrite {CompactionMode::kRewriteRows};
	rewrite.rewrite_batch_rows = 2;
	maintenance->StageCompaction(table, 1, 1, rewrite);
	maintenance->FinishStatement();
	REQUIRE(Commit(*maintenance).state == CommitState::COMMITTED);
	auto current = domain.CaptureSnapshot();
	REQUIRE(old->Read(table, 1, 1, 0, 2, BOTH).data.size() == 2);
	REQUIRE_FALSE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(2))));
	REQUIRE(old->Lookup(table, 1, EncodePrimaryKey(int64_t(2)))->location.ordinal == 1);
	const auto location = current->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location;
	REQUIRE(location.row_group_id != 1);
	REQUIRE(current->BaseFiles(table, 1, location.row_group_id).size() == 1);
	std::array<int64_t, 5> expected {1, 3, 4, 5, 6};
	if (shuffled) {
		expected = {1, 6, 3, 5, 4};
	}
	for (idx_t first = 0; first < expected.size(); first += 2) {
		const auto count = MinValue<idx_t>(2, expected.size() - first);
		auto result = current->Read(table, 1, location.row_group_id, first, count, BOTH, true);
		REQUIRE(result.data.size() == count);
		for (idx_t row = 0; row < count; ++row) {
			const auto key = EncodePrimaryKey(expected[first + row]);
			const auto remapped = current->Lookup(table, 1, key);
			REQUIRE(remapped);
			REQUIRE(remapped->location.row_group_id == location.row_group_id);
			REQUIRE(remapped->location.ordinal == first + row);
			REQUIRE(result.targets[row].location.ordinal == first + row);
			REQUIRE(result.data.GetValue(0, row).GetValue<int64_t>() == expected[first + row]);
			REQUIRE(result.data.GetValue(1, row).GetValue<int64_t>() == expected[first + row] * 10);
		}
		REQUIRE(result.metrics.delta_records == 0);
	}
}

TEST_CASE("Rewrite preserves exact variable length primary keys across batches",
          "[rocks_compaction][rocks_rewrite_string_keys]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("rewrite-string-keys"), 1);
	auto definition = Definition();
	definition.columns[0].type = LogicalType::VARCHAR;
	auto create = domain.Begin();
	create->BeginStatement();
	const auto table = create->CreateTable(definition);
	create->FinishStatement();
	REQUIRE(Commit(*create).state == CommitState::COMMITTED);
	const vector<string> keys {"", "a", string("a\0", 2), string("a\0b", 3), string(1024, 'x')};
	DataChunk input;
	input.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR, LogicalType::BIGINT});
	{
		auto primary = FlatVector::Writer<string_t>(input.data[0], keys.size());
		auto value = FlatVector::Writer<int64_t>(input.data[1], keys.size());
		for (idx_t i = 0; i < keys.size(); ++i) {
			primary.WriteValue(keys[i]);
			value.WriteValue(int64_t(i));
		}
	}
	auto insert = domain.Begin();
	insert->BeginStatement();
	insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto old = domain.CaptureSnapshot();
	auto maintenance = domain.Begin();
	maintenance->BeginStatement();
	CompactionOptions rewrite {CompactionMode::kRewriteRows};
	rewrite.rewrite_batch_rows = 2;
	maintenance->StageCompaction(table, 1, 1, rewrite);
	maintenance->FinishStatement();
	REQUIRE(Commit(*maintenance).state == CommitState::COMMITTED);
	auto current = domain.CaptureSnapshot();
	for (idx_t i = 0; i < keys.size(); ++i) {
		const auto encoded = EncodePrimaryKey(keys[i]);
		const auto before = old->Lookup(table, 1, encoded);
		const auto after = current->Lookup(table, 1, encoded);
		REQUIRE(before);
		REQUIRE(after);
		REQUIRE(before->location.row_group_id != after->location.row_group_id);
		REQUIRE(before->location.ordinal == i);
		REQUIRE(after->location.ordinal == i);
	}
}

TEST_CASE("Rewrite verifies regular signed keys with missing and interleaved entries and releases its iterator",
          "[rocks_compaction][rocks_rewrite_dense_keys]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &allocator = manager.GetBufferAllocator();
	migration::NativeResourceOptions limits;
	limits.max_iterators = 1;
	NativeDeltaOptions backend;
	backend.native_resources = domain_detail::CreateHostNativeResources(manager, limits);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("rewrite-dense-keys"), 1,
	                     StorageOptions {}, backend);
	const auto table = Seed(domain);
	const auto high = NumericLimits<int64_t>::Maximum();
	const auto low = NumericLimits<int64_t>::Minimum();
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk input;
	// The second batch has a missing middle key. The third encounters key 21 from the last batch.
	Rows(input, allocator,
	     {{-2, 10},
	      {-1, 20},
	      {0, 30},
	      {1, 40},
	      {2, 50},
	      {4, 1},
	      {6, 2},
	      {8, 3},
	      {10, 4},
	      {12, 5},
	      {20, 1},
	      {22, 2},
	      {24, 3},
	      {26, 4},
	      {28, 5},
	      {21, 6},
	      {high - 1, 60},
	      {high, 70},
	      {low, 80}});
	insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto old = domain.CaptureSnapshot();
	auto deleting = domain.Begin();
	deleting->BeginStatement();
	DataChunk empty;
	vector<RowTarget> targets;
	for (int64_t key : {-2, 0, 8}) {
		targets.push_back(*old->Lookup(table, 1, EncodePrimaryKey(key)));
	}
	deleting->Stage(table, 1, MutationKind::DELETE, empty, {}, targets);
	deleting->FinishStatement();
	REQUIRE(Commit(*deleting).state == CommitState::COMMITTED);
	auto maintenance = domain.Begin();
	maintenance->BeginStatement();
	CompactionOptions rewrite {CompactionMode::kRewriteRows};
	rewrite.rewrite_batch_rows = 5;
	maintenance->StageCompaction(table, 1, 1, rewrite);
	maintenance->FinishStatement();
	const std::array<int64_t, 16> keys {-1, 1, 2, 4, 6, 10, 12, 20, 22, 24, 26, 28, 21, high - 1, high, low};
	auto verify_rewrite = [&](const auto &view) {
		for (idx_t i = 0; i < keys.size(); ++i) {
			const auto target = view.Lookup(table, 1, EncodePrimaryKey(keys[i]));
			REQUIRE(target);
			REQUIRE(target->location.row_group_id != 1);
			REQUIRE(target->location.ordinal == i);
		}
		for (int64_t key : {-2, 0, 8}) {
			REQUIRE_FALSE(view.Lookup(table, 1, EncodePrimaryKey(key)));
		}
	};
	verify_rewrite(*maintenance);
	REQUIRE(Commit(*maintenance).state == CommitState::COMMITTED);
	REQUIRE(backend.native_resources->stats().active_iterators == 0);
	auto current = domain.CaptureSnapshot();
	verify_rewrite(*current);
	for (int64_t key : {-2, 0, 8}) {
		REQUIRE(old->Lookup(table, 1, EncodePrimaryKey(key)));
	}
}

TEST_CASE("Dense rewrite falls back to the same snapshot when a competing iterator holds the last slot",
          "[rocks_rewrite_iterator_pressure]") {
	using namespace domain_detail;
	struct PressureDB final : rocksdb::StackableDB {
		explicit PressureDB(DomainCore &owner) : StackableDB(std::move(owner.db)), owner(owner) {
		}

		rocksdb::Status Get(const rocksdb::ReadOptions &options, rocksdb::ColumnFamilyHandle *column,
		                    const rocksdb::Slice &key, rocksdb::PinnableSlice *value, std::string *timestamp) override {
			// Page workspace inspection follows the mandatory Delta discovery scan.
			if (!held && key.ToStringView() == delta) {
				held = owner.NewIterator(options);
				if (!held->status().ok()) {
					return held->status();
				}
			}
			return StackableDB::Get(options, column, key, value, timestamp);
		}

		void MultiGet(const rocksdb::ReadOptions &options, const size_t count, rocksdb::ColumnFamilyHandle **columns,
		              const rocksdb::Slice *keys, rocksdb::PinnableSlice *values, std::string *timestamps,
		              rocksdb::Status *statuses, const bool sorted) override {
			if (count == 3 && keys[0].ToStringView() == first) {
				++batches;
				original_view = held && owner.native_resources->stats().active_iterators == 1 &&
				                options.snapshot == expected.get() &&
				                options.rate_limiter_priority == rocksdb::Env::IO_USER;
			}
			StackableDB::MultiGet(options, count, columns, keys, values, timestamps, statuses, sorted);
		}

		DomainCore &owner;
		std::unique_ptr<rocksdb::Iterator> held;
		optional_ptr<const rocksdb::Snapshot> expected;
		string delta, first;
		idx_t batches = 0;
		bool original_view = false;
	};
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("rewrite-iterator-pressure");
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk rows;
		Rows(rows, manager.GetBufferAllocator(), {{1, 10}, {2, 20}, {3, 30}});
		insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		auto update = domain.Begin();
		const auto target = *update->Lookup(table, 1, EncodePrimaryKey(int64_t(2)));
		update->BeginStatement();
		DataChunk value;
		value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
		FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(200);
		update->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
		update->FinishStatement();
		REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	}
	migration::NativeResourceOptions limits;
	limits.max_iterators = 1;
	NativeDeltaOptions backend;
	backend.native_resources = CreateHostNativeResources(manager, limits);
	auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, backend);
	core->db = std::make_unique<PressureDB>(*core);
	auto &observer = static_cast<PressureDB &>(*core->db);
	observer.delta = EncodeDeltaKey({{KeyDomain::DELTA, 1, table, 1}, 1, 1, 0});
	observer.first = EncodePrimaryIndexKey({KeyDomain::PRIMARY_KEY, 1, table, 1}, EncodePrimaryKey(int64_t(1)));
	TransactionCore transaction(core);
	transaction.statement = true;
	observer.expected = transaction.snapshot->snapshot;
	const auto result = StageCompactionData(transaction, table, 1, 1, CompactionOptions {CompactionMode::kRewriteRows});
	REQUIRE(result.output_rows == 3);
	REQUIRE(observer.batches == 1);
	REQUIRE(observer.original_view);
	REQUIRE(core->native_resources->stats().active_iterators == 1);
	observer.held.reset();
	REQUIRE(core->native_resources->stats().active_iterators == 0);
	for (int64_t key : {1, 2, 3}) {
		const auto encoded = EncodePrimaryKey(key);
		const auto destination =
		    transaction.pending.primary.at(EncodePrimaryIndexKey({KeyDomain::PRIMARY_KEY, 1, table, 1}, encoded));
		REQUIRE(destination);
		REQUIRE(destination->group_id != 1);
		REQUIRE(destination->row_ordinal == uint32_t(key - 1));
		REQUIRE(LookupPrimary(*transaction.snapshot, nullptr, nullptr, table, 1, encoded)->location.row_group_id == 1);
	}
}

TEST_CASE("Ordered rewrite checks interleaved foreign keys and their delete bitmap", "[rocks_rewrite_foreign]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("rewrite-foreign");
	TableId table;
	bool deleted = false, crowded = false, duplicate = true;
	SECTION("disjoint") {
		duplicate = false;
	}
	SECTION("equal last key") {
	}
	SECTION("deleted foreign position") {
		deleted = true;
	}
	SECTION("equal last key after exhausting the visit budget") {
		crowded = true;
	}
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain, true);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk left, right;
		Rows(left, manager.GetBufferAllocator(), {{-10, 1}, {0, 2}, {10, 3}});
		Rows(right, manager.GetBufferAllocator(), {{-9, 4}, {9, 5}});
		insert->Stage(table, 1, MutationKind::INSERT, left, BOTH);
		insert->Stage(table, 2, MutationKind::INSERT, right, BOTH);
		if (crowded) {
			DataChunk other;
			Rows(other, manager.GetBufferAllocator(), {{1, 6}, {2, 7}, {3, 8}});
			insert->Stage(table, 2, MutationKind::INSERT, other, BOTH);
		}
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		if (deleted) {
			auto remove = domain.Begin();
			const auto target = *remove->Lookup(table, 2, EncodePrimaryKey(int64_t(9)));
			remove->BeginStatement();
			DataChunk empty;
			remove->Stage(table, 2, MutationKind::DELETE, empty, {}, {&target, 1});
			remove->FinishStatement();
			REQUIRE(Commit(*remove).state == CommitState::COMMITTED);
		}
	}
	if (duplicate) {
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		rocksdb::WriteBatch batch;
		Check(batch.Put(EncodePrimaryIndexKey({KeyDomain::PRIMARY_KEY, 1, table, 2}, EncodePrimaryKey(int64_t(10))),
		                migration::codec::EncodeRowLocation({1, 1})));
		Check(core->Write(batch));
	}
	StorageDomain domain(fs, manager, root, 1);
	auto rewrite = domain.Begin();
	rewrite->BeginStatement();
	const CompactionOptions options {CompactionMode::kRewriteRows};
	if (duplicate && !deleted) {
		REQUIRE_THROWS(rewrite->StageCompaction(table, 1, 1, options));
		REQUIRE_THROWS(rewrite->PrepareCommit());
	} else {
		REQUIRE(rewrite->StageCompaction(table, 1, 1, options).output_rows == 3);
		rewrite->FinishStatement();
		REQUIRE(Commit(*rewrite).state == CommitState::COMMITTED);
	}
}

TEST_CASE("Streaming rewrite closes only complete new RGs and cleans failed files", "[rocks_rewrite_complete_rg]") {
	bool rollover = false, hard_limit = false;
	SECTION("one RG spans several physical batches") {
	}
	SECTION("complete new RGs share one task output file") {
		rollover = true;
	}
	SECTION("hard file limit refuses a complete RG without splitting it") {
		hard_limit = true;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("rewrite-complete-rg-" + std::to_string(rollover) + std::to_string(hard_limit));
	StorageOptions options;
	options.rowgroup_max_rows = rollover ? 3 : 65536;
	if (hard_limit) {
		options.base_storage.l0_target_bytes = 512;
		options.base_storage.l0_max_bytes = 512;
		options.base_storage.l1_target_bytes = 512;
		options.base_storage.l1_max_bytes = 512;
	}
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		table = Seed(domain);
		{
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk data;
			Rows(data, manager.GetBufferAllocator(), {{1, 10}, {2, 20}, {3, 30}, {4, 40}, {5, 50}, {6, 60}});
			insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		auto old = domain.CaptureSnapshot();
		const auto baseline = manager.GetUsedMemory();
		const auto attempts = domain.Metrics().write_attempts;
		{
			auto maintenance = domain.Begin();
			maintenance->BeginStatement();
			CompactionOptions limits {CompactionMode::kRewriteRows};
			limits.rewrite_batch_rows = 2;
			if (hard_limit) {
				REQUIRE_THROWS(maintenance->StageCompaction(table, 1, 1, limits));
				maintenance->Rollback();
				REQUIRE(domain.Metrics().write_attempts == attempts);
			} else {
				maintenance->StageCompaction(table, 1, 1, limits);
				maintenance->FinishStatement();
				REQUIRE(Commit(*maintenance).state == CommitState::COMMITTED);
			}
		}
		REQUIRE(manager.GetUsedMemory() == baseline);
		REQUIRE(old->Read(table, 1, 1, 0, 6, BOTH).data.size() == 6);
		if (hard_limit) {
			idx_t files = 0;
			const auto directory = fs.JoinPath(root, "base");
			if (fs.DirectoryExists(directory)) {
				REQUIRE(fs.ListFiles(directory, [&](const string &, bool is_directory) { files += !is_directory; }));
			}
			REQUIRE(files == 0);
		}
	}
	StorageDomain reopened(fs, manager, root, 1, options);
	auto view = reopened.CaptureSnapshot();
	std::set<RowGroupId> groups;
	for (int64_t key = 1; key <= 6; ++key) {
		const auto location = view->Lookup(table, 1, EncodePrimaryKey(key))->location;
		REQUIRE((location.row_group_id == 1) == hard_limit);
		REQUIRE(location.ordinal == idx_t(hard_limit || !rollover ? key - 1 : (key - 1) % 2));
		REQUIRE(view->Read(table, 1, location.row_group_id, location.ordinal, 1, BOTH)
		            .data.GetValue(1, 0)
		            .GetValue<int64_t>() == key * 10);
		if (!hard_limit) {
			REQUIRE(view->BaseFiles(table, 1, location.row_group_id).size() == 1);
			REQUIRE(view->RowGroup(table, 1, location.row_group_id).sealed);
		}
		groups.insert(location.row_group_id);
	}
	REQUIRE(groups.size() == (rollover ? 3 : 1));
	if (rollover) {
		std::set<ObjectId> outputs;
		for (const auto group : groups) {
			outputs.insert(view->BaseFiles(table, 1, group).at(0).object_id);
		}
		REQUIRE(outputs.size() == 1);
	}
}

TEST_CASE("Compaction admission failures publish no files or absorbed ranges", "[rocks_compaction][rocks_resources]") {
	uint32_t mode = 0;
	SECTION("workspace capacity") {
	}
	SECTION("input capacity") {
		mode = 1;
	}
	SECTION("invalid mode") {
		mode = 2;
	}
	SECTION("zero rewrite batch") {
		mode = 3;
	}
	SECTION("output write capacity") {
		mode = 4;
	}
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("compaction-admission-" + std::to_string(mode));
	TableId table;
	{
		StorageOptions options;
		options.delta_rows_per_range = 4;
		StorageDomain domain(fs, manager, root, 1, options);
		table = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{1, 10}, {2, std::nullopt}, {3, 30}, {4, 40}});
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	StorageOptions options;
	StorageDomain domain(fs, manager, root, 1, options);
	FlushBase(domain, table);
	{
		auto prime = domain.Begin();
		prime->TransactionId();
		prime->BeginStatement();
		prime->AllocateObjectId();
		prime->FinishStatement();
		prime->Rollback();
	}
	const auto baseline = manager.GetUsedMemory();
	const auto attempts = domain.Metrics().write_attempts;
	{
		auto maintenance = domain.Begin();
		maintenance->BeginStatement();
		CompactionOptions compact;
		compact.mode = CompactionMode::kRewriteRows;
		if (mode == 0)
			compact.max_workspace_bytes = 1024;
		if (mode == 1)
			compact.max_input_bytes = 1;
		if (mode == 2)
			compact.mode = static_cast<CompactionMode>(99);
		if (mode == 3)
			compact.rewrite_batch_rows = 0;
		if (mode == 4)
			compact.max_output_bytes = 32;
		REQUIRE_THROWS(maintenance->StageCompaction(table, 1, 1, compact));
		REQUIRE_THROWS(maintenance->FinishStatement());
		maintenance->Rollback();
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
	REQUIRE(domain.Metrics().write_attempts == attempts);
	auto snapshot = domain.CaptureSnapshot();
	REQUIRE(snapshot->BaseFiles(table, 1).size() == 1);
	auto rows = snapshot->Read(table, 1, 1, 0, 4, BOTH);
	REQUIRE(rows.data.size() == 4);
	REQUIRE(rows.data.data[1].Values<int64_t>()[0].GetValue() == 10);
	REQUIRE_FALSE(rows.data.data[1].Values<int64_t>()[1].IsValid());
	REQUIRE(rows.metrics.delta_records == 0);
	REQUIRE(rows.metrics.base_ranges > 0);
}

TEST_CASE("Column Base replacement preserves values supplied by older files", "[rocks_column_base]") {
	using namespace duckdb::rocks_storage::domain_detail;
	uint32_t mode = 0;
	SECTION("original file order") {
	}
	SECTION("newest file visited first") {
		mode = 1;
	}
	SECTION("snapshot Delta overlays the newest Base values") {
		mode = 2;
	}
	SECTION("bitmap deletes remain visible across compacted columns") {
		mode = 4;
	}
	SECTION("missing projected column is corruption") {
		mode = 5;
	}
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &allocator = manager.GetBufferAllocator();
	auto domain = make_shared_ptr<DomainCore>(fs, manager, TestCreatePath("column-base-" + std::to_string(mode)), 1,
	                                          StorageOptions {}, NativeDeltaOptions {});
	StorageTableInfo table;
	table.table_id = 1;
	table.schema_version = 1;
	table.definition = Definition();
	StorageRowGroupInfo row_group {1, 2, 2048};
	row_group.page_set_count = 1;
	row_group.bytes = 162;
	row_group.pages = {{0, 0, 0, 2, 81}, {1, 0, 0, 2, 81}};
	MetadataChanges overlay;
	overlay.tablet_heads[{1, 1}] = TabletMetadata {};
	overlay.tablet_heads[{1, 1}].delta_page_rows = 2048;
	if (mode == 4) {
		migration::DeleteBitmap bitmap(1, 2);
		const std::array<uint32_t, 1> deleted {1};
		REQUIRE(bitmap.AddDeleted(deleted).ok());
		overlay.deleted[{1, 1, 1}].push_back(
		    make_shared_ptr<const string>(migration::codec::EncodeDeleteBitmap(bitmap)));
	}
	auto append = [&](ObjectId object, bool partial) {
		vector<BaseColumnSpec> columns;
		vector<LogicalType> types;
		if (!partial) {
			columns.push_back({1, LogicalType::BIGINT});
			types.push_back(LogicalType::BIGINT);
		}
		columns.push_back({2, LogicalType::BIGINT});
		types.push_back(LogicalType::BIGINT);
		DataChunk input;
		input.Initialize(allocator, types);

		if (!partial) {
			auto writer = FlatVector::Writer<int64_t>(input.data[0], 2);
			writer.WriteValue(11);
			writer.WriteValue(22);
		}
		{
			auto writer = FlatVector::Writer<int64_t>(input.data.back(), 2);
			writer.WriteValue(partial ? 100 : 10);
			writer.WriteNull();
		}
		BaseSegmentWriter writer(fs, manager, domain->root, {1, 1, object, 1, 1}, columns);
		writer.Append(input);
		auto prepared = writer.Finish();
		BaseEntry entry {prepared.Reference(), {1, 2}, partial ? 5ULL : 2ULL};
		entry.columns = partial ? vector<uint32_t> {2} : vector<uint32_t> {1, 2};
		entry.prepared = make_shared_ptr<PreparedBaseFile>(std::move(prepared));
		overlay.bases[{1, 1, 1}].push_back(std::move(entry));
	};
	if (mode != 5) {
		append(101, false);
	}
	append(102, true);
	int64_t expected = 100;
	const bool has_delta = mode == 2;
	if (mode == 1) {
		std::reverse(overlay.bases[{1, 1, 1}].begin(), overlay.bases[{1, 1, 1}].end());
	}
	if (mode == 2) {
		expected = 200;
	}
	const auto file_owners = overlay.bases.at({1, 1, 1});
	auto manifest = EncodeManifest(file_owners);
	overlay.bases[{1, 1, 1}] = DecodeManifest(manifest);
	manifest[5] = 1;
	REQUIRE_THROWS(DecodeManifest(manifest));
	rocksdb::WriteBatch batch;
	if (has_delta) {
		DeltaKey key {{KeyDomain::DELTA, 1, 1, 1}, 1, 1, 0};
		Vector value(LogicalType::BIGINT);
		FlatVector::Writer<int64_t>(value, 1).WriteValue(200);
		const std::array<DeltaPosition, 1> positions {{{0}}};
		auto record = EncodeDeltaRecord(key, positions, value, {2048, 2, 1}, allocator, 4096);
		Check(batch.Put(EncodeDeltaKey(key), rocksdb::Slice(record.View().data(), record.View().size())));
	}

	Check(batch.Put(Key(KeyDomain::CATALOG, 1), EncodeSnapshot({1, 1, 1, 5})));
	Check(domain->db->Write(rocksdb::WriteOptions {}, &batch));
	SnapshotCore snapshot(domain);
	Reservation metadata(manager, domain->options.max_metadata_bytes);
	StorageReadBatch output;
	if (mode == 5) {
		REQUIRE_THROWS(ReadData(snapshot, &overlay, table, 1, row_group, 0, 2, BOTH, false, output, metadata));
		REQUIRE(output.data.size() == 0);
		return;
	}
	ReadData(snapshot, &overlay, table, 1, row_group, 0, 2, BOTH, false, output, metadata);
	REQUIRE(output.data.size() == (mode == 4 ? 1 : 2));
	auto keys = output.data.data[0].Values<int64_t>();
	auto values = output.data.data[1].Values<int64_t>();
	REQUIRE(keys[0].GetValue() == 11);
	REQUIRE(values[0].GetValue() == expected);
	if (mode != 4) {
		REQUIRE(keys[1].GetValue() == 22);
		REQUIRE_FALSE(values[1].IsValid());
	}
}

TEST_CASE("Storage zero column projections scan bitmap visibility across Base and snapshots",
          "[rocks_zero_projection]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &allocator = manager.GetBufferAllocator();
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("zero-base"), 1);
	const auto table = Seed(domain);
	auto empty_snapshot = domain.CaptureSnapshot();
	REQUIRE(empty_snapshot->RowGroups(table, 1).empty());
	REQUIRE_THROWS(empty_snapshot->Read(table, 1, 1, 0, 0, {}));
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	DataChunk input;
	Rows(input, allocator, {{1, 10}, {2, std::nullopt}, {3, 30}});
	transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	REQUIRE_THROWS(transaction->RowGroup(table, 1));
	REQUIRE(std::make_unique<StorageSnapshot>(*transaction)->RowGroups(table, 1).empty());
	transaction->FinishStatement();
	REQUIRE(transaction->Read(table, 1, 1, 0, 0, {}).data.size() == 0);
	auto private_rows = transaction->Read(table, 1, 1, 0, 3, {});
	REQUIRE(private_rows.data.ColumnCount() == 0);
	REQUIRE(private_rows.data.size() == 3);
	REQUIRE(private_rows.metrics.delta_decoded_pages == 0);
	REQUIRE(private_rows.metrics.primary_index_gets == 0);
	REQUIRE(private_rows.metrics.base_ranges == 1);
	REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	REQUIRE(empty_snapshot->RowGroups(table, 1).empty());
	auto before_delete = domain.CaptureSnapshot();
	auto values = before_delete->Read(table, 1, 1, 0, 3, BOTH, true);
	auto deleting = domain.Begin();
	deleting->BeginStatement();
	DataChunk empty;
	deleting->Stage(table, 1, MutationKind::DELETE, empty, {}, std::span<const RowTarget>(&values.targets[1], 1));
	REQUIRE(deleting->Read(table, 1, 1, 0, 3, {}).data.size() == 3);
	deleting->FinishStatement();
	REQUIRE(deleting->Read(table, 1, 1, 0, 3, {}).data.size() == 2);
	auto targets = deleting->Read(table, 1, 1, 0, 3, {}, true);
	REQUIRE(targets.data.ColumnCount() == 0);
	REQUIRE(targets.data.size() == 2);
	REQUIRE(targets.targets.size() == 2);
	REQUIRE(targets.targets[0].identity == values.targets[0].identity);
	REQUIRE(targets.targets[1].identity == values.targets[2].identity);
	REQUIRE(Commit(*deleting).state == CommitState::COMMITTED);
	REQUIRE(before_delete->Read(table, 1, 1, 0, 3, {}).data.size() == 3);
	auto after_delete = domain.CaptureSnapshot();
	REQUIRE(after_delete->RowGroup(table, 1).row_count == 3);
	auto rows = after_delete->Read(table, 1, 1, 0, 3, {});
	REQUIRE(rows.data.size() == 2);
	REQUIRE(rows.metrics.delta_decoded_pages == 0);
	REQUIRE(rows.metrics.primary_index_gets == 0);
	REQUIRE(after_delete->Read(table, 1, 1, 1, 1, {}).data.size() == 0);
	REQUIRE(after_delete->Read(table, 1, 1, 2, 1, {}).data.size() == 1);
	StorageReadBatch moved(std::move(rows));
	REQUIRE(moved.data.size() == 2);
}

TEST_CASE("Storage rejects oversized primary preparation before key or target encoding",
          "[rocks_primary_admission]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &allocator = manager.GetBufferAllocator();
	const auto root = TestCreatePath("primary-preparation");
	const string large(1024, 'x');
	TableId table;
	RowTarget target;
	{
		StorageDomain domain(fs, manager, root, 1);
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		table = transaction->CreateTable({{{1, LogicalType::VARCHAR, false}, {2, LogicalType::BIGINT, true}}, 1, {1}});
		transaction->FinishStatement();
		transaction->BeginStatement();
		DataChunk input;
		input.Initialize(allocator, {LogicalType::VARCHAR, LogicalType::BIGINT});
		FlatVector::Writer<string_t>(input.data[0], 1).WriteValue(string_t(large));
		FlatVector::Writer<int64_t>(input.data[1], 1).WriteValue(1);
		transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		REQUIRE(transaction->WriteMetrics().primary_key_encoded_bytes == large.size());
		transaction->FinishStatement();
		REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
		target = *domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(large));
	}
	StorageOptions options;
	options.max_transaction_bytes = 8192;
	StorageDomain domain(fs, manager, root, 1, options);
	{
		auto reservation = domain.Begin();
		reservation->TransactionId();
		reservation->Rollback();
	}
	const auto baseline = manager.GetUsedMemory();
	const auto write_attempts = domain.Metrics().write_attempts;
	SECTION("ordinary string INSERT") {
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		DataChunk input;
		input.Initialize(allocator, {LogicalType::VARCHAR, LogicalType::BIGINT});
		FlatVector::Writer<string_t>(input.data[0], 1).WriteValue(string_t(string(1025, 'y')));
		FlatVector::Writer<int64_t>(input.data[1], 1).WriteValue(2);
		REQUIRE_THROWS(transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH));
		REQUIRE(transaction->WriteMetrics().primary_key_encoded_bytes == 0);
		REQUIRE_THROWS(transaction->FinishStatement());
		transaction->Rollback();
	}
	SECTION("binary string INSERT") {
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		DataChunk input;
		input.Initialize(allocator, {LogicalType::VARCHAR, LogicalType::BIGINT});
		FlatVector::Writer<string_t>(input.data[0], 1).WriteValue(string_t(string(1025, '\0')));
		FlatVector::Writer<int64_t>(input.data[1], 1).WriteValue(2);
		REQUIRE_THROWS(transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH));
		REQUIRE(transaction->WriteMetrics().primary_key_encoded_bytes == 0);
		transaction->Rollback();
	}
	SECTION("UPDATE target") {
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		DataChunk input;
		input.Initialize(allocator, {LogicalType::BIGINT});
		FlatVector::Writer<int64_t>(input.data[0], 1).WriteValue(2);
		REQUIRE_THROWS(transaction->Stage(table, 1, MutationKind::UPDATE, input, VALUE_ONLY,
		                                  std::span<const RowTarget>(&target, 1)));
		REQUIRE(transaction->WriteMetrics().primary_target_encoded_bytes == 0);
		transaction->Rollback();
	}
	SECTION("DELETE target") {
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		DataChunk input;
		REQUIRE_THROWS(
		    transaction->Stage(table, 1, MutationKind::DELETE, input, {}, std::span<const RowTarget>(&target, 1)));
		REQUIRE(transaction->WriteMetrics().primary_target_encoded_bytes == 0);
		transaction->Rollback();
	}
	SECTION("remaining transaction capacity after earlier statement") {
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		transaction->SetCatalogRecord(99, string(6000, 'r'));
		transaction->FinishStatement();
		transaction->BeginStatement();
		DataChunk input;
		input.Initialize(allocator, {LogicalType::VARCHAR, LogicalType::BIGINT});
		FlatVector::Writer<string_t>(input.data[0], 1).WriteValue(string_t(string(100, 'y')));
		FlatVector::Writer<int64_t>(input.data[1], 1).WriteValue(2);
		REQUIRE_THROWS(transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH));
		REQUIRE(transaction->WriteMetrics().primary_key_encoded_bytes == 0);
		REQUIRE_THROWS(transaction->PrepareCommit());
		transaction->Rollback();
		REQUIRE_FALSE(domain.CaptureSnapshot()->CatalogRecord(99).has_value());
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
	REQUIRE(domain.Metrics().write_attempts == write_attempts);
	REQUIRE(domain.CaptureSnapshot()->RowGroup(table, 1).row_count == 1);
}

TEST_CASE("Storage hot Delta reads bound overwrite decoding including private overlays and NULL",
          "[rocks_transaction][rocks_hot_delta]") {
		DuckDB db(nullptr);
		auto &manager = BufferManager::GetBufferManager(*db.instance);
		auto &allocator = manager.GetBufferAllocator();
		StorageOptions options;
	    StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("hot-delta"), 1, options);
	    TableId table;
		{
			auto transaction = domain.Begin();
			transaction->BeginStatement();
			table =
			    transaction->CreateTable({{{1, LogicalType::BIGINT, false}, {2, LogicalType::VARCHAR, true}}, 1, {1}});
			transaction->FinishStatement();
			transaction->BeginStatement();
			DataChunk input;
			input.Initialize(allocator, {LogicalType::BIGINT, LogicalType::VARCHAR});
			FlatVector::Writer<int64_t>(input.data[0], 1).WriteValue(1);
			FlatVector::Writer<string_t>(input.data[1], 1).WriteValue(string_t(string(65536, 'a')));
			transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH);
			transaction->FinishStatement();
			REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
		}
		auto old = domain.CaptureSnapshot();
		const auto target = old->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
		REQUIRE(target.has_value());
		auto update = [&](StorageTransaction &transaction, std::optional<string> value) {
			transaction.BeginStatement();
			DataChunk input;
			input.Initialize(allocator, {LogicalType::VARCHAR});
			{
				auto writer = FlatVector::Writer<string_t>(input.data[0], 1);
				if (value) {
					writer.WriteValue(string_t(*value));
				} else {
					writer.WriteNull();
				}
			}
			transaction.Stage(table, 1, MutationKind::UPDATE, input, VALUE_ONLY,
			                  std::span<const RowTarget>(&*target, 1));
			transaction.FinishStatement();
		};
		for (idx_t version = 0; version < 8; ++version) {
			auto transaction = domain.Begin();
			update(*transaction, string(65536, char('b' + version)));
			REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
		}
		auto transaction = domain.Begin();
		auto check = [&](StorageReadBatch result, std::optional<string> value, idx_t pages = 1) {
			REQUIRE(result.data.size() == 1);
			if (value) {
				REQUIRE(result.data.GetValue(0, 0).GetValue<string>() == *value);
			} else {
				REQUIRE(result.data.GetValue(0, 0).IsNull());
			}
			REQUIRE(result.metrics.delta_decoded_pages == pages);
			REQUIRE(result.metrics.delta_scattered_values == pages);
			REQUIRE(result.metrics.delta_decoded_bytes <= 131072 * pages);

		};
	    check(transaction->Read(table, 1, 1, 0, 1, VALUE_ONLY), string(65536, 'i'), 1);
	    update(*transaction, string(65536, 'z'));
	    check(transaction->Read(table, 1, 1, 0, 1, VALUE_ONLY), string(65536, 'z'), 1);
	    update(*transaction, std::nullopt);
	    check(transaction->Read(table, 1, 1, 0, 1, VALUE_ONLY), std::nullopt, 1);
	    check(old->Read(table, 1, 1, 0, 1, VALUE_ONLY), string(65536, 'a'), 0);
		transaction->Rollback();
}

TEST_CASE("Cumulative Delta pages preserve partial overrides and NULL values",
          "[rocks_transaction][rocks_delta_partial]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &allocator = manager.GetBufferAllocator();
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("cumulative-partial"), 1);
	TableId table;
	{
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		table = transaction->CreateTable({{{1, LogicalType::BIGINT, false}, {2, LogicalType::VARCHAR, true}}, 1, {1}});
		transaction->FinishStatement();
		transaction->BeginStatement();
		DataChunk input;
		input.Initialize(allocator, {LogicalType::BIGINT, LogicalType::VARCHAR});
		{
			auto keys = FlatVector::Writer<int64_t>(input.data[0], 3);
			auto values = FlatVector::Writer<string_t>(input.data[1], 3);
			for (int64_t id = 1; id <= 3; ++id) {
				keys.WriteValue(id);
				values.WriteValue(string_t("initial"));
			}
		}
		transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		transaction->FinishStatement();
		REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	}
	auto original = domain.CaptureSnapshot()->Read(table, 1, 1, 0, 3, BOTH, true);
	auto transaction = domain.Begin();
	auto update = [&](std::initializer_list<idx_t> targets, std::initializer_list<std::optional<string>> values) {
		REQUIRE(targets.size() == values.size());
		transaction->BeginStatement();
		DataChunk input;
		input.Initialize(allocator, {LogicalType::VARCHAR});
		{
			auto writer = FlatVector::Writer<string_t>(input.data[0], values.size());
			for (const auto &value : values) {
				if (value) {
					writer.WriteValue(string_t(*value));
				} else {
					writer.WriteNull();
				}
			}
		}
		vector<RowTarget> locations;
		for (auto index : targets) {
			locations.push_back(original.targets[index]);
		}
		transaction->Stage(table, 1, MutationKind::UPDATE, input, VALUE_ONLY, locations);
		transaction->FinishStatement();
	};
	update({0, 1}, {"a-one", "a-two"});
	update({1, 2}, {"b-two", "b-three"});
	update({0}, {"c-one"});
	update({2}, {std::nullopt});
	auto result = transaction->Read(table, 1, 1, 0, 3, VALUE_ONLY);
	REQUIRE(result.data.GetValue(0, 0).GetValue<string>() == "c-one");
	REQUIRE(result.data.GetValue(0, 1).GetValue<string>() == "b-two");
	REQUIRE(result.data.GetValue(0, 2).IsNull());
	REQUIRE(result.metrics.delta_scattered_values == 3);
	REQUIRE(result.metrics.delta_decoded_pages == 1);

	REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	auto persisted = domain.CaptureSnapshot()->Read(table, 1, 1, 0, 3, VALUE_ONLY);
	REQUIRE(persisted.data.GetValue(0, 0) == result.data.GetValue(0, 0));
	REQUIRE(persisted.data.GetValue(0, 1) == result.data.GetValue(0, 1));
	REQUIRE(persisted.data.GetValue(0, 2).IsNull());
	REQUIRE(persisted.metrics.delta_scattered_values == 3);
}

TEST_CASE("Cumulative private Delta reads decode one page and release read allocations",
          "[rocks_transaction][rocks_delta_read_resources]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &allocator = manager.GetBufferAllocator();
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("cumulative-history"), 1);
	TableId table;
	{
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		table = transaction->CreateTable({{{1, LogicalType::BIGINT, false}, {2, LogicalType::VARCHAR, true}}, 1, {1}});
		transaction->FinishStatement();
		transaction->BeginStatement();
		DataChunk input;
		input.Initialize(allocator, {LogicalType::BIGINT, LogicalType::VARCHAR});
		FlatVector::Writer<int64_t>(input.data[0], 1).WriteValue(1);
		FlatVector::Writer<string_t>(input.data[1], 1).WriteValue(string_t(string(65536, 'z')));
		transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		transaction->FinishStatement();
		const auto target = transaction->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
		REQUIRE(target.has_value());
		for (idx_t version = 0; version < 128; ++version) {
			transaction->BeginStatement();
			DataChunk update;
			update.Initialize(allocator, {LogicalType::VARCHAR});
			FlatVector::Writer<string_t>(update.data[0], 1)
			    .WriteValue(string_t(string(65536, char('a' + version % 20))));
			transaction->Stage(table, 1, MutationKind::UPDATE, update, VALUE_ONLY,
			                   std::span<const RowTarget>(&*target, 1));
			transaction->FinishStatement();
		}
		REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	}
	auto snapshot = domain.CaptureSnapshot();
	snapshot->RowGroup(table, 1);
	const auto baseline = manager.GetUsedMemory();
	{
		auto result = snapshot->Read(table, 1, 1, 0, 1, VALUE_ONLY);
		REQUIRE(result.data.GetValue(0, 0).GetValue<string>() == string(65536, 'h'));
		REQUIRE(result.metrics.delta_records == 1);
		REQUIRE(result.metrics.delta_decoded_pages == 1);
		REQUIRE(result.metrics.delta_scattered_values == 1);
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
}

TEST_CASE("Storage statements hide pending chunks then share nullable column overlays across reads and lookup",
          "[rocks_transaction]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &allocator = BufferAllocator::Get(*db.instance);
	StorageDomain domain(fs, manager, TestCreatePath("domain-overlay"), 1);
	const auto table = Seed(domain);
	auto old = domain.CaptureSnapshot();
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	DataChunk first;
	Rows(first, allocator, {{1, 10}, {2, std::nullopt}});
	transaction->Stage(table, 1, MutationKind::INSERT, first, BOTH);
	REQUIRE_THROWS(transaction->RowGroup(table, 1));
	REQUIRE(std::make_unique<StorageSnapshot>(*transaction)->RowGroups(table, 1).empty());
	REQUIRE_FALSE(transaction->Lookup(table, 1, EncodePrimaryKey(int64_t(1))).has_value());
	DataChunk second;
	Rows(second, allocator, {{3, 30}});
	transaction->Stage(table, 1, MutationKind::INSERT, second, BOTH);
	transaction->FinishStatement();
	REQUIRE(transaction->RowGroup(table, 1).row_count == 3);
	auto rows = transaction->Read(table, 1, 1, 0, 3, BOTH, true);
	REQUIRE(rows.data.size() == 3);
	REQUIRE(rows.data.GetValue(1, 1).IsNull());
	REQUIRE(rows.metrics.primary_index_gets == 0);
	transaction->BeginStatement();
	DataChunk update;
	update.Initialize(allocator, {LogicalType::BIGINT});
	{
		auto writer = FlatVector::Writer<int64_t>(update.data[0], 1);
		writer.WriteValue(55);
	}
	transaction->Stage(table, 1, MutationKind::UPDATE, update, VALUE_ONLY,
	                   std::span<const RowTarget>(&rows.targets[1], 1));
	REQUIRE(transaction->Read(table, 1, 1, 0, 3, BOTH).data.GetValue(1, 1).IsNull());
	transaction->FinishStatement();
	REQUIRE(transaction->Read(table, 1, 1, 0, 3, BOTH).data.GetValue(1, 1).GetValue<int64_t>() == 55);
	transaction->BeginStatement();
	DataChunk no_values;
	transaction->Stage(table, 1, MutationKind::DELETE, no_values, {}, std::span<const RowTarget>(&rows.targets[0], 1));
	transaction->AbortStatement();
	REQUIRE(transaction->Read(table, 1, 1, 0, 3, BOTH).data.size() == 3);
	REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	REQUIRE(old->RowGroups(table, 1).empty());
	auto current = domain.CaptureSnapshot();
	auto result = current->Read(table, 1, 1, 0, 3, BOTH);
	REQUIRE(result.data.GetValue(1, 1).GetValue<int64_t>() == 55);
	REQUIRE(result.metrics.primary_index_gets == 0);
	REQUIRE(result.metrics.delta_records > 0);
}

TEST_CASE("Storage late duplicate chunks invalidate a transaction without publishing any rows", "[rocks_transaction]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(fs, manager, TestCreatePath("domain-duplicate"), 1);
	const auto table = Seed(domain);
	const auto baseline = manager.GetUsedMemory();
	{
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		DataChunk first;
		Rows(first, BufferAllocator::Get(*db.instance), {{1, 10}});
		transaction->Stage(table, 1, MutationKind::INSERT, first, BOTH);
		REQUIRE_THROWS(transaction->Stage(table, 1, MutationKind::INSERT, first, BOTH));
		REQUIRE_THROWS(transaction->FinishStatement());
		REQUIRE_THROWS(transaction->PrepareCommit());
		transaction->Rollback();
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
	auto snapshot = domain.CaptureSnapshot();
	REQUIRE(snapshot->RowGroups(table, 1).empty());
	REQUIRE_FALSE(snapshot->Lookup(table, 1, EncodePrimaryKey(int64_t(1))).has_value());
}

TEST_CASE("Storage pending inserts flush to pinned Base preserving same-commit later Delta updates",
          "[rocks_snapshot]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &allocator = BufferAllocator::Get(*db.instance);
	StorageDomain domain(fs, manager, TestCreatePath("domain-base"), 1);
	const auto table = Seed(domain);
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	DataChunk input;
	Rows(input, allocator, {{1, 10}, {2, std::nullopt}, {3, 30}});
	transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	transaction->FinishStatement();
	auto rows = transaction->Read(table, 1, 1, 0, 3, BOTH, true);
	REQUIRE(rows.data.GetValue(0, 0).GetValue<int64_t>() == 1);
	REQUIRE(rows.metrics.base_ranges > 0);
	REQUIRE(rows.metrics.delta_records == 0);
	transaction->BeginStatement();
	DataChunk update;
	update.Initialize(allocator, {LogicalType::BIGINT});
	{
		auto writer = FlatVector::Writer<int64_t>(update.data[0], 1);
		writer.WriteValue(99);
	}
	transaction->Stage(table, 1, MutationKind::UPDATE, update, VALUE_ONLY,
	                   std::span<const RowTarget>(&rows.targets[0], 1));
	transaction->FinishStatement();
	REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	auto flush = domain.Begin();
	flush->BeginStatement();
	REQUIRE(flush->StageBaseFlush(table, 1, 1).row_groups == 1);
	flush->FinishStatement();
	REQUIRE(Commit(*flush).state == CommitState::COMMITTED);
	ObjectId object;
	{
		auto snapshot = domain.CaptureSnapshot();
		auto files = snapshot->BaseFiles(table, 1);
		REQUIRE(files.size() == 1);
		object = files[0].object_id;
		REQUIRE(domain.IsFilePinned(object));
		auto result = snapshot->Read(table, 1, 1, 0, 3, BOTH);
		REQUIRE(result.data.GetValue(1, 0).GetValue<int64_t>() == 99);
		REQUIRE(result.data.GetValue(1, 1).IsNull());
		REQUIRE(result.metrics.delta_records == 1);
	}
	REQUIRE(domain.IsFilePinned(object));
	flush.reset();
	REQUIRE_FALSE(domain.IsFilePinned(object));
}

TEST_CASE("Storage Base appends own four native types and binary string keys across input reuse and row ranges",
          "[rocks_transaction][rocks_snapshot]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.delta_rows_per_range = 2;
	StorageDomain domain(fs, manager, TestCreatePath("types-base"), 1, options);
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	const auto table = transaction->CreateTable({{{1, LogicalType::VARCHAR, false},
	                                              {2, LogicalType::DOUBLE, true},
	                                              {3, LogicalType::BOOLEAN, true},
	                                              {4, LogicalType::BIGINT, true}},
	                                             1,
	                                             {1}});
	transaction->FinishStatement();
	transaction->BeginStatement();
	DataChunk input;
	input.Initialize(manager.GetBufferAllocator(),
	                 {LogicalType::VARCHAR, LogicalType::DOUBLE, LogicalType::BOOLEAN, LogicalType::BIGINT});
	const string binary("alpha\0tail", 10);
	{
		auto writer = FlatVector::Writer<string_t>(input.data[0], 3);
		writer.WriteValue(string_t(binary));
		writer.WriteValue(string_t("beta"));
		writer.WriteValue(string_t("gamma"));
	}
	{
		auto writer = FlatVector::Writer<double>(input.data[1], 3);
		writer.WriteValue(1.5);
		writer.WriteNull();
		writer.WriteValue(-2.25);
	}
	{
		auto writer = FlatVector::Writer<bool>(input.data[2], 3);
		writer.WriteValue(true);
		writer.WriteValue(false);
		writer.WriteNull();
	}
	{
		auto writer = FlatVector::Writer<int64_t>(input.data[3], 3);
		writer.WriteNull();
		writer.WriteValue(INT64_MIN);
		writer.WriteValue(INT64_MAX);
	}
	const std::array<uint32_t, 4> columns {1, 2, 3, 4};
	transaction->Stage(table, 1, MutationKind::INSERT, input, columns);
	input.Reset();
	transaction->FinishStatement();
	REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	auto snapshot = domain.CaptureSnapshot();
	const auto found = snapshot->Lookup(table, 1, EncodePrimaryKey(std::string_view(binary)));
	REQUIRE(found.has_value());
	REQUIRE(found->identity.encoded_primary_key == EncodePrimaryKey(std::string_view(binary)));
	auto result = snapshot->Read(table, 1, 1, 1, 2, columns, true);
	REQUIRE(result.data.size() == 2);
	REQUIRE(result.data.GetValue(0, 0).GetValue<string>() == "beta");
	REQUIRE(result.data.GetValue(1, 0).IsNull());
	REQUIRE(result.data.GetValue(1, 1).GetValue<double>() == -2.25);
	REQUIRE_FALSE(result.data.GetValue(2, 0).GetValue<bool>());
	REQUIRE(result.data.GetValue(2, 1).IsNull());
	REQUIRE(result.data.GetValue(3, 0).GetValue<int64_t>() == INT64_MIN);
	REQUIRE(result.data.GetValue(3, 1).GetValue<int64_t>() == INT64_MAX);
	REQUIRE(result.targets[0].location.ordinal == 1);
	REQUIRE(result.metrics.primary_index_gets == 0);
}

TEST_CASE(
    "Storage cross table and tablet writes publish atomically and conservative write conflicts reject stale offsets",
    "[rocks_transaction][rocks_snapshot]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(fs, manager, TestCreatePath("data-atomic"), 1);
	const auto first = Seed(domain, true);
	const auto second = Seed(domain);
	auto before = domain.CaptureSnapshot();
	auto writer = domain.Begin();
	writer->BeginStatement();
	DataChunk input;
	Rows(input, manager.GetBufferAllocator(), {{1, 10}});
	writer->Stage(first, 1, MutationKind::INSERT, input, BOTH);
	DataChunk other_tablet;
	Rows(other_tablet, manager.GetBufferAllocator(), {{9, 90}});
	writer->Stage(first, 2, MutationKind::INSERT, other_tablet, BOTH);
	writer->Stage(second, 1, MutationKind::INSERT, input, BOTH);
	writer->FinishStatement();
	auto prepared = writer->PrepareCommit();
	REQUIRE(domain.CaptureSnapshot()->RowGroups(second, 1).empty());
	REQUIRE(writer->Commit(*prepared).state == CommitState::COMMITTED);
	auto after = domain.CaptureSnapshot();
	REQUIRE(after->RowGroup(first, 1).row_count == 1);
	REQUIRE(after->RowGroup(first, 2).row_count == 1);
	REQUIRE(after->RowGroup(second, 1).row_count == 1);
	REQUIRE(before->RowGroups(first, 2).empty());
	auto a = domain.Begin();
	auto b = domain.Begin();
	a->BeginStatement();
	b->BeginStatement();
	DataChunk a_rows;
	DataChunk b_rows;
	Rows(a_rows, manager.GetBufferAllocator(), {{2, 20}});
	Rows(b_rows, manager.GetBufferAllocator(), {{3, 30}});
	a->Stage(first, 1, MutationKind::INSERT, a_rows, BOTH);
	b->Stage(first, 2, MutationKind::INSERT, b_rows, BOTH);
	a->FinishStatement();
	b->FinishStatement();
	REQUIRE(Commit(*a).state == CommitState::COMMITTED);
	REQUIRE(Commit(*b).state == CommitState::REJECTED);
	REQUIRE_FALSE(domain.CaptureSnapshot()->Lookup(first, 2, EncodePrimaryKey(int64_t(3))).has_value());
}

TEST_CASE("Storage primary delete and reinsert allocates a new ordinal without resurrecting old patches",
          "[rocks_transaction][rocks_snapshot]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("data-reinsert-ordinal"), 1);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk original;
	Rows(original, manager.GetBufferAllocator(), {{1, 10}});
	insert->Stage(table, 1, MutationKind::INSERT, original, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto old = domain.CaptureSnapshot();
	auto target = old->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
	REQUIRE(target.has_value());
	auto replace = domain.Begin();
	replace->BeginStatement();
	DataChunk empty;
	replace->Stage(table, 1, MutationKind::DELETE, empty, {}, std::span<const RowTarget>(&*target, 1));
	replace->FinishStatement();
	replace->BeginStatement();
	DataChunk replacement;
	Rows(replacement, manager.GetBufferAllocator(), {{1, std::nullopt}});
	replace->Stage(table, 1, MutationKind::INSERT, replacement, BOTH);
	replace->FinishStatement();
	REQUIRE(Commit(*replace).state == CommitState::COMMITTED);
	auto current = domain.CaptureSnapshot();
	auto result = current->Read(table, 1, 1, 0, 2, BOTH, true);
	REQUIRE(result.data.size() == 1);
	REQUIRE(result.data.GetValue(1, 0).IsNull());
	REQUIRE(result.targets[0].location != target->location);
	REQUIRE(result.targets[0].location.ordinal == 1);
	REQUIRE(old->Read(table, 1, 1, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
}

TEST_CASE("Storage private Base payload quota rejects the complete transaction without creating a file",
          "[rocks_transaction][rocks_snapshot]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("data-base-budget");
	StorageOptions options;
	options.max_private_base_bytes = 100;
	StorageDomain domain(fs, manager, root, 1, options);
	const auto table = Seed(domain);
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	DataChunk input;
	Rows(input, manager.GetBufferAllocator(), {{1, 10}});
	REQUIRE_THROWS(transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH));
	REQUIRE_THROWS(transaction->FinishStatement());
	REQUIRE_THROWS(transaction->PrepareCommit());
	transaction->Rollback();
	REQUIRE(domain.CaptureSnapshot()->RowGroups(table, 1).empty());
	bool empty = true;
	if (fs.DirectoryExists(fs.JoinPath(root, "base"))) {
		REQUIRE(fs.ListFiles(fs.JoinPath(root, "base"), [&](const string &, bool) { empty = false; }));
	}
	REQUIRE(empty);
}

TEST_CASE("Storage primary key uniqueness applies across every tablet in one logical table",
          "[rocks_transaction][rocks_snapshot]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("data-table-pk"), 1);
	const auto table = Seed(domain, true);
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	DataChunk input;
	Rows(input, manager.GetBufferAllocator(), {{1, 10}});
	transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	REQUIRE_THROWS(transaction->Stage(table, 2, MutationKind::INSERT, input, BOTH));
	REQUIRE_THROWS(transaction->FinishStatement());
	REQUIRE_THROWS(transaction->PrepareCommit());
	transaction->Rollback();
	auto snapshot = domain.CaptureSnapshot();
	REQUIRE(snapshot->RowGroups(table, 1).empty());
	REQUIRE(snapshot->RowGroups(table, 2).empty());
}

TEST_CASE("Storage target key copies share the read metadata budget while value only scans remain available",
          "[rocks_transaction]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.max_metadata_bytes = 4096;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("data-target-budget"), 1,
	                     options);
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	const auto table =
	    transaction->CreateTable({{{1, LogicalType::VARCHAR, false}, {2, LogicalType::BIGINT, true}}, 1, {1}});
	transaction->FinishStatement();
	transaction->BeginStatement();
	DataChunk input;
	input.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR, LogicalType::BIGINT});
	const string first(1000, 'a');
	const string second(1000, 'b');
	const string third(1000, 'c');
	{
		auto writer = FlatVector::Writer<string_t>(input.data[0], 3);
		writer.WriteValue(string_t(first));
		writer.WriteValue(string_t(second));
		writer.WriteValue(string_t(third));
	}
	{
		auto writer = FlatVector::Writer<int64_t>(input.data[1], 3);
		writer.WriteValue(1);
		writer.WriteValue(2);
		writer.WriteValue(3);
	}
	transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	transaction->FinishStatement();
	REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	auto snapshot = domain.CaptureSnapshot();
	REQUIRE(snapshot->Read(table, 1, 1, 0, 3, BOTH, false).data.size() == 3);
	REQUIRE_THROWS(snapshot->Read(table, 1, 1, 0, 3, BOTH, true));
	REQUIRE(snapshot->Read(table, 1, 1, 0, 3, BOTH, false).data.size() == 3);
}

TEST_CASE("Overlapping rewrite batches fall back under shared memory pressure and reuse released capacity",
          "[rocks_transaction][rocks_prepare][rocks_rewrite_batch_pressure]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto baseline = manager.GetUsedMemory();
	const auto limit = manager.GetMaxMemory();
	constexpr idx_t count = 8192;
	constexpr idx_t budget = 2 * 1024 * 1024;
	{
		Reservation buffer(manager, 0), metadata(manager, 0);
		PreparedWriteBatch batch(buffer, metadata, 0, budget);
		const auto initial = buffer.bytes;
		const auto estimate = count * (STORAGE_NAMESPACE_BYTES + 8 + 16);
		manager.SetMemoryLimit(baseline + 2 * estimate + 8192);
		rocksdb::WriteBatch expected;
		{
			Reservation other_buffer(manager, 0), other_metadata(manager, 0);
			PreparedWriteBatch other(other_buffer, other_metadata, 0, budget);
			other.TryReservePrimaryKeys(count);
			REQUIRE(other_buffer.bytes >= estimate);
			const auto occupied = manager.GetUsedMemory();
			batch.TryReservePrimaryKeys(count);
			REQUIRE(buffer.bytes == initial);
			REQUIRE(manager.GetUsedMemory() == occupied);
			const auto key = EncodePrimaryIndexKey({KeyDomain::PRIMARY_KEY, 1, 1, 1}, EncodePrimaryKey(int64_t(7)));
			const auto value = Number(1);
			batch.PutRecord(key, value);
			Check(expected.Put(key, value));
			REQUIRE(batch.Data() == expected.Data());
			REQUIRE(buffer.bytes > initial);
			REQUIRE(other_buffer.bytes == other.Metrics().native_buffer_capacity);
		}
		batch.TryReservePrimaryKeys(count);
		REQUIRE(buffer.bytes >= estimate);
		batch.Freeze();
		REQUIRE(batch.Data() == expected.Data());
		REQUIRE(buffer.bytes == batch.Metrics().native_buffer_capacity);
		REQUIRE_THROWS(batch.TryReservePrimaryKeys(count));
	}
	manager.SetMemoryLimit(limit);
	REQUIRE(manager.GetUsedMemory() == baseline);
}

TEST_CASE("Prepared Delta batches preserve native bytes and enforce exact limits",
          "[rocks_transaction][rocks_prepare]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &allocator = manager.GetBufferAllocator();
	MetadataChanges changes;
	rocksdb::WriteBatch expected;
	for (uint32_t column = 1; column <= 4; ++column) {
		const DeltaKey key {{KeyDomain::DELTA, 1, 1, 1}, 1, column, 0};
		Vector value(LogicalType::BIGINT);
		FlatVector::Writer<int64_t>(value, 1).WriteValue(column);
		const std::array<DeltaPosition, 1> positions {{{0}}};
		auto delta = make_shared_ptr<MetadataChanges::Delta>();
		delta->record = EncodeDeltaRecord(key, positions, value, {2048, 2, column}, allocator, 4096);
		const auto bytes = delta->record.View();
		Check(expected.Put(EncodeDeltaKey(key), rocksdb::Slice(bytes.data(), bytes.size())));
		changes.deltas.emplace(EncodeDeltaKey(key), std::move(delta));
		if (column == 1) {
			Reservation buffer(manager, 0), metadata(manager, 0);
			PreparedWriteBatch batch(buffer, metadata, 0, 4096);
			batch.PutDeltas(changes);
			REQUIRE(batch.Data() == expected.Data());
			const auto capacity = buffer.bytes;
			batch.PutRecord(Key(KeyDomain::CATALOG, 1), EncodeSnapshot({1, 1, 1, 5}));
			batch.PutRecord(TaggedKey(KeyDomain::COMMIT_RECEIPT, 1, 'R', 1), Number(1));
			batch.Freeze();
			REQUIRE(buffer.bytes == capacity);
		}
	}
	const auto before = manager.GetUsedMemory();
	for (const auto limit : {expected.GetDataSize(), expected.GetDataSize() + 4096, expected.GetDataSize() - 1}) {
		Reservation buffer(manager, 0), metadata(manager, 0);
		PreparedWriteBatch batch(buffer, metadata, 0, limit);
		const auto initial = buffer.bytes;
		REQUIRE_FALSE(buffer.TryGrow(UINT64_MAX));
		REQUIRE(buffer.bytes == initial);
		if (limit < expected.GetDataSize()) {
			REQUIRE_THROWS(batch.PutDeltas(changes));
			continue;
		}
		batch.PutDeltas(changes);
		batch.Freeze();
		REQUIRE(batch.Data() == expected.Data());
		REQUIRE(buffer.bytes == batch.Metrics().native_buffer_capacity);
		const auto frozen_bytes = buffer.bytes;
		REQUIRE_THROWS(batch.PutDeltas(changes));
		REQUIRE(buffer.bytes == frozen_bytes);
		REQUIRE(batch.Data() == expected.Data());
	}
	REQUIRE(manager.GetUsedMemory() == before);
}

TEST_CASE("Storage prepares an owned serialized batch with bounded native reservation before touching the WAL",
          "[rocks_transaction][rocks_prepare]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("prepare-ownership"), 1);
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	transaction->SetCatalogRecord(1, string(500, 'x'));
	transaction->FinishStatement();
	const auto before_control = domain.Metrics().native_sequence;
	domain.HasDiskWritePressure();
	REQUIRE(domain.Metrics().native_sequence == before_control);
	const auto memory = manager.GetUsedMemory();
	const auto sequence = domain.Metrics().native_sequence;
	auto prepared = transaction->PrepareCommit();
	const auto metrics = prepared->Metrics();
	REQUIRE(metrics.serialized_bytes > 500);
	REQUIRE(metrics.mutation_count >= 3);
	REQUIRE(metrics.native_buffer_capacity >= metrics.serialized_bytes);
	REQUIRE(metrics.reserved_bytes >= metrics.native_buffer_capacity);
	REQUIRE(metrics.reserved_bytes <= metrics.serialized_bytes * 8 + 4096);
	REQUIRE(manager.GetUsedMemory() > memory);
	REQUIRE(domain.Metrics().native_sequence == sequence);
	REQUIRE_THROWS(transaction->BeginStatement());
	{
		auto foreign = domain.Begin();
		REQUIRE_THROWS(foreign->Commit(*prepared));
		foreign->FinishRead();
	}
	REQUIRE(transaction->Commit(*prepared).state == CommitState::COMMITTED);
	REQUIRE_THROWS(transaction->Commit(*prepared));
	prepared.reset();
	REQUIRE(manager.GetUsedMemory() == memory);
}

TEST_CASE("Storage prepared batches stamp actual publication versions after unrelated commits",
          "[rocks_transaction][rocks_prepare]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("prepare-stamps"), 1);
	const auto first = Seed(domain);
	const auto second = Seed(domain);
	{
		auto initial = domain.Begin();
		initial->BeginStatement();
		DataChunk values;
		Rows(values, manager.GetBufferAllocator(), {{9, 90}});
		initial->Stage(second, 1, MutationKind::INSERT, values, BOTH);
		initial->FinishStatement();
		REQUIRE(Commit(*initial).state == CommitState::COMMITTED);
		auto target = domain.CaptureSnapshot()->Lookup(second, 1, EncodePrimaryKey(int64_t(9)));
		REQUIRE(target.has_value());
		auto patch = domain.Begin();
		patch->BeginStatement();
		DataChunk value;
		value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
		{
			auto writer = FlatVector::Writer<int64_t>(value.data[0], 1);
			writer.WriteValue(99);
		}
		patch->Stage(second, 1, MutationKind::UPDATE, value, VALUE_ONLY, std::span<const RowTarget>(&*target, 1));
		patch->FinishStatement();
		REQUIRE(Commit(*patch).state == CommitState::COMMITTED);
	}
	const auto previous = domain.CaptureSnapshot()->Descriptor();
	auto a = domain.Begin();
	auto b = domain.Begin();
	DataChunk input;
	Rows(input, manager.GetBufferAllocator(), {{1, 10}});
	a->BeginStatement();
	a->Stage(first, 1, MutationKind::INSERT, input, BOTH);
	a->FinishStatement();
	b->BeginStatement();
	b->Stage(second, 1, MutationKind::INSERT, input, BOTH);
	b->FinishStatement();
	auto b_prepared = b->PrepareCommit();
	REQUIRE(b_prepared->Metrics().serialized_bytes > 0);
	const auto a_commit = Commit(*a);
	REQUIRE(a_commit.state == CommitState::COMMITTED);
	const auto b_commit = b->Commit(*b_prepared);
	REQUIRE(b_commit.state == CommitState::COMMITTED);
	REQUIRE(b_commit.commit_version > a_commit.commit_version);
	auto snapshot = domain.CaptureSnapshot();
	REQUIRE(snapshot->Descriptor().schema_version == previous.schema_version);
	REQUIRE(snapshot->Descriptor().manifest_version == previous.manifest_version + 2);
	REQUIRE(snapshot->Descriptor().commit_version == b_commit.commit_version);
	REQUIRE(snapshot->Table(second).write_version == b_commit.commit_version);
	auto result = snapshot->Read(second, 1, 1, 0, 2, BOTH);
	REQUIRE(result.data.GetValue(1, 0).GetValue<int64_t>() == 99);
	REQUIRE(result.data.GetValue(1, 1).GetValue<int64_t>() == 10);
	REQUIRE(domain.ResolveCommit(b_commit.transaction_id).commit_version == b_commit.commit_version);
}

TEST_CASE("Storage prepare budget failure happens before WAL publication and releases its native allocations",
          "[rocks_transaction][rocks_prepare]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("prepare-budget"), 1);
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	transaction->SetCatalogRecord(1, string(4096, 'x'));
	transaction->FinishStatement();
	const auto memory = manager.GetUsedMemory();
	const auto sequence = domain.Metrics().native_sequence;
	const auto limit = manager.GetMaxMemory();
	manager.SetMemoryLimit(memory + 128);
	REQUIRE_THROWS(transaction->PrepareCommit());
	manager.SetMemoryLimit(limit);
	REQUIRE(manager.GetUsedMemory() == memory);
	REQUIRE(domain.Metrics().native_sequence == sequence);
	transaction->Rollback();
	REQUIRE_FALSE(domain.CaptureSnapshot()->CatalogRecord(1).has_value());
}

TEST_CASE("Original maximum primary key remains readable with bounded snapshot metadata",
          "[rocks_transaction][rocks_original_primary_key]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	SECTION("insufficient rowgroup manifest budget") {
		options.max_metadata_bytes = 2048;
	}
	SECTION("bounded metadata accepts the original maximum key") {
		options.max_metadata_bytes = 4096;
	}
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("primary-record-budget");
	auto domain = make_uniq<StorageDomain>(fs, manager, root, 1);
	auto transaction = domain->Begin();
	transaction->BeginStatement();
	const auto table = transaction->CreateTable({{{1, LogicalType::VARCHAR, false}}, 1, {1}});
	transaction->FinishStatement();
	transaction->BeginStatement();
	DataChunk input;
	input.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR});
	const string key(1024, 'x');
	{
		auto writer = FlatVector::Writer<string_t>(input.data[0], 1);
		writer.WriteValue(string_t(key));
	}
	const std::array<uint32_t, 1> columns {1};
	transaction->Stage(table, 1, MutationKind::INSERT, input, columns);
	transaction->FinishStatement();
	REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	transaction.reset();
	domain.reset();
	domain = make_uniq<StorageDomain>(fs, manager, root, 1, options);
	auto snapshot = domain->CaptureSnapshot();
	if (options.max_metadata_bytes == 2048) {
		REQUIRE(ROW_TARGET_FIXED_BYTES + key.size() < options.max_metadata_bytes);
		REQUIRE_NOTHROW(snapshot->Table(table));
		REQUIRE_THROWS_WITH(snapshot->RowGroup(table, 1, 1), Catch::Contains("budget"));
		REQUIRE_THROWS_WITH(snapshot->Lookup(table, 1, key), Catch::Contains("budget"));
		return;
	}
	std::optional<RowTarget> target;
	REQUIRE_NOTHROW(target = snapshot->Lookup(table, 1, key));
	REQUIRE(target.has_value());
	auto result = snapshot->Read(table, 1, target->location.row_group_id, target->location.ordinal, 1, columns);
	REQUIRE(result.data.GetValue(0, 0).GetValue<string>() == key);
}

TEST_CASE("Original tablet group IDs are local and empty tablets have no directory group", "[rocks_tablet_head]") {
	bool initial = false;
	SECTION("empty directory") {
		initial = true;
	}
	SECTION("local sequential allocation independent of Base objects and other tablets") {
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager,
	                     TestCreatePath(initial ? "head-empty" : "head-local-groups"), 1, options);
	const auto table = Seed(domain, true);
	const auto other = Seed(domain);
	if (initial) {
		REQUIRE(domain.CaptureSnapshot()->RowGroups(table, 1).empty());
		REQUIRE(domain.CaptureSnapshot()->RowGroups(table, 2).empty());
		return;
	}
	auto append = [&](TableId target, TabletId tablet, int64_t key) {
		auto write = domain.Begin();
		write->BeginStatement();
		DataChunk row;
		Rows(row, manager.GetBufferAllocator(), {{key, key * 10}});
		write->Stage(target, tablet, MutationKind::INSERT, row, BOTH);
		write->FinishStatement();
		REQUIRE(Commit(*write).state == CommitState::COMMITTED);
		return *domain.CaptureSnapshot()->Lookup(target, tablet, EncodePrimaryKey(key));
	};
	REQUIRE(append(table, 1, 1).location.row_group_id == 1);
	REQUIRE(append(table, 2, 11).location.row_group_id == 1);
	REQUIRE(append(other, 1, 21).location.row_group_id == 1);
	REQUIRE(append(table, 1, 2).location.row_group_id == 2);
	REQUIRE(append(table, 2, 12).location.row_group_id == 2);
	REQUIRE(append(table, 1, 3).location.row_group_id == 3);
}
TEST_CASE("Original rewrite restores the previous active group instead of appending to the directory tail",
          "[rocks_tablet_head_active]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 3;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("head-active-after-rewrite"),
	                     1, options);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk first;
	Rows(first, manager.GetBufferAllocator(), {{1, 10}, {2, 20}, {3, 30}});
	insert->Stage(table, 1, MutationKind::INSERT, first, BOTH);
	DataChunk second;
	Rows(second, manager.GetBufferAllocator(), {{4, 40}});
	insert->Stage(table, 1, MutationKind::INSERT, second, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	const auto source = *domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
	const auto active = *domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(4)));
	auto maintenance = domain.Begin();
	maintenance->BeginStatement();
	maintenance->StageCompaction(table, 1, source.location.row_group_id,
	                             CompactionOptions {CompactionMode::kRewriteRows});
	maintenance->FinishStatement();
	REQUIRE(Commit(*maintenance).state == CommitState::COMMITTED);
	auto append = domain.Begin();
	append->BeginStatement();
	DataChunk row;
	Rows(row, manager.GetBufferAllocator(), {{5, 50}});
	append->Stage(table, 1, MutationKind::INSERT, row, BOTH);
	append->FinishStatement();
	REQUIRE(Commit(*append).state == CommitState::COMMITTED);
	const auto target = *domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(5)));
	REQUIRE(target.location.row_group_id == active.location.row_group_id);
	REQUIRE(target.location.ordinal == 1);
}

TEST_CASE("Original tablet head codec retains all cursor revision and policy bytes", "[rocks_tablet_head_codec]") {
	using namespace domain_detail;
	TabletMetadata head;
	head.group_max_rows = 65536;
	head.group_max_bytes = 64ULL << 20;
	head.next_group_id = 7;
	head.active_group_id = 3;
	head.next_row_id = 9;
	head.publication_revision = 11;
	const auto encoded = EncodeTabletMetadata(head);
	std::array<uint8_t, 72> golden {};
	golden[0] = 0x31;
	golden[1] = 0x48;
	golden[2] = 0x48;
	golden[3] = 0x59;
	golden[4] = 6;
	golden[8] = 7;
	golden[12] = 3;
	golden[16] = 9;
	golden[24] = 11;
	golden[32] = 1;
	golden[38] = 1;
	golden[43] = 4;
	golden[50] = 0x40;
	golden[56] = 32;
	golden[61] = 0x10;
	golden[66] = 1;
	REQUIRE(encoded == string(reinterpret_cast<const char *>(golden.data()), golden.size()));
	const auto decoded = DecodeTabletMetadata(encoded);
	REQUIRE(decoded.next_group_id == 7);
	REQUIRE(decoded.active_group_id == 3);
	REQUIRE(decoded.next_row_id == 9);
	REQUIRE(decoded.publication_revision == 11);
	REQUIRE(decoded.group_max_rows == 65536);
	REQUIRE(decoded.group_max_bytes == 64ULL * 1024 * 1024);
	REQUIRE(decoded.page_max_bytes == 4ULL * 1024 * 1024);
	REQUIRE(decoded.delta_page_rows == 4096);
	REQUIRE(decoded.bitmap_merge_max_operands == 32);
	REQUIRE(decoded.bitmap_merge_max_bytes == 65536);
	REQUIRE_THROWS(DecodeTabletMetadata(encoded.substr(0, 71)));
	for (idx_t index : {idx_t(4), idx_t(8), idx_t(38), idx_t(61)}) {
		auto bad = encoded;
		bad[index] = 0;
		REQUIRE_THROWS(DecodeTabletMetadata(bad));
	}
}
TEST_CASE("Original tablet revision advances once per finished command with immutable private heads",
          "[rocks_tablet_head_revision]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 3;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("head-command-revision"), 1,
	                     options);
	const auto table = Seed(domain, true);
	Seed(domain);
	auto original = domain.CaptureSnapshot();
	REQUIRE(original->Descriptor().commit_version > 0);
	REQUIRE(original->TabletHead(table, 1).publication_revision == 0);
	REQUIRE(original->TabletHead(table, 1).next_group_id == 1);
	REQUIRE(original->TabletHead(table, 1).active_group_id == 0);
	REQUIRE(original->TabletHead(table, 1).next_row_id == 0);
	auto insert = domain.Begin();
	insert->BeginStatement();
	for (int64_t id : {1, 2}) {
		DataChunk row;
		Rows(row, manager.GetBufferAllocator(), {{id, id * 10}});
		insert->Stage(table, 1, MutationKind::INSERT, row, BOTH);
	}
	insert->FinishStatement();
	auto private_view = std::make_unique<StorageSnapshot>(*insert);
	const auto pending = private_view->TabletHead(table, 1);
	REQUIRE(pending.publication_revision == 1);
	REQUIRE(pending.next_row_id == 2);
	REQUIRE(pending.active_group_id == 1);
	REQUIRE(pending.next_group_id == 2);
	REQUIRE(private_view->TabletHead(table, 2).publication_revision == 0);
	REQUIRE(domain.CaptureSnapshot()->TabletHead(table, 1).publication_revision == 0);
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto change = domain.Begin();
	change->BeginStatement();
	DataChunk third;
	Rows(third, manager.GetBufferAllocator(), {{3, 30}});
	change->Stage(table, 1, MutationKind::INSERT, third, BOTH);
	change->AbortStatement();
	REQUIRE_FALSE(change->HasWrites());
	change->BeginStatement();
	const auto target = *change->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
	DataChunk value;
	value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
	FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(77);
	change->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
	change->FinishStatement();
	auto changed_view = std::make_unique<StorageSnapshot>(*change);
	change->Rollback();
	REQUIRE(changed_view->TabletHead(table, 1).publication_revision == 2);
	REQUIRE(changed_view->TabletHead(table, 1).next_row_id == 2);
	REQUIRE(changed_view->TabletHead(table, 1).active_group_id == 1);
	REQUIRE(domain.CaptureSnapshot()->TabletHead(table, 1).publication_revision == 1);
	REQUIRE(private_view->TabletHead(table, 1).publication_revision == 1);
	REQUIRE(original->TabletHead(table, 1).publication_revision == 0);
	auto append = domain.Begin();
	append->BeginStatement();
	append->Stage(table, 1, MutationKind::INSERT, third, BOTH);
	append->FinishStatement();
	REQUIRE(Commit(*append).state == CommitState::COMMITTED);
	const auto current = domain.CaptureSnapshot()->TabletHead(table, 1);
	REQUIRE(current.publication_revision == 2);
	REQUIRE(current.next_row_id == 3);
	REQUIRE(current.active_group_id == 0);
	REQUIRE(current.next_group_id == 2);
	REQUIRE(domain.CaptureSnapshot()->TabletHead(table, 2).publication_revision == 0);
}
TEST_CASE("Original tablet counter exhaustion cannot publish new rows or groups", "[rocks_tablet_head_capacity]") {
	using namespace domain_detail;
	uint32_t mode = 0;
	SECTION("next group capacity") {
	}
	SECTION("next row capacity") {
		mode = 1;
	}
	SECTION("publication revision capacity") {
		mode = 2;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("head-capacity-" + std::to_string(mode));
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
	}
	{
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		const auto key = Key(KeyDomain::TABLET_METADATA, 1, table, 1);
		auto head = DecodeTabletMetadata(core->GetRequired(migration::ForegroundReadOptions(), key));
		if (!mode) {
			head.next_group_id = UINT32_MAX;
		}
		if (mode == 1) {
			head.next_row_id = UINT64_MAX;
		}
		if (mode == 2) {
			head.publication_revision = UINT64_MAX;
		}
		Check(core->db->Put(migration::ForegroundWriteOptions(true), key, EncodeTabletMetadata(head)));
	}
	StorageDomain domain(fs, manager, root, 1);
	const auto before = domain.CaptureSnapshot()->Descriptor().commit_version;
	auto write = domain.Begin();
	write->BeginStatement();
	DataChunk row;
	Rows(row, manager.GetBufferAllocator(), {{1, 10}});
	if (mode == 2) {
		write->Stage(table, 1, MutationKind::INSERT, row, BOTH);
		REQUIRE_THROWS(write->FinishStatement());
	} else {
		REQUIRE_THROWS(write->Stage(table, 1, MutationKind::INSERT, row, BOTH));
	}
	write->Rollback();
	auto snapshot = domain.CaptureSnapshot();
	REQUIRE(snapshot->Descriptor().commit_version == before);
	REQUIRE(snapshot->RowGroups(table, 1).empty());
	REQUIRE_FALSE(snapshot->Lookup(table, 1, EncodePrimaryKey(int64_t(1))));
}

TEST_CASE("New RG defaults apply to new tablets while old persisted geometry survives reopen",
          "[rocks_rg_creation_defaults]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("rg-creation-defaults");
	TableId old_table;
	{
		StorageOptions original;
		original.rowgroup_max_rows = 65536;
		original.rowgroup_max_bytes = 64ULL << 20;
		StorageDomain domain(fs, manager, root, 1, original);
		old_table = Seed(domain);
	}
	{
		StorageDomain domain(fs, manager, root, 1);
		const auto new_table = Seed(domain);
		auto view = domain.CaptureSnapshot();
		const auto old_head = view->TabletHead(old_table, 1);
		const auto new_head = view->TabletHead(new_table, 1);
		REQUIRE(old_head.group_max_rows == 65536);
		REQUIRE(old_head.group_max_bytes == 64ULL << 20);
		REQUIRE(new_head.group_max_rows == 524288);
		REQUIRE(new_head.group_max_bytes == 128ULL << 20);
		REQUIRE(old_head.delta_page_rows == new_head.delta_page_rows);
		REQUIRE(new_head.delta_page_rows == 4096);
		REQUIRE(old_head.bitmap_merge_max_bytes == new_head.bitmap_merge_max_bytes);
		REQUIRE(new_head.bitmap_merge_max_bytes == 65536);
	}
}

TEST_CASE("Original tablet head survives reopen and continues its active group with persisted limits",
          "[rocks_tablet_head_reopen]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("head-native-reopen");
	TableId table;
	{
		StorageOptions options;
		options.rowgroup_max_rows = 3;
		StorageDomain domain(fs, manager, root, 1, options);
		table = Seed(domain);
		auto write = domain.Begin();
		write->BeginStatement();
		DataChunk rows;
		Rows(rows, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
		write->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
		write->FinishStatement();
		REQUIRE(Commit(*write).state == CommitState::COMMITTED);
	}
	StorageOptions changed;
	changed.rowgroup_max_rows = 1;
	StorageDomain domain(fs, manager, root, 1, changed);
	const auto head = domain.CaptureSnapshot()->TabletHead(table, 1);
	REQUIRE(head.group_max_rows == 3);
	REQUIRE(head.active_group_id == 1);
	REQUIRE(head.next_group_id == 2);
	REQUIRE(head.next_row_id == 2);
	REQUIRE(head.publication_revision == 1);
	for (int64_t id : {3, 4}) {
		auto append = domain.Begin();
		append->BeginStatement();
		DataChunk row;
		Rows(row, manager.GetBufferAllocator(), {{id, id * 10}});
		append->Stage(table, 1, MutationKind::INSERT, row, BOTH);
		append->FinishStatement();
		REQUIRE(Commit(*append).state == CommitState::COMMITTED);
	}
	auto snapshot = domain.CaptureSnapshot();
	REQUIRE(snapshot->Lookup(table, 1, EncodePrimaryKey(int64_t(3)))->location.row_group_id == 1);
	REQUIRE(snapshot->Lookup(table, 1, EncodePrimaryKey(int64_t(3)))->location.ordinal == 2);
	REQUIRE(snapshot->Lookup(table, 1, EncodePrimaryKey(int64_t(4)))->location.row_group_id == 2);
	REQUIRE(snapshot->Lookup(table, 1, EncodePrimaryKey(int64_t(4)))->location.ordinal == 0);
	REQUIRE(snapshot->TabletHead(table, 1).next_group_id == 3);
	REQUIRE(snapshot->TabletHead(table, 1).active_group_id == 2);
	REQUIRE(snapshot->TabletHead(table, 1).next_row_id == 4);
	REQUIRE(snapshot->TabletHead(table, 1).publication_revision == 3);
}

namespace {
void CheckOriginalStats(StorageSnapshot &view, TableId table) {
	const auto simple = view.GetStats(table, 1);
	REQUIRE(simple.group_count == 3);
	REQUIRE(simple.page_count == 3);
	REQUIRE(simple.row_count == 5);
	REQUIRE(simple.page_bytes == 470);
	REQUIRE(simple.next_group_id == 3);
	REQUIRE(simple.through_group_id == 3);
	REQUIRE_FALSE(simple.has_more);
	REQUIRE_FALSE(simple.base_layout);
	REQUIRE_FALSE(simple.delta_layout);
	REQUIRE_FALSE(simple.visible_row_count);
	REQUIRE_FALSE(simple.synopsis_layout);
	StatsOptions small;
	small.collect_visible_rows = true;
	small.max_workspace_bytes = 80 * 1024;
	const auto sparse = view.GetStats(table, 1, small);
	REQUIRE(sparse.group_count == 3);
	REQUIRE(*sparse.visible_row_count == 5);
	StatsOptions options;
	options.collect_base_layout = options.collect_delta_layout = true;
	options.collect_visible_rows = options.collect_synopsis = true;
	const auto all = view.GetStats(table, 1, options);
	REQUIRE(*all.visible_row_count == 5);
	REQUIRE(all.base_layout->publication_revision == 3);
	REQUIRE(all.base_layout->delta_page_rows == 1);
	REQUIRE(all.base_layout->pages.size() == 6);
	REQUIRE(all.base_layout->pages[4].group_id == 3);
	REQUIRE(all.base_layout->pages[4].column_ordinal == 0);
	REQUIRE(all.base_layout->pages[4].encoded_bytes == 73);
	REQUIRE(all.delta_layout->chunks.empty());
	REQUIRE(all.synopsis_layout->ranges.size() == 12);
	REQUIRE(all.synopsis_layout->ranges[0].page_ordinal == UINT32_MAX);
	REQUIRE(all.synopsis_layout->ranges[0].values->minimum->GetValue<int64_t>() == 1);
	REQUIRE(all.synopsis_layout->ranges[1].values->maximum->GetValue<int64_t>() == 20);
	REQUIRE(all.base_layout->owner == all.delta_layout->owner);
	REQUIRE(all.base_layout->owner == all.synopsis_layout->owner);
	options.max_groups = 1;
	const auto first = view.GetStats(table, 1, options);
	REQUIRE(first.group_count == 1);
	REQUIRE(first.next_group_id == 1);
	REQUIRE(first.through_group_id == 3);
	REQUIRE(first.has_more);
	options.max_groups = 64;
	options.max_input_bytes = first.input_bytes + 500;
	const auto bounded = view.GetStats(table, 1, options);
	REQUIRE(bounded.group_count == 1);
	REQUIRE(bounded.input_bytes == first.input_bytes);
	REQUIRE(bounded.base_layout->pages.size() == 2);
	REQUIRE(bounded.synopsis_layout->ranges.size() == 4);
	REQUIRE(bounded.has_more);
	options.max_input_bytes = 64ULL << 20;
	options.after_group_id = first.next_group_id;
	options.through_group_id = 2;
	const auto second = view.GetStats(table, 1, options);
	REQUIRE(second.group_count == 1);
	REQUIRE(second.next_group_id == 2);
	REQUIRE_FALSE(second.has_more);
	REQUIRE(second.row_count == 2);
	options.after_group_id = 3;
	const auto empty = view.GetStats(table, 1, options);
	REQUIRE(empty.group_count == 0);
	REQUIRE(empty.base_layout->pages.empty());
	REQUIRE_FALSE(empty.has_more);
	options.after_group_id = 0;
	options.max_input_bytes = 1;
	REQUIRE_THROWS(view.GetStats(table, 1, options));
	options.max_input_bytes = 64ULL << 20;
	options.max_workspace_bytes = 65536;
	REQUIRE_THROWS(view.GetStats(table, 1, options));
	options.max_workspace_bytes = 128ULL << 20;
	options.max_groups = 0;
	REQUIRE_THROWS(view.GetStats(table, 1, options));
	options.max_groups = 64;
	std::stop_source stop;
	stop.request_stop();
	options.stop_token = stop.get_token();
	REQUIRE_THROWS(view.GetStats(table, 1, options));
}
} // namespace
TEST_CASE("Original tablet statistics retain complete groups layouts and bounded continuation",
          "[rocks_tablet_stats]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 2;
	options.delta_rows_per_range = 1;
	migration::NativeResourceOptions limits;
	SECTION("default iterator capacity") {
	}
	SECTION("group and Delta scans share the only iterator slot") {
		limits.max_iterators = 1;
	}
	NativeDeltaOptions backend;
	backend.native_resources = domain_detail::CreateHostNativeResources(manager, limits);
	const auto root = TestCreatePath("original-tablet-stats-" + std::to_string(limits.max_iterators));
	StorageDomain domain(fs, manager, root, 1, options, backend);
	const auto table = Seed(domain, true);
	for (int64_t id : {1, 3, 5}) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		if (id == 5) {
			Rows(input, manager.GetBufferAllocator(), {{5, 50}});
		} else {
			Rows(input, manager.GetBufferAllocator(), {{id, id * 10}, {id + 1, (id + 1) * 10}});
		}
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	auto view = domain.CaptureSnapshot();
	if (limits.max_iterators == 1) {
		REQUIRE(backend.native_resources->TryAcquireIterator());
		StatsOptions stats;
		stats.collect_delta_layout = true;
		REQUIRE_THROWS_MATCHES(
		    view->GetStats(table, 1, stats), std::exception,
		    ExceptionMatches(ExceptionType::TRANSACTION, Catch::Contains("iterator slots exhausted")));
		backend.native_resources->ReleaseIterator();
	}
	CheckOriginalStats(*view, table);

	const auto target = *view->Lookup(table, 1, EncodePrimaryKey(int64_t(3)));
	auto update = domain.Begin();
	update->BeginStatement();
	DataChunk values;
	values.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
	FlatVector::Writer<int64_t>(values.data[0], 1).WriteValue(99);
	update->Stage(table, 1, MutationKind::UPDATE, values, VALUE_ONLY, {&target, 1});
	update->FinishStatement();
	REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	view = domain.CaptureSnapshot();
	StatsOptions cap;
	cap.collect_base_layout = cap.collect_delta_layout = true;
	cap.max_groups = 1;
	const auto first = view->GetStats(table, 1, cap);
	cap.max_groups = 64;
	cap.max_input_bytes = first.input_bytes + 120;
	const auto limited = view->GetStats(table, 1, cap);
	REQUIRE(limited.next_group_id == 1);
	REQUIRE(limited.group_count == 1);
	REQUIRE(limited.input_bytes == first.input_bytes);
	REQUIRE(limited.base_layout->pages.size() == 2);
	REQUIRE(limited.delta_layout->chunks.empty());
	REQUIRE(limited.has_more);

	auto fold = domain.Begin();
	fold->BeginStatement();
	fold->StageCompaction(table, 1, 2);
	fold->FinishStatement();
	StorageSnapshot folded(*fold);
	StatsOptions all;
	all.collect_base_layout = all.collect_delta_layout = all.collect_synopsis = true;
	const auto facts = folded.GetStats(table, 1, all);
	REQUIRE(facts.group_count == 3);
	REQUIRE(facts.base_layout->publication_revision == 5);
	REQUIRE(facts.delta_layout->chunks.empty());
	REQUIRE(facts.synopsis_layout->ranges[5].values->maximum->GetValue<int64_t>() == 99);
	fold->Rollback();
	REQUIRE(domain.CaptureSnapshot()->GetStats(table, 1, all).delta_layout->chunks.size() == 1);
	REQUIRE(backend.native_resources->stats().active_iterators == 0);
}

TEST_CASE("Original tablet statistics share frozen private facts through rollback and retained owners",
          "[rocks_tablet_stats_private]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions settings;
	settings.delta_rows_per_range = 2;
	StorageDomain domain(fs, manager, TestCreatePath("original-stats-private"), 1, settings);
	const auto table = Seed(domain, true);
	{
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{1, 10}, {2, std::nullopt}, {3, 30}});
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	StatsOptions options;
	options.collect_base_layout = options.collect_delta_layout = true;
	options.collect_visible_rows = options.collect_synopsis = true;
	auto old = domain.CaptureSnapshot();
	const auto before = old->GetStats(table, 1, options);
	auto foreign = std::make_shared<domain_detail::HostNativeAdmission>(manager);
	REQUIRE_THROWS(old->GetStats(table, 1, options, foreign));
	REQUIRE(before.synopsis_layout->ranges[1].values->has_null);
	const auto empty = old->GetStats(table, 2, options);
	REQUIRE(empty.through_group_id == 0);
	REQUIRE(empty.group_count == 0);
	REQUIRE(*empty.visible_row_count == 0);
	REQUIRE(empty.base_layout->publication_revision == 0);
	REQUIRE(empty.base_layout->pages.empty());
	REQUIRE(empty.delta_layout->chunks.empty());
	REQUIRE(empty.synopsis_layout->ranges.empty());
	const auto changed = *old->Lookup(table, 1, EncodePrimaryKey(int64_t(3)));
	const auto removed = *old->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	DataChunk update;
	update.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
	FlatVector::Writer<int64_t>(update.data[0], 1).WriteValue(99);
	transaction->Stage(table, 1, MutationKind::UPDATE, update, VALUE_ONLY, {&changed, 1});
	transaction->FinishStatement();
	auto frozen = make_uniq<StorageSnapshot>(*transaction);
	const auto private_facts = frozen->GetStats(table, 1, options);
	REQUIRE(private_facts.delta_layout->publication_revision == 2);
	REQUIRE(private_facts.delta_layout->chunks.size() == 1);
	const auto &chunk = private_facts.delta_layout->chunks[0];
	REQUIRE(chunk.column_ordinal == 1);
	REQUIRE(chunk.chunk_ordinal == 1);
	REQUIRE(chunk.first_row_ordinal == 2);
	REQUIRE(chunk.covered_rows == 1);
	REQUIRE(chunk.encoded_bytes == 123);
	REQUIRE_FALSE(private_facts.synopsis_layout->ranges[1].values);
	REQUIRE_FALSE(private_facts.synopsis_layout->ranges[3].values);
	REQUIRE(private_facts.synopsis_layout->ranges[0].values->maximum->GetValue<int64_t>() == 3);
	transaction->BeginStatement();
	DataChunk no_values;
	transaction->Stage(table, 1, MutationKind::DELETE, no_values, {}, {&removed, 1});
	transaction->FinishStatement();
	auto deleted = make_uniq<StorageSnapshot>(*transaction);
	const auto after = deleted->GetStats(table, 1, options);
	REQUIRE(after.row_count == 3);
	REQUIRE(*after.visible_row_count == 2);
	REQUIRE(after.base_layout->publication_revision == 3);
	transaction->Rollback();
	REQUIRE(*frozen->GetStats(table, 1, options).visible_row_count == 3);
	REQUIRE(*deleted->GetStats(table, 1, options).visible_row_count == 2);
	REQUIRE(old->GetStats(table, 1, options).delta_layout->chunks.empty());
	REQUIRE(domain.CaptureSnapshot()->GetStats(table, 1, options).base_layout->publication_revision == 1);
	frozen.reset();
	deleted.reset();
	REQUIRE(private_facts.delta_layout->chunks[0].encoded_bytes == 123);
	const auto baseline = manager.GetUsedMemory();
	{
		auto facts = old->GetStats(table, 1, options);
		auto retained = facts.base_layout;
		facts = TabletStats {};
		REQUIRE(manager.GetUsedMemory() > baseline);
		REQUIRE(retained->pages[0].row_count == 3);
		retained.reset();
	}
	REQUIRE(manager.GetUsedMemory() == baseline);

	{
		auto committed = domain.Begin();
		committed->BeginStatement();
		committed->Stage(table, 1, MutationKind::UPDATE, update, VALUE_ONLY, {&changed, 1});
		committed->Stage(table, 1, MutationKind::DELETE, no_values, {}, {&removed, 1});
		committed->FinishStatement();
		REQUIRE(Commit(*committed).state == CommitState::COMMITTED);
	}
	const auto native = domain.CaptureSnapshot()->GetStats(table, 1, options);
	REQUIRE(native.row_count == 3);
	REQUIRE(*native.visible_row_count == 2);
	REQUIRE(native.base_layout->publication_revision == 2);
	REQUIRE(native.delta_layout->chunks[0].first_row_ordinal == 2);
	REQUIRE_FALSE(native.synopsis_layout->ranges[1].values);
	REQUIRE(*old->GetStats(table, 1, options).visible_row_count == 3);

	auto maintenance = domain.Begin();
	maintenance->BeginStatement();
	maintenance->StageCompaction(table, 1, 1);
	maintenance->FinishStatement();
	StorageSnapshot rewritten(*maintenance);
	const auto replacement = rewritten.GetStats(table, 1, options);
	REQUIRE(replacement.group_count == 1);
	REQUIRE(replacement.row_count == 2);
	REQUIRE(*replacement.visible_row_count == 2);
	REQUIRE(replacement.next_group_id == 2);
	REQUIRE(replacement.base_layout->publication_revision == 3);
	REQUIRE(replacement.delta_layout->chunks.empty());
	REQUIRE(replacement.synopsis_layout->ranges[1].values->maximum->GetValue<int64_t>() == 99);
	maintenance->Rollback();
	REQUIRE(domain.CaptureSnapshot()->GetStats(table, 1, options).row_count == 3);
}

TEST_CASE("Original tablet statistics do not scan Base data or fill the snapshot group cache",
          "[rocks_tablet_stats_metadata]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.max_metadata_bytes = 8192;
	options.rowgroup_max_rows = 1;
	const auto root = TestCreatePath("original-stats-metadata");
	StorageDomain domain(fs, manager, root, 1, options);
	const auto table = Seed(domain);
	for (int64_t id = 1; id <= 40; ++id) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{id, id * 10}});
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	FlushBase(domain, table, 1, 1);
	auto view = domain.CaptureSnapshot();
	const auto file = view->BaseFiles(table, 1, 1)[0];
	fs.RemoveFile(fs.JoinPath(root, file.relative_locator));
	view = domain.CaptureSnapshot();
	StatsOptions collect;
	collect.collect_base_layout = true;
	const auto stats = view->GetStats(table, 1, collect);
	REQUIRE(stats.group_count == 40);
	REQUIRE(stats.row_count == 40);
	REQUIRE(stats.base_layout->pages.size() == 80);
	REQUIRE(stats.base_layout->pages[78].group_id == 40);
	REQUIRE_FALSE(stats.has_more);
	REQUIRE_THROWS(view->Read(table, 1, 1, 0, 1, BOTH));
}

TEST_CASE("Original statistics keep metadata observation separate from corrupt data and optional sources",
          "[rocks_tablet_stats_corruption]") {
	using namespace domain_detail;
	uint32_t mode = 0;
	SECTION("bad Delta payload is observable metadata but invalid data") {
	}
	SECTION("bad Delta envelope") {
		mode = 1;
	}
	SECTION("missing required synopsis") {
		mode = 2;
	}
	SECTION("bad delete bitmap") {
		mode = 3;
	}
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("original-stats-corruption-" + std::to_string(mode));
	TableId table;
	StorageOptions settings;
	settings.rowgroup_max_rows = 1;
	{
		StorageDomain domain(fs, manager, root, 1, settings);
		table = Seed(domain);
		for (int64_t id : {1, 2}) {
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk input;
			Rows(input, manager.GetBufferAllocator(), {{id, id * 10}});
			insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		auto target = *domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(2)));
		auto update = domain.Begin();
		update->BeginStatement();
		DataChunk values;
		values.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
		FlatVector::Writer<int64_t>(values.data[0], 1).WriteValue(99);
		update->Stage(table, 1, MutationKind::UPDATE, values, VALUE_ONLY, {&target, 1});
		update->FinishStatement();
		REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	}
	{
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, settings, NativeDeltaOptions {});
		rocksdb::WriteBatch batch;
		if (mode < 2) {
			const auto key = EncodeDeltaKey({{KeyDomain::DELTA, 1, table, 1}, 2, 1, 0});
			auto bytes = core->GetRequired({}, key);
			bytes[mode == 0 ? 32 : 0] = 0;
			Check(batch.Put(key, bytes));
		} else if (mode == 2) {
			Check(batch.Delete(SynopsisKey(1, table, 1, 2, 0, UINT32_MAX)));
		} else {
			Check(batch.Put(BitmapKey(1, table, 1, 2), "bad"));
		}
		Check(core->Write(batch));
	}
	StorageDomain domain(fs, manager, root, 1, settings);
	auto view = domain.CaptureSnapshot();
	REQUIRE(view->GetStats(table, 1).group_count == 2);
	StatsOptions options;
	options.collect_base_layout = options.collect_delta_layout = options.collect_synopsis = true;
	options.collect_visible_rows = true;
	if (mode == 0) {
		const auto stats = view->GetStats(table, 1, options);
		REQUIRE(stats.delta_layout->chunks.size() == 1);
		REQUIRE(stats.delta_layout->chunks[0].encoded_bytes == 123);
		REQUIRE_THROWS(view->Read(table, 1, 2, 0, 1, VALUE_ONLY));
	} else {
		REQUIRE_THROWS_MATCHES(view->GetStats(table, 1, options), std::exception,
		                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("")));
	}
}

TEST_CASE("Original synopsis layout owns Native string bounds after snapshots release",
          "[rocks_tablet_stats_strings]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(fs, manager, TestCreatePath("original-stats-strings"), 1);
	TableId table;
	{
		auto create = domain.Begin();
		create->BeginStatement();
		table = create->CreateTable(
		    {{{1, LogicalType::BIGINT, false}, {2, LogicalType::VARCHAR, true}, {3, LogicalType::VARCHAR, true}},
		     1,
		     {1}});
		create->FinishStatement();
		REQUIRE(Commit(*create).state == CommitState::COMMITTED);
	}
	{
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		input.Initialize(manager.GetBufferAllocator(),
		                 {LogicalType::BIGINT, LogicalType::VARCHAR, LogicalType::VARCHAR});
		{
			auto keys = FlatVector::Writer<int64_t>(input.data[0], 3);
			keys.WriteValue(1);
			keys.WriteValue(2);
			keys.WriteValue(3);
			auto values = FlatVector::Writer<string_t>(input.data[1], 3);
			values.WriteValue(string(100, 'a'));
			values.WriteNull();
			values.WriteValue(string(100, 'z'));
			auto other = FlatVector::Writer<string_t>(input.data[2], 3);
			other.WriteValue(string(100, 'b'));
			other.WriteValue(string(100, 'c'));
			other.WriteValue(string(100, 'd'));
		}
		const std::array<uint32_t, 3> columns {1, 2, 3};
		insert->Stage(table, 1, MutationKind::INSERT, input, columns);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	StatsOptions collect;
	collect.collect_synopsis = true;
	auto view = domain.CaptureSnapshot();
	auto facts = view->GetStats(table, 1, collect);
	auto retained = facts.synopsis_layout;
	facts = TabletStats {};
	view.reset();
	REQUIRE(retained->ranges[1].type == LogicalType::VARCHAR);
	REQUIRE(retained->ranges[1].values->has_null);
	REQUIRE(retained->ranges[1].values->minimum->GetValue<string>() == string(100, 'a'));
	REQUIRE(retained->ranges[1].values->maximum->GetValue<string>() == string(100, 'z'));
	REQUIRE_FALSE(retained->ranges[2].values->has_null);
	REQUIRE(retained->ranges[2].values->minimum->GetValue<string>() == string(100, 'b'));
	REQUIRE(retained->ranges[2].values->maximum->GetValue<string>() == string(100, 'd'));
}

TEST_CASE("Original optional statistics distinguish capacity from invalid input and cancellation",
          "[rocks_tablet_stats_capacity]") {
	uint32_t mode = 0;
	SECTION("first descriptor input does not fit") {
	}
	SECTION("first complete visible group input does not fit") {
		mode = 1;
	}
	SECTION("working set does not fit") {
		mode = 2;
	}
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(fs, manager, TestCreatePath("original-stats-capacity-" + std::to_string(mode)), 1);
	const auto table = Seed(domain);
	{
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	auto view = domain.CaptureSnapshot();
	const auto simple = view->GetStats(table, 1);
	const auto baseline = manager.GetUsedMemory();
	StatsOptions limits;
	if (mode == 0) {
		limits.max_input_bytes = 1;
	} else if (mode == 1) {
		limits.max_input_bytes = simple.input_bytes;
		limits.collect_visible_rows = true;
	} else {
		limits.max_workspace_bytes = 1;
	}
	REQUIRE_THROWS_MATCHES(view->GetStats(table, 1, limits), std::exception,
	                       ExceptionMatches(ExceptionType::OUT_OF_MEMORY, Catch::Contains("")));
	REQUIRE(manager.GetUsedMemory() == baseline);
	limits = StatsOptions {};
	limits.max_groups = 0;
	REQUIRE_THROWS_MATCHES(view->GetStats(table, 1, limits), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("limits")));
	std::stop_source stop;
	stop.request_stop();
	limits = StatsOptions {};
	limits.stop_token = stop.get_token();
	REQUIRE_THROWS_MATCHES(view->GetStats(table, 1, limits), std::exception,
	                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("cancelled")));
	REQUIRE(manager.GetUsedMemory() == baseline);
	REQUIRE(view->GetStats(table, 1).row_count == 2);
}

TEST_CASE("Original layout observations share one native request workspace through retained owners",
          "[rocks_stats_shared_workspace]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(fs, manager, TestCreatePath("original-stats-shared-workspace"), 1);
	const auto table = Seed(domain);
	{
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	auto view = domain.CaptureSnapshot();
	ReadRequestOptions request;
	request.max_workspace_bytes = 80 * 1024;
	auto shared = view->CreateReadWorkspace(request);
	StatsOptions options;
	options.collect_base_layout = true;
	vector<TabletStats> held;
	bool rejected = false;
	for (idx_t i = 0; i < 128; ++i) {
		try {
			held.push_back(view->GetStats(table, 1, options, shared));
		} catch (const std::exception &error) {
			REQUIRE(ErrorData(error).Type() == ExceptionType::OUT_OF_MEMORY);
			rejected = true;
			break;
		}
	}
	REQUIRE(rejected);
	REQUIRE_FALSE(held.empty());
	REQUIRE(shared->workspaceMemoryBytes() > 0);
	REQUIRE(shared->workspaceMemoryBytes() <= request.max_workspace_bytes);
	for (const auto &stats : held) {
		REQUIRE(stats.row_count == 2);
	}
	held.clear();
	REQUIRE(shared->workspaceMemoryBytes() == 0);
	REQUIRE(view->GetStats(table, 1, options, shared).row_count == 2);
	request.max_workspace_bytes = 0;
	REQUIRE_THROWS_MATCHES(view->CreateReadWorkspace(request), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("limit")));
	std::stop_source stop;
	stop.request_stop();
	request.max_workspace_bytes = 80 * 1024;
	request.stop_token = stop.get_token();
	REQUIRE_THROWS_MATCHES(view->CreateReadWorkspace(request), std::exception,
	                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("cancelled")));
}

TEST_CASE("Fragmented Base selection applies both thresholds and publishes the full live RG set atomically",
          "[rocks_base_fragment_selection]") {
	using namespace domain_detail;
	uint32_t mode = 0;
	SECTION("exact dead byte threshold") {
	}
	SECTION("one byte below minimum") {
		mode = 1;
	}
	SECTION("percentage threshold still required") {
		mode = 2;
	}
	SECTION("entire live selection must fit group budget") {
		mode = 3;
	}
	SECTION("metadata and data share input budget") {
		mode = 4;
	}
	SECTION("cancelled prepared output is rejected") {
		mode = 5;
	}
	SECTION("stale source is rejected") {
		mode = 6;
	}
	SECTION("small workspace does not reserve the full domain metadata cap") {
		mode = 7;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	options.base.max_metadata_bytes = 32768;
	options.base_storage.fragmentation_min_bytes = 1;
	const auto root = TestCreatePath("fragment-selection-" + std::to_string(mode));
	StorageDomain domain(fs, manager, root, 1, options);
	const auto table = Seed(domain);
	for (int64_t key = 1; key <= 5; ++key) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(), {{key, key * 10}});
		insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	FlushBase(domain, table);
	const auto source = domain.CaptureSnapshot()->BaseFiles(table, 1, 4).at(0);
	{
		auto move = domain.Begin();
		move->BeginStatement();
		const std::array<RowGroupId, 3> groups {1, 2, 3};
		CompactionOptions limits;
		limits.max_groups = 3;
		move->StageBaseRelocation(table, 1, groups, limits);
		move->FinishStatement();
		REQUIRE(Commit(*move).state == CommitState::COMMITTED);
	}
	const auto footprint = domain.CaptureSnapshot()->GetBaseFileFragmentation(source, 1);
	REQUIRE(footprint.dead_bytes * 100 >= footprint.file_bytes * 50);
	{
		auto set = domain.Begin();
		set->BeginStatement();
		BaseStorageOverrides policy;
		policy.fragmentation_min_bytes = footprint.dead_bytes + (mode == 1 ? 1 : 0);
		policy.fragmentation_percent = mode == 2 ? 100 : 50;
		set->SetBaseStoragePolicy(table, policy);
		set->FinishStatement();
		REQUIRE(Commit(*set).state == CommitState::COMMITTED);
	}
	auto old = domain.CaptureSnapshot();
	const auto head = EncodeTabletMetadata(old->TabletHead(table, 1));
	const auto location = old->Lookup(table, 1, EncodePrimaryKey(int64_t(4)))->location;
	const auto baseline = manager.GetUsedMemory();
	BaseFileRef output;
	{
		auto move = domain.Begin();
		move->BeginStatement();
		CompactionOptions limits;
		limits.max_groups = mode == 3 ? 1 : 2;
		if (mode == 4) {
			limits.max_input_bytes = footprint.input_bytes;
		}
		if (mode == 7) {
			limits.max_workspace_bytes = 256 * 1024;
		}
		std::stop_source stop;
		limits.stop_token = stop.get_token();
		if (mode == 3 || mode == 4) {
			REQUIRE_THROWS(move->StageFragmentedBaseRelocation(source, 1, limits));
			move->Rollback();
		} else {
			const auto result = move->StageFragmentedBaseRelocation(source, 1, limits);
			move->FinishStatement();
			if (mode == 1 || mode == 2) {
				REQUIRE(result.row_groups == 0);
				REQUIRE_FALSE(move->HasWrites());
				move->FinishRead();
			} else {
				REQUIRE(result.row_groups == 2);
				REQUIRE(result.files == 1);
				REQUIRE(result.input_bytes > footprint.input_bytes);
				output = move->BaseFiles(table, 1, 4).back();
				auto prepared = move->PrepareCommit();
				if (mode == 5) {
					stop.request_stop();
				}
				if (mode == 6) {
					auto newer = domain.Begin();
					newer->BeginStatement();
					const std::array<RowGroupId, 1> groups {4};
					newer->StageBaseRelocation(table, 1, groups);
					newer->FinishStatement();
					REQUIRE(Commit(*newer).state == CommitState::COMMITTED);
				}
				REQUIRE(move->Commit(*prepared).state ==
				        (mode == 5 || mode == 6 ? CommitState::REJECTED : CommitState::COMMITTED));
				if (mode == 5 || mode == 6) {
					move->Rollback();
				}
			}
		}
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
	auto current = domain.CaptureSnapshot();
	REQUIRE(EncodeTabletMetadata(current->TabletHead(table, 1)) == head);
	REQUIRE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(4)))->location == location);
	REQUIRE(old->Read(table, 1, 4, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 40);
	REQUIRE(current->Read(table, 1, 5, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 50);
	if (mode == 0 || mode == 7) {
		REQUIRE(current->BaseFiles(table, 1, 4).at(0) == output);
		REQUIRE(current->BaseFiles(table, 1, 5).at(0) == output);
		REQUIRE(current->GetBaseFileState(source, 1)->references == 0);
		REQUIRE(current->GetBaseFileState(output, 1)->level == BaseFileLevel::L1);
	} else if (mode == 5 || mode == 6) {
		REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, output.relative_locator)));
	}
}

TEST_CASE("Maintenance Base output is independent of frontend capacity and serialized atomic batch bytes",
          "[rocks_maintenance_output_budget]") {
	uint32_t mode = 0;
	SECTION("pending flush") {
	}
	SECTION("pure relocation") {
		mode = 1;
	}
	SECTION("column fold") {
		mode = 2;
	}
	SECTION("row rewrite") {
		mode = 3;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("maintenance-output-budget-" + std::to_string(mode));
	StorageOptions options;
	options.rowgroup_max_rows = 2;
	options.base.compress_pages = false;
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		auto create = domain.Begin();
		create->BeginStatement();
		auto definition = Definition();
		definition.columns[1].type = LogicalType::VARCHAR;
		table = create->CreateTable(definition);
		create->FinishStatement();
		REQUIRE(Commit(*create).state == CommitState::COMMITTED);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk data;
		data.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR});
		{
			auto keys = FlatVector::Writer<int64_t>(data.data[0], 2);
			keys.WriteValue(1);
			keys.WriteValue(2);
			auto values = FlatVector::Writer<string_t>(data.data[1], 2);
			const string text(16384, 'a');
			values.WriteValue(string_t(text));
			values.WriteValue(string_t(text));
		}
		data.SetChildCardinality(2);
		insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		if (mode) {
			FlushBase(domain, table);
		}
		if (mode >= 2) {
			auto change = domain.Begin();
			const auto first = *change->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
			change->BeginStatement();
			DataChunk value;
			value.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR});
			const string text(16384, 'b');
			FlatVector::Writer<string_t>(value.data[0], 1).WriteValue(string_t(text));
			value.SetChildCardinality(1);
			change->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&first, 1});
			change->FinishStatement();
			REQUIRE(Commit(*change).state == CommitState::COMMITTED);
		}
	}
	options.max_private_base_bytes = 1024;
	StorageDomain domain(fs, manager, root, 1, options);
	CompactionOptions limits;
	limits.max_write_batch_bytes = 8192;
	limits.mode = mode == 3 ? CompactionMode::kRewriteRows : CompactionMode::kAutomatic;
	BaseFileRef output;
	{
		auto maintenance = domain.Begin();
		maintenance->BeginStatement();
		if (mode == 0) {
			maintenance->StageBaseFlush(table, 1, RowGroupId(1), limits);
		} else if (mode == 1) {
			const std::array<RowGroupId, 1> groups {1};
			maintenance->StageBaseRelocation(table, 1, groups, limits);
		} else {
			maintenance->StageCompaction(table, 1, 1, limits);
		}
		maintenance->FinishStatement();
		const auto group =
		    mode == 3 ? maintenance->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location.row_group_id : 1;
		output = maintenance->BaseFiles(table, 1, group).back();
		REQUIRE(output.file_size > limits.max_write_batch_bytes);
		REQUIRE(Commit(*maintenance).state == CommitState::COMMITTED);
	}
	auto view = domain.CaptureSnapshot();
	const auto first = *view->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
	auto data = view->Read(table, 1, first.location.row_group_id, first.location.ordinal, 1, BOTH);
	REQUIRE(data.data.GetValue(1, 0).GetValue<string>() == string(16384, mode >= 2 ? 'b' : 'a'));
	REQUIRE(view->GetPendingBaseBytes() == 0);
	REQUIRE(view->GetBaseFileState(output, 1)->level == (mode ? BaseFileLevel::L1 : BaseFileLevel::L0));
}

TEST_CASE("Maintenance output and publication budgets reject without installing partial references",
          "[rocks_maintenance_output_guards]") {
	uint32_t mode = 0;
	SECTION("exact output capacity") {
	}
	SECTION("one byte short output") {
		mode = 1;
	}
	SECTION("zero output limit") {
		mode = 2;
	}
	SECTION("output beyond addressable capacity") {
		mode = 3;
	}
	SECTION("metadata atomic batch is still independently bounded") {
		mode = 4;
	}
	SECTION("insufficient disk before creating output") {
		mode = 5;
	}
	SECTION("disk exhausted after output before prepare") {
		mode = 6;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("maintenance-output-guard-" + std::to_string(mode));
	auto space = std::make_shared<MaintenanceSpaceEnv>();
	NativeDeltaOptions native;
	native.env = space;
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	auto domain_owner = make_uniq<StorageDomain>(fs, manager, root, 1, options, native);
	auto &domain = *domain_owner;
	const auto table = Seed(domain);
	{
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(), {{1, 10}});
		insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	FlushBase(domain, table);
	const auto source = domain.CaptureSnapshot()->BaseFiles(table, 1, 1).at(0);
	CompactionOptions limits;
	REQUIRE(limits.max_output_bytes == 2ULL << 30);
	REQUIRE(limits.max_write_batch_bytes == 128ULL << 20);
	limits.max_output_bytes = source.file_size;
	if (mode == 1) {
		--limits.max_output_bytes;
	}
	if (mode == 2) {
		limits.max_output_bytes = 0;
	}
	if (mode == 3) {
		limits.max_output_bytes = uint64_t(INT64_MAX) + 1;
	}
	if (mode == 4) {
		limits.max_write_batch_bytes = 32;
	}
	if (mode == 5) {
		space->available = source.file_size + limits.max_write_batch_bytes - 1;
	}
	const auto attempts = domain.Metrics().write_attempts;
	const auto baseline = manager.GetUsedMemory();
	BaseFileRef output;
	uint64_t creator = 0;
	{
		auto move = domain.Begin();
		creator = move->TransactionId();
		move->BeginStatement();
		const std::array<RowGroupId, 1> groups {1};
		if (mode == 1 || mode == 2 || mode == 3 || mode == 5) {
			REQUIRE_THROWS(move->StageBaseRelocation(table, 1, groups, limits));
			move->Rollback();
		} else {
			REQUIRE(move->StageBaseRelocation(table, 1, groups, limits).output_bytes == source.file_size);
			move->FinishStatement();
			output = move->BaseFiles(table, 1, 1).back();
			if (mode == 6) {
				space->available = 0;
			}
			if (mode == 4 || mode == 6) {
				REQUIRE_THROWS(move->PrepareCommit());
				move->Rollback();
			} else {
				REQUIRE(Commit(*move).state == CommitState::COMMITTED);
			}
		}
	}
	space->available = UINT64_MAX;
	REQUIRE(manager.GetUsedMemory() == baseline);
	if (mode) {
		CAPTURE(mode);
		REQUIRE(domain.Metrics().write_attempts == attempts + ((mode == 4 || mode == 6) ? 1 : 0));
		REQUIRE(domain.CaptureSnapshot()->BaseFiles(table, 1, 1).at(0) == source);
		REQUIRE(fs.ListFiles(fs.JoinPath(root, "base"), [&](const string &name, bool directory) {
			REQUIRE_FALSE(directory);
			REQUIRE(name == fs.ExtractName(source.relative_locator));
		}));
	}
	REQUIRE(domain.CaptureSnapshot()->Read(table, 1, 1, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
	if (mode) {
		domain_owner.reset();
		using namespace domain_detail;
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		const auto prefix = Key(KeyDomain::CATALOG, 1) + 'I';
		auto end_key = prefix;
		++end_key.back();
		rocksdb::Slice lower(prefix), upper(end_key);
		auto reads = migration::ForegroundReadOptions();
		reads.iterate_lower_bound = &lower;
		reads.iterate_upper_bound = &upper;
		auto cursor = core->NewIterator(reads);
		cursor->Seek(prefix);
		if (mode == 4 || mode == 6) {
			REQUIRE(cursor->Valid());
			const auto record = DecodeUnpublishedBase(cursor->value().ToStringView());
			REQUIRE(cursor->key().ToString() == UnpublishedBaseKey(1, output.object_id));
			REQUIRE(record.reference.object_id == output.object_id);
			REQUIRE(record.transaction == creator);
			REQUIRE_FALSE(record.discarded);
			REQUIRE_FALSE(core->Get({}, BaseReferenceKey(1, output.object_id)));
			REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, output.relative_locator)));
			cursor->Next();
		}
		REQUIRE_FALSE(cursor->Valid());
		CheckRead(cursor->status());
		REQUIRE_FALSE(core->Get({}, TaggedKey(KeyDomain::COMMIT_RECEIPT, 1, 'R', creator)));
		SnapshotCore snapshot(core);
		REQUIRE(ReadBaseReferences(snapshot, source, 1)->count == 1);
	}
}

TEST_CASE("Row rewrite packs complete variable RGs with bitmap holes and atomic file ownership",
          "[rocks_rewrite_file_packing]") {
	uint32_t mode = 0;
	SECTION("complete RGs share one L1 file") {
	}
	SECTION("target size closes only at RG boundaries") {
		mode = 1;
	}
	SECTION("hard size closes before the next complete RG") {
		mode = 2;
	}
	SECTION("late cumulative output failure removes every private file") {
		mode = 3;
	}
	SECTION("prepared multi file output remains cancellable") {
		mode = 4;
	}
	SECTION("stale input rejects all RGs and files") {
		mode = 5;
	}
	SECTION("retiring one new RG preserves the shared file siblings") {
		mode = 6;
	}
	SECTION("directory metadata capacity closes between complete RGs") {
		mode = 7;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("rewrite-file-pack-" + std::to_string(mode));
	StorageOptions options;
	options.rowgroup_max_rows = 3;
	options.base.compress_pages = false;
	if (mode == 7) {
		options.base.max_metadata_bytes = 8192;
	}
	if (mode == 1 || mode == 3 || mode == 4) {
		options.base_storage.l0_target_bytes = options.base_storage.l1_target_bytes = 1;
		options.base_storage.l0_max_bytes = options.base_storage.l1_max_bytes = 4096;
	}
	if (mode == 2) {
		options.base_storage.l0_target_bytes = options.base_storage.l1_target_bytes = 1100;
		options.base_storage.l0_max_bytes = options.base_storage.l1_max_bytes = 1100;
	}
	TableId table;
	const auto value_for = [](int64_t key) {
		return string(key * 7, char('a' + key));
	};
	{
		StorageDomain domain(fs, manager, root, 1, options);
		{
			auto create = domain.Begin();
			create->BeginStatement();
			auto definition = Definition();
			definition.columns[1].type = LogicalType::VARCHAR;
			table = create->CreateTable(definition);
			create->FinishStatement();
			REQUIRE(Commit(*create).state == CommitState::COMMITTED);
		}
		{
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk data;
			data.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR});
			{
				auto keys = FlatVector::Writer<int64_t>(data.data[0], 12);
				auto values = FlatVector::Writer<string_t>(data.data[1], 12);
				for (int64_t key = 1; key <= 12; ++key) {
					keys.WriteValue(key);
					const auto value = value_for(key);
					values.WriteValue(string_t(value));
				}
			}
			data.SetChildCardinality(12);
			insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		{
			auto change = domain.Begin();
			change->BeginStatement();
			DataChunk empty;
			for (int64_t key : {2, 5, 8, 11}) {
				const auto target = *change->Lookup(table, 1, EncodePrimaryKey(key));
				change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&target, 1});
			}
			const auto target = *change->Lookup(table, 1, EncodePrimaryKey(int64_t(4)));
			DataChunk value;
			value.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR});
			const string text(300, 'z');
			FlatVector::Writer<string_t>(value.data[0], 1).WriteValue(string_t(text));
			value.SetChildCardinality(1);
			change->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
			change->FinishStatement();
			REQUIRE(Commit(*change).state == CommitState::COMMITTED);
		}
		auto old = domain.CaptureSnapshot();
		const auto count_files = [&] {
			idx_t count = 0;
			if (fs.DirectoryExists(fs.JoinPath(root, "base"))) {
				REQUIRE(fs.ListFiles(fs.JoinPath(root, "base"),
				                     [&](const string &, bool directory) { count += !directory; }));
			}
			return count;
		};
		if (mode == 5) {
			// The competing UPDATE reads the dirty group and page synopses into the domain cache.
			StatsOptions stats;
			stats.collect_base_layout = stats.collect_delta_layout = true;
			stats.collect_visible_rows = stats.collect_synopsis = true;
			REQUIRE(domain.CaptureSnapshot()->GetStats(table, 1, stats).synopsis_layout.has_value());
		}
		const auto baseline = manager.GetUsedMemory();
		{
			auto rewrite = domain.Begin();
			rewrite->BeginStatement();
			CompactionOptions limits {CompactionMode::kRewriteRows};
			limits.rewrite_batch_rows = 3;
			if (mode == 3) {
				limits.max_output_bytes = 900;
			}
			std::stop_source stop;
			limits.stop_token = stop.get_token();
			if (mode == 3) {
				REQUIRE_THROWS(rewrite->StageCompaction(table, 1, 1, limits));
				REQUIRE(count_files() > 0);
				rewrite->Rollback();
			} else {
				const auto stats = rewrite->StageCompaction(table, 1, 1, limits);
				REQUIRE(stats.output_rows == 8);
				rewrite->FinishStatement();
				auto prepared = rewrite->PrepareCommit();
				if (mode == 4) {
					stop.request_stop();
				}
				if (mode == 5) {
					auto newer = domain.Begin();
					newer->BeginStatement();
					const auto target = *newer->Lookup(table, 1, EncodePrimaryKey(int64_t(4)));
					DataChunk value;
					value.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR});
					FlatVector::Writer<string_t>(value.data[0], 1).WriteValue(string_t("newer"));
					value.SetChildCardinality(1);
					newer->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
					newer->FinishStatement();
					REQUIRE(Commit(*newer).state == CommitState::COMMITTED);
				}
				REQUIRE(rewrite->Commit(*prepared).state ==
				        (mode == 4 || mode == 5 ? CommitState::REJECTED : CommitState::COMMITTED));
				if (mode == 4 || mode == 5) {
					rewrite->Rollback();
				}
			}
		}
		REQUIRE(manager.GetUsedMemory() == baseline);
		REQUIRE(old->Read(table, 1, 1, 0, 12, BOTH).data.size() == 8);
		if (mode == 3 || mode == 4 || mode == 5) {
			REQUIRE(count_files() == 0);
			REQUIRE(domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location.row_group_id ==
			        1);
			return;
		}
		auto view = domain.CaptureSnapshot();
		std::map<RowGroupId, BaseFileRef> groups;
		std::set<ObjectId> files;
		for (int64_t key : {1, 3, 4, 6, 7, 9, 10, 12}) {
			const auto location = view->Lookup(table, 1, EncodePrimaryKey(key))->location;
			REQUIRE(location.row_group_id != 1);
			auto result = view->Read(table, 1, location.row_group_id, location.ordinal, 1, BOTH);
			REQUIRE(result.data.GetValue(1, 0).GetValue<string>() == (key == 4 ? string(300, 'z') : value_for(key)));
			REQUIRE(result.metrics.delta_records == 0);
			const auto references = view->BaseFiles(table, 1, location.row_group_id);
			REQUIRE(references.size() == 1);
			REQUIRE(references[0].file_size <= options.base_storage.l1_max_bytes);
			groups.emplace(location.row_group_id, references[0]);
			files.insert(references[0].object_id);
		}
		REQUIRE(groups.size() == 4);
		if (mode == 2 || mode == 7) {
			REQUIRE(files.size() > 1);
		} else {
			REQUIRE(files.size() == (mode == 1 ? 4 : 1));
		}
		if (mode == 6) {
			const auto selected = groups.begin()->first;
			const auto shared = groups.begin()->second;
			REQUIRE(view->GetBaseFileState(shared, 1)->references == 4);
			auto rewrite = domain.Begin();
			rewrite->BeginStatement();
			rewrite->StageCompaction(table, 1, selected, {CompactionMode::kRewriteRows});
			rewrite->FinishStatement();
			REQUIRE(Commit(*rewrite).state == CommitState::COMMITTED);
			REQUIRE(domain.CaptureSnapshot()->GetBaseFileState(shared, 1)->references == 3);
			REQUIRE(view->Read(table, 1, selected, 0, 2, BOTH).data.size() == 2);
			REQUIRE(fs.FileExists(fs.JoinPath(root, shared.relative_locator)));
		}
	}
	StorageDomain reopened(fs, manager, root, 1, options);
	auto view = reopened.CaptureSnapshot();
	REQUIRE(view->GetPendingBaseBytes() == 0);
	for (int64_t key : {1, 3, 4, 6, 7, 9, 10, 12}) {
		const auto location = view->Lookup(table, 1, EncodePrimaryKey(key))->location;
		REQUIRE(view->Read(table, 1, location.row_group_id, location.ordinal, 1, BOTH)
		            .data.GetValue(1, 0)
		            .GetValue<string>() == (key == 4 ? string(300, 'z') : value_for(key)));
	}
}

TEST_CASE("One row rewrite merges external and pending RGs into one new RG and one atomic publication",
          "[rocks_multi_rg_compaction]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("multi-rg-compact");
	StorageOptions options;
	options.rowgroup_max_rows = 4;
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		table = Seed(domain);
		for (int64_t first : {1, 3}) {
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk data;
			Rows(data, manager.GetBufferAllocator(), {{first, first * 10}, {first + 1, (first + 1) * 10}});
			insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
			if (first == 1) {
				FlushBase(domain, table);
			}
		}
		auto old = domain.CaptureSnapshot();
		REQUIRE(old->RowGroups(table, 1).size() == 2);
		REQUIRE(old->GetPendingBaseBytes() > 0);
		const auto source_file = old->BaseFiles(table, 1, 1).at(0);
		const auto baseline = manager.GetUsedMemory();
		{
			auto merge = domain.Begin();
			merge->BeginStatement();
			CompactionOptions limits {CompactionMode::kRewriteRows};
			limits.max_groups = 2;
			limits.rewrite_batch_rows = 2;
			const std::array<RowGroupId, 2> inputs {1, 2};
			const auto stats = merge->StageCompaction(table, 1, inputs, limits);
			REQUIRE(stats.input_rows == 4);
			REQUIRE(stats.output_rows == 4);
			REQUIRE(stats.groups_compacted == 2);
			merge->FinishStatement();
			REQUIRE(Commit(*merge).state == CommitState::COMMITTED);
		}
		REQUIRE(manager.GetUsedMemory() == baseline);
		auto view = domain.CaptureSnapshot();
		const auto groups = view->RowGroups(table, 1);
		REQUIRE(groups.size() == 1);
		REQUIRE(groups[0] > 2);
		REQUIRE(view->RowGroup(table, 1, groups[0]).row_count == 4);
		REQUIRE(view->RowGroup(table, 1, groups[0]).sealed);
		REQUIRE(view->GetPendingBaseBytes() == 0);
		REQUIRE(view->GetBaseFileState(source_file, 1)->references == 0);
		std::set<uint64_t> slots;
		for (int64_t key = 1; key <= 4; ++key) {
			const auto location = view->Lookup(table, 1, EncodePrimaryKey(key))->location;
			REQUIRE(location.row_group_id == groups[0]);
			slots.insert(location.ordinal);
			REQUIRE(view->Read(table, 1, location.row_group_id, location.ordinal, 1, BOTH)
			            .data.GetValue(1, 0)
			            .GetValue<int64_t>() == key * 10);
		}
		REQUIRE(slots.size() == 4);
		const auto file = view->BaseFiles(table, 1, groups[0]).at(0);
		REQUIRE(view->GetBaseFileState(file, 1)->references == 1);
		REQUIRE(view->GetBaseFileState(file, 1)->level == BaseFileLevel::L1);
		REQUIRE(old->Read(table, 1, 1, 0, 2, BOTH).data.size() == 2);
		REQUIRE(old->Read(table, 1, 2, 0, 2, BOTH).data.size() == 2);
		REQUIRE(domain.Reclaim() == 0);
	}
	StorageDomain reopened(fs, manager, root, 1, options);
	REQUIRE(reopened.CaptureSnapshot()->RowGroups(table, 1).size() == 1);
	REQUIRE(reopened.Reclaim() == 1);
}

TEST_CASE("Multi input rewrite absorbs each source Delta and bitmap while preserving unselected siblings",
          "[rocks_multi_rg_compaction_sources]") {
	using namespace domain_detail;
	uint32_t mode = 0;
	SECTION("two external RGs merge across their source boundary") {
	}
	SECTION("partial shared file plus pending input") {
		mode = 1;
	}
	SECTION("newer write in second input rejects the entire task") {
		mode = 2;
	}
	SECTION("prepared merge cancellation retains every old input") {
		mode = 3;
	}
	SECTION("one empty source still retires with the merged task") {
		mode = 4;
	}
	SECTION("all selected sources empty preserve the unrelated active RG") {
		mode = 5;
	}
	SECTION("reverse explicit input order preserves every value") {
		mode = 6;
	}
	SECTION("deleted PK revived in an unselected RG is preserved") {
		mode = 7;
	}
	SECTION("revived PK merged before its deleted old slot is preserved") {
		mode = 8;
	}
	const bool partial = mode == 1 || mode == 8;
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 4;
	const auto root = TestCreatePath("multi-rg-sources-" + std::to_string(mode));
	StorageDomain domain(fs, manager, root, 1, options);
	const auto table = Seed(domain);
	for (int64_t first : {1, 3, 5}) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(), {{first, first * 10}, {first + 1, (first + 1) * 10}});
		insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		if (first < 5) {
			FlushBase(domain, table);
		}
	}
	{
		auto move = domain.Begin();
		move->BeginStatement();
		const std::array<RowGroupId, 2> groups {1, 2};
		CompactionOptions limits;
		limits.max_groups = 2;
		move->StageBaseRelocation(table, 1, groups, limits);
		move->FinishStatement();
		REQUIRE(Commit(*move).state == CommitState::COMMITTED);
	}
	REQUIRE(domain.Reclaim() == 2);
	const auto shared = domain.CaptureSnapshot()->BaseFiles(table, 1, 1).at(0);
	{
		auto change = domain.Begin();
		change->BeginStatement();
		for (auto item : {std::pair<int64_t, int64_t> {1, 101}, {3, 303}}) {
			const auto target = *change->Lookup(table, 1, EncodePrimaryKey(item.first));
			DataChunk value;
			value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
			FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(item.second);
			change->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
		}
		change->FinishStatement();
		change->BeginStatement();
		DataChunk empty;
		for (int64_t key : {2, 1, 3, 4}) {
			if (key != 2 && !(mode == 4 && key == 1) && mode != 5) {
				continue;
			}
			const auto target = *change->Lookup(table, 1, EncodePrimaryKey(key));
			change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&target, 1});
		}
		change->FinishStatement();
		REQUIRE(Commit(*change).state == CommitState::COMMITTED);
	}
	if (mode == 7 || mode == 8) {
		auto revive = domain.Begin();
		revive->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(), {{2, 202}});
		revive->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		revive->FinishStatement();
		REQUIRE(Commit(*revive).state == CommitState::COMMITTED);
	}
	auto old = domain.CaptureSnapshot();
	const auto untouched = partial ? RowGroupId(2) : RowGroupId(3);
	const auto untouched_record = EncodeRowGroup(old->RowGroup(table, 1, untouched));
	if (mode == 2) {
		WarmGroupSynopses(domain, table, 1, 2);
	}
	const auto baseline = manager.GetUsedMemory();
	{
		auto merge = domain.Begin();
		merge->BeginStatement();
		CompactionOptions limits {CompactionMode::kRewriteRows};
		limits.max_groups = 2;
		limits.rewrite_batch_rows = 1;
		std::stop_source stop;
		limits.stop_token = stop.get_token();
		const std::array<RowGroupId, 2> groups = mode == 8   ? std::array<RowGroupId, 2> {3, 1}
		                                         : partial   ? std::array<RowGroupId, 2> {1, 3}
		                                         : mode == 6 ? std::array<RowGroupId, 2> {2, 1}
		                                                     : std::array<RowGroupId, 2> {1, 2};
		const auto stats = merge->StageCompaction(table, 1, groups, limits);
		REQUIRE(stats.input_rows == (mode == 8 ? 5 : 4));
		REQUIRE(stats.output_rows == (mode == 5 ? 0 : mode == 4 ? 2 : mode == 8 ? 4 : 3));
		REQUIRE(stats.groups_retired == (mode == 5 ? 2 : mode == 4 ? 1 : 0));
		merge->FinishStatement();
		auto prepared = merge->PrepareCommit();
		if (mode == 3) {
			stop.request_stop();
		}
		if (mode == 2) {
			auto newer = domain.Begin();
			newer->BeginStatement();
			const auto target = *newer->Lookup(table, 1, EncodePrimaryKey(int64_t(3)));
			DataChunk value;
			value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
			FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(304);
			newer->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
			newer->FinishStatement();
			REQUIRE(Commit(*newer).state == CommitState::COMMITTED);
		}
		REQUIRE(merge->Commit(*prepared).state ==
		        (mode == 2 || mode == 3 ? CommitState::REJECTED : CommitState::COMMITTED));
		if (mode == 2 || mode == 3) {
			merge->Rollback();
		}
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
	auto view = domain.CaptureSnapshot();
	REQUIRE(EncodeRowGroup(view->RowGroup(table, 1, untouched)) == untouched_record);
	REQUIRE(view->TabletHead(table, 1).active_group_id == (partial ? 0 : 3));
	if (mode == 2 || mode == 3) {
		REQUIRE(view->GetBaseFileState(shared, 1)->references == 2);
		idx_t files = 0;
		REQUIRE(fs.ListFiles(fs.JoinPath(root, "base"), [&](const string &, bool directory) { files += !directory; }));
		REQUIRE(files == 1);
		REQUIRE(view->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location.row_group_id == 1);
		REQUIRE(view->Read(table, 1, 2, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == (mode == 2 ? 304 : 303));
		return;
	}
	REQUIRE(view->GetBaseFileState(shared, 1)->references == (partial ? 1 : 0));
	REQUIRE(view->GetPendingBaseBytes() == (partial ? 0 : old->GetPendingBaseBytes()));
	std::set<RowGroupId> outputs;
	for (int64_t key : {1, 3, 4, 5, 6}) {
		if ((mode == 4 && key == 1) || (mode == 5 && key <= 4)) {
			REQUIRE_FALSE(view->Lookup(table, 1, EncodePrimaryKey(key)));
			continue;
		}
		const auto location = view->Lookup(table, 1, EncodePrimaryKey(key))->location;
		auto result = view->Read(table, 1, location.row_group_id, location.ordinal, 1, BOTH);
		REQUIRE(result.data.GetValue(1, 0).GetValue<int64_t>() == (key == 1 ? 101 : key == 3 ? 303 : key * 10));
		const bool selected = partial ? key == 1 || key >= 5 : key <= 4;
		if (selected) {
			REQUIRE(location.row_group_id > 3);
			REQUIRE(result.metrics.delta_records == 0);
			outputs.insert(location.row_group_id);
		} else {
			REQUIRE(location.row_group_id == untouched);
			if (partial && key == 3) {
				REQUIRE(result.metrics.delta_records > 0);
			}
		}
	}
	REQUIRE(outputs.size() == (mode == 5 ? 0 : 1));
	if (mode == 7 || mode == 8) {
		const auto location = view->Lookup(table, 1, EncodePrimaryKey(int64_t(2)))->location;
		REQUIRE((location.row_group_id == 3) == (mode == 7));
		REQUIRE(view->Read(table, 1, location.row_group_id, location.ordinal, 1, BOTH)
		            .data.GetValue(1, 0)
		            .GetValue<int64_t>() == 202);
	} else {
		REQUIRE_FALSE(view->Lookup(table, 1, EncodePrimaryKey(int64_t(2))));
	}
	REQUIRE(old->Read(table, 1, 2, 0, 2, BOTH).data.size() == (mode == 5 ? 0 : 2));
	REQUIRE(domain.Reclaim() == 0);
}

TEST_CASE("Explicit multi RG compaction applies cumulative input and task admission before atomic publication",
          "[rocks_multi_rg_compaction_guards]") {
	uint32_t mode = 0;
	SECTION("exact sum of input scopes") {
	}
	SECTION("one byte short cumulative input") {
		mode = 1;
	}
	SECTION("source count cap") {
		mode = 2;
	}
	SECTION("duplicate source") {
		mode = 3;
	}
	SECTION("missing final source") {
		mode = 4;
	}
	SECTION("already cancelled") {
		mode = 5;
	}
	SECTION("workspace cap") {
		mode = 6;
	}
	SECTION("output cap") {
		mode = 7;
	}
	SECTION("explicit merge requires row rewrite") {
		mode = 8;
	}
	SECTION("empty selection") {
		mode = 9;
	}
	SECTION("tablet mismatch") {
		mode = 10;
	}
	SECTION("cannot mix ordinary mutations") {
		mode = 11;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 4;
	const auto root = TestCreatePath("multi-rg-guard-" + std::to_string(mode));
	StorageDomain domain(fs, manager, root, 1, options);
	const auto table = Seed(domain);
	for (int64_t first : {1, 3}) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(), {{first, first * 10}, {first + 1, (first + 1) * 10}});
		insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		if (first == 1) {
			FlushBase(domain, table);
		}
	}
	uint64_t input_bytes = 0;
	for (RowGroupId group : {1, 2}) {
		auto probe = domain.Begin();
		probe->BeginStatement();
		CompactionOptions limits {CompactionMode::kRewriteRows};
		input_bytes += probe->StageCompaction(table, 1, group, limits).input_bytes;
		probe->Rollback();
	}
	const auto source = domain.CaptureSnapshot()->BaseFiles(table, 1, 1).at(0);
	if (mode == 11) {
		WarmGroupSynopses(domain, table, 1, 1);
	}
	const auto baseline = manager.GetUsedMemory();
	const auto attempts = domain.Metrics().write_attempts;
	{
		auto merge = domain.Begin();
		merge->BeginStatement();
		vector<RowGroupId> groups {1, 2};
		CompactionOptions limits {CompactionMode::kRewriteRows};
		limits.max_groups = mode == 2 ? 1 : 2;
		limits.max_input_bytes = input_bytes - (mode == 1 ? 1 : 0);
		if (mode == 3) {
			groups[1] = 1;
		}
		if (mode == 4) {
			groups[1] = 99;
		}
		if (mode == 6) {
			limits.max_workspace_bytes = 65536;
		}
		if (mode == 7) {
			limits.max_output_bytes = 1;
		}
		if (mode == 8) {
			limits.mode = CompactionMode::kAutomatic;
		}
		if (mode == 9) {
			groups.clear();
		}
		std::stop_source stop;
		if (mode == 5) {
			stop.request_stop();
		}
		limits.stop_token = stop.get_token();
		if (mode == 11) {
			const auto target = *merge->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
			DataChunk value;
			value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
			FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(11);
			merge->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
		}
		if (mode) {
			REQUIRE_THROWS(merge->StageCompaction(table, mode == 10 ? 2 : 1, groups, limits));
			REQUIRE_THROWS(merge->FinishStatement());
			merge->Rollback();
		} else {
			REQUIRE(merge->StageCompaction(table, 1, groups, limits).input_bytes == input_bytes);
			merge->FinishStatement();
			REQUIRE(Commit(*merge).state == CommitState::COMMITTED);
		}
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
	if (mode) {
		REQUIRE(domain.Metrics().write_attempts == attempts);
		REQUIRE(domain.CaptureSnapshot()->RowGroups(table, 1).size() == 2);
		REQUIRE(domain.CaptureSnapshot()->BaseFiles(table, 1, 1).at(0) == source);
		REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes() > 0);
	}
}

TEST_CASE("Scoped L0 usage counts physical files once and survives publication changes", "[rocks_l0_file_usage]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	StorageDomain domain(fs, manager, TestCreatePath("l0-file-usage"), 1, options);
	const auto table = Seed(domain);
	for (int64_t key : {1, 2}) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(), {{key, key * 10}});
		insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		FlushBase(domain, table, 1, RowGroupId(key));
	}
	auto view = domain.CaptureSnapshot();
	const auto first = view->BaseFiles(table, 1, 1).at(0);
	const auto second = view->BaseFiles(table, 1, 2).at(0);
	const auto usage = view->GetL0BaseFileUsage(table, 1);
	REQUIRE(usage.files == 2);
	REQUIRE(usage.bytes == first.file_size + second.file_size);
	REQUIRE(view->GetL0BaseFileUsage(table, 2).files == 0);
	auto files = view->OpenL0BaseFileScan(table, 1);
	REQUIRE(files->Next()->reference == first);
	REQUIRE(files->Next()->reference == second);
	REQUIRE_FALSE(files->Next());
	REQUIRE_FALSE(files->Next());
	auto continued = view->OpenL0BaseFileScan(table, 1, {}, first.object_id);
	REQUIRE(continued->Next()->reference == second);
	REQUIRE_FALSE(continued->Next());
	auto candidates = view->OpenL0BaseCompactionScan();
	const auto candidate = candidates->Next();
	REQUIRE(candidate->table_id == table);
	REQUIRE(candidate->tablet_id == 1);
	REQUIRE(candidate->usage.bytes == usage.bytes);
	REQUIRE_FALSE(candidates->Next());
	REQUIRE_FALSE(view->OpenL0BaseCompactionScan({}, table, 1)->Next());
	std::stop_source stop;
	ReadRequestOptions request;
	request.stop_token = stop.get_token();
	auto cancelled = view->OpenL0BaseFileScan(table, 1, request);
	stop.request_stop();
	REQUIRE_THROWS(cancelled->Next());
	REQUIRE_THROWS(cancelled->Next());
	request = {};
	request.max_workspace_bytes = 65535;
	REQUIRE_THROWS(view->OpenL0BaseFileScan(table, 1, request));
	REQUIRE_THROWS(view->GetL0BaseFileUsage(0, 1));
	auto move = domain.Begin();
	move->BeginStatement();
	RowGroupId groups[] = {1, 2};
	CompactionOptions relocation;
	relocation.max_groups = 2;
	REQUIRE(move->StageBaseRelocation(table, 1, groups, relocation).row_groups == 2);
	move->FinishStatement();
	REQUIRE(Commit(*move).state == CommitState::COMMITTED);
	auto current = domain.CaptureSnapshot();
	REQUIRE(current->GetL0BaseFileUsage(table, 1).files == 0);
	REQUIRE(current->GetL0BaseFileUsage(table, 1).bytes == 0);
	REQUIRE_FALSE(current->OpenL0BaseFileScan(table, 1)->Next());
	REQUIRE_FALSE(current->OpenL0BaseCompactionScan()->Next());
	REQUIRE(view->GetL0BaseFileUsage(table, 1).files == 2);
	REQUIRE(view->OpenL0BaseCompactionScan()->Next()->usage.bytes == usage.bytes);
}

TEST_CASE("L0 scope discovery isolates carry boundaries and survives reopen", "[rocks_l0_scope_scan]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("l0-scope-scan");
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	vector<TableId> tables;
	const vector<TabletId> tablets {255, 256, UINT64_MAX - 1};
	{
		StorageDomain domain(fs, manager, root, 1, options);
		for (idx_t index = 0; index < 2; ++index) {
			auto create = domain.Begin();
			create->BeginStatement();
			auto definition = Definition();
			definition.tablets = tablets;
			const auto table = create->CreateTable(definition);
			create->SetCatalogRecord(create->AllocateObjectId(), string("catalog metadata"));
			create->FinishStatement();
			REQUIRE(Commit(*create).state == CommitState::COMMITTED);
			tables.push_back(table);
			int64_t next_key = 0;
			for (auto tablet : tablets) {
				for (int64_t key : {1, 2}) {
					auto insert = domain.Begin();
					insert->BeginStatement();
					DataChunk rows;
					const auto value = ++next_key;
					Rows(rows, manager.GetBufferAllocator(), {{value, value * 10}});
					insert->Stage(table, tablet, MutationKind::INSERT, rows, BOTH);
					insert->FinishStatement();
					REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
					FlushBase(domain, table, tablet, RowGroupId(key));
				}
			}
		}
	}
	options.max_metadata_bytes = 1024;
	StorageDomain domain(fs, manager, root, 1, options);
	auto view = domain.CaptureSnapshot();
	auto scopes = view->OpenL0BaseCompactionScan();
	for (auto table : tables) {
		for (auto tablet : tablets) {
			const auto scope = scopes->Next();
			REQUIRE(scope);
			REQUIRE(scope->table_id == table);
			REQUIRE(scope->tablet_id == tablet);
			REQUIRE(scope->usage.files == 2);
			auto files = view->OpenL0BaseFileScan(table, tablet);
			uint64_t bytes = 0;
			for (idx_t index = 0; index < 2; ++index) {
				const auto file = files->Next();
				REQUIRE(file);
				REQUIRE(file->reference.table_id == table);
				REQUIRE(file->tablet == tablet);
				bytes += file->reference.file_size;
			}
			REQUIRE_FALSE(files->Next());
			REQUIRE(bytes == scope->usage.bytes);
		}
	}
	REQUIRE_FALSE(scopes->Next());
	const auto next = view->OpenL0BaseCompactionScan({}, tables[0], UINT64_MAX - 1)->Next();
	REQUIRE(next->table_id == tables[1]);
	REQUIRE(next->tablet_id == 255);
	REQUIRE_FALSE(view->OpenL0BaseFileScan(tables[0], 257)->Next());
	REQUIRE(view->GetL0BaseFileUsage(tables[0], 257).files == 0);
}

TEST_CASE("Healthy L0 files merge by physical bytes or oldest publication without changing logical rows",
          "[rocks_l0_merge_due]") {
	const auto mode = GENERATE(0, 1, 2, 3, 4);
	CAPTURE(mode);
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto clock = std::make_shared<PendingCommitClock>();
	NativeDeltaOptions native;
	native.env = std::make_shared<rocksdb::CompositeEnvWrapper>(rocksdb::Env::Default(), clock);
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	StorageDomain domain(fs, manager, TestCreatePath("l0-merge-due-" + std::to_string(mode)), 1, options, native);
	const auto table = Seed(domain);
	vector<BaseFileRef> files;
	vector<RowTarget> targets;
	uint64_t physical = 0, oldest = 0;
	for (int64_t key = 1; key <= (mode == 4 ? 1 : 2); ++key) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk rows;
		Rows(rows, manager.GetBufferAllocator(), {{key, key * 10}});
		insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		FlushBase(domain, table, 1, RowGroupId(key));
		auto view = domain.CaptureSnapshot();
		files.push_back(view->BaseFiles(table, 1, RowGroupId(key)).at(0));
		targets.push_back(*view->Lookup(table, 1, EncodePrimaryKey(key)));
		physical += files.back().file_size;
		if (!oldest) {
			oldest = view->GetBaseFileState(files.back(), 1)->commit_ms;
		}
		clock->millis += 5000;
	}
	{
		auto update = domain.Begin();
		update->BeginStatement();
		DataChunk value;
		value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
		FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(99);
		update->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {targets.data(), 1});
		update->FinishStatement();
		REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	}
	{
		auto configure = domain.Begin();
		configure->BeginStatement();
		auto policy = configure->Table(table).definition.base_storage;
		policy.l0_merge_min_bytes = mode == 1 ? physical : physical + 1;
		configure->SetBaseStoragePolicy(table, policy);
		configure->FinishStatement();
		REQUIRE(Commit(*configure).state == CommitState::COMMITTED);
	}
	clock->millis = oldest + (mode == 2 ? 600000 : mode == 3 ? 599999 : 10000);
	auto old = domain.CaptureSnapshot();
	const auto head = old->TabletHead(table, 1);
	CompactionOptions limits;
	limits.max_groups = 2;
	auto merge = domain.Begin();
	merge->BeginStatement();
	const auto result = merge->StageDueBaseRelocation(table, 1, limits);
	const bool due = mode == 1 || mode == 2;
	REQUIRE(result.row_groups == (due ? 2 : 0));
	REQUIRE(result.files == (due ? 1 : 0));
	merge->FinishStatement();
	if (due) {
		REQUIRE(Commit(*merge).state == CommitState::COMMITTED);
	} else {
		REQUIRE_FALSE(merge->HasWrites());
		merge->FinishRead();
	}
	auto current = domain.CaptureSnapshot();
	REQUIRE(current->TabletHead(table, 1).active_group_id == head.active_group_id);
	for (idx_t i = 0; i < targets.size(); ++i) {
		REQUIRE(*current->Lookup(table, 1, EncodePrimaryKey(int64_t(i + 1))) == targets[i]);
		REQUIRE(current->Read(table, 1, RowGroupId(i + 1), 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() ==
		        (i ? 20 : 99));
		REQUIRE(old->BaseFiles(table, 1, RowGroupId(i + 1)).at(0) == files[i]);
		if (due) {
			REQUIRE(current->BaseFiles(table, 1, RowGroupId(i + 1)).at(0) != files[i]);
			REQUIRE(current->GetBaseFileState(current->BaseFiles(table, 1, RowGroupId(i + 1)).at(0), 1)->level ==
			        BaseFileLevel::L1);
		}
	}
	REQUIRE(current->GetL0BaseFileUsage(table, 1).files == (due ? 0 : files.size()));
	REQUIRE(old->GetL0BaseFileUsage(table, 1).files == files.size());
}

TEST_CASE("L0 selection keeps complete shared-file RG sets bounded and original Delta bitmap semantics",
          "[rocks_l0_merge_guards]") {
	const auto mode = GENERATE(0, 1, 2, 3, 4, 5, 6, 7);
	CAPTURE(mode);
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 2;
	options.base_storage.l0_merge_min_bytes = 1;
	StorageDomain domain(fs, manager, TestCreatePath("l0-merge-guards-" + std::to_string(mode)), 1, options);
	const auto table = Seed(domain);
	for (int64_t key : {1, 3, 5}) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk rows;
		Rows(rows, manager.GetBufferAllocator(), {{key, key * 10}, {key + 1, (key + 1) * 10}});
		insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	{
		auto flush = domain.Begin();
		flush->BeginStatement();
		CompactionOptions limits;
		limits.max_groups = 2;
		RowGroupId groups[] = {1, 2};
		flush->StageBaseFlush(table, 1, groups, limits);
		flush->FinishStatement();
		REQUIRE(Commit(*flush).state == CommitState::COMMITTED);
	}
	FlushBase(domain, table, 1, 3);
	{
		auto relocate = domain.Begin();
		relocate->BeginStatement();
		RowGroupId groups[] = {1};
		relocate->StageBaseRelocation(table, 1, groups);
		relocate->FinishStatement();
		REQUIRE(Commit(*relocate).state == CommitState::COMMITTED);
	}
	const auto target = *domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(3)));
	const auto deleted = *domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(4)));
	{
		auto change = domain.Begin();
		change->BeginStatement();
		DataChunk value;
		value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
		FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(99);
		change->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
		DataChunk empty;
		change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&deleted, 1});
		change->FinishStatement();
		REQUIRE(Commit(*change).state == CommitState::COMMITTED);
	}
	auto old = domain.CaptureSnapshot();
	const auto unchanged = old->BaseFiles(table, 1, 1).at(0);
	const auto shared = old->BaseFiles(table, 1, 2).at(0);
	CompactionOptions limits;
	limits.max_groups = 2;
	if (mode == 1) {
		limits.max_input_bytes = 1;
	}
	if (mode == 2) {
		limits.max_workspace_bytes = 131072;
	}
	if (mode == 3) {
		limits.max_groups = 1;
	}
	if (mode == 4) {
		limits.max_output_bytes = 1;
	}
	std::stop_source stop;
	if (mode == 5) {
		stop.request_stop();
	}
	limits.stop_token = stop.get_token();
	if (mode == 6) {
		limits.max_groups_examined = 1;
	}
	const auto attempts = domain.Metrics().write_attempts;
	auto merge = domain.Begin();
	merge->BeginStatement();
	if (mode && mode < 7) {
		REQUIRE_THROWS(merge->StageDueBaseRelocation(table, 1, limits));
		REQUIRE_THROWS(merge->FinishStatement());
		merge->Rollback();
		REQUIRE(domain.Metrics().write_attempts == attempts);
		REQUIRE(domain.CaptureSnapshot()->BaseFiles(table, 1, 2).at(0) == shared);
		return;
	}
	REQUIRE(merge->StageDueBaseRelocation(table, 1, limits).row_groups == 2);
	merge->FinishStatement();
	auto prepared = merge->PrepareCommit();
	if (mode == 7) {
		auto change = domain.Begin();
		change->BeginStatement();
		DataChunk empty;
		change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&target, 1});
		change->FinishStatement();
		REQUIRE(Commit(*change).state == CommitState::COMMITTED);
		REQUIRE(merge->Commit(*prepared).state == CommitState::REJECTED);
		REQUIRE(domain.CaptureSnapshot()->BaseFiles(table, 1, 2).at(0) == shared);
		return;
	}
	REQUIRE(merge->Commit(*prepared).state == CommitState::COMMITTED);
	auto current = domain.CaptureSnapshot();
	REQUIRE(current->BaseFiles(table, 1, 1).at(0) == unchanged);
	REQUIRE(current->BaseFiles(table, 1, 2).at(0) == current->BaseFiles(table, 1, 3).at(0));
	REQUIRE(current->RowGroup(table, 1, 2).row_count == 2);
	REQUIRE(current->Read(table, 1, 2, 0, 2, BOTH).data.size() == 1);
	REQUIRE(current->Read(table, 1, 2, 0, 2, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 99);
	REQUIRE(*current->Lookup(table, 1, EncodePrimaryKey(int64_t(3))) == target);
	REQUIRE_FALSE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(4))));
	REQUIRE(current->GetBaseFileState(shared, 1)->references == 0);
	REQUIRE(old->GetBaseFileState(shared, 1)->references == 1);
	REQUIRE(current->GetL0BaseFileUsage(table, 1).files == 0);
}

TEST_CASE("One L0 file beyond the RG budget does not block smaller complete files in the same tablet",
          "[rocks_l0_merge_selection]") {
	const auto size_trigger = GENERATE(false, true);
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto clock = std::make_shared<PendingCommitClock>();
	NativeDeltaOptions native;
	native.env = std::make_shared<rocksdb::CompositeEnvWrapper>(rocksdb::Env::Default(), clock);
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	options.base_storage.l0_merge_min_bytes = size_trigger ? 1 : 256ULL << 20;
	StorageDomain domain(fs, manager, TestCreatePath("l0-merge-selection"), 1, options, native);
	const auto table = Seed(domain);
	for (int64_t key = 1; key <= 5; ++key) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk rows;
		Rows(rows, manager.GetBufferAllocator(), {{key, key * 10}});
		insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	{
		auto flush = domain.Begin();
		flush->BeginStatement();
		CompactionOptions limits;
		limits.max_groups = 3;
		RowGroupId selected[] = {1, 2, 3};
		flush->StageBaseFlush(table, 1, selected, limits);
		flush->FinishStatement();
		REQUIRE(Commit(*flush).state == CommitState::COMMITTED);
	}
	clock->millis += 600000;
	FlushBase(domain, table, 1, 4);
	FlushBase(domain, table, 1, 5);
	const auto large = domain.CaptureSnapshot()->BaseFiles(table, 1, 1).at(0);
	auto merge = domain.Begin();
	merge->BeginStatement();
	CompactionOptions limits;
	limits.max_groups = 2;
	REQUIRE(merge->StageDueBaseRelocation(table, 1, limits).row_groups == (size_trigger ? 2 : 0));
	merge->FinishStatement();
	if (!size_trigger) {
		REQUIRE_FALSE(merge->HasWrites());
		merge->FinishRead();
		REQUIRE(domain.CaptureSnapshot()->GetL0BaseFileUsage(table, 1).files == 3);
		return;
	}
	REQUIRE(Commit(*merge).state == CommitState::COMMITTED);
	auto view = domain.CaptureSnapshot();
	REQUIRE(view->BaseFiles(table, 1, 1).at(0) == large);
	REQUIRE(view->BaseFiles(table, 1, 3).at(0) == large);
	REQUIRE(view->GetBaseFileState(large, 1)->references == 3);
	REQUIRE(view->BaseFiles(table, 1, 4).at(0) == view->BaseFiles(table, 1, 5).at(0));
	REQUIRE(view->GetL0BaseFileUsage(table, 1).files == 1);
}

TEST_CASE("Base flush and L0 relocation close at the existing directory budget between complete RGs",
          "[rocks_base_packing_directory]") {
	const auto relocation = GENERATE(false, true);
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 2;
	options.base.max_metadata_bytes = 8192;
	options.base_storage.l0_merge_min_bytes = 1;
	StorageDomain domain(fs, manager, TestCreatePath("base-packing-directory-" + std::to_string(relocation)), 1,
	                     options);
	const auto table = Seed(domain);
	for (int64_t key : {1, 3, 5}) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk rows;
		Rows(rows, manager.GetBufferAllocator(), {{key, key * 10}, {key + 1, (key + 1) * 10}});
		insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		if (relocation) {
			FlushBase(domain, table, 1, RowGroupId((key + 1) / 2));
		}
	}
	auto maintain = domain.Begin();
	maintain->BeginStatement();
	CompactionOptions limits;
	limits.max_groups = 3;
	limits.rewrite_batch_rows = 1;
	RowGroupId groups[] = {1, 2, 3};
	const auto result = relocation ? maintain->StageDueBaseRelocation(table, 1, limits)
	                               : maintain->StageBaseFlush(table, 1, groups, limits);
	REQUIRE(result.row_groups == 3);
	REQUIRE(result.files == 2);
	maintain->FinishStatement();
	REQUIRE(Commit(*maintain).state == CommitState::COMMITTED);
	auto view = domain.CaptureSnapshot();
	for (RowGroupId group : groups) {
		REQUIRE(view->RowGroup(table, 1, group).row_count == 2);
		REQUIRE(view->Read(table, 1, group, 0, 2, BOTH).data.size() == 2);
		REQUIRE(view->GetBaseFileState(view->BaseFiles(table, 1, group).at(0), 1)->level ==
		        (relocation ? BaseFileLevel::L1 : BaseFileLevel::L0));
	}
}

TEST_CASE("Default524288 row RG rewrites atomically and survives reopening within maintenance admission",
          "[rocks_rg_geometry_rewrite]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	StorageOptions options;
	const auto root = TestCreatePath("rg-geometry-rewrite");
	auto domain_owner = make_uniq<StorageDomain>(fs, manager, root, 1, options);
	auto &domain = *domain_owner;
	const auto table = Seed(domain);
	for (idx_t first = 0; first < 524288; first += 8192) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk rows;
		rows.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::BIGINT}, 8192);
		{
			auto keys = FlatVector::Writer<int64_t>(rows.data[0], 8192);
			auto values = FlatVector::Writer<int64_t>(rows.data[1], 8192);
			for (idx_t i = 0; i < 8192; ++i) {
				keys.WriteValue(int64_t(first + i));
				values.WriteValue(int64_t(first + i));
			}
		}
		rows.SetChildCardinality(8192);
		insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	REQUIRE(domain.CaptureSnapshot()->RowGroup(table, 1, 1).row_count == 524288);
	FlushBase(domain, table, 1, 1);
	auto old = domain.CaptureSnapshot();
	const auto original = old->BaseFiles(table, 1, 1).at(0);
	auto rewrite = domain.Begin();
	rewrite->BeginStatement();
	const auto stats = rewrite->StageCompaction(table, 1, 1, CompactionOptions {CompactionMode::kRewriteRows});
	CAPTURE(stats.input_rows, stats.output_rows, stats.input_bytes);
	rewrite->FinishStatement();
	auto prepared = rewrite->PrepareCommit();
	const auto metrics = prepared->Metrics();
	CAPTURE(metrics.mutation_count, metrics.serialized_bytes, metrics.native_buffer_capacity, metrics.reserved_bytes);
	REQUIRE(metrics.mutation_count >= 524288);
	REQUIRE(metrics.serialized_bytes <= CompactionOptions {}.max_write_batch_bytes);
	const auto outcome = rewrite->Commit(*prepared);
	REQUIRE(outcome.state == CommitState::COMMITTED);
	REQUIRE_FALSE(domain.NeedsRecovery());
	prepared.reset();
	rewrite.reset();
	auto current = domain.CaptureSnapshot();
	const auto group = current->Lookup(table, 1, EncodePrimaryKey(int64_t(524287)))->location.row_group_id;
	REQUIRE(group != 1);
	REQUIRE(current->RowGroups(table, 1).size() == 1);
	REQUIRE(current->RowGroup(table, 1, group).row_count == 524288);
	REQUIRE(current->BaseFiles(table, 1, group).at(0).object_id != original.object_id);
	REQUIRE(current->Read(table, 1, group, 524287, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 524287);
	REQUIRE(old->BaseFiles(table, 1, 1).at(0) == original);
	REQUIRE(old->Read(table, 1, 1, 524287, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 524287);
	current.reset();
	old.reset();
	domain_owner.reset();
	StorageDomain reopened(fs, manager, root, 1, options);
	REQUIRE(reopened.ResolveCommit(outcome.transaction_id).state == CommitState::COMMITTED);
	const auto restored = reopened.CaptureSnapshot();
	REQUIRE(restored->RowGroup(table, 1, group).row_count == 524288);
	for (int64_t key : {0, 262144, 524287}) {
		const auto row = restored->Lookup(table, 1, EncodePrimaryKey(key))->location;
		REQUIRE(row.row_group_id == group);
		REQUIRE(row.ordinal == idx_t(key));
		REQUIRE(restored->Read(table, 1, group, row.ordinal, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == key);
	}
}

TEST_CASE("Bounded original RG compaction selection skips clean groups and freezes the pass end",
          "[rocks_compaction_selection]") {
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &fs = FileSystem::GetFileSystem(*host.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 2;
	migration::NativeResourceOptions native_limits;
	native_limits.max_iterators = 1;
	NativeDeltaOptions backend;
	backend.native_resources = domain_detail::CreateHostNativeResources(manager, native_limits);
	StorageDomain domain(fs, manager, TestCreatePath("compaction-selection-pass"), 1, options, backend);
	const auto table = Seed(domain);
	for (int64_t group = 1; group <= 5; ++group) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk rows;
		Rows(rows, manager.GetBufferAllocator(), {{group * 2 - 1, group * 20 - 10}, {group * 2, group * 20}});
		insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	FlushBase(domain, table);
	{
		auto view = domain.CaptureSnapshot();
		const auto updated = view->Lookup(table, 1, EncodePrimaryKey(int64_t(3))).value();
		const auto removed = view->Lookup(table, 1, EncodePrimaryKey(int64_t(7))).value();
		auto change = domain.Begin();
		change->BeginStatement();
		DataChunk values;
		values.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT}, 1);
		{
			auto writer = FlatVector::Writer<int64_t>(values.data[0], 1);
			writer.WriteValue(333);
		}
		change->Stage(table, 1, MutationKind::UPDATE, values, VALUE_ONLY, {&updated, 1});
		DataChunk empty;
		change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&removed, 1});
		change->FinishStatement();
		REQUIRE(Commit(*change).state == CommitState::COMMITTED);
	}
	auto old = domain.CaptureSnapshot();
	CompactionOptions limits;
	limits.max_groups_examined = 1;
	auto select = [&](uint32_t after, uint32_t through, uint32_t examined) {
		auto task = domain.Begin();
		task->BeginStatement();
		limits.after_group_id = after;
		limits.through_group_id = through;
		limits.max_groups_examined = examined;
		const auto result = task->StageNextCompaction(table, 1, limits);
		task->FinishStatement();
		if (task->HasWrites()) {
			REQUIRE(Commit(*task).state == CommitState::COMMITTED);
		} else {
			task->FinishRead();
		}
		return result;
	};
	const auto first = select(0, UINT32_MAX, 1);
	REQUIRE(first.groups_examined == 1);
	REQUIRE(first.next_group_id == 1);
	REQUIRE(first.through_group_id == 5);
	REQUIRE(first.has_more);
	REQUIRE(first.groups_compacted == 0);
	const auto fold = select(first.next_group_id, first.through_group_id, 64);
	REQUIRE(fold.groups_examined == 1);
	REQUIRE(fold.next_group_id == 2);
	REQUIRE(fold.column_folds == 1);
	REQUIRE(fold.has_more);
	const auto rewrite = select(fold.next_group_id, first.through_group_id, 64);
	REQUIRE(rewrite.groups_examined == 2);
	REQUIRE(rewrite.next_group_id == 4);
	REQUIRE(rewrite.row_rewrites == 1);
	REQUIRE(rewrite.input_rows == 2);
	REQUIRE(rewrite.output_rows == 1);
	REQUIRE(rewrite.has_more);
	const auto last = select(rewrite.next_group_id, first.through_group_id, 64);
	REQUIRE(last.groups_examined == 1);
	REQUIRE(last.next_group_id == 5);
	REQUIRE_FALSE(last.has_more);
	REQUIRE(last.groups_compacted == 0);
	const auto new_pass = select(5, UINT32_MAX, 64);
	REQUIRE(new_pass.groups_examined == 1);
	REQUIRE(new_pass.next_group_id == 6);
	REQUIRE(new_pass.through_group_id == 6);
	REQUIRE_FALSE(new_pass.has_more);
	auto current = domain.CaptureSnapshot();
	REQUIRE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(3)))->location.row_group_id == 2);
	REQUIRE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(8)))->location.row_group_id == 6);
	REQUIRE(old->Lookup(table, 1, EncodePrimaryKey(int64_t(8)))->location.row_group_id == 4);
	REQUIRE_FALSE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(7))));
	auto folded = current->Read(table, 1, 2, 0, 2, BOTH);
	REQUIRE(folded.data.GetValue(1, 0).GetValue<int64_t>() == 333);
	REQUIRE(folded.metrics.delta_records == 0);
	REQUIRE(current->Read(table, 1, 6, 0, 1, BOTH).data.GetValue(0, 0).GetValue<int64_t>() == 8);
}

TEST_CASE("Bounded compaction selection preserves capacity continuation and original publication fences",
          "[rocks_compaction_selection_guards]") {
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &fs = FileSystem::GetFileSystem(*host.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	StorageDomain domain(fs, manager, TestCreatePath("compaction-selection-guards"), 1, options);
	const auto table = Seed(domain);
	for (int64_t key : {1, 2}) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk row;
		Rows(row, manager.GetBufferAllocator(), {{key, key * 10}});
		insert->Stage(table, 1, MutationKind::INSERT, row, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	FlushBase(domain, table);
	auto update = [&](int64_t value) {
		const auto target = domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(2))).value();
		auto change = domain.Begin();
		change->BeginStatement();
		DataChunk values;
		values.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT}, 1);
		{
			auto writer = FlatVector::Writer<int64_t>(values.data[0], 1);
			writer.WriteValue(value);
		}
		change->Stage(table, 1, MutationKind::UPDATE, values, VALUE_ONLY, {&target, 1});
		change->FinishStatement();
		REQUIRE(Commit(*change).state == CommitState::COMMITTED);
	};
	update(222);
	uint64_t first_input = 0, second_input = 0;
	for (const auto group : {RowGroupId(1), RowGroupId(2)}) {
		auto preview = domain.Begin();
		preview->BeginStatement();
		const auto stats = preview->StageCompaction(table, 1, group);
		(group == 1 ? first_input : second_input) = stats.input_bytes;
		preview->Rollback();
	}
	REQUIRE(first_input > 1);
	REQUIRE(second_input > 1);
	const auto attempts = domain.Metrics().write_attempts;
	{
		auto exhausted = domain.Begin();
		exhausted->BeginStatement();
		CompactionOptions limits;
		limits.max_input_bytes = first_input + second_input - 1;
		const auto result = exhausted->StageNextCompaction(table, 1, limits);
		REQUIRE(result.groups_examined == 1);
		REQUIRE(result.next_group_id == 1);
		REQUIRE(result.input_bytes == first_input);
		REQUIRE(result.has_more);
		REQUIRE_FALSE(exhausted->HasWrites());
		exhausted->FinishStatement();
		exhausted->FinishRead();
	}
	for (idx_t mode = 0; mode < 5; ++mode) {
		CAPTURE(mode);
		auto refused = domain.Begin();
		refused->BeginStatement();
		CompactionOptions limits;
		if (mode == 0) {
			limits.max_input_bytes = first_input - 1;
		}
		if (mode == 1) {
			limits.max_workspace_bytes = 65536;
		}
		if (mode == 2) {
			limits.max_groups_examined = 0;
		}
		std::stop_source stop;
		if (mode == 3) {
			stop.request_stop();
			limits.stop_token = stop.get_token();
		}
		REQUIRE_THROWS(refused->StageNextCompaction(table, mode == 4 ? 2 : 1, limits));
		refused->Rollback();
	}
	REQUIRE(domain.Metrics().write_attempts == attempts);
	REQUIRE_FALSE(domain.NeedsRecovery());
	auto stale = domain.Begin();
	stale->BeginStatement();
	CompactionOptions exact;
	exact.after_group_id = 1;
	exact.max_input_bytes = second_input;
	const auto result = stale->StageNextCompaction(table, 1, exact);
	REQUIRE(result.groups_compacted == 1);
	REQUIRE(result.input_bytes == second_input);
	REQUIRE_FALSE(result.has_more);
	stale->FinishStatement();
	auto prepared = stale->PrepareCommit();
	update(777);
	REQUIRE(stale->Commit(*prepared).state == CommitState::REJECTED);
	stale->Rollback();
	REQUIRE(domain.CaptureSnapshot()->Read(table, 1, 2, 0, 1, VALUE_ONLY).data.GetValue(0, 0).GetValue<int64_t>() ==
	        777);
}

TEST_CASE("Compaction discovery does not apply the Base fact value limit to original RG descriptors",
          "[rocks_compaction_selection_wide]") {
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &fs = FileSystem::GetFileSystem(*host.instance);
	StorageDomain domain(fs, manager, TestCreatePath("compaction-selection-wide"), 1);
	StorageTableDefinition definition;
	vector<uint32_t> columns;
	for (uint32_t column = 1; column <= 32; ++column) {
		definition.columns.push_back({column, LogicalType::BIGINT, column != 1});
		columns.push_back(column);
	}
	definition.primary_key_column = 1;
	definition.tablets = {1};
	auto create = domain.Begin();
	create->BeginStatement();
	const auto table = create->CreateTable(definition);
	create->FinishStatement();
	REQUIRE(Commit(*create).state == CommitState::COMMITTED);
	for (idx_t batch = 0; batch < 32; ++batch) {
		DataChunk data;
		data.Initialize(manager.GetBufferAllocator(), vector<LogicalType>(32, LogicalType::BIGINT), 64);
		for (idx_t column = 0; column < 32; ++column) {
			auto writer = FlatVector::Writer<int64_t>(data.data[column], 64);
			for (idx_t row = 0; row < 64; ++row) {
				writer.WriteValue(int64_t(column * 100000 + batch * 64 + row));
			}
		}
		auto append = domain.Begin();
		append->BeginStatement();
		append->Stage(table, 1, MutationKind::INSERT, data, columns);
		append->FinishStatement();
		REQUIRE(Commit(*append).state == CommitState::COMMITTED);
	}
	FlushBase(domain, table);
	const auto group = domain.CaptureSnapshot()->RowGroup(table, 1, 1);
	REQUIRE(domain_detail::EncodeRowGroup(group).size() > 16384);
	auto task = domain.Begin();
	task->BeginStatement();
	const auto selected = task->StageNextCompaction(table, 1);
	REQUIRE(selected.groups_examined == 1);
	REQUIRE(selected.next_group_id == 1);
	REQUIRE_FALSE(selected.has_more);
	REQUIRE(selected.groups_compacted == 0);
	REQUIRE_FALSE(task->HasWrites());
	task->FinishStatement();
	task->FinishRead();
}

TEST_CASE("Valid Base headers and allocated object IDs do not authorize orphan deletion without durable ownership",
          "[rocks_orphan_ownership_guards][rocks_reclamation]") {
	using namespace duckdb::rocks_storage::domain_detail;
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &fs = FileSystem::GetFileSystem(*host.instance);
	const auto root = TestCreatePath("orphan-ownership-proof");
	TableId table;
	RowGroupId group;
	BaseFileRef live, unknown;
	uint64_t committed_transaction;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
		{
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk rows;
			Rows(rows, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
			insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		FlushBase(domain, table);
		{
			auto rewrite = domain.Begin();
			rewrite->BeginStatement();
			rewrite->StageCompaction(table, 1, 1, CompactionOptions {CompactionMode::kRewriteRows});
			rewrite->FinishStatement();
			const auto outcome = Commit(*rewrite);
			REQUIRE(outcome.state == CommitState::COMMITTED);
			committed_transaction = outcome.transaction_id;
		}
		REQUIRE(domain.Reclaim() == 1);
		group = domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location.row_group_id;
		live = domain.CaptureSnapshot()->BaseFiles(table, 1, group).at(0);
		REQUIRE(domain.CaptureSnapshot()->GetBaseFileState(live, 1)->level == BaseFileLevel::L1);
		ObjectId allocated;
		{
			auto reserve = domain.Begin();
			reserve->BeginStatement();
			allocated = reserve->AllocateObjectId();
			reserve->Rollback();
		}
		{
			BaseSegmentWriter writer(fs, manager, root, {1, table, allocated, live.schema_version, group},
			                         {{1, LogicalType::BIGINT}, {2, LogicalType::BIGINT}}, {}, BaseFileLevel::L1);
			DataChunk rows;
			Rows(rows, manager.GetBufferAllocator(), {{99, 990}, {100, 1000}});
			writer.Append(rows);
			auto file = writer.Finish();
			unknown = file.Reference();
			file.Retain();
		}
		REQUIRE_FALSE(domain.CaptureSnapshot()->GetBaseFileState(unknown, 1));
	}
	{
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		REQUIRE(live.object_id <= core->Counter('O'));
		REQUIRE(unknown.object_id <= core->Counter('O'));
		REQUIRE_FALSE(core->Get({}, RetiredBaseKey(1, live.object_id)));
		REQUIRE_FALSE(core->Get({}, RetiredBaseKey(1, unknown.object_id)));
		rocksdb::WriteBatch corrupt_derived;
		Check(corrupt_derived.Delete(BaseReferenceKey(1, live.object_id)));
		Check(core->Write(corrupt_derived));
		REQUIRE_FALSE(core->Get({}, BaseReferenceKey(1, live.object_id)));
		REQUIRE_FALSE(core->Get({}, BaseReferenceKey(1, unknown.object_id)));
		bool references_live = false, references_unknown = false;
		for (const auto &entry : DecodeManifest(core->GetRequired({}, ManifestKey(1, table, 1, group)))) {
			references_live = references_live || entry.Object() == live.object_id;
			references_unknown = references_unknown || entry.Object() == unknown.object_id;
		}
		REQUIRE(references_live);
		REQUIRE_FALSE(references_unknown);
		const auto attempts = core->write_attempts;
		REQUIRE(ReclaimFiles(core, 64) == 0);
		REQUIRE(core->write_attempts == attempts);
	}
	{
		StorageDomain reopened(fs, manager, root, 1);
		REQUIRE(reopened.ResolveCommit(committed_transaction).state == CommitState::COMMITTED);
		REQUIRE(reopened.Reclaim() == 0);
	}
	for (const auto &reference : {live, unknown}) {
		REQUIRE(fs.FileExists(fs.JoinPath(root, reference.relative_locator)));
		BaseSegmentReader reader(fs, manager, root, reference, {group, 2}, {{2, LogicalType::BIGINT}});
		DataChunk rows;
		reader.ReadRange(0, 2, rows);
		REQUIRE(rows.size() == 2);
		REQUIRE(rows.GetValue(0, 0).GetValue<int64_t>() == (reference == live ? 10 : 990));
		REQUIRE(rows.GetValue(0, 1).GetValue<int64_t>() == (reference == live ? 20 : 1000));
	}
}

TEST_CASE("Production Base outputs retain producer pins and durable ownership through publication disposition",
          "[rocks_base_creation_ownership][rocks_reclamation]") {
	using namespace domain_detail;
	const auto disposition = GENERATE(0, 1, 2);
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &fs = FileSystem::GetFileSystem(*host.instance);
	const auto root = TestCreatePath("base-creation-ownership-" + std::to_string(disposition));
	TableId table;
	BaseFileRef output;
	uint64_t creator;
	{
		StorageDomain domain(fs, manager, root, 1);
		if (disposition == 1) {
			auto create = domain.Begin();
			create->BeginStatement();
			auto definition = Definition();
			definition.columns[1].type = LogicalType::VARCHAR;
			table = create->CreateTable(definition);
			create->FinishStatement();
			REQUIRE(Commit(*create).state == CommitState::COMMITTED);
		} else {
			table = Seed(domain);
		}
		if (disposition != 1) {
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk data;
			Rows(data, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
			insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		auto flush = domain.Begin();
		creator = flush->TransactionId();
		const auto writes = domain.Metrics().write_attempts;
		flush->BeginStatement();
		if (disposition == 1) {
			DataChunk data;
			data.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR}, 1);
			const string payload(1ULL << 20, 'x');
			for (int64_t row = 0; row < 128; ++row) {
				data.Reset();
				FlatVector::Writer<int64_t>(data.data[0], 1).WriteValue(row);
				FlatVector::Writer<string_t>(data.data[1], 1).WriteValue(string_t(payload));
				flush->Stage(table, 1, MutationKind::INSERT, data, BOTH);
			}
		} else {
			flush->StageBaseFlush(table, 1, 1);
		}
		flush->FinishStatement();
		output = flush->BaseFiles(table, 1, 1).at(0);
		REQUIRE(domain.IsFilePinned(output.object_id));
		REQUIRE(domain.Metrics().write_attempts == writes + 1);
		if (disposition == 1) {
			REQUIRE(domain.CaptureSnapshot()->RowGroups(table, 1).empty());
		} else {
			REQUIRE(domain.CaptureSnapshot()->BaseFiles(table, 1, 1).empty());
		}
		if (disposition == 2) {
			flush->Rollback();
		} else {
			if (disposition == 1) {
				flush->BeginStatement();
				flush->DropTable(table);
				flush->FinishStatement();
			}
			REQUIRE(Commit(*flush).state == CommitState::COMMITTED);
		}
		flush.reset();
		REQUIRE_FALSE(domain.IsFilePinned(output.object_id));
		REQUIRE(fs.FileExists(fs.JoinPath(root, output.relative_locator)) == (disposition == 0));
	}
	{
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		const auto ownership = core->Get({}, TaggedKey(KeyDomain::CATALOG, 1, 'I', output.object_id));
		REQUIRE(ownership.has_value() == (disposition != 0));
		if (ownership) {
			const auto record = DecodeUnpublishedBase(*ownership);
			REQUIRE(record.reference.catalog_id == 1);
			REQUIRE(record.reference.table_id == table);
			REQUIRE(record.reference.object_id == output.object_id);
			REQUIRE(record.reference.schema_version == output.schema_version);
			REQUIRE(record.tablet == 1);
			REQUIRE(record.transaction == creator);
			REQUIRE(record.level == BaseFileLevel::L0);
			REQUIRE(record.discarded == (disposition == 1));
			REQUIRE(record.header.size() == 64);
			REQUIRE(record.header.substr(0, 8) == "YHBASE01");
		}
		REQUIRE(core->Get({}, BaseReferenceKey(1, output.object_id)).has_value() == (disposition == 0));
		REQUIRE(core->Get({}, TaggedKey(KeyDomain::COMMIT_RECEIPT, 1, 'R', creator)).has_value() == (disposition != 2));
	}
}

TEST_CASE("Aborted Base flush can continue with an ordinary commit and explicitly discard its output",
          "[rocks_base_creation_ownership][rocks_reclamation]") {
	using namespace domain_detail;
	const auto deny_abort = GENERATE(false, true);
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &fs = FileSystem::GetFileSystem(*host.instance);
	const auto root = TestCreatePath("base-creation-abort-discard-" + std::to_string(deny_abort));
	ObjectId output = 0;
	uint64_t creator;
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
		{
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk data;
			Rows(data, manager.GetBufferAllocator(), {{1, 10}});
			insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		auto work = domain.Begin();
		creator = work->TransactionId();
		work->BeginStatement();
		work->StageBaseFlush(table, 1, RowGroupId(1));
		REQUIRE(fs.ListFiles(fs.JoinPath(root, "base"), [&](const string &name, bool directory) {
			REQUIRE_FALSE(directory);
			REQUIRE(output == 0);
			output = std::stoull(fs.ExtractBaseName(name), nullptr, 16);
		}));
		REQUIRE(output > 0);
		REQUIRE(domain.IsFilePinned(output));
		if (deny_abort) {
			const auto previous_limit = manager.GetMaxMemory();
			manager.SetMemoryLimit(manager.GetUsedMemory());
			REQUIRE_THROWS(work->AbortStatement());
			manager.SetMemoryLimit(previous_limit);
			REQUIRE_THROWS(work->FinishStatement());
			work->Rollback();
		} else {
			work->AbortStatement();
		}
		REQUIRE_FALSE(domain.IsFilePinned(output));
		REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, BaseObjectLocator(output))));
		if (!deny_abort) {
			work->BeginStatement();
			const auto marker = work->AllocateObjectId();
			work->SetCatalogRecord(marker, "after abort");
			work->FinishStatement();
			REQUIRE(Commit(*work).state == CommitState::COMMITTED);
		}
		REQUIRE(domain.CaptureSnapshot()->BaseFiles(table, 1, 1).empty());
	}
	auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
	const auto record = DecodeUnpublishedBase(core->GetRequired({}, UnpublishedBaseKey(1, output)));
	REQUIRE(record.transaction == creator);
	REQUIRE(record.discarded == !deny_abort);
	REQUIRE_FALSE(core->Get({}, BaseReferenceKey(1, output)));
	REQUIRE(core->Get({}, TaggedKey(KeyDomain::COMMIT_RECEIPT, 1, 'R', creator)).has_value() == !deny_abort);
}

namespace {
struct UnpublishedOutputFixture {
	BaseFileRef file;
	uint64_t transaction;
	string ownership;
};
UnpublishedOutputFixture CreateUnpublishedOutputFixture(shared_ptr<domain_detail::DomainCore> core, TableId table) {
	using namespace domain_detail;
	TransactionCore transaction(core);
	const auto schema = transaction.Table(table).schema_version;
	auto options = core->BaseOptions();
	transaction.TrackBaseCreation(options, 1, BaseFileLevel::L0);
	BaseSegmentWriter writer(core->fs, core->manager, core->root,
	                         {core->catalog, table, core->Allocate(false), schema, 1},
	                         {{1, LogicalType::BIGINT}, {2, LogicalType::BIGINT}}, options);
	DataChunk data;
	Rows(data, core->manager.GetBufferAllocator(), {{99, 990}});
	writer.Append(data);
	auto file = writer.Finish();
	UnpublishedOutputFixture result {
	    file.Reference(), transaction.Id(),
	    core->GetRequired({}, UnpublishedBaseKey(core->catalog, file.Reference().object_id))};
	file.Retain();
	return result;
}
} // namespace

TEST_CASE(
    "Unpublished collection requires original rejected receipts and authenticated complete or partial file identity",
    "[rocks_unpublished_reclamation_guards][rocks_reclamation]") {
	using namespace domain_detail;
	const auto mode = GENERATE(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &fs = FileSystem::GetFileSystem(*host.instance);
	const auto root = TestCreatePath("unpublished-reclamation-guards-" + std::to_string(mode));
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(), {{1, 10}});
		insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	UnpublishedOutputFixture output;
	{
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		output = CreateUnpublishedOutputFixture(core, table);
		REQUIRE(core->ResolveCommit(output.transaction).state == CommitState::UNKNOWN);
		const auto attempts = core->write_attempts;
		REQUIRE(ReclaimFiles(core, 1) == 0);
		REQUIRE(core->write_attempts == attempts);
		REQUIRE(fs.FileExists(fs.JoinPath(root, output.file.relative_locator)));
		REQUIRE(core->GetRequired({}, UnpublishedBaseKey(1, output.file.object_id)) == output.ownership);
	}
	const auto path = fs.JoinPath(root, output.file.relative_locator);
	if (mode == 1 || mode == 2 || mode == 12) {
		auto file = fs.OpenFile(path, FileFlags::FILE_FLAGS_WRITE);
		fs.Truncate(*file, mode == 1 ? 64 : mode == 2 ? 96 : 0);
		file->Sync();
	}
	if (mode == 3) {
		fs.RemoveFile(path);
		fs.DirectorySync(fs.JoinPath(root, "base"));
	}
	if (mode == 4 || mode == 13 || mode == 14) {
		auto file = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_WRITE);
		const auto offset = mode == 4 ? 16 : output.file.file_size - (mode == 13 ? 33 : 32);
		char byte;
		fs.Read(*file, &byte, 1, offset);
		byte ^= 1;
		fs.Write(*file, &byte, 1, offset);
		file->Sync();
	}
	if (mode == 11) {
		StorageOptions readonly;
		readonly.read_only = true;
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, readonly, NativeDeltaOptions {});
		REQUIRE_THROWS(ReclaimFiles(core, 1));
		REQUIRE(core->GetRequired({}, UnpublishedBaseKey(1, output.file.object_id)) == output.ownership);
		REQUIRE(fs.FileExists(path));
	}
	const bool rejected = mode == 4 || mode == 5 || mode == 6 || mode == 7 || mode == 8 || mode == 9 || mode == 10 ||
	                      mode == 12 || mode == 13 || mode == 14 || mode == 15;
	{
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		REQUIRE(core->ResolveCommit(output.transaction).state == CommitState::REJECTED);
		auto bytes = output.ownership;
		rocksdb::WriteBatch corrupt;
		if (mode == 5 || mode == 8 || mode == 9) {
			auto record = DecodeUnpublishedBase(bytes);
			if (mode == 5) {
				record.header[16] ^= 1;
			}
			if (mode == 8) {
				record.discarded = true;
			}
			if (mode == 9) {
				record.reference.catalog_id = 2;
			}
			bytes = EncodeUnpublishedBase(record);
			Check(corrupt.Put(UnpublishedBaseKey(1, output.file.object_id), bytes));
		}
		if (mode == 6) {
			Check(corrupt.Put(BaseReferenceKey(1, output.file.object_id),
			                  EncodeBaseReferences({output.file, 1, 1, BaseFileLevel::L0, 1})));
		}
		if (mode == 7) {
			Check(corrupt.Put(TaggedKey(KeyDomain::COMMIT_RECEIPT, 1, 'R', output.transaction), Number(1)));
		}
		if (mode == 15) {
			bytes.pop_back();
			Check(corrupt.Put(UnpublishedBaseKey(1, output.file.object_id), bytes));
		}
		if (corrupt.Count()) {
			Check(core->Write(corrupt));
		}
		if (mode == 10) {
			core->options.base.max_metadata_bytes = 112;
		}
		const auto attempts = core->write_attempts;
		if (rejected) {
			CAPTURE(mode);
			REQUIRE_THROWS(ReclaimFiles(core, 1));
			REQUIRE(core->write_attempts == attempts);
			REQUIRE(fs.FileExists(path));
			REQUIRE(core->GetRequired({}, UnpublishedBaseKey(1, output.file.object_id)) == bytes);
		} else {
			REQUIRE(ReclaimFiles(core, 1) == 1);
			REQUIRE(ReclaimFiles(core, 1) == 0);
			REQUIRE_FALSE(core->Get({}, UnpublishedBaseKey(1, output.file.object_id)));
			REQUIRE_FALSE(fs.FileExists(path));
			REQUIRE(core->ResolveCommit(output.transaction).state == CommitState::REJECTED);
		}
	}
	StorageDomain source(fs, manager, root, 1);
	REQUIRE(source.CaptureSnapshot()->BaseFiles(table, 1, 1).empty());
	REQUIRE(source.CaptureSnapshot()->Read(table, 1, 1, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
}

TEST_CASE("Retired and unpublished collection share one candidate bound and make progress past UNKNOWN records",
          "[rocks_unpublished_reclamation_budget][rocks_reclamation]") {
	using namespace domain_detail;
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &fs = FileSystem::GetFileSystem(*host.instance);
	const auto root = TestCreatePath("unpublished-reclamation-budget");
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
	}
	auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
	const auto unknown = CreateUnpublishedOutputFixture(core, table);
	const auto first = CreateUnpublishedOutputFixture(core, table);
	const auto second = CreateUnpublishedOutputFixture(core, table);
	const auto retired = CreateUnpublishedOutputFixture(core, table);
	const auto version = DecodeSnapshot(core->GetRequired({}, Key(KeyDomain::CATALOG, 1))).commit_version;
	rocksdb::WriteBatch fixture;
	for (const auto &output : {first, second}) {
		auto record = DecodeUnpublishedBase(output.ownership);
		record.discarded = true;
		Check(fixture.Put(UnpublishedBaseKey(1, output.file.object_id), EncodeUnpublishedBase(record)));
		Check(fixture.Put(TaggedKey(KeyDomain::COMMIT_RECEIPT, 1, 'R', output.transaction), Number(version)));
	}
	Check(fixture.Delete(UnpublishedBaseKey(1, retired.file.object_id)));
	Check(fixture.Put(BaseReferenceKey(1, retired.file.object_id),
	                  EncodeBaseReferences({retired.file, 1, 0, BaseFileLevel::L0, 1})));
	Check(
	    fixture.Put(RetiredBaseKey(1, retired.file.object_id), EncodeRetiredBase({retired.file, 1, {1, 1}, version})));
	Check(core->Write(fixture));
	auto pin = make_shared_ptr<FilePin>();
	core->pins[retired.file.object_id] = pin;
	REQUIRE(ReclaimFiles(core, 1) == 0);
	REQUIRE(ReclaimFiles(core, 1) == 0);
	pin.reset();
	REQUIRE(ReclaimFiles(core, 1) == 1);
	REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, retired.file.relative_locator)));
	REQUIRE(fs.FileExists(fs.JoinPath(root, first.file.relative_locator)));
	REQUIRE(fs.FileExists(fs.JoinPath(root, second.file.relative_locator)));
	REQUIRE(ReclaimFiles(core, 1) == 1);
	REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, first.file.relative_locator)));
	REQUIRE(ReclaimFiles(core, 1) == 1);
	REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, second.file.relative_locator)));
	REQUIRE(ReclaimFiles(core, 1) == 0);
	REQUIRE(fs.FileExists(fs.JoinPath(root, unknown.file.relative_locator)));
	REQUIRE(core->GetRequired({}, UnpublishedBaseKey(1, unknown.file.object_id)) == unknown.ownership);
	REQUIRE(core->ResolveCommit(unknown.transaction).state == CommitState::UNKNOWN);
	REQUIRE(core->native_resources->stats().active_iterators == 0);
}

TEST_CASE("Column fold publishes one complete RG file while preserving newer Delta and snapshots",
          "[rocks_fold_single_file]") {
	bool concurrent = false, shared = false;
	SECTION("later Delta remains separate") {
	}
	SECTION("concurrent Delta rejects stale preparation") {
		concurrent = true;
	}
	SECTION("another RG retains the shared source file") {
		shared = true;
	}
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("fold-single-file");
	TableId table;
	const uint32_t columns[] = {1, 2, 3};
	{
		StorageOptions options;
		options.rowgroup_max_rows = 6;
		StorageDomain domain(fs, manager, root, 1, options);
		auto create = domain.Begin();
		create->BeginStatement();
		table = create->CreateTable(
		    {{{1, LogicalType::BIGINT, false}, {2, LogicalType::BIGINT, true}, {3, LogicalType::BIGINT, true}},
		     1,
		     {1}});
		create->FinishStatement();
		REQUIRE(Commit(*create).state == CommitState::COMMITTED);
		for (int64_t first : (shared ? vector<int64_t> {1, 4, 7} : vector<int64_t> {1, 4})) {
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk data;
			data.Initialize(manager.GetBufferAllocator(),
			                {LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::BIGINT});
			for (idx_t column = 0; column < 3; ++column) {
				auto writer = FlatVector::Writer<int64_t>(data.data[column], 3);
				for (int64_t row = first; row < first + 3; ++row) {
					writer.WriteValue(row * (column == 0 ? 1 : column == 1 ? 10 : 100));
				}
			}
			insert->Stage(table, 1, MutationKind::INSERT, data, columns);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		FlushBase(domain, table);
		auto old = domain.CaptureSnapshot();
		const auto old_file = old->BaseFiles(table, 1).at(0);
		REQUIRE(old->RowGroup(table, 1).page_set_count == 2);
		if (shared) {
			REQUIRE(old->BaseFiles(table, 1, 2).at(0) == old_file);
		}
		auto update = [&](int64_t key, uint32_t column, int64_t value) {
			auto transaction = domain.Begin();
			const auto target = *transaction->Lookup(table, 1, EncodePrimaryKey(key));
			transaction->BeginStatement();
			DataChunk data;
			data.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
			FlatVector::Writer<int64_t>(data.data[0], 1).WriteValue(value);
			transaction->Stage(table, 1, MutationKind::UPDATE, data, {&column, 1}, {&target, 1});
			transaction->FinishStatement();
			REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
		};
		update(1, 2, 111);
		update(6, 2, 666);
		auto before = domain.CaptureSnapshot();
		auto maintenance = domain.Begin();
		maintenance->BeginStatement();
		const auto stats = maintenance->StageCompaction(table, 1, 1);
		REQUIRE(stats.column_folds == 1);
		REQUIRE(stats.row_rewrites == 0);
		maintenance->FinishStatement();
		auto prepared = maintenance->PrepareCommit();
		if (concurrent) {
			update(3, 3, 3333);
			REQUIRE(maintenance->Commit(*prepared).state == CommitState::REJECTED);
			maintenance->Rollback();
			maintenance = domain.Begin();
			maintenance->BeginStatement();
			REQUIRE(maintenance->StageCompaction(table, 1, 1).column_folds == 1);
			maintenance->FinishStatement();
			REQUIRE(Commit(*maintenance).state == CommitState::COMMITTED);
		} else {
			REQUIRE(maintenance->Commit(*prepared).state == CommitState::COMMITTED);
			update(3, 3, 3333);
		}
		auto current = domain.CaptureSnapshot();
		const auto files = current->BaseFiles(table, 1);
		REQUIRE(files.size() == 1);
		REQUIRE_FALSE(files[0] == old_file);
		const auto result = current->Read(table, 1, 1, 0, 6, columns);
		REQUIRE(result.data.size() == 6);
		REQUIRE(result.data.GetValue(1, 0).GetValue<int64_t>() == 111);
		REQUIRE(result.data.GetValue(1, 5).GetValue<int64_t>() == 666);
		REQUIRE(result.data.GetValue(2, 2).GetValue<int64_t>() == 3333);
		REQUIRE(result.metrics.delta_records == (concurrent ? 0 : 1));
		for (int64_t key = 1; key <= 6; ++key) {
			REQUIRE(current->Lookup(table, 1, EncodePrimaryKey(key))->location ==
			        old->Lookup(table, 1, EncodePrimaryKey(key))->location);
			REQUIRE(result.data.GetValue(0, key - 1).GetValue<int64_t>() == key);
			if (key != 3) {
				REQUIRE(result.data.GetValue(2, key - 1).GetValue<int64_t>() == key * 100);
			}
		}
		domain.Reclaim();
		REQUIRE(fs.FileExists(fs.JoinPath(root, old_file.relative_locator)));
		if (shared) {
			REQUIRE(current->BaseFiles(table, 1, 2).at(0) == old_file);
			REQUIRE(current->Read(table, 1, 2, 0, 3, columns).data.GetValue(2, 2).GetValue<int64_t>() == 900);
		}
		REQUIRE(old->Read(table, 1, 1, 0, 6, columns).data.GetValue(1, 0).GetValue<int64_t>() == 10);
		REQUIRE(before->Read(table, 1, 1, 0, 6, columns).data.GetValue(2, 2).GetValue<int64_t>() == 300);
	}
	StorageDomain reopened(fs, manager, root, 1);
	auto view = reopened.CaptureSnapshot();
	REQUIRE(view->BaseFiles(table, 1).size() == 1);
	const auto result = view->Read(table, 1, 1, 0, 6, columns);
	REQUIRE(result.data.GetValue(1, 5).GetValue<int64_t>() == 666);
	REQUIRE(result.data.GetValue(2, 2).GetValue<int64_t>() == 3333);
}

TEST_CASE("Healthy L1 selection preserves complete RGs Delta bitmap budgets and original fences",
          "[rocks_l1_merge_guards]") {
	const auto mode = GENERATE(0, 1, 2, 3, 4, 5, 6, 7, 8);
	CAPTURE(mode);
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 2;
	const auto root = TestCreatePath("l1-merge-guards-" + std::to_string(mode));
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		table = Seed(domain);
		for (int64_t key : {1, 3, 5}) {
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk rows;
			Rows(rows, manager.GetBufferAllocator(), {{key, key * 10}, {key + 1, (key + 1) * 10}});
			insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		FlushBase(domain, table);
		for (const auto &groups : {vector<RowGroupId> {1, 2}, vector<RowGroupId> {3}}) {
			auto move = domain.Begin();
			move->BeginStatement();
			CompactionOptions limits;
			limits.max_groups = 2;
			move->StageBaseRelocation(table, 1, groups, limits);
			move->FinishStatement();
			REQUIRE(Commit(*move).state == CommitState::COMMITTED);
		}
		auto before = domain.CaptureSnapshot();
		const auto shared = before->BaseFiles(table, 1, 2).at(0);
		const auto other = before->BaseFiles(table, 1, 3).at(0);
		{
			auto configure = domain.Begin();
			configure->BeginStatement();
			BaseStorageOverrides policy;
			policy.l0_target_bytes = 112;
			policy.l1_target_bytes = shared.file_size + other.file_size;
			configure->SetBaseStoragePolicy(table, policy);
			configure->FinishStatement();
			REQUIRE(Commit(*configure).state == CommitState::COMMITTED);
		}
		if (mode == 8) {
			auto move = domain.Begin();
			move->BeginStatement();
			const std::array<RowGroupId, 1> group {1};
			move->StageBaseRelocation(table, 1, group);
			move->FinishStatement();
			REQUIRE(Commit(*move).state == CommitState::COMMITTED);
			REQUIRE(domain.CaptureSnapshot()->GetBaseFileFragmentation(shared, 1).dead_bytes > 0);
		}
		const auto target = *before->Lookup(table, 1, EncodePrimaryKey(int64_t(3)));
		const auto deleted = *before->Lookup(table, 1, EncodePrimaryKey(int64_t(4)));
		{
			auto change = domain.Begin();
			change->BeginStatement();
			DataChunk value;
			value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
			FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(99);
			change->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
			DataChunk empty;
			change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&deleted, 1});
			change->FinishStatement();
			REQUIRE(Commit(*change).state == CommitState::COMMITTED);
		}
		auto old = domain.CaptureSnapshot();
		CompactionOptions limits;
		limits.max_groups = 3;
		if (mode == 1) {
			limits.max_input_bytes = 1;
		}
		if (mode == 2) {
			limits.max_workspace_bytes = 131072;
		}
		if (mode == 3) {
			limits.max_groups = 1;
		}
		if (mode == 4) {
			limits.max_output_bytes = 1;
		}
		if (mode == 6) {
			limits.max_groups_examined = 1;
		}
		std::stop_source stop;
		if (mode == 5) {
			stop.request_stop();
		}
		limits.stop_token = stop.get_token();
		const auto attempts = domain.Metrics().write_attempts;
		auto merge = domain.Begin();
		merge->BeginStatement();
		if (mode && mode < 7) {
			REQUIRE_THROWS(merge->StageDueBaseRelocation(table, 1, limits, BaseFileLevel::L1));
			REQUIRE_THROWS(merge->FinishStatement());
			merge->Rollback();
			REQUIRE(domain.Metrics().write_attempts == attempts);
			REQUIRE(domain.CaptureSnapshot()->BaseFiles(table, 1, 2).at(0) == shared);
			return;
		}
		const auto result = merge->StageDueBaseRelocation(table, 1, limits, BaseFileLevel::L1);
		if (mode == 8) {
			REQUIRE(result.row_groups == 0);
			merge->FinishStatement();
			REQUIRE_FALSE(merge->HasWrites());
			merge->FinishRead();
			REQUIRE(domain.CaptureSnapshot()->BaseFiles(table, 1, 2).at(0) == shared);
			return;
		}
		REQUIRE(result.row_groups == 3);
		REQUIRE(result.files == 1);
		merge->FinishStatement();
		auto prepared = merge->PrepareCommit();
		if (mode == 7) {
			auto change = domain.Begin();
			change->BeginStatement();
			DataChunk empty;
			change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&target, 1});
			change->FinishStatement();
			REQUIRE(Commit(*change).state == CommitState::COMMITTED);
			REQUIRE(merge->Commit(*prepared).state == CommitState::REJECTED);
			REQUIRE(domain.CaptureSnapshot()->BaseFiles(table, 1, 2).at(0) == shared);
			return;
		}
		REQUIRE(merge->Commit(*prepared).state == CommitState::COMMITTED);
		auto current = domain.CaptureSnapshot();
		REQUIRE(current->BaseFiles(table, 1, 1).at(0) == current->BaseFiles(table, 1, 2).at(0));
		REQUIRE(current->BaseFiles(table, 1, 2).at(0) == current->BaseFiles(table, 1, 3).at(0));
		REQUIRE(current->Read(table, 1, 2, 0, 2, BOTH).data.size() == 1);
		const auto rows = current->Read(table, 1, 2, 0, 2, BOTH);
		REQUIRE(rows.data.GetValue(1, 0).GetValue<int64_t>() == 99);
		REQUIRE(rows.metrics.delta_records > 0);
		REQUIRE(*current->Lookup(table, 1, EncodePrimaryKey(int64_t(3))) == target);
		REQUIRE_FALSE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(4))));
		REQUIRE(old->BaseFiles(table, 1, 2).at(0) == shared);
		REQUIRE(old->Read(table, 1, 2, 0, 2, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 99);
	}
	StorageDomain reopened(fs, manager, root, 1);
	auto view = reopened.CaptureSnapshot();
	REQUIRE(view->BaseFiles(table, 1, 2).at(0) == view->BaseFiles(table, 1, 3).at(0));
	REQUIRE(view->Read(table, 1, 2, 0, 2, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 99);
}

TEST_CASE("Column fold workspace refusal does not accumulate registered outputs across retries",
          "[rocks_fold_capacity_retry]") {
	bool late_page = false, late_delta = false;
	SECTION("the first page cannot fit") {
	}
	SECTION("a later logical page cannot fit") {
		late_page = true;
	}
	SECTION("a later Delta range within one logical page cannot fit") {
		late_delta = true;
	}
	const idx_t ordinal = late_delta ? 4096 : late_page ? 1 : 0;
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root =
	    TestCreatePath("fold-capacity-retry-" + std::to_string(late_page) + "-" + std::to_string(late_delta));
	StorageDomain domain(fs, manager, root, 1);
	StorageTableDefinition definition;
	definition.primary_key_column = 1;
	definition.tablets = {1};
	vector<uint32_t> columns;
	vector<LogicalType> types;
	for (uint32_t column = 1; column <= (late_delta ? 22 : 32); ++column) {
		const auto type = column == 1 || (late_delta && column != 2) ? LogicalType::BIGINT : LogicalType::VARCHAR;
		definition.columns.push_back({column, type, false});
		columns.push_back(column);
		types.push_back(type);
	}
	auto create = domain.Begin();
	create->BeginStatement();
	const auto table = create->CreateTable(definition);
	create->FinishStatement();
	REQUIRE(Commit(*create).state == CommitState::COMMITTED);
	for (idx_t batch = 0; batch <= (late_page ? 1 : 0); ++batch) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		const idx_t count = late_delta ? 4097 : 1;
		DataChunk data;
		data.Initialize(manager.GetBufferAllocator(), types, count);
		const string original(late_delta ? 1 : batch == ordinal ? 100000 : 4, 'a');
		for (idx_t column = 0; column < types.size(); ++column) {
			if (types[column] == LogicalType::BIGINT) {
				auto writer = FlatVector::Writer<int64_t>(data.data[column], count);
				for (idx_t row = 0; row < count; ++row) {
					writer.WriteValue(int64_t(batch + row + 1));
				}
			} else {
				auto writer = FlatVector::Writer<string_t>(data.data[column], count);
				for (idx_t row = 0; row < count; ++row) {
					writer.WriteValue(string_t(original));
				}
			}
		}
		insert->Stage(table, 1, MutationKind::INSERT, data, columns);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	FlushBase(domain, table);
	auto old = domain.CaptureSnapshot();
	const auto source = old->BaseFiles(table, 1).at(0);
	const auto target = *old->Lookup(table, 1, EncodePrimaryKey(int64_t(ordinal + 1)));
	const string changed(late_delta ? 512 * 1024 : 100000, 'b');
	if (late_delta) {
		REQUIRE(old->RowGroup(table, 1).page_set_count == 1);
		REQUIRE(old->RowGroup(table, 1).pages[0].row_count == 4097);
	}
	{
		auto update = domain.Begin();
		update->BeginStatement();
		DataChunk value;
		value.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR});
		FlatVector::Writer<string_t>(value.data[0], 1).WriteValue(string_t(changed));
		update->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
		update->FinishStatement();
		REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	}
	const auto baseline_files = domain.ManagedBaseFileCount(table, 1);
	REQUIRE(baseline_files == 1);
	const auto writes = domain.Metrics().write_attempts;
	for (idx_t attempt = 0; attempt < 4; ++attempt) {
		auto work = domain.Begin();
		work->BeginStatement();
		CompactionOptions limits;
		limits.max_workspace_bytes = 64ULL << 20;
		REQUIRE_THROWS_MATCHES(
		    work->StageCompaction(table, 1, 1, limits), std::exception,
		    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("Complete fold RG page exceeds workspace")));
		work->Rollback();
		REQUIRE(domain.ManagedBaseFileCount(table, 1) == baseline_files);
		REQUIRE(domain.Metrics().write_attempts == writes);
		REQUIRE(domain.CaptureSnapshot()->BaseFiles(table, 1).at(0) == source);
		REQUIRE(domain.CaptureSnapshot()
		            ->Read(table, 1, 1, ordinal, 1, VALUE_ONLY)
		            .data.GetValue(0, 0)
		            .GetValue<string>() == changed);
	}
	REQUIRE(domain.Reclaim() == 0);
	{
		auto work = domain.Begin();
		work->BeginStatement();
		REQUIRE(work->StageCompaction(table, 1, 1).column_folds == 1);
		work->FinishStatement();
		REQUIRE(Commit(*work).state == CommitState::COMMITTED);
	}
	auto current = domain.CaptureSnapshot();
	REQUIRE(current->BaseFiles(table, 1).size() == 1);
	REQUIRE(current->Lookup(table, 1, target.identity.encoded_primary_key)->location == target.location);
	const auto data = current->Read(table, 1, 1, ordinal, 1, columns);
	REQUIRE(data.data.GetValue(1, 0).GetValue<string>() == changed);
	if (late_delta) {
		REQUIRE(data.data.GetValue(types.size() - 1, 0).GetValue<int64_t>() == int64_t(ordinal + 1));
	} else {
		REQUIRE(data.data.GetValue(types.size() - 1, 0).GetValue<string>() == string(100000, 'a'));
	}
	REQUIRE(data.metrics.delta_records == 0);
	REQUIRE(old->Read(table, 1, 1, ordinal, 1, VALUE_ONLY).data.GetValue(0, 0).GetValue<string>() ==
	        string(late_delta ? 1 : 100000, 'a'));
}

TEST_CASE("Native database identity distinguishes equal catalog namespaces and survives reopening",
          "[rocks_planning_source_identity]") {
	using namespace domain_detail;
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &fs = FileSystem::GetFileSystem(*host.instance);
	const auto first_path = TestCreatePath("planning-source-first");
	const auto second_path = TestCreatePath("planning-source-second");
	std::string persistent, session;
	uint64_t sequence;
	{
		auto first = make_shared_ptr<DomainCore>(fs, manager, first_path, 1, StorageOptions {}, NativeDeltaOptions {});
		auto second =
		    make_shared_ptr<DomainCore>(fs, manager, second_path, 1, StorageOptions {}, NativeDeltaOptions {});
		REQUIRE(first->GetRequired({}, Key(KeyDomain::CATALOG, 1)) ==
		        second->GetRequired({}, Key(KeyDomain::CATALOG, 1)));
		REQUIRE(first->db->GetDbIdentity(persistent).ok());
		REQUIRE(first->db->GetDbSessionId(session).ok());
		REQUIRE_FALSE(persistent.empty());
		REQUIRE_FALSE(session.empty());
		std::string other_identity, other_session;
		REQUIRE(second->db->GetDbIdentity(other_identity).ok());
		REQUIRE(second->db->GetDbSessionId(other_session).ok());
		REQUIRE(other_identity != persistent);
		REQUIRE(other_session != session);
		const auto before = first->db->GetLatestSequenceNumber();
		rocksdb::WriteBatch batch;
		Check(batch.Put(TaggedKey(KeyDomain::CATALOG, 1, 'X', 1), "identity-probe"));
		Check(first->Write(batch));
		sequence = first->db->GetLatestSequenceNumber();
		REQUIRE(sequence == before + 1);
		std::string after;
		REQUIRE(first->db->GetDbIdentity(after).ok());
		REQUIRE(after == persistent);
	}
	auto reopened = make_shared_ptr<DomainCore>(fs, manager, first_path, 1, StorageOptions {}, NativeDeltaOptions {});
	std::string reopened_identity, reopened_session;
	REQUIRE(reopened->db->GetDbIdentity(reopened_identity).ok());
	REQUIRE(reopened->db->GetDbSessionId(reopened_session).ok());
	REQUIRE(reopened_identity == persistent);
	REQUIRE(reopened_session != session);
	REQUIRE(reopened->db->GetLatestSequenceNumber() == sequence);
	REQUIRE(reopened->GetRequired({}, TaggedKey(KeyDomain::CATALOG, 1, 'X', 1)) == "identity-probe");
}

TEST_CASE("Committed source identity retains the exact Native snapshot and excludes private overlays",
          "[rocks_snapshot_source_identity]") {
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &fs = FileSystem::GetFileSystem(*host.instance);
	const auto root = TestCreatePath("snapshot-source-identity");
	auto first = make_uniq<StorageDomain>(fs, manager, root, 1);
	StorageDomain other(fs, manager, TestCreatePath("snapshot-source-other"), 1);
	const auto table = Seed(*first);
	REQUIRE(Seed(other) == table);
	auto old = first->CaptureSnapshot();
	const auto before = old->GetSourceIdentity();
	REQUIRE(before);
	REQUIRE(before->descriptor == old->Descriptor());
	REQUIRE(before->native_sequence > 0);
	REQUIRE_FALSE(before->database_id.empty());
	const auto foreign = other.CaptureSnapshot()->GetSourceIdentity();
	REQUIRE(foreign);
	REQUIRE(foreign->descriptor == before->descriptor);
	REQUIRE(foreign->database_id != before->database_id);
	{
		auto write = first->Begin();
		StorageSnapshot read_only(*write);
		REQUIRE(read_only.GetSourceIdentity() == before);
		write->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{1, 10}});
		write->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		write->FinishStatement();
		StorageSnapshot private_view(*write);
		REQUIRE_FALSE(private_view.GetSourceIdentity());
		REQUIRE(first->CaptureSnapshot()->GetSourceIdentity() == before);
		REQUIRE(Commit(*write).state == CommitState::COMMITTED);
		REQUIRE_FALSE(private_view.GetSourceIdentity());
	}
	const auto after = first->CaptureSnapshot()->GetSourceIdentity();
	REQUIRE(after);
	REQUIRE(after->database_id == before->database_id);
	REQUIRE(after->native_sequence > before->native_sequence);
	REQUIRE(after->descriptor.commit_version > before->descriptor.commit_version);
	REQUIRE(old->GetSourceIdentity() == before);
	old.reset();
	first.reset();
	StorageDomain reopened(fs, manager, root, 1);
	REQUIRE(reopened.CaptureSnapshot()->GetSourceIdentity() == after);
}

TEST_CASE("Original runtime bitmap merge limits persist per tablet and select materialization",
          "[rocks_bitmap_runtime_limits]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("runtime-bitmap-limits");
	TableId table, other;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain, true);
		other = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{1, 10}, {2, 20}, {3, 30}});
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		auto old = domain.CaptureSnapshot();
		const auto original = old->TabletHead(table, 1);
		{
			auto change = domain.Begin();
			change->BeginStatement();
			change->SetBitmapMergeLimits(table, 1, 7, 1000);
			change->FinishStatement();
			StorageSnapshot private_view(*change);
			REQUIRE(private_view.TabletHead(table, 1).bitmap_merge_max_operands == 7);
			REQUIRE(private_view.TabletHead(table, 1).publication_revision == original.publication_revision + 1);
			REQUIRE(domain.CaptureSnapshot()->TabletHead(table, 1).bitmap_merge_max_operands == 32);
			change->Rollback();
			REQUIRE(private_view.TabletHead(table, 1).bitmap_merge_max_operands == 7);
		}
		auto remove = domain.Begin();
		const auto target = *remove->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
		remove->BeginStatement();
		DataChunk empty;
		remove->Stage(table, 1, MutationKind::DELETE, empty, {}, {&target, 1});
		remove->FinishStatement();
		REQUIRE(Commit(*remove).state == CommitState::COMMITTED);
		auto change = domain.Begin();
		const auto second = *change->Lookup(table, 1, EncodePrimaryKey(int64_t(2)));
		change->BeginStatement();
		change->SetBitmapMergeLimits(table, 1, 0, 0);
		change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&second, 1});
		change->FinishStatement();
		REQUIRE(domain.CaptureSnapshot()->TabletHead(table, 1).bitmap_merge_max_operands == 32);
		REQUIRE(Commit(*change).state == CommitState::COMMITTED);
		auto current = domain.CaptureSnapshot();
		REQUIRE(current->TabletHead(table, 1).bitmap_merge_max_operands == 0);
		REQUIRE(current->TabletHead(table, 1).bitmap_merge_max_bytes == 0);
		REQUIRE(current->TabletHead(table, 2).bitmap_merge_max_operands == 32);
		REQUIRE(current->TabletHead(other, 1).bitmap_merge_max_operands == 32);
		REQUIRE(current->Read(table, 1, 1, 0, 3, BOTH).data.size() == 1);
		REQUIRE(old->Read(table, 1, 1, 0, 3, BOTH).data.size() == 3);
		REQUIRE(old->TabletHead(table, 1).bitmap_merge_max_operands == 32);
		REQUIRE(old->TabletHead(table, 1).publication_revision == original.publication_revision);
	}
	{
		using namespace domain_detail;
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		const auto bytes = core->GetRequired({}, BitmapKey(1, table, 1, 1, true));
		const auto debt = migration::codec::DecodeMergeDebt(bytes, 1);
		REQUIRE(debt.ok());
		REQUIRE(debt.value().operands == 0);
		REQUIRE(debt.value().chain_inputs == 1);
	}
	{
		StorageOptions options;
		options.bitmap_merge_max_operands = 99;
		options.bitmap_merge_max_bytes = 99999;
		StorageDomain domain(fs, manager, root, 1, options);
		REQUIRE(domain.CaptureSnapshot()->TabletHead(table, 1).bitmap_merge_max_operands == 0);
		auto change = domain.Begin();
		change->BeginStatement();
		change->SetBitmapMergeLimits(table, 1, 17, 1ULL << 20);
		change->FinishStatement();
		REQUIRE(Commit(*change).state == CommitState::COMMITTED);
		REQUIRE(domain.CaptureSnapshot()->TabletHead(table, 1).bitmap_merge_max_operands == 17);
		REQUIRE(domain.CaptureSnapshot()->TabletHead(table, 1).bitmap_merge_max_bytes == 1ULL << 20);
	}
	{
		StorageOptions read_only;
		read_only.read_only = true;
		StorageDomain domain(fs, manager, root, 1, read_only);
		auto change = domain.Begin();
		REQUIRE_THROWS(change->BeginStatement());
		REQUIRE_THROWS(change->SetBitmapMergeLimits(table, 1, 0, 0));
		change->Rollback();
		REQUIRE(domain.CaptureSnapshot()->TabletHead(table, 1).bitmap_merge_max_operands == 17);
	}
}

TEST_CASE("Runtime bitmap limit changes use original transaction conflicts and statement rollback",
          "[rocks_bitmap_runtime_guards]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("bitmap-limit-guards"), 1);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk input;
	Rows(input, manager.GetBufferAllocator(), {{1, 10}});
	insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	{
		auto invalid = domain.Begin();
		invalid->BeginStatement();
		REQUIRE_THROWS(invalid->SetBitmapMergeLimits(table, 99, 0, 0));
		REQUIRE_THROWS(invalid->FinishStatement());
		invalid->Rollback();
	}
	{
		auto change = domain.Begin();
		change->BeginStatement();
		change->SetBitmapMergeLimits(table, 1, 0, 0);
		change->AbortStatement();
		change->BeginStatement();
		change->FinishStatement();
		REQUIRE(domain.CaptureSnapshot()->TabletHead(table, 1).bitmap_merge_max_operands == 32);
		change->FinishRead();
	}
	for (const bool setter_wins : {false, true}) {
		auto change = domain.Begin();
		change->BeginStatement();
		change->SetBitmapMergeLimits(table, 1, 0, 0);
		change->FinishStatement();
		auto setting = change->PrepareCommit();
		auto update = domain.Begin();
		const auto target = *update->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
		update->BeginStatement();
		DataChunk value;
		value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
		FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(setter_wins ? 30 : 20);
		update->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
		update->FinishStatement();
		auto writing = update->PrepareCommit();
		if (setter_wins) {
			REQUIRE(change->Commit(*setting).state == CommitState::COMMITTED);
			REQUIRE(update->Commit(*writing).state == CommitState::REJECTED);
			update->Rollback();
		} else {
			REQUIRE(update->Commit(*writing).state == CommitState::COMMITTED);
			REQUIRE(change->Commit(*setting).state == CommitState::REJECTED);
			change->Rollback();
		}
		REQUIRE(domain.CaptureSnapshot()->Read(table, 1, 1, 0, 1, VALUE_ONLY).data.GetValue(0, 0).GetValue<int64_t>() ==
		        20);
		REQUIRE(domain.CaptureSnapshot()->TabletHead(table, 1).bitmap_merge_max_operands == (setter_wins ? 0 : 32));
	}
}

TEST_CASE("Prepared full page reads consume single-use Base values without a second payload copy",
          "[rocks_base_preflight_output]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.base.page_rows = 64;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("base-preflight-output"), 1,
	                     options);
	const auto table = Seed(domain);
	{
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::BIGINT}, 4096);
		{
			auto keys = FlatVector::Writer<int64_t>(input.data[0], 4096);
			auto values = FlatVector::Writer<int64_t>(input.data[1], 4096);
			for (idx_t row = 0; row < 4096; ++row) {
				keys.WriteValue(int64_t(row + 1));
				if (row % 17 == 0) {
					values.WriteNull();
				} else {
					values.WriteValue(int64_t(row * 10));
				}
			}
		}
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	FlushBase(domain, table);
	auto snapshot = domain.CaptureSnapshot();
	const auto group = snapshot->RowGroup(table, 1, 1);
	const auto first = std::find_if(group.pages.begin(), group.pages.end(),
	                                [](const StoragePageEntry &page) { return page.column_id == 0; });
	REQUIRE(first != group.pages.end());
	ScanReadPlan plan;
	plan.output_columns = {1, 2};
	plan.batch_rows = 127;
	plan.collect_metrics = true;
	ColumnScanRange range {0, 1, first->page_ordinal, first->page_ordinal + 1};
	auto cursor = snapshot->OpenColumnScan(table, 1, plan, {}, range);
	REQUIRE(cursor->PrepareFullPageTask().reserved);
	idx_t seen = 0;
	while (auto batch = cursor->Next()) {
		for (idx_t row = 0; row < batch->data.size(); ++row, ++seen) {
			REQUIRE(batch->data.GetValue(0, row).GetValue<int64_t>() == int64_t(seen + 1));
			if (seen % 17 == 0) {
				REQUIRE(batch->data.GetValue(1, row).IsNull());
			} else {
				REQUIRE(batch->data.GetValue(1, row).GetValue<int64_t>() == int64_t(seen * 10));
			}
		}
	}
	REQUIRE(seen == first->row_count);
	const auto &work = *cursor->metrics();
	REQUIRE(work.base_page_cells_copied == 0);
	REQUIRE(work.base_page_cells_decoded_direct + work.base_page_cells_reused == seen * 2);
}
