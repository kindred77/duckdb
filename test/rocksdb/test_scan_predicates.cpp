#include "storage_test_helpers.hpp"
#include "test_exception_matcher.hpp"
#include "../../extension/rocksdb/storage/storage_domain_internal.hpp"
#include <limits>

using namespace duckdb;
using namespace duckdb::rocks_storage;
using namespace duckdb::rocks_storage::test_support;

namespace {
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
	if (mode == 2) {
		while (auto candidate = cursor->NextCandidates()) {
			REQUIRE(candidate->early.data.ColumnCount() == 0);
			REQUIRE(candidate->token.page_ordinal == 1);
			sizes.push_back(candidate->early.data.size());
			auto selected = cursor->ReadSelected(candidate->token, candidate->row_ordinals);
			for (idx_t row = 0; row < selected.data.size(); ++row) {
				ids.push_back(selected.data.GetValue(0, row).GetValue<int64_t>());
			}
		}
	} else {
		while (auto batch = cursor->Next()) {
			sizes.push_back(batch->data.size());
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
				text.WriteValue(string_t(string(1, char(0xff))));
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
