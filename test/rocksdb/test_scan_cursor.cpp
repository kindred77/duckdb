#include "storage_test_helpers.hpp"
#include "test_exception_matcher.hpp"
#include "../../extension/rocksdb/storage/storage_domain_internal.hpp"
#include "../../extension/rocksdb/storage/storage_common/workspace_reservation_builder.h"
#include "rocksdb/perf_context.h"
#include "rocksdb/perf_level.h"
#include "duckdb/main/config.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include <future>
#include <chrono>

using namespace duckdb;
using namespace duckdb::rocks_storage;
using namespace duckdb::rocks_storage::test_support;

TEST_CASE("Pending Base discovery enumerates logical groups across committed page sets", "[rocks_pending_discovery]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 2;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("pending-discovery"), 1,
	                     options);
	vector<TableId> tables {Seed(domain, true), Seed(domain, true)};
	for (auto table : tables) {
		for (TabletId tablet : {TabletId(1), TabletId(2)}) {
			for (int64_t row = 0; row < 3; ++row) {
				auto insert = domain.Begin();
				insert->BeginStatement();
				DataChunk input;
				Rows(input, manager.GetBufferAllocator(), {{int64_t(tablet * 10) + row, row}});
				insert->Stage(table, tablet, MutationKind::INSERT, input, BOTH);
				insert->FinishStatement();
				REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
			}
		}
	}
	auto view = domain.CaptureSnapshot();
	auto cursor = view->OpenPendingBaseScan();
	view.reset();
	FlushBase(domain, tables[0], 1, 1);
	using Coordinate = std::tuple<TableId, TabletId, RowGroupId>;
	vector<Coordinate> old_groups;
	while (auto item = cursor->Next()) {
		old_groups.emplace_back(item->table_id, item->tablet_id, item->row_group_id);
	}
	REQUIRE(old_groups.size() == 8);
	REQUIRE(std::is_sorted(old_groups.begin(), old_groups.end()));
	REQUIRE(std::adjacent_find(old_groups.begin(), old_groups.end()) == old_groups.end());
	REQUIRE_FALSE(cursor->Next());
	for (idx_t index = 0; index < old_groups.size(); ++index) {
		const auto &[table, tablet, group] = old_groups[index];
		auto resumed = domain.CaptureSnapshot()->OpenPendingBaseScanAfter({table, tablet, group});
		for (idx_t next = index + 1; next < old_groups.size(); ++next) {
			const auto candidate = resumed->Next();
			REQUIRE(candidate);
			REQUIRE(Coordinate {candidate->table_id, candidate->tablet_id, candidate->row_group_id} ==
			        old_groups[next]);
		}
		REQUIRE_FALSE(resumed->Next());
	}
	REQUIRE_THROWS(domain.CaptureSnapshot()->OpenPendingBaseScanAfter({tables[0], 1, 0}));
	REQUIRE_THROWS(domain.CaptureSnapshot()->OpenPendingBaseScanAfter({0, 1, 1}));
	auto fresh = domain.CaptureSnapshot()->OpenPendingBaseScan();
	{
		auto drop = domain.Begin();
		drop->BeginStatement();
		drop->DropTable(tables[1]);
		drop->FinishStatement();
		REQUIRE(Commit(*drop).state == CommitState::COMMITTED);
	}
	vector<Coordinate> current;
	while (auto item = fresh->Next()) {
		current.emplace_back(item->table_id, item->tablet_id, item->row_group_id);
	}
	REQUIRE(current.size() == 7);
	REQUIRE(std::find(current.begin(), current.end(), Coordinate {tables[0], 1, 1}) == current.end());
	auto after_drop = domain.CaptureSnapshot()->OpenPendingBaseScan();
	idx_t remaining = 0;
	while (auto item = after_drop->Next()) {
		REQUIRE(item->table_id == tables[0]);
		++remaining;
	}
	REQUIRE(remaining == 3);
	for (TabletId tablet : {TabletId(1), TabletId(2)}) {
		FlushBase(domain, tables[0], tablet);
	}
	REQUIRE_FALSE(domain.CaptureSnapshot()->OpenPendingBaseScan()->Next());
}

TEST_CASE("Pending Base discovery retains bounded leases and releases on EOF or cancellation",
          "[rocks_pending_discovery_owner]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("pending-discovery-owner"),
	                     1);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk input;
	Rows(input, manager.GetBufferAllocator(), {{1, 10}});
	insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	insert->FinishStatement();
	{
		StorageSnapshot private_view(*insert);
		REQUIRE_THROWS(private_view.OpenPendingBaseScan());
	}
	REQUIRE_FALSE(domain.CaptureSnapshot()->OpenPendingBaseScan()->Next());
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto view = domain.CaptureSnapshot();
	REQUIRE_THROWS(view->OpenPendingBaseScan({0}));
	REQUIRE_THROWS(view->OpenPendingBaseScan({65535}));
	std::stop_source stopped;
	stopped.request_stop();
	REQUIRE_THROWS_MATCHES(view->OpenPendingBaseScan({65536, stopped.get_token()}), std::exception,
	                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("cancelled")));
	{
		auto cursor = view->OpenPendingBaseScan({65536});
		const auto charged = manager.GetUsedMemory();
		auto item = cursor->Next();
		REQUIRE(item);
		REQUIRE(item->row_group_id == 1);
		REQUIRE(charged - manager.GetUsedMemory() >= 65536);
		REQUIRE_FALSE(cursor->Next());
	}
	std::stop_source stop;
	auto cursor = view->OpenPendingBaseScan({65536, stop.get_token()});
	const auto charged = manager.GetUsedMemory();
	stop.request_stop();
	REQUIRE_THROWS_MATCHES(cursor->Next(), std::exception,
	                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("cancelled")));
	REQUIRE(charged - manager.GetUsedMemory() >= 65536);
	REQUIRE_THROWS_MATCHES(cursor->Next(), std::exception,
	                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("cancelled")));
}

TEST_CASE("Pending Base discovery validates keys without decoding candidate payloads",
          "[rocks_pending_discovery_keys]") {
	using namespace duckdb::rocks_storage::domain_detail;
	uint32_t mode = 0;
	SECTION("payload corruption remains for source validation") {
	}
	SECTION("truncated key") {
		mode = 1;
	}
	SECTION("zero group") {
		mode = 2;
	}
	SECTION("zero source object") {
		mode = 3;
	}
	SECTION("zero column") {
		mode = 4;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("pending-discovery-keys-" + std::to_string(mode));
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{1, 10}});
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	{
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		const auto sources = DecodeManifest(core->GetRequired({}, ManifestKey(1, table, 1, 1)));
		REQUIRE(sources.size() == 1);
		REQUIRE(sources[0].pending);
		auto key = PendingBaseKey(1, table, 1, 1, sources[0].Object(), 1);
		if (mode) {
			key = Key(KeyDomain::PENDING_BASE, 1, table, 1);
			UInt(key, mode == 2 ? 0 : 1);
			UInt(key, mode == 3 ? 0 : sources[0].Object());
			UInt(key, mode == 4 ? 0 : 1, 4);
			if (mode == 1) {
				key.resize(key.size() - 1);
			}
		}
		Check(core->db->Put(migration::ForegroundWriteOptions(true), key, "invalid-column-page"));
		Check(core->db->Put(migration::ForegroundWriteOptions(true), PendingBaseKey(2, table, 1, 1, 1, 1), "foreign"));
	}
	StorageDomain domain(fs, manager, root, 1);
	auto cursor = domain.CaptureSnapshot()->OpenPendingBaseScan();
	if (mode) {
		REQUIRE_THROWS(cursor->Next());
		REQUIRE_THROWS(cursor->Next());
	} else {
		auto item = cursor->Next();
		REQUIRE(item);
		REQUIRE(item->table_id == table);
		REQUIRE_FALSE(cursor->Next());
		REQUIRE_THROWS(domain.CaptureSnapshot()->Read(table, 1, 1, 0, 1, BOTH));
		auto flush = domain.Begin();
		flush->BeginStatement();
		REQUIRE_THROWS(flush->StageBaseFlush(table, 1, 1));
		flush->Rollback();
		REQUIRE(domain.CaptureSnapshot()->BaseFiles(table, 1, 1).empty());
	}
}

TEST_CASE("Pending Base discovery streams with a small metadata quota after the domain handle closes",
          "[rocks_pending_discovery_lifetime]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("pending-discovery-lifetime");
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		const auto table = Seed(domain);
		for (int64_t row = 0; row < 32; ++row) {
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk input;
			Rows(input, manager.GetBufferAllocator(), {{row, row}});
			insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
	}
	options.max_metadata_bytes = 1024;
	auto domain = make_uniq<StorageDomain>(fs, manager, root, 1, options);
	auto cursor = domain->CaptureSnapshot()->OpenPendingBaseScan({65536});
	domain.reset();
	const auto charged = manager.GetUsedMemory();
	idx_t groups = 0;
	while (auto item = cursor->Next()) {
		REQUIRE(item->row_group_id == ++groups);
	}
	REQUIRE(groups == 32);
	REQUIRE(charged - manager.GetUsedMemory() >= 65536);
	REQUIRE_FALSE(cursor->Next());
}

TEST_CASE("Original column cursor shares full and staged traversal across groups and deletes", "[rocks_scan_cursor]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 3;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("original-column-cursor"), 1,
	                     options);
	const auto table = Seed(domain);
	for (int64_t first : {1, 4}) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk rows;
		Rows(rows, manager.GetBufferAllocator(),
		     {{first, first * 10}, {first + 1, (first + 1) * 10}, {first + 2, (first + 2) * 10}});
		insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	auto change = domain.Begin();
	const auto second = *change->Lookup(table, 1, EncodePrimaryKey(int64_t(2)));
	const auto third = *change->Lookup(table, 1, EncodePrimaryKey(int64_t(3)));
	change->BeginStatement();
	DataChunk empty, updated;
	updated.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
	FlatVector::Writer<int64_t>(updated.data[0], 1).WriteNull();
	change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&second, 1});
	change->Stage(table, 1, MutationKind::UPDATE, updated, VALUE_ONLY, {&third, 1});
	change->FinishStatement();
	REQUIRE(Commit(*change).state == CommitState::COMMITTED);
	auto view = domain.CaptureSnapshot();

	auto full = view->OpenColumnScan(table, 1);
	vector<int64_t> seen;
	while (auto batch = full->Next()) {
		for (idx_t row = 0; row < batch->data.size(); ++row) {
			seen.push_back(batch->data.GetValue(0, row).GetValue<int64_t>());
		}
	}
	REQUIRE(seen == vector<int64_t>({1, 3, 4, 5, 6}));
	REQUIRE_FALSE(full->Next());
	{
		ScanReadPlan packed;
		packed.output_columns = {1};
		packed.early_columns = {1};
		packed.batch_rows = 2;
		auto cursor = view->OpenColumnScan(table, 1, packed);
		auto first = cursor->NextCandidates();
		REQUIRE(first);
		REQUIRE(first->early.data.size() == 2);
		REQUIRE(first->early.data.GetValue(0, 0).GetValue<int64_t>() == 1);
		REQUIRE(first->early.data.GetValue(0, 1).GetValue<int64_t>() == 3);
		REQUIRE(vector<uint32_t>(first->row_ordinals.begin(), first->row_ordinals.end()) == vector<uint32_t>({0, 2}));
		cursor->ReadSelected(first->token, {});
		auto second = cursor->NextCandidates();
		REQUIRE(second);
		REQUIRE(second->token.group_id != first->token.group_id);
		REQUIRE(second->early.data.size() == 2);
		REQUIRE(second->early.data.GetValue(0, 0).GetValue<int64_t>() == 4);
		REQUIRE(second->early.data.GetValue(0, 1).GetValue<int64_t>() == 5);
	}
	ScanReadPlan plan;
	plan.output_columns = {2, 1};
	plan.early_columns = {1};
	plan.batch_rows = 1;
	auto cursor = view->OpenColumnScan(table, 1, plan);
	REQUIRE(cursor->projection() == vector<uint32_t>({2}));
	auto first = cursor->NextCandidates();
	REQUIRE(first);
	REQUIRE(first->early.data.size() == 1);
	REQUIRE(vector<uint32_t>(first->row_ordinals.begin(), first->row_ordinals.end()) == vector<uint32_t>({0}));
	REQUIRE(first->early.data.GetValue(0, 0).GetValue<int64_t>() == 1);
	auto empty_selection = cursor->ReadSelected(first->token, {});
	REQUIRE(empty_selection.data.size() == 0);
	auto third_candidate = [&]() {
		const auto previous = rocksdb::GetPerfLevel();
		struct Restore {
			rocksdb::PerfLevel level;
			~Restore() {
				rocksdb::SetPerfLevel(level);
			}
		} restore {previous};
		rocksdb::SetPerfLevel(rocksdb::kEnableCount);
		rocksdb::get_perf_context()->Reset();
		auto result = cursor->NextCandidates();
		REQUIRE(rocksdb::get_perf_context()->get_read_bytes == 0);
		return result;
	}();
	REQUIRE(third_candidate);
	const std::array<uint32_t, 1> two {2}, one {1};
	auto third_result = cursor->ReadSelected(third_candidate->token, two);
	REQUIRE(third_result.data.GetValue(0, 0).IsNull());
	REQUIRE(third_result.data.GetValue(1, 0).GetValue<int64_t>() == 3);
	auto next_group = cursor->NextCandidates();
	REQUIRE(next_group);
	REQUIRE(next_group->token.group_id != third_candidate->token.group_id);
	REQUIRE(next_group->early.data.size() == 1);
	REQUIRE(next_group->early.data.GetValue(0, 0).GetValue<int64_t>() == 4);
	cursor->ReadSelected(next_group->token, {});
	auto fifth = cursor->NextCandidates();
	REQUIRE(fifth);
	auto fifth_result = cursor->ReadSelected(fifth->token, one);
	REQUIRE(fifth_result.data.GetValue(0, 0).GetValue<int64_t>() == 50);
	REQUIRE(fifth_result.data.GetValue(1, 0).GetValue<int64_t>() == 5);
	auto last = cursor->NextCandidates();
	REQUIRE(last);
	auto sixth_result = cursor->ReadSelected(last->token, two);
	REQUIRE(sixth_result.data.GetValue(1, 0).GetValue<int64_t>() == 6);
	REQUIRE_FALSE(cursor->NextCandidates());
	cursor.reset();
	REQUIRE(first->row_ordinals[0] == 0);
	REQUIRE(first->early.data.GetValue(0, 0).GetValue<int64_t>() == 1);
	REQUIRE(third_result.data.GetValue(0, 0).IsNull());
	for (const auto &invalid : vector<vector<uint32_t>> {{0, 0}, {2, 0}, {1}, {3}}) {
		auto request = plan;
		request.batch_rows = 3;
		auto bad = view->OpenColumnScan(table, 1, request);
		auto candidate = bad->NextCandidates();
		REQUIRE(candidate);
		REQUIRE_THROWS(bad->ReadSelected(candidate->token, invalid));
		REQUIRE_THROWS(bad->NextCandidates());
		REQUIRE(candidate->early.data.GetValue(0, 0).GetValue<int64_t>() == 1);
	}
	auto pending = view->OpenColumnScan(table, 1, plan);
	auto candidate = pending->NextCandidates();
	REQUIRE(candidate);
	REQUIRE_THROWS(pending->NextCandidates());
	REQUIRE_THROWS(pending->ReadSelected(candidate->token, {}));
	auto ordinary = view->OpenColumnScan(table, 1, plan);
	REQUIRE(ordinary->Next());
	REQUIRE_THROWS(ordinary->NextCandidates());
	REQUIRE_THROWS(ordinary->Next());
	auto staged = view->OpenColumnScan(table, 1, plan);
	REQUIRE(staged->NextCandidates());
	REQUIRE_THROWS(staged->Next());
	auto foreign = view->OpenColumnScan(table, 1, plan);
	auto foreign_candidate = foreign->NextCandidates();
	REQUIRE(foreign_candidate);
	auto owner = view->OpenColumnScan(table, 1, plan);
	auto own_candidate = owner->NextCandidates();
	REQUIRE(own_candidate);
	REQUIRE(foreign_candidate->token != own_candidate->token);
	REQUIRE_THROWS(owner->ReadSelected(foreign_candidate->token, {}));
	REQUIRE_THROWS(owner->NextCandidates());
	auto repeated = view->OpenColumnScan(table, 1, plan);
	auto old_token = repeated->NextCandidates();
	REQUIRE(old_token);
	repeated->ReadSelected(old_token->token, {});
	REQUIRE_THROWS(repeated->ReadSelected(old_token->token, {}));
	REQUIRE_THROWS(repeated->NextCandidates());
	auto reused = plan;
	reused.output_columns = {1};
	auto reuse = view->OpenColumnScan(table, 1, reused);
	auto early = reuse->NextCandidates();
	REQUIRE(early);
	const std::array<uint32_t, 1> zero {0};
	auto gathered = reuse->ReadSelected(early->token, zero);
	REQUIRE(gathered.data.GetValue(0, 0).GetValue<int64_t>() == 1);
	REQUIRE(gathered.metrics.base_ranges == 0);
	REQUIRE(gathered.metrics.delta_ranges == 0);
	auto zero_plan = plan;
	zero_plan.early_columns.clear();
	zero_plan.output_columns.clear();
	zero_plan.project_all_when_empty = false;
	auto zero_cursor = view->OpenColumnScan(table, 1, zero_plan);
	auto zero_candidate = zero_cursor->NextCandidates();
	REQUIRE(zero_candidate);
	REQUIRE(zero_candidate->early.data.ColumnCount() == 0);
	REQUIRE(zero_candidate->early.data.size() == 1);
	auto zero_result = zero_cursor->ReadSelected(zero_candidate->token, zero);
	REQUIRE(zero_result.data.ColumnCount() == 0);
	REQUIRE(zero_result.data.size() == 1);
	std::stop_source stop;
	ReadRequestOptions limits;
	limits.stop_token = stop.get_token();
	auto cancelled = view->OpenColumnScan(table, 1, plan, limits);
	auto retained = cancelled->NextCandidates();
	REQUIRE(retained);
	stop.request_stop();
	REQUIRE_THROWS_MATCHES(cancelled->ReadSelected(retained->token, {}), std::exception,
	                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("cancelled")));
	REQUIRE_THROWS(cancelled->NextCandidates());
	REQUIRE(retained->early.data.GetValue(0, 0).GetValue<int64_t>() == 1);
	auto targets = view->OpenColumnScan(table, 1, plan, {}, true);
	auto target_candidate = targets->NextCandidates();
	REQUIRE(target_candidate);
	auto target_result = targets->ReadSelected(target_candidate->token, zero);
	REQUIRE(target_result.targets.size() == 1);
	REQUIRE(DecodeBigIntPrimaryKey(target_result.targets[0].identity.encoded_primary_key) == 1);
	REQUIRE(target_result.targets[0].location.ordinal == 0);
	auto bad_plan = plan;
	bad_plan.batch_rows = 0;
	REQUIRE_THROWS(view->OpenColumnScan(table, 1, bad_plan));
	bad_plan = plan;
	bad_plan.output_columns = {1, 1};
	REQUIRE_THROWS(view->OpenColumnScan(table, 1, bad_plan));
	bad_plan.output_columns = {99};
	REQUIRE_THROWS(view->OpenColumnScan(table, 1, bad_plan));
	limits = {};
	limits.max_workspace_bytes = 1024;
	REQUIRE_THROWS(view->OpenColumnScan(table, 1, plan, limits));

	auto compactor = domain.Begin();
	compactor->BeginStatement();
	CompactionOptions rewrite;
	rewrite.mode = CompactionMode::kRewriteRows;
	compactor->StageCompaction(table, 1, 1, rewrite);
	compactor->FinishStatement();
	auto rewritten = make_uniq<StorageSnapshot>(*compactor);
	auto retired = rewritten->OpenColumnScan(table, 1);
	compactor->Rollback();
	compactor.reset();
	rewritten.reset();
	vector<int64_t> rewritten_rows;
	while (auto batch = retired->Next()) {
		for (idx_t row = 0; row < batch->data.size(); ++row) {
			rewritten_rows.push_back(batch->data.GetValue(0, row).GetValue<int64_t>());
		}
	}
	REQUIRE(rewritten_rows == vector<int64_t>({4, 5, 6, 1, 3}));
}

TEST_CASE("Native cursor vector references retain their original request lease after source release",
          "[rocks_scan_cursor_owner]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("cursor-vector-owner"), 1);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk rows;
	Rows(rows, manager.GetBufferAllocator(), {{1, 10}});
	insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto snapshot = domain.CaptureSnapshot();
	ScanReadPlan plan;
	plan.output_columns = {2};
	plan.early_columns = {1};
	DataChunk retained;
	{
		auto cursor = snapshot->OpenColumnScan(table, 1, plan);
		auto candidate = cursor->NextCandidates();
		REQUIRE(candidate);
		retained.InitializeEmpty(candidate->early.data.GetTypes());
		retained.Reference(candidate->early.data);
	}
	REQUIRE(retained.GetValue(0, 0).GetValue<int64_t>() == 1);
	const auto held = manager.GetUsedMemory();
	retained.Destroy();
	REQUIRE(held - manager.GetUsedMemory() >= 65536);
	{
		auto cursor = snapshot->OpenColumnScan(table, 1, plan);
		auto candidate = cursor->NextCandidates();
		REQUIRE(candidate);
		const std::array<uint32_t, 1> selected {0};
		auto batch = cursor->ReadSelected(candidate->token, selected);
		retained.InitializeEmpty(batch.data.GetTypes());
		retained.Reference(batch.data);
	}
	REQUIRE(retained.GetValue(0, 0).GetValue<int64_t>() == 10);
	const auto selected_held = manager.GetUsedMemory();
	retained.Destroy();
	REQUIRE(selected_held - manager.GetUsedMemory() >= 65536);
}

TEST_CASE("Cursor target batches own complete keys across page advance cancellation and later mutation",
          "[rocks_scan_target_transfer]") {
	const bool string_primary = GENERATE(false, true);
	const bool defer_targets = GENERATE(false, true);
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 11;
	StorageDomain domain(
	    FileSystem::GetFileSystem(*db.instance), manager,
	    TestCreatePath(string(string_primary ? "cursor-string-target-transfer" : "cursor-target-transfer") +
	                   (defer_targets ? "-deferred" : "-eager")),
	    1, options);
	auto definition = Definition();
	if (string_primary) {
		definition.columns[0].type = LogicalType::VARCHAR;
	}
	auto key = [](int64_t id) {
		auto text = std::to_string(id) + string(300, 'x');
		text.push_back('\0');
		text += "tail";
		return text;
	};
	auto insert = domain.Begin();
	insert->BeginStatement();
	const auto table = insert->CreateTable(definition);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	DataChunk input;
	input.Initialize(manager.GetBufferAllocator(), {definition.columns[0].type, LogicalType::BIGINT}, 36);
	if (string_primary) {
		auto writer = FlatVector::Writer<string_t>(input.data[0], 36);
		for (int64_t id = 1; id <= 36; ++id) {
			writer.WriteValue(key(id));
		}
	} else {
		auto writer = FlatVector::Writer<int64_t>(input.data[0], 36);
		for (int64_t id = 1; id <= 36; ++id) {
			writer.WriteValue(id);
		}
	}
	{
		auto writer = FlatVector::Writer<int64_t>(input.data[1], 36);
		for (int64_t id = 1; id <= 36; ++id) {
			writer.WriteValue(id * 10);
		}
	}
	for (idx_t offset = 0; offset < 36; offset += 11) {
		auto append = domain.Begin();
		append->BeginStatement();
		DataChunk part;
		part.InitializeEmpty(input.GetTypes());
		part.Reference(input);
		part.Slice(offset, MinValue<idx_t>(11, 36 - offset));
		append->Stage(table, 1, MutationKind::INSERT, part, BOTH);
		append->FinishStatement();
		REQUIRE(Commit(*append).state == CommitState::COMMITTED);
	}
	FlushBase(domain, table);
	auto snapshot = domain.CaptureSnapshot();
	REQUIRE(snapshot->RowGroups(table, 1).size() == 4);
	ScanReadPlan plan;
	plan.output_columns = {2};
	plan.batch_rows = GENERATE(3, 11);
	plan.defer_row_targets = defer_targets;
	auto validate = [&](const StorageReadBatch &batch) {
		REQUIRE(batch.data.ColumnCount() == 1);
		REQUIRE(batch.TargetCount() == batch.data.size());
		REQUIRE(batch.targets.size() == (defer_targets ? 0 : batch.data.size()));
		REQUIRE_THROWS(batch.EncodeTarget(batch.TargetCount()));
		std::string untouched(128, 'x');
		const auto before = untouched;
		REQUIRE_THROWS(batch.EncodeTargetInto(batch.TargetCount(), std::span<char>(untouched.data(), untouched.size())));
		REQUIRE(untouched == before);
		Vector packed(LogicalType::BLOB, batch.TargetCount());
		FlatVector::ValidityMutable(packed).SetAllInvalid(batch.TargetCount());
		batch.EncodeTargetsInto(manager, packed, batch.TargetCount(), nullptr);
		Vector sparse(LogicalType::BLOB, batch.TargetCount());
		FlatVector::SetSize(sparse, batch.TargetCount());
		FlatVector::ValidityMutable(sparse).SetAllInvalid(batch.TargetCount());
		SelectionVector selected(1);
		selected.set_index(0, batch.TargetCount());
		REQUIRE_THROWS(batch.EncodeTargetsInto(manager, sparse, 1, &selected));
		selected.set_index(0, batch.TargetCount() - 1);
		batch.EncodeTargetsInto(manager, sparse, 1, &selected);
		Vector invalid(LogicalType::BIGINT, batch.TargetCount());
		REQUIRE_THROWS(batch.EncodeTargetsInto(manager, invalid, batch.TargetCount(), nullptr));
		REQUIRE_THROWS(batch.EncodeTargetsInto(manager, packed, batch.TargetCount() + 1, nullptr));
		for (idx_t row = 0; row < batch.data.size(); ++row) {
			const auto id = batch.data.GetValue(0, row).GetValue<int64_t>() / 10;
			const auto encoded = string_primary ? EncodePrimaryKey(key(id)) : EncodePrimaryKey(id);
			const auto original = snapshot->Lookup(table, 1, encoded);
			REQUIRE(original);
			const auto encoded_target = batch.EncodeTarget(row);
			REQUIRE(StringValue::Get(packed.GetValue(row)) == encoded_target);
			if (row + 1 == batch.TargetCount()) {
				REQUIRE(StringValue::Get(sparse.GetValue(row)) == encoded_target);
			} else {
				REQUIRE(sparse.GetValue(row).IsNull());
			}
			std::string direct(encoded_target.size(), '\0');
			batch.EncodeTargetInto(row, std::span<char>(direct.data(), direct.size()));
			REQUIRE(direct == encoded_target);
			REQUIRE(batch.EncodedTargetSize(row) == encoded_target.size());
			REQUIRE(DecodeRowTarget(encoded_target) == *original);
			if (!defer_targets) {
				REQUIRE(batch.targets[row] == *original);
			}
		}
	};
	auto cursor = snapshot->OpenColumnScan(table, 1, plan, {}, true);
	vector<StorageReadBatch> held;
	idx_t rows = 0;
	while (auto batch = cursor->Next()) {
		validate(*batch);
		rows += batch->data.size();
		held.push_back(std::move(*batch));
	}
	REQUIRE(rows == 36);
	cursor.reset();
	for (const auto &batch : held) {
		validate(batch);
	}
	auto filtered = plan;
	filtered.predicates = {{2, PredicateOperator::GREATER_OR_EQUAL, Value::BIGINT(70)}};
	auto selected = snapshot->OpenColumnScan(table, 1, filtered, {}, true);
	idx_t matches = 0;
	while (auto batch = selected->Next()) {
		validate(*batch);
		matches += batch->data.size();
	}
	REQUIRE(matches == 30);
	if (defer_targets) {
		REQUIRE_THROWS(snapshot->OpenColumnScan(table, 1, plan));
		auto staged = snapshot->OpenColumnScan(table, 1, plan, {}, true);
		REQUIRE_THROWS(staged->NextCandidates());
		REQUIRE_THROWS(staged->Next());
	}
	std::stop_source stop;
	ReadRequestOptions request;
	request.stop_token = stop.get_token();
	auto cancelled = snapshot->OpenColumnScan(table, 1, plan, request, true);
	auto retained = cancelled->Next();
	REQUIRE(retained);
	stop.request_stop();
	REQUIRE_THROWS(cancelled->Next());
	REQUIRE_THROWS(cancelled->Next());
	cancelled.reset();
	validate(*retained);
	const auto retained_target = DecodeRowTarget(held[0].EncodeTarget(0));
	auto update = domain.Begin();
	update->BeginStatement();
	DataChunk changed;
	changed.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT}, 1);
	{
		auto writer = FlatVector::Writer<int64_t>(changed.data[0], 1);
		writer.WriteValue(999);
	}
	update->Stage(table, 1, MutationKind::UPDATE, changed, VALUE_ONLY, {&retained_target, 1});
	update->FinishStatement();
	REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	validate(held[0]);
	REQUIRE(domain.CaptureSnapshot()
	            ->Read(table, 1, retained_target.location.row_group_id, retained_target.location.ordinal, 1, VALUE_ONLY)
	            .data.GetValue(0, 0)
	            .GetValue<int64_t>() == 999);
}

TEST_CASE("Original cursor retained outputs share a bounded request without self waiting",
          "[rocks_scan_cursor_retention]") {
	const idx_t target_mode = GENERATE(0, 1, 2);
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager,
	                     TestCreatePath("cursor-retained-budget-" + std::to_string(target_mode)), 1, options);
	const auto table = Seed(domain);
	for (int64_t id = 1; id <= 32; ++id) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk rows;
		Rows(rows, manager.GetBufferAllocator(), {{id, id * 10}});
		insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	auto view = domain.CaptureSnapshot();
	ReadRequestOptions limits;
	limits.max_workspace_bytes = 1 << 20;
	ScanReadPlan plan;
	plan.defer_row_targets = target_mode == 2;
	auto cursor = view->OpenColumnScan(table, 1, plan, limits, target_mode != 0);
	vector<StorageReadBatch> held;
	bool rejected = false;
	try {
		while (auto batch = cursor->Next()) {
			held.push_back(std::move(*batch));
		}
	} catch (const std::exception &) {
		rejected = true;
	}
	REQUIRE(rejected);
	REQUIRE_FALSE(held.empty());
	REQUIRE(held.size() < 32);
	REQUIRE_THROWS(cursor->Next());
	if (target_mode) {
		for (const auto &batch : held) {
			REQUIRE(batch.TargetCount() == batch.data.size());
			const auto original =
			    view->Lookup(table, 1, EncodePrimaryKey(batch.data.GetValue(0, 0).GetValue<int64_t>()));
			REQUIRE(original);
			REQUIRE(DecodeRowTarget(batch.EncodeTarget(0)) == *original);
		}
	}
	const auto charged = manager.GetUsedMemory();
	held.clear();
	REQUIRE(charged - manager.GetUsedMemory() >= 65536);
	auto streaming = view->OpenColumnScan(table, 1, plan, limits, target_mode != 0);
	idx_t seen = 0;
	while (auto batch = streaming->Next()) {
		REQUIRE(batch->data.GetValue(0, 0).GetValue<int64_t>() == int64_t(++seen));
		if (target_mode) {
			REQUIRE(DecodeRowTarget(batch->EncodeTarget(0)).identity.encoded_primary_key ==
			        EncodePrimaryKey(int64_t(seen)));
		}
	}
	REQUIRE(seen == 32);

	auto writer = domain.Begin();
	writer->BeginStatement();
	DataChunk appended;
	Rows(appended, manager.GetBufferAllocator(), {{33, 330}});
	writer->Stage(table, 1, MutationKind::INSERT, appended, BOTH);
	writer->FinishStatement();
	auto frozen = make_uniq<StorageSnapshot>(*writer);
	auto mixed = frozen->OpenColumnScan(table, 1, plan, {}, target_mode != 0);
	writer->Rollback();
	writer.reset();
	frozen.reset();
	seen = 0;
	while (auto batch = mixed->Next()) {
		REQUIRE(batch->data.GetValue(0, 0).GetValue<int64_t>() == int64_t(++seen));
		if (target_mode) {
			REQUIRE(DecodeRowTarget(batch->EncodeTarget(0)).identity.encoded_primary_key ==
			        EncodePrimaryKey(int64_t(seen)));
		}
	}
	REQUIRE(seen == 33);
}

TEST_CASE("Empty candidate selection consumes its token before a corrupted late Delta is read",
          "[rocks_scan_cursor_late]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("cursor-empty-late");
	TableId table;
	RowGroupId group;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk rows;
		Rows(rows, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
		insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		auto update = domain.Begin();
		const auto target = *update->Lookup(table, 1, EncodePrimaryKey(int64_t(2)));
		group = target.location.row_group_id;
		update->BeginStatement();
		DataChunk values;
		values.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
		FlatVector::Writer<int64_t>(values.data[0], 1).WriteValue(100);
		update->Stage(table, 1, MutationKind::UPDATE, values, VALUE_ONLY, {&target, 1});
		update->FinishStatement();
		REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	}
	{
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		const auto key = EncodeDeltaKey({{KeyDomain::DELTA, 1, table, 1}, group, 1, 0});
		REQUIRE(core->Get(migration::ForegroundReadOptions(), key));
		Check(core->db->Put(migration::ForegroundWriteOptions(true), key, "bad"));
	}
	StorageDomain domain(fs, manager, root, 1);
	auto view = domain.CaptureSnapshot();
	ScanReadPlan plan;
	plan.output_columns = {2};
	plan.batch_rows = 1;
	auto cursor = view->OpenColumnScan(table, 1, plan);
	auto first = cursor->NextCandidates();
	REQUIRE(first);
	REQUIRE(first->early.data.ColumnCount() == 0);
	REQUIRE(first->early.data.size() == 1);
	const auto previous = rocksdb::GetPerfLevel();
	struct Restore {
		rocksdb::PerfLevel level;
		~Restore() {
			rocksdb::SetPerfLevel(level);
		}
	} restore {previous};
	rocksdb::SetPerfLevel(rocksdb::kEnableCount);
	rocksdb::get_perf_context()->Reset();
	auto empty = cursor->ReadSelected(first->token, {});
	REQUIRE(empty.data.size() == 0);
	REQUIRE(rocksdb::get_perf_context()->get_read_bytes == 0);
	auto second = cursor->NextCandidates();
	REQUIRE(second);
	REQUIRE(second->row_ordinals[0] == 1);
	const std::array<uint32_t, 1> selected {1};
	REQUIRE_THROWS(cursor->ReadSelected(second->token, selected));
	REQUIRE_THROWS(cursor->NextCandidates());
	REQUIRE(second->early.data.size() == 1);
}

TEST_CASE("Original cursor owns a frozen private publication through later writes and rollback",
          "[rocks_scan_cursor_private]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("cursor-private-publication"),
	                     1);
	const auto table = Seed(domain);
	auto writer = domain.Begin();
	writer->BeginStatement();
	DataChunk rows;
	Rows(rows, manager.GetBufferAllocator(), {{1, 10}});
	writer->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
	writer->FinishStatement();
	auto frozen = make_uniq<StorageSnapshot>(*writer);
	ScanReadPlan plan;
	plan.output_columns = {2};
	plan.early_columns = {1};
	auto cursor = frozen->OpenColumnScan(table, 1, plan);
	const auto target = *writer->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
	writer->BeginStatement();
	DataChunk changed;
	changed.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
	FlatVector::Writer<int64_t>(changed.data[0], 1).WriteValue(99);
	writer->Stage(table, 1, MutationKind::UPDATE, changed, VALUE_ONLY, {&target, 1});
	writer->FinishStatement();
	frozen.reset();
	writer->Rollback();
	writer.reset();
	auto candidate = cursor->NextCandidates();
	REQUIRE(candidate);
	REQUIRE(candidate->early.data.GetValue(0, 0).GetValue<int64_t>() == 1);
	const std::array<uint32_t, 1> selected {0};
	auto result = cursor->ReadSelected(candidate->token, selected);
	REQUIRE(result.data.GetValue(0, 0).GetValue<int64_t>() == 10);
	REQUIRE_FALSE(cursor->NextCandidates());
	cursor.reset();
	REQUIRE(result.data.GetValue(0, 0).GetValue<int64_t>() == 10);
	auto published = domain.CaptureSnapshot()->OpenColumnScan(table, 1);
	REQUIRE_FALSE(published->Next());
}

TEST_CASE("Original scan pages decode one immutable Delta once across output batches", "[rocks_scan_page_cache]") {
	bool staged = false, late = false;
	SECTION("ordinary full page") {
	}
	SECTION("staged early page") {
		staged = true;
	}
	SECTION("staged late overlay") {
		staged = true;
		late = true;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.base.page_rows = 16;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager,
	                     TestCreatePath(late     ? "late-overlay-reuse"
	                                    : staged ? "early-page-reuse"
	                                             : "full-page-reuse"),
	                     1, options);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk rows;
	rows.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::BIGINT}, 256);
	{
		auto keys = FlatVector::Writer<int64_t>(rows.data[0], 256);
		auto values = FlatVector::Writer<int64_t>(rows.data[1], 256);
		for (int64_t id = 1; id <= 256; ++id) {
			keys.WriteValue(id);
			values.WriteValue(id * 10);
		}
	}
	insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto update = domain.Begin();
	vector<RowTarget> targets;
	for (int64_t id = 1; id <= 256; ++id) {
		targets.push_back(*update->Lookup(table, 1, EncodePrimaryKey(id)));
	}
	update->BeginStatement();
	DataChunk changed;
	changed.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT}, 256);
	{
		auto values = FlatVector::Writer<int64_t>(changed.data[0], 256);
		for (int64_t id = 1; id <= 256; ++id) {
			values.WriteValue(id * 100);
		}
	}
	update->Stage(table, 1, MutationKind::UPDATE, changed, VALUE_ONLY, targets);
	update->FinishStatement();
	REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	auto snapshot = domain.CaptureSnapshot();
	ScanReadPlan plan;
	plan.output_columns = {2};
	plan.early_columns = {late ? 1u : 2u};
	plan.batch_rows = staged ? 8 : 1;
	auto cursor = snapshot->OpenColumnScan(table, 1, plan);
	idx_t rows_seen = 0, decoded = 0, gets = 0, base_decoded = 0;
	if (staged) {
		while (auto candidate = cursor->NextCandidates()) {
			const std::array<uint32_t, 1> selected {candidate->row_ordinals[0]};
			auto batch = cursor->ReadSelected(candidate->token, selected);
			REQUIRE(batch.data.GetValue(0, 0).GetValue<int64_t>() == int64_t(selected[0] + 1) * 100);
			base_decoded += late ? batch.metrics.base_decoded_pages : candidate->early.metrics.base_decoded_pages;
			decoded += candidate->early.metrics.delta_decoded_pages + batch.metrics.delta_decoded_pages;
			gets += candidate->early.metrics.delta_ranges + batch.metrics.delta_ranges;
			if (!late) {
				REQUIRE(batch.metrics.delta_decoded_pages == 0);
				REQUIRE(batch.metrics.delta_ranges == 0);
			}
			++rows_seen;
		}
		REQUIRE(rows_seen == 32);
	} else {
		while (auto batch = cursor->Next()) {
			REQUIRE(batch->data.GetValue(0, 0).GetValue<int64_t>() == int64_t(++rows_seen) * 100);
			base_decoded += batch->metrics.base_decoded_pages;
			decoded += batch->metrics.delta_decoded_pages;
			gets += batch->metrics.delta_ranges;
		}
		REQUIRE(rows_seen == 256);
	}
	REQUIRE(decoded == 1);
	REQUIRE(gets == 1);
	REQUIRE(base_decoded == 1);
	if (late) {
		plan.collect_metrics = true;
		for (const idx_t batch_rows : {128U, 256U}) {
			plan.batch_rows = batch_rows;
			auto single = snapshot->OpenColumnScan(table, 1, plan);
			auto candidate = single->NextCandidates();
			REQUIRE(candidate);
			if (batch_rows == 128) {
				single->ReadSelected(candidate->token, {});
				candidate = single->NextCandidates();
				REQUIRE(candidate);
			}
			auto held = single->ReadSelected(candidate->token, candidate->row_ordinals);
			REQUIRE(held.data.size() == batch_rows);
			REQUIRE(held.metrics.delta_decoded_pages == 1);
			REQUIRE(single->metrics()->delta_index_build_ns == 0);
			REQUIRE_FALSE(single->NextCandidates());
			single.reset();
			REQUIRE(held.data.GetValue(0, 0).GetValue<int64_t>() == int64_t(257 - batch_rows) * 100);
			REQUIRE(held.data.GetValue(0, batch_rows - 1).GetValue<int64_t>() == 25600);
		}
	}
}

TEST_CASE("Original selected pages expose corrupted unselected Delta values", "[rocks_scan_unselected_delta]") {
	using namespace domain_detail;
	bool lookup = false;
	SECTION("staged cursor") {
	}
	SECTION("column lookup") {
		lookup = true;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath(lookup ? "lookup-unselected-delta" : "scan-unselected-delta");
	TableId table;
	RowGroupId group;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk rows;
		Rows(rows, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
		insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		auto update = domain.Begin();
		const auto target = *update->Lookup(table, 1, EncodePrimaryKey(int64_t(2)));
		group = target.location.row_group_id;
		update->BeginStatement();
		DataChunk changed;
		changed.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
		FlatVector::Writer<int64_t>(changed.data[0], 1).WriteNull();
		update->Stage(table, 1, MutationKind::UPDATE, changed, VALUE_ONLY, {&target, 1});
		update->FinishStatement();
		REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	}
	{
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		const auto key = EncodeDeltaKey({{KeyDomain::DELTA, 1, table, 1}, group, 1, 0});
		auto bytes = core->Get(migration::ForegroundReadOptions(), key);
		REQUIRE(bytes);
		bytes->back() = 1; // NULL payload must be zero even when the row is not selected.
		Check(core->db->Put(migration::ForegroundWriteOptions(true), key, *bytes));
	}
	StorageDomain domain(fs, manager, root, 1);
	auto view = domain.CaptureSnapshot();
	if (lookup) {
		Vector keys(LogicalType::BIGINT);
		FlatVector::Writer<int64_t>(keys, 1).WriteValue(1);
		REQUIRE_THROWS(view->LookupColumns(table, 1, keys));
	} else {
		ScanReadPlan plan;
		plan.output_columns = {2};
		plan.early_columns = {1};
		plan.batch_rows = 1;
		auto cursor = view->OpenColumnScan(table, 1, plan);
		auto candidate = cursor->NextCandidates();
		REQUIRE(candidate);
		REQUIRE(candidate->row_ordinals[0] == 0);
		const std::array<uint32_t, 1> selected {0};
		REQUIRE_THROWS(cursor->ReadSelected(candidate->token, selected));
		REQUIRE_THROWS(cursor->NextCandidates());
	}
}

TEST_CASE("Original late cache remains optional and evicts once to admit the next slice", "[rocks_scan_late_budget]") {
	idx_t quota = 8 * 1024 * 1024;
	string scenario;
	SECTION("retain prepared sources") {
		scenario = "retained";
	}
	SECTION("optional retention cannot fit") {
		scenario = "optional";
		quota = 4 * 1024 * 1024;
	}
	SECTION("retain then evict for a held candidate") {
		scenario = "evicted";
		quota = 4 * 1024 * 1024 + 448 * 1024;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.base.page_rows = 16;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("late-budget-" + scenario), 1,
	                     options);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk rows;
	rows.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::BIGINT}, 4096);
	{
		auto keys = FlatVector::Writer<int64_t>(rows.data[0], 4096);
		auto values = FlatVector::Writer<int64_t>(rows.data[1], 4096);
		for (int64_t id = 1; id <= 4096; ++id) {
			keys.WriteValue(id);
			values.WriteValue(id * 10);
		}
	}
	insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	ScanReadPlan plan;
	plan.output_columns = {2};
	plan.early_columns = {1};
	plan.batch_rows = 1;
	ReadRequestOptions request;
	request.max_workspace_bytes = quota;
	std::stop_source stop;
	request.stop_token = stop.get_token();
	auto cursor = domain.CaptureSnapshot()->OpenColumnScan(table, 1, plan, request);
	auto first = cursor->NextCandidates();
	REQUIRE(first);
	const std::array<uint32_t, 1> zero {0}, one {1};
	auto first_value = cursor->ReadSelected(first->token, zero);
	REQUIRE(first_value.metrics.base_decoded_pages == 1);
	REQUIRE(first_value.metrics.delta_ranges == 1);
	// Both the candidate and copied result remain live during the next admission.
	auto second = cursor->NextCandidates();
	REQUIRE(second);
	auto second_value = cursor->ReadSelected(second->token, one);
	REQUIRE(second_value.metrics.base_decoded_pages == (scenario == "retained" ? 0 : 1));
	REQUIRE(second_value.metrics.delta_ranges == (scenario == "retained" ? 0 : 1));
	stop.request_stop();
	REQUIRE_THROWS_MATCHES(cursor->NextCandidates(), std::exception,
	                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("cancelled")));
	cursor.reset();
	REQUIRE(first->early.data.GetValue(0, 0).GetValue<int64_t>() == 1);
	REQUIRE(second->early.data.GetValue(0, 0).GetValue<int64_t>() == 2);
	REQUIRE(first_value.data.GetValue(0, 0).GetValue<int64_t>() == 10);
	REQUIRE(second_value.data.GetValue(0, 0).GetValue<int64_t>() == 20);
}

TEST_CASE("Prepared late typed sources and copied results preserve a private frozen publication",
          "[rocks_scan_late_private]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.base.page_rows = 8;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("late-private-typed"), 1,
	                     options);
	auto create = domain.Begin();
	create->BeginStatement();
	const auto table = create->CreateTable({{{1, LogicalType::BIGINT, false},
	                                         {2, LogicalType::VARCHAR, true},
	                                         {3, LogicalType::DOUBLE, true},
	                                         {4, LogicalType::BOOLEAN, true}},
	                                        1,
	                                        {1}});
	create->FinishStatement();
	REQUIRE(Commit(*create).state == CommitState::COMMITTED);
	auto writer = domain.Begin();
	writer->BeginStatement();
	DataChunk input;
	input.Initialize(manager.GetBufferAllocator(),
	                 {LogicalType::BIGINT, LogicalType::VARCHAR, LogicalType::DOUBLE, LogicalType::BOOLEAN}, 64);
	{
		auto ids = FlatVector::Writer<int64_t>(input.data[0], 64);
		auto texts = FlatVector::Writer<string_t>(input.data[1], 64);
		auto numbers = FlatVector::Writer<double>(input.data[2], 64);
		auto flags = FlatVector::Writer<bool>(input.data[3], 64);
		for (int64_t id = 1; id <= 64; ++id) {
			ids.WriteValue(id);
			if (id % 5 == 0) {
				texts.WriteNull();
			} else {
				texts.WriteValue(string_t(string(128, 'a') + std::to_string(id)));
			}
			if (id % 7 == 0) {
				numbers.WriteNull();
			} else {
				numbers.WriteValue(double(id) + 0.5);
			}
			flags.WriteValue(id % 2 != 0);
		}
	}
	const std::array<uint32_t, 4> all {1, 2, 3, 4};
	writer->Stage(table, 1, MutationKind::INSERT, input, all);
	writer->FinishStatement();
	const auto target = *writer->Lookup(table, 1, EncodePrimaryKey(int64_t(2)));
	const string frozen_text = string(4096, 'p') + string("\0tail", 5);
	const std::array<uint32_t, 1> text_column {2};
	auto update = [&](const string &text) {
		writer->BeginStatement();
		DataChunk changed;
		changed.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR});
		FlatVector::Writer<string_t>(changed.data[0], 1).WriteValue(string_t(text));
		writer->Stage(table, 1, MutationKind::UPDATE, changed, text_column, {&target, 1});
		writer->FinishStatement();
	};
	update(frozen_text);
	auto frozen = make_uniq<StorageSnapshot>(*writer);
	ScanReadPlan plan;
	plan.output_columns = {2, 1, 3, 4};
	plan.early_columns = {1};
	plan.batch_rows = 1;
	auto cursor = frozen->OpenColumnScan(table, 1, plan);
	update("later");
	writer->Rollback();
	writer.reset();
	frozen.reset();
	input.Destroy();
	vector<StorageReadBatch> held;
	idx_t decoded = 0, base_decoded = 0, gets = 0;
	while (auto candidate = cursor->NextCandidates()) {
		const std::array<uint32_t, 1> selected {candidate->row_ordinals[0]};
		auto batch = cursor->ReadSelected(candidate->token, selected);
		decoded += batch.metrics.delta_decoded_pages;
		base_decoded += batch.metrics.base_decoded_pages;
		gets += batch.metrics.delta_ranges;
		held.push_back(std::move(batch));
	}
	REQUIRE(held.size() == 64);
	REQUIRE(decoded == 1);
	REQUIRE(base_decoded == 3);
	REQUIRE(gets == 3);
	cursor.reset();
	for (idx_t row = 0; row < held.size(); ++row) {
		const auto id = int64_t(row + 1);
		const auto &batch = held[row].data;
		REQUIRE(batch.GetValue(1, 0).GetValue<int64_t>() == id);
		if (id == 2) {
			REQUIRE(batch.GetValue(0, 0).GetValue<string>() == frozen_text);
		} else if (id % 5 == 0) {
			REQUIRE(batch.GetValue(0, 0).IsNull());
		} else {
			REQUIRE(batch.GetValue(0, 0).GetValue<string>() == string(128, 'a') + std::to_string(id));
		}
		if (id % 7 == 0) {
			REQUIRE(batch.GetValue(2, 0).IsNull());
		} else {
			REQUIRE(batch.GetValue(2, 0).GetValue<double>() == double(id) + 0.5);
		}
		REQUIRE(batch.GetValue(3, 0).GetValue<bool>() == (id % 2 != 0));
	}
	REQUIRE_FALSE(domain.CaptureSnapshot()->OpenColumnScan(table, 1)->Next());
}

TEST_CASE("Prepared late sources reset at original logical page boundaries within one group",
          "[rocks_scan_late_pages]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.base.page_rows = 8;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("late-two-logical-pages"), 1,
	                     options);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	for (int64_t first : {1, 17}) {
		DataChunk rows;
		rows.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::BIGINT}, 16);
		{
			auto ids = FlatVector::Writer<int64_t>(rows.data[0], 16);
			auto values = FlatVector::Writer<int64_t>(rows.data[1], 16);
			for (int64_t id = first; id < first + 16; ++id) {
				ids.WriteValue(id);
				values.WriteValue(id * 10);
			}
		}
		insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
	}
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto update = domain.Begin();
	vector<RowTarget> targets;
	for (int64_t id : {1, 17}) {
		targets.push_back(*update->Lookup(table, 1, EncodePrimaryKey(id)));
	}
	REQUIRE(targets[0].location.row_group_id == targets[1].location.row_group_id);
	update->BeginStatement();
	DataChunk changed;
	changed.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
	{
		auto values = FlatVector::Writer<int64_t>(changed.data[0], 2);
		values.WriteValue(1001);
		values.WriteValue(1017);
	}
	update->Stage(table, 1, MutationKind::UPDATE, changed, VALUE_ONLY, targets);
	update->FinishStatement();
	REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	auto view = domain.CaptureSnapshot();
	const auto groups = view->RowGroups(table, 1);
	REQUIRE(groups.size() == 1);
	REQUIRE(view->RowGroup(table, 1, groups[0]).page_set_count == 2);
	ScanReadPlan plan;
	plan.output_columns = {2, 1};
	plan.early_columns = {1};
	plan.batch_rows = 4;
	auto cursor = view->OpenColumnScan(table, 1, plan);
	idx_t batches = 0, decoded = 0, gets = 0, base_decoded = 0;
	vector<StorageReadBatch> held;
	while (auto candidate = cursor->NextCandidates()) {
		REQUIRE(candidate->token.group_id == groups[0]);
		REQUIRE(candidate->token.page_ordinal == batches / 4);
		const std::array<uint32_t, 2> selected {candidate->row_ordinals.front(), candidate->row_ordinals.back()};
		auto batch = cursor->ReadSelected(candidate->token, selected);
		decoded += batch.metrics.delta_decoded_pages;
		gets += batch.metrics.delta_ranges;
		base_decoded += batch.metrics.base_decoded_pages;
		for (idx_t row = 0; row < selected.size(); ++row) {
			const auto id = int64_t(selected[row] + 1);
			REQUIRE(batch.data.GetValue(1, row).GetValue<int64_t>() == id);
			REQUIRE(batch.data.GetValue(0, row).GetValue<int64_t>() == (id == 1 || id == 17 ? id + 1000 : id * 10));
		}
		held.push_back(std::move(batch));
		++batches;
	}
	REQUIRE(batches == 8);
	REQUIRE(decoded == 2);
	REQUIRE(gets == 2);
	REQUIRE(base_decoded == 2);
	cursor.reset();
	view.reset();
	REQUIRE(held.front().data.GetValue(0, 0).GetValue<int64_t>() == 1001);
	REQUIRE(held[4].data.GetValue(0, 0).GetValue<int64_t>() == 1017);
}

TEST_CASE("Many RG scans release completed metadata while shared old cursors and retained strings stay valid",
          "[rocks_scan_many_groups]") {
	constexpr idx_t count = 4096;
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &fs = FileSystem::GetFileSystem(*host.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	options.base.compress_pages = false;
	StorageDomain domain(fs, manager, TestCreatePath("scan-many-groups"), 1, options);
	TableId table;
	{
		auto create = domain.Begin();
		create->BeginStatement();
		table = create->CreateTable({{{1, LogicalType::BIGINT, false}, {2, LogicalType::VARCHAR, false}}, 1, {1}});
		create->FinishStatement();
		REQUIRE(Commit(*create).state == CommitState::COMMITTED);
	}
	const auto value = [](idx_t key) {
		auto text = std::to_string(key);
		text.resize(64, 'x');
		return text;
	};
	for (idx_t key = 1; key <= count; ++key) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk data;
		data.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR}, 1);
		FlatVector::Writer<int64_t>(data.data[0], 1).WriteValue(int64_t(key));
		FlatVector::Writer<string_t>(data.data[1], 1).WriteValue(string_t(value(key)));
		insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	for (RowGroupId first = 1; first <= count; first += 64) {
		vector<RowGroupId> groups;
		for (RowGroupId group = first; group < first + 64; ++group) {
			groups.push_back(group);
		}
		auto flush = domain.Begin();
		flush->BeginStatement();
		CompactionOptions limits;
		limits.max_groups = 64;
		flush->StageBaseFlush(table, 1, groups, limits);
		flush->FinishStatement();
		REQUIRE(Commit(*flush).state == CommitState::COMMITTED);
	}
	auto old = domain.CaptureSnapshot();
	ScanReadPlan plan;
	plan.batch_rows = 1;
	plan.collect_metrics = true;
	auto left = old->OpenColumnScan(table, 1, plan);
	auto right = old->OpenColumnScan(table, 1, plan);
	auto retained = left->Next();
	REQUIRE(retained);
	{
		auto change = domain.Begin();
		change->BeginStatement();
		const auto updated = old->Lookup(table, 1, EncodePrimaryKey(int64_t(1))).value();
		const auto removed = old->Lookup(table, 1, EncodePrimaryKey(int64_t(2))).value();
		DataChunk data;
		data.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR}, 1);
		FlatVector::Writer<string_t>(data.data[0], 1).WriteValue(string_t("new-value"));
		change->Stage(table, 1, MutationKind::UPDATE, data, VALUE_ONLY, {&updated, 1});
		DataChunk empty;
		change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&removed, 1});
		change->FinishStatement();
		REQUIRE(Commit(*change).state == CommitState::COMMITTED);
	}
	idx_t seen = 0;
	try {
		while (auto batch = right->Next()) {
			++seen;
			REQUIRE(batch->data.size() == 1);
			REQUIRE(batch->data.GetValue(0, 0).GetValue<int64_t>() == int64_t(seen));
			REQUIRE(batch->data.GetValue(1, 0).GetValue<string>() == value(seen));
		}
	} catch (const std::exception &error) {
		INFO("Right scan after all source flushes and concurrent mutation; completed rows=" << seen);
		FAIL(error.what());
	}
	REQUIRE(seen == count);
	REQUIRE(retained->data.GetValue(1, 0).GetValue<string>() == value(1));
	seen = 1;
	while (auto batch = left->Next()) {
		++seen;
		REQUIRE(batch->data.GetValue(0, 0).GetValue<int64_t>() == int64_t(seen));
		REQUIRE(batch->data.GetValue(1, 0).GetValue<string>() == value(seen));
	}
	REQUIRE(seen == count);
	REQUIRE(left->metrics()->returned_rows == count);
	REQUIRE(right->metrics()->returned_rows == count);
	auto fresh = domain.CaptureSnapshot()->OpenColumnScan(table, 1, plan);
	seen = 0;
	while (auto batch = fresh->Next()) {
		++seen;
		const auto key = seen == 1 ? 1 : seen + 1;
		REQUIRE(batch->data.GetValue(0, 0).GetValue<int64_t>() == int64_t(key));
		REQUIRE(batch->data.GetValue(1, 0).GetValue<string>() == (key == 1 ? string("new-value") : value(key)));
	}
	REQUIRE(seen == count - 1);
	StatsOptions stats;
	stats.max_groups = count;
	stats.collect_visible_rows = true;
	stats.collect_base_layout = true;
	const auto original_stats = old->GetStats(table, 1, stats);
	REQUIRE(original_stats.group_count == count);
	REQUIRE(original_stats.visible_row_count == count);
	REQUIRE_FALSE(original_stats.has_more);
	const auto current_stats = domain.CaptureSnapshot()->GetStats(table, 1, stats);
	REQUIRE(current_stats.group_count == count);
	REQUIRE(current_stats.visible_row_count == count - 1);
	REQUIRE_FALSE(current_stats.has_more);
}

TEST_CASE("Scanned transaction snapshots keep original retirement fences after completion close and cancellation",
          "[rocks_scan_commit_fence]") {
	uint32_t mode = 0;
	SECTION("completed scan without competing publication commits") {
	}
	SECTION("completed scan preserves retirement rejection") {
		mode = 1;
	}
	SECTION("closed scan preserves retirement rejection") {
		mode = 2;
	}
	SECTION("cancelled scan preserves retirement rejection") {
		mode = 3;
	}
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 2;
	StorageDomain domain(FileSystem::GetFileSystem(*host.instance), manager,
	                     TestCreatePath("scan-commit-fence-" + std::to_string(mode)), 1, options);
	const auto table = Seed(domain);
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
	auto writer = domain.Begin();
	StorageSnapshot original(*writer);
	const auto target = writer->Lookup(table, 1, EncodePrimaryKey(int64_t(1))).value();
	writer->BeginStatement();
	DataChunk updated;
	updated.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT}, 1);
	FlatVector::Writer<int64_t>(updated.data[0], 1).WriteValue(100);
	writer->Stage(table, 1, MutationKind::UPDATE, updated, VALUE_ONLY, {&target, 1});
	writer->FinishStatement();
	ScanReadPlan plan;
	plan.batch_rows = 1;
	std::stop_source stop;
	ReadRequestOptions limits;
	limits.stop_token = stop.get_token();
	auto scan = original.OpenColumnScan(table, 1, plan, limits);
	auto retained = scan->Next();
	REQUIRE(retained);
	REQUIRE(retained->data.GetValue(1, 0).GetValue<int64_t>() == 10);
	if (mode <= 1) {
		REQUIRE(scan->Next());
		REQUIRE_FALSE(scan->Next());
	} else if (mode == 2) {
		scan.reset();
	} else {
		stop.request_stop();
		REQUIRE_THROWS(scan->Next());
	}
	if (mode != 0) {
		auto rewrite = domain.Begin();
		rewrite->BeginStatement();
		rewrite->StageCompaction(table, 1, target.location.row_group_id,
		                         CompactionOptions {CompactionMode::kRewriteRows});
		rewrite->FinishStatement();
		REQUIRE(Commit(*rewrite).state == CommitState::COMMITTED);
		REQUIRE(domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location.row_group_id !=
		        target.location.row_group_id);
	}
	auto prepared = writer->PrepareCommit();
	const auto result = writer->Commit(*prepared);
	REQUIRE(result.state == (mode == 0 ? CommitState::COMMITTED : CommitState::REJECTED));
	if (mode != 0) {
		REQUIRE(string(prepared->RejectionReason()) == "rowgroup was retired");
		writer->Rollback();
	}
	REQUIRE(retained->data.GetValue(1, 0).GetValue<int64_t>() == 10);
	const auto current = domain.CaptureSnapshot();
	const auto position = current->Lookup(table, 1, EncodePrimaryKey(int64_t(1))).value();
	REQUIRE(current->Read(table, 1, position.location.row_group_id, position.location.ordinal, 1, BOTH)
	            .data.GetValue(1, 0)
	            .GetValue<int64_t>() == (mode == 0 ? 100 : 10));
}

TEST_CASE("Original scan ranges partition logical pages over Base Delta and bitmap views", "[rocks_scan_range]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 4;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("original-scan-range"), 1,
	                     options);
	const auto table = Seed(domain);
	for (int64_t first = 1; first <= 7; first += 2) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{first, first * 10}, {first + 1, (first + 1) * 10}});
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	auto old = domain.CaptureSnapshot();
	REQUIRE(old->RowGroups(table, 1) == vector<RowGroupId> {1, 2});
	FlushBase(domain, table);
	auto change = domain.Begin();
	const auto fourth = *change->Lookup(table, 1, EncodePrimaryKey(int64_t(4)));
	const auto fifth = *change->Lookup(table, 1, EncodePrimaryKey(int64_t(5)));
	change->BeginStatement();
	DataChunk value, empty;
	value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
	FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(444);
	change->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&fourth, 1});
	change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&fifth, 1});
	change->FinishStatement();
	REQUIRE(Commit(*change).state == CommitState::COMMITTED);
	auto current = domain.CaptureSnapshot();
	ScanReadPlan plan;
	plan.output_columns = {1, 2};
	plan.batch_rows = 1;
	plan.collect_metrics = true;
	const auto collect = [&](StorageSnapshot &view, const ColumnScanRange &range, bool previous) {
		auto cursor = view.OpenColumnScan(table, 1, plan, {}, range, true);
		vector<int64_t> ids;
		while (auto batch = cursor->Next()) {
			for (idx_t row = 0; row < batch->data.size(); ++row) {
				const auto id = batch->data.GetValue(0, row).GetValue<int64_t>();
				ids.push_back(id);
				REQUIRE(batch->data.GetValue(1, row).GetValue<int64_t>() == (!previous && id == 4 ? 444 : id * 10));
				REQUIRE(batch->targets[row].location.row_group_id == uint64_t((id - 1) / 4 + 1));
				REQUIRE(batch->targets[row].location.ordinal == uint64_t((id - 1) % 4));
			}
		}
		REQUIRE_FALSE(cursor->Next());
		return ids;
	};
	for (const bool previous : {false, true}) {
		auto &view = previous ? *old : *current;
		vector<int64_t> partitioned;
		for (uint32_t group = 1; group <= 2; ++group) {
			for (uint32_t page = 0; page < 2; ++page) {
				const auto ids = collect(view, {group - 1, group, page, page + 1}, previous);
				partitioned.insert(partitioned.end(), ids.begin(), ids.end());
			}
		}
		REQUIRE(partitioned == collect(view, {}, previous));
		REQUIRE(partitioned.size() == (previous ? 8 : 7));
		REQUIRE(collect(view, {0, 2, 1, 2}, previous) == vector<int64_t> {3, 4, 7, 8});
	}
	{
		auto cursor = current->OpenColumnScan(table, 1, plan, {}, ColumnScanRange {0, 1, 1, 2});
		const auto prepared = cursor->PrepareFullPageTask();
		REQUIRE(prepared.reserved);
		REQUIRE(prepared.required_workspace_bytes > 0);
		REQUIRE(cursor->PrepareFullPageTask().required_workspace_bytes == prepared.required_workspace_bytes);
		auto third = cursor->Next();
		auto fourth = cursor->Next();
		REQUIRE(third);
		REQUIRE(fourth);
		REQUIRE_FALSE(cursor->Next());
		REQUIRE(third->data.GetValue(0, 0).GetValue<int64_t>() == 3);
		REQUIRE(fourth->data.GetValue(1, 0).GetValue<int64_t>() == 444);
		REQUIRE(cursor->metrics()->pages_considered == 1);
	}
	{
		auto filtered = plan;
		filtered.allow_pruning = true;
		filtered.predicates.push_back({1, PredicateOperator::GREATER, Value::BIGINT(2)});
		auto cursor = current->OpenColumnScan(table, 1, filtered);
		vector<int64_t> ids;
		while (auto batch = cursor->Next()) {
			ids.push_back(batch->data.GetValue(0, 0).GetValue<int64_t>());
		}
		REQUIRE(ids == vector<int64_t> {3, 4, 6, 7, 8});
		REQUIRE(cursor->metrics()->pages_skipped == 1);
		REQUIRE(cursor->metrics()->pages_considered == 4);
	}
	{
		auto staged = plan;
		staged.output_columns = {2};
		staged.early_columns = {1};
		auto cursor = current->OpenColumnScan(table, 1, staged, {}, ColumnScanRange {1, 2, 1, 2});
		vector<int64_t> ids;
		while (auto candidate = cursor->NextCandidates()) {
			REQUIRE(candidate->token.group_id == 2);
			REQUIRE(candidate->token.page_ordinal == 1);
			const auto id = candidate->early.data.GetValue(0, 0).GetValue<int64_t>();
			auto late = cursor->ReadSelected(candidate->token, candidate->row_ordinals);
			REQUIRE(late.data.GetValue(0, 0).GetValue<int64_t>() == id * 10);
			ids.push_back(id);
		}
		REQUIRE(ids == vector<int64_t> {7, 8});
	}
	{
		auto pruned = plan;
		pruned.allow_pruning = true;
		pruned.predicates.push_back({1, PredicateOperator::GREATER, Value::BIGINT(1000)});
		auto cursor = current->OpenColumnScan(table, 1, pruned, {}, ColumnScanRange {0, 1, 0, 1});
		REQUIRE_FALSE(cursor->Next());
		REQUIRE(cursor->metrics()->groups_skipped == 1);
		REQUIRE(cursor->metrics()->pages_considered == 0);
	}
	for (const auto &range : vector<ColumnScanRange> {{1, 1, 0, 1}, {0, 2, 1, 1}, {0, 2, 10, 11}, {50, 51, 0, 1}}) {
		REQUIRE(collect(*current, range, false).empty());
	}
	REQUIRE_THROWS(current->OpenColumnScan(table, 1, plan, {}, ColumnScanRange {2, 1, 0, 1}));
	REQUIRE_THROWS(current->OpenColumnScan(table, 1, plan, {}, ColumnScanRange {0, 2, 2, 1}));
	auto invalid = plan;
	invalid.predicates.push_back({999, PredicateOperator::EQUAL, Value::BIGINT(1)});
	REQUIRE_THROWS(current->OpenColumnScan(table, 1, invalid, {}, ColumnScanRange {1, 1, 0, 1}));
	{
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{9, 90}, {10, 100}});
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		auto private_view = make_uniq<StorageSnapshot>(*insert);
		auto cursor = private_view->OpenColumnScan(table, 1, plan, {}, ColumnScanRange {2, 3, 0, 1});
		private_view.reset();
		insert->Rollback();
		vector<int64_t> ids;
		while (auto batch = cursor->Next()) {
			ids.push_back(batch->data.GetValue(0, 0).GetValue<int64_t>());
		}
		REQUIRE(ids == vector<int64_t> {9, 10});
	}
}

TEST_CASE("Original Full page task prepares without consuming rows and retains prepaid output owners",
          "[rocks_scan_task_prepare]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("original-page-task"), 1);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk input;
	Rows(input, manager.GetBufferAllocator(), {{1, 10}, {2, 20}, {3, 30}, {4, 40}});
	insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	FlushBase(domain, table);
	auto update = domain.Begin();
	const auto target = *update->Lookup(table, 1, EncodePrimaryKey(int64_t(3)));
	update->BeginStatement();
	DataChunk value;
	value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
	FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(333);
	update->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
	update->FinishStatement();
	REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	auto view = domain.CaptureSnapshot();
	ScanReadPlan plan;
	plan.output_columns = {1, 2};
	plan.batch_rows = 1;
	plan.collect_metrics = true;
	const ColumnScanRange range {0, 1, 0, 1};
	const auto check = [](const StorageReadBatch &batch, int64_t id) {
		REQUIRE(batch.data.GetValue(0, 0).GetValue<int64_t>() == id);
		REQUIRE(batch.data.GetValue(1, 0).GetValue<int64_t>() == (id == 3 ? 333 : id * 10));
	};
	const ReadRequestOptions limits {1ULL << 20};
	auto scope = view->CreateReadWorkspace(limits);
	auto cursor = view->OpenColumnScan(table, 1, plan, limits, range, false, scope);
	const auto prepared = cursor->PrepareFullPageTask();
	REQUIRE(prepared.reserved);
	REQUIRE(prepared.required_workspace_bytes > 0);
	REQUIRE(scope->workspaceMemoryBytes() == prepared.required_workspace_bytes);
	REQUIRE(cursor->metrics()->base_pages_decoded == 0);
	REQUIRE(cursor->metrics()->delta_pages_decoded == 0);
	const auto gets = cursor->metrics()->delta_gets;
	REQUIRE(gets > 0);
	REQUIRE(cursor->PrepareFullPageTask().required_workspace_bytes == prepared.required_workspace_bytes);
	vector<StorageReadBatch> retained;
	while (auto batch = cursor->Next()) {
		check(*batch, int64_t(retained.size() + 1));
		retained.push_back(std::move(*batch));
	}
	REQUIRE(retained.size() == 4);
	REQUIRE(cursor->metrics()->delta_gets == gets);
	REQUIRE(cursor->metrics()->delta_pages_decoded == 1);
	cursor.reset();
	REQUIRE(scope->workspaceMemoryBytes() == prepared.required_workspace_bytes);
	for (idx_t row = 0; row < retained.size(); ++row) {
		check(retained[row], int64_t(row + 1));
	}
	retained.clear();
	REQUIRE(scope->workspaceMemoryBytes() == 0);
	{
		auto pending = domain.Begin();
		const auto first = *pending->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
		pending->BeginStatement();
		DataChunk patch;
		patch.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
		FlatVector::Writer<int64_t>(patch.data[0], 1).WriteValue(777);
		pending->Stage(table, 1, MutationKind::UPDATE, patch, VALUE_ONLY, {&first, 1});
		pending->FinishStatement();
		auto private_view = make_uniq<StorageSnapshot>(*pending);
		auto execution = private_view->OpenColumnScan(table, 1, plan, limits, range, false, scope);
		REQUIRE(execution->PrepareFullPageTask().reserved);
		private_view.reset();
		pending->Rollback();
		int64_t row = 1;
		while (auto batch = execution->Next()) {
			REQUIRE(batch->data.GetValue(0, 0).GetValue<int64_t>() == row);
			REQUIRE(batch->data.GetValue(1, 0).GetValue<int64_t>() == (row == 1 ? 777 : row == 3 ? 333 : row * 10));
			++row;
		}
		REQUIRE(row == 5);
		execution.reset();
		REQUIRE(scope->workspaceMemoryBytes() == 0);
		REQUIRE(view->Read(table, 1, 1, 0, 1, VALUE_ONLY).data.GetValue(0, 0).GetValue<int64_t>() == 10);
	}
	{
		const ReadRequestOptions small {384ULL << 10};
		auto narrow = view->CreateReadWorkspace(small);
		auto serial = view->OpenColumnScan(table, 1, plan, small, range, false, narrow);
		const auto attempt = serial->PrepareFullPageTask();
		REQUIRE_FALSE(attempt.reserved);
		REQUIRE(attempt.required_workspace_bytes > small.max_workspace_bytes);
		int64_t id = 1;
		while (auto batch = serial->Next()) {
			check(*batch, id++);
		}
		REQUIRE(id == 5);
	}
	{
		migration::storage_common::WorkspaceMemoryReservationBuilder bound(scope, false);
		REQUIRE(bound.addBytes(700000).isOk());
		auto occupied = bound.reserve({});
		REQUIRE(occupied.isOk());
		std::optional<migration::storage_common::WorkspaceMemoryReservation> hold;
		hold.emplace(std::move(occupied).value());
		auto retry = view->OpenColumnScan(table, 1, plan, limits, range, false, scope);
		REQUIRE_FALSE(retry->PrepareFullPageTask().reserved);
		const auto observed_gets = retry->metrics()->delta_gets;
		hold.reset();
		REQUIRE(retry->PrepareFullPageTask().reserved);
		REQUIRE(retry->metrics()->delta_gets == observed_gets);
		check(*retry->Next(), 1);
	}
	REQUIRE(scope->workspaceMemoryBytes() == 0);
	{
		auto task = view->CreateScanTaskWorkspace(limits, scope, prepared.required_workspace_bytes);
		REQUIRE(scope->workspaceMemoryBytes() == prepared.required_workspace_bytes);
		auto execution = view->OpenColumnScan(table, 1, plan, limits, range, false, task);
		REQUIRE(execution->PrepareFullPageTask().reserved);
		REQUIRE(scope->workspaceMemoryBytes() == prepared.required_workspace_bytes);
		retained.push_back(std::move(*execution->Next()));
		execution.reset();
		task.reset();
		check(retained.front(), 1);
		REQUIRE(scope->workspaceMemoryBytes() == prepared.required_workspace_bytes);
		retained.clear();
	}
	REQUIRE(scope->workspaceMemoryBytes() == 0);
	{
		auto empty = view->OpenColumnScan(table, 1, plan, limits, ColumnScanRange {1, 2, 0, 1});
		const auto preparation = empty->PrepareFullPageTask();
		REQUIRE(preparation.reserved);
		REQUIRE(preparation.required_workspace_bytes == 0);
		REQUIRE_FALSE(empty->Next());
		auto pruned = plan;
		pruned.allow_pruning = true;
		pruned.predicates.push_back({1, PredicateOperator::GREATER, Value::BIGINT(999)});
		auto skipped = view->OpenColumnScan(table, 1, pruned, limits, range);
		REQUIRE(skipped->PrepareFullPageTask().required_workspace_bytes == 0);
		REQUIRE_FALSE(skipped->Next());
	}
	{
		auto whole = view->OpenColumnScan(table, 1, plan);
		REQUIRE_THROWS(whole->PrepareFullPageTask());
		auto batch = whole->Next();
		REQUIRE(batch);
		check(*batch, 1);
	}
	{
		auto started = view->OpenColumnScan(table, 1, plan, limits, range);
		REQUIRE(started->Next());
		REQUIRE_THROWS(started->PrepareFullPageTask());
		auto batch = started->Next();
		REQUIRE(batch);
		check(*batch, 2);
	}
	{
		auto staged_plan = plan;
		staged_plan.early_columns = {1};
		auto staged = view->OpenColumnScan(table, 1, staged_plan, limits, range);
		int64_t id = 1;
		while (auto candidate = staged->NextCandidates()) {
			const auto gets = staged->metrics()->delta_gets;
			const auto decoded = staged->metrics()->base_pages_decoded;
			REQUIRE_THROWS(staged->PrepareFullPageTask());
			REQUIRE(staged->metrics()->delta_gets == gets);
			REQUIRE(staged->metrics()->base_pages_decoded == decoded);
			auto selected = staged->ReadSelected(candidate->token, candidate->row_ordinals);
			REQUIRE(selected.data.size() == 1);
			check(selected, id++);
		}
		REQUIRE(id == 5);
	}
	{
		std::stop_source stop;
		auto cancelled = view->OpenColumnScan(table, 1, plan, {limits.max_workspace_bytes, stop.get_token()}, range);
		stop.request_stop();
		REQUIRE_THROWS_MATCHES(cancelled->PrepareFullPageTask(), std::exception,
		                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("cancelled")));
		REQUIRE_THROWS(cancelled->Next());
	}
	{
		std::stop_source stop;
		auto parent = view->CreateReadWorkspace({limits.max_workspace_bytes, stop.get_token()});
		auto execution = view->OpenColumnScan(table, 1, plan, limits, range, false, parent);
		REQUIRE(execution->PrepareFullPageTask().reserved);
		stop.request_stop();
		REQUIRE_THROWS_MATCHES(execution->PrepareFullPageTask(), std::exception,
		                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("cancelled")));
		execution.reset();
		REQUIRE(parent->workspaceMemoryBytes() == 0);
	}
	{
		StorageDomain other(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("foreign-page-task"), 2);
		auto foreign = other.CaptureSnapshot()->CreateReadWorkspace(limits);
		REQUIRE_THROWS(view->CreateScanTaskWorkspace(limits, foreign, 100000));
		REQUIRE_THROWS(view->OpenColumnScan(table, 1, plan, limits, range, false, foreign));
		REQUIRE(foreign->workspaceMemoryBytes() == 0);
	}
}

TEST_CASE("Prepaid page tasks retain variable values and 1024 byte SQL targets through cancellation",
          "[rocks_scan_task_strings]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("page-task-strings"), 1);
	auto insert = domain.Begin();
	insert->BeginStatement();
	const auto table =
	    insert->CreateTable({{{1, LogicalType::VARCHAR, false}, {2, LogicalType::VARCHAR, true}}, 1, {1}});
	insert->FinishStatement();
	insert->BeginStatement();
	DataChunk input;
	input.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR, LogicalType::VARCHAR});
	const string base(32768, 'b'), changed(65536, 'd');
	vector<string> keys;
	for (idx_t row = 0; row < 4; ++row) {
		keys.push_back(string(1023, 'k') + char('0' + row));
	}
	{
		auto primary = FlatVector::Writer<string_t>(input.data[0], 4);
		auto values = FlatVector::Writer<string_t>(input.data[1], 4);
		for (const auto &key : keys) {
			primary.WriteValue(string_t(key));
			values.WriteValue(string_t(base));
		}
	}
	insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	FlushBase(domain, table);
	auto update = domain.Begin();
	const auto target = *update->Lookup(table, 1, EncodePrimaryKey(std::string_view(keys[2])));
	update->BeginStatement();
	DataChunk value;
	value.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR});
	FlatVector::Writer<string_t>(value.data[0], 1).WriteValue(string_t(changed));
	update->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
	update->FinishStatement();
	REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	auto view = domain.CaptureSnapshot();
	ReadRequestOptions limits {8ULL << 20};
	std::stop_source stop;
	auto scope = view->CreateReadWorkspace({limits.max_workspace_bytes, stop.get_token()});
	ScanReadPlan plan;
	plan.output_columns = {2};
	plan.batch_rows = 1;
	plan.collect_metrics = true;
	auto cursor = view->OpenColumnScan(table, 1, plan, limits, ColumnScanRange {0, 1, 0, 1}, true, scope);
	const auto preparation = cursor->PrepareFullPageTask();
	REQUIRE(preparation.reserved);
	REQUIRE(cursor->metrics()->base_pages_decoded == 0);
	REQUIRE(cursor->metrics()->delta_pages_decoded == 0);
	vector<StorageReadBatch> retained;
	while (auto batch = cursor->Next()) {
		retained.push_back(std::move(*batch));
	}
	REQUIRE(retained.size() == 4);
	cursor.reset();
	REQUIRE(scope->workspaceMemoryBytes() == preparation.required_workspace_bytes);
	for (idx_t row = 0; row < 4; ++row) {
		REQUIRE(retained[row].data.GetValue(0, 0).GetValue<string>() == (row == 2 ? changed : base));
		REQUIRE(retained[row].targets[0].identity.encoded_primary_key == keys[row]);
	}
	retained.clear();
	REQUIRE(scope->workspaceMemoryBytes() == 0);
	REQUIRE_THROWS(view->CreateScanTaskWorkspace(limits, scope, 0));
	REQUIRE_THROWS(view->CreateScanTaskWorkspace(limits, scope, limits.max_workspace_bytes + 1));
	cursor = view->OpenColumnScan(table, 1, plan, limits, ColumnScanRange {0, 1, 0, 1}, true, scope);
	REQUIRE(cursor->PrepareFullPageTask().reserved);
	auto first = cursor->Next();
	stop.request_stop();
	REQUIRE_THROWS(cursor->Next());
	cursor.reset();
	REQUIRE(scope->workspaceMemoryBytes() > 0);
	REQUIRE(first->data.GetValue(0, 0).GetValue<string>() == base);
	first.reset();
	REQUIRE(scope->workspaceMemoryBytes() == 0);
}

namespace {
struct PreparedScanResult {
	vector<StorageReadBatch> batches;
	ScanReadMetrics metrics;
	uint64_t preflight_gets = 0;
};
class PreparedScanTask final : public Task {
public:
	PreparedScanTask(unique_ptr<ColumnScanCursor> cursor, std::shared_future<void> gate)
	    : cursor(std::move(cursor)), gate(std::move(gate)) {
	}
	TaskExecutionResult Execute(TaskExecutionMode) override {
		try {
			started.set_value();
			if (gate.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
				throw InternalException("Prepared task start gate timed out");
			}
			PreparedScanResult result;
			result.preflight_gets = cursor->metrics()->delta_gets;
			while (auto batch = cursor->Next()) {
				result.batches.push_back(std::move(*batch));
			}
			result.metrics = *cursor->metrics();
			cursor.reset();
			completed.set_value(std::move(result));
		} catch (...) {
			cursor.reset();
			completed.set_exception(std::current_exception());
		}
		return TaskExecutionResult::TASK_FINISHED;
	}
	std::promise<void> started;
	std::promise<PreparedScanResult> completed;

private:
	unique_ptr<ColumnScanCursor> cursor;
	std::shared_future<void> gate;
};
} // namespace

TEST_CASE("Native scheduled prepared pages share snapshot budget and retain completed output",
          "[rocks_scan_task_native]") {
	for (const bool pressure : {false, true}) {
		DBConfig config;
		config.SetOptionByName("threads", Value::BIGINT(4));
		DuckDB db(nullptr, &config);
		auto &manager = BufferManager::GetBufferManager(*db.instance);
		StorageOptions options;
		if (pressure) {
			options.rowgroup_max_rows = 2;
			options.max_metadata_bytes = 8192;
		}
		StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager,
		                     TestCreatePath(pressure ? "native-prepared-cache-pressure" : "native-prepared-pages"), 1,
		                     options);
		const auto table = Seed(domain);
		for (int64_t id = 1; id < 7; id += 2) {
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk data;
			Rows(data, manager.GetBufferAllocator(), {{id, id * 10}, {id + 1, (id + 1) * 10}});
			insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		FlushBase(domain, table);
		{
			auto update = domain.Begin();
			const auto target = *update->Lookup(table, 1, EncodePrimaryKey(int64_t(2)));
			update->BeginStatement();
			DataChunk data;
			data.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
			FlatVector::Writer<int64_t>(data.data[0], 1).WriteValue(222);
			update->Stage(table, 1, MutationKind::UPDATE, data, VALUE_ONLY, {&target, 1});
			update->FinishStatement();
			REQUIRE(Commit(*update).state == CommitState::COMMITTED);
		}
		auto view = domain.CaptureSnapshot();
		std::stop_source stop;
		const ReadRequestOptions limits {4ULL << 20, stop.get_token()};
		auto scope = view->CreateReadWorkspace(limits);
		StatsOptions discovery;
		discovery.collect_base_layout = true;
		discovery.max_groups = 1;
		discovery.max_workspace_bytes = limits.max_workspace_bytes;
		ScanReadPlan plan;
		plan.batch_rows = 1;
		plan.collect_metrics = true;
		std::promise<void> start;
		auto gate = start.get_future().share();
		vector<shared_ptr<PreparedScanTask>> tasks;
		uint64_t total_peak = 0;
		for (;;) {
			auto layout = view->GetStats(table, 1, discovery, scope);
			REQUIRE(layout.group_count == 1);
			REQUIRE(layout.base_layout);
			for (const auto &page : layout.base_layout->pages) {
				if (page.column_ordinal != 0) {
					continue;
				}
				ColumnScanRange range {page.group_id - 1, page.group_id, page.page_ordinal, page.page_ordinal + 1};
				auto cursor = view->OpenColumnScan(table, 1, plan, limits, range, true, scope);
				const auto preparation = cursor->PrepareFullPageTask();
				REQUIRE(preparation.reserved);
				REQUIRE(cursor->metrics()->base_pages_decoded == 0);
				REQUIRE(cursor->metrics()->delta_pages_decoded == 0);
				total_peak += preparation.required_workspace_bytes;
				tasks.push_back(make_shared_ptr<PreparedScanTask>(std::move(cursor), gate));
			}
			if (!layout.has_more) {
				break;
			}
			REQUIRE(layout.next_group_id > discovery.after_group_id);
			discovery.after_group_id = layout.next_group_id;
		}
		REQUIRE(tasks.size() == 3);
		REQUIRE(scope->workspaceMemoryBytes() == total_peak);
		{
			auto change = domain.Begin();
			const auto fourth = *change->Lookup(table, 1, EncodePrimaryKey(int64_t(4)));
			const auto sixth = *change->Lookup(table, 1, EncodePrimaryKey(int64_t(6)));
			change->BeginStatement();
			DataChunk data, empty;
			data.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
			FlatVector::Writer<int64_t>(data.data[0], 1).WriteValue(444);
			change->Stage(table, 1, MutationKind::UPDATE, data, VALUE_ONLY, {&fourth, 1});
			change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&sixth, 1});
			change->FinishStatement();
			REQUIRE(Commit(*change).state == CommitState::COMMITTED);
			auto current = domain.CaptureSnapshot();
			StatsOptions visible;
			visible.collect_visible_rows = true;
			REQUIRE(current->GetStats(table, 1, visible).visible_row_count == 5);
			REQUIRE_FALSE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(6))));
		}
		auto &scheduler = TaskScheduler::GetScheduler(*db.instance);
		auto producer = scheduler.CreateProducer();
		vector<std::future<void>> started;
		vector<std::future<PreparedScanResult>> completed;
		for (auto &task : tasks) {
			started.push_back(task->started.get_future());
			completed.push_back(task->completed.get_future());
			scheduler.ScheduleTask(*producer, task, TaskSchedulerType::REGULAR);
		}
		bool concurrent = true;
		for (auto &ready : started) {
			concurrent = (ready.wait_for(std::chrono::seconds(5)) == std::future_status::ready) && concurrent;
		}
		view.reset();
		start.set_value();
		vector<PreparedScanResult> results;
		for (auto &done : completed) {
			results.push_back(done.get());
		}
		REQUIRE(concurrent);
		REQUIRE(scope->workspaceMemoryBytes() == total_peak);
		stop.request_stop();
		int64_t id = 1;
		for (const auto &result : results) {
			REQUIRE(result.metrics.delta_gets == result.preflight_gets);
			REQUIRE(result.batches.size() == 2);
			for (const auto &batch : result.batches) {
				REQUIRE(batch.data.GetValue(0, 0).GetValue<int64_t>() == id);
				REQUIRE(batch.data.GetValue(1, 0).GetValue<int64_t>() == (id == 2 ? 222 : id * 10));
				REQUIRE(batch.targets[0].location.row_group_id == (pressure ? uint64_t((id - 1) / 2 + 1) : 1));
				REQUIRE(batch.targets[0].location.ordinal == uint64_t(pressure ? (id - 1) % 2 : id - 1));
				++id;
			}
		}
		REQUIRE(id == 7);
		REQUIRE(scope->workspaceMemoryBytes() == total_peak);
		results.clear();
		REQUIRE(scope->workspaceMemoryBytes() == 0);
	}
}

TEST_CASE("Complete read outputs retain strings after subsequent batches and keep hidden targets private",
          "[rocks_read_output_owner]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &allocator = manager.GetBufferAllocator();
	auto domain = make_uniq<StorageDomain>(FileSystem::GetFileSystem(*db.instance), manager,
	                                       TestCreatePath("read-output-owner"), 1);
	auto insert = domain->Begin();
	insert->BeginStatement();
	const auto table =
	    insert->CreateTable({{{1, LogicalType::BIGINT, false}, {2, LogicalType::VARCHAR, true}}, 1, {1}});
	const string first_value(4100, 'a'), last_value(4200, 'z');
	DataChunk input;
	input.Initialize(allocator, {LogicalType::BIGINT, LogicalType::VARCHAR}, 4);
	{
		auto keys = FlatVector::Writer<int64_t>(input.data[0], 4);
		for (int64_t key = 1; key <= 4; ++key) {
			keys.WriteValue(key);
		}
		auto values = FlatVector::Writer<string_t>(input.data[1], 4);
		values.WriteValue(string_t(first_value));
		values.WriteNull();
		values.WriteValue(string_t("", 0));
		values.WriteValue(string_t(last_value));
	}
	insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	insert.reset();
	input.Destroy();
	FlushBase(*domain, table);
	auto view = domain->CaptureSnapshot();
	ScanReadPlan plan;
	plan.output_columns = {2};
	plan.batch_rows = 2;
	plan.collect_metrics = true;
	auto cursor = view->OpenColumnScan(table, 1, plan);
	auto first = cursor->Next();
	REQUIRE(first);
	REQUIRE(first->data.size() == 2);
	REQUIRE(first->data.GetValue(0, 0).GetValue<string>() == first_value);
	REQUIRE(first->data.GetValue(0, 1).IsNull());
	DataChunk retained;
	retained.InitializeEmpty(first->data.GetTypes());
	retained.Reference(first->data);
	first.reset();
	auto next = cursor->Next();
	REQUIRE(next);
	REQUIRE(next->data.GetValue(0, 0).GetValue<string>().empty());
	REQUIRE(next->data.GetValue(0, 1).GetValue<string>() == last_value);
	next.reset();
	REQUIRE_FALSE(cursor->Next());
	const auto copied = cursor->metrics()->output_cells_copied;
	cursor.reset();
	DataChunk target_retained;
	auto targets = view->OpenColumnScan(table, 1, plan, {}, true);
	idx_t count = 0;
	while (auto batch = targets->Next()) {
		if (count == 0) {
			target_retained.InitializeEmpty(batch->data.GetTypes());
			target_retained.Reference(batch->data);
		}
		REQUIRE(batch->data.ColumnCount() == 1);
		REQUIRE(batch->data.data[0].GetType() == LogicalType::VARCHAR);
		REQUIRE(batch->targets.size() == batch->data.size());
		for (const auto &target : batch->targets) {
			REQUIRE(DecodeBigIntPrimaryKey(target.identity.encoded_primary_key) == int64_t(++count));
		}
	}
	REQUIRE(count == 4);
	REQUIRE(targets->metrics()->output_cells_copied == 0);
	targets.reset();
	view.reset();
	domain.reset();
	REQUIRE(retained.GetValue(0, 0).GetValue<string>() == first_value);
	REQUIRE(retained.GetValue(0, 1).IsNull());
	REQUIRE(target_retained.GetValue(0, 0).GetValue<string>() == first_value);
	REQUIRE(target_retained.GetValue(0, 1).IsNull());
	target_retained.Destroy();
	REQUIRE(copied == 0);
	retained.Destroy();
}
