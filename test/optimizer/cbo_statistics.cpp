#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/optimizer/cbo/statistics_provider.hpp"
#include "duckdb/optimizer/cbo/native_rule_fragment.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"

#include <cmath>

using namespace duckdb;

namespace {
struct StatisticsBindData : TableFunctionData {
	idx_t rows = 12;
	shared_ptr<idx_t> metadata_calls = make_shared_ptr<idx_t>(0);
	std::function<void()> on_metadata;
	unique_ptr<FunctionData> Copy() const override {
		auto copy = make_uniq<StatisticsBindData>();
		copy->rows = rows;
		copy->metadata_calls = metadata_calls;
		copy->on_metadata = on_metadata;
		return std::move(copy);
	}
	bool Equals(const FunctionData &other) const override {
		return rows == other.Cast<StatisticsBindData>().rows;
	}
};

unique_ptr<LogicalGet> StatisticsScan(shared_ptr<idx_t> calls, bool known) {
	TableFunction function;
	function.name = "cbo_statistics_metadata_only";
	if (known) {
		function.cardinality = [](ClientContext &, const FunctionData *data) {
			auto &bind = data->Cast<StatisticsBindData>();
			++*bind.metadata_calls;
			if (bind.on_metadata) {
				bind.on_metadata();
			}
			return make_uniq<NodeStatistics>(bind.rows);
		};
	}
	auto data = make_uniq<StatisticsBindData>();
	data->metadata_calls = std::move(calls);
	auto scan =
	    make_uniq<LogicalGet>(TableIndex(1), BoundTableFunction(function), cow_ptr<FunctionData>(std::move(data)),
	                          vector<LogicalType> {LogicalType::INTEGER}, vector<Identifier> {"x"});
	scan->SetColumnIds({ColumnIndex(0)});
	scan->ResolveOperatorTypes();
	return scan;
}

unique_ptr<LogicalOperator> StatisticsConstants(idx_t table, bool swapped) {
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(swapped ? 9 : 7)));
	expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(swapped ? 7 : 9)));
	auto plan = make_uniq<LogicalProjection>(TableIndex(table), std::move(expressions));
	plan->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	plan->ResolveOperatorTypes();
	return std::move(plan);
}
} // namespace

TEST_CASE("CBO statistics retain unknown NDV and cache immutable source estimates", "[cbo][cbo_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto calls = make_shared_ptr<idx_t>(0);
	auto root = memo.InsertLogicalPlan(StatisticsScan(calls, true));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto first = provider.GetGroupStatistics(root);
	REQUIRE(first.rows.IsValid());
	REQUIRE(first.rows.GetIndex() == 12);
	REQUIRE(first.GetEstimatedRows() == 12);
	REQUIRE_FALSE(first.columns[0].distinct_count.IsValid());
	REQUIRE(first.width_bytes >= 4);
	REQUIRE_FALSE(first.has_variable_width);
	REQUIRE(*calls == 1);
	first.relation.cardinality = 999;
	auto second = provider.GetGroupStatistics(root);
	REQUIRE(second.GetEstimatedRows() == 12);
	REQUIRE(*calls == 1);
	REQUIRE(budget.GetConsumedWork() == 0);
	REQUIRE(budget.GetMandatoryWorkCount() > 0);
	con.Rollback();
	REQUIRE_THROWS_WITH(provider.GetGroupStatistics(root), Catch::Contains("stale CBO statistics"));
}

TEST_CASE("CBO missing statistics remain unknown with a native fallback estimate", "[cbo][cbo_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(StatisticsScan(make_shared_ptr<idx_t>(0), false));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto result = provider.GetGroupStatistics(root);
	REQUIRE_FALSE(result.rows.IsValid());
	REQUIRE_FALSE(result.columns[0].distinct_count.IsValid());
	REQUIRE(result.GetEstimatedRows() == 1);
	con.Interrupt();
	REQUIRE_THROWS_WITH(provider.GetGroupStatistics(root), Catch::Contains("Interrupted!"));
	con.Rollback();
}

TEST_CASE("CBO statistics invalidate on Memo changes and respect stable group slots", "[cbo][cbo_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(StatisticsConstants(1, false));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget, 7);
	auto before = provider.GetVersion();
	auto original = provider.GetGroupStatistics(root);
	REQUIRE(original.rows.GetIndex() == 1);
	REQUIRE(original.columns[0].distinct_count.GetIndex() == 1);
	auto other = memo.InsertLogicalPlan(StatisticsConstants(2, true));
	memo.MergeGroups(root, other, {1, 0});
	auto aliased = provider.GetGroupStatistics(other);
	REQUIRE(aliased.relation.columns[0].binding == ColumnBinding(TableIndex(2), ProjectionIndex(0)));
	REQUIRE(aliased.relation.columns[1].binding == ColumnBinding(TableIndex(2), ProjectionIndex(1)));
	REQUIRE_FALSE(provider.GetVersion() == before);
	REQUIRE(NumericStats::Min(*aliased.columns[0].statistics) == Value::INTEGER(9));
	REQUIRE(NumericStats::Min(*aliased.columns[1].statistics) == Value::INTEGER(7));
	NativeStatisticsProvider rebound(*con.context, memo, budget, 8);
	REQUIRE_FALSE(rebound.GetVersion() == provider.GetVersion());
	con.Rollback();
}

TEST_CASE("CBO native statistics are query owned across transactions and data changes", "[cbo][cbo_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cbo_stats_source(k INTEGER); INSERT INTO cbo_stats_source VALUES (1),(2)"));
	auto capture = [&](idx_t parameter_version) {
		con.BeginTransaction();
		Parser parser(*con.context);
		parser.ParseQuery("SELECT k FROM cbo_stats_source");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		planner.plan->ResolveOperatorTypes();
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, 0);
		NativeStatisticsProvider provider(*con.context, memo, budget, parameter_version);
		auto view = provider.GetGroupStatistics(root);
		auto version = provider.GetVersion();
		con.Rollback();
		return make_pair(std::move(view), std::move(version));
	};
	auto first = capture(1);
	REQUIRE(first.first.GetEstimatedRows() == 2);
	REQUIRE_NO_FAIL(con.Query("INSERT INTO cbo_stats_source VALUES (3)"));
	auto second = capture(2);
	REQUIRE(second.first.GetEstimatedRows() == 3);
	REQUIRE_FALSE(first.second == second.second);
	REQUIRE(first.first.GetEstimatedRows() == 2);
	REQUIRE(first.first.columns[0].statistics);
	REQUIRE(first.first.columns[0].statistics->GetType() == LogicalType::INTEGER);
}

TEST_CASE("CBO statistics reject Memo mutation inside a native metadata callback", "[cbo][cbo_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto scan = StatisticsScan(make_shared_ptr<idx_t>(0), true);
	scan->bind_data.write().Cast<StatisticsBindData>().on_metadata = [&]() {
		memo.InsertLogicalPlan(StatisticsConstants(3, false));
	};
	auto root = memo.InsertLogicalPlan(std::move(scan));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	REQUIRE_THROWS_WITH(provider.GetGroupStatistics(root), Catch::Contains("Memo changed during CBO statistics"));
	con.Rollback();
}

TEST_CASE("CBO statistics preserve native internal metadata errors", "[cbo][cbo_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto scan = StatisticsScan(make_shared_ptr<idx_t>(0), true);
	scan->bind_data.write().Cast<StatisticsBindData>().on_metadata = []() {
		throw InternalException("statistics callback error");
	};
	auto root = memo.InsertLogicalPlan(std::move(scan));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	REQUIRE_THROWS_WITH(provider.GetGroupStatistics(root), Catch::Contains("statistics callback error"));
	REQUIRE_FALSE(budget.IsExhausted());
	con.Rollback();
}

TEST_CASE("CBO statistics reject changed native catalog snapshots", "[cbo][cbo_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cbo_stats_catalog(k INTEGER)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT k FROM cbo_stats_catalog");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	REQUIRE(provider.GetGroupStatistics(root).GetEstimatedRows() == 0);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cbo_stats_catalog_changed(v INTEGER)"));
	REQUIRE_THROWS_WITH(provider.GetGroupStatistics(root), Catch::Contains("stale CBO statistics: catalog changed"));
	con.Rollback();
}

namespace {
struct StatisticsQueryInfo : OptimizerExtensionInfo {
	vector<StatisticsVersion> versions;
	vector<NativeStatisticsView> views;
	unique_ptr<Memo> memo;
	unique_ptr<SearchBudget> budget;
	unique_ptr<NativeStatisticsProvider> provider;
};
} // namespace

TEST_CASE("CBO statistics isolate real parameter queries and expire at query end", "[cbo][cbo_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cbo_stats_parameters(k INTEGER); "
	                          "INSERT INTO cbo_stats_parameters VALUES (1),(2),(3)"));
	auto info = make_shared_ptr<StatisticsQueryInfo>();
	OptimizerExtension extension;
	extension.optimizer_info = info;
	extension.pre_optimize_function = [](OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
		auto &info = static_cast<StatisticsQueryInfo &>(*input.info);
		info.provider.reset();
		info.memo = make_uniq<Memo>();
		auto root = info.memo->InsertLogicalPlan(std::move(plan));
		info.budget = make_uniq<SearchBudget>(input.context, 0);
		info.provider = make_uniq<NativeStatisticsProvider>(input.context, *info.memo, *info.budget, info.views.size());
		info.views.push_back(info.provider->GetGroupStatistics(root));
		info.versions.push_back(info.provider->GetVersion());
		plan = NativeRuleFragment::ExtractLogicalPlan(*info.memo, root, {}, *info.budget, input.optimizer.binder);
	};
	OptimizerExtension::Register(DBConfig::GetConfig(*con.context), std::move(extension));
	auto first = con.Query("SELECT k FROM cbo_stats_parameters WHERE k < ? ORDER BY k", 2);
	REQUIRE_NO_FAIL(*first);
	REQUIRE(CHECK_COLUMN(first, 0, {1}));
	REQUIRE_THROWS_WITH(info->provider->GetVersion(), Catch::Contains("stale CBO statistics"));
	auto second = con.Query("SELECT k FROM cbo_stats_parameters WHERE k < ? ORDER BY k", 4);
	REQUIRE_NO_FAIL(*second);
	REQUIRE(CHECK_COLUMN(second, 0, {1, 2, 3}));
	REQUIRE(info->versions.size() == 2);
	REQUIRE_FALSE(info->versions[0] == info->versions[1]);
	REQUIRE(info->views[0].GetEstimatedRows() <= info->views[1].GetEstimatedRows());
}

TEST_CASE("CBO native statistics respect transaction-local metadata visibility", "[cbo][cbo_statistics]") {
	DuckDB db(nullptr);
	Connection reader(db);
	Connection writer(db);
	REQUIRE_NO_FAIL(reader.Query("CREATE TABLE cbo_stats_visibility(k INTEGER); "
	                             "INSERT INTO cbo_stats_visibility VALUES (1),(2)"));
	writer.BeginTransaction();
	REQUIRE_NO_FAIL(writer.Query("INSERT INTO cbo_stats_visibility VALUES (999)"));
	reader.BeginTransaction();
	REQUIRE_NO_FAIL(reader.Query("INSERT INTO cbo_stats_visibility VALUES (3)"));
	Parser parser(*reader.context);
	parser.ParseQuery("SELECT k FROM cbo_stats_visibility");
	Planner planner(*reader.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*reader.context, 0);
	NativeStatisticsProvider provider(*reader.context, memo, budget);
	auto view = provider.GetGroupStatistics(root);
	REQUIRE(view.GetEstimatedRows() == 3);
	REQUIRE(view.columns[0].statistics);
	REQUIRE(NumericStats::Max(*view.columns[0].statistics) == Value::INTEGER(3));
	reader.Rollback();
	writer.Rollback();
}

TEST_CASE("CBO local statistics derive aggregate and order without estimating layout carriers",
          "[cbo][cbo_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cbo_stats_fact(k INTEGER,v INTEGER); "
	                          "INSERT INTO cbo_stats_fact VALUES (1,10),(1,20),(2,NULL); "
	                          "CREATE TABLE cbo_stats_dim(k INTEGER); INSERT INTO cbo_stats_dim VALUES (1),(1),(2)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT f.k,sum(v) FROM cbo_stats_fact f JOIN cbo_stats_dim d ON f.k=d.k "
	                  "WHERE f.k>0 GROUP BY f.k ORDER BY f.k LIMIT 1");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto version = memo.GetVersion();
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto view = provider.GetGroupStatistics(root);
	REQUIRE(view.GetEstimatedRows() == 1);
	REQUIRE(view.columns.size() == 2);
	REQUIRE(view.columns[1].type == LogicalType::HUGEINT);
	REQUIRE(memo.GetVersion() == version);
	con.Rollback();
}

TEST_CASE("CBO width estimates include nested struct storage", "[cbo][cbo_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT {'x':1, 'y':[2,3]} p");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto view = provider.GetGroupStatistics(root);
	REQUIRE(view.width_bytes >= 20);
	REQUIRE(view.has_variable_width);
	con.Rollback();
}

TEST_CASE("CBO nested width overflow saturates to a finite estimate", "[cbo][cbo_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	LogicalType type = LogicalType::INTEGER;
	for (idx_t i = 0; i < 80; i++) {
		type = LogicalType::ARRAY(type, ArrayType::MAX_ARRAY_SIZE);
	}
	TableFunction function;
	function.name = "cbo_large_type_metadata_only";
	auto scan = make_uniq<LogicalGet>(TableIndex(1), BoundTableFunction(function),
	                                  cow_ptr<FunctionData>(make_uniq<StatisticsBindData>()),
	                                  vector<LogicalType> {type}, vector<Identifier> {"x"});
	scan->AddColumnId(0);
	scan->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(scan));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto view = provider.GetGroupStatistics(root);
	REQUIRE(std::isfinite(view.width_bytes));
	REQUIRE(view.width_bytes > 0);
	con.Rollback();
}
