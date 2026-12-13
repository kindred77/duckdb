#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/execution/execution_context.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/operator/scan/physical_table_scan.hpp"
#include "duckdb/parallel/thread_context.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/query_profiler.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>

using namespace duckdb;

namespace {
struct ProfileSourceGlobal : GlobalTableFunctionState {
	idx_t MaxThreads() const override {
		return 2;
	}
	std::atomic<idx_t> next {0};
	std::mutex gate;
	std::condition_variable ready;
	idx_t arrivals = 0;
};

unique_ptr<FunctionData> ProfileSourceBind(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &types,
                                           vector<Identifier> &names) {
	types.push_back(LogicalType::BIGINT);
	names.emplace_back("i");
	return make_uniq<TableFunctionData>();
}

unique_ptr<GlobalTableFunctionState> ProfileSourceInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<ProfileSourceGlobal>();
}

void ProfileSourceScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &global = input.global_state->Cast<ProfileSourceGlobal>();
	const auto value = global.next.fetch_add(1);
	if (value >= 2) {
		output.SetChildCardinality(0);
		return;
	}
	{
		std::unique_lock<std::mutex> lock(global.gate);
		++global.arrivals;
		global.ready.notify_all();
		if (!global.ready.wait_for(lock, std::chrono::seconds(2), [&] { return global.arrivals == 2; })) {
			throw InternalException("Parallel source test did not receive both workers");
		}
	}
	FlatVector::Writer<int64_t>(output.data[0], 1).WriteValue(int64_t(value));
}

void ProfileSourceEmpty(ClientContext &, TableFunctionInput &, DataChunk &output) {
	output.SetChildCardinality(0);
}

void RegisterProfileSources(DuckDB &db) {
	ExtensionLoader loader(*db.instance, "source_thread_profile_test");
	loader.RegisterFunction(
	    TableFunction("source_profile_two", {}, ProfileSourceScan, ProfileSourceBind, ProfileSourceInit));
}

InsertionOrderPreservingMap<string> SourceInfo(Connection &connection) {
	InsertionOrderPreservingMap<string> result;
	idx_t found = 0;
	for (const auto &entry : QueryProfiler::Get(*connection.context).GetTreeMap()) {
		const auto &info = entry.second.get().GetOperatorMetrics();
		if (info.operator_type == PhysicalOperatorType::TABLE_SCAN) {
			result = info.GetExtraInfo();
			++found;
		}
	}
	REQUIRE(found == 1);
	return result;
}

uint64_t Counter(const InsertionOrderPreservingMap<string> &info, const string &name) {
	INFO(name);
	const auto value = info.find(name);
	REQUIRE(value != info.end());
	return std::stoull(value->second);
}
} // namespace

TEST_CASE("Source profiling counts actual producing workers and repeated flushes once", "[source_thread_profile]") {
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(4));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB db(nullptr, &config);
	Connection connection(db);
	RegisterProfileSources(db);
	REQUIRE_NO_FAIL(connection.Query("SET enable_profiling='no_output'"));
	for (idx_t run = 0; run < 2; ++run) {
		auto rows = connection.Query("SELECT sum(i),count(*) FROM source_profile_two()");
		REQUIRE_NO_FAIL(*rows);
		REQUIRE(rows->Collection().GetValue(0, 0).GetValue<int64_t>() == 1);
		REQUIRE(rows->Collection().GetValue(1, 0).GetValue<int64_t>() == 2);
		const auto info = SourceInfo(connection);
		REQUIRE(info.find("table_scan.profile.status") != info.end());
		REQUIRE(info.at("table_scan.profile.status") == "enabled");
		REQUIRE(info.at("table_scan.profile.backend_max_threads") == "2");
		REQUIRE(Counter(info, "table_scan.profile.instances") == 1);
		REQUIRE(Counter(info, "table_scan.profile.entered_threads") == 2);
		REQUIRE(Counter(info, "table_scan.profile.producing_threads") == 2);
		REQUIRE(Counter(info, "table_scan.profile.peak_calls") == 2);
		REQUIRE(Counter(info, "table_scan.profile.entered_threads_truncated") == 0);
		REQUIRE(Counter(info, "table_scan.profile.producing_threads_truncated") == 0);
		REQUIRE(Counter(info, "table_scan.profile.tracking_bytes_sum") > 0);
		REQUIRE(Counter(info, "table_scan.profile.tracking_bytes_sum") <= 1024);
		REQUIRE(SourceInfo(connection) == info);
	}
	REQUIRE_NO_FAIL(connection.Query("PRAGMA disable_profiling"));
	const auto before = OperatorMetrics::CreateCounterSource();
	REQUIRE_NO_FAIL(connection.Query("SELECT sum(i) FROM source_profile_two()"));
	const auto after = OperatorMetrics::CreateCounterSource();
	REQUIRE(after == before + 1);
}

TEST_CASE("Source profiling marks optional memory denial as unmeasured", "[source_thread_profile_budget]") {
	DuckDB db(nullptr);
	Connection connection(db);
	REQUIRE_NO_FAIL(connection.Query("SET enable_profiling='no_output'"));
	auto &context = *connection.context;
	REQUIRE(QueryProfiler::Get(context).IsEnabled());
	PhysicalPlan plan(Allocator::DefaultAllocator());
	TableFunction function("source_profile_empty", {}, ProfileSourceEmpty, ProfileSourceBind);
	function.get_metrics = [](TableFunctionGetMetricsInput &input) {
		input.operator_metrics.AddExtraInfo("backend.preserved", "yes");
	};
	auto &scan = plan.Make<PhysicalTableScan>(vector<LogicalType> {LogicalType::BIGINT}, BoundTableFunction(function),
	                                          cow_ptr<FunctionData>(), vector<LogicalType> {LogicalType::BIGINT},
	                                          vector<ColumnIndex> {ColumnIndex(0)}, vector<idx_t> {},
	                                          vector<string> {"i"}, unique_ptr<TableFilterSet>(), idx_t(1),
	                                          ExtraOperatorInfo {}, vector<Value> {}, virtual_column_map_t {})
	                 .Cast<PhysicalTableScan>();
	ThreadContext thread(context);
	ExecutionContext execution(context, thread, nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto original_limit = manager.GetMaxMemory();
	manager.SetMemoryLimit(0);
	REQUIRE(manager.GetMaxMemory() == 0);
	auto global = scan.GetGlobalSourceState(context);
	auto local = scan.GetLocalSourceState(execution, *global);
	OperatorMetrics metrics;
	scan.GetMetrics(context, *global, *local, metrics);
	manager.SetMemoryLimit(original_limit);
	const auto &info = metrics.GetExtraInfo();
	REQUIRE(info.at("backend.preserved") == "yes");
	REQUIRE(info.find("table_scan.profile.status") != info.end());
	REQUIRE(info.at("table_scan.profile.status") == "budget_unavailable");
	REQUIRE(info.find("table_scan.profile.instances") == info.end());
	REQUIRE(info.find("table_scan.profile.producing_threads") == info.end());
}
