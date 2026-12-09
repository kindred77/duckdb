#include "storage_test_helpers.hpp"
#include "test_exception_matcher.hpp"
#include "../../extension/rocksdb/storage/storage_domain_internal.hpp"
#include "rocksdb/perf_context.h"
#include "rocksdb/perf_level.h"

using namespace duckdb;
using namespace duckdb::rocks_storage;
using namespace duckdb::rocks_storage::test_support;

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

TEST_CASE("Original cursor retained outputs share a bounded request without self waiting",
          "[rocks_scan_cursor_retention]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("cursor-retained-budget"), 1,
	                     options);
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
	auto cursor = view->OpenColumnScan(table, 1, {}, limits);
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
	const auto charged = manager.GetUsedMemory();
	held.clear();
	REQUIRE(charged - manager.GetUsedMemory() >= 65536);
	auto streaming = view->OpenColumnScan(table, 1, {}, limits);
	idx_t seen = 0;
	while (auto batch = streaming->Next()) {
		REQUIRE(batch->data.GetValue(0, 0).GetValue<int64_t>() == int64_t(++seen));
	}
	REQUIRE(seen == 32);

	auto writer = domain.Begin();
	writer->BeginStatement();
	DataChunk appended;
	Rows(appended, manager.GetBufferAllocator(), {{33, 330}});
	writer->Stage(table, 1, MutationKind::INSERT, appended, BOTH);
	writer->FinishStatement();
	auto frozen = make_uniq<StorageSnapshot>(*writer);
	auto mixed = frozen->OpenColumnScan(table, 1);
	writer->Rollback();
	writer.reset();
	frozen.reset();
	seen = 0;
	while (auto batch = mixed->Next()) {
		REQUIRE(batch->data.GetValue(0, 0).GetValue<int64_t>() == int64_t(++seen));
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
	bool staged = false;
	SECTION("ordinary full page") {
	}
	SECTION("staged early page") {
		staged = true;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.base.page_rows = 16;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager,
	                     TestCreatePath(staged ? "late-page-reuse" : "full-page-reuse"), 1, options);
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
	plan.early_columns = {2};
	plan.batch_rows = staged ? 8 : 1;
	auto cursor = snapshot->OpenColumnScan(table, 1, plan);
	idx_t rows_seen = 0, decoded = 0, gets = 0;
	if (staged) {
		while (auto candidate = cursor->NextCandidates()) {
			const std::array<uint32_t, 1> selected {candidate->row_ordinals[0]};
			auto batch = cursor->ReadSelected(candidate->token, selected);
			REQUIRE(batch.data.GetValue(0, 0).GetValue<int64_t>() == int64_t(selected[0] + 1) * 100);
			decoded += candidate->early.metrics.delta_decoded_pages;
			gets += candidate->early.metrics.delta_ranges;
			REQUIRE(batch.metrics.delta_decoded_pages == 0);
			REQUIRE(batch.metrics.delta_ranges == 0);
			++rows_seen;
		}
		REQUIRE(rows_seen == 32);
	} else {
		while (auto batch = cursor->Next()) {
			REQUIRE(batch->data.GetValue(0, 0).GetValue<int64_t>() == int64_t(++rows_seen) * 100);
			decoded += batch->metrics.delta_decoded_pages;
			gets += batch->metrics.delta_ranges;
		}
		REQUIRE(rows_seen == 256);
	}
	REQUIRE(decoded == 1);
	REQUIRE(gets == 1);
}
