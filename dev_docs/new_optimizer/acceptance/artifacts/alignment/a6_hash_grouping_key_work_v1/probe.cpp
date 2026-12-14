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

#include "duckdb/execution/aggregate_hashtable.hpp"
#include "duckdb/execution/operator/aggregate/physical_hash_aggregate.hpp"
#include <dlfcn.h>
#include <atomic>
#include <iostream>
#include <mutex>

using namespace duckdb;


static std::atomic<idx_t> main_raw_keys {0}, main_replay_keys {0}, distinct_keys {0};
static thread_local bool raw_sink = false;

duckdb::SinkResultType duckdb::PhysicalHashAggregate::Sink(ExecutionContext &context, DataChunk &chunk,
                                                          OperatorSinkInput &input) const {
	using Impl = SinkResultType (*)(const PhysicalHashAggregate &, ExecutionContext &, DataChunk &, OperatorSinkInput &);
	static auto sink = reinterpret_cast<Impl>(
	    dlsym(RTLD_NEXT, "_ZNK6duckdb21PhysicalHashAggregate4SinkERNS_16ExecutionContextERNS_9DataChunkERNS_17OperatorSinkInputE"));
	if (!sink) {
		throw InternalException("Native aggregate sink unavailable");
	}
	raw_sink = true;
	auto result = sink(*this, context, chunk, input);
	raw_sink = false;
	return result;
}

void duckdb::GroupedAggregateHashTable::HashGroups(DataChunk &groups, AggregateHTProbeState &state, Vector &hashes) const {
	using Impl = void (*)(const GroupedAggregateHashTable &, DataChunk &, AggregateHTProbeState &, Vector &);
	static auto hash = reinterpret_cast<Impl>(
	    dlsym(RTLD_NEXT, "_ZNK6duckdb25GroupedAggregateHashTable10HashGroupsERNS_9DataChunkERNS_21AggregateHTProbeStateERNS_6VectorE"));
	if (!hash) {
		throw InternalException("Native group hashing unavailable");
	}
	auto &counter = GetLayout().GetAggregates().empty() ? distinct_keys : (raw_sink ? main_raw_keys : main_replay_keys);
	counter.fetch_add(groups.size() * groups.ColumnCount(), std::memory_order_relaxed);
	hash(*this, groups, state, hashes);
}

static void Observe(Connection &con, const string &name, const string &sql, idx_t expected_rows,
                    const vector<int64_t> &expected_values) {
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

	main_raw_keys = main_replay_keys = distinct_keys = 0;
	auto returned = prepared->Execute();
	if (returned->HasError()) {
		throw InternalException(returned->GetError());
	}
	auto &rows = returned->Collection();
	if (rows.Count() != expected_rows) {
		throw InternalException("Unexpected group count");
	}
	idx_t total = 0;
	for (idx_t r = 0; r < rows.Count(); r++) {
		for (idx_t c = 0; c < expected_values.size(); c++) {
			const auto actual = rows.GetValue(c, r).GetValue<int64_t>();
			if (name == "sets" && actual == 16384) {
				total++;
			} else if (actual != expected_values[c]) {
				throw InternalException("Unexpected aggregate value");
			}
		}
	}
	if (total != idx_t(name == "sets")) {
		throw InternalException("Unexpected total rows");
	}
	const auto &input = aggregate->input;
	double replay = 0;
	for (auto &entry : input.distinct_inputs) {
		replay += entry.local_rows;
	}
	std::cout << "OBSERVED case=" << name << " rows=" << input.inputs[0].local_rows
	          << " out_rows=" << input.output.local_rows << " cpu_extra=" << input.extra_cpu_work
	          << " replay=" << replay << " main_raw_keys=" << main_raw_keys
	          << " main_replay_keys=" << main_replay_keys << " distinct_keys=" << distinct_keys << std::endl;
}

int main() {
	DuckDB db(nullptr);
	Connection con(db);
	auto schema = con.Query("SET threads=1; SET perfect_ht_threshold=0; CREATE TABLE t AS "
	                        "SELECT (i % 128)::INTEGER k, ((i // 128) % 8)::INTEGER v FROM range(16384) s(i)");
	if (schema->HasError()) {
		throw InternalException(schema->GetError());
	}
	Observe(con, "sets", "SELECT count(*) FROM t GROUP BY GROUPING SETS ((k), (k), ())", 257, {128});
	Observe(con, "distinct", "SELECT count(DISTINCT v) FROM t GROUP BY k", 128, {8});
	Observe(con, "filtered", "SELECT count(DISTINCT v) FILTER (WHERE false) FROM t GROUP BY k", 128, {0});
	Observe(con, "mixed", "SELECT count(*), count(DISTINCT v) FROM t GROUP BY k", 128, {128, 8});
}
