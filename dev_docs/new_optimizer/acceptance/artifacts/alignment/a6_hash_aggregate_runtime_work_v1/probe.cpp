#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/execution/native_physical_plan_builder.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/storage/statistics/distinct_statistics.hpp"
#include "duckdb/function/aggregate/distributive_functions.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/optimizer/cbo/native_plan_selection.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/parsed_data/create_aggregate_function_info.hpp"
#include "duckdb/planner/planner.hpp"

#include <atomic>
#include <iostream>

using namespace duckdb;

namespace {
std::atomic<idx_t> initializes {0};
std::atomic<idx_t> combines {0};
std::atomic<idx_t> finalizes {0};
aggregate_initialize_t count_init;
aggregate_combine_t count_combine;
aggregate_finalize_t count_finalize;

void Initialize(AggregateStateInput &input, data_ptr_t *states, idx_t count) {
	initializes.fetch_add(count, std::memory_order_relaxed);
	count_init(input, states, count);
}

void Combine(Vector &source, Vector &target, AggregateInputData &input, idx_t count) {
	combines.fetch_add(count, std::memory_order_relaxed);
	count_combine(source, target, input, count);
}

void Finalize(Vector &state, AggregateFinalizeInputData &input, Vector &result, idx_t count, idx_t offset) {
	finalizes.fetch_add(count, std::memory_order_relaxed);
	count_finalize(state, input, result, count, offset);
}

void RegisterCount(Connection &con) {
	auto function = CountStarFun::GetFunction();
	function.SetName("observed_count");
	count_init = function.GetStateInitCallback();
	count_combine = function.GetStateCombineCallback();
	count_finalize = function.GetStateFinalizeCallback();
	if (!count_init || !count_combine || !count_finalize) {
		throw InternalException("Missing count state callback");
	}
	function.SetStateInitCallback(Initialize);
	function.SetStateCombineCallback(Combine);
	function.SetStateFinalizeCallback(Finalize);
	CreateAggregateFunctionInfo info(function);
	con.context->RunFunctionInTransaction(
	    [&]() { Catalog::GetSystemCatalog(*con.context).CreateFunction(*con.context, info); });
}

void RunSQL(Connection &con, const string &sql) {
	auto result = con.Query(sql);
	if (result->HasError()) {
		throw std::runtime_error(result->GetError());
	}
}

void Observe(Connection &con, const string &table, idx_t threads, bool external, idx_t repeat) {
	RunSQL(con, "SET threads=" + to_string(threads));
	RunSQL(con, external ? "SET debug_force_external=true" : "SET debug_force_external=false");
	const string sql = "SELECT k, observed_count(), min(payload) FROM " + table + " GROUP BY k";
	auto prepared = con.Prepare(sql);
	if (prepared->HasError()) {
		throw std::runtime_error(prepared->GetError());
	}
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	const auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, required);
	auto aggregate = result.best;
	while (aggregate && provider.GetRecipe(aggregate->implementation).implementation !=
	                        NativePhysicalImplementation::HASH_AGGREGATE) {
		aggregate = aggregate->children.size() == 1 ? aggregate->children[0] : nullptr;
	}
	if (!aggregate || !aggregate->input.aggregate_state_work) {
		throw InternalException("Expected fixed ordinary hash aggregate");
	}
	auto selected = NativePlanSelection::Extract(memo, root, *result.best, provider, budget, *planner.binder);
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	owner.physical_plan = NativePhysicalPlanBuilder::Plan(*con.context, std::move(selected.logical), selected.recipes);
	owner.names = planner.names;
	owner.types = planner.types;
	owner.properties = planner.properties;
	con.Commit();

	initializes = combines = finalizes = 0;
	auto returned = prepared->Execute();
	if (returned->HasError()) {
		throw std::runtime_error(returned->GetError());
	}
	auto &rows = returned->Collection();
	constexpr idx_t groups = 4096;
	vector<bool> keys(groups, false);
	if (rows.Count() != groups) {
		throw InternalException("Wrong number of result groups");
	}
	for (idx_t row = 0; row < rows.Count(); row++) {
		const auto key = rows.GetValue(0, row).GetValue<int64_t>();
		if (key < 0 || key >= int64_t(groups) || keys[key] || rows.GetValue(1, row) != Value::BIGINT(160) ||
		    rows.GetValue(2, row) != Value(string(32, '0'))) {
			throw InternalException("Wrong fixed hash group result");
		}
		keys[key] = true;
	}
	const auto &input = aggregate->input;
	const auto &work = *input.aggregate_state_work;
	std::cout << "OBSERVED table=" << table << " threads=" << threads << " external=" << external
	          << " repeat=" << repeat << " in_rows=" << input.inputs[0].local_rows
	          << " out_rows=" << input.output.local_rows << " modeled_init=" << work.initialize_states
	          << " modeled_combine=" << work.combine_states << " modeled_finalize=" << work.finalize_states
	          << " observed_count_init=" << initializes << " observed_count_combine=" << combines
	          << " observed_count_finalize=" << finalizes << std::endl;
}
void ObserveKeyStatistics(const string &layout) {
	constexpr idx_t keys = 4096;
	constexpr idx_t rows = 655360;
	DistinctStatistics sample;
	DistinctStatistics full;
	Vector values(LogicalType::BIGINT);
	Vector hashes(LogicalType::HASH);
	for (idx_t offset = 0; offset < rows; offset += STANDARD_VECTOR_SIZE) {
		const auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, rows - offset);
		{
			auto writer = FlatVector::Writer<int64_t>(values, count);
			for (idx_t i = offset; i < offset + count; i++) {
				const auto key = layout == "clustered"       ? i / 160
				                 : layout == "phase_rotated" ? (i % keys + i / keys * 37) % keys
				                                             : i % keys;
				writer.WriteValue(int64_t(key));
			}
		}
		sample.UpdateSample(values, count, hashes);
		full.Update(values, count, hashes);
	}
	std::cout << "SKETCH layout=" << layout << " rows=" << rows << " groups=" << keys
	          << " samples=" << sample.sample_count << " sampled_hll=" << sample.log->Count()
	          << " sampled_estimate=" << sample.GetCount() << " full_estimate=" << full.GetCount() << std::endl;
}

} // namespace

int main() {
	try {
		DuckDB db(nullptr);
		Connection con(db);
		RegisterCount(con);
		RunSQL(con, "SET threads=1; SET perfect_ht_threshold=0; SET memory_limit='112MB'");
		RunSQL(con,
		       "CREATE TABLE interleaved AS SELECT (i % 4096)::BIGINT k, lpad((i // 4096)::VARCHAR,32,'0') payload "
		       "FROM range(655360) r(i)");
		RunSQL(con, "CREATE TABLE clustered AS SELECT (i // 160)::BIGINT k, lpad((i % 160)::VARCHAR,32,'0') payload "
		            "FROM range(655360) r(i)");
		RunSQL(con, "PRAGMA verify_parallelism");
		for (const string layout : {"interleaved", "clustered", "phase_rotated"}) {
			ObserveKeyStatistics(layout);
		}
		for (const string table : {"interleaved", "clustered"}) {
			for (idx_t repeat = 0; repeat < 3; repeat++) {
				Observe(con, table, 1, false, repeat);
				Observe(con, table, 2, false, repeat);
				Observe(con, table, 1, true, repeat);
				Observe(con, table, 2, true, repeat);
			}
		}
	} catch (const std::exception &error) {
		std::cerr << error.what() << std::endl;
		return 1;
	}
}
