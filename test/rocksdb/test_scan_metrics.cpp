#include "base_test_file_system.hpp"
#include "bound_file_system.hpp"
#include "storage_test_helpers.hpp"
#include "duckdb/main/profiler/profiling_node.hpp"
#include "test_exception_matcher.hpp"
#include "../../extension/rocksdb/storage/storage_domain_internal.hpp"
#include "rocksdb/perf_context.h"
#include "rocksdb/perf_level.h"
#include <thread>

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

TEST_CASE("Unplanned long scans distinguish an empty Delta range from a late update", "[rocks_scan_metrics]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.delta_rows_per_range = 8;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("delta-range-probe"), 1,
	                     options);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	for (int64_t i = 1; i <= 40; ++i) {
		DataChunk rows;
		Rows(rows, manager.GetBufferAllocator(), {{i, i}});
		insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
	}
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto old = domain.CaptureSnapshot();
	const bool filtered = GENERATE(false, true);
	auto check = [&](StorageSnapshot &view, int64_t last) {
		ScanReadPlan plan;
		plan.output_columns = {2};
		plan.collect_metrics = true;
		if (filtered) {
			plan.allow_pruning = true;
			plan.predicates = {{2, PredicateOperator::GREATER, Value::BIGINT(1)}};
		}
		auto cursor = view.OpenColumnScan(table, 1, plan);
		int64_t seen = filtered ? 1 : 0;
		while (auto batch = cursor->Next()) {
			for (const auto value : batch->data.data[0].Values<int64_t>()) {
				++seen;
				REQUIRE(value.GetValue() == (seen == 40 ? last : seen));
			}
		}
		REQUIRE(seen == 40);
		REQUIRE(cursor->metrics()->pages_considered == 40);
		REQUIRE((cursor->metrics()->delta_gets == 0) == (last == 40));
	};
	check(*old, 40);
	auto update = domain.Begin();
	const auto target = *update->Lookup(table, 1, EncodePrimaryKey(int64_t(40)));
	update->BeginStatement();
	DataChunk value;
	value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
	FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(99);
	update->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
	update->FinishStatement();
	StorageSnapshot local(*update);
	check(local, 99);
	REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	check(*old, 40);
	check(*domain.CaptureSnapshot(), 99);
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
	auto before_delete = domain.CaptureSnapshot();
	auto erase = domain.Begin();
	const auto target = *erase->Lookup(table, 1, EncodePrimaryKey(int64_t(4)));
	erase->BeginStatement();
	DataChunk empty;
	erase->Stage(table, 1, MutationKind::DELETE, empty, {}, {&target, 1});
	erase->FinishStatement();
	REQUIRE(Commit(*erase).state == CommitState::COMMITTED);
	auto view = domain.CaptureSnapshot();
	auto check_pages = [&](const StorageSnapshot &snapshot, idx_t expected) {
		ScanReadPlan full;
		full.output_columns = {1, 2};
		full.batch_rows = 1;
		full.collect_metrics = true;
		auto pages = snapshot.OpenColumnScan(table, 1, full);
		for (idx_t i = 1; i <= expected; ++i) {
			auto batch = pages->Next();
			REQUIRE(batch);
			REQUIRE(batch->data.size() == 1);
			REQUIRE(batch->data.GetValue(0, 0) == Value::BIGINT(int64_t(i)));
			auto value = batch->data.GetValue(1, 0);
			if (i == 2) {
				REQUIRE(value.IsNull());
			} else {
				REQUIRE(value == Value::BIGINT(int64_t(i * 10)));
			}
		}
		REQUIRE_FALSE(pages->Next());
		if (expected == 4) {
			REQUIRE(pages->metrics()->read_selection_order_ns == 0);
		}
	};
	check_pages(*before_delete, 4);
	check_pages(*view, 3);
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
	REQUIRE(m->target_keys_encoded == 0);
	REQUIRE(m->targets_constructed == 0);
	REQUIRE(m->read_targets_ns == 0);
	auto targets = view->OpenColumnScan(table, 1, plan, {}, true);
	auto target_result = targets->Next();
	REQUIRE(target_result);
	REQUIRE(target_result->data.size() == 1);
	REQUIRE(target_result->targets.size() == 1);
	REQUIRE(target_result->targets[0].location.ordinal == 2);
	REQUIRE_FALSE(targets->Next());
	const auto *target_metrics = targets->metrics();
	REQUIRE(target_metrics->target_keys_encoded == 3);
	REQUIRE(target_metrics->targets_constructed == 3);
	REQUIRE(target_metrics->returned_rows == 1);
	REQUIRE(target_metrics->read_targets_ns > 0);
	REQUIRE(target_metrics->read_target_capacity_ns > 0);
	REQUIRE(target_metrics->read_target_preflight_ns > 0);
	REQUIRE(target_metrics->read_target_encode_build_ns > 0);
	REQUIRE(target_metrics->read_target_capacity_ns + target_metrics->read_target_preflight_ns +
	            target_metrics->read_target_encode_build_ns <=
	        target_metrics->read_targets_ns);
	REQUIRE(target_metrics->read_targets_ns <= target_metrics->read_visibility_ns);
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
	REQUIRE(read(first) == reused);
	REQUIRE(local.opens == 0);
	// A different projection replaces the layout for this group only.
	constexpr std::array<uint32_t, 1> values {2};
	auto projected = view->Read(first, 1, 1, 0, 3, values);
	REQUIRE(projected.data.GetValue(0, 2).GetValue<int64_t>() == 30);
	REQUIRE(local.opens == 1);
	REQUIRE(read(second) == reused);
	REQUIRE(local.opens == 0);
	REQUIRE(read(first) == initial);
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

TEST_CASE("Whole Base chunks preserve packed probe order and partial source fallback", "[rocks_base_chunk_reuse]") {
	using namespace domain_detail;
	bool flushed = false;
	SECTION("pending ranges") {
	}
	SECTION("published Base") {
		flushed = true;
	}
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath(flushed ? "base-chunk-file" : "base-chunk-pending");
	StorageOptions options;
	TableId table_id;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		table_id = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk first, second;
		Rows(first, manager.GetBufferAllocator(), {{1, 10}, {2, std::nullopt}});
		Rows(second, manager.GetBufferAllocator(), {{3, 30}, {4, 40}});
		insert->Stage(table_id, 1, MutationKind::INSERT, first, BOTH);
		insert->Stage(table_id, 1, MutationKind::INSERT, second, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		if (flushed) {
			FlushBase(domain, table_id);
		}
	}
	auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, options, NativeDeltaOptions {});
	SnapshotCore snapshot(core);
	const auto table = snapshot.Table(table_id);
	const auto group = snapshot.RowGroup(table_id, 1, 1);
	auto read = [&](std::span<const uint32_t> selection, StorageReadBatch &output, ScanReadMetrics &metrics) {
		Reservation work(manager, options.max_metadata_bytes);
		ReadData(snapshot, nullptr, table, 1, group, 0, 4, BOTH, true, output, work, false, selection, {}, false, false,
		         nullptr, &metrics);
	};
	const uint32_t permuted[] = {0, 2, 1, 3};
	StorageReadBatch reordered;
	ScanReadMetrics permuted_metrics;
	read(permuted, reordered, permuted_metrics);
	REQUIRE(reordered.data.size() == std::size(permuted));
	for (idx_t slot = 0; slot < std::size(permuted); ++slot) {
		REQUIRE(reordered.data.GetValue(0, slot).GetValue<int64_t>() == int64_t(permuted[slot] + 1));
		REQUIRE(reordered.targets[slot].location.ordinal == permuted[slot]);
	}
	const uint32_t probes[] = {3, 0, 3};
	StorageReadBatch retained;
	ScanReadMetrics first_metrics;
	read(probes, retained, first_metrics);
	REQUIRE(retained.data.size() == 3);
	for (idx_t slot = 0; slot < 3; ++slot) {
		REQUIRE(retained.data.GetValue(0, slot).GetValue<int64_t>() == int64_t(probes[slot] + 1));
		REQUIRE(retained.data.GetValue(1, slot).GetValue<int64_t>() == int64_t((probes[slot] + 1) * 10));
		REQUIRE(retained.targets[slot].location.ordinal == probes[slot]);
	}
	REQUIRE(first_metrics.base_chunks_reused == (flushed ? 1 : 0));
	REQUIRE(first_metrics.base_cells_reused == (flushed ? 6 : 0));
	REQUIRE(first_metrics.base_cells_scattered == (flushed ? 0 : 6));
	const uint32_t other_probes[] = {1, 2};
	StorageReadBatch other;
	ScanReadMetrics second_metrics;
	read(other_probes, other, second_metrics);
	REQUIRE(other.data.size() == 2);
	REQUIRE(other.data.GetValue(0, 0).GetValue<int64_t>() == 2);
	REQUIRE(other.data.GetValue(1, 0).IsNull());
	REQUIRE(other.data.GetValue(0, 1).GetValue<int64_t>() == 3);
	REQUIRE(other.data.GetValue(1, 1).GetValue<int64_t>() == 30);
	REQUIRE(second_metrics.base_cells_reused == (flushed ? 4 : 0));
	REQUIRE(second_metrics.base_cells_scattered == (flushed ? 0 : 4));
	// The same probes form a complete selection for a subrange crossing the two inserts.
	StorageReadBatch contiguous;
	ScanReadMetrics range_metrics;
	Reservation work(manager, options.max_metadata_bytes);
	ReadData(snapshot, nullptr, table, 1, group, 1, 2, BOTH, true, contiguous, work, false,
	         std::span<const uint32_t>(other_probes), {}, false, false, nullptr, &range_metrics);
	REQUIRE(contiguous.data.size() == other.data.size());
	REQUIRE(contiguous.targets.size() == std::size(other_probes));
	for (idx_t slot = 0; slot < contiguous.data.size(); ++slot) {
		REQUIRE(contiguous.targets[slot].location.ordinal == other_probes[slot]);
		for (idx_t column = 0; column < other.data.ColumnCount(); ++column) {
			REQUIRE(Value::NotDistinctFrom(contiguous.data.GetValue(column, slot), other.data.GetValue(column, slot)));
		}
	}
	REQUIRE(range_metrics.base_cells_reused == second_metrics.base_cells_reused);
	REQUIRE(range_metrics.base_cells_scattered == second_metrics.base_cells_scattered);
	if (flushed) {
		REQUIRE(first_metrics.read_staging_init_ns == 0);
		REQUIRE(second_metrics.read_staging_init_ns == 0);
		REQUIRE(range_metrics.read_staging_init_ns == 0);
	}
	REQUIRE(retained.data.GetValue(1, 0).GetValue<int64_t>() == 40);
	REQUIRE(retained.data.GetValue(1, 1).GetValue<int64_t>() == 10);
	REQUIRE(retained.data.GetValue(1, 2).GetValue<int64_t>() == 40);
}

TEST_CASE("Whole and fragmented Base values preserve cumulative Delta and frozen views", "[rocks_base_order_values]") {
	bool published = false;
	SECTION("fragmented pending Base") {
	}
	SECTION("published Base") {
		published = true;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager,
	                     TestCreatePath(published ? "base-order-published" : "base-order-pending"), 1);
	const auto table = Seed(domain);
	{
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk first, second;
		Rows(first, manager.GetBufferAllocator(), {{1, 10}, {2, std::nullopt}});
		Rows(second, manager.GetBufferAllocator(), {{3, 30}, {4, 40}});
		insert->Stage(table, 1, MutationKind::INSERT, first, BOTH);
		insert->Stage(table, 1, MutationKind::INSERT, second, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	if (published) {
		FlushBase(domain, table);
	}
	auto old = domain.CaptureSnapshot();
	auto retained = old->Read(table, 1, 1, 0, 4, BOTH, true);
	REQUIRE(retained.targets.size() == 4);
	auto change = domain.Begin();
	change->BeginStatement();
	DataChunk values;
	values.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
	{
		auto writer = FlatVector::Writer<int64_t>(values.data[0], 2);
		writer.WriteNull();
		writer.WriteValue(999);
	}
	const RowTarget targets[] = {retained.targets[0], retained.targets[2]};
	change->Stage(table, 1, MutationKind::UPDATE, values, VALUE_ONLY, targets);
	change->FinishStatement();
	StorageSnapshot frozen(*change);
	StatsOptions limits;
	limits.collect_delta_layout = true;
	REQUIRE(frozen.GetStats(table, 1, limits).delta_layout);
	REQUIRE(old->GetStats(table, 1, limits).delta_layout);
	auto check_scan = [&](StorageSnapshot &snapshot, std::optional<int64_t> expected) {
		ScanReadPlan plan;
		plan.output_columns = {2};
		for (bool collect : {false, true}) {
			plan.collect_metrics = collect;
			auto cursor = snapshot.OpenColumnScan(table, 1, plan);
			auto batch = cursor->Next();
			REQUIRE(batch);
			auto value = batch->data.GetValue(0, 0);
			REQUIRE(value.IsNull() == !expected);
			if (expected) {
				REQUIRE(value.GetValue<int64_t>() == *expected);
			}
			if (collect) {
				REQUIRE((cursor->metrics()->delta_gets > 0) == (&snapshot != old.get()));
			}
		}
	};
	check_scan(*old, 10);
	check_scan(frozen, std::nullopt);
	change->BeginStatement();
	DataChunk replacement, empty;
	replacement.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
	FlatVector::Writer<int64_t>(replacement.data[0], 1).WriteValue(111);
	change->Stage(table, 1, MutationKind::UPDATE, replacement, VALUE_ONLY, {targets, 1});
	change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&retained.targets[3], 1});
	change->FinishStatement();
	auto verify = [&]<class VIEW>(VIEW &view) {
		auto batch = view.Read(table, 1, 1, 0, 4, BOTH, true);
		REQUIRE(batch.data.size() == 3);
		REQUIRE(batch.data.GetValue(1, 0).template GetValue<int64_t>() == 111);
		REQUIRE(batch.data.GetValue(1, 1).IsNull());
		REQUIRE(batch.data.GetValue(1, 2).template GetValue<int64_t>() == 999);
		for (idx_t slot = 0; slot < 3; ++slot) {
			REQUIRE(batch.targets[slot].location.ordinal == slot);
		}
		Vector keys(LogicalType::BIGINT);
		{
			auto writer = FlatVector::Writer<int64_t>(keys, 5);
			for (int64_t id : {3, 1, 3, 2, 4}) {
				writer.WriteValue(id);
			}
		}
		auto probes = view.LookupColumns(table, 1, keys, VALUE_ONLY);
		REQUIRE(probes.positions == vector<idx_t> {0, 1, 2, 3});
		REQUIRE(probes.batch.GetValue(1, 0).template GetValue<int64_t>() == 999);
		REQUIRE(probes.batch.GetValue(1, 1).template GetValue<int64_t>() == 111);
		REQUIRE(probes.batch.GetValue(1, 2).template GetValue<int64_t>() == 999);
		REQUIRE(probes.batch.GetValue(1, 3).IsNull());
	};
	verify(*change);
	REQUIRE(Commit(*change).state == CommitState::COMMITTED);
	verify(*domain.CaptureSnapshot());
	auto current = domain.CaptureSnapshot();
	REQUIRE(current->GetStats(table, 1, limits).delta_layout);
	check_scan(*current, 111);
	check_scan(*old, 10);
	auto previous_statement = frozen.Read(table, 1, 1, 0, 4, BOTH);
	REQUIRE(previous_statement.data.size() == 4);
	REQUIRE(previous_statement.data.GetValue(1, 0).IsNull());
	REQUIRE(previous_statement.data.GetValue(1, 2).GetValue<int64_t>() == 999);
	REQUIRE(previous_statement.data.GetValue(1, 3).GetValue<int64_t>() == 40);
	REQUIRE(old->Read(table, 1, 1, 0, 4, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
	REQUIRE(retained.data.GetValue(1, 2).GetValue<int64_t>() == 30);
}

TEST_CASE("Committed Base scans reuse original directory proofs across logical pages", "[rocks_base_logical_proof]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("base-logical-proof"), 1);
	const auto table = Seed(domain);
	{
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk first, second;
		Rows(first, manager.GetBufferAllocator(), {{1, 10}, {2, std::nullopt}});
		Rows(second, manager.GetBufferAllocator(), {{3, 30}, {4, 40}});
		insert->Stage(table, 1, MutationKind::INSERT, first, BOTH);
		insert->Stage(table, 1, MutationKind::INSERT, second, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	FlushBase(domain, table);
	auto snapshot = domain.CaptureSnapshot();
	REQUIRE(snapshot->RowGroup(table, 1).page_set_count == 2);
	ScanReadPlan plan;
	plan.output_columns = {1, 2};
	plan.batch_rows = 2;
	plan.collect_metrics = true;
	auto cursor = snapshot->OpenColumnScan(table, 1, plan);
	auto first = cursor->Next();
	REQUIRE(first);
	REQUIRE(first->data.size() == 2);
	REQUIRE(cursor->metrics()->base_directory_validations == 2);
	REQUIRE(cursor->metrics()->base_cells_reused == 4);
	REQUIRE(cursor->metrics()->base_cells_scattered == 0);
	const auto initial_entries = cursor->metrics()->base_directory_entries_examined;
	CAPTURE(cursor->metrics()->read_data_ns);
	CAPTURE(cursor->metrics()->base_payload_read_ns);
	CAPTURE(cursor->metrics()->base_payload_file_read_ns);
	CAPTURE(cursor->metrics()->base_payload_auth_ns);
	CAPTURE(cursor->metrics()->base_decode_ns);
	CAPTURE(cursor->metrics()->base_copy_ns);
	CAPTURE(cursor->metrics()->base_scatter_ns);
	for (auto duration :
	     {cursor->metrics()->read_data_ns, cursor->metrics()->base_payload_read_ns,
	      cursor->metrics()->base_payload_file_read_ns, cursor->metrics()->base_payload_auth_ns,
	      cursor->metrics()->base_decode_ns, cursor->metrics()->base_copy_ns, cursor->metrics()->base_scatter_ns}) {
		REQUIRE(duration > 0);
	}
	REQUIRE(cursor->metrics()->base_io_grant_ns + cursor->metrics()->base_payload_file_read_ns <=
	        cursor->metrics()->base_payload_read_ns);
	auto second = cursor->Next();
	REQUIRE(second);
	REQUIRE(second->data.size() == 2);
	REQUIRE(second->data.GetValue(0, 0).GetValue<int64_t>() == 3);
	REQUIRE(second->data.GetValue(1, 1).GetValue<int64_t>() == 40);
	REQUIRE(first->data.GetValue(0, 0).GetValue<int64_t>() == 1);
	REQUIRE(first->data.GetValue(1, 1).IsNull());
	REQUIRE(cursor->metrics()->base_directory_validations == 2);
	REQUIRE(cursor->metrics()->base_directory_entries_examined == initial_entries);
	REQUIRE(cursor->metrics()->base_directory_proof_entries_compared > 0);
	REQUIRE_FALSE(cursor->Next());
	auto reopened = snapshot->OpenColumnScan(table, 1, plan);
	REQUIRE(reopened->Next());
	REQUIRE(reopened->metrics()->base_directory_validations == 2);
	std::array<std::exception_ptr, 2> errors;
	auto read = [&](idx_t worker) {
		try {
			for (idx_t pass = 0; pass < 8; ++pass) {
				auto batch = snapshot->Read(table, 1, 1, 0, 2, BOTH);
				if (batch.data.size() != 2 || batch.data.GetValue(0, 0).GetValue<int64_t>() != 1 ||
				    !batch.data.GetValue(1, 1).IsNull()) {
					throw InternalException("Concurrent proof reuse changed committed values");
				}
			}
		} catch (...) {
			errors[worker] = std::current_exception();
		}
	};
	std::thread first_reader(read, 0), second_reader(read, 1);
	first_reader.join();
	second_reader.join();
	for (const auto &error : errors) {
		if (error) {
			std::rethrow_exception(error);
		}
	}
	const auto patch_target = *snapshot->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
	const auto delete_target = *snapshot->Lookup(table, 1, EncodePrimaryKey(int64_t(4)));
	{
		auto change = domain.Begin();
		change->BeginStatement();
		DataChunk value, empty;
		value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
		FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(333);
		change->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&patch_target, 1});
		change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&delete_target, 1});
		change->FinishStatement();
		REQUIRE(Commit(*change).state == CommitState::COMMITTED);
	}
	auto current = domain.CaptureSnapshot();
	auto changed = current->OpenColumnScan(table, 1, plan, {}, true);
	auto unchanged_page = changed->Next();
	REQUIRE(unchanged_page);
	REQUIRE(unchanged_page->data.size() == 2);
	REQUIRE(unchanged_page->data.GetValue(1, 0).GetValue<int64_t>() == 333);
	REQUIRE(unchanged_page->data.GetValue(1, 1).IsNull());
	auto changed_page = changed->Next();
	REQUIRE(changed_page);
	REQUIRE(changed_page->data.size() == 1);
	REQUIRE(changed_page->data.GetValue(0, 0).GetValue<int64_t>() == 3);
	REQUIRE(changed_page->data.GetValue(1, 0).GetValue<int64_t>() == 30);
	REQUIRE(changed_page->targets[0].location.ordinal == 2);
	REQUIRE_FALSE(changed->Next());
	REQUIRE(changed->metrics()->base_cells_reused == 6);
	REQUIRE(changed->metrics()->base_cells_scattered == 0);
	REQUIRE(first->data.GetValue(1, 0).GetValue<int64_t>() == 10);
	REQUIRE(second->data.GetValue(1, 0).GetValue<int64_t>() == 30);
	REQUIRE(second->data.GetValue(1, 1).GetValue<int64_t>() == 40);
	REQUIRE(snapshot->Read(table, 1, 1, 0, 2, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
}

TEST_CASE("Original Base proofs preserve directory schema and private overlay validation",
          "[rocks_base_logical_proof]") {
	using namespace domain_detail;
	uint32_t mode = 0;
	SECTION("changed directory after a valid proof") {
	}
	SECTION("changed physical schema order") {
		mode = 1;
	}
	SECTION("private overlays always validate") {
		mode = 2;
	}
	SECTION("a failed column cannot publish a partial proof") {
		mode = 3;
	}
	SECTION("a proof hit still authenticates payload") {
		mode = 4;
	}
	SECTION("all directory fields participate in the proof") {
		mode = 5;
	}
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("logical-proof-boundaries-" + std::to_string(mode));
	StorageOptions options;
	TableId table_id;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		table_id = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk rows;
		Rows(rows, manager.GetBufferAllocator(), {{1, 10}, {2, std::nullopt}});
		insert->Stage(table_id, 1, MutationKind::INSERT, rows, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		FlushBase(domain, table_id);
	}
	auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, options, NativeDeltaOptions {});
	if (mode == 3) {
		const auto key = RowGroupKey(1, table_id, 1, 1);
		auto group =
		    DecodeRowGroup(core->GetRequired(migration::ForegroundReadOptions(), key), 1, options.delta_rows_per_range);
		++group.pages[1].page_bytes;
		++group.bytes;
		Check(core->db->Put(migration::ForegroundWriteOptions(true), key, EncodeRowGroup(group)));
	}
	SnapshotCore snapshot(core);
	auto table = snapshot.Table(table_id);
	auto group = snapshot.RowGroup(table_id, 1, 1);
	StorageReadBatch output;
	auto read = [&](const MetadataChanges *overlay, ScanReadMetrics &metrics) {
		Reservation work(manager, options.max_metadata_bytes);
		ReadData(snapshot, overlay, table, 1, group, 0, 2, BOTH, false, output, work, false, std::nullopt, {}, false,
		         false, nullptr, &metrics);
	};
	if (mode == 3) {
		for (idx_t attempt = 0; attempt < 2; ++attempt) {
			ScanReadMetrics metrics;
			REQUIRE_THROWS(read(nullptr, metrics));
			REQUIRE(metrics.base_directory_validations == 2);
			REQUIRE(output.data.size() == 0);
		}
		return;
	}
	ScanReadMetrics initial;
	read(nullptr, initial);
	REQUIRE(initial.base_directory_validations == 2);
	REQUIRE(output.data.GetValue(0, 0).GetValue<int64_t>() == 1);
	REQUIRE(output.data.GetValue(1, 1).IsNull());
	if (mode == 5) {
		REQUIRE(group.pages.size() == 2);
		ScanReadMetrics exact;
		REQUIRE(snapshot.MatchesOriginalDirectoryInput(table, 1, group, &exact));
		REQUIRE(exact.base_directory_proof_entries_compared == group.pages.size());
		for (auto field :
		     {&StoragePageEntry::column_id, &StoragePageEntry::page_ordinal, &StoragePageEntry::first_row_ordinal,
		      &StoragePageEntry::row_count, &StoragePageEntry::page_bytes}) {
			auto changed = group;
			++(changed.pages.back().*field);
			ScanReadMetrics mismatch;
			REQUIRE_FALSE(snapshot.MatchesOriginalDirectoryInput(table, 1, changed, &mismatch));
			REQUIRE(mismatch.base_directory_proof_entries_compared == group.pages.size());
		}
		return;
	}
	if (mode == 4) {
		const auto sources = snapshot.Bases({table_id, 1, 1});
		REQUIRE(sources.size() == 1);
		const auto &reference = sources[0].reference;
		{
			auto file = fs.OpenFile(fs.JoinPath(root, reference.relative_locator),
			                        FileFlags::FILE_FLAGS_READ | FileFlags::FILE_FLAGS_WRITE);
			auto read_offset = [&](idx_t offset) {
				char bytes[8];
				fs.Read(*file, bytes, 8, offset);
				return migration::codec::GetLE64(bytes);
			};
			const auto footer = read_offset(reference.file_size - 32);
			const auto directory = read_offset(footer + 16 + 24);
			const auto payload = read_offset(directory + 32);
			uint8_t byte;
			fs.Read(*file, &byte, 1, payload);
			byte ^= 0x80;
			fs.Write(*file, &byte, 1, payload);
			file->Sync();
		}
		for (idx_t attempt = 0; attempt < 2; ++attempt) {
			ScanReadMetrics metrics;
			REQUIRE_THROWS(read(nullptr, metrics));
			REQUIRE(metrics.base_directory_validations == 0);
			REQUIRE(metrics.base_directory_proof_checks > 0);
			REQUIRE(output.data.GetValue(0, 0).GetValue<int64_t>() == 1);
			REQUIRE(output.data.GetValue(1, 1).IsNull());
		}
		return;
	}
	if (mode == 2) {
		MetadataChanges overlay;
		for (idx_t attempt = 0; attempt < 2; ++attempt) {
			ScanReadMetrics metrics;
			read(&overlay, metrics);
			REQUIRE(metrics.base_directory_validations == 2);
		}
		ScanReadMetrics committed;
		read(nullptr, committed);
		REQUIRE(committed.base_directory_validations == 0);
		return;
	}
	if (mode == 1) {
		std::swap(table.definition.columns[0], table.definition.columns[1]);
	} else {
		++group.pages[1].page_bytes;
	}
	for (idx_t attempt = 0; attempt < 2; ++attempt) {
		ScanReadMetrics metrics;
		REQUIRE_THROWS(read(nullptr, metrics));
		REQUIRE(metrics.base_directory_validations > 0);
		REQUIRE(output.data.GetValue(0, 0).GetValue<int64_t>() == 1);
		REQUIRE(output.data.GetValue(1, 1).IsNull());
	}
}

TEST_CASE("Delta merge preserves interleaved old values and NULLs across updates", "[rocks_original_delta_chunk]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &allocator = manager.GetBufferAllocator();
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("delta-interleave"), 1);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk rows;
	Rows(rows, allocator, {{0, 0}, {1, 1}, {2, 2}, {3, 3}, {4, 4}, {5, 5}, {6, 6}, {7, 7}, {8, 8}});
	insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto apply = [&](std::initializer_list<std::pair<int64_t, std::optional<int64_t>>> changes) {
		auto tx = domain.Begin();
		vector<RowTarget> targets;
		for (const auto &entry : changes) {
			targets.push_back(*tx->Lookup(table, 1, EncodePrimaryKey(entry.first)));
		}
		tx->BeginStatement();
		DataChunk input;
		input.Initialize(allocator, {LogicalType::BIGINT});
		{
			auto writer = FlatVector::Writer<int64_t>(input.data[0], changes.size());
			for (const auto &entry : changes) {
				if (entry.second) {
					writer.WriteValue(*entry.second);
				} else {
					writer.WriteNull();
				}
			}
		}
		tx->Stage(table, 1, MutationKind::UPDATE, input, VALUE_ONLY, targets);
		tx->FinishStatement();
		REQUIRE(Commit(*tx).state == CommitState::COMMITTED);
	};
	apply({{3, std::nullopt}});
	apply({{7, 70}, {1, 10}, {5, 50}});
	auto before = domain.CaptureSnapshot();
	apply({{8, 80}, {2, 20}, {0, 90}, {5, 55}});
	apply({{7, 77}, {2, std::nullopt}});
	const auto old = before->Read(table, 1, 1, 0, 9, VALUE_ONLY);
	const auto current = domain.CaptureSnapshot()->Read(table, 1, 1, 0, 9, VALUE_ONLY);
	const std::array<int64_t, 9> expected {90, 10, 0, 0, 4, 55, 6, 77, 80};
	for (idx_t i = 0; i < expected.size(); ++i) {
		const auto value = current.data.GetValue(0, i);
		if (i == 2 || i == 3) {
			REQUIRE(value.IsNull());
		} else {
			REQUIRE(value.GetValue<int64_t>() == expected[i]);
		}
	}
	REQUIRE(old.data.GetValue(0, 3).IsNull());
	REQUIRE(old.data.GetValue(0, 5).GetValue<int64_t>() == 50);
}

TEST_CASE("Delta subrange traversal preserves value offsets and repeated selected ordinals",
          "[rocks_delta_range_walk]") {
	using namespace domain_detail;
	bool sparse = false;
	SECTION("dense positions") {
	}
	SECTION("sparse positions") {
		sparse = true;
	}
	bool sparse_selection = false;
	SECTION("few probes in a large non-contiguous update") {
		sparse_selection = true;
	}
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath(sparse ? "delta-walk-sparse" : "delta-walk-dense");
	StorageOptions options;
	const uint32_t row_count = sparse_selection ? 512 : 12;
	options.delta_rows_per_range = sparse_selection ? row_count : 8;
	TableId table_id;
	const auto updated = [&](idx_t row) {
		if (sparse_selection) {
			return row % 3 != 0;
		}
		return !sparse || row == 1 || row == 4 || row == 7 || row == 9 || row == 11;
	};
	{
		StorageDomain domain(fs, manager, root, 1, options);
		table_id = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk rows;
		rows.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::BIGINT});
		{
			auto keys = FlatVector::Writer<int64_t>(rows.data[0], row_count);
			auto values = FlatVector::Writer<int64_t>(rows.data[1], row_count);
			for (idx_t row = 0; row < row_count; ++row) {
				keys.WriteValue(int64_t(row));
				values.WriteValue(int64_t(row * 10));
			}
		}
		insert->Stage(table_id, 1, MutationKind::INSERT, rows, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		FlushBase(domain, table_id);
		auto change = domain.Begin();
		vector<RowTarget> targets;
		vector<uint32_t> ordinals;
		for (uint32_t row = 0; row < row_count; ++row) {
			if (updated(row)) {
				targets.push_back(*change->Lookup(table_id, 1, EncodePrimaryKey(int64_t(row))));
				ordinals.push_back(row);
			}
		}
		change->BeginStatement();
		DataChunk values;
		values.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
		{
			auto writer = FlatVector::Writer<int64_t>(values.data[0], ordinals.size());
			for (auto row : ordinals) {
				if (row == 4) {
					writer.WriteNull();
				} else {
					writer.WriteValue(int64_t(100 + row));
				}
			}
		}
		change->Stage(table_id, 1, MutationKind::UPDATE, values, VALUE_ONLY, targets);
		change->FinishStatement();
		REQUIRE(Commit(*change).state == CommitState::COMMITTED);
	}
	auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, options, NativeDeltaOptions {});
	SnapshotCore snapshot(core);
	const auto table = snapshot.Table(table_id);
	const auto group = snapshot.RowGroup(table_id, 1, 1);
	auto check = [&](idx_t first, idx_t count, std::optional<std::span<const uint32_t>> selection = std::nullopt,
	                 bool bound_search = false, bool direct = false, bool ranked = false) {
		StorageReadBatch output;
		Reservation metadata(manager, 4ULL << 20);
		ScanReadMetrics metrics;
		ReadData(snapshot, nullptr, table, 1, group, first, count, VALUE_ONLY, false, output, metadata, false,
		         selection, {}, false, false, nullptr, &metrics);
		const auto slots = selection ? selection->size() : count;
		REQUIRE(output.data.size() == slots);
		for (idx_t slot = 0; slot < slots; ++slot) {
			const auto row = selection ? (*selection)[slot] : first + slot;
			const auto value = output.data.GetValue(0, slot);
			if (updated(row) && row == 4) {
				REQUIRE(value.IsNull());
			} else {
				REQUIRE(value.GetValue<int64_t>() == int64_t(updated(row) ? 100 + row : row * 10));
			}
		}
		idx_t expected = 0;
		for (idx_t row = first; row < first + count; ++row) {
			expected += updated(row);
		}
		REQUIRE(metrics.delta_position_ordinals_examined == (ranked ? 0 : expected));
		if (direct || ranked) {
			REQUIRE(metrics.delta_selection_comparisons == 0);
		}
		if (bound_search) {
			REQUIRE(metrics.delta_selection_comparisons <= 2 * selection->size() + 4);
		}
	};
	if (sparse_selection) {
		const std::array<uint32_t, 5> probes {511, 4, 3, 4, 17};
		check(0, row_count, probes, false, false, true);
		return;
	}
	check(3, 2, std::nullopt, false, true, !sparse);
	check(0, 8, std::nullopt, false, true, !sparse);
	check(8, 4, std::nullopt, false, true, !sparse);
	const std::array<uint32_t, 5> local {6, 4, 3, 4, 6};
	check(3, 4, local, false, false, !sparse);
	const std::array<uint32_t, 6> contiguous {4, 5, 6, 7, 8, 9};
	check(4, 6, contiguous, false, true);
	const std::array<uint32_t, 6> repeated {4, 5, 6, 7, 7, 9};
	check(4, 6, repeated);
	check(5, 1, std::nullopt, false, true, !sparse);
	check(7, 3);
	const std::array<uint32_t, 4> selection {8, 7, 8, 9};
	check(7, 3, selection);
	check(11, 1, std::nullopt, false, true, true);
	const std::array<uint32_t, 12> all {11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0};
	check(0, 12, all, true);
	const std::array<uint32_t, 1> single {11};
	check(0, 12, single);
	const std::array<uint32_t, 5> gaps {11, 0, 11, 4, 6};
	check(0, 12, gaps);
	const std::array<uint32_t, 0> empty {};
	check(0, 12, empty);
	for (uint32_t first = 0; first < 12; ++first) {
		const std::array<uint32_t, 4> edges {11, first, first, 11};
		const bool covered = sparse ? first == 11 : first >= options.delta_rows_per_range;
		check(first, 12 - first, edges, false, false, covered);
	}
}

TEST_CASE("Small pending batches keep owned manifest copies proportional to the read range",
          "[rocks_manifest_read_range]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("manifest-read-range");
	StorageOptions options;
	options.base.page_rows = 2;
	TableId table_id;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		table_id = Seed(domain);
		for (int64_t first = 0; first < 32; first += 2) {
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk rows;
			auto value = [](int64_t id) -> std::optional<int64_t> {
				return id % 5 ? std::optional<int64_t>(id * 10) : std::nullopt;
			};
			Rows(rows, manager.GetBufferAllocator(), {{first, value(first)}, {first + 1, value(first + 1)}});
			insert->Stage(table_id, 1, MutationKind::INSERT, rows, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
	}
	auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, options, NativeDeltaOptions {});
	SnapshotCore snapshot(core);
	const auto table = snapshot.Table(table_id);
	const auto group = snapshot.RowGroup(table_id, 1, 1);
	REQUIRE(group.row_count == 32);
	struct RestorePerfLevel {
		rocksdb::PerfLevel previous = rocksdb::GetPerfLevel();
		~RestorePerfLevel() {
			rocksdb::SetPerfLevel(previous);
		}
	} restore_perf;
	rocksdb::SetPerfLevel(rocksdb::kEnableCount);
	rocksdb::get_perf_context()->Reset();
	REQUIRE(snapshot.Bases({table_id, 1, 1}).size() == 16);
	CHECK(rocksdb::get_perf_context()->get_read_bytes == 0);
	for (const auto range : {std::pair<idx_t, idx_t> {0, 1},
	                         {3, 1},
	                         {15, 1},
	                         {31, 1},
	                         {1, 4},
	                         {13, 4},
	                         {0, 32},
	                         {16, 0},
	                         {15, 0},
	                         {32, 0}}) {
		const auto first = range.first, count = range.second;
		StorageReadBatch output;
		Reservation work(manager, options.max_metadata_bytes);
		ScanReadMetrics metrics;
		ReadData(snapshot, nullptr, table, 1, group, first, count, BOTH, false, output, work, false, std::nullopt, {},
		         false, false, nullptr, &metrics);
		REQUIRE(output.data.size() == count);
		for (idx_t offset = 0; offset < count; ++offset) {
			const auto id = int64_t(first + offset);
			REQUIRE(output.data.GetValue(0, offset).GetValue<int64_t>() == id);
			const auto value = output.data.GetValue(1, offset);
			if (id % 5) {
				REQUIRE(value.GetValue<int64_t>() == id * 10);
			} else {
				REQUIRE(value.IsNull());
			}
		}
		const auto entries = count ? (first + count - 1) / 2 - first / 2 + 1 : 0;
		REQUIRE(metrics.base_manifest_fetches == 1);
		REQUIRE(metrics.base_coverage_checks == 1);
		REQUIRE(metrics.base_manifest_entries_copied == entries);
		if (count <= 4) {
			REQUIRE(metrics.base_coverage_pages_examined < group.pages.size());
		}
	}
	const RowGroupCoordinate coordinate {table_id, 1, 1};
	auto cached = snapshot.Bases(coordinate);
	auto install = [&] {
		snapshot.bases.erase(coordinate);
		snapshot.bases.emplace(coordinate, cached);
	};
	REQUIRE(snapshot.bases.at(coordinate).disjoint);
	{
		auto middle = std::find_if(cached.begin(), cached.end(),
		                           [](const BaseEntry &entry) { return entry.scope.first_row == 14; });
		REQUIRE(middle != cached.end());
		const auto columns = middle->columns;
		middle->columns = {1};
		install();
		StorageReadBatch output;
		Reservation work(manager, options.max_metadata_bytes);
		REQUIRE_THROWS_MATCHES(
		    ReadData(snapshot, nullptr, table, 1, group, 13, 4, BOTH, false, output, work, false, std::nullopt, {},
		             false, false, nullptr, nullptr),
		    std::exception, ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("no matching Base column")));
		middle->columns = columns;
		install();
	}
	const auto original = cached.front().scope;
	auto exact = snapshot.Bases(coordinate, nullptr, original);
	REQUIRE(exact.size() == 1);
	REQUIRE(exact.front().Object() == cached.front().Object());
	const auto second_scope = cached[1].scope;
	cached[1].scope = original;
	install();
	REQUIRE_FALSE(snapshot.bases.at(coordinate).disjoint);
	REQUIRE(snapshot.Bases(coordinate, nullptr, original).size() == 2);
	cached[1].scope = second_scope;
	std::swap(cached[0], cached[1]);
	install();
	REQUIRE_FALSE(snapshot.bases.at(coordinate).disjoint);
	REQUIRE(snapshot.Bases(coordinate, nullptr, original).size() == 1);
	std::swap(cached[0], cached[1]);
	install();
	REQUIRE(snapshot.Bases(coordinate, nullptr, second_scope, {&cached[1], 1}).size() == 1);
	// A wide source must retain far-edge superseders for its whole-directory validation.
	cached.front().scope.row_count = group.row_count;
	install();
	REQUIRE(snapshot.Bases(coordinate, nullptr, BaseReadScope {1, 1, 0}).size() == 16);
	REQUIRE(snapshot.Bases(coordinate, nullptr, BaseReadScope {1, 1, 31}).size() == 16);
	cached.front().scope = original;
	install();
	BaseEntry private_source = cached.front();
	private_source.scope.row_count = group.row_count;
	REQUIRE(snapshot.Bases(coordinate, nullptr, BaseReadScope {1, 1, 0}, {&private_source, 1}).size() == 16);
	cached.clear();
	auto owned = snapshot.Bases(coordinate, nullptr, BaseReadScope {1, 1, 0});
	REQUIRE(owned.size() == 1);
	snapshot.ReleaseRowGroupCache(coordinate);
	REQUIRE(owned.front().pending->pages.size() == 2);
	owned.front().columns.front() = 99;
	rocksdb::get_perf_context()->Reset();
	const auto reloaded = snapshot.Bases(coordinate);
	CHECK(rocksdb::get_perf_context()->get_read_bytes > 0);
	REQUIRE(reloaded.size() == 16);
	REQUIRE(reloaded.front().columns.front() == 1);
	REQUIRE_THROWS(snapshot.Bases(coordinate, nullptr, BaseReadScope {2, 1, 0}));
	REQUIRE(snapshot.Bases({table_id, 1, 999}).empty());
}

TEST_CASE("Fixed primary target budgets preserve physical prefixes and packed probe identities",
          "[rocks_pk_preflight]") {
	using namespace domain_detail;
	const bool defer_targets = GENERATE(false, true);
	bool sparse = false;
	SECTION("all visible") {
	}
	SECTION("sparse deletes") {
		sparse = true;
	}
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath(string(sparse ? "pk-prefix-sparse" : "pk-prefix-full") +
	                                 (defer_targets ? "-deferred" : "-eager"));
	StorageOptions options;
	TableId table_id;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		table_id = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::BIGINT}, 16);
		{
			auto keys = FlatVector::Writer<int64_t>(input.data[0], 16);
			auto values = FlatVector::Writer<int64_t>(input.data[1], 16);
			for (idx_t row = 0; row < 16; ++row) {
				keys.WriteValue(int64_t(row));
				if (row == 7) {
					values.WriteNull();
				} else {
					values.WriteValue(int64_t(row * 10));
				}
			}
		}
		insert->Stage(table_id, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		FlushBase(domain, table_id);
		if (sparse) {
			auto remove = domain.Begin();
			vector<RowTarget> targets;
			for (int64_t key = 0; key < 16; ++key) {
				if (key != 0 && key != 3 && key != 7 && key != 15) {
					targets.push_back(*remove->Lookup(table_id, 1, EncodePrimaryKey(key)));
				}
			}
			remove->BeginStatement();
			DataChunk empty;
			remove->Stage(table_id, 1, MutationKind::DELETE, empty, {}, targets);
			remove->FinishStatement();
			REQUIRE(Commit(*remove).state == CommitState::COMMITTED);
		}
	}
	auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, options, NativeDeltaOptions {});
	SnapshotCore snapshot(core);
	const auto table = snapshot.Table(table_id);
	const auto group = snapshot.RowGroup(table_id, 1, 1);
	REQUIRE(group.row_count == 16);
	const auto fixed = ReadMetadataBytesPerRow(options, table.definition, BOTH, true);
	const auto payload = sizeof(string) + EncodedPrimaryKeySize(int64_t(0));
	idx_t metadata_used = 0;
	auto read = [&](idx_t count, idx_t limit, std::optional<std::span<const uint32_t>> selection = std::nullopt) {
		StorageReadBatch output;
		Reservation work(manager, limit);
		try {
			ReadData(snapshot, nullptr, table, 1, group, 0, count, BOTH, true, output, work, false, selection, {},
			         false, false, nullptr, nullptr, false, defer_targets);
		} catch (const StorageReadCapacityException &) {
			throw;
		} catch (const std::exception &error) {
			FAIL("count=" << count << " limit=" << limit << " selected=" << bool(selection)
			              << " error=" << error.what());
		}
		metadata_used = work.used;
		return output;
	};
	auto check = [&](const StorageReadBatch &batch, const vector<uint32_t> &ordinals) {
		REQUIRE(batch.data.size() == ordinals.size());
		REQUIRE(batch.TargetCount() == ordinals.size());
		for (idx_t row = 0; row < ordinals.size(); ++row) {
			REQUIRE(batch.data.GetValue(0, row).GetValue<int64_t>() == int64_t(ordinals[row]));
			const auto target = DecodeRowTarget(batch.EncodeTarget(row));
			REQUIRE(target.identity.encoded_primary_key == EncodePrimaryKey(int64_t(ordinals[row])));
			REQUIRE(target.location.ordinal == ordinals[row]);
		}
	};
	vector<uint32_t> visible;
	for (uint32_t row = 0; row < 16; ++row) {
		if (!sparse || row == 0 || row == 3 || row == 7 || row == 15) {
			visible.push_back(row);
		}
	}
	check(read(16, options.max_metadata_bytes), visible);
	const auto extra = metadata_used - 16 * fixed - visible.size() * payload;
	const auto exact = metadata_used;
	const auto tight = 16 * fixed + 8 * payload + extra;
	check(read(16, exact), visible);
	if (sparse) {
		check(read(16, tight), visible);
	} else {
		idx_t prefix = 0;
		try {
			auto output = read(16, tight);
			FAIL("expected a capacity prefix");
		} catch (const StorageReadCapacityException &error) {
			prefix = error.rows;
		}
		REQUIRE(prefix == tight / (fixed + payload));
		visible.resize(prefix);
		check(read(prefix, tight), visible);
	}
	const uint32_t probes[] = {15, 0, 15, 3, 7};
	check(read(16, exact, std::span<const uint32_t>(probes)), {15, 0, 15, 3, 7});
	REQUIRE(read(0, exact).targets.empty());
}
