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
	const bool change_collation = argc > 1;
	try {
		DuckDB db(nullptr);
		Connection con(db);
		Query(con, "CREATE TABLE probe(v INTERVAL); INSERT INTO probe VALUES(INTERVAL '1 month'),(INTERVAL '31 days')");
		const string sql = "SELECT v FROM probe";
		auto expected = con.Query(sql + " ORDER BY v ASC NULLS LAST");
		if (expected->HasError()) { throw std::runtime_error(expected->GetError()); }
		auto prepared = con.Prepare(sql);
		if (prepared->HasError()) { throw std::runtime_error(prepared->GetError()); }
		con.BeginTransaction();
		{
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(planner.plan));
			SearchBudget budget(*con.context, 0);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			required.order.keys = {{0, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""}};
			required.order.scope = PropertyScope::GLOBAL;
			SearchEngine engine(memo, statistics, budget, provider);
			auto best = engine.CreateIncumbent(root, required);
			Check(bool(best), "no incumbent");
			if (change_collation) { Query(con, "SET default_collation=nocase"); }
			auto selected = NativePlanSelection::Extract(memo, root, *best, provider, budget, *planner.binder);
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
			owner.physical_plan = NativePhysicalPlanBuilder::Plan(*con.context, std::move(selected.logical), selected.recipes);
			owner.properties = planner.properties;
		}
		con.Commit();
		auto result = prepared->Execute();
		if (result->HasError()) { throw std::runtime_error(result->GetError()); }
		bool matches = true;
		for (idx_t row = 0; row < expected->Collection().Count(); row++) {
			auto a = result->Collection().GetValue(0, row);
			auto e = expected->Collection().GetValue(0, row);
			std::cout << "expected=" << e.ToString() << " actual=" << a.ToString() << '\n';
			matches &= Value::NotDistinctFrom(a, e);
		}
		return matches ? 0 : 1;
	} catch (std::exception &ex) {
		std::cerr << ex.what() << '\n';
		if (change_collation && string(ex.what()).find("collation changed") != string::npos) { return 0; }
		return 2;
	}
}
