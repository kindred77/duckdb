#include "cbo_test_helpers.hpp"
#include "cbo_test_operator.hpp"
#include "duckdb/optimizer/cbo/search/binding_prefix_index.hpp"
#include "catch.hpp"
#include "test_helpers.hpp"
#include "test_exception_matcher.hpp"
#include "duckdb/optimizer/cbo/xforms/native_candidate_plan.hpp"
#include "duckdb/optimizer/cbo/metadata/statistics_provider.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rules.hpp"
#include "duckdb/optimizer/cbo/xforms/rule_registry.hpp"
#include "duckdb/optimizer/cbo/search/memo_search.hpp"
#include "duckdb/optimizer/cbo/engine/search_engine.hpp"
#include "duckdb/optimizer/cbo/engine/physical_search_session.hpp"
#include "duckdb/optimizer/cbo/engine/native_plan_selection.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_fragment.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics_helper.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics_extractor.hpp"
#include "duckdb/optimizer/sampling_pushdown.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/operator/logical_delim_get.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_window.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_recursive_cte.hpp"
#include "duckdb/planner/operator/logical_cross_product.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/planner/operator/logical_expression_get.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "duckdb/storage/statistics/list_stats.hpp"

#include <algorithm>
#include <cmath>

using namespace duckdb;

namespace {
struct RegistrationCopyGuardData : public FunctionData {
	explicit RegistrationCopyGuardData(shared_ptr<std::function<void()>> observe_p) : observe(std::move(observe_p)) {
	}
	unique_ptr<FunctionData> Copy() const override {
		if (*observe) {
			(*observe)();
		}
		return make_uniq<RegistrationCopyGuardData>(observe);
	}
	bool Equals(const FunctionData &other) const override {
		return observe == other.Cast<RegistrationCopyGuardData>().observe;
	}
	shared_ptr<std::function<void()>> observe;
};

struct StatisticsBindData : TableFunctionData {
	idx_t rows = 12;
	mutable idx_t callback_invocations = 0;
	shared_ptr<idx_t> metadata_calls = make_shared_ptr<idx_t>(0);
	std::function<void()> on_metadata;
	unique_ptr<FunctionData> Copy() const override {
		auto copy = make_uniq<StatisticsBindData>();
		copy->rows = rows;
		copy->callback_invocations = callback_invocations;
		copy->metadata_calls = metadata_calls;
		copy->on_metadata = on_metadata;
		return std::move(copy);
	}
	bool Equals(const FunctionData &other) const override {
		return rows == other.Cast<StatisticsBindData>().rows;
	}
};

unique_ptr<LogicalGet> StatisticsScan(shared_ptr<idx_t> calls, bool known,
                                      const LogicalType &type = LogicalType::INTEGER, idx_t count = 1) {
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
	vector<Identifier> names;
	vector<ColumnIndex> columns;
	for (idx_t i = 0; i < count; i++) {
		names.emplace_back(i == 0 ? "x" : "x" + std::to_string(i));
		columns.emplace_back(i);
	}
	auto scan =
	    make_uniq<LogicalGet>(TableIndex(1), BoundTableFunction(function), cow_ptr<FunctionData>(std::move(data)),
	                          vector<LogicalType>(count, type), std::move(names));
	scan->SetColumnIds(std::move(columns));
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

unique_ptr<LogicalOperator> BindStatisticsQuery(Connection &con, const string &sql) {
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	SamplingPushdown pushdown(*con.context);
	planner.plan = pushdown.Optimize(std::move(planner.plan));
	planner.plan->ResolveOperatorTypes();
	return std::move(planner.plan);
}
} // namespace

TEST_CASE("CBO UNION domains retain native complete-population origins", "[cbo][cbo_statistics][cbo_union_origins]") {
	string left = "SELECT k,v FROM cu_origin_a";
	string right = "SELECT k,v FROM cu_origin_b";
	bool analyze = true;
	bool aliased_input = false;
	SECTION("direct sources") {
	}
	SECTION("reordered references") {
		left = "SELECT v,k FROM cu_origin_a";
		right = "SELECT v,k FROM cu_origin_b";
	}
	SECTION("duplicated references") {
		left = "SELECT v,k,v FROM cu_origin_a";
		right = "SELECT v,k,v FROM cu_origin_b";
	}
	SECTION("computed expression and a direct reference") {
		left = "SELECT k+1,v FROM cu_origin_a";
		right = "SELECT k+1,v FROM cu_origin_b";
	}
	SECTION("merged input groups reorder cached origins") {
		left = "SELECT 42,v FROM cu_origin_a";
		right = "SELECT 42,v FROM cu_origin_b";
		aliased_input = true;
	}
	SECTION("filters do not describe complete populations") {
		left += " WHERE k=0";
		right += " WHERE k=2";
	}
	SECTION("order remains a native origin boundary") {
		left = "SELECT * FROM (SELECT k,v FROM cu_origin_a ORDER BY k) t";
		right = "SELECT * FROM (SELECT k,v FROM cu_origin_b ORDER BY k) t";
	}
	SECTION("sampled scans do not describe complete populations") {
		left += " TABLESAMPLE SYSTEM (50 PERCENT) REPEATABLE (42)";
		right += " TABLESAMPLE SYSTEM (50 PERCENT) REPEATABLE (42)";
	}
	SECTION("sources without explicit ANALYZE") {
		analyze = false;
	}
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE cu_origin_a AS SELECT (i%2)::INTEGER k,(i%7)::INTEGER v FROM range(1000) t(i);"
	              "CREATE TABLE cu_origin_b AS SELECT (2+i%2)::INTEGER k,(3+i%5)::INTEGER v FROM range(1000) t(i)"));
	if (analyze) {
		REQUIRE_NO_FAIL(con.Query("ANALYZE cu_origin_a; ANALYZE cu_origin_b"));
	}
	const auto sql = left + " UNION ALL " + right;
	con.BeginTransaction();
	auto native_plan = BindStatisticsQuery(con, sql);
	optional_ptr<LogicalOperator> native_union = *native_plan;
	while (native_union->type != LogicalOperatorType::LOGICAL_UNION) {
		REQUIRE(native_union->children.size() == 1);
		native_union = *native_union->children[0];
	}
	Memo memo;
	auto group = memo.InsertLogicalPlan(BindStatisticsQuery(con, sql));
	auto expression = memo.GetRepresentativeExpressionId(group);
	while (memo.GetOperatorSnapshot(expression).GetOperator().type != LogicalOperatorType::LOGICAL_UNION) {
		auto &children = memo.GetChildGroups(expression);
		REQUIRE(children.size() == 1);
		group = children[0];
		expression = memo.GetRepresentativeExpressionId(group);
	}
	auto version = memo.GetVersion();
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	if (aliased_input) {
		auto before = statistics.GetExpressionStatistics(expression);
		auto input = memo.GetChildGroups(expression)[0];
		auto original = memo.GetRepresentativeExpressionId(input);
		auto &snapshot = memo.GetOperatorSnapshot(original);
		REQUIRE(snapshot.GetOperator().type == LogicalOperatorType::LOGICAL_PROJECTION);
		auto swapped = snapshot.CopyOperatorWithoutChildren();
		std::swap(swapped->expressions[0], swapped->expressions[1]);
		swapped->children.push_back(
		    make_uniq<LogicalEmptyResult>(snapshot.GetChildOutputTypes()[0], snapshot.GetChildOutputBindings()[0]));
		swapped->ResolveOperatorTypes();
		auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(swapped));
		auto alias = memo.InsertGroupExpression(std::move(captured.snapshot), memo.GetChildGroups(original)).group;
		memo.MergeGroups(alias, input, {1, 0});
		auto representative = memo.GetRepresentativeExpressionId(input);
		auto mapping = memo.GetGroupSlotMapping(input, memo.GetExpressionGroup(representative));
		REQUIRE(mapping.size() == 2);
		REQUIRE(mapping[0] == 1);
		REQUIRE(mapping[1] == 0);
		version = memo.GetVersion();
		REQUIRE(statistics.GetExpressionStatistics(expression).GetEstimatedRows() == before.GetEstimatedRows());
	}
	vector<RelationStats> child_stats;
	for (auto child : memo.GetChildGroups(expression)) {
		child_stats.push_back(statistics.GetGroupStatistics(child).relation);
	}
	vector<reference<const RelationStats>> child_views;
	for (auto &child : child_stats) {
		child_views.push_back(child);
	}
	// Identical positional facts isolate origin handling in the native node service.
	auto native = RelationStatisticsHelper::ExtractOperatorStats(*native_union, *con.context, child_views);
	REQUIRE(native);
	auto view = statistics.GetExpressionStatistics(expression);
	REQUIRE(view.relation.columns.size() == native->columns.size());
	for (idx_t i = 0; i < native->columns.size(); i++) {
		auto &expected = native->columns[i];
		auto &actual = view.relation.columns[i];
		REQUIRE(actual.current_domain.distinct_count.GetDouble() ==
		        Approx(expected.current_domain.distinct_count.GetDouble()).margin(1e-8));
		REQUIRE(actual.total_domain.distinct_count.GetDouble() ==
		        Approx(expected.total_domain.distinct_count.GetDouble()).margin(1e-8));
		REQUIRE(actual.total_domain.source == expected.total_domain.source);
	}
	REQUIRE(statistics.GetExpressionStatistics(expression).GetEstimatedRows() == view.GetEstimatedRows());
	REQUIRE(memo.GetVersion() == version);
	REQUIRE(budget.GetConsumedWork() == 0);
	REQUIRE(budget.GetMandatoryWorkCount() > 0);
	con.Rollback();
}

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

TEST_CASE("CBO physical estimates avoid copying cached output columns",
          "[cbo][cbo_statistics][cbo_expression_estimate]") {
	const bool known = GENERATE(false, true);
	const bool variable = GENERATE(false, true);
	CAPTURE(known, variable);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto calls = make_shared_ptr<idx_t>(0);
	auto root = memo.InsertLogicalPlan(
	    StatisticsScan(calls, known, variable ? LogicalType::VARCHAR : LogicalType::INTEGER, 64));
	auto expression = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto cold = provider.GetExpressionEstimate(expression);
	const auto before = budget.GetMandatoryWorkCount();
	auto full = provider.GetExpressionStatistics(expression);
	const auto middle = budget.GetMandatoryWorkCount();
	auto warm = provider.GetExpressionEstimate(expression);
	const auto after = budget.GetMandatoryWorkCount();
	CHECK(middle - before >= 2 * full.columns.size());
	CHECK(after - middle < full.columns.size());
	auto columns = provider.GetGroupColumns(root);
	CHECK(budget.GetMandatoryWorkCount() - after < full.columns.size());
	CHECK(columns.GetColumnCount() == full.columns.size());
	CHECK(columns.estimated_rows == full.GetEstimatedRows());
	CHECK(columns.rows.IsValid() == known);
	CHECK(columns.max_cardinality == full.relation.max_cardinality);
	CHECK(columns.GetColumn(63).type == full.columns[63].type);
	const auto relation_start = budget.GetMandatoryWorkCount();
	auto relation = provider.CopyGroupRelation(root);
	const auto relation_work = budget.GetMandatoryWorkCount() - relation_start;
	CHECK(relation_work < 2 * full.columns.size());
	CHECK(relation.MatchesBindings(memo.GetOriginalOutputBindings(root)));
	CHECK(relation.cardinality.HasSameRepresentation(full.relation.cardinality));
	CHECK(relation.max_cardinality == full.relation.max_cardinality);
	CHECK(relation.row_retention.HasSameRepresentation(full.relation.row_retention));
	CHECK(relation.unique_keys == full.relation.unique_keys);
	CHECK(relation.stats_initialized == full.relation.stats_initialized);
	CHECK(relation.table_name == full.relation.table_name);
	const auto snapshot_start = budget.GetMandatoryWorkCount();
	auto direct = provider.CreateSnapshot(root, full, budget);
	const auto frozen = budget.GetMandatoryWorkCount();
	auto group = provider.GetGroupStatisticsSnapshot(root);
	const auto group_work = budget.GetMandatoryWorkCount() - frozen;
	// Publishing in group coordinates should not add another full column pass.
	CHECK(group_work < frozen - snapshot_start + full.columns.size());
	CHECK(*group == *direct);
	CHECK(provider.GetGroupStatisticsSnapshot(root) == group);
	for (auto &estimate : {cold, warm}) {
		CHECK(estimate.estimated_rows == full.GetEstimatedRows());
		CHECK(estimate.has_unknown_rows == !known);
		CHECK(estimate.width_bytes == full.width_bytes);
		CHECK(estimate.has_variable_width == variable);
		CHECK(estimate.grouping_set_rows.empty());
	}
	CHECK(*calls == (known ? 1 : 0));
	con.Rollback();
	REQUIRE_THROWS_WITH(provider.CopyGroupRelation(root), Catch::Contains("stale CBO statistics"));
	REQUIRE_THROWS_WITH(provider.GetExpressionEstimate(expression), Catch::Contains("stale CBO statistics"));
}

TEST_CASE("CBO order prefix reads only the requested cached statistics slots",
          "[cbo][cbo_statistics][cbo_order_prefix_read]") {
	const bool nullable = GENERATE(false, true);
	CAPTURE(nullable);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	const idx_t width = 64;
	auto input = [&](idx_t table, bool swapped) {
		vector<unique_ptr<Expression>> expressions;
		for (idx_t i = 0; i < width; i++) {
			const auto slot = swapped && i < 2 ? 1 - i : i;
			const auto value =
			    slot == (nullable ? 0 : 1) ? Value(LogicalType::INTEGER) : Value::INTEGER(NumericCast<int32_t>(slot));
			expressions.push_back(make_uniq<BoundConstantExpression>(value));
		}
		auto plan = make_uniq<LogicalProjection>(TableIndex(table), std::move(expressions));
		plan->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
		plan->ResolveOperatorTypes();
		return memo.InsertLogicalPlan(std::move(plan));
	};
	auto child = input(1, false);
	vector<BoundOrderByNode> orders;
	for (idx_t i = 0; i < 3; i++) {
		orders.emplace_back(
		    OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
		    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, memo.GetOriginalOutputBindings(child)[i]));
	}
	auto order = make_uniq<LogicalOrder>(std::move(orders));
	order->children.push_back(memo.CopyRepresentativePlan(child));
	order->ResolveOperatorTypes();
	auto root = memo.InsertLogicalPlan(std::move(order));
	auto expression = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	REQUIRE(provider.HasConstantOrderPrefix(memo, expression, 1) == !nullable);
	const auto before = budget.GetMandatoryWorkCount();
	CHECK(provider.HasConstantOrderPrefix(memo, expression, 1) == !nullable);
	CHECK(budget.GetMandatoryWorkCount() - before < width);
	CHECK_FALSE(provider.HasConstantOrderPrefix(memo, expression, 2));
	auto alias = input(2, true);
	vector<idx_t> mapping;
	for (idx_t i = 0; i < width; i++) {
		mapping.push_back(i < 2 ? 1 - i : i);
	}
	memo.MergeGroups(alias, child, mapping);
	REQUIRE(memo.ResolveGroup(child) == alias);
	CHECK(provider.HasConstantOrderPrefix(memo, expression, 1) == !nullable);
	CHECK_FALSE(provider.HasConstantOrderPrefix(memo, expression, 2));
	con.Rollback();
	REQUIRE_THROWS_WITH(provider.HasConstantOrderPrefix(memo, expression, 1), Catch::Contains("stale CBO statistics"));
}

TEST_CASE("CBO representative child statistics bind directly to the parent input",
          "[cbo][cbo_statistics][cbo_parent_input_remap]") {
	const bool known = GENERATE(false, true);
	const idx_t width = 64;
	const idx_t slot = GENERATE(0, 63);
	CAPTURE(known, slot);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto calls = make_shared_ptr<idx_t>(0);
	auto scan = StatisticsScan(calls, known, LogicalType::INTEGER, width);
	scan->function.statistics = [](ClientContext &, const FunctionData *, column_t column) {
		return make_uniq<BaseStatistics>(BaseStatistics::FromConstant(Value::INTEGER(NumericCast<int32_t>(column))));
	};
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, scan->GetColumnBindings()[slot]));
	auto projection = make_uniq<LogicalProjection>(TableIndex(2), std::move(expressions));
	projection->children.push_back(std::move(scan));
	projection->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(projection));
	auto expression = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto child = provider.GetGroupStatisticsSnapshot(memo.GetChildGroups(expression)[0]);
	auto before = budget.GetMandatoryWorkCount();
	auto result = provider.GetExpressionStatistics(expression);
	auto work = budget.GetMandatoryWorkCount() - before;
	CAPTURE(work);
	// Two isolated column arrays and one remapping pass, without a second binding walk.
	CHECK(work < 4 * width);
	REQUIRE(result.columns.size() == 1);
	REQUIRE(result.columns[0].statistics);
	CHECK(NumericStats::Min(*result.columns[0].statistics) == Value::INTEGER(NumericCast<int32_t>(slot)));
	CHECK(result.rows.IsValid() == known);
	CHECK(*provider.CreateSnapshot(root, result, budget) ==
	      *provider.GetPlanStatisticsSnapshot(expression, root, {child}));
	CHECK(*calls == (known ? 1 : 0));
	con.Rollback();
}

TEST_CASE("CBO projection costing reads a wide child estimate without copying column statistics",
          "[cbo][cbo_statistics][cbo_child_estimate]") {
	const bool known = GENERATE(false, true);
	const bool variable = GENERATE(false, true);
	CAPTURE(known, variable);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	const idx_t width = 64;
	auto calls = make_shared_ptr<idx_t>(0);
	const auto type = variable ? LogicalType::VARCHAR : LogicalType::INTEGER;
	auto scan = StatisticsScan(calls, known, type, width);
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(make_uniq<BoundColumnRefExpression>(type, scan->GetColumnBindings().back()));
	auto projection = make_uniq<LogicalProjection>(TableIndex(2), std::move(expressions));
	projection->children.push_back(std::move(scan));
	projection->ResolveOperatorTypes();
	Memo memo;
	const auto root = memo.InsertLogicalPlan(std::move(projection));
	const auto expression = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	auto templates = CollectTemplatesForTest(provider, expression, budget);
	REQUIRE(templates.complete);
	REQUIRE(templates.expressions.size() == 1);
	auto &entry = templates.expressions.front();
	auto physical = memo.InsertPhysicalExpression(std::move(entry.physical), std::move(entry.children));
	REQUIRE(physical);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	const auto full = statistics.GetGroupStatistics(memo.GetChildGroups(expression).at(0));
	REQUIRE(full.columns.size() == width);
	auto seed = FirstSeedForTest(provider, root, required, {}, budget);
	REQUIRE(seed);
	const auto before = budget.GetMandatoryWorkCount();
	auto batch = provider.PrepareCandidate(physical->expression, required, {}, budget);
	CHECK(budget.GetMandatoryWorkCount() - before < width);
	REQUIRE(batch.complete);
	REQUIRE(batch.candidates.size() == 1);
	for (const auto &candidate : {reference<SearchCandidate>(*seed), reference<SearchCandidate>(batch.candidates[0])}) {
		const auto &input = candidate.get().cost.inputs.at(0);
		CHECK(input.global_rows == double(full.GetEstimatedRows()));
		CHECK(input.local_rows == input.global_rows);
		CHECK(input.width_bytes == full.width_bytes);
		CHECK(input.has_unknown_rows == !known);
		CHECK(input.has_variable_width == variable);
	}
	CHECK(*calls == (known ? 1 : 0));
	con.Rollback();
}

TEST_CASE("CBO representative estimates survive sibling publication but track input revisions",
          "[cbo][cbo_statistics][cbo_member_estimate]") {
	const bool variable = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	const idx_t width = 64;
	auto calls = make_shared_ptr<idx_t>(0);
	const auto type = variable ? LogicalType::VARCHAR : LogicalType::INTEGER;
	auto scan = StatisticsScan(calls, true, type, width);
	auto project = [&](TableIndex table, unique_ptr<LogicalOperator> child) {
		vector<unique_ptr<Expression>> columns;
		for (auto binding : child->GetColumnBindings()) {
			columns.push_back(make_uniq<BoundColumnRefExpression>(type, binding));
		}
		auto result = make_uniq<LogicalProjection>(table, std::move(columns));
		result->children.push_back(std::move(child));
		result->ResolveOperatorTypes();
		return result;
	};
	auto root = memo.InsertLogicalPlan(project(TableIndex(2), std::move(scan)));
	const auto original = memo.GetRepresentativeExpressionId(root);
	const auto input = memo.GetChildGroups(original).at(0);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto initial = provider.GetGroupStatisticsSnapshot(root);
	for (idx_t i = 0; i < 2; i++) {
		auto sibling =
		    NativeOperatorSnapshot::CaptureOperator(project(TableIndex(3 + i), memo.CopyRepresentativePlan(input)));
		auto member = memo.InsertEquivalentExpression(root, std::move(sibling.snapshot), {input}).expression;
		REQUIRE(memo.GetLogicalGroupExpressions(root).size() == i + 2);
		CHECK_FALSE(initial->HasCurrentGroup(memo, budget));
		const auto start = budget.GetMandatoryWorkCount();
		auto estimate = provider.GetExpressionEstimate(original);
		CHECK(budget.GetMandatoryWorkCount() - start < width);
		CHECK(estimate.estimated_rows == initial->estimated_rows);
		CHECK(estimate.width_bytes == initial->width_bytes);
		auto current = provider.GetGroupStatisticsSnapshot(root);
		CHECK(current->HasCurrentGroup(memo, budget));
		CHECK(current->column_metadata == initial->column_metadata);
		CHECK(current->version == provider.GetVersion());

		REQUIRE(member != original);
		auto child = provider.GetGroupStatisticsSnapshot(input);
		auto independent = provider.CreateSnapshot(input, provider.GetGroupStatistics(input), budget);
		provider.GetExpressionEstimate(member);
		const auto before = budget.GetMandatoryWorkCount();
		auto derived = provider.GetPlanStatisticsSnapshot(member, root, {independent});
		const auto after = budget.GetMandatoryWorkCount();
		auto selected = provider.GetPlanStatisticsSnapshot(member, root, {child});
		CHECK(selected != current);
		CHECK(*selected == *derived);
		CHECK(budget.GetMandatoryWorkCount() - after + width < after - before);
	}
	REQUIRE(*calls == 1);
	auto identity = NativeOperatorSnapshot::CaptureOperator(project(TableIndex(1), memo.CopyRepresentativePlan(input)));
	memo.InsertEquivalentExpression(input, std::move(identity.snapshot), {input});
	const auto start = budget.GetMandatoryWorkCount();
	CHECK(provider.GetExpressionEstimate(original).estimated_rows == initial->estimated_rows);
	CHECK(budget.GetMandatoryWorkCount() - start >= width);
	CHECK(*calls == 2);
	con.Rollback();
}

TEST_CASE("CBO snapshot inheritance validates and collects external dependencies in one pass",
          "[cbo][cbo_statistics][cbo_snapshot_inheritance]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(StatisticsScan(make_shared_ptr<idx_t>(0), true, LogicalType::INTEGER, 1));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto outer = memo.InsertLogicalPlan(StatisticsConstants(9, false));
	vector<NativeStatisticsDependency> proof;
	for (idx_t i = 10; i < 26; i++) {
		auto group = memo.InsertLogicalPlan(StatisticsConstants(i, false));
		proof.push_back({group, memo.GetLogicalPropertiesVersion(group)});
	}
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto frame = provider.GetGroupStatisticsSnapshot(outer);
	auto view = frame->CopyStatistics(budget);
	auto inherit = [&](const vector<NativeStatisticsDependency> &dependencies, idx_t &work) {
		auto source = make_shared_ptr<const NativeStatisticsSnapshot>(frame->version, outer, view, budget,
		                                                              frame->group_version, dependencies);
		auto before = budget.GetMandatoryWorkCount();
		auto result = provider.GetPlanStatisticsSnapshot(expression, root, {}, {{source, 1}});
		work = budget.GetMandatoryWorkCount() - before;
		return result;
	};
	idx_t baseline, work;
	inherit({}, baseline);
	auto plain = inherit({}, baseline);
	auto result = inherit(proof, work);
	REQUIRE(plain->dependencies.size() == 1);
	REQUIRE(result->dependencies.size() == proof.size() + 1);
	CHECK(result->dependencies.front().group == outer);
	for (idx_t i = 0; i < proof.size(); i++) {
		CHECK(result->dependencies[i + 1].group == proof[i].group);
		CHECK(result->dependencies[i + 1].version == proof[i].version);
	}
	// One visit per input dependency and one per distinct output.
	CHECK(work <= baseline + 2 * proof.size());
	proof.push_back(proof.front());
	CHECK(*inherit(proof, work) == *result);
	proof.back().version.revision++;
	REQUIRE_THROWS_WITH(inherit(proof, work), Catch::Contains("stale"));
	proof.back().group = GroupId();
	REQUIRE_THROWS_WITH(inherit(proof, work), Catch::Contains("stale"));
	con.Rollback();
}

TEST_CASE("CBO selected scans reuse group snapshots only without external populations",
          "[cbo][cbo_statistics][cbo_representative_scan]") {
	const bool known = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto calls = make_shared_ptr<idx_t>(0);
	auto root = memo.InsertLogicalPlan(StatisticsScan(calls, known, LogicalType::INTEGER, 64));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto outer = memo.InsertLogicalPlan(StatisticsConstants(9, false));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto group = provider.GetGroupStatisticsSnapshot(root);
	auto before = budget.GetMandatoryWorkCount();
	auto selected = provider.GetPlanStatisticsSnapshot(expression, root, {});
	CHECK(selected == group);
	CHECK(budget.GetMandatoryWorkCount() - before < group->bindings.size());
	auto frame = provider.GetGroupStatisticsSnapshot(outer);
	auto scoped = provider.GetPlanStatisticsSnapshot(expression, root, {}, {{frame, 1}});
	REQUIRE(scoped->dependencies.size() == 1);
	CHECK(scoped->dependencies[0].group == outer);
	CHECK(group->dependencies.empty());
	REQUIRE_THROWS_WITH(provider.GetPlanStatisticsSnapshot(expression, root, {frame}),
	                    Catch::Contains("every selected child"));
	CHECK(*calls == (known ? 1 : 0));
	con.Rollback();
	REQUIRE_THROWS_WITH(provider.GetPlanStatisticsSnapshot(expression, root, {}),
	                    Catch::Contains("stale CBO statistics"));
}

TEST_CASE("CBO selected scan members freeze cached columns only at publication",
          "[cbo][cbo_statistics][cbo_leaf_freeze]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	const idx_t width = 64;
	auto calls = make_shared_ptr<idx_t>(0);
	Memo memo;
	auto scan = StatisticsScan(calls, true, LogicalType::INTEGER, width);
	scan->function.statistics = [](ClientContext &, const FunctionData *, column_t column) {
		auto stats = NumericStats::CreateUnknown(LogicalType::INTEGER);
		NumericStats::SetMin(stats, Value::INTEGER(0));
		NumericStats::SetMax(stats, Value::INTEGER(int32_t(column + 1)));
		return make_uniq<BaseStatistics>(std::move(stats));
	};
	auto root = memo.InsertLogicalPlan(std::move(scan));
	auto source = memo.GetRepresentativeExpressionId(root);
	auto copy = memo.GetOperatorSnapshot(source).CopyOperatorWithoutChildren();
	NativeCandidatePlan variant;
	variant.AddScanExpression(NativeOperatorSnapshot::CaptureOperator(std::move(copy)).snapshot, source);
	auto inserted = memo.InsertEquivalentPlan(root, std::move(variant));
	REQUIRE(inserted);
	auto member = inserted->expression;
	REQUIRE(member != memo.GetRepresentativeExpressionId(root));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto cached = provider.GetExpressionStatistics(member);
	auto baseline = budget.GetMandatoryWorkCount();
	NativeStatisticsSnapshot direct(provider.GetVersion(), root, cached, budget, memo.GetLogicalPropertiesVersion(root),
	                                {});
	auto before = budget.GetMandatoryWorkCount();
	auto selected = provider.GetPlanStatisticsSnapshot(member, root, {});
	CHECK(budget.GetMandatoryWorkCount() - before < before - baseline + width);
	REQUIRE(selected->bindings == memo.GetOriginalOutputBindings(root));
	REQUIRE(selected->GetColumns().size() == width);
	REQUIRE(selected->GetColumns().front().statistics);
	CHECK(NumericStats::Max(*selected->GetColumns().front().statistics) == Value::INTEGER(1));
	CHECK(*selected == direct);
	auto exported = selected->CopyStatistics(budget);
	REQUIRE(exported.relation.columns.front().base_stats);
	NumericStats::SetMax(*exported.relation.columns.front().base_stats, Value::INTEGER(5));
	auto repeated = provider.GetPlanStatisticsSnapshot(member, root, {});
	CHECK(*repeated == *selected);
	CHECK(*calls == 1);
	con.Rollback();
}

TEST_CASE("CBO binding lookup resumes a frozen prefix and keeps the first duplicate",
          "[cbo][cbo_statistics][cbo_binding_prefix]") {
	BindingPrefixIndex index;
	vector<ColumnBinding> bindings;
	for (idx_t i = 0; i < 128; i++) {
		bindings.emplace_back(TableIndex(1), ProjectionIndex(i % 64));
	}
	idx_t work = 0;
	auto checkpoint = [&]() {
		work++;
	};
	CHECK(index.Find(bindings, bindings[7], checkpoint) == optional_idx(7));
	CHECK(work == 8);
	const ColumnBinding missing(TableIndex(2), ProjectionIndex(0));
	CHECK_THROWS_MATCHES(
	    index.Find(bindings, missing,
	               [&]() {
		               if (work == 32) {
			               throw InterruptException();
		               }
		               checkpoint();
	               }),
	    std::exception,
	    ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains(InterruptException::INTERRUPT_MESSAGE)));
	CHECK_FALSE(index.Find(bindings, missing, checkpoint).IsValid());
	for (idx_t i = 0; i < bindings.size(); i++) {
		CHECK(index.Find(bindings, bindings[i], checkpoint) == optional_idx(i % 64));
	}
	CHECK(work == bindings.size());
	BindingPrefixIndex reordered;
	std::swap(bindings[0], bindings[63]);
	CHECK(reordered.Find(bindings, bindings[62], checkpoint) == optional_idx(62));
	CHECK_FALSE(reordered.Find(bindings, missing, checkpoint).IsValid());
	CHECK(reordered.Find(bindings, bindings[64], checkpoint) == optional_idx(63));
	CHECK(reordered.Find(bindings, bindings[127], checkpoint) == optional_idx(0));
	CHECK(work == 2 * bindings.size());
}

TEST_CASE("CBO wide projections inherit reordered and repeated column bounds",
          "[cbo][cbo_statistics][cbo_binding_prefix]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto scan = StatisticsScan(make_shared_ptr<idx_t>(0), true, LogicalType::INTEGER, 64);
	scan->function.statistics = [](ClientContext &, const FunctionData *, column_t id) {
		auto stats = NumericStats::CreateUnknown(LogicalType::INTEGER);
		NumericStats::SetMin(stats, Value::INTEGER(NumericCast<int32_t>(id)));
		NumericStats::SetMax(stats, Value::INTEGER(NumericCast<int32_t>(id)));
		return make_uniq<BaseStatistics>(std::move(stats));
	};
	vector<unique_ptr<Expression>> columns;
	for (idx_t i = 0; i < 128; i++) {
		columns.push_back(make_uniq<BoundColumnRefExpression>(
		    LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(63 - i % 64))));
	}
	auto plan = make_uniq<LogicalProjection>(TableIndex(2), std::move(columns));
	plan->children.push_back(std::move(scan));
	plan->ResolveOperatorTypes();
	auto root = memo.InsertLogicalPlan(std::move(plan));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto view = provider.GetGroupStatistics(root);
	REQUIRE(view.columns.size() == 128);
	for (idx_t i = 0; i < view.columns.size(); i++) {
		REQUIRE(view.columns[i].statistics);
		CHECK(NumericStats::Min(*view.columns[i].statistics) == Value::INTEGER(NumericCast<int32_t>(63 - i % 64)));
	}
	con.Rollback();
}

TEST_CASE("CBO estimates repeated equality keys from both input domains",
          "[cbo][cbo_statistics][cbo_join_multiplicity]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE fact AS SELECT i % 50 AS k, i AS v FROM range(5000) t(i)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE dim AS SELECT i AS k FROM range(50) t(i)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE shifted AS SELECT 50 + k AS k FROM fact"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE nullable_keys AS SELECT nullif(k, 0) AS k FROM fact"));
	REQUIRE_NO_FAIL(con.Query("ANALYZE"));
	con.BeginTransaction();
	auto estimate = [&](const string &input) {
		Memo memo;
		auto plan = BindStatisticsQuery(con, "SELECT * FROM fact l JOIN " + input);
		while (plan->type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
			auto child = std::move(plan->children.at(0));
			plan = std::move(child);
		}
		auto root = memo.InsertLogicalPlan(std::move(plan));
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider provider(*con.context, memo, budget);
		return provider.GetGroupStatistics(root).relation.cardinality.GetDouble();
	};
	auto rows = estimate("fact r ON l.k = r.k");
	CHECK(rows >= 400000);
	CHECK(rows <= 600000);
	CHECK(estimate("fact r ON l.k = r.k AND l.k = r.k") == rows);
	CHECK(estimate("dim d ON l.k = d.k JOIN fact r ON l.k = r.k AND d.k = r.k") == rows);
	CHECK(estimate("dim d ON l.k = d.k JOIN fact r ON d.k = r.k AND l.k = r.k") == rows);
	CHECK(estimate("dim d ON l.k = d.k JOIN fact r ON l.k = r.k AND d.k = r.v") == 5000);
	CHECK(estimate("dim d ON l.k = d.k JOIN fact r ON l.k = r.k AND l.v = r.k") == 5000);
	CHECK(estimate("fact r ON l.k = r.k AND l.v = r.v") == 5000);
	CHECK(estimate("dim r ON l.k = r.k") == 5000);
	CHECK(estimate("shifted r ON l.k = r.k") == 5000);
	CHECK(estimate("nullable_keys r ON l.k = r.k") == 5000);
	Memo memo;
	auto plan = BindStatisticsQuery(
	    con, "SELECT * FROM (SELECT d.k::HUGEINT AS a, l.k::HUGEINT AS b FROM fact l JOIN dim d ON l.k=d.k) x "
	         "JOIN (SELECT k::HUGEINT AS k FROM fact) r ON x.a=r.k AND x.b=r.k");
	while (plan->type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		auto child = std::move(plan->children.at(0));
		plan = std::move(child);
	}
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto inputs = memo.GetChildGroups(expression);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	vector<shared_ptr<const NativeStatisticsSnapshot>> selected;
	for (auto group : inputs) {
		selected.push_back(provider.GetGroupStatisticsSnapshot(group));
	}
	auto proven = provider.GetPlanStatisticsSnapshot(expression, root, selected);
	REQUIRE(proven->cardinality.GetDouble() == rows);
	auto view = selected[0]->CopyStatistics(budget);
	REQUIRE(view.columns.size() == 2);
	REQUIRE(view.columns[0].equality_group != DConstants::INVALID_INDEX);
	REQUIRE(view.columns[0].equality_group == view.columns[1].equality_group);
	view.columns[1].equality_group = DConstants::INVALID_INDEX;
	auto unproven = provider.CreateSnapshot(inputs[0], view, budget);
	CHECK_FALSE(*unproven == *selected[0]);
	selected[0] = unproven;
	auto fallback = provider.GetPlanStatisticsSnapshot(expression, root, selected);
	CHECK(fallback->estimated_rows == 5000);
	CHECK(fallback->max_cardinality.IsValid() == proven->max_cardinality.IsValid());
	if (fallback->max_cardinality.IsValid() && proven->max_cardinality.IsValid()) {
		CHECK(fallback->max_cardinality.GetIndex() == proven->max_cardinality.GetIndex());
	}
	con.Rollback();
}

TEST_CASE("CBO fixed join keys lose multiplicity evidence independently of input row counts",
          "[cbo][cbo_statistics][cbo_join_snapshot]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE keys_l AS SELECT i AS v, i%10 AS k FROM range(1000) t(i)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE keys_r AS SELECT i%10 AS k, i AS v FROM range(1000) t(i)"));
	REQUIRE_NO_FAIL(con.Query("ANALYZE"));
	con.BeginTransaction();
	Memo memo;
	auto plan =
	    BindStatisticsQuery(con, "SELECT * FROM (SELECT v,k FROM keys_l) l JOIN (SELECT k,v FROM keys_r) r ON l.k=r.k");
	while (plan->type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		auto child = std::move(plan->children.at(0));
		plan = std::move(child);
	}
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto inputs = memo.GetChildGroups(expression);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	vector<shared_ptr<const NativeStatisticsSnapshot>> children;
	for (auto group : inputs) {
		children.push_back(provider.GetGroupStatisticsSnapshot(group));
	}
	auto canonical = provider.GetGroupStatisticsSnapshot(root);
	REQUIRE(canonical->estimated_rows > 50000);
	for (idx_t side = 0; side < 2; side++) {
		CAPTURE(side);
		auto selected = children;
		auto view = children[side]->CopyStatistics(budget);
		auto &columns = view.relation.columns;
		REQUIRE(columns.size() == 2);
		const idx_t key = 1 - side;
		REQUIRE(columns[key].total_domain.distinct_count < 20);
		columns[side].base_stats.reset();
		selected[side] = provider.CreateSnapshot(inputs[side], view, budget);
		auto payload = provider.GetPlanStatisticsSnapshot(expression, root, selected);
		CHECK(payload->estimated_rows == canonical->estimated_rows);
		columns[key].base_stats.reset();
		selected[side] = provider.CreateSnapshot(inputs[side], view, budget);
		CHECK(selected[side]->estimated_rows == children[side]->estimated_rows);
		auto changed = provider.GetPlanStatisticsSnapshot(expression, root, selected);
		CHECK(changed->estimated_rows == 1000);
		CHECK(changed->bindings == canonical->bindings);
		CHECK(changed->max_cardinality == canonical->max_cardinality);
		CHECK(provider.GetPlanStatisticsSnapshot(expression, root, children) == canonical);
	}
	con.Rollback();
}

TEST_CASE("CBO cross product filters use a measured key domain only for independent expressions",
          "[cbo][cbo_statistics][cbo_cross_domain]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto estimate = [&](const string &predicate) {
		Memo memo;
		auto plan =
		    BindStatisticsQuery(con, "SELECT * FROM range(100) l(i) CROSS JOIN range(10) r(j) WHERE " + predicate);
		auto root = memo.InsertLogicalPlan(std::move(plan));
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider provider(*con.context, memo, budget);
		return provider.GetGroupStatistics(root).relation.cardinality.GetDouble();
	};
	CHECK(estimate("i=j+1") == 10);
	CHECK(estimate("j+1=i") == 10);
	CHECK(estimate("j=i+1") == 100);
	CHECK(estimate("i=i+1") == 200);
	CHECK(estimate("i=i+j") == 200);
	CHECK(estimate("i IS NOT DISTINCT FROM j+1") == 200);
	con.Rollback();
}

TEST_CASE("CBO comparison joins require both canonical inputs for snapshot reuse",
          "[cbo][cbo_statistics][cbo_join_snapshot]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto plan = BindStatisticsQuery(con, "SELECT * FROM range(10) l(i) JOIN range(5) r(j) ON i = j");
	while (plan->type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		auto child = std::move(plan->children.at(0));
		plan = std::move(child);
	}
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto inputs = memo.GetChildGroups(expression);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto left = provider.GetGroupStatisticsSnapshot(inputs[0]);
	auto right = provider.GetGroupStatisticsSnapshot(inputs[1]);
	auto canonical = provider.GetGroupStatisticsSnapshot(root);
	auto before = budget.GetMandatoryWorkCount();
	auto selected = provider.GetPlanStatisticsSnapshot(expression, root, {left, right});
	auto work = budget.GetMandatoryWorkCount() - before;
	CHECK(selected == canonical);
	for (idx_t i = 0; i < 2; i++) {
		vector<shared_ptr<const NativeStatisticsSnapshot>> children {left, right};
		children[i] = provider.CreateSnapshot(inputs[i], provider.GetGroupStatistics(inputs[i]), budget);
		before = budget.GetMandatoryWorkCount();
		auto derived = provider.GetPlanStatisticsSnapshot(expression, root, children);
		CHECK(derived != canonical);
		CHECK(*derived == *canonical);
		CHECK(work < budget.GetMandatoryWorkCount() - before);
	}
	CHECK(provider.GetPlanStatisticsSnapshot(expression, root, {left, right}, {{left, 1}}) != canonical);
	REQUIRE_THROWS(provider.GetPlanStatisticsSnapshot(expression, root, {right, left}));
	con.Rollback();
	REQUIRE_THROWS(provider.GetPlanStatisticsSnapshot(expression, root, {left, right}));
}

TEST_CASE("CBO representative unary operators reuse only the canonical child population",
          "[cbo][cbo_statistics][cbo_representative_projection]") {
	const bool known = GENERATE(false, true);
	enum class Shape { PROJECTION, FILTER, GROUP, SETS, ORDER, WINDOW, LIMIT };
	const auto shape = GENERATE(Shape::PROJECTION, Shape::FILTER, Shape::GROUP, Shape::SETS, Shape::ORDER,
	                            Shape::WINDOW, Shape::LIMIT);
	CAPTURE(known, shape);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	unique_ptr<LogicalOperator> plan;
	if (shape == Shape::ORDER) {
		vector<BoundOrderByNode> orders;
		orders.emplace_back(OrderType::DESCENDING, OrderByNullType::NULLS_LAST,
		                    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER,
		                                                        ColumnBinding(TableIndex(1), ProjectionIndex(0))));
		auto order = make_uniq<LogicalOrder>(std::move(orders));
		order->projection_map = {ProjectionIndex(63), ProjectionIndex(0)};
		plan = std::move(order);
	} else if (shape == Shape::WINDOW) {
		auto bound = BindStatisticsQuery(con, "SELECT row_number() OVER ()");
		while (bound->type != LogicalOperatorType::LOGICAL_WINDOW) {
			auto child = std::move(bound->children.at(0));
			bound = std::move(child);
		}
		auto window = make_uniq<LogicalWindow>(TableIndex(2), optional_idx());
		window->expressions = std::move(bound->expressions);
		plan = std::move(window);
	} else if (shape == Shape::LIMIT) {
		plan = make_uniq<LogicalLimit>(BoundLimitNode::ConstantValue(7), BoundLimitNode::ConstantValue(2));
	} else if (shape == Shape::FILTER) {
		auto key =
		    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0)));
		auto predicate = BoundComparisonExpression::Bind(*con.context, ExpressionType::COMPARE_EQUAL, std::move(key),
		                                                 make_uniq<BoundConstantExpression>(Value::INTEGER(7)));
		auto selection = make_uniq<LogicalFilter>(std::move(predicate));
		selection->projection_map = {ProjectionIndex(63), ProjectionIndex(0)};
		plan = std::move(selection);
	} else if (shape == Shape::GROUP || shape == Shape::SETS) {
		auto aggregate = make_uniq<LogicalAggregate>(TableIndex(2), TableIndex(3), vector<unique_ptr<Expression>> {});
		aggregate->groups.push_back(make_uniq<BoundColumnRefExpression>(
		    LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(63))));
		if (shape == Shape::SETS) {
			aggregate->grouping_sets = {GroupingSet {ProjectionIndex(0)}, GroupingSet {}};
		}
		plan = std::move(aggregate);
	} else {
		vector<unique_ptr<Expression>> columns;
		for (auto slot : ProjectionIndex::GetIndexes(64)) {
			columns.push_back(
			    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(1), slot)));
		}
		plan = make_uniq<LogicalProjection>(TableIndex(2), std::move(columns));
	}
	plan->children.push_back(StatisticsScan(make_shared_ptr<idx_t>(0), known, LogicalType::INTEGER, 64));
	plan->ResolveOperatorTypes();
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto input = memo.GetChildGroups(expression)[0];
	auto outer = memo.InsertLogicalPlan(StatisticsConstants(9, false));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto child = provider.GetGroupStatisticsSnapshot(input);
	auto group = provider.GetGroupStatisticsSnapshot(root);
	auto independent = provider.CreateSnapshot(input, provider.GetGroupStatistics(input), budget);
	const auto start = budget.GetMandatoryWorkCount();
	auto derived = provider.GetPlanStatisticsSnapshot(expression, root, {independent});
	REQUIRE(derived != group);
	REQUIRE(*derived == *group);
	const auto before = budget.GetMandatoryWorkCount();
	auto selected = provider.GetPlanStatisticsSnapshot(expression, root, {child});
	CHECK(selected == group);
	CHECK(budget.GetMandatoryWorkCount() - before < (before - start) / 2);
	if (shape == Shape::ORDER || shape == Shape::WINDOW || shape == Shape::LIMIT) {
		auto changed = child->CopyStatistics(budget);
		RelationStatisticsHelper::ApplyCardinality(changed.relation, CardinalityValue(3));
		changed.rows = 3;
		auto alternative = provider.CreateSnapshot(input, changed, budget);
		auto result = provider.GetPlanStatisticsSnapshot(expression, root, {alternative});
		REQUIRE(result != group);
		CHECK(result->estimated_rows == (shape == Shape::LIMIT ? 1 : 3));
		CHECK(provider.GetPlanStatisticsSnapshot(expression, root, {child}) == group);
	}
	auto frame = provider.GetGroupStatisticsSnapshot(outer);
	auto scoped = provider.GetPlanStatisticsSnapshot(expression, root, {child}, {{frame, 1}});
	REQUIRE(scoped->dependencies.size() == 1);
	CHECK(scoped->dependencies[0].group == outer);
	REQUIRE_THROWS_WITH(provider.GetPlanStatisticsSnapshot(expression, root, {frame}), Catch::Contains("foreign"));
	con.Rollback();
	REQUIRE_THROWS_WITH(provider.GetPlanStatisticsSnapshot(expression, root, {child}),
	                    Catch::Contains("stale CBO statistics"));
}

static unique_ptr<LogicalGet> CompressibleStatisticsScan(const shared_ptr<idx_t> &calls, idx_t table) {
	auto input = StatisticsScan(calls, true);
	input->function.statistics = [](ClientContext &, const FunctionData *, column_t) {
		auto stats = NumericStats::CreateUnknown(LogicalType::INTEGER);
		NumericStats::SetMin(stats, Value::INTEGER(1));
		NumericStats::SetMax(stats, Value::INTEGER(10));
		return make_uniq<BaseStatistics>(std::move(stats));
	};
	input->table_index = TableIndex(table);
	return input;
}

TEST_CASE("CBO aggregate compression and range splits require grouping keys",
          "[cbo][cbo_statistics][cbo_compression_root]") {
	const bool grouped = GENERATE(false, true);
	const bool partition = GENERATE(false, true);
	CAPTURE(grouped, partition);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	auto calls = make_shared_ptr<idx_t>(0);
	auto input = CompressibleStatisticsScan(calls, 1);
	auto bound = BindStatisticsQuery(con, "SELECT count(*)");
	optional_ptr<LogicalOperator> source = *bound;
	while (source->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		REQUIRE(source->children.size() == 1);
		source = *source->children.front();
	}
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(source->expressions.at(0)->Copy());
	auto aggregate = make_uniq<LogicalAggregate>(TableIndex(2), TableIndex(3), std::move(expressions));
	if (grouped) {
		aggregate->groups.push_back(
		    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, input->GetColumnBindings().front()));
	}
	aggregate->children.push_back(std::move(input));
	aggregate->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(aggregate));
	auto expression = memo.GetRepresentativeExpressionId(root);
	NativeRuleRegistry registry;
	if (partition) {
		RegisterNativePartitionedExecutionRules(registry);
	} else {
		RegisterNativeCompressionRules(registry);
	}
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(*calls == 0);
	for (idx_t rule = 0; rule < registry.GetRuleCount(); rule++) {
		REQUIRE(search.ApplyRule(expression, RuleId(rule)) == NativeRuleResult::COMPLETED);
	}
	CHECK(*calls == (grouped ? 1 : 0));
	CHECK(search.GetRuleTriggers().size() == (grouped ? 1 : 0));
	CHECK(search.GetCandidateRecords().empty() == (partition || !grouped));
	con.Rollback();
}

TEST_CASE("CBO skips MARK compression before reading statistics and retains filtering join alternatives",
          "[cbo][cbo_statistics][cbo_compression_root]") {
	const auto type = GENERATE(JoinType::MARK, JoinType::SEMI, JoinType::ANTI, JoinType::INNER);
	CAPTURE(type);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	auto calls = make_shared_ptr<idx_t>(0);
	auto join = make_uniq<LogicalComparisonJoin>(type);
	if (type == JoinType::MARK) {
		join->mark_index = TableIndex(3);
	}
	for (idx_t i = 1; i <= 2; i++) {
		join->AddChild(CompressibleStatisticsScan(calls, i));
	}
	join->conditions.emplace_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0))),
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(2), ProjectionIndex(0))),
	    ExpressionType::COMPARE_EQUAL);
	join->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(join));
	auto expression = memo.GetRepresentativeExpressionId(root);
	NativeRuleRegistry registry;
	RegisterNativeCompressionRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(*calls == 0);
	for (idx_t rule = 0; rule < registry.GetRuleCount(); rule++) {
		REQUIRE(search.ApplyRule(expression, RuleId(rule)) == NativeRuleResult::COMPLETED);
	}
	CHECK((*calls == 0) == (type == JoinType::MARK));
	CHECK(search.GetRuleTriggers().empty() == (type == JoinType::MARK));
	CHECK(search.GetCandidateRecords().empty() == (type == JoinType::MARK));
	con.Rollback();
}

TEST_CASE("CBO compression bindings share query-owned source statistics",
          "[cbo][cbo_statistics][cbo_rule_statistics_service]") {
	const bool expired = GENERATE(false, true);
	const bool stages = GENERATE(false, true);
	CAPTURE(expired, stages);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto calls = make_shared_ptr<idx_t>(0);
	auto input = memo.InsertLogicalPlan(StatisticsScan(calls, true));
	vector<GroupExpressionId> roots;
	for (auto direction : {OrderType::ASCENDING, OrderType::DESCENDING}) {
		vector<BoundOrderByNode> orders;
		orders.emplace_back(
		    direction, OrderByNullType::NULLS_LAST,
		    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, memo.GetOriginalOutputBindings(input)[0]));
		auto plan = make_uniq<LogicalOrder>(std::move(orders));
		plan->children.push_back(memo.CopyRepresentativePlan(input));
		plan->ResolveOperatorTypes();
		auto root =
		    memo.InsertGroupExpression(NativeOperatorSnapshot::CaptureOperator(std::move(plan)).snapshot, {input});
		roots.push_back(root.expression);
	}
	NativeRuleRegistry registry;
	RegisterNativeCompressionRules(registry);
	NativeRulePolicy policy;
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry, policy);
	REQUIRE(*calls == 0);
	for (idx_t index = 0; index < roots.size(); index++) {
		auto root = roots[index];
		if (stages) {
			search.GetMemoSearch().Prepare(17 + index);
		}
		for (idx_t rule = 0; rule < registry.GetRuleCount(); rule++) {
			REQUIRE(search.ApplyRule(root, RuleId(rule)) == NativeRuleResult::COMPLETED);
		}
		CHECK(*calls == 1);
	}
	REQUIRE(search.GetRuleTriggers().size() == 2);
	for (auto &trigger : search.GetRuleTriggers()) {
		CHECK(trigger.legal);
		CHECK(trigger.completed);
	}
	auto order_rule = search.GetRuleTriggers()[0].rule;
	con.Rollback();
	if (expired) {
		CHECK_THROWS_WITH(search.ApplyRule(roots[0], order_rule), Catch::Contains("stale CBO statistics"));
	}
}

TEST_CASE("CBO rule statistics reuse the injected service without caching selected children as group statistics",
          "[cbo][cbo_statistics][cbo_rule_statistics_service]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto calls = make_shared_ptr<idx_t>(0);
	auto input = memo.InsertLogicalPlan(StatisticsScan(calls, true));
	vector<BoundOrderByNode> orders;
	orders.emplace_back(
	    OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, memo.GetOriginalOutputBindings(input)[0]));
	auto order = make_uniq<LogicalOrder>(std::move(orders));
	order->children.push_back(memo.CopyRepresentativePlan(input));
	order->ResolveOperatorTypes();
	auto root = memo.InsertGroupExpression(NativeOperatorSnapshot::CaptureOperator(std::move(order)).snapshot, {input});
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget, 19);
	auto view = statistics.GetGroupStatistics(input);
	REQUIRE(view.GetEstimatedRows() == 12);
	REQUIRE(*calls == 1);
	RelationStatisticsHelper::ApplyCardinality(view.relation, 3);
	view.rows = view.GetEstimatedRows();
	auto selected = statistics.CreateSnapshot(input, view, budget);
	auto fixed = statistics.GetPlanStatisticsSnapshot(root.expression, root.group, {selected});
	REQUIRE(fixed->estimated_rows == 3);
	NativeRuleDefinition rule;
	rule.name = "query_statistics_service";
	rule.dependency = NativeRuleDependency::BINDING_STATISTICS;
	rule.pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_ORDER_BY, {MemoPattern::CreateGroupPattern()});
	rule.legal = [](const MemoBinding &, NativeRuleContext &) {
		return true;
	};
	idx_t reads = 0;
	rule.generate = [&](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &) {
		reads++;
		CHECK(&context.GetStatistics() == &statistics);
		CHECK(context.GetStatistics().GetVersion().parameters == 19);
		CHECK(context.GetStatistics().GetGroupStatistics(binding.group).GetEstimatedRows() == 12);
	};
	NativeRuleRegistry registry;
	auto id = registry.RegisterRule(std::move(rule));
	NativeRulePolicy policy;
	NativeRuleSearch search(optimizer, memo, budget, registry, policy, statistics);
	REQUIRE(search.ApplyRule(root.expression, id) == NativeRuleResult::COMPLETED);
	CHECK(reads == 1);
	CHECK(*calls == 1);
	CHECK(fixed->estimated_rows == 3);
	CHECK(fixed->HasCurrentGroup(memo, budget));
	CHECK(statistics.GetGroupStatistics(root.group).GetEstimatedRows() == 12);
	con.Rollback();
}

TEST_CASE("CBO rule statistics reject services from another Memo budget or connection",
          "[cbo][cbo_statistics][cbo_rule_statistics_service]") {
	const idx_t foreign = GENERATE(idx_t(0), idx_t(1), idx_t(2));
	CAPTURE(foreign);
	DuckDB db(nullptr);
	Connection con(db);
	Connection other(db);
	con.BeginTransaction();
	other.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	Memo other_memo;
	memo.InsertLogicalPlan(StatisticsConstants(1, false));
	other_memo.InsertLogicalPlan(StatisticsConstants(2, false));
	SearchBudget budget(*con.context, 100000);
	SearchBudget other_budget(*con.context, 100000);
	SearchBudget other_context_budget(*other.context, 100000);
	unique_ptr<NativeStatisticsProvider> statistics;
	if (foreign == 0) {
		statistics = make_uniq<NativeStatisticsProvider>(*con.context, other_memo, budget);
	} else if (foreign == 1) {
		statistics = make_uniq<NativeStatisticsProvider>(*con.context, memo, other_budget);
	} else {
		statistics = make_uniq<NativeStatisticsProvider>(*other.context, memo, other_context_budget);
	}
	NativeRuleRegistry registry;
	CHECK_THROWS_WITH(NativeRuleSearch(optimizer, memo, budget, registry, nullopt, *statistics),
	                  Catch::Contains("another CBO session"));
	RegisterNativeCompressionRules(registry);
	CHECK(registry.GetRuleCount() == 4);
	other.Rollback();
	con.Rollback();
}

TEST_CASE("CBO layout-only rules keep their statistics service lazy",
          "[cbo][cbo_statistics][cbo_rule_statistics_service]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(StatisticsConstants(1, false));
	NativeRuleDefinition rule;
	rule.name = "layout_service_lifetime";
	rule.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                  {MemoPattern::CreateGroupPattern()});
	rule.legal = [](const MemoBinding &, NativeRuleContext &) {
		return false;
	};
	rule.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	NativeRuleRegistry registry;
	auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeRulePolicy policy;
	NativeRuleSearch search(optimizer, memo, budget, registry, policy);
	con.Rollback();
	CHECK(search.ApplyRule(memo.GetRepresentativeExpressionId(root), id) == NativeRuleResult::COMPLETED);
	CHECK(search.GetRuleTriggers().size() == 1);
}

TEST_CASE("CBO caps a grouping CASE only for constant results", "[cbo][cbo_statistics][cbo_case_domain]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto rows = [&](const string &keys) {
		Memo memo;
		auto root =
		    memo.InsertLogicalPlan(BindStatisticsQuery(con, "SELECT count(*) FROM range(1000) t(i) GROUP BY " + keys));
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider provider(*con.context, memo, budget);
		return provider.GetGroupStatistics(root).GetEstimatedRows();
	};
	const string key = "CASE WHEN i<10 THEN 'small' WHEN i<50 THEN 'medium' ELSE 'large' END";
	CHECK(rows(key) == 3);
	CHECK(rows("CASE WHEN i<10 THEN 'small' ELSE NULL END") <= 2);
	CHECK(rows("CASE WHEN i<10 THEN 'small' ELSE i::VARCHAR END") > 2);
	CHECK(rows(key + ", i") > 3);
	CHECK(rows("GROUPING SETS ((" + key + "),())") > 3);
	auto projected = [&](const string &expr) {
		Memo memo;
		auto root = memo.InsertLogicalPlan(BindStatisticsQuery(
		    con, "SELECT count(*) FROM (SELECT " + expr + " AS bucket FROM range(1000) t(i)) s GROUP BY bucket"));
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider provider(*con.context, memo, budget);
		return provider.GetGroupStatistics(root).GetEstimatedRows();
	};
	CHECK(projected(key) == 3);
	CHECK(projected("CASE WHEN i<10 THEN 'small' ELSE NULL END") <= 2);
	CHECK(projected("CASE WHEN i<10 THEN 'small' ELSE i::VARCHAR END") > 2);
	con.Rollback();
}

TEST_CASE("CBO bounds grouped rows by complete integer key domains", "[cbo][cbo_statistics][cbo_group_domain_bound]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE domain_keys AS SELECT i%10 k, if(i=20,NULL,i%2=1) b, "
	              "if(i=0,4294967295,0)::BIGINT u, if(i=1,4294967295,0)::BIGINT v, "
	              "if(i=0,9223372036854775807,-9223372036854775808)::BIGINT z, "
	              "if(i=0,NULL,if(i=1,9223372036854775807,-9223372036854775807))::BIGINT w FROM range(10000) t(i)"));
	con.BeginTransaction();
	auto maximum = [&](const string &keys) {
		Memo memo;
		auto root =
		    memo.InsertLogicalPlan(BindStatisticsQuery(con, "SELECT count(*) FROM domain_keys GROUP BY " + keys));
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider provider(*con.context, memo, budget);
		return provider.GetGroupStatisticsSnapshot(root)->max_cardinality;
	};
	CHECK(maximum("k") == optional_idx(10));
	CHECK(maximum("b") == optional_idx(3));
	CHECK(maximum("k,b") == optional_idx(30));
	CHECK(maximum("b, CASE WHEN k<5 THEN 'low' ELSE 'high' END") == optional_idx(6));
	CHECK(maximum("CASE WHEN k<5 THEN 1 ELSE NULL END, b") == optional_idx(6));
	CHECK(maximum("b, CASE WHEN k<5 THEN 1 ELSE k END") == optional_idx(10000));
	CHECK(maximum("u") == optional_idx(10000));
	CHECK(maximum("u,v") == optional_idx(10000));
	CHECK(maximum("z") == optional_idx(10000));
	CHECK(maximum("w") == optional_idx(10000));
	CHECK(maximum("()") == optional_idx(1));
	CHECK(maximum("GROUPING SETS ((k),(k),())") == optional_idx(20001));
	con.Rollback();
}

TEST_CASE("CBO bounds grouped estimates by the selected key domain", "[cbo][cbo_statistics][cbo_group_key_bound]") {
	const bool grouping_sets = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	const idx_t width = GENERATE(1, 64);
	const auto key = width - 1;
	auto input = StatisticsScan(make_shared_ptr<idx_t>(0), true, LogicalType::INTEGER, width);
	input->function.statistics = [](ClientContext &, const FunctionData *, column_t slot) {
		auto metadata = NumericStats::CreateUnknown(LogicalType::INTEGER);
		NumericStats::SetMin(metadata, Value::INTEGER(10 + NumericCast<int32_t>(slot)));
		NumericStats::SetMax(metadata, Value::INTEGER(13 + NumericCast<int32_t>(slot)));
		metadata.SetDistinctCount(10);
		return make_uniq<BaseStatistics>(std::move(metadata));
	};
	auto aggregate = make_uniq<LogicalAggregate>(TableIndex(2), TableIndex(3), vector<unique_ptr<Expression>> {});
	aggregate->groups.push_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, input->GetColumnBindings().back()));
	if (grouping_sets) {
		aggregate->grouping_sets = {GroupingSet {ProjectionIndex(0)}, GroupingSet {}};
	}
	aggregate->children.push_back(std::move(input));
	aggregate->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(aggregate));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto result = provider.GetGroupStatistics(root);
	CHECK(result.GetEstimatedRows() == (grouping_sets ? 6 : 5));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto child = provider.GetGroupStatisticsSnapshot(memo.GetChildGroups(expression)[0]);
	const auto before = budget.GetMandatoryWorkCount();
	auto selected = provider.GetPlanStatistics(expression, {child});
	const auto work = budget.GetMandatoryWorkCount() - before;
	CAPTURE(width, grouping_sets, work);
	REQUIRE(selected.GetEstimatedRows() == result.GetEstimatedRows());
	REQUIRE(selected.columns[0].statistics);
	CHECK(NumericStats::Min(*selected.columns[0].statistics) == Value::INTEGER(10 + NumericCast<int32_t>(key)));
	CHECK(NumericStats::Max(*selected.columns[0].statistics) == Value::INTEGER(13 + NumericCast<int32_t>(key)));
	if (width > 1) {
		// Validation, isolation, remapping and group layout checks still visit the full input.
		CHECK(work < 5 * width);
	}
	auto canonical = provider.GetGroupStatisticsSnapshot(root);
	auto varied = child->CopyStatistics(budget);
	auto range = NumericStats::CreateUnknown(LogicalType::INTEGER);
	NumericStats::SetMin(range, Value::INTEGER(-7));
	NumericStats::SetMax(range, Value::INTEGER(-4));
	varied.columns[key].statistics = make_shared_ptr<const BaseStatistics>(std::move(range));
	auto alternative = provider.CreateSnapshot(memo.GetChildGroups(expression)[0], varied, budget);
	auto derived = provider.GetPlanStatisticsSnapshot(expression, root, {alternative});
	REQUIRE(derived != canonical);
	REQUIRE(derived->GetColumns()[0].statistics);
	CHECK(NumericStats::Min(*derived->GetColumns()[0].statistics) == Value::INTEGER(-7));
	CHECK(NumericStats::Max(*derived->GetColumns()[0].statistics) == Value::INTEGER(-4));
	CHECK(provider.GetPlanStatisticsSnapshot(expression, root, {child}) == canonical);
	auto estimate = provider.GetExpressionEstimate(expression);
	REQUIRE(estimate.grouping_set_rows.size() == result.grouping_set_rows.size());
	if (grouping_sets) {
		REQUIRE(estimate.grouping_set_rows.size() == 2);
	}
	for (idx_t i = 0; i < result.grouping_set_rows.size(); i++) {
		CHECK(estimate.grouping_set_rows[i].HasSameRepresentation(result.grouping_set_rows[i]));
	}
	estimate.grouping_set_rows.clear();
	CHECK(provider.GetExpressionEstimate(expression).grouping_set_rows.size() == result.grouping_set_rows.size());
	const auto input_group = memo.GetChildGroups(expression)[0];
	auto sibling = memo.CopyRepresentativePlan(root);
	sibling->Cast<LogicalAggregate>().group_index = TableIndex(4);
	auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(sibling));
	auto member = memo.InsertEquivalentExpression(root, std::move(captured.snapshot), {input_group}).expression;
	REQUIRE(member != expression);
	REQUIRE_FALSE(canonical->HasCurrentGroup(memo, budget));
	auto current = provider.GetGroupStatisticsSnapshot(root);
	auto refreshed = provider.GetGroupStatisticsSnapshot(input_group);
	auto independent = provider.CreateSnapshot(input_group, provider.GetGroupStatistics(input_group), budget);
	provider.GetExpressionEstimate(member);
	auto full = provider.GetPlanStatisticsSnapshot(member, root, {independent});
	auto remapped = provider.GetPlanStatisticsSnapshot(member, root, {refreshed});
	REQUIRE(remapped != current);
	CHECK(*remapped == *full);
	CHECK(remapped->bindings == current->bindings);
	CHECK(provider.GetPlanStatisticsSnapshot(expression, root, {refreshed}) == current);
	con.Rollback();
}

TEST_CASE("CBO native group statistics retain source derivations across unrelated logical insertions",
          "[cbo][cbo_statistics][cbo_statistics_lifetime]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto calls = make_shared_ptr<idx_t>(0);
	auto root = memo.InsertLogicalPlan(StatisticsScan(calls, true));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto before = provider.GetGroupStatisticsSnapshot(root);
	REQUIRE(*calls == 1);
	REQUIRE(before->estimated_rows == 12);
	memo.InsertLogicalPlan(StatisticsConstants(2, false));
	auto after = provider.GetGroupStatisticsSnapshot(root);
	CHECK_FALSE(after->version == before->version);
	CHECK(after->version == provider.GetVersion());
	CHECK(after->estimated_rows == 12);
	CHECK(provider.GetExpressionStatistics(memo.GetRepresentativeExpressionId(root)).GetEstimatedRows() == 12);
	CHECK(*calls == 1);
	CHECK(before->estimated_rows == 12);
	con.Rollback();
}

TEST_CASE("CBO native statistics reject frozen frames from rolled-back groups after numeric ID reuse",
          "[cbo][cbo_statistics][cbo_statistics_lifetime]") {
	const bool throws = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto source = memo.InsertLogicalPlan(StatisticsConstants(1, false));
	auto dummy = memo.GetChildGroups(memo.GetRepresentativeExpressionId(source))[0];
	vector<unique_ptr<Expression>> correlated_expressions;
	correlated_expressions.push_back(make_uniq<BoundColumnRefExpression>(
	    LogicalType::INTEGER, ColumnBinding(TableIndex(55), ProjectionIndex(0)), 1));
	auto correlated = make_uniq<LogicalProjection>(TableIndex(77), std::move(correlated_expressions));
	correlated->children.push_back(memo.CopyRepresentativePlan(source));
	correlated->ResolveOperatorTypes();
	auto outer = memo.InsertLogicalPlan(std::move(correlated));
	auto expression = memo.GetRepresentativeExpressionId(outer);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	NativeCandidatePlan candidate;
	auto child =
	    candidate.AddExpression(NativeOperatorSnapshot::CaptureOperator(StatisticsConstants(55, false)).snapshot,
	                            {NativeCandidateInput::ExistingGroup(dummy)});
	vector<unique_ptr<Expression>> expressions;
	for (auto slot : ProjectionIndex::GetIndexes(2)) {
		expressions.push_back(
		    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(55), slot)));
	}
	auto parent = make_uniq<LogicalProjection>(TableIndex(88), std::move(expressions));
	parent->children.push_back(StatisticsConstants(55, false));
	parent->ResolveOperatorTypes();
	candidate.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(parent)).snapshot,
	                        {NativeCandidateInput::NewExpression(child)});
	auto groups = memo.GetGroupCount();
	shared_ptr<const NativeStatisticsSnapshot> saved;
	idx_t calls = 0;
	auto permit = [&]() {
		if (++calls == 1) {
			return true;
		}
		saved = provider.GetGroupStatisticsSnapshot(GroupId(groups));
		if (throws) {
			throw InvalidInputException("cancel frozen statistics fixture");
		}
		return false;
	};
	if (throws) {
		CHECK_THROWS_WITH(memo.InsertEquivalentPlan(source, std::move(candidate), {}, permit),
		                  Catch::Contains("cancel frozen statistics fixture"));
	} else {
		CHECK_FALSE(memo.InsertEquivalentPlan(source, std::move(candidate), {}, permit));
	}
	REQUIRE(calls == 2);
	REQUIRE(saved);
	REQUIRE(memo.GetGroupCount() == groups);
	auto reused = memo.InsertLogicalPlan(StatisticsConstants(55, true));
	REQUIRE(reused.index == groups);
	REQUIRE(saved->version == provider.GetVersion());
	auto fresh = provider.GetGroupStatisticsSnapshot(reused);
	REQUIRE(fresh->GetColumns()[0].statistics);
	CHECK(NumericStats::Min(*fresh->GetColumns()[0].statistics) == Value::INTEGER(9));
	auto input = provider.GetGroupStatisticsSnapshot(source);
	CHECK_THROWS_WITH(provider.GetPlanStatistics(expression, {input}, {{saved, 1}}), Catch::Contains("stale"));
	con.Rollback();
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

TEST_CASE("CBO scan snapshots reuse the acquired source column statistics", "[cbo][cbo_statistics][cbo_scan_stats]") {
	const auto extended = GENERATE(false, true);
	const auto filtered = GENERATE(false, true);
	CAPTURE(extended, filtered);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto calls = make_shared_ptr<idx_t>(0);
	auto scan = StatisticsScan(calls, false, LogicalType::INTEGER, filtered ? 2 : 1);
	using Callback = unique_ptr<BaseStatistics> (*)(const FunctionData &, column_t);
	static const Callback acquire = [](const FunctionData &data, column_t column) {
		auto count = ++*data.Cast<StatisticsBindData>().metadata_calls;
		auto metadata = NumericStats::CreateUnknown(LogicalType::INTEGER);
		NumericStats::SetMin(metadata, Value::INTEGER(0));
		NumericStats::SetMax(metadata, Value::INTEGER(int32_t(10 * (count + column))));
		return make_uniq<BaseStatistics>(std::move(metadata));
	};
	if (extended) {
		scan->function.statistics_extended = [](ClientContext &, TableFunctionGetStatisticsInput &input) {
			return acquire(*input.bind_data, input.column_index.GetPrimaryIndex());
		};
	} else {
		scan->function.statistics = [](ClientContext &, const FunctionData *data, column_t column) {
			return acquire(*data, column);
		};
	}
	if (filtered) {
		scan->projection_ids = {ProjectionIndex(0)};
		for (idx_t column = 0; column < 2; column++) {
			scan->table_filters.PushFilter(
			    ProjectionIndex(column),
			    ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_LESSTHAN, Value::INTEGER(5)));
		}
		scan->ResolveOperatorTypes();
	}
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(scan));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	for (idx_t i = 0; i < 2; i++) {
		auto relation = provider.CopyGroupRelation(root);
		REQUIRE(relation.columns.size() == 1);
		REQUIRE(relation.columns[0].base_stats);
		CHECK(NumericStats::Max(*relation.columns[0].base_stats) == Value::INTEGER(10));
		NumericStats::SetMax(*relation.columns[0].base_stats, Value::INTEGER(3));
	}
	auto result = provider.GetGroupStatistics(root);
	REQUIRE(result.columns.size() == 1);
	REQUIRE(result.relation.columns[0].base_stats);
	REQUIRE(result.relation.columns[0].value_bounds);
	CHECK(NumericStats::Max(*result.relation.columns[0].base_stats) == Value::INTEGER(10));
	const auto upper = Value::INTEGER(filtered ? 4 : 10);
	CHECK(NumericStats::Min(*result.relation.columns[0].value_bounds) == Value::INTEGER(0));
	CHECK(NumericStats::Max(*result.relation.columns[0].value_bounds) == upper);
	REQUIRE(result.columns[0].statistics);
	CHECK(NumericStats::Max(*result.columns[0].statistics) == Value::INTEGER(10));
	CHECK(*calls == (filtered ? 2 : 1));

	auto snapshot = provider.GetGroupStatisticsSnapshot(root);
	const auto before = budget.GetMandatoryWorkCount();
	auto input = snapshot->CopyDerivationInput(budget);
	const auto after = budget.GetMandatoryWorkCount();
	auto exported = snapshot->CopyStatistics(budget);
	CHECK(budget.GetMandatoryWorkCount() - after == after - before + input.columns.size());
	REQUIRE(input.columns.size() == 1);
	REQUIRE(input.columns[0].statistics);
	CHECK(input.columns[0].statistics == snapshot->GetColumns()[0].statistics);
	CHECK(exported.columns[0].statistics != input.columns[0].statistics);
	REQUIRE(input.relation.columns[0].base_stats);
	NumericStats::SetMax(*input.relation.columns[0].base_stats, Value::INTEGER(2));
	REQUIRE(input.relation.columns[0].value_bounds);
	CHECK(NumericStats::Max(*input.relation.columns[0].value_bounds) == upper);
	input.columns[0].statistics.reset();
	auto second = snapshot->CopyDerivationInput(budget);
	REQUIRE(second.relation.columns[0].base_stats);
	CHECK(NumericStats::Max(*second.relation.columns[0].base_stats) == Value::INTEGER(10));
	REQUIRE(second.relation.columns[0].value_bounds);
	CHECK(NumericStats::Max(*second.relation.columns[0].value_bounds) == upper);
	REQUIRE(second.columns[0].statistics);
	CHECK(NumericStats::Max(*second.columns[0].statistics) == Value::INTEGER(10));
	CHECK(*calls == (filtered ? 2 : 1));
	con.Rollback();
}

TEST_CASE("CBO scan snapshots preserve absent and mismatched source statistics",
          "[cbo][cbo_statistics][cbo_scan_stats]") {
	const auto mismatched = GENERATE(false, true);
	CAPTURE(mismatched);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto calls = make_shared_ptr<idx_t>(0);
	auto scan = StatisticsScan(calls, false);
	if (mismatched) {
		scan->function.statistics = [](ClientContext &, const FunctionData *data, column_t) {
			++*data->Cast<StatisticsBindData>().metadata_calls;
			return make_uniq<BaseStatistics>(NumericStats::CreateUnknown(LogicalType::BIGINT));
		};
	} else {
		scan->function.statistics = [](ClientContext &, const FunctionData *data,
		                               column_t) -> unique_ptr<BaseStatistics> {
			++*data->Cast<StatisticsBindData>().metadata_calls;
			return nullptr;
		};
	}
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(scan));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto result = provider.GetGroupStatistics(root);
	REQUIRE(result.columns.size() == 1);
	CHECK(result.columns[0].type == LogicalType::INTEGER);
	CHECK_FALSE(result.columns[0].statistics);
	CHECK_FALSE(result.relation.columns[0].base_stats);
	CHECK(*calls == 1);
	con.Rollback();
}

TEST_CASE("CBO leaf scan statistics borrow filters and isolate callback state",
          "[cbo][cbo_statistics][cbo_scan_stats]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto scan = StatisticsScan(make_shared_ptr<idx_t>(0), false);
	scan->function.cardinality = [](ClientContext &, const FunctionData *data) {
		auto &bind = data->Cast<StatisticsBindData>();
		bind.callback_invocations++;
		return make_uniq<NodeStatistics>(bind.rows);
	};
	scan->function.statistics = [](ClientContext &, const FunctionData *data, column_t column) {
		CHECK(column == 0);
		CHECK(data->Cast<StatisticsBindData>().callback_invocations == 1);
		return make_uniq<BaseStatistics>(NumericStats::CreateUnknown(LogicalType::INTEGER));
	};
	auto observer = make_shared_ptr<std::function<void()>>();
	ScalarFunction function("observe_scan_filter_copy", {LogicalType::INTEGER}, LogicalType::BOOLEAN,
	                        [](DataChunk &input, ExpressionState &, Vector &result) {
		                        result.Reference(Value::BOOLEAN(true), count_t(input.size()));
	                        });
	vector<unique_ptr<Expression>> arguments;
	arguments.push_back(make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, 0));
	auto filter =
	    make_uniq<BoundFunctionExpression>(BoundScalarFunction(function), std::move(arguments),
	                                       cow_ptr<FunctionData>(make_uniq<RegistrationCopyGuardData>(observer)));
	scan->table_filters.PushFilter(ProjectionIndex(0), make_uniq<ExpressionFilter>(std::move(filter)));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(scan));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto &frozen = memo.GetOperatorSnapshot(expression).GetOperator().Cast<LogicalGet>();
	idx_t copies = 0;
	*observer = [&] {
		copies++;
	};
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto result = provider.GetGroupStatistics(root);
	REQUIRE(result.rows.IsValid());
	REQUIRE(result.columns[0].statistics);
	CHECK(frozen.bind_data->Cast<StatisticsBindData>().callback_invocations == 0);
	CHECK(copies == 0);
	*observer = nullptr;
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
	auto initial = provider.GetGroupColumns(root);
	auto second = provider.GetGroupColumns(root);
	REQUIRE(initial.GetColumn(0).statistics);
	CHECK(initial.GetColumn(0).statistics == second.GetColumn(0).statistics);
	auto detached = initial.GetColumn(0).statistics->ToUnique();
	detached->Set(StatsInfo::CAN_HAVE_NULL_VALUES);
	CHECK_FALSE(second.GetColumn(0).statistics->CanHaveNull());
	auto original = provider.GetGroupStatistics(root);
	REQUIRE(original.rows.GetIndex() == 1);
	REQUIRE(original.columns[0].distinct_count.GetIndex() == 1);
	auto other = memo.InsertLogicalPlan(StatisticsConstants(2, true));
	memo.MergeGroups(root, other, {1, 0});
	auto mapped = provider.GetGroupColumns(other);
	CHECK(mapped.max_cardinality == original.relation.max_cardinality);
	CHECK(NumericStats::Min(*mapped.GetColumn(0).statistics) == Value::INTEGER(9));
	CHECK(NumericStats::Min(*mapped.GetColumn(1).statistics) == Value::INTEGER(7));
	CHECK(NumericStats::Min(*initial.GetColumn(0).statistics) == Value::INTEGER(7));
	auto relation = provider.CopyGroupRelation(other);
	CHECK(relation.MatchesBindings(memo.GetOriginalOutputBindings(other)));
	auto aliased = provider.GetGroupStatistics(other);
	auto published = provider.GetGroupStatisticsSnapshot(other);
	auto direct = provider.CreateSnapshot(other, aliased, budget);
	CHECK(*published == *direct);
	CHECK(published->bindings == memo.GetOriginalOutputBindings(other));
	CHECK(published->GetColumns()[0].statistics != mapped.GetColumn(0).statistics);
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

TEST_CASE("CBO window statistics retain input bounds across group aliases", "[cbo][cbo_window_statistics]") {
	bool aliased_input = false;
	SECTION("direct input") {
	}
	SECTION("primed cache and reordered input slots") {
		aliased_input = true;
	}
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root =
	    memo.InsertLogicalPlan(BindStatisticsQuery(con, "SELECT a,b,row_number() OVER () n FROM (SELECT 7 a,9 b) t"));
	auto expression = memo.GetRepresentativeExpressionId(root);
	while (memo.GetOperatorSnapshot(expression).GetOperator().type != LogicalOperatorType::LOGICAL_WINDOW) {
		auto &children = memo.GetChildGroups(expression);
		REQUIRE(children.size() == 1);
		expression = memo.GetRepresentativeExpressionId(children[0]);
	}
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	auto input = memo.GetChildGroups(expression)[0];
	if (aliased_input) {
		statistics.GetExpressionStatistics(expression);
		auto original = memo.GetRepresentativeExpressionId(input);
		auto &snapshot = memo.GetOperatorSnapshot(original);
		REQUIRE(snapshot.GetOperator().type == LogicalOperatorType::LOGICAL_PROJECTION);
		auto swapped = snapshot.CopyOperatorWithoutChildren();
		std::swap(swapped->expressions[0], swapped->expressions[1]);
		swapped->children.push_back(
		    make_uniq<LogicalEmptyResult>(snapshot.GetChildOutputTypes()[0], snapshot.GetChildOutputBindings()[0]));
		swapped->ResolveOperatorTypes();
		auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(swapped));
		auto alias = memo.InsertGroupExpression(std::move(captured.snapshot), memo.GetChildGroups(original)).group;
		memo.MergeGroups(alias, input, {1, 0});
		auto representative = memo.GetRepresentativeExpressionId(input);
		auto mapping = memo.GetGroupSlotMapping(input, memo.GetExpressionGroup(representative));
		REQUIRE(mapping == vector<idx_t> {1, 0});
	}
	auto child = statistics.GetGroupStatistics(input);
	auto result = statistics.GetExpressionStatistics(expression);
	REQUIRE(result.rows.IsValid());
	REQUIRE(result.rows.GetIndex() == 1);
	REQUIRE(result.columns.size() == 3);
	for (idx_t i = 0; i < 2; i++) {
		auto expected = Value::INTEGER(i == 0 ? 7 : 9);
		REQUIRE(child.columns[i].statistics);
		REQUIRE(NumericStats::Min(*child.columns[i].statistics) == expected);
		REQUIRE(result.columns[i].statistics);
		REQUIRE(NumericStats::Min(*result.columns[i].statistics) == expected);
		REQUIRE(NumericStats::Max(*result.columns[i].statistics) == expected);
		REQUIRE_FALSE(result.columns[i].statistics->CanHaveNull());
		REQUIRE(result.columns[i].distinct_count.GetIndex() == 1);
	}
	if (result.columns[2].statistics) {
		REQUIRE(result.columns[2].statistics->GetType() == LogicalType::BIGINT);
	}
	con.Rollback();
}

TEST_CASE("CBO statistics remapping preserves same-slot storage and permutes key coordinates",
          "[cbo][cbo_statistics_remapping][cbo_snapshot_layout]") {
	const bool swapped = GENERATE(false, true);
	const bool memo_layout = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsView view;
	view.source = StatisticsSource::NATIVE_ESTIMATE;
	view.rows = 12;
	view.relation.cardinality = 12;
	view.relation.max_cardinality = 40;
	view.relation.unique_keys = {{0}, {0, 1}};
	const auto nocase = LogicalType::VARCHAR_COLLATION("nocase");
	auto metadata = make_shared_ptr<BaseStatistics>(BaseStatistics::FromConstant(Value::INTEGER(42)));
	view.columns = {{LogicalType::INTEGER, optional_idx(7), nullptr}, {nocase, optional_idx(11), nullptr}};
	view.relation.columns.emplace_back(ColumnBinding(TableIndex(1), ProjectionIndex(0)),
	                                   DistinctCount(7, DistinctCountSource::EXACT), "k");
	view.relation.columns.emplace_back(ColumnBinding(TableIndex(1), ProjectionIndex(1)),
	                                   DistinctCount(11, DistinctCountSource::EXACT), "v");
	view.relation.columns[0].base_stats = metadata;
	const vector<ColumnBinding> aliases {ColumnBinding(TableIndex(2), ProjectionIndex(0)),
	                                     ColumnBinding(TableIndex(2), ProjectionIndex(1))};
	const vector<idx_t> mapping = swapped ? vector<idx_t> {1, 0} : vector<idx_t> {0, 1};
	const vector<ColumnBinding> source_bindings {view.relation.columns[0].binding, view.relation.columns[1].binding};
	auto remap = [&](NativeStatisticsView source) {
		if (!memo_layout) {
			return NativeStatisticsView::Remap(std::move(source), mapping, aliases, budget);
		}
		Memo memo;
		const vector<LogicalType> source_types {LogicalType::INTEGER, nocase};
		vector<LogicalType> target_types {source_types[mapping[0]], source_types[mapping[1]]};
		auto input = memo.InsertLogicalPlan(make_uniq<LogicalEmptyResult>(source_types, source_bindings));
		auto output = memo.InsertLogicalPlan(make_uniq<LogicalEmptyResult>(std::move(target_types), aliases));
		REQUIRE(input != output);
		memo.MergeGroups(input, output, mapping);
		auto slots = memo.GetSlotMapping(output, input);
		CHECK(slots.IsIdentity() == !swapped);
		NativeStatisticsSnapshot frozen({1, 2, 3, 4, 5}, input, source, budget, GroupPropertyVersion {1, 1}, {});
		auto full = NativeStatisticsView::Remap(std::move(source), slots, aliases, budget);
		auto validate = [&](const NativeStatisticsView &candidate) {
			NativeStatisticsSnapshot snapshot(frozen.version, output, candidate, budget,
			                                  memo.GetLogicalPropertiesVersion(output), {});
			snapshot.ValidateLayout(memo, budget);
		};
		validate(full);
		auto invalid = full;
		invalid.columns[mapping[1]].type = LogicalType::VARCHAR;
		REQUIRE_THROWS_WITH(validate(invalid), Catch::Contains("native column type"));
		invalid = full;
		invalid.columns[mapping[1]].statistics = metadata;
		REQUIRE_THROWS_WITH(validate(invalid), Catch::Contains("native column type"));
		invalid = full;
		invalid.relation.columns[0].binding = source_bindings[0];
		REQUIRE_THROWS_WITH(validate(invalid), Catch::Contains("invalid output layout"));
		const auto before = budget.GetMandatoryWorkCount();
		auto relation = frozen.CopyRelationStatistics(slots, aliases, budget);
		// One snapshot, two columns and three key positions.
		CHECK(budget.GetMandatoryWorkCount() - before == 6);
		const auto start = budget.GetMandatoryWorkCount();
		auto mapped = frozen.CopyDerivationInput(slots, aliases, budget);
		CHECK(budget.GetMandatoryWorkCount() - start == 6);
		CHECK(mapped.relation.MatchesBindings(aliases));
		CHECK(mapped.relation.unique_keys == full.relation.unique_keys);
		auto explicit_slots = frozen.CopyDerivationInput(mapping, aliases, budget);
		CHECK(explicit_slots.relation.unique_keys == mapped.relation.unique_keys);
		CHECK(explicit_slots.columns[mapping[1]].type.EqualsIncludingCollation(nocase));
		REQUIRE_THROWS_WITH(frozen.CopyDerivationInput(vector<idx_t> {0, 0}, aliases, budget),
		                    Catch::Contains("invalid output layout"));
		CHECK(mapped.relation.max_cardinality.GetIndex() == 40);
		CHECK(mapped.rows.GetIndex() == 12);
		CHECK(mapped.source == full.source);
		CHECK(mapped.columns[mapping[1]].type.EqualsIncludingCollation(nocase));
		REQUIRE(mapped.relation.columns[mapping[0]].base_stats);
		NumericStats::SetMin(*mapped.relation.columns[mapping[0]].base_stats, Value::INTEGER(9));
		CHECK(relation.MatchesBindings(aliases));
		CHECK(relation.cardinality.HasSameRepresentation(full.relation.cardinality));
		CHECK(relation.unique_keys == full.relation.unique_keys);
		CHECK(relation.columns[mapping[1]].name == Identifier("v"));
		REQUIRE(relation.columns[mapping[0]].base_stats);
		CHECK(NumericStats::Min(*relation.columns[mapping[0]].base_stats) == Value::INTEGER(42));
		NumericStats::SetMin(*relation.columns[mapping[0]].base_stats, Value::INTEGER(7));
		auto copy = frozen.CopyRelationStatistics(slots, aliases, budget);
		CHECK(NumericStats::Min(*copy.columns[mapping[0]].base_stats) == Value::INTEGER(42));
		return full;
	};
	const auto before_columns = reinterpret_cast<uintptr_t>(view.columns.data());
	const auto before_relation_columns = reinterpret_cast<uintptr_t>(view.relation.columns.data());
	auto result = remap(std::move(view));
	if (!swapped) {
		CHECK(reinterpret_cast<uintptr_t>(result.columns.data()) == before_columns);
		CHECK(reinterpret_cast<uintptr_t>(result.relation.columns.data()) == before_relation_columns);
	}
	CHECK(result.relation.MatchesBindings(aliases));
	CHECK(result.rows == optional_idx(12));
	CHECK(result.relation.max_cardinality == optional_idx(40));
	CHECK(result.columns[swapped ? 1 : 0].type == LogicalType::INTEGER);
	CHECK(result.columns[swapped ? 0 : 1].type.EqualsIncludingCollation(nocase));
	CHECK(result.columns[swapped ? 0 : 1].distinct_count == optional_idx(11));
	CHECK(result.relation.columns[swapped ? 0 : 1].name == Identifier("v"));
	CHECK(result.relation.unique_keys ==
	      (swapped ? vector<vector<idx_t>> {{1}, {1, 0}} : vector<vector<idx_t>> {{0}, {0, 1}}));
	if (!memo_layout) {
		const vector<idx_t> duplicate_slots {0, 0};
		CHECK_THROWS_WITH(NativeStatisticsView::Remap(result, duplicate_slots, aliases, budget),
		                  Catch::Contains("invalid output layout"));
	}
	result.relation.unique_keys = {{2}};
	CHECK_THROWS_WITH(remap(std::move(result)), Catch::Contains("invalid selected child key"));
}

TEST_CASE("CBO complete statistics snapshots isolate every native metadata role", "[cbo][cbo_complete_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsView view;
	view.source = StatisticsSource::NATIVE_ESTIMATE;
	view.rows = 12;
	view.relation.cardinality = 12;
	view.relation.max_cardinality = 100;
	view.relation.row_retention = 0.25;
	view.relation.stats_initialized = true;
	view.relation.table_name = "snapshot_source";
	view.relation.unique_keys = {{0}};
	view.relation.columns.emplace_back(ColumnBinding(TableIndex(1), ProjectionIndex(0)),
	                                   DistinctCount(40, DistinctCountSource::EXACT),
	                                   DistinctCount(10, DistinctCountSource::HLL), "k");
	auto metadata = make_shared_ptr<BaseStatistics>(BaseStatistics::FromConstant(Value::INTEGER(42)));
	auto list = make_shared_ptr<BaseStatistics>(
	    BaseStatistics::FromConstant(Value::LIST(LogicalType::INTEGER, {Value::INTEGER(42)})));
	view.columns.push_back({LogicalType::INTEGER, optional_idx(10), metadata});
	auto &column = view.relation.columns[0];
	column.base_stats = metadata;
	column.value_bounds = metadata;
	column.list_stats = list;
	column.semi_anti_join_domain_evidence.MarkUnique();
	column.semi_anti_join_domain_evidence.TightenDomainBound(20);
	NativeStatisticsSnapshot frozen({1, 2, 3, 4, 5}, GroupId(0), view, budget, GroupPropertyVersion {1, 1}, {});
	SECTION("source aliases cannot alter the frozen view") {
		NumericStats::SetMin(*metadata, Value::INTEGER(7));
		NumericStats::SetMin(ListStats::GetChildStats(*list), Value::INTEGER(7));
	}
	SECTION("exported metadata cannot alter later exports") {
		auto exported = frozen.CopyStatistics(budget);
		NumericStats::SetMin(*exported.relation.columns[0].base_stats, Value::INTEGER(7));
		NumericStats::SetMin(ListStats::GetChildStats(*exported.relation.columns[0].list_stats), Value::INTEGER(7));
		exported.columns[0].distinct_count = 7;
		CHECK(frozen.GetColumns()[0].distinct_count == optional_idx(10));
	}
	auto copy = frozen.CopyStatistics(budget);
	REQUIRE(NumericStats::Min(*copy.relation.columns[0].base_stats) == Value::INTEGER(42));
	REQUIRE(NumericStats::Min(*copy.relation.columns[0].value_bounds) == Value::INTEGER(42));
	REQUIRE(NumericStats::Min(ListStats::GetChildStats(*copy.relation.columns[0].list_stats)) == Value::INTEGER(42));
	REQUIRE(NumericStats::Min(*copy.columns[0].statistics) == Value::INTEGER(42));
	REQUIRE(NumericStats::Min(*frozen.GetColumns()[0].statistics) == Value::INTEGER(42));
	CHECK(copy.columns[0].statistics != frozen.GetColumns()[0].statistics);
	REQUIRE(copy.relation.cardinality.HasSameRepresentation(view.relation.cardinality));
	REQUIRE(copy.relation.row_retention.HasSameRepresentation(view.relation.row_retention));
	REQUIRE(copy.relation.max_cardinality.GetIndex() == 100);
	REQUIRE(copy.relation.unique_keys == view.relation.unique_keys);
	REQUIRE(copy.relation.stats_initialized);
	REQUIRE(copy.relation.table_name == "snapshot_source");
	REQUIRE(copy.relation.columns[0].total_domain.distinct_count.GetIndex() == 40);
	REQUIRE(copy.relation.columns[0].current_domain.source == DistinctCountSource::HLL);
	REQUIRE(copy.relation.columns[0].GetSupportedSemiAntiDomainSize()->GetIndex() == 10);
}

TEST_CASE("CBO snapshot identity includes complete relational statistics", "[cbo][cbo_complete_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsView view;
	view.relation.columns.emplace_back(ColumnBinding(TableIndex(1), ProjectionIndex(0)),
	                                   DistinctCount(10, DistinctCountSource::HLL), "k");
	view.columns.push_back({LogicalType::INTEGER, optional_idx(10), nullptr});
	NativeStatisticsSnapshot before({1, 2, 3, 4, 5}, GroupId(0), view, budget, GroupPropertyVersion {1, 1}, {});
	SECTION("total domain") {
		view.relation.columns[0].total_domain.distinct_count = 20;
	}
	SECTION("current domain") {
		view.relation.columns[0].current_domain.distinct_count = 5;
	}
	SECTION("total domain source") {
		view.relation.columns[0].total_domain.source = DistinctCountSource::EXACT;
	}
	SECTION("domain source") {
		view.relation.columns[0].current_domain.source = DistinctCountSource::EXACT;
	}
	SECTION("unique evidence") {
		view.relation.columns[0].semi_anti_join_domain_evidence.MarkUnique();
	}
	SECTION("domain bound") {
		view.relation.columns[0].semi_anti_join_domain_evidence.TightenDomainBound(2);
	}
	SECTION("retention") {
		view.relation.row_retention = 0.5;
	}
	SECTION("keys") {
		view.relation.unique_keys = {{0}};
	}
	SECTION("initialized") {
		view.relation.stats_initialized = true;
	}
	SECTION("table label") {
		view.relation.table_name = "source";
	}
	SECTION("column label") {
		view.relation.columns[0].name = "other";
	}
	SECTION("base metadata") {
		view.relation.columns[0].base_stats =
		    make_shared_ptr<BaseStatistics>(BaseStatistics::FromConstant(Value::INTEGER(7)));
	}
	SECTION("value bounds") {
		view.relation.columns[0].value_bounds =
		    make_shared_ptr<BaseStatistics>(BaseStatistics::FromConstant(Value::INTEGER(7)));
	}
	SECTION("list metadata") {
		view.relation.columns[0].list_stats = make_shared_ptr<BaseStatistics>(
		    BaseStatistics::FromConstant(Value::LIST(LogicalType::INTEGER, {Value::INTEGER(7)})));
	}
	NativeStatisticsSnapshot after({1, 2, 3, 4, 5}, GroupId(0), view, budget, GroupPropertyVersion {1, 1}, {});
	REQUIRE_FALSE(before == after);
	NativeStatisticsSnapshot equal({1, 2, 3, 4, 5}, GroupId(0), after.CopyStatistics(budget), budget,
	                               after.group_version, after.dependencies);
	REQUIRE(equal == after);
	REQUIRE(equal.HashValue() == after.HashValue());
}

TEST_CASE("CBO plan statistics use the fixed child snapshots", "[cbo][cbo_plan_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cbo_plan_stats AS SELECT i::INTEGER k FROM range(100) t(i)"));
	con.BeginTransaction();
	string sql;
	LogicalOperatorType target = LogicalOperatorType::LOGICAL_PROJECTION;
	SECTION("projection") {
		sql = "SELECT k FROM cbo_plan_stats";
		target = LogicalOperatorType::LOGICAL_PROJECTION;
	}
	SECTION("filter") {
		sql = "SELECT k FROM cbo_plan_stats WHERE k < 20";
		target = LogicalOperatorType::LOGICAL_FILTER;
	}
	SECTION("join") {
		sql = "SELECT a.k,b.k FROM cbo_plan_stats a JOIN cbo_plan_stats b ON a.k=b.k";
		target = LogicalOperatorType::LOGICAL_COMPARISON_JOIN;
	}
	Memo memo;
	auto root = memo.InsertLogicalPlan(BindStatisticsQuery(con, sql));
	auto expression = memo.GetRepresentativeExpressionId(root);
	while (memo.GetOperatorSnapshot(expression).GetOperator().type != target) {
		expression = memo.GetRepresentativeExpressionId(memo.GetChildGroups(expression)[0]);
	}
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto canonical = provider.GetExpressionStatistics(expression);
	const auto &snapshot = memo.GetOperatorSnapshot(expression);
	vector<shared_ptr<const NativeStatisticsSnapshot>> selected;
	vector<shared_ptr<const NativeStatisticsSnapshot>> baseline;
	vector<RelationStats> expected_children;
	auto logical = snapshot.CopyOperatorWithoutChildren();
	const auto &groups = memo.GetChildGroups(expression);
	for (idx_t i = 0; i < groups.size(); i++) {
		auto view = provider.GetGroupStatistics(groups[i]);
		baseline.push_back(provider.CreateSnapshot(groups[i], view, budget));
		view.relation.max_cardinality = optional_idx(1000);
		RelationStatisticsHelper::ApplyCardinality(view.relation, (i + 1) * 10);
		view.rows = view.GetEstimatedRows();
		selected.push_back(provider.CreateSnapshot(groups[i], view, budget));
		auto input = view.relation;
		const auto &bindings = snapshot.GetChildOutputBindings()[i];
		for (idx_t j = 0; j < bindings.size(); j++) {
			input.columns[j].binding = bindings[j];
		}
		expected_children.push_back(std::move(input));
		logical->children.push_back(make_uniq<LogicalEmptyResult>(snapshot.GetChildOutputTypes()[i], bindings));
	}
	logical->ResolveOperatorTypes();
	vector<reference<const RelationStats>> expected_inputs;
	for (auto &input : expected_children) {
		expected_inputs.push_back(input);
	}
	auto expected = RelationStatisticsHelper::ExtractOperatorStats(*logical, *con.context, expected_inputs);
	REQUIRE(expected);
	auto actual = provider.GetPlanStatistics(expression, selected);
	REQUIRE(actual.relation.cardinality.HasSameRepresentation(expected->cardinality));
	REQUIRE(actual.relation.row_retention.HasSameRepresentation(expected->row_retention));
	REQUIRE(actual.relation.columns.size() == expected->columns.size());
	for (idx_t i = 0; i < expected->columns.size(); i++) {
		REQUIRE(actual.relation.columns[i].total_domain.distinct_count.HasSameRepresentation(
		    expected->columns[i].total_domain.distinct_count));
		REQUIRE(actual.relation.columns[i].current_domain.distinct_count.HasSameRepresentation(
		    expected->columns[i].current_domain.distinct_count));
	}
	REQUIRE(actual.GetEstimatedRows() != canonical.GetEstimatedRows());
	auto unpruned = provider.GetPlanStatistics(expression, baseline);
	REQUIRE(unpruned.relation.cardinality.HasSameRepresentation(canonical.relation.cardinality));
	REQUIRE(provider.GetExpressionStatistics(expression)
	            .relation.cardinality.HasSameRepresentation(canonical.relation.cardinality));
	REQUIRE(selected[0]->estimated_rows == 10);
	con.Rollback();
}

TEST_CASE("CBO plan statistics reject incomplete or foreign selected inputs", "[cbo][cbo_plan_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(StatisticsConstants(1, false));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(expression)[0];
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto view = provider.GetGroupStatistics(child);
	auto version = provider.GetVersion();
	vector<shared_ptr<const NativeStatisticsSnapshot>> inputs;
	SECTION("missing child") {
	}
	SECTION("null child") {
		inputs.push_back(nullptr);
	}
	SECTION("foreign session") {
		version.session++;
		inputs.push_back(make_shared_ptr<const NativeStatisticsSnapshot>(version, child, view, budget,
		                                                                 memo.GetLogicalPropertiesVersion(child),
		                                                                 vector<NativeStatisticsDependency>()));
	}
	SECTION("stale memo") {
		version.memo++;
		inputs.push_back(make_shared_ptr<const NativeStatisticsSnapshot>(version, child, view, budget,
		                                                                 memo.GetLogicalPropertiesVersion(child),
		                                                                 vector<NativeStatisticsDependency>()));
	}
	SECTION("wrong producer") {
		inputs.push_back(make_shared_ptr<const NativeStatisticsSnapshot>(
		    version, root, provider.GetGroupStatistics(root), budget, memo.GetLogicalPropertiesVersion(root),
		    vector<NativeStatisticsDependency>()));
	}
	REQUIRE_THROWS_MATCHES(provider.GetPlanStatistics(expression, inputs), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("CBO plan statistics")));
	con.Rollback();
}

TEST_CASE("CBO selected statistics follow merged child slot permutations", "[cbo][cbo_plan_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	vector<unique_ptr<Expression>> columns;
	columns.push_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0))));
	auto parent = make_uniq<LogicalProjection>(TableIndex(2), std::move(columns));
	parent->children.push_back(StatisticsConstants(1, false));
	parent->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(parent));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto original = memo.GetChildGroups(expression)[0];
	auto swapped = memo.InsertLogicalPlan(StatisticsConstants(3, true));
	memo.MergeGroups(swapped, original, {1, 0});
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto view = provider.GetGroupStatistics(swapped);
	view.relation.columns[1].base_stats =
	    make_shared_ptr<BaseStatistics>(BaseStatistics::FromConstant(Value::INTEGER(7)));
	auto child = provider.CreateSnapshot(swapped, view, budget);
	auto result = provider.GetPlanStatistics(expression, {child});
	REQUIRE(result.columns[0].statistics);
	CHECK(result.columns[0].statistics == child->GetColumns()[1].statistics);
	REQUIRE(result.relation.columns[0].base_stats);
	NumericStats::SetMin(*result.relation.columns[0].base_stats, Value::INTEGER(0));
	auto fresh = provider.GetPlanStatistics(expression, {child});
	REQUIRE(fresh.relation.columns[0].base_stats);
	CHECK(NumericStats::Min(*fresh.relation.columns[0].base_stats) == Value::INTEGER(7));
	REQUIRE(NumericStats::Min(*result.columns[0].statistics) == Value::INTEGER(7));
	REQUIRE(result.relation.columns[0].binding == memo.GetOperatorSnapshot(expression).GetOutputBindings()[0]);
	REQUIRE(child->bindings == memo.GetOriginalOutputBindings(swapped));
	REQUIRE(NumericStats::Min(*child->GetColumns()[0].statistics) == Value::INTEGER(9));
	con.Rollback();
}

TEST_CASE("CBO native cost contexts own complete current and baseline statistics", "[cbo][cbo_cost_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cbo_cost_stats AS SELECT i::INTEGER k FROM range(10) t(i)"));
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(BindStatisticsQuery(
	    con, "SELECT a.k FROM cbo_cost_stats a JOIN cbo_cost_stats b ON a.k=b.k WHERE a.k<5 ORDER BY a.k"));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto incumbent = engine.CreateIncumbent(root, required);
	REQUIRE(incumbent);
	REQUIRE(incumbent->statistics);
	REQUIRE(incumbent->baseline_statistics);
	auto original = incumbent->statistics;
	auto original_hash = original->HashValue();
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	vector<shared_ptr<const CostContext>> pending {result.best};
	idx_t visited = 0;
	while (!pending.empty()) {
		auto cost = pending.back();
		pending.pop_back();
		REQUIRE(cost->IsExecutable());
		REQUIRE(cost->statistics);
		REQUIRE(cost->baseline_statistics);
		REQUIRE(cost->statistics->version == statistics.GetVersion());
		REQUIRE(cost->baseline_statistics->version == cost->statistics->version);
		REQUIRE(cost->statistics->bindings == memo.GetOriginalOutputBindings(cost->key->group));
		REQUIRE(cost->baseline_statistics->bindings == cost->statistics->bindings);
		auto native = cost->statistics->CopyStatistics(budget);
		REQUIRE(native.relation.GetCardinalityForCost().GetDouble() == cost->cost.global_rows);
		REQUIRE(native.relation.columns.size() == cost->statistics->GetColumns().size());
		for (auto &child : cost->children) {
			pending.push_back(child);
		}
		visited++;
	}
	REQUIRE(visited >= 5);
	REQUIRE(incumbent->statistics == original);
	REQUIRE(original->HashValue() == original_hash);
	con.Rollback();
}

TEST_CASE("CBO native sort enforcers pass through the selected statistics pair", "[cbo][cbo_cost_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE cbo_enforced_stats(k INTEGER); INSERT INTO cbo_enforced_stats VALUES(2),(1)"));
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(BindStatisticsQuery(con, "SELECT k FROM cbo_enforced_stats"));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	required.order.keys = {{0, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""}};
	required.order.scope = PropertyScope::GLOBAL;
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	vector<shared_ptr<const CostContext>> pending {result.best};
	bool saw_enforcer = false;
	while (!pending.empty()) {
		auto cost = pending.back();
		pending.pop_back();
		if (cost->enforcer) {
			REQUIRE(cost->children.size() == 1);
			REQUIRE(cost->statistics);
			REQUIRE(cost->baseline_statistics);
			REQUIRE(cost->statistics == cost->children[0]->statistics);
			REQUIRE(cost->baseline_statistics == cost->children[0]->baseline_statistics);
			saw_enforcer = true;
		}
		for (auto &child : cost->children) {
			pending.push_back(child);
		}
	}
	REQUIRE(saw_enforcer);
	con.Rollback();
}

namespace {
CostContext StatisticsParent(Memo &memo, NativeStatisticsProvider &provider, GroupExpressionId expression,
                             const vector<shared_ptr<const NativeStatisticsSnapshot>> &current,
                             const vector<shared_ptr<const NativeStatisticsSnapshot>> &baseline) {
	auto groups = memo.GetChildGroups(expression);
	REQUIRE(current.size() == groups.size());
	REQUIRE(baseline.size() == groups.size());
	PhysicalExpressionDescriptor physical;
	physical.origin = expression;
	physical.implementation = PhysicalOperatorId(0);
	physical.op = make_shared_ptr<TestPhysicalOperator>(physical.implementation);
	auto insertion = memo.InsertPhysicalExpression(physical, groups);
	auto parent_key = make_shared_ptr<OptimizationContextKey>();
	parent_key->group = memo.GetExpressionGroup(expression);
	parent_key->statistics = provider.GetVersion();
	CostContext parent(std::move(parent_key));
	parent.state = CostContextState::COSTING;
	parent.derive_plan_statistics = true;
	parent.expression = expression;
	parent.physical_expression = insertion->expression;
	for (idx_t i = 0; i < groups.size(); i++) {
		auto child_key = make_shared_ptr<OptimizationContextKey>();
		child_key->group = groups[i];
		child_key->statistics = provider.GetVersion();
		auto child = make_shared_ptr<CostContext>(std::move(child_key));
		child->state = CostContextState::COSTED;
		child->statistics = current[i];
		child->baseline_statistics = baseline[i];
		child->cost.global_rows = double(current[i]->estimated_rows);
		child->cost.local_rows = double(current[i]->estimated_rows);
		parent.children.push_back(std::move(child));
	}
	return parent;
}

CostContext StatisticsParent(Memo &memo, NativeStatisticsProvider &provider, SearchBudget &budget,
                             GroupExpressionId expression, idx_t rows) {
	auto group = memo.GetChildGroups(expression)[0];
	auto view = provider.GetGroupStatistics(group);
	auto baseline = provider.CreateSnapshot(group, view, budget);
	RelationStatisticsHelper::ApplyCardinality(view.relation, rows);
	view.rows = view.GetEstimatedRows();
	auto current = provider.CreateSnapshot(group, view, budget);
	return StatisticsParent(memo, provider, expression, {current}, {baseline});
}
} // namespace

TEST_CASE("CBO cost statistics derive each fixed current and baseline selection", "[cbo][cbo_cost_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cbo_pair_stats AS SELECT i::INTEGER k FROM range(100) t(i)"));
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(BindStatisticsQuery(con, "SELECT k FROM cbo_pair_stats"));
	auto expression = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto first = StatisticsParent(memo, provider, budget, expression, 10);
	first.DeriveStatistics(memo, provider, budget);
	REQUIRE(first.statistics);
	REQUIRE(first.baseline_statistics);
	REQUIRE(first.statistics->estimated_rows == 10);
	REQUIRE(first.baseline_statistics->estimated_rows == 100);
	REQUIRE(first.statistics->bindings == memo.GetOriginalOutputBindings(root));
	auto second = StatisticsParent(memo, provider, budget, expression, 5);
	second.DeriveStatistics(memo, provider, budget);
	REQUIRE(second.statistics->estimated_rows == 5);
	REQUIRE(second.baseline_statistics->estimated_rows == 100);
	REQUIRE(first.statistics->estimated_rows == 10);
	REQUIRE(first.children[0]->statistics->estimated_rows == 10);
	REQUIRE(provider.GetGroupStatistics(root).GetEstimatedRows() == 100);
	con.Rollback();
}

TEST_CASE("CBO reused costing statistics validate both frozen frame identities",
          "[cbo][cbo_cost_statistics][cbo_reused_statistics_identity]") {
	const bool baseline = GENERATE(false, true);
	const idx_t field = GENERATE(idx_t(0), idx_t(1), idx_t(2), idx_t(3), idx_t(4), idx_t(5));
	CAPTURE(baseline, field);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cbo_reused_stats AS SELECT i::INTEGER k FROM range(100) t(i)"));
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(BindStatisticsQuery(con, "SELECT k FROM cbo_reused_stats"));
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto parent = StatisticsParent(memo, provider, budget, memo.GetRepresentativeExpressionId(root), 10);
	parent.DeriveStatistics(memo, provider, budget);
	auto current = parent.statistics;
	auto unpruned = parent.baseline_statistics;
	auto &slot = baseline ? parent.baseline_statistics : parent.statistics;
	auto saved = slot;
	auto version = saved->version;
	auto group = saved->group;
	switch (field) {
	case 0:
		version.session++;
		break;
	case 1:
		version.transaction++;
		break;
	case 2:
		version.query++;
		break;
	case 3:
		version.parameters++;
		break;
	case 4:
		version.memo++;
		break;
	case 5:
		group = parent.children[0]->key->group;
		REQUIRE(group != parent.key->group);
		break;
	}
	auto source = field == 5 ? provider.GetGroupStatisticsSnapshot(group) : saved;
	auto invalid = make_shared_ptr<const NativeStatisticsSnapshot>(version, group, source->CopyStatistics(budget),
	                                                               budget, source->group_version, source->dependencies);
	REQUIRE(invalid->HasCurrentGroup(memo, budget));
	slot = invalid;
	CHECK_THROWS_MATCHES(parent.DeriveStatistics(memo, provider, budget), std::exception,
	                     ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("statistics")));
	CHECK(slot == invalid);
	slot = saved;
	REQUIRE_NOTHROW(parent.DeriveStatistics(memo, provider, budget));
	CHECK(parent.statistics == current);
	CHECK(parent.baseline_statistics == unpruned);
	CHECK(parent.statistics->estimated_rows == 10);
	CHECK(parent.baseline_statistics->estimated_rows == 100);
	con.Rollback();
}

TEST_CASE("CBO failed plan statistics never publish a partial pair", "[cbo][cbo_cost_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cbo_pair_failure AS SELECT i::INTEGER k FROM range(100) t(i)"));
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(BindStatisticsQuery(con, "SELECT k FROM cbo_pair_failure"));
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto parent = StatisticsParent(memo, provider, budget, memo.GetRepresentativeExpressionId(root), 10);
	auto child = make_shared_ptr<CostContext>(*parent.children[0]);
	parent.children = {child};
	SECTION("missing baseline") {
		child->baseline_statistics = nullptr;
		REQUIRE_THROWS_MATCHES(parent.DeriveStatistics(memo, provider, budget), std::exception,
		                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("CBO plan statistics")));
	}
	SECTION("valid baseline followed by a foreign current input") {
		auto version = provider.GetVersion();
		version.session++;
		child->statistics = make_shared_ptr<const NativeStatisticsSnapshot>(
		    version, child->key->group, child->statistics->CopyStatistics(budget), budget,
		    child->statistics->group_version, child->statistics->dependencies);
		REQUIRE_THROWS_MATCHES(parent.DeriveStatistics(memo, provider, budget), std::exception,
		                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("CBO plan statistics")));
	}
	SECTION("cancellation") {
		con.Interrupt();
		REQUIRE_THROWS_WITH(parent.DeriveStatistics(memo, provider, budget), Catch::Contains("Interrupted!"));
	}
	REQUIRE_FALSE(parent.statistics);
	REQUIRE_FALSE(parent.baseline_statistics);
	REQUIRE(parent.state == CostContextState::COSTING);
	con.Rollback();
}

namespace {
struct StatisticsFailureData : FunctionData {
	shared_ptr<idx_t> calls = make_shared_ptr<idx_t>(0);
	shared_ptr<idx_t> fail_on = make_shared_ptr<idx_t>(DConstants::INVALID_INDEX);
	unique_ptr<FunctionData> Copy() const override {
		auto copy = make_uniq<StatisticsFailureData>();
		copy->calls = calls;
		copy->fail_on = fail_on;
		return std::move(copy);
	}
	bool Equals(const FunctionData &other) const override {
		auto &data = other.Cast<StatisticsFailureData>();
		return calls == data.calls && fail_on == data.fail_on;
	}
};
} // namespace

TEST_CASE("CBO current derivation failure after a successful baseline leaves no published pair",
          "[cbo][cbo_cost_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cbo_mid_stats AS SELECT i::INTEGER k FROM range(100) t(i)"));
	con.BeginTransaction();
	auto plan = BindStatisticsQuery(con, "SELECT abs(k) FROM cbo_mid_stats");
	auto &function = plan->expressions[0]->Cast<BoundFunctionExpression>();
	auto data = make_uniq<StatisticsFailureData>();
	auto calls = data->calls;
	auto fail_on = data->fail_on;
	function.BindInfoMutable() = cow_ptr<FunctionData>(std::move(data));
	function.FunctionMutable().SetStatisticsCallback([](ClientContext &, FunctionStatisticsInput &input) {
		auto &state = input.bind_data->Cast<StatisticsFailureData>();
		++*state.calls;
		if (*state.calls == *state.fail_on) {
			throw InvalidInputException("current statistics callback failure");
		}
		return input.child_stats[0].ToUnique();
	});
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	provider.GetGroupStatisticsSnapshot(root);
	REQUIRE(*calls > 0);
	auto parent = StatisticsParent(memo, provider, budget, memo.GetRepresentativeExpressionId(root), 10);
	*fail_on = *calls + 2;
	REQUIRE_THROWS_WITH(parent.DeriveStatistics(memo, provider, budget),
	                    Catch::Contains("current statistics callback failure"));
	REQUIRE(*calls == *fail_on);
	REQUIRE_FALSE(parent.statistics);
	REQUIRE_FALSE(parent.baseline_statistics);
	REQUIRE(parent.state == CostContextState::COSTING);
	con.Rollback();
}

TEST_CASE("CBO physical statistics refinement validates both snapshots before replacement",
          "[cbo][cbo_cost_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cbo_refined_stats AS SELECT i::INTEGER k FROM range(100) t(i)"));
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(BindStatisticsQuery(con, "SELECT k FROM cbo_refined_stats"));
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto first = StatisticsParent(memo, provider, budget, expression, 10);
	first.DeriveStatistics(memo, provider, budget);
	auto other = StatisticsParent(memo, provider, budget, expression, 5);
	other.DeriveStatistics(memo, provider, budget);
	auto current = first.statistics;
	auto baseline = first.baseline_statistics;
	auto version = provider.GetVersion();
	version.session++;
	auto foreign = make_shared_ptr<const NativeStatisticsSnapshot>(
	    version, root, baseline->CopyStatistics(budget), budget, baseline->group_version, baseline->dependencies);
	REQUIRE_THROWS_MATCHES(first.RefineStatistics({other.statistics, foreign}, budget), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("CBO physical statistics")));
	REQUIRE(first.statistics == current);
	REQUIRE(first.baseline_statistics == baseline);
	first.RefineStatistics({other.statistics, other.baseline_statistics}, budget);
	REQUIRE(first.statistics->estimated_rows == 5);
	REQUIRE(first.baseline_statistics->estimated_rows == 100);
	REQUIRE(current->estimated_rows == 10);

	// Only identical inputs and outputs permit one validation for both roles.
	first.statistics = first.baseline_statistics;
	const auto start = budget.GetMandatoryWorkCount();
	first.RefineStatistics({baseline, baseline}, budget);
	const auto shared_work = budget.GetMandatoryWorkCount() - start;
	CHECK(shared_work == 1 + baseline->dependencies.size() + baseline->GetColumns().size());
	CHECK(first.statistics == first.baseline_statistics);
	auto dependencies = baseline->dependencies;
	dependencies.push_back({root, baseline->group_version});
	first.baseline_statistics =
	    make_shared_ptr<const NativeStatisticsSnapshot>(baseline->version, root, baseline->CopyStatistics(budget),
	                                                    budget, baseline->group_version, std::move(dependencies));
	auto different_source = first.baseline_statistics;
	REQUIRE_THROWS_WITH(first.RefineStatistics({baseline, baseline}, budget),
	                    Catch::Contains("derivation dependencies"));
	CHECK(first.baseline_statistics == different_source);
	con.Rollback();
}

TEST_CASE("CBO native child statistics requests include predicate inputs and inherited frames",
          "[cbo][cbo_child_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE cbo_required_stats AS SELECT i::INTEGER k,(i%3)::INTEGER v FROM range(100) t(i)"));
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(BindStatisticsQuery(con, "SELECT k FROM cbo_required_stats WHERE v>0"));
	auto outer = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(77)));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	OptimizationContextKey key {root, required, statistics.GetVersion(), provider.GetVersion(), {}};
	key.inputs.relational.statistics_columns = {{0, LogicalType::INTEGER}};
	auto frame = statistics.GetGroupStatisticsSnapshot(outer);
	key.inputs.outer_statistics = {{frame, frame, 1}};
	key.inputs.cte_statistics = {{TableIndex(91), frame, frame}};
	auto projection = FirstSeedForTest(provider, root, required, {}, budget);
	REQUIRE(projection);
	auto project_child = projection->RequestChild(statistics, 0, key,
	                                              vector<shared_ptr<const CostContext>>(projection->children.size()));
	REQUIRE(project_child.inputs);
	REQUIRE(project_child.inputs->outer_statistics == key.inputs.outer_statistics);
	REQUIRE(project_child.inputs->cte_statistics == key.inputs.cte_statistics);
	REQUIRE(project_child.inputs->relational.statistics_columns.size() == 1);
	auto filter = memo.GetChildGroups(projection->expression)[0];
	auto filter_candidate = FirstSeedForTest(provider, filter, project_child.required, {}, budget);
	REQUIRE(filter_candidate);
	key.group = filter;
	key.required = project_child.required;
	key.inputs = *project_child.inputs;
	auto filter_child = filter_candidate->RequestChild(
	    statistics, 0, key, vector<shared_ptr<const CostContext>>(filter_candidate->children.size()));
	REQUIRE(filter_child.inputs);
	REQUIRE(filter_child.inputs->relational.statistics_columns.size() == 2);
	REQUIRE(filter_child.inputs->outer_statistics == key.inputs.outer_statistics);
	REQUIRE(filter_child.inputs->cte_statistics == key.inputs.cte_statistics);
	REQUIRE(filter_child.inputs->relational.statistics_columns[0].slot !=
	        filter_child.inputs->relational.statistics_columns[1].slot);
	REQUIRE(key.inputs == *project_child.inputs);
	auto repeated = filter_candidate->RequestChild(
	    statistics, 0, key, vector<shared_ptr<const CostContext>>(filter_candidate->children.size()));
	REQUIRE(repeated.inputs);
	CHECK(*repeated.inputs == *filter_child.inputs);
	con.Rollback();
}

TEST_CASE("CBO incomplete cost statistics cannot pass execution or extraction admission",
          "[cbo][cbo_child_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE cbo_admitted_stats(k INTEGER); INSERT INTO cbo_admitted_stats VALUES(1),(2)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT k FROM cbo_admitted_stats");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	auto broken = *result.best;
	SECTION("missing current") {
		broken.statistics = nullptr;
	}
	SECTION("missing baseline") {
		broken.baseline_statistics = nullptr;
	}
	SECTION("execution admission") {
		broken.statistics = nullptr;
		REQUIRE_FALSE(broken.IsExecutable());
	}
	REQUIRE_THROWS_WITH(NativePlanSelection::ExtractPhysicalTree(memo, root, broken, provider, budget),
	                    Catch::Contains("Infeasible native selection"));
	auto foreign = *result.best;
	REQUIRE(foreign.children.size() == 1);
	REQUIRE(foreign.children[0]->statistics->group != foreign.key->group);
	foreign.statistics = foreign.children[0]->statistics;
	REQUIRE_THROWS_WITH(NativePlanSelection::ExtractPhysicalTree(memo, root, foreign, provider, budget),
	                    Catch::Contains("statistics do not match their context"));
	con.Rollback();
}

TEST_CASE("CBO child statistics columns cross merged groups in raw child coordinates", "[cbo][cbo_child_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0))));
	auto plan = make_uniq<LogicalProjection>(TableIndex(2), std::move(expressions));
	plan->children.push_back(StatisticsConstants(1, false));
	plan->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto original = memo.GetChildGroups(expression)[0];
	auto swapped = memo.InsertLogicalPlan(StatisticsConstants(3, true));
	memo.MergeGroups(swapped, original, {1, 0});
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto candidate = FirstSeedForTest(provider, root, required, {}, budget);
	REQUIRE(candidate);
	OptimizationContextKey key {root, required, statistics.GetVersion(), provider.GetVersion(), {}};
	auto request =
	    candidate->RequestChild(statistics, 0, key, vector<shared_ptr<const CostContext>>(candidate->children.size()));
	REQUIRE(request.inputs);
	REQUIRE(request.inputs->relational.statistics_columns.size() == 1);
	REQUIRE(request.inputs->relational.statistics_columns[0].slot == 0);
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	REQUIRE(result.best->children[0]->key->group == memo.ResolveGroup(swapped));
	const auto &needed = result.best->children[0]->key->inputs.relational.statistics_columns;
	REQUIRE(needed.size() == 1);
	REQUIRE(needed[0].slot == 1);
	REQUIRE(result.best->statistics->GetColumns()[0].statistics);
	REQUIRE(NumericStats::Min(*result.best->statistics->GetColumns()[0].statistics) == Value::INTEGER(7));
	con.Rollback();
}

TEST_CASE("CBO same group sort statistics requests preserve parent needs and sort keys",
          "[cbo][cbo_child_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE cbo_sort_stats AS SELECT i::INTEGER k,(i%3)::INTEGER v FROM range(10) t(i)"));
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(BindStatisticsQuery(con, "SELECT k,v FROM cbo_sort_stats"));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	required.order.keys = {{0, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""}};
	required.order.scope = PropertyScope::GLOBAL;
	OptimizationContextKey key {root, required, statistics.GetVersion(), provider.GetVersion(), {}};
	key.inputs.relational.statistics_columns = {{1, LogicalType::INTEGER}};
	auto candidates = provider.GetSeedCandidates(root, required, {}, budget);
	bool found = false;
	for (auto &candidate : candidates) {
		if (!candidate.enforcer) {
			continue;
		}
		auto child = candidate.RequestChild(statistics, 0, key,
		                                    vector<shared_ptr<const CostContext>>(candidate.children.size()));
		REQUIRE(child.inputs);
		const auto &needed = child.inputs->relational.statistics_columns;
		REQUIRE(needed.size() == 2);
		REQUIRE(needed[0].slot == 0);
		REQUIRE(needed[1].slot == 1);
		found = true;
	}
	REQUIRE(found);
	con.Rollback();
}

TEST_CASE("CBO tiny estimated retention cannot establish aggregate hard memory admission",
          "[cbo][cbo_child_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cbo_proof_stats AS SELECT 'k'||i::VARCHAR k FROM range(1000) t(i)"));
	string input = "SELECT k FROM cbo_proof_stats";
	vector<idx_t> divisors {7, 11, 13, 17, 19, 23, 29, 31, 37, 41, 43, 47, 53, 59, 61, 67, 71, 73, 79, 83};
	for (auto divisor : divisors) {
		input = "SELECT k FROM (" + input + ") t WHERE hash(k)%" + std::to_string(divisor) + "=0";
	}
	auto sql = "SELECT k,count(*) FROM (" + input + ") t GROUP BY k";
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(BindStatisticsQuery(con, sql));
	auto expression = memo.GetRepresentativeExpressionId(root);
	while (memo.GetOperatorSnapshot(expression).GetOperator().type != LogicalOperatorType::LOGICAL_FILTER) {
		const auto &children = memo.GetChildGroups(expression);
		REQUIRE_FALSE(children.empty());
		expression = memo.GetRepresentativeExpressionId(children[0]);
	}
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	auto view = statistics.GetExpressionStatistics(expression);
	REQUIRE(view.relation.cardinality.GetDouble() < 1);
	REQUIRE_FALSE(view.relation.IsEmpty());
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEnvironment environment;
	environment.resources.memory_limit_bytes = 1;
	environment.resources.require_known_memory = true;
	auto result = engine.Optimize(root, required, environment);
	REQUIRE(result.outcome == SearchOutcome::NO_FEASIBLE_PLAN);
	REQUIRE_FALSE(result.best);
	con.Rollback();
}

TEST_CASE("CBO binding one outer slot avoids copying unused columns of its scope",
          "[cbo][cbo_statistics][cbo_a54_outer_statistics][cbo_outer_slot_work]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto constants = [&](idx_t table, idx_t width) {
		vector<unique_ptr<Expression>> expressions;
		for (idx_t i = 0; i < width; i++) {
			expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(int32_t(i))));
		}
		auto plan = make_uniq<LogicalProjection>(TableIndex(table), std::move(expressions));
		plan->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
		plan->ResolveOperatorTypes();
		return memo.InsertLogicalPlan(std::move(plan));
	};
	auto narrow = constants(11, 1);
	auto wide = constants(12, 65);
	auto project = [&](idx_t table, idx_t slot, idx_t depth) {
		vector<unique_ptr<Expression>> expressions;
		ColumnBinding binding {TableIndex(table), ProjectionIndex(slot)};
		expressions.push_back(make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, binding, depth));
		auto plan = make_uniq<LogicalProjection>(TableIndex(20 + depth), std::move(expressions));
		plan->children.push_back(StatisticsScan(make_shared_ptr<idx_t>(0), true));
		return memo.InsertLogicalPlan(std::move(plan));
	};
	auto first = project(11, 0, 1);
	auto last = project(12, 64, 2);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	// Keep both scope layouts in each request so validation and indexing do identical work.
	vector<NativeStatisticsScope> scopes {{provider.GetGroupStatisticsSnapshot(narrow), 1},
	                                      {provider.GetGroupStatisticsSnapshot(wide), 2}};
	auto measure = [&](GroupId root, int32_t expected) {
		auto expression = memo.GetRepresentativeExpressionId(root);
		auto input = provider.GetGroupStatisticsSnapshot(memo.GetChildGroups(expression)[0]);
		auto before = budget.GetMandatoryWorkCount();
		auto result = provider.GetPlanStatisticsSnapshot(expression, root, {input}, scopes);
		auto work = budget.GetMandatoryWorkCount() - before;
		REQUIRE(result->GetColumns().size() == 1);
		REQUIRE(result->GetColumns()[0].statistics);
		CHECK(NumericStats::Min(*result->GetColumns()[0].statistics) == Value::INTEGER(expected));
		CHECK(result->estimated_rows == 12);
		return work;
	};
	auto narrow_work = measure(first, 0);
	auto wide_work = measure(last, 64);
	CHECK(wide_work <= narrow_work);
	con.Rollback();
}

TEST_CASE("CBO preserves semi join evidence across injective integer projections", "[cbo][cbo_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	vector<unique_ptr<Expression>> expressions;
	auto project = [&](const LogicalType &type, bool try_cast) {
		auto ref =
		    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0)));
		expressions.push_back(BoundCastExpression::AddCastToType(*con.context, std::move(ref), type, try_cast));
	};
	project(LogicalType::BIGINT, false);
	project(LogicalType::TINYINT, true);
	project(LogicalType::FLOAT, false);
	auto plan = make_uniq<LogicalProjection>(TableIndex(5), std::move(expressions));
	plan->children.push_back(StatisticsScan(make_shared_ptr<idx_t>(0), true));
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(expression)[0];
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto input = provider.GetGroupStatisticsSnapshot(child)->CopyStatistics(budget);
	input.columns[0].distinct_count = optional_idx(6);
	input.relation.columns[0].current_domain = DistinctCount(12, DistinctCountSource::CARDINALITY);
	auto &evidence = input.relation.columns[0].semi_anti_join_domain_evidence;
	evidence.MarkUnique();
	evidence.TightenDomainBound(7);
	auto snapshot = provider.CreateSnapshot(child, input, budget);
	auto result = provider.GetPlanStatisticsSnapshot(expression, root, {snapshot})->CopyStatistics(budget);
	auto &columns = result.relation.columns;
	REQUIRE(columns.size() == 3);
	REQUIRE(result.columns[0].distinct_count.IsValid());
	CHECK(result.columns[0].distinct_count.GetIndex() == 6);
	CHECK(columns[0].semi_anti_join_domain_evidence == evidence);
	CHECK(columns[1].semi_anti_join_domain_evidence == SemiAntiJoinDomainEvidence {});
	CHECK(columns[2].semi_anti_join_domain_evidence == SemiAntiJoinDomainEvidence {});
	con.Rollback();
}

TEST_CASE("CBO scoped projection statistics distinguish local and outer binding depths",
          "[cbo][cbo_statistics][cbo_a54_outer_statistics]") {
	const auto reverse = GENERATE(false, true);
	const auto domain_bound = GENERATE(false, true);
	CAPTURE(reverse, domain_bound);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	vector<unique_ptr<Expression>> expressions;
	for (idx_t depth : {idx_t(0), idx_t(1), idx_t(2), idx_t(1)}) {
		expressions.push_back(make_uniq<BoundColumnRefExpression>(
		    LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0)), depth));
	}
	auto plan = make_uniq<LogicalProjection>(TableIndex(5), std::move(expressions));
	plan->children.push_back(StatisticsScan(make_shared_ptr<idx_t>(0), true));
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(expression)[0];
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto input = provider.GetGroupStatisticsSnapshot(child);
	auto scope = [&](int32_t value) {
		auto view = input->CopyStatistics(budget);
		RelationStatisticsHelper::ApplyCardinality(view.relation, 1);
		view.rows = 1;
		view.relation.unique_keys = {{0}};
		auto metadata = make_shared_ptr<BaseStatistics>(BaseStatistics::FromConstant(Value::INTEGER(value)));
		view.columns[0].statistics = metadata;
		view.columns[0].distinct_count = optional_idx(1);
		auto &column = view.relation.columns[0];
		column.total_domain = column.current_domain = DistinctCount(1, DistinctCountSource::EXACT);
		column.base_stats = metadata;
		column.value_bounds = metadata;
		column.semi_anti_join_domain_evidence.MarkUnique();
		if (domain_bound) {
			column.semi_anti_join_domain_evidence.TightenDomainBound(7);
		}
		return provider.CreateSnapshot(child, view, budget);
	};
	auto first = scope(101);
	auto second = scope(201);
	vector<NativeStatisticsScope> outer {{first, 1}, {second, 2}};
	if (reverse) {
		std::reverse(outer.begin(), outer.end());
	}
	shared_ptr<const NativeStatisticsSnapshot> result;
	CHECK_NOTHROW(result = provider.GetPlanStatisticsSnapshot(expression, root, {input}, outer));
	if (result) {
		CHECK(result->estimated_rows == 12);
		REQUIRE(result->GetColumns().size() == 4);
		CHECK_FALSE(result->GetColumns()[0].statistics);
		for (idx_t i = 1; i < 4; i++) {
			REQUIRE(result->GetColumns()[i].statistics);
			CHECK(NumericStats::Min(*result->GetColumns()[i].statistics) == Value::INTEGER(i == 2 ? 201 : 101));
			CHECK(result->GetColumns()[i].distinct_count == optional_idx(1));
		}
		CHECK(result->bindings == memo.GetOriginalOutputBindings(root));
		auto projected = result->CopyStatistics(budget);
		CHECK(projected.relation.unique_keys.empty());
		for (idx_t i = 1; i < 4; i++) {
			auto &evidence = projected.relation.columns[i].semi_anti_join_domain_evidence;
			CHECK(evidence.GetDomainBound() == (domain_bound ? optional_idx(7) : optional_idx()));
			auto supported = projected.relation.columns[i].GetSupportedSemiAntiDomainSize();
			CHECK(supported.has_value() == domain_bound);
			if (supported) {
				CHECK(*supported == 7);
			}
		}
		CHECK(first->CopyStatistics(budget).relation.columns[0].GetSupportedSemiAntiDomainSize() ==
		      optional<CardinalityValue>(CardinalityValue(1)));
		CHECK_FALSE(input->GetColumns()[0].statistics);
		CHECK(NumericStats::Min(*first->GetColumns()[0].statistics) == Value::INTEGER(101));
		CHECK(NumericStats::Min(*second->GetColumns()[0].statistics) == Value::INTEGER(201));
	}
	auto population = input->CopyStatistics(budget);
	RelationStatisticsHelper::ApplyCardinality(population.relation, 3);
	population.rows = 3;
	population.relation.unique_keys = {{0}};
	auto range = make_shared_ptr<BaseStatistics>(BaseStatistics::CreateUnknown(LogicalType::INTEGER));
	NumericStats::SetMin(*range, Value::INTEGER(101));
	NumericStats::SetMax(*range, Value::INTEGER(103));
	population.columns[0].statistics = range;
	population.columns[0].distinct_count = optional_idx(3);
	auto &population_column = population.relation.columns[0];
	population_column.total_domain = population_column.current_domain = DistinctCount(3, DistinctCountSource::EXACT);
	population_column.base_stats = range;
	population_column.value_bounds = range;
	population_column.semi_anti_join_domain_evidence.MarkUnique();
	if (domain_bound) {
		population_column.semi_anti_join_domain_evidence.TightenDomainBound(7);
	}
	auto frame = provider.CreateSnapshot(child, population, budget);
	vector<NativeStatisticsScope> varied_outer {{frame, 1}, {second, 2}};
	if (reverse) {
		std::reverse(varied_outer.begin(), varied_outer.end());
	}
	auto varied = provider.GetPlanStatisticsSnapshot(expression, root, {input}, varied_outer);
	auto per_invocation = varied->CopyStatistics(budget);
	CHECK(varied->estimated_rows == 12);
	CHECK(per_invocation.relation.columns[1].total_domain.distinct_count == 3);
	CHECK(per_invocation.relation.columns[1].current_domain.distinct_count == 1);
	CHECK(varied->GetColumns()[1].distinct_count == optional_idx(1));
	REQUIRE(varied->GetColumns()[1].statistics);
	CHECK(NumericStats::Min(*varied->GetColumns()[1].statistics) == Value::INTEGER(101));
	CHECK(NumericStats::Max(*varied->GetColumns()[1].statistics) == Value::INTEGER(103));
	CHECK(frame->GetColumns()[0].distinct_count == optional_idx(3));

	auto reject = [&](const vector<NativeStatisticsScope> &scopes) {
		REQUIRE_THROWS_MATCHES(provider.GetPlanStatisticsSnapshot(expression, root, {input}, scopes), std::exception,
		                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("outer")));
	};
	reject({});
	reject({{first, 0}, {second, 2}});
	reject({{first, 1}, {second, 3}});
	reject({{first, 1}, {second, 1}});
	reject({{nullptr, 1}, {second, 2}});
	NativeStatisticsProvider foreign(*con.context, memo, budget, 17);
	reject({{foreign.GetGroupStatisticsSnapshot(child), 1}, {second, 2}});
	auto invalid_type = first->CopyStatistics(budget);
	invalid_type.columns[0].type = LogicalType::VARCHAR;
	reject({{provider.CreateSnapshot(child, invalid_type, budget), 1}, {second, 2}});
	auto canonical = provider.GetGroupStatisticsSnapshot(root);
	CHECK_FALSE(canonical->GetColumns()[1].statistics);
	reject({});
	auto repeated = provider.GetPlanStatisticsSnapshot(expression, root, {input}, outer);
	REQUIRE(result);
	CHECK(*result == *repeated);
	auto &original = memo.GetOperatorSnapshot(expression).GetOperator();
	for (idx_t i = 0; i < 4; i++) {
		auto &reference = original.expressions[i]->Cast<BoundColumnRefExpression>();
		CHECK(reference.Binding() == ColumnBinding(TableIndex(1), ProjectionIndex(0)));
		CHECK(reference.Depth() == (i == 0 ? 0 : i == 2 ? 2 : 1));
	}

	con.Rollback();
}

TEST_CASE("CBO scoped projection keeps local rows and scales native outer list metadata",
          "[cbo][cbo_statistics][cbo_a54_outer_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto type = LogicalType::LIST(LogicalType::INTEGER);
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(
	    make_uniq<BoundColumnRefExpression>(type, ColumnBinding(TableIndex(1), ProjectionIndex(0)), 1));
	auto plan = make_uniq<LogicalProjection>(TableIndex(5), std::move(expressions));
	auto scan = StatisticsScan(make_shared_ptr<idx_t>(0), true, type);
	scan->bind_data.write().Cast<StatisticsBindData>().rows = 24;
	plan->children.push_back(std::move(scan));
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(expression)[0];
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto input = provider.GetGroupStatisticsSnapshot(child);
	for (idx_t length : {idx_t(2), idx_t(5)}) {
		CAPTURE(length);
		auto view = input->CopyStatistics(budget);
		RelationStatisticsHelper::ApplyCardinality(view.relation, 12);
		view.rows = 12;
		vector<Value> values(length, Value::INTEGER(7));
		auto metadata = make_shared_ptr<BaseStatistics>(
		    BaseStatistics::FromConstant(Value::LIST(LogicalType::INTEGER, std::move(values))));
		auto lengths = ListStats::GetLengthData(*metadata);
		lengths.has_total_list_length = true;
		lengths.total_list_length = length * 12;
		ListStats::SetLengthData(*metadata, lengths);
		view.columns[0].statistics = metadata;
		view.columns[0].distinct_count = optional_idx(1);
		auto &column = view.relation.columns[0];
		column.total_domain = column.current_domain = DistinctCount(1, DistinctCountSource::EXACT);
		column.base_stats = column.list_stats = metadata;
		column.value_bounds = metadata;
		auto scope = provider.CreateSnapshot(child, view, budget);
		auto result = provider.GetPlanStatisticsSnapshot(expression, root, {input}, {{scope, 1}});
		CHECK(result->estimated_rows == 24);
		CHECK(result->max_cardinality == input->max_cardinality);
		REQUIRE(result->GetColumns()[0].statistics);
		CHECK(ListStats::TotalListLength(*result->GetColumns()[0].statistics) == optional_idx(length * 24));
		auto output = result->CopyStatistics(budget);
		auto &projected = output.relation.columns[0];
		REQUIRE(projected.list_stats);
		REQUIRE(projected.base_stats);
		REQUIRE(projected.value_bounds);
		CHECK(ListStats::TotalListLength(*projected.list_stats) == optional_idx(length * 24));
		CHECK(ListStats::TotalListLength(*projected.base_stats) == optional_idx(length * 24));
		CHECK(ListStats::TotalListLength(*projected.value_bounds) == optional_idx(length * 24));
		CHECK(ListStats::MinListLength(*result->GetColumns()[0].statistics) == optional_idx(length));
		CHECK(ListStats::MaxListLength(*result->GetColumns()[0].statistics) == optional_idx(length));
		CHECK(ListStats::TotalListLength(*scope->GetColumns()[0].statistics) == optional_idx(length * 12));
		CHECK_FALSE(input->GetColumns()[0].statistics);
	}
	con.Rollback();
}

TEST_CASE("CBO scoped Filter statistics consume parameter bounds and preserve local layout",
          "[cbo][cbo_statistics][cbo_a54_outer_filter]") {
	const auto flip = GENERATE(false, true);
	const auto comparison = GENERATE(ExpressionType::COMPARE_EQUAL, ExpressionType::COMPARE_NOT_DISTINCT_FROM);
	CAPTURE(flip, comparison);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto local =
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0)));
	auto outer =
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0)), 1);
	auto condition =
	    BoundComparisonExpression::Bind(*con.context, comparison, flip ? std::move(outer) : std::move(local),
	                                    flip ? std::move(local) : std::move(outer));
	auto filter = make_uniq<LogicalFilter>(std::move(condition));
	filter->children.push_back(StatisticsScan(make_shared_ptr<idx_t>(0), true));
	auto root = memo.InsertLogicalPlan(std::move(filter));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(expression)[0];
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto view = provider.GetGroupStatistics(child);
	auto range = make_shared_ptr<BaseStatistics>(BaseStatistics::CreateUnknown(LogicalType::INTEGER));
	range->Set(StatsInfo::CANNOT_HAVE_NULL_VALUES);
	NumericStats::SetMin(*range, Value::INTEGER(0));
	NumericStats::SetMax(*range, Value::INTEGER(3));
	view.columns[0].statistics = range;
	view.columns[0].distinct_count = optional_idx(4);
	auto &column = view.relation.columns[0];
	column.total_domain = column.current_domain = DistinctCount(4, DistinctCountSource::EXACT);
	column.base_stats = range;
	column.value_bounds = range;
	auto input = provider.CreateSnapshot(child, view, budget);
	auto parameter = [&](const Value &value) {
		auto scope = view;
		RelationStatisticsHelper::ApplyCardinality(scope.relation, 1);
		scope.rows = 1;
		auto metadata = make_shared_ptr<BaseStatistics>(BaseStatistics::FromConstant(value));
		scope.columns[0].statistics = metadata;
		scope.columns[0].distinct_count = optional_idx(1);
		auto &bound = scope.relation.columns[0];
		bound.total_domain = bound.current_domain = DistinctCount(1, DistinctCountSource::EXACT);
		bound.base_stats = metadata;
		bound.value_bounds = metadata;
		return provider.CreateSnapshot(child, scope, budget);
	};
	for (int32_t value : {1, 9}) {
		CAPTURE(value);
		auto scope = parameter(Value::INTEGER(value));
		shared_ptr<const NativeStatisticsSnapshot> result;
		CHECK_NOTHROW(result = provider.GetPlanStatisticsSnapshot(expression, root, {input}, {{scope, 1}}));
		if (result) {
			CHECK(result->estimated_rows == (value == 1 ? 3 : 0));
			CHECK(result->bindings == input->bindings);
			REQUIRE(result->GetColumns().size() == 1);
			if (value == 1) {
				auto output = result->CopyStatistics(budget);
				CHECK(output.relation.columns[0].current_domain.distinct_count == 1);
				CHECK(output.relation.columns[0].semi_anti_join_domain_evidence.GetDomainBound() == optional_idx(1));
				CHECK(result->GetColumns()[0].distinct_count == optional_idx(1));
			} else {
				CHECK(result->max_cardinality == optional_idx(0));
			}
		}
	}
	auto null_scope = parameter(Value(LogicalType::INTEGER));
	auto empty = provider.GetPlanStatisticsSnapshot(expression, root, {input}, {{null_scope, 1}});
	CHECK(empty->estimated_rows == 0);
	CHECK(empty->max_cardinality == optional_idx(0));
	auto unknown = parameter(Value::INTEGER(1))->CopyStatistics(budget);
	unknown.columns[0].statistics = nullptr;
	unknown.relation.columns[0].base_stats = nullptr;
	unknown.relation.columns[0].value_bounds = nullptr;
	auto unknown_scope = provider.CreateSnapshot(child, unknown, budget);
	auto estimated = provider.GetPlanStatisticsSnapshot(expression, root, {input}, {{unknown_scope, 1}});
	CHECK(estimated->estimated_rows == 3);
	CHECK(estimated->max_cardinality == input->max_cardinality);
	provider.GetGroupStatisticsSnapshot(root);
	REQUIRE_THROWS_MATCHES(provider.GetPlanStatisticsSnapshot(expression, root, {input}), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("outer")));

	auto null_input = input->CopyStatistics(budget);
	auto null_metadata = make_shared_ptr<BaseStatistics>(BaseStatistics::FromConstant(Value(LogicalType::INTEGER)));
	null_input.columns[0].statistics = null_metadata;
	null_input.columns[0].distinct_count = optional_idx(0);
	null_input.relation.columns[0].base_stats = null_metadata;
	null_input.relation.columns[0].value_bounds = null_metadata;
	null_input.relation.columns[0].total_domain = null_input.relation.columns[0].current_domain =
	    DistinctCount(0, DistinctCountSource::EXACT);
	auto null_rows = provider.CreateSnapshot(child, null_input, budget);
	auto null_result = provider.GetPlanStatisticsSnapshot(expression, root, {null_rows}, {{null_scope, 1}});
	CHECK(null_result->estimated_rows == (comparison == ExpressionType::COMPARE_NOT_DISTINCT_FROM ? 12 : 0));
	CHECK(input->estimated_rows == 12);
	CHECK(NumericStats::Max(*input->GetColumns()[0].statistics) == Value::INTEGER(3));
	con.Rollback();
}

TEST_CASE("CBO scoped Filter derives local conditions before parameter conditions",
          "[cbo][cbo_statistics][cbo_a54_outer_filter]") {
	const auto reverse = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto comparison = BoundComparisonExpression::Bind(
	    *con.context, ExpressionType::COMPARE_EQUAL,
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0))),
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0)), 1));
	vector<unique_ptr<Expression>> values;
	values.push_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(1))));
	values.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(0)));
	values.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(1)));
	auto local =
	    make_uniq<BoundOperatorExpression>(ExpressionType::COMPARE_IN, LogicalType::BOOLEAN, std::move(values));
	auto filter = make_uniq<LogicalFilter>();
	filter->expressions.push_back(std::move(comparison));
	filter->expressions.push_back(std::move(local));
	if (reverse) {
		std::reverse(filter->expressions.begin(), filter->expressions.end());
	}
	filter->children.push_back(StatisticsScan(make_shared_ptr<idx_t>(0), true, LogicalType::INTEGER, 2));
	auto root = memo.InsertLogicalPlan(std::move(filter));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(expression)[0];
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto view = provider.GetGroupStatistics(child);
	for (auto &column : view.relation.columns) {
		column.total_domain = column.current_domain = DistinctCount(4, DistinctCountSource::EXACT);
	}
	for (auto &column : view.columns) {
		column.distinct_count = optional_idx(4);
	}
	auto input = provider.CreateSnapshot(child, view, budget);
	RelationStatisticsHelper::ApplyCardinality(view.relation, 1);
	view.rows = 1;
	auto scope = provider.CreateSnapshot(child, view, budget);
	auto result = provider.GetPlanStatisticsSnapshot(expression, root, {input}, {{scope, 1}});
	// Local IN retains six rows; its updated x domain makes the parameter equality estimate ceil(6/3.5).
	CHECK(result->estimated_rows == 2);
	CHECK(result->bindings == input->bindings);
	REQUIRE(result->GetColumns().size() == 2);
	CHECK(result->GetColumns()[0].distinct_count == optional_idx(1));
	CHECK(result->GetColumns()[1].distinct_count == optional_idx(2));
	CHECK(input->estimated_rows == 12);
	con.Rollback();
}

TEST_CASE("CBO scoped INNER Join statistics condition selected children without moving output slots",
          "[cbo][cbo_statistics][cbo_a54_outer_join]") {
	const auto local_condition = GENERATE(false, true);
	const auto projected = GENERATE(false, true);
	const auto parameter_right = GENERATE(false, true);
	const auto flipped = GENERATE(false, true);
	CAPTURE(local_condition, projected, parameter_right, flipped);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto join = make_uniq<LogicalComparisonJoin>(JoinType::INNER);
	auto reference = [](idx_t table, idx_t depth = 0) -> unique_ptr<Expression> {
		return make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER,
		                                           ColumnBinding(TableIndex(table), ProjectionIndex(0)), depth);
	};
	auto local_reference = reference(parameter_right ? 2 : 1);
	auto parameter_reference = reference(1, 1);
	join->conditions.emplace_back(flipped ? std::move(parameter_reference) : std::move(local_reference),
	                              flipped ? std::move(local_reference) : std::move(parameter_reference),
	                              ExpressionType::COMPARE_EQUAL);
	join->left_projection_map = projected ? vector<ProjectionIndex> {ProjectionIndex(1)}
	                                      : vector<ProjectionIndex> {ProjectionIndex(0), ProjectionIndex(1)};
	if (local_condition) {
		join->conditions.emplace_back(reference(1), reference(2), ExpressionType::COMPARE_EQUAL);
	}
	join->children.push_back(StatisticsScan(make_shared_ptr<idx_t>(0), true, LogicalType::INTEGER, 2));
	auto right = StatisticsScan(make_shared_ptr<idx_t>(0), true);
	right->table_index = TableIndex(2);
	right->bind_data.write().Cast<StatisticsBindData>().rows = 5;
	join->children.push_back(std::move(right));
	auto root = memo.InsertLogicalPlan(std::move(join));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto groups = memo.GetChildGroups(expression);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	vector<shared_ptr<const NativeStatisticsSnapshot>> children;
	for (idx_t i = 0; i < 2; i++) {
		auto view = provider.GetGroupStatistics(groups[i]);
		const idx_t values = i == 0 ? 4 : 5;
		auto metadata = make_shared_ptr<BaseStatistics>(BaseStatistics::CreateUnknown(LogicalType::INTEGER));
		metadata->Set(StatsInfo::CANNOT_HAVE_NULL_VALUES);
		NumericStats::SetMin(*metadata, Value::INTEGER(0));
		NumericStats::SetMax(*metadata, Value::INTEGER(values - 1));
		for (idx_t column_index = 0; column_index < view.columns.size(); column_index++) {
			view.columns[column_index].statistics = metadata;
			view.columns[column_index].distinct_count = optional_idx(values);
			auto &column = view.relation.columns[column_index];
			column.total_domain = column.current_domain = DistinctCount(values, DistinctCountSource::EXACT);
			column.base_stats = metadata;
			column.value_bounds = metadata;
		}
		children.push_back(provider.CreateSnapshot(groups[i], view, budget));
	}
	for (int32_t value : {1, 9}) {
		CAPTURE(value);
		auto view = children[0]->CopyStatistics(budget);
		RelationStatisticsHelper::ApplyCardinality(view.relation, 1);
		view.rows = 1;
		auto metadata = make_shared_ptr<BaseStatistics>(BaseStatistics::FromConstant(Value::INTEGER(value)));
		view.columns[0].statistics = metadata;
		view.columns[0].distinct_count = optional_idx(1);
		view.relation.columns[0].total_domain = view.relation.columns[0].current_domain =
		    DistinctCount(1, DistinctCountSource::EXACT);
		view.relation.columns[0].base_stats = metadata;
		view.relation.columns[0].value_bounds = metadata;
		auto scope = provider.CreateSnapshot(groups[0], view, budget);
		shared_ptr<const NativeStatisticsSnapshot> result;
		CHECK_NOTHROW(result = provider.GetPlanStatisticsSnapshot(expression, root, children, {{scope, 1}}));
		if (result) {
			CHECK(result->estimated_rows == (value == 9 ? 0 : local_condition ? 3 : parameter_right ? 12 : 15));
			CHECK(result->bindings == memo.GetOriginalOutputBindings(root));
			REQUIRE(result->GetColumns().size() == (projected ? 2 : 3));
			CHECK(result->bindings[0] == ColumnBinding(TableIndex(1), ProjectionIndex(projected ? 1 : 0)));
			if (value == 9) {
				CHECK(result->max_cardinality == optional_idx(0));
			} else {
				if (parameter_right || !projected) {
					CHECK(result->GetColumns()[parameter_right ? result->GetColumns().size() - 1 : 0].distinct_count ==
					      optional_idx(1));
				}
				REQUIRE(result->GetColumns().back().statistics);
				CHECK(NumericStats::Max(*result->GetColumns().back().statistics) == Value::INTEGER(4));
			}
		}
	}
	CHECK_THROWS(provider.GetPlanStatisticsSnapshot(expression, root, children));
	CHECK(memo.GetOperatorSnapshot(expression)
	          .GetOperator()
	          .Cast<LogicalComparisonJoin>()
	          .conditions[0]
	          .GetLHS()
	          .Cast<BoundColumnRefExpression>()
	          .Depth() == (flipped ? 1 : 0));
	CHECK(children[0]->estimated_rows == 12);
	CHECK(children[1]->estimated_rows == 5);
	for (idx_t i = 0; i < children.size(); i++) {
		REQUIRE(children[i]->GetColumns()[0].statistics);
		CHECK(NumericStats::Min(*children[i]->GetColumns()[0].statistics) == Value::INTEGER(0));
		CHECK(NumericStats::Max(*children[i]->GetColumns()[0].statistics) == Value::INTEGER(i == 0 ? 3 : 4));
		CHECK(children[i]->GetColumns()[0].distinct_count == optional_idx(i == 0 ? 4 : 5));
	}
	con.Rollback();
}

TEST_CASE("CBO scoped Join statistics reject duplicate-eliminated and extra-expression shapes",
          "[cbo][cbo_statistics][cbo_a54_outer_join]") {
	const auto type = GENERATE(JoinType::LEFT, JoinType::RIGHT, JoinType::OUTER, JoinType::SEMI, JoinType::ANTI,
	                           JoinType::RIGHT_SEMI, JoinType::RIGHT_ANTI, JoinType::MARK, JoinType::SINGLE);
	const auto duplicate_elimination = GENERATE(false, true);
	CAPTURE(type, duplicate_elimination);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto join = make_uniq<LogicalComparisonJoin>(type);
	join->mark_index = TableIndex(3);
	join->conditions.emplace_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0))),
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0)), 1),
	    ExpressionType::COMPARE_EQUAL);
	if (duplicate_elimination) {
		join->duplicate_eliminated_columns.push_back(make_uniq<BoundColumnRefExpression>(
		    LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0))));
	} else {
		join->expressions.push_back(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
	}
	join->children.push_back(StatisticsScan(make_shared_ptr<idx_t>(0), true));
	auto right = StatisticsScan(make_shared_ptr<idx_t>(0), true);
	right->table_index = TableIndex(2);
	join->children.push_back(std::move(right));
	auto root = memo.InsertLogicalPlan(std::move(join));
	auto expression = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	vector<shared_ptr<const NativeStatisticsSnapshot>> children;
	for (auto child : memo.GetChildGroups(expression)) {
		children.push_back(provider.GetGroupStatisticsSnapshot(child));
	}
	CHECK_THROWS_MATCHES(provider.GetPlanStatisticsSnapshot(expression, root, children, {{children[0], 1}}),
	                     std::exception,
	                     ExceptionMatches(ExceptionType::NOT_IMPLEMENTED, Catch::Contains("outer statistics")));
	con.Rollback();
}

TEST_CASE("CBO CTE statistics propagate implicit producer invalidation through ordinary parents",
          "[cbo][cbo_statistics][cbo_statistics_lifetime]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto calls = make_shared_ptr<idx_t>(0);
	auto consumer = make_uniq<LogicalCTERef>(TableIndex(2), TableIndex(77), vector<LogicalType> {LogicalType::INTEGER},
	                                         vector<Identifier> {"k"});
	vector<unique_ptr<Expression>> output;
	output.push_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(2), ProjectionIndex(0))));
	auto query = make_uniq<LogicalProjection>(TableIndex(90), std::move(output));
	query->children.push_back(std::move(consumer));
	auto plan = make_uniq<LogicalMaterializedCTE>("dependency", TableIndex(77), 1, StatisticsScan(calls, true),
	                                              std::move(query), CTEMaterialize::CTE_MATERIALIZE_ALWAYS);
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto children = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root));
	auto producer = children[0];
	auto parent = children[1];
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto before = provider.GetGroupStatisticsSnapshot(parent);
	REQUIRE(before->estimated_rows == 12);
	REQUIRE(*calls == 1);
	auto parent_version = memo.GetLogicalPropertiesVersion(parent);
	vector<unique_ptr<Expression>> identity;
	identity.push_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0))));
	auto projection = make_uniq<LogicalProjection>(TableIndex(1), std::move(identity));
	auto &source_node = memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(producer)).GetOperator();
	projection->children.push_back(
	    make_uniq<LogicalEmptyResult>(source_node.types, memo.GetOriginalOutputBindings(producer)));
	projection->ResolveOperatorTypes();
	auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(projection));
	memo.InsertEquivalentExpression(producer, std::move(captured.snapshot), {producer});
	REQUIRE(parent_version == memo.GetLogicalPropertiesVersion(parent));
	CHECK_FALSE(before->HasCurrentGroup(memo, budget));
	auto after = provider.GetGroupStatisticsSnapshot(parent);
	CHECK(after->estimated_rows == 12);
	CHECK(*calls == 2);
	CHECK(after->HasCurrentGroup(memo, budget));
	CHECK(before->estimated_rows == 12);
	con.Rollback();
}

TEST_CASE("CBO fixed output statistics retain the selected input dependency proof",
          "[cbo][cbo_statistics][cbo_statistics_lifetime]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(StatisticsConstants(1, false));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(expression)[0];
	auto dependency = memo.InsertLogicalPlan(StatisticsConstants(55, false));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto original = provider.GetGroupStatisticsSnapshot(child);
	auto dependencies = original->dependencies;
	dependencies.push_back({dependency, memo.GetLogicalPropertiesVersion(dependency)});
	auto selected =
	    make_shared_ptr<const NativeStatisticsSnapshot>(original->version, child, original->CopyStatistics(budget),
	                                                    budget, original->group_version, std::move(dependencies));
	auto canonical = provider.GetGroupStatisticsSnapshot(root);
	auto fixed = provider.GetPlanStatisticsSnapshot(expression, root, {selected});
	REQUIRE(fixed != canonical);
	REQUIRE(fixed->HasCurrentGroup(memo, budget));
	vector<unique_ptr<Expression>> output;
	for (auto slot : ProjectionIndex::GetIndexes(2)) {
		output.push_back(
		    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(55), slot)));
	}
	auto projection = make_uniq<LogicalProjection>(TableIndex(55), std::move(output));
	auto &source = memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(dependency)).GetOperator();
	projection->children.push_back(
	    make_uniq<LogicalEmptyResult>(source.types, memo.GetOriginalOutputBindings(dependency)));
	projection->ResolveOperatorTypes();
	auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(projection));
	memo.InsertEquivalentExpression(dependency, std::move(captured.snapshot), {dependency});
	REQUIRE(fixed->group_version == memo.GetLogicalPropertiesVersion(root));
	CHECK_FALSE(fixed->HasCurrentGroup(memo, budget));
	con.Rollback();
}

TEST_CASE("CBO statistics register sources without walking unrelated logical expressions",
          "[cbo][cbo_statistics][cbo_statistics_registration_locality]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto calls = make_shared_ptr<idx_t>(0);
	memo.InsertLogicalPlan(StatisticsScan(calls, true));
	auto unrelated = [&](idx_t value) {
		auto plan = StatisticsConstants(100 + value, false);
		plan->expressions[0] = make_uniq<BoundConstantExpression>(Value::INTEGER(int32_t(value)));
		return memo.InsertLogicalPlan(std::move(plan));
	};
	for (idx_t value = 100; value < 164; value++) {
		unrelated(value);
	}
	SearchBudget budget(*con.context, 100000);
	auto before = budget.GetMandatoryWorkCount();
	NativeStatisticsProvider provider(*con.context, memo, budget);
	CHECK(budget.GetMandatoryWorkCount() - before <= 4);
	CHECK(*calls == 0);
	for (idx_t value = 200; value < 202; value++) {
		auto old_version = provider.GetVersion();
		unrelated(value);
		before = budget.GetMandatoryWorkCount();
		CHECK_FALSE(provider.GetVersion() == old_version);
		CHECK(budget.GetMandatoryWorkCount() - before <= 4);
		CHECK(*calls == 0);
	}
	con.Rollback();
}

TEST_CASE("CBO statistics source registration recovers after rolled-back consumer insertion",
          "[cbo][cbo_statistics][cbo_statistics_registration_locality]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(StatisticsConstants(1, false));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	REQUIRE(provider.GetGroupStatisticsSnapshot(root));
	auto consumer = make_uniq<LogicalCTERef>(TableIndex(99), TableIndex(77),
	                                         vector<LogicalType> {LogicalType::INTEGER, LogicalType::INTEGER},
	                                         vector<Identifier> {"x", "y"});
	consumer->ResolveOperatorTypes();
	NativeCandidatePlan candidate;
	auto input = candidate.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(consumer)).snapshot, {});
	auto plan = StatisticsConstants(100, false);
	plan->children[0] = make_uniq<LogicalEmptyResult>(
	    vector<LogicalType> {LogicalType::INTEGER, LogicalType::INTEGER},
	    vector<ColumnBinding> {{TableIndex(99), ProjectionIndex(0)}, {TableIndex(99), ProjectionIndex(1)}});
	plan->ResolveOperatorTypes();
	candidate.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(plan)).snapshot,
	                        {NativeCandidateInput::NewExpression(input)});
	auto count = memo.GetExpressionCount();
	idx_t permits = 0;
	CHECK_FALSE(memo.InsertEquivalentPlan(root, std::move(candidate), {}, [&]() {
		if (++permits == 1) {
			return true;
		}
		CHECK_THROWS_WITH(provider.GetVersion(), Catch::Contains("no producer definition"));
		CHECK_THROWS_WITH(provider.GetVersion(), Catch::Contains("no producer definition"));
		return false;
	}));
	REQUIRE(permits == 2);
	REQUIRE(memo.GetExpressionCount() == count);
	CHECK_NOTHROW(provider.GetVersion());
	CHECK(provider.GetGroupStatisticsSnapshot(root)->estimated_rows == 1);
	con.Rollback();
}

TEST_CASE("CBO CTE registration follows producer aliases and rejects rolled-back ownership",
          "[cbo][cbo_statistics][cbo_statistics_registration_locality]") {
	const bool rollback = GENERATE(false, true);
	CAPTURE(rollback);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto definition = [&](idx_t table, bool cast) {
		auto producer = StatisticsConstants(table, false);
		if (cast) {
			producer->expressions[0] = BoundCastExpression::AddCastToType(
			    *con.context, make_uniq<BoundConstantExpression>(Value::BIGINT(7)), LogicalType::INTEGER);
		}
		auto consumer = make_uniq<LogicalCTERef>(TableIndex(table + 1), TableIndex(77),
		                                         vector<LogicalType> {LogicalType::INTEGER, LogicalType::INTEGER},
		                                         vector<Identifier> {"x", "y"});
		return memo.InsertLogicalPlan(make_uniq<LogicalMaterializedCTE>("registered", TableIndex(77), 2,
		                                                                std::move(producer), std::move(consumer),
		                                                                CTEMaterialize::CTE_MATERIALIZE_ALWAYS));
	};
	auto left = definition(1, false);
	auto left_input = memo.GetChildGroups(memo.GetRepresentativeExpressionId(left))[0];
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto right = definition(3, true);
	auto right_input = memo.GetChildGroups(memo.GetRepresentativeExpressionId(right))[0];
	REQUIRE(memo.ResolveGroup(left_input) != memo.ResolveGroup(right_input));
	CHECK_THROWS_WITH(provider.GetVersion(), Catch::Contains("Ambiguous native CTE producer"));
	CHECK_THROWS_WITH(provider.GetVersion(), Catch::Contains("Ambiguous native CTE producer"));
	if (rollback) {
		bool saw_current = false;
		auto reject_registration = [&]() {
			if (memo.ResolveGroup(left_input) != memo.ResolveGroup(right_input)) {
				return;
			}
			provider.GetVersion();
			saw_current = true;
			throw InvalidInputException("reject after source registration");
		};
		CHECK_THROWS_WITH(memo.MergeGroups(left_input, right_input, {}, reject_registration),
		                  Catch::Contains("reject after source registration"));
		REQUIRE(saw_current);
		REQUIRE(memo.ResolveGroup(left_input) != memo.ResolveGroup(right_input));
		CHECK_THROWS_WITH(provider.GetVersion(), Catch::Contains("Ambiguous native CTE producer"));
		CHECK_THROWS_WITH(provider.GetVersion(), Catch::Contains("Ambiguous native CTE producer"));
	}
	memo.MergeGroups(left_input, right_input);
	CHECK_NOTHROW(provider.GetVersion());
	auto consumer = memo.GetChildGroups(memo.GetRepresentativeExpressionId(left))[1];
	CHECK(memo.ResolveGroup(provider.GetCTEProducerGroup(memo.GetRepresentativeExpressionId(consumer))) ==
	      memo.ResolveGroup(left_input));
	con.Rollback();
}

TEST_CASE("CBO source registration refuses Memo changes inside a native table lookup",
          "[cbo][cbo_statistics][cbo_statistics_registration_locality]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	bool enabled = false;
	auto scan = StatisticsScan(make_shared_ptr<idx_t>(0), true);
	scan->bind_data.write().Cast<StatisticsBindData>().on_metadata = [&]() {
		if (enabled) {
			memo.InsertLogicalPlan(StatisticsConstants(17, false));
		}
	};
	auto function = *scan->function.GetDefinition();
	function.get_table_entry = [](optional_ptr<const FunctionData> data) -> optional_ptr<TableCatalogEntry> {
		data->Cast<StatisticsBindData>().on_metadata();
		return nullptr;
	};
	scan->function = BoundTableFunction(function);
	memo.InsertLogicalPlan(std::move(scan));
	SearchBudget budget(*con.context, 100000);
	enabled = true;
	CHECK_THROWS_WITH(NativeStatisticsProvider(*con.context, memo, budget),
	                  Catch::Contains("Memo changed during CBO source registration"));
	enabled = false;
	CHECK_NOTHROW(NativeStatisticsProvider(*con.context, memo, budget));
	con.Rollback();
}

TEST_CASE("CBO statistics source registration retries invalid Memo updates atomically",
          "[cbo][cbo_statistics][cbo_statistics_registration]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(StatisticsConstants(1, false));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	REQUIRE(provider.GetGroupStatisticsSnapshot(root));
	auto consumer = make_uniq<LogicalCTERef>(TableIndex(99), TableIndex(77), vector<LogicalType> {LogicalType::INTEGER},
	                                         vector<Identifier> {"k"});
	memo.InsertLogicalPlan(std::move(consumer));
	for (idx_t attempt = 0; attempt < 3; attempt++) {
		CHECK_THROWS_WITH(provider.GetVersion(), Catch::Contains("no producer definition"));
		CHECK_THROWS_WITH(provider.GetGroupStatisticsSnapshot(root), Catch::Contains("no producer definition"));
	}
	con.Rollback();
}

TEST_CASE("CBO CTE consumers rebind complete producer populations and costing statistics pairs",
          "[cbo][cbo_statistics][cbo_a54_cte_statistics]") {
	const auto unknown_rows = GENERATE(false, true);
	CAPTURE(unknown_rows);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto reference = [](idx_t alias) -> unique_ptr<LogicalOperator> {
		return make_uniq<LogicalCTERef>(TableIndex(alias), TableIndex(77), vector<LogicalType> {LogicalType::INTEGER},
		                                vector<Identifier> {"k"});
	};
	auto consumers = make_uniq<LogicalCrossProduct>(reference(2), reference(3));
	auto plan = make_uniq<LogicalMaterializedCTE>("stats_cte", TableIndex(77), 1,
	                                              StatisticsScan(make_shared_ptr<idx_t>(0), true), std::move(consumers),
	                                              CTEMaterialize::CTE_MATERIALIZE_ALWAYS);
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto root_expression = memo.GetRepresentativeExpressionId(root);
	auto source = memo.GetChildGroups(root_expression)[0];
	auto query = memo.GetChildGroups(root_expression)[1];
	auto aliases = memo.GetChildGroups(memo.GetRepresentativeExpressionId(query));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto producer = provider.GetGroupStatistics(source);
	auto population = [&](idx_t rows, bool known) {
		auto view = producer;
		RelationStatisticsHelper::ApplyCardinality(view.relation, rows);
		view.rows = known ? optional_idx(rows) : optional_idx();
		view.source = known ? StatisticsSource::NATIVE_ESTIMATE : StatisticsSource::UNKNOWN;
		view.relation.max_cardinality = optional_idx(rows == 0 ? 0 : 12);
		view.relation.unique_keys = {{0}};
		auto metadata = make_shared_ptr<BaseStatistics>(BaseStatistics::CreateUnknown(LogicalType::INTEGER));
		metadata->Set(StatsInfo::CANNOT_HAVE_NULL_VALUES);
		NumericStats::SetMin(*metadata, Value::INTEGER(0));
		NumericStats::SetMax(*metadata, Value::INTEGER(rows == 0 ? 0 : rows - 1));
		view.columns[0].statistics = metadata;
		view.columns[0].distinct_count = optional_idx(rows);
		auto &column = view.relation.columns[0];
		column.total_domain = DistinctCount(12, DistinctCountSource::EXACT);
		column.current_domain = DistinctCount(rows, DistinctCountSource::EXACT);
		column.semi_anti_join_domain_evidence.MarkUnique();
		column.semi_anti_join_domain_evidence.TightenDomainBound(12);
		column.base_stats = metadata;
		column.value_bounds = metadata;
		return provider.CreateSnapshot(source, view, budget);
	};
	auto current = population(3, !unknown_rows);
	auto baseline = population(12, true);
	auto consumer =
	    provider.GetPlanStatistics(memo.GetRepresentativeExpressionId(aliases[0]), {}, {}, {{TableIndex(77), current}});
	REQUIRE(consumer.relation.columns[0].base_stats);
	NumericStats::SetMax(*consumer.relation.columns[0].base_stats, Value::INTEGER(99));
	vector<shared_ptr<const NativeStatisticsSnapshot>> outputs;
	for (auto alias : aliases) {
		auto expression = memo.GetRepresentativeExpressionId(alias);
		shared_ptr<const NativeStatisticsSnapshot> result;
		CHECK_NOTHROW(result =
		                  provider.GetPlanStatisticsSnapshot(expression, alias, {}, {}, {{TableIndex(77), current}}));
		outputs.push_back(result);
		if (result) {
			CHECK(result->estimated_rows == 3);
			CHECK(result->rows.IsValid() == !unknown_rows);
			CHECK(result->max_cardinality == optional_idx(12));
			CHECK(result->bindings == memo.GetOriginalOutputBindings(alias));
			REQUIRE(result->GetColumns().size() == 1);
			CHECK(result->GetColumns()[0].distinct_count == optional_idx(3));
			REQUIRE(result->GetColumns()[0].statistics);
			CHECK(NumericStats::Max(*result->GetColumns()[0].statistics) == Value::INTEGER(2));
			auto view = result->CopyStatistics(budget);
			REQUIRE(view.relation.columns[0].base_stats);
			CHECK(NumericStats::Max(*view.relation.columns[0].base_stats) == Value::INTEGER(2));
			CHECK(view.relation.columns[0].total_domain.distinct_count == 12);
			CHECK(view.relation.columns[0].current_domain.distinct_count == 3);
			CHECK(view.relation.unique_keys == vector<vector<idx_t>> {{0}});
			CHECK(view.relation.columns[0].semi_anti_join_domain_evidence ==
			      current->CopyStatistics(budget).relation.columns[0].semi_anti_join_domain_evidence);
		}
	}
	if (!outputs[0] || !outputs[1]) {
		con.Rollback();
		return;
	}
	auto query_statistics = provider.GetPlanStatisticsSnapshot(memo.GetRepresentativeExpressionId(query), query,
	                                                           outputs, {}, {{TableIndex(77), current}});
	auto selected_root = provider.GetPlanStatisticsSnapshot(root_expression, root, {current, query_statistics}, {},
	                                                        {{TableIndex(77), current}});
	CHECK(query_statistics->estimated_rows == 9);
	CHECK(selected_root->estimated_rows == 9);
	CHECK(selected_root->rows.IsValid() == !unknown_rows);
	CHECK(selected_root->bindings == memo.GetOriginalOutputBindings(root));
	auto expression = memo.GetRepresentativeExpressionId(aliases[0]);
	CHECK(provider.GetGroupStatisticsSnapshot(aliases[0])->estimated_rows == 12);
	CHECK_THROWS_MATCHES(provider.GetPlanStatisticsSnapshot(expression, aliases[0], {}), std::exception,
	                     ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("CTE")));
	CHECK_THROWS_MATCHES(
	    provider.GetPlanStatisticsSnapshot(expression, aliases[0], {}, {}, {{TableIndex(78), current}}), std::exception,
	    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("CTE")));
	auto cost_key = make_shared_ptr<OptimizationContextKey>();
	cost_key->group = aliases[0];
	cost_key->statistics = provider.GetVersion();
	cost_key->inputs.cte_statistics = {{TableIndex(77), current, baseline}};
	CostContext cost(std::move(cost_key));
	cost.state = CostContextState::COSTING;
	cost.expression = expression;
	CHECK_NOTHROW(cost.DeriveStatistics(memo, provider, budget));
	if (cost.statistics && cost.baseline_statistics) {
		CHECK(cost.statistics->estimated_rows == 3);
		CHECK(cost.baseline_statistics->estimated_rows == 12);
		CHECK(cost.statistics->rows.IsValid() == !unknown_rows);
		CHECK(cost.statistics->GetColumns()[0].distinct_count == optional_idx(3));
		CHECK(cost.baseline_statistics->GetColumns()[0].distinct_count == optional_idx(12));
		CHECK(cost.OwnsStatistics());
	}
	auto empty =
	    provider.GetPlanStatisticsSnapshot(expression, aliases[0], {}, {}, {{TableIndex(77), population(0, true)}});
	CHECK(empty->estimated_rows == 0);
	CHECK(empty->max_cardinality == optional_idx(0));
	CHECK_THROWS_MATCHES(
	    provider.GetPlanStatisticsSnapshot(expression, aliases[0], {}, {}, {{TableIndex(77), nullptr}}), std::exception,
	    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("CTE")));
	CHECK_THROWS_MATCHES(provider.GetPlanStatisticsSnapshot(expression, aliases[0], {}, {},
	                                                        {{TableIndex(77), current}, {TableIndex(77), current}}),
	                     std::exception, ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("CTE")));
	CHECK_THROWS_MATCHES(
	    provider.GetPlanStatisticsSnapshot(expression, aliases[0], {}, {}, {{TableIndex(77), outputs[0]}}),
	    std::exception, ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("CTE")));
	auto invalid = current->CopyStatistics(budget);
	invalid.columns[0].type = LogicalType::VARCHAR;
	auto wrong_type = provider.CreateSnapshot(source, invalid, budget);
	CHECK_THROWS_MATCHES(
	    provider.GetPlanStatisticsSnapshot(expression, aliases[0], {}, {}, {{TableIndex(77), wrong_type}}),
	    std::exception,
	    ExceptionMatches(ExceptionType::INVALID_INPUT,
	                     Catch::Contains("CTE statistics snapshot changes its native column type")));
	NativeStatisticsProvider foreign(*con.context, memo, budget, 1);
	CHECK_THROWS_MATCHES(
	    provider.GetPlanStatisticsSnapshot(expression, aliases[0], {}, {},
	                                       {{TableIndex(77), foreign.GetGroupStatisticsSnapshot(source)}}),
	    std::exception, ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("CTE")));
	auto missing_baseline_key = make_shared_ptr<OptimizationContextKey>(*cost.key);
	missing_baseline_key->inputs.cte_statistics[0].baseline = nullptr;
	CostContext missing_baseline(std::move(missing_baseline_key));
	missing_baseline.state = CostContextState::COSTING;
	missing_baseline.expression = expression;
	CHECK_THROWS_MATCHES(missing_baseline.DeriveStatistics(memo, provider, budget), std::exception,
	                     ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("CTE")));
	CHECK(current->estimated_rows == 3);
	CHECK(current->bindings == memo.GetOriginalOutputBindings(source));
	memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(88)));
	CHECK_THROWS_MATCHES(
	    provider.GetPlanStatisticsSnapshot(expression, aliases[0], {}, {}, {{TableIndex(77), current}}), std::exception,
	    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("CTE")));
	con.Rollback();
}

TEST_CASE("CBO CTE population inputs preserve producer slot permutations",
          "[cbo][cbo_statistics][cbo_a54_cte_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	vector<unique_ptr<Expression>> values;
	values.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(7)));
	values.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(9)));
	auto producer = make_uniq<LogicalProjection>(TableIndex(1), std::move(values));
	producer->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto consumer = make_uniq<LogicalCTERef>(TableIndex(2), TableIndex(77),
	                                         vector<LogicalType> {LogicalType::INTEGER, LogicalType::INTEGER},
	                                         vector<Identifier> {"x", "y"});
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalMaterializedCTE>("permuted", TableIndex(77), 2,
	                                                                     std::move(producer), std::move(consumer),
	                                                                     CTEMaterialize::CTE_MATERIALIZE_ALWAYS));
	auto children = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root));
	auto source = children[0];
	auto source_expression = memo.GetRepresentativeExpressionId(source);
	auto &snapshot = memo.GetOperatorSnapshot(source_expression);
	auto swapped = snapshot.CopyOperatorWithoutChildren();
	std::swap(swapped->expressions[0], swapped->expressions[1]);
	swapped->children.push_back(
	    make_uniq<LogicalEmptyResult>(snapshot.GetChildOutputTypes()[0], snapshot.GetChildOutputBindings()[0]));
	swapped->ResolveOperatorTypes();
	auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(swapped));
	auto alias = memo.InsertGroupExpression(std::move(captured.snapshot), memo.GetChildGroups(source_expression)).group;
	memo.MergeGroups(alias, source, {1, 0});
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto input = provider.GetGroupStatisticsSnapshot(alias);
	REQUIRE(input->GetColumns().size() == 2);
	REQUIRE(input->GetColumns()[0].statistics);
	REQUIRE(input->GetColumns()[1].statistics);
	CHECK(NumericStats::Min(*input->GetColumns()[0].statistics) == Value::INTEGER(9));
	CHECK(NumericStats::Min(*input->GetColumns()[1].statistics) == Value::INTEGER(7));
	auto result = provider.GetPlanStatisticsSnapshot(memo.GetRepresentativeExpressionId(children[1]), children[1], {},
	                                                 {}, {{TableIndex(77), input}});
	REQUIRE(result->GetColumns().size() == 2);
	REQUIRE(result->GetColumns()[0].statistics);
	REQUIRE(result->GetColumns()[1].statistics);
	CHECK(NumericStats::Min(*result->GetColumns()[0].statistics) == Value::INTEGER(7));
	CHECK(NumericStats::Min(*result->GetColumns()[1].statistics) == Value::INTEGER(9));
	CHECK(result->bindings == vector<ColumnBinding> {ColumnBinding(TableIndex(2), ProjectionIndex(0)),
	                                                 ColumnBinding(TableIndex(2), ProjectionIndex(1))});
	CHECK(NumericStats::Min(*input->GetColumns()[0].statistics) == Value::INTEGER(9));
	con.Rollback();
}

namespace {
shared_ptr<const NativeStatisticsSnapshot> ScopedAggregateFrame(NativeStatisticsProvider &provider, GroupId group,
                                                                SearchBudget &budget, idx_t rows, idx_t current,
                                                                idx_t total, bool known_empty = false,
                                                                bool all_null = false) {
	auto view = provider.GetGroupStatistics(group);
	RelationStatisticsHelper::ApplyCardinality(view.relation, rows);
	view.rows = rows;
	view.relation.max_cardinality = known_empty ? optional_idx(0) : optional_idx();
	auto metadata = make_shared_ptr<BaseStatistics>(all_null ? BaseStatistics::FromConstant(Value(LogicalType::INTEGER))
	                                                         : BaseStatistics::CreateUnknown(LogicalType::INTEGER));
	if (!all_null) {
		metadata->Set(StatsInfo::CANNOT_HAVE_NULL_VALUES);
		NumericStats::SetMin(*metadata, Value::INTEGER(0));
		NumericStats::SetMax(*metadata, Value::INTEGER(int32_t(total - 1)));
	}
	view.columns[0].statistics = metadata;
	view.columns[0].distinct_count = optional_idx(current);
	auto &column = view.relation.columns[0];
	column.total_domain = DistinctCount(total, DistinctCountSource::EXACT);
	column.current_domain = DistinctCount(current, DistinctCountSource::EXACT);
	column.base_stats = metadata;
	column.value_bounds = metadata;
	return provider.CreateSnapshot(group, view, budget);
}
} // namespace

TEST_CASE("CBO VALUES scales the selected input statistics and cardinality bound",
          "[cbo][cbo_statistics][cbo_values_input]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	vector<vector<unique_ptr<Expression>>> rows(2);
	for (auto &row : rows) {
		row.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(7)));
	}
	auto values =
	    make_uniq<LogicalExpressionGet>(TableIndex(2), vector<LogicalType> {LogicalType::INTEGER}, std::move(rows));
	values->AddChild(StatisticsScan(make_shared_ptr<idx_t>(0), true));
	values->ResolveOperatorTypes();
	auto root = memo.InsertLogicalPlan(std::move(values));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(expression)[0];
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	CHECK(provider.GetExpressionStatistics(expression).GetEstimatedRows() == 24);
	for (idx_t input_rows : {idx_t(0), idx_t(5)}) {
		auto view = provider.GetGroupStatistics(child);
		view.rows = input_rows;
		RelationStatisticsHelper::ApplyCardinality(view.relation, input_rows);
		view.relation.max_cardinality = optional_idx(input_rows == 0 ? 0 : 7);
		auto fixed_child = provider.CreateSnapshot(child, view, budget);
		auto fixed = provider.GetPlanStatisticsSnapshot(expression, root, {fixed_child});
		CHECK(fixed->GetCardinalityForPlan() == 2 * input_rows);
		CHECK(fixed->max_cardinality == optional_idx(input_rows == 0 ? 0 : 14));
	}
	con.Rollback();
}

TEST_CASE("CBO scoped Aggregate groups use one outer value and keep selected statistics pairs independent",
          "[cbo][cbo_statistics][cbo_a54_outer_aggregate]") {
	const auto local_group = GENERATE(false, true);
	const auto empty_current = GENERATE(false, true);
	const auto grouping_sets = GENERATE(false, true);
	const auto depth = GENERATE(1, 2);
	const auto null_parameter = GENERATE(false, true);
	CAPTURE(local_group, empty_current, grouping_sets, depth, null_parameter);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto aggregate = make_uniq<LogicalAggregate>(TableIndex(3), TableIndex(4), vector<unique_ptr<Expression>> {});
	aggregate->groups.push_back(make_uniq<BoundColumnRefExpression>(
	    LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0)), depth));
	if (local_group) {
		aggregate->groups.push_back(make_uniq<BoundColumnRefExpression>(
		    LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0))));
	}
	if (grouping_sets) {
		GroupingSet all;
		all.insert(ProjectionIndex(0));
		if (local_group) {
			all.insert(ProjectionIndex(1));
		}
		aggregate->grouping_sets = {all, GroupingSet {}};
	}
	aggregate->children.push_back(StatisticsScan(make_shared_ptr<idx_t>(0), true));
	auto root = memo.InsertLogicalPlan(std::move(aggregate));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto group = memo.GetChildGroups(expression)[0];
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto current =
	    ScopedAggregateFrame(provider, group, budget, empty_current ? 0 : 6, empty_current ? 0 : 2, 4, empty_current);
	auto baseline = ScopedAggregateFrame(provider, group, budget, 12, 4, 4);
	auto outer_current =
	    ScopedAggregateFrame(provider, group, budget, 100, null_parameter ? 0 : 7, 50, false, null_parameter);
	auto outer_baseline = ScopedAggregateFrame(provider, group, budget, 100, 20, 50);
	shared_ptr<const NativeStatisticsSnapshot> selected;
	shared_ptr<const NativeStatisticsSnapshot> reference;
	CHECK_NOTHROW(selected =
	                  provider.GetPlanStatisticsSnapshot(expression, root, {current}, {{outer_current, idx_t(depth)}}));
	CHECK_NOTHROW(
	    reference = provider.GetPlanStatisticsSnapshot(expression, root, {baseline}, {{outer_baseline, idx_t(depth)}}));
	auto cost = StatisticsParent(memo, provider, budget, expression, empty_current ? 0 : 6);
	auto child = make_shared_ptr<CostContext>(*cost.children[0]);
	child->statistics = current;
	child->baseline_statistics = baseline;
	cost.children[0] = child;
	auto cost_key = make_shared_ptr<OptimizationContextKey>(*cost.key);
	cost_key->inputs.outer_statistics = {{outer_current, outer_baseline, idx_t(depth)}};
	cost.key = std::move(cost_key);
	CHECK_NOTHROW(cost.DeriveStatistics(memo, provider, budget));
	if (selected && reference && cost.statistics && cost.baseline_statistics) {
		const idx_t current_groups = empty_current ? 0 : local_group ? 2 : 1;
		const idx_t baseline_groups = local_group ? 4 : 1;
		CHECK(selected->estimated_rows == current_groups + idx_t(grouping_sets));
		CHECK(reference->estimated_rows == baseline_groups + idx_t(grouping_sets));
		CHECK(selected->bindings == memo.GetOriginalOutputBindings(root));
		CHECK(reference->bindings == selected->bindings);
		REQUIRE(selected->GetColumns()[0].statistics);
		REQUIRE(reference->GetColumns()[0].statistics);
		CHECK(selected->GetColumns()[0].statistics->CanHaveNull() == (null_parameter || grouping_sets));
		CHECK(reference->GetColumns()[0].statistics->CanHaveNull() == grouping_sets);
		if (!null_parameter) {
			CHECK(NumericStats::Max(*selected->GetColumns()[0].statistics) == Value::INTEGER(49));
		}
		CHECK(NumericStats::Max(*reference->GetColumns()[0].statistics) == Value::INTEGER(49));
		if (local_group) {
			REQUIRE(selected->GetColumns()[1].statistics);
			REQUIRE(reference->GetColumns()[1].statistics);
			CHECK(selected->GetColumns()[1].statistics->CanHaveNull() == grouping_sets);
			CHECK(NumericStats::Max(*selected->GetColumns()[1].statistics) == Value::INTEGER(3));
			CHECK(NumericStats::Max(*reference->GetColumns()[1].statistics) == Value::INTEGER(3));
		}

		CHECK(*cost.statistics == *selected);
		CHECK(*cost.baseline_statistics == *reference);
		CHECK(cost.OwnsStatistics());
		CHECK_FALSE(reference->max_cardinality.IsValid());
		if (empty_current) {
			CHECK(selected->max_cardinality == optional_idx(grouping_sets ? 1 : 0));
		} else {
			CHECK_FALSE(selected->max_cardinality.IsValid());
		}
		if (!grouping_sets) {
			auto view = selected->CopyStatistics(budget);
			CHECK(view.relation.columns[0].total_domain.distinct_count == 50);
			CHECK(view.relation.columns[0].current_domain.distinct_count == (empty_current || null_parameter ? 0 : 1));
		}
		auto missing_key = make_shared_ptr<OptimizationContextKey>(*cost.key);
		missing_key->inputs.outer_statistics[0].baseline = nullptr;
		CostContext missing(std::move(missing_key));
		missing.state = CostContextState::COSTING;
		missing.derive_plan_statistics = true;
		missing.expression = cost.expression;
		missing.physical_expression = cost.physical_expression;
		missing.children = cost.children;
		CHECK_THROWS_MATCHES(missing.DeriveStatistics(memo, provider, budget), std::exception,
		                     ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("outer")));
		CHECK_FALSE(missing.statistics);
		CHECK_FALSE(missing.baseline_statistics);
	}
	CHECK(current->estimated_rows == (empty_current ? 0 : 6));
	CHECK(baseline->estimated_rows == 12);
	CHECK(outer_current->GetColumns()[0].distinct_count == optional_idx(null_parameter ? 0 : 7));
	CHECK(outer_baseline->GetColumns()[0].distinct_count == optional_idx(20));
	CHECK(memo.GetOperatorSnapshot(expression)
	          .GetOperator()
	          .Cast<LogicalAggregate>()
	          .groups[0]
	          ->Cast<BoundColumnRefExpression>()
	          .Depth() == idx_t(depth));
	CHECK(budget.GetConsumedWork() == 0);
	con.Rollback();
}

TEST_CASE("CBO scoped ungrouped selector preserves one result row and parameter domains on empty input",
          "[cbo][cbo_statistics][cbo_a54_outer_aggregate]") {
	const auto empty_current = GENERATE(false, true);
	const auto depth = GENERATE(1, 2);
	const auto null_parameter = GENERATE(false, true);
	CAPTURE(empty_current, depth, null_parameter);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto bound = BindStatisticsQuery(con, "SELECT first(42)");
	optional_ptr<LogicalOperator> prototype = *bound;
	while (prototype->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		REQUIRE(prototype->children.size() == 1);
		prototype = *prototype->children[0];
	}
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(prototype->expressions[0]->Copy());
	expressions[0]->Cast<BoundAggregateExpression>().GetChildrenMutable()[0] = make_uniq<BoundColumnRefExpression>(
	    LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0)), depth);
	auto aggregate = make_uniq<LogicalAggregate>(TableIndex(3), TableIndex(4), std::move(expressions));
	aggregate->children.push_back(StatisticsScan(make_shared_ptr<idx_t>(0), true));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(aggregate));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto group = memo.GetChildGroups(expression)[0];
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto current =
	    ScopedAggregateFrame(provider, group, budget, empty_current ? 0 : 6, empty_current ? 0 : 2, 4, empty_current);
	auto baseline = ScopedAggregateFrame(provider, group, budget, 12, 4, 4);
	auto outer_current =
	    ScopedAggregateFrame(provider, group, budget, 100, null_parameter ? 0 : 7, 50, false, null_parameter);
	auto outer_baseline = ScopedAggregateFrame(provider, group, budget, 100, 20, 50);
	shared_ptr<const NativeStatisticsSnapshot> selected;
	shared_ptr<const NativeStatisticsSnapshot> reference;
	CHECK_NOTHROW(selected =
	                  provider.GetPlanStatisticsSnapshot(expression, root, {current}, {{outer_current, idx_t(depth)}}));
	CHECK_NOTHROW(
	    reference = provider.GetPlanStatisticsSnapshot(expression, root, {baseline}, {{outer_baseline, idx_t(depth)}}));
	if (selected && reference) {
		CHECK(selected->estimated_rows == 1);
		CHECK(reference->estimated_rows == 1);
		CHECK(selected->max_cardinality == optional_idx(1));
		CHECK(reference->max_cardinality == optional_idx(1));
		auto view = selected->CopyStatistics(budget);
		auto base = reference->CopyStatistics(budget);
		CHECK(view.relation.columns[0].total_domain.distinct_count == 50);
		CHECK(view.relation.columns[0].current_domain.distinct_count == (empty_current || null_parameter ? 0 : 1));
		CHECK(base.relation.columns[0].current_domain.distinct_count == 1);
	}
	CHECK(outer_current->GetColumns()[0].distinct_count == optional_idx(null_parameter ? 0 : 7));
	CHECK(outer_baseline->GetColumns()[0].distinct_count == optional_idx(20));
	CHECK(budget.GetConsumedWork() == 0);
	con.Rollback();
}

TEST_CASE("CBO scoped semi and anti joins bind parameters on the preserved side without filtering the result",
          "[cbo][cbo_statistics][cbo_a54_outer_semi_join]") {
	const auto type = GENERATE(JoinType::SEMI, JoinType::ANTI, JoinType::RIGHT_SEMI, JoinType::RIGHT_ANTI);
	const auto depth = GENERATE(1, 2);
	const auto empty_rhs = GENERATE(false, true);
	CAPTURE(type, depth, empty_rhs);
	const bool right_preserved = type == JoinType::RIGHT_SEMI || type == JoinType::RIGHT_ANTI;
	const bool anti = type == JoinType::ANTI || type == JoinType::RIGHT_ANTI;
	const idx_t preserved = right_preserved ? 1 : 0;
	const idx_t rhs = 1 - preserved;
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto join = make_uniq<LogicalComparisonJoin>(type);
	auto parameter = make_uniq<BoundColumnRefExpression>(
	    LogicalType::INTEGER, ColumnBinding(TableIndex(preserved + 1), ProjectionIndex(0)), depth);
	auto local = make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER,
	                                                 ColumnBinding(TableIndex(rhs + 1), ProjectionIndex(0)));
	if (right_preserved) {
		join->conditions.emplace_back(std::move(local), std::move(parameter), ExpressionType::COMPARE_EQUAL);
	} else {
		join->conditions.emplace_back(std::move(parameter), std::move(local), ExpressionType::COMPARE_EQUAL);
	}
	join->children.push_back(StatisticsScan(make_shared_ptr<idx_t>(0), true));
	auto right = StatisticsScan(make_shared_ptr<idx_t>(0), true);
	right->table_index = TableIndex(2);
	join->children.push_back(std::move(right));
	auto root = memo.InsertLogicalPlan(std::move(join));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto groups = memo.GetChildGroups(expression);
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	vector<shared_ptr<const NativeStatisticsSnapshot>> current(2), baseline(2);
	current[preserved] = ScopedAggregateFrame(provider, groups[preserved], budget, 60, 2, 4);
	baseline[preserved] = ScopedAggregateFrame(provider, groups[preserved], budget, 120, 4, 4);
	auto rhs_frame = [&](idx_t rows, idx_t domain, bool known_empty) {
		auto snapshot = ScopedAggregateFrame(provider, groups[rhs], budget, rows, domain, 50, known_empty);
		auto view = snapshot->CopyStatistics(budget);
		view.relation.columns[0].semi_anti_join_domain_evidence.TightenDomainBound(domain);
		return provider.CreateSnapshot(groups[rhs], view, budget);
	};
	current[rhs] = rhs_frame(empty_rhs ? 0 : 10, empty_rhs ? 0 : 5, empty_rhs);
	baseline[rhs] = rhs_frame(20, 10, false);
	auto outer_current = ScopedAggregateFrame(provider, groups[preserved], budget, 100, 7, 50);
	auto outer_baseline = ScopedAggregateFrame(provider, groups[preserved], budget, 200, 20, 50);
	shared_ptr<const NativeStatisticsSnapshot> selected;
	shared_ptr<const NativeStatisticsSnapshot> reference;
	CHECK_NOTHROW(selected =
	                  provider.GetPlanStatisticsSnapshot(expression, root, current, {{outer_current, idx_t(depth)}}));
	CHECK_NOTHROW(reference =
	                  provider.GetPlanStatisticsSnapshot(expression, root, baseline, {{outer_baseline, idx_t(depth)}}));
	auto cost = StatisticsParent(memo, provider, expression, current, baseline);
	auto cost_key = make_shared_ptr<OptimizationContextKey>(*cost.key);
	cost_key->inputs.outer_statistics = {{outer_current, outer_baseline, idx_t(depth)}};
	cost.key = std::move(cost_key);
	CHECK_NOTHROW(cost.DeriveStatistics(memo, provider, budget));
	if (selected && reference && cost.statistics && cost.baseline_statistics) {
		CHECK(selected->estimated_rows == (empty_rhs ? (anti ? 60 : 0) : (anti ? 54 : 6)));
		CHECK(reference->estimated_rows == (anti ? 96 : 24));
		CHECK(selected->bindings == memo.GetOriginalOutputBindings(root));
		CHECK(selected->bindings == current[preserved]->bindings);
		CHECK(selected->GetColumns().size() == 1);
		CHECK(*cost.statistics == *selected);
		CHECK(*cost.baseline_statistics == *reference);
		CHECK(cost.OwnsStatistics());
		CHECK_FALSE(reference->max_cardinality.IsValid());
		if (empty_rhs && !anti) {
			CHECK(selected->max_cardinality == optional_idx(0));
		} else {
			CHECK_FALSE(selected->max_cardinality.IsValid());
		}
	}
	CHECK(current[preserved]->estimated_rows == 60);
	CHECK(current[rhs]->estimated_rows == (empty_rhs ? 0 : 10));
	CHECK(outer_current->estimated_rows == 100);
	CHECK(outer_current->GetColumns()[0].distinct_count == optional_idx(7));
	CHECK(outer_baseline->GetColumns()[0].distinct_count == optional_idx(20));
	CHECK(budget.GetConsumedWork() == 0);
	con.Rollback();
}

TEST_CASE("CBO scoped outer mark and single joins preserve native bounds and null extension",
          "[cbo][cbo_statistics][cbo_a54_outer_preserved_join][cbo_join_output_metadata]") {
	const auto type = GENERATE(JoinType::LEFT, JoinType::RIGHT, JoinType::OUTER, JoinType::MARK, JoinType::SINGLE);
	const auto depth = GENERATE(1, 2);
	const auto empty = GENERATE(0, 1, 2, 3);
	CAPTURE(type, depth, empty);
	const bool empty_left = empty == 1 || empty == 3;
	const bool empty_right = empty == 2 || empty == 3;
	const bool left_only = type == JoinType::MARK || type == JoinType::SINGLE;
	const bool hard_empty = (empty_left && (left_only || type == JoinType::LEFT)) ||
	                        (empty_right && type == JoinType::RIGHT) || (empty_left && empty_right);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto join = make_uniq<LogicalComparisonJoin>(type);
	join->mark_index = TableIndex(3);
	join->conditions.emplace_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0))),
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0)),
	                                        depth),
	    ExpressionType::COMPARE_EQUAL);
	join->children.push_back(StatisticsScan(make_shared_ptr<idx_t>(0), true));
	auto right = StatisticsScan(make_shared_ptr<idx_t>(0), true);
	right->table_index = TableIndex(2);
	join->children.push_back(std::move(right));
	auto root = memo.InsertLogicalPlan(std::move(join));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto groups = memo.GetChildGroups(expression);
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	vector<shared_ptr<const NativeStatisticsSnapshot>> current {
	    ScopedAggregateFrame(provider, groups[0], budget, empty_left ? 0 : 3, empty_left ? 0 : 2, 4, empty_left),
	    ScopedAggregateFrame(provider, groups[1], budget, empty_right ? 0 : 9, empty_right ? 0 : 3, 8, empty_right)};
	vector<shared_ptr<const NativeStatisticsSnapshot>> baseline {
	    ScopedAggregateFrame(provider, groups[0], budget, 7, 4, 4),
	    ScopedAggregateFrame(provider, groups[1], budget, 2, 2, 8)};
	auto outer_current = ScopedAggregateFrame(provider, groups[0], budget, 100, 7, 50);
	auto outer_baseline = ScopedAggregateFrame(provider, groups[0], budget, 200, 20, 50);
	shared_ptr<const NativeStatisticsSnapshot> selected;
	shared_ptr<const NativeStatisticsSnapshot> reference;
	CHECK_NOTHROW(selected =
	                  provider.GetPlanStatisticsSnapshot(expression, root, current, {{outer_current, idx_t(depth)}}));
	CHECK_NOTHROW(reference =
	                  provider.GetPlanStatisticsSnapshot(expression, root, baseline, {{outer_baseline, idx_t(depth)}}));
	auto cost = StatisticsParent(memo, provider, expression, current, baseline);
	auto cost_key = make_shared_ptr<OptimizationContextKey>(*cost.key);
	cost_key->inputs.outer_statistics = {{outer_current, outer_baseline, idx_t(depth)}};
	cost.key = std::move(cost_key);
	CHECK_NOTHROW(cost.DeriveStatistics(memo, provider, budget));
	if (selected && reference && cost.statistics && cost.baseline_statistics) {
		const idx_t estimate = hard_empty ? 0 : left_only ? 3 : (empty_right ? 3 : 9);
		CHECK(selected->estimated_rows == estimate);
		CHECK(reference->estimated_rows == 7);
		CHECK(selected->GetCardinalityForPlan() == (hard_empty ? 0 : estimate));
		CHECK(selected->bindings == memo.GetOriginalOutputBindings(root));
		CHECK(selected->GetColumns().size() == 2);
		CHECK(*cost.statistics == *selected);
		CHECK(*cost.baseline_statistics == *reference);
		CHECK(cost.OwnsStatistics());
		CHECK_FALSE(reference->max_cardinality.IsValid());
		if (hard_empty) {
			CHECK(selected->max_cardinality == optional_idx(0));
			CHECK(selected->GetCardinalityForCost().IsZero());
		} else {
			CHECK_FALSE(selected->max_cardinality.IsValid());
		}
		auto view = selected->CopyStatistics(budget);
		CHECK(bool(view.relation.columns[0].base_stats) == (type != JoinType::RIGHT && type != JoinType::OUTER));
		CHECK(bool(view.relation.columns[1].base_stats) == (type == JoinType::RIGHT));
		for (auto snapshot : {selected, reference}) {
			auto native = snapshot->CopyStatistics(budget);
			for (idx_t i = 0; i < native.columns.size(); i++) {
				auto metadata = native.relation.columns[i].base_stats;
				if (metadata) {
					REQUIRE(snapshot->GetColumns()[i].statistics);
					CHECK(snapshot->GetColumns()[i].statistics->CanHaveNull() == metadata->CanHaveNull());
					CHECK(snapshot->GetColumns()[i].statistics->GetType() == metadata->GetType());
				} else {
					CHECK(
					    (!snapshot->GetColumns()[i].statistics || snapshot->GetColumns()[i].statistics->CanHaveNull()));
				}
			}
		}
		if (type == JoinType::MARK) {
			CHECK(selected->GetColumns()[1].type == LogicalType::BOOLEAN);
		} else {
			CHECK(selected->GetColumns()[1].type == LogicalType::INTEGER);
		}
	}
	CHECK_THROWS_MATCHES(
	    provider.GetPlanStatisticsSnapshot(expression, root, current, {{outer_current, idx_t(depth + 1)}}),
	    std::exception, ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("outer")));
	CHECK(current[0]->estimated_rows == (empty_left ? 0 : 3));
	CHECK(current[1]->estimated_rows == (empty_right ? 0 : 9));
	CHECK(outer_current->estimated_rows == 100);
	CHECK(outer_current->GetColumns()[0].distinct_count == optional_idx(7));
	CHECK(outer_baseline->GetColumns()[0].distinct_count == optional_idx(20));
	CHECK(budget.GetConsumedWork() == 0);
	con.Rollback();
}

TEST_CASE("Recursive CTE estimates separate iteration types and discard seed constraints",
          "[cbo][cbo_statistics][cbo_recursive_cte]") {
	const bool all = GENERATE(false, true);
	CAPTURE(all);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("WITH RECURSIVE t(k,s) USING KEY (k,sum(s)) AS (SELECT 0,1::BIGINT UNION " +
	                  string(all ? "ALL " : "") +
	                  "SELECT n.k,1::BIGINT FROM t n JOIN recurring.t r USING(k) WHERE r.s<4) SELECT k,s FROM t");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto owner = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root))[0];
	auto expression = memo.GetRepresentativeExpressionId(owner);
	auto &cte = memo.GetOperatorSnapshot(expression).GetOperator().Cast<LogicalRecursiveCTE>();
	auto &inputs = memo.GetChildGroups(expression);
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto seed = provider.GetGroupStatistics(inputs[0]);
	REQUIRE(seed.columns[0].statistics);
	seed.relation.unique_keys = {{0}};
	seed.relation.max_cardinality = 7;
	RelationStatisticsHelper::ApplyCardinality(seed.relation, 7);
	seed.rows = 7;
	auto selected = provider.CreateSnapshot(inputs[0], seed, budget);
	auto check = [&](const NativeStatisticsView &view) {
		CHECK_FALSE(view.relation.max_cardinality.IsValid());
		CHECK(view.relation.unique_keys.empty());
		REQUIRE(view.columns.size() == 2);
		for (idx_t i = 0; i < view.columns.size(); i++) {
			CHECK_FALSE(view.columns[i].statistics);
			CHECK_FALSE(view.columns[i].distinct_count.IsValid());
			CHECK_FALSE(view.relation.columns[i].base_stats);
			CHECK_FALSE(view.relation.columns[i].value_bounds);
			CHECK(view.relation.columns[i].current_domain.source == DistinctCountSource::CARDINALITY);
		}
	};
	idx_t scans = 0;
	for (auto source : memo.GetStatisticsSources()) {
		auto &op = memo.GetOperatorSnapshot(source).GetOperator();
		if (op.type != LogicalOperatorType::LOGICAL_CTE_REF || op.Cast<LogicalCTERef>().cte_index != cte.table_index) {
			continue;
		}
		scans++;
		auto &ref = op.Cast<LogicalCTERef>();
		CHECK(provider.GetCTEProducerGroup(source) == inputs[0]);
		auto baseline = provider.GetExpressionStatistics(source);
		check(baseline);
		CHECK(baseline.GetEstimatedRows() == 1);
		auto current = provider.GetPlanStatistics(source, {}, {}, {{cte.table_index, selected}});
		check(current);
		CHECK(current.GetEstimatedRows() == 7);
		CHECK(current.columns[1].type == (ref.is_recurring || !all ? LogicalType::HUGEINT : LogicalType::BIGINT));
		CHECK(current.width_bytes == baseline.width_bytes);
		CHECK(current.relation.columns[0].binding.table_index == ref.table_index);
		CHECK_THROWS(provider.GetPlanStatistics(source, {}));
		CHECK(provider.GetExpressionStatistics(source).GetEstimatedRows() == 1);
	}
	CHECK(scans == 2);
	auto step = provider.GetGroupStatisticsSnapshot(inputs[1]);
	auto result = provider.GetPlanStatistics(expression, {selected, step});
	check(result);
	CHECK(result.GetEstimatedRows() == (7 + step->cardinality * 1000).GetIndex());
	CHECK(result.columns[1].type == LogicalType::HUGEINT);
	CHECK(result.relation.columns[1].binding.table_index == cte.table_index);
	auto representative = provider.GetGroupStatistics(owner);
	check(representative);
	CHECK(representative.GetEstimatedRows() == (1 + step->cardinality * 1000).GetIndex());
	REQUIRE(provider.GetGroupStatisticsSnapshot(root));
	CHECK(budget.GetConsumedWork() == 0);
	con.Rollback();
}

TEST_CASE("Delim distinct statistics follow key order and rebind independently", "[cbo][cbo_statistics][cbo_delim]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE parent(k INTEGER, v INTEGER);"
	                          "INSERT INTO parent VALUES (1,NULL),(1,NULL),(1,2),(2,3),(2,4)"));
	con.BeginTransaction();
	auto plan = BindStatisticsQuery(con, "SELECT k,v FROM parent");
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto source = provider.GetGroupStatisticsSnapshot(root)->CopyStatistics(budget);
	auto &producer = source.relation;
	producer.max_cardinality = 5;
	REQUIRE(producer.columns.size() == 2);
	LogicalComparisonJoin join(JoinType::SINGLE, LogicalOperatorType::LOGICAL_DELIM_JOIN);
	RelationStatsExtractor extractor(*con.context);
	REQUIRE_FALSE(RelationStatisticsHelper::ExtractDelimKeyStats(join, producer, extractor));
	for (auto slot : {1, 0}) {
		join.duplicate_eliminated_columns.push_back(
		    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, producer.columns[slot].binding));
	}
	auto keys = RelationStatisticsHelper::ExtractDelimKeyStats(join, producer, extractor);
	REQUIRE(keys);
	REQUIRE(keys->columns.size() == 2);
	CHECK(keys->max_cardinality == optional_idx(5));
	CHECK(keys->GetCardinalityForPlan() <= 5);
	for (idx_t slot = 0; slot < 2; slot++) {
		CHECK(keys->columns[slot].total_domain.distinct_count ==
		      producer.columns[1 - slot].total_domain.distinct_count);
	}
	for (auto id : {10001, 10002}) {
		LogicalDelimGet scan(TableIndex(id), {LogicalType::INTEGER, LogicalType::INTEGER});
		auto consumer = RelationStatisticsHelper::RebindOutputStats(*keys, scan);
		REQUIRE(consumer);
		CHECK(consumer->MatchesBindings(scan.GetColumnBindings()));
		CHECK_FALSE(keys->MatchesBindings(scan.GetColumnBindings()));
	}
	LogicalDelimGet wrong(TableIndex(10003), {LogicalType::INTEGER});
	CHECK_FALSE(RelationStatisticsHelper::RebindOutputStats(*keys, wrong));
	producer.max_cardinality = 0;
	producer.CapCurrentDomainsToCardinality();
	auto empty = RelationStatisticsHelper::ExtractDelimKeyStats(join, producer, extractor);
	REQUIRE(empty);
	CHECK(empty->IsEmpty());
	con.Rollback();
}

TEST_CASE("Nested Delim statistics respect flipped producer boundaries", "[cbo][cbo_statistics][cbo_delim]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	con.BeginTransaction();
	auto scan = [](idx_t id) {
		return make_uniq<LogicalDelimGet>(TableIndex(id), vector<LogicalType> {LogicalType::INTEGER});
	};
	auto join = [](unique_ptr<LogicalOperator> producer, unique_ptr<LogicalOperator> consumer, bool flipped) {
		auto result = make_uniq<LogicalComparisonJoin>(JoinType::INNER, LogicalOperatorType::LOGICAL_DELIM_JOIN);
		result->delim_flipped = flipped;
		result->duplicate_eliminated_columns.push_back(
		    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, producer->GetColumnBindings()[0]));
		result->children.push_back(std::move(producer));
		result->children.push_back(std::move(consumer));
		if (flipped) {
			std::swap(result->children[0], result->children[1]);
		}
		result->conditions.emplace_back(
		    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, result->children[0]->GetColumnBindings()[0]),
		    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, result->children[1]->GetColumnBindings()[0]),
		    ExpressionType::COMPARE_NOT_DISTINCT_FROM);
		return result;
	};
	auto inner = join(scan(101), scan(102), true);
	auto outer = join(StatisticsScan(make_shared_ptr<idx_t>(0), true), std::move(inner), false);
	outer->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(outer));
	auto &inputs = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root));
	auto &nested = memo.GetChildGroups(memo.GetRepresentativeExpressionId(inputs[1]));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto source = provider.GetGroupStatisticsSnapshot(inputs[0]);
	auto first = provider.GetPlanStatisticsSnapshot(memo.GetRepresentativeExpressionId(nested[1]), nested[1], {}, {},
	                                                {{TableIndex(101), source}});
	auto second_id = memo.GetRepresentativeExpressionId(nested[0]);
	auto second = provider.GetPlanStatisticsSnapshot(second_id, nested[0], {}, {},
	                                                 {{TableIndex(101), source}, {TableIndex(102), first}});
	CHECK(second->bindings == memo.GetOriginalOutputBindings(nested[0]));
	CHECK(second->estimated_rows <= first->estimated_rows);
	CHECK_THROWS(provider.GetPlanStatisticsSnapshot(second_id, nested[0], {}, {}, {{TableIndex(102), source}}));
	REQUIRE(provider.GetGroupStatisticsSnapshot(root));
	con.Rollback();
}

TEST_CASE("CBO retains raw Delim keys and distinct consumer identities", "[cbo][cbo_statistics][cbo_delim]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET delim_join_as_cte=false;"
	                          "CREATE TABLE parent(k INTEGER); INSERT INTO parent VALUES (1),(1),(NULL);"
	                          "CREATE TABLE detail(k INTEGER, v INTEGER); INSERT INTO detail VALUES (1,4),(NULL,6)"));
	con.BeginTransaction();
	auto plan = BindStatisticsQuery(
	    con, "SELECT p.k,(SELECT max(d.v) FROM detail d WHERE d.k IS NOT DISTINCT FROM p.k) FROM parent p");
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	vector<GroupId> pending {root};
	idx_t owners = 0;
	idx_t scans = 0;
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	GroupId producer;
	REQUIRE(provider.GetGroupStatisticsSnapshot(root));
	while (!pending.empty()) {
		auto group = pending.back();
		pending.pop_back();
		auto expr = memo.GetRepresentativeExpressionId(group);
		auto &snapshot = memo.GetOperatorSnapshot(expr);
		auto &children = memo.GetChildGroups(expr);
		pending.insert(pending.end(), children.begin(), children.end());
		auto node = snapshot.CopyOperatorWithoutChildren();
		if (node->type == LogicalOperatorType::LOGICAL_DELIM_JOIN) {
			owners++;
			REQUIRE(children.size() == 2);
			auto &join = node->Cast<LogicalComparisonJoin>();
			auto &source = snapshot.GetOperator().Cast<LogicalComparisonJoin>();
			CHECK(join.delim_flipped == source.delim_flipped);
			producer = children[join.delim_flipped ? 1 : 0];
			REQUIRE(join.duplicate_eliminated_columns.size() == 1);
			CHECK(join.duplicate_eliminated_columns[0]->Equals(*source.duplicate_eliminated_columns[0]));
			CHECK(join.duplicate_eliminated_columns[0].get() != source.duplicate_eliminated_columns[0].get());
			CHECK_FALSE(MemoPattern::CreateJoinRegionPattern().CanMatchRoot(memo, expr));
		} else if (node->type == LogicalOperatorType::LOGICAL_DELIM_GET) {
			scans++;
			auto &get = node->Cast<LogicalDelimGet>();
			REQUIRE(children.empty());
			CHECK(get.GetColumnBindings() == snapshot.GetOutputBindings());
			CHECK(get.chunk_types == get.types);
			REQUIRE(producer.IsValid());
			auto representative = provider.GetGroupStatisticsSnapshot(group);
			REQUIRE(representative->bindings == get.GetColumnBindings());
			auto original = provider.GetGroupStatisticsSnapshot(producer);
			auto selected = original->CopyStatistics(budget);
			selected.rows = 0;
			selected.relation.max_cardinality = 0;
			selected.relation.CapCurrentDomainsToCardinality();
			auto empty = provider.CreateSnapshot(producer, selected, budget);
			auto fixed = provider.GetPlanStatisticsSnapshot(expr, group, {}, {}, {{get.table_index, empty}});
			CHECK(fixed->max_cardinality == optional_idx(0));
			CHECK(fixed->estimated_rows == 0);
			CHECK(fixed->bindings == representative->bindings);
			CHECK(representative->estimated_rows > 0);
			CHECK(provider.GetGroupStatisticsSnapshot(group) == representative);
			CHECK_THROWS(provider.GetPlanStatisticsSnapshot(expr, group, {}));
			CHECK_THROWS(provider.GetPlanStatisticsSnapshot(expr, group, {}, {}, {{get.table_index, representative}}));
		}
	}
	CHECK(owners == 1);
	CHECK(scans >= 1);
	auto scan = [&](idx_t id) {
		auto node = make_uniq<LogicalDelimGet>(TableIndex(id), vector<LogicalType> {LogicalType::INTEGER});
		node->ResolveOperatorTypes();
		return memo.InsertLogicalPlan(std::move(node));
	};
	auto first = scan(10001);
	auto second = scan(10002);
	CHECK(first != second);
	CHECK_THROWS(provider.GetGroupStatisticsSnapshot(first));
	con.Rollback();
}

TEST_CASE("CBO ASOF snapshots retain the inequality and bound one match per probe",
          "[cbo][cbo_statistics][cbo_asof_stats]") {
	const auto type = GENERATE(JoinType::INNER, JoinType::LEFT, JoinType::RIGHT, JoinType::OUTER);
	CAPTURE(type);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE probes(k INTEGER, t INTEGER NOT NULL);"
	                          "INSERT INTO probes VALUES (1,2),(1,3),(NULL,4);"
	                          "CREATE TABLE prices(k INTEGER, t INTEGER NOT NULL);"
	                          "INSERT INTO prices VALUES (1,1),(NULL,2),(1,5),(2,6)"));
	con.BeginTransaction();
	auto plan = BindStatisticsQuery(con, "SELECT * FROM probes a ASOF JOIN prices b "
	                                     "ON a.k IS NOT DISTINCT FROM b.k AND a.t>=b.t");
	REQUIRE(plan->children.size() == 1);
	auto input = std::move(plan->children[0]);
	REQUIRE(input->type == LogicalOperatorType::LOGICAL_ASOF_JOIN);
	input->Cast<LogicalComparisonJoin>().join_type = type;
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto &snapshot = memo.GetOperatorSnapshot(expression);
	auto copy = snapshot.CopyOperatorWithoutChildren();
	REQUIRE(copy->type == LogicalOperatorType::LOGICAL_ASOF_JOIN);
	auto &join = copy->Cast<LogicalComparisonJoin>();
	CHECK(join.join_type == type);
	REQUIRE(join.conditions.size() == 2);
	CHECK(join.conditions[0].GetComparisonType() == ExpressionType::COMPARE_NOT_DISTINCT_FROM);
	CHECK(join.conditions[1].GetComparisonType() == ExpressionType::COMPARE_GREATERTHANOREQUALTO);
	CHECK_FALSE(MemoPattern::CreateJoinRegionPattern().CanMatchRoot(memo, expression));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto &groups = memo.GetChildGroups(expression);
	auto left = provider.GetGroupStatisticsSnapshot(groups[0])->CopyStatistics(budget);
	auto right = provider.GetGroupStatisticsSnapshot(groups[1])->CopyStatistics(budget);
	const bool emit_right = type == JoinType::RIGHT || type == JoinType::OUTER;
	left.relation.max_cardinality = 3;
	auto lhs = provider.CreateSnapshot(groups[0], left, budget);
	for (auto rows : {idx_t(4), idx_t(0)}) {
		CAPTURE(rows);
		RelationStatisticsHelper::ApplyCardinality(right.relation, rows);
		right.rows = rows;
		right.relation.max_cardinality = rows;
		auto rhs = provider.CreateSnapshot(groups[1], right, budget);
		auto result = provider.GetPlanStatisticsSnapshot(expression, root, {lhs, rhs});
		const bool empty = !rows && (type == JoinType::INNER || type == JoinType::RIGHT);
		CHECK(result->estimated_rows == (empty ? 0 : emit_right && rows ? 4 : 3));
		CHECK(result->max_cardinality == optional_idx(empty ? 0 : emit_right ? 3 + rows : 3));
		if (rows) {
			auto &columns = result->GetColumns();
			REQUIRE(columns.size() == 4);
			CHECK((!columns[1].statistics || columns[1].statistics->CanHaveNull()) == emit_right);
			REQUIRE(columns[3].statistics);
			CHECK(columns[3].statistics->CanHaveNull() == (type == JoinType::LEFT || type == JoinType::OUTER));
			CHECK_FALSE(rhs->GetColumns()[1].statistics->CanHaveNull());
		}
	}
	CHECK(budget.GetConsumedWork() == 0);
	con.Rollback();
}

TEST_CASE("CBO positional joins preserve ranges and pad either input without duplicating lists",
          "[cbo][cbo_statistics][cbo_positional_stats]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE pl(i INTEGER NOT NULL, a INTEGER[]);"
	                          "INSERT INTO pl VALUES (1,[1,2]),(3,[3]);"
	                          "CREATE TABLE pr(j INTEGER NOT NULL); INSERT INTO pr VALUES (4),(8),(9)"));
	con.BeginTransaction();
	auto plan = BindStatisticsQuery(con, "SELECT * FROM pl POSITIONAL JOIN pr");
	REQUIRE(plan->children.size() == 1);
	auto input = std::move(plan->children[0]);
	REQUIRE(input->type == LogicalOperatorType::LOGICAL_POSITIONAL_JOIN);
	auto bindings = input->GetColumnBindings();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto &snapshot = memo.GetOperatorSnapshot(expression);
	CHECK(snapshot.GetOutputBindings() == bindings);
	auto detached = snapshot.CopyOperatorWithoutChildren();
	REQUIRE(detached->children.empty());
	CHECK(detached->type == LogicalOperatorType::LOGICAL_POSITIONAL_JOIN);
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto &groups = memo.GetChildGroups(expression);
	auto left = provider.GetGroupStatisticsSnapshot(groups[0]);
	auto right = provider.GetGroupStatisticsSnapshot(groups[1]);
	auto output = provider.GetGroupStatisticsSnapshot(root);
	REQUIRE(output->estimated_rows == 3);
	REQUIRE(output->GetColumns().size() == 3);
	for (idx_t i : {idx_t(0), idx_t(2)}) {
		auto &source = (i ? right : left)->GetColumns()[0].statistics;
		auto &padded = output->GetColumns()[i].statistics;
		REQUIRE(source);
		REQUIRE(padded);
		CHECK_FALSE(source->CanHaveNull());
		CHECK(padded->CanHaveNull());
		CHECK(NumericStats::Min(*source) == NumericStats::Min(*padded));
		CHECK(NumericStats::Max(*source) == NumericStats::Max(*padded));
	}
	auto view = output->CopyStatistics(budget);
	auto list = view.relation.columns[1].list_stats;
	REQUIRE(list);
	CHECK(ListStats::TotalListLength(*list) == optional_idx(3));
	for (bool bounded : {false, true}) {
		auto lhs = left->CopyStatistics(budget);
		auto rhs = right->CopyStatistics(budget);
		lhs.relation.max_cardinality = 5;
		rhs.relation.max_cardinality = bounded ? optional_idx(4) : optional_idx();
		RelationStatisticsHelper::ApplyCardinality(rhs.relation, 0);
		rhs.rows = 0;
		auto selected = provider.GetPlanStatisticsSnapshot(
		    expression, root,
		    {provider.CreateSnapshot(groups[0], lhs, budget), provider.CreateSnapshot(groups[1], rhs, budget)});
		CHECK(selected->estimated_rows == 2);
		CHECK(selected->max_cardinality == (bounded ? optional_idx(5) : optional_idx()));
	}
	CHECK(budget.GetConsumedWork() == 0);
	con.Rollback();
}

TEST_CASE("CBO comparison join sidecars consume native output null extension and range facts",
          "[cbo][cbo_statistics][cbo_join_output_metadata]") {
	const auto type =
	    GENERATE(JoinType::INNER, JoinType::LEFT, JoinType::RIGHT, JoinType::OUTER, JoinType::SEMI, JoinType::ANTI,
	             JoinType::RIGHT_SEMI, JoinType::RIGHT_ANTI, JoinType::MARK, JoinType::SINGLE);
	CAPTURE(type);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE metadata_left(k INTEGER NOT NULL,v INTEGER); "
	                          "INSERT INTO metadata_left VALUES(1,10),(2,NULL),(3,30); "
	                          "CREATE TABLE metadata_right(k INTEGER NOT NULL,w INTEGER); "
	                          "INSERT INTO metadata_right VALUES(1,NULL),(4,40)"));
	con.BeginTransaction();
	auto plan = BindStatisticsQuery(con, "SELECT l.k,l.v,r.k,r.w FROM metadata_left l "
	                                     "JOIN metadata_right r ON l.k=r.k");
	while (plan->type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		REQUIRE(plan->children.size() == 1);
		auto child = std::move(plan->children[0]);
		plan = std::move(child);
	}
	auto &join = plan->Cast<LogicalComparisonJoin>();
	join.join_type = type;
	join.mark_index = TableIndex(1000);
	plan->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto expression = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider provider(*con.context, memo, budget);
	auto view = provider.GetExpressionStatistics(expression);
	auto version = memo.GetVersion();
	idx_t inherited = 0;
	for (idx_t i = 0; i < view.columns.size(); i++) {
		auto native = view.relation.columns[i].base_stats;
		auto metadata = view.columns[i].statistics;
		if (!native) {
			if (type != JoinType::MARK) {
				CHECK((!metadata || metadata->CanHaveNull()));
			}
			continue;
		}
		inherited++;
		REQUIRE(metadata);
		CHECK(metadata->GetType() == native->GetType());
		CHECK(metadata->CanHaveNull() == native->CanHaveNull());
		CHECK(NumericStats::HasMinMax(*metadata) == NumericStats::HasMinMax(*native));
		if (NumericStats::HasMinMax(*native)) {
			CHECK(NumericStats::Min(*metadata) == NumericStats::Min(*native));
			CHECK(NumericStats::Max(*metadata) == NumericStats::Max(*native));
		}
	}
	CHECK(inherited == (type == JoinType::OUTER ? 0 : (type == JoinType::INNER ? 4 : 2)));
	auto cached = provider.GetGroupStatisticsSnapshot(root);
	for (idx_t i = 0; i < view.columns.size(); i++) {
		CHECK(bool(cached->GetColumns()[i].statistics) == bool(view.columns[i].statistics));
	}
	CHECK(memo.GetVersion() == version);
	CHECK(budget.GetConsumedWork() == 0);
	con.Rollback();
}
