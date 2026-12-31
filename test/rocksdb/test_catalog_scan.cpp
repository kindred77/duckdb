#include "duckdb/optimizer/cbo/engine/physical_search_session.hpp"
#include "cbo_plan_fixture.hpp"
#include "duckdb/common/enum_util.hpp"
#include <set>
#include "duckdb/storage/database_size.hpp"
#include "rocksdb/rate_limiter.h"
#include "rocksdb/perf_context.h"
#include "rocksdb/perf_level.h"
#include "rocksdb/iostats_context.h"
#include "base_test_file_system.hpp"
#include "test_crypto_provider.hpp"
#include "../../extension/rocksdb/execution/rocks_planning_facts.hpp"
#include "../../extension/rocksdb/execution/rocks_scan_work.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "storage_test_helpers.hpp"
#include "storage_file_observation.hpp"
#include "../../extension/rocksdb/storage/storage_domain_internal.hpp"
#include "../../extension/rocksdb/storage/tablet_metadata.hpp"
#include "test_exception_matcher.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "../../extension/rocksdb/storage/base_maintenance.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/query_profiler.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/storage/statistics/node_statistics.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "duckdb/storage/statistics/string_stats.hpp"
#include "duckdb/rocksdb/rocks_catalog.hpp"
#include "../../extension/rocksdb/transaction/rocks_write_queue.hpp"
#include <future>
#include "duckdb/rocksdb/base_codec.hpp"
#include "duckdb/rocksdb/row_target_codec.hpp"
#include "duckdb/rocksdb/rocks_statement.hpp"
#include "duckdb/rocksdb/planning_facts.hpp"
#include "duckdb/optimizer/cbo/optimizer/cost_based_optimizer.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rules.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_adapter.hpp"
#include "duckdb/optimizer/cbo/xforms/rule_registry.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/function/table_scan_work.hpp"
#include "duckdb/optimizer/cbo/cost/cost_model.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/optimizer/cbo/operators/native_operator_view.hpp"
#include "duckdb/optimizer/column_binding_replacer.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/expression/bound_parameter_expression.hpp"
#include "duckdb/planner/expression/bound_parameter_data.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/filter/table_filter_functions.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_between_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/execution_context.hpp"
#include "duckdb/parallel/thread_context.hpp"
#include "duckdb/execution/operator/scan/physical_dummy_scan.hpp"
#include "duckdb/execution/operator/scan/physical_table_scan.hpp"
#include "duckdb/common/serializer/binary_serializer.hpp"
#include "duckdb/common/serializer/binary_deserializer.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/constraints/not_null_constraint.hpp"
#include "duckdb/parser/constraints/unique_constraint.hpp"
#include "duckdb/parser/tableref/column_data_ref.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"

#include <map>
#include <limits>
#include <cstdlib>
#include <cstdio>
#include <array>
#include <atomic>
#include <thread>
#include <chrono>
#include <stdexcept>
#include <condition_variable>
#include <mutex>

#ifdef _WIN32
#include "duckdb/common/windows.hpp"
#include "duckdb/common/windows_undefs.hpp"
#else
#include <sys/resource.h>
#endif

using namespace duckdb;
using namespace duckdb::rocks_storage;
using namespace duckdb::rocks_storage::test_support;

namespace {
// Process CPU is distinct from cumulative operator wall time and includes background threads.
std::pair<uint64_t, uint64_t> ProcessCPUTimeNs() {
#ifdef _WIN32
	FILETIME created, exited, kernel, user;
	if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) {
		throw IOException("Cannot read process CPU times");
	}
	const auto nanos = [](const FILETIME &value) {
		return ((uint64_t(value.dwHighDateTime) << 32) | value.dwLowDateTime) * uint64_t(100);
	};
	return {nanos(kernel), nanos(user)};
#else
	struct rusage usage;
	if (getrusage(RUSAGE_SELF, &usage) != 0) {
		throw IOException("Cannot read process CPU times");
	}
	const auto nanos = [](const timeval &value) {
		return uint64_t(value.tv_sec) * uint64_t(1000000000) + uint64_t(value.tv_usec) * uint64_t(1000);
	};
	return {nanos(usage.ru_stime), nanos(usage.ru_utime)};
#endif
}

uint64_t ThreadCPUTimeNs() {
#ifdef _WIN32
	FILETIME created, exited, kernel, user;
	if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) {
		throw IOException("Cannot read thread CPU times");
	}
	const auto ticks = [](const FILETIME &value) {
		return (uint64_t(value.dwHighDateTime) << 32) | value.dwLowDateTime;
	};
	return (ticks(kernel) + ticks(user)) * uint64_t(100);
#elif defined(RUSAGE_THREAD)
	struct rusage usage;
	if (getrusage(RUSAGE_THREAD, &usage) != 0) {
		throw IOException("Cannot read thread CPU times");
	}
	return uint64_t(usage.ru_stime.tv_sec + usage.ru_utime.tv_sec) * uint64_t(1000000000) +
	       uint64_t(usage.ru_stime.tv_usec + usage.ru_utime.tv_usec) * uint64_t(1000);
#else
	throw NotImplementedException("Thread CPU diagnostics are unavailable on this platform");
#endif
}

class RocksSourceLocal {
public:
	RocksSourceLocal(table_function_init_local_t initialize, ClientContext &context, TableFunctionInitInput &input,
	                 GlobalTableFunctionState *global)
	    : thread(context), execution(context, thread, nullptr), state(initialize(execution, input, global)) {
	}
	optional_ptr<LocalTableFunctionState> get() {
		return state.get();
	}
	void reset() {
		state.reset();
	}

private:
	ThreadContext thread;
	ExecutionContext execution;
	unique_ptr<LocalTableFunctionState> state;
};

static table_function_get_staged_scan_t staged_plan_delegate = nullptr;
static table_function_get_staged_filter_t staged_filter_delegate = nullptr;
static idx_t staged_filter_output_limit = DConstants::INVALID_INDEX;
struct DiscountedStagePlan final : public TableScanPlan {
	explicit DiscountedStagePlan(shared_ptr<const TableScanPlan> original) : original(std::move(original)) {
		compact_output = this->original->compact_output;
		final_columns = this->original->final_columns;
	}
	void Bind(ClientContext &context, LogicalOperator &get) const override {
		original->Bind(context, get);
	}
	shared_ptr<const TableScanPlan> original;
};
shared_ptr<const TableScanPlan> DiscountStagedPlan(ClientContext &context, const LogicalGet &get,
                                                   shared_ptr<TableFunctionInfo> &facts) {
	auto plan = staged_plan_delegate(context, get, facts);
	return plan ? make_shared_ptr<DiscountedStagePlan>(std::move(plan)) : nullptr;
}
shared_ptr<const TableScanPlan> DiscountStagedFilter(ClientContext &context, const LogicalGet &get,
                                                     const vector<unique_ptr<Expression>> &predicates,
                                                     const vector<idx_t> &final_columns,
                                                     shared_ptr<TableFunctionInfo> &facts) {
	auto plan = staged_filter_delegate(context, get, predicates, final_columns, facts);
	if (final_columns.size() > staged_filter_output_limit) {
		return plan;
	}
	return plan ? make_shared_ptr<DiscountedStagePlan>(std::move(plan)) : nullptr;
}
} // namespace

namespace {
unique_ptr<QueryResult> RunQuery(Connection &connection, const string &sql) {
	INFO(sql);
	auto result = connection.Query(sql);
	result->Complete();
	INFO((result->HasError() ? result->GetError() : string()));
	REQUIRE_FALSE(result->HasError());
	return result;
}
void Execute(Connection &connection, const string &sql) {
	RunQuery(connection, sql);
}

struct TestNativeStorageInfo final : StorageExtensionInfo {
	TestNativeStorageInfo(const std::shared_ptr<migration::NativeResources> &native, bool compress,
	                      std::shared_ptr<BaseMaintenance> maintenance)
	    : native(native), compress(compress), maintenance(maintenance) {
	}
	std::weak_ptr<migration::NativeResources> native;
	bool compress;
	std::weak_ptr<BaseMaintenance> maintenance;
	uint32_t delta_rows = 0;
};
void RegisterTestNativeStorage(DatabaseInstance &db, const string &name,
                               const std::shared_ptr<migration::NativeResources> &native, bool compress,
                               std::shared_ptr<BaseMaintenance> maintenance = nullptr, uint32_t delta_rows = 0) {
	auto extension = CreateRocksStorageExtension();
	auto settings_info = make_shared_ptr<TestNativeStorageInfo>(native, compress, std::move(maintenance));
	settings_info->delta_rows = delta_rows;
	extension->storage_info = std::move(settings_info);
	extension->attach = [](optional_ptr<StorageExtensionInfo> info, ClientContext &context, AttachedDatabase &attached,
	                       const string &, AttachInfo &attach, AttachOptions &) -> unique_ptr<Catalog> {
		auto &settings = static_cast<TestNativeStorageInfo &>(*info);
		NativeDeltaOptions backend;
		backend.native_resources = settings.native.lock();
		rocks_storage::StorageOptions options;
		options.base.compress_pages = settings.compress;
		if (settings.delta_rows) {
			options.delta_rows_per_range = settings.delta_rows;
		}
		auto domain = make_shared_ptr<StorageDomain>(FileSystem::GetFileSystem(*context.db),
		                                             BufferManager::GetBufferManager(*context.db), attach.path, 1,
		                                             options, backend);
		auto runtime = settings.maintenance.lock();
		auto registration = runtime ? runtime->Register(domain) : nullptr;
		return make_uniq<RocksCatalog>(attached, std::move(domain), attach.path, std::move(registration));
	};
	StorageExtension::Register(DBConfig::GetConfig(db), name, extension);
}
void EqualStorageColumns(const ColumnDataCollection &actual, const ColumnDataCollection &expected) {
	REQUIRE(actual.Types().size() == expected.Types().size());
	for (idx_t column = 0; column < actual.Types().size(); ++column) {
		REQUIRE(actual.Types()[column].EqualsIncludingCollation(expected.Types()[column]));
	}
	string error;
	const auto equal = ColumnDataCollection::ResultEquals(actual, expected, error, true);
	INFO(error);
	REQUIRE(equal);
}
string CaptureStorageOperatorProfile(Connection &connection, const string &prefix, const string &sql,
                                     bool include_native = false) {
	auto &profiler = QueryProfiler::Get(*connection.context);
	REQUIRE(profiler.GetQuerySQL() == sql);
	string captured;
	idx_t node_id = 0;
	for (const auto &node : profiler.GetTreeMap()) {
		const auto &metrics = node.second.get().GetOperatorMetrics();
		const auto node_prefix =
		    prefix + std::to_string(node_id++) + "," + std::to_string(uint32_t(metrics.operator_type)) + ",";
		captured += node_prefix + "operator_time_ns," + std::to_string(uint64_t(metrics.time * 1000000000)) + "\n";
		captured += node_prefix + "operator_rows," + std::to_string(metrics.elements_returned) + "\n";
		captured += node_prefix + "operator_rows_scanned," + std::to_string(metrics.rows_scanned) + "\n";
		for (const auto &entry : metrics.GetExtraInfo()) {
			if (entry.first.find("rocks_scan.total.") == 0 || entry.first == "table_scan.profile.producing_threads" ||
			    entry.first == "table_scan.profile.peak_calls" ||
			    (include_native &&
			     (entry.first.find("rocks_scan.native.") == 0 || entry.first.find("rocks_scan.lookup.") == 0) &&
			     !entry.second.empty() && entry.second.find_first_not_of("0123456789") == string::npos)) {
				captured += node_prefix + entry.first + "," + entry.second + "\n";
			}
		}
	}
	return captured;
}

template <class PRODUCE>
void CompareStorageWindows(BufferManager &manager, FileSystem &fs, FileHandle &proof, Connection &oracle,
                           const string &projection, const vector<LogicalType> &types, idx_t rows, const string &label,
                           PRODUCE &&produce, bool ordered_sparse_keys = false) {
	constexpr idx_t window_limit = 65536;
	ColumnDataCollection window(manager, types);
	idx_t checked = 0, windows = 0, peak = 0;
	auto compare = [&] {
		if (!window.Count()) {
			return;
		}
		REQUIRE(window.Count() <= window_limit);
		REQUIRE(checked <= rows);
		REQUIRE(window.Count() <= rows - checked);
		const auto range = ordered_sparse_keys ? " ORDER BY id LIMIT " + std::to_string(window.Count()) + " OFFSET " +
		                                             std::to_string(checked)
		                                       : " WHERE id>=" + std::to_string(checked) + " AND id<" +
		                                             std::to_string(checked + window.Count()) + " ORDER BY id";
		auto expected = RunQuery(oracle, "SELECT " + projection + " FROM oracle" + range);
		EqualStorageColumns(window, expected->Collection());
		checked += window.Count();
		++windows;
		window.Reset();
	};
	auto consume = [&](DataChunk &chunk) {
		REQUIRE(chunk.ColumnCount() == window.Types().size());
		for (idx_t column = 0; column < chunk.ColumnCount(); ++column) {
			REQUIRE(chunk.data[column].GetType().EqualsIncludingCollation(window.Types()[column]));
		}
		for (idx_t offset = 0; offset < chunk.size();) {
			const auto count = MinValue<idx_t>(chunk.size() - offset, window_limit - window.Count());
			DataChunk piece;
			piece.InitializeEmpty(chunk.GetTypes());
			piece.Slice(chunk, offset, offset + count);
			window.Append(piece);
			peak = MaxValue<idx_t>(peak, window.Count());
			offset += count;
			if (window.Count() == window_limit) {
				compare();
			}
		}
	};
	produce(consume);
	compare();
	REQUIRE(checked == rows);
	REQUIRE(window.Count() == 0);
	auto line = label + "," + std::to_string(checked) + "," + std::to_string(windows) + "," + std::to_string(peak) +
	            "," + std::to_string(window_limit) + ",0\n";
	fs.Write(proof, line.data(), line.size(), fs.GetFileSize(proof));
}

void Insert(StorageTransaction &transaction, TableId table, Allocator &allocator,
            std::initializer_list<std::pair<int64_t, std::optional<int64_t>>> values) {
	transaction.BeginStatement();
	DataChunk chunk;
	Rows(chunk, allocator, values);
	transaction.Stage(table, 1, MutationKind::INSERT, chunk, BOTH);
	transaction.FinishStatement();
}

void CaptureDirectory(FileSystem &fs, const string &path, std::map<string, string> &files) {
	REQUIRE(fs.ListFiles(path, [&](const string &name, bool directory) {
		const auto child = fs.JoinPath(path, name);
		if (directory) {
			CaptureDirectory(fs, child, files);
		} else {
			auto file = fs.OpenFile(child, FileFlags::FILE_FLAGS_READ);
			const auto size = file->GetFileSize();
			REQUIRE(size >= 0);
			REQUIRE(size <= 8 * 1024 * 1024);
			string bytes(idx_t(size), '\0');
			file->Read(bytes.data(), bytes.size(), 0);
			files.emplace(child, std::move(bytes));
		}
	}));
}
TableId ReplaceEmptyTableTablets(StorageTransaction &storage, const vector<TabletId> &tablets) {
	const auto schema = storage.CatalogName(0, "main");
	REQUIRE(schema);
	const auto original = storage.CatalogName(*schema, "t");
	REQUIRE(original);
	const auto record = storage.CatalogRecord(*original);
	REQUIRE(record);
	auto definition = storage.Table(*original).definition;
	definition.tablets = tablets;
	storage.DropTable(*original);
	storage.SetCatalogName(*schema, "t", std::nullopt);
	storage.SetCatalogRecord(*original, std::nullopt);
	const auto table = storage.CreateTable(definition);
	storage.SetCatalogRecordBytes(table, *record);
	storage.SetCatalogName(*schema, "t", table);
	return table;
}
} // namespace

TEST_CASE("Node Base defaults outlive their configuring client and remain coherent across global changes",
          "[rocks_base_node_policy]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection observer(db);
	{
		Connection creator(db);
		Execute(creator,
		        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
		Execute(creator, "ATTACH " + SQLString::ToString(TestCreatePath("base-node-policy-clients")) +
		                     " AS rocks (TYPE rocksdb)");
		Execute(creator, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value BIGINT)");
		Execute(creator, "INSERT INTO rocks.main.t VALUES (1, 10)");
		Execute(creator, "SET GLOBAL rocksdb_base_policy = MAP {'base_l0_target_bytes':128, 'base_l0_max_bytes':256}");
	}
	observer.BeginTransaction();
	auto domain = Catalog::GetCatalog(*observer.context, "rocks").Cast<RocksCatalog>().Domain();
	observer.Commit();
	{
		const auto view = domain->CaptureSnapshot();
		const auto table = *view->CatalogName(*view->CatalogName(0, "main"), "t");
		auto flush = domain->Begin();
		flush->BeginStatement();
		REQUIRE_THROWS(flush->StageBaseFlush(table, 1, 1));
		flush->Rollback();
	}
	Execute(observer, "SELECT * FROM rocks.main.t");
	Execute(observer, "ALTER TABLE rocks.main.t SET (base_l0_target_bytes=524288, base_l0_max_bytes=1048576)");
	Execute(observer, "INSERT INTO rocks.main.t(id) VALUES (2)");

	Execute(observer, "ALTER TABLE rocks.main.t RESET (base_l0_target_bytes, base_l0_max_bytes)");
	Execute(observer, "SET GLOBAL rocksdb_base_policy = MAP {'base_l0_target_bytes':128, 'base_l0_max_bytes':256, "
	                  "'base_l1_target_bytes':128, 'base_l1_max_bytes':256}");
	Execute(observer, "UPDATE rocks.main.t SET value=99 WHERE id=1");
	{
		const auto view = domain->CaptureSnapshot();
		const auto table = *view->CatalogName(*view->CatalogName(0, "main"), "t");
		const auto group = view->RowGroups(table, 1)[0];
		for (auto mode : {CompactionMode::kAutomatic, CompactionMode::kRewriteRows}) {
			auto maintenance = domain->Begin();
			maintenance->BeginStatement();
			CompactionOptions compact;
			compact.mode = mode;
			REQUIRE_THROWS(maintenance->StageCompaction(table, 1, group, compact));
			maintenance->Rollback();
			REQUIRE(domain->CaptureSnapshot()
			            ->Read(table, 1, group, 0, 2, VALUE_ONLY)
			            .data.GetValue(0, 0)
			            .GetValue<int64_t>() == 99);
		}
	}
	const string first =
	    "SET GLOBAL rocksdb_base_policy = MAP {'base_l0_target_bytes':1048576, 'base_l0_max_bytes':2097152}";
	const string second =
	    "SET GLOBAL rocksdb_base_policy = MAP {'base_l0_target_bytes':4194304, 'base_l0_max_bytes':8388608}";
	Execute(observer, first);
	Connection setter(db);
	std::atomic<bool> done {false};
	std::exception_ptr writer_failure;
	std::jthread writer([&] {
		try {
			for (idx_t index = 0; index < 64; ++index) {
				auto result = setter.Query(index % 2 ? first : second);
				result->Complete();
				if (result->HasError()) {
					throw std::runtime_error("Node policy setter failed: " + result->GetError());
				}
			}
		} catch (...) {
			writer_failure = std::current_exception();
		}
		done = true;
	});
	bool mixed = false;
	idx_t samples = 0;
	std::exception_ptr reader_failure;
	try {
		do {
			const auto policy = domain->BaseStorageDefaults();
			mixed = mixed || !((policy.l0_target_bytes == 1048576 && policy.l0_max_bytes == 2097152) ||
			                   (policy.l0_target_bytes == 4194304 && policy.l0_max_bytes == 8388608));
			mixed = mixed || policy.l1_max_bytes != 2ULL << 30;
			++samples;
		} while (!done || samples < 2000);
	} catch (...) {
		reader_failure = std::current_exception();
	}
	writer.join();
	if (writer_failure) {
		std::rethrow_exception(writer_failure);
	}
	if (reader_failure) {
		std::rethrow_exception(reader_failure);
	}
	REQUIRE_FALSE(mixed);
	REQUIRE(samples >= 2000);
	Execute(observer, "RESET GLOBAL rocksdb_base_policy");
	REQUIRE(domain->BaseStorageDefaults().l0_max_bytes == 512ULL << 20);
}

TEST_CASE("SQL pending Base flush runs automatically with no query worker threads", "[rocks_base_background]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection,
	        "ATTACH " + SQLString::ToString(TestCreatePath("base-background-sql")) + " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, v BIGINT) WITH (base_flush_wait_ms=60000)");
	Execute(connection, "INSERT INTO rocks.main.t VALUES (1,10)");
	Execute(connection, "INSERT INTO rocks.main.t VALUES (2,20)");
	connection.BeginTransaction();
	auto domain = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>().Domain();
	connection.Commit();
	auto old = domain->CaptureSnapshot();
	const auto table = *old->CatalogName(*old->CatalogName(0, "main"), "t");
	const auto target = *old->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
	REQUIRE(old->BaseFiles(table, 1, 1).empty());
	Execute(connection, "ALTER TABLE rocks.main.t SET (base_flush_wait_ms=1)");
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
	bool flushed = false;
	while (std::chrono::steady_clock::now() < deadline) {
		if (!domain->CaptureSnapshot()->BaseFiles(table, 1, 1).empty()) {
			flushed = true;
			break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	REQUIRE(flushed);
	auto current = domain->CaptureSnapshot();
	REQUIRE(current->RowGroup(table, 1, 1).sealed);
	REQUIRE(current->GetPendingBaseStats(table, 1, 1).source_count == 0);
	REQUIRE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location == target.location);
	REQUIRE(current->Read(table, 1, 1, 0, 2, BOTH).data.size() == 2);
	REQUIRE(current->Read(table, 1, 1, 0, 2, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
	REQUIRE(old->BaseFiles(table, 1, 1).empty());
	REQUIRE(old->Read(table, 1, 1, 0, 2, BOTH).data.size() == 2);
	Execute(connection, "INSERT INTO rocks.main.t VALUES (3,30)");
	const auto next = domain->CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(3)))->location;
	REQUIRE(next.row_group_id == 2);
	REQUIRE(next.ordinal == 0);
	Execute(connection, "UPDATE rocks.main.t SET v=99 WHERE id=1");
	Execute(connection, "DELETE FROM rocks.main.t WHERE id=2");
	auto changed = domain->CaptureSnapshot();
	const auto changed_target = changed->Lookup(table, 1, EncodePrimaryKey(int64_t(1))).value();
	const auto group = changed->RowGroup(table, 1, changed_target.location.row_group_id);
	auto visible = changed->Read(table, 1, group.row_group_id, 0, group.row_count, BOTH);
	REQUIRE(visible.data.size() == 1);
	REQUIRE(visible.data.GetValue(1, 0).GetValue<int64_t>() == 99);
	REQUIRE_FALSE(changed->Lookup(table, 1, EncodePrimaryKey(int64_t(2))));
	REQUIRE(old->Read(table, 1, 1, 0, 2, BOTH).data.size() == 2);
	REQUIRE(current->Read(table, 1, 1, 0, 2, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
}

TEST_CASE("Scan layouts stay with their attachment and committed source", "[rocks_readonly_layout]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	const auto attach = "ATTACH " + SQLString::ToString(TestCreatePath("planning-layout")) + " AS rocks (TYPE rocksdb";
	auto layout = [&](bool keyed = true) {
		connection.BeginTransaction();
		auto slot = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>().GetPlanningLayout(keyed);
		connection.Commit();
		return slot;
	};
	auto lookup = [&](const string &name, const string &expected) {
		auto result = RunQuery(connection, "SELECT v FROM rocks.main." + name + " WHERE id = 17");
		REQUIRE(result->Collection().Count() == 1);
		REQUIRE(result->Collection().GetValue(0, 0).ToString() == expected);
	};
	Execute(connection, attach + ")");
	for (auto name : {string("a"), string("b")}) {
		Execute(connection, "CREATE TABLE rocks.main." + name + "(id BIGINT PRIMARY KEY, v VARCHAR)");
		Execute(connection,
		        "INSERT INTO rocks.main." + name + " SELECT i, repeat('" + name + "',32) FROM range(8192) r(i)");
	}
	Execute(connection, "CREATE TABLE rocks.main.no_key(id BIGINT, v VARCHAR)");
	Execute(connection, "INSERT INTO rocks.main.no_key SELECT i, repeat('a',32) FROM range(8192) r(i)");
	Execute(connection, "SET debug_enable_cbo=true");
	lookup("no_key", string(32, 'a'));
	REQUIRE_FALSE(layout(false));
	lookup("a", string(32, 'a'));
	REQUIRE_FALSE(layout());
	lookup("a", string(32, 'a'));
	auto committed = layout();
	REQUIRE(committed);
	lookup("a", string(32, 'a'));
	REQUIRE(layout() == committed);
	connection.BeginTransaction();
	Execute(connection, "UPDATE rocks.main.a SET v = 'private' WHERE id = 17");
	lookup("a", "private");
	connection.Rollback();
	lookup("a", string(32, 'a'));
	REQUIRE(layout() == committed);
	std::weak_ptr<const CachedPlanningLayout> prior = committed;
	Execute(connection, "UPDATE rocks.main.a SET v = 'new' WHERE id = 17");
	lookup("a", "new");
	committed.reset();
	lookup("a", "new");
	REQUIRE(prior.expired());
	REQUIRE(layout());
	Execute(connection, "UPDATE rocks.main.a SET v = repeat('a',32) WHERE id = 17");
	Execute(connection, "DETACH rocks");
	Execute(connection, attach + ", READ_ONLY)");
	REQUIRE_FALSE(layout());
	lookup("no_key", string(32, 'a'));
	REQUIRE_FALSE(layout());
	auto keyless = layout(false);
	REQUIRE(keyless);
	lookup("no_key", string(32, 'a'));
	REQUIRE(layout(false) == keyless);
	lookup("a", string(32, 'a'));
	auto first = layout();
	REQUIRE(first);
	REQUIRE(layout(false) == keyless);
	keyless.reset();
	{
		Connection peer(db);
		auto result = RunQuery(peer, "SELECT v FROM rocks.main.a WHERE id = 18");
		REQUIRE(result->Collection().GetValue(0, 0).ToString() == string(32, 'a'));
	}
	lookup("a", string(32, 'a'));
	REQUIRE(layout() == first);
	lookup("b", string(32, 'b'));
	REQUIRE(layout() == first);
	std::weak_ptr<const CachedPlanningLayout> retired = first;
	first.reset();
	lookup("b", string(32, 'b'));
	REQUIRE(retired.expired());
	REQUIRE(layout());
	Execute(connection, "DETACH rocks");
	Execute(connection, attach + ")");
	Execute(connection, "UPDATE rocks.main.b SET v = 'changed' WHERE id = 17");
	Execute(connection, "DETACH rocks");
	Execute(connection, attach + ", READ_ONLY)");
	REQUIRE_FALSE(layout());
	lookup("b", "changed");
	lookup("b", "changed");
}

TEST_CASE("Large integer planning layouts preserve signed bounds and nulls", "[rocks_integer_layout]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	const auto attach = "ATTACH " + SQLString::ToString(TestCreatePath("integer-layout")) + " AS rocks (TYPE rocksdb";
	Execute(connection, attach + ")");
	string columns = "v BIGINT", values = "CASE WHEN i = 0 THEN NULL ELSE i - 2 END";
	for (idx_t column = 1; column < 64; column++) {
		columns += ", c" + std::to_string(column) + " BIGINT";
		values += ", i";
	}
	Execute(connection, "CREATE TABLE rocks.main.t(" + columns + ")");
	Execute(connection, "CREATE TABLE rocks.main.keys(id BIGINT PRIMARY KEY, " + columns + ")");
	// Independent inserts create enough page summaries to exceed the full layout slot.
	for (idx_t batch = 0; batch < 52; batch++) {
		Execute(connection, "INSERT INTO rocks.main.t SELECT " + values + " FROM range(4) r(i)");
		if (batch < 32) {
			Execute(connection, "INSERT INTO rocks.main.keys SELECT i + " + std::to_string(batch * 4) + ", " + values +
			                        " FROM range(4) r(i)");
		}
	}
	Execute(connection, "DETACH rocks");
	Execute(connection, attach + ", READ_ONLY)");
	Execute(connection, "SET debug_enable_cbo=true");
	auto layout = [&](bool keyed = false) {
		connection.BeginTransaction();
		auto slot = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>().GetPlanningLayout(keyed);
		connection.Commit();
		return slot;
	};
	auto count = [&](const string &predicate, int64_t expected) {
		auto result = RunQuery(connection, "SELECT count(*) FROM rocks.main.t WHERE " + predicate);
		REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == expected);
	};
	REQUIRE_FALSE(layout());
	count("v < 0", 52);
	auto first = layout();
	REQUIRE(first);
	count("v >= -1 AND v <= 1", 156);
	count("v IS NULL", 52);
	count("v > 1", 0);
	count("c63 = 3", 52);
	REQUIRE(layout() == first);
	const auto other = "SELECT count(*) FROM rocks.main.keys WHERE v < 0";
	auto check_keys = [&] {
		auto result = RunQuery(connection, other);
		REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 32);
	};
	check_keys();
	REQUIRE(layout() == first);
	first.reset();
	check_keys();
	REQUIRE(layout(true));
	REQUIRE_FALSE(layout());
}

TEST_CASE("Background Base maintenance resumes after detach and excludes read only attachments",
          "[rocks_base_background_reopen]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	const auto root = TestCreatePath("base-background-reopen");
	const auto attach = "ATTACH " + SQLString::ToString(root) + " AS rocks (TYPE rocksdb";
	Execute(connection, attach + ")");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, v BIGINT) WITH (base_flush_wait_ms=60000)");
	Execute(connection, "INSERT INTO rocks.main.t VALUES (1,10)");
	TableId table;
	{
		connection.BeginTransaction();
		auto domain = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>().Domain();
		connection.Commit();
		auto view = domain->CaptureSnapshot();
		table = *view->CatalogName(*view->CatalogName(0, "main"), "t");
		REQUIRE(view->BaseFiles(table, 1, 1).empty());
	}
	Execute(connection, "DETACH rocks");
	{
		StorageDomain domain(FileSystem::GetFileSystem(*db.instance), BufferManager::GetBufferManager(*db.instance),
		                     root, 1);
		auto alter = domain.Begin();
		alter->BeginStatement();
		BaseStorageOverrides policy;
		policy.flush_wait_ms = 1;
		alter->SetBaseStoragePolicy(table, policy);
		alter->FinishStatement();
		REQUIRE(Commit(*alter).state == CommitState::COMMITTED);
	}
	Execute(connection, attach + ", READ_ONLY)");
	{
		connection.BeginTransaction();
		auto domain = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>().Domain();
		connection.Commit();
		std::this_thread::sleep_for(std::chrono::milliseconds(1200));
		REQUIRE(domain->CaptureSnapshot()->BaseFiles(table, 1, 1).empty());
		REQUIRE(domain->CaptureSnapshot()->GetPendingBaseStats(table, 1, 1).source_count == 1);
		Execute(connection, "SELECT * FROM rocks.main.t");
	}
	Execute(connection, "DETACH rocks");
	Execute(connection, attach + ")");
	{
		connection.BeginTransaction();
		auto domain = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>().Domain();
		connection.Commit();
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
		bool flushed = false;
		while (std::chrono::steady_clock::now() < deadline) {
			if (!domain->CaptureSnapshot()->BaseFiles(table, 1, 1).empty()) {
				flushed = true;
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		REQUIRE(flushed);
		REQUIRE(domain->CaptureSnapshot()->Read(table, 1, 1, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
	}
	Execute(connection, "DETACH rocks");
}

TEST_CASE("SQL Base policy uses physical metadata without a second persisted configuration",
          "[rocks_base_policy_sql]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	const auto root = TestCreatePath("base-policy-sql-authority");
	const auto attach = "ATTACH " + SQLString::ToString(root) + " AS rocks (TYPE rocksdb)";
	Execute(connection, attach);
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY) WITH (base_flush_wait_ms=1000)");
	string original_record;
	{
		connection.BeginTransaction();
		auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
		auto &native = catalog.TransactionFor(*connection.context);
		auto &storage = native.Storage();
		const auto schema = *storage.CatalogName(0, "main");
		const auto table = *storage.CatalogName(schema, "t");
		original_record = *storage.CatalogRecord(table);
		MemoryStream input(reinterpret_cast<data_ptr_t>(original_record.data()), original_record.size());
		auto info = BinaryDeserializer::Deserialize<CreateInfo>(input);
		REQUIRE(info->Cast<CreateTableInfo>().options.empty());
		Execute(connection, "SELECT sql FROM duckdb_tables() WHERE database_name='rocks' AND table_name='t'");
		auto previous_entry = native.CachedEntry(table);
		REQUIRE(previous_entry);
		const auto previous_sql = previous_entry->ToSQL();
		REQUIRE(previous_sql.find("1000") != string::npos);
		Execute(connection, "ALTER TABLE rocks.main.t SET (base_flush_wait_ms=2000)");
		REQUIRE(storage.Table(table).definition.base_storage.flush_wait_ms == 2000);
		REQUIRE(*storage.CatalogRecord(table) == original_record);
		Execute(connection, "SELECT sql FROM duckdb_tables() WHERE database_name='rocks' AND table_name='t'");
		const auto current_entry = native.CachedEntry(table);
		REQUIRE(current_entry);
		REQUIRE(current_entry->ToSQL().find("2000") != string::npos);
		REQUIRE(previous_entry->ToSQL() == previous_sql);
		connection.Commit();
	}
	{
		connection.BeginTransaction();
		auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
		auto &native = catalog.TransactionFor(*connection.context);
		auto &storage = native.Storage();
		const auto table = *storage.CatalogName(*storage.CatalogName(0, "main"), "t");
		auto overrides = storage.Table(table).definition.base_storage;
		overrides.flush_wait_ms = 3000;
		native.SetReadWrite();
		storage.BeginStatement();
		storage.SetBaseStoragePolicy(table, overrides);
		storage.FinishStatement();
		connection.Commit();
	}
	Execute(connection, "DETACH rocks");
	Execute(connection, attach);
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &storage = catalog.TransactionFor(*connection.context).Storage();
	const auto table = *storage.CatalogName(*storage.CatalogName(0, "main"), "t");
	REQUIRE(storage.Table(table).definition.base_storage.flush_wait_ms == 3000);
	REQUIRE(*storage.CatalogRecord(table) == original_record);
	auto result = connection.Query("SELECT sql FROM duckdb_tables() WHERE database_name='rocks' AND table_name='t'");
	result->Complete();
	REQUIRE_FALSE(result->HasError());
	const auto data = result->Fetch();
	REQUIRE(data);
	REQUIRE(data->GetValue(0, 0).GetValue<string>().find("3000") != string::npos);
	connection.Commit();
}

TEST_CASE("SQL column order maps to the original PK first physical schema across reopen",
          "[rocks_original_primary_schema]") {
	bool last = false;
	SECTION("middle SQL primary column") {
	}
	SECTION("last SQL primary column") {
		last = true;
	}
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	const auto root = TestCreatePath(last ? "original-pk-last" : "original-pk-middle");
	const auto attach = "ATTACH " + SQLString::ToString(root) + " AS rocks (TYPE rocksdb)";
	Execute(connection, attach);
	Execute(connection, last ? "CREATE TABLE rocks.main.t(value VARCHAR, flag BOOLEAN, id BIGINT PRIMARY KEY)"
	                         : "CREATE TABLE rocks.main.t(value VARCHAR, id BIGINT PRIMARY KEY, flag BOOLEAN)");
	Execute(connection, "INSERT INTO rocks.main.t(value,id,flag) VALUES ('a',1,true),('b',2,false)");
	const idx_t primary_slot = last ? 2 : 1;
	const idx_t flag_slot = last ? 1 : 2;
	auto check_physical = [&]() {
		connection.BeginTransaction();
		auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
		auto &storage = catalog.TransactionFor(*connection.context).Storage();
		const auto schema = *storage.CatalogName(0, "main");
		const auto table = *storage.CatalogName(schema, "t");
		const auto definition = storage.Table(table).definition;
		REQUIRE(definition.primary_key_column == primary_slot + 1);
		REQUIRE(definition.columns[0].column_id == definition.primary_key_column);
		REQUIRE(definition.columns[0].type == LogicalType::BIGINT);
		REQUIRE(definition.columns[1].column_id == 1);
		REQUIRE(definition.columns[2].column_id == (last ? 2 : 3));
		const auto group = storage.RowGroup(table, 1);
		REQUIRE(group.pages[0].column_id == 0);
		REQUIRE(group.pages[0].page_bytes == 81);
		connection.Commit();
	};
	auto initial = RunQuery(connection, "SELECT * FROM rocks.main.t ORDER BY id");
	REQUIRE(initial->GetNames()[0] == "value");
	REQUIRE(initial->GetNames()[primary_slot] == "id");
	REQUIRE(initial->GetNames()[flag_slot] == "flag");
	REQUIRE(initial->Collection().GetValue(0, 0).GetValue<string>() == "a");
	REQUIRE(initial->Collection().GetValue(primary_slot, 1).GetValue<int64_t>() == 2);
	initial.reset();
	check_physical();
	Execute(connection, "UPDATE rocks.main.t SET value='changed' WHERE id=1");
	Execute(connection, "UPDATE rocks.main.t SET id=3 WHERE id=2");
	Execute(connection, "DELETE FROM rocks.main.t WHERE id=1");
	Execute(connection, "INSERT INTO rocks.main.t(value,id,flag) VALUES ('upsert',3,true) ON CONFLICT(id) DO UPDATE "
	                    "SET value=excluded.value,flag=excluded.flag");
	Execute(connection, "SET debug_enable_cbo=true");
	{
		auto result =
		    RunQuery(connection, "SELECT a.value,a.id,a.flag FROM rocks.main.t a JOIN rocks.main.t b USING(id)");
		REQUIRE(result->RowCount() == 1);
		REQUIRE(result->Collection().GetValue(0, 0).GetValue<string>() == "upsert");
		REQUIRE(result->Collection().GetValue(1, 0).GetValue<int64_t>() == 3);
		REQUIRE(result->Collection().GetValue(2, 0).GetValue<bool>());
	}
	Execute(connection, "DETACH rocks");
	Execute(connection, attach);
	{
		auto result = RunQuery(connection, "SELECT * FROM rocks.main.t");
		REQUIRE(result->RowCount() == 1);
		REQUIRE(result->GetNames()[primary_slot] == "id");
		REQUIRE(result->Collection().GetValue(0, 0).GetValue<string>() == "upsert");
		REQUIRE(result->Collection().GetValue(primary_slot, 0).GetValue<int64_t>() == 3);
		REQUIRE(result->Collection().GetValue(flag_slot, 0).GetValue<bool>());
	}
	check_physical();
}

TEST_CASE("Rocks catalogs share original native provision within the DuckDB memory budget",
          "[rocks_native_resources_migration]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	config.SetOptionByName("memory_limit", "1536MiB");
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto baseline = manager.GetUsedMemory();
	const auto first = TestCreatePath("shared-native-first");
	const auto second = TestCreatePath("shared-native-second");
	Execute(connection, "ATTACH " + SQLString::ToString(first) + " AS first_rocks (TYPE rocksdb)");
	// Original provision includes one 1GiB merge lane, cache, WBM, write headroom and iterators.
	constexpr idx_t original_provision = (1024ULL + 64 + 64 + 128 + 16) << 20;
	const auto after_first = manager.GetUsedMemory();
	REQUIRE(after_first >= baseline + original_provision);
	Execute(connection, "ATTACH " + SQLString::ToString(second) + " AS second_rocks (TYPE rocksdb)");
	REQUIRE(manager.GetUsedMemory() < after_first + (16ULL << 20));
	Execute(connection, "CREATE TABLE first_rocks.main.t(id BIGINT PRIMARY KEY)");
	Execute(connection, "CREATE TABLE second_rocks.main.t(id BIGINT PRIMARY KEY)");
	Execute(connection, "INSERT INTO first_rocks.main.t VALUES (1)");
	Execute(connection, "INSERT INTO second_rocks.main.t VALUES (2)");
	auto result = RunQuery(connection, "SELECT sum(id) FROM (SELECT * FROM first_rocks.main.t UNION ALL "
	                                   "SELECT * FROM second_rocks.main.t)");
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 3);
	result.reset();
	Execute(connection, "DETACH first_rocks");
	REQUIRE(manager.GetUsedMemory() >= baseline + original_provision);
	Execute(connection, "DETACH second_rocks");
	REQUIRE(manager.GetUsedMemory() == baseline);
}

TEST_CASE("Native catalog decoder checks bounded input before requesting string payload",
          "[rocks_catalog][rocks_catalog_decode_bounds]") {
	class ObservedStream : public MemoryStream {
	public:
		ObservedStream(data_ptr_t buffer, idx_t size) : MemoryStream(buffer, size) {
		}
		void ReadData(data_ptr_t buffer, idx_t size) override {
			if (GetPosition() > GetCapacity() || size > GetCapacity() - GetPosition()) {
				++out_of_bounds_requests;
			}
			MemoryStream::ReadData(buffer, size);
		}
		idx_t out_of_bounds_requests = 0;
	};
	MemoryStream encoded;
	BinarySerializer serializer(encoded);
	serializer.Begin();
	serializer.WriteProperty<string>(100, "text", string(4096, 'x'));
	serializer.End();
	// Only a small safe length is declared. No large allocation experiment is needed.
	ObservedStream truncated(encoded.GetData(), sizeof(field_id_t) + 2);
	BinaryDeserializer deserializer(truncated);
	deserializer.Begin();
	REQUIRE_THROWS_AS(deserializer.ReadProperty<string>(100, "text"), std::exception);
	// Reject the announced size before allocation and before asking for its payload.
	REQUIRE(truncated.out_of_bounds_requests == 0);
	SECTION("valid strings preserve bytes and consume the exact record") {
		for (const auto &text : {string(), string("a\0b", 3), string(4096, 'x')}) {
			MemoryStream output;
			BinarySerializer encoder(output);
			encoder.Begin();
			encoder.WriteProperty<string>(100, "text", text);
			encoder.End();
			MemoryStream input(output.GetData(), output.GetPosition());
			BinaryDeserializer decoder(input);
			decoder.Begin();
			REQUIRE(decoder.ReadProperty<string>(100, "text") == text);
			decoder.End();
			REQUIRE(input.GetPosition() == output.GetPosition());
		}
	}
	SECTION("invalid read sizes do not move the cursor") {
		MemoryStream input(encoded.GetData(), encoded.GetPosition());
		input.SetPosition(1);
		REQUIRE_THROWS_AS(input.VerifyReadSize(NumericLimits<idx_t>::Maximum()), std::exception);
		REQUIRE(input.GetPosition() == 1);
		input.SetPosition(input.GetCapacity() + 1);
		REQUIRE_THROWS_AS(input.VerifyReadSize(0), std::exception);
		REQUIRE(input.GetPosition() == input.GetCapacity() + 1);
	}
}

TEST_CASE("Rocks SQL batches wide row targets within the shared read budget", "[rocks_catalog][rocks_scan_budget]") {
	bool hidden_primary = false;
	SECTION("projected primary key") {
	}
	SECTION("hidden primary key") {
		hidden_primary = true;
	}
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	const auto root = TestCreatePath(hidden_primary ? "scan-budget-hidden-pk" : "scan-budget-visible-pk");
	Execute(connection, "ATTACH " + SQLString::ToString(root) + " AS rocks (TYPE rocksdb)");
	string ddl = "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY";
	for (idx_t column = 1; column < 17; ++column) {
		ddl += ", c" + std::to_string(column) + " BIGINT";
	}
	Execute(connection, ddl + ")");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &native = catalog.TransactionFor(*connection.context);
	native.SetReadWrite();
	auto &storage = native.Storage();
	const auto schema = storage.CatalogName(0, "main");
	REQUIRE(schema);
	const auto table = storage.CatalogName(*schema, "t");
	REQUIRE(table);
	vector<LogicalType> types(17, LogicalType::BIGINT);
	vector<uint32_t> columns;
	for (uint32_t id = 1; id <= 17; ++id) {
		columns.push_back(id);
	}
	storage.BeginStatement();
	for (idx_t first = 0; first < 2048; first += 256) {
		DataChunk chunk;
		chunk.Initialize(BufferManager::GetBufferManager(*db.instance).GetBufferAllocator(), types, 256);
		for (idx_t column = 0; column < types.size(); ++column) {
			auto writer = FlatVector::Writer<int64_t>(chunk.data[column], 256);
			for (idx_t row = 0; row < 256; ++row) {
				writer.WriteValue(int64_t(first + row));
			}
		}
		storage.Stage(*table, 1, MutationKind::INSERT, chunk, columns);
	}
	storage.FinishStatement();
	connection.Commit();
	string projection = hidden_primary ? "rowid" : "rowid, id";
	for (idx_t column = 1; column < (hidden_primary ? 17 : 16); ++column) {
		projection += ", c" + std::to_string(column);
	}
	auto result = RunQuery(connection, "SELECT " + projection + " FROM rocks.main.t");
	REQUIRE(result->RowCount() == 2048);
	for (idx_t row = 0; row < result->RowCount(); ++row) {
		const auto target = DecodeRowTarget(StringValue::Get(result->Collection().GetValue(0, row)));
		const auto key = DecodeBigIntPrimaryKey(target.identity.encoded_primary_key);
		for (idx_t column = 1; column < result->ColumnCount(); ++column) {
			REQUIRE(result->Collection().GetValue(column, row).GetValue<int64_t>() == key);
		}
	}
}

TEST_CASE("Rocks SQL scans maximum original primary keys across vector boundaries",
          "[rocks_catalog][rocks_scan_variable_budget]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection,
	        "ATTACH " + SQLString::ToString(TestCreatePath("scan-budget-variable-pk")) + " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id VARCHAR PRIMARY KEY, value BIGINT)");
	// Preserve aggregate key volume using legal original keys across multiple vectors.
	for (idx_t first = 0; first < 4096; first += 64) {
		connection.BeginTransaction();
		auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
		auto &native = catalog.TransactionFor(*connection.context);
		native.SetReadWrite();
		auto &storage = native.Storage();
		const auto schema = storage.CatalogName(0, "main");
		REQUIRE(schema);
		const auto table = storage.CatalogName(*schema, "t");
		REQUIRE(table);
		storage.BeginStatement();
		DataChunk chunk;
		chunk.Initialize(BufferManager::GetBufferManager(*db.instance).GetBufferAllocator(),
		                 {LogicalType::VARCHAR, LogicalType::BIGINT}, 64);
		{
			auto writer = FlatVector::Writer<string_t>(chunk.data[0], 64);
			for (idx_t row = 0; row < 64; ++row) {
				writer.WriteValue(string(1020, 'x') + std::to_string(first + row));
			}
		}
		{
			auto writer = FlatVector::Writer<int64_t>(chunk.data[1], 64);
			for (idx_t row = 0; row < 64; ++row) {
				writer.WriteValue(int64_t(first + row));
			}
		}
		storage.Stage(*table, 1, MutationKind::INSERT, chunk, BOTH);
		storage.FinishStatement();
		connection.Commit();
	}
	auto result = RunQuery(connection, "SELECT rowid, value FROM rocks.main.t");
	REQUIRE(result->RowCount() == 4096);
	vector<bool> seen(4096, false);
	for (idx_t row = 0; row < result->RowCount(); ++row) {
		const auto target = DecodeRowTarget(StringValue::Get(result->Collection().GetValue(0, row)));
		const auto value = result->Collection().GetValue(1, row).GetValue<int64_t>();
		REQUIRE(value >= 0);
		REQUIRE(value < 4096);
		REQUIRE_FALSE(seen[idx_t(value)]);
		seen[idx_t(value)] = true;
		REQUIRE(target.identity.encoded_primary_key == EncodePrimaryKey(string(1020, 'x') + std::to_string(value)));
	}
	Execute(connection, "SET debug_enable_cbo=true");
	result = RunQuery(connection, "SELECT rowid, value FROM rocks.main.t WHERE value >= 4000 ORDER BY value");
	REQUIRE(result->RowCount() == 96);
	for (idx_t row = 0; row < result->RowCount(); ++row) {
		const auto target = DecodeRowTarget(StringValue::Get(result->Collection().GetValue(0, row)));
		REQUIRE(result->Collection().GetValue(1, row).GetValue<int64_t>() == int64_t(4000 + row));
		REQUIRE(target.identity.encoded_primary_key ==
		        EncodePrimaryKey(string(1020, 'x') + std::to_string(4000 + row)));
	}
}

TEST_CASE("Rocks SQL rejects catalog definitions inconsistent with physical storage",
          "[rocks_catalog][rocks_schema_match]") {
	string mismatch;
	SECTION("column type") {
		mismatch = "type";
	}
	SECTION("column count") {
		mismatch = "count";
	}
	SECTION("nullability") {
		mismatch = "nullable";
	}
	SECTION("primary key") {
		mismatch = "pk";
	}
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	const auto root = TestCreatePath("native-schema-match-" + mismatch);
	Execute(connection, "ATTACH " + SQLString::ToString(root) + " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value BIGINT)");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &native = catalog.TransactionFor(*connection.context);
	native.SetReadWrite();
	auto &storage = native.Storage();
	const auto schema = storage.CatalogName(0, "main");
	REQUIRE(schema);
	const auto table = storage.CatalogName(*schema, "t");
	REQUIRE(table);
	auto record = storage.CatalogRecord(*table);
	REQUIRE(record);
	MemoryStream input(reinterpret_cast<data_ptr_t>(record->data()), record->size());
	auto info = BinaryDeserializer::Deserialize<CreateInfo>(input);
	auto &definition = info->Cast<CreateTableInfo>();
	if (mismatch == "type") {
		definition.columns.GetColumnMutable(LogicalIndex(1)).SetType(LogicalType::VARCHAR);
	}
	if (mismatch == "count") {
		definition.columns.AddColumn(ColumnDefinition("extra", LogicalType::BIGINT));
	}
	if (mismatch == "nullable") {
		definition.constraints.push_back(make_uniq<NotNullConstraint>(LogicalIndex(1)));
	}
	if (mismatch == "pk") {
		definition.constraints.clear();
		definition.constraints.push_back(make_uniq<UniqueConstraint>(LogicalIndex(1), true));
		definition.constraints.push_back(make_uniq<NotNullConstraint>(LogicalIndex(0)));
	}
	MemoryStream output;
	BinarySerializer::Serialize(*info, output);
	storage.BeginStatement();
	storage.SetCatalogRecordBytes(
	    *table, std::string_view(reinterpret_cast<const char *>(output.GetData()), output.GetPosition()));
	storage.FinishStatement();
	connection.Commit();
	auto result = connection.Query("SELECT * FROM rocks.main.t");
	result->Complete();
	REQUIRE(result->HasError());
	REQUIRE(result->GetError().find("does not match physical storage") != string::npos);
	result.reset();
	Execute(connection, "DETACH rocks");
	Execute(connection, "ATTACH " + SQLString::ToString(root) + " AS rocks (TYPE rocksdb)");
	result = connection.Query("SELECT * FROM rocks.main.t");
	result->Complete();
	REQUIRE(result->HasError());
	REQUIRE(result->GetError().find("does not match physical storage") != string::npos);
}

TEST_CASE("Rocks native SQL scans Base Delta and execution transaction snapshots", "[rocks_catalog][rocks_sql_scan]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection writer(db);
	const auto extension = TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension";
	Execute(writer, "LOAD " + SQLString::ToString(extension));
	const auto root = TestCreatePath("native-catalog-scan");
	Execute(writer, "ATTACH " + SQLString::ToString(root) + " AS rocks (TYPE rocksdb)");
	Execute(writer, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value BIGINT)");
	writer.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*writer.context, "rocks").Cast<RocksCatalog>();
	auto &native = catalog.TransactionFor(*writer.context);
	native.SetReadWrite();
	auto &storage = native.Storage();
	const auto schema = storage.CatalogName(0, "main");
	REQUIRE(schema.has_value());
	const auto table = storage.CatalogName(*schema, "t");
	REQUIRE(table.has_value());
	auto &allocator = BufferManager::GetBufferManager(*db.instance).GetBufferAllocator();
	Insert(storage, *table, allocator, {{1, 10}, {2, std::nullopt}, {3, 30}});
	Insert(storage, *table, allocator, {{4, 40}, {5, 50}});
	writer.Commit();
	auto result = RunQuery(writer, "SELECT count(*), sum(value) FROM rocks.main.t");
	REQUIRE_FALSE(result->HasError());
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 5);
	REQUIRE(result->Collection().GetValue(1, 0).GetValue<int64_t>() == 130);
	result = RunQuery(writer, "SELECT id, rowid FROM rocks.main.t ORDER BY id");
	REQUIRE(result->RowCount() == 5);
	const auto first_row_target = DecodeRowTarget(StringValue::Get(result->Collection().GetValue(1, 0)));
	for (idx_t row = 0; row < result->RowCount(); ++row) {
		const auto target = DecodeRowTarget(StringValue::Get(result->Collection().GetValue(1, row)));
		REQUIRE(target.identity.table_id == *table);
		REQUIRE(DecodeBigIntPrimaryKey(target.identity.encoded_primary_key) ==
		        result->Collection().GetValue(0, row).GetValue<int64_t>());
		REQUIRE(target.location.tablet_id == 1);
		REQUIRE(target.location.ordinal == row);
	}
	result = RunQuery(writer, "SELECT id FROM rocks.main.t WHERE value IS NULL OR value >= 40 ORDER BY id");
	REQUIRE_FALSE(result->HasError());
	REQUIRE(result->RowCount() == 3);
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 2);
	REQUIRE(result->Collection().GetValue(0, 1).GetValue<int64_t>() == 4);
	REQUIRE(result->Collection().GetValue(0, 2).GetValue<int64_t>() == 5);
	Execute(writer, "SET debug_enable_cbo=true");
	Execute(writer, "CREATE TABLE native_cbo_control AS SELECT i FROM range(4) t(i)");
	writer.BeginTransaction();
	{
		Parser parser(*writer.context);
		parser.ParseQuery("SELECT sum(value) FROM rocks.main.t WHERE id >= 2");
		Planner planner(*writer.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		REQUIRE(planner.plan);
		REQUIRE(CostBasedOptimizer::ShouldOptimize(*writer.context, *planner.plan));
		vector<LogicalOperator *> pending {planner.plan.get()};
		idx_t scans = 0;
		while (!pending.empty()) {
			auto &node = *pending.back();
			pending.pop_back();
			if (node.type == LogicalOperatorType::LOGICAL_GET) {
				auto &get = node.Cast<LogicalGet>();
				REQUIRE(get.function.supports_bind_data_copy);
				auto disabled = get.function;
				disabled.supports_bind_data_copy = false;
				REQUIRE_FALSE(get.function == disabled);
				get.function.supports_bind_data_copy = false;
				REQUIRE_FALSE(CostBasedOptimizer::ShouldOptimize(*writer.context, *planner.plan));
				get.function.supports_bind_data_copy = true;
				++scans;
			}
			for (auto &child : node.children) {
				pending.push_back(child.get());
			}
		}
		REQUIRE(scans == 1);
		Parser native_parser(*writer.context);
		native_parser.ParseQuery("SELECT sum(i) FROM native_cbo_control");
		Planner native_planner(*writer.context);
		native_planner.CreatePlan(std::move(native_parser.statements[0]));
		REQUIRE(CostBasedOptimizer::ShouldOptimize(*writer.context, *native_planner.plan));
	}
	writer.Rollback();
	result = RunQuery(writer, "SELECT sum(value) FROM rocks.main.t WHERE id >= 2");
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 120);
	result = RunQuery(writer, "SELECT sum(i) FROM native_cbo_control");
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 6);
	Connection reader(db);
	Execute(reader, "PREPARE read_sum AS SELECT sum(value) FROM rocks.main.t");
	reader.BeginTransaction();
	result = RunQuery(reader, "EXECUTE read_sum");
	REQUIRE_FALSE(result->HasError());
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 130);
	writer.BeginTransaction();
	auto &update_native = catalog.TransactionFor(*writer.context);
	update_native.SetReadWrite();
	auto &update = update_native.Storage();
	const auto target = update.Lookup(*table, 1, EncodePrimaryKey(int64_t(1)));
	REQUIRE(target.has_value());
	update.BeginStatement();
	DataChunk value;
	value.Initialize(allocator, {LogicalType::BIGINT});
	FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(100);
	update.Stage(*table, 1, MutationKind::UPDATE, value, VALUE_ONLY, std::span<const RowTarget>(&*target, 1));
	update.FinishStatement();
	writer.Commit();
	result = RunQuery(reader, "EXECUTE read_sum");
	REQUIRE_FALSE(result->HasError());
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 130);
	reader.Commit();
	result = RunQuery(reader, "EXECUTE read_sum");
	REQUIRE_FALSE(result->HasError());
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 220);
	result = RunQuery(writer, "SELECT rowid FROM rocks.main.t WHERE id=1");
	REQUIRE(DecodeRowTarget(StringValue::Get(result->Collection().GetValue(0, 0))) == first_row_target);
	writer.BeginTransaction();
	{
		Parser parser(*writer.context);
		parser.ParseQuery("SELECT id FROM rocks.main.t WHERE value >= 90");
		Planner planner(*writer.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Optimizer optimizer(*planner.binder, *writer.context);
		auto plan = optimizer.Optimize(std::move(planner.plan));
		vector<LogicalOperator *> pending {plan.get()};
		idx_t filtered_scans = 0;
		while (!pending.empty()) {
			auto &node = *pending.back();
			pending.pop_back();
			if (node.type == LogicalOperatorType::LOGICAL_GET) {
				auto &get = node.Cast<LogicalGet>();
				REQUIRE(get.function.filter_pushdown);
				REQUIRE(get.table_filters.ColumnFilterCount() == 1);
				++filtered_scans;
			}
			for (auto &child : node.children) {
				pending.push_back(child.get());
			}
		}
		REQUIRE(filtered_scans == 1);
	}
	writer.Rollback();
	result = RunQuery(writer, "SELECT id FROM rocks.main.t WHERE value >= 90");
	REQUIRE(result->RowCount() == 1);
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 1);
	result = RunQuery(writer, "SELECT count(*) FROM rocks.main.t WHERE value >= 1000");
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 0);
	result = RunQuery(writer, "SELECT count(*) FROM rocks.main.t WHERE value IS NULL");
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 1);
	result = RunQuery(writer, "SELECT id, id FROM rocks.main.t WHERE value >= 30 AND id < 5 ORDER BY id");
	REQUIRE(result->RowCount() == 3);
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 1);
	REQUIRE(result->Collection().GetValue(1, 2).GetValue<int64_t>() == 4);
	result = RunQuery(writer, "SELECT count(*) FROM rocks.main.t WHERE value > id * 15 OR value IS NULL");
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 2);
	writer.BeginTransaction();
	{
		auto &scan_transaction = catalog.TransactionFor(*writer.context);
		auto entry = catalog.Table(scan_transaction, catalog.Schema(scan_transaction, *schema), *table);
		auto &manager = BufferManager::GetBufferManager(*db.instance);
		const auto baseline = manager.GetUsedMemory();
		unique_ptr<FunctionData> bind;
		auto function = entry->GetScanFunction(*writer.context, bind);
		TableFunctionInitInput initialize(bind.get(), vector<column_t> {0, 1}, vector<idx_t> {}, nullptr);
		auto state = function.init_global(*writer.context, initialize);
		RocksSourceLocal state_local(function.init_local, *writer.context, initialize, state.get());
		DataChunk output;
		output.Initialize(allocator, {LogicalType::BIGINT, LogicalType::BIGINT});
		TableFunctionInput input(bind.get(), state_local.get(), state.get());
		function.function(*writer.context, input, output);
		REQUIRE(output.size() == 3);
		writer.Interrupt();
		REQUIRE_THROWS_MATCHES(function.function(*writer.context, input, output), std::exception,
		                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("Interrupted")));
		writer.context->ClearInterrupt();
		state_local.reset();
		state.reset();
		bind.reset();
		// The manual scan also ends the statement normally ended by ClientContext.
		scan_transaction.Statement(*writer.context)->StatementEnd(*writer.context, nullptr);
		REQUIRE(output.GetValue(1, 0).GetValue<int64_t>() == 100);
		output.Destroy();
		REQUIRE(manager.GetUsedMemory() == baseline);
	}
	writer.Rollback();
	result = RunQuery(writer, "SELECT sum(value) FROM rocks.main.t");
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 220);
	Execute(reader, "DEALLOCATE read_sum");
	result.reset();
	Execute(writer, "DETACH rocks");
	Execute(writer, "ATTACH " + SQLString::ToString(root) + " AS rocks (TYPE rocksdb)");
	result = RunQuery(writer, "SELECT count(*), sum(value) FROM rocks.main.t");
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 5);
	REQUIRE(result->Collection().GetValue(1, 0).GetValue<int64_t>() == 220);
	result.reset();
	writer.BeginTransaction();
	auto &reopened_catalog = Catalog::GetCatalog(*writer.context, "rocks").Cast<RocksCatalog>();
	auto &reinsert_native = reopened_catalog.TransactionFor(*writer.context);
	reinsert_native.SetReadWrite();
	auto &reinsert = reinsert_native.Storage();
	const auto deleting = reinsert.Lookup(*table, 1, first_row_target.identity.encoded_primary_key);
	REQUIRE(deleting);
	REQUIRE(deleting->identity == first_row_target.identity);
	reinsert.BeginStatement();
	DataChunk empty;
	reinsert.Stage(*table, 1, MutationKind::DELETE, empty, {}, std::span<const RowTarget>(&*deleting, 1));
	reinsert.FinishStatement();
	Insert(reinsert, *table, allocator, {{1, 7}});
	writer.Commit();
	result = RunQuery(writer, "SELECT rowid FROM rocks.main.t WHERE id=1");
	const auto reincarnated = DecodeRowTarget(StringValue::Get(result->Collection().GetValue(0, 0)));
	REQUIRE(reincarnated.identity.encoded_primary_key == first_row_target.identity.encoded_primary_key);
	REQUIRE(reincarnated != first_row_target);
	result = RunQuery(writer, "SELECT count(*), sum(value) FROM rocks.main.t");
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 5);
	REQUIRE(result->Collection().GetValue(1, 0).GetValue<int64_t>() == 127);
	result.reset();
	Execute(writer, "DETACH rocks");
}

TEST_CASE("Rocks pushed filters match native SQL across types and empty batches", "[rocks_catalog][rocks_filters]") {
	bool cbo = false;
	SECTION("default optimizer") {
		cbo = false;
	}
	SECTION("CBO") {
		cbo = true;
	}
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection, "ATTACH " + SQLString::ToString(TestCreatePath(cbo ? "filters-cbo" : "filters-default")) +
	                        " AS rocks (TYPE rocksdb)");
	Execute(connection, "SET debug_enable_cbo=" + string(cbo ? "true" : "false"));
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, s VARCHAR, d DOUBLE, b BOOLEAN)");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &native = catalog.TransactionFor(*connection.context);
	native.SetReadWrite();
	auto &storage = native.Storage();
	const auto schema = storage.CatalogName(0, "main");
	const auto table = storage.CatalogName(*schema, "t");
	REQUIRE(table);
	auto &allocator = BufferManager::GetBufferManager(*db.instance).GetBufferAllocator();
	const vector<uint32_t> columns {1, 2, 3, 4};
	for (idx_t first = 0; first < STANDARD_VECTOR_SIZE + 2; first += STANDARD_VECTOR_SIZE) {
		const auto count = first == 0 ? idx_t(STANDARD_VECTOR_SIZE) : idx_t(2);
		DataChunk chunk;
		chunk.Initialize(allocator,
		                 {LogicalType::BIGINT, LogicalType::VARCHAR, LogicalType::DOUBLE, LogicalType::BOOLEAN});
		{
			auto ids = FlatVector::Writer<int64_t>(chunk.data[0], count);
			auto strings = FlatVector::Writer<string_t>(chunk.data[1], count);
			auto doubles = FlatVector::Writer<double>(chunk.data[2], count);
			auto booleans = FlatVector::Writer<bool>(chunk.data[3], count);
			for (idx_t row = 0; row < count; ++row) {
				ids.WriteValue(int64_t(first + row));
				if (first && row == 1) {
					strings.WriteNull();
					doubles.WriteNull();
					booleans.WriteNull();
				} else {
					strings.WriteValue(first ? "z" : "a");
					doubles.WriteValue(first ? 4.25 : 1.25);
					booleans.WriteValue(first != 0);
				}
			}
		}
		storage.BeginStatement();
		storage.Stage(*table, 1, MutationKind::INSERT, chunk, columns);
		storage.FinishStatement();
	}
	connection.Commit();
	Execute(connection, "CREATE TABLE control AS SELECT i::BIGINT id, "
	                    "CASE WHEN i=2049 THEN NULL WHEN i=2048 THEN 'z' ELSE 'a' END::VARCHAR s, "
	                    "CASE WHEN i=2049 THEN NULL WHEN i=2048 THEN 4.25 ELSE 1.25 END::DOUBLE d, "
	                    "CASE WHEN i=2049 THEN NULL ELSE i=2048 END::BOOLEAN b FROM range(2050) r(i)");
	const vector<string> predicates {"b",
	                                 "NOT b",
	                                 "b IS NULL",
	                                 "s='z'",
	                                 "s IS NOT NULL",
	                                 "s IN ('a','z')",
	                                 "s LIKE 'z%'",
	                                 "d >= 4 AND d < 5",
	                                 "d IS NULL",
	                                 "d > 0 AND id > 2047",
	                                 "d > id OR s IS NULL",
	                                 "(s='z' AND b) OR (s IS NULL AND d IS NULL)",
	                                 "id=2049",
	                                 "id > 3000"};
	for (const auto &predicate : predicates) {
		INFO(predicate);
		const auto rocks = "SELECT id, id, s, d, b FROM rocks.main.t WHERE " + predicate;
		const auto control = "SELECT id, id, s, d, b FROM control WHERE " + predicate;
		auto difference = RunQuery(connection, "SELECT count(*) FROM ((" + rocks + " EXCEPT ALL " + control +
		                                           ") UNION ALL (" + control + " EXCEPT ALL " + rocks + ")) q");
		REQUIRE(difference->Collection().GetValue(0, 0).GetValue<int64_t>() == 0);
	}
	auto count = RunQuery(connection, "SELECT count(*) FROM rocks.main.t WHERE b");
	REQUIRE(count->Collection().GetValue(0, 0).GetValue<int64_t>() == 1);
	auto conversion_error = connection.Query("SELECT CAST(s AS BIGINT) FROM rocks.main.t");
	conversion_error->Complete();
	REQUIRE(conversion_error->HasError());
	REQUIRE(conversion_error->GetErrorObject().Type() == ExceptionType::CONVERSION);
	conversion_error.reset();
	count = RunQuery(connection, "SELECT count(*) FROM rocks.main.t");
	REQUIRE(count->Collection().GetValue(0, 0).GetValue<int64_t>() == STANDARD_VECTOR_SIZE + 2);
}

TEST_CASE("Rocks SQL catalog admission and retained plan ownership remain bounded",
          "[rocks_catalog][rocks_catalog_capacity]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("native-catalog-capacity");
	Execute(connection, "SET memory_limit='16MB'");
	const auto before = manager.GetUsedMemory();
	auto failed = connection.Query("ATTACH " + SQLString::ToString(root) + " AS rocks (TYPE rocksdb)");
	failed->Complete();
	REQUIRE(failed->HasError());
	REQUIRE(failed->GetErrorObject().Type() == ExceptionType::OUT_OF_MEMORY);
	failed.reset();
	REQUIRE_FALSE(fs.DirectoryExists(root));
	REQUIRE(manager.GetUsedMemory() == before);
	Execute(connection, "SET memory_limit='4096MiB'");
	Execute(connection, "ATTACH " + SQLString::ToString(root) + " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value BIGINT)");
	const auto baseline = manager.GetUsedMemory();
	manager.SetMemoryLimit(baseline + 44 * 1024 * 1024);
	idx_t prepared = 0;
	for (; prepared < 64; ++prepared) {
		auto result =
		    connection.Query("PREPARE p" + std::to_string(prepared) + " AS SELECT sum(value) FROM rocks.main.t");
		result->Complete();
		if (result->HasError()) {
			REQUIRE(result->GetErrorObject().Type() == ExceptionType::OUT_OF_MEMORY);
			break;
		}
	}
	REQUIRE(prepared > 0);
	REQUIRE(prepared == 64);
	{
		const auto &first_prepared = ClientData::Get(*connection.context).prepared_statements.at("p0");
		REQUIRE(first_prepared->properties.always_require_rebind);
		REQUIRE_FALSE(first_prepared->physical_plan);
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
	auto prepared_result = RunQuery(connection, "EXECUTE p0");
	REQUIRE(prepared_result->RowCount() == 1);
	prepared_result.reset();
	REQUIRE(manager.GetUsedMemory() <= manager.GetMaxMemory());
	for (idx_t index = 0; index < prepared; ++index) {
		Execute(connection, "DEALLOCATE p" + std::to_string(index));
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
	vector<unique_ptr<LogicalOperator>> retained;
	bool rejected = false;
	for (idx_t index = 0; index < 64; ++index) {
		connection.BeginTransaction();
		try {
			Parser parser(*connection.context);
			parser.ParseQuery("SELECT sum(value) FROM rocks.main.t");
			Planner planner(*connection.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			retained.push_back(std::move(planner.plan));
			connection.Commit();
		} catch (const std::exception &exception) {
			REQUIRE(ErrorData(exception).Type() == ExceptionType::OUT_OF_MEMORY);
			connection.Rollback();
			rejected = true;
			break;
		}
	}
	REQUIRE(rejected);
	REQUIRE_FALSE(retained.empty());
	REQUIRE(retained.size() < 64);
	REQUIRE(manager.GetUsedMemory() <= manager.GetMaxMemory());
	weak_ptr<RocksTableEntry> pinned_entry;
	{
		auto node = retained.front().get();
		while (node->children.size() == 1) {
			node = node->children[0].get();
		}
		REQUIRE(node->type == LogicalOperatorType::LOGICAL_GET);
		auto &get = node->Cast<LogicalGet>();
		auto entry = get.function.get_table_entry(get.bind_data.get());
		REQUIRE(entry);
		pinned_entry = entry->Cast<RocksTableEntry>().shared_from_this();
	}
	Execute(connection, "DETACH rocks");
	REQUIRE_FALSE(pinned_entry.expired());
	REQUIRE(manager.GetUsedMemory() > before);
	Execute(connection, "SET memory_limit='4096MiB'");
	failed = connection.Query("ATTACH " + SQLString::ToString(root) + " AS rocks (TYPE rocksdb)");
	failed->Complete();
	REQUIRE(failed->HasError());
	REQUIRE(StringUtil::Lower(failed->GetError()).find("lock") != string::npos);
	failed.reset();
	retained.clear();
	REQUIRE(pinned_entry.expired());
	REQUIRE(manager.GetUsedMemory() == before);
	Execute(connection, "ATTACH " + SQLString::ToString(root) + " AS rocks (TYPE rocksdb)");
	auto count = RunQuery(connection, "SELECT count(*) FROM rocks.main.t");
	REQUIRE(count->Collection().GetValue(0, 0).GetValue<int64_t>() == 0);
	count.reset();
	Execute(connection, "DETACH rocks");
	REQUIRE(manager.GetUsedMemory() == before);
}

TEST_CASE("Rocks old SQL snapshots survive table drop and name reuse", "[rocks_catalog][rocks_catalog_lifetime]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection writer(db);
	Connection reader(db);
	Execute(writer,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	const auto root = TestCreatePath("native-catalog-drop-lifetime");
	Execute(writer, "ATTACH " + SQLString::ToString(root) + " AS rocks (TYPE rocksdb)");
	Execute(writer, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value BIGINT)");
	writer.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*writer.context, "rocks").Cast<RocksCatalog>();
	auto &native = catalog.TransactionFor(*writer.context);
	native.SetReadWrite();
	auto &storage = native.Storage();
	const auto schema = storage.CatalogName(0, "main");
	const auto original = storage.CatalogName(*schema, "t");
	REQUIRE(original);
	auto &allocator = BufferManager::GetBufferManager(*db.instance).GetBufferAllocator();
	Insert(storage, *original, allocator, {{1, 10}, {2, 20}});
	writer.Commit();
	reader.BeginTransaction();
	Execute(reader, "PREPARE old_read AS SELECT sum(value) FROM rocks.main.t");
	auto old = RunQuery(reader, "EXECUTE old_read");
	REQUIRE(old->Collection().GetValue(0, 0).GetValue<int64_t>() == 30);
	Execute(writer, "DROP TABLE rocks.main.t");
	auto missing = writer.Query("SELECT * FROM rocks.main.t");
	missing->Complete();
	REQUIRE(missing->HasError());
	old = RunQuery(reader, "EXECUTE old_read");
	REQUIRE(old->Collection().GetValue(0, 0).GetValue<int64_t>() == 30);
	Execute(writer, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value BIGINT)");
	writer.BeginTransaction();
	auto &replacement_native = catalog.TransactionFor(*writer.context);
	replacement_native.SetReadWrite();
	auto &replacement = replacement_native.Storage();
	const auto new_table = replacement.CatalogName(*schema, "t");
	REQUIRE(new_table);
	REQUIRE(*new_table != *original);
	Insert(replacement, *new_table, allocator, {{1, 99}});
	writer.Commit();
	old = RunQuery(reader, "SELECT sum(value) FROM rocks.main.t");
	REQUIRE(old->Collection().GetValue(0, 0).GetValue<int64_t>() == 30);
	reader.Commit();
	auto current = RunQuery(reader, "EXECUTE old_read");
	REQUIRE(current->Collection().GetValue(0, 0).GetValue<int64_t>() == 99);
	Execute(reader, "DEALLOCATE old_read");
	old.reset();
	current.reset();
	missing.reset();
	Execute(writer, "DETACH rocks");
	Execute(writer, "ATTACH " + SQLString::ToString(root) + " AS renamed (TYPE rocksdb)");
	current = RunQuery(reader, "SELECT sum(value) FROM renamed.main.t");
	REQUIRE(current->Collection().GetValue(0, 0).GetValue<int64_t>() == 99);
}

TEST_CASE("Rocks read-only open preserves files and excludes native writers", "[rocks_catalog][rocks_readonly]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	DuckDB other_db(nullptr, &config);
	Connection connection(db);
	Connection other(other_db);
	const auto load =
	    "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension");
	Execute(connection, load);
	Execute(other, load);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto missing = TestCreatePath("native-readonly-missing");
	REQUIRE_FALSE(fs.DirectoryExists(missing));
	auto failed = connection.Query("ATTACH " + SQLString::ToString(missing) + " AS rocks (TYPE rocksdb, READ_ONLY)");
	failed->Complete();
	REQUIRE(failed->HasError());
	REQUIRE_FALSE(fs.DirectoryExists(missing));
	const auto unknown = TestCreatePath("native-unknown-nonempty");
	fs.CreateDirectory(unknown);
	{
		auto file = fs.OpenFile(fs.JoinPath(unknown, "sentinel"),
		                        FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE);
		string payload = "unrecognized data must remain untouched";
		fs.Write(*file, payload.data(), payload.size(), 0);
	}
	std::map<string, string> unknown_before;
	CaptureDirectory(fs, unknown, unknown_before);
	failed = connection.Query("ATTACH " + SQLString::ToString(unknown) + " AS rocks (TYPE rocksdb)");
	failed->Complete();
	REQUIRE(failed->HasError());
	REQUIRE(failed->GetError().find("unknown nonempty") != string::npos);
	std::map<string, string> unknown_after;
	CaptureDirectory(fs, unknown, unknown_after);
	REQUIRE(unknown_before == unknown_after);
	const auto root = TestCreatePath("native-readonly-existing");
	const auto attach = "ATTACH " + SQLString::ToString(root) + " AS rocks (TYPE rocksdb";
	Execute(connection, attach + ")");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value BIGINT)");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &native = catalog.TransactionFor(*connection.context);
	native.SetReadWrite();
	auto &storage = native.Storage();
	const auto schema = storage.CatalogName(0, "main");
	const auto table = storage.CatalogName(*schema, "t");
	REQUIRE(table);
	auto &allocator = BufferManager::GetBufferManager(*db.instance).GetBufferAllocator();
	Insert(storage, *table, allocator, {{1, 10}, {2, 20}});
	Insert(storage, *table, allocator, {{3, 30}});
	connection.Commit();
	failed = other.Query(attach + ", READ_ONLY)");
	failed->Complete();
	REQUIRE(failed->HasError());
	REQUIRE(StringUtil::Lower(failed->GetError()).find("lock") != string::npos);
	Execute(connection, "DETACH rocks");
	std::map<string, string> before;
	CaptureDirectory(fs, root, before);
	Execute(connection, attach + ", READ_ONLY)");
	auto rows = RunQuery(connection, "SELECT count(*), sum(value) FROM rocks.main.t");
	REQUIRE(rows->Collection().GetValue(0, 0).GetValue<int64_t>() == 3);
	REQUIRE(rows->Collection().GetValue(1, 0).GetValue<int64_t>() == 60);
	connection.BeginTransaction();
	auto &readonly_catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	REQUIRE(readonly_catalog.Domain()->Options().read_only);
	REQUIRE(readonly_catalog.Domain()->Metrics().write_attempts == 0);
	auto &readonly_transaction = readonly_catalog.TransactionFor(*connection.context).Storage();
	REQUIRE_THROWS_MATCHES(readonly_transaction.BeginStatement(), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("Read-only")));
	REQUIRE_THROWS_MATCHES(readonly_transaction.TransactionId(), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("Read-only")));
	REQUIRE_THROWS_MATCHES(readonly_catalog.Domain()->Flush(), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("Read-only")));
	connection.Rollback();
	rows.reset();
	failed.reset();
	Execute(connection, "DETACH rocks");
	std::map<string, string> after;
	CaptureDirectory(fs, root, after);
	REQUIRE(before == after);
	// A competing writable open may create its own diagnostic log before native lock acquisition fails.
	Execute(connection, attach + ", READ_ONLY)");
	failed = other.Query(attach + ")");
	failed->Complete();
	REQUIRE(failed->HasError());
	REQUIRE(StringUtil::Lower(failed->GetError()).find("lock") != string::npos);
	failed.reset();
	Execute(connection, "DETACH rocks");
	Execute(other, attach + ")");
	rows = RunQuery(other, "SELECT sum(value) FROM rocks.main.t");
	REQUIRE(rows->Collection().GetValue(0, 0).GetValue<int64_t>() == 60);
}

TEST_CASE("Rocks scans preserve requested output order independently of private filter columns",
          "[rocks_scan_projection]") {
	vector<idx_t> requested {2, 0, 2};
	bool zero_output = false;
	SECTION("repeated reordered output") {
	}
	SECTION("private filter column") {
		requested = {2, 0};
	}
	SECTION("empty projection means identity") {
		requested.clear();
	}
	SECTION("zero column output retains filtered cardinality") {
		requested.clear();
		zero_output = true;
	}
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection, "ATTACH " +
	                        SQLString::ToString(TestCreatePath(string("scan-output-projection-") +
	                                                           (requested.empty() ? (zero_output ? "zero" : "identity")
	                                                            : requested.size() == 2 ? "private"
	                                                                                    : "repeated"))) +
	                        " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value BIGINT, payload BIGINT)");
	Execute(connection, "INSERT INTO rocks.main.t VALUES (1,10,100),(2,20,200),(3,30,300),(4,NULL,400),(5,50,500)");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &transaction = catalog.TransactionFor(*connection.context);
	auto &storage = transaction.Storage();
	const auto schema = *storage.CatalogName(0, "main");
	const auto table = *storage.CatalogName(schema, "t");
	auto entry = catalog.Table(transaction, catalog.Schema(transaction, schema), table);
	unique_ptr<FunctionData> bind;
	auto function = entry->GetScanFunction(*connection.context, bind);
	TableFilterSet filters;
	filters.PushFilter(ProjectionIndex(1), ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_GREATERTHAN,
	                                                                                Value::BIGINT(20)));
	PhysicalPlan physical_plan(BufferManager::GetBufferManager(*db.instance).GetBufferAllocator());
	auto &zero = physical_plan.Make<PhysicalDummyScan>(vector<LogicalType> {}, 1);
	TableFunctionInitInput invalid(bind.get(), vector<column_t> {0, 1, 2}, vector<idx_t> {3}, &filters);
	REQUIRE_THROWS(function.init_global(*connection.context, invalid));
	TableFunctionInitInput initialize(bind.get(), vector<column_t> {0, 1, 2}, requested, &filters, nullptr,
	                                  zero_output ? &zero : nullptr);
	auto state = function.init_global(*connection.context, initialize);
	RocksSourceLocal state_local(function.init_local, *connection.context, initialize, state.get());
	TableFunctionInput input(bind.get(), state_local.get(), state.get());
	DataChunk output;
	const auto expected = requested.empty() && !zero_output ? vector<idx_t> {0, 1, 2} : requested;
	output.Initialize(BufferManager::GetBufferManager(*db.instance).GetBufferAllocator(),
	                  vector<LogicalType>(expected.size(), LogicalType::BIGINT));
	function.function(*connection.context, input, output);
	REQUIRE(output.size() == 2);
	REQUIRE(output.ColumnCount() == expected.size());
	for (idx_t row = 0; row < 2; ++row) {
		const auto id = row ? 5 : 3;
		const std::array<int64_t, 3> values {id, id * 10, id * 100};
		for (idx_t column = 0; column < expected.size(); ++column) {
			REQUIRE(output.GetValue(column, row).GetValue<int64_t>() == values[expected[column]]);
		}
	}
	state_local.reset();
	state.reset();
	bind.reset();
	transaction.Statement(*connection.context)->StatementEnd(*connection.context, nullptr);
	connection.Rollback();
	REQUIRE(output.size() == 2);
	if (!expected.empty()) {
		REQUIRE(output.GetValue(0, 1).GetValue<int64_t>() == (expected[0] == 0 ? 5 : expected[0] == 1 ? 50 : 500));
	}
}

TEST_CASE("Rocks pruned scans keep SQL values across empty batches Delta deletes and held snapshots",
          "[rocks_scan_projection_sql]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db), other(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection,
	        "ATTACH " + SQLString::ToString(TestCreatePath("scan-pruned-sql")) + " AS rocks (TYPE rocksdb)");
	Execute(connection,
	        "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value BIGINT, payload VARCHAR, flag BOOLEAN)");
	Execute(connection, "INSERT INTO rocks.main.t SELECT i, CASE WHEN i%7=0 THEN NULL ELSE i END, 'row-' || i, i%2=0 "
	                    "FROM range(5000) t(i)");
	for (bool cbo : {false, true}) {
		Execute(connection, string("SET debug_enable_cbo=") + (cbo ? "true" : "false"));
		auto rows = RunQuery(connection, "SELECT payload,id,payload FROM rocks.main.t WHERE value >= 4997 ORDER BY id");
		REQUIRE(rows->RowCount() == 2);
		REQUIRE(rows->Collection().GetValue(0, 0).GetValue<string>() == "row-4997");
		REQUIRE(rows->Collection().GetValue(1, 0).GetValue<int64_t>() == 4997);
		REQUIRE(rows->Collection().GetValue(2, 1).GetValue<string>() == "row-4999");
		rows = RunQuery(connection, "SELECT count(*) FROM rocks.main.t WHERE value >= 4997");
		REQUIRE(rows->Collection().GetValue(0, 0).GetValue<int64_t>() == 2);
		rows = RunQuery(connection, "SELECT count(*) FROM rocks.main.t WHERE value > 6000");
		REQUIRE(rows->Collection().GetValue(0, 0).GetValue<int64_t>() == 0);
		rows = RunQuery(connection, "SELECT count(*) FROM rocks.main.t WHERE value IS NULL");
		REQUIRE(rows->Collection().GetValue(0, 0).GetValue<int64_t>() == 715);
	}
	other.BeginTransaction();
	auto frozen = RunQuery(other, "SELECT payload FROM rocks.main.t WHERE value>=4997 ORDER BY id");
	REQUIRE(frozen->RowCount() == 2);
	Execute(connection, "UPDATE rocks.main.t SET value=9000, payload='updated' WHERE id=1");
	Execute(connection, "DELETE FROM rocks.main.t WHERE id=4997");
	for (bool cbo : {false, true}) {
		Execute(connection, string("SET debug_enable_cbo=") + (cbo ? "true" : "false"));
		auto rows = RunQuery(connection, "SELECT payload,id,flag FROM rocks.main.t WHERE value>=4997 ORDER BY id");
		REQUIRE(rows->RowCount() == 2);
		REQUIRE(rows->Collection().GetValue(0, 0).GetValue<string>() == "updated");
		REQUIRE(rows->Collection().GetValue(1, 0).GetValue<int64_t>() == 1);
		REQUIRE_FALSE(rows->Collection().GetValue(2, 0).GetValue<bool>());
		REQUIRE(rows->Collection().GetValue(1, 1).GetValue<int64_t>() == 4999);
		rows = RunQuery(connection, "SELECT rowid,payload FROM rocks.main.t WHERE value=9000");
		REQUIRE(rows->RowCount() == 1);
		REQUIRE(DecodeBigIntPrimaryKey(DecodeRowTarget(StringValue::Get(rows->Collection().GetValue(0, 0)))
		                                   .identity.encoded_primary_key) == 1);
		REQUIRE(rows->Collection().GetValue(1, 0).GetValue<string>() == "updated");
	}
	auto prior = RunQuery(other, "SELECT payload FROM rocks.main.t WHERE value>=4997 ORDER BY id");
	REQUIRE(prior->RowCount() == 2);
	REQUIRE(prior->Collection().GetValue(0, 0).GetValue<string>() == "row-4997");
	REQUIRE(frozen->Collection().GetValue(0, 1).GetValue<string>() == "row-4999");
	other.Commit();
	Execute(connection, "BEGIN");
	Execute(connection, "UPDATE rocks.main.t SET value=10000 WHERE value>=4997");
	auto private_rows = RunQuery(connection, "SELECT id FROM rocks.main.t WHERE value=10000 ORDER BY id");
	REQUIRE(private_rows->RowCount() == 2);
	Execute(connection, "ROLLBACK");
	auto rows = RunQuery(connection, "SELECT count(*) FROM rocks.main.t WHERE value=10000");
	REQUIRE(rows->Collection().GetValue(0, 0).GetValue<int64_t>() == 0);
}

TEST_CASE("Rocks Full compiles complete original predicates before slicing SQL batches", "[rocks_scan_predicate_sql]") {
	bool null_test = false;
	SECTION("typed AND") {
	}
	SECTION("collation does not change NULL tests") {
		null_test = true;
	}
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection, "ATTACH " +
	                        SQLString::ToString(
	                            TestCreatePath(null_test ? "full-null-predicate-batches" : "full-predicate-batches")) +
	                        " AS rocks (TYPE rocksdb)");
	Execute(connection, null_test ? "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value VARCHAR COLLATE nocase)"
	                              : "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value BIGINT)");
	Execute(connection,
	        null_test
	            ? "INSERT INTO rocks.main.t SELECT i, CASE WHEN i%2=0 THEN NULL ELSE 'MiXeD' END FROM range(1,13) t(i)"
	            : "INSERT INTO rocks.main.t SELECT i, CASE WHEN i%2=0 THEN i ELSE 0 END FROM range(1,13) t(i)");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &transaction = catalog.TransactionFor(*connection.context);
	auto &storage = transaction.Storage();
	const auto schema = *storage.CatalogName(0, "main");
	const auto table = *storage.CatalogName(schema, "t");
	auto entry = catalog.Table(transaction, catalog.Schema(transaction, schema), table);
	unique_ptr<FunctionData> bind;
	auto function = entry->GetScanFunction(*connection.context, bind);
	TableFilterSet filters;
	if (null_test) {
		auto column = make_uniq<BoundReferenceExpression>(entry->GetColumns().GetColumn(PhysicalIndex(1)).Type(), 0ULL);
		filters.PushFilter(ProjectionIndex(1), make_uniq<ExpressionFilter>(ExpressionFilter::CreateNullCheckExpression(
		                                           std::move(column), ExpressionType::OPERATOR_IS_NULL)));
	} else {
		filters.PushFilter(ProjectionIndex(1), ExpressionFilter::CreateComparisonFilter(
		                                           ExpressionType::COMPARE_GREATERTHAN, Value::BIGINT(2)));
		filters.PushFilter(ProjectionIndex(1), ExpressionFilter::CreateComparisonFilter(
		                                           ExpressionType::COMPARE_LESSTHANOREQUALTO, Value::BIGINT(10)));
	}
	TableFunctionInitInput initialize(bind.get(), vector<column_t> {0, 1}, vector<idx_t> {0}, &filters);
	auto state = function.init_global(*connection.context, initialize);
	RocksSourceLocal state_local(function.init_local, *connection.context, initialize, state.get());
	TableFunctionInput input(bind.get(), state_local.get(), state.get());
	DataChunk output;
	output.Initialize(BufferManager::GetBufferManager(*db.instance).GetBufferAllocator(), {LogicalType::BIGINT}, 3);
	function.function(*connection.context, input, output);
	REQUIRE(output.size() == 3);
	REQUIRE(output.GetValue(0, 0).GetValue<int64_t>() == (null_test ? 2 : 4));
	REQUIRE(output.GetValue(0, 1).GetValue<int64_t>() == (null_test ? 4 : 6));
	REQUIRE(output.GetValue(0, 2).GetValue<int64_t>() == (null_test ? 6 : 8));
	output.Reset();
	function.function(*connection.context, input, output);
	REQUIRE(output.size() == (null_test ? 3 : 1));
	REQUIRE(output.GetValue(0, 0).GetValue<int64_t>() == (null_test ? 8 : 10));
	if (null_test) {
		REQUIRE(output.GetValue(0, 2).GetValue<int64_t>() == 12);
	}
	output.Reset();
	function.function(*connection.context, input, output);
	REQUIRE(output.size() == 0);
	state_local.reset();
	state.reset();
	bind.reset();
	transaction.Statement(*connection.context)->StatementEnd(*connection.context, nullptr);
	connection.Rollback();
}

namespace {
InsertionOrderPreservingMap<string> RocksProfile(Connection &connection) {
	InsertionOrderPreservingMap<string> result;
	for (const auto &node : QueryProfiler::Get(*connection.context).GetTreeMap()) {
		const auto &info = node.second.get().GetOperatorMetrics().GetExtraInfo();
		if (info.find("rocks_scan.read_mode") != info.end()) {
			REQUIRE(result.empty());
			result = info;
		}
	}
	return result;
}
uint64_t RocksCounter(const InsertionOrderPreservingMap<string> &info, const string &name) {
	const auto value = info.find(name);
	INFO(name);
	REQUIRE(value != info.end());
	return std::stoull(value->second);
}
} // namespace
TEST_CASE("Rocks range pruning preserves native evaluation and snapshot visibility", "[rocks_range_pruning]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection writer(db), reader(db);
	Execute(writer,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(writer,
	        "ATTACH " + SQLString::ToString(TestCreatePath("rocks-range-pruning")) + " AS rocks (TYPE rocksdb)");
	Execute(writer, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, v BIGINT)");
	Execute(writer, "INSERT INTO rocks.main.t SELECT i, CASE WHEN i=4096 THEN NULL ELSE i END FROM range(6144) t(i)");
	Execute(writer, "SET enable_profiling='no_output'");
	for (const auto &predicate : vector<string> {"id>=2048 AND id<2080", "id>2047 AND id<=2079",
	                                             "id BETWEEN 2048 AND 2079", "id>2047 AND id<2080"}) {
		for (const auto &operation : vector<string> {"DELETE FROM rocks.main.t", "UPDATE rocks.main.t SET v=-1"}) {
			CAPTURE(predicate, operation);
			writer.BeginTransaction();
			auto result = RunQuery(writer, operation + " WHERE " + predicate);
			REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 32);
			const auto info = RocksProfile(writer);
			REQUIRE(RocksCounter(info, "rocks_scan.total.rows_pruned") >= 2048);
			REQUIRE(RocksCounter(info, "rocks_scan.total.predicate_evaluations") == 0);
			REQUIRE(RocksCounter(info, "rocks_scan.native.filter_input_rows") > 32);
			REQUIRE(RocksCounter(info, "rocks_scan.native.selected_rows") == 32);
			writer.Rollback();
		}
	}
	auto check = [](Connection &connection, const vector<int64_t> &expected) {
		auto rows = RunQuery(connection, "SELECT id FROM rocks.main.t WHERE v BETWEEN 4095 AND 4097 ORDER BY id");
		REQUIRE(rows->RowCount() == expected.size());
		for (idx_t i = 0; i < expected.size(); ++i) {
			REQUIRE(rows->Collection().GetValue(0, i).GetValue<int64_t>() == expected[i]);
		}
	};
	reader.BeginTransaction();
	check(reader, {4095, 4097});
	Execute(writer, "UPDATE rocks.main.t SET v=4096 WHERE id=1");
	Execute(writer, "DELETE FROM rocks.main.t WHERE id=4097");
	check(writer, {1, 4095});
	check(reader, {4095, 4097});
	reader.Commit();
}

TEST_CASE("Rocks SQL profiling reports original cumulative source work after EOF", "[rocks_scan_profile_sql]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection,
	        "ATTACH " + SQLString::ToString(TestCreatePath("rocks-scan-profile")) + " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value BIGINT)");
	Execute(connection, "INSERT INTO rocks.main.t SELECT i,i*10 FROM range(6000) t(i)");
	Execute(connection, "SET enable_profiling='no_output'");
	for (const bool cbo : {false, true}) {
		Execute(connection, string("SET debug_enable_cbo=") + (cbo ? "true" : "false"));
		for (idx_t run = 0; run < 2; ++run) {
			auto rows = RunQuery(connection, "SELECT id,value FROM rocks.main.t ORDER BY id");
			REQUIRE(rows->RowCount() == 6000);
			REQUIRE(rows->Collection().GetValue(1, 5999).GetValue<int64_t>() == 59990);
			const auto info = RocksProfile(connection);
			REQUIRE_FALSE(info.empty());
			REQUIRE(info.at("rocks_scan.read_mode") == "full");
			REQUIRE(RocksCounter(info, "rocks_scan.native.filter_ns") == 0);
			REQUIRE(RocksCounter(info, "rocks_scan.total.filter_project_ns") == 0);
			REQUIRE(RocksCounter(info, "rocks_scan.native.full_prepare_ns") > 0);
			REQUIRE(RocksCounter(info, "rocks_scan.native.full_publish_ns") > 0);
			REQUIRE(RocksCounter(info, "rocks_scan.total.candidate_rows") == 6000);
			REQUIRE(RocksCounter(info, "rocks_scan.total.returned_rows") == 6000);
			REQUIRE(RocksCounter(info, "rocks_scan.total.base_rows_decoded") == 12000);
			REQUIRE(RocksCounter(info, "rocks_scan.total.base_chunks_reused") > 0);
			REQUIRE(RocksCounter(info, "rocks_scan.total.base_cells_reused") == 12000);
			REQUIRE(RocksCounter(info, "rocks_scan.total.base_cells_scattered") == 0);
			uint64_t phase_total = 0;
			for (auto phase : {"rocks_scan.total.read_prepare_ns", "rocks_scan.total.read_base_ns",
			                   "rocks_scan.total.read_delta_ns", "rocks_scan.total.read_visibility_ns",
			                   "rocks_scan.total.read_output_ns", "rocks_scan.total.read_cleanup_ns"}) {
				phase_total += RocksCounter(info, phase);
			}
			REQUIRE(phase_total > 0);
			REQUIRE(phase_total <= RocksCounter(info, "rocks_scan.total.read_data_ns"));
			REQUIRE(RocksCounter(info, "rocks_scan.total.output_cells_copied") == 0);
			REQUIRE(RocksCounter(info, "rocks_scan.total.read_manifest_fetch_ns") +
			            RocksCounter(info, "rocks_scan.total.read_coverage_ns") <=
			        RocksCounter(info, "rocks_scan.total.read_manifest_ns"));
			REQUIRE(RocksCounter(info, "rocks_scan.total.base_manifest_entries_copied") > 0);
			REQUIRE(RocksCounter(info, "rocks_scan.total.base_coverage_pages_examined") > 0);
			REQUIRE(RocksCounter(info, "rocks_scan.total.base_coverage_entries_examined") > 0);
			REQUIRE(RocksCounter(info, "rocks_scan.total.read_manifest_ns") <=
			        RocksCounter(info, "rocks_scan.total.read_prepare_ns"));
			REQUIRE(RocksCounter(info, "rocks_scan.total.read_base_bind_ns") +
			            RocksCounter(info, "rocks_scan.total.read_base_fetch_ns") <=
			        RocksCounter(info, "rocks_scan.total.read_base_ns"));
			const auto directory_validations = RocksCounter(info, "rocks_scan.total.base_directory_validations");
			REQUIRE(directory_validations > 0);
			REQUIRE(RocksCounter(info, "rocks_scan.total.base_directory_entries_examined") >= directory_validations);
			REQUIRE(RocksCounter(info, "rocks_scan.total.base_directory_validation_ns") > 0);
			for (auto phase : {"rocks_scan.total.read_data_ns", "rocks_scan.total.base_decode_ns",
			                   "rocks_scan.total.base_copy_ns", "rocks_scan.total.base_scatter_ns"}) {
				REQUIRE(RocksCounter(info, phase) > 0);
			}
			REQUIRE(RocksCounter(info, "rocks_scan.native.output_rows") == 6000);
			REQUIRE(RocksCounter(info, "rocks_scan.native.scan_rows_copied") == 0);
			REQUIRE(info.find("rocks_scan.early.base_gets") == info.end());
			const auto repeated = RocksProfile(connection);
			REQUIRE(repeated.at("rocks_scan.total.returned_rows") == "6000");
		}

		auto selected = RunQuery(connection, "SELECT id,value FROM rocks.main.t WHERE value>=59980 ORDER BY id");
		REQUIRE(selected->RowCount() == 2);
		const auto selective = RocksProfile(connection);
		REQUIRE(RocksCounter(selective, "rocks_scan.total.returned_rows") == 2);
		REQUIRE(RocksCounter(selective, "rocks_scan.total.rows_pruned") == 4096);
		REQUIRE(RocksCounter(selective, "rocks_scan.total.filter_project_ns") > 0);
		REQUIRE(RocksCounter(selective, "rocks_scan.total.predicate_utf8_ns") == 0);
		REQUIRE(RocksCounter(selective, "rocks_scan.native.output_rows") == 2);
		auto limited = RunQuery(connection, "SELECT id FROM rocks.main.t LIMIT 1");
		REQUIRE(limited->RowCount() == 1);
		const auto partial = RocksProfile(connection);
		const auto delivered = RocksCounter(partial, "rocks_scan.total.returned_rows");
		REQUIRE(delivered > 0);
		REQUIRE(delivered < 6000);
		REQUIRE(RocksCounter(partial, "rocks_scan.native.output_rows") == delivered);
	}
	Execute(connection, "UPDATE rocks.main.t SET value=value+7 WHERE id=1");
	auto changed = RunQuery(connection, "SELECT sum(value) FROM rocks.main.t");
	REQUIRE(changed->Collection().GetValue(0, 0).GetValue<int64_t>() == 179970007);
	const auto delta = RocksProfile(connection);
	REQUIRE(RocksCounter(delta, "rocks_scan.total.delta_rows_decoded") > 0);
	for (auto phase : {"delta_get_ns", "delta_record_decode_ns", "delta_positions_ns", "delta_value_decode_ns",
	                   "delta_scatter_ns"}) {
		REQUIRE(RocksCounter(delta, string("rocks_scan.total.") + phase) > 0);
	}
	REQUIRE(RocksCounter(delta, "rocks_scan.total.delta_positions_ns") +
	            RocksCounter(delta, "rocks_scan.total.delta_value_decode_ns") +
	            RocksCounter(delta, "rocks_scan.total.delta_scatter_ns") <=
	        RocksCounter(delta, "rocks_scan.total.read_delta_ns"));
}

TEST_CASE("Original SQL source metrics preserve EOF failure and disabled observations", "[rocks_scan_profile_source]") {
	uint32_t mode = 0;
	SECTION("disabled metrics") {
	}
	SECTION("profiled EOF") {
		mode = 1;
	}
	SECTION("Native residual filtering") {
		mode = 2;
	}
	SECTION("measured empty pruning") {
		mode = 3;
	}
	SECTION("failed source retains work and cannot resume") {
		mode = 4;
	}
	SECTION("independent sources sum once") {
		mode = 5;
	}
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection, "ATTACH " +
	                        SQLString::ToString(TestCreatePath("rocks-profile-source-" + std::to_string(mode))) +
	                        " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value BIGINT)");
	Execute(connection, "INSERT INTO rocks.main.t VALUES (1,10),(2,20),(3,30),(4,NULL)");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &transaction = catalog.TransactionFor(*connection.context);
	auto &storage = transaction.Storage();
	const auto schema = *storage.CatalogName(0, "main");
	const auto table = *storage.CatalogName(schema, "t");
	auto entry = catalog.Table(transaction, catalog.Schema(transaction, schema), table);
	WarmGroupSynopses(*catalog.Domain(), table, 1, 1);
	ClientConfig::GetConfig(*connection.context).enable_profiler = mode != 0;
	unique_ptr<FunctionData> bind;
	auto function = entry->GetScanFunction(*connection.context, bind);
	REQUIRE(function.get_metrics);
	TableFilterSet filters;
	filters.PushFilter(ProjectionIndex(1),
	                   ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_GREATERTHANOREQUALTO,
	                                                            Value::BIGINT(mode == 3 ? 100 : 20)));
	if (mode == 2) {
		filters.PushFilter(ProjectionIndex(1), ExpressionFilter::CreateComparisonFilter(
		                                           ExpressionType::COMPARE_NOTEQUAL, Value::BIGINT(-1)));
	}
	TableFunctionInitInput initialize(bind.get(), vector<column_t> {0, 1}, vector<idx_t> {}, &filters);
	auto state = function.init_global(*connection.context, initialize);
	RocksSourceLocal state_local(function.init_local, *connection.context, initialize, state.get());
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	DataChunk output;
	output.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::BIGINT});
	const auto baseline = manager.GetUsedMemory();
	OperatorMetrics observed;
	TableFunctionInput input(bind.get(), state_local.get(), state.get());
	TableFunctionGetMetricsInput measure(*connection.context, bind.get(), state_local.get(), state.get(), observed);
	function.function(*connection.context, input, output);
	REQUIRE(output.size() == (mode == 3 ? 0 : 2));
	if (output.size()) {
		REQUIRE(output.GetValue(0, 0).GetValue<int64_t>() == 2);
	}
	DataChunk retained;
	if (mode == 1) {
		retained.InitializeEmpty(output.GetTypes());
		retained.Reference(output);
	}
	function.get_metrics(measure);
	if (mode == 4) {
		connection.Interrupt();
		REQUIRE_THROWS_MATCHES(function.function(*connection.context, input, output), std::exception,
		                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("Interrupted")));
		connection.context->ClearInterrupt();
		REQUIRE_THROWS_MATCHES(function.function(*connection.context, input, output), std::exception,
		                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("cannot resume")));
		function.get_metrics(measure);
		REQUIRE(RocksCounter(observed.GetExtraInfo(), "rocks_scan.total.returned_rows") == 2);
	} else {
		if (output.size()) {
			function.function(*connection.context, input, output);
			REQUIRE(output.size() == 0);
		}
		function.get_metrics(measure);
		if (mode == 1) {
			REQUIRE(retained.GetValue(1, 0).GetValue<int64_t>() == 20);
			retained.Destroy();
		}
		REQUIRE(manager.GetUsedMemory() == baseline);
	}
	function.get_metrics(measure);
	if (mode == 0) {
		REQUIRE(observed.GetExtraInfo().find("rocks_scan.total.returned_rows") == observed.GetExtraInfo().end());
		REQUIRE(observed.GetExtraInfo().find("rocks_scan.native.filter_ns") == observed.GetExtraInfo().end());
	} else {
		REQUIRE(RocksCounter(observed.GetExtraInfo(), "rocks_scan.total.returned_rows") == (mode == 2   ? 4
		                                                                                    : mode == 3 ? 0
		                                                                                                : 2));
		REQUIRE(RocksCounter(observed.GetExtraInfo(), "rocks_scan.native.output_rows") == (mode == 3 ? 0 : 2));
		REQUIRE(RocksCounter(observed.GetExtraInfo(), "rocks_scan.native.filter_input_rows") == (mode == 2   ? 4
		                                                                                         : mode == 3 ? 0
		                                                                                                     : 2));
		REQUIRE(RocksCounter(observed.GetExtraInfo(), "rocks_scan.native.scan_rows_copied") == 0);
		if (mode == 3) {
			REQUIRE(RocksCounter(observed.GetExtraInfo(), "rocks_scan.total.base_gets") == 0);
			REQUIRE(RocksCounter(observed.GetExtraInfo(), "rocks_scan.native.filter_ns") == 0);
			REQUIRE(RocksCounter(observed.GetExtraInfo(), "rocks_scan.native.full_publish_ns") == 0);
		}
	}
	if (mode == 5) {
		auto second = function.init_global(*connection.context, initialize);
		RocksSourceLocal second_local(function.init_local, *connection.context, initialize, second.get());
		TableFunctionInput second_input(bind.get(), second_local.get(), second.get());
		do {
			function.function(*connection.context, second_input, output);
		} while (output.size());
		TableFunctionGetMetricsInput second_measure(*connection.context, bind.get(), second_local.get(), second.get(),
		                                            observed);
		function.get_metrics(second_measure);
		function.get_metrics(second_measure);
		function.get_metrics(measure);
		REQUIRE(RocksCounter(observed.GetExtraInfo(), "rocks_scan.total.returned_rows") == 4);
		REQUIRE(RocksCounter(observed.GetExtraInfo(), "rocks_scan.native.output_rows") == 4);
	}
	state_local.reset();
	state.reset();
	bind.reset();
	output.Destroy();
	ClientConfig::GetConfig(*connection.context).enable_profiler = false;
	transaction.Statement(*connection.context)->StatementEnd(*connection.context, nullptr);
	connection.Rollback();
}

namespace {
class RocksSqlPolicyEnvironment {
public:
	RocksSqlPolicyEnvironment() {
		const auto value = std::getenv("YIHUDB_ROCKS_SQL_PRUNING");
		if (value) {
			previous = value;
		}
	}
	~RocksSqlPolicyEnvironment() {
		if (Write(previous) != 0) {
			std::fprintf(stderr, "Failed to restore YIHUDB_ROCKS_SQL_PRUNING\n");
		}
	}
	void Set(std::optional<string> value) {
		REQUIRE(Write(value) == 0);
	}

private:
	static int32_t Write(const std::optional<string> &value) {
#ifdef DUCKDB_WINDOWS
		return _putenv_s("YIHUDB_ROCKS_SQL_PRUNING", value ? value->c_str() : "");
#else
		return value ? setenv("YIHUDB_ROCKS_SQL_PRUNING", value->c_str(), 1) : unsetenv("YIHUDB_ROCKS_SQL_PRUNING");
#endif
	}
	std::optional<string> previous;
};
} // namespace
TEST_CASE("Native filters encode only surviving row targets and preserve rowid predicates",
          "[rocks_scan_target_materialization]") {
	RocksSqlPolicyEnvironment policy;
	policy.Set("0");
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection, "ATTACH " + SQLString::ToString(TestCreatePath("rocks-target-materialization")) +
	                        " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value BIGINT)");
	Execute(connection, "INSERT INTO rocks.main.t SELECT i,CASE WHEN i%19=0 THEN NULL ELSE i*10 END "
	                    "FROM range(6000) t(i)");
	Execute(connection, "SET enable_profiling='no_output'");
	for (bool cbo : {false, true}) {
		Execute(connection, cbo ? "SET debug_enable_cbo=true" : "SET debug_enable_cbo=false");
		auto selected = RunQuery(connection, "SELECT rowid,id,value FROM rocks.main.t WHERE id%1000=7 ORDER BY id");
		REQUIRE(selected->RowCount() == 6);
		auto info = RocksProfile(connection);
		REQUIRE(RocksCounter(info, "rocks_scan.native.row_targets_encoded") == 6);
		REQUIRE(RocksCounter(info, "rocks_scan.total.target_keys_encoded") == 0);
		REQUIRE(RocksCounter(info, "rocks_scan.total.targets_constructed") == 0);
		for (idx_t row = 0; row < selected->RowCount(); ++row) {
			const auto id = int64_t(row * 1000 + 7);
			const auto target = DecodeRowTarget(StringValue::Get(selected->Collection().GetValue(0, row)));
			REQUIRE(selected->Collection().GetValue(1, row).GetValue<int64_t>() == id);
			REQUIRE(target.identity.encoded_primary_key == EncodePrimaryKey(id));
			REQUIRE(target.location.ordinal == uint64_t(id));
		}
		auto retained = std::move(selected);
		auto dependent = RunQuery(connection, "SELECT rowid,id FROM rocks.main.t WHERE octet_length(rowid)>0 "
		                                      "AND id%1000=7 ORDER BY id");
		REQUIRE(dependent->RowCount() == 6);
		info = RocksProfile(connection);
		REQUIRE(RocksCounter(info, "rocks_scan.total.targets_constructed") == 0);
		for (idx_t row = 0; row < dependent->RowCount(); ++row) {
			REQUIRE(Value::NotDistinctFrom(dependent->Collection().GetValue(0, row),
			                               retained->Collection().GetValue(0, row)));
		}
		auto empty = RunQuery(connection, "SELECT rowid FROM rocks.main.t WHERE id%1000=999 AND value IS NULL");
		REQUIRE(empty->RowCount() == 0);
		info = RocksProfile(connection);
		REQUIRE(RocksCounter(info, "rocks_scan.native.row_targets_encoded") == 0);
		auto mixed = RunQuery(connection, "SELECT rowid,id FROM rocks.main.t WHERE id%4096<2049 ORDER BY id");
		REQUIRE(mixed->RowCount() == 3953);
		info = RocksProfile(connection);
		REQUIRE(RocksCounter(info, "rocks_scan.native.row_targets_encoded") == mixed->RowCount());
		REQUIRE(RocksCounter(info, "rocks_scan.native.filter_input_rows") == 6000);
		for (idx_t row = 0; row < mixed->RowCount(); ++row) {
			const auto id = row < 2049 ? row : row + 2047;
			const auto target = DecodeRowTarget(StringValue::Get(mixed->Collection().GetValue(0, row)));
			REQUIRE(mixed->Collection().GetValue(1, row).GetValue<int64_t>() == int64_t(id));
			REQUIRE(target.identity.encoded_primary_key == EncodePrimaryKey(int64_t(id)));
			REQUIRE(target.location.ordinal == id);
		}
		auto all = RunQuery(connection, "SELECT rowid FROM rocks.main.t");
		REQUIRE(all->RowCount() == 6000);
		info = RocksProfile(connection);
		REQUIRE(RocksCounter(info, "rocks_scan.native.row_targets_encoded") == 6000);
		REQUIRE(RocksCounter(info, "rocks_scan.total.targets_constructed") == 0);
		REQUIRE(RocksCounter(info, "rocks_scan.total.target_keys_encoded") == 0);
		auto hidden =
		    RunQuery(connection, "SELECT rowid,value FROM rocks.main.t WHERE value>=70 AND value<100 ORDER BY value");
		REQUIRE(hidden->RowCount() == 3);
		for (idx_t row = 0; row < hidden->RowCount(); ++row) {
			const auto target = DecodeRowTarget(StringValue::Get(hidden->Collection().GetValue(0, row)));
			REQUIRE(target.identity.encoded_primary_key == EncodePrimaryKey(int64_t(7 + row)));
			REQUIRE(target.location.ordinal == 7 + row);
			REQUIRE(hidden->Collection().GetValue(1, row).GetValue<int64_t>() == int64_t(70 + row * 10));
		}
		info = RocksProfile(connection);
		REQUIRE(RocksCounter(info, "rocks_scan.total.output_cells_copied") == 0);
		REQUIRE(DecodeRowTarget(StringValue::Get(retained->Collection().GetValue(0, 0))).location.ordinal == 7);
	}
}

TEST_CASE("CBO residual filters reach a scan-filter fixed point", "[cbo][cbo_scan_filter_fixedpoint]") {
	const bool full_search = GENERATE(false, true);
	CAPTURE(full_search);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE bounded_native(id BIGINT PRIMARY KEY,n DOUBLE,b BOOLEAN,s VARCHAR); "
	                          "INSERT INTO bounded_native VALUES (1,-1,false,'a'),(2,-0.0,true,'b'),"
	                          "(3,0.0,NULL,''),(4,1,true,'z'),(5,'-Infinity'::DOUBLE,false,'a'||chr(0)),"
	                          "(6,'Infinity'::DOUBLE,true,'z'||chr(0)),(7,'NaN'::DOUBLE,false,NULL),(8,NULL,NULL,'m'); "
	                          "SET max_execution_time=5000"));
	for (const auto &condition :
	     {"n NOT BETWEEN -1::DOUBLE AND 1::DOUBLE", "n < -1::DOUBLE OR n > 1::DOUBLE", "n IN (-1::DOUBLE,1::DOUBLE)"}) {
		const auto sql = "SELECT * FROM bounded_native WHERE " + string(condition) + " ORDER BY id";
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
		auto expected = con.Query(sql);
		REQUIRE_NO_FAIL(*expected);
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		binder = planner.binder;
		auto logical = std::move(planner.plan);
		CostBasedOptimizerOptions options;
		options.optional_work_limit = 5000;
		if (full_search) {
			options.stages = vector<SearchStage> {{SearchStageId(0), vector<RuleId> {}}, {SearchStageId(1)}};
		}
		CostBasedOptimizer optimizer(*binder, *con.context, options);
		auto selected = optimizer.OptimizeLogicalForInspection(std::move(logical));
		REQUIRE(selected);
		const auto &info = optimizer.GetInfo();
		REQUIRE(info.optional_work < options.optional_work_limit);
		REQUIRE_FALSE(info.stages.empty());
		REQUIRE(info.stages.back().outcome == SearchOutcome::COMPLETED);
		REQUIRE(info.stages.back().had_plan);
		if (full_search) {
			REQUIRE(info.outcome == SearchOutcome::COMPLETED);
		} else {
			// The exploratory stages exhaust their local quota before the final pricing stage.
			REQUIRE(info.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN);
			REQUIRE(std::any_of(info.stages.begin(), info.stages.end(), [](const CostBasedOptimizerStageInfo &stage) {
				return stage.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN;
			}));
		}
		con.Rollback();
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
		auto actual = con.Query(sql);
		REQUIRE_NO_FAIL(*actual);
		string error;
		REQUIRE(ColumnDataCollection::ResultEquals(actual->Collection(), expected->Collection(), error, true));
	}
}

TEST_CASE("Repeated pruning hints preserve mandatory siblings and disjunction boundaries",
          "[scan_optional_hint_idempotence]") {
	auto hint = [](int64_t bound) {
		auto comparison =
		    ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_GREATERTHAN, Value::BIGINT(bound));
		return make_uniq<ExpressionFilter>(
		    CreateOptionalFilterExpression(std::move(comparison->expr), LogicalType::BIGINT));
	};
	TableFilterSet filters;
	filters.PushFilter(ProjectionIndex(0), hint(7));
	auto original = filters.Copy();
	filters.PushFilter(ProjectionIndex(0), hint(7));
	REQUIRE(filters.Equals(*original));
	filters.PushFilter(ProjectionIndex(0),
	                   ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_LESSTHAN, Value::BIGINT(20)));
	auto guarded = filters.Copy();
	filters.PushFilter(ProjectionIndex(0), hint(7));
	REQUIRE(filters.Equals(*guarded));
	filters.PushFilter(ProjectionIndex(0), hint(8));
	REQUIRE_FALSE(filters.Equals(*guarded));
	TableFilterSet disjunction;
	auto either = make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_OR, std::move(hint(7)->expr),
	                                                    std::move(hint(8)->expr));
	disjunction.PushFilter(ProjectionIndex(0), make_uniq<ExpressionFilter>(std::move(either)));
	auto before = disjunction.Copy();
	disjunction.PushFilter(ProjectionIndex(0), hint(7));
	REQUIRE_FALSE(disjunction.Equals(*before));
}

TEST_CASE("Original storage filtering policy is captured in Native binding copies and equality",
          "[rocks_scan_policy_identity]") {
	RocksSqlPolicyEnvironment policy;
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection,
	        "ATTACH " + SQLString::ToString(TestCreatePath("rocks-policy-identity")) + " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value BIGINT)");
	Execute(connection, "INSERT INTO rocks.main.t VALUES (1,10),(2,20),(3,30),(4,NULL)");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &transaction = catalog.TransactionFor(*connection.context);
	auto &storage = transaction.Storage();
	const auto schema = *storage.CatalogName(0, "main");
	const auto table = *storage.CatalogName(schema, "t");
	auto entry = catalog.Table(transaction, catalog.Schema(transaction, schema), table);
	policy.Set("0");
	unique_ptr<FunctionData> disabled;
	auto disabled_function = entry->GetScanFunction(*connection.context, disabled);
	auto frozen = disabled->Copy();
	policy.Set("1");
	unique_ptr<FunctionData> enabled;
	auto enabled_function = entry->GetScanFunction(*connection.context, enabled);
	REQUIRE(frozen->Equals(*disabled));
	REQUIRE_FALSE(disabled->Equals(*enabled));
	REQUIRE_FALSE(enabled->Copy()->Equals(*frozen));
	policy.Set(std::nullopt);
	unique_ptr<FunctionData> defaults;
	entry->GetScanFunction(*connection.context, defaults);
	REQUIRE(defaults->Equals(*enabled));
	policy.Set("false");
	unique_ptr<FunctionData> nonzero;
	entry->GetScanFunction(*connection.context, nonzero);
	REQUIRE(nonzero->Equals(*defaults));
	ClientConfig::GetConfig(*connection.context).enable_profiler = true;
	TableFilterSet filters;
	filters.PushFilter(ProjectionIndex(1), ExpressionFilter::CreateComparisonFilter(
	                                           ExpressionType::COMPARE_GREATERTHANOREQUALTO, Value::BIGINT(20)));
	for (const bool bound_on : {false, true}) {
		policy.Set(bound_on ? "0" : "1");
		auto binding = bound_on ? enabled->Copy() : frozen->Copy();
		auto &function = bound_on ? enabled_function : disabled_function;
		TableFunctionInitInput initialize(binding.get(), vector<column_t> {0, 1}, vector<idx_t> {}, &filters);
		auto state = function.init_global(*connection.context, initialize);
		RocksSourceLocal state_local(function.init_local, *connection.context, initialize, state.get());
		TableFunctionInput input(binding.get(), state_local.get(), state.get());
		DataChunk output;
		output.Initialize(BufferManager::GetBufferManager(*db.instance).GetBufferAllocator(),
		                  {LogicalType::BIGINT, LogicalType::BIGINT});
		idx_t count = 0;
		do {
			function.function(*connection.context, input, output);
			count += output.size();
		} while (output.size());
		REQUIRE(count == 2);
		OperatorMetrics observed;
		TableFunctionGetMetricsInput measure(*connection.context, binding.get(), state_local.get(), state.get(),
		                                     observed);
		function.get_metrics(measure);
		REQUIRE(RocksCounter(observed.GetExtraInfo(), "rocks_scan.total.returned_rows") == (bound_on ? 2 : 4));
		REQUIRE((RocksCounter(observed.GetExtraInfo(), "rocks_scan.total.predicate_rows") > 0) == bound_on);
		REQUIRE(RocksCounter(observed.GetExtraInfo(), "rocks_scan.native.output_rows") == 2);
		state_local.reset();
		state.reset();
		output.Destroy();
		transaction.Statement(*connection.context)->StatementEnd(*connection.context, nullptr);
	}
	ClientConfig::GetConfig(*connection.context).enable_profiler = false;

	connection.Rollback();
}
TEST_CASE("Native rebind captures original storage filtering policy for each new prepared execution",
          "[rocks_scan_policy_sql]") {
	RocksSqlPolicyEnvironment policy;
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection,
	        "ATTACH " + SQLString::ToString(TestCreatePath("rocks-policy-prepared")) + " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value BIGINT)");
	Execute(connection, "INSERT INTO rocks.main.t SELECT i,i*10 FROM range(6000) t(i)");
	Execute(connection, "SET enable_profiling='no_output'");
	for (const bool cbo : {false, true}) {
		Execute(connection, string("SET debug_enable_cbo=") + (cbo ? "true" : "false"));
		const string suffix = cbo ? "_cbo" : "_plain";
		policy.Set("0");
		Execute(connection,
		        "PREPARE disabled" + suffix + " AS SELECT id,value FROM rocks.main.t WHERE value>=59980 ORDER BY id");
		policy.Set("1");
		Execute(connection,
		        "PREPARE enabled" + suffix + " AS SELECT id,value FROM rocks.main.t WHERE value>=59980 ORDER BY id");
		for (const bool environment_on : {false, true}) {
			INFO(cbo);
			INFO(environment_on);
			const auto &prepared =
			    ClientData::Get(*connection.context).prepared_statements.at(Identifier("disabled" + suffix));
			REQUIRE(prepared->properties.always_require_rebind);
			REQUIRE_FALSE(prepared->physical_plan);
			policy.Set(environment_on ? "1" : "0");
			auto disabled = RunQuery(connection, "EXECUTE disabled" + suffix);
			REQUIRE(disabled->RowCount() == 2);
			REQUIRE(disabled->Collection().GetValue(0, 0).GetValue<int64_t>() == 5998);
			const auto off = RocksProfile(connection);
			REQUIRE(RocksCounter(off, "rocks_scan.total.predicate_rows") == (environment_on ? 1904 : 0));
			REQUIRE(RocksCounter(off, "rocks_scan.total.returned_rows") == (environment_on ? 2 : 6000));
			REQUIRE((RocksCounter(off, "rocks_scan.total.synopsis_gets") > 0) == environment_on);
			REQUIRE(RocksCounter(off, "rocks_scan.native.output_rows") == 2);
			auto enabled = RunQuery(connection, "EXECUTE enabled" + suffix);
			REQUIRE(enabled->RowCount() == 2);
			REQUIRE(enabled->Collection().GetValue(0, 1).GetValue<int64_t>() == 5999);
			const auto on = RocksProfile(connection);
			REQUIRE(RocksCounter(on, "rocks_scan.total.returned_rows") == (environment_on ? 2 : 6000));
			REQUIRE(RocksCounter(on, "rocks_scan.total.rows_pruned") == (environment_on ? 4096 : 0));
			REQUIRE((RocksCounter(on, "rocks_scan.total.synopsis_gets") > 0) == environment_on);
			REQUIRE(RocksCounter(on, "rocks_scan.total.cursor_open_ns") > 0);
			REQUIRE(RocksCounter(on, "rocks_scan.total.synopsis_pinned_gets") ==
			        RocksCounter(on, "rocks_scan.total.synopsis_gets"));
			REQUIRE(RocksCounter(on, "rocks_scan.total.synopsis_iterator_attempts") == 0);
			REQUIRE(RocksCounter(on, "rocks_scan.total.synopsis_private_hits") == 0);
			if (!environment_on) {
				REQUIRE(RocksCounter(on, "rocks_scan.total.synopsis_fetch_ns") == 0);
				REQUIRE(RocksCounter(on, "rocks_scan.total.synopsis_decode_ns") == 0);
			}
			REQUIRE(RocksCounter(on, "rocks_scan.native.output_rows") == 2);
		}
	}
}

TEST_CASE("Analyzed Rocks scans follow filters retained after statistics propagation",
          "[rocks_scan_analyzed_filters]") {
	RocksSqlPolicyEnvironment policy;
	policy.Set("1");
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection,
	        "ATTACH " + SQLString::ToString(TestCreatePath("rocks-analyzed-filters")) + " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, spread BIGINT, v BIGINT)");
	Execute(connection, "INSERT INTO rocks.main.t VALUES (1,0,10),(2,1,NULL),(3,2,20),(4,3,30)");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &storage = catalog.TransactionFor(*connection.context).Storage();
	const auto table = *storage.CatalogName(*storage.CatalogName(0, "main"), "t");
	connection.Rollback();
	catalog.Domain()->Analyze(table, 1);
	for (bool cbo : {false, true}) {
		Execute(connection, cbo ? "SET debug_enable_cbo=true" : "SET debug_enable_cbo=false");
		auto groups =
		    RunQuery(connection, "SELECT id%2,count(*) FROM rocks.main.t WHERE spread>=0 GROUP BY 1 ORDER BY 1");
		REQUIRE(groups->Collection().Count() == 2);
		for (idx_t row = 0; row < 2; ++row) {
			REQUIRE(groups->Collection().GetValue(1, row).GetValue<int64_t>() == 2);
		}
		auto partial = RunQuery(connection, "SELECT id FROM rocks.main.t WHERE spread>=0 AND v>=20 ORDER BY id");
		REQUIRE(partial->Collection().Count() == 2);
		REQUIRE(partial->Collection().GetValue(0, 0).GetValue<int64_t>() == 3);
		REQUIRE(partial->Collection().GetValue(0, 1).GetValue<int64_t>() == 4);
		auto nullable = RunQuery(connection, "SELECT count(*) FROM rocks.main.t WHERE v>=10");
		REQUIRE(nullable->Collection().GetValue(0, 0).GetValue<int64_t>() == 3);
	}
}

TEST_CASE("Original compiled scan predicate identity survives runtime hints and explicit absence",
          "[rocks_scan_compiled_predicates]") {
	RocksSqlPolicyEnvironment policy;
	policy.Set("1");
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection,
	        "ATTACH " + SQLString::ToString(TestCreatePath("rocks-compiled-predicates")) + " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value BIGINT, weight DOUBLE, label VARCHAR)");
	Execute(connection, "INSERT INTO rocks.main.t SELECT i,i*10,i::DOUBLE,'v'||i FROM range(6000) t(i)");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &transaction = catalog.TransactionFor(*connection.context);
	auto &storage = transaction.Storage();
	const auto schema = *storage.CatalogName(0, "main");
	const auto table = *storage.CatalogName(schema, "t");
	auto entry = catalog.Table(transaction, catalog.Schema(transaction, schema), table);
	unique_ptr<FunctionData> automatic;
	auto function = entry->GetScanFunction(*connection.context, automatic);
	REQUIRE(function.pushdown_complex_filter);
	auto compile = [&](ExpressionType operation, Value value, idx_t column = 0) {
		LogicalGet get(TableIndex(42), BoundTableFunction(function), automatic->Copy(),
		               {LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::DOUBLE, LogicalType::VARCHAR},
		               {Identifier("id"), Identifier("value"), Identifier("weight"), Identifier("label")});
		get.SetColumnIds({ColumnIndex(1), ColumnIndex(0), ColumnIndex(2), ColumnIndex(3)});
		vector<unique_ptr<Expression>> filters;
		filters.push_back(BoundComparisonExpression::Create(
		    operation,
		    make_uniq<BoundColumnRefExpression>(value.type(), ColumnBinding(TableIndex(42), ProjectionIndex(column))),
		    make_uniq<BoundConstantExpression>(std::move(value))));
		auto original = get.bind_data;
		function.pushdown_complex_filter(*connection.context, get, get.bind_data.get(), filters);
		REQUIRE(filters.size() == 1);
		auto captured = get.bind_data;
		function.pushdown_complex_filter(*connection.context, get, get.bind_data.get(), filters);
		REQUIRE(get.bind_data.shares_with(captured));
		get.bind_data = original;
		function.pushdown_complex_filter(*connection.context, get, get.bind_data.get(), filters);
		REQUIRE(get.bind_data.shares_with(captured));
		return captured;
	};
	auto selected = compile(ExpressionType::COMPARE_GREATERTHANOREQUALTO, Value::BIGINT(59980));
	auto changed = compile(ExpressionType::COMPARE_GREATERTHANOREQUALTO, Value::BIGINT(59990));
	auto absent = compile(ExpressionType::COMPARE_NOTEQUAL, Value::BIGINT(0));
	REQUIRE(compile(ExpressionType::COMPARE_GREATERTHANOREQUALTO, Value::BIGINT(59990)).shares_with(changed));
	REQUIRE(compile(ExpressionType::COMPARE_NOTEQUAL, Value::BIGINT(0)).shares_with(absent));
	REQUIRE_FALSE(selected.shares_with(changed));
	REQUIRE(selected->Copy()->Equals(*selected));
	REQUIRE_FALSE(selected->Equals(*changed));
	REQUIRE_FALSE(absent->Equals(*automatic));
	REQUIRE_FALSE(absent->Equals(*selected));
	{
		LogicalGet get(TableIndex(42), BoundTableFunction(function), selected->Copy(),
		               {LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::DOUBLE, LogicalType::VARCHAR},
		               {Identifier("id"), Identifier("value"), Identifier("weight"), Identifier("label")});
		get.SetColumnIds({ColumnIndex(1), ColumnIndex(0), ColumnIndex(2), ColumnIndex(3)});
		auto previous = get.bind_data;
		vector<unique_ptr<Expression>> filters;
		filters.push_back(BoundComparisonExpression::Create(
		    ExpressionType::COMPARE_GREATERTHANOREQUALTO,
		    make_uniq<BoundColumnRefExpression>(LogicalType::BIGINT, ColumnBinding(TableIndex(42), ProjectionIndex(0))),
		    make_uniq<BoundConstantExpression>(Value::BIGINT(59990))));
		function.pushdown_complex_filter(*connection.context, get, get.bind_data.get(), filters);
		REQUIRE_FALSE(get.bind_data.shares_with(previous));
		REQUIRE(get.bind_data->Equals(*changed));
	}
	{
		auto nan = compile(ExpressionType::COMPARE_EQUAL, Value::DOUBLE(std::numeric_limits<double>::quiet_NaN()), 2);
		REQUIRE(nan->Copy()->Equals(*nan));
		auto &manager = BufferManager::GetBufferManager(*db.instance);
		const auto before = manager.GetUsedMemory();
		auto text = compile(ExpressionType::COMPARE_EQUAL, Value(string(32768, 'q')), 3);
		const auto retained = manager.GetUsedMemory();
		REQUIRE(retained >= before + 32768);
		auto copy = text->Copy();
		REQUIRE(copy->Equals(*text));
		REQUIRE(manager.GetUsedMemory() == retained);
		text.reset();
		REQUIRE(manager.GetUsedMemory() == retained);
		copy.reset();
		REQUIRE(manager.GetUsedMemory() == before);
		connection.Interrupt();
		REQUIRE_THROWS_MATCHES(compile(ExpressionType::COMPARE_EQUAL, Value::BIGINT(1)), std::exception,
		                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("Interrupted")));
		connection.context->ClearInterrupt();
		REQUIRE(manager.GetUsedMemory() == before);
	}
	ClientConfig::GetConfig(*connection.context).enable_profiler = true;
	for (const bool explicit_absence : {false, true}) {
		auto binding = explicit_absence ? absent->Copy() : selected->Copy();
		TableFilterSet filters;
		filters.PushFilter(ProjectionIndex(0), ExpressionFilter::CreateComparisonFilter(
		                                           ExpressionType::COMPARE_GREATERTHANOREQUALTO, Value::BIGINT(59980)));
		if (!explicit_absence) {
			filters.PushFilter(ProjectionIndex(1), ExpressionFilter::CreateComparisonFilter(
			                                           ExpressionType::COMPARE_NOTEQUAL, Value::BIGINT(0)));
		}
		TableFunctionInitInput initialize(binding.get(), vector<column_t> {1, 0}, vector<idx_t> {1}, &filters);
		auto state = function.init_global(*connection.context, initialize);
		RocksSourceLocal state_local(function.init_local, *connection.context, initialize, state.get());
		TableFunctionInput input(binding.get(), state_local.get(), state.get());
		DataChunk output;
		output.Initialize(BufferManager::GetBufferManager(*db.instance).GetBufferAllocator(), {LogicalType::BIGINT});
		vector<int64_t> ids;
		do {
			function.function(*connection.context, input, output);
			for (auto id : output.data[0].Values<int64_t>()) {
				ids.push_back(id.GetValue());
			}
		} while (output.size());
		REQUIRE(ids == vector<int64_t> {5998, 5999});
		OperatorMetrics observed;
		TableFunctionGetMetricsInput measure(*connection.context, binding.get(), state_local.get(), state.get(),
		                                     observed);
		function.get_metrics(measure);
		REQUIRE((RocksCounter(observed.GetExtraInfo(), "rocks_scan.total.synopsis_gets") > 0) == !explicit_absence);
		REQUIRE(RocksCounter(observed.GetExtraInfo(), "rocks_scan.total.returned_rows") ==
		        (explicit_absence ? 6000 : 2));
		state_local.reset();
		state.reset();
		output.Destroy();
		transaction.Statement(*connection.context)->StatementEnd(*connection.context, nullptr);
	}
	TableFunctionInitInput missing(selected.get(), vector<column_t> {0}, vector<idx_t> {}, nullptr);
	REQUIRE_THROWS_MATCHES(function.init_global(*connection.context, missing), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("native evaluator")));
	ClientConfig::GetConfig(*connection.context).enable_profiler = false;
	connection.Rollback();
}

TEST_CASE("Default and CBO SQL preserve captured complete-predicate absence and Native residuals",
          "[rocks_scan_compiled_sql]") {
	RocksSqlPolicyEnvironment policy;
	policy.Set("1");
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection,
	        "ATTACH " + SQLString::ToString(TestCreatePath("rocks-compiled-sql")) + " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value BIGINT)");
	Execute(connection, "INSERT INTO rocks.main.t SELECT i,i*10 FROM range(6000) t(i)");
	Execute(connection, "SET enable_profiling='no_output'");
	for (const bool cbo : {false, true}) {
		Execute(connection, string("SET debug_enable_cbo=") + (cbo ? "true" : "false"));
		auto result = RunQuery(connection, "SELECT id FROM rocks.main.t WHERE value>=59980 AND value%20=0 ORDER BY id");
		REQUIRE(result->RowCount() == 1);
		REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 5998);
		const auto counters = RocksProfile(connection);
		REQUIRE(RocksCounter(counters, "rocks_scan.total.synopsis_gets") == 0);
		REQUIRE(RocksCounter(counters, "rocks_scan.total.predicate_rows") == 0);
		REQUIRE(RocksCounter(counters, "rocks_scan.total.returned_rows") == 6000);
		REQUIRE(RocksCounter(counters, "rocks_scan.native.output_rows") == 1);
	}
}

TEST_CASE("Original scan binding owns its private read view through later commands and rollback",
          "[rocks_scan_bound_view]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection,
	        "ATTACH " + SQLString::ToString(TestCreatePath("rocks-bound-view")) + " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value BIGINT)");
	Execute(connection, "INSERT INTO rocks.main.t VALUES (1,10),(2,20)");
	connection.BeginTransaction();
	Execute(connection, "UPDATE rocks.main.t SET value=15 WHERE id=1");
	Execute(connection, "DELETE FROM rocks.main.t WHERE id=2");
	Execute(connection, "INSERT INTO rocks.main.t VALUES (3,30)");
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &transaction = catalog.TransactionFor(*connection.context);
	auto &storage = transaction.Storage();
	const auto schema = *storage.CatalogName(0, "main");
	const auto table = *storage.CatalogName(schema, "t");
	auto entry = catalog.Table(transaction, catalog.Schema(transaction, schema), table);
	unique_ptr<FunctionData> original;
	auto function = entry->GetScanFunction(*connection.context, original);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto before_copy = manager.GetUsedMemory();
	auto frozen = original->Copy();
	REQUIRE(manager.GetUsedMemory() == before_copy);
	LogicalGet get(TableIndex(47), BoundTableFunction(function), original->Copy(),
	               {LogicalType::BIGINT, LogicalType::BIGINT}, {Identifier("id"), Identifier("value")});
	get.SetColumnIds({ColumnIndex(0), ColumnIndex(1)});
	vector<unique_ptr<Expression>> filters;
	filters.push_back(BoundComparisonExpression::Create(
	    ExpressionType::COMPARE_NOTEQUAL,
	    make_uniq<BoundColumnRefExpression>(LogicalType::BIGINT, ColumnBinding(TableIndex(47), ProjectionIndex(0))),
	    make_uniq<BoundConstantExpression>(Value::BIGINT(0))));
	function.pushdown_complex_filter(*connection.context, get, get.bind_data.get(), filters);
	auto compiled = get.bind_data->Copy();
	REQUIRE(frozen->Equals(*original));
	transaction.Statement(*connection.context)->StatementEnd(*connection.context, nullptr);
	Execute(connection, "UPDATE rocks.main.t SET value=25 WHERE id=1");
	Execute(connection, "DELETE FROM rocks.main.t WHERE id=3");
	Execute(connection, "INSERT INTO rocks.main.t VALUES (4,40)");
	unique_ptr<FunctionData> latest;
	entry->GetScanFunction(*connection.context, latest);
	transaction.Statement(*connection.context)->StatementEnd(*connection.context, nullptr);
	auto read = [&](FunctionData &binding) {
		TableFunctionInitInput initialize(&binding, vector<column_t> {0, 1}, vector<idx_t> {}, nullptr);
		auto state = function.init_global(*connection.context, initialize);
		RocksSourceLocal state_local(function.init_local, *connection.context, initialize, state.get());
		TableFunctionInput input(&binding, state_local.get(), state.get());
		DataChunk output;
		output.Initialize(BufferManager::GetBufferManager(*db.instance).GetBufferAllocator(),
		                  {LogicalType::BIGINT, LogicalType::BIGINT});
		std::map<int64_t, int64_t> rows;
		do {
			function.function(*connection.context, input, output);
			for (idx_t i = 0; i < output.size(); ++i) {
				rows.emplace(output.GetValue(0, i).GetValue<int64_t>(), output.GetValue(1, i).GetValue<int64_t>());
			}
		} while (output.size());
		return rows;
	};
	const std::map<int64_t, int64_t> old_rows {{1, 15}, {3, 30}};
	const std::map<int64_t, int64_t> new_rows {{1, 25}, {4, 40}};
	REQUIRE(read(*frozen) == old_rows);
	REQUIRE(read(*compiled) == old_rows);
	REQUIRE_FALSE(frozen->Equals(*latest));
	REQUIRE(read(*latest) == new_rows);
	transaction.Statement(*connection.context)->StatementEnd(*connection.context, nullptr);
	connection.Rollback();
	REQUIRE(read(*frozen) == old_rows);
	REQUIRE(read(*compiled) == old_rows);
	REQUIRE(read(*latest) == new_rows);
	auto committed = RunQuery(connection, "SELECT id,value FROM rocks.main.t ORDER BY id");
	REQUIRE(committed->RowCount() == 2);
	REQUIRE(committed->Collection().GetValue(1, 0).GetValue<int64_t>() == 10);
	REQUIRE(committed->Collection().GetValue(0, 1).GetValue<int64_t>() == 2);
	committed.reset();
	Execute(connection, "DROP TABLE rocks.main.t");
	catalog.Domain()->Reclaim();
	REQUIRE(read(*frozen) == old_rows);
	REQUIRE(read(*latest) == new_rows);
	REQUIRE(read(*compiled) == old_rows);
}

TEST_CASE("Native scan cardinality observes complete frozen visible slots without an exact-count promise",
          "[rocks_scan_source_statistics]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection,
	        "ATTACH " + SQLString::ToString(TestCreatePath("rocks-source-statistics")) + " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY,value BIGINT)");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &transaction = catalog.TransactionFor(*connection.context);
	auto &storage = transaction.Storage();
	const auto schema = *storage.CatalogName(0, "main");
	const auto table = *storage.CatalogName(schema, "t");
	auto entry = catalog.Table(transaction, catalog.Schema(transaction, schema), table);
	unique_ptr<FunctionData> empty;
	auto function = entry->GetScanFunction(*connection.context, empty);
	REQUIRE(function.cardinality);
	auto zero = function.cardinality(*connection.context, empty.get());
	REQUIRE(zero);
	REQUIRE(zero->has_estimated_cardinality);
	REQUIRE(zero->estimated_cardinality == 0);
	REQUIRE_FALSE(zero->has_max_cardinality);
	Execute(connection, "SET enable_profiling='no_output'");
	auto empty_result = RunQuery(connection, "SELECT count(*) FROM rocks.main.t");
	REQUIRE(empty_result->Collection().GetValue(0, 0).GetValue<int64_t>() == 0);
	REQUIRE(RocksProfile(connection).at("rocks_scan.read_mode") == "full");
	empty_result.reset();
	transaction.Statement(*connection.context)->StatementEnd(*connection.context, nullptr);
	Execute(connection, "INSERT INTO rocks.main.t VALUES (1,10),(2,20),(3,30)");
	Execute(connection, "DELETE FROM rocks.main.t WHERE id=2");
	unique_ptr<FunctionData> frozen;
	entry->GetScanFunction(*connection.context, frozen);
	transaction.Statement(*connection.context)->StatementEnd(*connection.context, nullptr);
	Execute(connection, "INSERT INTO rocks.main.t VALUES (4,40)");
	auto before = function.cardinality(*connection.context, frozen.get());
	REQUIRE(before);
	REQUIRE(before->estimated_cardinality == 2);
	REQUIRE_FALSE(before->has_max_cardinality);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto baseline = manager.GetUsedMemory();
	auto copy = frozen->Copy();
	REQUIRE(manager.GetUsedMemory() == baseline);
	REQUIRE(function.cardinality(*connection.context, copy.get())->estimated_cardinality == 2);
	REQUIRE(manager.GetUsedMemory() == baseline);
	unique_ptr<FunctionData> latest;
	entry->GetScanFunction(*connection.context, latest);
	REQUIRE(function.cardinality(*connection.context, latest.get())->estimated_cardinality == 3);
	unique_ptr<FunctionData> constrained;
	entry->GetScanFunction(*connection.context, constrained);
	const auto memory_limit = manager.GetMaxMemory();
	unique_ptr<NodeStatistics> unavailable, cached;
	try {
		manager.SetMemoryLimit(manager.GetUsedMemory() + 1);
		unavailable = function.cardinality(*connection.context, constrained.get());
		cached = function.cardinality(*connection.context, copy.get());
	} catch (...) {
		manager.SetMemoryLimit(memory_limit);
		throw;
	}
	manager.SetMemoryLimit(memory_limit);
	REQUIRE_FALSE(unavailable);
	REQUIRE(cached);
	REQUIRE(cached->estimated_cardinality == 2);
	REQUIRE_FALSE(function.cardinality(*connection.context, constrained.get()));
	unique_ptr<FunctionData> recovered;
	entry->GetScanFunction(*connection.context, recovered);
	REQUIRE(function.cardinality(*connection.context, recovered.get())->estimated_cardinality == 3);
	transaction.Statement(*connection.context)->StatementEnd(*connection.context, nullptr);
	connection.Rollback();
	REQUIRE(function.cardinality(*connection.context, frozen.get())->estimated_cardinality == 2);
	REQUIRE(function.cardinality(*connection.context, latest.get())->estimated_cardinality == 3);
	connection.Interrupt();
	REQUIRE_THROWS_MATCHES(function.cardinality(*connection.context, copy.get()), std::exception,
	                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("Interrupted")));
	connection.context->ClearInterrupt();
	REQUIRE(function.cardinality(*connection.context, copy.get())->estimated_cardinality == 2);
}

TEST_CASE("Native source statistics keep incomplete facts unknown and propagate corrupt metadata",
          "[rocks_scan_source_stats_metadata]") {
	uint32_t mode = 0;
	SECTION("more than the bounded group count stays unknown") {
	}
	SECTION("corrupt bitmap is not a capacity fallback") {
		mode = 1;
	}
	SECTION("metadata observation does not read Base data") {
		mode = 2;
	}
	SECTION("cost facts propagate malformed Delta envelopes") {
		mode = 3;
	}
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("rocks-source-stats-metadata-" + std::to_string(mode));
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	const auto attach = "ATTACH " + SQLString::ToString(root) + " AS rocks (TYPE rocksdb)";
	Execute(connection, attach);
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY,value BIGINT)");
	TableId table;
	{
		connection.BeginTransaction();
		auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
		auto &storage = catalog.TransactionFor(*connection.context).Storage();
		table = *storage.CatalogName(*storage.CatalogName(0, "main"), "t");
		connection.Rollback();
	}
	Execute(connection, "DETACH rocks");
	if (mode == 0) {
		auto core = make_shared_ptr<domain_detail::DomainCore>(fs, manager, root, 1, rocks_storage::StorageOptions {},
		                                                       NativeDeltaOptions {});
		const auto key = domain_detail::Key(KeyDomain::TABLET_METADATA, 1, table, 1);
		auto head = domain_detail::DecodeTabletMetadata(core->GetRequired({}, key));
		head.group_max_rows = 1;
		rocksdb::WriteBatch batch;
		domain_detail::Check(batch.Put(key, domain_detail::EncodeTabletMetadata(head)));
		domain_detail::Check(core->Write(batch));
	}
	Execute(connection, attach);
	if (mode == 0) {
		for (idx_t i = 0; i < 65; ++i) {
			Execute(connection, "INSERT INTO rocks.main.t VALUES (" + std::to_string(i) + ",10)");
		}
	} else {
		Execute(connection, "INSERT INTO rocks.main.t VALUES (1,10),(2,20),(3,30)");
	}
	if (mode == 3) {
		Execute(connection, "UPDATE rocks.main.t SET value=99 WHERE id=1");
	}
	Execute(connection, "DETACH rocks");
	if (mode == 1) {
		auto core = make_shared_ptr<domain_detail::DomainCore>(fs, manager, root, 1, rocks_storage::StorageOptions {},
		                                                       NativeDeltaOptions {});
		rocksdb::WriteBatch batch;
		domain_detail::Check(batch.Put(domain_detail::BitmapKey(1, table, 1, 1), "bad"));
		domain_detail::Check(core->Write(batch));
	} else if (mode == 2) {
		string file;
		{
			StorageDomain domain(fs, manager, root, 1);
			FlushBase(domain, table);
			file = domain.CaptureSnapshot()->BaseFiles(table, 1, 1)[0].relative_locator;
		}
		fs.RemoveFile(fs.JoinPath(root, file));
	} else if (mode == 3) {
		auto core = make_shared_ptr<domain_detail::DomainCore>(fs, manager, root, 1, rocks_storage::StorageOptions {},
		                                                       NativeDeltaOptions {});
		rocksdb::WriteBatch batch;
		const auto key = EncodeDeltaKey({{KeyDomain::DELTA, 1, table, 1}, 1, 1, 0});
		domain_detail::Check(batch.Put(key, "bad"));
		domain_detail::Check(core->Write(batch));
	}
	Execute(connection, attach);
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &transaction = catalog.TransactionFor(*connection.context);
	const auto schema = *transaction.Storage().CatalogName(0, "main");
	auto entry = catalog.Table(transaction, catalog.Schema(transaction, schema), table);
	unique_ptr<FunctionData> binding;
	auto function = entry->GetScanFunction(*connection.context, binding);
	if (mode == 1) {
		for (idx_t attempt = 0; attempt < 2; ++attempt) {
			REQUIRE_THROWS_MATCHES(function.cardinality(*connection.context, binding.get()), std::exception,
			                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("bitmap")));
		}
	} else if (mode == 3) {
		REQUIRE(function.cardinality(*connection.context, binding.get())->estimated_cardinality == 3);
		LogicalGet get(TableIndex(57), BoundTableFunction(function), binding->Copy(),
		               {LogicalType::BIGINT, LogicalType::BIGINT}, {Identifier("id"), Identifier("value")});
		get.SetColumnIds({ColumnIndex(0), ColumnIndex(1)});
		shared_ptr<TableFunctionInfo> facts;
		for (idx_t attempt = 0; attempt < 2; ++attempt) {
			REQUIRE_THROWS_MATCHES(function.get_scan_work(*connection.context, get, facts), std::exception,
			                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("")));
		}
	} else if (mode == 0) {
		REQUIRE_FALSE(function.cardinality(*connection.context, binding.get()));
	} else {
		auto stats = function.cardinality(*connection.context, binding.get());
		REQUIRE(stats);
		REQUIRE(stats->estimated_cardinality == 3);
		REQUIRE_FALSE(stats->has_max_cardinality);
	}
	transaction.Statement(*connection.context)->StatementEnd(*connection.context, nullptr);
	connection.Rollback();
	if (mode == 0) {
		Execute(connection, "SET enable_profiling='no_output'; SET debug_enable_cbo=true");
		auto count = RunQuery(connection, "SELECT count(*) FROM rocks.main.t");
		REQUIRE(count->Collection().GetValue(0, 0).GetValue<int64_t>() == 65);
		REQUIRE(RocksCounter(RocksProfile(connection), "rocks_scan.total.returned_rows") == 65);
	} else if (mode == 2) {
		auto result = connection.Query("SELECT sum(value) FROM rocks.main.t");
		result->Complete();
		REQUIRE(result->HasError());
	}
}

TEST_CASE("Native Full scan costs original complete page and fixed Delta work before row selectivity",
          "[rocks_scan_work_source]") {
	bool pk_last = false;
	SECTION("logical PK first") {
	}
	SECTION("logical PK after another column") {
		pk_last = true;
	}
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection, "ATTACH " + SQLString::ToString(TestCreatePath("rocks-scan-work-" + std::to_string(pk_last))) +
	                        " AS rocks (TYPE rocksdb)");
	Execute(connection, pk_last ? "CREATE TABLE rocks.main.t(id BIGINT,value BIGINT PRIMARY KEY)"
	                            : "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY,value BIGINT)");
	Execute(connection, "INSERT INTO rocks.main.t VALUES (1,10),(2,20)");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &transaction = catalog.TransactionFor(*connection.context);
	const auto schema = *transaction.Storage().CatalogName(0, "main");
	const auto table = *transaction.Storage().CatalogName(schema, "t");
	auto entry = catalog.Table(transaction, catalog.Schema(transaction, schema), table);
	unique_ptr<FunctionData> binding;
	auto function = entry->GetScanFunction(*connection.context, binding);
	REQUIRE(function.get_scan_work);
	auto disabled_function = function;
	disabled_function.get_scan_work = nullptr;
	REQUIRE_FALSE(function == disabled_function);
	LogicalGet get(TableIndex(55), BoundTableFunction(function), binding->Copy(),
	               {LogicalType::BIGINT, LogicalType::BIGINT}, {Identifier("id"), Identifier("value")});
	get.SetColumnIds({ColumnIndex(0), ColumnIndex(1)});
	function.cardinality(*connection.context, binding.get());
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	// Warm domain-owned synopsis blocks independently of the planning state measured below.
	{
		StatsOptions options;
		options.collect_synopsis = true;
		StorageSnapshot snapshot(transaction.Storage());
		REQUIRE(snapshot.GetStats(table, 1, options).synopsis_layout);
	}
	const auto baseline = manager.GetUsedMemory();
	shared_ptr<TableFunctionInfo> facts;
	auto work = function.get_scan_work(*connection.context, get, facts);
	REQUIRE(work);
	REQUIRE(work->base_gets == 4);
	REQUIRE(work->base_bytes == 324);
	REQUIRE(work->delta_gets == 2);
	REQUIRE(work->delta_bytes == 0);
	REQUIRE(work->synopsis_gets == 0);
	get.SetColumnIds({ColumnIndex(pk_last ? 1 : 0)});
	auto pk = function.get_scan_work(*connection.context, get, facts);
	REQUIRE(pk);
	REQUIRE(pk->base_gets == 2);
	REQUIRE(pk->delta_gets == 0);
	get.SetColumnIds({ColumnIndex(pk_last ? 0 : 1)});
	auto value = function.get_scan_work(*connection.context, get, facts);
	REQUIRE(value);
	REQUIRE(value->base_gets == 2);
	REQUIRE(value->delta_gets == 2);
	CostInput cost;
	cost.output.global_rows = cost.output.local_rows = 2;
	cost.output.width_bytes = 16;
	cost.scan_work = *work;
	NativeCostModel model;
	const auto measured = model.Estimate(cost, CostResources {}, {});
	REQUIRE(measured.read_bytes == 324);
	REQUIRE(measured.cpu_work == 8);
	REQUIRE(model.GetLowerBound(cost, CostResources {}).read_bytes == 324);
	cost.executions = 3;
	REQUIRE(model.Estimate(cost, CostResources {}, {}).read_bytes == 972);
	REQUIRE(model.Estimate(cost, CostResources {}, {}).cpu_work == 24);
	cost.executions = 1;
	auto fallback = cost;
	fallback.scan_work.reset();
	REQUIRE(model.Estimate(fallback, CostResources {}, {}).read_bytes == 32);
	cost.scan_work->base_bytes = -1;
	REQUIRE_THROWS_MATCHES(model.Estimate(cost, CostResources {}, {}), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("finite")));
	facts.reset();
	REQUIRE(manager.GetUsedMemory() == baseline);
	double ordinary_cost = 0;
	for (const bool observed : {false, true}) {
		Parser parser(*connection.context);
		parser.ParseQuery("SELECT id,value FROM rocks.main.t");
		Planner planner(*connection.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		vector<LogicalOperator *> pending {planner.plan.get()};
		while (!pending.empty()) {
			auto &node = *pending.back();
			pending.pop_back();
			if (!observed && node.type == LogicalOperatorType::LOGICAL_GET) {
				node.Cast<LogicalGet>().function.get_scan_work = nullptr;
			}
			for (auto &child : node.children) {
				pending.push_back(child.get());
			}
		}
		CostBasedOptimizerOptions options;
		options.optional_work_limit = 0;
		CostBasedOptimizer optimizer(*planner.binder, *connection.context, options);
		auto plan = optimizer.Optimize(std::move(planner.plan));
		REQUIRE(plan);
		REQUIRE(optimizer.GetInfo().physical_built);
		const auto selected = optimizer.GetInfo().selected_cost;
		if (!observed) {
			ordinary_cost = selected;
		} else {
			REQUIRE(selected > ordinary_cost);
		}
	}
	transaction.Statement(*connection.context)->StatementEnd(*connection.context, nullptr);
	connection.Rollback();
}

TEST_CASE("Captured Full work preserves original pruning bounds and explicit disabled policies",
          "[rocks_scan_work_predicates]") {
	RocksSqlPolicyEnvironment policy;
	policy.Set("1");
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection,
	        "ATTACH " + SQLString::ToString(TestCreatePath("rocks-work-predicates")) + " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY,value BIGINT)");
	Execute(connection, "INSERT INTO rocks.main.t SELECT i,i*10 FROM range(6000) t(i)");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &transaction = catalog.TransactionFor(*connection.context);
	const auto schema = *transaction.Storage().CatalogName(0, "main");
	const auto table = *transaction.Storage().CatalogName(schema, "t");
	auto entry = catalog.Table(transaction, catalog.Schema(transaction, schema), table);
	unique_ptr<FunctionData> binding;
	auto function = entry->GetScanFunction(*connection.context, binding);
	auto make_get = [&](const FunctionData &data) {
		auto get = make_uniq<LogicalGet>(TableIndex(56), BoundTableFunction(function), data.Copy(),
		                                 vector<LogicalType> {LogicalType::BIGINT, LogicalType::BIGINT},
		                                 vector<Identifier> {Identifier("id"), Identifier("value")});
		get->SetColumnIds({ColumnIndex(0), ColumnIndex(1)});
		return get;
	};
	shared_ptr<TableFunctionInfo> facts;
	auto automatic = make_get(*binding);
	auto all = function.get_scan_work(*connection.context, *automatic, facts);
	REQUIRE(all);
	REQUIRE(all->base_gets == 12);
	REQUIRE(all->delta_gets == 6);
	REQUIRE(all->base_bytes == 195768);
	auto range_work = [&](int64_t lower, int64_t upper, bool key_only) {
		auto get = make_get(*binding);
		if (key_only) {
			get->SetColumnIds({ColumnIndex(0)});
		}
		auto between = BoundBetweenExpression::Create(
		    *connection.context, make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 0),
		    make_uniq<BoundConstantExpression>(Value::BIGINT(lower)),
		    make_uniq<BoundConstantExpression>(Value::BIGINT(upper)), true, true);
		get->table_filters.PushFilter(ProjectionIndex(0), make_uniq<ExpressionFilter>(std::move(between)));
		vector<unique_ptr<Expression>> filters;
		function.pushdown_complex_filter(*connection.context, *get, get->bind_data.get(), filters);
		auto result = function.get_scan_work(*connection.context, *get, facts);
		REQUIRE(result);
		REQUIRE(result->storage_predicate_evaluations == 0);
		return result;
	};
	auto first = range_work(0, 16, false);
	REQUIRE(first->base_gets == 4);
	first->base_gets = 0;
	REQUIRE(range_work(0, 16, false)->base_gets == 4);
	REQUIRE(range_work(0, 16, true)->base_gets == 2);
	REQUIRE(range_work(0, 5999, true)->base_gets == 6);
	REQUIRE(range_work(6000, 6001, true)->base_gets == 0);
	REQUIRE(range_work(5999, 6001, true)->base_gets == 2);
	REQUIRE(range_work(0, 16, false)->base_gets == 4);
	{
		auto view = make_shared_ptr<StorageSnapshot>(transaction.Storage());
		shared_ptr<TableFunctionInfo> shared_facts;
		auto estimate = [&](int64_t key, idx_t filters, bool key_only, idx_t batch_rows,
		                    PredicateOperator operation = PredicateOperator::EQUAL, uint32_t column = 1) {
			auto get = make_get(*binding);
			StagedScanWork staged {{column}, {1}, batch_rows};
			if (key_only) {
				get->SetColumnIds({ColumnIndex(0)});
			} else {
				staged.final_columns.push_back(2);
			}
			for (idx_t i = 0; i < filters; ++i) {
				get->table_filters.PushFilter(
				    ProjectionIndex(i),
				    ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_EQUAL, Value::BIGINT(key)));
			}
			vector<ColumnPredicate> predicates {{column, operation, Value::BIGINT(key)}};
			auto compute = [&](shared_ptr<TableFunctionInfo> &state) {
				return EstimateRocksScanWork(*connection.context, *get, state, entry, view, true, &predicates, &staged);
			};
			shared_ptr<TableFunctionInfo> independent;
			auto expected = compute(independent);
			auto actual = compute(shared_facts);
			REQUIRE(expected);
			REQUIRE(actual);
			REQUIRE(actual->base_gets == expected->base_gets);
			REQUIRE(actual->base_bytes == expected->base_bytes);
			REQUIRE(actual->delta_gets == expected->delta_gets);
			REQUIRE(actual->synopsis_gets == expected->synopsis_gets);
			REQUIRE(actual->storage_predicate_evaluations == expected->storage_predicate_evaluations);
			REQUIRE(actual->native_filter_rows == expected->native_filter_rows);
			REQUIRE(actual->candidate_batches == expected->candidate_batches);
			REQUIRE(actual->selection_rows == expected->selection_rows);
			return actual;
		};
		auto first_point = estimate(17, 0, false, 256);
		REQUIRE(first_point->selection_rows > 0);
		first_point->selection_rows = 0;
		REQUIRE(estimate(17, 1, false, 256)->native_filter_rows > 0);
		REQUIRE(estimate(17, 0, false, 256)->native_filter_rows == 0);
		estimate(17, 2, false, 256);
		estimate(17, 1, true, 256);
		estimate(17, 0, true, 512);
		REQUIRE(estimate(-1, 1, true, 512)->selection_rows == 0);
		estimate(17, 1, false, 256);
		estimate(17, 0, false, 256);
		auto lower = estimate(59990, 0, false, 256, PredicateOperator::GREATER_OR_EQUAL, 2);
		REQUIRE(lower->selection_rows > 0);
		lower->selection_rows = 0;
		REQUIRE(estimate(59990, 0, false, 256, PredicateOperator::GREATER_OR_EQUAL, 2)->selection_rows > 0);
		REQUIRE(estimate(59990, 0, false, 256, PredicateOperator::GREATER, 2)->selection_rows == 0);
		estimate(59989, 0, false, 256, PredicateOperator::GREATER, 2);
		estimate(59989, 0, false, 256, PredicateOperator::GREATER, 1);
		estimate(0, 1, false, 256, PredicateOperator::LESS_OR_EQUAL);
		estimate(0, 0, false, 256, PredicateOperator::LESS_OR_EQUAL);
		estimate(0, 0, false, 256, PredicateOperator::LESS);
	}
	auto compile = [&](ExpressionType operation) {
		auto get = make_get(*binding);
		vector<unique_ptr<Expression>> expressions;
		expressions.push_back(BoundComparisonExpression::Create(
		    operation,
		    make_uniq<BoundColumnRefExpression>(LogicalType::BIGINT, ColumnBinding(TableIndex(56), ProjectionIndex(1))),
		    make_uniq<BoundConstantExpression>(Value::BIGINT(59980))));
		function.pushdown_complex_filter(*connection.context, *get, get->bind_data.get(), expressions);
		get->table_filters.PushFilter(ProjectionIndex(1),
		                              ExpressionFilter::CreateComparisonFilter(operation, Value::BIGINT(59980)));
		return get;
	};
	auto selected = compile(ExpressionType::COMPARE_GREATERTHANOREQUALTO);
	auto work = function.get_scan_work(*connection.context, *selected, facts);
	REQUIRE(work);
	REQUIRE(work->base_gets == 4);
	REQUIRE(work->base_bytes == 62136);
	REQUIRE(work->delta_gets == 2);
	REQUIRE(work->synopsis_gets == 4);
	REQUIRE(work->storage_predicate_evaluations == 1904);
	REQUIRE(work->native_filter_rows == 1904);
	auto strict = compile(ExpressionType::COMPARE_GREATERTHAN);
	auto repeated = function.get_scan_work(*connection.context, *strict, facts);
	REQUIRE(repeated);
	REQUIRE(repeated->base_bytes == work->base_bytes);
	{
		auto mixed = make_get(*binding);
		vector<unique_ptr<Expression>> predicates;
		TableFilterSet filters;
		auto add = [&](idx_t column, ExpressionType op, int64_t bound) {
			predicates.push_back(BoundComparisonExpression::Create(
			    op,
			    make_uniq<BoundColumnRefExpression>(LogicalType::BIGINT,
			                                        ColumnBinding(TableIndex(56), ProjectionIndex(column))),
			    make_uniq<BoundConstantExpression>(Value::BIGINT(bound))));
			filters.PushFilter(ProjectionIndex(column),
			                   ExpressionFilter::CreateComparisonFilter(op, Value::BIGINT(bound)));
		};
		add(1, ExpressionType::COMPARE_GREATERTHANOREQUALTO, 59980);
		add(0, ExpressionType::COMPARE_GREATERTHANOREQUALTO, 5000);
		add(1, ExpressionType::COMPARE_LESSTHAN, 60000);
		function.pushdown_complex_filter(*connection.context, *mixed, mixed->bind_data.get(), predicates);
		mixed->table_filters = std::move(filters);
		auto estimate = function.get_scan_work(*connection.context, *mixed, facts);
		REQUIRE(estimate);
		REQUIRE(estimate->base_bytes == work->base_bytes);
		REQUIRE(estimate->synopsis_gets == 8);
		REQUIRE(estimate->storage_predicate_evaluations == 3 * 1904);
	}
	auto absent = compile(ExpressionType::COMPARE_NOTEQUAL);
	auto none = function.get_scan_work(*connection.context, *absent, facts);
	REQUIRE(none);
	REQUIRE(none->base_bytes == all->base_bytes);
	REQUIRE(none->synopsis_gets == 0);
	REQUIRE(none->native_filter_rows == 6000);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto limit = manager.GetMaxMemory();
	unique_ptr<TableScanWork> cached;
	try {
		manager.SetMemoryLimit(manager.GetUsedMemory() + 4096);
		cached = function.get_scan_work(*connection.context, *selected, facts);
	} catch (...) {
		manager.SetMemoryLimit(limit);
		throw;
	}
	manager.SetMemoryLimit(limit);
	REQUIRE(cached);
	REQUIRE(cached->base_bytes == work->base_bytes);
	policy.Set("0");
	unique_ptr<FunctionData> disabled;
	entry->GetScanFunction(*connection.context, disabled);
	auto off = make_get(*disabled);
	off->table_filters = std::move(selected->table_filters);
	auto disabled_work = function.get_scan_work(*connection.context, *off, facts);
	REQUIRE(disabled_work);
	REQUIRE(disabled_work->base_bytes == all->base_bytes);
	REQUIRE(disabled_work->storage_predicate_evaluations == 0);
	REQUIRE(disabled_work->native_filter_rows == 6000);
	transaction.Statement(*connection.context)->StatementEnd(*connection.context, nullptr);
	Execute(connection, "UPDATE rocks.main.t SET value=777 WHERE id=5999");
	policy.Set("1");
	unique_ptr<FunctionData> updated;
	entry->GetScanFunction(*connection.context, updated);
	auto update_get = make_get(*updated);
	auto update_work = function.get_scan_work(*connection.context, *update_get, facts);
	REQUIRE(update_work);
	REQUIRE(update_work->delta_bytes == 246);
	REQUIRE(function.get_scan_work(*connection.context, *automatic, facts)->delta_bytes == 0);
	auto dirty = make_get(*updated);
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(BoundComparisonExpression::Create(
	    ExpressionType::COMPARE_EQUAL,
	    make_uniq<BoundColumnRefExpression>(LogicalType::BIGINT, ColumnBinding(TableIndex(56), ProjectionIndex(1))),
	    make_uniq<BoundConstantExpression>(Value::BIGINT(777))));
	function.pushdown_complex_filter(*connection.context, *dirty, dirty->bind_data.get(), expressions);
	dirty->table_filters.PushFilter(ProjectionIndex(1), ExpressionFilter::CreateComparisonFilter(
	                                                        ExpressionType::COMPARE_EQUAL, Value::BIGINT(777)));
	auto dirty_work = function.get_scan_work(*connection.context, *dirty, facts);
	REQUIRE(dirty_work);
	REQUIRE(dirty_work->storage_predicate_evaluations == 3952);
	transaction.Statement(*connection.context)->StatementEnd(*connection.context, nullptr);
	Execute(connection, "DELETE FROM rocks.main.t WHERE id=0");
	unique_ptr<FunctionData> deleted;
	entry->GetScanFunction(*connection.context, deleted);
	auto delete_get = make_get(*deleted);
	auto delete_work = function.get_scan_work(*connection.context, *delete_get, facts);
	REQUIRE(delete_work);
	REQUIRE(delete_work->base_bytes * 2 == all->base_bytes);
	REQUIRE(delete_work->delta_bytes == 123);
	facts.reset();
	transaction.Statement(*connection.context)->StatementEnd(*connection.context, nullptr);
	connection.Rollback();
}

TEST_CASE("Original staged SQL source preserves binding selection projection and retained output",
          "[rocks_scan_staged_source]") {
	bool zero_output = false;
	bool cancel = false;
	SECTION("repeated reordered late output") {
	}
	SECTION("zero late columns retain selected cardinality") {
		zero_output = true;
	}
	SECTION("cancellation preserves already returned late output") {
		cancel = true;
	}
	RocksSqlPolicyEnvironment policy;
	policy.Set("0");
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection, "ATTACH " +
	                        SQLString::ToString(TestCreatePath("rocks-staged-" + std::to_string(zero_output) + "-" +
	                                                           std::to_string(cancel))) +
	                        " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY,value BIGINT,payload VARCHAR)");
	Execute(connection, "INSERT INTO rocks.main.t SELECT i,CASE WHEN i%7=0 THEN NULL ELSE i END,'row-' || i "
	                    "FROM range(5000) t(i)");
	Execute(connection, "UPDATE rocks.main.t SET value=9000,payload='updated' WHERE id=1");
	Execute(connection, "DELETE FROM rocks.main.t WHERE id=4997");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &transaction = catalog.TransactionFor(*connection.context);
	const auto schema = *transaction.Storage().CatalogName(0, "main");
	const auto table = *transaction.Storage().CatalogName(schema, "t");
	auto entry = catalog.Table(transaction, catalog.Schema(transaction, schema), table);
	unique_ptr<FunctionData> ordinary, binding;
	entry->GetScanFunction(*connection.context, ordinary);
	auto function = entry->GetScanFunction(*connection.context, binding, ScanReadMode::EarlySelectionLate);
	REQUIRE_FALSE(binding->Equals(*ordinary));
	auto copied = binding->Copy();
	REQUIRE(binding->Equals(*copied));
	ClientConfig::GetConfig(*connection.context).enable_profiler = true;
	TableFilterSet filters;
	filters.PushFilter(ProjectionIndex(2), ExpressionFilter::CreateComparisonFilter(
	                                           ExpressionType::COMPARE_GREATERTHANOREQUALTO, Value::BIGINT(4997)));
	PhysicalPlan plan(BufferManager::GetBufferManager(*db.instance).GetBufferAllocator());
	auto &zero = plan.Make<PhysicalDummyScan>(vector<LogicalType> {}, 1);
	TableFunctionInitInput initialize(copied.get(), vector<column_t> {2, 0, 1},
	                                  zero_output ? vector<idx_t> {} : vector<idx_t> {0, 1, 0}, &filters, nullptr,
	                                  zero_output ? &zero : nullptr);
	auto state = function.init_global(*connection.context, initialize);
	RocksSourceLocal state_local(function.init_local, *connection.context, initialize, state.get());
	TableFunctionInput input(copied.get(), state_local.get(), state.get());
	DataChunk output, retained;
	output.Initialize(BufferManager::GetBufferManager(*db.instance).GetBufferAllocator(),
	                  zero_output
	                      ? vector<LogicalType> {}
	                      : vector<LogicalType> {LogicalType::VARCHAR, LogicalType::BIGINT, LogicalType::VARCHAR});
	idx_t rows = 0;
	vector<int64_t> ids;
	while (true) {
		output.Reset();
		function.function(*connection.context, input, output);
		if (!output.size()) {
			break;
		}
		rows += output.size();
		if (!zero_output) {
			for (idx_t i = 0; i < output.size(); ++i) {
				const auto id = output.GetValue(1, i).GetValue<int64_t>();
				ids.push_back(id);
				REQUIRE(output.GetValue(0, i) == output.GetValue(2, i));
				REQUIRE(output.GetValue(0, i).GetValue<string>() == (id == 1 ? "updated" : "row-4999"));
			}
			if (!retained.ColumnCount()) {
				retained.InitializeEmpty(output.GetTypes());
				retained.Reference(output);
			}
		}
		if (cancel) {
			connection.Interrupt();
			REQUIRE_THROWS_MATCHES(function.function(*connection.context, input, output), std::exception,
			                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("Interrupted")));
			connection.context->ClearInterrupt();
			REQUIRE_THROWS_MATCHES(function.function(*connection.context, input, output), std::exception,
			                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("cannot resume")));
			break;
		}
	}
	REQUIRE(rows == (cancel ? 1 : 2));
	if (!zero_output) {
		REQUIRE(ids == (cancel ? vector<int64_t> {1} : vector<int64_t> {1, 4999}));
	}
	OperatorMetrics observed;
	TableFunctionGetMetricsInput measure(*connection.context, copied.get(), state_local.get(), state.get(), observed);
	function.get_metrics(measure);
	const auto info = observed.GetExtraInfo();
	REQUIRE(info.at("rocks_scan.read_mode") == "early_selection_late");
	REQUIRE(RocksCounter(info, "rocks_scan.stage.candidate_batches") >= (cancel ? 1 : 2));
	if (!cancel) {
		REQUIRE(RocksCounter(info, "rocks_scan.stage.empty_selections") > 0);
	}
	REQUIRE(RocksCounter(info, "rocks_scan.native.output_rows") == (cancel ? 1 : 2));
	REQUIRE(RocksCounter(info, "rocks_scan.native.early_rows_copied") == 0);
	REQUIRE(RocksCounter(info, "rocks_scan.native.late_rows_copied") == 0);
	state_local.reset();
	state.reset();
	copied.reset();
	binding.reset();
	transaction.Statement(*connection.context)->StatementEnd(*connection.context, nullptr);
	connection.Rollback();
	if (!zero_output) {
		REQUIRE(retained.GetValue(0, 0).GetValue<string>() == "updated");
	}
}

TEST_CASE("Original staged binding validates mode evaluator and native typed early columns",
          "[rocks_scan_staged_contract]") {
	bool profiled = true;
	SECTION("measured stages") {
	}
	SECTION("profiling disabled remains unobserved") {
		profiled = false;
	}
	RocksSqlPolicyEnvironment policy;
	policy.Set("1");
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection, "ATTACH " +
	                        SQLString::ToString(TestCreatePath("rocks-staged-contract-" + std::to_string(profiled))) +
	                        " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY,d DOUBLE,s VARCHAR,b BOOLEAN)");
	Execute(connection, "INSERT INTO rocks.main.t VALUES (1,1.5,'a',true),(2,2.5,'b',false),"
	                    "(3,3.5,'c',true),(4,NULL,NULL,true)");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &transaction = catalog.TransactionFor(*connection.context);
	const auto schema = *transaction.Storage().CatalogName(0, "main");
	const auto table = *transaction.Storage().CatalogName(schema, "t");
	auto entry = catalog.Table(transaction, catalog.Schema(transaction, schema), table);
	unique_ptr<FunctionData> binding;
	REQUIRE_THROWS_MATCHES(entry->GetScanFunction(*connection.context, binding, static_cast<ScanReadMode>(255)),
	                       std::exception, ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("mode")));
	auto function = entry->GetScanFunction(*connection.context, binding, ScanReadMode::EarlySelectionLate);
	TableFunctionInitInput missing(binding.get(), vector<column_t> {0}, {}, nullptr);
	REQUIRE_THROWS_MATCHES(
	    function.init_global(*connection.context, missing), std::exception,
	    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("complete native predicate")));
	LogicalGet get(TableIndex(71), BoundTableFunction(function), binding->Copy(),
	               {LogicalType::BIGINT, LogicalType::DOUBLE, LogicalType::VARCHAR, LogicalType::BOOLEAN},
	               {Identifier("id"), Identifier("d"), Identifier("s"), Identifier("b")});
	get.SetColumnIds({ColumnIndex(3), ColumnIndex(2), ColumnIndex(1), ColumnIndex(0)});
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(BoundComparisonExpression::Create(
	    ExpressionType::COMPARE_GREATERTHAN,
	    make_uniq<BoundColumnRefExpression>(LogicalType::DOUBLE, ColumnBinding(TableIndex(71), ProjectionIndex(2))),
	    make_uniq<BoundConstantExpression>(Value::DOUBLE(1.5))));
	function.pushdown_complex_filter(*connection.context, get, get.bind_data.get(), expressions);
	shared_ptr<TableFunctionInfo> facts;
	REQUIRE_FALSE(function.get_scan_work(*connection.context, get, facts));
	TableFilterSet filters;
	filters.PushFilter(ProjectionIndex(0),
	                   ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_EQUAL, Value::BOOLEAN(true)));
	filters.PushFilter(ProjectionIndex(1),
	                   ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_GREATERTHAN, Value("b")));
	filters.PushFilter(ProjectionIndex(2), ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_GREATERTHAN,
	                                                                                Value::DOUBLE(1.5)));
	TableFunctionInitInput initialize(get.bind_data.get(), vector<column_t> {3, 2, 1, 0}, {3, 1, 2}, &filters);
	ClientConfig::GetConfig(*connection.context).enable_profiler = profiled;
	auto state = function.init_global(*connection.context, initialize);
	RocksSourceLocal state_local(function.init_local, *connection.context, initialize, state.get());
	TableFunctionInput input(get.bind_data.get(), state_local.get(), state.get());
	DataChunk output;
	output.Initialize(BufferManager::GetBufferManager(*db.instance).GetBufferAllocator(),
	                  {LogicalType::BIGINT, LogicalType::VARCHAR, LogicalType::DOUBLE});
	function.function(*connection.context, input, output);
	REQUIRE(output.size() == 1);
	REQUIRE(output.GetValue(0, 0).GetValue<int64_t>() == 3);
	REQUIRE(output.GetValue(1, 0).GetValue<string>() == "c");
	REQUIRE(output.GetValue(2, 0).GetValue<double>() == 3.5);
	OperatorMetrics observed;
	TableFunctionGetMetricsInput measure(*connection.context, get.bind_data.get(), state_local.get(), state.get(),
	                                     observed);
	function.get_metrics(measure);
	if (profiled) {
		REQUIRE(observed.GetExtraInfo().at("rocks_scan.read_mode") == "early_selection_late");
	} else {
		REQUIRE(observed.GetExtraInfo().empty());
	}
	auto copy = get.bind_data->Copy();
	TableFunctionInput different(copy.get(), state_local.get(), state.get());
	REQUIRE_THROWS_MATCHES(function.function(*connection.context, different, output), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("initialization lease")));
	REQUIRE_THROWS_MATCHES(function.function(*connection.context, input, output), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("cannot resume")));
	transaction.Statement(*connection.context)->StatementEnd(*connection.context, nullptr);
	connection.Rollback();
}

TEST_CASE("Filtered string output owns a compact lease after its source and reusable output are released",
          "[rocks_scan_compact_output]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto native = domain_detail::CreateHostNativeResources(manager);
	RegisterTestNativeStorage(*db.instance, "rocks_compact_test", native, true);
	Execute(connection, "ATTACH " + SQLString::ToString(TestCreatePath("compact-source-output")) +
	                        " AS rocks (TYPE rocks_compact_test)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY,value VARCHAR)");
	const string text = "chr(20013)||chr(128578)||chr(0)||rpad('x',32768,'x')";
	const auto expected = RunQuery(connection, "SELECT " + text)->Collection().GetValue(0, 0);
	Execute(connection, "INSERT INTO rocks.main.t SELECT i,CASE WHEN i%7=0 THEN NULL WHEN i%8=0 THEN '' ELSE " + text +
	                        " END FROM range(64) r(i)");
	connection.BeginTransaction();
	auto domain = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>().Domain();
	const auto schema = *domain->CaptureSnapshot()->CatalogName(0, "main");
	const auto table = *domain->CaptureSnapshot()->CatalogName(schema, "t");
	connection.Commit();
	FlushBase(*domain, table);
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &transaction = catalog.TransactionFor(*connection.context);
	auto entry = catalog.Table(transaction, catalog.Schema(transaction, schema), table);
	ClientConfig::GetConfig(*connection.context).enable_profiler = true;
	unique_ptr<FunctionData> bind;
	auto function = entry->GetScanFunction(*connection.context, bind);
	TableFilterSet filters;
	filters.PushFilter(ProjectionIndex(0), ExpressionFilter::CreateComparisonFilter(
	                                           ExpressionType::COMPARE_GREATERTHANOREQUALTO, Value::BIGINT(7)));
	filters.PushFilter(ProjectionIndex(0), ExpressionFilter::CreateComparisonFilter(
	                                           ExpressionType::COMPARE_LESSTHANOREQUALTO, Value::BIGINT(9)));
	TableFunctionInitInput initialize(bind.get(), vector<column_t> {0, 1}, vector<idx_t> {}, &filters);
	auto global = function.init_global(*connection.context, initialize);
	RocksSourceLocal local(function.init_local, *connection.context, initialize, global.get());
	DataChunk output, retained;
	output.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR});
	TableFunctionInput input(bind.get(), local.get(), global.get());
	function.function(*connection.context, input, output);
	REQUIRE(output.size() == 3);
	retained.InitializeEmpty(output.GetTypes());
	retained.Reference(output);
	OperatorMetrics metrics;
	TableFunctionGetMetricsInput measure(*connection.context, bind.get(), local.get(), global.get(), metrics);
	function.get_metrics(measure);
	REQUIRE(RocksCounter(metrics.GetExtraInfo(), "rocks_scan.native.scan_rows_copied") == 3);
	const auto compact = RocksCounter(metrics.GetExtraInfo(), "rocks_scan.native.compact_output_reserved_bytes");
	REQUIRE(compact > 0);
	output.Reset();
	function.function(*connection.context, input, output);
	REQUIRE(output.size() == 0);
	local.reset();
	global.reset();
	REQUIRE(retained.GetValue(0, 0) == Value::BIGINT(7));
	REQUIRE(retained.GetValue(1, 0).IsNull());
	REQUIRE(retained.GetValue(1, 1) == Value(""));
	REQUIRE(retained.GetValue(1, 2) == expected);
	const auto retained_memory = manager.GetUsedMemory();
	retained.Destroy();
	const auto released_memory = manager.GetUsedMemory();
	REQUIRE(retained_memory >= released_memory);
	const auto released = retained_memory - released_memory;
	REQUIRE(released >= compact);
	REQUIRE(released < StringValue::Get(expected).size() * 64);
	connection.Rollback();
}

TEST_CASE("Identical cumulative Delta updates omit only unchanged records and retain write fences",
          "[rocks_delta_identical]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection writer(db), old_reader(db), stale(db);
	Execute(writer,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	auto native = domain_detail::CreateHostNativeResources(BufferManager::GetBufferManager(*db.instance));
	RegisterTestNativeStorage(*db.instance, "rocks_identical_test", native, true);
	Execute(writer, "ATTACH " + SQLString::ToString(TestCreatePath("identical-delta")) +
	                    " AS rocks (TYPE rocks_identical_test)");
	Execute(writer, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY,v VARCHAR,n DOUBLE,b BOOLEAN)");
	Execute(writer, "INSERT INTO rocks.main.t VALUES(1,'base',1,true),(2,NULL,NULL,NULL),(3,'',0,false)");
	writer.BeginTransaction();
	auto domain = Catalog::GetCatalog(*writer.context, Identifier("rocks")).Cast<RocksCatalog>().Domain();
	const auto table = *domain->CaptureSnapshot()->CatalogName(*domain->CaptureSnapshot()->CatalogName(0, "main"), "t");
	writer.Commit();
	test_support::FlushBase(*domain, table);
	Execute(writer, "UPDATE rocks.main.t SET v=CASE WHEN id=1 THEN chr(20013)||chr(128578)||chr(0)||rpad('x',8192,'x') "
	                "ELSE v END,n=CASE WHEN id=3 THEN '-0.0'::DOUBLE ELSE n END,b=b");
	auto probe = [&](const string &update) {
		writer.BeginTransaction();
		REQUIRE(RunQuery(writer, "UPDATE rocks.main.t SET " + update)->Collection().GetValue(0, 0) == Value::BIGINT(3));
		auto &storage = Catalog::GetCatalog(*writer.context, Identifier("rocks"))
		                    .Cast<RocksCatalog>()
		                    .TransactionFor(*writer.context)
		                    .Storage();
		auto prepared = storage.PrepareCommit();
		const auto metrics = prepared->Metrics();
		prepared.reset();
		writer.Rollback();
		return metrics;
	};
	const auto identical = probe("v=v,n=n,b=b");
	const auto changed = probe("v=CASE WHEN id=1 THEN v||'!' ELSE v END,n=n,b=b");
	REQUIRE(changed.mutation_count == identical.mutation_count + 1);
	REQUIRE(changed.serialized_bytes > identical.serialized_bytes + 8192);
	auto expected = RunQuery(writer, "SELECT id,v,n,b FROM rocks.main.t ORDER BY id");
	REQUIRE(expected->Collection().GetValue(1, 1).IsNull());
	REQUIRE(expected->Collection().GetValue(1, 2) == Value(""));
	REQUIRE(RunQuery(writer, "SELECT signbit(n) FROM rocks.main.t WHERE id=3")->Collection().GetValue(0, 0) ==
	        Value::BOOLEAN(true));
	old_reader.BeginTransaction();
	EqualStorageColumns(RunQuery(old_reader, "SELECT id,v,n,b FROM rocks.main.t ORDER BY id")->Collection(),
	                    expected->Collection());
	stale.BeginTransaction();
	// Establish the old snapshot before writing so the competing writer can acquire the first-write ticket.
	EqualStorageColumns(RunQuery(stale, "SELECT id,v,n,b FROM rocks.main.t ORDER BY id")->Collection(),
	                    expected->Collection());
	Execute(stale, "UPDATE rocks.main.t SET v='stale' WHERE id=1");
	const auto version = domain->CaptureSnapshot()->Table(table).write_version;
	REQUIRE(RunQuery(writer, "UPDATE rocks.main.t SET v=v,n=n,b=b")->Collection().GetValue(0, 0) == Value::BIGINT(3));
	REQUIRE(domain->CaptureSnapshot()->Table(table).write_version > version);
	auto rejected = stale.Query("COMMIT");
	REQUIRE(rejected->HasError());
	REQUIRE(rejected->GetError().find("table write version changed") != string::npos);
	EqualStorageColumns(RunQuery(writer, "SELECT id,v,n,b FROM rocks.main.t ORDER BY id")->Collection(),
	                    expected->Collection());
	writer.BeginTransaction();
	Execute(writer, "UPDATE rocks.main.t SET v='private' WHERE id=1");
	Execute(writer, "UPDATE rocks.main.t SET v=v WHERE id=1");
	REQUIRE(RunQuery(writer, "SELECT v FROM rocks.main.t WHERE id=1")->Collection().GetValue(0, 0) == Value("private"));
	writer.Rollback();
	Execute(writer, "UPDATE rocks.main.t SET v=v||'!' WHERE id=1");
	EqualStorageColumns(RunQuery(old_reader, "SELECT id,v,n,b FROM rocks.main.t ORDER BY id")->Collection(),
	                    expected->Collection());
	old_reader.Commit();
}

TEST_CASE("Native PK equality access uses original index and preserves complete SQL projections",
          "[rocks_scan_pk_lookup]") {
	for (const bool use_cbo : {false, true}) {
		for (const bool text_key : {false, true}) {
			DBConfig config;
			config.SetOptionByName("allow_unsigned_extensions", true);
			DuckDB db(nullptr, &config);
			Connection connection(db);
			Execute(connection, "LOAD " + SQLString::ToString(TestBuildDirectory() +
			                                                  "/extension/rocksdb/rocksdb.duckdb_extension"));
			// Keep visibility assertions independent of legitimate automatic maintenance conflicts.
			auto native = domain_detail::CreateHostNativeResources(BufferManager::GetBufferManager(*db.instance));
			RegisterTestNativeStorage(*db.instance, "rocks_pk_probe_test", native, true);
			Execute(connection, "ATTACH " +
			                        SQLString::ToString(TestCreatePath(string(text_key ? "pk-sql-text" : "pk-sql-int") +
			                                                           (use_cbo ? "-cbo" : "-rbo"))) +
			                        " AS rocks (TYPE rocks_pk_probe_test)");
			const string key = text_key ? "'key-' || i::VARCHAR" : "i";
			Execute(connection, "CREATE TABLE oracle AS SELECT " + key +
			                        " AS id,CASE WHEN i%13=0 THEN NULL ELSE rpad(i::VARCHAR,64,'x') END AS value "
			                        "FROM range(32768) r(i)");
			Execute(connection, "CREATE TABLE rocks.main.t(id " + string(text_key ? "VARCHAR" : "BIGINT") +
			                        " PRIMARY KEY,value VARCHAR)");
			for (idx_t first = 0; first < 32768; first += 1024) {
				Execute(connection,
				        "INSERT INTO rocks.main.t SELECT * FROM oracle LIMIT 1024 OFFSET " + std::to_string(first));
			}
			Execute(connection,
			        string("SET debug_enable_cbo=") + (use_cbo ? "true" : "false") + "; SET debug_cbo_budget=100000");
			Execute(connection, "SET enable_profiling='no_output'");
			for (const string &projection : {string("id,value"), string("value,id,value"), string("count(*)")}) {
				for (const idx_t id : {idx_t(17), idx_t(13), idx_t(40000)}) {
					const string literal =
					    text_key ? SQLString::ToString("key-" + std::to_string(id)) : std::to_string(id);
					const auto suffix = " WHERE id=" + literal;
					auto expected = RunQuery(connection, "SELECT " + projection + " FROM oracle" + suffix);
					auto actual = RunQuery(connection, "SELECT " + projection + " FROM rocks.main.t" + suffix);
					EqualStorageColumns(actual->Collection(), expected->Collection());
					const auto metrics = RocksProfile(connection);
					INFO("PK projection=" << projection << " key=" << literal);
					if (id != 40000) {
						REQUIRE(metrics.at("rocks_scan.read_mode") == "pk_lookup");
					}
					if (metrics.at("rocks_scan.read_mode") == "pk_lookup") {
						REQUIRE(RocksCounter(metrics, "rocks_scan.native.primary_lookup_requests") == 1);
						REQUIRE(RocksCounter(metrics, "rocks_scan.native.filter_input_rows") <= 1);
					}
				}
			}
			auto literal = [&](idx_t id) {
				return text_key ? SQLString::ToString("key-" + std::to_string(id)) : std::to_string(id);
			};
			string list;
			for (idx_t key_index = 0; key_index < 128; ++key_index) {
				list += (key_index ? "," : "") + literal(key_index);
			}
			list += "," + literal(17) + "," + literal(40000);
			const auto runtime_suffix = " WHERE id IN (" + list + ") ORDER BY id";
			for (const bool external : {false, true}) {
				if (external) {
					connection.BeginTransaction();
					auto domain = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>().Domain();
					connection.Commit();
					auto view = domain->CaptureSnapshot();
					const auto schema = *view->CatalogName(0, "main");
					const auto table = *view->CatalogName(schema, "t");
					test_support::FlushBase(*domain, table);
				}
				for (const string &residual : {string(), string(" AND value LIKE '17%'")}) {
					const auto predicate = " WHERE (id=" + literal(17) + " OR id=" + literal(19) +
					                       " OR id=" + literal(17) + " OR id=" + literal(40000) + ")" + residual;
					auto expected = RunQuery(connection, "SELECT id,value FROM oracle" + predicate + " ORDER BY id");
					auto actual =
					    RunQuery(connection, "SELECT id,value FROM rocks.main.t" + predicate + " ORDER BY id");
					EqualStorageColumns(actual->Collection(), expected->Collection());
					const auto metrics = RocksProfile(connection);
					INFO(predicate);
					INFO(QueryProfiler::Get(*connection.context).RenderProfile("json"));
					INFO("CBO=" << use_cbo << " text key=" << text_key);
					if (!use_cbo) {
						REQUIRE(metrics.at("rocks_scan.read_mode") == "pk_lookup");
					}
					if (metrics.at("rocks_scan.read_mode") == "pk_lookup") {
						REQUIRE(RocksCounter(metrics, "rocks_scan.native.filter_input_rows") == 2);
						REQUIRE(RocksCounter(metrics, "rocks_scan.native.primary_lookup_requests") == 3);
						REQUIRE(RocksCounter(metrics, "rocks_scan.native.primary_lookup_batches") == 1);
						REQUIRE(RocksCounter(metrics, "rocks_scan.lookup.base_ranges") == 1);
					}
				}
				auto expected = RunQuery(connection, "SELECT id,value FROM oracle" + runtime_suffix);
				auto actual = RunQuery(connection, "SELECT id,value FROM rocks.main.t" + runtime_suffix);
				EqualStorageColumns(actual->Collection(), expected->Collection());
				const auto metrics = RocksProfile(connection);
				INFO("IN with runtime filters: CBO=" << use_cbo << " text=" << text_key << " external=" << external);
				if (!use_cbo && !text_key && !external) {
					REQUIRE(metrics.at("rocks_scan.read_mode") == "pk_lookup");
				}
				if (metrics.at("rocks_scan.read_mode") == "pk_lookup") {
					REQUIRE(RocksCounter(metrics, "rocks_scan.native.primary_lookup_requests") == 129);
					REQUIRE(RocksCounter(metrics, "rocks_scan.native.primary_lookup_batches") == 1);
					REQUIRE(RocksCounter(metrics, "rocks_scan.native.filter_input_rows") == 128);
					REQUIRE(RocksCounter(metrics, "rocks_scan.native.filter_ns") > 0);
					REQUIRE(metrics.find("rocks_scan.native.full_publish_ns") == metrics.end());
					REQUIRE(RocksCounter(metrics, "rocks_scan.lookup.runtime_filter_columns") == 1);
					REQUIRE(RocksCounter(metrics, "rocks_scan.lookup.runtime_filter_metadata_reserved_bytes") > 0);
				}
				const auto nullable_suffix = " WHERE id IN (" + list + ",NULL) ORDER BY id";
				expected = RunQuery(connection, "SELECT id,value FROM oracle" + nullable_suffix);
				actual = RunQuery(connection, "SELECT id,value FROM rocks.main.t" + nullable_suffix);
				EqualStorageColumns(actual->Collection(), expected->Collection());
				const auto nullable_metrics = RocksProfile(connection);
				if (!use_cbo && !text_key && !external) {
					REQUIRE(nullable_metrics.at("rocks_scan.read_mode") == "pk_lookup");
				}
				if (nullable_metrics.at("rocks_scan.read_mode") == "pk_lookup") {
					REQUIRE(RocksCounter(nullable_metrics, "rocks_scan.native.primary_lookup_requests") == 129);
					REQUIRE(RocksCounter(nullable_metrics, "rocks_scan.native.primary_lookup_batches") == 1);
					REQUIRE(RocksCounter(nullable_metrics, "rocks_scan.lookup.runtime_filter_columns") == 1);
				}
			}
			Execute(connection, "PREPARE pkm AS SELECT id,value FROM rocks.main.t WHERE id=$1 OR id=$2 ORDER BY id");
			for (const idx_t second : {idx_t(19), idx_t(17), idx_t(40000)}) {
				auto actual = RunQuery(connection, "EXECUTE pkm(" + literal(17) + "," + literal(second) + ")");
				auto expected = RunQuery(connection, "SELECT id,value FROM oracle WHERE id=" + literal(17) +
				                                         " OR id=" + literal(second) + " ORDER BY id");
				EqualStorageColumns(actual->Collection(), expected->Collection());
			}
			Execute(connection, "PREPARE pkp AS SELECT value FROM rocks.main.t WHERE id=$1");
			for (const idx_t id : {idx_t(17), idx_t(13), idx_t(40000), idx_t(17)}) {
				const string literal = text_key ? SQLString::ToString("key-" + std::to_string(id)) : std::to_string(id);
				auto actual = RunQuery(connection, "EXECUTE pkp(" + literal + ")");
				auto expected = RunQuery(connection, "SELECT value FROM oracle WHERE id=" + literal);
				EqualStorageColumns(actual->Collection(), expected->Collection());
			}
			const string existing = text_key ? "'key-17'" : "17";
			connection.BeginTransaction();
			const string replacement = "chr(20013) || chr(128578) || rpad('x',8192,'x')";
			Execute(connection, "UPDATE rocks.main.t SET value=" + replacement + " WHERE id=" + existing);
			auto private_expected = RunQuery(connection, "SELECT " + replacement + " AS value");
			auto private_actual = RunQuery(connection, "SELECT value FROM rocks.main.t WHERE id=" + existing);
			EqualStorageColumns(private_actual->Collection(), private_expected->Collection());
			auto multi_private = RunQuery(connection, "SELECT id,value FROM rocks.main.t WHERE id=" + existing +
			                                              " OR id=" + literal(19) + " ORDER BY id");
			auto multi_expected = RunQuery(connection, "SELECT id,CASE WHEN id=" + existing + " THEN " + replacement +
			                                               " ELSE value END AS value FROM oracle WHERE id=" + existing +
			                                               " OR id=" + literal(19) + " ORDER BY id");
			EqualStorageColumns(multi_private->Collection(), multi_expected->Collection());
			EqualStorageColumns(
			    RunQuery(connection, "SELECT id,value FROM rocks.main.t" + runtime_suffix)->Collection(),
			    RunQuery(connection, "SELECT id,CASE WHEN id=" + existing + " THEN " + replacement +
			                             " ELSE value END AS value FROM oracle" + runtime_suffix)
			        ->Collection());
			connection.Rollback();
			EqualStorageColumns(
			    RunQuery(connection, "SELECT value FROM rocks.main.t WHERE id=" + existing)->Collection(),
			    RunQuery(connection, "SELECT value FROM oracle WHERE id=" + existing)->Collection());
			if (text_key) {
				for (const string &literal : {string("''"), string("chr(0)"), string("rpad('k',2048,'x')")}) {
					auto expected = RunQuery(connection, "SELECT id,value FROM oracle WHERE id=" + literal);
					auto actual = RunQuery(connection, "SELECT id,value FROM rocks.main.t WHERE id=" + literal);
					EqualStorageColumns(RunQuery(connection, "SELECT id,value FROM rocks.main.t WHERE id=" + existing +
					                                             " OR id=" + literal + " ORDER BY id")
					                        ->Collection(),
					                    RunQuery(connection, "SELECT id,value FROM oracle WHERE id=" + existing +
					                                             " OR id=" + literal + " ORDER BY id")
					                        ->Collection());
					EqualStorageColumns(actual->Collection(), expected->Collection());
				}
			}
			Connection old_reader(db);
			Execute(old_reader,
			        string("SET debug_enable_cbo=") + (use_cbo ? "true" : "false") + "; SET debug_cbo_budget=100000");
			old_reader.BeginTransaction();
			auto retained_old = RunQuery(old_reader, "SELECT value FROM rocks.main.t WHERE id=" + existing);
			auto retained_set = RunQuery(old_reader, "SELECT id,value FROM rocks.main.t" + runtime_suffix);
			Execute(connection, "UPDATE rocks.main.t SET value=" + replacement + " WHERE id=" + existing);
			EqualStorageColumns(
			    RunQuery(connection, "SELECT value FROM rocks.main.t WHERE id=" + existing)->Collection(),
			    private_expected->Collection());
			Execute(connection, "DELETE FROM rocks.main.t WHERE id=" + existing);
			REQUIRE(RunQuery(connection, "SELECT value FROM rocks.main.t WHERE id=" + existing)->RowCount() == 0);
			EqualStorageColumns(
			    RunQuery(old_reader, "SELECT id,value FROM rocks.main.t" + runtime_suffix)->Collection(),
			    retained_set->Collection());
			EqualStorageColumns(
			    RunQuery(old_reader, "SELECT value FROM rocks.main.t WHERE id=" + existing)->Collection(),
			    retained_old->Collection());
			Execute(connection, "INSERT INTO rocks.main.t VALUES(" + existing + "," + replacement + ")");
			EqualStorageColumns(
			    RunQuery(old_reader, "SELECT id,value FROM rocks.main.t" + runtime_suffix)->Collection(),
			    retained_set->Collection());
			EqualStorageColumns(
			    RunQuery(connection, "SELECT value FROM rocks.main.t WHERE id=" + existing)->Collection(),
			    private_expected->Collection());
			EqualStorageColumns(
			    RunQuery(old_reader, "SELECT value FROM rocks.main.t WHERE id=" + existing)->Collection(),
			    retained_old->Collection());
			old_reader.Commit();
			Execute(connection, "SET debug_enable_cbo=false");
			REQUIRE(RunQuery(connection, "SELECT value FROM rocks.main.t WHERE id=" + existing)->RowCount() == 1);
			REQUIRE(RocksProfile(connection).at("rocks_scan.read_mode") == "pk_lookup");
			RunQuery(connection, "SELECT count(*) FROM rocks.main.t WHERE length(value)>12");
			REQUIRE(RocksProfile(connection).at("rocks_scan.read_mode") == "full");
		}
	}
}

static void SeedTwoTabletLookup(DuckDB &db, Connection &connection, idx_t first_tablet_rows = 1) {
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY,value VARCHAR)");
	connection.BeginTransaction();
	{
		auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
		auto &native = catalog.TransactionFor(*connection.context);
		native.SetReadWrite();
		auto &storage = native.Storage();
		storage.BeginStatement();
		const auto table = ReplaceEmptyTableTablets(storage, {1, 2});
		for (TabletId tablet : {TabletId(1), TabletId(2)}) {
			const auto count = tablet == 1 ? first_tablet_rows : 1;
			DataChunk rows;
			rows.Initialize(BufferManager::GetBufferManager(*db.instance).GetBufferAllocator(),
			                {LogicalType::BIGINT, LogicalType::VARCHAR}, count);
			{
				auto keys = FlatVector::Writer<int64_t>(rows.data[0], count);
				keys.WriteValue(tablet == 1 ? 2 : 1);
				for (idx_t i = 1; i < count; ++i) {
					keys.WriteValue(1000 + int64_t(i));
				}
			}
			{
				auto values = FlatVector::Writer<string_t>(rows.data[1], count);
				if (tablet == 1) {
					for (idx_t i = 0; i < count; ++i) {
						values.WriteNull();
					}
				} else {
					auto text = string("retained-");
					text.resize(8192, 'z');
					values.WriteValue(string_t(text));
				}
			}
			storage.Stage(table, tablet, MutationKind::INSERT, rows, test_support::BOTH);
		}
		storage.FinishStatement();
	}
	connection.Commit();
}

static vector<unique_ptr<DataChunk>> ReadTwoTabletLookup(DuckDB &db, Connection &connection, TableFunction &function,
                                                         LogicalGet &get, OperatorMetrics &observed) {
	ClientConfig::GetConfig(*connection.context).enable_profiler = true;
	TableFunctionInitInput initialize(get.bind_data.get(), vector<column_t> {0, 1}, {}, &get.table_filters);
	auto global = function.init_global(*connection.context, initialize);
	RocksSourceLocal local(function.init_local, *connection.context, initialize, global.get());
	TableFunctionInput input(get.bind_data.get(), local.get(), global.get());
	DataChunk output;
	output.Initialize(BufferManager::GetBufferManager(*db.instance).GetBufferAllocator(),
	                  {LogicalType::BIGINT, LogicalType::VARCHAR});
	vector<unique_ptr<DataChunk>> retained;
	while (true) {
		function.function(*connection.context, input, output);
		if (!output.size()) {
			break;
		}
		REQUIRE(output.size() == 1);
		auto row = make_uniq<DataChunk>();
		row->InitializeEmpty(output.GetTypes());
		row->Reference(output);
		retained.push_back(std::move(row));
	}

	TableFunctionGetMetricsInput measure(*connection.context, get.bind_data.get(), local.get(), global.get(), observed);
	function.get_metrics(measure);
	local.reset();
	global.reset();
	return retained;
}

TEST_CASE("PK batches read only matching tablet pages across Base flush and Delta updates",
          "[rocks_lookup_tablet_work]") {
	bool multiple_ranges = false;
	SECTION("default Delta ranges") {
	}
	SECTION("one primary page spans three Delta ranges") {
		multiple_ranges = true;
	}
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	auto native = domain_detail::CreateHostNativeResources(BufferManager::GetBufferManager(*db.instance));
	RegisterTestNativeStorage(*db.instance, "rocks_lookup_work", native, true, nullptr, multiple_ranges ? 128 : 0);
	const auto path = TestCreatePath(multiple_ranges ? "lookup-multiple-ranges" : "lookup-tablet-work");
	Execute(connection, "ATTACH " + SQLString::ToString(path) + " AS rocks (TYPE rocks_lookup_work)");
	SeedTwoTabletLookup(db, connection, multiple_ranges ? 257 : 1);
	connection.BeginTransaction();
	auto domain = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>().Domain();
	connection.Commit();
	auto old = domain->CaptureSnapshot();
	const auto table = old->CatalogName(old->CatalogName(0, "main").value(), "t").value();
	Execute(connection, "SET debug_enable_cbo=false");
	auto check = [&](bool changed) {
		connection.BeginTransaction();
		auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
		auto &transaction = catalog.TransactionFor(*connection.context);
		const auto schema = *transaction.Storage().CatalogName(0, "main");
		auto entry = catalog.Table(transaction, catalog.Schema(transaction, schema), table);
		unique_ptr<FunctionData> binding;
		auto function = entry->GetScanFunction(*connection.context, binding);
		LogicalGet get(TableIndex(74), BoundTableFunction(function), binding->Copy(),
		               {LogicalType::BIGINT, LogicalType::VARCHAR}, {Identifier("id"), Identifier("value")});
		get.SetColumnIds({ColumnIndex(0), ColumnIndex(1)});
		get.ResolveOperatorTypes();
		get.table_filters.PushFilter(
		    ProjectionIndex(0),
		    make_uniq<ExpressionFilter>(ExpressionFilter::CreateInExpression(
		        make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 0),
		        vector<Value> {Value::BIGINT(1), Value::BIGINT(2), Value::BIGINT(1), Value::BIGINT(99)})));
		shared_ptr<TableFunctionInfo> facts;
		auto lookup = function.get_lookup_scan(*connection.context, get, facts);
		REQUIRE(lookup);
		REQUIRE(lookup->work.index_gets == 6);
		REQUIRE(lookup->work.base_gets == 12);
		REQUIRE(lookup->work.delta_gets == (multiple_ranges ? 12 : 6));
		REQUIRE((lookup->work.delta_bytes > 0) == changed);
		lookup->Bind(*connection.context, get);
		OperatorMetrics observed;
		auto retained = ReadTwoTabletLookup(db, connection, function, get, observed);
		REQUIRE(retained.size() == 2);
		const auto &info = observed.GetExtraInfo();
		REQUIRE(RocksCounter(info, "rocks_scan.native.primary_lookup_requests") == 6);
		REQUIRE(RocksCounter(info, "rocks_scan.native.primary_lookup_batches") == 2);
		REQUIRE(RocksCounter(info, "rocks_scan.lookup.base_decoded_pages") == 4);
		REQUIRE(RocksCounter(info, "rocks_scan.lookup.delta_ranges") == (multiple_ranges ? 4 : 2));
		REQUIRE(RocksCounter(info, "rocks_scan.lookup.delta_records") == (changed ? 1 : 0));
		transaction.Statement(*connection.context)->StatementEnd(*connection.context, nullptr);
		connection.Rollback();
		auto actual = RunQuery(connection, "SELECT id,value FROM rocks.main.t WHERE id IN (1,2,1,99) ORDER BY id");
		REQUIRE(actual->RowCount() == 2);
		REQUIRE(actual->Collection().GetValue(0, 0) == Value::BIGINT(1));
		auto expected = string("retained-");
		expected.resize(8192, 'z');
		REQUIRE(actual->Collection().GetValue(1, 0) == Value(expected));
		REQUIRE(actual->Collection().GetValue(0, 1) == Value::BIGINT(2));
		if (changed) {
			REQUIRE(actual->Collection().GetValue(1, 1) == Value("changed"));
		} else {
			REQUIRE(actual->Collection().GetValue(1, 1).IsNull());
		}

		for (idx_t row = 0; row < 2; ++row) {
			for (idx_t col = 0; col < 2; ++col) {
				REQUIRE(Value::NotDistinctFrom(retained[1 - row]->GetValue(col, 0),
				                               actual->Collection().GetValue(col, row)));
			}
		}
	};
	REQUIRE(old->GetPendingBaseBytes(table) > 0);
	check(false);
	for (TabletId tablet : {TabletId(1), TabletId(2)}) {
		test_support::FlushBase(*domain, table, tablet);
	}
	REQUIRE(domain->CaptureSnapshot()->GetPendingBaseBytes(table) == 0);
	check(false);
	Execute(connection, "UPDATE rocks.main.t SET value='changed' WHERE id=2");
	check(true);
	REQUIRE(old->Read(table, 1, 1, 0, 1, test_support::VALUE_ONLY).data.GetValue(0, 0).IsNull());
}

TEST_CASE("Frozen PK source rejects changed filters and owns retained string outputs",
          "[rocks_scan_pk_lookup_frozen]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection,
	        "ATTACH " + SQLString::ToString(TestCreatePath("pk-frozen-source")) + " AS rocks (TYPE rocksdb)");
	SeedTwoTabletLookup(db, connection);
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &transaction = catalog.TransactionFor(*connection.context);
	const auto schema = *transaction.Storage().CatalogName(0, "main");
	const auto table = *transaction.Storage().CatalogName(schema, "t");
	auto entry = catalog.Table(transaction, catalog.Schema(transaction, schema), table);
	unique_ptr<FunctionData> binding;
	auto function = entry->GetScanFunction(*connection.context, binding);
	REQUIRE(function.get_lookup_scan);
	auto ordinary_only = function;
	ordinary_only.get_lookup_scan = nullptr;
	REQUIRE_FALSE(ordinary_only == function);
	LogicalGet get(TableIndex(73), BoundTableFunction(function), binding->Copy(),
	               {LogicalType::BIGINT, LogicalType::VARCHAR}, {Identifier("id"), Identifier("value")});
	get.SetColumnIds({ColumnIndex(0), ColumnIndex(1)});
	get.ResolveOperatorTypes();
	auto set_key = [&](int64_t key) {
		get.table_filters.ClearFilters();
		get.table_filters.PushFilter(ProjectionIndex(0), ExpressionFilter::CreateComparisonFilter(
		                                                     ExpressionType::COMPARE_EQUAL, Value::BIGINT(key)));
	};
	{
		auto view = catalog.Domain()->CaptureSnapshot();
		Vector keys(LogicalType::BIGINT, 1);
		keys.Reference(Value::BIGINT(1), count_t(1));
		ReadRequestOptions options;
		options.max_workspace_bytes = 300 * 1024;
		REQUIRE_THROWS(view->LookupColumns(table, 2, keys, {}, options));
		options.lookup_all_values_when_projection_empty = false;
		auto primary_only = view->LookupColumns(table, 2, keys, {}, options);
		REQUIRE(primary_only.projection.empty());
		REQUIRE(primary_only.batch.ColumnCount() == 1);
		REQUIRE(primary_only.batch.size() == 1);
		REQUIRE(primary_only.batch.GetValue(0, 0) == Value::BIGINT(1));
	}
	{
		auto transformed = ExpressionFilter::CreateSelectivityOptionalFilter(
		    ExpressionFilter::CreateInExpression(make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 0),
		                                         vector<Value> {Value::BIGINT(1), Value::BIGINT(2)}),
		    LogicalType::BIGINT, SelectivityOptionalFilterType::IN_FILTER);
		transformed->expr->Cast<BoundFunctionExpression>().GetChildrenMutable()[0] =
		    make_uniq<BoundConstantExpression>(Value::BIGINT(1));
		get.table_filters.ClearFilters();
		get.table_filters.PushFilter(ProjectionIndex(0), std::move(transformed));
		shared_ptr<TableFunctionInfo> transformed_facts;
		REQUIRE_FALSE(function.get_lookup_scan(*connection.context, get, transformed_facts));
	}
	{
		get.dynamic_filters = make_shared_ptr<DynamicTableFilterSet>();
		get.table_filters.ClearFilters();
		shared_ptr<TableFunctionInfo> dynamic_facts;
		REQUIRE_FALSE(function.get_lookup_scan(*connection.context, get, dynamic_facts));
		set_key(1);
		REQUIRE(function.get_lookup_scan(*connection.context, get, dynamic_facts));
		get.dynamic_filters.reset();
	}
	{
		get.table_filters.ClearFilters();
		get.table_filters.PushFilter(ProjectionIndex(0),
		                             make_uniq<ExpressionFilter>(ExpressionFilter::CreateInExpression(
		                                 make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 0),
		                                 vector<Value> {Value::BIGINT(1), Value::BIGINT(2), Value::BIGINT(1)})));
		shared_ptr<TableFunctionInfo> multi_facts;
		auto multi = function.get_lookup_scan(*connection.context, get, multi_facts);
		REQUIRE(multi);
		REQUIRE(multi->work.index_gets == 4);
		REQUIRE(multi->work.index_bytes == 64);
		multi->Bind(*connection.context, get);
		OperatorMetrics observed;
		auto retained = ReadTwoTabletLookup(db,connection,function,get,observed);
		REQUIRE(RocksCounter(observed.GetExtraInfo(), "rocks_scan.native.primary_lookup_requests") == 4);
		REQUIRE(retained.size() == 2);
		REQUIRE(retained[0]->GetValue(0, 0) == Value::BIGINT(2));
		REQUIRE(retained[0]->GetValue(1, 0).IsNull());
		REQUIRE(retained[1]->GetValue(0, 0) == Value::BIGINT(1));
		auto text = string("retained-");
		text.resize(8192, 'z');
		REQUIRE(retained[1]->GetValue(1, 0) == Value(text));
		get.bind_data = binding->Copy();
	}
	set_key(1);
	shared_ptr<TableFunctionInfo> facts;
	auto frozen = function.get_lookup_scan(*connection.context, get, facts);
	REQUIRE(frozen);
	REQUIRE(frozen->work.index_gets == 2);
	set_key(2);
	REQUIRE_THROWS_MATCHES(frozen->Bind(*connection.context, get), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("frozen plan")));
	set_key(1);
	get.projection_ids = {ProjectionIndex(1)};
	REQUIRE_THROWS_MATCHES(frozen->Bind(*connection.context, get), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("frozen plan")));
	get.projection_ids.clear();
	frozen->Bind(*connection.context, get);
	REQUIRE_FALSE(binding->Equals(*get.bind_data));
	REQUIRE_FALSE(function.get_lookup_scan(*connection.context, get, facts));
	ClientConfig::GetConfig(*connection.context).enable_profiler = true;
	TableFunctionInitInput initialize(get.bind_data.get(), vector<column_t> {0, 1}, {}, &get.table_filters);
	auto global = function.init_global(*connection.context, initialize);
	RocksSourceLocal local(function.init_local, *connection.context, initialize, global.get());
	TableFunctionInput input(get.bind_data.get(), local.get(), global.get());
	DataChunk output;
	output.Initialize(BufferManager::GetBufferManager(*db.instance).GetBufferAllocator(),
	                  {LogicalType::BIGINT, LogicalType::VARCHAR});
	function.function(*connection.context, input, output);
	REQUIRE(output.size() == 1);
	OperatorMetrics observed;
	TableFunctionGetMetricsInput measure(*connection.context, get.bind_data.get(), local.get(), global.get(), observed);
	function.get_metrics(measure);
	REQUIRE(RocksCounter(observed.GetExtraInfo(), "rocks_scan.native.primary_lookup_requests") == 2);

	DataChunk retained;
	retained.InitializeEmpty(output.GetTypes());
	retained.Reference(output);
	output.Reset();
	REQUIRE(retained.data[0].size() == 1);
	REQUIRE(retained.data[1].size() == 1);
	function.function(*connection.context, input, output);
	REQUIRE(output.size() == 0);
	local.reset();
	global.reset();
	REQUIRE(retained.data[0].size() == 1);
	REQUIRE(retained.data[1].size() == 1);
	REQUIRE(retained.GetValue(0, 0) == Value::BIGINT(1));
	auto expected = string("retained-");
	expected.resize(8192, 'z');
	REQUIRE(retained.GetValue(1, 0) == Value(expected));
	auto failed_global = function.init_global(*connection.context, initialize);
	RocksSourceLocal failed_local(function.init_local, *connection.context, initialize, failed_global.get());
	TableFunctionInput failed_input(get.bind_data.get(), failed_local.get(), failed_global.get());
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto original_limit = manager.GetMaxMemory();
	try {
		manager.SetMemoryLimit(manager.GetUsedMemory() + 32768);
		REQUIRE_THROWS(function.function(*connection.context, failed_input, output));
	} catch (...) {
		manager.SetMemoryLimit(original_limit);
		throw;
	}
	manager.SetMemoryLimit(original_limit);
	REQUIRE_THROWS_MATCHES(function.function(*connection.context, failed_input, output), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("cannot resume")));
	REQUIRE(retained.GetValue(1, 0) == Value(expected));
	failed_local.reset();
	failed_global.reset();
	transaction.Statement(*connection.context)->StatementEnd(*connection.context, nullptr);
	connection.Rollback();
}

namespace {
void CheckRocksScanSource(Connection &connection, PhysicalPlan &physical, const string &mode,
                          const vector<Value> &expected) {
	auto sources = physical.Root().GetSources();
	REQUIRE(sources.size() == 1);
	auto &source = sources[0].get().Cast<PhysicalTableScan>();
	TableFunctionInitInput start(source.bind_data.get(), source.column_ids, source.projection_ids,
	                             source.table_filters.get(), nullptr, &source);
	auto execution = source.function.init_global(*connection.context, start);
	RocksSourceLocal execution_local(source.function.init_local, *connection.context, start, execution.get());
	TableFunctionInput read(source.bind_data.get(), execution_local.get(), execution.get());
	DataChunk result;
	result.Initialize(BufferManager::GetBufferManager(*connection.context).GetBufferAllocator(), source.GetTypes());
	source.function.function(*connection.context, read, result);
	REQUIRE(result.size() == (expected.empty() ? 0 : 1));
	if (!expected.empty()) {
		REQUIRE(result.ColumnCount() == expected.size());
		for (idx_t i = 0; i < result.ColumnCount(); ++i) {
			const auto input_index = source.projection_ids.empty() ? i : source.projection_ids[i];
			const auto logical_column = source.column_ids[input_index].GetPrimaryIndex();
			REQUIRE(logical_column < expected.size());
			REQUIRE(Value::NotDistinctFrom(result.GetValue(i, 0), expected[logical_column]));
		}
		source.function.function(*connection.context, read, result);
		REQUIRE(result.size() == 0);
	}
	OperatorMetrics observation;
	TableFunctionGetMetricsInput sample(*connection.context, source.bind_data.get(), execution_local.get(),
	                                    execution.get(), observation);
	source.function.get_metrics(sample);
	const auto &metrics = observation.GetExtraInfo();
	REQUIRE(metrics.at("rocks_scan.read_mode") == mode);
	if (mode == "pk_lookup") {
		REQUIRE(RocksCounter(metrics, "rocks_scan.native.primary_lookup_requests") == 1);
		REQUIRE(RocksCounter(metrics, "rocks_scan.native.filter_input_rows") <= 1);
	}
}
} // namespace

TEST_CASE("Rocks static key diagnostics distinguish scan rewrite eligibility from physical costs",
          "[.][rocks_pk_cbo_diagnostic]") {
	const bool full = FileSystem::GetEnvVariable("DUCKDB_ROCKS_CBO_PROBE_FULL") == "1";
	const auto source = FileSystem::GetEnvVariable("DUCKDB_ROCKS_CBO_PROBE_DATABASE");
	const auto proof = FileSystem::GetEnvVariable("DUCKDB_ROCKS_BASE_SCALE_PROOF");
	REQUIRE_FALSE(source.empty());
	REQUIRE_FALSE(proof.empty());
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection, "SET threads=1");
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection, "ATTACH " + SQLString::ToString(source) + " AS rocks (TYPE rocksdb, READ_ONLY)");
	auto &context = *connection.context;
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto output = fs.OpenFile(proof + ".pk_cbo_candidates.csv",
	                          FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
	auto filters =
	    fs.OpenFile(proof + ".pk_cbo_filters.txt", FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
	string header = "query,event,expression,count,detail,cost,index_gets,base_gets,base_bytes\n";
	fs.Write(*output, header.data(), header.size(), 0);
	idx_t query = 0;
	auto describe = [&](const string &label, const Expression &expression) {
		auto text = std::to_string(query) + " " + label +
		            " class=" + std::to_string(idx_t(expression.GetExpressionClass())) +
		            " type=" + std::to_string(idx_t(expression.GetExpressionType())) +
		            " throws=" + std::to_string(expression.CanThrow()) +
		            " volatile=" + std::to_string(expression.IsVolatile()) +
		            " consistent=" + std::to_string(expression.IsConsistent()) +
		            " optional=" + std::to_string(ExpressionFilter::IsRootOptionalExpression(expression)) +
		            " native_in=" + std::to_string(ExpressionFilter::IsNativeInFilter(expression)) + " " +
		            expression.ToString() + "\n";
		fs.Write(*filters, text.data(), text.size(), fs.GetFileSize(*filters));
	};
	auto write = [&](const string &event, idx_t expression, idx_t count, idx_t detail, double cost,
	                 optional_ptr<const TableScanWork> work = nullptr) {
		auto line = std::to_string(query) + "," + event + "," + std::to_string(expression) + "," +
		            std::to_string(count) + "," + std::to_string(detail) + "," + std::to_string(cost) + "," +
		            std::to_string(work ? work->index_gets : 0) + "," + std::to_string(work ? work->base_gets : 0) +
		            "," + std::to_string(work ? work->base_bytes : 0) + "\n";
		fs.Write(*output, line.data(), line.size(), fs.GetFileSize(*output));
	};
	string keys;
	for (idx_t key = 0; key < 128; ++key) {
		keys += (key ? "," : "") + std::to_string(key);
	}
	const vector<string> predicates {"id=13 OR id=17 OR id=19 OR id=17 OR id=40000", "id IN (" + keys + ",17,40000)",
	                                 "id=17", "length(value)>62"};
	connection.BeginTransaction();
	for (const auto &predicate : predicates) {
		Parser parser(context);
		parser.ParseQuery((full ? "SELECT count(*),count(value),sum(length(value))" : "SELECT id,value") +
		                  string(" FROM rocks.main.t WHERE ") + predicate);
		Planner planner(context);
		planner.CreatePlan(std::move(parser.statements[0]));
		auto plan = full ? std::move(planner.plan) : std::move(planner.plan->children.at(0));
		if (!full) {
			REQUIRE(plan->type == LogicalOperatorType::LOGICAL_FILTER);
			REQUIRE(plan->children.at(0)->type == LogicalOperatorType::LOGICAL_GET);
		}
		Optimizer optimizer(*planner.binder, context);
		SearchBudget budget(context, 100000);
		plan = NativeRuleAdapter::NormalizeInput(optimizer, std::move(plan), budget);
		plan->ResolveOperatorTypes();
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(plan));
		NativeRuleRegistry registry;
		if (full) {
			RegisterNativeRowNumberRules(registry);
			RegisterNativeAggregateRules(registry);
			RegisterNativeSetOperationRules(registry);
			RegisterNativeJoinRules(registry);
			RegisterNativeTopNRules(registry);
		}
		const auto scan_rule = registry.GetRuleCount();
		RegisterNativeScanRules(registry);
		if (full) {
			RegisterNativeFilterRules(registry);
			RegisterNativeCompressionRules(registry);
			RegisterNativePartitionedExecutionRules(registry);
			RegisterNativeCommonSubExpressionRules(registry);
		}
		NativeStatisticsProvider statistics(context, memo, budget);
		NativeRuleSearch rules(optimizer, memo, budget, registry, nullopt, statistics);
		PhysicalSearchSession provider(context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEngine engine(memo, statistics, budget, provider, full, 100000, full ? &rules : nullptr);
		SearchResult result;
		if (full) {
			const vector<SearchStage> stages {{SearchStageId(0), vector<RuleId> {}, 4096}, {SearchStageId(1)}};
			SearchEnvironment environment;
			environment.resources.memory_limit_bytes =
			    MinValue(environment.resources.memory_limit_bytes,
			             double(BufferManager::GetBufferManager(context).GetMaxMemory()));
			environment.resources.max_threads = 1;
			engine.CreateIncumbent(root, required, environment, stages[0].id);
			result = engine.OptimizeStages(root, required, stages, environment);
		} else {
			auto status = rules.ApplyRule(memo.GetRepresentativeExpressionId(root), RuleId(0));
			write("status", 0, idx_t(status), 0, 0);
			result = engine.Optimize(root, required);
		}
		REQUIRE(result.best);
		write("search", result.best->expression.index, idx_t(result.outcome), budget.GetConsumedWork(),
		      result.best->cost.total);
		for (const auto &trigger : rules.GetRuleTriggers()) {
			write(trigger.rule.index == scan_rule ? "scan_rule" : "rule", trigger.expression.index, trigger.candidates,
			      trigger.legal ? (trigger.completed ? 2 : 1) : 0, 0);
		}
		for (idx_t group = 0; group < memo.GetGroupCount(); ++group) {
			for (auto expression : memo.GetLogicalGroupExpressions(GroupId(group))) {
				const auto &op = memo.GetOperatorSnapshot(expression).GetOperator();
				if (op.type != LogicalOperatorType::LOGICAL_GET) {
					continue;
				}
				const auto &get = op.Cast<LogicalGet>();
				for (const auto &filter : get.table_filters.ColumnFilters()) {
					auto text = std::to_string(query) + " get=" + std::to_string(expression.index) +
					            " filter=" + std::to_string(filter.GetIndex().GetIndex()) +
					            " columns=" + std::to_string(get.GetColumnIds().size()) +
					            " filter_type=" + std::to_string(idx_t(filter.Filter().filter_type)) + "\n";
					fs.Write(*filters, text.data(), text.size(), fs.GetFileSize(*filters));
					if (filter.Filter().filter_type == TableFilterType::EXPRESSION_FILTER) {
						const auto &expr = *filter.Filter().Cast<ExpressionFilter>().expr;
						describe("root", expr);
						ExpressionIterator::EnumerateChildren(expr,
						                                      [&](const Expression &child) { describe("arg", child); });
						if (auto child = ExpressionFilter::GetOptionalFilterChild(expr)) {
							describe("optional_child", *child);
							ExpressionIterator::EnumerateChildren(
							    *child, [&](const Expression &argument) { describe("child_arg", argument); });
						}
					}
				}
				shared_ptr<TableFunctionInfo> facts;
				auto lookup =
				    get.function.get_lookup_scan ? get.function.get_lookup_scan(context, get, facts) : nullptr;
				write("get", expression.index, get.table_filters.ColumnFilterCount(), lookup ? 1 : 0, 0,
				      lookup ? &lookup->work : nullptr);
			}
		}
		for (idx_t index = 0; index < engine.GetContextCount(); ++index) {
			const auto &search = engine.GetOptimizationContext(OptimizationContextId(index));
			for (const auto &candidate : search.cost_contexts) {
				if (!candidate->IsExecutable() || !candidate->input.scan_work) {
					continue;
				}
				const auto kind = provider.GetParameters(*candidate).implementation;
				const string event = kind == NativePhysicalImplementation::LOOKUP_TABLE_SCAN   ? "lookup_cost"
				                     : kind == NativePhysicalImplementation::STAGED_TABLE_SCAN ? "staged_cost"
				                     : kind == NativePhysicalImplementation::TABLE_SCAN        ? "full_cost"
				                                                                               : "other_cost";
				write(event, candidate->expression.index, candidate->children.size(), 0, candidate->cost.total,
				      &*candidate->input.scan_work);
			}
		}
		vector<reference<const CostContext>> selected {*result.best};
		while (!selected.empty()) {
			const auto &node = selected.back().get();
			selected.pop_back();
			if (node.input.scan_work) {
				const auto kind = provider.GetParameters(node).implementation;
				write(kind == NativePhysicalImplementation::LOOKUP_TABLE_SCAN ? "selected_lookup" : "selected_scan",
				      node.expression.index, node.children.size(), idx_t(kind), node.cost.total,
				      &*node.input.scan_work);
			}
			for (const auto &child : node.children) {
				selected.emplace_back(*child);
			}
		}
		if (full) {
			CHECK(result.outcome == SearchOutcome::COMPLETED);
		}
		++query;
	}
	auto &catalog = Catalog::GetCatalog(context, "rocks").Cast<RocksCatalog>();
	catalog.TransactionFor(context).Statement(context)->StatementEnd(context, nullptr);
	connection.Rollback();
}

TEST_CASE("RocksDB prices and replays all three scan implementations for the same primary equality",
          "[rocks_scan_cbo_competition]") {
	using Scan = NativePhysicalImplementation;
	RocksSqlPolicyEnvironment policy;
	policy.Set("0");
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection, "SET threads=1");
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection,
	        "ATTACH " + SQLString::ToString(TestCreatePath("rocks-scan-competition")) + " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY,value BIGINT)");
	Execute(connection, "INSERT INTO rocks.main.t VALUES (1,10),(2,20),(4,NULL)");
	connection.BeginTransaction();
	auto &context = *connection.context;
	auto &catalog = Catalog::GetCatalog(context, "rocks").Cast<RocksCatalog>();
	auto &transaction = catalog.TransactionFor(context);
	ClientConfig::GetConfig(context).enable_profiler = true;
	for (int64_t key : {2, 3, 4}) {
		CAPTURE(key);
		vector<Value> expected;
		if (key != 3) {
			expected = {Value::BIGINT(key), key == 2 ? Value::BIGINT(20) : Value(LogicalType::BIGINT)};
		}
		double best_cost = 0;
		Scan winner = Scan::TABLE_SCAN;
		for (bool pruning : {false, true}) {
			CAPTURE(pruning);
			std::map<Scan, unique_ptr<PhysicalPlan>> plans;
			{
				Parser parser(context);
				parser.ParseQuery("SELECT id,value FROM rocks.main.t");
				Planner planner(context);
				planner.CreatePlan(std::move(parser.statements[0]));
				auto source = std::move(planner.plan->children.at(0));
				REQUIRE(source->type == LogicalOperatorType::LOGICAL_GET);
				auto &get = source->Cast<LogicalGet>();
				REQUIRE(get.GetColumnIds().at(0).GetPrimaryIndex() == 0);
				get.table_filters.PushFilter(
				    ProjectionIndex(0),
				    ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_EQUAL, Value::BIGINT(key)));
				source->ResolveOperatorTypes();
				Memo memo;
				auto root = memo.InsertLogicalPlan(std::move(source));
				SearchBudget budget(context, 100000);
				NativeStatisticsProvider statistics(context, memo, budget);
				PhysicalSearchSession provider(context, memo, statistics);
				RequiredProperties required;
				required.columns = provider.GetOutputColumns(root, budget);
				SearchEngine engine(memo, statistics, budget, provider, pruning);
				auto result = engine.Optimize(root, required);
				REQUIRE(result.outcome == SearchOutcome::COMPLETED);
				REQUIRE(result.best);
				const auto selected = provider.GetParameters(*result.best).implementation;
				if (pruning) {
					CHECK(selected == winner);
					CHECK(result.best->cost.total == best_cost);
				} else {
					winner = selected;
					best_cost = result.best->cost.total;
				}
				for (auto &candidate : engine.GetOptimizationContext(result.best->context).cost_contexts) {
					if (!candidate->IsExecutable() || (pruning && candidate != result.best)) {
						continue;
					}
					const auto kind = provider.GetParameters(*candidate).implementation;
					if (plans.count(kind)) {
						continue;
					}
					REQUIRE(candidate->input.scan_work);
					CHECK(candidate->cost.total >= best_cost);
					CHECK((candidate->input.scan_work->index_gets > 0) == (kind == Scan::LOOKUP_TABLE_SCAN));
					auto tree = NativePlanSelection::ExtractPhysicalTree(memo, root, *candidate, provider, budget,
					                                                     *planner.binder);
					REQUIRE(NativeBinding(*tree).implementation == kind);
					plans.emplace(kind, SealAndTranslate(context, std::move(tree)));
				}
			}
			REQUIRE(plans.size() == (pruning ? 1 : 3));
			REQUIRE(plans.count(winner));
			if (!pruning) {
				REQUIRE(plans.count(Scan::TABLE_SCAN));
				REQUIRE(plans.count(Scan::STAGED_TABLE_SCAN));
				REQUIRE(plans.count(Scan::LOOKUP_TABLE_SCAN));
			}
			for (auto &entry : plans) {
				const auto kind = entry.first;
				const string mode = kind == Scan::LOOKUP_TABLE_SCAN   ? "pk_lookup"
				                    : kind == Scan::STAGED_TABLE_SCAN ? "early_selection_late"
				                                                      : "full";
				CAPTURE(mode);
				for (idx_t repeat = 0; repeat < 2; repeat++) {
					CheckRocksScanSource(connection, *entry.second, mode, expected);
				}
			}
		}
	}
	transaction.Statement(context)->StatementEnd(context, nullptr);
	connection.Rollback();
}

TEST_CASE("Native planner exposes original staged scan candidates with immutable execution plans",
          "[rocks_scan_staged_plan]") {
	const auto path = TestCreatePath("rocks-staged-plan");
	RocksSqlPolicyEnvironment policy;
	policy.Set("0");
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection, "ATTACH " + SQLString::ToString(path) + " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY,value BIGINT)");
	Execute(connection, "INSERT INTO rocks.main.t VALUES (1,10),(2,20)");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &transaction = catalog.TransactionFor(*connection.context);
	const auto schema = *transaction.Storage().CatalogName(0, "main");
	const auto table = *transaction.Storage().CatalogName(schema, "t");
	auto entry = catalog.Table(transaction, catalog.Schema(transaction, schema), table);
	unique_ptr<FunctionData> binding;
	auto function = entry->GetScanFunction(*connection.context, binding);
	REQUIRE(function.get_staged_scan);
	auto ordinary_only = function;
	ordinary_only.get_staged_scan = nullptr;
	REQUIRE_FALSE(ordinary_only == function);
	LogicalGet get(TableIndex(72), BoundTableFunction(function), binding->Copy(),
	               {LogicalType::BIGINT, LogicalType::BIGINT}, {Identifier("id"), Identifier("value")});
	get.SetColumnIds({ColumnIndex(0), ColumnIndex(1)});
	get.ResolveOperatorTypes();
	get.table_filters.PushFilter(ProjectionIndex(1), ExpressionFilter::CreateComparisonFilter(
	                                                     ExpressionType::COMPARE_GREATERTHAN, Value::BIGINT(15)));
	shared_ptr<TableFunctionInfo> facts;
	REQUIRE(function.get_scan_work(*connection.context, get, facts));
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto original_limit = manager.GetMaxMemory();
	shared_ptr<const TableScanPlan> frozen;
	try {
		manager.SetMemoryLimit(manager.GetUsedMemory() + 32768);
		frozen = function.get_staged_scan(*connection.context, get, facts);
		shared_ptr<TableFunctionInfo> uncached;
		REQUIRE_FALSE(function.get_staged_scan(*connection.context, get, uncached));
	} catch (...) {
		manager.SetMemoryLimit(original_limit);
		throw;
	}
	manager.SetMemoryLimit(original_limit);
	REQUIRE(frozen);
	REQUIRE(frozen->work.base_bytes == 324);
	REQUIRE(frozen->work.delta_gets == 2);
	REQUIRE(frozen->work.selection_rows == 2);
	REQUIRE(frozen->work.candidate_batches == 1);
	CostInput staged_cost;
	staged_cost.output.global_rows = staged_cost.output.local_rows = 2;
	staged_cost.output.width_bytes = 16;
	staged_cost.scan_work = frozen->work;
	NativeCostModel model;
	REQUIRE(model.Estimate(staged_cost, CostResources {}, {}).cpu_work == 13);
	REQUIRE(model.GetLowerBound(staged_cost, CostResources {}).read_bytes == 324);
	get.projection_ids = {ProjectionIndex(0)};
	REQUIRE_THROWS_MATCHES(frozen->Bind(*connection.context, get), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("frozen plan")));
	get.projection_ids.clear();
	get.table_filters.ClearFilters();
	get.table_filters.PushFilter(ProjectionIndex(1), ExpressionFilter::CreateComparisonFilter(
	                                                     ExpressionType::COMPARE_GREATERTHAN, Value::BIGINT(16)));
	REQUIRE_THROWS_MATCHES(frozen->Bind(*connection.context, get), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("frozen plan")));
	get.table_filters.ClearFilters();
	get.table_filters.PushFilter(ProjectionIndex(1), ExpressionFilter::CreateComparisonFilter(
	                                                     ExpressionType::COMPARE_GREATERTHAN, Value::BIGINT(15)));
	frozen->Bind(*connection.context, get);
	REQUIRE_FALSE(binding->Equals(*get.bind_data));
	REQUIRE_FALSE(function.get_staged_scan(*connection.context, get, facts));
	ClientConfig::GetConfig(*connection.context).enable_profiler = true;
	TableFunctionInitInput initialize(get.bind_data.get(), vector<column_t> {0, 1}, {}, &get.table_filters);
	auto state = function.init_global(*connection.context, initialize);
	RocksSourceLocal state_local(function.init_local, *connection.context, initialize, state.get());
	TableFunctionInput input(get.bind_data.get(), state_local.get(), state.get());
	DataChunk output;
	output.Initialize(BufferManager::GetBufferManager(*db.instance).GetBufferAllocator(),
	                  {LogicalType::BIGINT, LogicalType::BIGINT});
	function.function(*connection.context, input, output);
	REQUIRE(output.size() == 1);
	REQUIRE(output.GetValue(0, 0).GetValue<int64_t>() == 2);
	OperatorMetrics measured;
	TableFunctionGetMetricsInput measure(*connection.context, get.bind_data.get(), state_local.get(), state.get(),
	                                     measured);
	function.get_metrics(measure);
	REQUIRE(measured.GetExtraInfo().at("rocks_scan.read_mode") == "early_selection_late");
	state_local.reset();
	state.reset();
	frozen.reset();
	facts.reset();
	for (const bool discounted : {false, true}) {
		Parser parser(*connection.context);
		parser.ParseQuery("SELECT id,value FROM rocks.main.t WHERE value>15");
		Planner planner(*connection.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		vector<LogicalOperator *> pending {planner.plan.get()};
		while (!pending.empty()) {
			auto &node = *pending.back();
			pending.pop_back();
			if (discounted && node.type == LogicalOperatorType::LOGICAL_GET) {
				auto &scan = node.Cast<LogicalGet>();
				staged_plan_delegate = scan.function.get_staged_scan;
				scan.function.get_staged_scan = DiscountStagedPlan;
			}
			for (auto &child : node.children) {
				pending.push_back(child.get());
			}
		}
		CostBasedOptimizerOptions options;
		options.optional_work_limit = 100000;
		CostBasedOptimizer optimizer(*planner.binder, *connection.context, options);
		auto physical = optimizer.Optimize(std::move(planner.plan));
		REQUIRE(optimizer.GetInfo().physical_built);
		const auto &implementations = optimizer.GetInfo().implementations;
		REQUIRE((std::find(implementations.begin(), implementations.end(),
		                   NativePhysicalImplementation::STAGED_TABLE_SCAN) != implementations.end()) == discounted);
		CheckRocksScanSource(connection, *physical, discounted ? "early_selection_late" : "full",
		                     {Value::BIGINT(2), Value::BIGINT(20)});
	}
	staged_plan_delegate = nullptr;
	transaction.Statement(*connection.context)->StatementEnd(*connection.context, nullptr);
	connection.Rollback();
}

TEST_CASE("Frozen staged source rejects changed invocation arguments and virtual input types",
          "[rocks_scan_staged_identity]") {
	RocksSqlPolicyEnvironment policy;
	policy.Set("0");
	string mutation;
	SECTION("positional argument") {
		mutation = "positional";
	}
	SECTION("named argument") {
		mutation = "named";
	}
	SECTION("virtual input type") {
		mutation = "virtual";
	}
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection, "ATTACH " + SQLString::ToString(TestCreatePath("rocks-staged-identity-" + mutation)) +
	                        " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY,value BIGINT)");
	Execute(connection, "INSERT INTO rocks.main.t VALUES (1,10),(2,20)");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &transaction = catalog.TransactionFor(*connection.context);
	const auto schema = *transaction.Storage().CatalogName(0, "main");
	const auto table = *transaction.Storage().CatalogName(schema, "t");
	auto entry = catalog.Table(transaction, catalog.Schema(transaction, schema), table);
	unique_ptr<FunctionData> binding;
	auto function = entry->GetScanFunction(*connection.context, binding);
	LogicalGet get(TableIndex(90), BoundTableFunction(function), binding->Copy(),
	               {LogicalType::BIGINT, LogicalType::BIGINT}, {Identifier("id"), Identifier("value")},
	               entry->GetVirtualColumns());
	get.SetColumnIds({ColumnIndex(0), ColumnIndex(1), ColumnIndex(COLUMN_IDENTIFIER_EMPTY)});
	get.projection_ids = {ProjectionIndex(2)};
	get.ResolveOperatorTypes();
	get.table_filters.PushFilter(ProjectionIndex(1), ExpressionFilter::CreateComparisonFilter(
	                                                     ExpressionType::COMPARE_GREATERTHAN, Value::BIGINT(15)));
	shared_ptr<TableFunctionInfo> facts;
	auto frozen = function.get_staged_scan(*connection.context, get, facts);
	REQUIRE(frozen);
	if (mutation == "positional") {
		get.parameters.push_back(Value::BIGINT(99));
	} else if (mutation == "named") {
		get.named_parameters["changed"] = Value::BIGINT(99);
	} else {
		get.virtual_columns.at(COLUMN_IDENTIFIER_EMPTY).type = LogicalType::VARCHAR;
		get.ResolveOperatorTypes();
	}
	REQUIRE_THROWS_MATCHES(frozen->Bind(*connection.context, get), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("frozen plan")));
	REQUIRE(binding->Equals(*get.bind_data));
	REQUIRE_FALSE(function.get_staged_scan(*connection.context, get, facts));
	get.parameters.clear();
	get.named_parameters.clear();
	get.virtual_columns.at(COLUMN_IDENTIFIER_EMPTY).type = LogicalType::BOOLEAN;
	get.ResolveOperatorTypes();
	frozen->Bind(*connection.context, get);
	TableFunctionInitInput initialize(get.bind_data.get(), get.GetColumnIds(), vector<idx_t> {2}, &get.table_filters);
	auto state = function.init_global(*connection.context, initialize);
	RocksSourceLocal state_local(function.init_local, *connection.context, initialize, state.get());
	TableFunctionInput input(get.bind_data.get(), state_local.get(), state.get());
	DataChunk result;
	result.Initialize(BufferManager::GetBufferManager(*db.instance).GetBufferAllocator(), {LogicalType::BOOLEAN});
	function.function(*connection.context, input, result);
	REQUIRE(result.size() == 1);
	REQUIRE(result.GetValue(0, 0).GetValue<bool>());
	state_local.reset();
	state.reset();
	transaction.Statement(*connection.context)->StatementEnd(*connection.context, nullptr);
	connection.Rollback();
}

TEST_CASE("Zero-output Filter preserves its explicit layout through capture and serialization",
          "[rocks_scan_zero_output_plan]") {
	DuckDB db(nullptr);
	Connection connection(db);
	for (bool project_none : {false, true}) {
		auto filter = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
		filter->project_none = project_none;
		filter->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(80)));
		filter->ResolveOperatorTypes();
		REQUIRE(filter->types.size() == (project_none ? 0 : 1));
		REQUIRE(filter->GetColumnBindings().size() == filter->types.size());
		MemoryStream stream(Allocator::Get(*connection.context));
		BinarySerializer::Serialize(*filter, stream);
		stream.Rewind();
		bound_parameter_map_t parameters;
		auto restored = BinaryDeserializer::Deserialize<LogicalOperator>(stream, *connection.context, parameters);
		restored->ResolveOperatorTypes();
		REQUIRE(restored->Cast<LogicalFilter>().project_none == project_none);
		REQUIRE(restored->types == filter->types);
		auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(restored));
		auto copied = captured.snapshot->CopyOperatorWithoutChildren();
		copied->children = std::move(captured.children);
		copied->ResolveOperatorTypes();
		REQUIRE(copied->Cast<LogicalFilter>().project_none == project_none);
		REQUIRE(copied->GetColumnBindings().size() == filter->types.size());
		REQUIRE(copied->types == filter->types);
		if (project_none) {
			for (bool replacement : {false, true}) {
				const auto old_binding = copied->children[0]->GetColumnBindings()[0];
				ColumnBindingRewrite::RewriteChild(
				    copied, 0, [&](unique_ptr<LogicalOperator> &child, BindingReplacementGraph &replacements) {
					    child = make_uniq<LogicalDummyScan>(TableIndex(replacement ? 82 : 81));
					    child->ResolveOperatorTypes();
					    if (replacement) {
						    replacements.Add(old_binding, child->GetColumnBindings()[0]);
					    }
				    });
			}
			copied->ResolveOperatorTypes();
			REQUIRE(copied->types.empty());
			REQUIRE(copied->GetColumnBindings().empty());
			REQUIRE(copied->Cast<LogicalFilter>().projection_map.empty());
		}
	}
}

TEST_CASE("Native staged Filter preserves the original complete per-column conjunction contract",
          "[rocks_scan_staged_filter]") {
	bool pruning = false;
	SECTION("storage pruning disabled") {
	}
	SECTION("storage pruning captured") {
		pruning = true;
	}
	const auto path = TestCreatePath("rocks-staged-filter-" + std::to_string(pruning));
	RocksSqlPolicyEnvironment policy;
	policy.Set(pruning ? "1" : "0");
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection, "ATTACH " + SQLString::ToString(path) + " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY,value BIGINT)");
	Execute(connection, "INSERT INTO rocks.main.t VALUES (1,10),(2,20)");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &transaction = catalog.TransactionFor(*connection.context);
	const auto schema = *transaction.Storage().CatalogName(0, "main");
	const auto table = *transaction.Storage().CatalogName(schema, "t");
	auto entry = catalog.Table(transaction, catalog.Schema(transaction, schema), table);
	unique_ptr<FunctionData> binding;
	auto function = entry->GetScanFunction(*connection.context, binding);
	REQUIRE(function.get_staged_filter);
	auto create_get = [&]() {
		auto get = make_uniq<LogicalGet>(TableIndex(80), BoundTableFunction(function), binding->Copy(),
		                                 vector<LogicalType> {LogicalType::BIGINT, LogicalType::BIGINT},
		                                 vector<Identifier> {Identifier("id"), Identifier("value")});
		get->SetColumnIds({ColumnIndex(0), ColumnIndex(1)});
		get->ResolveOperatorTypes();
		return get;
	};
	auto parameter = make_shared_ptr<BoundParameterData>(Value::BIGINT(15));
	vector<unique_ptr<Expression>> predicates;
	predicates.push_back(BoundComparisonExpression::Create(ExpressionType::COMPARE_GREATERTHANOREQUALTO,
	                                                       make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 0),
	                                                       make_uniq<BoundConstantExpression>(Value::BIGINT(1))));
	auto argument = make_uniq<BoundParameterExpression>(Identifier("p"));
	argument->SetReturnType(LogicalType::BIGINT);
	argument->ParameterDataMutable() = parameter;
	predicates.push_back(BoundComparisonExpression::Create(ExpressionType::COMPARE_GREATERTHAN,
	                                                       make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 1),
	                                                       std::move(argument)));
	auto get = create_get();
	get->table_filters.PushFilter(
	    ProjectionIndex(0),
	    ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_GREATERTHANOREQUALTO, Value::BIGINT(2)));
	shared_ptr<TableFunctionInfo> facts;
	auto program = function.get_staged_filter(*connection.context, *get, predicates, vector<idx_t> {0, 1}, facts);
	REQUIRE(program);
	REQUIRE(program->work.base_bytes == 324);
	vector<unique_ptr<Expression>> cross_column;
	cross_column.push_back(BoundComparisonExpression::Create(
	    ExpressionType::COMPARE_GREATERTHAN, make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 0),
	    make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 1)));
	REQUIRE_FALSE(function.get_staged_filter(*connection.context, *get, cross_column, vector<idx_t> {0, 1}, facts));
	CostInput fused;
	fused.operation = CostOperation::FILTER_SCAN;
	fused.inputs = {{2, 2, 16}};
	fused.output = {1, 1, 16};
	fused.scan_work = program->work;
	CostEstimate ordinary_child;
	ordinary_child.total = 10000;
	ordinary_child.cpu_work = 9999;
	ordinary_child.read_bytes = 1000000;
	ordinary_child.peak_memory_bytes = 128;
	NativeCostModel model;
	auto cost = model.Estimate(fused, CostResources {}, {ordinary_child});
	REQUIRE(cost.child_cost == 0);
	REQUIRE(cost.read_bytes == 324);
	REQUIRE(cost.cpu_work < 100);
	REQUIRE(cost.peak_memory_bytes >= 128);
	REQUIRE(model.GetLowerBound(fused, CostResources {}).read_bytes == 324);
	vector<unique_ptr<Expression>> logical;
	for (const auto &predicate : predicates) {
		auto copy = predicate->Copy();
		ExpressionIterator::VisitExpressionClassMutable(
		    copy, ExpressionClass::BOUND_REF, [&](unique_ptr<Expression> &node) {
			    const auto &ref = node->Cast<BoundReferenceExpression>();
			    node = make_uniq<BoundColumnRefExpression>(ref.GetReturnType(),
			                                               ColumnBinding(TableIndex(80), ProjectionIndex(ref.Index())));
		    });
		logical.push_back(std::move(copy));
	}
	LogicalFilter filter;
	filter.expressions = std::move(logical);
	filter.children.push_back(std::move(get));
	filter.ResolveOperatorTypes();
	parameter->SetValue(Value::BIGINT(16));
	REQUIRE_THROWS_MATCHES(program->Bind(*connection.context, filter), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("captured predicate")));
	parameter->SetValue(Value::BIGINT(15));
	filter.projection_map = {ProjectionIndex(1), ProjectionIndex(0)};
	filter.ResolveOperatorTypes();
	REQUIRE_THROWS_MATCHES(
	    program->Bind(*connection.context, filter), std::exception,
	    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("final column dependencies")));
	filter.projection_map.clear();
	filter.ResolveOperatorTypes();
	filter.types[0] = LogicalType::VARCHAR;
	REQUIRE_THROWS_MATCHES(program->Bind(*connection.context, filter), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("final output type")));
	filter.ResolveOperatorTypes();
	program->Bind(*connection.context, filter);
	REQUIRE(filter.expressions.empty());
	parameter->SetValue(Value::BIGINT(100));
	auto &scan = filter.children[0]->Cast<LogicalGet>();
	ClientConfig::GetConfig(*connection.context).enable_profiler = true;
	TableFunctionInitInput start(scan.bind_data.get(), vector<column_t> {0, 1}, {}, &scan.table_filters);
	auto state = function.init_global(*connection.context, start);
	RocksSourceLocal state_local(function.init_local, *connection.context, start, state.get());
	TableFunctionInput input(scan.bind_data.get(), state_local.get(), state.get());
	DataChunk rows;
	rows.Initialize(BufferManager::GetBufferManager(*db.instance).GetBufferAllocator(),
	                {LogicalType::BIGINT, LogicalType::BIGINT});
	function.function(*connection.context, input, rows);
	REQUIRE(rows.size() == 1);
	REQUIRE(rows.GetValue(0, 0).GetValue<int64_t>() == 2);
	OperatorMetrics measured;
	TableFunctionGetMetricsInput measure(*connection.context, scan.bind_data.get(), state_local.get(), state.get(),
	                                     measured);
	function.get_metrics(measure);
	REQUIRE(measured.GetExtraInfo().at("rocks_scan.read_mode") == "early_selection_late");
	state_local.reset();
	state.reset();
	program.reset();
	facts.reset();
	for (const auto &outputs : vector<vector<idx_t>> {{0}, {1, 0, 1}, {2}}) {
		auto selected_get = create_get();
		selected_get->virtual_columns = entry->GetVirtualColumns();
		selected_get->SetColumnIds({ColumnIndex(0), ColumnIndex(1), ColumnIndex(COLUMN_IDENTIFIER_EMPTY)});
		selected_get->ResolveOperatorTypes();
		vector<unique_ptr<Expression>> condition;
		condition.push_back(BoundComparisonExpression::Create(
		    ExpressionType::COMPARE_GREATERTHAN, make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 1),
		    make_uniq<BoundConstantExpression>(Value::BIGINT(15))));
		auto selected = function.get_staged_filter(*connection.context, *selected_get, condition, outputs, facts);
		REQUIRE(selected);
		REQUIRE(selected->compact_output);
		REQUIRE(selected->final_columns == outputs);
		REQUIRE(selected->work.base_bytes == (outputs == vector<idx_t> {2} ? 162 : 324));
		LogicalFilter selected_filter;
		selected_filter.expressions.push_back(BoundComparisonExpression::Create(
		    ExpressionType::COMPARE_GREATERTHAN,
		    make_uniq<BoundColumnRefExpression>(LogicalType::BIGINT, ColumnBinding(TableIndex(80), ProjectionIndex(1))),
		    make_uniq<BoundConstantExpression>(Value::BIGINT(15))));
		for (auto index : outputs) {
			selected_filter.projection_map.emplace_back(index);
		}
		selected_filter.children.push_back(std::move(selected_get));
		selected_filter.ResolveOperatorTypes();
		selected->Bind(*connection.context, selected_filter);
		auto &selected_scan = selected_filter.children[0]->Cast<LogicalGet>();
		TableFunctionInitInput initialize(selected_scan.bind_data.get(), selected_scan.GetColumnIds(), outputs,
		                                  &selected_scan.table_filters);
		auto execution = function.init_global(*connection.context, initialize);
		RocksSourceLocal execution_local(function.init_local, *connection.context, initialize, execution.get());
		TableFunctionInput read(selected_scan.bind_data.get(), execution_local.get(), execution.get());
		DataChunk result;
		result.Initialize(BufferManager::GetBufferManager(*db.instance).GetBufferAllocator(), selected_filter.types);
		function.function(*connection.context, read, result);
		REQUIRE(result.size() == 1);
		REQUIRE(result.ColumnCount() == outputs.size());
		for (idx_t i = 0; i < outputs.size(); ++i) {
			if (outputs[i] == 2) {
				REQUIRE(result.GetValue(i, 0).GetValue<bool>());
			} else {
				REQUIRE(result.GetValue(i, 0).GetValue<int64_t>() == (outputs[i] == 0 ? 2 : 20));
			}
		}
		if (outputs == vector<idx_t> {2}) {
			OperatorMetrics metrics;
			TableFunctionGetMetricsInput measured(*connection.context, selected_scan.bind_data.get(),
			                                      execution_local.get(), execution.get(), metrics);
			function.get_metrics(measured);
			REQUIRE(metrics.GetExtraInfo().at("rocks_scan.late.base_bytes") == "0");
			REQUIRE(metrics.GetExtraInfo().at("rocks_scan.late.delta_bytes") == "0");
		}
	}
	facts.reset();
	for (const auto &sql : vector<string> {
	         "SELECT id,value FROM rocks.main.t WHERE id>=1 AND value>15", "SELECT id FROM rocks.main.t WHERE value>15",
	         "SELECT id,value FROM rocks.main.t WHERE id>=1 AND list_contains([15,20],value)",
	         "SELECT value,id,id FROM rocks.main.t WHERE value>15", "SELECT count(*) FROM rocks.main.t WHERE value>15",
	         "SELECT 77 FROM rocks.main.t WHERE value>15", "SELECT count(*) FROM rocks.main.t WHERE value>100",
	         "SELECT 77 FROM rocks.main.t WHERE value>100"}) {
		for (idx_t mode : {0, 1, 2}) {
			const bool disabled_columns = mode == 2;
			if (disabled_columns && sql != "SELECT id FROM rocks.main.t WHERE value>15" &&
			    sql != "SELECT count(*) FROM rocks.main.t WHERE value>15") {
				continue;
			}
			const bool discounted = mode != 0;
			Execute(connection,
			        disabled_columns ? "SET disabled_optimizers='column_lifetime'" : "SET disabled_optimizers=''");
			staged_filter_output_limit =
			    sql == "SELECT id FROM rocks.main.t WHERE value>15" ? 1 : DConstants::INVALID_INDEX;
			const bool zero_output = sql == "SELECT count(*) FROM rocks.main.t WHERE value>15" ||
			                         sql == "SELECT 77 FROM rocks.main.t WHERE value>15" ||
			                         sql == "SELECT count(*) FROM rocks.main.t WHERE value>100" ||
			                         sql == "SELECT 77 FROM rocks.main.t WHERE value>100";
			if (zero_output) {
				staged_filter_output_limit = 0;
			}
			CAPTURE(sql, disabled_columns, discounted);
			Parser parser(*connection.context);
			parser.ParseQuery(sql);
			Planner planner(*connection.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			vector<LogicalOperator *> pending {planner.plan.get()};
			while (!pending.empty()) {
				auto &node = *pending.back();
				pending.pop_back();
				if (node.type == LogicalOperatorType::LOGICAL_GET) {
					auto &source = node.Cast<LogicalGet>();
					source.function.filter_pushdown = false;
					source.function.pushdown_complex_filter = nullptr;
					if (discounted) {
						staged_filter_delegate = source.function.get_staged_filter;
						source.function.get_staged_filter = DiscountStagedFilter;
					}
				}
				for (auto &child : node.children) {
					pending.push_back(child.get());
				}
			}
			CostBasedOptimizerOptions options;
			options.optional_work_limit = 100000;
			CostBasedOptimizer optimizer(*planner.binder, *connection.context, options);
			auto physical = optimizer.Optimize(std::move(planner.plan));
			const auto &implementations = optimizer.GetInfo().implementations;
			const bool pruned_empty = sql == "SELECT count(*) FROM rocks.main.t WHERE value>100" ||
			                          sql == "SELECT 77 FROM rocks.main.t WHERE value>100";
			if (!(pruning && pruned_empty && !discounted)) {
				REQUIRE((std::find(implementations.begin(), implementations.end(),
				                   NativePhysicalImplementation::STAGED_FILTER) != implementations.end()) ==
				        (discounted && !disabled_columns));
			}
			if (discounted && !disabled_columns) {
				vector<const PhysicalOperator *> pending_sources {&physical->Root()};
				vector<const PhysicalTableScan *> sources;
				while (!pending_sources.empty()) {
					auto &node = *pending_sources.back();
					pending_sources.pop_back();
					if (node.type == PhysicalOperatorType::TABLE_SCAN) {
						sources.push_back(&node.Cast<PhysicalTableScan>());
					}
					for (auto &child : node.children) {
						pending_sources.push_back(&child.get());
					}
				}
				REQUIRE(sources.size() == 1);
				auto &source = *sources[0];
				if (sql == "SELECT id FROM rocks.main.t WHERE value>15") {
					REQUIRE(source.GetTypes().size() == 1);
				}
				if (zero_output) {
					REQUIRE(source.GetTypes().empty());
				}
				TableFunctionInitInput initialize(source.bind_data.get(), source.column_ids, source.projection_ids,
				                                  source.table_filters.get(), nullptr, &source);
				auto execution = source.function.init_global(*connection.context, initialize);
				RocksSourceLocal execution_local(source.function.init_local, *connection.context, initialize,
				                                 execution.get());
				TableFunctionInput read(source.bind_data.get(), execution_local.get(), execution.get());
				DataChunk result;
				result.Initialize(BufferManager::GetBufferManager(*db.instance).GetBufferAllocator(),
				                  source.GetTypes());
				source.function.function(*connection.context, read, result);
				const bool empty_selection = sql == "SELECT count(*) FROM rocks.main.t WHERE value>100" ||
				                             sql == "SELECT 77 FROM rocks.main.t WHERE value>100";
				REQUIRE(result.size() == (empty_selection ? 0 : 1));
				if (zero_output) {
					OperatorMetrics metrics;
					TableFunctionGetMetricsInput measured(*connection.context, source.bind_data.get(),
					                                      execution_local.get(), execution.get(), metrics);
					source.function.get_metrics(measured);
					REQUIRE(metrics.GetExtraInfo().at("rocks_scan.late.base_bytes") == "0");
					REQUIRE(metrics.GetExtraInfo().at("rocks_scan.late.delta_bytes") == "0");
				}
				for (idx_t i = 0; i < result.ColumnCount(); ++i) {
					const auto input_index = source.projection_ids.empty() ? i : source.projection_ids[i];
					const auto logical_column = source.column_ids[input_index].GetPrimaryIndex();
					REQUIRE(result.GetValue(i, 0).GetValue<int64_t>() == (logical_column == 0 ? 2 : 20));
				}
			}
		}
	}
	Execute(connection, "SET disabled_optimizers=''");
	staged_filter_delegate = nullptr;
	staged_filter_output_limit = DConstants::INVALID_INDEX;
	transaction.Statement(*connection.context)->StatementEnd(*connection.context, nullptr);
	connection.Rollback();
}

TEST_CASE("Native column statistics consume original analyzed facts in SQL column order",
          "[rocks_scan_analyzed_statistics]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection, "ATTACH " + SQLString::ToString(TestCreatePath("rocks-native-analyzed-statistics")) +
	                        " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(value BIGINT, id BIGINT PRIMARY KEY, text VARCHAR, flag BOOLEAN)");
	Execute(
	    connection,
	    "INSERT INTO rocks.main.t VALUES (10,1,repeat('a',100),true),(10,2,repeat('z',120),false),(NULL,3,NULL,NULL)");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	TableId table;
	{
		auto &storage = catalog.TransactionFor(*connection.context).Storage();
		table = *storage.CatalogName(*storage.CatalogName(0, "main"), "t");
		connection.Rollback();
	}
	catalog.Domain()->Analyze(table, 1);
	connection.BeginTransaction();
	auto &transaction = catalog.TransactionFor(*connection.context);
	auto &storage = transaction.Storage();
	const auto schema = *storage.CatalogName(0, "main");
	auto entry = catalog.Table(transaction, catalog.Schema(transaction, schema), table);
	unique_ptr<FunctionData> binding;
	auto function = entry->GetScanFunction(*connection.context, binding);
	REQUIRE(function.statistics);
	auto cardinality = function.cardinality(*connection.context, binding.get());
	REQUIRE(cardinality);
	REQUIRE(cardinality->has_max_cardinality);
	REQUIRE(cardinality->max_cardinality == 3);
	auto number = function.statistics(*connection.context, binding.get(), 0);
	REQUIRE(number);
	REQUIRE(number->GetDistinctCount() == 1);
	REQUIRE(number->CanHaveNull());
	REQUIRE(NumericStats::Min(*number).GetValue<int64_t>() == 10);
	REQUIRE(NumericStats::Max(*number).GetValue<int64_t>() == 10);
	auto primary = function.statistics(*connection.context, binding.get(), 1);
	REQUIRE(primary);
	REQUIRE(primary->GetDistinctCount() == 3);
	REQUIRE_FALSE(primary->CanHaveNull());
	REQUIRE(NumericStats::Min(*primary).GetValue<int64_t>() == 1);
	REQUIRE(NumericStats::Max(*primary).GetValue<int64_t>() == 3);
	auto text = function.statistics(*connection.context, binding.get(), 2);
	REQUIRE(text);
	REQUIRE(text->GetDistinctCount() == 2);
	REQUIRE(StringStats::Min(*text) == string(100, 'a'));
	REQUIRE(StringStats::Max(*text) == string(120, 'z'));
	REQUIRE(StringStats::HasMaxStringLength(*text));
	REQUIRE(StringStats::MaxStringLength(*text) == 220);
	REQUIRE(StringStats::CanContainUnicode(*text));
	auto flag = function.statistics(*connection.context, binding.get(), 3);
	REQUIRE(flag);
	REQUIRE(flag->GetDistinctCount() == 2);
	REQUIRE(NumericStats::Min(*flag).GetValue<bool>() == false);
	REQUIRE(NumericStats::Max(*flag).GetValue<bool>() == true);
	REQUIRE_FALSE(function.statistics(*connection.context, binding.get(), COLUMN_IDENTIFIER_EMPTY));
	auto copy = binding->Copy();
	REQUIRE(function.statistics(*connection.context, copy.get(), 0)->GetDistinctCount() == 1);
	REQUIRE(function.cardinality(*connection.context, copy.get())->max_cardinality == 3);
	connection.Rollback();
	for (const auto cbo : {false, true}) {
		Execute(connection, cbo ? "SET debug_enable_cbo=true" : "SET debug_enable_cbo=false");
		auto empty = RunQuery(connection, "SELECT id FROM rocks.main.t WHERE value>50");
		REQUIRE(empty->RowCount() == 0);
		auto selected = RunQuery(connection, "SELECT id FROM rocks.main.t WHERE value=10 ORDER BY id");
		REQUIRE(selected->RowCount() == 2);
		REQUIRE(selected->Collection().GetValue(0, 0).GetValue<int64_t>() == 1);
		REQUIRE(selected->Collection().GetValue(0, 1).GetValue<int64_t>() == 2);
		auto sum = RunQuery(connection, "SELECT sum(value) FROM rocks.main.t");
		REQUIRE(sum->Collection().GetValue(0, 0).ToString() == "20");
		if (!cbo) {
			auto explain = RunQuery(connection, "EXPLAIN SELECT sum(value) FROM rocks.main.t");
			REQUIRE(explain->Collection().GetValue(1, 0).ToString().find("sum_no_overflow") != string::npos);
			auto lengths = RunQuery(connection, "EXPLAIN SELECT sum(length(text)) FROM rocks.main.t");
			REQUIRE(lengths->Collection().GetValue(1, 0).ToString().find("sum_no_overflow") != string::npos);
		}
	}
	connection.BeginTransaction();
	Execute(connection, "UPDATE rocks.main.t SET value=12 WHERE id=1");
	unique_ptr<FunctionData> private_binding;
	entry->GetScanFunction(*connection.context, private_binding);
	REQUIRE_FALSE(function.cardinality(*connection.context, private_binding.get())->has_max_cardinality);
	connection.Rollback();
	Execute(connection, "UPDATE rocks.main.t SET value=99 WHERE id=1");
	REQUIRE(NumericStats::Max(*function.statistics(*connection.context, copy.get(), 0)).GetValue<int64_t>() == 10);
	connection.BeginTransaction();
	unique_ptr<FunctionData> latest;
	entry->GetScanFunction(*connection.context, latest);
	REQUIRE_FALSE(function.statistics(*connection.context, latest.get(), 0));
	REQUIRE_FALSE(function.cardinality(*connection.context, latest.get())->has_max_cardinality);
	connection.Rollback();
	Execute(connection, "SET enable_profiling='no_output'");
	for (const auto cbo : {false, true}) {
		Execute(connection, cbo ? "SET debug_enable_cbo=true" : "SET debug_enable_cbo=false");
		auto result = RunQuery(connection, "SELECT id,value FROM rocks.main.t WHERE value>50 ORDER BY id");
		REQUIRE(result->RowCount() == 1);
		REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 1);
	}
	Execute(connection, "CREATE TABLE rocks.main.large_values(id BIGINT PRIMARY KEY,value BIGINT)");
	Execute(connection, "INSERT INTO rocks.main.large_values VALUES (1,1),(2,2)");
	connection.BeginTransaction();
	const auto overflow_table =
	    *catalog.TransactionFor(*connection.context).Storage().CatalogName(schema, "large_values");
	connection.Rollback();
	catalog.Domain()->Analyze(overflow_table, 1);
	for (const auto cbo : {false, true}) {
		Execute(connection, cbo ? "SET debug_enable_cbo=true" : "SET debug_enable_cbo=false");
		const auto name = cbo ? "sum_cbo" : "sum_default";
		Execute(connection, "PREPARE " + string(name) + " AS SELECT sum(value) FROM rocks.main.large_values");
		REQUIRE(ClientData::Get(*connection.context).prepared_statements.at(name)->properties.always_require_rebind);
		REQUIRE(RunQuery(connection, "EXECUTE " + string(name))->Collection().GetValue(0, 0).ToString() == "3");
	}
	Execute(connection, "UPDATE rocks.main.large_values SET value=9223372036854775807");
	for (const auto cbo : {false, true}) {
		Execute(connection, cbo ? "SET debug_enable_cbo=true" : "SET debug_enable_cbo=false");
		auto replayed = RunQuery(connection, cbo ? "EXECUTE sum_cbo" : "EXECUTE sum_default");
		REQUIRE(replayed->Collection().GetValue(0, 0).ToString() == "18446744073709551614");
	}
	catalog.Domain()->Analyze(overflow_table, 1);
	connection.BeginTransaction();
	auto &large_transaction = catalog.TransactionFor(*connection.context);
	auto large_entry = catalog.Table(large_transaction, catalog.Schema(large_transaction, schema), overflow_table);
	unique_ptr<FunctionData> large_binding;
	auto large_function = large_entry->GetScanFunction(*connection.context, large_binding);
	auto large_cardinality = large_function.cardinality(*connection.context, large_binding.get());
	REQUIRE(large_cardinality->has_max_cardinality);
	REQUIRE(large_cardinality->max_cardinality == 2);
	connection.Rollback();
	for (const auto cbo : {false, true}) {
		Execute(connection, cbo ? "SET debug_enable_cbo=true" : "SET debug_enable_cbo=false");
		auto sum = RunQuery(connection, "SELECT sum(value) FROM rocks.main.large_values");
		REQUIRE(sum->Collection().GetValue(0, 0).ToString() == "18446744073709551614");
		REQUIRE(RocksCounter(RocksProfile(connection), "rocks_scan.total.candidate_rows") == 2);
		auto explain = RunQuery(connection, "EXPLAIN SELECT sum(value) FROM rocks.main.large_values");
		REQUIRE(explain->Collection().GetValue(1, 0).ToString().find("sum_no_overflow") == string::npos);
	}
}

TEST_CASE("Analyzed string length bounds retain Unicode null long value and snapshot semantics",
          "[rocks_scan_analyzed_string_length]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection, "ATTACH " + SQLString::ToString(TestCreatePath("rocks-analyzed-string-length")) +
	                        " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY,text VARCHAR,n VARCHAR,e VARCHAR)");
	Execute(connection, "INSERT INTO rocks.main.t VALUES (1,'',NULL,''),(2,NULL,NULL,''),"
	                    "(3,chr(20013)||chr(128512),NULL,''),(4,repeat('x',300),NULL,'')");
	Execute(connection, "CREATE TABLE oracle AS SELECT * FROM rocks.main.t");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &transaction = catalog.TransactionFor(*connection.context);
	const auto schema = *transaction.Storage().CatalogName(0, "main");
	const auto table = *transaction.Storage().CatalogName(schema, "t");
	auto entry = catalog.Table(transaction, catalog.Schema(transaction, schema), table);
	unique_ptr<FunctionData> missing;
	auto function = entry->GetScanFunction(*connection.context, missing);
	REQUIRE_FALSE(function.statistics(*connection.context, missing.get(), 1));
	connection.Rollback();
	catalog.Domain()->Analyze(table, 1);
	connection.BeginTransaction();
	unique_ptr<FunctionData> binding;
	entry->GetScanFunction(*connection.context, binding);
	auto text = function.statistics(*connection.context, binding.get(), 1);
	REQUIRE(text);
	REQUIRE(StringStats::HasMaxStringLength(*text));
	REQUIRE(StringStats::MaxStringLength(*text) == 307);
	REQUIRE_FALSE(StringStats::HasMinMax(*text));
	REQUIRE(StringStats::CanContainUnicode(*text));
	REQUIRE(text->CanHaveNull());
	for (const auto column : {2, 3}) {
		auto empty = function.statistics(*connection.context, binding.get(), column);
		REQUIRE(empty);
		REQUIRE(StringStats::HasMaxStringLength(*empty));
		REQUIRE(StringStats::MaxStringLength(*empty) == 0);
		REQUIRE(empty->CanHaveNull() == (column == 2));
		REQUIRE(empty->CanHaveNoNull() == (column == 3));
	}
	connection.Rollback();
	auto compare = [&]() {
		for (const auto cbo : {false, true}) {
			Execute(connection, cbo ? "SET debug_enable_cbo=true" : "SET debug_enable_cbo=false");
			for (const auto &projection :
			     {"sum(length(text)),sum(strlen(text)),sum(bit_length(text)),sum(length(n)),sum(length(e))",
			      "id,length(text),strlen(text),length(substring(text,2,10)),contains(text,repeat('x',301))"}) {
				const auto tail = projection[0] == 'i' ? " ORDER BY id" : "";
				auto expected = RunQuery(connection, string("SELECT ") + projection + " FROM oracle" + tail);
				auto actual = RunQuery(connection, string("SELECT ") + projection + " FROM rocks.main.t" + tail);
				EqualStorageColumns(actual->Collection(), expected->Collection());
			}
		}
	};
	compare();
	connection.BeginTransaction();
	Execute(connection, "UPDATE rocks.main.t SET text=repeat('z',1000) WHERE id=1");
	unique_ptr<FunctionData> private_binding;
	entry->GetScanFunction(*connection.context, private_binding);
	REQUIRE_FALSE(function.statistics(*connection.context, private_binding.get(), 1));
	REQUIRE(
	    RunQuery(connection, "SELECT sum(length(text)) FROM rocks.main.t")->Collection().GetValue(0, 0).ToString() ==
	    "1302");
	connection.Rollback();
	Execute(connection, "UPDATE rocks.main.t SET text=repeat('z',1000) WHERE id=1");
	Execute(connection, "UPDATE oracle SET text=repeat('z',1000) WHERE id=1");
	REQUIRE(StringStats::MaxStringLength(*function.statistics(*connection.context, binding.get(), 1)) == 307);
	connection.BeginTransaction();
	unique_ptr<FunctionData> expired;
	entry->GetScanFunction(*connection.context, expired);
	REQUIRE_FALSE(function.statistics(*connection.context, expired.get(), 1));
	connection.Rollback();
	compare();
	catalog.Domain()->Analyze(table, 1);
	compare();
	Execute(connection, "SET debug_enable_cbo=false");
	const auto sql = "SELECT sum(length(text)) FROM rocks.main.t";
	PlanningFactsArchive archive;
	{
		PlanningFactsScope capture(*connection.context, PlanningFactsMode::Capture);
		REQUIRE(RunQuery(connection, sql)->Collection().GetValue(0, 0).ToString() == "1302");
		archive = capture.Export();
		REQUIRE(archive.Complete());
		REQUIRE(archive.Records().size() == 1);
		REQUIRE(archive.Records()[0].columns->values[1].value_bytes == 1307);
	}
	{
		PlanningFactsScope replay(*connection.context, PlanningFactsMode::Archive);
		replay.LoadArchive(archive);
		auto explain = RunQuery(connection, "EXPLAIN " + string(sql));
		REQUIRE(explain->Collection().GetValue(1, 0).ToString().find("sum_no_overflow") != string::npos);
		REQUIRE(RunQuery(connection, sql)->Collection().GetValue(0, 0).ToString() == "1302");
		REQUIRE(replay.LiveObservations() == 0);
		REQUIRE(replay.ArchiveHits() > 0);
	}
}

TEST_CASE("SQL pending hard waits honor interrupt and deadline before implicit and explicit commit",
          "[rocks_pending_pressure_sql_interrupt]") {
	using migration::NativeResourceOptions;
	using migration::NativeResources;
	const idx_t mode = GENERATE(0, 1, 2, 3, 4);
	const bool explicit_commit = mode == 1 || mode == 3;
	const bool deadline = mode >= 2;
	CAPTURE(mode, explicit_commit, deadline);
	struct FixtureInfo final : StorageExtensionInfo {
		explicit FixtureInfo(std::shared_ptr<NativeResources> native) : native(std::move(native)) {
		}
		std::weak_ptr<NativeResources> native;
	};
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	NativeResourceOptions limits;
	limits.pending_tablet_soft_bytes = 438;
	limits.pending_tablet_hard_bytes = 584;
	limits.pending_tablet_resume_bytes = 146;
	auto native = domain_detail::CreateHostNativeResources(manager, limits);
	auto extension = CreateRocksStorageExtension();
	extension->storage_info = make_shared_ptr<FixtureInfo>(native);
	extension->attach = [](optional_ptr<StorageExtensionInfo> info, ClientContext &context, AttachedDatabase &attached,
	                       const string &, AttachInfo &attach, AttachOptions &) -> unique_ptr<Catalog> {
		NativeDeltaOptions backend;
		backend.native_resources = static_cast<FixtureInfo &>(*info).native.lock();
		auto &manager = BufferManager::GetBufferManager(*context.db);
		rocks_storage::StorageOptions options;
		options.rowgroup_max_rows = 1;
		auto domain = make_shared_ptr<StorageDomain>(FileSystem::GetFileSystem(*context.db), manager, attach.path, 1,
		                                             options, backend);
		return make_uniq<RocksCatalog>(attached, std::move(domain), attach.path);
	};
	StorageExtension::Register(DBConfig::GetConfig(*host.instance), "rocks_pressure_test", extension);
	Connection writer(host), reader(host);
	const auto root = TestCreatePath("pending-pressure-sql-interrupt-" + std::to_string(mode));
	Execute(writer, "ATTACH " + SQLString::ToString(root) + " AS pressure (TYPE rocks_pressure_test)");
	Execute(writer, "CREATE TABLE pressure.main.t(id BIGINT PRIMARY KEY, value BIGINT)");
	for (int64_t key = 1; key <= 3; ++key) {
		Execute(writer, "INSERT INTO pressure.main.t VALUES (" + std::to_string(key) + ",10)");
	}
	writer.BeginTransaction();
	auto domain = Catalog::GetCatalog(*writer.context, "pressure").Cast<RocksCatalog>().Domain();
	writer.Commit();
	const auto tables = domain->CaptureSnapshot()->Tables();
	REQUIRE(tables.size() == 1);
	const auto table = tables[0];
	REQUIRE(domain->CaptureSnapshot()->GetPendingBaseBytes(table, 1) == 438);
	if (explicit_commit) {
		Execute(writer, "BEGIN");
		Execute(writer, "INSERT INTO pressure.main.t VALUES (4,40)");
	}
	if (deadline) {
		Execute(writer, "SET max_execution_time=100");
	}
	if (!explicit_commit && deadline) {
		Execute(writer, "ATTACH " + SQLString::ToString(root + "-source") + " AS source (TYPE rocks_pressure_test)");
		Execute(writer, "CREATE TABLE source.main.t(id BIGINT PRIMARY KEY, value BIGINT)");
		Execute(writer, "INSERT INTO source.main.t VALUES (4,40)");
	}
	unique_ptr<QueryResult> result;
	std::exception_ptr error;
	std::atomic<bool> done {false};
	std::thread task([&] {
		try {
			const string sql = explicit_commit ? "COMMIT"
			                   : deadline      ? "INSERT INTO pressure.main.t SELECT * FROM source.main.t"
			                                   : "INSERT INTO pressure.main.t VALUES (4,40)";
			result = writer.Query(sql + (mode == 4 ? "; SELECT 99" : ""));
			result->Complete();
		} catch (...) {
			error = std::current_exception();
		}
		done.store(true);
	});
	struct Join {
		Connection &writer;
		std::thread &task;
		~Join() {
			writer.Interrupt();
			if (task.joinable()) {
				task.join();
			}
		}
	} join {writer, task};
	auto wait = [](const std::function<bool()> &ready) {
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
		while (!ready() && std::chrono::steady_clock::now() < deadline) {
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return ready();
	};
	const bool reached = wait([&] { return domain->HasPendingWritePressure(table, 1) || done.load(); });
	const bool waiting = domain->HasPendingWritePressure(table, 1) && !done.load();
	auto visible = reader.Query("SELECT count(*), sum(id) FROM pressure.main.t");
	visible->Complete();
	if (!deadline) {
		writer.Interrupt();
	}
	const bool interrupted = wait([&] { return done.load(); });
	if (!interrupted) {
		// A missing SQL interrupt callback still exits through the original stale fence.
		test_support::FlushBase(*domain, table);
	}
	task.join();
	REQUIRE(reached);
	REQUIRE(waiting);
	REQUIRE(interrupted);
	if (error) {
		std::rethrow_exception(error);
	}
	REQUIRE(result);
	REQUIRE(result->HasError());
	INFO(result->GetError());
	REQUIRE(result->GetError().find(deadline ? "Query exceeded maximum execution time" : "Interrupted") !=
	        string::npos);
	REQUIRE(result->GetError().find("UNKNOWN") == string::npos);
	REQUIRE_FALSE(visible->HasError());
	REQUIRE(visible->Collection().GetValue(0, 0).GetValue<int64_t>() == 3);
	REQUIRE(visible->Collection().GetValue(1, 0).GetValue<int64_t>() == 6);
	REQUIRE_FALSE(domain->NeedsRecovery());
	REQUIRE_FALSE(domain->CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(4))));
	REQUIRE(domain->CaptureSnapshot()->GetPendingBaseBytes(table, 1) == 438);
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
	REQUIRE(native->stats().active_merges == 0);
	result.reset();
	visible.reset();
	Execute(writer, "SET max_execution_time=0");
	test_support::FlushBase(*domain, table);
	if (explicit_commit && deadline) {
		Execute(writer, "BEGIN");
		Execute(writer, "SET max_execution_time=100");
		Execute(writer, "INSERT INTO pressure.main.t VALUES (4,40)");
		std::this_thread::sleep_for(std::chrono::milliseconds(150));
		Execute(writer, "SET max_execution_time=0");
		Execute(writer, "COMMIT");
	} else {
		Execute(writer, "INSERT INTO pressure.main.t VALUES (4,40)");
	}
	domain.reset();
	Execute(writer, "DETACH pressure");
	Execute(writer, "ATTACH " + SQLString::ToString(root) + " AS pressure (TYPE rocks_pressure_test)");
	auto reopened = reader.Query("SELECT count(*), sum(id) FROM pressure.main.t");
	reopened->Complete();
	REQUIRE_FALSE(reopened->HasError());
	REQUIRE(reopened->Collection().GetValue(0, 0).GetValue<int64_t>() == 4);
	REQUIRE(reopened->Collection().GetValue(1, 0).GetValue<int64_t>() == 10);
}

TEST_CASE("SQL layout cost compares complete queries DML and long snapshot maintenance", "[.][rocks_sql_layout_cost]") {
	using migration::NativeResources;

	constexpr idx_t rows = 4 * 524288, commit_rows = 8192;
	const string changed_value = "sql-cost-updated";
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB host(nullptr, &config);
	Connection writer(host), reader(host);
	Execute(writer,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &fs = FileSystem::GetFileSystem(*host.instance);
	auto native = domain_detail::CreateHostNativeResources(manager);
	RegisterTestNativeStorage(*host.instance, "rocks_sql_cost_test", native, false);
	std::array<shared_ptr<StorageDomain>, 2> domains;
	std::array<TableId, 2> tables;
	std::array<string, 2> roots;
	std::array<BaseFileRef, 2> sources;
	for (idx_t layout = 0; layout < 2; ++layout) {
		CAPTURE(layout);
		const auto alias = layout ? string("base_b") : string("base_a");
		roots[layout] = TestCreatePath("sql-layout-cost-" + std::to_string(layout));
		Execute(writer,
		        "ATTACH " + SQLString::ToString(roots[layout]) + " AS " + alias + " (TYPE rocks_sql_cost_test)");
		Execute(writer, "CREATE TABLE " + alias + ".main.t(id BIGINT PRIMARY KEY, value VARCHAR)");
		for (idx_t first = 0; first < rows; first += commit_rows) {
			Execute(writer, "INSERT INTO " + alias + ".main.t SELECT i,rpad(i::VARCHAR,64,'x') FROM range(" +
			                    std::to_string(first) + "," + std::to_string(first + commit_rows) + ") t(i)");
		}
		writer.BeginTransaction();
		domains[layout] = Catalog::GetCatalog(*writer.context, Identifier(alias)).Cast<RocksCatalog>().Domain();
		writer.Commit();
		auto view = domains[layout]->CaptureSnapshot();
		tables[layout] = *view->CatalogName(*view->CatalogName(0, "main"), "t");
		const auto groups = view->RowGroups(tables[layout], 1);
		REQUIRE(groups.size() == 4);
		if (layout) {
			FlushBase(*domains[layout], tables[layout]);
		} else {
			for (auto group : groups) {
				FlushBase(*domains[layout], tables[layout], 1, group);
			}
		}
		sources[layout] = domains[layout]->CaptureSnapshot()->BaseFiles(tables[layout], 1, groups.front()).at(0);
		REQUIRE(domains[layout]->CaptureSnapshot()->GetPendingBaseBytes() == 0);
	}
	REQUIRE(domains[0]->Metrics().native_reserved_bytes == domains[1]->Metrics().native_reserved_bytes);
	const auto cbo =
	    RunQuery(writer, "SELECT current_setting('debug_enable_cbo')")->Collection().GetValue(0, 0).GetValue<bool>();
	const auto proof_path = FileSystem::GetEnvVariable("DUCKDB_ROCKS_BASE_SCALE_PROOF");
	unique_ptr<FileHandle> proof;
	if (!proof_path.empty()) {
		proof =
		    fs.OpenFile(proof_path + ".sql.csv", FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		auto header = string("cbo,phase,layout,operation,sample,duration_us,read_mode,candidate_rows,returned_rows,"
		                     "base_bytes,base_pages,delta_bytes,delta_pages,rows_pruned,native_rows\n");
		fs.Write(*proof, header.data(), header.size(), 0);
	}
	Execute(writer, "SET enable_profiling='no_output'");
	const auto report = [&](const string &phase, idx_t layout, const string &operation, idx_t sample, int64_t micros) {
		const auto info = RocksProfile(writer);
		bool empty_result = false;
		for (const auto &node : QueryProfiler::Get(*writer.context).GetTreeMap()) {
			empty_result = empty_result ||
			               node.second.get().GetOperatorMetrics().operator_type == PhysicalOperatorType::EMPTY_RESULT;
		}
		REQUIRE((!info.empty() || empty_result));
		if (!proof) {
			return;
		}
		auto text = std::to_string(cbo) + "," + phase + "," + std::to_string(layout) + "," + operation + "," +
		            std::to_string(sample) + "," + std::to_string(micros) + "," +
		            (info.empty() ? string("empty_result") : info.at("rocks_scan.read_mode"));
		for (auto key : {"rocks_scan.total.candidate_rows", "rocks_scan.total.returned_rows",
		                 "rocks_scan.total.base_bytes", "rocks_scan.total.base_pages_decoded",
		                 "rocks_scan.total.delta_bytes", "rocks_scan.total.delta_pages_decoded",
		                 "rocks_scan.total.rows_pruned", "rocks_scan.native.output_rows"}) {
			text += info.empty() ? ",NA" : "," + std::to_string(RocksCounter(info, key));
		}
		text += "\n";
		fs.Write(*proof, text.data(), text.size(), idx_t(proof->GetFileSize()));
		proof->Sync();
	};
	const auto query = [&](Connection &connection, idx_t layout, uint8_t kind, bool updated, bool deleted) {
		const auto table = layout ? string("base_b.main.t") : string("base_a.main.t");
		auto sql =
		    string("SELECT count(*),coalesce(sum(id),0)::BIGINT,coalesce(sum(length(value)),0)::BIGINT FROM ") + table;
		if (kind == 1) {
			sql += " WHERE id BETWEEN 524280 AND 524295";
		} else if (kind == 2) {
			sql += " WHERE value='" + changed_value + "'";
		}
		const auto start = std::chrono::steady_clock::now();
		auto result = RunQuery(connection, sql);
		const auto micros =
		    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
		const int64_t count = kind == 1 ? 16 : kind == 2 ? int64_t(updated) : int64_t(rows) - int64_t(deleted);
		const int64_t sum = kind == 1 ? 8388600 : kind == 2 ? 0 : int64_t(rows) * (rows - 1) / 2 - int64_t(deleted);
		const int64_t bytes = kind == 1   ? 1024
		                      : kind == 2 ? int64_t(updated) * changed_value.size()
		                                  : int64_t(rows * 64) - int64_t(deleted) * 64 +
		                                        int64_t(updated) * (int64_t(changed_value.size()) - 64);
		REQUIRE(result->RowCount() == 1);
		REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == count);
		REQUIRE(result->Collection().GetValue(1, 0).GetValue<int64_t>() == sum);
		REQUIRE(result->Collection().GetValue(2, 0).GetValue<int64_t>() == bytes);
		return micros;
	};
	const std::array<idx_t, 8> order {0, 1, 1, 0, 1, 0, 0, 1};
	const auto measure = [&](const string &phase, bool updated, bool deleted) {
		auto full_scan = [&] {
			const auto info = RocksProfile(writer);
			const auto bytes = RocksCounter(info, "rocks_scan.total.base_bytes");
			const auto cached = RocksCounter(info, "rocks_scan.total.base_cached_bytes");
			const auto pages = RocksCounter(info, "rocks_scan.total.base_pages_decoded");
			REQUIRE(pages > 0);
			REQUIRE(bytes + cached > 0);
			return std::make_pair(bytes + cached, pages);
		};
		std::array<decltype(full_scan()), 2> expected;
		for (uint8_t kind = 0; kind < 3; ++kind) {
			CAPTURE(phase, kind);
			for (idx_t layout = 0; layout < 2; ++layout) {
				query(writer, layout, kind, updated, deleted);
				if (kind == 0) {
					if (phase == "landed") {
						REQUIRE(RocksCounter(RocksProfile(writer), "rocks_scan.total.base_bytes") > 0);
					}
					expected[layout] = full_scan();
				}
			}
			std::array<idx_t, 2> samples {0, 0};
			for (auto layout : order) {
				const auto micros = query(writer, layout, kind, updated, deleted);
				if (kind == 0) {
					REQUIRE(full_scan() == expected[layout]);
				}
				report(phase, layout, std::to_string(kind), samples[layout]++, micros);
			}
		}
	};
	measure("landed", false, false);
	reader.BeginTransaction();
	query(reader, 0, 0, false, false);
	query(reader, 1, 0, false, false);
	for (idx_t step = 0; step < 10; ++step) {
		const auto layout = step < 2 ? step : order[step - 2];
		const auto table = layout ? string("base_b.main.t") : string("base_a.main.t");
		const auto start = std::chrono::steady_clock::now();
		auto result = RunQuery(writer, "UPDATE " + table + " SET value='" + changed_value + "' WHERE id=0");
		const auto micros =
		    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
		REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 1);
		if (step >= 2) {
			report("update", layout, "update", step - 2, micros);
		}
	}
	measure("updated", true, false);
	for (idx_t layout = 0; layout < 2; ++layout) {
		auto fold = domains[layout]->Begin();
		fold->BeginStatement();
		REQUIRE(fold->StageCompaction(tables[layout], 1, 1).column_folds == 1);
		fold->FinishStatement();
		REQUIRE(Commit(*fold).state == CommitState::COMMITTED);
	}
	measure("folded", true, false);
	for (idx_t layout = 0; layout < 2; ++layout) {
		const auto table = layout ? string("base_b.main.t") : string("base_a.main.t");
		const auto start = std::chrono::steady_clock::now();
		auto result = RunQuery(writer, "DELETE FROM " + table + " WHERE id=1");
		const auto micros =
		    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
		REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 1);
		report("delete", layout, "delete", 0, micros);
	}
	measure("deleted", true, true);
	for (idx_t layout = 0; layout < 2; ++layout) {
		auto rewrite = domains[layout]->Begin();
		rewrite->BeginStatement();
		const auto result =
		    rewrite->StageCompaction(tables[layout], 1, 1, CompactionOptions {CompactionMode::kRewriteRows});
		REQUIRE(result.row_rewrites == 1);
		REQUIRE(result.output_rows == 524287);
		rewrite->FinishStatement();
		REQUIRE(Commit(*rewrite).state == CommitState::COMMITTED);
	}
	measure("rewritten", true, true);
	query(reader, 0, 0, false, false);
	query(reader, 1, 0, false, false);
	reader.Commit();
	for (idx_t layout = 0; layout < 2; ++layout) {
		for (idx_t step = 0; step < 16; ++step) {
			domains[layout]->Reclaim(1);
		}
		REQUIRE(fs.FileExists(fs.JoinPath(roots[layout], sources[layout].relative_locator)) == bool(layout));
		const auto alias = layout ? string("base_b") : string("base_a");
		domains[layout].reset();
		Execute(writer, "DETACH " + alias);
		Execute(writer,
		        "ATTACH " + SQLString::ToString(roots[layout]) + " AS " + alias + " (TYPE rocks_sql_cost_test)");
		query(writer, layout, 0, true, true);
		query(writer, layout, 1, true, true);
		query(writer, layout, 2, true, true);
		Execute(writer, "DETACH " + alias);
	}
	REQUIRE(native->stats().active_merges == 0);
	REQUIRE(native->stats().active_iterators == 0);
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
	REQUIRE(native->pending_node_bytes() == 0);
}

TEST_CASE("SQL streams thousands of RGs through old snapshots overlays and repeated EOF", "[rocks_sql_many_groups]") {
	using migration::NativeResources;
	struct FixtureInfo final : StorageExtensionInfo {
		explicit FixtureInfo(std::shared_ptr<NativeResources> native) : native(std::move(native)) {
		}
		std::weak_ptr<NativeResources> native;
	};
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB host(nullptr, &config);
	Connection writer(host), reader(host);
	Execute(writer,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	auto native = domain_detail::CreateHostNativeResources(BufferManager::GetBufferManager(*host.instance));
	auto extension = CreateRocksStorageExtension();
	extension->storage_info = make_shared_ptr<FixtureInfo>(native);
	extension->attach = [](optional_ptr<StorageExtensionInfo> info, ClientContext &context, AttachedDatabase &attached,
	                       const string &, AttachInfo &attach, AttachOptions &) -> unique_ptr<Catalog> {
		NativeDeltaOptions backend;
		backend.native_resources = static_cast<FixtureInfo &>(*info).native.lock();
		rocks_storage::StorageOptions options;
		options.rowgroup_max_rows = 1;
		auto domain = make_shared_ptr<StorageDomain>(FileSystem::GetFileSystem(*context.db),
		                                             BufferManager::GetBufferManager(*context.db), attach.path, 1,
		                                             options, backend);
		return make_uniq<RocksCatalog>(attached, std::move(domain), attach.path);
	};
	StorageExtension::Register(DBConfig::GetConfig(*host.instance), "rocks_many_groups_test", extension);
	Execute(writer, "ATTACH " + SQLString::ToString(TestCreatePath("sql-many-groups")) +
	                    " AS many (TYPE rocks_many_groups_test)");
	Execute(writer, "CREATE TABLE many.main.t(id BIGINT PRIMARY KEY, value BIGINT)");
	constexpr idx_t count = 4096;
	for (idx_t key = 1; key <= count; ++key) {
		Execute(writer,
		        "INSERT INTO many.main.t VALUES (" + std::to_string(key) + "," + std::to_string(key * 10) + ")");
	}
	writer.BeginTransaction();
	auto domain = Catalog::GetCatalog(*writer.context, "many").Cast<RocksCatalog>().Domain();
	writer.Commit();
	const auto table = domain->CaptureSnapshot()->Tables().at(0);
	for (RowGroupId first = 1; first <= count; first += 64) {
		vector<RowGroupId> groups;
		for (RowGroupId group = first; group < first + 64; ++group) {
			groups.push_back(group);
		}
		auto flush = domain->Begin();
		flush->BeginStatement();
		CompactionOptions limits;
		limits.max_groups = 64;
		flush->StageBaseFlush(table, 1, groups, limits);
		flush->FinishStatement();
		REQUIRE(Commit(*flush).state == CommitState::COMMITTED);
	}
	const auto verify = [&](Connection &connection, int64_t rows, int64_t keys, int64_t values) {
		auto result = RunQuery(connection, "SELECT count(*),sum(id)::BIGINT,sum(value)::BIGINT FROM many.main.t");
		REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == rows);
		REQUIRE(result->Collection().GetValue(1, 0).GetValue<int64_t>() == keys);
		REQUIRE(result->Collection().GetValue(2, 0).GetValue<int64_t>() == values);
	};
	constexpr int64_t keys = int64_t(count) * (count + 1) / 2;
	reader.BeginTransaction();
	verify(reader, count, keys, keys * 10);
	Execute(writer, "UPDATE many.main.t SET value=999 WHERE id=1");
	Execute(writer, "DELETE FROM many.main.t WHERE id=2");
	verify(reader, count, keys, keys * 10);
	verify(writer, count - 1, keys - 2, keys * 10 - 30 + 999);
	Execute(writer, "BEGIN");
	Execute(writer, "INSERT INTO many.main.t VALUES (4097,40970)");
	verify(writer, count, keys - 2 + 4097, keys * 10 - 30 + 999 + 40970);
	Execute(writer, "ROLLBACK");
	verify(writer, count - 1, keys - 2, keys * 10 - 30 + 999);
	reader.Commit();
	verify(reader, count - 1, keys - 2, keys * 10 - 30 + 999);
	domain.reset();
	Execute(writer, "DETACH many");
	REQUIRE(native->stats().active_iterators == 0);
	REQUIRE(native->stats().active_merges == 0);
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
}

TEST_CASE("Same-table first writes wait before binding and can be interrupted", "[rocks_write_fifo_sql]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection writer(db);
	Execute(writer,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(writer,
	        "ATTACH " + SQLString::ToString(TestCreatePath("rocks-write-fifo-sql")) + " AS rocks (TYPE rocksdb)");
	Execute(writer, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY)");
	Execute(writer, "CREATE TABLE rocks.main.u(id BIGINT PRIMARY KEY)");
	writer.BeginTransaction();
	auto &queue = Catalog::GetCatalog(*writer.context, "rocks").Cast<RocksCatalog>().WriteQueue();
	writer.Commit();
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto head = make_uniq<RocksWriteQueue::Ticket>(queue, manager, "main", "t");
	auto check_wait = [&](const string &sql, bool should_wait = true) {
		INFO(sql);
		auto result = std::async(std::launch::async, [&] { return writer.Query(sql); });
		if (!should_wait) {
			auto status = result.wait_for(std::chrono::seconds(3));
			if (status != std::future_status::ready) {
				head.reset();
			}
			REQUIRE(status == std::future_status::ready);
			REQUIRE_FALSE(result.get()->HasError());
			return;
		}
		auto blocked = result.wait_for(std::chrono::milliseconds(150));
		writer.Interrupt();
		auto finished = result.wait_for(std::chrono::seconds(3));
		if (finished != std::future_status::ready) {
			head.reset();
		}
		auto response = result.get();
		writer.context->ClearInterrupt();
		REQUIRE(blocked == std::future_status::timeout);
		REQUIRE(finished == std::future_status::ready);
		REQUIRE(response->HasError());
		REQUIRE(response->GetErrorObject().Type() == ExceptionType::INTERRUPT);
	};
	check_wait("INSERT INTO rocks.main.T VALUES (1)");
	check_wait("INSERT INTO rocks.t VALUES (2)");
	Execute(writer, "USE rocks");
	check_wait("INSERT INTO t VALUES (3)");
	check_wait("SELECT count(*) FROM t", false);
	check_wait("INSERT INTO u VALUES (1)", false);
	check_wait("PREPARE w AS INSERT INTO t VALUES ($1)", false);
	check_wait("EXECUTE w(7)");
	check_wait("EXPLAIN INSERT INTO t VALUES (8)", false);
	writer.BeginTransaction();
	check_wait("INSERT INTO t VALUES (6)");
	writer.Rollback();
	writer.BeginTransaction();
	check_wait("SELECT count(*) FROM t", false);
	check_wait("INSERT INTO t VALUES (6)", false);
	writer.Rollback();
	Execute(writer, "SET immediate_transaction_mode=true");
	writer.BeginTransaction();
	check_wait("INSERT INTO t VALUES (6)", false);
	writer.Rollback();
	Execute(writer, "RESET immediate_transaction_mode");
	check_wait("UPDATE t SET id=5 WHERE id=3");
	check_wait("DELETE FROM t WHERE id=3");
	Execute(writer, "CREATE TEMP TABLE t(id BIGINT)");
	check_wait("INSERT INTO t VALUES (9)", false);
	check_wait("UPDATE main.t SET id=10 WHERE id=9", false);
	REQUIRE(RunQuery(writer, "SELECT id FROM temp.main.t")->Collection().GetValue(0, 0).GetValue<int64_t>() == 10);
	check_wait("DELETE FROM t WHERE id=10", false);
	REQUIRE(RunQuery(writer, "SELECT count(*) FROM temp.main.t")->Collection().GetValue(0, 0).GetValue<int64_t>() == 0);
	check_wait("INSERT INTO rocks.t VALUES (11)");
	check_wait("INSERT INTO rocks.main.t VALUES (11)");
	Execute(writer, "DROP TABLE temp.main.t");
	check_wait("INSERT INTO t VALUES (12)");
	Execute(writer, "CREATE SCHEMA rocks.alt");
	Execute(writer, "SET search_path='rocks.alt,rocks.main'");
	check_wait("INSERT INTO t VALUES (14)");
	check_wait("INSERT INTO rocks.t VALUES (15)");
	Execute(writer, "CREATE TABLE rocks.alt.t(id BIGINT PRIMARY KEY)");
	check_wait("INSERT INTO t VALUES (16)", false);
	check_wait("INSERT INTO rocks.t VALUES (17)", false);
	REQUIRE(RunQuery(writer, "SELECT sum(id) FROM rocks.alt.t")->Collection().GetValue(0, 0).GetValue<int64_t>() == 33);
	check_wait("INSERT INTO rocks.main.t VALUES (18)");
	head = make_uniq<RocksWriteQueue::Ticket>(queue, manager, "alt", "t");
	check_wait("INSERT INTO t VALUES (19)");
	check_wait("INSERT INTO rocks.t VALUES (20)");
	check_wait("DELETE FROM rocks.main.t WHERE id=21", false);
	head = make_uniq<RocksWriteQueue::Ticket>(queue, manager, "main", "t");
	Execute(writer, "ATTACH " + SQLString::ToString(TestCreatePath("fifo-other")) + " AS other (TYPE rocksdb)");
	Execute(writer, "SET search_path='other.main,rocks.main'");
	check_wait("INSERT INTO t VALUES (22)");
	check_wait("UPDATE main.t SET id=23 WHERE id=22");
	Execute(writer, "CREATE TABLE other.main.t(id BIGINT PRIMARY KEY)");
	check_wait("INSERT INTO t VALUES (24)", false);
	REQUIRE(RunQuery(writer, "SELECT id FROM other.main.t")->Collection().GetValue(0, 0).GetValue<int64_t>() == 24);
	check_wait("DELETE FROM rocks.main.t WHERE id=22");
	Execute(writer, "SET search_path='memory.main,rocks.main'");
	check_wait("INSERT INTO t VALUES (25)");
	Execute(writer, "CREATE TABLE memory.main.t(id BIGINT)");
	check_wait("INSERT INTO t VALUES (26)", false);
	REQUIRE(RunQuery(writer, "SELECT id FROM memory.main.t")->Collection().GetValue(0, 0).GetValue<int64_t>() == 26);
	Execute(writer, "USE rocks.main");
	head.reset();
	Execute(writer, "INSERT INTO t VALUES (4)");
	REQUIRE(writer.Query("INSERT INTO t VALUES (4)")->HasError());
	Execute(writer, "INSERT INTO t VALUES (5)");
	REQUIRE(RunQuery(writer, "SELECT count(*) FROM t")->Collection().GetValue(0, 0).GetValue<int64_t>() == 2);
	Execute(writer, "CREATE SCHEMA rocks.rocks");
	auto ambiguous = writer.Query("INSERT INTO rocks.t VALUES (13)");
	REQUIRE(ambiguous->HasError());
	REQUIRE(ambiguous->GetErrorObject().Type() == ExceptionType::BINDER);
	Execute(writer, "INSERT INTO rocks.main.t VALUES (13)");
}

static void AttachWithTwoRowsPerGroup(DuckDB &db, Connection &writer, const string &path) {
	auto extension = CreateRocksStorageExtension();
	extension->attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &context, AttachedDatabase &attached,
	                       const string &, AttachInfo &info, AttachOptions &) -> unique_ptr<Catalog> {
		rocks_storage::StorageOptions options;
		options.rowgroup_max_rows = 2;
		auto domain =
		    make_shared_ptr<StorageDomain>(FileSystem::GetFileSystem(*context.db),
		                                   BufferManager::GetBufferManager(*context.db), info.path, 1, options);
		return make_uniq<RocksCatalog>(attached, std::move(domain), info.path);
	};
	StorageExtension::Register(DBConfig::GetConfig(*db.instance), "rocks_conflict_test", extension);
	Execute(writer, "ATTACH " + SQLString::ToString(TestCreatePath(path)) + " AS rocks (TYPE rocks_conflict_test)");
	Execute(writer, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value BIGINT)");
}

static void CheckUnorderedWorkers(bool split) {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection writer(db), reader(db);
	Execute(writer,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(reader, "SET threads=4");
	if (split) {
		Execute(writer,
		        "ATTACH " + SQLString::ToString(TestCreatePath("rocks_split_workers")) + " AS rocks (TYPE rocksdb)");
		Execute(writer, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value BIGINT)");
		for (idx_t start = 1; start < 65540; start += 8192) {
			Execute(writer, "INSERT INTO rocks.main.t SELECT i, i*10 FROM range(" + std::to_string(start) + "," +
			                    std::to_string(MinValue<idx_t>(start + 8192, 65540)) + ") t(i)");
		}
		Execute(writer, "UPDATE rocks.main.t SET value=77 WHERE id=32769");
		Execute(writer, "DELETE FROM rocks.main.t WHERE id=32768");
	} else {
		AttachWithTwoRowsPerGroup(db, writer, "rocks_workers");
		Execute(writer, "INSERT INTO rocks.main.t VALUES (1,10),(2,20)");
		Execute(writer, "INSERT INTO rocks.main.t VALUES (3,30),(4,40)");
		Execute(writer, "INSERT INTO rocks.main.t VALUES (5,50),(6,60)");
	}
	Execute(writer, "UPDATE rocks.main.t SET value=33 WHERE id=3");
	Execute(writer, "DELETE FROM rocks.main.t WHERE id=4");
	reader.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*reader.context, "rocks").Cast<RocksCatalog>();
	auto &transaction = catalog.TransactionFor(*reader.context);
	auto &storage = transaction.Storage();
	const auto schema = *storage.CatalogName(0, "main");
	auto entry = catalog.Table(transaction, catalog.Schema(transaction, schema), *storage.CatalogName(schema, "t"));
	unique_ptr<FunctionData> bind;
	auto function = entry->GetScanFunction(*reader.context, bind, ScanReadMode::Full);
	REQUIRE(catalog.Domain()->CaptureSnapshot()->RowGroups(entry->oid, 1).size() == (split ? 1 : 3));
	TableFunctionInitInput init(bind.get(), vector<column_t> {0, 1}, vector<idx_t> {}, nullptr);
	auto global = function.init_global(*reader.context, init);
	REQUIRE(global->MaxThreads() >= 2);
	Execute(writer, "UPDATE rocks.main.t SET value=66 WHERE id=6");
	ThreadContext thread(*reader.context);
	ExecutionContext context(*reader.context, thread, nullptr);
	init.max_threads = 2;
	init.execution_order = PipelineExecutionOrder::UNORDERED;
	auto first = function.init_local(context, init, global.get());
	auto second = function.init_local(context, init, global.get());
	DataChunk output;
	output.Initialize(BufferManager::GetBufferManager(*db.instance).GetBufferAllocator(),
	                  {LogicalType::BIGINT, LogicalType::BIGINT});
	std::map<int64_t, int64_t> rows;
	idx_t second_rows = 0;
	for (;;) {
		bool progress = false;
		for (auto local : {first.get(), second.get()}) {
			TableFunctionInput input(bind.get(), local, global.get());
			function.function(*reader.context, input, output);
			if (local == second.get()) {
				second_rows += output.size();
			}
			for (idx_t row = 0; row < output.size(); ++row) {
				progress = true;
				REQUIRE(rows.emplace(output.GetValue(0, row).GetValue<int64_t>(),
				                     output.GetValue(1, row).GetValue<int64_t>())
				            .second);
			}
		}
		if (!progress) {
			break;
		}
	}
	std::map<int64_t, int64_t> expected {{1, 10}, {2, 20}, {3, 33}, {5, 50}, {6, 60}};
	if (split) {
		REQUIRE(second_rows > 0);
		for (int64_t id = 7; id <= 65539; ++id) {
			if (id != 32768) {
				expected.emplace(id, id == 32769 ? 77 : id * 10);
			}
		}
	}
	REQUIRE(rows == expected);
	transaction.Statement(*reader.context)->StatementEnd(*reader.context, nullptr);
	reader.Rollback();
}

TEST_CASE("Parallel keyless range scan preserves every row across uneven page ranges", "[rocks_scan_rg_workers]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection,
	        "ATTACH " + SQLString::ToString(TestCreatePath("rocks_range_workers")) + " AS rocks (TYPE rocksdb)");
	Execute(connection, "SET threads=4");
	Execute(connection, "CREATE TABLE rocks.main.t(i BIGINT)");
	for (idx_t start = 0; start < 262147; start += 8192) {
		Execute(connection, "INSERT INTO rocks.main.t SELECT i FROM range(" + std::to_string(start) + "," +
		                        std::to_string(MinValue<idx_t>(start + 8192, 262147)) + ") t(i)");
	}
	Execute(connection, "UPDATE rocks.main.t SET i=262147 WHERE i=0");
	Execute(connection, "DELETE FROM rocks.main.t WHERE i=131072");
	auto result = RunQuery(
	    connection, "SELECT count(*), count(DISTINCT i), min(i), max(i) FROM rocks.main.t WHERE i>=65000 AND i<262148");
	auto &rows = result->Collection();
	REQUIRE(rows.GetValue(0, 0).GetValue<int64_t>() == 197147);
	REQUIRE(rows.GetValue(1, 0).GetValue<int64_t>() == 197147);
	REQUIRE(rows.GetValue(2, 0).GetValue<int64_t>() == 65000);
	REQUIRE(rows.GetValue(3, 0).GetValue<int64_t>() == 262147);

	Execute(connection, "SET preserve_insertion_order=true");
	for (const auto &sql :
	     {"WITH s AS MATERIALIZED (SELECT i FROM rocks.main.t) SELECT i FROM s",
	      "SELECT i FROM rocks.main.t LIMIT 17 OFFSET 131064", "SELECT i FROM rocks.main.t WHERE i>=131070 LIMIT 19"}) {
		Execute(connection, "SET threads=1");
		auto serial = RunQuery(connection, sql);
		Execute(connection, "SET threads=4");
		auto parallel = RunQuery(connection, sql);
		REQUIRE(parallel->Equals(*serial));
	}
}

TEST_CASE("Rocks unordered source workers share one snapshot across groups and page ranges",
          "[rocks_scan_rg_workers]") {
	SECTION("Complete groups") {
		CheckUnorderedWorkers(false);
	}
	SECTION("Adjacent page ranges within one group") {
		CheckUnorderedWorkers(true);
	}
}

TEST_CASE("SQL reports the original maintenance fence and rejected appends remain unpublished",
          "[rocks_commit_conflict_reason]") {
	struct CommitObserver final : ClientContextState {
		void TransactionRollback(MetaTransaction &, ClientContext &, optional_ptr<ErrorData> error) override {
			if (error) {
				observed = *error;
			}
		}
		ErrorData observed;
	};
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection writer(db), reader(db);
	Execute(writer,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	AttachWithTwoRowsPerGroup(db, writer, "sql-maintenance-conflict-reason");
	Execute(writer, "INSERT INTO rocks.main.t VALUES (1,10),(2,20)");
	writer.BeginTransaction();
	auto domain = Catalog::GetCatalog(*writer.context, "rocks").Cast<RocksCatalog>().Domain();
	auto old = domain->CaptureSnapshot();
	const auto table = *old->CatalogName(*old->CatalogName(0, "main"), "t");
	Execute(writer, "INSERT INTO rocks.main.t VALUES (3,30)");
	const auto transaction_id = Catalog::GetCatalog(*writer.context, "rocks")
	                                .Cast<RocksCatalog>()
	                                .TransactionFor(*writer.context)
	                                .Storage()
	                                .TransactionId();
	auto observer = writer.context->GetContext().GetRegisteredState().GetOrCreate<CommitObserver>("rocks_commit_probe");
	REQUIRE(RunQuery(writer, "SELECT count(*) FROM rocks.main.t")->Collection().GetValue(0, 0).GetValue<int64_t>() ==
	        3);
	REQUIRE(RunQuery(reader, "SELECT count(*) FROM rocks.main.t")->Collection().GetValue(0, 0).GetValue<int64_t>() ==
	        2);
	auto maintenance = domain->BeginMaintenance(table, 1);
	maintenance->BeginStatement();
	REQUIRE(maintenance->StageBaseFlush(table, 1, 1).rows == 2);
	maintenance->FinishStatement();
	REQUIRE(Commit(*maintenance).state == CommitState::COMMITTED);
	const auto attempts = domain->Metrics().write_attempts;
	auto rejected = writer.Query("COMMIT");
	rejected->Complete();
	REQUIRE(rejected->HasError());
	INFO(rejected->GetError());
	REQUIRE(rejected->GetError().find("Storage transaction rejected by conflict validation") != string::npos);
	REQUIRE(rejected->GetError().find("reason=table write version changed") != string::npos);
	REQUIRE(rejected->GetError().find("(transaction_id=" + std::to_string(transaction_id) + ")") != string::npos);
	REQUIRE(observer->observed.HasError());
	REQUIRE(observer->observed.ExtraInfo().at("transaction_id") == std::to_string(transaction_id));
	REQUIRE(observer->observed.ExtraInfo().at("commit_state") == "REJECTED");
	REQUIRE(observer->observed.ExtraInfo().at("conflict_reason") == "table write version changed");
	REQUIRE(domain->Metrics().write_attempts == attempts);
	auto current = domain->CaptureSnapshot();
	REQUIRE(current->RowGroups(table, 1).size() == 1);
	REQUIRE_FALSE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(3))));
	const auto base = current->BaseFiles(table, 1, 1).at(0);
	REQUIRE(old->BaseFiles(table, 1, 1).empty());
	REQUIRE(old->Read(table, 1, 1, 0, 2, BOTH).data.GetValue(1, 1).GetValue<int64_t>() == 20);
	Execute(writer, "INSERT INTO rocks.main.t VALUES (3,30)");
	current = domain->CaptureSnapshot();
	REQUIRE(current->RowGroups(table, 1).size() == 2);
	REQUIRE(current->BaseFiles(table, 1, 1).at(0) == base);
	const auto target = current->Lookup(table, 1, EncodePrimaryKey(int64_t(3)));
	REQUIRE(target);
	REQUIRE(target->location.row_group_id != 1);
	REQUIRE(target->location.ordinal == 0);
	REQUIRE_FALSE(old->Lookup(table, 1, EncodePrimaryKey(int64_t(3))));
	auto result = RunQuery(reader, "SELECT count(*),sum(id),sum(value) FROM rocks.main.t");
	REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 3);
	REQUIRE(result->Collection().GetValue(1, 0).GetValue<int64_t>() == 6);
	REQUIRE(result->Collection().GetValue(2, 0).GetValue<int64_t>() == 60);
}

TEST_CASE("Default Rocks background maintenance measures durable foreground and snapshot lifecycle",
          "[.][rocks_background_cost]") {
	constexpr idx_t rows = 524288 + 8192, batch_rows = 8192;
	const auto proof_path = FileSystem::GetEnvVariable("DUCKDB_ROCKS_BASE_SCALE_PROOF");
	REQUIRE_FALSE(proof_path.empty());
	const bool diagnostic = !FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_IO_DIAGNOSTIC").empty();
	const bool overlap = !FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_BACKGROUND_OVERLAP").empty();
	REQUIRE((!overlap || !diagnostic));
	const bool overlap_probe = !FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_BACKGROUND_PROBE").empty();
	REQUIRE((!overlap_probe || overlap));
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	if (!overlap) {
		config.SetOptionByName("threads", Value::BIGINT(1));
		config.SetOptionByName("async_threads", Value::BIGINT(0));
	}
	DuckDB db(TestCreatePath("background-native.duckdb").c_str(), &config);
	Connection writer(db), old_reader(db);
	Execute(writer,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	const auto root = TestCreatePath("background-default-rocks");
	const auto attach = "ATTACH " + SQLString::ToString(root) + " AS bg (TYPE rocksdb)";
	Execute(writer, attach);
	Execute(writer, "CREATE TABLE bg.main.t(id BIGINT PRIMARY KEY, value VARCHAR)");
	Execute(writer, "CREATE TABLE oracle(id BIGINT PRIMARY KEY, value VARCHAR)");
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto proof = fs.OpenFile(proof_path + ".background.csv",
	                         FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
	idx_t offset = 0;
	auto append = [&](string line) {
		fs.Write(*proof, line.data(), line.size(), offset);
		offset += line.size();
	};
	append("phase,operation,path,sample,rows,duration_us,value\n");
	auto plans = fs.OpenFile(proof_path + ".background.plans.txt",
	                         FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
	idx_t plan_offset = 0;
	auto errors = fs.OpenFile(proof_path + ".background.errors.txt",
	                          FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
	idx_t error_offset = 0;
	auto record = [&](const string &phase, const string &operation, const string &path, idx_t sample, idx_t input,
	                  int64_t duration, uint64_t value = 0) {
		append(phase + "," + operation + "," + path + "," + std::to_string(sample) + "," + std::to_string(input) + "," +
		       std::to_string(duration) + "," + std::to_string(value) + "\n");
	};
	const auto epoch = std::chrono::steady_clock::now();
	auto micros = [](const std::chrono::steady_clock::time_point &start) {
		return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
	};
	const vector<string> targets {"bg.main.t", "oracle"};
	auto change = [&](const string &phase, const string &sql, idx_t count, idx_t sample) {
		const idx_t leading = sample % 2;
		for (auto path : {leading, 1 - leading}) {
			auto text = sql;
			text.replace(text.find("SOURCE"), 6, targets[path]);
			const bool profile = diagnostic && phase != "bulk";
			if (profile) {
				auto explain = RunQuery(writer, "EXPLAIN " + text);
				string plan = phase + ",sample=" + std::to_string(sample) + ",path=" + std::to_string(path) + "\n";
				for (idx_t row = 0; row < explain->RowCount(); ++row) {
					for (idx_t column = 0; column < explain->ColumnCount(); ++column) {
						plan += explain->Collection().GetValue(column, row).ToString() + "\n";
					}
				}
				fs.Write(*plans, plan.data(), plan.size(), plan_offset);
				plan_offset += plan.size();
				Execute(writer, "SET profiling_coverage='ALL'");
				Execute(writer, "SET enable_profiling='no_output'");
			}
			int64_t duration = 0;
			const auto request_start = std::chrono::steady_clock::now();
			for (idx_t attempt = 0; attempt < 2; ++attempt) {
				const auto start = std::chrono::steady_clock::now();
				auto result = writer.Query(text);
				result->Complete();
				duration = micros(start);
				if (!result->HasError()) {
					break;
				}
				const auto error = result->GetError();
				string detail = phase + ",sample=" + std::to_string(sample) + ",path=" + std::to_string(path) +
				                ",attempt=" + std::to_string(attempt) + "\n" + error + "\n";
				fs.Write(*errors, detail.data(), detail.size(), error_offset);
				error_offset += detail.size();
				errors->Sync();
				const bool rejected = error.find("Storage transaction rejected by conflict validation") != string::npos;
				record(phase, rejected ? "sync_rejected" : "sync_error", path ? "native_sql" : "rocks_sql", sample,
				       count, duration);
				INFO(error);
				const bool retryable = phase == "bulk" && path == 0 && attempt == 0 && rejected &&
				                       error.find("reason=table write version changed") != string::npos;
				if (!retryable) {
					record(phase, "sync_request_total_failed", path ? "native_sql" : "rocks_sql", sample, count,
					       micros(request_start));
				}
				REQUIRE(retryable);
			}
			if (overlap) {
				record(phase, "observation_elapsed_us", path ? "native_sql" : "rocks_sql", sample, count,
				       micros(epoch));
			}
			record(phase, "sync_request_total", path ? "native_sql" : "rocks_sql", sample, count,
			       micros(request_start));
			record(phase, profile ? "sync_commit_profiled" : "sync_commit", path ? "native_sql" : "rocks_sql", sample,
			       count, duration);
			if (profile) {
				bool saw_write = false, saw_scan = false;
				for (const auto &node : QueryProfiler::Get(*writer.context).GetTreeMap()) {
					const auto &metrics = node.second.get().GetOperatorMetrics();
					const auto &info = metrics.GetExtraInfo();
					const bool scan = info.find("rocks_scan.read_mode") != info.end();
					const bool write = metrics.operator_type == PhysicalOperatorType::UPDATE ||
					                   metrics.operator_type == PhysicalOperatorType::DELETE_OPERATOR;
					saw_write = saw_write || write;
					saw_scan = saw_scan || scan;
					record(phase,
					       scan    ? "operator_scan"
					       : write ? "operator_write"
					               : "operator_" + std::to_string(uint32_t(metrics.operator_type)),
					       path ? "native_work" : "rocks_work", sample, count, int64_t(metrics.time * 1000000),
					       metrics.elements_returned);
					if (scan) {
						for (const auto &entry : info) {
							if (entry.first.rfind("rocks_scan.total.", 0) == 0 ||
							    entry.first.rfind("rocks_scan.native.", 0) == 0) {
								record(phase, entry.first, "rocks_work", sample, 0, 0, std::stoull(entry.second));
							}
						}
					}
				}
				REQUIRE(saw_write);
				REQUIRE((path || saw_scan));
				Execute(writer, "PRAGMA disable_profiling");
				Execute(writer, "SET profiling_coverage='SELECT'");
			}
		}
	};
	auto equal = [](ColumnDataCollection &actual, ColumnDataCollection &expected) {
		string error;
		REQUIRE(ColumnDataCollection::ResultEquals(actual, expected, error, true));
	};
	auto get_domain = [&] {
		writer.BeginTransaction();
		auto result = Catalog::GetCatalog(*writer.context, "bg").Cast<RocksCatalog>().Domain();
		writer.Commit();
		return result;
	};
	auto domain = get_domain();
	TableId table;
	{
		auto initial = domain->CaptureSnapshot();
		table = *initial->CatalogName(*initial->CatalogName(0, "main"), "t");
		REQUIRE_FALSE(initial->Table(table).definition.base_storage.flush_wait_ms);
	}
	REQUIRE(domain->Options().base.compress_pages);
	record("configuration", "base_worker_enabled", "rocks", 0, 0, 0, 1);
	const auto defaults = domain->Options().base_storage_source();
	REQUIRE(defaults.flush_wait_ms == 30000);
	record("configuration", "base_flush_wait_ms", "rocks", 0, 0, 0, defaults.flush_wait_ms);
	for (const auto &setting : {"threads", "async_threads", "debug_enable_cbo"}) {
		auto value = RunQuery(writer, "SELECT current_setting('" + string(setting) + "')");
		record("configuration", setting, "host", 0, 0, 0, value->Collection().GetValue(0, 0).GetValue<uint64_t>());
	}
	auto state = [&](const string &phase) {
		if (overlap) {
			record(phase, "observation_elapsed_us", "rocks", 0, 0, micros(epoch));
		}
		auto view = domain->CaptureSnapshot();
		uint64_t live = 0, retired = 0, files = 0;
		auto cursor = view->OpenBaseFileScan();
		while (auto file = cursor->Next()) {
			++files;
			(file->references ? live : retired) += file->reference.file_size;
		}
		record(phase, "pending_bytes", "rocks", 0, 0, 0, view->GetPendingBaseBytes());
		record(phase, "base_files", "rocks", 0, 0, 0, files);
		record(phase, "live_base_bytes", "rocks", 0, 0, 0, live);
		record(phase, "retired_base_bytes", "rocks", 0, 0, 0, retired);
		record(phase, "groups", "rocks", 0, 0, 0, view->RowGroups(table, 1).size());
		StatsOptions limits;
		limits.collect_delta_layout = true;
		const auto stats = view->GetStats(table, 1, limits);
		REQUIRE_FALSE(stats.has_more);
		REQUIRE(stats.delta_layout);
		record(phase, "delta_chunks", "rocks", 0, 0, 0, stats.delta_layout->chunks.size());
		record(phase, "host_reserved_bytes", "host", 0, 0, 0,
		       BufferManager::GetBufferManager(*db.instance).GetUsedMemory());
		proof->Sync();
		return retired;
	};
	auto wait = [&](const string &phase, const std::function<bool()> &done) {
		const auto start = std::chrono::steady_clock::now();
		const auto deadline = start + std::chrono::seconds(120);
		while (!done() && std::chrono::steady_clock::now() < deadline) {
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
		}
		record(phase, "wait_for_state", "rocks", 0, 0, micros(start));
		REQUIRE(done());
		state(phase);
	};
	const vector<string> queries {"SELECT count(*),sum(id),sum(length(value)) FROM SOURCE WHERE id%7<>0",
	                              "SELECT count(*),coalesce(sum(id),0) FROM SOURCE WHERE value='hot'",
	                              "SELECT id%128,count(*),sum(length(value)) FROM SOURCE GROUP BY id%128 ORDER BY 1"};
	auto measure = [&](const string &phase) {
		state(phase);
		for (idx_t query = 0; query < queries.size(); ++query) {
			for (idx_t path = 0; path < targets.size(); ++path) {
				auto sql = queries[query];
				sql.replace(sql.find("SOURCE"), 6, targets[path]);

				auto explain = RunQuery(writer, "EXPLAIN " + sql);
				string text = phase + ",query=" + std::to_string(query) + ",path=" + std::to_string(path) + "\n";
				for (idx_t row = 0; row < explain->RowCount(); ++row) {
					for (idx_t column = 0; column < explain->ColumnCount(); ++column) {
						text += explain->Collection().GetValue(column, row).ToString() + "\n";
					}
				}
				fs.Write(*plans, text.data(), text.size(), plan_offset);
				plan_offset += text.size();
			}
			auto oracle_sql = queries[query];
			oracle_sql.replace(oracle_sql.find("SOURCE"), 6, targets[1]);
			auto expected = RunQuery(writer, oracle_sql);
			for (idx_t pass = 0; pass < 10; ++pass) {
				const idx_t path = pass < 2 ? pass : vector<idx_t> {0, 1, 1, 0, 1, 0, 0, 1}[pass - 2];
				auto sql = queries[query];
				sql.replace(sql.find("SOURCE"), 6, targets[path]);
				const auto start = std::chrono::steady_clock::now();
				auto result = RunQuery(writer, sql);
				const auto duration = micros(start);
				equal(result->Collection(), expected->Collection());
				if (pass >= 2) {
					record(phase, "query_" + std::to_string(query), path ? "native_sql" : "rocks_sql", pass - 2,
					       result->RowCount(), duration);
				}
			}
		}
		if (diagnostic) {
			for (idx_t query = 0; query < 2; ++query) {
				auto sql = queries[query];
				sql.replace(sql.find("SOURCE"), 6, targets[1]);
				auto expected = RunQuery(writer, sql);
				sql = queries[query];
				sql.replace(sql.find("SOURCE"), 6, targets[0]);
				Execute(writer, "SET enable_profiling='no_output'");
				auto result = RunQuery(writer, sql);
				const auto info = RocksProfile(writer);
				REQUIRE_FALSE(info.empty());
				equal(result->Collection(), expected->Collection());
				for (const auto &entry : info) {
					if (entry.first.rfind("rocks_scan.total.", 0) == 0) {
						record(phase, entry.first, "rocks_work", query, 0, 0, std::stoull(entry.second));
					}
				}
				Execute(writer, "PRAGMA disable_profiling");
			}
			state(phase + "_after_diagnostic");
		}
	};

	struct ReadSample {
		int64_t begin, end, count, sum;
		uint64_t process_cpu_ns = 0, scan_ns = 0, read_ns = 0, payload_ns = 0, auth_ns = 0;
	};
	struct ReadStream {
		unique_ptr<Connection> connection;
		vector<ReadSample> samples;
		std::exception_ptr error;
	};
	vector<unique_ptr<ReadStream>> readers;
	vector<std::jthread> read_workers;
	struct GateSample {
		int64_t begin, end;
		uint64_t process_cpu_ns;
	};
	vector<GateSample> gate_samples;
	std::exception_ptr gate_error;
	std::jthread gate_worker;
	if (overlap_probe) {
		gate_samples.reserve(10000);
		gate_worker = std::jthread([&](std::stop_token stop) {
			try {
				while (!stop.stop_requested()) {
					if (gate_samples.size() == 10000 || micros(epoch) >= 180000000) {
						throw InvalidInputException("Background gate probe exceeded its bounded window");
					}
					const auto cpu = ProcessCPUTimeNs();
					const auto begin = micros(epoch);
					const auto recovery = domain->NeedsRecovery();
					const auto end = micros(epoch);
					const auto after = ProcessCPUTimeNs();
					gate_samples.push_back({begin, end, after.first + after.second - cpu.first - cpu.second});
					if (recovery) {
						throw InvalidInputException("Background gate probe observed recovery required");
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(10));
				}
			} catch (...) {
				gate_error = std::current_exception();
			}
		});
	}
	if (overlap) {
		for (idx_t stream = 0; stream < 2; ++stream) {
			auto reader = make_uniq<ReadStream>();
			reader->connection = make_uniq<Connection>(db);
			reader->samples.reserve(4096);
			if (overlap_probe) {
				Execute(*reader->connection, "SET enable_profiling='no_output'");
			}
			readers.push_back(std::move(reader));
		}
		for (idx_t stream = 0; stream < readers.size(); ++stream) {
			read_workers.emplace_back([&, stream](std::stop_token stop) {
				auto &reader = *readers[stream];
				try {
					const string sql = "SELECT count(*),coalesce(sum(id),0)::BIGINT FROM bg.main.t" +
					                   string(stream ? " WHERE value='hot'" : "");
					while (!stop.stop_requested()) {
						if (reader.samples.size() == 4096 || micros(epoch) >= 180000000) {
							throw InvalidInputException("Background overlap reader exceeded its bounded window");
						}
						const auto cpu = overlap_probe ? ProcessCPUTimeNs() : std::pair<uint64_t, uint64_t> {};
						const auto begin = micros(epoch);
						auto result = reader.connection->Query(sql);
						result->Complete();
						const auto end = micros(epoch);
						if (result->HasError()) {
							throw InvalidInputException(result->GetError());
						}
						if (result->RowCount() != 1 || result->ColumnCount() != 2 ||
						    result->GetTypes()[0] != LogicalType::BIGINT ||
						    result->GetTypes()[1] != LogicalType::BIGINT) {
							throw InvalidInputException("Background overlap aggregate changed its result layout");
						}
						const auto count = result->Collection().GetValue(0, 0).GetValue<int64_t>();
						const auto sum = result->Collection().GetValue(1, 0).GetValue<int64_t>();
						const bool deleted = !stream && count == int64_t(rows - 2048);
						const auto prefix = deleted ? int64_t(rows) : count;
						const auto expected =
						    prefix * (prefix - 1) / 2 - (deleted ? int64_t(2048) * (100000 + 102047) / 2 : 0);
						const auto maximum = stream ? int64_t(4 * batch_rows) : int64_t(rows);
						if (count < 0 || count > maximum || (!deleted && count % batch_rows) || sum != expected) {
							throw InvalidInputException(
							    "Background overlap reader observed an invalid committed snapshot");
						}
						ReadSample sample {begin, end, count, sum};
						if (overlap_probe) {
							const auto after = ProcessCPUTimeNs();
							sample.process_cpu_ns = after.first + after.second - cpu.first - cpu.second;
							for (const auto &node : QueryProfiler::Get(*reader.connection->context).GetTreeMap()) {
								const auto &metrics = node.second.get().GetOperatorMetrics();
								const auto &info = metrics.GetExtraInfo();
								if (info.find("rocks_scan.read_mode") == info.end()) {
									continue;
								}
								sample.scan_ns += uint64_t(metrics.time * 1000000000);
								const auto add = [&](const char *key, uint64_t &value) {
									const auto entry = info.find(key);
									if (entry != info.end()) {
										value += std::stoull(entry->second);
									}
								};
								add("rocks_scan.total.read_data_ns", sample.read_ns);
								add("rocks_scan.total.base_payload_read_ns", sample.payload_ns);
								add("rocks_scan.total.base_payload_auth_ns", sample.auth_ns);
							}
						}
						reader.samples.push_back(sample);
						std::this_thread::sleep_for(std::chrono::milliseconds(50));
					}
				} catch (...) {
					reader.error = std::current_exception();
				}
			});
		}
	}
	for (idx_t first = 0; first < rows; first += batch_rows) {
		change("bulk",
		       "INSERT INTO SOURCE SELECT i,CASE WHEN i%19=0 THEN NULL ELSE rpad(i::VARCHAR,64,'x') END "
		       "FROM range(" +
		           std::to_string(first) + "," + std::to_string(first + batch_rows) + ") t(i)",
		       batch_rows, first / batch_rows);
	}
	measure("after_bulk");
	wait("base_landed", [&] { return domain->CaptureSnapshot()->GetPendingBaseBytes() == 0; });
	measure("base_landed");
	auto original = RunQuery(writer, "SELECT id,value FROM oracle ORDER BY id");
	old_reader.BeginTransaction();
	equal(RunQuery(old_reader, "SELECT id,value FROM bg.main.t ORDER BY id")->Collection(), original->Collection());
	for (idx_t batch = 0; batch < 4; ++batch) {
		change("updates",
		       "UPDATE SOURCE SET value='hot' WHERE id>=" + std::to_string(batch * batch_rows) + " AND id<" +
		           std::to_string((batch + 1) * batch_rows),
		       batch_rows, batch);
	}
	measure("after_updates");
	auto deltas_drained = [&] {
		StatsOptions limits;
		limits.collect_delta_layout = true;
		const auto stats = domain->CaptureSnapshot()->GetStats(table, 1, limits);
		return !stats.has_more && stats.delta_layout && stats.delta_layout->chunks.empty();
	};
	wait("fold_drained", deltas_drained);
	const auto groups = domain->CaptureSnapshot()->RowGroups(table, 1);
	if (!overlap) {
		measure("fold_drained");
		REQUIRE(deltas_drained());
		REQUIRE(domain->CaptureSnapshot()->RowGroups(table, 1) == groups);
	}
	change("delete", "DELETE FROM SOURCE WHERE id>=100000 AND id<102048", 2048, 0);
	measure("after_delete");
	wait("rewrite_published",
	     [&] { return domain->CaptureSnapshot()->RowGroups(table, 1) != groups && deltas_drained(); });
	measure("rewrite_published");
	equal(RunQuery(writer, "SELECT id,value FROM bg.main.t ORDER BY id")->Collection(),
	      RunQuery(writer, "SELECT id,value FROM oracle ORDER BY id")->Collection());
	equal(RunQuery(old_reader, "SELECT id,value FROM bg.main.t ORDER BY id")->Collection(), original->Collection());
	REQUIRE(state("snapshot_held") > 0);
	old_reader.Commit();
	wait("snapshot_released_gc", [&] {
		auto cursor = domain->CaptureSnapshot()->OpenBaseFileScan();
		while (auto file = cursor->Next()) {
			if (!file->references) {
				return false;
			}
		}
		return true;
	});
	if (overlap) {
		for (auto &worker : read_workers) {
			worker.request_stop();
		}
		for (auto &worker : read_workers) {
			worker.join();
		}
		if (overlap_probe) {
			gate_worker.request_stop();
			gate_worker.join();
			auto gate = fs.OpenFile(proof_path + ".background.gate.csv",
			                        FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
			string text = "begin_us,end_us,process_cpu_ns\n";
			for (const auto &sample : gate_samples) {
				text += std::to_string(sample.begin) + "," + std::to_string(sample.end) + "," +
				        std::to_string(sample.process_cpu_ns) + "\n";
			}
			fs.Write(*gate, text.data(), text.size(), 0);
			gate->Sync();
			if (gate_error) {
				std::rethrow_exception(gate_error);
			}
			REQUIRE_FALSE(gate_samples.empty());
		}
		auto reads = fs.OpenFile(proof_path + ".background.reads.csv",
		                         FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		string text = "stream,request,begin_us,end_us,count,sum_id\n";
		unique_ptr<FileHandle> detail;
		string details = "stream,request,process_cpu_ns,scan_ns,read_ns,payload_ns,auth_ns\n";
		if (overlap_probe) {
			detail = fs.OpenFile(proof_path + ".background.read_detail.csv",
			                     FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		}
		for (idx_t stream = 0; stream < readers.size(); ++stream) {
			const auto &reader = *readers[stream];
			for (idx_t request = 0; request < reader.samples.size(); ++request) {
				const auto &sample = reader.samples[request];
				text += std::to_string(stream) + "," + std::to_string(request) + "," + std::to_string(sample.begin) +
				        "," + std::to_string(sample.end) + "," + std::to_string(sample.count) + "," +
				        std::to_string(sample.sum) + "\n";
				if (overlap_probe) {
					details += std::to_string(stream) + "," + std::to_string(request) + "," +
					           std::to_string(sample.process_cpu_ns) + "," + std::to_string(sample.scan_ns) + "," +
					           std::to_string(sample.read_ns) + "," + std::to_string(sample.payload_ns) + "," +
					           std::to_string(sample.auth_ns) + "\n";
				}
			}
		}
		if (detail) {
			fs.Write(*detail, details.data(), details.size(), 0);
			detail->Sync();
		}
		fs.Write(*reads, text.data(), text.size(), 0);
		reads->Sync();
		for (const auto &reader : readers) {
			if (reader->error) {
				std::rethrow_exception(reader->error);
			}
			REQUIRE_FALSE(reader->samples.empty());
		}
		read_workers.clear();
		readers.clear();
	}
	const auto checkpoint = std::chrono::steady_clock::now();
	Execute(writer, "CHECKPOINT");
	record("final", "checkpoint", "native", 0, 0, micros(checkpoint));
	Execute(writer, "DETACH bg");
	domain.reset();
	const auto reopen = std::chrono::steady_clock::now();
	Execute(writer, attach);
	record("reopen", "attach", "rocks", 0, 0, micros(reopen));
	domain = get_domain();
	equal(RunQuery(writer, "SELECT id,value FROM bg.main.t ORDER BY id")->Collection(),
	      RunQuery(writer, "SELECT id,value FROM oracle ORDER BY id")->Collection());
	state("reopen");
	proof->Sync();
	plans->Sync();
}

TEST_CASE("Default Base reclamation records bounded progress after releasing an old snapshot",
          "[.][rocks_base_gc_cost]") {
	const auto file_mode = FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_GC_FILES");
	REQUIRE((file_mode.empty() || file_mode == "80"));
	const idx_t file_count = file_mode.empty() ? 8 : 80;
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB db(nullptr, &config);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto native = domain_detail::CreateHostNativeResources(manager);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	const auto root = TestCreatePath("default-base-gc-cost");
	auto domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, rocks_storage::StorageOptions {}, backend);
	const auto table = test_support::Seed(*domain);
	{
		auto insert = domain->Begin();
		insert->BeginStatement();
		DataChunk input;
		test_support::Rows(input, manager.GetBufferAllocator(),
		                   {{1, 10}, {2, 20}, {3, 30}, {4, 40}, {5, 50}, {6, 60}, {7, 70}, {8, 80}});
		insert->Stage(table, 1, MutationKind::INSERT, input, test_support::BOTH);
		insert->FinishStatement();
		REQUIRE(test_support::Commit(*insert).state == CommitState::COMMITTED);
	}
	test_support::FlushBase(*domain, table);
	auto old = domain->CaptureSnapshot();
	auto verify = [&](StorageSnapshot &snapshot, RowGroupId group) {
		auto values = snapshot.Read(table, 1, group, 0, 8, test_support::BOTH);
		REQUIRE(values.data.size() == 8);
		for (idx_t row = 0; row < 8; ++row) {
			REQUIRE(values.data.GetValue(0, row).GetValue<int64_t>() == int64_t(row + 1));
			REQUIRE(values.data.GetValue(1, row).GetValue<int64_t>() == int64_t((row + 1) * 10));
		}
	};
	vector<BaseFileRef> retired;
	RowGroupId group = 1;
	for (idx_t version = 0; version < file_count; ++version) {
		{
			auto current = domain->CaptureSnapshot();
			const auto files = current->BaseFiles(table, 1, group);
			REQUIRE(files.size() == 1);
			retired.push_back(files[0]);
		}
		auto rewrite = domain->Begin();
		rewrite->BeginStatement();
		rewrite->StageCompaction(table, 1, group, CompactionOptions {CompactionMode::kRewriteRows});
		rewrite->FinishStatement();
		REQUIRE(rewrite->HasWrites());
		REQUIRE(test_support::Commit(*rewrite).state == CommitState::COMMITTED);
		rewrite.reset();
		const auto groups = domain->CaptureSnapshot()->RowGroups(table, 1);
		REQUIRE(groups.size() == 1);
		REQUIRE(groups[0] != group);
		group = groups[0];
	}
	auto worker = std::make_shared<BaseMaintenance>(*db.instance, native);
	auto registration = worker->Register(domain);
	std::this_thread::sleep_for(std::chrono::seconds(2));
	verify(*old, 1);
	auto remaining = [&] {
		idx_t count = 0;
		for (const auto &file : retired) {
			count += fs.FileExists(fs.JoinPath(root, file.relative_locator));
		}
		return count;
	};
	REQUIRE(remaining() == retired.size());
	const auto proof_path = FileSystem::GetEnvVariable("DUCKDB_ROCKS_BASE_SCALE_PROOF");
	REQUIRE_FALSE(proof_path.empty());
	auto proof =
	    fs.OpenFile(proof_path + ".base_gc.csv", FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
	string header = "phase,elapsed_us,remaining,host_reserved_bytes,native_reserved_bytes\n";
	fs.Write(*proof, header.data(), header.size(), 0);
	const auto epoch = std::chrono::steady_clock::now();
	auto record = [&](const string &phase, idx_t count) {
		const auto elapsed =
		    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - epoch).count();
		auto row = phase + "," + std::to_string(elapsed) + "," + std::to_string(count) + "," +
		           std::to_string(manager.GetUsedMemory()) + "," +
		           std::to_string(domain->Metrics().native_reserved_bytes) + "\n";
		fs.Write(*proof, row.data(), row.size(), idx_t(proof->GetFileSize()));
		proof->Sync();
	};
	record("held", remaining());
	old.reset();
	record("released", remaining());
	idx_t previous = retired.size();
	while (remaining() && std::chrono::steady_clock::now() - epoch < std::chrono::seconds(120)) {
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		const auto count = remaining();
		if (count != previous) {
			record("progress", count);
			previous = count;
		}
	}
	REQUIRE(remaining() == 0);
	{
		auto current = domain->CaptureSnapshot();
		verify(*current, group);
		const auto files = current->BaseFiles(table, 1, group);
		REQUIRE(files.size() == 1);
		REQUIRE(fs.FileExists(fs.JoinPath(root, files[0].relative_locator)));
	}
	registration.reset();
	worker.reset();
	domain.reset();
	domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, rocks_storage::StorageOptions {}, backend);
	{
		auto reopened = domain->CaptureSnapshot();
		verify(*reopened, group);
	}
	record("reopened", remaining());
}

namespace {
struct MultiwriterProgress {
	static constexpr int64_t WINDOW_US = 30000000;
	int64_t last = 0;
	int64_t longest = 0;
	int64_t next_window = 0;

	void Record(int64_t end, int64_t duration) {
		if (end >= duration) {
			return;
		}
		if (end / WINDOW_US == next_window) {
			++next_window;
		}
		longest = MaxValue(longest, end - last);
		last = end;
	}

	int64_t LongestGap(int64_t duration) const {
		return MaxValue(longest, duration - last);
	}
};
} // namespace

TEST_CASE("Multiwriter progress includes gaps across windows and both endpoints", "[rocks_multiwriter_progress]") {
	constexpr int64_t duration = 60000000;
	MultiwriterProgress progress;
	progress.Record(10391582, duration);
	progress.Record(42373196, duration);
	REQUIRE(progress.next_window == 2);
	REQUIRE(progress.LongestGap(duration) == 31981614);

	MultiwriterProgress boundary;
	boundary.Record(30000000, duration);
	REQUIRE(boundary.next_window == 0);
	REQUIRE(boundary.LongestGap(duration) == MultiwriterProgress::WINDOW_US);
	MultiwriterProgress tail;
	tail.Record(29999999, duration);
	tail.Record(duration + 1, duration);
	REQUIRE(tail.LongestGap(duration) == 30000001);
	MultiwriterProgress head;
	head.Record(30000001, duration);
	REQUIRE(head.LongestGap(duration) == 30000001);
}

TEST_CASE("Sustained small commits measure independent writers with default maintenance",
          "[.][rocks_multiwriter_cost]") {
	constexpr idx_t batch_rows = 64, max_requests = 4096;
	const bool smoke = !FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_WRITERS_SMOKE").empty();
	const bool profile = !FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_WRITER_PROFILE").empty();
	const auto mutation_mode = FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_WRITER_MUTATIONS");
	const auto swap_mode = FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_WRITER_SWAP_RANGES");
	REQUIRE((swap_mode.empty() || swap_mode == "1"));
	REQUIRE((mutation_mode.empty() || mutation_mode == "1"));
	const bool mutations = !mutation_mode.empty();
	const auto tablet_mode = FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_WRITER_TABLETS");
	const auto gc_mode = FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_WRITER_GC");
	const auto stability_mode = FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_WRITER_STABILITY");
	const auto reclaim_mode = FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_WRITER_NATIVE_RECLAIM");
	REQUIRE((reclaim_mode.empty() || reclaim_mode == "1" || reclaim_mode == "continuous" || reclaim_mode == "profile" ||
	         reclaim_mode == "timing"));
	const bool native_profile = reclaim_mode == "profile";
	const bool native_timing = reclaim_mode == "timing";
	const bool native_reclaim = !reclaim_mode.empty();
	const bool continuous_reclaim = reclaim_mode == "continuous" || native_profile || native_timing;
	REQUIRE((tablet_mode.empty() || tablet_mode == "2"));
	REQUIRE((gc_mode.empty() || gc_mode == "1"));
	REQUIRE((stability_mode.empty() || stability_mode == "1" || stability_mode == "debt"));
	const bool stability = !stability_mode.empty();
	const bool observe_debt = stability_mode == "debt";
	const bool multiple_tablets = !tablet_mode.empty(), check_gc = !gc_mode.empty();
	REQUIRE((mutations || (!multiple_tablets && !check_gc)));
	REQUIRE((!stability || (mutations && multiple_tablets && check_gc && (!smoke || observe_debt) && !profile)));
	const idx_t request_stride = mutations && smoke ? 256 : max_requests;
	const idx_t seed_rows = smoke ? (mutations ? 32768 : 8192) : 524288 + 8192;
	const auto seconds = smoke                               ? (continuous_reclaim ? 12 : 2)
	                     : observe_debt                      ? 600
	                     : (native_profile || native_timing) ? 120
	                     : stability                         ? 180
	                                                         : 60;
	const auto selected_case = FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_WRITER_CASE");
	REQUIRE((selected_case.empty() || selected_case == "rocks_1" || selected_case == "rocks_2" ||
	         selected_case == "native_1" || selected_case == "native_2"));
	REQUIRE((!stability || selected_case == "rocks_2"));
	REQUIRE((!native_reclaim ||
	         (mutations && multiple_tablets && check_gc && (!profile || native_profile) &&
	          (!stability || continuous_reclaim) && (selected_case == "rocks_1" || selected_case == "rocks_2"))));
	REQUIRE((!observe_debt || continuous_reclaim));
	REQUIRE((!native_profile || (profile && !stability && selected_case == "rocks_2")));
	REQUIRE((!native_timing || (!profile && (!stability || observe_debt) && selected_case == "rocks_2")));
	const auto proof_path = FileSystem::GetEnvVariable("DUCKDB_ROCKS_BASE_SCALE_PROOF");
	REQUIRE_FALSE(proof_path.empty());
	DBConfig observer_config;
	observer_config.SetOptionByName("threads", Value::BIGINT(1));
	observer_config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB observer(nullptr, &observer_config);
	auto &fs = FileSystem::GetFileSystem(*observer.instance);
	auto open = [&](const string &suffix, const string &header) {
		auto file =
		    fs.OpenFile(proof_path + suffix, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		auto text = header;
		fs.Write(*file, text.data(), text.size(), 0);
		return file;
	};
	auto writes = open(".multiwriter.writes.csv", "case,client,request,begin_us,end_us,status,rows\n");
	auto reads = open(".multiwriter.reads.csv", "case,stream,request,begin_us,end_us,rows,batches,sum_id\n");
	auto states = open(".multiwriter.state.csv", "case,phase,elapsed_us,pending_bytes,files,live_bytes,retired_bytes,"
	                                             "host_reserved_bytes,native_reserved_bytes,write_attempts\n");
	auto config_file = open(".multiwriter.config.csv", "case,setting,value\n");
	auto prepare = open(".multiwriter.prepare.csv", "case,batch,attempt,operation,status,duration_us\n");
	auto diagnostic =
	    open(".multiwriter.profile.csv", "case,stream,request,begin_us,end_us,node,operator_type,metric,value\n");
	auto statement_file =
	    open(".multiwriter.statements.csv",
	         native_timing ? "case,client,request,operation,begin_us,end_us,status\n"
	                       : "case,client,request,operation,begin_us,end_us,status,thread_cpu_ns,process_cpu_ns\n");
	auto mutation_profile = open(".multiwriter.mutation_profile.csv",
	                             "case,client,request,operation,begin_us,end_us,node,operator_type,metric,value\n");
	auto geometry = open(".multiwriter.geometry.csv", "case,tablet,row_group,object_id,file_bytes\n");
	auto gc = open(".multiwriter.gc.csv", "case,phase,elapsed_us,object_id,relative_locator,physical_exists\n");
	auto errors = open(".multiwriter.errors.txt", "");
	auto plans = open(".multiwriter.plans.txt", "");
	auto native_file = native_reclaim ? open(".multiwriter.native_reclaim.csv",
	                                         "case,phase,pass,begin_us,end_us,status,input_bytes,closures,has_more,"
	                                         "clean_skipped,sequence_before,sequence_after,horizon\n")
	                                  : nullptr;
	auto space_file = observe_debt ? open(".multiwriter.space.csv", "case,phase,elapsed_us,sst_files,sst_bytes,"
	                                                                "wal_files,wal_bytes,base_files,base_bytes\n")
	                               : nullptr;
	auto append = [&](FileHandle &file, string text) {
		fs.Write(file, text.data(), text.size(), idx_t(file.GetFileSize()));
	};
	auto pattern = [](const string &id) {
		return "CASE WHEN " + id + "%19=0 THEN NULL ELSE rpad(" + id + "::VARCHAR,64,'x') END";
	};
	auto known_rejection = [](QueryResult &result) {
		const auto &extra = result.GetErrorObject().ExtraInfo();
		const auto commit = extra.find("commit_state");
		return commit != extra.end()
		           ? commit->second == "REJECTED"
		           : result.GetError().find("Storage transaction rejected by conflict validation") != string::npos;
	};
	for (const idx_t clients : {idx_t(1), idx_t(2)}) {
		for (idx_t path = 0; path < 2; ++path) {
			const bool rocks = clients == 1 ? path == 0 : path == 1;
			const string label = string(rocks ? "rocks" : "native") + "_" + std::to_string(clients);
			if (!selected_case.empty() && selected_case != label) {
				continue;
			}
			const bool swap_ranges = !swap_mode.empty();
			REQUIRE((!swap_ranges || (mutations && clients == 2)));
			// The same permutation maps writers to ranges and receipt buckets back to writers.
			auto exchange_range = [swap_ranges](idx_t index) {
				return swap_ranges && index < 2 ? 1 - index : index;
			};
			const auto database_path = TestCreatePath("multiwriter-" + label + ".duckdb");
			const auto root = TestCreatePath("multiwriter-" + label + "-rocks");
			const string target = rocks ? "mw.main.t" : "t";
			const auto attach = "ATTACH " + SQLString::ToString(root) + " AS mw (TYPE rocksdb)";
			vector<uint32_t> committed;
			auto verify = [&](Connection &connection) {
				Execute(connection, "CREATE OR REPLACE TEMP TABLE mw_receipts(bucket BIGINT)");
				REQUIRE_FALSE(committed.empty());
				string insert = "INSERT INTO mw_receipts VALUES ";
				for (idx_t i = 0; i < committed.size(); ++i) {
					insert += (i ? ",(" : "(") + std::to_string(committed[i]) + ")";
				}
				Execute(connection, insert);
				auto expected_sql = "WITH ids AS (SELECT i AS id FROM range(" + std::to_string(seed_rows) +
				                    ") r(i) UNION ALL SELECT " + std::to_string(seed_rows) + "+bucket*" +
				                    std::to_string(batch_rows) + "+i FROM mw_receipts,range(" +
				                    std::to_string(batch_rows) + ") r(i)) SELECT id," + pattern("id") +
				                    " AS value FROM ids ORDER BY id";
				if (mutations) {
					expected_sql = "SELECT i,CASE WHEN bucket IS NULL THEN " + pattern("i") +
					               " ELSE CASE WHEN i%19=0 THEN NULL ELSE rpad(i::VARCHAR,64,'y') END END FROM range(" +
					               std::to_string(seed_rows) +
					               ") r(i) LEFT JOIN mw_receipts ON bucket=i//64 "
					               "WHERE bucket IS NULL OR i%64<32 ORDER BY i";
				}
				auto expected = RunQuery(connection, expected_sql);
				auto actual = RunQuery(connection, "SELECT id,value FROM " + target + " ORDER BY id");
				string error;
				REQUIRE(ColumnDataCollection::ResultEquals(actual->Collection(), expected->Collection(), error, true));
			};
			{
				DBConfig config;
				config.SetOptionByName("allow_unsigned_extensions", true);
				DuckDB db(database_path.c_str(), &config);
				Connection coordinator(db), old_reader(db);
				if (rocks) {
					Execute(coordinator, "LOAD " + SQLString::ToString(TestBuildDirectory() +
					                                                   "/extension/rocksdb/rocksdb.duckdb_extension"));
					Execute(coordinator, attach);
				}
				Execute(coordinator, "CREATE TABLE " + target + "(id BIGINT PRIMARY KEY,value VARCHAR)");
				shared_ptr<StorageDomain> domain;
				TableId table_id = 0;
				if (rocks) {
					coordinator.BeginTransaction();
					auto &catalog = Catalog::GetCatalog(*coordinator.context, "mw").Cast<RocksCatalog>();
					domain = catalog.Domain();
					if (multiple_tablets) {
						auto &native = catalog.TransactionFor(*coordinator.context);
						native.SetReadWrite();
						auto &storage = native.Storage();
						storage.BeginStatement();
						table_id = ReplaceEmptyTableTablets(storage, {1, 2});
						storage.FinishStatement();
					}
					coordinator.Commit();
					REQUIRE(domain->Options().base_storage_source().flush_wait_ms == 30000);
					REQUIRE(domain->Options().base.compress_pages);
				}
				for (const auto &setting : {"threads", "async_threads", "debug_enable_cbo", "memory_limit"}) {
					auto value = RunQuery(coordinator, "SELECT current_setting('" + string(setting) + "')");
					append(*config_file,
					       label + "," + setting + "," + value->Collection().GetValue(0, 0).ToString() + "\n");
				}
				append(*config_file, label + ",tablets," + std::to_string(multiple_tablets ? 2 : 1) + "\n" + label +
				                         ",check_gc," + std::to_string(check_gc) + "\n");
				append(*config_file, label + ",swap_ranges," + std::to_string(swap_ranges) + "\n");
				append(*config_file, label + ",mutations," + std::to_string(mutations) + "\n" + label +
				                         ",request_stride," + std::to_string(request_stride) + "\n" + label +
				                         ",profile," + std::to_string(profile) + "\n" + label + ",seconds," +
				                         std::to_string(seconds) + "\n" + label + ",batch_rows,64\n" + label +
				                         ",think_ms,20\n" + label + ",seed_rows," + std::to_string(seed_rows) + "\n");
				if (domain) {
					const auto &options = domain->Options();
					const auto policy = domain->BaseStorageDefaults();
					const migration::NativeResourceOptions native;
					const std::pair<const char *, uint64_t> values[] = {
					    {"flush_wait_ms", policy.flush_wait_ms},
					    {"l0_target_bytes", policy.l0_target_bytes},
					    {"l1_target_bytes", policy.l1_target_bytes},
					    {"base_compress", options.base.compress_pages},
					    {"base_page_rows", options.base.page_rows},
					    {"rg_max_rows", options.rowgroup_max_rows},
					    {"delta_rows_per_range", options.delta_rows_per_range},
					    {"max_transaction_bytes", options.max_transaction_bytes},
					    {"native_default_cache_bytes", native.cache_bytes},
					    {"native_default_wbm_bytes", native.write_buffer_bytes},
					    {"native_default_io_bytes_per_second", native.io_bytes_per_second},
					    {"native_default_merge_lanes", native.merge_lanes}};
					for (const auto &entry : values) {
						append(*config_file, label + "," + entry.first + "," + std::to_string(entry.second) + "\n");
					}
				}
				auto wait_landed = [&] {
					const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
					while (domain->CaptureSnapshot()->GetPendingBaseBytes() &&
					       std::chrono::steady_clock::now() < deadline) {
						std::this_thread::sleep_for(std::chrono::milliseconds(100));
					}
					REQUIRE(domain->CaptureSnapshot()->GetPendingBaseBytes() == 0);
				};
				for (idx_t first = 0; first < seed_rows; first += 8192) {
					const auto sql = "INSERT INTO " + target + " SELECT i," + pattern("i") + " FROM range(" +
					                 std::to_string(first) + "," + std::to_string(first + 8192) + ") r(i)";
					if (rocks && multiple_tablets) {
						const auto begin = std::chrono::steady_clock::now();
						auto transaction = domain->Begin();
						transaction->BeginStatement();
						for (TabletId tablet : {TabletId(1), TabletId(2)}) {
							auto input =
							    RunQuery(coordinator, "SELECT i," + pattern("i") + " FROM range(" +
							                              std::to_string(first) + "," + std::to_string(first + 8192) +
							                              ") r(i) WHERE i%2=" + std::to_string(tablet - 1));
							while (auto chunk = input->Fetch()) {
								transaction->Stage(table_id, tablet, MutationKind::INSERT, *chunk, test_support::BOTH);
							}
						}
						transaction->FinishStatement();
						const auto outcome = test_support::Commit(*transaction);
						const auto duration = std::chrono::duration_cast<std::chrono::microseconds>(
						                          std::chrono::steady_clock::now() - begin)
						                          .count();
						append(*prepare, label + "," + std::to_string(first / 8192) + ",0,seed_api," +
						                     (outcome.state == CommitState::COMMITTED  ? "1"
						                      : outcome.state == CommitState::REJECTED ? "2"
						                                                               : "3") +
						                     "," + std::to_string(duration) + "\n");
						prepare->Sync();
						REQUIRE(outcome.state == CommitState::COMMITTED);
						continue;
					}
					bool complete = false;
					for (idx_t attempt = 0; attempt < 2; ++attempt) {
						const auto begin = std::chrono::steady_clock::now();
						auto result = coordinator.Query(sql);
						result->Complete();
						const auto duration = std::chrono::duration_cast<std::chrono::microseconds>(
						                          std::chrono::steady_clock::now() - begin)
						                          .count();
						const bool rejected = result->HasError() && rocks && known_rejection(*result);
						append(*prepare, label + "," + std::to_string(first / 8192) + "," + std::to_string(attempt) +
						                     ",seed_insert," + (result->HasError() ? (rejected ? "2" : "3") : "1") +
						                     "," + std::to_string(duration) + "\n");
						if (!result->HasError()) {
							complete = true;
							break;
						}
						const auto error = result->GetError();
						append(*errors, label + ",phase=seed,batch=" + std::to_string(first / 8192) +
						                    ",attempt=" + std::to_string(attempt) + "\n" + error + "\n");
						prepare->Sync();
						errors->Sync();
						INFO(error);
						REQUIRE((rejected && attempt == 0 &&
						         error.find("reason=table write version changed") != string::npos));
						const auto wait_start = std::chrono::steady_clock::now();
						wait_landed();
						const auto waited = std::chrono::duration_cast<std::chrono::microseconds>(
						                        std::chrono::steady_clock::now() - wait_start)
						                        .count();
						append(*prepare, label + "," + std::to_string(first / 8192) + "," + std::to_string(attempt) +
						                     ",wait_landed,1," + std::to_string(waited) + "\n");
					}
					REQUIRE(complete);
				}

				if (rocks && !smoke) {
					wait_landed();
				} else if (!rocks) {
					Execute(coordinator, "CHECKPOINT");
				}
				if (rocks && multiple_tablets) {
					auto view = domain->CaptureSnapshot();
					std::map<ObjectId, TabletId> owners;
					for (TabletId tablet : {TabletId(1), TabletId(2)}) {
						REQUIRE(view->RowGroups(table_id, tablet) == vector<RowGroupId> {1});
						if (smoke) {
							continue;
						}
						const auto files = view->BaseFiles(table_id, tablet, 1);
						REQUIRE(files.size() == 1);
						const auto &file = files.front();
						REQUIRE(owners.emplace(file.object_id, tablet).second);
						auto physical =
						    fs.OpenFile(fs.JoinPath(root, file.relative_locator), FileFlags::FILE_FLAGS_READ);
						REQUIRE(physical->GetFileSize() == int64_t(file.file_size));
						append(*geometry, label + "," + std::to_string(tablet) + ",1," +
						                      std::to_string(file.object_id) + "," + std::to_string(file.file_size) +
						                      "\n");
					}
					geometry->Sync();
				}
				if (native_reclaim) {
					domain->Flush();
					append(*config_file, label + ",native_reclaim,1\n" + label + ",native_seed_flush,1\n");
				}
				old_reader.BeginTransaction();
				REQUIRE(RunQuery(old_reader, "SELECT count(*) FROM " + target)
				            ->Collection()
				            .GetValue(0, 0)
				            .GetValue<int64_t>() == int64_t(seed_rows));
				struct WriteSample {
					int64_t begin, end;
					uint8_t state;
					string error;
				};
				struct StatementSample {
					idx_t request;
					string operation;
					int64_t begin, end;
					uint8_t status;
					std::array<uint64_t, 2> counters;
				};
				struct Writer {
					unique_ptr<Connection> connection;
					std::array<std::atomic<uint8_t>, max_requests> ack {};
					std::atomic<idx_t> issued {0};
					vector<WriteSample> samples;
					vector<StatementSample> statements;
					vector<string> profiles;
					std::exception_ptr error;
				};
				struct ReadSample {
					int64_t begin, end, rows, batches, sum;
				};
				struct Reader {
					unique_ptr<Connection> connection;
					vector<ReadSample> samples;
					vector<string> profiles;
					std::exception_ptr error;
				};
				vector<unique_ptr<Writer>> writers;
				vector<unique_ptr<Reader>> readers;
				for (idx_t client = 0; client < clients; ++client) {
					auto stream = make_uniq<Writer>();
					stream->connection = make_uniq<Connection>(db);
					Execute(*stream->connection, "SET max_execution_time=10000");
					stream->samples.reserve(max_requests);
					if ((profile || native_timing) && mutations) {
						stream->statements.reserve(4 * request_stride);
					}
					if (profile && mutations) {
						Execute(*stream->connection, "SET enable_profiling='no_output'");
						stream->profiles.reserve(2 * ((request_stride + 31) / 32));
					}
					writers.push_back(std::move(stream));
				}
				vector<string> queries;
				for (idx_t stream = 0; stream < 2; ++stream) {
					auto reader = make_uniq<Reader>();
					reader->connection = make_uniq<Connection>(db);
					Execute(*reader->connection, "SET max_execution_time=10000");
					reader->samples.reserve(max_requests);
					if (profile) {
						Execute(*reader->connection, "SET enable_profiling='no_output'");
						reader->profiles.reserve((max_requests + 31) / 32);
					}
					string sql = "SELECT CASE WHEN id<" + std::to_string(seed_rows) + " THEN -1 ELSE (id-" +
					             std::to_string(seed_rows) +
					             ")//64 END::BIGINT AS bucket,count(*)::BIGINT,sum(id)::BIGINT,count(*) FILTER "
					             "(WHERE value IS DISTINCT FROM " +
					             pattern("id") + ")::BIGINT FROM " + target +
					             (stream ? " WHERE value LIKE '%7x%'" : "") + " GROUP BY bucket ORDER BY bucket";
					if (mutations) {
						sql = "SELECT (id//64)::BIGINT bucket,count(*)::BIGINT,sum(id)::BIGINT,"
						      "count(*) FILTER (WHERE value IS DISTINCT FROM " +
						      pattern("id") +
						      ")::BIGINT,count(*) FILTER (WHERE value IS DISTINCT FROM CASE WHEN id%19=0 THEN NULL "
						      "ELSE rpad(id::VARCHAR,64,'y') END)::BIGINT FROM " +
						      target + (stream ? " WHERE value LIKE '%7x%'" : "") + " GROUP BY bucket ORDER BY bucket";
					}
					auto plan = RunQuery(coordinator, "EXPLAIN " + sql);
					string text = label + ",stream=" + std::to_string(stream) + "\n";
					for (idx_t row = 0; row < plan->RowCount(); ++row) {
						text += plan->Collection().GetValue(1, row).ToString() + "\n";
					}
					append(*plans, text);
					RunQuery(*reader->connection, sql);
					queries.push_back(sql);
					readers.push_back(std::move(reader));
				}
				std::array<int64_t, 2> seed_counts {}, seed_sums {};
				for (idx_t id = 0; id < seed_rows; ++id) {
					++seed_counts[0];
					seed_sums[0] += int64_t(id);
					if (id % 10 == 7 && id % 19 != 0) {
						++seed_counts[1];
						seed_sums[1] += int64_t(id);
					}
				}
				std::atomic<bool> go {false}, fatal {false};
				std::atomic<idx_t> ready {0};
				std::chrono::steady_clock::time_point epoch;
				auto elapsed = [&] {
					return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() -
					                                                             epoch)
					    .count();
				};
				struct NativeSample {
					int64_t begin, end;
					uint32_t closures;
					bool denied, has_more;
				};
				vector<NativeSample> native_samples;
				native_samples.reserve(native_reclaim ? 128 : 0);
				uint32_t running_pass = 0;
				idx_t running_horizon = 0;
				const idx_t horizon_count = continuous_reclaim ? (observe_debt ? (smoke ? 3 : 30)
				                                                  : (native_profile || native_timing) && !smoke ? 6
				                                                  : stability                                   ? 9
				                                                                                                : 3)
				                                               : 1;
				NativeReclaimOptions running_options;
				running_options.max_closures = 1;
				auto reclaim_step = [&](const string &phase, idx_t pass, NativeReclaimOptions &options, idx_t horizon) {
					REQUIRE(pass < 64);
					const auto before = domain->Metrics().native_sequence;
					const auto begin = elapsed();
					NativeReclaimStats result;
					bool denied = false;
					int64_t end = begin;
					try {
						result = domain->ReclaimNative(options);
						end = elapsed();
					} catch (const OutOfMemoryException &error) {
						end = elapsed();
						denied = true;
						REQUIRE_FALSE(domain->NeedsRecovery());
						append(*errors, label + ",native_phase=" + phase + ",pass=" + std::to_string(pass) + "\n" +
						                    error.what() + "\n");
						errors->Sync();
					}
					REQUIRE(result.closures_compacted <= 1);
					REQUIRE(result.input_bytes <= options.max_input_bytes);
					native_samples.push_back({begin, end, result.closures_compacted, denied, result.has_more});
					append(*native_file,
					       label + "," + phase + "," + std::to_string(pass) + "," + std::to_string(begin) + "," +
					           std::to_string(end) + (denied ? ",denied," : ",accepted,") +
					           std::to_string(result.input_bytes) + "," + std::to_string(result.closures_compacted) +
					           "," + (denied ? "" : std::to_string(result.has_more)) + "," +
					           (denied ? "" : std::to_string(result.clean_seed_candidates_skipped)) + "," +
					           std::to_string(before) + "," + std::to_string(domain->Metrics().native_sequence) + "," +
					           std::to_string(horizon) + "\n");
					native_file->Sync();
					if (denied || !result.has_more) {
						return true;
					}
					REQUIRE(result.continuation);
					options.continuation = result.continuation;
					return false;
				};
				vector<std::jthread> workers;
				for (idx_t client = 0; client < clients; ++client) {
					workers.emplace_back([&, client](std::stop_token stop) {
						auto &stream = *writers[client];
						auto run_statement = [&](const string &operation, const string &text) {
							const bool collect = (profile || native_timing) && mutations;
							const bool collect_cpu = profile && mutations;
							const auto thread_before = collect_cpu ? ThreadCPUTimeNs() : 0;
							const auto cpu_before = collect_cpu ? ProcessCPUTimeNs() : std::pair<uint64_t, uint64_t> {};
							const auto begin = collect ? elapsed() : 0;
							auto result = stream.connection->Query(text);
							result->Complete();
							if (collect) {
								const auto end = elapsed();
								const auto thread_after = collect_cpu ? ThreadCPUTimeNs() : 0;
								const auto cpu_after =
								    collect_cpu ? ProcessCPUTimeNs() : std::pair<uint64_t, uint64_t> {};
								const auto request = stream.samples.size();
								const uint8_t status =
								    result->HasError() ? (rocks && known_rejection(*result) ? 2 : 3) : 1;
								stream.statements.push_back(
								    {request,
								     operation,
								     begin,
								     end,
								     status,
								     {thread_after - thread_before,
								      cpu_after.first + cpu_after.second - cpu_before.first - cpu_before.second}});
								if (profile && !result->HasError() && request % 32 == 0 &&
								    (operation == "UPDATE" || operation == "DELETE")) {
									const auto prefix = label + "," + std::to_string(client) + "," +
									                    std::to_string(request) + "," + operation + "," +
									                    std::to_string(begin) + "," + std::to_string(end) + ",";
									stream.profiles.push_back(CaptureStorageOperatorProfile(*stream.connection, prefix, text));
								}
							}
							return result;
						};
						ready.fetch_add(1);
						while (!go.load() && !stop.stop_requested()) {
							std::this_thread::yield();
						}
						try {
							while (!stop.stop_requested() && !fatal.load() && elapsed() < int64_t(seconds) * 1000000) {
								const auto request = stream.samples.size();
								if (request == request_stride) {
									throw InvalidInputException("Multiwriter request budget exhausted");
								}
								const auto first = (mutations ? 0 : seed_rows) +
								                   (exchange_range(client) * request_stride + request) * batch_rows;
								const auto sql = "INSERT INTO " + target + " SELECT i," + pattern("i") +
								                 " FROM range(" + std::to_string(first) + "," +
								                 std::to_string(first + batch_rows) + ") r(i)";
								const auto begin = elapsed();
								stream.issued.store(request + 1);
								auto result = run_statement(mutations ? "BEGIN" : "INSERT", mutations ? "BEGIN" : sql);
								if (mutations && !result->HasError()) {
									const auto low = std::to_string(first), middle = std::to_string(first + 32),
									           high = std::to_string(first + batch_rows);
									for (const string &change :
									     {"UPDATE " + target +
									          " SET value=CASE WHEN id%19=0 THEN NULL ELSE "
									          "rpad(id::VARCHAR,64,'y') END WHERE id>=" +
									          low + " AND id<" + middle,
									      "DELETE FROM " + target + " WHERE id>=" + middle + " AND id<" + high}) {
										result = run_statement(
										    change.compare(0, 6, "UPDATE") == 0 ? "UPDATE" : "DELETE", change);
										if (result->HasError()) {
											auto rollback = run_statement("ROLLBACK", "ROLLBACK");
											if (rollback->HasError()) {
												throw InvalidInputException(rollback->GetError());
											}
											break;
										}
										if (result->ColumnCount() != 1 || result->RowCount() != 1 ||
										    result->Collection().GetValue(0, 0).GetValue<int64_t>() != 32) {
											throw InvalidInputException("Mutation statement changed its target count");
										}
									}
									if (!result->HasError()) {
										result = run_statement("COMMIT", "COMMIT");
									}
								}
								const auto end = elapsed();
								uint8_t state = 1;
								string error;
								if (result->HasError()) {
									error = result->GetError();
									const bool rejected = rocks && known_rejection(*result);
									state = rejected ? 2 : 3;
								} else if (!mutations && (result->ColumnCount() != 1 || result->RowCount() != 1 ||
								                          result->Collection().GetValue(0, 0).GetValue<int64_t>() !=
								                              int64_t(batch_rows))) {
									throw InvalidInputException("Multiwriter insert ACK changed its count");
								}
								stream.samples.push_back({begin, end, state, std::move(error)});
								stream.ack[request].store(state);
								if (state == 3) {
									throw InvalidInputException(stream.samples.back().error);
								}
								std::this_thread::sleep_for(std::chrono::milliseconds(20));
							}
						} catch (...) {
							stream.error = std::current_exception();
							fatal.store(true);
						}
					});
				}
				for (idx_t stream_id = 0; stream_id < readers.size(); ++stream_id) {
					workers.emplace_back([&, stream_id](std::stop_token stop) {
						auto &stream = *readers[stream_id];
						ready.fetch_add(1);
						while (!go.load() && !stop.stop_requested()) {
							std::this_thread::yield();
						}
						try {
							while (!stop.stop_requested() && !fatal.load() && elapsed() < int64_t(seconds) * 1000000) {
								if (stream.samples.size() == max_requests) {
									throw InvalidInputException("Multiwriter reader budget exhausted");
								}
								std::array<std::array<uint8_t, max_requests>, 2> required {}, seen {};
								for (idx_t client = 0; client < clients; ++client) {
									for (idx_t request = 0; request < max_requests; ++request) {
										required[client][request] = writers[client]->ack[request].load() == 1;
									}
								}
								const auto begin = elapsed();
								auto result = stream.connection->Query(queries[stream_id]);
								result->Complete();
								const auto end = elapsed();
								if (result->HasError()) {
									throw InvalidInputException(result->GetError());
								}
								if (profile && stream.samples.size() % 32 == 0) {
									const auto prefix = label + "," + std::to_string(stream_id) + "," +
									                    std::to_string(stream.samples.size()) + "," +
									                    std::to_string(begin) + "," + std::to_string(end) + ",";
									stream.profiles.push_back(
									    CaptureStorageOperatorProfile(*stream.connection, prefix, queries[stream_id]));
								}
								auto result_rows = result->Collection().GetRows();
								if (mutations) {
									if (result->ColumnCount() != 5) {
										throw InvalidInputException("Mutation read changed layout");
									}
									for (const auto &type : result->GetTypes()) {
										if (type != LogicalType::BIGINT) {
											throw InvalidInputException("Mutation read changed types");
										}
									}
									vector<uint8_t> visible(seed_rows / batch_rows, 0);
									int64_t total = 0, sum = 0, previous = -1;
									for (idx_t row = 0; row < result->RowCount(); ++row) {
										const auto bucket = result_rows.GetValue(0, row).GetValue<int64_t>();
										if (bucket <= previous || bucket < 0 || idx_t(bucket) >= visible.size()) {
											throw InvalidInputException("Mutation read returned an invalid bucket");
										}
										previous = bucket;
										const auto count = result_rows.GetValue(1, row).GetValue<int64_t>();
										const bool changed = !stream_id && count == 32;
										int64_t expected_count = 0, expected_sum = 0;
										const idx_t first = idx_t(bucket) * batch_rows;
										for (idx_t id = first; id < first + (changed ? 32 : batch_rows); ++id) {
											if (!stream_id || (id % 10 == 7 && id % 19 != 0)) {
												++expected_count;
												expected_sum += int64_t(id);
											}
										}
										if (count != expected_count ||
										    result_rows.GetValue(2, row).GetValue<int64_t>() != expected_sum ||
										    result_rows.GetValue(changed ? 4 : 3, row).GetValue<int64_t>() != 0) {
											throw InvalidInputException(
											    "Mutation read observed a partial transaction or invalid value");
										}
										visible[idx_t(bucket)] = changed ? 2 : 1;
										total += expected_count;
										sum += expected_sum;
									}
									for (idx_t bucket = 0; bucket < visible.size(); ++bucket) {
										const bool changed = stream_id ? visible[bucket] == 0 : visible[bucket] == 2;
										if (!stream_id && !visible[bucket]) {
											throw InvalidInputException("Mutation read lost an entire bucket");
										}
										const idx_t client = exchange_range(bucket / request_stride);
										const idx_t request = bucket % request_stride;
										if (client >= clients) {
											if (changed) {
												throw InvalidInputException(
												    "Mutation read changed an untouched bucket");
											}
											continue;
										}
										const auto state = writers[client]->ack[request].load();
										if ((changed && (state == 2 || writers[client]->issued.load() <= request)) ||
										    (!changed && required[client][request])) {
											throw InvalidInputException(
											    "Mutation read disagrees with transaction receipts");
										}
									}
									stream.samples.push_back({begin, end, total, int64_t(result->RowCount()), sum});
									std::this_thread::sleep_for(std::chrono::milliseconds(50));
									continue;
								}
								if (result->ColumnCount() != 4 || result->RowCount() == 0) {
									throw InvalidInputException("Multiwriter read changed its result layout");
								}
								for (const auto &type : result->GetTypes()) {
									if (type != LogicalType::BIGINT) {
										throw InvalidInputException("Multiwriter read changed its result types");
									}
								}
								int64_t total = 0, sum = 0, previous = -2;
								for (idx_t row = 0; row < result->RowCount(); ++row) {
									const auto bucket = result_rows.GetValue(0, row).GetValue<int64_t>();
									if ((row == 0 && bucket != -1) || bucket <= previous || bucket < -1 ||
									    bucket >= int64_t(clients * max_requests)) {
										throw InvalidInputException("Multiwriter read returned an invalid batch");
									}
									previous = bucket;
									const idx_t first = bucket < 0 ? 0 : seed_rows + idx_t(bucket) * batch_rows;
									const idx_t count = bucket < 0 ? seed_rows : batch_rows;
									int64_t expected_count = bucket < 0 ? seed_counts[stream_id] : 0;
									int64_t expected_sum = bucket < 0 ? seed_sums[stream_id] : 0;
									for (idx_t id = first; bucket >= 0 && id < first + count; ++id) {
										if (!stream_id || (id % 10 == 7 && id % 19 != 0)) {
											++expected_count;
											expected_sum += int64_t(id);
										}
									}
									if (result_rows.GetValue(1, row).GetValue<int64_t>() != expected_count ||
									    result_rows.GetValue(2, row).GetValue<int64_t>() != expected_sum ||
									    result_rows.GetValue(3, row).GetValue<int64_t>() != 0) {
										throw InvalidInputException(
										    "Multiwriter read observed a partial batch or invalid value");
									}
									if (bucket >= 0) {
										const auto client = idx_t(bucket) / max_requests,
										           request = idx_t(bucket) % max_requests;
										if (writers[client]->ack[request].load() == 2) {
											throw InvalidInputException("Multiwriter read observed a rejected batch");
										}
										seen[client][request] = 1;
									}
									total += expected_count;
									sum += expected_sum;
								}
								for (idx_t client = 0; client < clients; ++client) {
									for (idx_t request = 0; request < max_requests; ++request) {
										if (required[client][request] && !seen[client][request]) {
											throw InvalidInputException(
											    "Multiwriter read lost a previously confirmed batch");
										}
									}
								}

								stream.samples.push_back({begin, end, total, int64_t(result->RowCount()), sum});
								std::this_thread::sleep_for(std::chrono::milliseconds(50));
							}
						} catch (...) {
							stream.error = std::current_exception();
							fatal.store(true);
						}
					});
				}
				uint64_t initial_files = 0, current_retired_bytes = 0;
				bool saw_pending = false, saw_publication = false;
				int64_t next_space_sample = 0;
				auto observe_space = [&](const string &phase) {
					if (!space_file) {
						return;
					}
					const auto now = go.load() ? elapsed() : 0;
					if ((phase == "running" || phase == "gc_wait") && now < next_space_sample) {
						return;
					}
					next_space_sample = now + (smoke ? 1000000 : 30000000);
					const auto sizes = test_support::ObserveStorageFiles(fs, root);
					append(*space_file, label + "," + phase + "," + std::to_string(now) + "," +
					                        std::to_string(sizes.sst_files) + "," + std::to_string(sizes.sst_bytes) +
					                        "," + std::to_string(sizes.wal_files) + "," +
					                        std::to_string(sizes.wal_bytes) + "," + std::to_string(sizes.base_files) +
					                        "," + std::to_string(sizes.base_bytes) + "\n");
					space_file->Sync();
				};
				auto state = [&](const string &phase) {
					uint64_t pending = 0, files = 0, live = 0, retired = 0;
					if (domain) {
						auto view = domain->CaptureSnapshot();
						pending = view->GetPendingBaseBytes();
						auto cursor = view->OpenBaseFileScan();
						while (auto file = cursor->Next()) {
							++files;
							(file->references ? live : retired) += file->reference.file_size;
						}
					}
					current_retired_bytes = retired;
					append(*states, label + "," + phase + "," + std::to_string(go.load() ? elapsed() : 0) + "," +
					                    std::to_string(pending) + "," + std::to_string(files) + "," +
					                    std::to_string(live) + "," + std::to_string(retired) + "," +
					                    std::to_string(BufferManager::GetBufferManager(*db.instance).GetUsedMemory()) +
					                    "," + std::to_string(domain ? domain->Metrics().native_reserved_bytes : 0) +
					                    "," + std::to_string(domain ? domain->Metrics().write_attempts : 0) + "\n");
					if (phase == "running") {
						saw_pending = saw_pending || pending != 0;
						saw_publication = saw_publication || files > initial_files;
					}
					observe_space(phase);
					return files;
				};
				initial_files = state("ready");
				while (ready.load() != clients + readers.size()) {
					std::this_thread::yield();
				}
				epoch = std::chrono::steady_clock::now();
				go.store(true);
				while (!fatal.load() && elapsed() < int64_t(seconds) * 1000000) {
					state("running");
					if (native_reclaim && running_horizon < horizon_count &&
					    elapsed() >= (smoke && continuous_reclaim ? 100000 : 1000000) +
					                     int64_t(running_horizon) * (smoke ? 500000 : 20000000)) {
						if (!running_pass && continuous_reclaim) {
							const auto begin = elapsed();
							domain->Flush();
							append(*config_file, label + ",native_horizon_" + std::to_string(running_horizon) +
							                         "_flush_begin_us," + std::to_string(begin) + "\n" + label +
							                         ",native_horizon_" + std::to_string(running_horizon) +
							                         "_flush_end_us," + std::to_string(elapsed()) + "\n");
							config_file->Sync();
						}
						const auto running_finished =
						    reclaim_step("running", running_pass++, running_options, running_horizon);
						if (running_finished && (!continuous_reclaim || !native_samples.back().denied)) {
							if (continuous_reclaim) {
								REQUIRE_FALSE(native_samples.back().has_more);
							}
							++running_horizon;
							running_pass = 0;
							running_options = NativeReclaimOptions {};
							running_options.max_closures = 1;
						}
					}
					std::this_thread::sleep_for(std::chrono::seconds(1));
				}
				for (auto &worker : workers) {
					worker.request_stop();
				}
				for (auto &worker : workers) {
					worker.join();
				}
				state("stopped");
				vector<idx_t> successful(clients, 0);
				const auto duration_us = int64_t(seconds) * 1000000;
				auto check_progress = [&](const MultiwriterProgress &progress) {
					if (observe_debt && !smoke) {
						CHECK(progress.next_window == duration_us / MultiwriterProgress::WINDOW_US);
						CHECK(progress.LongestGap(duration_us) <= MultiwriterProgress::WINDOW_US);
					}
				};
				auto save_error = [&](std::exception_ptr error, const string &source) {
					if (!error) {
						return;
					}
					try {
						std::rethrow_exception(error);
					} catch (const std::exception &ex) {
						append(*errors, label + "," + source + "\n" + ex.what() + "\n");
					} catch (...) {
						append(*errors, label + "," + source + ",untyped exception\n");
					}
				};
				for (idx_t client = 0; client < clients; ++client) {
					const auto &stream = *writers[client];
					MultiwriterProgress progress;

					for (idx_t request = 0; request < stream.samples.size(); ++request) {
						const auto &sample = stream.samples[request];
						append(*writes, label + "," + std::to_string(client) + "," + std::to_string(request) + "," +
						                    std::to_string(sample.begin) + "," + std::to_string(sample.end) + "," +
						                    std::to_string(sample.state) + ",64\n");
						if (sample.state == 1) {
							progress.Record(sample.end, duration_us);
							committed.push_back(uint32_t(exchange_range(client) * request_stride + request));
							++successful[client];
						}
						if (!sample.error.empty()) {
							append(*errors, label + ",client=" + std::to_string(client) +
							                    ",request=" + std::to_string(request) + "\n" + sample.error + "\n");
						}
					}
					for (const auto &step : stream.statements) {
						string row = label + "," + std::to_string(client) + "," + std::to_string(step.request) + "," +
						             step.operation + "," + std::to_string(step.begin) + "," +
						             std::to_string(step.end) + "," + std::to_string(step.status);
						if (!native_timing) {
							for (const auto value : step.counters) {
								row += "," + std::to_string(value);
							}
						}
						append(*statement_file, row + "\n");
					}
					for (const auto &captured : stream.profiles) {
						append(*mutation_profile, captured);
					}
					save_error(stream.error, "writer=" + std::to_string(client));
					INFO("writer=" + std::to_string(client));
					check_progress(progress);
				}
				for (idx_t stream_id = 0; stream_id < readers.size(); ++stream_id) {
					const auto &stream = *readers[stream_id];
					MultiwriterProgress progress;
					save_error(stream.error, "reader=" + std::to_string(stream_id));
					for (const auto &captured : stream.profiles) {
						append(*diagnostic, captured);
					}
					for (idx_t request = 0; request < stream.samples.size(); ++request) {
						const auto &sample = stream.samples[request];
						progress.Record(sample.end, duration_us);
						append(*reads, label + "," + std::to_string(stream_id) + "," + std::to_string(request) + "," +
						                   std::to_string(sample.begin) + "," + std::to_string(sample.end) + "," +
						                   std::to_string(sample.rows) + "," + std::to_string(sample.batches) + "," +
						                   std::to_string(sample.sum) + "\n");
					}
					INFO("reader=" + std::to_string(stream_id));
					check_progress(progress);
				}
				writes->Sync();
				reads->Sync();
				diagnostic->Sync();
				statement_file->Sync();
				mutation_profile->Sync();
				errors->Sync();
				for (const auto &stream : writers) {
					if (stream->error) {
						std::rethrow_exception(stream->error);
					}
				}
				for (const auto &stream : readers) {
					if (stream->error) {
						std::rethrow_exception(stream->error);
					}
					REQUIRE_FALSE(stream->samples.empty());
				}
				for (auto count : successful) {
					REQUIRE(count > 0);
				}
				if (native_reclaim) {
					bool overlap = false;
					for (const auto &sample : native_samples) {
						if (!sample.closures) {
							continue;
						}
						for (const auto &stream : writers) {
							for (const auto &write : stream->samples) {
								overlap = overlap ||
								          (write.state == 1 && write.begin < sample.end && write.end > sample.begin);
							}
						}
					}
					append(*config_file, label + ",native_ack_overlap," + (overlap ? "1\n" : "0\n"));
					config_file->Sync();
					REQUIRE(overlap);
				}
				workers.clear();
				writers.clear();
				readers.clear();
				if (rocks && !smoke) {
					if (!mutations) {
						REQUIRE(saw_pending);
						REQUIRE(saw_publication);
					}
					wait_landed();
					state("drained");
					if (mutations && multiple_tablets && check_gc && !native_reclaim) {
						StatsOptions stats_options;
						stats_options.collect_visible_rows = true;
						stats_options.collect_delta_layout = true;
						const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
						for (;;) {
							bool clean = true;
							auto view = domain->CaptureSnapshot();
							for (auto tablet : {TabletId(1), TabletId(2)}) {
								auto stats = view->GetStats(table_id, tablet, stats_options);
								REQUIRE_FALSE(stats.has_more);
								REQUIRE(stats.visible_row_count);
								REQUIRE(stats.delta_layout);
								clean = clean && stats.row_count == *stats.visible_row_count &&
								        stats.delta_layout->chunks.empty();
							}
							if (clean) {
								append(*config_file, label + ",debt_cleared_us," + std::to_string(elapsed()) + "\n");
								config_file->Sync();
								break;
							}
							REQUIRE(std::chrono::steady_clock::now() < deadline);
							view.reset();
							std::this_thread::sleep_for(std::chrono::milliseconds(250));
						}
					}
				}
				verify(coordinator);
				auto old = RunQuery(old_reader, "SELECT id,value FROM " + target + " ORDER BY id");
				auto original = RunQuery(coordinator, "SELECT i," + pattern("i") + " FROM range(" +
				                                          std::to_string(seed_rows) + ") r(i) ORDER BY i");
				string error;
				REQUIRE(ColumnDataCollection::ResultEquals(old->Collection(), original->Collection(), error, true));
				old.reset();
				original.reset();
				vector<BaseFileRef> protected_files;
				if (rocks && check_gc) {
					auto view = domain->CaptureSnapshot();
					auto cursor = view->OpenBaseFileScan();
					while (auto file = cursor->Next()) {
						if (file->references) {
							continue;
						}
						REQUIRE(protected_files.size() < 256);
						protected_files.push_back(file->reference);
						REQUIRE(fs.FileExists(fs.JoinPath(root, file->reference.relative_locator)));
						append(*gc, label + ",protected," + std::to_string(elapsed()) + "," +
						                std::to_string(file->reference.object_id) + "," +
						                file->reference.relative_locator + ",1\n");
					}
					if (!smoke) {
						REQUIRE_FALSE(protected_files.empty());
					}
					gc->Sync();
				}
				old_reader.Commit();
				if (rocks && check_gc) {
					state("old_released");
					const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
					while (current_retired_bytes && std::chrono::steady_clock::now() < deadline) {
						std::this_thread::sleep_for(std::chrono::seconds(1));
						state("gc_wait");
					}
					REQUIRE(current_retired_bytes == 0);
					for (const auto &file : protected_files) {
						REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, file.relative_locator)));
						append(*gc, label + ",removed," + std::to_string(elapsed()) + "," +
						                std::to_string(file.object_id) + "," + file.relative_locator + ",0\n");
					}
					state("gc_drained");
					gc->Sync();
					states->Sync();
					verify(coordinator);
				}
				if (native_reclaim) {
					const auto running_count = native_samples.size();
					NativeReclaimOptions limits;
					limits.max_closures = 1;
					bool complete = false;
					for (idx_t pass = 0; pass < 64; ++pass) {
						if (reclaim_step("released", pass, limits, running_horizon)) {
							complete = !native_samples.back().denied && !native_samples.back().has_more;
							break;
						}
					}
					verify(coordinator);
					REQUIRE(complete);
					REQUIRE(running_count > 0);
					observe_space("native_drained");
					if (continuous_reclaim) {
						REQUIRE(running_horizon == horizon_count);
					}
					REQUIRE(std::any_of(native_samples.begin(), native_samples.begin() + running_count,
					                    [](const NativeSample &sample) { return sample.closures > 0; }));
				}
				if (rocks) {
					Execute(coordinator, "DETACH mw");
					domain.reset();
					Execute(coordinator, attach);
					verify(coordinator);
					observe_space("reopened");
				} else {
					Execute(coordinator, "CHECKPOINT");
				}
			}
			if (!rocks) {
				DuckDB reopened(database_path.c_str());
				Connection connection(reopened);
				verify(connection);
			}
			prepare->Sync();
			states->Sync();
			config_file->Sync();
			plans->Sync();
		}
	}
}

TEST_CASE("Text range work distinguishes endpoint bytes, columns, projections and evaluation mode",
          "[rocks_scan_text_work]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB db(nullptr, &config);
	Connection connection(db);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection,
	        "ATTACH " + SQLString::ToString(TestCreatePath("rocks-text-work")) + " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(a VARCHAR, b VARCHAR)");
	Execute(connection, "INSERT INTO rocks.main.t SELECT 'a','z' FROM range(2048)");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &transaction = catalog.TransactionFor(*connection.context);
	const auto schema = *transaction.Storage().CatalogName(0, "main");
	const auto table = *transaction.Storage().CatalogName(schema, "t");
	auto entry = catalog.Table(transaction, catalog.Schema(transaction, schema), table);
	auto view = make_shared_ptr<StorageSnapshot>(transaction.Storage());
	unique_ptr<FunctionData> binding;
	auto function = entry->GetScanFunction(*connection.context, binding);
	LogicalGet get(TableIndex(55), BoundTableFunction(function), binding->Copy(),
	               {LogicalType::VARCHAR, LogicalType::VARCHAR}, {Identifier("a"), Identifier("b")});
	get.SetColumnIds({ColumnIndex(0), ColumnIndex(1)});
	shared_ptr<TableFunctionInfo> facts;
	auto estimate = [&](uint32_t id, const string &lower, PredicateOperator op, bool pruning) {
		vector<ColumnPredicate> filters {{id, op, Value(lower)}, {id, PredicateOperator::LESS, Value("b")}};
		auto work = EstimateRocksScanWork(*connection.context, get, facts, entry, view, true, &filters, nullptr,
		                                  nullptr, std::nullopt, std::nullopt, 1, pruning);
		REQUIRE(work);
		return work;
	};
	const auto ge = PredicateOperator::GREATER_OR_EQUAL;
	auto first = estimate(1, "a", ge, true);
	const auto pages = first->base_gets;
	REQUIRE(pages > 0);
	first->base_gets = 0;
	REQUIRE(estimate(1, "a", ge, true)->base_gets == pages);
	REQUIRE(estimate(1, "a", ge, true)->storage_predicate_evaluations == 0);
	REQUIRE(estimate(1, "a", ge, false)->storage_predicate_evaluations > 0);
	REQUIRE(estimate(1, "a", PredicateOperator::GREATER, false)->base_gets == 0);
	REQUIRE(estimate(1, "a", ge, false)->base_gets == pages);
	REQUIRE(estimate(1, string("a\0", 2), ge, false)->base_gets == 0);
	REQUIRE(estimate(1, "a", ge, false)->base_gets == pages);
	REQUIRE(estimate(2, "a", ge, false)->base_gets == 0);
	REQUIRE(estimate(1, "a", ge, false)->base_gets == pages);
	get.SetColumnIds({ColumnIndex(0)});
	REQUIRE(estimate(1, "a", ge, false)->base_gets * 2 == pages);
	transaction.Statement(*connection.context)->StatementEnd(*connection.context, nullptr);
	connection.Rollback();
}

TEST_CASE("Keyless SQL preserves duplicate targets and planning archives", "[rocks_position_sql]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB host(nullptr, &config);
	Connection connection(host);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection, "ATTACH " + SQLString::ToString(TestCreatePath("position-sql")) + " AS rocks (TYPE rocksdb)");
	Execute(connection, "SET debug_enable_cbo=true");
	Execute(connection, "CREATE TABLE rocks.main.t(v BIGINT NOT NULL, x VARCHAR)");
	Execute(connection, "INSERT INTO rocks.main.t SELECT i%2,NULL FROM range(4097) t(i)");
	Execute(connection, "UPDATE rocks.main.t SET v=2 WHERE v=0");
	auto verify = [&] {
		auto result = RunQuery(connection, "SELECT count(*) FROM rocks.main.t WHERE v=2 AND x IS NULL");
		REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 2049);
	};
	PlanningFactsArchive archive;
	{
		PlanningFactsScope capture(*connection.context, PlanningFactsMode::Capture);
		verify();
		REQUIRE(capture.Complete());
		archive = capture.Export();
		REQUIRE(archive.Records().size() == 1);
		REQUIRE(archive.Records()[0].table.definition.primary_key_column == 0);
	}
	{
		PlanningFactsScope replay(*connection.context, PlanningFactsMode::Archive);
		replay.LoadArchive(archive);
		verify();
		REQUIRE(replay.ArchiveHits() > 0);
		REQUIRE(replay.LiveObservations() == 0);
	}
	Execute(connection, "BEGIN");
	Execute(connection, "DELETE FROM rocks.main.t");
	auto empty = RunQuery(connection, "SELECT count(*) FROM rocks.main.t");
	REQUIRE(empty->Collection().GetValue(0, 0).GetValue<int64_t>() == 0);
	Execute(connection, "ROLLBACK");
	verify();
}

TEST_CASE("Planning facts capture and archive feed real SQL statistics without live observations",
          "[rocks_planning_facts_sql]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB host(nullptr, &config);
	Connection connection(host);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection, "SET debug_enable_cbo=false");
	Execute(connection,
	        "ATTACH " + SQLString::ToString(TestCreatePath("planning-facts-sql")) + " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value BIGINT)");
	Execute(connection, "INSERT INTO rocks.main.t VALUES (1,10),(2,20),(3,NULL)");
	const auto select = [&] {
		auto result = RunQuery(connection, "SELECT id,value FROM rocks.main.t WHERE id<=2 ORDER BY id");
		REQUIRE(result->RowCount() == 2);
		REQUIRE(result->Collection().GetValue(1, 0).GetValue<int64_t>() == 10);
		REQUIRE(result->Collection().GetValue(1, 1).GetValue<int64_t>() == 20);
	};
	auto prepared = connection.Prepare("SELECT id,value FROM rocks.main.t WHERE id<=2 ORDER BY id");
	REQUIRE_FALSE(prepared->HasError());
	PlanningFactsArchive archive;
	{
		PlanningFactsScope capture(*connection.context, PlanningFactsMode::Capture);
		select();
		REQUIRE_FALSE(prepared->Execute()->HasError());
		REQUIRE(capture.Complete());
		REQUIRE(capture.LiveObservations() > 0);
		archive = capture.Export();
		REQUIRE(archive.Records().size() == 1);
		REQUIRE(archive.Records()[0].cardinality_captured);
		REQUIRE(archive.Records()[0].visible_rows == 3);
		REQUIRE(archive.Records()[0].columns_captured);
		REQUIRE_FALSE(archive.Records()[0].columns);
	}
	{
		PlanningFactsScope replay(*connection.context, PlanningFactsMode::Archive);
		REQUIRE_THROWS(replay.LoadArchive(vector<PlanningSourceRecord> {PlanningSourceRecord {}}));
		auto malformed = archive.Records();
		malformed[0].protocol_version = 99;
		REQUIRE_THROWS(replay.LoadArchive(malformed));
		auto duplicate = archive.Records();
		duplicate.push_back(duplicate[0]);
		REQUIRE_THROWS(replay.LoadArchive(duplicate));
		auto oversized = archive.Records();
		oversized[0].table.definition.columns.resize(65537);
		REQUIRE_THROWS(replay.LoadArchive(oversized));
		replay.LoadArchive(archive);
		select();
		REQUIRE_FALSE(prepared->Execute()->HasError());
		REQUIRE(replay.LiveObservations() == 0);
		REQUIRE(replay.ArchiveHits() > 0);
		REQUIRE_THROWS(replay.LoadArchive(archive));
	}
	{
		PlanningFactsScope missing(*connection.context, PlanningFactsMode::Archive);
		missing.LoadArchive(vector<PlanningSourceRecord> {});
		REQUIRE(connection.Query("SELECT * FROM rocks.main.t")->HasError());
		REQUIRE(missing.LiveObservations() == 0);
	}
	for (const auto missing_columns : {false, true}) {
		PlanningFactsScope replay(*connection.context, PlanningFactsMode::Archive);
		auto incomplete = archive.Records();
		if (missing_columns) {
			incomplete[0].columns_captured = false;
		} else {
			incomplete[0].cardinality_captured = false;
			incomplete[0].visible_rows.reset();
		}
		replay.LoadArchive(incomplete);
		REQUIRE(connection.Query("SELECT id,value FROM rocks.main.t WHERE id<=2")->HasError());
		REQUIRE(replay.LiveObservations() == 0);
	}
	{
		PlanningFactsScope replay(*connection.context, PlanningFactsMode::Archive);
		auto different = archive.Records();
		different[0].table.definition.columns[1].column_id = 99;
		replay.LoadArchive(different);
		REQUIRE(connection.Query("SELECT * FROM rocks.main.t")->HasError());
		REQUIRE(replay.LiveObservations() == 0);
	}
	Execute(connection, "SET debug_enable_cbo=true");
	PlanningFactsArchive work_archive;
	{
		PlanningFactsScope capture(*connection.context, PlanningFactsMode::Capture);
		select();
		REQUIRE(capture.Complete());
		work_archive = capture.Export();
	}
	{
		PlanningFactsScope replay(*connection.context, PlanningFactsMode::Archive);
		replay.LoadArchive(work_archive);
		select();
		REQUIRE(replay.LiveObservations() == 0);
		REQUIRE(replay.ArchiveHits() > 0);
	}
	{
		PlanningFactsScope replay(*connection.context, PlanningFactsMode::Archive);
		replay.LoadArchive(archive);
		auto result = connection.Query("SELECT id,value FROM rocks.main.t WHERE id<=2 ORDER BY id");
		REQUIRE(result->HasError());
		REQUIRE(result->GetError().find("Missing archived scan layout") != string::npos);
		REQUIRE(replay.LiveObservations() == 0);
	}
	Execute(connection, "SET debug_enable_cbo=false");
	Execute(connection, "INSERT INTO rocks.main.t VALUES (4,40)");
	{
		PlanningFactsScope stale(*connection.context, PlanningFactsMode::Archive);
		stale.LoadArchive(archive);
		REQUIRE(connection.Query("SELECT * FROM rocks.main.t")->HasError());
		REQUIRE(stale.LiveObservations() == 0);
	}
}

TEST_CASE("Planning archive owns available analyzed column facts and validates imports atomically",
          "[rocks_planning_facts_columns]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB host(nullptr, &config);
	Connection connection(host);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection, "SET debug_enable_cbo=false");
	Execute(connection,
	        "ATTACH " + SQLString::ToString(TestCreatePath("planning-facts-columns")) + " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value BIGINT, text VARCHAR)");
	Execute(connection, "INSERT INTO rocks.main.t VALUES (1,10,'a'),(2,20,'z'),(3,NULL,NULL)");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &storage = catalog.TransactionFor(*connection.context).Storage();
	const auto table = *storage.CatalogName(*storage.CatalogName(0, "main"), "t");
	connection.Rollback();
	catalog.Domain()->Analyze(table, 1);
	const auto query = "SELECT id,value,text FROM rocks.main.t WHERE value<=20 ORDER BY id";
	PlanningFactsArchive archive;
	{
		PlanningFactsScope capture(*connection.context, PlanningFactsMode::Capture);
		REQUIRE_THROWS(PlanningFactsScope(*connection.context, PlanningFactsMode::Archive));
		REQUIRE(RunQuery(connection, query)->RowCount() == 2);
		archive = capture.Export();
		REQUIRE(archive.Complete());
		REQUIRE(archive.Records().size() == 1);
		const auto &columns = *archive.Records()[0].columns;
		REQUIRE(columns.row_count == 3);
		REQUIRE(columns.values[1].distinct_count == 2);
		REQUIRE(columns.values[1].null_count == 1);
		REQUIRE(columns.values[1].minimum->GetValue<int64_t>() == 10);
		REQUIRE(StringValue::Get(*columns.values[2].maximum) == "z");
	}
	{
		PlanningFactsScope replay(*connection.context, PlanningFactsMode::Archive);
		auto malformed = archive.Records();
		malformed[0].columns->source_sequence += 1;
		REQUIRE_THROWS(replay.LoadArchive(malformed));
		malformed = archive.Records();
		malformed[0].columns->values[1].null_count = 99;
		REQUIRE_THROWS(replay.LoadArchive(malformed));
		malformed = archive.Records();
		malformed[0].columns->values[1].minimum = Value("10");
		REQUIRE_THROWS(replay.LoadArchive(malformed));
		replay.LoadArchive(archive);
		REQUIRE(RunQuery(connection, query)->RowCount() == 2);
		REQUIRE(replay.LiveObservations() == 0);
		REQUIRE(replay.ArchiveHits() > 0);
	}
}

TEST_CASE("Archived raw layouts drive ordinary and staged work over Base Delta and persistent deletes",
          "[rocks_planning_layout_work]") {
	RocksSqlPolicyEnvironment policy;
	policy.Set("1");
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB host(nullptr, &config);
	Connection connection(host);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection,
	        "ATTACH " + SQLString::ToString(TestCreatePath("archived-layout-work")) + " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY,value BIGINT,text VARCHAR)");
	Execute(connection, "INSERT INTO rocks.main.t SELECT i,i*10,'payload' FROM range(6000) t(i)");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &transaction = catalog.TransactionFor(*connection.context);
	const auto schema = *transaction.Storage().CatalogName(0, "main");
	const auto table = *transaction.Storage().CatalogName(schema, "t");
	auto entry = catalog.Table(transaction, catalog.Schema(transaction, schema), table);
	connection.Rollback();
	{
		auto domain = catalog.Domain();
		StorageSnapshot snapshot(*domain);
		const auto groups = snapshot.RowGroups(table, 1);
		auto flush = domain->Begin();
		flush->BeginStatement();
		flush->StageBaseFlush(table, 1, groups);
		flush->FinishStatement();
		REQUIRE(Commit(*flush).state == CommitState::COMMITTED);
	}
	Execute(connection, "UPDATE rocks.main.t SET value=777 WHERE id=5999");
	Execute(connection, "DELETE FROM rocks.main.t WHERE id=0");
	connection.BeginTransaction();
	const auto work = [&]() {
		unique_ptr<FunctionData> binding;
		auto function = entry->GetScanFunction(*connection.context, binding);
		function.cardinality(*connection.context, binding.get());
		auto get =
		    make_uniq<LogicalGet>(TableIndex(91), BoundTableFunction(function), binding->Copy(),
		                          vector<LogicalType> {LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::VARCHAR},
		                          vector<Identifier> {Identifier("id"), Identifier("value"), Identifier("text")});
		get->SetColumnIds({ColumnIndex(0), ColumnIndex(1), ColumnIndex(2)});
		get->ResolveOperatorTypes();
		PrepareRocksPlanningDependencies(*connection.context, *get);
		shared_ptr<TableFunctionInfo> cache;
		auto full = function.get_scan_work(*connection.context, *get, cache);
		REQUIRE(full);
		vector<unique_ptr<Expression>> predicates;
		predicates.push_back(BoundComparisonExpression::Create(
		    ExpressionType::COMPARE_GREATERTHANOREQUALTO,
		    make_uniq<BoundColumnRefExpression>(LogicalType::BIGINT, ColumnBinding(TableIndex(91), ProjectionIndex(1))),
		    make_uniq<BoundConstantExpression>(Value::BIGINT(59980))));
		function.pushdown_complex_filter(*connection.context, *get, get->bind_data.get(), predicates);
		get->table_filters.PushFilter(
		    ProjectionIndex(1), ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_GREATERTHANOREQUALTO,
		                                                                 Value::BIGINT(59980)));
		auto filtered = function.get_scan_work(*connection.context, *get, cache);
		REQUIRE(filtered);
		get->projection_ids = {ProjectionIndex(0), ProjectionIndex(2)};
		auto staged = function.get_staged_scan(*connection.context, *get, cache);
		REQUIRE(staged);
		REQUIRE(full->delta_bytes > 0);
		REQUIRE(filtered->synopsis_gets > 0);
		REQUIRE(filtered->base_bytes < full->base_bytes);
		return vector<TableScanWork> {*full, *filtered, staged->work};
	};
	PlanningFactsArchive archive;
	vector<TableScanWork> captured;
	{
		PlanningFactsScope capture(*connection.context, PlanningFactsMode::Capture);
		captured = work();
		REQUIRE(capture.Complete());
		archive = capture.Export();
		REQUIRE(archive.Records().size() == 1);
		const auto &record = archive.Records()[0];
		REQUIRE(record.layouts_captured);
		REQUIRE(record.layouts->size() == 1);
		const auto &layout = record.layouts->front();
		REQUIRE(layout.row_count == 6000);
		REQUIRE(layout.visible_rows == 5999);
		REQUIRE(layout.base.size() > 3);
		REQUIRE_FALSE(layout.delta.empty());
		REQUIRE(layout.synopsis_complete);
		REQUIRE_FALSE(layout.synopsis.empty());
	}
	policy.Set("0");
	{
		PlanningFactsScope replay(*connection.context, PlanningFactsMode::Archive);
		replay.LoadArchive(archive);
		const auto replayed = work();
		REQUIRE(replay.LiveObservations() == 0);
		REQUIRE(replay.ArchiveHits() > 0);
		for (idx_t i = 0; i < captured.size(); ++i) {
			REQUIRE(replayed[i].base_gets == captured[i].base_gets);
			REQUIRE(replayed[i].base_bytes == captured[i].base_bytes);
			REQUIRE(replayed[i].delta_gets == captured[i].delta_gets);
			REQUIRE(replayed[i].delta_bytes == captured[i].delta_bytes);
			REQUIRE(replayed[i].synopsis_gets == captured[i].synopsis_gets);
			REQUIRE(replayed[i].storage_predicate_evaluations == captured[i].storage_predicate_evaluations);
			REQUIRE(replayed[i].native_filter_rows == captured[i].native_filter_rows);
			REQUIRE(replayed[i].candidate_batches == captured[i].candidate_batches);
			REQUIRE(replayed[i].selection_rows == captured[i].selection_rows);
		}
	}
	{
		PlanningFactsScope replay(*connection.context, PlanningFactsMode::Archive);
		for (idx_t mutation = 0; mutation < 16; ++mutation) {
			auto invalid = archive.Records();
			auto &layout = invalid[0].layouts->front();
			switch (mutation) {
			case 0:
				std::swap(layout.base[0], layout.base[1]);
				break;
			case 1:
				layout.base.push_back(layout.base.back());
				break;
			case 2:
				++layout.base[0].row_count;
				break;
			case 3:
				++layout.delta[0].first_row_ordinal;
				break;
			case 4:
				std::swap(layout.synopsis[0], layout.synopsis[1]);
				break;
			case 5:
				layout.synopsis.pop_back();
				break;
			case 6:
				++layout.snapshot_sequence;
				break;
			case 7:
				layout.visible_rows = 6001;
				break;
			case 8:
				layout.base.resize(65537);
				break;
			case 9:
			case 10:
			case 11: {
				auto whole = std::find_if(layout.synopsis.begin(), layout.synopsis.end(), [](const auto &range) {
					return !range.column_ordinal && range.page_ordinal == UINT32_MAX;
				});
				REQUIRE(whole != layout.synopsis.end());
				if (mutation == 9) {
					whole->values->maximum.reset();
				}
				if (mutation == 10) {
					whole->values->maximum = Value("bad");
				}
				if (mutation == 11) {
					whole->values->minimum = Value::BIGINT(1);
				}
				break;
			}
			case 12:
				++layout.tablet;
				break;
			case 13:
				layout.delta.push_back(layout.delta[0]);
				break;
			case 14:
				layout.input_bytes = (16ULL << 20) + 1;
				break;
			case 15:
				layout.delta_page_rows = 0;
				break;
			}
			REQUIRE_THROWS(replay.LoadArchive(invalid));
		}
		replay.LoadArchive(archive);
		REQUIRE_THROWS(replay.LoadArchive(archive));
		work();
		REQUIRE(replay.LiveObservations() == 0);
	}
	{
		PlanningFactsScope replay(*connection.context, PlanningFactsMode::Archive);
		auto unknown = archive.Records();
		unknown[0].layouts.reset();
		replay.LoadArchive(unknown);
		unique_ptr<FunctionData> binding;
		auto function = entry->GetScanFunction(*connection.context, binding);
		LogicalGet get(TableIndex(92), BoundTableFunction(function), binding->Copy(), {LogicalType::BIGINT},
		               {Identifier("id")});
		get.SetColumnIds({ColumnIndex(0)});
		shared_ptr<TableFunctionInfo> cache;
		REQUIRE_FALSE(function.get_scan_work(*connection.context, get, cache));
		REQUIRE(replay.LiveObservations() == 0);
	}
	{
		PlanningFactsScope replay(*connection.context, PlanningFactsMode::Archive);
		auto changed = archive.Records();
		++changed[0].layouts->front().publication_revision;
		replay.LoadArchive(changed);
		REQUIRE_THROWS(work());
		REQUIRE(replay.LiveObservations() == 0);
	}
	connection.Rollback();
	Execute(connection, "SET debug_enable_cbo=true");
	const auto sql = "SELECT id,text FROM rocks.main.t WHERE value>=59980 ORDER BY id";
	const auto verify = [&]() {
		auto result = RunQuery(connection, sql);
		REQUIRE(result->RowCount() == 1);
		REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 5998);
		REQUIRE(StringValue::Get(result->Collection().GetValue(1, 0)) == "payload");
	};
	PlanningFactsArchive sql_archive;
	policy.Set("1");
	{
		PlanningFactsScope capture(*connection.context, PlanningFactsMode::Capture);
		verify();
		REQUIRE(capture.Complete());
		sql_archive = capture.Export();
		REQUIRE(sql_archive.Records()[0].layouts_captured);
	}
	policy.Set("0");
	{
		PlanningFactsScope replay(*connection.context, PlanningFactsMode::Archive);
		replay.LoadArchive(sql_archive);
		verify();
		REQUIRE(replay.LiveObservations() == 0);
		REQUIRE(replay.ArchiveHits() > 0);
	}
}

TEST_CASE("Archived scan facts reject changed native read batch capacity after reopen",
          "[rocks_planning_batch_proof]") {
	struct BatchInfo : StorageExtensionInfo {
		uint32_t rows = 1024;
		idx_t metadata_bytes = 4ULL << 20;
	};
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB host(nullptr, &config);
	Connection connection(host);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	auto info = make_shared_ptr<BatchInfo>();
	auto extension = CreateRocksStorageExtension();
	extension->storage_info = info;
	extension->attach = [](optional_ptr<StorageExtensionInfo> state, ClientContext &context, AttachedDatabase &attached,
	                       const string &, AttachInfo &attach, AttachOptions &) -> unique_ptr<Catalog> {
		auto &manager = BufferManager::GetBufferManager(*context.db);
		rocks_storage::StorageOptions options;
		options.base.max_read_rows = static_cast<BatchInfo &>(*state).rows;
		options.max_metadata_bytes = static_cast<BatchInfo &>(*state).metadata_bytes;
		NativeDeltaOptions backend;
		backend.native_resources = domain_detail::CreateHostNativeResources(manager);
		auto domain = make_shared_ptr<StorageDomain>(FileSystem::GetFileSystem(*context.db), manager, attach.path, 1,
		                                             options, backend);
		return make_uniq<RocksCatalog>(attached, std::move(domain), attach.path);
	};
	StorageExtension::Register(DBConfig::GetConfig(*host.instance), "rocks_batch_proof", extension);
	const auto path = TestCreatePath("planning-batch-proof");
	const auto attach = [&] {
		Execute(connection, "ATTACH " + SQLString::ToString(path) + " AS rocks (TYPE rocks_batch_proof)");
	};
	attach();
	Execute(connection, "SET debug_enable_cbo=true");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY,value BIGINT)");
	Execute(connection, "INSERT INTO rocks.main.t SELECT i,i*10 FROM range(6000) t(i)");
	const auto query = "SELECT id,value FROM rocks.main.t WHERE value>=59980 ORDER BY id";
	PlanningFactsArchive archive;
	{
		PlanningFactsScope capture(*connection.context, PlanningFactsMode::Capture);
		REQUIRE(RunQuery(connection, query)->RowCount() == 2);
		REQUIRE(capture.Complete());
		archive = capture.Export();
	}
	REQUIRE(archive.Records()[0].read_batch_rows == vector<uint32_t> {1024, 1024, 1024});
	{
		PlanningFactsScope replay(*connection.context, PlanningFactsMode::Archive);
		for (idx_t mutation = 0; mutation < 5; ++mutation) {
			auto invalid = archive.Records();
			auto &batch = invalid[0].read_batch_rows;
			switch (mutation) {
			case 0:
				batch.clear();
				break;
			case 1:
				batch.pop_back();
				break;
			case 2:
				batch[0] = STANDARD_VECTOR_SIZE + 1;
				break;
			case 3:
				batch.back() = STANDARD_VECTOR_SIZE;
				break;
			case 4:
				batch.resize(65537);
				break;
			}
			REQUIRE_THROWS(replay.LoadArchive(invalid));
		}
		replay.LoadArchive(archive);
		REQUIRE(RunQuery(connection, query)->RowCount() == 2);
		REQUIRE(replay.LiveObservations() == 0);
	}
	const auto identity = archive.Records()[0].identity;
	Execute(connection, "DETACH rocks");
	info->rows = 512;
	attach();
	connection.BeginTransaction();
	{
		auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
		StorageSnapshot snapshot(*catalog.Domain());
		REQUIRE(snapshot.GetSourceIdentity() == identity);
	}
	connection.Rollback();
	{
		PlanningFactsScope replay(*connection.context, PlanningFactsMode::Archive);
		replay.LoadArchive(archive);
		auto result = connection.Query(query);
		REQUIRE(result->HasError());
		REQUIRE(result->GetError().find("batch") != string::npos);
		REQUIRE(replay.LiveObservations() == 0);
	}
	Execute(connection, "DETACH rocks");
	info->rows = 1024;
	info->metadata_bytes = 8ULL << 20;
	attach();
	{
		PlanningFactsScope replay(*connection.context, PlanningFactsMode::Archive);
		replay.LoadArchive(archive);
		auto result = RunQuery(connection, query);
		REQUIRE(result->RowCount() == 2);
		REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 5998);
		auto parameter = connection.Prepare("SELECT id,value FROM rocks.main.t WHERE value>=? ORDER BY id");
		REQUIRE_FALSE(parameter->HasError());
		auto changed = parameter->Execute(Value::BIGINT(59970));
		REQUIRE_FALSE(changed->HasError());
		REQUIRE(changed->RowCount() == 3);
		REQUIRE(changed->Collection().GetValue(0, 0).GetValue<int64_t>() == 5997);
		auto cte = RunQuery(connection, "WITH q AS MATERIALIZED (SELECT id,value FROM rocks.main.t) SELECT id,value "
		                                "FROM q WHERE value>=59980 ORDER BY id");
		REQUIRE(cte->RowCount() == 2);
		REQUIRE(cte->Collection().GetValue(0, 0).GetValue<int64_t>() == 5998);
		REQUIRE(replay.LiveObservations() == 0);
	}
}

TEST_CASE("Archived scan dependencies reject a changed TopN early column before live observations",
          "[rocks_planning_early_proof]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB host(nullptr, &config);
	Connection connection(host);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection, "SET debug_enable_cbo=true");
	Execute(connection,
	        "ATTACH " + SQLString::ToString(TestCreatePath("planning-early-proof")) + " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY,value BIGINT)");
	Execute(connection, "INSERT INTO rocks.main.t SELECT i,1000-i FROM range(200) t(i)");
	const auto query = "SELECT id,value FROM rocks.main.t WHERE id>=100 ORDER BY id LIMIT 1";
	PlanningFactsArchive archive;
	{
		PlanningFactsScope capture(*connection.context, PlanningFactsMode::Capture);
		auto result = RunQuery(connection, query);
		REQUIRE(result->RowCount() == 1);
		REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 100);
		REQUIRE(capture.Complete());
		archive = capture.Export();
	}
	REQUIRE(archive.Records()[0].dependencies_captured);
	REQUIRE(archive.Records()[0].additional_early_known);
	REQUIRE(archive.Records()[0].additional_early_columns == vector<uint32_t> {1});
	{
		PlanningFactsScope replay(*connection.context, PlanningFactsMode::Archive);
		for (idx_t mutation = 0; mutation < 6; ++mutation) {
			auto invalid = archive.Records();
			auto &record = invalid[0];
			switch (mutation) {
			case 0:
				record.additional_early_known = false;
				break;
			case 1:
				record.additional_early_columns = {1, 1};
				break;
			case 2:
				record.additional_early_columns = {99};
				break;
			case 3:
				record.additional_early_columns = {0};
				break;
			case 4:
				record.dependencies_captured = false;
				break;
			case 5:
				record.additional_early_columns.resize(65537);
				break;
			}
			REQUIRE_THROWS(replay.LoadArchive(invalid));
		}
		replay.LoadArchive(archive);
		REQUIRE(RunQuery(connection, query)->RowCount() == 1);
		REQUIRE(replay.LiveObservations() == 0);
	}
	{
		PlanningFactsScope replay(*connection.context, PlanningFactsMode::Archive);
		auto missing = archive.Records();
		missing[0].dependencies_captured = false;
		missing[0].additional_early_known = false;
		missing[0].additional_early_columns.clear();
		replay.LoadArchive(missing);
		auto result = connection.Query(query);
		REQUIRE(result->HasError());
		REQUIRE(result->GetError().find("dependency") != string::npos);
		REQUIRE(replay.LiveObservations() == 0);
	}
	{
		PlanningFactsScope replay(*connection.context, PlanningFactsMode::Archive);
		replay.LoadArchive(archive);
		auto changed = connection.Query("SELECT id,value FROM rocks.main.t WHERE id>=100 ORDER BY value LIMIT 1");
		REQUIRE(changed->HasError());
		REQUIRE(changed->GetError().find("dependency") != string::npos);
		REQUIRE(replay.LiveObservations() == 0);
	}
	{
		PlanningFactsScope replay(*connection.context, PlanningFactsMode::Archive);
		replay.LoadArchive(archive);
		auto result = RunQuery(connection, query);
		REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 100);
		REQUIRE(replay.LiveObservations() == 0);
	}
}

TEST_CASE("Planning dependency proof distinguishes pure order unknown lineage and reachable CTE hints",
          "[rocks_planning_early_matrix]") {
	const auto mode = GENERATE(0, 1, 2, 3, 4, 5, 6);
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB host(nullptr, &config);
	Connection connection(host);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection, "SET debug_enable_cbo=true");
	Execute(connection, "ATTACH " + SQLString::ToString(TestCreatePath("early-matrix-" + std::to_string(mode))) +
	                        " AS rocks (TYPE rocksdb)");
	Execute(connection, mode == 5 ? "CREATE TABLE rocks.main.t(value BIGINT,id BIGINT PRIMARY KEY)"
	                              : "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY,value BIGINT)");
	Execute(connection, mode == 5 ? "INSERT INTO rocks.main.t SELECT 1000-i,i FROM range(200) t(i)"
	                              : "INSERT INTO rocks.main.t SELECT i,1000-i FROM range(200) t(i)");
	Execute(connection, "CREATE TABLE rocks.main.unused(id BIGINT PRIMARY KEY,value BIGINT)");
	Execute(connection, "INSERT INTO rocks.main.unused VALUES(1,1)");
	string query;
	vector<uint32_t> expected;
	bool known = true;
	int64_t first = 100;
	idx_t count = 1;
	switch (mode) {
	case 0:
		query = "SELECT id,value FROM rocks.main.t WHERE id>=100 ORDER BY id";
		count = 100;
		break;
	case 1:
		query = "SELECT id,value FROM rocks.main.t WHERE id>=100 ORDER BY value*2+id LIMIT 1";
		known = false;
		first = 199;
		break;
	case 2:
		query = "WITH q AS MATERIALIZED (SELECT id,value FROM rocks.main.t) SELECT id,value FROM q WHERE id>=100 ORDER "
		        "BY value LIMIT 1";
		expected = {2};
		first = 199;
		break;
	case 3:
		query = "WITH q AS MATERIALIZED (SELECT id,value FROM rocks.main.unused ORDER BY id+value LIMIT 1) SELECT "
		        "id,value FROM rocks.main.t WHERE id>=100 ORDER BY id LIMIT 1";
		expected = {1};
		break;
	case 4:
		Execute(connection, "SET enable_optimizer=false");
		query = "SELECT id,value FROM rocks.main.t WHERE id>=100 ORDER BY id LIMIT 1";
		expected = {1};
		break;
	case 5:
		query = "SELECT id,value FROM rocks.main.t WHERE id>=100 ORDER BY id LIMIT 1";
		expected = {2};
		break;
	case 6:
		query = "SELECT a.id,a.value FROM rocks.main.t a JOIN rocks.main.t b ON a.id=b.id WHERE a.id>=100 ORDER BY "
		        "a.id LIMIT 1";
		expected = {1};
		break;
	}
	const auto verify = [&](const string &sql) {
		auto result = RunQuery(connection, sql);
		REQUIRE(result->RowCount() == count);
		REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == first);
	};
	PlanningFactsArchive archive;
	{
		PlanningFactsScope capture(*connection.context, PlanningFactsMode::Capture);
		verify(query);
		REQUIRE(capture.Complete());
		archive = capture.Export();
		idx_t active = 0;
		for (const auto &record : archive.Records()) {
			if (!record.dependencies_captured) {
				REQUIRE_FALSE(record.layouts_captured);
				continue;
			}
			++active;
			REQUIRE(record.additional_early_known == known);
			REQUIRE(record.additional_early_columns == expected);
		}
		REQUIRE(active == 1);
	}
	{
		PlanningFactsScope replay(*connection.context, PlanningFactsMode::Archive);
		replay.LoadArchive(archive);
		verify(query);
		REQUIRE(replay.LiveObservations() == 0);
	}
	if (mode == 0) {
		PlanningFactsScope replay(*connection.context, PlanningFactsMode::Archive);
		replay.LoadArchive(archive);
		auto changed = RunQuery(connection, "SELECT id,value FROM rocks.main.t WHERE id>=100 ORDER BY value");
		REQUIRE(changed->RowCount() == 100);
		REQUIRE(changed->Collection().GetValue(0, 0).GetValue<int64_t>() == 199);
		REQUIRE(replay.LiveObservations() == 0);
	}
}

TEST_CASE("Frozen staged source rejects a changed query-wide early dependency proof",
          "[rocks_planning_early_binding]") {
	RocksSqlPolicyEnvironment policy;
	policy.Set("0");
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB host(nullptr, &config);
	Connection connection(host);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	auto extension = CreateRocksStorageExtension();
	extension->attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &context, AttachedDatabase &attached,
	                       const string &, AttachInfo &attach, AttachOptions &) -> unique_ptr<Catalog> {
		auto &manager = BufferManager::GetBufferManager(*context.db);
		rocks_storage::StorageOptions options;
		options.base.max_read_rows = 1;
		NativeDeltaOptions backend;
		backend.native_resources = domain_detail::CreateHostNativeResources(manager);
		auto domain = make_shared_ptr<StorageDomain>(FileSystem::GetFileSystem(*context.db), manager, attach.path, 1,
		                                             options, backend);
		return make_uniq<RocksCatalog>(attached, std::move(domain), attach.path);
	};
	StorageExtension::Register(DBConfig::GetConfig(*host.instance), "rocks_early_binding", extension);
	Execute(connection, "ATTACH " + SQLString::ToString(TestCreatePath("early-frozen-binding")) +
	                        " AS rocks (TYPE rocks_early_binding)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY,value BIGINT,text VARCHAR)");
	Execute(connection, "INSERT INTO rocks.main.t VALUES(1,10,'a'),(2,20,'z')");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &transaction = catalog.TransactionFor(*connection.context);
	const auto schema = *transaction.Storage().CatalogName(0, "main");
	const auto table = *transaction.Storage().CatalogName(schema, "t");
	auto entry = catalog.Table(transaction, catalog.Schema(transaction, schema), table);
	unique_ptr<FunctionData> binding;
	auto function = entry->GetScanFunction(*connection.context, binding);
	auto get =
	    make_uniq<LogicalGet>(TableIndex(108), BoundTableFunction(function), binding->Copy(),
	                          vector<LogicalType> {LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::VARCHAR},
	                          vector<Identifier> {Identifier("id"), Identifier("value"), Identifier("text")});
	get->SetColumnIds({ColumnIndex(0), ColumnIndex(1), ColumnIndex(2)});
	get->ResolveOperatorTypes();
	get->projection_ids = {ProjectionIndex(0), ProjectionIndex(2)};
	get->table_filters.PushFilter(ProjectionIndex(1), ExpressionFilter::CreateComparisonFilter(
	                                                      ExpressionType::COMPARE_GREATERTHAN, Value::BIGINT(0)));
	shared_ptr<TableFunctionInfo> cache;
	auto baseline = function.get_staged_scan(*connection.context, *get, cache);
	REQUIRE(baseline);
	auto &scan = *get;
	vector<BoundOrderByNode> orders;
	orders.emplace_back(
	    OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
	    make_uniq<BoundColumnRefExpression>(LogicalType::VARCHAR, ColumnBinding(TableIndex(108), ProjectionIndex(2))));
	LogicalTopN root(std::move(orders), 1, 0);
	root.children.push_back(std::move(get));
	PrepareRocksPlanningDependencies(*connection.context, root);
	auto extra = function.get_staged_scan(*connection.context, scan, cache);
	REQUIRE(extra);
	REQUIRE(extra->work.base_bytes < baseline->work.base_bytes);
	root.orders[0].expression =
	    make_uniq<BoundColumnRefExpression>(LogicalType::BIGINT, ColumnBinding(TableIndex(108), ProjectionIndex(0)));
	PrepareRocksPlanningDependencies(*connection.context, root);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	const auto limit = manager.GetMaxMemory();
	try {
		manager.SetMemoryLimit(manager.GetUsedMemory() + 2048);
		PrepareRocksPlanningDependencies(*connection.context, root);
	} catch (...) {
		manager.SetMemoryLimit(limit);
		throw;
	}
	manager.SetMemoryLimit(limit);
	REQUIRE_FALSE(function.get_staged_scan(*connection.context, scan, cache));
	REQUIRE(function.get_scan_work(*connection.context, scan, cache));
	PrepareRocksPlanningDependencies(*connection.context, root);
	REQUIRE(function.get_staged_scan(*connection.context, scan, cache));
	REQUIRE_THROWS_MATCHES(extra->Bind(*connection.context, scan), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("dependency")));
	root.orders[0].expression =
	    make_uniq<BoundColumnRefExpression>(LogicalType::VARCHAR, ColumnBinding(TableIndex(108), ProjectionIndex(2)));
	PrepareRocksPlanningDependencies(*connection.context, root);
	unique_ptr<FunctionData> fresh_binding;
	auto fresh_function = entry->GetScanFunction(*connection.context, fresh_binding);
	auto fresh =
	    make_uniq<LogicalGet>(TableIndex(108), BoundTableFunction(fresh_function), fresh_binding->Copy(),
	                          vector<LogicalType> {LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::VARCHAR},
	                          vector<Identifier> {Identifier("id"), Identifier("value"), Identifier("text")});
	fresh->SetColumnIds({ColumnIndex(0), ColumnIndex(1), ColumnIndex(2)});
	fresh->ResolveOperatorTypes();
	fresh->projection_ids = {ProjectionIndex(0), ProjectionIndex(2)};
	fresh->table_filters.PushFilter(ProjectionIndex(1), ExpressionFilter::CreateComparisonFilter(
	                                                        ExpressionType::COMPARE_GREATERTHAN, Value::BIGINT(0)));
	auto &fresh_scan = *fresh;
	vector<BoundOrderByNode> fresh_orders;
	fresh_orders.emplace_back(
	    OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
	    make_uniq<BoundColumnRefExpression>(LogicalType::BIGINT, ColumnBinding(TableIndex(108), ProjectionIndex(0))));
	LogicalTopN fresh_root(std::move(fresh_orders), 1, 0);
	fresh_root.children.push_back(std::move(fresh));
	PrepareRocksPlanningDependencies(*connection.context, fresh_root);
	REQUIRE_THROWS_MATCHES(extra->Bind(*connection.context, fresh_scan), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("dependency")));
	fresh_root.orders[0].expression =
	    make_uniq<BoundColumnRefExpression>(LogicalType::VARCHAR, ColumnBinding(TableIndex(108), ProjectionIndex(2)));
	PrepareRocksPlanningDependencies(*connection.context, fresh_root);
	REQUIRE_NOTHROW(extra->Bind(*connection.context, fresh_scan));
	connection.Rollback();
}

TEST_CASE("Live planning keeps original source facts while ordinary statistics stay live",
          "[rocks_planning_live_source]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB host(nullptr, &config);
	Connection connection(host);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection, "SET debug_enable_cbo=true");
	Execute(connection,
	        "ATTACH " + SQLString::ToString(TestCreatePath("planning-live-source")) + " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY,value BIGINT)");
	Execute(connection, "INSERT INTO rocks.main.t VALUES(1,10),(2,20),(3,30)");
	const auto query = "SELECT id,value FROM rocks.main.t WHERE value>=20 ORDER BY id";
	auto prepared = connection.Prepare(query);
	REQUIRE_FALSE(prepared->HasError());
	PlanningFactsScope live(*connection.context, PlanningFactsMode::Live);
	REQUIRE_FALSE(prepared->Execute()->HasError());
	auto first = live.Export();
	REQUIRE(live.Complete());
	REQUIRE(first.Records().size() == 1);
	REQUIRE(first.Records()[0].dependencies_captured);
	REQUIRE(first.Records()[0].layouts_captured);
	REQUIRE(first.Records()[0].layouts);
	REQUIRE_FALSE(first.Records()[0].cardinality_captured);
	REQUIRE_FALSE(first.Records()[0].columns_captured);
	const auto before = live.LiveObservations();
	REQUIRE(before > 0);
	REQUIRE(RunQuery(connection, query)->RowCount() == 2);
	REQUIRE(live.LiveObservations() > before);
	auto second = live.Export();
	REQUIRE(second.Records().size() == 1);
	REQUIRE(second.Records()[0].layouts->front().visible_rows == 3);
	REQUIRE_FALSE(second.Records()[0].cardinality_captured);
	REQUIRE_FALSE(second.Records()[0].columns_captured);
}

TEST_CASE("Source fact admission drops synopsis before layout at the original shared entry limit",
          "[rocks_planning_source_degradation]") {
	const bool scalar_boundary = GENERATE(false, true);
	RocksSqlPolicyEnvironment policy;
	policy.Set("1");
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB host(nullptr, &config);
	Connection connection(host);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection, "SET debug_enable_cbo=true");
	auto extension = CreateRocksStorageExtension();
	extension->attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &context, AttachedDatabase &attached,
	                       const string &, AttachInfo &attach, AttachOptions &) -> unique_ptr<Catalog> {
		auto &manager = BufferManager::GetBufferManager(*context.db);
		rocks_storage::StorageOptions options;
		options.max_transaction_bytes = 128ULL << 20;
		options.max_metadata_bytes = 16ULL << 20;
		options.base.page_rows = 1;
		options.base.max_metadata_bytes = 16ULL << 20;
		NativeDeltaOptions backend;
		backend.native_resources = domain_detail::CreateHostNativeResources(manager);
		auto domain = make_shared_ptr<StorageDomain>(FileSystem::GetFileSystem(*context.db), manager, attach.path, 1,
		                                             options, backend);
		return make_uniq<RocksCatalog>(attached, std::move(domain), attach.path);
	};
	StorageExtension::Register(DBConfig::GetConfig(*host.instance), "rocks_fact_admission", extension);
	Execute(connection, "ATTACH " +
	                        SQLString::ToString(TestCreatePath(scalar_boundary ? "source-fact-scalar-admission"
	                                                                           : "source-fact-admission")) +
	                        " AS rocks (TYPE rocks_fact_admission)");
	const vector<idx_t> sizes = scalar_boundary ? vector<idx_t> {250, 250, 10, 10} : vector<idx_t> {250, 234, 32, 32};
	INFO("scalar array boundary " << scalar_boundary);
	string columns = "id BIGINT PRIMARY KEY", values = "i";
	for (idx_t column = 1; column < 64; ++column) {
		columns += ",c" + std::to_string(column) + " BIGINT";
		values += ",i";
	}
	vector<TableId> tables;
	for (idx_t i = 0; i < sizes.size(); ++i) {
		const auto name = "t" + std::to_string(i);
		INFO("fixture table " << name);
		Execute(connection, "CREATE TABLE rocks.main." + name + "(" + columns + ")");
		Execute(connection, "INSERT INTO rocks.main." + name + " SELECT " + values + " FROM range(" +
		                        std::to_string(sizes[i]) + ") t(i)");
		connection.BeginTransaction();
		auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
		auto &storage = catalog.TransactionFor(*connection.context).Storage();
		tables.push_back(*storage.CatalogName(*storage.CatalogName(0, "main"), Identifier(name)));
		auto domain = catalog.Domain();
		connection.Rollback();
		StorageSnapshot snapshot(*domain);
		auto groups = snapshot.RowGroups(tables.back(), 1);
		auto flush = domain->Begin();
		flush->BeginStatement();
		CompactionOptions rewrite;
		rewrite.mode = CompactionMode::kRewriteRows;
		rewrite.rewrite_batch_rows = 1;
		INFO("before row rewrite");
		flush->StageCompaction(tables.back(), 1, groups, rewrite);
		INFO("after row rewrite");
		flush->FinishStatement();
		REQUIRE(Commit(*flush).state == CommitState::COMMITTED);
		INFO("after rewrite commit");
	}
	const auto query = [&](idx_t index) {
		return "SELECT count(*) FROM rocks.main.t" + std::to_string(index);
	};
	const auto work = [&](idx_t index) {
		connection.BeginTransaction();
		auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
		auto &transaction = catalog.TransactionFor(*connection.context);
		const auto schema = *transaction.Storage().CatalogName(0, "main");
		auto entry = catalog.Table(transaction, catalog.Schema(transaction, schema), tables[index]);
		unique_ptr<FunctionData> binding;
		auto function = entry->GetScanFunction(*connection.context, binding);
		vector<Identifier> names;
		vector<ColumnIndex> ids;
		for (idx_t column = 0; column < 64; ++column) {
			names.emplace_back("c" + std::to_string(column));
			ids.emplace_back(column);
		}
		auto get = make_uniq<LogicalGet>(TableIndex(91), BoundTableFunction(function), binding->Copy(),
		                                 vector<LogicalType>(64, LogicalType::BIGINT), std::move(names));
		get->SetColumnIds(std::move(ids));
		get->ResolveOperatorTypes();
		PrepareRocksPlanningDependencies(*connection.context, *get);
		shared_ptr<TableFunctionInfo> cache;
		auto full = function.get_scan_work(*connection.context, *get, cache);
		vector<unique_ptr<Expression>> predicates;
		predicates.push_back(BoundComparisonExpression::Create(
		    ExpressionType::COMPARE_GREATERTHANOREQUALTO,
		    make_uniq<BoundColumnRefExpression>(LogicalType::BIGINT, ColumnBinding(TableIndex(91), ProjectionIndex(1))),
		    make_uniq<BoundConstantExpression>(Value::BIGINT(sizes[index] - 1))));
		function.pushdown_complex_filter(*connection.context, *get, get->bind_data.get(), predicates);
		get->table_filters.PushFilter(
		    ProjectionIndex(1), ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_GREATERTHANOREQUALTO,
		                                                                 Value::BIGINT(sizes[index] - 1)));
		auto filtered = function.get_scan_work(*connection.context, *get, cache);
		vector<std::optional<TableScanWork>> result;
		result.push_back(full ? std::optional<TableScanWork>(*full) : std::nullopt);
		result.push_back(filtered ? std::optional<TableScanWork>(*filtered) : std::nullopt);
		connection.Rollback();
		return result;
	};
	vector<vector<std::optional<TableScanWork>>> captured;
	PlanningFactsArchive archive;
	{
		PlanningFactsScope capture(*connection.context, PlanningFactsMode::Capture);
		for (idx_t i = 0; i < sizes.size(); ++i) {
			captured.push_back(work(i));
			auto result = RunQuery(connection, query(i));
			REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == sizes[i]);
		}
		archive = capture.Export();
		REQUIRE(archive.Records().size() == 4);
		REQUIRE(archive.Records()[0].layouts->front().base.size() == 16000);
		REQUIRE(archive.Records()[0].layouts->front().synopsis_complete);
		REQUIRE(archive.Records()[1].layouts->front().synopsis_complete);
		REQUIRE(archive.Records()[2].layouts_captured);
		REQUIRE(archive.Records()[2].layouts);
		REQUIRE(archive.Records()[2].layouts->front().base.size() == sizes[2] * 64);
		REQUIRE(archive.Records()[2].layouts->front().synopsis_complete == scalar_boundary);
		REQUIRE(archive.Records()[3].layouts_captured);
		REQUIRE_FALSE(archive.Records()[3].layouts);
		REQUIRE(capture.Complete());
	}
	{
		PlanningFactsScope replay(*connection.context, PlanningFactsMode::Archive);
		replay.LoadArchive(archive);
		for (idx_t i = 0; i < sizes.size(); ++i) {
			const auto replayed = work(i);
			for (idx_t kind = 0; kind < replayed.size(); ++kind) {
				REQUIRE(bool(replayed[kind]) == bool(captured[i][kind]));
				REQUIRE(bool(replayed[kind]) == (i < (kind && !scalar_boundary ? 2 : 3)));
				if (!replayed[kind]) {
					continue;
				}
				REQUIRE(replayed[kind]->base_gets == captured[i][kind]->base_gets);
				REQUIRE(replayed[kind]->base_bytes == captured[i][kind]->base_bytes);
				REQUIRE(replayed[kind]->delta_gets == captured[i][kind]->delta_gets);
				REQUIRE(replayed[kind]->delta_bytes == captured[i][kind]->delta_bytes);
				REQUIRE(replayed[kind]->synopsis_gets == captured[i][kind]->synopsis_gets);
				REQUIRE(replayed[kind]->storage_predicate_evaluations ==
				        captured[i][kind]->storage_predicate_evaluations);
				REQUIRE(replayed[kind]->native_filter_rows == captured[i][kind]->native_filter_rows);
				REQUIRE(replayed[kind]->candidate_batches == captured[i][kind]->candidate_batches);
				REQUIRE(replayed[kind]->selection_rows == captured[i][kind]->selection_rows);
			}
			auto result = RunQuery(connection, query(i));
			REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == sizes[i]);
		}
		REQUIRE(replay.LiveObservations() == 0);
	}
}

TEST_CASE("Archived known unknown and absent source requests never invoke supplied live providers",
          "[rocks_planning_archive_provider_isolation]") {
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	DuckDB host(nullptr, &config);
	Connection connection(host);
	Execute(connection,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	Execute(connection, "SET debug_enable_cbo=true");
	Execute(connection,
	        "ATTACH " + SQLString::ToString(TestCreatePath("archive-provider-isolation")) + " AS rocks (TYPE rocksdb)");
	Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY,value BIGINT)");
	Execute(connection, "INSERT INTO rocks.main.t VALUES(1,10),(2,20),(3,30)");
	connection.BeginTransaction();
	auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
	auto &storage = catalog.TransactionFor(*connection.context).Storage();
	const auto table = *storage.CatalogName(*storage.CatalogName(0, "main"), "t");
	connection.Rollback();
	catalog.Domain()->Analyze(table, 1);
	const auto query = "SELECT id,value FROM rocks.main.t WHERE value>=20 ORDER BY id";
	PlanningFactsArchive archive;
	string captured_plan;
	{
		PlanningFactsScope capture(*connection.context, PlanningFactsMode::Capture);
		REQUIRE(RunQuery(connection, query)->RowCount() == 2);
		captured_plan = RunQuery(connection, "EXPLAIN " + string(query))->Collection().GetValue(1, 0).ToString();
		archive = capture.Export();
		REQUIRE(archive.Complete());
		REQUIRE(archive.Records().size() == 1);
		REQUIRE(archive.Records()[0].visible_rows == 3);
		REQUIRE(archive.Records()[0].columns);
		REQUIRE(archive.Records()[0].layouts);
	}
	idx_t calls = 0;
	const auto rows = [&]() -> std::optional<idx_t> {
		++calls;
		throw InvalidInputException("Live row provider is blocked");
	};
	const auto columns = [&]() -> std::optional<AnalyzedStatistics> {
		++calls;
		throw InvalidInputException("Live column provider is blocked");
	};
	const auto layouts = [&]() -> std::optional<vector<TabletStats>> {
		++calls;
		throw InvalidInputException("Live layout provider is blocked");
	};
	REQUIRE_THROWS_MATCHES(
	    rows(), std::exception,
	    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("Live row provider is blocked")));
	REQUIRE_THROWS_MATCHES(
	    columns(), std::exception,
	    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("Live column provider is blocked")));
	REQUIRE_THROWS_MATCHES(
	    layouts(), std::exception,
	    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("Live layout provider is blocked")));
	REQUIRE(calls == 3);
	calls = 0;
	std::optional<AnalyzedStatistics> retained_columns;
	std::optional<vector<TabletStats>> retained_layouts;
	for (idx_t kind = 0; kind < 3; ++kind) {
		INFO("archive request kind " << kind);
		auto records = archive.Records();
		if (kind) {
			auto &record = records[0];
			record.visible_rows.reset();
			record.columns.reset();
			record.layouts.reset();
			record.cardinality_captured = record.columns_captured = record.layouts_captured = kind == 1;
		}
		PlanningFactsScope replay(*connection.context, PlanningFactsMode::Archive);
		replay.LoadArchive(records);
		auto state = PlanningFactsState::Current(*connection.context);
		if (kind == 2) {
			REQUIRE_THROWS_WITH(state->Rows(0, rows), Catch::Matchers::Contains("Missing archived cardinality"));
			REQUIRE_THROWS_WITH(state->Columns(0, columns, state),
			                    Catch::Matchers::Contains("Missing archived column"));
			REQUIRE_THROWS_WITH(state->Layouts(0, layouts, state),
			                    Catch::Matchers::Contains("Missing archived scan layout"));
			REQUIRE(connection.Query(query)->HasError());
		} else {
			const auto count = state->Rows(0, rows);
			auto values = state->Columns(0, columns, state);
			auto pages = state->Layouts(0, layouts, state);
			REQUIRE(bool(count) == (kind == 0));
			REQUIRE(bool(values) == (kind == 0));
			REQUIRE(bool(pages) == (kind == 0));
			if (!kind) {
				REQUIRE(*count == 3);
				retained_columns = std::move(values);
				retained_layouts = std::move(pages);
				REQUIRE(RunQuery(connection, "EXPLAIN " + string(query))->Collection().GetValue(1, 0).ToString() ==
				        captured_plan);
			}
			auto result = RunQuery(connection, query);
			REQUIRE(result->RowCount() == 2);
			REQUIRE(result->Collection().GetValue(1, 1).GetValue<int64_t>() == 30);
		}
		REQUIRE(calls == 0);
		REQUIRE(replay.LiveObservations() == 0);
	}
	archive = PlanningFactsArchive();
	REQUIRE(retained_columns->columns[1].minimum->GetValue<int64_t>() == 10);
	REQUIRE(retained_layouts->front().row_count == 3);
	REQUIRE_FALSE(retained_layouts->front().base_layout->pages.empty());
}

TEST_CASE("Rocks source locals claim one execution and reject foreign owners", "[rocks_scan_local_owner]") {
	for (auto mode : {ScanReadMode::Full, ScanReadMode::EarlySelectionLate}) {
		DBConfig config;
		config.SetOptionByName("allow_unsigned_extensions", true);
		DuckDB db(nullptr, &config);
		Connection connection(db);
		Execute(connection,
		        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
		Execute(connection,
		        "ATTACH " + SQLString::ToString(TestCreatePath("rocks-local-owner-" + std::to_string(uint8_t(mode)))) +
		            " AS rocks (TYPE rocksdb)");
		Execute(connection, "CREATE TABLE rocks.main.t(id BIGINT PRIMARY KEY, value VARCHAR)");
		Execute(connection, "INSERT INTO rocks.main.t VALUES (1,'one'),(2,'two'),(3,NULL)");
		connection.BeginTransaction();
		auto &catalog = Catalog::GetCatalog(*connection.context, "rocks").Cast<RocksCatalog>();
		auto &transaction = catalog.TransactionFor(*connection.context);
		auto &storage = transaction.Storage();
		const auto schema = *storage.CatalogName(0, "main");
		auto entry = catalog.Table(transaction, catalog.Schema(transaction, schema), *storage.CatalogName(schema, "t"));
		unique_ptr<FunctionData> bind;
		auto function = entry->GetScanFunction(*connection.context, bind, mode);
		REQUIRE(function.init_local);
		TableFilterSet filters;
		filters.PushFilter(ProjectionIndex(0), ExpressionFilter::CreateComparisonFilter(
		                                           ExpressionType::COMPARE_GREATERTHAN, Value::BIGINT(1)));
		TableFunctionInitInput initialize(bind.get(), vector<column_t> {0, 1}, vector<idx_t> {}, &filters);
		auto global = function.init_global(*connection.context, initialize);
		REQUIRE(global->MaxThreads() == 1);
		ThreadContext thread(*connection.context);
		ExecutionContext execution(*connection.context, thread, nullptr);
		auto copy = bind->Copy();
		TableFunctionInitInput foreign(copy.get(), vector<column_t> {0, 1}, vector<idx_t> {}, &filters);
		REQUIRE_THROWS(function.init_local(execution, foreign, global.get()));
		REQUIRE_THROWS(function.init_local(execution, initialize, nullptr));
		auto local = function.init_local(execution, initialize, global.get());
		REQUIRE(local);
		REQUIRE_THROWS(function.init_local(execution, initialize, global.get()));
		auto other = function.init_global(*connection.context, initialize);
		DataChunk output;
		output.Initialize(BufferManager::GetBufferManager(*db.instance).GetBufferAllocator(),
		                  {LogicalType::BIGINT, LogicalType::VARCHAR});
		TableFunctionInput missing(bind.get(), nullptr, global.get());
		REQUIRE_THROWS(function.function(*connection.context, missing, output));
		TableFunctionInput wrong_owner(bind.get(), local.get(), other.get());
		REQUIRE_THROWS(function.function(*connection.context, wrong_owner, output));
		TableFunctionInput input(bind.get(), local.get(), global.get());
		function.function(*connection.context, input, output);
		REQUIRE(output.size() == 2);
		REQUIRE(output.GetValue(0, 0).GetValue<int64_t>() == 2);
		REQUIRE(output.GetValue(1, 0).GetValue<string>() == "two");
		REQUIRE(output.GetValue(1, 1).IsNull());
		DataChunk retained;
		retained.InitializeEmpty(output.GetTypes());
		retained.Reference(output);
		function.function(*connection.context, input, output);
		REQUIRE(output.size() == 0);
		TableFunctionInput wrong_bind(copy.get(), local.get(), global.get());
		REQUIRE_THROWS(function.function(*connection.context, wrong_bind, output));
		REQUIRE_THROWS(function.function(*connection.context, input, output));
		local.reset();
		global.reset();
		other.reset();
		transaction.Statement(*connection.context)->StatementEnd(*connection.context, nullptr);
		connection.Rollback();
		REQUIRE(retained.GetValue(1, 0).GetValue<string>() == "two");
	}
}

TEST_CASE("Column page encoding cost separates string payloads from fixed width controls",
          "[.][rocks_column_encode_cost]") {
	const bool paired = FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_COLUMN_INIT_CONTROL") == "1";
	DuckDB database(nullptr);
	auto &fs = FileSystem::GetFileSystem(*database.instance);
	const auto proof = FileSystem::GetEnvVariable("DUCKDB_ROCKS_BASE_SCALE_PROOF");
	REQUIRE_FALSE(proof.empty());
	auto output = fs.OpenFile(proof + (paired ? ".column_encode_pair.csv" : ".column_encode_cost.csv"),
	                          FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
	string header =
	    string("case,") + (paired ? "path," : "") + "sample,iterations,page_bytes,checksum,wall_ns,process_cpu_ns\n";
	fs.Write(*output, header.data(), header.size(), 0);
	constexpr idx_t count = 1024, limit = 16 * 1024 * 1024;
	const vector<LogicalType> types {LogicalType::BIGINT, LogicalType::DOUBLE, LogicalType::BOOLEAN,
	                                 LogicalType::VARCHAR, LogicalType::VARCHAR};
	for (idx_t test = 0; test < types.size(); ++test) {
		if (paired && test < 3) {
			continue;
		}
		Vector input(types[test], count);
		for (idx_t row = 0; row < count; ++row) {
			Value value(types[test]);
			if (row % 13) {
				if (test < 3) {
					value = test == 0   ? Value::BIGINT(int64_t(row) - 512)
					        : test == 1 ? Value::DOUBLE(double(row) * -0.5)
					                    : Value::BOOLEAN(row % 2);
				} else {
					value = Value(string(test == 3 ? 64 : 8192, char('a' + row % 23)));
				}
			}
			input.SetValue(row, value);
		}
		FlatVector::SetSize(input, count);
		const auto size = ColumnPageDecodedSize(input, 0, count, limit);
		vector<uint8_t> bytes(size, 0xa5);
		const idx_t iterations = test < 3 ? 16384 : test == 3 ? 1024 : 64;
		for (idx_t sample = 0; sample < 10; ++sample) {
			for (idx_t pass = 0; pass < (paired ? 2 : 1); ++pass) {
				const bool clear = paired && (sample + pass) % 2 == 0;
				uint64_t checksum = 0;
				const auto cpu = ProcessCPUTimeNs();
				const auto begin = std::chrono::steady_clock::now();
				for (idx_t iteration = 0; iteration < iterations; ++iteration) {
					const auto page = EncodeColumnPageInto(
					    input, 0, count,
					    [&](idx_t requested) {
						    if (clear) {
							    memset(bytes.data(), 0, requested);
						    }
						    return std::span<uint8_t>(bytes.data(), requested);
					    },
					    limit);
					checksum += page.decoded_length + *page.null_count + bytes.front() + bytes.back();
				}
				const auto end = std::chrono::steady_clock::now();
				const auto cpu_after = ProcessCPUTimeNs();
				if (sample < 2) {
					continue;
				}
				const auto duration = std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count();
				auto line = std::to_string(test) + "," + (paired ? (clear ? "clear_control," : "encode,") : "") +
				            std::to_string(sample - 2) + "," + std::to_string(iterations) + "," + std::to_string(size) +
				            "," + std::to_string(checksum) + "," + std::to_string(duration) + "," +
				            std::to_string(cpu_after.first + cpu_after.second - cpu.first - cpu.second) + "\n";
				fs.Write(*output, line.data(), line.size(), fs.GetFileSize(*output));
			}
		}
	}
}

TEST_CASE("Row target codec cost separates encoding from its primary key control", "[.][rocks_row_target_cost]") {
	const bool direct_probe = FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_TARGET_DIRECT_PROBE") == "1";
	DuckDB database(nullptr);
	auto &fs = FileSystem::GetFileSystem(*database.instance);
	const auto proof = FileSystem::GetEnvVariable("DUCKDB_ROCKS_BASE_SCALE_PROOF");
	REQUIRE_FALSE(proof.empty());
	auto output = fs.OpenFile(proof + ".row_target_cost.csv",
	                          FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
	string header = "case,path,sample,rows,bytes,checksum,wall_ns,process_cpu_ns\n";
	fs.Write(*output, header.data(), header.size(), 0);
	constexpr idx_t count = 262144;
	const vector<string> keys {string(), EncodePrimaryKey(int64_t(42)), string(1024, 'x')};
	for (idx_t key = 0; key < keys.size(); ++key) {
		RowTarget target {{1, 2, keys[key]}, {3, 4, 0}};
		REQUIRE(DecodeRowTarget(EncodeRowTarget(target)) == target);
		std::string direct;
		if (direct_probe) {
			direct.resize(ROW_TARGET_FIXED_BYTES + keys[key].size());
		}
		for (idx_t sample = 0; sample < 10; ++sample) {
			for (idx_t pass = 0; pass < (direct_probe ? 3 : 2); ++pass) {
				const auto path = direct_probe ? (sample + pass) % 3 : ((sample + pass) % 2 == 0 ? 1 : 0);
				const bool encode_target = path == 1;
				uint64_t bytes = 0, checksum = 0;
				const auto cpu = ProcessCPUTimeNs();
				const auto begin = std::chrono::steady_clock::now();
				if (path == 2) {
					for (idx_t row = 0; row < count; ++row) {
						target.location.ordinal = row;
						EncodeRowTargetInto(target, std::span<char>(direct.data(), direct.size()));
						bytes += direct.size();
						checksum += uint8_t(direct.back());
					}
				} else {
					for (idx_t row = 0; row < count; ++row) {
						target.location.ordinal = row;
						const auto encoded = encode_target ? EncodeRowTarget(target) : EncodePrimaryKey(int64_t(row));
						bytes += encoded.size();
						checksum += uint8_t(encoded.back());
					}
				}
				const auto end = std::chrono::steady_clock::now();
				const auto cpu_after = ProcessCPUTimeNs();
				REQUIRE(bytes == count * (path != 0 ? ROW_TARGET_FIXED_BYTES + keys[key].size() : 8));
				REQUIRE(checksum == count / 256 * 32640);
				if (sample < 2) {
					continue;
				}
				const auto duration = std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count();
				auto line = std::to_string(key) + "," +
				            (path == 2       ? "target_into"
				             : encode_target ? "target"
				                             : "primary_control") +
				            "," + std::to_string(sample - 2) + "," + std::to_string(count) + "," +
				            std::to_string(bytes) + "," + std::to_string(checksum) + "," + std::to_string(duration) +
				            "," + std::to_string(cpu_after.first + cpu_after.second - cpu.first - cpu.second) + "\n";
				fs.Write(*output, line.data(), line.size(), fs.GetFileSize(*output));
			}
		}
	}
}

idx_t SettleReadRate(rocksdb::RateLimiter &limiter, int64_t rate) {
	if (limiter.GetBytesPerSecond() == rate) {
		return 0;
	}
	const auto previous_burst = limiter.GetSingleBurstBytes();
	REQUIRE(previous_burst > 0);
	limiter.SetBytesPerSecond(rate);
	// Consume any tokens carried over from the previous rate outside the measured interval.
	idx_t remaining = idx_t(previous_burst);
	while (remaining) {
		const auto burst = limiter.GetSingleBurstBytes();
		REQUIRE(burst > 0);
		const auto request = MinValue(remaining, idx_t(burst));
		const auto granted =
		    limiter.RequestToken(request, 0, rocksdb::Env::IO_USER, nullptr, rocksdb::RateLimiter::OpType::kRead);
		REQUIRE((granted > 0 && granted <= request));
		remaining -= granted;
	}
	return idx_t(previous_burst);
}

TEST_CASE("Wide Base capacity preserves byte sealing and complete native SQL results",
          "[.][rocks_wide_capacity_cost]") {
	const auto mode = FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_WIDE_CAPACITY");
	REQUIRE((mode == "smoke" || mode == "1" || mode == "variable" || mode == "variable_smoke" ||
	         mode == "variable_mutations" || mode == "variable_mutations_smoke"));
	const bool mutations = mode == "variable_mutations" || mode == "variable_mutations_smoke";
	const bool variable = mutations || mode == "variable" || mode == "variable_smoke";
	const bool smoke = mode == "smoke" || mode == "variable_smoke" || mode == "variable_mutations_smoke";
	const auto write_probe_mode = FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_WIDE_WRITE_PROBE");
	const bool write_probe = !write_probe_mode.empty();
	const bool write_compare = write_probe_mode == "compare";
	const bool stage_trace = write_compare && FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_STAGE_TRACE") == "1";
	const bool write_cpu = write_compare || write_probe_mode == "cpu";
	const bool planning_probe = write_probe_mode == "planning";
	const bool commit_probe = write_probe_mode == "commit";
	const bool background_capacity = write_probe_mode == "capacity_background";
	const bool tail_probe = write_probe_mode == "product_tail_trace";
	const bool product_live = write_probe_mode == "product_mixed_trace" || tail_probe;
	const bool mixed_live = write_probe_mode == "background_mixed_trace" || product_live;
	const bool background_trace = write_probe_mode == "background_live_trace" || mixed_live;
	const bool sync_pair = write_probe_mode == "sync_pair";
	const auto pair_layout = sync_pair ? FileSystem::GetEnvVariable("DUCKDB_ROCKS_PAIR_LAYOUT") : string();
	const auto page_probe = sync_pair ? FileSystem::GetEnvVariable("DUCKDB_ROCKS_PAIR_PAGE_ROWS") : string();
	REQUIRE((page_probe.empty() || page_probe == "4096" || page_probe == "256" || page_probe == "128"));
	const uint32_t delta_rows = page_probe == "128" ? 128 : page_probe == "256" ? 256 : 4096;
	REQUIRE((pair_layout.empty() || pair_layout == "clustered" || pair_layout == "spread"));
	const bool background_live = write_probe_mode == "background_live" || background_trace;
	const bool capacity_probe = write_probe_mode == "capacity" || background_capacity;
	REQUIRE((!write_probe || (mutations && smoke)));
	const idx_t rows = !pair_layout.empty() ? 24576 : smoke ? 8192 : 2 * 65536 + 8192;
	constexpr idx_t text_columns = 16, columns = text_columns + 3, batch_rows = 1024;
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	const auto native_path = TestCreatePath("wide-capacity-native.duckdb");
	DuckDB host(native_path.c_str(), &config);
	Connection writer(host), old_reader(host), oracle(host);
	Execute(writer,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &fs = FileSystem::GetFileSystem(*host.instance);
	auto native = product_live ? nullptr : domain_detail::CreateHostNativeResources(manager);
	auto live_runtime =
	    background_live && !product_live ? std::make_shared<BaseMaintenance>(*host.instance, native) : nullptr;
	if (!product_live) {
		RegisterTestNativeStorage(*host.instance, "rocks_wide_test", native, true, live_runtime,
		                          page_probe.empty() ? 0 : delta_rows);
	}
	const auto root = TestCreatePath("wide-capacity-rocks");
	const auto attach = "ATTACH " + SQLString::ToString(root) +
	                    (product_live ? " AS wide (TYPE rocksdb)" : " AS wide (TYPE rocks_wide_test)");
	Execute(writer, attach);
	string definition = "id BIGINT PRIMARY KEY", projection = "id", values = "i";
	vector<LogicalType> types {LogicalType::BIGINT};
	for (idx_t column = 0; column < text_columns; ++column) {
		const auto name = "v" + std::to_string(column);
		definition += "," + name + " VARCHAR";
		projection += "," + name;
		const auto seed = "sha256('wide-capacity-v1:" + std::to_string(column) + ":' || i::VARCHAR)";
		string text = seed;
		if (variable) {
			const auto length = string(column == 0 ? "CASE WHEN i%8192=5 THEN 65536 ELSE " : "") +
			                    "CASE WHEN i%97=0 THEN 4096 ELSE list_extract([1,11,12,13,64,127,257],(i+" +
			                    std::to_string(column) + ")%7+1) END" + (column == 0 ? " END" : "");
			text = "CASE WHEN i%11=0 THEN '' ELSE (CASE WHEN i%7=0 THEN '中🙂' ELSE '' END) || rpad(" + seed + "," +
			       length + "," + seed + ") END";
		}
		values += ",CASE WHEN i%" + std::to_string(19 + column) + "=0 THEN NULL ELSE " + text + " END";
		types.push_back(LogicalType::VARCHAR);
	}
	definition += ",d DOUBLE,b BOOLEAN";
	projection += ",d,b";
	values += ",CASE WHEN i%29=0 THEN NULL ELSE i*0.25::DOUBLE END,CASE WHEN i%23=0 THEN NULL ELSE i%2=0 END";
	types.push_back(LogicalType::DOUBLE);
	types.push_back(LogicalType::BOOLEAN);
	for (const auto &target : {string("wide.main.t"), string("oracle")}) {
		Execute(writer, "CREATE TABLE " + target + "(" + definition + ")");
		for (idx_t first = 0; first < rows; first += batch_rows) {
			Execute(writer, "INSERT INTO " + target + " SELECT " + values + " FROM range(" + std::to_string(first) +
			                    "," + std::to_string(MinValue(rows, first + batch_rows)) + ") r(i)");
		}
	}
	writer.BeginTransaction();
	auto domain = Catalog::GetCatalog(*writer.context, Identifier("wide")).Cast<RocksCatalog>().Domain();
	writer.Commit();
	const auto proof_path = FileSystem::GetEnvVariable("DUCKDB_ROCKS_BASE_SCALE_PROOF");
	REQUIRE_FALSE(proof_path.empty());
	auto open = [&](const string &suffix, string header) {
		auto file =
		    fs.OpenFile(proof_path + suffix, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		fs.Write(*file, header.data(), header.size(), 0);
		return file;
	};
	auto append = [&](FileHandle &file, string text) {
		fs.Write(file, text.data(), text.size(), idx_t(file.GetFileSize()));
		file.Sync();
	};
	auto geometry = open(".wide_geometry.csv", "kind,id,rows,bytes,references,level\n");
	TableId table;
	idx_t group_count = 0, covered = 0;
	{
		auto view = domain->CaptureSnapshot();
		table = *view->CatalogName(*view->CatalogName(0, "main"), "t");
		const auto head = view->TabletHead(table, 1);
		REQUIRE(head.group_max_rows == 524288);
		REQUIRE(head.group_max_bytes == 128ULL << 20);
		for (auto id : view->RowGroups(table, 1)) {
			const auto &group = view->RowGroup(table, 1, id);
			REQUIRE(group.row_count > 0);
			REQUIRE(group.row_count < head.group_max_rows);
			REQUIRE(group.bytes <= head.group_max_bytes);
			covered += group.row_count;
			++group_count;
			append(*geometry, "group," + std::to_string(id) + "," + std::to_string(group.row_count) + "," +
			                      std::to_string(group.bytes) + ",0,0\n");
		}
	}
	REQUIRE(covered == rows);
	REQUIRE((smoke ? group_count == 1 : group_count > 1));
	REQUIRE(domain->Options().max_transaction_bytes == 16ULL << 20);
	if (background_live || sync_pair) {
		if (sync_pair) {
			test_support::FlushBase(*domain, table);
		}
		const auto flush_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(35);
		while (domain->CaptureSnapshot()->GetPendingBaseBytes() && std::chrono::steady_clock::now() < flush_deadline) {
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
		}
		REQUIRE(domain->CaptureSnapshot()->GetPendingBaseBytes() == 0);
		const auto key = EncodePrimaryKey(int64_t(17));
		auto initial = domain->CaptureSnapshot();
		const auto initial_target = initial->Lookup(table, 1, key);
		REQUIRE(initial_target);
		const auto initial_files = initial->BaseFiles(table, 1, initial_target->location.row_group_id);
		REQUIRE_FALSE(initial_files.empty());
		initial.reset();
		auto windows =
		    open(".validation_windows.csv", "phase,rows,windows,peak_window_rows,window_limit,preloaded_compute\n");
		auto compare = [&](Connection &actual, Connection &expected, const string &phase,
		                   const string &source = "wide.main.t", idx_t deleted = 0) {
			if (deleted) {
				auto count = RunQuery(expected, "SELECT count(*) FROM oracle");
				REQUIRE(count->Collection().GetValue(0, 0) == Value::BIGINT(rows - deleted));
			}
			CompareStorageWindows(
			    manager, fs, *windows, expected, projection, types, rows - deleted, phase,
			    [&](auto &consume) {
				    QueryResultStream<> stream(
				        actual.Submit("SELECT " + projection + " FROM " + source + " ORDER BY id"));
				    while (auto chunk = stream.Fetch()) {
					    consume(*chunk);
				    }
				    INFO((stream.HasError() ? stream.GetError() : string()));
				    REQUIRE_FALSE(stream.HasError());
			    },
			    deleted != 0);
		};
		constexpr idx_t live_requests = 128, delete_interval = 4, delete_rows = 8;
		constexpr idx_t delete_span = live_requests / delete_interval * delete_rows;
		auto is_delete = [&](idx_t request) {
			return mixed_live && request % delete_interval == 1;
		};
		auto first_row = [&](idx_t client, idx_t request) {
			// The 8400-row stride preserves the expression periods (5, 6, 7, 8) across distinct Delta pages.
			const auto shift = pair_layout == "spread" ? request * 8400 : 0;
			const auto half = sync_pair ? 4096 : rows / 2;
			const auto update_rows = mixed_live ? half - delete_span : half;
			return client * half + (request % (update_rows / 128)) * 128 + shift;
		};
		auto update = [&](const string &target, idx_t client, idx_t request) {
			string assignments;
			for (idx_t column = 0; column < text_columns; ++column) {
				const auto offset = "(id+" + std::to_string(column) + ")";
				const auto seed = "sha256('live:" + std::to_string(client) + ":" + std::to_string(request) + ":" +
				                  std::to_string(column) + ":'||id::VARCHAR)";
				const auto length = column == 0 ? string("CASE WHEN id%8=1 THEN 65536 ELSE 127 END")
				                                : "list_extract([1,11,12,13,257,4096]," + offset + "%6+1)";
				assignments += (column ? ",v" : "v") + std::to_string(column) + "=CASE WHEN " + offset +
				               "%5=0 THEN NULL WHEN " + offset + "%7=0 THEN '' ELSE chr(20013)||chr(128578)||rpad(" +
				               seed + "," + length + "," + seed + ") END";
			}
			const auto first = first_row(client, request);
			return "UPDATE " + target + " SET " + assignments + ",d=" + std::to_string(request) +
			       ",b=id%2=0 WHERE id>=" + std::to_string(first) + " AND id<" + std::to_string(first + 128);
		};
		if (sync_pair) {
			REQUIRE(domain->CaptureSnapshot()->TabletHead(table, 1).delta_page_rows == delta_rows);
			const auto path = TestCreatePath("wide-pair.duckdb");
			const auto attach_native = "ATTACH " + SQLString::ToString(path) + " AS mirror";
			Execute(writer, attach_native);
			Execute(writer, "CREATE TABLE mirror.main.t(" + definition + ")");
			Execute(writer, "INSERT INTO mirror.main.t SELECT * FROM oracle ORDER BY id");
			Execute(writer, "CHECKPOINT mirror");
			old_reader.BeginTransaction();
			compare(old_reader, oracle, "rocks_before");
			compare(old_reader, oracle, "native_before", "mirror.main.t");
			auto wal_size = [&]() {
				auto &catalog = Catalog::GetCatalog(*old_reader.context, Identifier("mirror"));
				return NumericCast<int64_t>(catalog.GetDatabaseSize(*old_reader.context).wal_size);
			};
			auto proof = open(".sync_pair.csv", "sample,first,engine,rows,wall_us,native_wal_growth\n");
			Execute(writer, "SET enable_logging=true; SET logging_level='debug'; SET disabled_log_types='QueryLog'; "
			                "SET logging_mode='disable_selected'");
			string measurements;
			const bool reverse = FileSystem::GetEnvVariable("DUCKDB_ROCKS_PAIR_REVERSE") == "1";
			for (idx_t sample = 0; sample < 6; ++sample) {
				for (idx_t order = 0; order < 2; ++order) {
					const bool rocks = ((sample + order) % 2 == 0) != reverse;
					const auto sql = update(rocks ? "wide.main.t" : "mirror.main.t", sample % 2, sample / 2);
					const auto before = wal_size();
					const auto start = std::chrono::steady_clock::now();
					auto result = RunQuery(writer, sql);
					const auto us =
					    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start)
					        .count();
					const auto growth = wal_size() - before;
					REQUIRE(result->Collection().GetValue(0, 0).GetValue<int64_t>() == 128);
					REQUIRE((rocks ? growth == 0 : growth > 0));
					measurements += std::to_string(sample) + "," + std::to_string(1 - order) +
					                (rocks ? ",rocks," : ",native,") + "128," + std::to_string(us) + "," +
					                std::to_string(growth) + "\n";
				}
			}
			Logger::Flush(*host.instance);
			Execute(writer, "SET enable_logging=false");
			append(*proof, std::move(measurements));
			idx_t chunk_count = 0, encoded_bytes = 0;
			{
				StatsOptions limits;
				limits.collect_delta_layout = true;
				const auto stats = domain->CaptureSnapshot()->GetStats(table, 1, limits);
				REQUIRE_FALSE(stats.has_more);
				REQUIRE(stats.delta_layout);
				std::set<idx_t> ranges;
				for (idx_t sample = 0; sample < 6; ++sample) {
					const auto first = first_row(sample % 2, sample / 2);
					ranges.insert(first / delta_rows);
					ranges.insert((first + 127) / delta_rows);
				}
				chunk_count = stats.delta_layout->chunks.size();
				REQUIRE(chunk_count == ranges.size() * (columns - 1));
				for (const auto &chunk : stats.delta_layout->chunks) {
					encoded_bytes += chunk.encoded_bytes;
				}
			}
			Execute(writer, "COPY (SELECT timestamp,message FROM duckdb_logs() WHERE starts_with(message,'Rocks SQL "
			                "native_commit ') OR starts_with(message,'Rocks SQL commit ') ORDER BY timestamp) TO " +
			                    SQLString::ToString(proof_path + ".sync_io.csv") + " (FORMAT CSV, HEADER)");
			compare(old_reader, oracle, "rocks_old");
			compare(old_reader, oracle, "native_old", "mirror.main.t");
			old_reader.Commit();
			for (idx_t sample = 0; sample < 6; ++sample) {
				Execute(writer, update("oracle", sample % 2, sample / 2));
			}
			compare(writer, oracle, "rocks_current");
			compare(writer, oracle, "native_current", "mirror.main.t");
			domain.reset();
			Execute(writer, "DETACH wide");
			Execute(writer, "DETACH mirror");
			Execute(writer, attach);
			Execute(writer, attach_native);
			compare(writer, oracle, "rocks_reopened");
			compare(writer, oracle, "native_reopened", "mirror.main.t");
			if (!page_probe.empty()) {
				writer.BeginTransaction();
				domain = Catalog::GetCatalog(*writer.context, Identifier("wide")).Cast<RocksCatalog>().Domain();
				writer.Commit();
				REQUIRE(domain->CaptureSnapshot()->TabletHead(table, 1).delta_page_rows == delta_rows);
				auto reads = open(".page_reads.csv", "query,sample,engine,wall_us\n");
				string samples;
				const std::array<string, 3> queries {"SELECT count(*),sum(length(v0)),sum(length(v7)),sum(d) FROM ",
				                                     "SELECT count(*),sum(length(v0)),sum(d) FROM ",
				                                     "SELECT id,v0,v7,d,b FROM "};
				const std::array<string, 3> filters {"", " WHERE v7>='8' AND v7<'9'", " WHERE id=17"};
				for (idx_t q = 0; q < queries.size(); ++q) {
					auto expected = RunQuery(oracle, queries[q] + "oracle" + filters[q]);
					for (idx_t sample = 0; sample < 9; ++sample) {
						for (idx_t order = 0; order < 2; ++order) {
							const bool rocks = ((sample + order) % 2 == 0) != reverse;
							const auto sql = queries[q] + (rocks ? "wide.main.t" : "mirror.main.t") + filters[q];
							const auto start = std::chrono::steady_clock::now();
							auto result = RunQuery(writer, sql);
							const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
							                    std::chrono::steady_clock::now() - start)
							                    .count();
							EqualStorageColumns(result->Collection(), expected->Collection());
							samples += std::to_string(q) + "," + std::to_string(sample) +
							           (rocks ? ",rocks," : ",native,") + std::to_string(us) + "\n";
						}
					}
				}
				append(*reads, std::move(samples));
				auto compact = domain->Begin();
				compact->BeginStatement();
				const auto start = std::chrono::steady_clock::now();
				const auto result = compact->StageCompaction(table, 1, 1);
				compact->FinishStatement();
				const auto staged = std::chrono::steady_clock::now();
				REQUIRE(result.groups_compacted == 1);
				REQUIRE(test_support::Commit(*compact).state == CommitState::COMMITTED);
				const auto end = std::chrono::steady_clock::now();
				auto report = open(".page_cost.csv",
				                   "page_rows,chunks,encoded_bytes,input_bytes,folds,rewrites,stage_us,commit_us\n");
				append(
				    *report,
				    std::to_string(delta_rows) + "," + std::to_string(chunk_count) + "," +
				        std::to_string(encoded_bytes) + "," + std::to_string(result.input_bytes) + "," +
				        std::to_string(result.column_folds) + "," + std::to_string(result.row_rewrites) + "," +
				        std::to_string(std::chrono::duration_cast<std::chrono::microseconds>(staged - start).count()) +
				        "," +
				        std::to_string(std::chrono::duration_cast<std::chrono::microseconds>(end - staged).count()) +
				        "\n");
				compare(writer, oracle, "rocks_compacted");
			}
			return;
		}
		old_reader.BeginTransaction();
		oracle.BeginTransaction();
		compare(old_reader, oracle, "live_old_before");
		if (tail_probe) {
			Connection mirror(host);
			auto tail =
			    open(".wide_tail.csv", "deleted,elapsed_us,revision,delta_chunks,delta_bytes,pk_group,pk_ordinal\n");
			auto previous = initial_target->location;
			for (idx_t deleted : {0, 8}) {
				auto mutate = [&](Connection &connection, const string &target) {
					connection.BeginTransaction();
					auto result = RunQuery(connection, update(target, 0, deleted));
					REQUIRE(result->Collection().GetValue(0, 0) == Value::BIGINT(128));
					if (deleted) {
						auto remove = RunQuery(connection, "DELETE FROM " + target + " WHERE id>=4088 AND id<4096");
						REQUIRE(remove->Collection().GetValue(0, 0) == Value::BIGINT(8));
					}
					connection.Commit();
				};
				mutate(writer, "wide.main.t");
				const auto ack = std::chrono::steady_clock::now();
				uint64_t first_revision = 0;
				StatsOptions limits;
				limits.collect_delta_layout = true;
				for (idx_t sample = 0;; ++sample) {
					if (sample) {
						std::this_thread::sleep_for(std::chrono::milliseconds(100));
					}
					auto view = domain->CaptureSnapshot();
					const auto elapsed = std::chrono::steady_clock::now() - ack;
					const auto stats = view->GetStats(table, 1, limits);
					REQUIRE_FALSE(stats.has_more);
					REQUIRE(stats.delta_layout);
					REQUIRE(view->GetPendingBaseBytes() == 0);
					const auto target = view->Lookup(table, 1, key);
					REQUIRE(target);
					const auto location = target->location;
					const auto revision = view->TabletHead(table, 1).publication_revision;
					uint64_t bytes = 0;
					for (const auto &chunk : stats.delta_layout->chunks) {
						bytes += chunk.encoded_bytes;
					}
					append(*tail,
					       std::to_string(deleted) + "," +
					           std::to_string(std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()) +
					           "," + std::to_string(revision) + "," +
					           std::to_string(stats.delta_layout->chunks.size()) + "," + std::to_string(bytes) + "," +
					           std::to_string(location.row_group_id) + "," + std::to_string(location.ordinal) + "\n");
					REQUIRE(elapsed < std::chrono::seconds(30));
					if (!sample) {
						REQUIRE(bytes > 0);
						first_revision = revision;
					}
					if (stats.delta_layout->chunks.empty()) {
						REQUIRE(revision > first_revision);
						if (deleted) {
							REQUIRE(location.row_group_id > previous.row_group_id);
						} else {
							REQUIRE_FALSE(location != previous);
						}
						previous = location;
						break;
					}
				}
				mutate(mirror, "oracle");
				compare(writer, mirror, deleted ? "tail_mixed" : "tail_update", "wide.main.t", deleted);
			}
			compare(old_reader, oracle, "live_old_after");
			old_reader.Commit();
			oracle.Commit();
			Execute(writer, "DETACH wide");
			domain.reset();
			Execute(writer, attach);
			compare(writer, mirror, "tail_reopened", "wide.main.t", 8);
			return;
		}
		if (FileSystem::GetEnvVariable("DUCKDB_ROCKS_WIDE_FORCE_REWRITE") == "1") {
			auto rewrite = domain->Begin();
			rewrite->BeginStatement();
			const auto stats = rewrite->StageCompaction(table, 1, initial_target->location.row_group_id,
			                                            CompactionOptions {CompactionMode::kRewriteRows});
			rewrite->FinishStatement();
			REQUIRE(stats.row_rewrites == 1);
			REQUIRE(test_support::Commit(*rewrite).state == CommitState::COMMITTED);
			const auto groups = domain->CaptureSnapshot()->RowGroups(table, 1);
			REQUIRE(groups.size() == 1);
			REQUIRE(groups.front() != initial_target->location.row_group_id);
		}
		struct Request {
			string sql, status, error;
			int64_t started_us, duration_us;
		};
		vector<Request> requests[2];
		string failures[2];
		Connection clients[] {Connection(host), Connection(host)};
		std::atomic<bool> start {false}, stop {false};
		const auto begun = std::chrono::steady_clock::now();
		if (background_trace) {
			Execute(writer, "SET enable_logging=true; SET logging_level='debug'; SET disabled_log_types='QueryLog'; "
			                "SET logging_mode='disable_selected'");
			DUCKDB_LOG_DEBUG(*host.instance, "Rocks Base anchor steady_us=%lld",
			                 std::chrono::duration_cast<std::chrono::microseconds>(begun.time_since_epoch()).count());
		}
		auto elapsed = [&]() {
			return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - begun)
			    .count();
		};
		auto work = [&](idx_t client) {
			try {
				while (!start.load()) {
					std::this_thread::yield();
				}
				for (idx_t request = 0; request < live_requests && !stop.load(); ++request) {
					string sql;
					const auto affected = is_delete(request) ? delete_rows : 128;
					if (is_delete(request)) {
						// Each client deletes disjoint ranges at the end of its half, outside the update cycle.
						const auto first =
						    (client + 1) * (rows / 2) - delete_span + request / delete_interval * delete_rows;
						sql = "DELETE FROM wide.main.t WHERE id>=" + std::to_string(first) + " AND id<" +
						      std::to_string(first + delete_rows);
					} else {
						sql = update("wide.main.t", client, request);
					}
					const auto before = elapsed();
					auto result = clients[client].Query(sql);
					result->Complete();
					Request record {sql, "ACK", "", before, elapsed() - before};
					if (result->HasError()) {
						record.error = result->GetError();
						const auto &extra = result->GetErrorObject().ExtraInfo();
						const auto commit = extra.find("commit_state");
						const bool rejected =
						    commit != extra.end()
						        ? commit->second == "REJECTED"
						        : record.error.find("Storage transaction rejected by conflict validation") !=
						                  string::npos ||
						              record.error.find("native write expansion exceeds headroom") != string::npos;
						record.status = rejected ? "REJECTED" : "UNEXPECTED";
					} else if (result->RowCount() != 1 ||
					           result->Collection().GetValue(0, 0) != Value::BIGINT(affected)) {
						record.status = "UNEXPECTED";
						record.error = "Incorrect affected row count";
					}
					requests[client].push_back(std::move(record));
					if (requests[client].back().status == "UNEXPECTED") {
						break;
					}
					std::this_thread::sleep_for(std::chrono::milliseconds(20));
				}
			} catch (const std::exception &ex) {
				failures[client] = ex.what();
			}
		};
		std::thread workers[] {std::thread(work, 0), std::thread(work, 1)};
		start.store(true);
		string layout_rows, observer_failure;
		auto previous = initial_target->location;
		bool published = false;
		idx_t sample = 0;
		const char *observation = "CaptureSnapshot";
		try {
			for (; sample < 24; ++sample) {
				observation = "CaptureSnapshot";
				const auto view = domain->CaptureSnapshot();
				StatsOptions limits;
				limits.collect_delta_layout = true;
				observation = "GetStats";
				const auto stats = view->GetStats(table, 1, limits);
				observation = "Lookup";
				const auto target = view->Lookup(table, 1, key);
				if (!target || target->identity != initial_target->identity || target->location.tablet_id != 1) {
					throw InvalidInputException("Wide background primary key identity changed");
				}
				const auto &location = target->location;
				// A fold preserves ordinals. A rewrite retires the old group and remaps the key.
				if (location != previous) {
					observation = "VerifyRewrite";
					const auto groups = view->RowGroups(table, 1);
					if (groups.size() != 1 || groups.front() != location.row_group_id ||
					    location.row_group_id <= previous.row_group_id) {
						throw InvalidInputException("Invalid wide background row group transition");
					}
					constexpr std::array<uint32_t, 1> id_column {1};
					auto row = view->Read(table, 1, location.row_group_id, location.ordinal, 1, id_column);
					if (row.data.size() != 1 || row.data.GetValue(0, 0) != Value::BIGINT(17)) {
						throw InvalidInputException("Wide background primary key points to the wrong row");
					}
				}
				observation = "BaseFiles";
				const auto files = view->BaseFiles(table, 1, location.row_group_id);
				if (stats.has_more || !stats.delta_layout || files.empty()) {
					throw InvalidInputException("Incomplete wide background observation");
				}
				uint64_t delta_bytes = 0;
				for (const auto &chunk : stats.delta_layout->chunks) {
					delta_bytes += chunk.encoded_bytes;
				}
				published = published || files[0].object_id != initial_files[0].object_id;
				observation = "TabletHead";
				const auto revision = view->TabletHead(table, 1).publication_revision;
				observation = "GetPendingBaseBytes";
				const auto pending = view->GetPendingBaseBytes();
				observation = "Record";
				layout_rows += std::to_string(elapsed()) + "," + std::to_string(revision) + "," +
				               std::to_string(stats.delta_layout->chunks.size()) + "," + std::to_string(delta_bytes) +
				               "," + std::to_string(pending) + "," + std::to_string(files[0].object_id) + "," +
				               std::to_string(location.row_group_id) + "," + std::to_string(location.ordinal) + "\n";
				previous = location;
				std::this_thread::sleep_for(std::chrono::milliseconds(500));
			}
		} catch (const std::exception &ex) {
			observer_failure = "sample=" + std::to_string(sample + 1) + " step=" + observation + " " + ex.what();
		}
		stop.store(true);
		for (auto &worker : workers) {
			worker.join();
		}
		unique_ptr<FileHandle> drain;
		vector<BaseFileRef> protected_files;
		const auto observe_drain = [&](const string &phase) {
			auto view = domain->CaptureSnapshot();
			StatsOptions limits;
			limits.collect_delta_layout = true;
			const auto stats = view->GetStats(table, 1, limits);
			REQUIRE_FALSE(stats.has_more);
			REQUIRE(stats.delta_layout);
			uint64_t bytes = 0, retired = 0;
			for (const auto &chunk : stats.delta_layout->chunks) {
				bytes += chunk.encoded_bytes;
			}
			auto cursor = view->OpenBaseFileScan();
			while (auto file = cursor->Next()) {
				if (file->references) {
					continue;
				}
				retired += file->reference.file_size;
				if (phase == "held") {
					REQUIRE(protected_files.size() < 256);
					REQUIRE(fs.FileExists(fs.JoinPath(root, file->reference.relative_locator)));
					protected_files.push_back(file->reference);
				}
			}
			append(*drain, phase + "," + std::to_string(elapsed()) + "," + std::to_string(view->GetPendingBaseBytes()) +
			                   "," + std::to_string(stats.delta_layout->chunks.size()) + "," + std::to_string(bytes) +
			                   "," + std::to_string(retired) + "," + std::to_string(protected_files.size()) + "\n");
			return retired;
		};
		if (product_live) {
			drain = open(".wide_drain.csv",
			             "phase,elapsed_us,pending_bytes,delta_chunks,delta_bytes,retired_bytes,protected_files\n");
			observe_drain("stopped");
		}
		if (background_trace) {
			Logger::Flush(*host.instance);
			Execute(writer, "SET enable_logging=false");
			Execute(writer,
			        "COPY (SELECT timestamp,message FROM duckdb_logs() WHERE starts_with(message,'Rocks Base ') "
			        "OR starts_with(message,'Rocks admission ') "
			        "OR starts_with(message,'Rocks maintenance wait ') "
			        "ORDER BY timestamp) TO " +
			            SQLString::ToString(proof_path + ".wide_live_turns.csv") + " (FORMAT CSV, HEADER)");
			if (product_live) {
				const auto first = std::to_string(clients[0].context->GetConnectionId());
				const auto second = std::to_string(clients[1].context->GetConnectionId());
				Execute(writer, "COPY (SELECT CASE WHEN connection_id=" + first +
				                    " THEN 0 ELSE 1 END AS client,query_id,timestamp,message FROM duckdb_logs "
				                    "WHERE starts_with(message,'Rocks SQL commit ') AND connection_id IN (" +
				                    first + "," + second + ") ORDER BY client,timestamp) TO " +
				                    SQLString::ToString(proof_path + ".wide_live_commits.csv") +
				                    " (FORMAT CSV, HEADER)");
			}
		}
		auto progress = open(".wide_live_requests.csv", "client,request,started_us,duration_us,status,rows\n");
		auto errors = open(".wide_live_errors.txt", "");
		auto layouts =
		    open(".wide_live_layout.csv",
		         "elapsed_us,revision,delta_chunks,delta_bytes,pending_bytes,base_object,pk_group,pk_ordinal\n");
		append(*layouts, std::move(layout_rows));
		INFO(observer_failure);
		REQUIRE(observer_failure.empty());
		Connection current_oracle(host);
		idx_t deleted = 0;
		for (idx_t client = 0; client < 2; ++client) {
			idx_t acknowledged = 0;
			idx_t deletes = 0;
			for (idx_t request = 0; request < requests[client].size(); ++request) {
				const auto &record = requests[client][request];
				append(
				    *progress,
				    std::to_string(client) + "," + std::to_string(request) + "," + std::to_string(record.started_us) +
				        "," + std::to_string(record.duration_us) + "," + record.status + "," +
				        std::to_string(record.status == "ACK" ? (is_delete(request) ? delete_rows : 128) : 0) + "\n");
				if (!record.error.empty()) {
					append(*errors, std::to_string(client) + ":" + std::to_string(request) + ":" + record.error + "\n");
				}
				INFO(record.error);
				REQUIRE(record.status != "UNEXPECTED");
				if (record.status == "ACK") {
					auto sql = record.sql;
					sql.replace(sql.find("wide.main.t"), 11, "oracle");
					Execute(current_oracle, sql);
					++acknowledged;
					if (is_delete(request)) {
						++deletes;
						deleted += delete_rows;
					}
				}
			}
			INFO(failures[client]);
			REQUIRE(failures[client].empty());
			REQUIRE(acknowledged > deletes);
			REQUIRE((!mixed_live || deletes > 0));
		}
		REQUIRE_FALSE(domain->NeedsRecovery());
		REQUIRE(published);
		compare(writer, current_oracle, "live_current", "wide.main.t", deleted);
		compare(old_reader, oracle, "live_old_after");
		if (product_live) {
			REQUIRE(observe_drain("held") > 0);
		}
		old_reader.Commit();
		oracle.Commit();
		if (product_live) {
			auto retired = observe_drain("released");
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
			while (retired && std::chrono::steady_clock::now() < deadline) {
				std::this_thread::sleep_for(std::chrono::seconds(1));
				retired = observe_drain("wait");
			}
			REQUIRE(retired == 0);
			for (const auto &file : protected_files) {
				REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, file.relative_locator)));
			}
			compare(writer, current_oracle, "live_drained", "wide.main.t", deleted);
			observe_drain("verified");
		}
		Execute(writer, "DETACH wide");
		domain.reset();
		Execute(writer, attach);
		writer.BeginTransaction();
		domain = Catalog::GetCatalog(*writer.context, Identifier("wide")).Cast<RocksCatalog>().Domain();
		writer.Commit();
		compare(writer, current_oracle, "live_reopened", "wide.main.t", deleted);
		return;
	}
	test_support::FlushBase(*domain, table);
	REQUIRE(domain->CaptureSnapshot()->GetPendingBaseBytes() == 0);
	{
		auto view = domain->CaptureSnapshot();
		auto cursor = view->OpenBaseFileScan();
		idx_t references = 0;
		while (auto file = cursor->Next()) {
			REQUIRE(file->references > 0);
			REQUIRE(file->level == BaseFileLevel::L0);
			auto physical =
			    fs.OpenFile(fs.JoinPath(root, file->reference.relative_locator), FileFlags::FILE_FLAGS_READ);
			REQUIRE(physical->GetFileSize() == int64_t(file->reference.file_size));
			references += file->references;
			append(*geometry, "file," + std::to_string(file->reference.object_id) + ",0," +
			                      std::to_string(file->reference.file_size) + "," + std::to_string(file->references) +
			                      "," + std::to_string(uint32_t(file->level)) + "\n");
		}
		REQUIRE(references == group_count);
	}
	Execute(writer, "CHECKPOINT");
	for (const auto &target : {string("wide.main.t"), string("oracle")}) {
		auto sentinel = RunQuery(writer, "SELECT id,v0,v15,d,b FROM " + target + " WHERE id IN (0,1) ORDER BY id");
		REQUIRE(sentinel->RowCount() == 2);
		for (idx_t column = 1; column < 5; ++column) {
			REQUIRE(sentinel->Collection().GetValue(column, 0).IsNull());
		}
		REQUIRE(sentinel->Collection().GetValue(1, 1) ==
		        Value(string("1eb4e325f810f76feaf2b3dcd1af5e197662862edb96941ae8b36f757f86705c")
		                  .substr(0, variable ? 11 : 64)));
		REQUIRE(sentinel->Collection().GetValue(2, 1) ==
		        Value(string("718e458c72153d8f94b3a3012a7b0bb486c7b3775dae1cf41e47a0c5c1171d96")
		                  .substr(0, variable ? 12 : 64)));
		REQUIRE(sentinel->Collection().GetValue(3, 1) == Value::DOUBLE(0.25));
		REQUIRE(sentinel->Collection().GetValue(4, 1) == Value::BOOLEAN(false));
	}
	if (variable) {
		string shape_sql = "SELECT count(*)";
		for (idx_t column = 0; column < text_columns; ++column) {
			const auto name = "v" + std::to_string(column);
			const auto bytes = "octet_length(encode(" + name + "))";
			shape_sql += ",count(*) FILTER (WHERE " + name + " IS NULL),count(*) FILTER (WHERE " + name +
			             "=''),count(*) FILTER (WHERE starts_with(" + name + ",'中🙂')),max(" + bytes +
			             "),min(CASE WHEN " + name + "<>'' THEN " + bytes + " END),sum(" + bytes + ")";
		}
		auto expected = RunQuery(writer, shape_sql + " FROM oracle");
		auto actual = RunQuery(writer, shape_sql + " FROM wide.main.t");
		EqualStorageColumns(actual->Collection(), expected->Collection());
		REQUIRE(actual->Collection().GetValue(0, 0).GetValue<int64_t>() == int64_t(rows));
		auto shape =
		    open(".wide_shape.csv", "column,rows,nulls,empty,unicode,max_bytes,min_nonempty_bytes,value_bytes\n");
		for (idx_t column = 0; column < text_columns; ++column) {
			string text = std::to_string(column) + "," + std::to_string(rows);
			for (idx_t metric = 0; metric < 6; ++metric) {
				text += "," + actual->Collection().GetValue(1 + column * 6 + metric, 0).ToString();
			}
			append(*shape, text + "\n");
		}
		for (const auto &target : {string("wide.main.t"), string("oracle")}) {
			auto sentinel = RunQuery(writer, "SELECT v0 FROM " + target + " WHERE id IN (5,7,11) ORDER BY id");
			REQUIRE(sentinel->RowCount() == 3);
			REQUIRE(sentinel->Collection().GetValue(0, 0).GetValue<string>().size() == 65536);
			REQUIRE(sentinel->Collection().GetValue(0, 1).GetValue<string>().find("中🙂") == 0);
			REQUIRE(sentinel->Collection().GetValue(0, 2) == Value(""));
		}
	}
	auto windows =
	    open(".validation_windows.csv", "phase,rows,windows,peak_window_rows,window_limit,preloaded_compute\n");
	oracle.BeginTransaction();
	old_reader.BeginTransaction();
	auto check_sql = [&](Connection &connection, const string &label) {
		CompareStorageWindows(manager, fs, *windows, oracle, projection, types, rows, label, [&](auto &consume) {
			QueryResultStream<> stream(connection.Submit("SELECT " + projection + " FROM wide.main.t ORDER BY id"));
			while (auto chunk = stream.Fetch()) {
				consume(*chunk);
			}
			REQUIRE_FALSE(stream.HasError());
		});
	};
	check_sql(old_reader, "old_before");
	check_sql(writer, "current");
	{
		auto view = domain->CaptureSnapshot();
		auto scan = view->OpenColumnScan(table, 1);
		CompareStorageWindows(manager, fs, *windows, oracle, projection, types, rows, "supply", [&](auto &consume) {
			while (auto batch = scan->Next()) {
				consume(batch->data);
			}
		});
	}
	auto proof = open(".pipeline.csv", "phase,path,query,sample,duration_us,rows,columns\n");
	auto record = [&](const string &path, const string &query, idx_t sample, int64_t duration, idx_t count,
	                  idx_t width) {
		append(*proof, "clean," + path + "," + query + "," + std::to_string(sample) + "," + std::to_string(duration) +
		                   "," + std::to_string(count) + "," + std::to_string(width) + "\n");
	};
	for (idx_t sample = 0; sample < 5; ++sample) {
		const auto start = std::chrono::steady_clock::now();
		idx_t count = 0;
		{
			auto view = domain->CaptureSnapshot();
			auto scan = view->OpenColumnScan(table, 1);
			while (auto batch = scan->Next()) {
				REQUIRE(batch->data.ColumnCount() == columns);
				count += batch->data.size();
			}
		}
		const auto elapsed =
		    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
		REQUIRE(count == rows);
		if (sample) {
			record("rocks_api", "all", sample - 1, elapsed, count, columns);
		}
	}
	string full = "SELECT sum(id),sum(d),sum(CASE WHEN b THEN 1 WHEN NOT b THEN 2 ELSE 3 END)";
	for (idx_t column = 0; column < text_columns; ++column) {
		full += ",sum(length(v" + std::to_string(column) + "))";
	}
	vector<string> queries {"SELECT sum(id*2+id%7),sum(id%17) FROM SOURCE",
	                        "SELECT sum(length(v7)),sum(ascii(v7)) FROM SOURCE",
	                        full + " FROM SOURCE",
	                        "SELECT count(*),sum(id),sum(length(v11)) FROM SOURCE WHERE v7>='8' AND v7<'9'",
	                        "SELECT b,count(*),sum(d),min(v15) FROM SOURCE GROUP BY b ORDER BY b NULLS FIRST",
	                        "SELECT count(DISTINCT v0),sum(id) FILTER (WHERE v15 IS NOT NULL) FROM SOURCE"};
	auto work = open(".wide_work.csv", "query,path,node,metric,value\n");
	auto plans = open(".wide_plans.txt", "");
	for (idx_t query = 0; query < queries.size(); ++query) {
		auto sql = [&](idx_t path) {
			auto text = queries[query];
			text.replace(text.find("SOURCE"), 6, path ? "oracle" : "wide.main.t");
			return text;
		};
		Execute(writer, "SET enable_profiling='no_output'");
		for (idx_t path = 0; path < 2; ++path) {
			auto result = RunQuery(writer, sql(path));
			idx_t node = 0;
			for (const auto &entry : QueryProfiler::Get(*writer.context).GetTreeMap()) {
				const auto &metrics = entry.second.get().GetOperatorMetrics();
				const auto prefix = std::to_string(query) + "," + (path ? "native_sql" : "rocks_sql") + "," +
				                    std::to_string(node++) + ",";
				append(*work, prefix + "operator_ns," + std::to_string(int64_t(metrics.time * 1000000000)) + "\n");
				append(*work, prefix + "output_rows," + std::to_string(metrics.elements_returned) + "\n");
				for (const auto &info : metrics.GetExtraInfo()) {
					if ((info.first.rfind("rocks_scan.", 0) == 0 || info.first.rfind("table_scan.profile.", 0) == 0) &&
					    !info.second.empty() && info.second.find_first_not_of("0123456789") == string::npos) {
						append(*work, prefix + info.first + "," + info.second + "\n");
					}
				}
			}
			auto explain = RunQuery(writer, "EXPLAIN " + sql(path));
			string text = "query=" + std::to_string(query) + ",path=" + std::to_string(path) + "\n";
			for (idx_t row = 0; row < explain->RowCount(); ++row) {
				text += explain->Collection().GetValue(1, row).ToString() + "\n";
			}
			append(*plans, std::move(text));
		}
		Execute(writer, "PRAGMA disable_profiling");
		auto expected = RunQuery(writer, sql(1));
		for (idx_t path = 0; path < 2; ++path) {
			EqualStorageColumns(RunQuery(writer, sql(path))->Collection(), expected->Collection());
		}
		std::array<idx_t, 2> samples {0, 0};
		for (idx_t path : {idx_t(0), idx_t(1), idx_t(1), idx_t(0), idx_t(1), idx_t(0), idx_t(0), idx_t(1)}) {
			Parser parser(*writer.context);
			parser.ParseQuery(sql(path));
			const auto start = std::chrono::steady_clock::now();
			auto result = writer.Query(std::move(parser.statements[0]));
			result->Complete();
			const auto duration =
			    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
			REQUIRE_FALSE(result->HasError());
			EqualStorageColumns(result->Collection(), expected->Collection());
			record(path ? "native_sql" : "rocks_sql", std::to_string(query), samples[path]++, duration,
			       result->RowCount(), result->ColumnCount());
		}
	}
	if (FileSystem::GetEnvVariable("DUCKDB_ROCKS_WIDE_IO") == "1") {
		REQUIRE(native);
		auto limiter = native->rate_limiter();
		const auto original = limiter->GetBytesPerSecond();
		REQUIRE(original == int64_t(128) << 20);
		auto io =
		    open(".wide_io.csv", "query,round,rate,settle_bytes,wall_us,thread_ns,kernel_ns,user_ns,bytes,requests\n");
		Execute(writer, "PRAGMA disable_profiling");
		for (idx_t query : {2, 3}) {
			auto sql = queries[query];
			sql.replace(sql.find("SOURCE"), 6, "oracle");
			auto expected = RunQuery(writer, sql);
			sql = queries[query];
			sql.replace(sql.find("SOURCE"), 6, "wide.main.t");
			string lines;
			try {
				for (idx_t round = 0; round < 4; ++round) {
					const auto rate = round == 1 || round == 2 ? int64_t(8) << 30 : original;
					const auto settle = SettleReadRate(*limiter, rate);
					EqualStorageColumns(RunQuery(writer, sql)->Collection(), expected->Collection());
					Parser parser(*writer.context);
					parser.ParseQuery(sql);
					const auto bytes = limiter->GetTotalBytesThrough(rocksdb::Env::IO_USER);
					const auto requests = limiter->GetTotalRequests(rocksdb::Env::IO_USER);
					const auto cpu = ProcessCPUTimeNs();
					const auto thread = ThreadCPUTimeNs();
					const auto start = std::chrono::steady_clock::now();
					auto result = writer.Query(std::move(parser.statements[0]));
					result->Complete();
					const auto elapsed = std::chrono::steady_clock::now() - start;
					const auto thread_ns = ThreadCPUTimeNs() - thread;
					const auto after = ProcessCPUTimeNs();
					const auto granted = limiter->GetTotalBytesThrough(rocksdb::Env::IO_USER) - bytes;
					const auto calls = limiter->GetTotalRequests(rocksdb::Env::IO_USER) - requests;
					REQUIRE_FALSE(result->HasError());
					EqualStorageColumns(result->Collection(), expected->Collection());
					REQUIRE(granted > 0);
					REQUIRE(calls > 0);
					const auto us = std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
					lines += std::to_string(query) + "," + std::to_string(round) + "," + std::to_string(rate) + "," +
					         std::to_string(settle) + "," + std::to_string(us) + "," + std::to_string(thread_ns) + "," +
					         std::to_string(after.first - cpu.first) + "," + std::to_string(after.second - cpu.second) +
					         "," + std::to_string(granted) + "," + std::to_string(calls) + "\n";
				}
			} catch (...) {
				limiter->SetBytesPerSecond(original);
				throw;
			}
			REQUIRE(limiter->GetBytesPerSecond() == original);
			append(*io, std::move(lines));
		}
	}
	check_sql(old_reader, "old_after");
	old_reader.Commit();
	Execute(writer, "DETACH wide");
	domain.reset();
	Execute(writer, attach);
	writer.BeginTransaction();
	domain = Catalog::GetCatalog(*writer.context, Identifier("wide")).Cast<RocksCatalog>().Domain();
	writer.Commit();
	check_sql(writer, "reopened");
	oracle.Commit();
	if (mutations) {
		Connection current_oracle(host);
		auto changes = open(".wide_mutations.csv", "operation,status,affected_rows,duration_us\n");
		auto query_checks = open(".wide_mutation_queries.csv", "phase,query,rows,columns\n");
		auto layouts = open(".wide_mutation_layout.csv",
		                    "phase,groups,delta_chunks,delta_bytes,visible_rows,pending_bytes,headroom_bytes\n");
		const auto original_groups = domain->CaptureSnapshot()->RowGroups(table, 1);
		auto rewrite_groups = original_groups;
		old_reader.BeginTransaction();
		oracle.BeginTransaction();
		check_sql(old_reader, "mut_old_before");
		auto change = [&](const string &operation, const string &prefix, const string &suffix, idx_t expected_rows) {
			const auto start = std::chrono::steady_clock::now();
			auto actual = writer.Query(prefix + "wide.main.t" + suffix);
			actual->Complete();
			const auto duration =
			    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
			if (actual->HasError()) {
				INFO(actual->GetError());
				REQUIRE(operation == "dense_update");
				REQUIRE(actual->GetError().find(
				            "Rocks native write capacity exceeded: native write expansion exceeds headroom") !=
				        string::npos);
				append(*changes, operation + ",REJECTED,0," + std::to_string(duration) + "\n");
				return;
			}
			REQUIRE(actual->RowCount() == 1);
			REQUIRE(actual->Collection().GetValue(0, 0).GetValue<int64_t>() == int64_t(expected_rows));
			EqualStorageColumns(actual->Collection(), RunQuery(writer, prefix + "oracle" + suffix)->Collection());
			append(*changes,
			       operation + ",ACK," + std::to_string(expected_rows) + "," + std::to_string(duration) + "\n");
		};
		string assignments;
		for (idx_t column = 0; column < text_columns; ++column) {
			if (column) {
				assignments += ",";
			}
			const auto offset = "(id+" + std::to_string(column) + ")";
			const auto seed = "sha256('wide-update:" + std::to_string(column) + ":'||id::VARCHAR)";
			const auto length = column == 0 ? string("CASE WHEN id%8=1 THEN 65536 ELSE 127 END")
			                                : "list_extract([1,11,12,13,257,4096]," + offset + "%6+1)";
			assignments += "v" + std::to_string(column) + "=CASE WHEN " + offset + "%5=0 THEN NULL WHEN " + offset +
			               "%7=0 THEN '' ELSE chr(20013)||chr(128578)||rpad(" + seed + "," + length + "," + seed +
			               ") END";
		}
		assignments += ",d=CASE WHEN id%3=0 THEN NULL ELSE -id*0.5 END,b=CASE WHEN id%3=0 THEN NULL ELSE id%2=1 END";
		for (idx_t first = 0; first < rows; first += 8192) {
			const auto last = MinValue<idx_t>(rows, first + 8192);
			const auto count = (last + 256 - 17) / 257 - (first + 256 - 17) / 257;
			const auto suffix = " SET " + assignments + " WHERE id>=" + std::to_string(first) + " AND id<" +
			                    std::to_string(last) + " AND id%257=17";
			change("sparse_update", "UPDATE ", suffix, count);
		}
		for (idx_t first = 1024; first < 1536; first += 128) {
			change("dense_update", "UPDATE ",
			       " SET " + assignments + " WHERE id>=" + std::to_string(first) + " AND id<" +
			           std::to_string(first + 128),
			       128);
		}
		if (write_probe) {
			const string prepared_header =
			    "case,affected_rows,mutations,serialized_bytes,buffer_capacity,reserved_bytes,admissible,"
			    "previous_values_scattered,input_values_scattered\n";
			auto prepared_work = open(".wide_prepared.csv", prepared_header);
			unique_ptr<FileHandle> private_work;
			unique_ptr<FileHandle> delta_layout_work;
			unique_ptr<FileHandle> delta_put_work;
			PreparedCommitMetrics last_batch {};
			if (capacity_probe && !background_capacity) {
				delta_put_work = open(
				    ".wide_delta_puts.csv",
				    "case,delta_put_count,delta_put_bytes,serialized_bytes,retained_min,possible_history_put_bytes\n");
				delta_layout_work =
				    open(".wide_final_delta.csv", "case,group_id,column_ordinal,chunk_ordinal,encoded_bytes\n");
			}
			std::optional<bool> last_admissible;
			unique_ptr<FileHandle> cpu_work;
			unique_ptr<FileHandle> cpu_profile_work;
			if (write_cpu) {
				cpu_work =
				    open(".wide_prepare_cpu.csv", "case,sample,phase,duration_us,thread_cpu_ns,process_cpu_ns\n");
				cpu_profile_work = open(".wide_stage_work.csv", "case,node,operator_type,metric,value\n");
			}
			unique_ptr<FileHandle> compare_work, compare_compile;
			if (write_compare) {
				compare_work = open(".wide_stage_compare.csv",
				                    "case,path,sample,phase,duration_us,thread_cpu_ns,process_cpu_ns\n");
				compare_compile = open(".wide_stage_compile.csv", "case,path,duration_us\n");
			}
			auto probe = [&](const string &name, const string &updates, const string &predicate,
			                 int64_t expected_rows = 128, const string &prefix = "", int64_t prefix_rows = 0,
			                 optional_ptr<FileHandle> output = nullptr) {
				unique_ptr<QueryResult> expected_changes;
				const vector<string> paths {"rocks_sql", "native_sql", "rocks_prepared", "native_prepared"};
				for (idx_t path = 0; path < (write_compare ? paths.size() : 1); ++path) {
					const bool native_path = path % 2 == 1;
					const auto target = native_path ? "oracle" : "wide.main.t";
					const auto sql = "UPDATE " + string(target) + " SET " + updates + " WHERE " + predicate;
					unique_ptr<PreparedStatement> prepared_sql;
					if (path >= 2) {
						const auto begin = std::chrono::steady_clock::now();
						prepared_sql = writer.Prepare(sql);
						const auto duration = std::chrono::duration_cast<std::chrono::microseconds>(
						                          std::chrono::steady_clock::now() - begin)
						                          .count();
						INFO((prepared_sql->HasError() ? prepared_sql->GetError() : string()));
						REQUIRE_FALSE(prepared_sql->HasError());
						append(*compare_compile, name + "," + paths[path] + "," + std::to_string(duration) + "\n");
					}
					for (idx_t round = 0; round < (write_cpu ? 10 : 1); ++round) {
						string cpu_rows;
						string compare_rows;
						string profile_rows;
						string profile_json;
						auto measure = [&](const string &phase, auto &&action) {
							if (!write_cpu) {
								action();
								return;
							}
							const auto thread_before = ThreadCPUTimeNs();
							const auto cpu_before = ProcessCPUTimeNs();
							const auto begin = std::chrono::steady_clock::now();
							action();
							const auto duration = std::chrono::duration_cast<std::chrono::microseconds>(
							                          std::chrono::steady_clock::now() - begin)
							                          .count();
							const auto cpu_after = ProcessCPUTimeNs();
							const auto thread_after = ThreadCPUTimeNs();
							if (round >= 2) {
								const auto row = std::to_string(round - 2) + "," + phase + "," +
								                 std::to_string(duration) + "," +
								                 std::to_string(thread_after - thread_before) + "," +
								                 std::to_string(cpu_after.first - cpu_before.first + cpu_after.second -
								                                cpu_before.second) +
								                 "\n";
								if (path == 0) {
									cpu_rows += name + "," + row;
								}
								if (write_compare) {
									compare_rows += name + "," + paths[path] + "," + row;
								}
							}
						};
						if (write_cpu && round == 0) {
							Execute(writer, "SET enable_profiling='no_output'");
						}
						writer.BeginTransaction();
						if (!prefix.empty()) {
							auto first = RunQuery(writer, prefix);
							REQUIRE(first->Collection().GetValue(0, 0) == Value::BIGINT(prefix_rows));
						}
						unique_ptr<QueryResult> result;
						if (write_cpu) {
							REQUIRE(QueryProfiler::Get(*writer.context).IsEnabled() == (round == 0));
						}
						measure("stage", [&]() {
							result = prepared_sql ? prepared_sql->Execute() : writer.Query(sql);
							result->Complete();
						});
						INFO((result->HasError() ? result->GetError() : string()));
						REQUIRE_FALSE(result->HasError());
						REQUIRE(result->Collection().GetValue(0, 0) == Value::BIGINT(expected_rows));
						if (write_cpu && round == 0) {
							profile_rows = CaptureStorageOperatorProfile(writer, name + ",", sql, true);
							profile_json = QueryProfiler::Get(*writer.context).RenderProfile("json");
						}
						if (write_compare && round == 0) {
							auto changed = RunQuery(writer, "SELECT " + projection + " FROM " + target + " WHERE " +
							                                    predicate + " ORDER BY id");
							if (!expected_changes) {
								expected_changes = std::move(changed);
							} else {
								EqualStorageColumns(changed->Collection(), expected_changes->Collection());
							}
						}
						unique_ptr<PreparedCommit> prepared;
						if (!native_path) {
							auto &catalog =
							    Catalog::GetCatalog(*writer.context, Identifier("wide")).Cast<RocksCatalog>();
							auto &storage = catalog.TransactionFor(*writer.context).Storage();
							const auto work = storage.WriteMetrics();
							if (delta_layout_work) {
								StatsOptions limits;
								limits.collect_delta_layout = true;
								StorageSnapshot view(storage);
								const auto stats = view.GetStats(table, 1, limits);
								REQUIRE_FALSE(stats.has_more);
								REQUIRE(stats.delta_layout);
								for (const auto &chunk : stats.delta_layout->chunks) {
									append(*delta_layout_work, name + "," + std::to_string(chunk.group_id) + "," +
									                               std::to_string(chunk.column_ordinal) + "," +
									                               std::to_string(chunk.chunk_ordinal) + "," +
									                               std::to_string(chunk.encoded_bytes) + "\n");
								}
							}
							measure("prepare", [&]() { prepared = storage.PrepareCommit(); });
							const auto metrics = prepared->Metrics();
							const auto estimate =
							    native->EstimateWrite(metrics.serialized_bytes, metrics.mutation_count);
							if (round == 0 && path == 0) {
								last_admissible = estimate.ok();
								if (delta_put_work) {
									last_batch = metrics;
									REQUIRE(metrics.possible_history_put_bytes <= metrics.delta_put_bytes);
									append(*delta_put_work,
									       name + "," + std::to_string(metrics.delta_put_count) + "," +
									           std::to_string(metrics.delta_put_bytes) + "," +
									           std::to_string(metrics.serialized_bytes) + "," +
									           std::to_string(metrics.retained_committed_delta_cells_min) + "," +
									           std::to_string(metrics.possible_history_put_bytes) + "\n");
								}
								auto &file = output ? *output : *prepared_work;
								append(file, name + "," + result->Collection().GetValue(0, 0).ToString() + "," +
								                 std::to_string(metrics.mutation_count) + "," +
								                 std::to_string(metrics.serialized_bytes) + "," +
								                 std::to_string(metrics.native_buffer_capacity) + "," +
								                 std::to_string(metrics.reserved_bytes) + "," +
								                 (estimate.ok() ? "1" : "0") + "," +
								                 std::to_string(work.delta_previous_values_scattered) + "," +
								                 std::to_string(work.delta_input_values_scattered) + "\n");
							}
						}
						measure("rollback", [&]() {
							prepared.reset();
							writer.Rollback();
						});
						if (write_cpu) {
							if (round == 0) {
								Execute(writer, "PRAGMA disable_profiling");
								if (path == 0) {
									append(*cpu_profile_work, profile_rows);
								}
								open(".wide_stage_" + name + (path ? "_" + paths[path] : "") + ".json", profile_json);
							}
							if (path == 0) {
								append(*cpu_work, cpu_rows);
							}
							if (write_compare) {
								append(*compare_work, compare_rows);
							}
						}
					}
				}
			};
			if (stage_trace) {
				Execute(writer,
				        "SET enable_logging=true; SET logging_level='debug'; SET disabled_log_types='QueryLog'; "
				        "SET logging_mode='disable_selected'");
			}
			probe("changed_128", assignments, "id>=1408 AND id<1536");
			probe("changed_1", assignments, "id=1408", 1);
			probe("column_128", assignments.substr(0, assignments.find(",v1=")), "id>=1408 AND id<1536");
			probe("identical_128", assignments, "id>=1024 AND id<1152");
			if (delta_put_work) {
				REQUIRE(last_batch.delta_put_count == 0);
				REQUIRE(last_batch.delta_put_bytes == 0);
				REQUIRE(last_batch.retained_committed_delta_cells_min == 0);
			}
			if (stage_trace) {
				Logger::Flush(*host.instance);
				Execute(writer, "SET enable_logging=false");
				Execute(
				    writer,
				    "COPY (SELECT timestamp,message FROM duckdb_logs() WHERE starts_with(message,'Rocks mutation ') "
				    "OR starts_with(message,'Rocks Delta merge ') ORDER BY timestamp) TO " +
				        SQLString::ToString(proof_path + ".wide_mutation_profile.csv") + " (FORMAT CSV, HEADER)");
			}
			if (capacity_probe) {
				prepared_work = open(".wide_capacity_prepared.csv", prepared_header);
				probe("before_fold", assignments, "id>=1408 AND id<1536");
				REQUIRE(last_admissible == false);
				const auto sql = "UPDATE wide.main.t SET " + assignments + " WHERE id>=1408 AND id<1536";
				if (!background_capacity) {
					private_work = open(".wide_private_prepared.csv", prepared_header);
					const auto changed = last_batch;
					REQUIRE(changed.delta_put_count == columns - 1);
					REQUIRE(changed.retained_committed_delta_cells_min > 0);
					REQUIRE(changed.possible_history_put_bytes == changed.delta_put_bytes);
					probe("repeat_private", assignments, "id>=1408 AND id<1536", 128, sql, 128, private_work.get());
					REQUIRE(last_batch.delta_put_count == changed.delta_put_count);
					REQUIRE(last_batch.retained_committed_delta_cells_min ==
					        changed.retained_committed_delta_cells_min);
					REQUIRE(last_batch.delta_put_bytes == changed.delta_put_bytes);
					probe("restore_committed", "d=CASE WHEN id%3=0 THEN NULL ELSE -id*0.5 END", "id>=1024 AND id<1152",
					      128, "UPDATE wide.main.t SET d=42 WHERE id>=1024 AND id<1152", 128, private_work.get());
					REQUIRE(last_batch.delta_put_count == 1);
					REQUIRE(last_batch.retained_committed_delta_cells_min > 0);
					probe("repeat_overlap", "d=43", "id>=1024 AND id<1280", 256,
					      "UPDATE wide.main.t SET d=42 WHERE id>=1024 AND id<1280", 256, private_work.get());
					REQUIRE(last_batch.retained_committed_delta_cells_min == 0);
					REQUIRE(last_batch.possible_history_put_bytes > 0);
					probe("committed_plus_64_then_64", assignments, "id>=1472 AND id<1536", 64,
					      "UPDATE wide.main.t SET " + assignments + " WHERE id>=1408 AND id<1472", 64,
					      private_work.get());
					REQUIRE(last_admissible == false);
					REQUIRE(last_batch.delta_put_bytes == changed.delta_put_bytes);
					REQUIRE(last_batch.retained_committed_delta_cells_min ==
					        changed.retained_committed_delta_cells_min);
					const string covered = "id%257=17 OR (id>=1024 AND id<1408)";
					auto count = RunQuery(writer, "SELECT count(*) FROM wide.main.t WHERE " + covered);
					probe("overwrite_history", "d=42", covered, count->Collection().GetValue(0, 0).GetValue<int64_t>(),
					      "", 0, private_work.get());
					REQUIRE(last_batch.delta_put_count > 0);
					REQUIRE(last_batch.retained_committed_delta_cells_min == 0);
					// Multiple input batches may cover all old cells without any one batch proving it.
				}
				auto rejected = writer.Query(sql);
				rejected->Complete();
				REQUIRE(rejected->HasError());
				REQUIRE(rejected->GetError().find("native write expansion exceeds headroom") != string::npos);
				auto progress =
				    open(".wide_capacity_progress.csv", "phase,status,rows,column_folds,row_rewrites,input_bytes\n");
				append(*progress, "before_fold,REJECTED,0,0,0,0\n");
				const auto before = domain->CaptureSnapshot();
				const auto key = EncodePrimaryKey(int64_t(1408));
				const auto old_target = before->Lookup(table, 1, key);
				REQUIRE(old_target);
				CompactionStats folded;
				if (background_capacity) {
					auto observation =
					    open(".wide_background_progress.csv",
					         "elapsed_us,revision_before,revision_after,rows,delta_chunks,pk_location_preserved\n");
					const auto revision = before->TabletHead(table, 1).publication_revision;
					const auto started = std::chrono::steady_clock::now();
					auto runtime = std::make_shared<BaseMaintenance>(*host.instance, native);
					auto registration = runtime->Register(domain);
					const auto deadline = started + std::chrono::seconds(8);
					bool drained = false;
					while (std::chrono::steady_clock::now() < deadline) {
						{
							const auto view = domain->CaptureSnapshot();
							StatsOptions limits;
							limits.collect_delta_layout = true;
							const auto stats = view->GetStats(table, 1, limits);
							REQUIRE_FALSE(stats.has_more);
							REQUIRE(stats.delta_layout);
							if (stats.delta_layout->chunks.empty()) {
								const auto target = view->Lookup(table, 1, key);
								REQUIRE(target);
								REQUIRE(stats.row_count == rows);
								const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
								                         std::chrono::steady_clock::now() - started)
								                         .count();
								append(*observation,
								       std::to_string(elapsed) + "," + std::to_string(revision) + "," +
								           std::to_string(view->TabletHead(table, 1).publication_revision) + "," +
								           std::to_string(stats.row_count) + ",0," +
								           (*target == *old_target ? "1" : "0") + "\n");
								drained = true;
								break;
							}
						}
						std::this_thread::sleep_for(std::chrono::milliseconds(50));
					}
					registration.reset();
					runtime.reset();
					REQUIRE(drained);
					REQUIRE_FALSE(domain->NeedsRecovery());
				} else {
					auto maintenance = domain->BeginMaintenance(table, 1, {});
					maintenance->BeginStatement();
					folded = maintenance->StageNextCompaction(table, 1);
					maintenance->FinishStatement();
					REQUIRE(folded.groups_compacted == 1);
					REQUIRE(folded.column_folds + folded.row_rewrites == 1);
					REQUIRE(folded.output_rows == rows);
					REQUIRE(test_support::Commit(*maintenance).state == CommitState::COMMITTED);
				}
				const auto after = domain->CaptureSnapshot();
				rewrite_groups = after->RowGroups(table, 1);
				const auto new_target = after->Lookup(table, 1, key);
				REQUIRE(new_target);
				REQUIRE(new_target->identity == old_target->identity);
				if (folded.column_folds || background_capacity) {
					REQUIRE(*new_target == *old_target);
				} else {
					REQUIRE(new_target->location.row_group_id != old_target->location.row_group_id);
				}
				StatsOptions limits;
				limits.collect_delta_layout = true;
				const auto stats = after->GetStats(table, 1, limits);
				REQUIRE(stats.delta_layout);
				REQUIRE(stats.delta_layout->chunks.empty());
				append(*progress, string(background_capacity ? "automatic_background,PUBLISHED," : "automatic,ACK,") +
				                      std::to_string(background_capacity ? rows : folded.output_rows) + "," +
				                      std::to_string(folded.column_folds) + "," + std::to_string(folded.row_rewrites) +
				                      "," + std::to_string(folded.input_bytes) + "\n");
				probe("after_fold", assignments, "id>=1408 AND id<1536");
				REQUIRE(last_admissible == true);
				if (!background_capacity) {
					probe("folded_64_then_64", assignments, "id>=1472 AND id<1536", 64,
					      "UPDATE wide.main.t SET " + assignments + " WHERE id>=1408 AND id<1472", 64,
					      private_work.get());
					REQUIRE(last_admissible == true);
					REQUIRE(last_batch.retained_committed_delta_cells_min == 0);
					// Neither transaction can shed its private updates through background compaction.
					probe("single_512", assignments, "id>=1024 AND id<1536", 512, "", 0, private_work.get());
					REQUIRE(last_admissible == false);
					REQUIRE(last_batch.retained_committed_delta_cells_min == 0);
					probe("private_384_then_128", assignments, "id>=1408 AND id<1536", 128,
					      "UPDATE wide.main.t SET " + assignments + " WHERE id>=1024 AND id<1408", 384,
					      private_work.get());
					REQUIRE(last_admissible == false);
					REQUIRE(last_batch.retained_committed_delta_cells_min == 0);
					REQUIRE(last_batch.possible_history_put_bytes == 0);
				}
				auto accepted = RunQuery(writer, sql);
				REQUIRE(accepted->Collection().GetValue(0, 0) == Value::BIGINT(128));
				auto oracle_sql = sql;
				oracle_sql.replace(oracle_sql.find("wide.main.t"), 11, "oracle");
				EqualStorageColumns(accepted->Collection(), RunQuery(writer, oracle_sql)->Collection());
				append(*progress, "after_fold,ACK,128,0,0,0\n");
				if (!background_capacity) {
					probe("overwrite_single_range", "d=42", "id>=1408 AND id<1536", 128, "", 0, private_work.get());
					REQUIRE(last_batch.delta_put_count == 1);
					REQUIRE(last_batch.possible_history_put_bytes == 0);
					probe("mixed_oversized", "v1=repeat('x',7600),v2=repeat('y',7600)", "id>=4096 AND id<4510", 414,
					      "UPDATE wide.main.t SET d=42 WHERE id=1408", 1, private_work.get());
					REQUIRE(last_admissible == false);
					REQUIRE(last_batch.retained_committed_delta_cells_min == 127);
					REQUIRE(last_batch.possible_history_put_bytes > 0);
					// Even removing all candidate records and all per-record charges cannot admit the remainder.
					REQUIRE_FALSE(
					    native->EstimateWrite(last_batch.serialized_bytes - last_batch.possible_history_put_bytes, 0)
					        .ok());
				}
			}
			const vector<string> statements {
			    "UPDATE wide.main.t SET " + assignments + " WHERE id>=1024 AND id<1152",
			    "UPDATE wide.main.t SET v0=left(v0,length(v0)-1)||CASE WHEN right(v0,1)='~' THEN '#' ELSE '~' END "
			    "WHERE id=1401",
			    "SELECT id,length(v0),d,b FROM wide.main.t WHERE id=17",
			    "SELECT count(*),sum(id),sum(length(v15)) FROM wide.main.t WHERE v7>='8' AND v7<'9'"};
			vector<unique_ptr<QueryResult>> controls;
			for (idx_t query = 2; query < statements.size(); ++query) {
				auto sql = statements[query];
				sql.replace(sql.find("wide.main.t"), 11, "oracle");
				controls.push_back(RunQuery(writer, sql));
			}
			auto timings = open(".wide_delta_timing.csv", "query,sample,duration_us,rows,columns\n");
			if (commit_probe) {
				auto queries = open(".wide_commit_queries.csv", "sample,duration_us\n");
				auto batch = open(".wide_commit_batch.csv", "queries,duration_us,thread_cpu_ns,process_cpu_ns\n");
				Execute(writer,
				        "SET enable_logging=true; SET logging_level='debug'; SET disabled_log_types='QueryLog'; "
				        "SET logging_mode='disable_selected'");
				string samples;
				const auto cpu = ProcessCPUTimeNs();
				const auto thread_cpu = ThreadCPUTimeNs();
				const auto start = std::chrono::steady_clock::now();
				for (idx_t sample = 0; sample < 32; ++sample) {
					const auto before = std::chrono::steady_clock::now();
					auto result = RunQuery(writer, statements[0]);
					const auto duration =
					    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - before)
					        .count();
					REQUIRE(result->Collection().GetValue(0, 0) == Value::BIGINT(128));
					samples += std::to_string(sample) + "," + std::to_string(duration) + "\n";
				}
				const auto duration =
				    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start)
				        .count();
				const auto thread_after = ThreadCPUTimeNs();
				const auto cpu_after = ProcessCPUTimeNs();
				append(*queries, std::move(samples));
				append(*batch, "32," + std::to_string(duration) + "," + std::to_string(thread_after - thread_cpu) +
				                   "," + std::to_string(cpu_after.first + cpu_after.second - cpu.first - cpu.second) +
				                   "\n");
				Logger::Flush(*host.instance);
				Execute(writer, "SET enable_logging=false");
				Execute(writer,
				        "COPY (SELECT timestamp,message FROM duckdb_logs() WHERE starts_with(message,'Rocks SQL "
				        "commit ') ORDER BY timestamp) TO " +
				            SQLString::ToString(proof_path + ".wide_commit_profile.csv") + " (FORMAT CSV, HEADER)");
				Execute(writer,
				        "COPY (SELECT timestamp,message FROM duckdb_logs() WHERE starts_with(message,'Rocks Delta "
				        "merge ') ORDER BY timestamp) TO " +
				            SQLString::ToString(proof_path + ".wide_delta_merge_profile.csv") +
				            " (FORMAT CSV, HEADER)");
				Execute(writer,
				        "COPY (SELECT timestamp,message FROM duckdb_logs() WHERE starts_with(message,'Rocks SQL "
				        "native_commit ') ORDER BY timestamp) TO " +
				            SQLString::ToString(proof_path + ".wide_commit_native.csv") + " (FORMAT CSV, HEADER)");
			}
			string timing_rows;
			unique_ptr<FileHandle> mixed_cpu;
			string mixed_rows;
			if (planning_probe) {
				mixed_cpu =
				    open(".wide_mixed_cpu.csv", "query,sample,duration_us,thread_cpu_ns,process_cpu_ns,limited_bytes,"
				                                "limited_requests,cache_before_bytes,cache_after_bytes\n");
			}
			for (idx_t round = 0; round < 6; ++round) {
				for (idx_t query = 0; query < statements.size(); ++query) {
					const auto native_before = planning_probe ? native->stats() : migration::NativeResourceStats {};
					const auto thread_before = planning_probe ? ThreadCPUTimeNs() : 0;
					const auto cpu_before = planning_probe ? ProcessCPUTimeNs() : std::pair<uint64_t, uint64_t> {};
					const auto start = std::chrono::steady_clock::now();
					auto result = writer.Query(statements[query]);
					result->Complete();
					const auto duration =
					    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start)
					        .count();
					if (planning_probe) {
						const auto cpu_after = ProcessCPUTimeNs();
						const auto thread_after = ThreadCPUTimeNs();
						const auto native_after = native->stats();
						if (round >= 2) {
							mixed_rows +=
							    std::to_string(query) + "," + std::to_string(round - 2) + "," +
							    std::to_string(duration) + "," + std::to_string(thread_after - thread_before) + "," +
							    std::to_string(cpu_after.first - cpu_before.first + cpu_after.second -
							                   cpu_before.second) +
							    "," +
							    std::to_string(native_after.rate_limited_bytes - native_before.rate_limited_bytes) +
							    "," +
							    std::to_string(native_after.rate_limited_requests -
							                   native_before.rate_limited_requests) +
							    "," + std::to_string(native_before.cache_usage_bytes) + "," +
							    std::to_string(native_after.cache_usage_bytes) + "\n";
						}
					}
					INFO((result->HasError() ? result->GetError() : string()));
					REQUIRE_FALSE(result->HasError());
					if (query < 2) {
						REQUIRE(result->Collection().GetValue(0, 0) == Value::BIGINT(query ? 1 : 128));
						if (query == 1) {
							auto sql = statements[query];
							sql.replace(sql.find("wide.main.t"), 11, "oracle");
							Execute(writer, sql);
						}
					} else {
						EqualStorageColumns(result->Collection(), controls[query - 2]->Collection());
					}
					if (round >= 2) {
						timing_rows += std::to_string(query) + "," + std::to_string(round - 2) + "," +
						               std::to_string(duration) + "," + std::to_string(result->RowCount()) + "," +
						               std::to_string(result->ColumnCount()) + "\n";
					}
				}
			}
			append(*timings, std::move(timing_rows));
			if (capacity_probe) {
				auto actual = RunQuery(writer, "SELECT " + projection + " FROM wide.main.t WHERE id=1408");
				auto expected = RunQuery(writer, "SELECT " + projection + " FROM oracle WHERE id=1408");
				EqualStorageColumns(actual->Collection(), expected->Collection());
			}
			if (planning_probe) {
				append(*mixed_cpu, std::move(mixed_rows));
				auto planning = open(".wide_planning_cpu.csv",
				                     "query,sample,phase,duration_us,thread_cpu_ns,process_cpu_ns,limited_bytes,"
				                     "limited_requests,cache_before_bytes,cache_after_bytes\n");
				string planning_rows;
				auto measure = [&](const string &identity, auto &&action) {
					const auto native_before = native->stats();
					const auto thread_before = ThreadCPUTimeNs();
					const auto cpu_before = ProcessCPUTimeNs();
					const auto begin = std::chrono::steady_clock::now();
					action();
					const auto duration =
					    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - begin)
					        .count();
					const auto cpu_after = ProcessCPUTimeNs();
					const auto thread_after = ThreadCPUTimeNs();
					const auto native_after = native->stats();
					if (!identity.empty()) {
						planning_rows +=
						    identity + "," + std::to_string(duration) + "," +
						    std::to_string(thread_after - thread_before) + "," +
						    std::to_string(cpu_after.first - cpu_before.first + cpu_after.second - cpu_before.second) +
						    "," + std::to_string(native_after.rate_limited_bytes - native_before.rate_limited_bytes) +
						    "," +
						    std::to_string(native_after.rate_limited_requests - native_before.rate_limited_requests) +
						    "," + std::to_string(native_before.cache_usage_bytes) + "," +
						    std::to_string(native_after.cache_usage_bytes) + "\n";
					}
				};
				const vector<string> reads {statements[2], statements[3], "SELECT count(*) FROM wide.main.t",
				                            "SELECT id,length(v0),d,b FROM wide.main.t WHERE id=-1"};
				vector<unique_ptr<QueryResult>> expected;
				for (const auto &sql : reads) {
					auto oracle_sql = sql;
					oracle_sql.replace(oracle_sql.find("wide.main.t"), 11, "oracle");
					expected.push_back(RunQuery(writer, oracle_sql));
				}
				for (idx_t round = 0; round < 10; ++round) {
					for (idx_t query = 0; query < reads.size(); ++query) {
						const auto prefix =
						    std::to_string(query) + "," + std::to_string(round - MinValue<idx_t>(round, 2)) + ",";
						unique_ptr<PreparedStatement> prepared;
						measure(round >= 2 ? prefix + "prepare" : "", [&]() {
							prepared = writer.Prepare(reads[query]);
							REQUIRE_FALSE(prepared->HasError());
						});
						unique_ptr<QueryResult> result;
						measure(round >= 2 ? prefix + "execute" : "", [&]() {
							result = prepared->Execute();
							result->Complete();
							REQUIRE_FALSE(result->HasError());
						});
						EqualStorageColumns(result->Collection(), expected[query]->Collection());
					}
				}
				append(*planning, std::move(planning_rows));
				planning_rows.clear();
				auto stats_cpu =
				    open(".wide_stats_cpu.csv", "query,sample,phase,duration_us,thread_cpu_ns,process_cpu_ns,limited_"
				                                "bytes,limited_requests,cache_before_bytes,cache_after_bytes\n");
				const auto snapshot = domain->CaptureSnapshot();
				for (idx_t round = 0; round < 10; ++round) {
					for (idx_t mode = 0; mode < 7; ++mode) {
						StatsOptions limits;
						limits.max_input_bytes = 16ULL << 20;
						limits.collect_base_layout = mode == 1 || mode == 4 || mode == 6;
						limits.collect_delta_layout = mode == 2 || mode == 4 || mode == 6;
						limits.collect_visible_rows = mode == 3 || mode == 4 || mode == 6;
						limits.collect_synopsis = mode >= 5;
						const auto prefix =
						    std::to_string(mode) + "," + std::to_string(round - MinValue<idx_t>(round, 2)) + ",stats";
						measure(round >= 2 ? prefix : "", [&]() {
							const auto stats = snapshot->GetStats(table, 1, limits);
							REQUIRE_FALSE(stats.has_more);
							REQUIRE(stats.row_count == rows);
							if (limits.collect_visible_rows) {
								REQUIRE(stats.visible_row_count == rows);
							}
						});
					}
				}
				append(*stats_cpu, std::move(planning_rows));
			}
		}
		const auto deleted = (rows + 256 - 31) / 257;
		change("delete", "DELETE FROM ", " WHERE id%257=31", deleted);
		change("reinsert", "INSERT INTO ", " SELECT " + values + " FROM range(31,32) r(i)", 1);
		const auto live_rows = rows - deleted + 1;
		auto check_current = [&](const string &label) {
			CompareStorageWindows(
			    manager, fs, *windows, current_oracle, projection, types, live_rows, label,
			    [&](auto &consume) {
				    QueryResultStream<> stream(writer.Submit("SELECT " + projection + " FROM wide.main.t ORDER BY id"));
				    while (auto chunk = stream.Fetch()) {
					    consume(*chunk);
				    }
				    INFO((stream.HasError() ? stream.GetError() : string()));
				    REQUIRE_FALSE(stream.HasError());
			    },
			    true);
			for (idx_t query = 0; query < queries.size(); ++query) {
				auto sql = queries[query];
				sql.replace(sql.find("SOURCE"), 6, "oracle");
				auto expected = RunQuery(current_oracle, sql);
				sql = queries[query];
				sql.replace(sql.find("SOURCE"), 6, "wide.main.t");
				auto actual = RunQuery(writer, sql);
				EqualStorageColumns(actual->Collection(), expected->Collection());
				append(*query_checks, label + "," + std::to_string(query) + "," + std::to_string(actual->RowCount()) +
				                          "," + std::to_string(actual->ColumnCount()) + "\n");
			}
			StatsOptions options;
			options.collect_delta_layout = true;
			options.collect_visible_rows = true;
			auto view = domain->CaptureSnapshot();
			const auto stats = view->GetStats(table, 1, options);
			REQUIRE_FALSE(stats.has_more);
			REQUIRE(stats.delta_layout);
			REQUIRE(stats.visible_row_count);
			REQUIRE(*stats.visible_row_count == live_rows);
			uint64_t delta_bytes = 0;
			for (const auto &chunk : stats.delta_layout->chunks) {
				delta_bytes += chunk.encoded_bytes;
			}
			append(*layouts, label + "," + std::to_string(stats.group_count) + "," +
			                     std::to_string(stats.delta_layout->chunks.size()) + "," + std::to_string(delta_bytes) +
			                     "," + std::to_string(*stats.visible_row_count) + "," +
			                     std::to_string(view->GetPendingBaseBytes()) + "," +
			                     std::to_string(native->stats().write_headroom_limit_bytes) + "\n");
		};
		check_current("mut_delta_current");
		check_sql(old_reader, "mut_old_delta");
		test_support::FlushBase(*domain, table);
		check_current("mut_landed_current");
		for (auto group : rewrite_groups) {
			const auto start = std::chrono::steady_clock::now();
			auto rewrite = domain->Begin();
			rewrite->BeginStatement();
			const auto stats =
			    rewrite->StageCompaction(table, 1, group, CompactionOptions {CompactionMode::kRewriteRows});
			rewrite->FinishStatement();
			REQUIRE(stats.row_rewrites == 1);
			REQUIRE(test_support::Commit(*rewrite).state == CommitState::COMMITTED);
			const auto current_groups = domain->CaptureSnapshot()->RowGroups(table, 1);
			REQUIRE(std::find(current_groups.begin(), current_groups.end(), group) == current_groups.end());
			const auto duration =
			    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
			append(*changes,
			       "rewrite,ACK," + std::to_string(stats.output_rows) + "," + std::to_string(duration) + "\n");
		}
		check_current("mut_rewritten_current");
		check_sql(old_reader, "mut_old_rewritten");
		old_reader.Commit();
		oracle.Commit();
		Execute(writer, "DETACH wide");
		domain.reset();
		Execute(writer, attach);
		writer.BeginTransaction();
		domain = Catalog::GetCatalog(*writer.context, Identifier("wide")).Cast<RocksCatalog>().Domain();
		writer.Commit();
		check_current("mut_reopened");
	}
	REQUIRE(domain->CaptureSnapshot()->GetPendingBaseBytes() == 0);
	REQUIRE(native->stats().active_iterators == 0);
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
	auto state = open(".wide_state.csv", "metric,value\n");
	for (const auto &entry :
	     vector<pair<string, uint64_t>> {{"rows", rows},
	                                     {"columns", columns},
	                                     {"row_groups", group_count},
	                                     {"base_worker_enabled", 0},
	                                     {"max_transaction_bytes", domain->Options().max_transaction_bytes},
	                                     {"rowgroup_max_rows", domain->Options().rowgroup_max_rows},
	                                     {"rowgroup_max_bytes", domain->Options().rowgroup_max_bytes},
	                                     {"host_limit_bytes", manager.GetMaxMemory()},
	                                     {"native_reserved_bytes", native->stats().reserved_bytes},
	                                     {"native_io_limit", uint64_t(native->rate_limiter()->GetBytesPerSecond())},
	                                     {"active_iterators", native->stats().active_iterators},
	                                     {"write_headroom_in_use", native->stats().write_headroom_in_use_bytes}}) {
		append(*state, entry.first + "," + std::to_string(entry.second) + "\n");
	}
}

TEST_CASE("Rocks pipeline separates supply preloaded computation and native storage SQL", "[.][rocks_pipeline_cost]") {
	using migration::NativeResources;

	const auto capacity_mode = FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_CAPACITY_STEP");
	REQUIRE((capacity_mode.empty() || capacity_mode == "1" || capacity_mode == "large" || capacity_mode == "smoke" ||
	         capacity_mode == "entropy" || capacity_mode == "entropy_smoke" || capacity_mode == "entropy_large"));
	const bool capacity_step = !capacity_mode.empty();
	const bool capacity_smoke = capacity_mode == "smoke" || capacity_mode == "entropy_smoke";
	const bool high_entropy =
	    capacity_mode == "entropy" || capacity_mode == "entropy_smoke" || capacity_mode == "entropy_large";
	const bool windowed_capacity = !FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_WINDOWED_CAPACITY").empty();
	REQUIRE((!windowed_capacity || capacity_step));
	REQUIRE((!high_entropy || windowed_capacity));
	constexpr idx_t group_rows = 524288, batch_rows = 8192;
	const idx_t rows = (capacity_mode == "large" || capacity_mode == "entropy_large" ? 16
	                    : capacity_step && !capacity_smoke                           ? 4
	                                                                                 : 1) *
	                       group_rows +
	                   batch_rows;
	const auto tuning_mode = FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_BASELINE");
	REQUIRE((tuning_mode.empty() || tuning_mode == "1" || tuning_mode == "default"));
	const bool tuning = !tuning_mode.empty();
	const bool operations_only = !FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_OPERATIONS_ONLY").empty();
	REQUIRE((!operations_only || tuning));
	const bool pk_profile = !FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_PK_PROFILE").empty();
	REQUIRE((!pk_profile || (tuning && operations_only)));
	const bool pk_cbo = !FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_PK_CBO").empty();
	REQUIRE((!pk_cbo || (tuning && operations_only)));
	const auto operator_mode = FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_OPERATOR_PROFILE");
	REQUIRE((operator_mode.empty() || operator_mode == "1" || operator_mode == "context"));
	const bool operator_profile = !operator_mode.empty();
	const bool io_diagnostic = !FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_IO_DIAGNOSTIC").empty();
	REQUIRE((!io_diagnostic || tuning));
	const bool narrow_projection = !FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_NARROW_PROJECTION").empty();
	REQUIRE((!windowed_capacity || narrow_projection));
	REQUIRE((!narrow_projection || (tuning && !operations_only && !io_diagnostic)));
	const bool default_threads = !FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_DEFAULT_THREADS").empty();
	REQUIRE((!default_threads || narrow_projection));
	const bool cpu_windows = !FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_CPU_WINDOWS").empty();
	REQUIRE((!cpu_windows || narrow_projection));
	const bool concurrent_reads = !FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_CONCURRENT_READS").empty();
	REQUIRE((!concurrent_reads || (default_threads && !cpu_windows)));
	const bool concurrent_io = !FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_CONCURRENT_IO").empty();
	REQUIRE((!concurrent_io || concurrent_reads));
	REQUIRE((!capacity_step || (default_threads && !cpu_windows && !concurrent_reads)));
	const bool target_projection = !FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_TARGET_PROJECTION").empty();
	const auto projection_pairs = FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_PROJECTION_PAIRS");
	const bool staged_projection = projection_pairs == "staged";
	REQUIRE((projection_pairs.empty() || projection_pairs == "forward" || projection_pairs == "reverse" ||
	         staged_projection));
	REQUIRE((!target_projection || (narrow_projection && !capacity_step && !cpu_windows && !concurrent_reads)));
	const bool maintenance_profile = !FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_MAINTENANCE_PROFILE").empty();
	REQUIRE((projection_pairs.empty() || (tuning && !narrow_projection && !operations_only && !io_diagnostic &&
	                                      !operator_profile && !maintenance_profile)));
	REQUIRE((!maintenance_profile || (tuning && !operations_only && !io_diagnostic && !narrow_projection &&
	                                  !capacity_step && !target_projection)));
	REQUIRE((!operator_profile || (tuning && !operations_only && !io_diagnostic && !narrow_projection &&
	                               !capacity_step && !maintenance_profile)));
	const bool predicate_validation = !FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_PREDICATE_VALIDATION").empty();
	REQUIRE((!predicate_validation || (narrow_projection && !default_threads && !target_projection)));
	const bool analyzed_columns = !FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_ANALYZED_COLUMNS").empty();
	REQUIRE((!analyzed_columns ||
	         (narrow_projection && !default_threads && !target_projection && !cpu_windows && !predicate_validation)));
	const bool force_mbedtls = !FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_FORCE_MBEDTLS").empty();
	REQUIRE((!force_mbedtls || (narrow_projection && !default_threads && !target_projection && !cpu_windows &&
	                            !predicate_validation && !analyzed_columns)));
	const auto sha256_provider = FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_SHA256_PROVIDER");
	REQUIRE((sha256_provider.empty() || sha256_provider == "cng_copy"));
	REQUIRE((sha256_provider.empty() || (narrow_projection && !default_threads && !target_projection && !cpu_windows &&
	                                     !predicate_validation && !analyzed_columns)));
	optional_ptr<test_support::BaseWorkFileSystem> observed;
	const auto native_path = tuning ? TestCreatePath("pipeline-native.duckdb") : string();
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	if (!default_threads) {
		config.SetOptionByName("threads", Value::BIGINT(1));
		config.SetOptionByName("async_threads", Value::BIGINT(0));
	}
	if (io_diagnostic) {
		auto local = make_uniq<test_support::BaseWorkFileSystem>();
		local->collect_timing = true;
		observed = local.get();
		config.file_system = make_uniq<VirtualFileSystem>(std::move(local));
	}
	shared_ptr<test_support::SHA256ProbeCounters> hash_counters;
	shared_ptr<EncryptionUtil> configured_hash;
	if (!sha256_provider.empty()) {
#ifdef _WIN32
		hash_counters = make_shared_ptr<test_support::SHA256ProbeCounters>();
		configured_hash = test_support::CreateWindowsSHA256Probe(hash_counters);
#else
		throw InvalidInputException("The system SHA256 diagnostic requires Windows");
#endif
	}
	DuckDB host(tuning ? native_path.c_str() : nullptr, &config);
	if (force_mbedtls) {
		REQUIRE(sha256_provider.empty());
		DBConfig::GetConfig(*host.instance).SetOptionByName("debug_force_mbedtls_unsafe", Value::BOOLEAN(true));
	}
	if (configured_hash) {
		DBConfig::GetConfig(*host.instance).encryption_util = std::move(configured_hash);
		REQUIRE(DBConfig::GetConfig(*host.instance).encryption_util->SupportsHash(CryptoHashFunction::SHA256));
	}
	Connection writer(host), old_reader(host);
	Execute(writer,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &fs = FileSystem::GetFileSystem(*host.instance);
	auto native = domain_detail::CreateHostNativeResources(manager);
	RegisterTestNativeStorage(*host.instance, "rocks_pipeline_test", native,
	                          FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_BASELINE") == "default");
	const auto rocks_path = TestCreatePath("rocks-pipeline-cost");
	Execute(writer, "ATTACH " + SQLString::ToString(rocks_path) + " AS pipeline (TYPE rocks_pipeline_test)");
	Execute(writer, "CREATE TABLE pipeline.main.t(id BIGINT PRIMARY KEY, value VARCHAR)");
	Execute(writer, "CREATE TABLE oracle(id BIGINT PRIMARY KEY, value VARCHAR)");
	using OperationSample = std::tuple<string, string, idx_t, idx_t, int64_t>;
	vector<OperationSample> operations;
	const vector<string> targets {"pipeline.main.t", "oracle"};
	const auto insert_rows = [&](idx_t path, idx_t first, idx_t count, const string &kind, idx_t sample) {
		const string value =
		    high_entropy ? "sha256('rocks-base-entropy-v1:' || i::VARCHAR)" : "rpad(i::VARCHAR,64,'x')";
		const auto sql = "INSERT INTO " + targets[path] + " SELECT i,CASE WHEN i%19=0 THEN NULL ELSE " + value +
		                 " END FROM range(" + std::to_string(first) + "," + std::to_string(first + count) + ") t(i)";
		const auto begin = std::chrono::steady_clock::now();
		Execute(writer, sql);
		const auto duration =
		    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - begin).count();
		if (operations_only) {
			operations.emplace_back(kind, path ? "native_sql" : "rocks_sql", sample, count, duration);
		}
	};
	if (operations_only) {
		for (idx_t first = 0; first < rows; first += batch_rows) {
			const idx_t leading = (first / batch_rows) % 2;
			for (auto path : {leading, 1 - leading}) {
				insert_rows(path, first, batch_rows, "bulk_insert", first / batch_rows);
			}
		}
	} else {
		for (idx_t path = 0; path < targets.size(); ++path) {
			for (idx_t first = 0; first < rows; first += batch_rows) {
				insert_rows(path, first, batch_rows, "bulk_insert", first / batch_rows);
			}
		}
	}
	writer.BeginTransaction();
	auto domain = Catalog::GetCatalog(*writer.context, Identifier("pipeline")).Cast<RocksCatalog>().Domain();
	writer.Commit();
	auto view = domain->CaptureSnapshot();
	const auto table = *view->CatalogName(*view->CatalogName(0, "main"), "t");
	const auto groups = view->RowGroups(table, 1);
	REQUIRE(groups.size() == (rows + group_rows - 1) / group_rows);
	view.reset();
	if (capacity_step) {
		for (idx_t first = 0; first < groups.size(); first += 2) {
			auto flush = domain->Begin();
			flush->BeginStatement();
			CompactionOptions limits;
			limits.max_groups = 2;
			flush->StageBaseFlush(
			    table, 1, std::span<const RowGroupId>(groups.data() + first, MinValue<idx_t>(2, groups.size() - first)),
			    limits);
			flush->FinishStatement();
			REQUIRE(test_support::Commit(*flush).state == CommitState::COMMITTED);
		}
	} else {
		FlushBase(*domain, table);
	}
	REQUIRE(domain->CaptureSnapshot()->GetPendingBaseBytes() == 0);
	if (tuning) {
		Execute(writer, "CHECKPOINT");
	}
	if (high_entropy) {
		for (const auto &target : targets) {
			auto sample = RunQuery(writer, "SELECT id,value FROM " + target + " WHERE id IN (1,2,19) ORDER BY id");
			REQUIRE(sample->RowCount() == 3);
			REQUIRE(sample->Collection().GetValue(0, 0).GetValue<int64_t>() == 1);
			REQUIRE(sample->Collection().GetValue(0, 1).GetValue<int64_t>() == 2);
			REQUIRE(sample->Collection().GetValue(0, 2).GetValue<int64_t>() == 19);
			REQUIRE(sample->Collection().GetValue(1, 0).GetValue<string>() ==
			        "8763c5b1acc5d8ccb0c647121c0f9a5f0f04e6dc965eb38f5e786348fff4dd94");
			REQUIRE(sample->Collection().GetValue(1, 1).GetValue<string>() ==
			        "7e347fdf37af59c65437dde1352957bc3b594e2448239ac34db772e2e435095d");
			REQUIRE(sample->Collection().GetValue(1, 2).IsNull());
		}
	}
	if (operations_only) {
		idx_t first = rows;
		for (idx_t count : {1, 64}) {
			for (idx_t sample = 0; sample < 64; ++sample) {
				const idx_t leading = sample % 2;
				for (auto path : {leading, 1 - leading}) {
					insert_rows(path, first, count, "small_sync_insert_" + std::to_string(count), sample);
				}
				first += count;
			}
		}
		auto expected = RunQuery(writer, "SELECT id,value FROM oracle ORDER BY id");
		auto actual = RunQuery(writer, "SELECT id,value FROM pipeline.main.t ORDER BY id");
		string error;
		REQUIRE(ColumnDataCollection::ResultEquals(actual->Collection(), expected->Collection(), error, true));
		REQUIRE(actual->RowCount() == first);
		const vector<string> probes {
		    "SELECT id,value FROM SOURCE WHERE id=17", "SELECT id,value FROM SOURCE WHERE id=-1",
		    "SELECT p.i,t.id,t.value FROM (SELECT i,CASE WHEN i%4=0 THEN -1 ELSE i%17 END AS k "
		    "FROM range(128) p(i)) p LEFT JOIN SOURCE t ON t.id=p.k ORDER BY p.i"};
		if (pk_cbo) {
			Execute(writer, "SET debug_enable_cbo=true; SET debug_cbo_budget=100000");
		}
		string operation_plans;
		string operation_profiles = "query,path,node,operator_type,metric,value\n";
		for (idx_t query = 0; query < probes.size(); ++query) {
			unique_ptr<QueryResult> oracle;
			for (idx_t pass = 0; pass < 10; ++pass) {
				const idx_t path = pass < 2 ? 1 - pass : vector<idx_t> {0, 1, 1, 0, 1, 0, 0, 1}[pass - 2];
				auto sql = probes[query];
				sql.replace(sql.find("SOURCE"), 6, targets[path]);
				const auto begin = std::chrono::steady_clock::now();
				auto result = RunQuery(writer, sql);
				const auto duration =
				    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - begin)
				        .count();
				if (!pass) {
					oracle = std::move(result);
				} else {
					REQUIRE(
					    ColumnDataCollection::ResultEquals(result->Collection(), oracle->Collection(), error, true));
				}
				if (pass >= 2) {
					operations.emplace_back("pk_sql_" + std::to_string(query), path ? "native_sql" : "rocks_sql",
					                        pass - 2, query == 2 ? 128 : 1, duration);
				}
			}
			for (idx_t path = 0; path < targets.size(); ++path) {
				auto sql = probes[query];
				sql.replace(sql.find("SOURCE"), 6, targets[path]);
				if (pk_profile) {
					Execute(writer, "SET enable_profiling='no_output'");
					auto result = RunQuery(writer, sql);
					EqualStorageColumns(result->Collection(), oracle->Collection());
					operation_profiles += CaptureStorageOperatorProfile(
					    writer, std::to_string(query) + "," + (path ? "native_sql," : "rocks_sql,"), sql, true);
					operation_plans += "profile query=" + std::to_string(query) + ",path=" + std::to_string(path) +
					                   "\n" + QueryProfiler::Get(*writer.context).QueryTreeToString() + "\n";
					Execute(writer, "PRAGMA disable_profiling");
				}
				auto explain = RunQuery(writer, "EXPLAIN " + sql);
				operation_plans += "query=" + std::to_string(query) + ",path=" + std::to_string(path) + "\n";
				for (idx_t row = 0; row < explain->RowCount(); ++row) {
					operation_plans += explain->Collection().GetValue(1, row).ToString() + "\n";
				}
			}
		}
		if (pk_cbo) {
			Execute(writer, "SET debug_enable_cbo=false");
		}
		auto snapshot = domain->CaptureSnapshot();
		vector<uint32_t> lookup_projection;
		for (const auto &column : snapshot->Table(table).definition.columns) {
			if (column.column_id != snapshot->Table(table).definition.primary_key_column) {
				lookup_projection.push_back(column.column_id);
			}
		}
		for (idx_t count : {1, 128}) {
			Vector keys(LogicalType::BIGINT, count);
			{
				auto values = FlatVector::Writer<int64_t>(keys, count);
				for (idx_t row = 0; row < count; ++row) {
					values.WriteValue(count == 1 ? 17 : row % 4 == 0 ? -1 : int64_t(row % 17));
				}
			}
			constexpr idx_t api_warmups = 4, api_samples = 32;
			for (idx_t sample = 0; sample < api_warmups + api_samples; ++sample) {
				const auto begin = std::chrono::steady_clock::now();
				auto result = snapshot->LookupColumns(table, 1, keys, lookup_projection);
				const auto duration =
				    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - begin)
				        .count();
				REQUIRE(result.positions.size() == (count == 1 ? 1 : count - (count + 3) / 4));
				for (idx_t row = 0; row < result.positions.size(); ++row) {
					const auto input = result.positions[row];
					REQUIRE((count == 1 || input % 4 != 0));
					const auto key = count == 1 ? int64_t(17) : int64_t(input % 17);
					REQUIRE(result.batch.GetValue(0, row).GetValue<int64_t>() == key);
					if (!key) {
						REQUIRE(result.batch.GetValue(1, row).IsNull());
					} else {
						auto value = std::to_string(key);
						value.resize(64, 'x');
						REQUIRE(result.batch.GetValue(1, row).GetValue<string>() == value);
					}
				}
				if (sample >= api_warmups) {
					operations.emplace_back("pk_gather_" + std::to_string(count), "rocks_api", sample - api_warmups,
					                        count, duration);
				}
			}
		}
		const auto proof_path = FileSystem::GetEnvVariable("DUCKDB_ROCKS_BASE_SCALE_PROOF");
		REQUIRE_FALSE(proof_path.empty());
		auto proof = fs.OpenFile(proof_path + ".operations.csv",
		                         FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		string text = "operation,path,sample,input_rows,duration_us\n";
		for (const auto &entry : operations) {
			text += std::get<0>(entry) + "," + std::get<1>(entry) + "," + std::to_string(std::get<2>(entry)) + "," +
			        std::to_string(std::get<3>(entry)) + "," + std::to_string(std::get<4>(entry)) + "\n";
		}
		fs.Write(*proof, text.data(), text.size(), 0);
		proof->Sync();
		auto plan_file = fs.OpenFile(proof_path + ".operations.plans.txt",
		                             FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		fs.Write(*plan_file, operation_plans.data(), operation_plans.size(), 0);
		plan_file->Sync();
		if (pk_profile) {
			auto profile_file = fs.OpenFile(proof_path + ".operations.pk_profile.csv",
			                                FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
			fs.Write(*profile_file, operation_profiles.data(), operation_profiles.size(), 0);
			profile_file->Sync();
		}
		uint64_t base_files = 0, live_bytes = 0, retired_bytes = 0;
		{
			auto files = snapshot->OpenBaseFileScan();
			while (auto file = files->Next()) {
				++base_files;
				(file->references ? live_bytes : retired_bytes) += file->reference.file_size;
			}
		}
		const auto stats = native->stats();
		const auto pending_bytes = snapshot->GetPendingBaseBytes();
		REQUIRE(pending_bytes > 0);
		string state = "metric,value\n";
		for (const auto &entry : vector<std::pair<string, uint64_t>> {
		         {"rows_per_backend", first},
		         {"bulk_insert_rows", rows},
		         {"base_worker_enabled", 0},
		         {"bulk_pending_bytes_after_flush", 0},
		         {"pending_base_bytes_after_small_commits", pending_bytes},
		         {"base_files", base_files},
		         {"live_base_bytes", live_bytes},
		         {"retired_base_bytes", retired_bytes},
		         {"native_reserved_bytes", stats.reserved_bytes},
		         {"native_cache_usage_bytes", stats.cache_usage_bytes},
		         {"native_memtable_usage_bytes", stats.memtable_usage_bytes},
		         {"native_write_headroom_peak_bytes", stats.write_headroom_peak_bytes},
		         {"native_write_headroom_limit_bytes", stats.write_headroom_limit_bytes},
		         {"native_write_gate_refusals", stats.write_gate_refusals},
		         {"native_write_buffer_refusals", stats.write_buffer_refusals},
		         {"host_reserved_memory_bytes", manager.GetUsedMemory()},
		         {"native_io_limit_bytes_per_second", uint64_t(native->rate_limiter()->GetBytesPerSecond())}}) {
			state += entry.first + "," + std::to_string(entry.second) + "\n";
		}
		auto state_file = fs.OpenFile(proof_path + ".operations.state.csv",
		                              FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		fs.Write(*state_file, state.data(), state.size(), 0);
		state_file->Sync();
		REQUIRE(native->stats().active_iterators == 0);
		REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
		return;
	}
	REQUIRE_FALSE(
	    RunQuery(writer, "SELECT current_setting('debug_enable_cbo')")->Collection().GetValue(0, 0).GetValue<bool>());
	const auto proof_path = FileSystem::GetEnvVariable("DUCKDB_ROCKS_BASE_SCALE_PROOF");
	if (capacity_step) {
		REQUIRE_FALSE(proof_path.empty());
		auto snapshot = domain->CaptureSnapshot();
		auto files = snapshot->OpenBaseFileScan();
		idx_t live = 0, shared = 0, references = 0;
		const auto stats = native->stats();
		string text = "rows,row_groups,locator,level,references,file_bytes,host_reserved,host_limit,"
		              "native_reserved,pending_bytes\n";
		while (auto file = files->Next()) {
			REQUIRE(file->references > 0);
			auto physical =
			    fs.OpenFile(fs.JoinPath(rocks_path, file->reference.relative_locator), FileFlags::FILE_FLAGS_READ);
			REQUIRE(physical->GetFileSize() == int64_t(file->reference.file_size));
			++live;
			shared += file->references > 1;
			references += file->references;
			text += std::to_string(rows) + "," + std::to_string(groups.size()) + "," +
			        file->reference.relative_locator + "," + std::to_string(uint32_t(file->level)) + "," +
			        std::to_string(file->references) + "," + std::to_string(file->reference.file_size) + "," +
			        std::to_string(manager.GetUsedMemory()) + "," + std::to_string(manager.GetMaxMemory()) + "," +
			        std::to_string(stats.reserved_bytes) + "," + std::to_string(snapshot->GetPendingBaseBytes()) + "\n";
		}
		REQUIRE(live == (groups.size() + 1) / 2);
		REQUIRE(shared > 0);
		REQUIRE(references == groups.size());
		auto output = fs.OpenFile(proof_path + ".capacity.csv",
		                          FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		fs.Write(*output, text.data(), text.size(), 0);
	}
	unique_ptr<FileHandle> proof, plans, source_threads, cpu_proof, concurrent_proof, request_proof, io_proof, io_state;
	unique_ptr<FileHandle> scan_stages, scan_timing;
	if (tuning && !proof_path.empty()) {
		scan_stages = fs.OpenFile(proof_path + ".scan_stages.csv",
		                          FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		string header = "phase,query,read_mode,stage,counter,value\n";
		fs.Write(*scan_stages, header.data(), header.size(), 0);
		scan_timing = fs.OpenFile(proof_path + ".scan_timing.csv",
		                          FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		header = "phase,query,read_mode,filter_ns,full_prepare_ns,full_publish_ns,predicate_rows,filter_project_ns,"
		         "predicate_source_utf8_checks,predicate_utf8_ns\n";
		fs.Write(*scan_timing, header.data(), header.size(), 0);
	}
	unique_ptr<FileHandle> operators;
	if (operator_profile) {
		REQUIRE_FALSE(proof_path.empty());
		operators = fs.OpenFile(proof_path + ".operators.csv",
		                        FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		string header = "phase,path,query,node,operator_type,operator_ns,rows,query_us\n";
		fs.Write(*operators, header.data(), header.size(), 0);
	}
	if (!proof_path.empty()) {
		proof = fs.OpenFile(proof_path + ".pipeline.csv",
		                    FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		string header =
		    "phase,path,query,sample,duration_us,rows,base_bytes,delta_bytes,base_pages,delta_pages,"
		    "live_file_bytes,retired_file_bytes,write_attempts,base_file_opens,base_file_reads,base_file_"
		    "read_bytes,base_file_read_ns,base_directory_validations,base_directory_entries_examined,"
		    "base_directory_validation_ns,base_directory_proof_checks,base_directory_proof_entries_compared,"
		    "base_directory_proof_ns,read_data_ns,base_payload_read_ns,base_payload_auth_ns,base_decode_ns,"
		    "base_copy_ns,base_scatter_ns,base_chunks_reused,base_cells_reused,base_cells_scattered,"
		    "read_prepare_ns,read_base_ns,read_delta_ns,"
		    "read_visibility_ns,read_output_ns,read_cleanup_ns,output_cells_copied,read_policy_ns,read_manifest_ns,"
		    "read_staging_init_"
		    "ns,read_order_init_ns,read_selection_order_ns,read_base_bind_ns,"
		    "read_base_fetch_ns,base_selection_page_probes,base_selection_plan_ns,base_page_cells_copied,base_page_"
		    "cells_reused,base_page_cells_decoded_direct,delta_get_ns,delta_record_decode_ns,delta_index_build_ns,"
		    "delta_positions_ns,delta_value_decode_ns,delta_scatter_ns,delta_position_ordinals_examined,delta_position_"
		    "selects,delta_selection_comparisons,read_manifest_fetch_ns,read_coverage_ns,base_manifest_entries_copied,"
		    "base_coverage_pages_examined,base_coverage_entries_examined,base_io_grant_ns,base_payload_file_read_ns\n";
		fs.Write(*proof, header.data(), header.size(), 0);
		if (tuning) {
			plans = fs.OpenFile(proof_path + ".pipeline.plans.txt",
			                    FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		}
	}
	if (narrow_projection && !proof_path.empty()) {
		source_threads = fs.OpenFile(proof_path + ".source_threads.csv",
		                             FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		string header = "phase,path,query,source_rows,threads,async_threads,status,instances,entered_threads,"
		                "producing_threads,peak_calls,entered_truncated,producing_truncated,backend_max_threads,"
		                "capacity,tracking_bytes_sum\n";
		fs.Write(*source_threads, header.data(), header.size(), 0);
	}
	if (cpu_windows) {
		REQUIRE_FALSE(proof_path.empty());
		cpu_proof = fs.OpenFile(proof_path + ".cpu_windows.csv",
		                        FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		string header = "phase,path,query,window,completed_queries,rows_per_query,threads,async_threads,"
		                "wall_ns,kernel_cpu_ns,user_cpu_ns,process_cpu_ns\n";
		fs.Write(*cpu_proof, header.data(), header.size(), 0);
	}
	if (concurrent_reads) {
		REQUIRE_FALSE(proof_path.empty());
		concurrent_proof = fs.OpenFile(proof_path + ".concurrent_windows.csv",
		                               FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		request_proof = fs.OpenFile(proof_path + ".concurrent_requests.csv",
		                            FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		string header = "phase,path,query,clients,window,completed_queries,peak_inflight,threads,async_threads,"
		                "wall_ns,kernel_cpu_ns,user_cpu_ns,process_cpu_ns,host_reserved_before,host_reserved_after,"
		                "host_memory_limit,native_reserved,native_cache_usage,native_memtable_usage,active_iterators\n";
		fs.Write(*concurrent_proof, header.data(), header.size(), 0);
		header = "phase,path,query,clients,window,client,request,begin_ns,end_ns,duration_ns,rows_per_query\n";
		fs.Write(*request_proof, header.data(), header.size(), 0);
	}
	if (concurrent_io) {
		io_proof = fs.OpenFile(proof_path + ".concurrent_io.csv",
		                       FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		io_state = fs.OpenFile(proof_path + ".concurrent_io_state.csv",
		                       FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		string header =
		    "phase,path,query,clients,window,rate_bytes_per_second,settle_tokens,limited_bytes,limited_requests\n";
		fs.Write(*io_proof, header.data(), header.size(), 0);
		header = "query,original_rate,restored_rate\n";
		fs.Write(*io_state, header.data(), header.size(), 0);
	}
	auto settings = RunQuery(writer, "SELECT current_setting('threads'), current_setting('async_threads')");
	const auto report_source = [&](const string &phase, const string &path, idx_t query, idx_t source_rows,
	                               const InsertionOrderPreservingMap<string> &info) {
		if (!source_threads) {
			return;
		}
		REQUIRE(info.at("table_scan.profile.status") == "enabled");
		REQUIRE(RocksCounter(info, "table_scan.profile.instances") == 1);
		REQUIRE(RocksCounter(info, "table_scan.profile.entered_threads_truncated") == 0);
		REQUIRE(RocksCounter(info, "table_scan.profile.producing_threads_truncated") == 0);
		REQUIRE(RocksCounter(info, "table_scan.profile.producing_threads") > 0);
		REQUIRE(source_rows == rows);
		auto line = phase + "," + path + "," + std::to_string(query) + "," + std::to_string(source_rows) + "," +
		            settings->Collection().GetValue(0, 0).ToString() + "," +
		            settings->Collection().GetValue(1, 0).ToString() + ",enabled";
		for (const auto key :
		     {"instances", "entered_threads", "producing_threads", "peak_calls", "entered_threads_truncated",
		      "producing_threads_truncated", "backend_max_threads", "capacity", "tracking_bytes_sum"}) {
			line += "," + info.at(string("table_scan.profile.") + key);
		}
		line += "\n";
		fs.Write(*source_threads, line.data(), line.size(), fs.GetFileSize(*source_threads));
	};
	const auto report = [&](const string &phase, const string &path, idx_t query, idx_t sample, int64_t micros,
	                        idx_t count, const ScanReadMetrics &metrics) {
		if (proof) {
			uint64_t live_bytes = 0, retired_bytes = 0;
			auto files = domain->CaptureSnapshot()->OpenBaseFileScan();
			while (auto file = files->Next()) {
				(file->references ? live_bytes : retired_bytes) += file->reference.file_size;
			}
			auto line = phase + "," + path + "," + std::to_string(query) + "," + std::to_string(sample) + "," +
			            std::to_string(micros) + "," + std::to_string(count) + "," +
			            std::to_string(metrics.base_bytes) + "," + std::to_string(metrics.delta_bytes) + "," +
			            std::to_string(metrics.base_pages_decoded) + "," + std::to_string(metrics.delta_pages_decoded) +
			            "," + std::to_string(live_bytes) + "," + std::to_string(retired_bytes) + "," +
			            std::to_string(domain->Metrics().write_attempts);
			for (auto value : {observed && path.find("work") != string::npos ? observed->opens : uint64_t(0),
			                   observed && path.find("work") != string::npos ? observed->reads : uint64_t(0),
			                   observed && path.find("work") != string::npos ? observed->read_bytes : uint64_t(0),
			                   observed && path.find("work") != string::npos ? observed->read_ns : uint64_t(0)}) {
				line += "," + std::to_string(value);
			}
			for (auto value : {metrics.base_directory_validations,
			                   metrics.base_directory_entries_examined,
			                   metrics.base_directory_validation_ns,
			                   metrics.base_directory_proof_checks,
			                   metrics.base_directory_proof_entries_compared,
			                   metrics.base_directory_proof_ns,
			                   metrics.read_data_ns,
			                   metrics.base_payload_read_ns,
			                   metrics.base_payload_auth_ns,
			                   metrics.base_decode_ns,
			                   metrics.base_copy_ns,
			                   metrics.base_scatter_ns,
			                   metrics.base_chunks_reused,
			                   metrics.base_cells_reused,
			                   metrics.base_cells_scattered,
			                   metrics.read_prepare_ns,
			                   metrics.read_base_ns,
			                   metrics.read_delta_ns,
			                   metrics.read_visibility_ns,
			                   metrics.read_output_ns,
			                   metrics.read_cleanup_ns,
			                   metrics.output_cells_copied,
			                   metrics.read_policy_ns,
			                   metrics.read_manifest_ns,
			                   metrics.read_staging_init_ns,
			                   metrics.read_order_init_ns,
			                   metrics.read_selection_order_ns,
			                   metrics.read_base_bind_ns,
			                   metrics.read_base_fetch_ns,
			                   metrics.base_selection_page_probes,
			                   metrics.base_selection_plan_ns,
			                   metrics.base_page_cells_copied,
			                   metrics.base_page_cells_reused,
			                   metrics.base_page_cells_decoded_direct,
			                   metrics.delta_get_ns,
			                   metrics.delta_record_decode_ns,
			                   metrics.delta_index_build_ns,
			                   metrics.delta_positions_ns,
			                   metrics.delta_value_decode_ns,
			                   metrics.delta_scatter_ns,
			                   metrics.delta_position_ordinals_examined,
			                   metrics.delta_position_selects,
			                   metrics.delta_selection_comparisons,
			                   metrics.read_manifest_fetch_ns,
			                   metrics.read_coverage_ns,
			                   metrics.base_manifest_entries_copied,
			                   metrics.base_coverage_pages_examined,
			                   metrics.base_coverage_entries_examined,
			                   metrics.base_io_grant_ns,
			                   metrics.base_payload_file_read_ns}) {
				line += "," + std::to_string(value);
			}
			line += "\n";
			fs.Write(*proof, line.data(), line.size(), idx_t(proof->GetFileSize()));
			proof->Sync();
		}
	};
	vector<string> queries {
	    "SELECT count(*),sum(id),sum(length(value)),sum((id%97)*length(value)) FROM SOURCE WHERE id%7<>0",
	    "SELECT count(*),coalesce(sum(id),0),coalesce(sum(length(value)),0) FROM SOURCE WHERE value='hot'"};
	if (tuning) {
		queries.insert(
		    queries.end(),
		    {"SELECT count(*),sum(id),sum(length(value)) FROM SOURCE WHERE value>='100' AND value<'200'",
		     "SELECT count(*),sum(id),sum(length(value)) FROM SOURCE "
		     "WHERE value IS NULL OR (value LIKE '1%' AND length(value)>8)",
		     "SELECT count(value),sum(id),avg(id::DOUBLE),min(value),max(value) FROM SOURCE",
		     "SELECT coalesce(substr(value,1,1),'NULL') AS k,count(*),sum(id) FROM SOURCE GROUP BY k ORDER BY k",
		     "SELECT id%65536 AS k,count(*),sum(id),min(value) FROM SOURCE GROUP BY k ORDER BY k",
		     "SELECT count(DISTINCT value),sum(id) FILTER (WHERE value IS NOT NULL) FROM SOURCE"});
	}

	if (narrow_projection) {
		queries = {"SELECT sum(id*2+id%7),sum(id%17) FROM SOURCE",
		           "SELECT sum(length(value)),sum(ascii(value)) FROM SOURCE"};
	}
	const vector<string> projection_predicates {"value='hot'", "value>='100' AND value<'200'",
	                                            "value IS NULL OR (value LIKE '1%' AND length(value)>8)", ""};
	if (!projection_pairs.empty()) {
		queries.clear();
		for (const auto &predicate : projection_predicates) {
			for (const bool extra : {false, true}) {
				const bool include_id = projection_pairs == "reverse" ? !extra : extra;
				queries.push_back(string("SELECT count(*),sum(length(value))") + (include_id ? ",sum(id)" : "") +
				                  " FROM SOURCE" + (predicate.empty() ? "" : " WHERE " + predicate));
			}
		}
	}
	const auto validate_equal = [](const ColumnDataCollection &left, const ColumnDataCollection &right) {
		REQUIRE(left.Types().size() == right.Types().size());
		for (idx_t column = 0; column < left.Types().size(); ++column) {
			REQUIRE(left.Types()[column].EqualsIncludingCollation(right.Types()[column]));
		}
		string error;
		const auto equal = ColumnDataCollection::ResultEquals(left, right, error, true);
		INFO(error);
		REQUIRE(equal);
	};
	unique_ptr<Connection> window_oracle;
	unique_ptr<FileHandle> window_proof;
	if (windowed_capacity) {
		window_oracle = make_uniq<Connection>(host);
		window_oracle->BeginTransaction();
		REQUIRE(
		    RunQuery(*window_oracle, "SELECT count(*) FROM oracle")->Collection().GetValue(0, 0).GetValue<int64_t>() ==
		    int64_t(rows));
		window_proof = fs.OpenFile(proof_path + ".validation_windows.csv",
		                           FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		string header = "phase,rows,windows,peak_window_rows,window_limit,preloaded_compute\n";
		fs.Write(*window_proof, header.data(), header.size(), 0);
	}
	const auto check_windowed = [&](const string &label, auto &&produce) {
		CompareStorageWindows(manager, fs, *window_proof, *window_oracle, "id,value",
		                      {LogicalType::BIGINT, LogicalType::VARCHAR}, rows, label, produce);
	};
	const auto check_windowed_sql = [&](Connection &reader, const string &label) {
		check_windowed(label, [&](auto &consume) {
			QueryResultStream<> stream(reader.Submit("SELECT id,value FROM pipeline.main.t ORDER BY id"));
			while (auto chunk = stream.Fetch()) {
				consume(*chunk);
			}
			INFO((stream.HasError() ? stream.GetError() : string()));
			REQUIRE_FALSE(stream.HasError());
		});
	};
	const auto prepare_query = [&](idx_t path, idx_t query, ColumnDataCollection &preloaded) {
		auto sql = queries[query];
		sql.replace(sql.find("SOURCE"), 6, path == 0 ? "pipeline.main.t" : "oracle");
		Parser parser(*writer.context);
		parser.ParseQuery(sql);
		if (path == 2) {
			parser.statements[0]->Cast<SelectStatement>().node->Cast<SelectNode>().from_table =
			    make_uniq<ColumnDataRef>(preloaded, vector<Identifier> {Identifier("id"), Identifier("value")});
			parser.statements[0]->Cast<SelectStatement>().node->Cast<SelectNode>().from_table->alias =
			    Identifier("oracle");
		}
		return std::move(parser.statements[0]);
	};
	const auto run = [&](idx_t path, idx_t query, ColumnDataCollection &preloaded, int64_t &micros) {
		auto statement = prepare_query(path, query, preloaded);
		const auto start = std::chrono::steady_clock::now();
		auto result = writer.Query(std::move(statement));
		result->Complete();
		micros =
		    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
		INFO((result->HasError() ? result->GetError() : string()));
		REQUIRE_FALSE(result->HasError());
		return result;
	};
	const auto measure_concurrent = [&](const string &phase, idx_t query, ColumnDataCollection &preloaded,
	                                    const ColumnDataCollection &expected) {
		if (!concurrent_reads) {
			return;
		}
		struct ClientRun {
			unique_ptr<Connection> connection;
			vector<unique_ptr<SQLStatement>> statements;
			vector<unique_ptr<QueryResult>> results;
			vector<std::pair<int64_t, int64_t>> intervals;
			std::exception_ptr error;
		};
		auto limiter = native->rate_limiter();
		const auto original_rate = limiter->GetBytesPerSecond();
		struct RestoreRate {
			std::shared_ptr<rocksdb::RateLimiter> limiter;
			int64_t rate;
			bool enabled;
			~RestoreRate() {
				if (enabled) {
					limiter->SetBytesPerSecond(rate);
				}
			}
		} restore {limiter, original_rate, concurrent_io};
		if (concurrent_io) {
			REQUIRE(original_rate == int64_t(128) << 20);
		}
		const auto client_counts = concurrent_io ? vector<idx_t> {4} : vector<idx_t> {1, 2, 4};
		const auto paths =
		    concurrent_io ? vector<idx_t> {0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 1, 1, 0} : vector<idx_t> {0, 1, 1, 0};
		constexpr idx_t requests_per_client = 8;
		for (idx_t client_count : client_counts) {
			idx_t window = 0;
			for (idx_t path : paths) {
				const auto round = window / 4;
				const auto rate = concurrent_io && (round == 1 || round == 2) ? int64_t(8) << 30 : original_rate;
				const auto settle_tokens = concurrent_io ? SettleReadRate(*limiter, rate) : 0;
				const string backend = path == 0 ? "rocks_sql" : "native_sql";
				vector<unique_ptr<ClientRun>> clients;
				for (idx_t index = 0; index < client_count; ++index) {
					auto client = make_uniq<ClientRun>();
					client->connection = make_uniq<Connection>(host);
					Execute(*client->connection, "PRAGMA disable_profiling");
					auto effective = RunQuery(*client->connection,
					                          "SELECT current_setting('threads'), current_setting('async_threads'), "
					                          "current_setting('debug_enable_cbo')");
					REQUIRE(effective->Collection().GetValue(0, 0) == settings->Collection().GetValue(0, 0));
					REQUIRE(effective->Collection().GetValue(1, 0) == settings->Collection().GetValue(1, 0));
					REQUIRE_FALSE(effective->Collection().GetValue(2, 0).GetValue<bool>());
					REQUIRE_FALSE(QueryProfiler::Get(*client->connection->context).IsEnabled());
					auto warmup = client->connection->Query(prepare_query(path, query, preloaded));
					warmup->Complete();
					REQUIRE_FALSE(warmup->HasError());
					validate_equal(warmup->Collection(), expected);
					client->statements.reserve(requests_per_client);
					client->results.reserve(requests_per_client);
					client->intervals.reserve(requests_per_client);
					for (idx_t request = 0; request < requests_per_client; ++request) {
						client->statements.push_back(prepare_query(path, query, preloaded));
					}
					clients.push_back(std::move(client));
				}
				std::mutex gate;
				std::condition_variable ready;
				idx_t arrived = 0;
				bool go = false;
				vector<std::jthread> workers;
				workers.reserve(client_count);
				for (auto &client : clients) {
					workers.emplace_back([&, &state = *client] {
						try {
							{
								std::unique_lock<std::mutex> lock(gate);
								++arrived;
								ready.notify_all();
								if (!ready.wait_for(lock, std::chrono::seconds(5), [&] { return go; })) {
									throw std::runtime_error("Concurrent reader start gate timed out");
								}
							}
							for (auto &statement : state.statements) {
								const auto begin = std::chrono::steady_clock::now();
								auto result = state.connection->Query(std::move(statement));
								result->Complete();
								const auto end = std::chrono::steady_clock::now();
								state.intervals.emplace_back(
								    std::chrono::duration_cast<std::chrono::nanoseconds>(begin.time_since_epoch())
								        .count(),
								    std::chrono::duration_cast<std::chrono::nanoseconds>(end.time_since_epoch())
								        .count());
								state.results.push_back(std::move(result));
							}
						} catch (...) {
							state.error = std::current_exception();
						}
					});
				}
				std::unique_lock<std::mutex> lock(gate);
				const auto all_ready =
				    ready.wait_for(lock, std::chrono::seconds(5), [&] { return arrived == client_count; });
				const auto reserved_before = manager.GetUsedMemory();
				const auto io_before = native->stats();
				const auto cpu_before = ProcessCPUTimeNs();
				const auto begin = std::chrono::steady_clock::now();
				go = true;
				lock.unlock();
				ready.notify_all();
				for (auto &worker : workers) {
					worker.join();
				}
				const auto wall =
				    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - begin)
				        .count();
				const auto cpu_after = ProcessCPUTimeNs();
				const auto reserved_after = manager.GetUsedMemory();
				const auto stats = native->stats();
				REQUIRE(all_ready);
				REQUIRE(cpu_after.first >= cpu_before.first);
				REQUIRE(cpu_after.second >= cpu_before.second);
				REQUIRE(stats.active_iterators == 0);
				vector<std::pair<int64_t, int64_t>> events;
				string requests;
				const auto prefix = phase + "," + backend + "," + std::to_string(query) + "," +
				                    std::to_string(client_count) + "," + std::to_string(window++);
				for (idx_t index = 0; index < clients.size(); ++index) {
					const auto &client = *clients[index];
					if (client.error) {
						std::rethrow_exception(client.error);
					}
					REQUIRE(client.results.size() == requests_per_client);
					for (idx_t request = 0; request < requests_per_client; ++request) {
						const auto &result = client.results[request];
						REQUIRE_FALSE(result->HasError());
						validate_equal(result->Collection(), expected);
						const auto interval = client.intervals[request];
						REQUIRE(interval.second > interval.first);
						events.emplace_back(interval.first, 1);
						events.emplace_back(interval.second, -1);
						requests += prefix + "," + std::to_string(index) + "," + std::to_string(request) + "," +
						            std::to_string(interval.first) + "," + std::to_string(interval.second) + "," +
						            std::to_string(interval.second - interval.first) + "," + std::to_string(rows) +
						            "\n";
					}
				}
				std::sort(events.begin(), events.end());
				int64_t active = 0, peak = 0;
				for (const auto &event : events) {
					active += event.second;
					peak = MaxValue(peak, active);
				}
				REQUIRE(active == 0);
				REQUIRE(peak <= int64_t(client_count));
				REQUIRE((client_count == 1 ? peak == 1 : peak > 1));
				const auto kernel = cpu_after.first - cpu_before.first;
				const auto user = cpu_after.second - cpu_before.second;
				auto line = prefix + "," + std::to_string(client_count * requests_per_client) + "," +
				            std::to_string(peak) + "," + settings->Collection().GetValue(0, 0).ToString() + "," +
				            settings->Collection().GetValue(1, 0).ToString() + "," + std::to_string(wall) + "," +
				            std::to_string(kernel) + "," + std::to_string(user) + "," + std::to_string(kernel + user) +
				            "," + std::to_string(reserved_before) + "," + std::to_string(reserved_after) + "," +
				            std::to_string(manager.GetMaxMemory()) + "," + std::to_string(stats.reserved_bytes) + "," +
				            std::to_string(stats.cache_usage_bytes) + "," + std::to_string(stats.memtable_usage_bytes) +
				            "," + std::to_string(stats.active_iterators) + "\n";
				fs.Write(*request_proof, requests.data(), requests.size(), fs.GetFileSize(*request_proof));
				fs.Write(*concurrent_proof, line.data(), line.size(), fs.GetFileSize(*concurrent_proof));
				if (concurrent_io) {
					REQUIRE(limiter->GetBytesPerSecond() == rate);
					REQUIRE(stats.rate_limited_bytes >= io_before.rate_limited_bytes);
					REQUIRE(stats.rate_limited_requests >= io_before.rate_limited_requests);
					line = prefix + "," + std::to_string(rate) + "," + std::to_string(settle_tokens) + "," +
					       std::to_string(stats.rate_limited_bytes - io_before.rate_limited_bytes) + "," +
					       std::to_string(stats.rate_limited_requests - io_before.rate_limited_requests) + "\n";
					fs.Write(*io_proof, line.data(), line.size(), fs.GetFileSize(*io_proof));
				}
			}
		}
		if (concurrent_io) {
			limiter->SetBytesPerSecond(original_rate);
			REQUIRE(limiter->GetBytesPerSecond() == original_rate);
			restore.enabled = false;
			auto line = std::to_string(query) + "," + std::to_string(original_rate) + "," +
			            std::to_string(limiter->GetBytesPerSecond()) + "\n";
			fs.Write(*io_state, line.data(), line.size(), fs.GetFileSize(*io_state));
		}
	};
	old_reader.BeginTransaction();
	unique_ptr<QueryResult> original;
	if (windowed_capacity) {
		check_windowed_sql(old_reader, "old_before");
	} else {
		original = RunQuery(old_reader, "SELECT id,value FROM oracle ORDER BY id");
		validate_equal(RunQuery(old_reader, "SELECT id,value FROM pipeline.main.t ORDER BY id")->Collection(),
		               original->Collection());
	}
	const auto capture_operators = [&](const string &phase, const string &path, idx_t query, int64_t query_us) {
		string text;
		idx_t node_id = 0;
		for (const auto &node : QueryProfiler::Get(*writer.context).GetTreeMap()) {
			const auto &op = node.second.get().GetOperatorMetrics();
			text += phase + "," + path + "," + std::to_string(query) + "," + std::to_string(node_id++) + "," +
			        EnumUtil::ToString(op.operator_type) + "," + std::to_string(uint64_t(op.time * 1000000000)) + "," +
			        std::to_string(op.elements_returned) + "," + std::to_string(query_us) + "\n";
		}
		fs.Write(*operators, text.data(), text.size(), fs.GetFileSize(*operators));
		operators->Sync();
	};
	const auto measure = [&](const string &phase) {
		CAPTURE(phase);
		if (maintenance_profile) {
			validate_equal(RunQuery(writer, "SELECT id,value FROM pipeline.main.t ORDER BY id")->Collection(),
			               RunQuery(writer, "SELECT id,value FROM oracle ORDER BY id")->Collection());
			return;
		}
		if (narrow_projection && phase != "clean" && !analyzed_columns) {
			return;
		}
		auto preloaded = RunQuery(writer, windowed_capacity ? "SELECT id,value FROM oracle WHERE false"
		                                                    : "SELECT id,value FROM oracle ORDER BY id");
		if (windowed_capacity) {
			check_windowed_sql(writer, "current");
		} else {
			validate_equal(RunQuery(writer, "SELECT id,value FROM pipeline.main.t ORDER BY id")->Collection(),
			               preloaded->Collection());
		}
		auto snapshot = domain->CaptureSnapshot();
		ScanReadPlan plan;
		plan.collect_metrics = true;
		ColumnDataCollection supplied(manager, preloaded->Collection().Types());
		if (observed) {
			observed->ResetReadWork();
		}
		auto checked_cursor = snapshot->OpenColumnScan(table, 1, plan);
		if (windowed_capacity) {
			check_windowed("supply", [&](auto &consume) {
				while (auto batch = checked_cursor->Next()) {
					consume(batch->data);
				}
			});
		} else {
			while (auto batch = checked_cursor->Next()) {
				supplied.Append(batch->data);
			}
			validate_equal(supplied, preloaded->Collection());
		}
		if (tuning) {
			report(phase, "supply_work", 0, 0, 0, windowed_capacity ? rows : supplied.Count(),
			       *checked_cursor->metrics());
			plan.collect_metrics = false;
		}
		checked_cursor.reset();
		if (staged_projection) {
			// The ordered full scan above proves the fixture's visible row order against the native table.
			const auto definition = snapshot->Table(table).definition;
			ScanReadPlan staged;
			staged.collect_metrics = true;
			staged.batch_rows = STANDARD_VECTOR_SIZE;
			staged.output_columns = {definition.columns[0].column_id, definition.columns[1].column_id};
			staged.early_columns = {definition.columns[1].column_id};
			for (idx_t pair = 0; pair < projection_predicates.size(); ++pair) {
				const auto &predicate = projection_predicates[pair];
				const auto condition = predicate.empty() ? string("true") : predicate;
				auto mask = RunQuery(writer, "SELECT coalesce((" + condition + "),false) FROM oracle ORDER BY id");
				vector<uint8_t> selected;
				selected.reserve(supplied.Count());
				for (auto &chunk : mask->Collection().Chunks()) {
					for (auto bit : chunk.data[0].ValidValues<bool>()) {
						selected.push_back(bit.GetValue());
					}
				}
				REQUIRE(selected.size() == supplied.Count());
				auto cursor = snapshot->OpenColumnScan(table, 1, staged);
				ColumnDataCollection actual(manager, supplied.Types());
				idx_t offset = 0;
				vector<uint32_t> ordinals;
				while (auto batch = cursor->NextCandidates()) {
					ordinals.clear();
					REQUIRE(batch->row_ordinals.size() <= selected.size() - offset);
					for (auto ordinal : batch->row_ordinals) {
						if (selected[offset++]) {
							ordinals.push_back(ordinal);
						}
					}
					auto result = cursor->ReadSelected(batch->token, ordinals);
					REQUIRE(result.data.size() == ordinals.size());
					if (!ordinals.empty()) {
						actual.Append(result.data);
					}
				}
				REQUIRE(offset == selected.size());
				auto expected = RunQuery(writer, "SELECT id,value FROM oracle WHERE " + condition + " ORDER BY id");
				validate_equal(actual, expected->Collection());
				const auto &metrics = *cursor->metrics();
				REQUIRE(metrics.stages.has_value());
				const auto &stages = *metrics.stages;
				REQUIRE(metrics.base_pages_decoded == stages.early.base_pages_decoded + stages.late.base_pages_decoded);
				REQUIRE(stages.late.delta_pages_decoded == 0);
				if (scan_stages) {
					const auto prefix = phase + "," + std::to_string(pair * 2 + 1) + ",cursor_staged,";
					auto line = prefix + "early,base_pages_decoded," + std::to_string(stages.early.base_pages_decoded) +
					            "\n" + prefix + "late,base_pages_decoded," +
					            std::to_string(stages.late.base_pages_decoded) + "\n" + prefix +
					            "late,empty_selections," + std::to_string(stages.empty_selections) + "\n";
					fs.Write(*scan_stages, line.data(), line.size(), fs.GetFileSize(*scan_stages));
				}
				report(phase, "staged_work", pair * 2 + 1, 0, 0, actual.Count(), metrics);
			}
		}
		if (observed) {
			auto limiter = native->rate_limiter();
			const auto original_rate = limiter->GetBytesPerSecond();
			try {
				for (const bool high : {false, true, true, false}) {
					limiter->SetBytesPerSecond(high ? (int64_t(8) << 30) : original_rate);
					int64_t duration;
					observed->ResetReadWork();
					auto result = run(0, 0, preloaded->Collection(), duration);
					report(phase, high ? "rate_probe_high" : "rate_probe_default", 0, 0, duration, result->RowCount(),
					       {});
				}
			} catch (...) {
				limiter->SetBytesPerSecond(original_rate);
				throw;
			}
			limiter->SetBytesPerSecond(original_rate);
		}
		for (idx_t sample = 0; sample < 5; ++sample) {
			const auto start = std::chrono::steady_clock::now();
			auto cursor = snapshot->OpenColumnScan(table, 1, plan);
			idx_t count = 0;
			int64_t sum = 0;
			while (auto batch = cursor->Next()) {
				count += batch->data.size();
				for (auto entry : batch->data.data[0].Values<int64_t>()) {
					sum += entry.GetValue();
				}
			}
			const auto metrics = cursor->metrics() ? *cursor->metrics() : ScanReadMetrics();
			cursor.reset();
			const auto micros =
			    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
			REQUIRE(count == (windowed_capacity ? rows : preloaded->RowCount()));
			REQUIRE(sum == RunQuery(writer, "SELECT sum(id)::BIGINT FROM oracle")
			                   ->Collection()
			                   .GetValue(0, 0)
			                   .GetValue<int64_t>());
			if (sample) {
				report(phase, "supply", 0, sample - 1, micros, count, metrics);
			}
		}
		for (idx_t query = 0; query < queries.size(); ++query) {
			if (operator_profile && operator_mode != "context" && query != 6) {
				continue;
			}
			CAPTURE(query);
			int64_t ignored;
			auto expected = run(1, query, preloaded->Collection(), ignored);
			for (idx_t path = 0; path < 3; ++path) {
				if (windowed_capacity && path == 2) {
					continue;
				}
				validate_equal(run(path, query, preloaded->Collection(), ignored)->Collection(),
				               expected->Collection());
			}
			if (tuning) {
				Execute(writer, "SET enable_profiling='no_output'");
				if (observed) {
					observed->ResetReadWork();
				}
				auto result = run(0, query, preloaded->Collection(), ignored);
				const auto info = RocksProfile(writer);
				REQUIRE_FALSE(info.empty());
				ScanReadMetrics metrics;
				metrics.base_bytes = RocksCounter(info, "rocks_scan.total.base_bytes");
				metrics.delta_bytes = RocksCounter(info, "rocks_scan.total.delta_bytes");
				metrics.base_pages_decoded = RocksCounter(info, "rocks_scan.total.base_pages_decoded");
				metrics.delta_pages_decoded = RocksCounter(info, "rocks_scan.total.delta_pages_decoded");
				metrics.base_directory_validations = RocksCounter(info, "rocks_scan.total.base_directory_validations");
				metrics.base_directory_entries_examined =
				    RocksCounter(info, "rocks_scan.total.base_directory_entries_examined");
				metrics.base_directory_validation_ns =
				    RocksCounter(info, "rocks_scan.total.base_directory_validation_ns");
				metrics.base_directory_proof_checks =
				    RocksCounter(info, "rocks_scan.total.base_directory_proof_checks");
				metrics.base_directory_proof_entries_compared =
				    RocksCounter(info, "rocks_scan.total.base_directory_proof_entries_compared");
				metrics.base_directory_proof_ns = RocksCounter(info, "rocks_scan.total.base_directory_proof_ns");
				metrics.read_data_ns = RocksCounter(info, "rocks_scan.total.read_data_ns");
				metrics.read_prepare_ns = RocksCounter(info, "rocks_scan.total.read_prepare_ns");
				metrics.read_base_ns = RocksCounter(info, "rocks_scan.total.read_base_ns");
				metrics.read_delta_ns = RocksCounter(info, "rocks_scan.total.read_delta_ns");
				metrics.read_visibility_ns = RocksCounter(info, "rocks_scan.total.read_visibility_ns");
				metrics.read_output_ns = RocksCounter(info, "rocks_scan.total.read_output_ns");
				metrics.read_cleanup_ns = RocksCounter(info, "rocks_scan.total.read_cleanup_ns");
				metrics.output_cells_copied = RocksCounter(info, "rocks_scan.total.output_cells_copied");
				metrics.read_policy_ns = RocksCounter(info, "rocks_scan.total.read_policy_ns");
				metrics.read_manifest_ns = RocksCounter(info, "rocks_scan.total.read_manifest_ns");
				metrics.read_staging_init_ns = RocksCounter(info, "rocks_scan.total.read_staging_init_ns");
				metrics.read_order_init_ns = RocksCounter(info, "rocks_scan.total.read_order_init_ns");
				metrics.read_selection_order_ns = RocksCounter(info, "rocks_scan.total.read_selection_order_ns");
				metrics.read_base_bind_ns = RocksCounter(info, "rocks_scan.total.read_base_bind_ns");
				metrics.read_base_fetch_ns = RocksCounter(info, "rocks_scan.total.read_base_fetch_ns");
				metrics.base_selection_page_probes = RocksCounter(info, "rocks_scan.total.base_selection_page_probes");
				metrics.base_selection_plan_ns = RocksCounter(info, "rocks_scan.total.base_selection_plan_ns");
				metrics.base_payload_read_ns = RocksCounter(info, "rocks_scan.total.base_payload_read_ns");
				metrics.base_io_grant_ns = RocksCounter(info, "rocks_scan.total.base_io_grant_ns");
				metrics.base_payload_file_read_ns = RocksCounter(info, "rocks_scan.total.base_payload_file_read_ns");
				metrics.base_payload_auth_ns = RocksCounter(info, "rocks_scan.total.base_payload_auth_ns");
				metrics.base_decode_ns = RocksCounter(info, "rocks_scan.total.base_decode_ns");
				metrics.base_copy_ns = RocksCounter(info, "rocks_scan.total.base_copy_ns");
				metrics.delta_get_ns = RocksCounter(info, "rocks_scan.total.delta_get_ns");
				metrics.delta_record_decode_ns = RocksCounter(info, "rocks_scan.total.delta_record_decode_ns");
				metrics.delta_index_build_ns = RocksCounter(info, "rocks_scan.total.delta_index_build_ns");
				metrics.delta_positions_ns = RocksCounter(info, "rocks_scan.total.delta_positions_ns");
				metrics.delta_value_decode_ns = RocksCounter(info, "rocks_scan.total.delta_value_decode_ns");
				metrics.delta_scatter_ns = RocksCounter(info, "rocks_scan.total.delta_scatter_ns");
				metrics.delta_position_ordinals_examined =
				    RocksCounter(info, "rocks_scan.total.delta_position_ordinals_examined");
				metrics.delta_position_selects = RocksCounter(info, "rocks_scan.total.delta_position_selects");
				metrics.delta_selection_comparisons =
				    RocksCounter(info, "rocks_scan.total.delta_selection_comparisons");
				metrics.read_manifest_fetch_ns = RocksCounter(info, "rocks_scan.total.read_manifest_fetch_ns");
				metrics.read_coverage_ns = RocksCounter(info, "rocks_scan.total.read_coverage_ns");
				metrics.base_manifest_entries_copied =
				    RocksCounter(info, "rocks_scan.total.base_manifest_entries_copied");
				metrics.base_coverage_pages_examined =
				    RocksCounter(info, "rocks_scan.total.base_coverage_pages_examined");
				metrics.base_coverage_entries_examined =
				    RocksCounter(info, "rocks_scan.total.base_coverage_entries_examined");
				metrics.base_page_cells_copied = RocksCounter(info, "rocks_scan.total.base_page_cells_copied");
				metrics.base_page_cells_reused = RocksCounter(info, "rocks_scan.total.base_page_cells_reused");
				metrics.base_page_cells_decoded_direct =
				    RocksCounter(info, "rocks_scan.total.base_page_cells_decoded_direct");
				metrics.base_scatter_ns = RocksCounter(info, "rocks_scan.total.base_scatter_ns");
				metrics.base_chunks_reused = RocksCounter(info, "rocks_scan.total.base_chunks_reused");
				metrics.base_cells_reused = RocksCounter(info, "rocks_scan.total.base_cells_reused");
				metrics.base_cells_scattered = RocksCounter(info, "rocks_scan.total.base_cells_scattered");
				validate_equal(result->Collection(), expected->Collection());
				report(phase, "rocks_work", query, 0, 0, result->RowCount(), metrics);
				if (scan_stages) {
					const auto prefix =
					    phase + "," + std::to_string(query) + "," + info.at("rocks_scan.read_mode") + ",";
					string lines;
					const auto record = [&](const string &stage, const string &counter) {
						const auto value = RocksCounter(info, "rocks_scan." + stage + "." + counter);
						lines += prefix + stage + "," + counter + "," + std::to_string(value) + "\n";
					};
					for (const auto counter : {"filter_input_rows", "selected_rows", "output_rows"}) {
						record("native", counter);
					}
					for (const auto stage : {"total", "early", "late"}) {
						if (info.find(string("rocks_scan.") + stage + ".base_rows_decoded") == info.end()) {
							continue;
						}
						for (const auto counter :
						     {"base_pages_decoded", "base_rows_decoded", "delta_pages_decoded", "delta_rows_decoded"}) {
							record(stage, counter);
						}
					}
					fs.Write(*scan_stages, lines.data(), lines.size(), fs.GetFileSize(*scan_stages));
					auto timing = prefix + std::to_string(RocksCounter(info, "rocks_scan.native.filter_ns"));
					for (const auto counter : {"full_prepare_ns", "full_publish_ns"}) {
						timing += ",";
						if (info.at("rocks_scan.read_mode") == "full") {
							timing += std::to_string(RocksCounter(info, string("rocks_scan.native.") + counter));
						}
					}
					for (const auto counter :
					     {"predicate_rows", "filter_project_ns", "predicate_source_utf8_checks", "predicate_utf8_ns"}) {
						timing += ",";
						if (info.at("rocks_scan.read_mode") != "pk_lookup") {
							timing += std::to_string(RocksCounter(info, string("rocks_scan.total.") + counter));
						}
					}
					timing += "\n";
					fs.Write(*scan_timing, timing.data(), timing.size(), fs.GetFileSize(*scan_timing));
				}
				report_source(phase, "rocks_sql", query, RocksCounter(info, "rocks_scan.native.output_rows"), info);
				if (operator_profile && query == 6) {
					capture_operators(phase, "rocks_sql", query, ignored);
				}
				Execute(writer, "PRAGMA disable_profiling");
				if (narrow_projection) {
					Execute(writer, "SET enable_profiling='no_output'");
					auto native_result = run(1, query, preloaded->Collection(), ignored);
					validate_equal(native_result->Collection(), expected->Collection());
					idx_t source_rows = 0, source_count = 0;
					for (const auto &node : QueryProfiler::Get(*writer.context).GetTreeMap()) {
						const auto &source = node.second.get().GetOperatorMetrics();
						if (source.operator_type == PhysicalOperatorType::TABLE_SCAN) {
							source_rows += source.elements_returned;
							report_source(phase, "native_sql", query, source.elements_returned, source.GetExtraInfo());
							++source_count;
						}
					}
					REQUIRE(source_count == 1);
					REQUIRE(source_rows == rows);
					report(phase, "native_source_work", query, 0, 0, source_rows, ScanReadMetrics());
					Execute(writer, "PRAGMA disable_profiling");
				}
				if (plans) {
					for (idx_t path : {0, 1}) {
						auto sql = queries[query];
						sql.replace(sql.find("SOURCE"), 6, path == 0 ? "pipeline.main.t" : "oracle");
						auto explain = RunQuery(writer, "EXPLAIN " + sql);
						auto text = phase + ",query=" + std::to_string(query) + ",path=" + std::to_string(path) + "\n";
						for (idx_t row = 0; row < explain->RowCount(); ++row) {
							for (idx_t column = 0; column < explain->ColumnCount(); ++column) {
								text += explain->Collection().GetValue(column, row).ToString() + "\n";
							}
						}
						fs.Write(*plans, text.data(), text.size(), idx_t(plans->GetFileSize()));
					}
				}
			}
			std::array<idx_t, 3> samples {0, 0, 0};
			for (idx_t path : {0, 1, 2, 2, 1, 0, 1, 2, 0, 0, 2, 1}) {
				if (windowed_capacity && path == 2) {
					continue;
				}
				int64_t micros;
				auto result = run(path, query, preloaded->Collection(), micros);
				ScanReadMetrics metrics;
				if (path == 0 && !tuning) {
					const auto info = RocksProfile(writer);
					REQUIRE_FALSE(info.empty());
					metrics.base_bytes = RocksCounter(info, "rocks_scan.total.base_bytes");
					metrics.delta_bytes = RocksCounter(info, "rocks_scan.total.delta_bytes");
					metrics.base_pages_decoded = RocksCounter(info, "rocks_scan.total.base_pages_decoded");
					metrics.delta_pages_decoded = RocksCounter(info, "rocks_scan.total.delta_pages_decoded");
					metrics.base_directory_validations =
					    RocksCounter(info, "rocks_scan.total.base_directory_validations");
					metrics.base_directory_entries_examined =
					    RocksCounter(info, "rocks_scan.total.base_directory_entries_examined");
					metrics.base_directory_validation_ns =
					    RocksCounter(info, "rocks_scan.total.base_directory_validation_ns");
					metrics.base_directory_proof_checks =
					    RocksCounter(info, "rocks_scan.total.base_directory_proof_checks");
					metrics.base_directory_proof_entries_compared =
					    RocksCounter(info, "rocks_scan.total.base_directory_proof_entries_compared");
					metrics.base_directory_proof_ns = RocksCounter(info, "rocks_scan.total.base_directory_proof_ns");
					metrics.read_data_ns = RocksCounter(info, "rocks_scan.total.read_data_ns");
					metrics.base_payload_read_ns = RocksCounter(info, "rocks_scan.total.base_payload_read_ns");
					metrics.base_io_grant_ns = RocksCounter(info, "rocks_scan.total.base_io_grant_ns");
					metrics.base_payload_file_read_ns =
					    RocksCounter(info, "rocks_scan.total.base_payload_file_read_ns");
					metrics.base_payload_auth_ns = RocksCounter(info, "rocks_scan.total.base_payload_auth_ns");
					metrics.base_decode_ns = RocksCounter(info, "rocks_scan.total.base_decode_ns");
					metrics.base_copy_ns = RocksCounter(info, "rocks_scan.total.base_copy_ns");
					metrics.delta_get_ns = RocksCounter(info, "rocks_scan.total.delta_get_ns");
					metrics.delta_record_decode_ns = RocksCounter(info, "rocks_scan.total.delta_record_decode_ns");
					metrics.delta_index_build_ns = RocksCounter(info, "rocks_scan.total.delta_index_build_ns");
					metrics.delta_positions_ns = RocksCounter(info, "rocks_scan.total.delta_positions_ns");
					metrics.delta_value_decode_ns = RocksCounter(info, "rocks_scan.total.delta_value_decode_ns");
					metrics.delta_scatter_ns = RocksCounter(info, "rocks_scan.total.delta_scatter_ns");
					metrics.delta_position_ordinals_examined =
					    RocksCounter(info, "rocks_scan.total.delta_position_ordinals_examined");
					metrics.delta_position_selects = RocksCounter(info, "rocks_scan.total.delta_position_selects");
					metrics.delta_selection_comparisons =
					    RocksCounter(info, "rocks_scan.total.delta_selection_comparisons");
					metrics.read_manifest_fetch_ns = RocksCounter(info, "rocks_scan.total.read_manifest_fetch_ns");
					metrics.read_coverage_ns = RocksCounter(info, "rocks_scan.total.read_coverage_ns");
					metrics.base_manifest_entries_copied =
					    RocksCounter(info, "rocks_scan.total.base_manifest_entries_copied");
					metrics.base_coverage_pages_examined =
					    RocksCounter(info, "rocks_scan.total.base_coverage_pages_examined");
					metrics.base_coverage_entries_examined =
					    RocksCounter(info, "rocks_scan.total.base_coverage_entries_examined");
					metrics.base_page_cells_copied = RocksCounter(info, "rocks_scan.total.base_page_cells_copied");
					metrics.base_page_cells_reused = RocksCounter(info, "rocks_scan.total.base_page_cells_reused");
					metrics.base_page_cells_decoded_direct =
					    RocksCounter(info, "rocks_scan.total.base_page_cells_decoded_direct");
					metrics.base_scatter_ns = RocksCounter(info, "rocks_scan.total.base_scatter_ns");
					metrics.base_chunks_reused = RocksCounter(info, "rocks_scan.total.base_chunks_reused");
					metrics.base_cells_reused = RocksCounter(info, "rocks_scan.total.base_cells_reused");
					metrics.base_cells_scattered = RocksCounter(info, "rocks_scan.total.base_cells_scattered");
				}
				validate_equal(result->Collection(), expected->Collection());
				report(phase,
				       path == 0   ? "rocks_sql"
				       : path == 1 ? "native_sql"
				                   : "preloaded_compute",
				       query, samples[path]++, micros, result->RowCount(), metrics);
			}
			if (cpu_windows) {
				REQUIRE_FALSE(QueryProfiler::Get(*writer.context).IsEnabled());
				constexpr idx_t batch_count = 64;
				idx_t window = 0;
				for (idx_t path : {0, 1, 2, 2, 1, 0}) {
					vector<unique_ptr<SQLStatement>> statements;
					vector<unique_ptr<QueryResult>> results;
					statements.reserve(batch_count);
					results.reserve(batch_count);
					for (idx_t item = 0; item < batch_count; ++item) {
						statements.push_back(prepare_query(path, query, preloaded->Collection()));
					}
					const auto cpu_before = ProcessCPUTimeNs();
					const auto begin = std::chrono::steady_clock::now();
					for (auto &statement : statements) {
						auto result = writer.Query(std::move(statement));
						result->Complete();
						results.push_back(std::move(result));
					}
					const auto wall =
					    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - begin)
					        .count();
					const auto cpu_after = ProcessCPUTimeNs();
					REQUIRE(cpu_after.first >= cpu_before.first);
					REQUIRE(cpu_after.second >= cpu_before.second);
					const auto kernel = cpu_after.first - cpu_before.first;
					const auto user = cpu_after.second - cpu_before.second;
					REQUIRE(kernel + user > 0);
					REQUIRE(wall > 0);
					REQUIRE(results.size() == batch_count);
					for (const auto &result : results) {
						REQUIRE_FALSE(result->HasError());
						validate_equal(result->Collection(), expected->Collection());
					}
					auto line = phase + "," +
					            (path == 0   ? "rocks_sql"
					             : path == 1 ? "native_sql"
					                         : "preloaded_compute") +
					            "," + std::to_string(query) + "," + std::to_string(window++) + "," +
					            std::to_string(batch_count) + "," + std::to_string(rows) + "," +
					            settings->Collection().GetValue(0, 0).ToString() + "," +
					            settings->Collection().GetValue(1, 0).ToString() + "," + std::to_string(wall) + "," +
					            std::to_string(kernel) + "," + std::to_string(user) + "," +
					            std::to_string(kernel + user) + "\n";
					fs.Write(*cpu_proof, line.data(), line.size(), fs.GetFileSize(*cpu_proof));
				}
			}
			measure_concurrent(phase, query, preloaded->Collection(), expected->Collection());
			if (operator_profile && query == 6) {
				for (idx_t path : {1, 2}) {
					Execute(writer, "SET enable_profiling='no_output'");
					auto profiled = run(path, query, preloaded->Collection(), ignored);
					validate_equal(profiled->Collection(), expected->Collection());
					capture_operators(phase, path == 1 ? "native_sql" : "preloaded_compute", query, ignored);
				}
				Execute(writer, "PRAGMA disable_profiling");
			}
		}
		if (target_projection) {
			auto expected = RunQuery(writer, "SELECT value FROM oracle WHERE id=17");
			REQUIRE(expected->RowCount() == 1);
			const auto target = domain->CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(17)));
			REQUIRE(target);
			auto output = fs.OpenFile(proof_path + ".target_projection.csv",
			                          FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
			string header = "kind,sample,duration_us,returned_rows,candidate_rows,output_cells_copied\n";
			fs.Write(*output, header.data(), header.size(), 0);
			for (idx_t sample = 0; sample < 11; ++sample) {
				const bool profile = sample == 10;
				int64_t control_duration = 0;
				auto measure_control = [&] {
					Parser parser(*writer.context);
					parser.ParseQuery("SELECT value FROM pipeline.main.t WHERE value=rpad('17',64,'x')");
					const auto begin = std::chrono::steady_clock::now();
					auto control = writer.Query(std::move(parser.statements[0]));
					control->Complete();
					control_duration =
					    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - begin)
					        .count();
					REQUIRE_FALSE(control->HasError());
					REQUIRE(control->RowCount() == 1);
					REQUIRE(Value::NotDistinctFrom(control->Collection().GetValue(0, 0),
					                               expected->Collection().GetValue(0, 0)));
				};
				if (!profile && sample % 2 == 0) {
					measure_control();
				}
				if (profile) {
					Execute(writer, "SET enable_profiling='no_output'");
				}
				Parser parser(*writer.context);
				parser.ParseQuery("SELECT rowid,value FROM pipeline.main.t WHERE value=rpad('17',64,'x')");
				const auto begin = std::chrono::steady_clock::now();
				auto result = writer.Query(std::move(parser.statements[0]));
				result->Complete();
				const auto duration =
				    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - begin)
				        .count();
				REQUIRE_FALSE(result->HasError());
				REQUIRE(result->RowCount() == 1);
				REQUIRE(result->Collection().Types()[0] == LogicalType::BLOB);
				REQUIRE(result->Collection().Types()[1].EqualsIncludingCollation(expected->Collection().Types()[0]));
				REQUIRE(
				    Value::NotDistinctFrom(result->Collection().GetValue(1, 0), expected->Collection().GetValue(0, 0)));
				REQUIRE(DecodeRowTarget(StringValue::Get(result->Collection().GetValue(0, 0))) == *target);
				if (!profile && sample % 2 != 0) {
					measure_control();
				}
				if (sample < 2) {
					continue;
				}
				string line;
				if (profile) {
					const auto info = RocksProfile(writer);
					line = "work,0,0,1," + std::to_string(RocksCounter(info, "rocks_scan.total.candidate_rows")) + "," +
					       std::to_string(RocksCounter(info, "rocks_scan.total.output_cells_copied")) + "\n";
					Execute(writer, "PRAGMA disable_profiling");
				} else {
					line = "normal," + std::to_string(sample - 2) + "," + std::to_string(duration) + ",1,,\n";
					line += "normal_control," + std::to_string(sample - 2) + "," + std::to_string(control_duration) +
					        ",1,,\n";
				}
				fs.Write(*output, line.data(), line.size(), fs.GetFileSize(*output));
			}
		}
	};
	Execute(writer, tuning ? "PRAGMA disable_profiling" : "SET enable_profiling='no_output'");
	if (analyzed_columns) {
		REQUIRE_FALSE(proof_path.empty());
		auto output = fs.OpenFile(proof_path + ".analyzed_columns.csv",
		                          FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		string header = "phase,estimated_rows,has_max_rows,max_rows,has_bounds,minimum,maximum,analyze_ns\n";
		fs.Write(*output, header.data(), header.size(), 0);
		auto observe = [&](const string &phase, uint64_t analyze_ns) {
			writer.BeginTransaction();
			auto &catalog = Catalog::GetCatalog(*writer.context, "pipeline").Cast<RocksCatalog>();
			auto &transaction = catalog.TransactionFor(*writer.context);
			auto &storage = transaction.Storage();
			const auto schema = *storage.CatalogName(0, "main");
			auto entry = catalog.Table(transaction, catalog.Schema(transaction, schema), table);
			unique_ptr<FunctionData> binding;
			auto function = entry->GetScanFunction(*writer.context, binding);
			auto cardinality = function.cardinality(*writer.context, binding.get());
			auto statistics = function.statistics(*writer.context, binding.get(), 0);
			REQUIRE(cardinality);
			REQUIRE(cardinality->has_estimated_cardinality);
			REQUIRE(cardinality->estimated_cardinality == rows);
			const bool bounds = statistics && NumericStats::HasMinMax(*statistics);
			auto line = phase + "," + std::to_string(cardinality->estimated_cardinality) + "," +
			            std::to_string(cardinality->has_max_cardinality) + "," +
			            (cardinality->has_max_cardinality ? std::to_string(cardinality->max_cardinality) : "") + "," +
			            std::to_string(bounds) + "," + (bounds ? NumericStats::Min(*statistics).ToString() : "") + "," +
			            (bounds ? NumericStats::Max(*statistics).ToString() : "") + "," + std::to_string(analyze_ns) +
			            "\n";
			fs.Write(*output, line.data(), line.size(), fs.GetFileSize(*output));
			writer.Rollback();
			return bounds;
		};
		REQUIRE_FALSE(observe("without_analyzed_columns", 0));
		measure("without_analyzed_columns");
		const auto begin = std::chrono::steady_clock::now();
		domain->Analyze(table, 1);
		const auto elapsed =
		    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - begin).count();
		REQUIRE(observe("with_analyzed_columns", elapsed));
		measure("with_analyzed_columns");
		output->Sync();
	} else {
		measure("clean");
	}
	if (hash_counters) {
		auto output = fs.OpenFile(proof_path + ".sha256_provider.csv",
		                          FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		auto text = string("provider,scope,calls,bytes,copy_chunk_bytes,object_stack_bytes\n") + sha256_provider +
		            ",through_measure," + std::to_string(hash_counters->calls.load()) + "," +
		            std::to_string(hash_counters->bytes.load()) + ",4096,4096\n";
		fs.Write(*output, text.data(), text.size(), 0);
		output->Sync();
	}
	if (predicate_validation) {
		auto expected =
		    RunQuery(writer, "SELECT id,value FROM oracle WHERE value>='0' AND value<=repeat('z',80) ORDER BY id");
		auto output = fs.OpenFile(proof_path + ".predicate_validation.csv",
		                          FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		string header = "kind,sample,duration_us,rows,utf8_checks,null_checks,pages_considered,predicate_evaluations\n";
		fs.Write(*output, header.data(), header.size(), 0);
		for (idx_t sample = 0; sample < 11; ++sample) {
			const bool profile = sample == 10;
			ScanReadPlan plan;
			plan.output_columns = {1, 2};
			plan.collect_metrics = profile;
			plan.predicates = {{2, PredicateOperator::GREATER_OR_EQUAL, Value("0")},
			                   {2, PredicateOperator::LESS_OR_EQUAL, Value(string(80, 'z'))}};
			ColumnDataCollection actual(manager, expected->Collection().Types());
			const auto begin = std::chrono::steady_clock::now();
			auto snapshot = domain->CaptureSnapshot();
			auto cursor = snapshot->OpenColumnScan(table, 1, plan);
			while (auto batch = cursor->Next()) {
				actual.Append(batch->data);
			}
			const auto metrics = profile ? *cursor->metrics() : ScanReadMetrics {};
			cursor.reset();
			snapshot.reset();
			const auto duration =
			    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - begin).count();
			validate_equal(actual, expected->Collection());
			if (sample < 2) {
				continue;
			}
			string line =
			    string(profile ? "work,0,0,"
			                   : "normal," + std::to_string(sample - 2) + "," + std::to_string(duration) + ",") +
			    std::to_string(actual.Count()) + ",";
			if (profile) {
				line += std::to_string(metrics.predicate_source_utf8_checks) + "," +
				        std::to_string(metrics.predicate_source_null_checks) + "," +
				        std::to_string(metrics.pages_considered) + "," + std::to_string(metrics.predicate_evaluations);
			} else {
				line += ",,,";
			}
			line += "\n";
			fs.Write(*output, line.data(), line.size(), fs.GetFileSize(*output));
		}
	}
	if (narrow_projection) {
		if (windowed_capacity) {
			check_windowed_sql(old_reader, "old_after");
			window_oracle->Commit();
		} else {
			validate_equal(RunQuery(old_reader, "SELECT id,value FROM pipeline.main.t ORDER BY id")->Collection(),
			               original->Collection());
		}
		old_reader.Commit();
		REQUIRE(native->stats().active_iterators == 0);
		REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
		if (windowed_capacity) {
			Execute(writer, "COPY (SELECT * FROM pragma_storage_info('oracle')) TO " +
			                    SQLString::ToString(proof_path + ".native_storage.csv") + " (FORMAT CSV, HEADER)");
		}
		return;
	}
	for (auto target : {string("pipeline.main.t"), string("oracle")}) {
		Execute(writer, "UPDATE " + target + " SET value='sparse' WHERE id%4096=0");
	}
	measure("sparse");
	if (operator_profile) {
		validate_equal(RunQuery(old_reader, "SELECT id,value FROM pipeline.main.t ORDER BY id")->Collection(),
		               original->Collection());
		old_reader.Commit();
		REQUIRE(native->stats().active_iterators == 0);
		REQUIRE(native->stats().active_merges == 0);
		REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
		return;
	}
	for (idx_t first = 0; first < rows; first += batch_rows) {
		for (auto target : {string("pipeline.main.t"), string("oracle")}) {
			Execute(writer, "UPDATE " + target + " SET value='dense' WHERE id%2=0 AND id>=" + std::to_string(first) +
			                    " AND id<" + std::to_string(first + batch_rows));
		}
	}
	measure("dense");
	for (idx_t round = 0; round < 4; ++round) {
		const auto before = domain->Metrics().write_attempts;
		const auto value = round == 3 ? string("hot") : "hot" + std::to_string(round);
		for (auto target : {string("pipeline.main.t"), string("oracle")}) {
			Execute(writer, "UPDATE " + target + " SET value=" + SQLString::ToString(value) + " WHERE id<8192");
		}
		REQUIRE(domain->Metrics().write_attempts > before);
	}
	for (auto target : {string("pipeline.main.t"), string("oracle")}) {
		Execute(writer, "DELETE FROM " + target + " WHERE id%4096=1");
	}
	measure("hot_deleted");
	unique_ptr<FileHandle> maintenance;
	if (maintenance_profile) {
		REQUIRE_FALSE(proof_path.empty());
		maintenance = fs.OpenFile(proof_path + ".maintenance.csv",
		                          FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		string header = "group,input_rows,output_rows,stage_ns,prepare_ns,commit_ns,process_cpu_ns,wal_ns,memtable_ns,"
		                "delay_ns,scheduling_ns,pre_post_ns,write_thread_wait_ns,db_mutex_ns,db_condition_ns,"
		                "io_write_ns,io_fsync_ns,io_bytes_written,limited_bytes,limited_requests\n";
		fs.Write(*maintenance, header.data(), header.size(), 0);
	}
	for (auto group : domain->CaptureSnapshot()->RowGroups(table, 1)) {
		auto rewrite = domain->Begin();
		rewrite->BeginStatement();
		const auto stage_start = std::chrono::steady_clock::now();
		const auto compact =
		    rewrite->StageCompaction(table, 1, group, CompactionOptions {CompactionMode::kRewriteRows});
		rewrite->FinishStatement();
		const auto stage_end = std::chrono::steady_clock::now();
		if (maintenance_profile) {
			auto prepared = rewrite->PrepareCommit();
			const auto prepare_end = std::chrono::steady_clock::now();
			struct RestorePerf {
				rocksdb::PerfLevel level;
				~RestorePerf() {
					rocksdb::SetPerfLevel(level);
				}
			} restore {rocksdb::GetPerfLevel()};
			rocksdb::SetPerfLevel(rocksdb::kEnableTime);
			rocksdb::get_perf_context()->Reset();
			rocksdb::get_iostats_context()->Reset();
			const auto before = native->stats();
			const auto cpu = ProcessCPUTimeNs();
			const auto begin = std::chrono::steady_clock::now();
			const auto outcome = rewrite->Commit(*prepared);
			const auto end = std::chrono::steady_clock::now();
			const auto cpu_after = ProcessCPUTimeNs();
			const auto after = native->stats();
			const auto &perf = *rocksdb::get_perf_context();
			const auto &io = *rocksdb::get_iostats_context();
			const auto ns = [](const auto &first, const auto &last) {
				return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(last - first).count());
			};
			string line = std::to_string(group) + "," + std::to_string(compact.input_rows) + "," +
			              std::to_string(compact.output_rows);
			for (const auto value :
			     {ns(stage_start, stage_end), ns(stage_end, prepare_end), ns(begin, end),
			      cpu_after.first + cpu_after.second - cpu.first - cpu.second, perf.write_wal_time,
			      perf.write_memtable_time, perf.write_delay_time, perf.write_scheduling_flushes_compactions_time,
			      perf.write_pre_and_post_process_time, perf.write_thread_wait_nanos, perf.db_mutex_lock_nanos,
			      perf.db_condition_wait_nanos, io.write_nanos, io.fsync_nanos, io.bytes_written,
			      after.rate_limited_bytes - before.rate_limited_bytes,
			      after.rate_limited_requests - before.rate_limited_requests}) {
				line += "," + std::to_string(value);
			}
			line += "\n";
			fs.Write(*maintenance, line.data(), line.size(), fs.GetFileSize(*maintenance));
			maintenance->Sync();
			ValidateCommitOutcome(outcome);
			REQUIRE(outcome.state == CommitState::COMMITTED);
		} else {
			REQUIRE(Commit(*rewrite).state == CommitState::COMMITTED);
		}
	}
	measure("rewritten");
	validate_equal(RunQuery(old_reader, "SELECT id,value FROM pipeline.main.t ORDER BY id")->Collection(),
	               original->Collection());
	old_reader.Commit();
	for (idx_t step = 0; step < 8; ++step) {
		domain->Reclaim(64);
	}
	Execute(writer, "SET debug_enable_cbo=true");
	for (const auto &sql : queries) {
		auto rocks = sql, native_sql = sql;
		rocks.replace(rocks.find("SOURCE"), 6, "pipeline.main.t");
		native_sql.replace(native_sql.find("SOURCE"), 6, "oracle");
		validate_equal(RunQuery(writer, rocks)->Collection(), RunQuery(writer, native_sql)->Collection());
	}
	Execute(writer, "SET debug_enable_cbo=false");
	REQUIRE(native->stats().active_iterators == 0);
	REQUIRE(native->stats().active_merges == 0);
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
}

TEST_CASE("SQL scans native catalog tablets across persistence and old snapshots", "[rocks_sql_multitablet]") {
	const auto tuning = FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_MULTITABLET");
	REQUIRE((tuning.empty() || tuning == "smoke" || tuning == "default"));
	const idx_t extra_rows = tuning.empty() ? 0 : tuning == "smoke" ? 128 : 524288 + 8192 - 2;
	const idx_t total_rows = 4 + 2 * extra_rows;
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	const auto native_path = tuning.empty() ? string() : TestCreatePath("multitablet-native.duckdb");
	DuckDB db(tuning.empty() ? nullptr : native_path.c_str(), &config);
	Connection writer(db);
	auto old_reader = make_uniq<Connection>(db);
	Execute(writer,
	        "LOAD " + SQLString::ToString(TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension"));
	if (!tuning.empty()) {
		auto extension = CreateRocksStorageExtension();
		extension->attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &context, AttachedDatabase &attached,
		                       const string &, AttachInfo &attach, AttachOptions &) -> unique_ptr<Catalog> {
			rocks_storage::StorageOptions options;
			options.base.compress_pages = true;
			auto domain = make_shared_ptr<StorageDomain>(FileSystem::GetFileSystem(*context.db),
			                                             BufferManager::GetBufferManager(*context.db), attach.path, 1,
			                                             options, NativeDeltaOptions {});
			return make_uniq<RocksCatalog>(attached, std::move(domain), attach.path);
		};
		StorageExtension::Register(DBConfig::GetConfig(*db.instance), "rocks_multitablet_test", extension);
	}
	const auto root = TestCreatePath("sql-multitablet");
	const auto attach = "ATTACH " + SQLString::ToString(root) + " AS multi (TYPE " +
	                    string(tuning.empty() ? "rocksdb" : "rocks_multitablet_test") + ")";
	Execute(writer, attach);
	Execute(writer, "CREATE TABLE multi.main.t(id BIGINT PRIMARY KEY,value VARCHAR)");
	Execute(writer, "CREATE TABLE oracle(id BIGINT PRIMARY KEY,value VARCHAR)");
	Execute(writer, "INSERT INTO oracle VALUES (1,rpad('alpha',64,'x')),(2,NULL),"
	                "(3,rpad('alpha',64,'x')),(4,rpad('zeta',64,'x'))");
	const string alpha = "alpha" + string(59, 'x'), zeta = "zeta" + string(60, 'x');
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	shared_ptr<StorageDomain> domain;
	TableId table;
	{
		writer.BeginTransaction();
		auto &catalog = Catalog::GetCatalog(*writer.context, "multi").Cast<RocksCatalog>();
		domain = catalog.Domain();
		auto &native = catalog.TransactionFor(*writer.context);
		native.SetReadWrite();
		auto &storage = native.Storage();
		storage.BeginStatement();
		table = ReplaceEmptyTableTablets(storage, {1, 2});
		for (TabletId tablet : {TabletId(1), TabletId(2)}) {
			DataChunk rows;
			rows.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR});
			{
				auto keys = FlatVector::Writer<int64_t>(rows.data[0], 2);
				keys.WriteValue(int64_t(tablet * 2 - 1));
				keys.WriteValue(int64_t(tablet * 2));
			}
			{
				auto values = FlatVector::Writer<string_t>(rows.data[1], 2);
				values.WriteValue(string_t(alpha.data(), uint32_t(alpha.size())));
				if (tablet == 1) {
					values.WriteNull();
				} else {
					values.WriteValue(string_t(zeta.data(), uint32_t(zeta.size())));
				}
			}
			storage.Stage(table, tablet, MutationKind::INSERT, rows, test_support::BOTH);
		}
		storage.FinishStatement();
		writer.Commit();
	}
	auto verify = [&](Connection &connection) {
		for (const auto &query : {"SELECT id,value FROM SOURCE ORDER BY id",
		                          "SELECT value,count(*),sum(id) FROM SOURCE GROUP BY value ORDER BY value NULLS FIRST",
		                          "SELECT id,value FROM SOURCE WHERE value IS NULL OR value LIKE 'alpha%' ORDER BY id",
		                          "SELECT id,value FROM SOURCE WHERE value LIKE '3%' ORDER BY id"}) {
			string expected_sql(query), actual_sql(query);
			expected_sql.replace(expected_sql.find("SOURCE"), 6, "oracle");
			actual_sql.replace(actual_sql.find("SOURCE"), 6, "multi.main.t");
			auto expected = RunQuery(connection, expected_sql);
			auto actual = RunQuery(connection, actual_sql);
			REQUIRE(actual->ColumnCount() == expected->ColumnCount());
			for (idx_t column = 0; column < actual->ColumnCount(); ++column) {
				REQUIRE(actual->GetTypes()[column].EqualsIncludingCollation(expected->GetTypes()[column]));
			}
			string error;
			REQUIRE(ColumnDataCollection::ResultEquals(actual->Collection(), expected->Collection(), error, true));
		}
	};
	for (TabletId tablet : {TabletId(1), TabletId(2)}) {
		REQUIRE(domain->CaptureSnapshot()->RowGroups(table, tablet) == vector<RowGroupId> {1});
	}
	if (!tuning.empty()) {
		for (TabletId tablet : {TabletId(1), TabletId(2)}) {
			for (idx_t offset = 0; offset < extra_rows; offset += 8192) {
				const auto first = 1000 + (tablet - 1) * extra_rows + offset;
				const auto count = MinValue<idx_t>(8192, extra_rows - offset);
				const auto select = "SELECT i,CASE WHEN i%19=0 THEN NULL ELSE rpad(i::VARCHAR,64,'x') END FROM range(" +
				                    std::to_string(first) + "," + std::to_string(first + count) + ") r(i)";
				auto input = RunQuery(writer, select);
				auto insert = domain->Begin();
				insert->BeginStatement();
				while (auto chunk = input->Fetch()) {
					insert->Stage(table, tablet, MutationKind::INSERT, *chunk, test_support::BOTH);
				}
				insert->FinishStatement();
				REQUIRE(test_support::Commit(*insert).state == CommitState::COMMITTED);
				Execute(writer, "INSERT INTO oracle " + select);
			}
		}
		Execute(writer, "CHECKPOINT");
		for (TabletId tablet : {TabletId(1), TabletId(2)}) {
			REQUIRE(domain->CaptureSnapshot()->RowGroups(table, tablet).size() == (tuning == "default" ? 2 : 1));
		}
	}
	verify(writer);
	old_reader->BeginTransaction();
	verify(*old_reader);
	for (TabletId tablet : {TabletId(1), TabletId(2)}) {
		test_support::FlushBase(*domain, table, tablet);
	}
	REQUIRE(domain->CaptureSnapshot()->GetPendingBaseBytes() == 0);
	verify(writer);
	verify(*old_reader);
	const auto proof_path = FileSystem::GetEnvVariable("DUCKDB_ROCKS_BASE_SCALE_PROOF");
	unique_ptr<FileHandle> timing, profiling, plans, geometry, configuration;
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto append = [&](FileHandle &file, string text) {
		fs.Write(file, text.data(), text.size(), file.GetFileSize());
	};
	if (!tuning.empty()) {
		REQUIRE_FALSE(proof_path.empty());
		auto open = [&](const string &suffix, const string &header) {
			auto file =
			    fs.OpenFile(proof_path + suffix, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
			append(*file, header);
			return file;
		};
		timing = open(".multitablet.timing.csv", "phase,path,query,sample,duration_ns,result_rows\n");
		profiling = open(".multitablet.profile.csv", "phase,path,query,node,operator_type,metric,value\n");
		plans = open(".multitablet.plans.txt", "");
		geometry = open(".multitablet.geometry.csv", "tablet,row_group,object_id,file_bytes\n");
		configuration = open(".multitablet.config.csv", "setting,value\n");
		for (const auto &setting : {"threads", "async_threads", "debug_enable_cbo", "memory_limit"}) {
			auto value = RunQuery(writer, "SELECT current_setting('" + string(setting) + "')");
			append(*configuration, string(setting) + "," + value->Collection().GetValue(0, 0).ToString() + "\n");
		}
		append(*configuration, "rows," + std::to_string(total_rows) + "\nbase_worker_enabled,0\nbase_compress,1\n");
		auto view = domain->CaptureSnapshot();
		std::map<ObjectId, TabletId> owners;
		for (TabletId tablet : {TabletId(1), TabletId(2)}) {
			for (auto group : view->RowGroups(table, tablet)) {
				const auto files = view->BaseFiles(table, tablet, group);
				REQUIRE(files.size() == 1);
				const auto &file = files.front();
				const auto found = owners.emplace(file.object_id, tablet);
				REQUIRE(found.first->second == tablet);
				auto physical = fs.OpenFile(fs.JoinPath(root, file.relative_locator), FileFlags::FILE_FLAGS_READ);
				REQUIRE(physical->GetFileSize() == int64_t(file.file_size));
				append(*geometry, std::to_string(tablet) + "," + std::to_string(group) + "," +
				                      std::to_string(file.object_id) + "," + std::to_string(file.file_size) + "\n");
			}
		}
		REQUIRE(owners.size() == 2);
	}
	auto measure = [&](const string &phase, idx_t expected_rows) {
		if (tuning.empty()) {
			return;
		}
		const vector<string> queries {
		    "SELECT count(*),sum(id),sum(length(value)) FROM SOURCE",
		    "SELECT count(*),sum(id),sum(length(value)) FROM SOURCE WHERE value>='100' AND value<'200'",
		    "SELECT count(*),sum(id),sum(length(value)) FROM SOURCE WHERE value IS NULL OR (value LIKE '3%' AND "
		    "length(value)>8)",
		    "SELECT coalesce(substr(value,1,1),'NULL') k,count(*),sum(id) FROM SOURCE GROUP BY k ORDER BY k"};
		auto verify_result = [&](auto &actual, auto &expected) {
			REQUIRE(actual.ColumnCount() == expected.ColumnCount());
			for (idx_t column = 0; column < actual.ColumnCount(); ++column) {
				REQUIRE(actual.GetTypes()[column].EqualsIncludingCollation(expected.GetTypes()[column]));
			}
			string error;
			REQUIRE(ColumnDataCollection::ResultEquals(actual.Collection(), expected.Collection(), error, true));
		};
		for (idx_t query = 0; query < queries.size(); ++query) {
			vector<string> sql;
			for (const string &target : {string("multi.main.t"), string("oracle")}) {
				auto text = queries[query];
				text.replace(text.find("SOURCE"), 6, target);
				sql.push_back(std::move(text));
			}
			auto expected = RunQuery(writer, sql[1]);
			for (const auto &text : sql) {
				auto warm = RunQuery(writer, text);
				verify_result(*warm, *expected);
			}
			idx_t samples[2] {0, 0};
			for (const idx_t path : {0, 1, 1, 0, 1, 0, 0, 1}) {
				const auto begin = std::chrono::steady_clock::now();
				auto result = RunQuery(writer, sql[path]);
				const auto ns =
				    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - begin)
				        .count();
				verify_result(*result, *expected);
				append(*timing, phase + "," + (path ? "native" : "rocks") + "," + std::to_string(query) + "," +
				                    std::to_string(samples[path]++) + "," + std::to_string(ns) + "," +
				                    std::to_string(result->RowCount()) + "\n");
			}
			for (idx_t path = 0; path < 2; ++path) {
				Execute(writer, "SET enable_profiling='no_output'");
				auto result = RunQuery(writer, sql[path]);
				verify_result(*result, *expected);
				idx_t node_id = 0, source_count = 0, source_rows = 0;
				for (const auto &node : QueryProfiler::Get(*writer.context).GetTreeMap()) {
					const auto &metrics = node.second.get().GetOperatorMetrics();
					const auto prefix = phase + "," + (path ? "native" : "rocks") + "," + std::to_string(query) + "," +
					                    std::to_string(node_id++) + "," +
					                    std::to_string(uint32_t(metrics.operator_type)) + ",";
					append(*profiling,
					       prefix + "operator_time_ns," + std::to_string(uint64_t(metrics.time * 1000000000)) + "\n");
					append(*profiling, prefix + "operator_rows," + std::to_string(metrics.elements_returned) + "\n");
					append(*profiling, prefix + "operator_rows_scanned," + std::to_string(metrics.rows_scanned) + "\n");
					if (metrics.operator_type == PhysicalOperatorType::TABLE_SCAN) {
						++source_count;
						source_rows += metrics.elements_returned;
					}
					for (const auto &entry : metrics.GetExtraInfo()) {
						if (entry.first.find("rocks_scan.total.") == 0 ||
						    entry.first == "table_scan.profile.producing_threads" ||
						    entry.first == "table_scan.profile.peak_calls") {
							append(*profiling, prefix + entry.first + "," + entry.second + "\n");
						}
					}
				}
				REQUIRE(source_count == 1);
				if (query == 0 || query == 3) {
					REQUIRE(source_rows == expected_rows);
				} else {
					REQUIRE(source_rows <= expected_rows);
				}
				Execute(writer, "PRAGMA disable_profiling");
				auto explain = RunQuery(writer, "EXPLAIN " + sql[path]);
				string text = phase + ",query=" + std::to_string(query) + ",path=" + std::to_string(path) + "\n";
				for (idx_t row = 0; row < explain->RowCount(); ++row) {
					text += explain->Collection().GetValue(1, row).ToString() + "\n";
				}
				append(*plans, text);
			}
		}
		timing->Sync();
		profiling->Sync();
		plans->Sync();
	};
	measure("clean", total_rows);
	{
		auto rejected = writer.Query("UPDATE multi.main.t SET id=CASE WHEN id=3 THEN NULL ELSE id+100 END "
		                             "WHERE id IN (1,3)");
		rejected->Complete();
		REQUIRE(rejected->HasError());
		INFO(rejected->GetError());
		REQUIRE(StringUtil::Lower(rejected->GetError()).find("null") != string::npos);
	}
	verify(writer);
	verify(*old_reader);
	REQUIRE(domain->CaptureSnapshot()->GetPendingBaseBytes() == 0);
	Execute(writer, "BEGIN");
	Execute(writer, "UPDATE multi.main.t SET value=rpad('hot',64,'x') WHERE id=3");
	{
		auto own = RunQuery(writer, "SELECT value FROM multi.main.t WHERE id=3");
		REQUIRE(own->RowCount() == 1);
		REQUIRE(own->Collection().GetValue(0, 0).GetValue<string>() == "hot" + string(61, 'x'));
	}
	Execute(writer, "UPDATE multi.main.t SET value=rpad(id::VARCHAR,64,'y') WHERE id IN (1,3)");
	Execute(writer, "UPDATE multi.main.t SET id=id+10 WHERE id IN (2,4)");
	Execute(writer, "DELETE FROM multi.main.t WHERE id IN (1,14)");
	Execute(writer, "COMMIT");
	Execute(writer, "BEGIN");
	Execute(writer, "UPDATE oracle SET value=rpad('hot',64,'x') WHERE id=3");
	Execute(writer, "UPDATE oracle SET value=rpad(id::VARCHAR,64,'y') WHERE id IN (1,3)");
	Execute(writer, "UPDATE oracle SET id=id+10 WHERE id IN (2,4)");
	Execute(writer, "DELETE FROM oracle WHERE id IN (1,14)");
	Execute(writer, "COMMIT");
	verify(writer);
	verify(*old_reader);
	measure("changed", total_rows - 2);
	old_reader->Rollback();
	old_reader.reset();
	verify(writer);
	domain.reset();
	Execute(writer, "DETACH multi");
	Execute(writer, attach);
	verify(writer);
}
