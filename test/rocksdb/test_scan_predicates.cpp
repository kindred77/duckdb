#include "duckdb/rocksdb/column_page_synopsis.hpp"
#include "mbedtls_wrapper.hpp"
#include "storage_test_helpers.hpp"
#include "../../extension/rocksdb/storage/column_statistics.hpp"
#include "test_exception_matcher.hpp"
#include "../../extension/rocksdb/storage/storage_domain_internal.hpp"
#include "../../third_party/lz4/lz4.hpp"
#include <array>
#include <bit>
#include <limits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/storage/arena_allocator.hpp"

using namespace duckdb;
using namespace duckdb::rocks_storage;
using namespace duckdb::rocks_storage::test_support;

namespace {
struct SynopsisAllocationCounts {
	idx_t calls = 0, live = 0, peak = 0;
};
struct SynopsisAllocatorData : public PrivateAllocatorData {
	explicit SynopsisAllocatorData(SynopsisAllocationCounts &counts) : counts(counts) {
	}
	SynopsisAllocationCounts &counts;
};
data_ptr_t SynopsisAllocate(PrivateAllocatorData *data, idx_t size) {
	auto pointer = data_ptr_cast(std::malloc(size));
	if (pointer) {
		auto &counts = data->Cast<SynopsisAllocatorData>().counts;
		++counts.calls;
		counts.live += size;
		counts.peak = MaxValue(counts.peak, counts.live);
	}
	return pointer;
}
void SynopsisFree(PrivateAllocatorData *data, data_ptr_t pointer, idx_t size) {
	data->Cast<SynopsisAllocatorData>().counts.live -= size;
	std::free(pointer);
}
data_ptr_t SynopsisReallocate(PrivateAllocatorData *data, data_ptr_t pointer, idx_t old_size, idx_t size) {
	auto result = data_ptr_cast(std::realloc(pointer, size));
	if (result || !size) {
		auto &counts = data->Cast<SynopsisAllocatorData>().counts;
		++counts.calls;
		counts.live = counts.live - old_size + size;
		counts.peak = MaxValue(counts.peak, counts.live);
	}
	return result;
}
void CheckPredicateCursor(StorageDomain &domain, TableId table, uint32_t mode) {
	ScanReadPlan plan;
	plan.output_columns = mode == 1 ? vector<uint32_t> {} : vector<uint32_t> {1};
	plan.project_all_when_empty = false;
	plan.batch_rows = 3;
	plan.predicates = {{2, PredicateOperator::GREATER_OR_EQUAL, Value::BIGINT(200)},
	                   {1, PredicateOperator::LESS_OR_EQUAL, Value::BIGINT(28)},
	                   {2, PredicateOperator::IS_NOT_NULL, std::nullopt}};
	auto view = domain.CaptureSnapshot();
	auto cursor = view->OpenColumnScan(table, 1, plan, {}, mode == 3);
	vector<idx_t> sizes;
	vector<int64_t> ids;
	DataChunk retained;
	auto retain_first = [&](DataChunk &data) {
		if (!retained.ColumnCount() && data.ColumnCount()) {
			retained.InitializeEmpty(data.GetTypes());
			retained.Reference(data);
		}
	};
	if (mode == 2) {
		while (auto candidate = cursor->NextCandidates()) {
			REQUIRE(candidate->early.data.ColumnCount() == 0);
			REQUIRE(candidate->token.page_ordinal == 1);
			sizes.push_back(candidate->early.data.size());
			auto selected = cursor->ReadSelected(candidate->token, candidate->row_ordinals);
			retain_first(selected.data);
			for (idx_t row = 0; row < selected.data.size(); ++row) {
				ids.push_back(selected.data.GetValue(0, row).GetValue<int64_t>());
			}
		}
	} else {
		while (auto batch = cursor->Next()) {
			sizes.push_back(batch->data.size());
			retain_first(batch->data);
			REQUIRE(batch->data.ColumnCount() == (mode == 1 ? 0 : 1));
			for (idx_t row = 0; mode != 1 && row < batch->data.size(); ++row) {
				const auto id = batch->data.GetValue(0, row).GetValue<int64_t>();
				ids.push_back(id);
				if (mode == 3) {
					REQUIRE(DecodeBigIntPrimaryKey(batch->targets[row].identity.encoded_primary_key) == id);
					REQUIRE(batch->targets[row].location.ordinal == uint64_t(id - 1));
				}
			}
		}
	}
	REQUIRE(sizes == vector<idx_t>({3, 3, 2}));
	if (mode != 1) {
		REQUIRE(ids == vector<int64_t>({18, 21, 22, 23, 24, 26, 27, 28}));
		cursor.reset();
		view.reset();
		REQUIRE(retained.size() == 3);
		REQUIRE(retained.GetValue(0, 0).GetValue<int64_t>() == 18);
		REQUIRE(retained.GetValue(0, 1).GetValue<int64_t>() == 21);
		REQUIRE(retained.GetValue(0, 2).GetValue<int64_t>() == 22);
	}
}

} // namespace

TEST_CASE("Original cursor predicates filter complete visible pages before output slicing", "[rocks_scan_predicates]") {
	uint32_t mode = 0;
	SECTION("private predicate columns") {
	}
	SECTION("real zero output columns") {
		mode = 1;
	}
	SECTION("zero-column staged candidates") {
		mode = 2;
	}
	SECTION("row targets follow filtered ordinals") {
		mode = 3;
	}
	SECTION("reordered visible predicate columns retain filtered pages and targets") {
		mode = 4;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager,
	                     TestCreatePath("original-predicates-" + std::to_string(mode)), 1);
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
				if (id % 5 == 0) {
					values.WriteNull();
				} else {
					values.WriteValue(id * 10);
				}
			}
		}
		insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
	}
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto change = domain.Begin();
	const auto updated = *change->Lookup(table, 1, EncodePrimaryKey(int64_t(18)));
	const auto deleted = *change->Lookup(table, 1, EncodePrimaryKey(int64_t(19)));
	change->BeginStatement();
	DataChunk values, empty;
	values.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
	FlatVector::Writer<int64_t>(values.data[0], 1).WriteValue(1000);
	change->Stage(table, 1, MutationKind::UPDATE, values, VALUE_ONLY, {&updated, 1});
	change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&deleted, 1});
	change->FinishStatement();
	REQUIRE(Commit(*change).state == CommitState::COMMITTED);
	if (mode == 4) {
		auto view = domain.CaptureSnapshot();
		ScanReadPlan plan;
		plan.output_columns = {2, 1};
		plan.batch_rows = 3;
		plan.allow_pruning = false;
		plan.predicates = {{1, PredicateOperator::GREATER, Value::BIGINT(16)}};
		DataChunk retained;
		for (int64_t lower : {16, 17}) {
			plan.predicates[0].value = Value::BIGINT(lower);
			auto cursor = view->OpenColumnScan(table, 1, plan, {}, true);
			auto expected = lower + 1;
			while (auto batch = cursor->Next()) {
				if (!retained.ColumnCount()) {
					retained.InitializeEmpty(batch->data.GetTypes());
					retained.Reference(batch->data);
				}
				REQUIRE(batch->targets.size() == batch->data.size());
				for (idx_t row = 0; row < batch->data.size(); ++row) {
					if (expected == 19) {
						++expected;
					}
					REQUIRE(batch->data.GetValue(1, row).GetValue<int64_t>() == expected);
					REQUIRE(batch->targets[row].location.ordinal == uint64_t(expected - 1));
					const auto value = batch->data.GetValue(0, row);
					if (expected % 5 == 0) {
						REQUIRE(value.IsNull());
					} else {
						REQUIRE(value.GetValue<int64_t>() == (expected == 18 ? 1000 : expected * 10));
					}
					++expected;
				}
			}
			REQUIRE(expected == 33);
		}
		view.reset();
		REQUIRE(retained.size() == 3);
		REQUIRE(retained.GetValue(0, 1).GetValue<int64_t>() == 1000);
		REQUIRE(retained.GetValue(0, 2).IsNull());
		return;
	}
	CheckPredicateCursor(domain, table, mode);
}

TEST_CASE("Original scan validates every predicate before admission on empty input",
          "[rocks_scan_predicate_validation]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("predicate-preflight"), 1);
	const auto table = Seed(domain);
	auto view = domain.CaptureSnapshot();
	const vector<ColumnPredicate> invalid {
	    {99, PredicateOperator::EQUAL, Value::BIGINT(1)}, {1, PredicateOperator(255), Value::BIGINT(1)},
	    {2, PredicateOperator::EQUAL, std::nullopt},      {2, PredicateOperator::EQUAL, Value(LogicalType::BIGINT)},
	    {2, PredicateOperator::EQUAL, Value::DOUBLE(1)},  {2, PredicateOperator::IS_NULL, Value::BIGINT(1)}};
	ReadRequestOptions limits;
	limits.max_workspace_bytes = 1024;
	for (const auto &bad : invalid) {
		ScanReadPlan plan;
		plan.output_columns = {1};
		plan.predicates = {{1, PredicateOperator::LESS, Value::BIGINT(0)}, bad};
		REQUIRE_THROWS_MATCHES(view->OpenColumnScan(table, 1, plan, limits), std::exception,
		                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("predicate")));
	}
}

TEST_CASE("Original scan predicates preserve typed total ordering NULL and owned constants",
          "[rocks_scan_predicate_types]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("predicate-types"), 1);
	auto create = domain.Begin();
	create->BeginStatement();
	const auto table = create->CreateTable({{{1, LogicalType::BIGINT, false},
	                                         {2, LogicalType::DOUBLE, true},
	                                         {3, LogicalType::VARCHAR, true},
	                                         {4, LogicalType::BOOLEAN, true}},
	                                        1,
	                                        {1}});
	create->FinishStatement();
	REQUIRE(Commit(*create).state == CommitState::COMMITTED);
	const auto nan = std::numeric_limits<double>::quiet_NaN(), inf = std::numeric_limits<double>::infinity();
	const string embedded("a\0z", 3), unicode("\xC3\xA9", 2);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk rows;
	rows.Initialize(manager.GetBufferAllocator(),
	                {LogicalType::BIGINT, LogicalType::DOUBLE, LogicalType::VARCHAR, LogicalType::BOOLEAN});
	{
		auto ids = FlatVector::Writer<int64_t>(rows.data[0], 6);
		for (int64_t id = 1; id <= 6; ++id) {
			ids.WriteValue(id);
		}
		auto numbers = FlatVector::Writer<double>(rows.data[1], 6);
		for (double number : {nan, -0.0, 0.0, -inf, inf}) {
			numbers.WriteValue(number);
		}
		numbers.WriteNull();
		auto texts = FlatVector::Writer<string_t>(rows.data[2], 6);
		for (const auto &text : vector<string> {"a", embedded, unicode, "", "z"}) {
			texts.WriteValue(string_t(text));
		}
		texts.WriteNull();
		auto flags = FlatVector::Writer<bool>(rows.data[3], 6);
		flags.WriteValue(false);
		flags.WriteValue(true);
		flags.WriteValue(false);
		flags.WriteValue(true);
		flags.WriteNull();
		flags.WriteValue(true);
	}
	const std::array<uint32_t, 4> all {1, 2, 3, 4};
	insert->Stage(table, 1, MutationKind::INSERT, rows, all);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto view = domain.CaptureSnapshot();
	auto check = [&](ColumnPredicate predicate, const vector<int64_t> &expected) {
		ScanReadPlan plan;
		plan.output_columns = {1};
		plan.predicates = {std::move(predicate)};
		auto cursor = view->OpenColumnScan(table, 1, plan);
		vector<int64_t> ids;
		while (auto batch = cursor->Next()) {
			REQUIRE(batch->data.ColumnCount() == 1);
			for (idx_t row = 0; row < batch->data.size(); ++row) {
				ids.push_back(batch->data.GetValue(0, row).GetValue<int64_t>());
			}
		}
		REQUIRE(ids == expected);
	};
	check({2, PredicateOperator::EQUAL, Value::DOUBLE(nan)}, {1});
	check({2, PredicateOperator::GREATER, Value::DOUBLE(inf)}, {1});
	check({2, PredicateOperator::LESS, Value::DOUBLE(nan)}, {2, 3, 4, 5});
	check({2, PredicateOperator::EQUAL, Value::DOUBLE(-0.0)}, {2, 3});
	check({2, PredicateOperator::GREATER_OR_EQUAL, Value::DOUBLE(0.0)}, {1, 2, 3, 5});
	check({2, PredicateOperator::LESS_OR_EQUAL, Value::DOUBLE(0.0)}, {2, 3, 4});
	check({2, PredicateOperator::IS_NULL, std::nullopt}, {6});
	check({2, PredicateOperator::IS_NOT_NULL, std::nullopt}, {1, 2, 3, 4, 5});
	check({3, PredicateOperator::EQUAL, Value(embedded)}, {2});
	check({3, PredicateOperator::LESS, Value("z")}, {1, 2, 4});
	check({3, PredicateOperator::GREATER_OR_EQUAL, Value("z")}, {3, 5});
	check({4, PredicateOperator::LESS, Value::BOOLEAN(true)}, {1, 3});
	check({4, PredicateOperator::GREATER_OR_EQUAL, Value::BOOLEAN(true)}, {2, 4, 6});
	check({4, PredicateOperator::IS_NULL, std::nullopt}, {5});
	ScanReadPlan combined;
	combined.output_columns = {1};
	combined.predicates = {{2, PredicateOperator::GREATER_OR_EQUAL, Value::DOUBLE(0.0)},
	                       {3, PredicateOperator::LESS, Value("z")},
	                       {4, PredicateOperator::LESS_OR_EQUAL, Value::BOOLEAN(true)}};
	auto conjunction = view->OpenColumnScan(table, 1, combined);
	auto both = conjunction->Next();
	REQUIRE(both);
	REQUIRE(both->data.size() == 2);
	REQUIRE(both->data.GetValue(0, 0).GetValue<int64_t>() == 1);
	REQUIRE(both->data.GetValue(0, 1).GetValue<int64_t>() == 2);
	ScanReadPlan plan;
	plan.output_columns = {1};
	plan.predicates = {{3, PredicateOperator::EQUAL, Value(embedded)}};
	auto cursor = view->OpenColumnScan(table, 1, plan);
	plan.predicates[0].value = Value("changed");
	plan.predicates.clear();
	auto selected = cursor->Next();
	REQUIRE(selected);
	cursor.reset();
	view.reset();
	REQUIRE(selected->data.size() == 1);
	REQUIRE(selected->data.GetValue(0, 0).GetValue<int64_t>() == 2);
	auto fresh = domain.CaptureSnapshot();
	fresh->Table(table);
	plan.predicates = {{3, PredicateOperator::EQUAL, Value(string(65536, 'x'))}};
	ReadRequestOptions limits;
	limits.max_workspace_bytes = 128 * 1024;
	const auto before = manager.GetUsedMemory();
	REQUIRE_THROWS(fresh->OpenColumnScan(table, 1, plan, limits));
	REQUIRE(manager.GetUsedMemory() == before);
	REQUIRE_THROWS(Value(string(1, char(0xff))));
	plan.predicates = {{3, PredicateOperator::EQUAL, Value("a")}};
	std::stop_source stop;
	ReadRequestOptions cancellable;
	cancellable.stop_token = stop.get_token();
	auto cancelled = fresh->OpenColumnScan(table, 1, plan, cancellable);
	auto held = cancelled->Next();
	REQUIRE(held);
	stop.request_stop();
	REQUIRE_THROWS_MATCHES(cancelled->Next(), std::exception,
	                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("cancelled")));
	cancelled.reset();
	REQUIRE(held->data.GetValue(0, 0).GetValue<int64_t>() == 1);
}

TEST_CASE("Original predicate column validation rejects malformed visible source values",
          "[rocks_scan_predicate_source]") {
	using namespace domain_detail;
	bool non_nullable = false;
	SECTION("invalid UTF8 value") {
	}
	SECTION("NULL in nonnullable predicate column") {
		non_nullable = true;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath(non_nullable ? "predicate-nonnullable-source" : "predicate-utf8-source");
	TableId table;
	StorageTableInfo metadata;
	{
		StorageDomain domain(fs, manager, root, 1);
		auto create = domain.Begin();
		create->BeginStatement();
		table = create->CreateTable({{{1, LogicalType::BIGINT, false}, {2, LogicalType::VARCHAR, true}}, 1, {1}});
		create->FinishStatement();
		REQUIRE(Commit(*create).state == CommitState::COMMITTED);
		if (!non_nullable) {
			auto invalid = domain.Begin();
			invalid->BeginStatement();
			DataChunk bad;
			bad.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR});
			FlatVector::Writer<int64_t>(bad.data[0], 1).WriteValue(1);
			FlatVector::Writer<string_t>(bad.data[1], 1).WriteValue(string_t(string(1, char(0xff))));
			REQUIRE_THROWS_MATCHES(invalid->Stage(table, 1, MutationKind::INSERT, bad, BOTH), std::exception,
			                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("Invalid unicode")));
			invalid->Rollback();
			REQUIRE(domain.CaptureSnapshot()->RowGroups(table, 1).empty());
		}
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk rows;
		rows.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR});
		FlatVector::Writer<int64_t>(rows.data[0], 1).WriteValue(1);
		{
			auto text = FlatVector::Writer<string_t>(rows.data[1], 1);
			if (non_nullable) {
				text.WriteNull();
			} else {
				text.WriteValue(string_t("x"));
			}
		}
		insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		metadata = domain.CaptureSnapshot()->Table(table);
	}
	if (non_nullable) {
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		metadata.definition.columns[1].nullable = false;
		Check(core->db->Put(migration::ForegroundWriteOptions(true), Key(KeyDomain::TABLE_METADATA, 1, table),
		                    EncodeTable(metadata)));
	} else {
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		Vector text(LogicalType::VARCHAR);
		FlatVector::Writer<string_t>(text, 1).WriteValue(string_t(string(1, char(0xff))));
		const DeltaKey key {{KeyDomain::DELTA, 1, table, 1}, 1, 1, 0};
		const DeltaPosition position[] {{0}};
		auto bytes = EncodeDeltaRecord(key, position, text, {4096, 1, 1}, manager.GetBufferAllocator(), 1024);
		Check(core->db->Put(migration::ForegroundWriteOptions(true), EncodeDeltaKey(key), bytes.View()));
	}
	StorageDomain domain(fs, manager, root, 1);
	auto view = domain.CaptureSnapshot();
	ScanReadPlan plan;
	plan.output_columns = {1};
	plan.predicates = {{2, PredicateOperator::IS_NULL, std::nullopt}};
	auto cursor = view->OpenColumnScan(table, 1, plan);
	REQUIRE_THROWS(cursor->Next());
	REQUIRE_THROWS(cursor->Next());
}

namespace {
void CheckOriginalSynopsisPruning(StorageDomain &domain, TableId table, Allocator &allocator) {
	auto before = domain.CaptureSnapshot();
	ScanReadPlan plan;
	plan.output_columns = {1};
	plan.batch_rows = 2;
	plan.collect_metrics = true;
	plan.allow_pruning = true;
	plan.predicates = {{2, PredicateOperator::GREATER, Value::BIGINT(90)}};
	auto cursor = before->OpenColumnScan(table, 1, plan);
	auto output = cursor->Next();
	REQUIRE(output);
	REQUIRE(output->data.GetValue(0, 0).template GetValue<int64_t>() == 4);
	REQUIRE(output->data.GetValue(0, 1).template GetValue<int64_t>() == 5);
	REQUIRE_FALSE(cursor->Next());
	REQUIRE(cursor->metrics()->pages_skipped == 1);
	REQUIRE(cursor->metrics()->rows_pruned == 3);
	REQUIRE(cursor->metrics()->candidate_rows_after_pruning == 3);
	REQUIRE(cursor->metrics()->base_pages_decoded == 2);
	REQUIRE(cursor->metrics()->synopsis_gets == 3);
	plan.allow_pruning = false;
	auto full = before->OpenColumnScan(table, 1, plan);
	REQUIRE(full->Next()->data.size() == 2);
	REQUIRE_FALSE(full->Next());
	REQUIRE(full->metrics()->synopsis_gets == 0);
	REQUIRE(full->metrics()->base_pages_decoded == 4);
	plan.allow_pruning = true;
	plan.predicates[0].value = Value::BIGINT(900);
	auto excluded = before->OpenColumnScan(table, 1, plan);
	REQUIRE_FALSE(excluded->Next());
	REQUIRE(excluded->metrics()->groups_skipped == 1);
	REQUIRE(excluded->metrics()->rows_pruned == 6);
	REQUIRE(excluded->metrics()->pages_considered == 0);
	REQUIRE(excluded->metrics()->base_gets == 0);
	auto update = domain.Begin();
	const auto target = *update->Lookup(table, 1, EncodePrimaryKey(int64_t(2)));
	update->BeginStatement();
	DataChunk value;
	value.Initialize(allocator, {LogicalType::BIGINT});
	FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(1000);
	update->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
	update->FinishStatement();
	auto private_view = std::make_unique<StorageSnapshot>(*update);
	auto private_scan = private_view->OpenColumnScan(table, 1, plan);
	REQUIRE(private_scan->Next()->data.GetValue(0, 0).template GetValue<int64_t>() == 2);
	REQUIRE_FALSE(private_scan->Next());
	REQUIRE(private_scan->metrics()->groups_skipped == 0);
	REQUIRE(private_scan->metrics()->pages_skipped == 1);
	REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	auto current = domain.CaptureSnapshot();
	auto changed = current->OpenColumnScan(table, 1, plan);
	REQUIRE(changed->Next()->data.GetValue(0, 0).template GetValue<int64_t>() == 2);
	REQUIRE_FALSE(changed->Next());
	REQUIRE(changed->metrics()->pages_skipped == 1);
	auto frozen = before->OpenColumnScan(table, 1, plan);
	REQUIRE_FALSE(frozen->Next());
	REQUIRE(frozen->metrics()->groups_skipped == 1);
}
} // namespace

TEST_CASE("Original synopsis pruning respects physical pages and dirty update visibility",
          "[rocks_original_synopsis]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("original-synopsis"), 1);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk first;
	Rows(first, manager.GetBufferAllocator(), {{1, 10}, {2, std::nullopt}, {3, 30}});
	insert->Stage(table, 1, MutationKind::INSERT, first, BOTH);
	DataChunk second;
	Rows(second, manager.GetBufferAllocator(), {{4, 100}, {5, 110}, {6, std::nullopt}});
	insert->Stage(table, 1, MutationKind::INSERT, second, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	CheckOriginalSynopsisPruning(domain, table, manager.GetBufferAllocator());
}

TEST_CASE("Isolated and consecutive page skips respect group boundaries and the cursor snapshot",
          "[rocks_synopsis_runs]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 35;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("synopsis-runs"), 1, options);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	for (int64_t id = 1; id <= 70; ++id) {
		DataChunk page;
		Rows(page, manager.GetBufferAllocator(), {{id, id >= 31 && id <= 39 ? 0 : id % 2}});
		insert->Stage(table, 1, MutationKind::INSERT, page, BOTH);
	}
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	ScanReadPlan plan;
	plan.output_columns = {1};
	plan.batch_rows = 1;
	plan.collect_metrics = true;
	plan.allow_pruning = true;
	plan.predicates = {{2, PredicateOperator::GREATER, Value::BIGINT(0)}};
	auto before = domain.CaptureSnapshot();
	auto cursor = before->OpenColumnScan(table, 1, plan);
	for (int64_t id : {1, 3}) {
		auto next = cursor->Next();
		REQUIRE(next);
		REQUIRE(next->data.GetValue(0, 0) == Value::BIGINT(id));
	}
	auto update = domain.Begin();
	const auto target = *update->Lookup(table, 1, EncodePrimaryKey(int64_t(8)));
	update->BeginStatement();
	DataChunk value;
	value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
	FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(1);
	update->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
	update->FinishStatement();
	REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	for (int64_t id = 5; id <= 69; id += 2) {
		if (id >= 31 && id <= 39) {
			continue;
		}
		auto next = cursor->Next();
		REQUIRE(next);
		REQUIRE(next->data.GetValue(0, 0) == Value::BIGINT(id));
	}
	REQUIRE_FALSE(cursor->Next());
	REQUIRE(cursor->metrics()->pages_skipped == 40);
	REQUIRE(cursor->metrics()->synopsis_decodes == 72);
	const auto &work = *cursor->metrics();
	REQUIRE(work.synopsis_iterator_attempts > 0);
	REQUIRE(work.synopsis_pinned_gets > 0);
	REQUIRE(work.synopsis_private_hits == 0);
	REQUIRE(work.synopsis_pinned_gets + work.synopsis_iterator_attempts == work.synopsis_gets);
	REQUIRE(work.cursor_open_ns > 0);
	REQUIRE(work.synopsis_fetch_ns > 0);
	REQUIRE(work.synopsis_decode_ns > 0);
	auto current = domain.CaptureSnapshot();
	auto bounded = current->OpenColumnScan(table, 1, plan, {}, ColumnScanRange {0, 1, 2, 18}, false);
	for (int64_t id : {3, 5, 7, 8, 9, 11, 13, 15, 17}) {
		auto next = bounded->Next();
		REQUIRE(next);
		REQUIRE(next->data.GetValue(0, 0) == Value::BIGINT(id));
	}
	REQUIRE_FALSE(bounded->Next());
}

TEST_CASE("Sparse updates dirty only touched synopsis pages in either target order", "[rocks_original_synopsis]") {
	struct UpdateCase {
		const char *path;
		vector<int64_t> ids;
		idx_t skipped;
	};
	const UpdateCase cases[] = {{"dirty-forward", {3, 4, 9}, 4},
	                            {"dirty-reverse", {9, 4, 3}, 4},
	                            {"dirty-last", {11, 12}, 5},
	                            {"dirty-edges", {1, 12}, 4},
	                            {"dirty-middle", {3, 12, 4}, 4}};
	for (const auto &item : cases) {
		CAPTURE(item.path);
		DuckDB db(nullptr);
		auto &manager = BufferManager::GetBufferManager(*db.instance);
		auto &allocator = manager.GetBufferAllocator();
		StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath(item.path), 1);
		const auto table = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		for (int64_t i = 0; i < 6; ++i) {
			DataChunk rows;
			Rows(rows, allocator, {{2 * i + 1, 10}, {2 * i + 2, 20}});
			insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
		}
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		auto update = domain.Begin();
		vector<RowTarget> targets;
		for (auto id : item.ids) {
			targets.push_back(*update->Lookup(table, 1, EncodePrimaryKey(id)));
		}
		auto expected = item.ids;
		std::sort(expected.begin(), expected.end());
		update->BeginStatement();
		DataChunk values;
		values.Initialize(allocator, {LogicalType::BIGINT});
		{
			auto writer = FlatVector::Writer<int64_t>(values.data[0], targets.size());
			for (idx_t i = 0; i < targets.size(); ++i) {
				writer.WriteValue(100);
			}
		}
		update->Stage(table, 1, MutationKind::UPDATE, values, VALUE_ONLY, targets);
		update->FinishStatement();
		REQUIRE(Commit(*update).state == CommitState::COMMITTED);
		auto current = domain.CaptureSnapshot();
		ScanReadPlan plan;
		plan.output_columns = {1};
		plan.batch_rows = 2;
		plan.collect_metrics = true;
		plan.allow_pruning = true;
		plan.predicates = {{2, PredicateOperator::GREATER, Value::BIGINT(90)}};
		auto cursor = current->OpenColumnScan(table, 1, plan);
		vector<int64_t> actual;
		while (auto chunk = cursor->Next()) {
			for (idx_t i = 0; i < chunk->data.size(); ++i) {
				actual.push_back(chunk->data.GetValue(0, i).GetValue<int64_t>());
			}
		}
		REQUIRE(actual == expected);
		REQUIRE(cursor->metrics()->pages_skipped == item.skipped);
	}
}

TEST_CASE("Synopsis endpoints own selected strings and respect dictionary validity", "[rocks_synopsis_endpoints]") {
	StorageColumn column {2, LogicalType::VARCHAR, true};
	const auto prefix = string(30, 'p') + string(1, '\0');
	const auto low = prefix + "a";
	const auto high = prefix + "z";
	auto summary = [&] {
		Vector source(LogicalType::VARCHAR);
		{
			auto writer = FlatVector::Writer<string_t>(source, 5);
			writer.WriteValue(string(synopsis::STRING_BYTES + 1, 'x'));
			writer.WriteValue(low);
			writer.WriteNull();
			writer.WriteValue(high);
			writer.WriteValue(prefix + "k");
		}
		SelectionVector selection(5);
		selection.set_index(0, 4);
		selection.set_index(1, 3);
		selection.set_index(2, 2);
		selection.set_index(3, 1);
		selection.set_index(4, 3);
		Vector selected(source, selection, 5);
		auto required = column;
		required.nullable = false;
		REQUIRE_THROWS(synopsis::Build(required, 1, 0, 0, selected));
		REQUIRE_THROWS(synopsis::Build(required, 1, 0, 0, selected, true));
		auto typed = synopsis::Build(column, 1, 0, 0, selected, true);
		auto &allocator = Allocator::DefaultAllocator();
		REQUIRE(synopsis::Encode(column, typed, allocator) ==
		        synopsis::Encode(column, synopsis::Build(column, 1, 0, 0, selected), allocator));
		return typed;
	}();
	REQUIRE(summary.coverage == synopsis::Coverage::SUPPORTED);
	REQUIRE(summary.has_null);
	REQUIRE(summary.has_non_null);
	REQUIRE(StringValue::Get(*summary.minimum) == low);
	REQUIRE(StringValue::Get(*summary.maximum) == high);
	auto &allocator = Allocator::DefaultAllocator();
	DataChunk scratch;
	auto encoded = synopsis::Encode(column, summary, allocator);
	auto decoded = synopsis::Decode(column, encoded, 1, 0, 0, 5, allocator, &scratch);
	encoded.clear();
	REQUIRE(StringValue::Get(*decoded.minimum) == low);
	REQUIRE(StringValue::Get(*decoded.maximum) == high);
}

TEST_CASE("Insert synopsis preserves integer extrema and unknown string coverage", "[rocks_synopsis_endpoints]") {
	auto compare = [](const Vector &input) {
		StorageColumn column {1, input.GetType(), true};
		auto &allocator = Allocator::DefaultAllocator();
		const auto original = synopsis::Build(column, 1, 0, 0, input);
		const auto typed = synopsis::Build(column, 1, 0, 0, input, true);
		REQUIRE(synopsis::Encode(column, original, allocator) == synopsis::Encode(column, typed, allocator));
	};
	Vector numbers(LogicalType::BIGINT);
	{
		auto writer = FlatVector::Writer<int64_t>(numbers, 4);
		writer.WriteValue(0);
		writer.WriteValue(INT64_MAX);
		writer.WriteNull();
		writer.WriteValue(INT64_MIN);
	}
	compare(numbers);
	SelectionVector selection(3);
	selection.set_index(0, 3);
	selection.set_index(1, 2);
	selection.set_index(2, 3);
	Vector subset(numbers, selection, 3);
	compare(subset);
	Vector nulls(Value(LogicalType::BIGINT), count_t(8));
	compare(nulls);
	Vector strings(LogicalType::VARCHAR);
	{
		auto writer = FlatVector::Writer<string_t>(strings, 3);
		writer.WriteValue("first");
		writer.WriteNull();
		writer.WriteValue(string(synopsis::STRING_BYTES + 1, 'x'));
	}
	compare(strings);
}

TEST_CASE("Direct synopsis reads reject invalid endpoint bitmaps and missing extrema", "[rocks_synopsis_direct]") {
	StorageColumn column {1, LogicalType::BIGINT, true};
	Vector input(LogicalType::BIGINT);
	{
		auto writer = FlatVector::Writer<int64_t>(input, 2);
		writer.WriteValue(-42);
		writer.WriteValue(123);
	}
	auto &allocator = Allocator::DefaultAllocator();
	auto summary = synopsis::Build(column, 1, 0, synopsis::GROUP_PAGE, input);
	auto encoded = synopsis::Encode(column, summary, allocator);
	DataChunk scratch;
	auto read = [&] {
		return synopsis::Decode(column, encoded, 1, 0, synopsis::GROUP_PAGE, 2, allocator, &scratch);
	};
	auto valid = read();
	REQUIRE(valid.max_page_minimum->GetValue<int64_t>() == -42);
	REQUIRE(valid.min_page_maximum->GetValue<int64_t>() == 123);
	SECTION("missing extrema") {
		encoded[28] = 1;
	}
	SECTION("NULL endpoint") {
		encoded[32 + 64] = 1;
	}
	SECTION("nonzero unused bits") {
		encoded[32 + 64] = char(0x80);
	}
	const auto length = encoded.size() - 32;
	duckdb_mbedtls::MbedTlsWrapper::ComputeSha256Hash(encoded.data(), length, encoded.data() + length);
	REQUIRE_THROWS(read());
}

TEST_CASE("Original synopsis scratch reuses native allocations after bounded warmup", "[rocks_synopsis_scratch]") {
	SynopsisAllocationCounts counts;
	{
		Allocator allocator(SynopsisAllocate, SynopsisFree, SynopsisReallocate,
		                    make_uniq<SynopsisAllocatorData>(counts));
		DataChunk scratch;
		std::array<uint8_t, synopsis::MAX_ENCODED_BYTES> bytes {};
		vector<synopsis::ColumnSynopsis> retained;
		for (const auto &type : vector<LogicalType> {LogicalType::VARCHAR, LogicalType::BIGINT, LogicalType::DOUBLE,
		                                             LogicalType::BOOLEAN}) {
			vector<Value> endpoints;
			if (type.id() == LogicalTypeId::VARCHAR) {
				endpoints = {Value(string(100, 'a')), Value(string(120, 'z'))};
			} else if (type.id() == LogicalTypeId::BIGINT) {
				endpoints = {Value::BIGINT(10), Value::BIGINT(20)};
			} else if (type.id() == LogicalTypeId::DOUBLE) {
				endpoints = {Value::DOUBLE(1.25), Value::DOUBLE(5.5)};
			} else {
				endpoints = {Value::BOOLEAN(false), Value::BOOLEAN(true)};
			}
			StorageColumn column {2, type, true};
			Vector input(type);
			input.SetValue(0, endpoints[0]);
			input.SetValue(1, endpoints[1]);
			FlatVector::SetSize(input, 2);
			auto summary = synopsis::Build(column, 1, 1, synopsis::GROUP_PAGE, input);
			auto dirty = summary;
			synopsis::MarkDirty(dirty);
			auto dirty_bytes = synopsis::Encode(column, dirty, Allocator::DefaultAllocator());
			const auto before_dirty = counts.calls;
			auto decoded_dirty = synopsis::Decode(column, dirty_bytes, 1, 1, synopsis::GROUP_PAGE, 2, allocator);
			REQUIRE(decoded_dirty.coverage == synopsis::Coverage::DIRTY);
			REQUIRE_FALSE(decoded_dirty.minimum);
			REQUIRE_FALSE(decoded_dirty.maximum);
			REQUIRE(counts.calls == before_dirty);
			DataChunk cold;
			auto cached_dirty =
			    synopsis::Decode(column, dirty_bytes, 1, 1, synopsis::GROUP_PAGE, 2, allocator, &cold, bytes);
			REQUIRE(cached_dirty.coverage == synopsis::Coverage::DIRTY);
			REQUIRE(counts.calls == before_dirty);
			dirty_bytes.back() ^= 1;
			REQUIRE_THROWS(synopsis::Decode(column, dirty_bytes, 1, 1, synopsis::GROUP_PAGE, 2, allocator));
			auto encoded = synopsis::Encode(column, summary, Allocator::DefaultAllocator());
			auto first = synopsis::Decode(column, encoded, 1, 1, synopsis::GROUP_PAGE, 2, allocator, &scratch, bytes);
			REQUIRE(Value::NotDistinctFrom(*first.minimum, endpoints[0]));
			const auto warm_calls = counts.calls;
			for (idx_t i = 0; i < 100; ++i) {
				auto decoded =
				    synopsis::Decode(column, encoded, 1, 1, synopsis::GROUP_PAGE, 2, allocator, &scratch, bytes);
				REQUIRE(Value::NotDistinctFrom(*decoded.maximum, endpoints[1]));
			}
			CAPTURE(type, counts.calls, warm_calls, counts.peak);
			REQUIRE(counts.calls == warm_calls);
			const auto owned_start = counts.calls;
			for (idx_t i = 0; i < 100; ++i) {
				auto decoded = synopsis::Decode(column, encoded, 1, 1, synopsis::GROUP_PAGE, 2, allocator);
				REQUIRE(Value::NotDistinctFrom(*decoded.maximum, endpoints[1]));
			}
			REQUIRE(counts.calls - owned_start >= 100);
			REQUIRE(counts.peak <= 16384);
			auto corrupt = encoded;
			corrupt.back() ^= 1;
			const auto before_corrupt = counts.calls;
			REQUIRE_THROWS(
			    synopsis::Decode(column, corrupt, 1, 1, synopsis::GROUP_PAGE, 2, allocator, &scratch, bytes));
			REQUIRE(counts.calls == before_corrupt);
			Vector nulls(type);
			nulls.SetValue(0, Value(type));
			nulls.SetValue(1, Value(type));
			FlatVector::SetSize(nulls, 2);
			auto null_summary = synopsis::Build(column, 1, 1, synopsis::GROUP_PAGE, nulls);
			auto null_encoded = synopsis::Encode(column, null_summary, Allocator::DefaultAllocator());
			auto null_decoded =
			    synopsis::Decode(column, null_encoded, 1, 1, synopsis::GROUP_PAGE, 2, allocator, &scratch, bytes);
			REQUIRE(null_decoded.has_null);
			REQUIRE_FALSE(null_decoded.has_non_null);
			REQUIRE_FALSE(null_decoded.minimum);
			REQUIRE_FALSE(null_decoded.maximum);
			Vector empty(type);
			FlatVector::SetSize(empty, 0);
			auto empty_summary = synopsis::Build(column, 1, 1, synopsis::GROUP_PAGE, empty);
			auto empty_encoded = synopsis::Encode(column, empty_summary, Allocator::DefaultAllocator());
			auto empty_decoded =
			    synopsis::Decode(column, empty_encoded, 1, 1, synopsis::GROUP_PAGE, 0, allocator, &scratch, bytes);
			REQUIRE_FALSE(empty_decoded.has_null);
			REQUIRE_FALSE(empty_decoded.has_non_null);
			REQUIRE_FALSE(empty_decoded.minimum);
			REQUIRE_FALSE(empty_decoded.maximum);
			auto recovered =
			    synopsis::Decode(column, encoded, 1, 1, synopsis::GROUP_PAGE, 2, allocator, &scratch, bytes);
			REQUIRE(Value::NotDistinctFrom(*recovered.maximum, endpoints[1]));
			retained.push_back(std::move(first));
		}
		scratch.Destroy();
		std::fill(bytes.begin(), bytes.end(), 0xEE);
		REQUIRE(StringValue::Get(*retained[0].minimum) == string(100, 'a'));
		REQUIRE(StringValue::Get(*retained[0].maximum) == string(120, 'z'));
		REQUIRE(retained[1].maximum->GetValue<int64_t>() == 20);
		REQUIRE(counts.live == 0);
	}
	REQUIRE(counts.live == 0);
}

TEST_CASE("Original synopsis codec retains bounded checksummed coverage and Page intersection proofs",
          "[rocks_synopsis_codec]") {
	DuckDB db(nullptr);
	auto &allocator = BufferAllocator::Get(*db.instance);
	StorageColumn column {2, LogicalType::BIGINT, true};
	Vector values(LogicalType::BIGINT);
	{
		auto writer = FlatVector::Writer<int64_t>(values, 3);
		writer.WriteValue(10);
		writer.WriteNull();
		writer.WriteValue(30);
	}
	auto page = synopsis::Build(column, 1, 1, 0, values);
	auto encoded = synopsis::Encode(column, page, allocator);
	std::array<uint8_t, 145> golden {};
	golden[0] = 0x33;
	golden[1] = 0x5a;
	golden[2] = 0x48;
	golden[3] = 0x59;
	golden[4] = 6;
	golden[6] = 1;
	golden[7] = 2;
	golden[8] = 1;
	golden[12] = 1;
	golden[20] = 3;
	golden[24] = 81;
	golden[28] = 3;
	golden[29] = 3;
	golden[32] = 0x32;
	golden[33] = 0x50;
	golden[34] = 0x48;
	golden[35] = 0x59;
	golden[36] = 6;
	golden[40] = 1;
	golden[44] = 1;
	golden[52] = 2;
	golden[56] = 1;
	golden[60] = 16;
	golden[64] = 1;
	golden[97] = 10;
	golden[105] = 30;
	const std::array<uint8_t, 32> digest {0x3c, 0xdf, 0x14, 0xa1, 0x6e, 0x7c, 0xe7, 0x0f, 0x97, 0x1a, 0xd7,
	                                      0xc1, 0xd4, 0x29, 0xdf, 0xfe, 0xfa, 0x3b, 0x4c, 0x01, 0xe4, 0x69,
	                                      0xa5, 0xf9, 0x9d, 0x48, 0xce, 0x3a, 0x8f, 0xb6, 0xe2, 0x95};
	std::copy(digest.begin(), digest.end(), golden.begin() + 113);
	REQUIRE(encoded == string(reinterpret_cast<const char *>(golden.data()), golden.size()));
	auto decoded = synopsis::Decode(column, encoded, 1, 1, 0, 3, allocator);
	REQUIRE(decoded.minimum->GetValue<int64_t>() == 10);
	REQUIRE(decoded.maximum->GetValue<int64_t>() == 30);
	REQUIRE(decoded.has_null);
	REQUIRE_FALSE(synopsis::MayMatch(column, decoded, {2, PredicateOperator::GREATER, Value::BIGINT(30)}));
	REQUIRE(synopsis::MayMatch(column, decoded, {2, PredicateOperator::GREATER_OR_EQUAL, Value::BIGINT(30)}));
	vector<ColumnPredicate> bounds {{2, PredicateOperator::GREATER_OR_EQUAL, Value::BIGINT(30)},
	                                {2, PredicateOperator::LESS, Value::BIGINT(31)}};
	REQUIRE(synopsis::MayMatchAll(column, decoded, bounds));
	bounds.back().value = Value::BIGINT(10);
	REQUIRE_FALSE(synopsis::MayMatchAll(column, decoded, bounds));
	bounds.back().column_id = 3;
	REQUIRE_THROWS(synopsis::MayMatchAll(column, decoded, bounds));
	Vector next(LogicalType::BIGINT);
	{
		auto writer = FlatVector::Writer<int64_t>(next, 2);
		writer.WriteValue(100);
		writer.WriteValue(110);
	}
	auto other = synopsis::Build(column, 1, 1, 1, next);
	synopsis::ColumnSynopsis empty {1, 1, synopsis::GROUP_PAGE, 0};
	auto group = synopsis::Union(column, synopsis::Union(column, empty, page), other);
	REQUIRE(group.rows == 5);
	REQUIRE(group.max_page_minimum->GetValue<int64_t>() == 100);
	REQUIRE(group.min_page_maximum->GetValue<int64_t>() == 30);
	REQUIRE_FALSE(group.every_page_has_null);
	REQUIRE(synopsis::MayMatch(column, group, {2, PredicateOperator::EQUAL, Value::BIGINT(50)}));
	REQUIRE_FALSE(synopsis::EveryPageMayMatch(column, group, {2, PredicateOperator::EQUAL, Value::BIGINT(50)}));
	REQUIRE(synopsis::EveryPageMayMatch(column, group, {2, PredicateOperator::GREATER, Value::BIGINT(0)}));
	REQUIRE(synopsis::AllNonNullValuesMatch(column, group, {2, PredicateOperator::GREATER, Value::BIGINT(0)}));
	auto group_bytes = synopsis::Encode(column, group, allocator);
	auto roundtrip = synopsis::Decode(column, group_bytes, 1, 1, synopsis::GROUP_PAGE, 5, allocator);
	REQUIRE(roundtrip.max_page_minimum->GetValue<int64_t>() == 100);
	synopsis::MarkDirty(group);
	REQUIRE_FALSE(group.minimum);
	REQUIRE_FALSE(group.max_page_minimum);
	REQUIRE(synopsis::MayMatch(column, group, {2, PredicateOperator::GREATER, Value::BIGINT(10000)}));
	REQUIRE_FALSE(synopsis::EveryPageMayMatch(column, group, {2, PredicateOperator::GREATER, Value::BIGINT(0)}));
	REQUIRE(synopsis::Union(column, group, other).coverage == synopsis::Coverage::DIRTY);
	REQUIRE_THROWS(synopsis::Decode(column, encoded, 1, 1, 0, 4, allocator));
	encoded[97] ^= 1;
	REQUIRE_THROWS(synopsis::Decode(column, encoded, 1, 1, 0, 3, allocator));
	StorageColumn text_column {3, LogicalType::VARCHAR, true};
	Vector text(LogicalType::VARCHAR);
	FlatVector::Writer<string_t>(text, 1).WriteValue(string(257, 'x'));
	auto unsupported = synopsis::Build(text_column, 1, 2, 0, text);
	REQUIRE(unsupported.coverage == synopsis::Coverage::UNSUPPORTED);
	REQUIRE_FALSE(unsupported.minimum);
	REQUIRE(synopsis::MayMatch(text_column, unsupported, {3, PredicateOperator::IS_NULL, std::nullopt}));
	const auto unknown = synopsis::Encode(text_column, unsupported, allocator);
	REQUIRE(synopsis::Decode(text_column, unknown, 1, 2, 0, 1, allocator).coverage == synopsis::Coverage::UNSUPPORTED);
	StorageColumn floating {4, LogicalType::DOUBLE, true};
	Vector doubles(LogicalType::DOUBLE);
	{
		auto writer = FlatVector::Writer<double>(doubles, 3);
		writer.WriteValue(-0.0);
		writer.WriteValue(0.0);
		writer.WriteValue(std::numeric_limits<double>::quiet_NaN());
	}
	auto nan = synopsis::Build(floating, 1, 3, 0, doubles);
	REQUIRE(std::signbit(nan.minimum->GetValue<double>()));
	REQUIRE(std::isnan(nan.maximum->GetValue<double>()));
	REQUIRE(synopsis::MayMatch(floating, nan,
	                           {4, PredicateOperator::EQUAL, Value::DOUBLE(std::numeric_limits<double>::quiet_NaN())}));
	REQUIRE_FALSE(synopsis::MayMatch(
	    floating, nan, {4, PredicateOperator::GREATER, Value::DOUBLE(std::numeric_limits<double>::quiet_NaN())}));
}

namespace {
TableId SynopsisFixture(StorageDomain &domain, BufferManager &manager) {
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk first;
	Rows(first, manager.GetBufferAllocator(), {{1, 10}, {2, std::nullopt}, {3, 30}});
	insert->Stage(table, 1, MutationKind::INSERT, first, BOTH);
	DataChunk second;
	Rows(second, manager.GetBufferAllocator(), {{4, 100}, {5, 110}, {6, std::nullopt}});
	insert->Stage(table, 1, MutationKind::INSERT, second, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	return table;
}
void DamageSynopsis(FileSystem &fs, BufferManager &manager, const string &root, TableId table, uint32_t page,
                    bool missing) {
	using namespace domain_detail;
	auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
	const auto key = SynopsisKey(1, table, 1, 1, 1, page);
	auto bytes = core->Get(migration::ForegroundReadOptions(), key);
	REQUIRE(bytes);
	if (missing) {
		Check(core->db->Delete(migration::ForegroundWriteOptions(true), key));
	} else {
		bytes->back() ^= 1;
		Check(core->db->Put(migration::ForegroundWriteOptions(true), key, *bytes));
	}
}
ScanReadPlan SynopsisPlan(int64_t lower) {
	ScanReadPlan plan;
	plan.output_columns = {1};
	plan.collect_metrics = true;
	plan.allow_pruning = true;
	plan.predicates = {{2, PredicateOperator::GREATER, Value::BIGINT(lower)}};
	return plan;
}
} // namespace
TEST_CASE("Original synopsis rebuild is atomic across fold rewrite rollback and abort",
          "[rocks_synopsis_maintenance]") {
	uint32_t mode = 0;
	SECTION("column fold") {
	}
	SECTION("row rewrite") {
		mode = 1;
	}
	SECTION("rollback retains private summary") {
		mode = 2;
	}
	SECTION("aborted statement") {
		mode = 3;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager,
	                     TestCreatePath("synopsis-maintenance-" + std::to_string(mode)), 1);
	const auto table = SynopsisFixture(domain, manager);
	auto update = domain.Begin();
	const auto target = *update->Lookup(table, 1, EncodePrimaryKey(int64_t(2)));
	update->BeginStatement();
	DataChunk value;
	value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
	FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(1000);
	update->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
	update->FinishStatement();
	REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	auto dirty = domain.CaptureSnapshot();
	const auto plan = SynopsisPlan(2000);
	auto before = dirty->OpenColumnScan(table, 1, plan);
	REQUIRE_FALSE(before->Next());
	REQUIRE(before->metrics()->groups_skipped == 0);
	REQUIRE(before->metrics()->base_gets > 0);
	auto maintenance = domain.Begin();
	maintenance->BeginStatement();
	const auto stats = maintenance->StageCompaction(
	    table, 1, 1, CompactionOptions {mode == 1 ? CompactionMode::kRewriteRows : CompactionMode::kAutomatic});
	REQUIRE(stats.groups_compacted == 1);
	if (mode == 3) {
		maintenance->AbortStatement();
		maintenance->Rollback();
	} else {
		maintenance->FinishStatement();
		auto private_view = std::make_unique<StorageSnapshot>(*maintenance);
		auto rebuilt = private_view->OpenColumnScan(table, 1, plan);
		REQUIRE_FALSE(rebuilt->Next());
		REQUIRE(rebuilt->metrics()->groups_skipped == 1);
		REQUIRE(rebuilt->metrics()->base_gets == 0);
		if (mode == 2) {
			maintenance->Rollback();
			auto retained = private_view->OpenColumnScan(table, 1, plan);
			REQUIRE_FALSE(retained->Next());
			REQUIRE(retained->metrics()->groups_skipped == 1);
		} else {
			REQUIRE(Commit(*maintenance).state == CommitState::COMMITTED);
		}
	}
	auto current = domain.CaptureSnapshot();
	auto result = current->OpenColumnScan(table, 1, plan);
	REQUIRE_FALSE(result->Next());
	REQUIRE(result->metrics()->groups_skipped == (mode < 2 ? 1 : 0));
	auto frozen = dirty->OpenColumnScan(table, 1, plan);
	REQUIRE_FALSE(frozen->Next());
	REQUIRE(frozen->metrics()->groups_skipped == 0);
	auto visible = current->OpenColumnScan(table, 1, SynopsisPlan(900));
	auto row = visible->Next();
	REQUIRE(row);
	REQUIRE(row->data.GetValue(0, 0).GetValue<int64_t>() == 2);
	REQUIRE_FALSE(visible->Next());
}
TEST_CASE("Statistics preserve page endpoints under iterator pressure", "[rocks_stats_page_stream]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	for (idx_t slots : {1, 2, 3}) {
		CAPTURE(slots);
		migration::NativeResourceOptions limits;
		limits.max_iterators = slots;
		NativeDeltaOptions backend;
		backend.native_resources = domain_detail::CreateHostNativeResources(manager, limits);
		StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager,
		                     TestCreatePath("stats-pages-" + std::to_string(slots)), 1, StorageOptions {}, backend);
		const auto table = SynopsisFixture(domain, manager);
		StatsOptions options;
		options.collect_synopsis = true;
		const auto stats = domain.CaptureSnapshot()->GetStats(table, 1, options);
		REQUIRE(stats.synopsis_layout->ranges.size() == 6);
		for (const auto &range : stats.synopsis_layout->ranges) {
			CAPTURE(range.column_ordinal, range.page_ordinal);
			const bool second = range.page_ordinal == 1;
			const bool first = range.page_ordinal == 0;
			const int64_t low = range.column_ordinal ? (second ? 100 : 10) : (second ? 4 : 1);
			const int64_t high = range.column_ordinal ? (first ? 30 : 110) : (first ? 3 : 6);
			REQUIRE(range.values->minimum->GetValue<int64_t>() == low);
			REQUIRE(range.values->maximum->GetValue<int64_t>() == high);
		}
	}
}

TEST_CASE("Statistics reject a missing subsequent page instead of consuming the next synopsis",
          "[rocks_stats_page_stream]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("stats-missing-subsequent-page");
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = SynopsisFixture(domain, manager);
	}
	{
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		const auto key = SynopsisKey(1, table, 1, 1, 0, 1);
		REQUIRE(core->Get(migration::ForegroundReadOptions(), key));
		Check(core->db->Delete(migration::ForegroundWriteOptions(true), key));
	}
	StorageDomain domain(fs, manager, root, 1);
	StatsOptions options;
	options.collect_synopsis = true;
	REQUIRE_THROWS_MATCHES(
	    domain.CaptureSnapshot()->GetStats(table, 1, options), std::exception,
	    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("Required column synopsis is missing")));
}

TEST_CASE("Column scans stop consecutive synopsis reads at group boundaries", "[rocks_target_page_stream]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto root = TestCreatePath("target-page-stream");
	StorageOptions options;
	options.rowgroup_max_rows = 4;
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		table = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		for (int64_t id = 1; id <= 8; ++id) {
			DataChunk rows;
			Rows(rows, manager.GetBufferAllocator(), {{id, (id - 1) % 4}});
			insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
		}
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	for (idx_t slots : {1, 3}) {
		migration::NativeResourceOptions limits;
		limits.max_iterators = slots;
		NativeDeltaOptions backend;
		backend.native_resources = CreateHostNativeResources(manager, limits);
		StorageDomain domain(fs, manager, root, 1, options, backend);
		auto view = domain.CaptureSnapshot();
		for (bool targets : {false, true}) {
			auto cursor = view->OpenColumnScan(table, 1, SynopsisPlan(2), {}, targets);
			for (int64_t id : {4, 8}) {
				auto batch = cursor->Next();
				REQUIRE(batch);
				REQUIRE(batch->targets.size() == (targets ? 1 : 0));
				REQUIRE(batch->data.GetValue(0, 0) == Value::BIGINT(id));
			}
			REQUIRE_FALSE(cursor->Next());
			REQUIRE(cursor->metrics()->pages_skipped == 6);
		}
	}
	{
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, options, NativeDeltaOptions {});
		const auto key = SynopsisKey(1, table, 1, 1, 1, 2);
		REQUIRE(core->Get(migration::ForegroundReadOptions(), key));
		Check(core->db->Delete(migration::ForegroundWriteOptions(true), key));
	}
	StorageDomain domain(fs, manager, root, 1, options);
	auto view = domain.CaptureSnapshot();
	for (bool targets : {false, true}) {
		auto cursor = view->OpenColumnScan(table, 1, SynopsisPlan(2), {}, targets);
		REQUIRE_THROWS_MATCHES(
		    cursor->Next(), std::exception,
		    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("Required column synopsis is missing")));
	}
}

TEST_CASE("A later synopsis error is reported when its page is consumed", "[rocks_synopsis_late_error]") {
	bool missing = false;
	SECTION("Missing page") {
		missing = true;
	}
	SECTION("Invalid checksum") {
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath(missing ? "synopsis-later-missing" : "synopsis-later-corrupt");
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
		auto insert = domain.Begin();
		insert->BeginStatement();
		for (int64_t id = 1; id <= 16; ++id) {
			DataChunk page;
			Rows(page, manager.GetBufferAllocator(), {{id, id % 2}});
			insert->Stage(table, 1, MutationKind::INSERT, page, BOTH);
		}
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	DamageSynopsis(fs, manager, root, table, 1, missing);
	StorageDomain domain(fs, manager, root, 1);
	auto view = domain.CaptureSnapshot();
	auto plan = SynopsisPlan(0);
	plan.batch_rows = 1;
	auto prefix = view->OpenColumnScan(table, 1, plan, {}, ColumnScanRange {0, 1, 0, 1});
	REQUIRE(prefix->Next());
	REQUIRE_FALSE(prefix->Next());
	auto cursor = view->OpenColumnScan(table, 1, plan);
	auto first = cursor->Next();
	REQUIRE(first);
	REQUIRE(first->data.GetValue(0, 0) == Value::BIGINT(1));
	REQUIRE(cursor->metrics()->synopsis_decodes == 2);
	auto message = missing ? "Required column synopsis is missing" : "Invalid synopsis checksum";
	REQUIRE_THROWS_MATCHES(cursor->Next(), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains(message)));
	REQUIRE(cursor->metrics()->synopsis_gets == 3);
	REQUIRE(cursor->metrics()->synopsis_decodes == 2);
	REQUIRE(cursor->metrics()->returned_rows == 1);
	REQUIRE_THROWS(cursor->Next());
	REQUIRE(first->data.GetValue(0, 0) == Value::BIGINT(1));
}

TEST_CASE("Original synopsis required metadata fails closed while disabled pruning reads data",
          "[rocks_synopsis_corruption]") {
	bool page = false, missing = false;
	SECTION("missing Group") {
		missing = true;
	}
	SECTION("missing Page") {
		missing = true;
		page = true;
	}
	SECTION("Group checksum") {
	}
	SECTION("Page checksum") {
		page = true;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("synopsis-corruption-" + std::to_string(page) + "-" + std::to_string(missing));
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = SynopsisFixture(domain, manager);
	}
	DamageSynopsis(fs, manager, root, table, page ? 0 : synopsis::GROUP_PAGE, missing);
	StorageDomain domain(fs, manager, root, 1);
	auto view = domain.CaptureSnapshot();
	auto plan = SynopsisPlan(90);
	StatsOptions stats;
	stats.collect_synopsis = true;
	REQUIRE_THROWS(view->GetStats(table, 1, stats));
	auto cursor = view->OpenColumnScan(table, 1, plan);
	REQUIRE_THROWS(cursor->Next());
	REQUIRE(cursor->metrics()->synopsis_gets == (page ? 2 : 1));
	REQUIRE(cursor->metrics()->synopsis_decodes == (page ? 1 : 0));
	REQUIRE(cursor->metrics()->synopsis_pinned_gets == cursor->metrics()->synopsis_gets);
	if (!page && missing) {
		REQUIRE(cursor->metrics()->synopsis_decode_ns == 0);
	}
	REQUIRE(cursor->metrics()->base_gets == 0);
	REQUIRE(cursor->metrics()->returned_rows == 0);
	REQUIRE_THROWS(cursor->Next());
	REQUIRE(cursor->metrics()->synopsis_gets == (page ? 2 : 1));
	plan.allow_pruning = false;
	auto ordinary = view->OpenColumnScan(table, 1, plan);
	auto rows = ordinary->Next();
	REQUIRE(rows);
	REQUIRE(rows->data.size() == 2);
	REQUIRE(rows->data.GetValue(0, 0).GetValue<int64_t>() == 4);
	REQUIRE(rows->data.GetValue(0, 1).GetValue<int64_t>() == 5);
	REQUIRE_FALSE(ordinary->Next());
	auto update = domain.Begin();
	const auto target = *update->Lookup(table, 1, EncodePrimaryKey(int64_t(2)));
	update->BeginStatement();
	DataChunk value;
	value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
	FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(999);
	REQUIRE_THROWS(update->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1}));
	update->Rollback();
}
TEST_CASE("Original Group Page and non-NULL proofs preserve precise filtering", "[rocks_synopsis_proofs]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("synopsis-proof-modes"), 1);
	const auto table = SynopsisFixture(domain, manager);
	auto view = domain.CaptureSnapshot();
	auto cursor = view->OpenColumnScan(table, 1, SynopsisPlan(0));
	vector<int64_t> ids;
	while (auto batch = cursor->Next()) {
		for (idx_t row = 0; row < batch->data.size(); ++row) {
			ids.push_back(batch->data.GetValue(0, row).GetValue<int64_t>());
		}
	}
	REQUIRE(ids == vector<int64_t>({1, 3, 4, 5}));
	const auto *group = std::getenv("YIHUDB_ROCKS_GROUP_PAGE_PROOF");
	const bool omit = !group || std::strcmp(group, "0") != 0;
	const auto *filter = std::getenv("YIHUDB_ROCKS_SYNOPSIS_FILTER_PROOF");
	const bool null_only = !filter || std::strcmp(filter, "0") != 0;
	REQUIRE(cursor->metrics()->synopsis_gets == (omit ? 1 : 3));
	REQUIRE(cursor->metrics()->page_synopsis_checks == (omit ? 0 : 2));
	REQUIRE(cursor->metrics()->predicate_rows == 6);
	REQUIRE(cursor->metrics()->predicate_evaluations == (null_only ? 0 : 6));
	REQUIRE(cursor->metrics()->predicate_null_checks == (null_only ? 6 : 0));
	REQUIRE(cursor->metrics()->returned_rows == 4);
}
TEST_CASE("Original synopsis private append survives rollback without changing the native view",
          "[rocks_synopsis_private]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("synopsis-private-append"),
	                     1);
	const auto table = SynopsisFixture(domain, manager);
	auto original = domain.CaptureSnapshot();
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk rows;
	Rows(rows, manager.GetBufferAllocator(), {{7, 1000}});
	insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
	insert->FinishStatement();
	auto private_view = std::make_unique<StorageSnapshot>(*insert);
	insert->Rollback();
	auto retained = private_view->OpenColumnScan(table, 1, SynopsisPlan(900));
	auto row = retained->Next();
	REQUIRE(row);
	REQUIRE(row->data.GetValue(0, 0).GetValue<int64_t>() == 7);
	REQUIRE_FALSE(retained->Next());
	REQUIRE(retained->metrics()->synopsis_private_hits > 0);
	REQUIRE(retained->metrics()->synopsis_private_hits + retained->metrics()->synopsis_pinned_gets ==
	        retained->metrics()->synopsis_gets);
	auto native = original->OpenColumnScan(table, 1, SynopsisPlan(900));
	REQUIRE_FALSE(native->Next());
	REQUIRE(native->metrics()->groups_skipped == 1);
}

namespace {
void CheckOriginalAnalyzedStatistics(StorageDomain &domain, TableId table, Allocator &allocator) {
	{
		domain.Analyze(table, 1);
		auto captured = domain.CaptureSnapshot();
		auto stats = captured->GetColumnStatistics(table, 1);
		REQUIRE(stats);
		REQUIRE(stats->row_count == 3);
		REQUIRE(stats->columns.size() == 2);
		REQUIRE(stats->columns[0].distinct_count == 3);
		REQUIRE(stats->columns[1].distinct_count == 1);
		REQUIRE(stats->columns[1].null_count == 1);
		REQUIRE(stats->columns[1].value_bytes == 16);
		REQUIRE(stats->columns[1].minimum->GetValue<int64_t>() == 10);
		REQUIRE(stats->columns[1].maximum->GetValue<int64_t>() == 10);
		auto tx = domain.Begin();
		tx->BeginStatement();
		DataChunk input;
		Rows(input, allocator, {{4, 20}});
		tx->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		tx->FinishStatement();
		REQUIRE(Commit(*tx).state == CommitState::COMMITTED);
		REQUIRE_FALSE(domain.CaptureSnapshot()->GetColumnStatistics(table, 1));
		REQUIRE(captured->GetColumnStatistics(table, 1)->row_count == 3);
		domain.Analyze(table, 1);
		REQUIRE(domain.CaptureSnapshot()->GetColumnStatistics(table, 1)->row_count == 4);
		REQUIRE(stats->columns[1].distinct_count == 1);
	}
}
} // namespace

TEST_CASE("Original analyzed statistics retain fresh publication and snapshot-owned column facts",
          "[rocks_analyzed_statistics]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("original-analyzed-stats"),
	                     1);
	const auto table = Seed(domain);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk rows;
	Rows(rows, manager.GetBufferAllocator(), {{1, 10}, {2, std::nullopt}, {3, 10}});
	insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	CheckOriginalAnalyzedStatistics(domain, table, manager.GetBufferAllocator());
}

TEST_CASE("Original analyzed statistics preserve bounded domains and reject malformed records",
          "[rocks_analyzed_codec]") {
	auto &allocator = Allocator::DefaultAllocator();
	StorageTableDefinition schema {{{1, LogicalType::BIGINT, false},
	                                {2, LogicalType::DOUBLE, true},
	                                {3, LogicalType::BOOLEAN, true},
	                                {4, LogicalType::VARCHAR, true}},
	                               1,
	                               {1}};
	DataChunk rows;
	rows.Initialize(allocator, {LogicalType::BIGINT, LogicalType::DOUBLE, LogicalType::BOOLEAN, LogicalType::VARCHAR},
	                5);
	{
		auto ids = FlatVector::Writer<int64_t>(rows.data[0], 5);
		for (idx_t i = 0; i < 5; ++i) {
			ids.WriteValue(int64_t(i + 1));
		}
		auto doubles = FlatVector::Writer<double>(rows.data[1], 5);
		doubles.WriteValue(-0.0);
		doubles.WriteValue(0.0);
		doubles.WriteValue(std::nan("1"));
		doubles.WriteValue(std::nan("2"));
		doubles.WriteNull();
		auto flags = FlatVector::Writer<bool>(rows.data[2], 5);
		flags.WriteValue(true);
		flags.WriteValue(false);
		flags.WriteValue(true);
		flags.WriteNull();
		flags.WriteNull();
		auto text = FlatVector::Writer<string_t>(rows.data[3], 5);
		text.WriteValue("x");
		text.WriteValue("x");
		text.WriteValue(string(257, 'a'));
		text.WriteNull();
		text.WriteValue("z");
	}
	rows.CheckCardinality(5);
	statistics::Accumulator accumulator(schema, 65536);
	accumulator.Add(rows);
	auto values = accumulator.Finish();
	REQUIRE(values.columns[1].distinct_count == 2);
	REQUIRE(values.columns[1].null_count == 1);
	REQUIRE(values.columns[1].value_bytes == 32);
	REQUIRE(std::signbit(values.columns[1].minimum->GetValue<double>()));
	REQUIRE(std::isnan(values.columns[1].maximum->GetValue<double>()));
	REQUIRE(values.columns[2].distinct_count == 2);
	REQUIRE(values.columns[2].value_bytes == 3);
	REQUIRE(values.columns[3].distinct_count == 3);
	REQUIRE(values.columns[3].value_bytes == 260);
	REQUIRE_FALSE(values.columns[3].bounds_complete);
	REQUIRE_FALSE(values.columns[3].minimum);
	values.source_sequence = 10;
	values.snapshot_sequence = 11;
	auto bytes = statistics::Encode(schema, values, allocator);
	auto decoded = statistics::Decode(schema, bytes, allocator);
	REQUIRE(decoded.row_count == 5);
	REQUIRE(decoded.columns[1].distinct_count == 2);
	REQUIRE(std::isnan(decoded.columns[1].maximum->GetValue<double>()));
	auto bad = bytes;
	bad.back() ^= 1;
	REQUIRE_THROWS(statistics::Decode(schema, bad, allocator));
	auto malformed = values;
	malformed.columns[0].null_count = 6;
	REQUIRE_THROWS(statistics::Decode(schema, statistics::Encode(schema, malformed, allocator), allocator));
	malformed = values;
	malformed.columns[1].value_bytes = 31;
	REQUIRE_THROWS(statistics::Decode(schema, statistics::Encode(schema, malformed, allocator), allocator));
	malformed = values;
	malformed.columns[0].distinct_count = 0;
	REQUIRE_THROWS(statistics::Decode(schema, statistics::Encode(schema, malformed, allocator), allocator));
	malformed = values;
	malformed.columns[0].maximum = Value::BIGINT(-1);
	REQUIRE_THROWS(statistics::Decode(schema, statistics::Encode(schema, malformed, allocator), allocator));
	auto wrong_schema = schema;
	wrong_schema.columns[3].nullable = false;
	REQUIRE_THROWS(statistics::Decode(wrong_schema, bytes, allocator));
	statistics::Accumulator exhausted(schema, 1);
	exhausted.Add(rows);
	auto unknown = exhausted.Finish();
	REQUIRE_FALSE(unknown.columns[0].distinct_count);
	REQUIRE_FALSE(unknown.columns[3].distinct_count);
	SelectionVector selected(4);
	selected.set_index(0, 1);
	selected.set_index(1, 1);
	selected.set_index(2, 2);
	selected.set_index(3, 4);
	DataChunk dictionary;
	dictionary.InitializeEmpty(rows.GetTypes());
	dictionary.Reference(rows);
	dictionary.Slice(selected, 4);
	statistics::Accumulator sliced(schema, 65536);
	sliced.Add(dictionary);
	auto slice_stats = sliced.Finish();
	REQUIRE(slice_stats.row_count == 4);
	REQUIRE(slice_stats.columns[0].distinct_count == 3);
	REQUIRE(slice_stats.columns[1].distinct_count == 2);
	REQUIRE(slice_stats.columns[3].distinct_count == 3);
	DataChunk missing;
	missing.Initialize(allocator,
	                   {LogicalType::BIGINT, LogicalType::DOUBLE, LogicalType::BOOLEAN, LogicalType::VARCHAR}, 1);
	missing.SetCardinalityUnsafe(1);
	statistics::Accumulator malformed_input(schema, 0);
	REQUIRE_THROWS(malformed_input.Add(missing));
	statistics::Accumulator empty(schema, 0);
	auto zero = empty.Finish();
	for (const auto &column : zero.columns) {
		REQUIRE(column.distinct_count == 0);
	}
}

TEST_CASE("Original explicit analysis preserves publication on row budget and cancellation failure",
          "[rocks_analyzed_limits]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("original-analyzed-limits"),
	                     1);
	const auto table = Seed(domain);
	domain.Analyze(table, 1);
	REQUIRE(domain.CaptureSnapshot()->GetColumnStatistics(table, 1)->row_count == 0);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk rows;
	Rows(rows, manager.GetBufferAllocator(), {{1, 10}, {2, std::nullopt}, {3, 10}});
	insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	domain.Analyze(table, 1);
	const auto writes = domain.Metrics().write_attempts;
	AnalyzeOptions limits;
	limits.max_rows = 2;
	REQUIRE_THROWS_MATCHES(domain.Analyze(table, 1, limits), std::exception,
	                       ExceptionMatches(ExceptionType::OUT_OF_MEMORY, Catch::Contains("")));
	limits.max_rows = UINT64_MAX;
	limits.max_workspace_bytes = 65536;
	REQUIRE_THROWS_MATCHES(domain.Analyze(table, 1, limits), std::exception,
	                       ExceptionMatches(ExceptionType::OUT_OF_MEMORY, Catch::Contains("")));
	std::stop_source stop;
	stop.request_stop();
	limits = AnalyzeOptions {};
	limits.stop_token = stop.get_token();
	REQUIRE_THROWS_MATCHES(domain.Analyze(table, 1, limits), std::exception,
	                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("cancelled")));
	REQUIRE(domain.Metrics().write_attempts == writes);
	auto view = domain.CaptureSnapshot();
	REQUIRE(view->GetColumnStatistics(table, 1)->row_count == 3);
	REQUIRE_THROWS_MATCHES(view->GetColumnStatistics(table, 1, {1, {}}), std::exception,
	                       ExceptionMatches(ExceptionType::OUT_OF_MEMORY, Catch::Contains("")));
}

TEST_CASE("Original analyzed statistics survive reopen and report corrupt stale records", "[rocks_analyzed_reopen]") {
	bool corrupt = false;
	SECTION("fresh reopen") {
	}
	SECTION("corrupt record remains an error before freshness fallback") {
		corrupt = true;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath(corrupt ? "analyzed-corrupt" : "analyzed-reopen");
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
		auto tx = domain.Begin();
		tx->BeginStatement();
		DataChunk rows;
		Rows(rows, manager.GetBufferAllocator(), {{1, std::nullopt}, {2, std::nullopt}});
		tx->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
		tx->FinishStatement();
		REQUIRE(Commit(*tx).state == CommitState::COMMITTED);
		AnalyzeOptions limits;
		limits.distinct_bytes_per_column = 0;
		domain.Analyze(table, 1, limits);
		auto stats = domain.CaptureSnapshot()->GetColumnStatistics(table, 1);
		REQUIRE(stats->columns[1].distinct_count == 0);
		REQUIRE(stats->columns[1].null_count == 2);
		REQUIRE_FALSE(stats->columns[1].minimum);
	}
	if (corrupt) {
		using namespace domain_detail;
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		const auto key = Key(KeyDomain::TABLET_METADATA, 1, table, 1) + 'A';
		auto value = core->GetRequired({}, key);
		value.back() ^= 1;
		rocksdb::WriteBatch batch;
		Check(batch.Put(key, value));
		Check(core->Write(batch));
	}
	StorageDomain reopened(fs, manager, root, 1);
	if (corrupt) {
		REQUIRE_THROWS(reopened.CaptureSnapshot()->GetColumnStatistics(table, 1));
	} else {
		REQUIRE(reopened.CaptureSnapshot()->GetColumnStatistics(table, 1)->row_count == 2);
	}
}

TEST_CASE("Original NULL bitmap normalization uses only bitmap workspace", "[rocks_null_bitmap_workspace]") {
	SynopsisAllocationCounts counts;
	{
		Allocator allocator(SynopsisAllocate, SynopsisFree, SynopsisReallocate,
		                    make_uniq<SynopsisAllocatorData>(counts));
		Vector input(LogicalType::BIGINT);
		{
			auto writer = FlatVector::Writer<int64_t>(input, 9);
			for (idx_t i = 0; i < 9; ++i) {
				if (i == 1 || i == 8) {
					writer.WriteNull();
				} else {
					writer.WriteValue(-int64_t(i) - 1);
				}
			}
		}
		auto encoded = EncodeColumnPage(input, 0, 9, Allocator::DefaultAllocator(), 1024, false);
		auto page = encoded.View();
		string bytes(page.bytes);
		bytes[0] = char(~uint8_t(bytes[0]));
		bytes[1] = char(~uint8_t(bytes[1]) & 1);
		const auto original_bytes = bytes;
		page.bytes = bytes;
		page.null_bitmap = true;
		DataChunk scratch;
		scratch.Initialize(allocator, {LogicalType::BIGINT}, 16);
		std::array<uint8_t, 2> bitmap {};
		DecodeColumnPageInto(page, allocator, scratch, bitmap, 1024);
		const auto calls = counts.calls;
		const auto live = counts.live;
		DecodeColumnPageInto(page, allocator, scratch, bitmap, 1024);
		auto values = scratch.data[0].Values<int64_t>();
		for (idx_t i = 0; i < 9; ++i) {
			REQUIRE(values[i].IsValid() == (i != 1 && i != 8));
			if (values[i].IsValid()) {
				REQUIRE(values[i].GetValue() == -int64_t(i) - 1);
			}
		}
		REQUIRE(page.bytes == original_bytes);
		CHECK(counts.calls == calls);
		counts.peak = counts.live;
		DecodeColumnPageInto(page, allocator, scratch, {}, 1024);
		REQUIRE(counts.live == live);
		CHECK(counts.peak - live == bitmap.size());
		const std::array<idx_t, 3> targets {0, 1, 2};
		const std::array<ColumnScatterPosition, 3> selected {{{8, 0}, {2, 1}, {1, 2}}};
		Vector target(LogicalType::BIGINT, targets.size());
		FlatVector::SetSize(target, targets.size());
		const auto before = counts.calls;
		ScatterColumnRangeInto(page, allocator, target, 0, targets, 1024, nullptr, bitmap);
		CHECK(counts.calls == before);
		REQUIRE(target.GetValue(0).GetValue<int64_t>() == -1);
		REQUIRE(target.GetValue(1).IsNull());
		ScatterSelectedPageInto(page, allocator, target, selected, 1024, nullptr, bitmap);
		CHECK(counts.calls == before);
		REQUIRE(target.GetValue(0).IsNull());
		REQUIRE(target.GetValue(1).GetValue<int64_t>() == -3);
		REQUIRE(target.GetValue(2).IsNull());
		ScatterSelectedPageInto(page, allocator, target, selected, 1024, nullptr, std::span(bitmap).first(1));
		CHECK(counts.calls == before + 1);
		REQUIRE(page.bytes == original_bytes);
	}
	REQUIRE(counts.live == 0);
}

TEST_CASE("Nullable predicates preserve input positions across validity words and a short tail",
          "[rocks_predicate_null_selection]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("null-selection"), 1);
	auto create = domain.Begin();
	create->BeginStatement();
	const auto table = create->CreateTable({{{1, LogicalType::BIGINT, false}, {2, LogicalType::BIGINT, true}}, 1, {1}});
	create->FinishStatement();
	REQUIRE(Commit(*create).state == CommitState::COMMITTED);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk rows;
	rows.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::BIGINT});
	constexpr idx_t count = 131;
	const auto is_null = [](idx_t row) {
		return row < 64 || row == 127 || row == 130;
	};
	{
		auto keys = FlatVector::Writer<int64_t>(rows.data[0], count);
		auto values = FlatVector::Writer<int64_t>(rows.data[1], count);
		for (idx_t i = 0; i < count; ++i) {
			keys.WriteValue(int64_t(i + 1));
			if (is_null(i)) {
				values.WriteNull();
			} else {
				values.WriteValue(int64_t(i));
			}
		}
	}
	insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto view = domain.CaptureSnapshot();
	for (const idx_t start : {0, 61}) {
		for (const auto op : {PredicateOperator::IS_NULL, PredicateOperator::IS_NOT_NULL}) {
			ScanReadPlan plan;
			plan.output_columns = {1};
			if (start) {
				plan.predicates.push_back({1, PredicateOperator::GREATER, Value::BIGINT(start)});
			}
			plan.predicates.push_back({2, op, std::nullopt});
			auto cursor = view->OpenColumnScan(table, 1, plan);
			auto result = cursor->Next();
			REQUIRE(result);
			idx_t matched = 0;
			for (idx_t i = start; i < count; ++i) {
				if (is_null(i) == (op == PredicateOperator::IS_NULL)) {
					REQUIRE(matched < result->data.size());
					REQUIRE(result->data.GetValue(0, matched) == Value::BIGINT(int64_t(i + 1)));
					++matched;
				}
			}
			REQUIRE(result->data.size() == matched);
			REQUIRE_FALSE(cursor->Next());
		}
	}
}

TEST_CASE("Repeated predicate columns validate one immutable source batch once", "[rocks_predicate_validation_once]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("predicate-validate-once"),
	                     1);
	auto create = domain.Begin();
	create->BeginStatement();
	const auto table =
	    create->CreateTable({{{1, LogicalType::BIGINT, false}, {2, LogicalType::VARCHAR, true}}, 1, {1}});
	create->FinishStatement();
	REQUIRE(Commit(*create).state == CommitState::COMMITTED);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk rows;
	rows.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR});
	{
		auto keys = FlatVector::Writer<int64_t>(rows.data[0], 4);
		auto values = FlatVector::Writer<string_t>(rows.data[1], 4);
		for (idx_t i = 0; i < 4; ++i) {
			keys.WriteValue(int64_t(i + 1));
			if (i == 1) {
				values.WriteNull();
			} else {
				values.WriteValue(string_t(i == 0 ? "a" : i == 2 ? "b" : "z"));
			}
		}
	}
	insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	auto snapshot = domain.CaptureSnapshot();
	ScanReadPlan plan;
	plan.collect_metrics = true;
	plan.output_columns = {1, 2};
	plan.predicates = {{2, PredicateOperator::IS_NOT_NULL, std::nullopt},
	                   {1, PredicateOperator::GREATER, Value::BIGINT(0)},
	                   {2, PredicateOperator::GREATER_OR_EQUAL, Value("a")},
	                   {2, PredicateOperator::LESS_OR_EQUAL, Value("z")}};
	auto cursor = snapshot->OpenColumnScan(table, 1, plan);
	auto output = cursor->Next();
	REQUIRE(output);
	REQUIRE(output->data.size() == 3);
	REQUIRE(output->data.GetValue(0, 0).GetValue<int64_t>() == 1);
	REQUIRE(output->data.GetValue(0, 1).GetValue<int64_t>() == 3);
	REQUIRE(output->data.GetValue(0, 2).GetValue<int64_t>() == 4);
	REQUIRE(output->data.GetValue(1, 2).GetValue<string>() == "z");
	REQUIRE_FALSE(cursor->Next());
	REQUIRE(cursor->metrics()->predicate_source_utf8_checks == 3);
	// A null test on an all-valid column must preserve a preceding sparse selection.
	plan.output_columns = {1};
	plan.predicates = {{2, PredicateOperator::IS_NOT_NULL, std::nullopt},
	                   {1, PredicateOperator::IS_NOT_NULL, std::nullopt},
	                   {1, PredicateOperator::LESS, Value::BIGINT(4)}};
	auto sparse = snapshot->OpenColumnScan(table, 1, plan);
	auto matches = sparse->Next();
	REQUIRE(matches);
	REQUIRE(matches->data.size() == 2);
	REQUIRE(matches->data.GetValue(0, 0) == Value::BIGINT(1));
	REQUIRE(matches->data.GetValue(0, 1) == Value::BIGINT(3));
	REQUIRE_FALSE(sparse->Next());
	plan.predicates[1].operation = PredicateOperator::IS_NULL;
	auto empty = snapshot->OpenColumnScan(table, 1, plan);
	REQUIRE_FALSE(empty->Next());
	plan.predicates = {{1, PredicateOperator::GREATER, Value::BIGINT(1)},
	                   {2, PredicateOperator::IS_NOT_NULL, std::nullopt}};
	auto text = snapshot->OpenColumnScan(table, 1, plan);
	auto tail = text->Next();
	REQUIRE(tail);
	REQUIRE(tail->data.size() == 2);
	REQUIRE(tail->data.GetValue(0, 0) == Value::BIGINT(3));
	REQUIRE(tail->data.GetValue(0, 1) == Value::BIGINT(4));
	REQUIRE_FALSE(text->Next());
	REQUIRE(text->metrics()->predicate_source_utf8_checks == 2);
	plan.predicates[0] = {1, PredicateOperator::EQUAL, Value::BIGINT(2)};
	auto only_null = snapshot->OpenColumnScan(table, 1, plan);
	REQUIRE_FALSE(only_null->Next());
	REQUIRE(only_null->metrics()->predicate_source_utf8_checks == 0);
}

TEST_CASE("Predicate identity representations compare native first-kernel cost", "[.][rocks_predicate_identity_cost]") {
	constexpr idx_t rows = 2048, calls = 4096;
	DuckDB db(nullptr);
	Vector source(LogicalType::VARCHAR);
	idx_t expected = 0;
	{
		auto writer = FlatVector::Writer<string_t>(source, rows);
		for (idx_t row = 0; row < rows; ++row) {
			if (row % 19 == 0) {
				writer.WriteNull();
			} else {
				auto value = std::to_string(row);
				value.append(64 - value.size(), 'x');
				writer.WriteValue(string_t(value));
				++expected;
			}
		}
	}
	Vector constant(LogicalType::VARCHAR);
	constant.Reference(Value("0"), count_t(rows));
	SelectionVector last;
	auto compare = [&](bool explicit_identity) {
		SelectionVector selected;
		if (explicit_identity) {
			selected.Initialize(rows);
			for (idx_t row = 0; row < rows; ++row) {
				selected.set_index(row, row);
			}
		}
		auto input = Vector::Ref(source);
		input.Slice(selected, rows);
		SelectionVector next(rows);
		const auto count = VectorOperations::GreaterThanEquals(input, constant, selected.IsSet() ? &selected : nullptr,
		                                                       rows, &next, nullptr);
		last.Initialize(next);
		return count;
	};
	for (idx_t warmup = 0; warmup < 128; ++warmup) {
		REQUIRE(compare(false) == expected);
		REQUIRE(compare(true) == expected);
	}
	const auto path = FileSystem::GetEnvVariable("DUCKDB_ROCKS_BASE_SCALE_PROOF");
	REQUIRE_FALSE(path.empty());
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto output = fs.OpenFile(path + ".predicate_identity_kernel.csv",
	                          FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
	string header = "window,style,calls,input_rows,returned_rows,wall_ns\n";
	fs.Write(*output, header.data(), header.size(), 0);
	for (idx_t window = 0; window < 16; ++window) {
		const bool explicit_identity = window % 4 == 0 || window % 4 == 3;
		idx_t total = 0;
		const auto begin = std::chrono::steady_clock::now();
		for (idx_t call = 0; call < calls; ++call) {
			total += compare(explicit_identity);
		}
		const auto elapsed =
		    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - begin).count();
		REQUIRE(total == calls * expected);
		idx_t index = 0;
		for (idx_t row = 0; row < rows; ++row) {
			if (row % 19) {
				REQUIRE(last.get_index(index++) == row);
			}
		}
		REQUIRE(index == expected);
		auto line = std::to_string(window) + "," + (explicit_identity ? "explicit" : "implicit") + "," +
		            std::to_string(calls) + "," + std::to_string(rows) + "," + std::to_string(total) + "," +
		            std::to_string(elapsed) + "\n";
		fs.Write(*output, line.data(), line.size(), fs.GetFileSize(*output));
	}
	output->Sync();
}

TEST_CASE("Compressed strings retain decoded ownership without a second payload allocation",
          "[rocks_chunk_owned_strings]") {
	constexpr idx_t count = 2048;
	constexpr idx_t limit = 1024 * 1024;
	for (idx_t mode = 0; mode < 4; ++mode) {
		INFO(mode);
		Vector input(LogicalType::VARCHAR);
		string long_value(64, 'x');
		long_value.replace(5, 3, "\xE4\xBD\xA0");
		long_value[17] = '\0';
		{
			auto writer = FlatVector::Writer<string_t>(input, count);
			for (idx_t row = 0; row < count; ++row) {
				if (mode == 3 || (mode == 1 && row % 3 == 0)) {
					writer.WriteNull();
				} else {
					writer.WriteValue(string_t(mode == 2 || (mode == 1 && row % 3 == 1) ? "inline" : long_value));
				}
			}
		}
		auto encoded = EncodeColumnPage(input, 0, count, Allocator::DefaultAllocator(), limit, true);
		REQUIRE(encoded.compression == 1);
		SynopsisAllocationCounts counts;
		{
			Allocator allocator(SynopsisAllocate, SynopsisFree, SynopsisReallocate,
			                    make_uniq<SynopsisAllocatorData>(counts));
			DataChunk scratch;
			scratch.Initialize(allocator, {LogicalType::VARCHAR}, count * 2);
			{
				auto writer = FlatVector::Writer<string_t>(scratch.data[0], 0);
			}
			const auto fixed = counts.live;
			const auto calls = counts.calls;
			DecodeColumnPageInto(encoded.View(), allocator, scratch, {}, limit);
			CHECK(counts.calls - calls == 1);
			const auto retained_bytes = mode < 2 ? encoded.decoded_length : 0;
			CHECK(counts.live == fixed + retained_bytes);
			for (idx_t row = 0; row < count; ++row) {
				REQUIRE(Value::NotDistinctFrom(input.GetValue(row), scratch.GetValue(0, row)));
			}
			for (idx_t repeat = 0; repeat < 8; ++repeat) {
				DecodeColumnPageInto(encoded.View(), allocator, scratch, {}, limit);
				CHECK(counts.live == fixed + retained_bytes);
			}
			AppendColumnPageInto(encoded.View(), allocator, scratch, {}, limit);
			CHECK(counts.live == fixed + retained_bytes * 2);
			for (idx_t row = 0; row < count * 2; ++row) {
				REQUIRE(Value::NotDistinctFrom(input.GetValue(row % count), scratch.GetValue(0, row)));
			}
			Vector retained(LogicalType::VARCHAR);
			const auto retained_row = mode == 1 ? 2 : count - 1;
			{
				auto source = scratch.data[0].Values<string_t>();
				auto writer = FlatVector::Writer<string_t>(retained, 1);
				if (source[retained_row].IsValid()) {
					writer.WriteStringRef(source[retained_row].GetValue());
				} else {
					writer.WriteNull();
				}
			}
			StringVector::AddHeapReference(retained, scratch.data[0]);
			DecodeColumnPageInto(encoded.View(), allocator, scratch, {}, limit);
			CHECK(counts.live == fixed + retained_bytes * 3);
			scratch.Destroy();
			memset(encoded.bytes.get(), 0, encoded.byte_count);
			REQUIRE(Value::NotDistinctFrom(input.GetValue(retained_row), retained.GetValue(0)));
			CHECK(counts.live == retained_bytes * 2);
		}
		CHECK(counts.live == 0);
	}
}

TEST_CASE("Plain string pages own dense payloads and reject invalid interior offsets", "[rocks_plain_strings]") {
	constexpr idx_t count = 128;
	constexpr idx_t limit = 65536;
	auto &allocator = Allocator::DefaultAllocator();
	Vector input(LogicalType::VARCHAR);
	string text(96, 'q');
	text[45] = '\0';
	{
		auto writer = FlatVector::Writer<string_t>(input, count);
		for (idx_t row = 0; row < count; ++row) {
			if (row % 4 == 0) {
				writer.WriteNull();
			} else {
				writer.WriteValue(row % 4 == 1 ? string_t("short") : string_t(text));
			}
		}
	}
	auto page = EncodeColumnPage(input, 0, count, allocator, limit, false);
	REQUIRE(page.compression == 0);
	DataChunk result;
	result.Initialize(allocator, {LogicalType::VARCHAR}, count * 2);
	DecodeColumnPageInto(page.View(), allocator, result, {}, limit);
	AppendColumnPageInto(page.View(), allocator, result, {}, limit);
	auto offsets = page.bytes.get() + count / 8;
	DataChunk invalid;
	offsets[4] = 1;
	REQUIRE_THROWS(DecodeColumnPageInto(page.View(), allocator, invalid, {}, limit));
	offsets[4] = 0;
	memset(offsets + 8, 255, 4);
	REQUIRE_THROWS(DecodeColumnPageInto(page.View(), allocator, invalid, {}, limit));
	memset(page.bytes.get(), 0, page.byte_count);
	for (idx_t row = 0; row < count * 2; ++row) {
		REQUIRE(Value::NotDistinctFrom(input.GetValue(row % count), result.GetValue(0, row)));
	}
}

TEST_CASE("String decode does not retain a different transient allocator", "[rocks_chunk_owned_allocator]") {
	constexpr idx_t count = 256;
	constexpr idx_t limit = 1024 * 1024;
	Vector input(LogicalType::VARCHAR);
	{
		auto writer = FlatVector::Writer<string_t>(input, count);
		for (idx_t row = 0; row < count; ++row) {
			writer.WriteValue(string_t("a long string stored in an independently owned output"));
		}
	}
	auto encoded = EncodeColumnPage(input, 0, count, Allocator::DefaultAllocator(), limit, true);
	REQUIRE(encoded.compression == 1);
	DataChunk scratch;
	scratch.Initialize(Allocator::DefaultAllocator(), {LogicalType::VARCHAR}, count * 2);
	SynopsisAllocationCounts counts;
	{
		Allocator allocator(SynopsisAllocate, SynopsisFree, SynopsisReallocate,
		                    make_uniq<SynopsisAllocatorData>(counts));
		DecodeColumnPageInto(encoded.View(), allocator, scratch, {}, limit);
		AppendColumnPageInto(encoded.View(), allocator, scratch, {}, limit);
		REQUIRE(counts.live == 0);
	}
	memset(encoded.bytes.get(), 0, encoded.byte_count);
	for (idx_t row = 0; row < count * 2; ++row) {
		REQUIRE(Value::NotDistinctFrom(input.GetValue(row % count), scratch.GetValue(0, row)));
	}
}

TEST_CASE("Late compressed string errors release private owners and preserve published output",
          "[rocks_chunk_owned_failure]") {
	constexpr idx_t limit = 4096;
	Vector input(Value("a long string for ownership failure checks"), count_t(4));
	auto good = EncodeColumnPage(input, 0, 4, Allocator::DefaultAllocator(), limit, true);
	REQUIRE(good.compression == 1);
	for (bool bad_null : {false, true}) {
		auto plain = EncodeColumnPage(input, 0, 4, Allocator::DefaultAllocator(), limit, false);
		if (bad_null) {
			plain.bytes.get()[0] &= uint8_t(~(1U << 3));
		} else {
			memset(plain.bytes.get() + 1 + 3 * sizeof(uint32_t), 0, sizeof(uint32_t));
		}
		string compressed(duckdb_lz4::LZ4_compressBound(int32_t(plain.byte_count)), '\0');
		auto length =
		    duckdb_lz4::LZ4_compress_default(reinterpret_cast<const char *>(plain.bytes.get()), &compressed[0],
		                                     int32_t(plain.byte_count), int32_t(compressed.size()));
		REQUIRE(length > 0);
		compressed.resize(idx_t(length));
		auto bad = plain.View();
		bad.compression = 1;
		bad.null_count = bad_null ? 1 : 0;
		bad.bytes = compressed;
		SynopsisAllocationCounts counts;
		{
			Allocator allocator(SynopsisAllocate, SynopsisFree, SynopsisReallocate,
			                    make_uniq<SynopsisAllocatorData>(counts));
			Vector output(Value::BIGINT(99), count_t(1));
			REQUIRE_THROWS(DecodeColumnPage(bad, allocator, output, limit));
			REQUIRE(output.GetValue(0).GetValue<int64_t>() == 99);
			REQUIRE(counts.live == 0);
			DataChunk scratch;
			scratch.Initialize(allocator, {LogicalType::VARCHAR}, 8);
			{
				auto writer = FlatVector::Writer<string_t>(scratch.data[0], 0);
			}
			const auto fixed = counts.live;
			DecodeColumnPageInto(good.View(), allocator, scratch, {}, limit);
			REQUIRE_THROWS(AppendColumnPageInto(bad, allocator, scratch, {}, limit));
			for (idx_t row = 0; row < 4; ++row) {
				REQUIRE(Value::NotDistinctFrom(input.GetValue(row), scratch.GetValue(0, row)));
			}
			DecodeColumnPageInto(good.View(), allocator, scratch, {}, limit);
			REQUIRE(counts.live == fixed + good.decoded_length);
		}
		REQUIRE(counts.live == 0);
	}
}

TEST_CASE("Compressed strings reuse existing arena capacity instead of retaining another payload",
          "[rocks_chunk_owned_existing_arena]") {
	constexpr idx_t count = 256;
	constexpr idx_t limit = 1024 * 1024;
	Vector input(Value("a long string in a reusable native arena"), count_t(count));
	auto plain = EncodeColumnPage(input, 0, count, Allocator::DefaultAllocator(), limit, false);
	auto compressed = EncodeColumnPage(input, 0, count, Allocator::DefaultAllocator(), limit, true);
	REQUIRE(compressed.compression == 1);
	SynopsisAllocationCounts counts;
	{
		Allocator allocator(SynopsisAllocate, SynopsisFree, SynopsisReallocate,
		                    make_uniq<SynopsisAllocatorData>(counts));
		DataChunk scratch;
		scratch.Initialize(allocator, {LogicalType::VARCHAR}, count * 2);
		{
			auto writer = FlatVector::Writer<string_t>(scratch.data[0], 0);
		}
		const auto fixed = counts.live;
		auto arena_bytes = [&]() {
			idx_t bytes = 0;
			for (auto block = StringVector::GetStringAllocator(scratch.data[0]).GetHead(); block;
			     block = block->next.get()) {
				bytes += block->maximum_size;
			}
			return bytes;
		};
		DecodeColumnPageInto(plain.View(), allocator, scratch, {}, limit);
		DecodeColumnPageInto(compressed.View(), allocator, scratch, {}, limit);
		CHECK(counts.live == fixed + arena_bytes());
		CHECK(StringVector::GetStringAllocator(scratch.data[0]).AllocationSize() == arena_bytes());
		CHECK(scratch.data[0].GetAllocationSize() >= counts.live);
		AppendColumnPageInto(compressed.View(), allocator, scratch, {}, limit);
		CHECK(counts.live == fixed + arena_bytes());
		CHECK(StringVector::GetStringAllocator(scratch.data[0]).AllocationSize() == arena_bytes());
		CHECK(scratch.data[0].GetAllocationSize() >= counts.live);
		for (idx_t row = 0; row < count * 2; ++row) {
			REQUIRE(Value::NotDistinctFrom(input.GetValue(row % count), scratch.GetValue(0, row)));
		}
	}
	CHECK(counts.live == 0);
}

TEST_CASE("Delta encoding owns one final allocation with null and binary string values",
          "[rocks_delta_encode_allocations]") {
	DuckDB db(nullptr);
	auto &decode_allocator = BufferAllocator::Get(*db.instance);
	SynopsisAllocationCounts counts;
	{
		Allocator allocator(SynopsisAllocate, SynopsisFree, SynopsisReallocate,
		                    make_uniq<SynopsisAllocatorData>(counts));
		const DeltaKey key {{KeyDomain::DELTA, 1, 2, 3}, 1, 1, 0};
		const DeltaRangeContext range {8, 8, 1};
		const std::array<DeltaPosition, 3> positions {{{0}, {2}, {5}}};
		const string text = string(65536, 'x') + "中文" + string(1, '\0') + "tail";
		Vector input(LogicalType::VARCHAR);
		input.SetValue(0, Value(text));
		input.SetValue(1, Value(LogicalType::VARCHAR));
		input.SetValue(2, Value(""));
		FlatVector::SetSize(input, 3);
		auto encoded = EncodeDeltaRecord(key, positions, input, range, allocator, 1024 * 1024);
		CHECK(counts.calls == 1);
		CHECK(counts.live == encoded.byte_count);
		CHECK(counts.peak == encoded.byte_count);
		input.SetValue(0, Value("reused"));
		auto view = DecodeDeltaRecord(key, encoded.View(), range, 1024 * 1024);
		Vector output(LogicalType::VARCHAR);
		DecodeColumnPage(view.Values(), decode_allocator, output, 1024 * 1024);
		REQUIRE(view.Count() == positions.size());
		for (idx_t index = 0; index < positions.size(); ++index) {
			CHECK(view.Position(index) == positions[index]);
		}
		CHECK(output.GetValue(0).GetValue<string>() == text);
		CHECK(output.GetValue(1).IsNull());
		CHECK(output.GetValue(2).GetValue<string>().empty());
	}
	CHECK(counts.live == 0);
}

TEST_CASE("Column page encoding defines every byte in previously dirty output", "[rocks_column_encode_initialization]") {
	auto &allocator = Allocator::DefaultAllocator();
	const vector<LogicalType> types {LogicalType::BIGINT, LogicalType::DOUBLE, LogicalType::BOOLEAN,
	                                 LogicalType::VARCHAR};
	constexpr idx_t limit = 1024 * 1024;
	for (const auto &type : types) {
		for (idx_t count : {idx_t(0), idx_t(1), idx_t(7), idx_t(8), idx_t(9), idx_t(17)}) {
			for (idx_t nulls = 0; nulls < 3; ++nulls) {
				Vector input(type, count + 4);
				for (idx_t row = 0; row < count + 4; ++row) {
					Value value(type);
					if (nulls == 0 || (nulls == 2 && row % 3)) {
						if (type == LogicalType::VARCHAR) {
							value = Value(row % 2 ? string(1024, 'x') + "中文" + string(1, '\0') : string());
						} else if (type == LogicalType::DOUBLE) {
							value = Value::DOUBLE(row % 2 ? double(row) * -0.5 : -0.0);
						} else if (type == LogicalType::BOOLEAN) {
							value = Value::BOOLEAN(row % 2);
						} else {
							value = Value::BIGINT(-int64_t(row) - 1);
						}
					}
					input.SetValue(row, value);
				}
				FlatVector::SetSize(input, count + 4);
				if (nulls == 2) {
					SelectionVector selection(count + 4);
					for (idx_t row = 0; row < count + 4; ++row) {
						selection.set_index(row, (row * 3) % (count + 4));
					}
					input.Slice(selection, count + 4);
				}
				const auto expected = EncodeColumnPage(input, 2, count, allocator, limit, false);
				vector<uint8_t> first(expected.byte_count);
				for (const auto fill : {uint8_t(0xa5), uint8_t(0x5a)}) {
					vector<uint8_t> bytes(expected.byte_count + 8, fill);
					const auto page = EncodeColumnPageInto(
					    input, 2, count,
					    [&](idx_t size) {
						    REQUIRE(size == expected.byte_count);
						    return std::span<uint8_t>(bytes.data() + 3, size);
					    },
					    limit);
					REQUIRE(page.bytes == expected.View().bytes);
					REQUIRE(page.null_count == expected.null_count);
					for (idx_t index = 0; index < bytes.size(); ++index) {
						if (index < 3 || index >= 3 + expected.byte_count) {
							REQUIRE(bytes[index] == fill);
						}
					}
					if (fill == 0xa5) {
						std::copy(bytes.begin() + 3, bytes.end() - 5, first.begin());
					} else {
						REQUIRE(std::equal(first.begin(), first.end(), bytes.begin() + 3));
					}
					Vector decoded(type, count);
					DecodeColumnPage(page, allocator, decoded, limit);
					for (idx_t row = 0; row < count; ++row) {
						REQUIRE(Value::NotDistinctFrom(decoded.GetValue(row), input.GetValue(row + 2)));
					}
				}
			}
		}
	}
}

TEST_CASE("Nullable numeric pages append across validity words and reject hidden bytes",
          "[rocks_numeric_page_validity]") {
	constexpr idx_t count = 131, limit = 1 << 20;
	auto &allocator = Allocator::DefaultAllocator();
	for (const auto &type : {LogicalType::BIGINT, LogicalType::DOUBLE}) {
		Vector input(type, count);
		for (idx_t i = 0; i < count; ++i) {
			input.SetValue(i, type == LogicalType::BIGINT ? Value::BIGINT(-42) : Value::DOUBLE(-0.0));
		}
		FlatVector::SetSize(input, count);
		for (idx_t i : {0, 63, 64, 127, 130}) {
			FlatVector::ValidityMutable(input).SetInvalid(i);
		}
		auto plain = EncodeColumnPage(input, 0, count, allocator, limit, false);
		for (bool compress : {false, true}) {
			auto page = EncodeColumnPage(input, 0, count, allocator, limit, compress);
			DataChunk target;
			target.Initialize(allocator, {type}, count + 3);
			target.SetChildCardinality(3);
			FlatVector::ValidityMutable(target.data[0]).SetAllInvalid(count + 3);
			target.SetValue(0, 1, input.GetValue(1));
			AppendColumnPageInto(page.View(), allocator, target, {}, limit);
			REQUIRE(target.size() == count + 3);
			REQUIRE(target.GetValue(0, 0).IsNull());
			REQUIRE(target.GetValue(0, 1) == input.GetValue(1));
			REQUIRE(target.GetValue(0, 2).IsNull());
			auto appended = EncodeColumnPage(target.data[0], 3, count, allocator, limit, false);
			REQUIRE(appended.View().bytes == plain.View().bytes);
		}
		DataChunk scratch;
		for (idx_t i : {0, 63, 64, 127, 130}) {
			auto &byte = plain.bytes.get()[(count + 7) / 8 + i * 8 + 7];
			byte ^= 1;
			REQUIRE_THROWS(DecodeColumnPageInto(plain.View(), allocator, scratch, {}, limit));
			byte ^= 1;
		}
	}
}

TEST_CASE("All-valid numeric pages preserve physical bits and reject invalid validity metadata",
          "[rocks_numeric_page_validity]") {
	constexpr idx_t count = 65, limit = 1 << 20;
	auto &allocator = Allocator::DefaultAllocator();
	for (const auto &type : {LogicalType::BIGINT, LogicalType::DOUBLE}) {
		Vector input(type, count);
		for (idx_t i = 0; i < count; ++i) {
			const uint64_t bits = i == 0 ? 0x8000000000000000ULL : 0x7ff8000000000000ULL + i;
			input.SetValue(i, type == LogicalType::BIGINT ? Value::BIGINT(std::bit_cast<int64_t>(bits))
			                                              : Value::DOUBLE(std::bit_cast<double>(bits)));
		}
		FlatVector::SetSize(input, count);
		auto plain = EncodeColumnPage(input, 0, count, allocator, limit, false);
		Vector output(type, nullptr);
		for (bool compress : {false, true}) {
			auto encoded = EncodeColumnPage(input, 0, count, allocator, limit, compress);
			auto view = encoded.View();
			view.null_count.reset();
			DecodeColumnPage(view, allocator, output, limit);
			REQUIRE(EncodeColumnPage(output, 0, count, allocator, limit, false).View().bytes == plain.View().bytes);
		}
		auto bad = plain.View();
		auto truncated = bad;
		truncated.bytes.remove_suffix(1);
		--truncated.decoded_length;
		REQUIRE_THROWS(DecodeColumnPage(truncated, allocator, output, limit));
		bad.null_count = 1;
		REQUIRE_THROWS(DecodeColumnPage(bad, allocator, output, limit));
		bad.null_count.reset();
		plain.bytes.get()[8] |= 2;
		REQUIRE_THROWS(DecodeColumnPage(bad, allocator, output, limit));
		plain.bytes.get()[8] = 0;
		REQUIRE_THROWS(DecodeColumnPage(bad, allocator, output, limit));
		plain.bytes.get()[8] = 1;
		REQUIRE(EncodeColumnPage(output, 0, count, allocator, limit, false).View().bytes == plain.View().bytes);
		DataChunk scratch;
		scratch.Initialize(allocator, {type}, count + 1);
		scratch.SetChildCardinality(1);
		FlatVector::ValidityMutable(scratch.data[0]).SetAllInvalid(count + 1);
		AppendColumnPageInto(plain.View(), allocator, scratch, {}, limit);
		REQUIRE(scratch.size() == count + 1);
		REQUIRE(scratch.GetValue(0, 0).IsNull());
		auto appended = EncodeColumnPage(scratch.data[0], 1, count, allocator, limit, false);
		REQUIRE(appended.View().bytes == plain.View().bytes);
	}
}

TEST_CASE("Compressed fixed page append copies values out of reusable scratch", "[rocks_numeric_page_validity]") {
	constexpr idx_t count = 1024, limit = 1 << 20;
	auto &allocator = Allocator::DefaultAllocator();
	Vector input(LogicalType::BIGINT, count);
	for (idx_t i = 0; i < count; ++i) {
		input.SetValue(i, i % 7 ? Value::BIGINT(i % 3) : Value(LogicalType::BIGINT));
	}
	FlatVector::SetSize(input, count);
	auto compressed = EncodeColumnPage(input, 0, count, allocator, limit, true);
	auto plain = EncodeColumnPage(input, 0, count, allocator, limit, false);
	auto page = compressed.View();
	REQUIRE(page.compression == 1);
	auto bytes = allocator.Allocate(page.decoded_length);
	DataChunk target;
	target.Initialize(allocator, {LogicalType::BIGINT}, count * 2);
	AppendColumnPageInto(page, allocator, target, {bytes.get(), page.decoded_length}, limit);
	REQUIRE(memcmp(bytes.get(), plain.View().bytes.data(), page.decoded_length) == 0);
	memset(bytes.get(), 0xa5, page.decoded_length);
	AppendColumnPageInto(page, allocator, target, {bytes.get(), page.decoded_length - 1}, limit);
	REQUIRE(bytes.get()[0] == 0xa5);
	REQUIRE(target.size() == count * 2);
	for (idx_t offset : {idx_t(0), count}) {
		auto output = EncodeColumnPage(target.data[0], offset, count, allocator, limit, false);
		REQUIRE(output.View().bytes == plain.View().bytes);
	}
}

TEST_CASE("Complete column decoding scatters directly into owned private values", "[rocks_page_direct_scatter]") {
	constexpr idx_t count = 9, capacity = 18, limit = 1024 * 1024;
	auto &allocator = Allocator::DefaultAllocator();
	const vector<LogicalType> types {LogicalType::BIGINT, LogicalType::DOUBLE, LogicalType::BOOLEAN,
	                                 LogicalType::VARCHAR};
	for (const auto &type : types) {
		INFO(type.ToString());
		Vector input(type, count);
		for (idx_t row = 0; row < count; ++row) {
			Value value(type);
			if (row % 4 != 1) {
				if (type == LogicalType::VARCHAR) {
					value = Value(row == 2 ? string() : string(8192, 'x') + "中文" + string(1, '\0') + "tail");
				} else if (type == LogicalType::DOUBLE) {
					value = Value::DOUBLE(row == 0   ? -0.0
					                      : row == 2 ? std::bit_cast<double>(uint64_t(0x7ff8000000000001ULL))
					                                 : double(row) * -0.5);
				} else if (type == LogicalType::BOOLEAN) {
					value = Value::BOOLEAN(row % 2 == 0);
				} else {
					value = Value::BIGINT(-int64_t(row) - 1);
				}
			}
			input.SetValue(row, value);
		}
		FlatVector::SetSize(input, count);
		for (bool compress : {false, true}) {
			for (bool repeated : {false, true}) {
				auto encoded = EncodeColumnPage(input, 0, count, allocator, limit, compress);
				Vector expected(type, capacity), actual(type, capacity);
				for (idx_t row = 0; row < capacity; ++row) {
					expected.SetValue(row, Value(type));
					actual.SetValue(row, Value(type));
				}
				FlatVector::SetSize(expected, capacity);
				FlatVector::SetSize(actual, capacity);
				vector<idx_t> targets;
				vector<ColumnScatterPosition> positions;
				for (idx_t row = 0; row < count; ++row) {
					const auto target = repeated ? row % 3 * 3 : (row * 5) % count * 2;
					targets.push_back(target);
					positions.push_back({row, target});
				}
				Vector decoded(type, nullptr);
				DecodeColumnPage(encoded.View(), allocator, decoded, limit);
				ScatterStorageColumn(decoded, positions, expected);
				ScatterColumnPageInto(encoded.View(), allocator, actual, targets, limit);
				Vector partial(type, capacity), reference(type, capacity);
				for (idx_t row = 0; row < capacity; ++row) {
					partial.SetValue(row, input.GetValue(row % count));
					reference.SetValue(row, input.GetValue(row % count));
				}
				FlatVector::SetSize(partial, capacity);
				FlatVector::SetSize(reference, capacity);
				ScatterStorageColumn(decoded, std::span(positions).subspan(1, 6), reference);
				ScatterColumnRangeInto(encoded.View(), allocator, partial, 1, std::span(targets).subspan(1, 6), limit);
				memset(encoded.bytes.get(), 0, encoded.byte_count);
				encoded.bytes = AllocatedData();
				REQUIRE(actual.size() == capacity);
				for (idx_t row = 0; row < capacity; ++row) {
					REQUIRE(Value::NotDistinctFrom(actual.GetValue(row), expected.GetValue(row)));
					REQUIRE(Value::NotDistinctFrom(partial.GetValue(row), reference.GetValue(row)));
				}
				// Re-encoding also distinguishes physical DOUBLE values such as negative zero.
				auto a = EncodeColumnPage(actual, 0, capacity, allocator, limit, false);
				auto b = EncodeColumnPage(expected, 0, capacity, allocator, limit, false);
				REQUIRE(a.View().bytes == b.View().bytes);
			}
		}
		auto plain = EncodeColumnPage(input, 0, count, allocator, limit, false);
		Vector target(type, capacity);
		FlatVector::SetSize(target, capacity);
		std::array<idx_t, count> positions {};
		ScatterColumnRangeInto(plain.View(), allocator, target, count, {}, limit);
		REQUIRE_THROWS(ScatterColumnRangeInto(plain.View(), allocator, target, count + 1, {}, limit));
		REQUIRE_THROWS(ScatterColumnRangeInto(plain.View(), allocator, target, 1, positions, limit));
		REQUIRE_THROWS(ScatterColumnPageInto(plain.View(), allocator, target, {}, limit));
		positions.back() = capacity;
		REQUIRE_THROWS(ScatterColumnPageInto(plain.View(), allocator, target, positions, limit));
		positions.back() = 0;
		REQUIRE_THROWS(ScatterColumnPageInto(plain.View(), allocator, target, positions, 1));
		Vector wrong(LogicalType::INTEGER, capacity);
		FlatVector::SetSize(wrong, capacity);
		REQUIRE_THROWS(ScatterColumnPageInto(plain.View(), allocator, wrong, positions, limit));
		Vector constant(input.GetValue(0), count_t(capacity));
		REQUIRE_THROWS(ScatterColumnPageInto(plain.View(), allocator, constant, positions, limit));
		auto original = EncodeColumnPage(input, 0, count, allocator, limit, false);
		auto original_view = original.View();
		for (idx_t byte = 0; byte < (count + 7) / 8; ++byte) {
			original.bytes.get()[byte] = ~original.bytes.get()[byte];
		}
		original.bytes.get()[(count + 7) / 8 - 1] &= uint8_t((1U << (count % 8)) - 1);
		original_view.null_bitmap = true;
		ScatterColumnPageInto(original_view, allocator, target, positions, limit);
		REQUIRE(Value::NotDistinctFrom(target.GetValue(0), input.GetValue(count - 1)));
		// A NULL row must still have a canonical empty payload, even if later rows overwrite its target.
		const idx_t validity = (count + 7) / 8;
		const auto corrupt = type == LogicalType::VARCHAR   ? validity + 2 * sizeof(uint32_t)
		                     : type == LogicalType::BOOLEAN ? validity + 1
		                                                    : validity + sizeof(uint64_t);
		plain.bytes.get()[corrupt] ^= 1;
		REQUIRE_THROWS(ScatterColumnPageInto(plain.View(), allocator, target, positions, limit));
		REQUIRE_THROWS(
		    ScatterColumnRangeInto(plain.View(), allocator, target, 2, std::span(positions).first(1), limit));
		REQUIRE_THROWS(ScatterColumnRangeInto(plain.View(), allocator, target, 0, {}, limit));
		Vector empty(type, 1);
		FlatVector::SetSize(empty, 0);
		auto no_rows = EncodeColumnPage(empty, 0, 0, allocator, limit, false);
		ScatterColumnPageInto(no_rows.View(), allocator, target, {}, limit);
		REQUIRE(target.size() == capacity);
	}
}

TEST_CASE("Delta merge borrows only pinned plain strings through encoding", "[rocks_page_merge_strings]") {
	auto &allocator = Allocator::DefaultAllocator();
	constexpr idx_t limit = 1024 * 1024;
	string text(8192, 'x');
	text.replace(17, 3, "中文");
	text[27] = '\0';
	for (bool compressed : {false, true}) {
		Vector input(LogicalType::VARCHAR, 4);
		FlatVector::SetSize(input, 4);
		input.SetValue(0, Value(text));
		input.SetValue(1, Value(LogicalType::VARCHAR));
		input.SetValue(2, Value(""));
		input.SetValue(3, Value("short"));
		auto page = EncodeColumnPage(input, 0, 4, allocator, limit, compressed);
		REQUIRE(page.compression == (compressed ? 1 : 0));
		Vector merged(LogicalType::VARCHAR, 7);
		FlatVector::SetSize(merged, 7);
		vector<idx_t> targets {1, 2, 4, 5};
		if (!compressed) {
			vector<idx_t> invalid {1, 2, 2, 5};
			REQUIRE_THROWS(InitializeDeltaMergeColumn(page.View(), allocator, merged, invalid, limit));
			page.bytes.get()[1] = 1;
			REQUIRE_THROWS(InitializeDeltaMergeColumn(page.View(), allocator, merged, targets, limit));
			page.bytes.get()[1] = 0;
		}
		InitializeDeltaMergeColumn(page.View(), allocator, merged, targets, limit);
		CHECK(StringVector::GetStringAllocator(merged).IsEmpty() == !compressed);
		if (compressed) {
			memset(page.bytes.get(), 0, page.byte_count);
		} else {
			CHECK(merged.GetValue(0).IsNull());
			CHECK(merged.GetValue(3).IsNull());
			CHECK(merged.GetValue(6).IsNull());
		}
		CHECK(merged.GetValue(2).IsNull());
		auto selected = Vector::Ref(input);
		SelectionVector selection(3);
		selection.set_index(0, 3);
		selection.set_index(1, 0);
		selection.set_index(2, 1);
		selected.Slice(selection, 3);
		vector<ColumnScatterPosition> scatter {{0, 0}, {1, 2}, {2, 3}, {2, 5}, {2, 6}};
		Vector owned(LogicalType::VARCHAR, 7);
		FlatVector::SetSize(owned, 7);
		ScatterStorageColumn(selected, scatter, owned);
		REQUIRE_FALSE(StringVector::GetStringAllocator(owned).IsEmpty());
		ScatterDeltaMergeColumn(selected, scatter, merged);
		CHECK(StringVector::GetStringAllocator(merged).IsEmpty() == !compressed);
		REQUIRE(merged.size() == 7);
		auto encoded = EncodeColumnPage(merged, 0, 7, allocator, limit, false);
		Vector empty(LogicalType::VARCHAR, nullptr);
		selected.Reference(empty);
		input.Reference(empty);
		CHECK(owned.GetValue(2) == Value(text));
		memset(page.bytes.get(), 0, page.byte_count);
		Vector result(LogicalType::VARCHAR, nullptr);
		DecodeColumnPage(encoded.View(), allocator, result, limit);
		CHECK(result.GetValue(0) == Value("short"));
		CHECK(result.GetValue(1) == Value(text));
		CHECK(result.GetValue(2) == Value(text));
		CHECK(result.GetValue(3).IsNull());
		CHECK(result.GetValue(4) == Value(""));
		CHECK(result.GetValue(5).IsNull());
		CHECK(result.GetValue(6).IsNull());
	}
}

TEST_CASE("Partial numeric scatter preserves bit patterns and untouched NULLs", "[rocks_page_direct_scatter]") {
	auto &allocator = Allocator::DefaultAllocator();
	constexpr idx_t count = 257, limit = 1024 * 1024;
	for (const auto &type : {LogicalType::BIGINT, LogicalType::DOUBLE}) {
		Vector input(type, count);
		for (idx_t i = 0; i < count; ++i) {
			input.SetValue(i, type == LogicalType::BIGINT ? Value::BIGINT(-int64_t(i)) : Value::DOUBLE(-0.0));
		}
		if (type == LogicalType::DOUBLE) {
			input.SetValue(128, Value::DOUBLE(std::bit_cast<double>(uint64_t(0x7ff8000000000001ULL))));
		} else {
			input.SetValue(128, Value::BIGINT(std::numeric_limits<int64_t>::min()));
		}
		FlatVector::SetSize(input, count);
		const std::array<idx_t, 4> positions {3, 1, 0, 3};
		for (bool compress : {false, true}) {
			auto encoded = EncodeColumnPage(input, 0, count, allocator, limit, compress);
			Vector actual(type, 5), expected(type, 5);
			FlatVector::SetSize(actual, 5);
			FlatVector::SetSize(expected, 5);
			FlatVector::ValidityMutable(actual).SetAllInvalid(5);
			FlatVector::ValidityMutable(expected).SetAllInvalid(5);
			for (idx_t i = 0; i < positions.size(); ++i) {
				expected.SetValue(positions[i], input.GetValue(127 + i));
			}
			ScatterColumnRangeInto(encoded.View(), allocator, actual, 127, positions, limit);
			auto check = [&]() {
				const auto lhs = EncodeColumnPage(actual, 0, 5, allocator, limit, false);
				const auto rhs = EncodeColumnPage(expected, 0, 5, allocator, limit, false);
				REQUIRE(lhs.View().bytes == rhs.View().bytes);
			};
			check();
			const std::array<ColumnScatterPosition, 4> indexed {{{256, 3}, {128, 2}, {0, 3}, {128, 1}}};
			for (const auto &entry : indexed) {
				expected.SetValue(entry.target, input.GetValue(entry.source));
			}
			ScatterSelectedPageInto(encoded.View(), allocator, actual, indexed, limit);
			check();
		}
	}
}

TEST_CASE("Column append validates skipped payloads and slice bounds", "[rocks_base_page_output]") {
	auto &allocator = Allocator::DefaultAllocator();
	constexpr idx_t limit = 65536;
	for (auto type : {LogicalType::BIGINT, LogicalType::DOUBLE, LogicalType::BOOLEAN, LogicalType::VARCHAR}) {
		Vector input(type, 4);
		FlatVector::SetSize(input, 4);
		for (idx_t row = 0; row < 4; ++row) {
			input.SetValue(row, row == 3 ? Value() : Value::BOOLEAN(true).DefaultCastAs(type));
		}
		auto encoded = EncodeColumnPage(input, 0, 4, allocator, limit, false);
		DataChunk target;
		target.Initialize(allocator, {type}, 3);
		auto append = [&](idx_t first, idx_t rows) {
			AppendColumnPageInto(encoded.View(), allocator, target, {}, limit, ColumnPageSlice {first, rows});
		};
		REQUIRE_THROWS(append(0, 0));
		REQUIRE_THROWS(append(5, 1));
		REQUIRE_THROWS(append(3, 2));
		REQUIRE_THROWS(append(0, 4));
		append(1, 1);
		REQUIRE(Value::NotDistinctFrom(target.GetValue(0, 0), input.GetValue(0)));
		if (type == LogicalType::VARCHAR) {
			// Assign a byte to the skipped NULL while keeping offsets monotone.
			auto &boundary = encoded.bytes.get()[1 + 3 * sizeof(uint32_t)];
			--boundary;
			REQUIRE_THROWS(append(1, 1));
			boundary = 0;
			REQUIRE_THROWS(append(1, 1));
		} else {
			encoded.bytes.get()[encoded.byte_count - 1] = 1;
			REQUIRE_THROWS(append(1, 1));
		}
	}
}

TEST_CASE("Indexed numeric scatter checks unselected NULLs and both bounds", "[rocks_page_direct_scatter]") {
	auto &allocator = Allocator::DefaultAllocator();
	constexpr idx_t limit = 1024 * 1024;
	Vector input(LogicalType::BIGINT, 3), output(LogicalType::BIGINT, 2);
	FlatVector::SetSize(input, 3);
	FlatVector::SetSize(output, 2);
	input.SetValue(0, Value::BIGINT(42));
	input.SetValue(1, Value());
	input.SetValue(2, Value());
	auto encoded = EncodeColumnPage(input, 0, 3, allocator, limit, false);
	auto page = encoded.View();
	std::array<ColumnScatterPosition, 2> selected {{{1, 0}, {0, 1}}};
	ScatterSelectedPageInto(page, allocator, output, selected, limit);
	REQUIRE(output.GetValue(0).IsNull());
	REQUIRE(output.GetValue(1).GetValue<int64_t>() == 42);
	selected[1] = {3, 0};
	REQUIRE_THROWS(ScatterSelectedPageInto(page, allocator, output, selected, limit));
	selected[1] = {0, 2};
	REQUIRE_THROWS(ScatterSelectedPageInto(page, allocator, output, selected, limit));
	selected[1] = {0, 1};
	string damaged(page.bytes);
	damaged.back() = 1;
	page.bytes = damaged;
	REQUIRE_THROWS(ScatterSelectedPageInto(page, allocator, output, selected, limit));
}

TEST_CASE("Partial numeric scatter checks NULLs across bitmap words and the tail", "[rocks_page_direct_scatter]") {
	constexpr idx_t count = 137, limit = 4096;
	auto &allocator = Allocator::DefaultAllocator();
	for (auto type : {LogicalType::BIGINT, LogicalType::DOUBLE}) {
		Vector input(type, count), output(type, 3);
		FlatVector::SetSize(input, count);
		FlatVector::SetSize(output, 3);
		for (idx_t i = 0; i < count; ++i) {
			input.SetValue(i, type == LogicalType::BIGINT ? Value::BIGINT(i) : Value::DOUBLE(i + 0.5));
		}
		for (auto row : {0, 1, 63, 64, 127, 128, 136}) {
			input.SetValue(row, Value());
		}
		auto encoded = EncodeColumnPage(input, 0, count, allocator, limit, false);
		auto page = encoded.View();
		const idx_t targets[] = {0, 1, 2};
		ScatterColumnRangeInto(page, allocator, output, 62, targets, limit);
		REQUIRE(output.GetValue(0) == input.GetValue(62));
		REQUIRE(output.GetValue(1).IsNull());
		REQUIRE(output.GetValue(2).IsNull());
		std::array<ColumnScatterPosition, 3> selected {{{128, 0}, {65, 2}, {65, 1}}};
		ScatterSelectedPageInto(page, allocator, output, selected, limit);
		REQUIRE(output.GetValue(0).IsNull());
		REQUIRE(output.GetValue(1) == input.GetValue(65));
		REQUIRE(output.GetValue(2) == input.GetValue(65));
		for (auto row : {0, 1, 127, 136}) {
			string damaged(page.bytes);
			damaged[(count + 7) / 8 + row * 8 + 7] = 1;
			auto corrupt = page;
			corrupt.bytes = damaged;
			REQUIRE_THROWS(ScatterSelectedPageInto(corrupt, allocator, output, selected, limit));
			REQUIRE_THROWS(ScatterColumnRangeInto(corrupt, allocator, output, 62, targets, limit));
			REQUIRE_THROWS(ScatterColumnRangeInto(corrupt, allocator, output, 0, {}, limit));
		}
	}
}

TEST_CASE("Indexed string scatter owns selected values and validates skipped offsets", "[rocks_page_direct_scatter]") {
	constexpr idx_t count = 6, limit = 65536;
	auto &allocator = Allocator::DefaultAllocator();
	Vector input(LogicalType::VARCHAR, count);
	FlatVector::SetSize(input, count);
	input.SetValue(0, Value("a"));
	input.SetValue(1, Value());
	input.SetValue(2, Value(string(4096, 'b')));
	input.SetValue(3, Value(""));
	input.SetValue(4, Value());
	input.SetValue(5, Value(string("x\0y", 3)));
	const std::array<ColumnScatterPosition, 5> positions {{{5, 0}, {2, 1}, {4, 2}, {2, 3}, {3, 4}}};
	for (bool compress : {false, true}) {
		Vector output(LogicalType::VARCHAR, positions.size());
		FlatVector::SetSize(output, positions.size());
		{
			auto encoded = EncodeColumnPage(input, 0, count, allocator, limit, compress);
			auto page = encoded.View();
			REQUIRE(bool(page.compression) == compress);
			ScatterSelectedPageInto(page, allocator, output, positions, limit);
			memset(encoded.bytes.get(), 0, page.bytes.size());
		}
		for (auto &entry : positions) {
			REQUIRE(Value::NotDistinctFrom(output.GetValue(entry.target), input.GetValue(entry.source)));
		}
	}
	auto plain = EncodeColumnPage(input, 0, count, allocator, limit, false);
	Vector output(LogicalType::VARCHAR, positions.size());
	FlatVector::SetSize(output, positions.size());
	// Keep offsets monotone but assign a byte to the unselected NULL.
	plain.bytes.get()[1 + 2 * sizeof(uint32_t)] = 2;
	REQUIRE_THROWS(ScatterSelectedPageInto(plain.View(), allocator, output, positions, limit));
	plain.bytes.get()[1 + 2 * sizeof(uint32_t)] = 0;
	REQUIRE_THROWS(ScatterSelectedPageInto(plain.View(), allocator, output, positions, limit));
}

TEST_CASE("String scatter restores valid slots across inline and heap boundaries", "[rocks_page_direct_scatter]") {
	constexpr idx_t limit = 4096;
	auto &allocator = Allocator::DefaultAllocator();
	Vector input(LogicalType::VARCHAR, 4);
	FlatVector::SetSize(input, 4);
	input.SetValue(0, Value(string(string_t::INLINE_LENGTH, 'i')));
	input.SetValue(1, Value(string(string_t::INLINE_LENGTH + 1, 'h')));
	input.SetValue(2, Value());
	input.SetValue(3, Value(string("abcd\0efghijklmnop", 17)));
	auto encoded = EncodeColumnPage(input, 0, 4, allocator, limit, false);
	Vector output(LogicalType::VARCHAR, 3);
	FlatVector::SetSize(output, 3);
	const idx_t targets[] = {1, 0, 2, 2};
	ScatterColumnRangeInto(encoded.View(), allocator, output, 0, targets, limit);
	memset(encoded.bytes.get(), 0, encoded.decoded_length);
	REQUIRE(output.GetValue(0) == input.GetValue(1));
	REQUIRE(output.GetValue(1) == input.GetValue(0));
	REQUIRE(output.GetValue(2) == input.GetValue(3));
}

TEST_CASE("Partial string scatter checks offsets outside its source range", "[rocks_page_direct_scatter]") {
	constexpr idx_t count = 9, limit = 4096;
	auto &allocator = Allocator::DefaultAllocator();
	Vector input(LogicalType::VARCHAR, count);
	{
		auto writer = FlatVector::Writer<string_t>(input, count);
		for (idx_t i = 0; i < count; ++i) {
			writer.WriteValue(string_t(string(i * 4, 'a' + i)));
		}
	}
	auto encoded = EncodeColumnPage(input, 0, count, allocator, limit, false);
	auto page = encoded.View();
	page.null_count.reset();
	Vector output(LogicalType::VARCHAR, count);
	FlatVector::SetSize(output, count);
	const idx_t targets[] = {3, 0, 3};
	ScatterColumnRangeInto(page, allocator, output, 3, targets, limit);
	REQUIRE(output.GetValue(0) == input.GetValue(4));
	REQUIRE(output.GetValue(3) == input.GetValue(5));
	for (idx_t offset : {2, 4, 7}) {
		auto &byte = encoded.bytes.get()[(count + 7) / 8 + offset * sizeof(uint32_t)];
		byte ^= 0xff;
		REQUIRE_THROWS(ScatterColumnRangeInto(page, allocator, output, 3, targets, limit));
		REQUIRE_THROWS(ScatterColumnRangeInto(page, allocator, output, count, {}, limit));
		byte ^= 0xff;
	}
}

TEST_CASE("Indexed scatter avoids a decoded vector for a plain page", "[rocks_page_direct_scatter_allocations]") {
	constexpr idx_t count = 4096, limit = 1024 * 1024;
	auto value = Value::BIGINT(42);
	SECTION("BIGINT") {
	}
	SECTION("non-inline VARCHAR") {
		value = Value(string(64, 'x'));
	}
	Vector input {value, count_t(count)};
	auto encoded = EncodeColumnPage(input, 0, count, Allocator::DefaultAllocator(), limit, false);
	const std::array<ColumnScatterPosition, 3> positions {{{count - 1, 0}, {3, 1}, {3, 2}}};
	auto measure = [&](bool direct) {
		SynopsisAllocationCounts counts;
		{
			Allocator allocator(SynopsisAllocate, SynopsisFree, SynopsisReallocate,
			                    make_uniq<SynopsisAllocatorData>(counts));
			Vector target(value.type(), positions.size());
			FlatVector::SetSize(target, positions.size());
			if (direct) {
				ScatterSelectedPageInto(encoded.View(), allocator, target, positions, limit);
			} else {
				Vector decoded(value.type(), nullptr);
				DecodeColumnPage(encoded.View(), allocator, decoded, limit);
				ScatterStorageColumn(decoded, positions, target);
			}
			for (const auto &entry : positions) {
				REQUIRE(target.GetValue(entry.target) == value);
			}
		}
		REQUIRE(counts.live == 0);
		return counts;
	};
	const auto control = measure(false);
	const auto direct = measure(true);
	REQUIRE(direct.peak + count * GetTypeIdSize(value.type().InternalType()) <= control.peak);
}

TEST_CASE("Plain column direct scatter removes the intermediate string allocation",
          "[rocks_page_direct_scatter_allocations]") {
	constexpr idx_t count = 64, limit = 1024 * 1024;
	string text(8192, 'x');
	text.replace(17, 3, "中文");
	text[27] = '\0';
	Vector input {Value(text), count_t(count)};
	auto encoded = EncodeColumnPage(input, 0, count, Allocator::DefaultAllocator(), limit, false);
	vector<idx_t> targets;
	vector<ColumnScatterPosition> positions;
	for (idx_t row = 0; row < count; ++row) {
		targets.push_back(count - row - 1);
		positions.push_back({row, count - row - 1});
	}
	auto measure = [&](bool direct, idx_t first) {
		SynopsisAllocationCounts counts;
		{
			Allocator allocator(SynopsisAllocate, SynopsisFree, SynopsisReallocate,
			                    make_uniq<SynopsisAllocatorData>(counts));
			DataChunk target;
			target.Initialize(allocator, {LogicalType::VARCHAR}, count);
			FlatVector::SetSize(target.data[0], count);
			if (direct && first) {
				ScatterColumnRangeInto(encoded.View(), allocator, target.data[0], first,
				                       std::span(targets).subspan(first), limit);
			} else if (direct) {
				ScatterColumnPageInto(encoded.View(), allocator, target.data[0], targets, limit);
			} else {
				Vector decoded(LogicalType::VARCHAR, nullptr);
				DecodeColumnPage(encoded.View(), allocator, decoded, limit);
				ScatterStorageColumn(decoded, std::span(positions).subspan(first), target.data[0]);
			}
			for (idx_t row = 0; row < count - first; ++row) {
				REQUIRE(target.data[0].GetValue(row) == Value(text));
			}
		}
		REQUIRE(counts.live == 0);
		return counts;
	};
	const auto control = measure(false, 0);
	const auto direct = measure(true, 0);
	const auto partial_control = measure(false, count / 2);
	const auto partial = measure(true, count / 2);
	CHECK(partial.calls < partial_control.calls);
	CHECK(partial.peak + count * text.size() <= partial_control.peak);
	INFO("control calls/peak " << control.calls << "/" << control.peak << ", direct " << direct.calls << "/"
	                           << direct.peak);
	CHECK(direct.calls < control.calls);
	CHECK(direct.peak + count * text.size() <= control.peak);
	const auto path = FileSystem::GetEnvVariable("DUCKDB_ROCKS_BASE_SCALE_PROOF");
	if (!path.empty()) {
		DuckDB db(nullptr);
		auto &fs = FileSystem::GetFileSystem(*db.instance);
		auto output = fs.OpenFile(path + ".direct_scatter_allocations.csv",
		                          FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		auto csv = "path,allocation_calls,peak_bytes\ncontrol," + std::to_string(control.calls) + "," +
		           std::to_string(control.peak) + "\ndirect," + std::to_string(direct.calls) + "," +
		           std::to_string(direct.peak) + "\npartial_control," + std::to_string(partial_control.calls) + "," +
		           std::to_string(partial_control.peak) + "\npartial," + std::to_string(partial.calls) + "," +
		           std::to_string(partial.peak) + "\n";
		fs.Write(*output, csv.data(), csv.size(), 0);
		output->Sync();
	}
}

TEST_CASE("Column page encoding checks private destination capacity before modifying bytes",
          "[rocks_page_encode_into]") {
	Vector input(LogicalType::BIGINT);
	input.SetValue(0, Value::BIGINT(17));
	FlatVector::SetSize(input, 1);
	std::array<uint8_t, 9> bytes;
	bytes.fill(0xA5);
	idx_t calls = 0;
	REQUIRE_THROWS(EncodeColumnPageInto(
	    input, 0, 1,
	    [&](idx_t size) {
		    ++calls;
		    REQUIRE(size == bytes.size());
		    return std::span<uint8_t>(bytes.data(), bytes.size() - 1);
	    },
	    bytes.size()));
	CHECK(calls == 1);
	for (auto byte : bytes) {
		CHECK(byte == 0xA5);
	}
	REQUIRE_THROWS(EncodeColumnPageInto(
	    input, 0, 1,
	    [&](idx_t) {
		    ++calls;
		    return std::span<uint8_t>(bytes);
	    },
	    bytes.size() - 1));
	CHECK(calls == 1);
	auto view = EncodeColumnPageInto(
	    input, 0, 1,
	    [&](idx_t) {
		    ++calls;
		    return std::span<uint8_t>(bytes);
	    },
	    bytes.size());
	CHECK(calls == 2);
	CHECK(view.bytes.data() == reinterpret_cast<const char *>(bytes.data()));
	CHECK(view.bytes.size() == bytes.size());
	CHECK(bytes[0] == 1);
	CHECK(bytes[1] == 17);
	for (idx_t index = 2; index < bytes.size(); ++index) {
		CHECK(bytes[index] == 0);
	}
}

TEST_CASE("Arena accounting preserves live retained blocks across reset reuse rewind and move",
          "[rocks_arena_accounting]") {
	SynopsisAllocationCounts counts;
	{
		Allocator allocator(SynopsisAllocate, SynopsisFree, SynopsisReallocate,
		                    make_uniq<SynopsisAllocatorData>(counts));
		ArenaAllocator arena(allocator, 1024);
		arena.Reset();
		CHECK(arena.AllocationSize() == counts.live);
		arena.Allocate(1);
		arena.Allocate(4096);
		REQUIRE(arena.GetHead()->next);
		CHECK(arena.AllocationSize() == counts.live);
		arena.Reset();
		REQUIRE(counts.live > 0);
		CHECK(arena.SizeInBytes() == 0);
		CHECK(arena.AllocationSize() == counts.live);
		const auto calls = counts.calls;
		arena.Allocate(17);
		CHECK(counts.calls == calls);
		CHECK(arena.AllocationSize() == counts.live);
		const auto position = arena.GetPosition();
		arena.Allocate(8192);
		CHECK(arena.AllocationSize() == counts.live);
		arena.Rewind(position);
		CHECK(arena.SizeInBytes() == 17);
		CHECK(arena.AllocationSize() == counts.live);
		arena.Reset();
		arena.Reset();
		CHECK(arena.SizeInBytes() == 0);
		CHECK(arena.AllocationSize() == counts.live);
		ArenaAllocator recipient(allocator);
		arena.Move(recipient);
		CHECK(arena.AllocationSize() == 0);
		CHECK(arena.IsEmpty());
		CHECK(recipient.AllocationSize() == counts.live);
		recipient.FreeAll();
		CHECK(recipient.AllocationSize() == 0);
		CHECK(counts.live == 0);
		arena.Allocate(1);
		CHECK(arena.AllocationSize() == counts.live);
		arena.Destroy();
		CHECK(arena.AllocationSize() == 0);
		CHECK(counts.live == 0);
	}
	CHECK(counts.live == 0);
}
