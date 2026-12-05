#include "duckdb.hpp"
#include "duckdb/optimizer/cbo/cost_based_optimizer.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/execution/operator/helper/physical_result_collector.hpp"
#include <chrono>
#include <fstream>
#include <iostream>
#include <sys/resource.h>

using namespace duckdb;
using Clock = std::chrono::steady_clock;

static void Check(bool value, const string &message) {
	if (!value) {
		throw std::runtime_error(message);
	}
}

static void Query(Connection &con, const string &sql) {
	auto result = con.Query(sql);
	if (result->HasError()) {
		throw std::runtime_error(result->GetError());
	}
}

static uint64_t ResidentKB() {
	std::ifstream status("/proc/self/status");
	string line;
	while (std::getline(status, line)) {
		if (line.find("VmRSS:") == 0) {
			return std::stoull(line.substr(6));
		}
	}
	throw std::runtime_error("missing VmRSS");
}

static uint64_t PeakKB() {
	rusage usage {};
	Check(getrusage(RUSAGE_SELF, &usage) == 0, "getrusage failed");
	return uint64_t(usage.ru_maxrss);
}

static int64_t BufferBytes(Connection &con) {
	auto result = con.Query("SELECT sum(memory_usage_bytes)::BIGINT FROM duckdb_memory()");
	if (result->HasError()) {
		throw std::runtime_error(result->GetError());
	}
	return result->Collection().GetValue(0, 0).GetValue<int64_t>();
}

int main(int argc, char **argv) {
	try {
		Check(argc == 3, "usage: measure_native ROWS OPTIONAL_BUDGET");
		const auto rows = std::stoull(argv[1]);
		const auto quota = std::stoull(argv[2]);
		DuckDB db(nullptr);
		Connection con(db);
		Query(con, "SET threads=1; SET memory_limit='1GB'; CREATE TABLE f(k INTEGER,v BIGINT); INSERT INTO f SELECT i%10,i FROM range(" +
		               std::to_string(rows) + ") t(i); CREATE TABLE d(k INTEGER); INSERT INTO d SELECT i FROM range(10) t(i)");
		const string sql = "SELECT d.k,sum(f.v) total FROM f JOIN d ON f.k=d.k GROUP BY d.k ORDER BY d.k";
		auto expected = con.Query(sql);
		if (expected->HasError()) {
			throw std::runtime_error(expected->GetError());
		}
		auto prepared = con.Prepare(sql);
		if (prepared->HasError()) {
			throw std::runtime_error(prepared->GetError());
		}
		const auto baseline_rss = ResidentKB();
		const auto baseline_peak = PeakKB();
		const auto baseline_buffer = BufferBytes(con);
		CostBasedOptimizerInfo info;
		optional_ptr<PhysicalOperator> selected_root;
		con.BeginTransaction();
		{
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			CostBasedOptimizerOptions options;
			options.optional_work_limit = quota;
			CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
			auto physical = optimizer.Optimize(std::move(planner.plan));
			info = optimizer.GetInfo();
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
			owner.physical_plan = std::move(physical);
			owner.names = planner.names;
			owner.types = planner.types;
			owner.properties = planner.properties;
			selected_root = owner.physical_plan->Root();
		}
		con.Commit();
		const auto planned_rss = ResidentKB();
		const auto planned_peak = PeakKB();
		idx_t collections = 0;
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			collections++;
			Check(&data.physical_plan->Root() == selected_root.get(), "physical plan was replaced");
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		vector<double> execution_ms;
		vector<uint64_t> resident_kb;
		for (idx_t repeat = 0; repeat < 100; repeat++) {
			const auto start = Clock::now();
			{
				auto result = prepared->Execute();
				if (result->HasError()) {
		throw std::runtime_error(result->GetError());
	}
				execution_ms.push_back(std::chrono::duration<double, std::milli>(Clock::now() - start).count());
				Check(result->GetNames() == expected->GetNames() && result->GetTypes() == expected->GetTypes(), "metadata differs");
				Check(result->Collection().Count() == expected->Collection().Count(), "row count differs");
				for (idx_t row = 0; row < result->Collection().Count(); row++) {
					for (idx_t col = 0; col < result->ColumnCount(); col++) {
						Check(Value::NotDistinctFrom(result->Collection().GetValue(col, row), expected->Collection().GetValue(col, row)), "value differs");
					}
				}
			}
			resident_kb.push_back(ResidentKB());
		}
		config.get_result_collector = nullptr;
		Check(collections == 100, "unexpected execution count");
		const auto final_buffer = BufferBytes(con);
		prepared.reset();
		const auto released_buffer = BufferBytes(con);
		const auto released_rss = ResidentKB();
		std::cout << "{\"rows\":" << rows << ",\"budget\":" << quota
		          << ",\"planning_ms\":" << info.planning_time_ms << ",\"native_build_ms\":" << info.native_build_time_ms
		          << ",\"groups\":" << info.groups << ",\"expressions\":" << info.expressions
		          << ",\"contexts\":" << info.contexts << ",\"logical_candidates\":" << info.logical_candidates
		          << ",\"aggregate_candidates\":" << info.aggregate_candidates
		          << ",\"selected_aggregate_alternatives\":" << info.selected_aggregate_alternatives
		          << ",\"optional_work\":" << info.optional_work << ",\"mandatory_work\":" << info.mandatory_work
		          << ",\"incumbent_cost\":" << info.incumbent_cost << ",\"selected_cost\":" << info.selected_cost
		          << ",\"rss_baseline_kb\":" << baseline_rss << ",\"rss_after_planning_kb\":" << planned_rss
		          << ",\"peak_baseline_kb\":" << baseline_peak << ",\"peak_after_planning_kb\":" << planned_peak
		          << ",\"peak_final_kb\":" << PeakKB() << ",\"buffer_baseline_bytes\":" << baseline_buffer
		          << ",\"buffer_final_bytes\":" << final_buffer
		          << ",\"buffer_after_release_bytes\":" << released_buffer << ",\"rss_after_release_kb\":" << released_rss
		          << ",\"execution_ms\":[";
		for (idx_t i = 0; i < execution_ms.size(); i++) {
			std::cout << (i ? "," : "") << execution_ms[i];
		}
		std::cout << "],\"rss_after_execution_kb\":[";
		for (idx_t i = 0; i < resident_kb.size(); i++) {
			std::cout << (i ? "," : "") << resident_kb[i];
		}
		std::cout << "]}\n";
	} catch (std::exception &ex) {
		std::cerr << ex.what() << '\n';
		return 1;
	}
}
