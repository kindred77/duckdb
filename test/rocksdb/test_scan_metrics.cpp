#include "base_test_file_system.hpp"
#include "bound_file_system.hpp"
#include "storage_test_helpers.hpp"
#include "duckdb/main/profiler/profiling_node.hpp"
#include "test_exception_matcher.hpp"
#include "../../extension/rocksdb/storage/storage_domain_internal.hpp"

using namespace duckdb;
using namespace duckdb::rocks_storage;
using namespace duckdb::rocks_storage::test_support;

namespace {
void CheckMetrics(StorageDomain &domain, TableId table, bool staged) {
	auto view = domain.CaptureSnapshot();
	ScanReadPlan plan;
	plan.output_columns = {1, 2};
	plan.early_columns = {1};
	plan.batch_rows = 1;
	auto disabled = view->OpenColumnScan(table, 1, plan);
	REQUIRE(disabled->metrics() == nullptr);
	REQUIRE(disabled->Next()->data.size() == 1);
	REQUIRE(disabled->metrics() == nullptr);
	plan.collect_metrics = true;
	plan.predicates = {{1, PredicateOperator::GREATER, Value::BIGINT(1)}};
	auto cursor = view->OpenColumnScan(table, 1, plan);
	const auto *m = cursor->metrics();
	REQUIRE(m);
	REQUIRE(m->returned_rows == 0);
	REQUIRE_FALSE(m->stages.has_value());
	if (staged) {
		auto first = cursor->NextCandidates();
		REQUIRE(first);
		REQUIRE(first->row_ordinals[0] == 1);
		REQUIRE(m->stages.has_value());
		REQUIRE(m->stages->candidate_rows == 1);
		REQUIRE(m->returned_rows == 0);
		REQUIRE(m->stages->early.base_pages_decoded == 1);
		REQUIRE(m->stages->late.base_pages_decoded == 0);
		const uint32_t selected[] {1};
		auto output = cursor->ReadSelected(first->token, selected);
		REQUIRE(output.data.GetValue(1, 0).GetValue<int64_t>() == 20);
		REQUIRE(m->returned_rows == 1);
		REQUIRE(m->stages->late.base_pages_decoded == 1);
		auto next = cursor->NextCandidates();
		REQUIRE(next->row_ordinals[0] == 2);
		cursor->ReadSelected(next->token, {});
		REQUIRE(m->stages->selected_batches == 2);
		REQUIRE(m->stages->empty_selections == 1);
		REQUIRE(m->stages->candidate_batches == 2);
		REQUIRE(m->stages->early.base_pages_decoded == 1);
		REQUIRE(m->stages->late.base_pages_decoded == 1);
	} else {
		REQUIRE(cursor->Next()->data.GetValue(0, 0).GetValue<int64_t>() == 2);
		REQUIRE(m->returned_rows == 1);
		REQUIRE(m->matched_rows == 2);
		REQUIRE(m->base_pages_decoded == 2);
		const auto gets = m->base_gets;
		REQUIRE(cursor->Next()->data.GetValue(0, 0).GetValue<int64_t>() == 3);
		REQUIRE(m->base_gets == gets);
		REQUIRE(m->returned_rows == 2);
		REQUIRE(m->output_batches == 2);
		REQUIRE_FALSE(m->stages.has_value());
	}
	REQUIRE_FALSE((staged ? cursor->NextCandidates().has_value() : cursor->Next().has_value()));
	REQUIRE(m->groups_considered == 1);
	REQUIRE(m->pages_considered == 1);
	REQUIRE(m->candidate_rows == 3);
	REQUIRE(m->candidate_rows_after_pruning == 3);
	REQUIRE(m->visible_rows == 3);
	REQUIRE(m->predicate_rows == 3);
	REQUIRE(m->predicate_evaluations == 3);
	REQUIRE(m->matched_rows == 2);
	REQUIRE(m->base_pages_decoded == 2);
	REQUIRE(m->base_rows_decoded == 6);
	REQUIRE(m->base_bytes > 0);
	REQUIRE(m->delta_gets == 1);
	REQUIRE(m->delta_bytes == 0);
	const auto gets = m->base_gets;
	REQUIRE_FALSE((staged ? cursor->NextCandidates().has_value() : cursor->Next().has_value()));
	REQUIRE(m->base_gets == gets);
}
} // namespace

TEST_CASE("Original scan metrics count work once across page slices and staged calls", "[rocks_scan_metrics]") {
	bool staged = false;
	SECTION("ordinary") {
	}
	SECTION("early and late") {
		staged = true;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager,
	                     TestCreatePath(staged ? "scan-metrics-staged" : "scan-metrics-ordinary"), 1);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk rows;
	Rows(rows, manager.GetBufferAllocator(), {{1, 10}, {2, 20}, {3, 30}});
	insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	CheckMetrics(domain, table, staged);
}

TEST_CASE("Scan metrics retain actual failed Delta work without publishing output", "[rocks_scan_metrics_failure]") {
	using namespace domain_detail;
	bool staged = false;
	SECTION("ordinary") {
	}
	SECTION("late phase") {
		staged = true;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath(staged ? "metrics-late-failure" : "metrics-ordinary-failure");
	TableId table;
	RowGroupId group;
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
		group = target.location.row_group_id;
		update->BeginStatement();
		DataChunk value;
		value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
		FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(99);
		update->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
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
	plan.output_columns = {1, 2};
	plan.early_columns = {1};
	plan.collect_metrics = true;
	plan.batch_rows = 1;
	auto cursor = view->OpenColumnScan(table, 1, plan);
	if (staged) {
		auto candidate = cursor->NextCandidates();
		REQUIRE(candidate);
		const uint32_t row[] {0};
		REQUIRE_THROWS(cursor->ReadSelected(candidate->token, row));
	} else {
		REQUIRE_THROWS(cursor->Next());
	}
	const auto *m = cursor->metrics();
	REQUIRE(m->base_gets == 2);
	REQUIRE(m->base_pages_decoded == 2);
	REQUIRE(m->base_rows_decoded == 6);
	REQUIRE(m->delta_gets == 1);
	REQUIRE(m->delta_bytes == 3);
	REQUIRE(m->delta_pages_decoded == 0);
	REQUIRE(m->returned_rows == 0);
	REQUIRE(m->output_batches == 0);
	if (staged) {
		REQUIRE(m->stages->early.base_pages_decoded == 1);
		REQUIRE(m->stages->late.base_pages_decoded == 1);
		REQUIRE(m->stages->late.delta_gets == 1);
		REQUIRE(m->stages->late.delta_bytes == 3);
		REQUIRE(m->stages->selected_batches == 0);
	}
	REQUIRE_THROWS(cursor->Next());
	REQUIRE(m->base_gets == 2);
	REQUIRE(m->delta_gets == 1);
}

TEST_CASE("Staged scan metrics distinguish retained Delta decode from selected rows", "[rocks_scan_metrics_cache]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("metrics-delta-cache"), 1);
	const auto table = Seed(domain);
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
	FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(99);
	update->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
	update->FinishStatement();
	REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	auto view = domain.CaptureSnapshot();
	ScanReadPlan plan;
	plan.output_columns = {2};
	plan.early_columns = {1};
	plan.batch_rows = 1;
	plan.collect_metrics = true;
	auto cursor = view->OpenColumnScan(table, 1, plan);
	for (uint32_t ordinal = 0; ordinal < 3; ++ordinal) {
		auto candidate = cursor->NextCandidates();
		REQUIRE(candidate->row_ordinals[0] == ordinal);
		if (ordinal == 2) {
			cursor->ReadSelected(candidate->token, {});
		} else {
			auto output = cursor->ReadSelected(candidate->token, {&ordinal, 1});
			REQUIRE(output.data.GetValue(0, 0).GetValue<int64_t>() == (ordinal ? 99 : 10));
		}
	}
	REQUIRE_FALSE(cursor->NextCandidates());
	const auto *m = cursor->metrics();
	REQUIRE(m->base_pages_decoded == 2);
	REQUIRE(m->delta_gets == 1);
	REQUIRE(m->delta_bytes > 3);
	REQUIRE(m->delta_pages_decoded == 1);
	REQUIRE(m->delta_rows_decoded == 1);
	REQUIRE(m->returned_rows == 2);
	REQUIRE(m->output_batches == 2);
	REQUIRE(m->stages->candidate_rows == 3);
	REQUIRE(m->stages->selected_batches == 3);
	REQUIRE(m->stages->empty_selections == 1);
	REQUIRE(m->stages->early.delta_gets == 0);
	REQUIRE(m->stages->late.delta_pages_decoded == 1);
	std::stop_source stop;
	ReadRequestOptions options;
	options.stop_token = stop.get_token();
	auto cancelled = view->OpenColumnScan(table, 1, plan, options);
	auto held = cancelled->NextCandidates();
	REQUIRE(held);
	stop.request_stop();
	REQUIRE_THROWS_MATCHES(cancelled->NextCandidates(), std::exception,
	                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("cancelled")));
	REQUIRE(cancelled->metrics()->returned_rows == 0);
	REQUIRE(cancelled->metrics()->stages->early.base_pages_decoded == 1);
	REQUIRE(cancelled->metrics()->stages->late.base_pages_decoded == 0);
	REQUIRE(held->early.data.GetValue(0, 0).GetValue<int64_t>() == 1);
}

TEST_CASE("Scan metrics separate directory visibility AND work and zero-column output",
          "[rocks_scan_metrics_visibility]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("metrics-visibility"), 1);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk first;
	Rows(first, manager.GetBufferAllocator(), {{1, 10}, {2, std::nullopt}});
	insert->Stage(table, 1, MutationKind::INSERT, first, BOTH);
	DataChunk second;
	Rows(second, manager.GetBufferAllocator(), {{3, 30}, {4, 40}});
	insert->Stage(table, 1, MutationKind::INSERT, second, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto erase = domain.Begin();
	const auto target = *erase->Lookup(table, 1, EncodePrimaryKey(int64_t(4)));
	erase->BeginStatement();
	DataChunk empty;
	erase->Stage(table, 1, MutationKind::DELETE, empty, {}, {&target, 1});
	erase->FinishStatement();
	REQUIRE(Commit(*erase).state == CommitState::COMMITTED);
	auto view = domain.CaptureSnapshot();
	ScanReadPlan plan;
	plan.project_all_when_empty = false;
	plan.collect_metrics = true;
	plan.predicates = {{2, PredicateOperator::GREATER_OR_EQUAL, Value::BIGINT(10)},
	                   {1, PredicateOperator::GREATER, Value::BIGINT(1)}};
	auto cursor = view->OpenColumnScan(table, 1, plan);
	auto result = cursor->Next();
	REQUIRE(result);
	REQUIRE(result->data.ColumnCount() == 0);
	REQUIRE(result->data.size() == 1);
	REQUIRE_FALSE(cursor->Next());
	const auto *m = cursor->metrics();
	REQUIRE(m->groups_considered == 1);
	REQUIRE(m->pages_considered == 2);
	REQUIRE(m->candidate_rows == 4);
	REQUIRE(m->visible_rows == 3);
	REQUIRE(m->predicate_rows == 3);
	REQUIRE(m->predicate_evaluations == 5);
	REQUIRE(m->matched_rows == 1);
	REQUIRE(m->returned_rows == 1);
	REQUIRE(m->output_batches == 1);
	REQUIRE(m->base_pages_decoded == 4);
	REQUIRE(m->base_rows_decoded == 8);
	plan.predicates.clear();
	auto zero = view->OpenColumnScan(table, 1, plan);
	idx_t count = 0;
	while (auto batch = zero->Next()) {
		REQUIRE(batch->data.ColumnCount() == 0);
		count += batch->data.size();
	}
	REQUIRE(count == 3);
	REQUIRE(zero->metrics()->base_gets == 0);
	REQUIRE(zero->metrics()->base_pages_decoded == 0);
	REQUIRE(zero->metrics()->delta_gets == 0);
	REQUIRE(zero->metrics()->predicate_rows == 0);
	REQUIRE(zero->metrics()->matched_rows == 3);
	REQUIRE(zero->metrics()->returned_rows == 3);
}

namespace {
void CheckOriginalCounterSnapshots() {
	using Metrics = OperatorMetrics;
	Metrics counters;
	const auto first = Metrics::CreateCounterSource(), second = Metrics::CreateCounterSource();
	REQUIRE(first != second);
	REQUIRE(first != 0);
	typename Metrics::CounterSnapshot values;
	values["work"] = 5;
	counters.SetCounterSnapshot(first, values);
	counters.SetCounterSnapshot(first, values);
	values["work"] = 3;
	counters.SetCounterSnapshot(first, values);
	REQUIRE(counters.GetExtraInfo().at("work") == "5");
	values["work"] = 7;
	counters.SetCounterSnapshot(second, values);
	REQUIRE(counters.GetExtraInfo().at("work") == "12");
	values["work"] = 9;
	counters.SetCounterSnapshot(first, values);
	REQUIRE(counters.GetExtraInfo().at("work") == "16");
	Metrics::CounterSnapshot partial;
	partial["other"] = 2;
	counters.SetCounterSnapshot(first, partial);
	REQUIRE(counters.GetExtraInfo().at("work") == "16");
	REQUIRE(counters.GetExtraInfo().at("other") == "2");
	InsertionOrderPreservingMap<string> info;
	info["source"] = "test";
	counters.SetExtraInfo(std::move(info));
	REQUIRE(counters.GetExtraInfo().at("work") == "16");
	REQUIRE(counters.GetExtraInfo().at("source") == "test");
	REQUIRE_THROWS(counters.SetCounterSnapshot(0, values));
	counters.ResetMetrics();
	REQUIRE(counters.GetExtraInfo().empty());
	counters.SetCounterSnapshot(first, typename Metrics::CounterSnapshot {});
	REQUIRE(counters.GetExtraInfo().empty());
	values["work"] = UINT64_MAX;
	counters.SetCounterSnapshot(first, values);
	Metrics::CounterSnapshot overflow;
	overflow["new"] = 1;
	overflow["work"] = 1;
	REQUIRE_THROWS(counters.SetCounterSnapshot(second, overflow));
	REQUIRE(counters.GetExtraInfo().at("work") == "18446744073709551615");
	REQUIRE(counters.GetExtraInfo().find("new") == counters.GetExtraInfo().end());
}
} // namespace
TEST_CASE("Original profiler counter snapshots do not duplicate repeated or stale observations",
          "[rocks_profile_counter_snapshots]") {
	CheckOriginalCounterSnapshots();
}

TEST_CASE("Snapshot reads reuse authenticated Base file metadata with bounded replacement",
          "[rocks_base_metadata_reuse]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	BaseWorkFileSystem local;
	BoundFileSystem fs(local, db.instance->GetContext());
	StorageDomain domain(fs, manager, TestCreatePath("base-file-metadata-reuse"), 1);
	const auto first = Seed(domain), second = Seed(domain);
	for (const auto table : {first, second}) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk rows;
		Rows(rows, manager.GetBufferAllocator(), {{1, 10}, {2, std::nullopt}, {3, 30}});
		insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		FlushBase(domain, table);
	}
	auto view = domain.CaptureSnapshot();
	view->RowGroup(first, 1);
	view->RowGroup(second, 1);
	const auto read = [&](TableId table) {
		local.ResetReadWork();
		auto batch = view->Read(table, 1, 1, 0, 3, BOTH);
		REQUIRE(batch.data.GetValue(0, 2).GetValue<int64_t>() == 3);
		REQUIRE(batch.data.GetValue(1, 0).GetValue<int64_t>() == 10);
		REQUIRE(batch.data.GetValue(1, 1).IsNull());
		REQUIRE(batch.data.GetValue(1, 2).GetValue<int64_t>() == 30);
		return local.read_bytes;
	};
	const auto initial = read(first);
	REQUIRE(local.opens == 1);
	const auto reused = read(first);
	REQUIRE(local.opens == 0);
	REQUIRE(reused < initial);
	REQUIRE(local.reads == 2);
	read(second);
	REQUIRE(local.opens == 1);
	read(first);
	REQUIRE(local.opens == 1);
	REQUIRE(read(first) == reused);
	REQUIRE(local.opens == 0);
}

TEST_CASE("Base metadata reuse preserves reads when the snapshot cannot admit the cache",
          "[rocks_base_metadata_reuse_budget]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	BaseWorkFileSystem local;
	BoundFileSystem fs(local, db.instance->GetContext());
	StorageOptions options;
	options.max_metadata_bytes = 8192;
	StorageDomain domain(fs, manager, TestCreatePath("base-metadata-cache-fallback"), 1, options);
	const auto table = Seed(domain);
	{
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk rows;
		rows.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::BIGINT}, 32);
		{
			auto keys = FlatVector::Writer<int64_t>(rows.data[0], 32);
			auto values = FlatVector::Writer<int64_t>(rows.data[1], 32);
			for (int64_t row = 0; row < 32; ++row) {
				keys.WriteValue(row);
				values.WriteValue(row * 10);
			}
		}
		insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	{
		auto flush = domain.Begin();
		flush->BeginStatement();
		CompactionOptions limits;
		limits.rewrite_batch_rows = 1;
		REQUIRE(flush->StageBaseFlush(table, 1, 1, limits).rows == 32);
		flush->FinishStatement();
		REQUIRE(Commit(*flush).state == CommitState::COMMITTED);
	}
	auto snapshot = domain.CaptureSnapshot();
	snapshot->RowGroup(table, 1);
	uint64_t previous = 0;
	for (idx_t pass = 0; pass < 3; ++pass) {
		local.ResetReadWork();
		auto result = snapshot->Read(table, 1, 1, 0, 1, BOTH);
		REQUIRE(result.data.GetValue(0, 0).GetValue<int64_t>() == 0);
		REQUIRE(result.data.GetValue(1, 0).GetValue<int64_t>() == 0);
		REQUIRE(local.opens == 1);
		if (pass) {
			REQUIRE(local.read_bytes == previous);
		}
		previous = local.read_bytes;
	}
}

TEST_CASE("Ending a Base scan releases its layout while retained values remain valid", "[rocks_base_layout_release]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("base-layout-release"), 1);
	const auto table = Seed(domain);
	{
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk rows;
		Rows(rows, manager.GetBufferAllocator(), {{1, 10}, {2, std::nullopt}, {3, 30}});
		insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	FlushBase(domain, table);
	auto snapshot = domain.CaptureSnapshot();
	snapshot->Table(table);
	snapshot->RowGroup(table, 1);
	const auto baseline = manager.GetUsedMemory();
	for (bool exhausted : {false, true}) {
		ScanReadPlan plan;
		plan.output_columns = {1, 2};
		plan.batch_rows = 1;
		auto cursor = snapshot->OpenColumnScan(table, 1, plan);
		auto retained = cursor->Next();
		REQUIRE(retained);
		if (exhausted) {
			while (cursor->Next()) {
			}
		}
		cursor.reset();
		REQUIRE(retained->data.GetValue(0, 0).GetValue<int64_t>() == 1);
		REQUIRE(retained->data.GetValue(1, 0).GetValue<int64_t>() == 10);
		retained.reset();
		REQUIRE(manager.GetUsedMemory() == baseline);
	}
}
