#include "duckdb/optimizer/cbo/engine/physical_search_session.hpp"
#include "duckdb/execution/operator/projection/physical_tableinout_function.hpp"
#include "cbo_test_operator.hpp"
#include "cbo_plan_fixture.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "cbo_cost_graph.hpp"
#include "duckdb/main/extension_helper.hpp"
#include "duckdb/common/vector/dictionary_vector.hpp"
#include "duckdb/storage/statistics/string_stats.hpp"
#include "duckdb/optimizer/cbo/operators/native_operator_view.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/execution/expression_executor_state.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/function/table/table_scan.hpp"
#include "duckdb/function/scalar/string_functions.hpp"
#include "duckdb/function/scalar/string_cost.hpp"
#include "utf8proc_wrapper.hpp"
#include "duckdb/function/window/value_functions.hpp"
#include "duckdb/function/window/window_executor.hpp"
#include "duckdb/function/window/window_shared_expressions.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_expression_get.hpp"
#include "cbo_table_in_out_helpers.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_fragment.hpp"
#include "duckdb/optimizer/cbo/search/memo_search.hpp"
#include "duckdb/optimizer/cbo/base/native_filter_properties.hpp"
#include "duckdb/optimizer/filter_combiner.hpp"
#include "duckdb/optimizer/cse_optimizer.hpp"
#include "duckdb/optimizer/column_lifetime_analyzer.hpp"
#include "duckdb/optimizer/filter_implication.hpp"
#include "duckdb/optimizer/filter_pullup.hpp"
#include "duckdb/optimizer/filter_pushdown.hpp"
#include "duckdb/optimizer/in_clause_rewriter.hpp"
#include "duckdb/planner/filter/table_filter_functions.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "test_exception_matcher.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_parameter_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/optimizer/row_number_rewriter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_window.hpp"
#include "duckdb/planner/binder.hpp"
#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rules.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/aggregate_function_rewriter.hpp"
#include "duckdb/optimizer/common_aggregate_optimizer.hpp"
#include "duckdb/optimizer/statistics_propagator.hpp"
#include "duckdb/planner/expression_nullability.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/execution/operator/aggregate/physical_ungrouped_aggregate.hpp"
#include "duckdb/execution/operator/aggregate/physical_hash_aggregate.hpp"
#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/execution/operator/aggregate/physical_perfecthash_aggregate.hpp"
#include "duckdb/optimizer/remove_redundant_order.hpp"
#include "duckdb/optimizer/remove_unused_columns.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/function/aggregate/distributive_functions.hpp"
#include "duckdb/function/aggregate_state.hpp"
#include "duckdb/parser/parsed_data/create_aggregate_function_info.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/parsed_data/create_window_function_info.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include <atomic>
#include "duckdb/optimizer/cbo/engine/native_plan_selection.hpp"
#include "duckdb/optimizer/cbo/optimizer/cost_based_optimizer.hpp"
#include "duckdb/optimizer/cbo/operators/native_implementation.hpp"
#include "duckdb/execution/window_plan.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/executor.hpp"
#include "duckdb/execution/operator/helper/physical_result_collector.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <fstream>
#include <iomanip>
#include "duckdb/common/file_system.hpp"
#include "duckdb/optimizer/multi_stage_aggregate_rewriter.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/logical_plan_statement.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"

using namespace duckdb;

namespace {
struct NativeAggregateInput {
	shared_ptr<Binder> binder;
	unique_ptr<LogicalOperator> plan;
};

NativeAggregateInput BindNativeAggregate(Connection &con, const string &expression,
                                         const string &condition = "f.k=d.k") {
	Parser parser(*con.context);
	parser.ParseQuery("SELECT d.k," + expression + " FROM native_fact f JOIN native_dim d ON " + condition +
	                  " GROUP BY d.k");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan);
	while (plan->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		REQUIRE(plan->children.size() == 1);
		auto child = std::move(plan->children[0]);
		plan = std::move(child);
	}
	plan->ResolveOperatorTypes();
	return {planner.binder, std::move(plan)};
}

void NativeAggregateTables(Connection &con) {
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE native_fact(k INTEGER, v INTEGER, s VARCHAR)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO native_fact VALUES (1,10,'10'),(1,20,'20'),(2,NULL,NULL),(99,100,'bad')"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE native_dim(k INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO native_dim VALUES (1),(1),(2),(NULL)"));
}
} // namespace

TEST_CASE("CBO skips binding scalar-free roots and retains nested sharing", "[cbo][cbo_native_rules][cbo_cse_root]") {
	const auto profile = GENERATE(0, 1, 2, 3, 4, 5, 6);
	const vector<string> queries {"SELECT i, i, 42 FROM range(8) t(i)",
	                              "SELECT sign(i), i FROM range(8) t(i)",
	                              "SELECT sum(i), max(i) FROM range(8) t(i)",
	                              "SELECT sign(i), sign(i) FROM range(8) t(i)",
	                              "SELECT greatest(sign(i), sign(i)) FROM range(8) t(i)",
	                              "SELECT sum(sign(i)), max(sign(i)) FROM range(8) t(i)",
	                              "SELECT sum(sign(i)) FILTER (WHERE sign(i) > 0) FROM range(8) t(i)"};
	CAPTURE(profile);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(queries[profile]);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto expression = memo.GetRepresentativeExpressionId(root);
	const bool aggregate = profile == 2 || profile >= 5;
	if (aggregate) {
		expression = memo.GetRepresentativeExpressionId(memo.GetChildGroups(expression).at(0));
	}
	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeCommonSubExpressionRules(registry);
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.ApplyRule(expression, RuleId(aggregate ? 1 : 0)) == NativeRuleResult::COMPLETED);
	CHECK(search.GetRuleTriggers().size() == (profile >= 3 ? 1 : 0));
	CHECK(search.GetCandidateRecords().size() == (profile >= 3 ? 1 : 0));
	if (profile < 3) {
		CHECK(budget.GetConsumedWork() == 0);
	}
	con.Rollback();
}

TEST_CASE("CBO common expression generation resumes after occurrence selection",
          "[cbo][cbo_native_rules][cbo_cse_resume]") {
	const bool aggregate = GENERATE(false, true);
	const idx_t width = GENERATE(1, 129, 257);
	const bool wide = width > 1;
	const bool wide_output = wide && !aggregate && GENERATE(false, true);
	CAPTURE(aggregate, width, wide_output);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	string input = "range(8) t(i)";
	string projection = "SELECT sign(i), sign(i) FROM ";
	if (wide_output) {
		projection = "SELECT sign(i), i, ";
		for (idx_t i = 2; i < width - 1; i++) {
			projection += to_string(i) + ", ";
		}
		projection += "sign(i) FROM ";
	} else if (wide) {
		string columns;
		for (idx_t i = 0; i < width - 1; i++) {
			columns += to_string(i) + " AS c" + to_string(i) + ", ";
		}
		input = "(SELECT " + columns + "i FROM range(8) t(i)) w";
	}
	parser.ParseQuery((aggregate ? "SELECT sum(sign(i)), max(sign(i)) FROM " : projection) + input);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan);
	if (aggregate) {
		auto child = std::move(plan->children[0]);
		plan = std::move(child);
	}
	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeCommonSubExpressionRules(registry);
	idx_t generation = 0;
	for (const bool sliced : {false, true}) {
		Memo memo;
		auto root = memo.InsertLogicalPlan(plan->Copy(*con.context));
		const auto source = memo.GetRepresentativeExpressionId(root);
		REQUIRE(memo.GetOperatorSnapshot(source).GetChildOutputBindings().at(0).size() == (wide_output ? 1 : width));
		SearchBudget budget(*con.context, 10000);
		NativeRuleSearch search(optimizer, memo, budget, registry);
		if (!sliced) {
			REQUIRE(search.ApplyRule(source, RuleId(aggregate ? 1 : 0)) == NativeRuleResult::COMPLETED);
			generation = budget.GetConsumedWork(SearchWork::GENERATE);
		} else {
			REQUIRE(generation > 3);
			const auto slice = wide ? idx_t(GENERATE(63, 64, 65)) : generation - 3;
			CAPTURE(generation, slice);
			auto result = SchedulerResult::BUDGET_EXHAUSTED;
			bool interrupted = false;
			for (idx_t i = 0; i < (wide_output ? 96 : 32) && result != SchedulerResult::COMPLETED; i++) {
				const auto before = budget.GetConsumedWork();
				SearchBudget::WorkScope scope(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
				result = search.Explore(root);
				REQUIRE(budget.GetConsumedWork() - before <= slice);
				if (result == SchedulerResult::BUDGET_EXHAUSTED && search.GetCandidateRecords().empty() &&
				    budget.GetConsumedWork(SearchWork::GENERATE) > 0) {
					interrupted = true;
					CHECK(memo.GetLogicalGroupExpressions(root).size() == 1);
				}
			}
			CHECK(interrupted);
			REQUIRE(result == SchedulerResult::COMPLETED);
			CHECK(search.GetMemoSearch().GetState(root) == MemoState::EXPLORED);
		}
		REQUIRE(search.GetCandidateRecords().size() == 1);
		CHECK(search.GetCandidateRecords()[0].source == source);
		const auto selected = search.GetCandidateRecords()[0].insertion.expression;
		auto shared = memo.ExtractLogicalPlan(selected, *planner.binder, budget);
		REQUIRE(shared->children.size() == 1);
		CHECK(shared->children[0]->type == LogicalOperatorType::LOGICAL_PROJECTION);
		CHECK(shared->children[0]->expressions.size() == (wide_output ? 2 : 1));
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(shared)));
		REQUIRE_NO_FAIL(*result);
		auto &rows = result->Collection();
		REQUIRE(rows.Count() == (aggregate ? 1 : 8));
		if (aggregate) {
			CHECK(rows.GetValue(0, 0) == Value::HUGEINT(7));
			CHECK(rows.GetValue(1, 0) == Value::TINYINT(1));
		} else {
			for (idx_t row = 0; row < rows.Count(); row++) {
				CHECK(rows.GetValue(0, row) == Value::TINYINT(row == 0 ? 0 : 1));
				CHECK(rows.GetValue(wide_output ? width - 1 : 1, row) == rows.GetValue(0, row));
				if (wide_output) {
					CHECK(rows.GetValue(1, row) == Value::BIGINT(int64_t(row)));
					for (idx_t column = 2; column < width - 1; column++) {
						CHECK(rows.GetValue(column, row) == Value::INTEGER(int32_t(column)));
					}
				}
			}
		}
	}
	con.Rollback();
}

struct CSEGenerationTrace {
	idx_t work = 0;
	vector<string> plans;
};

static unique_ptr<LogicalOperator> GenerateDenseCSE(Planner &planner, ClientContext &context, Optimizer &optimizer,
                                                    NativeRuleRegistry &registry, bool sliced, idx_t slice,
                                                    idx_t max_stages, idx_t max_work,
                                                    optional_ptr<CSEGenerationTrace> trace = nullptr) {
	Memo memo;
	auto root = memo.InsertLogicalPlan(planner.plan->Copy(context));
	auto source = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(context, max_work);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	if (sliced) {
		auto status = SchedulerResult::BUDGET_EXHAUSTED;
		for (idx_t i = 0; i < max_stages && status != SchedulerResult::COMPLETED; i++) {
			const auto before = budget.GetConsumedWork();
			SearchBudget::WorkScope scope(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			status = search.Explore(root);
			REQUIRE(budget.GetConsumedWork() - before <= slice);
			if (search.GetCandidateRecords().empty()) {
				REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 1);
			}
		}
		REQUIRE(status == SchedulerResult::COMPLETED);
	} else {
		auto aggregate = planner.plan->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY;
		REQUIRE(search.ApplyRule(source, RuleId(aggregate ? 1 : 0)) == NativeRuleResult::COMPLETED);
	}
	if (trace) {
		trace->work = budget.GetConsumedWork(SearchWork::GENERATE);
		for (const auto &record : search.GetCandidateRecords()) {
			trace->plans.push_back(
			    memo.ExtractLogicalPlan(record.insertion.expression, *planner.binder, budget)->ToString());
		}
	} else {
		REQUIRE(search.GetCandidateRecords().size() == 1);
	}
	REQUIRE_FALSE(search.GetCandidateRecords().empty());
	auto &candidate = search.GetCandidateRecords()[0];
	REQUIRE(candidate.source == source);
	return memo.ExtractLogicalPlan(candidate.insertion.expression, *planner.binder, budget);
}

TEST_CASE("CBO resumes CSE analysis and occurrence selection at each work unit",
          "[cbo][cbo_native_rules][cbo_cse_single_step]") {
	const auto shape = GENERATE(0, 1, 2, 3);
	CAPTURE(shape);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	const vector<string> expressions {
	    "sign(sign(i)), sign(sign(i)), sign(i), sign(i)", "sign(i), CASE WHEN i>0 THEN sign(i) ELSE 0 END, sign(i)",
	    "sum(sign(i)) FILTER (WHERE i>0), max(sign(i)) FILTER (WHERE i>0)",
	    "CASE WHEN i<0 THEN sign(i) ELSE sign(i) END, CASE WHEN i>0 THEN sign(i) ELSE 0 END, sign(i)"};
	CSEGenerationTrace expected;
	for (idx_t slice : {100000, 1, 2, 3, 7}) {
		CAPTURE(slice);
		Parser parser(*con.context);
		parser.ParseQuery("SELECT " + expressions[shape] + " FROM range(-2,3) t(i)");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		if (shape == 2) {
			auto aggregate = std::move(planner.plan->children.at(0));
			planner.plan = std::move(aggregate);
			REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);
		}
		Optimizer optimizer(*planner.binder, *con.context);
		NativeRuleRegistry registry;
		RegisterNativeCommonSubExpressionRules(registry);
		CSEGenerationTrace actual;
		auto plan = GenerateDenseCSE(planner, *con.context, optimizer, registry, true, slice, 2048, 100000, actual);
		REQUIRE(actual.plans.size() == (shape == 0 ? 2 : 1));
		REQUIRE(plan->children.at(0)->type == LogicalOperatorType::LOGICAL_PROJECTION);
		if (expected.plans.empty()) {
			expected = actual;
		}
		CHECK(actual.work == expected.work);
		CHECK(actual.plans == expected.plans);
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
		REQUIRE_NO_FAIL(*result);
		auto &rows = result->Collection();
		if (shape == 2) {
			REQUIRE(rows.Count() == 1);
			CHECK(rows.GetValue(0, 0) == Value::HUGEINT(2));
			CHECK(rows.GetValue(1, 0) == Value::TINYINT(1));
		} else {
			REQUIRE(rows.Count() == 5);
			REQUIRE(rows.ColumnCount() == (shape ? 3 : 4));
			for (idx_t row = 0; row < rows.Count(); row++) {
				for (idx_t col = 0; col < rows.ColumnCount(); col++) {
					const auto value = row > 2 ? 1 : (row == 2 || (shape && col == 1) ? 0 : -1);
					CHECK(rows.GetValue(col, row) == Value::TINYINT(value));
				}
			}
		}
	}
	con.Rollback();
}

TEST_CASE("Dense projection CSE resumes counting and disjoint occurrence selection",
          "[cbo][cbo_native_rules][cbo_dense_cse]") {
	const idx_t classes = GENERATE(1, 64);
	const idx_t slice = GENERATE(63, 64, 65);
	CAPTURE(classes, slice);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	string inputs, outputs;
	for (idx_t i = 0; i < classes; i++) {
		inputs += (i ? ", " : "") + string("i AS c") + to_string(i);
	}
	for (idx_t i = 0; i < 128; i++) {
		outputs += (i ? ", " : "") + string("sign(sign(c") + to_string(i % classes) + "))";
	}
	Parser parser(*con.context);
	parser.ParseQuery("SELECT " + outputs + " FROM (SELECT " + inputs + " FROM range(8) t(i)) w");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeCommonSubExpressionRules(registry);
	for (const bool sliced : {false, true}) {
		CAPTURE(sliced);
		auto shared = GenerateDenseCSE(planner, *con.context, optimizer, registry, sliced, slice, 512, 50000);
		REQUIRE(shared->children.at(0)->expressions.size() == classes);
		REQUIRE(shared->expressions.size() == 128);
		for (idx_t i = 0; i < 128; i++) {
			auto &column = shared->expressions[i]->Cast<BoundColumnRefExpression>();
			CHECK(column.Binding().column_index == ProjectionIndex(i % classes));
		}
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(shared)));
		REQUIRE_NO_FAIL(*result);
		auto &rows = result->Collection();
		REQUIRE(rows.Count() == 8);
		for (idx_t row = 0; row < rows.Count(); row++) {
			for (idx_t column = 0; column < 128; column++) {
				CHECK(rows.GetValue(column, row) == Value::TINYINT(row == 0 ? 0 : 1));
			}
		}
	}
	con.Rollback();
}

TEST_CASE("CSE resumes nested hash collisions without sharing unequal constants",
          "[cbo][cbo_native_rules][cbo_cse_collision]") {
	const idx_t slice = GENERATE(47, 64);
	CAPTURE(slice);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT hash(hash(NULL::INTERVAL, i)) FROM range(1) t(i)");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto &plan = planner.plan;
	auto prototype = std::move(plan->expressions.at(0));
	plan->expressions.clear();
	constexpr idx_t classes = 32;
	for (idx_t i = 0; i < classes; i++) {
		auto expression = prototype->Copy();
		auto &inner = expression->Cast<BoundFunctionExpression>().GetChildrenMutable().at(0);
		// The raw interval hash XORs the month and day hashes, so equal fields cancel.
		inner->Cast<BoundFunctionExpression>().GetChildrenMutable().at(0) =
		    make_uniq<BoundConstantExpression>(Value::INTERVAL(int32_t(i), int32_t(i), 0));
		if (i) {
			REQUIRE(expression->Hash() == plan->expressions.front()->Hash());
			REQUIRE_FALSE(expression->Equals(*plan->expressions.front()));
		}
		plan->expressions.push_back(std::move(expression));
	}
	for (idx_t i = classes; i > 0; i--) {
		plan->expressions.push_back(plan->expressions[i - 1]->Copy());
	}
	plan->ResolveOperatorTypesFromChildren();
	auto baseline = con.Query("SELECT hash(hash(to_months(j::INT) + to_days(j::INT), 0::BIGINT)) "
	                          "FROM range(32) t(j) ORDER BY j");
	REQUIRE_NO_FAIL(*baseline);
	REQUIRE(baseline->Collection().Count() == classes);
	vector<Value> expected;
	for (idx_t i = 0; i < classes; i++) {
		expected.push_back(baseline->Collection().GetValue(0, i));
	}
	REQUIRE(expected.front() != expected.back());
	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeCommonSubExpressionRules(registry);
	for (const bool sliced : {false, true}) {
		CAPTURE(sliced);
		auto shared = GenerateDenseCSE(planner, *con.context, optimizer, registry, sliced, slice, 1024, 100000);
		REQUIRE(shared->children.at(0)->expressions.size() == classes);
		REQUIRE(shared->expressions.size() == 2 * classes);
		for (idx_t i = 0; i < 2 * classes; i++) {
			const auto slot = i < classes ? i : 2 * classes - 1 - i;
			CHECK(shared->expressions[i]->Cast<BoundColumnRefExpression>().Binding().column_index ==
			      ProjectionIndex(slot));
		}
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(shared)));
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 1);
		REQUIRE(result->Collection().ColumnCount() == 2 * classes);
		for (idx_t i = 0; i < 2 * classes; i++) {
			CHECK(result->Collection().GetValue(i, 0) == expected[i < classes ? i : 2 * classes - 1 - i]);
		}
	}
	con.Rollback();
}

TEST_CASE("Wide CSE aggregates resume with group keys and repeated FILTER expressions",
          "[cbo][cbo_native_rules][cbo_cse_wide_aggregate]") {
	const bool grouped = GENERATE(false, true);
	const idx_t slice = GENERATE(63, 64, 65);
	CAPTURE(grouped, slice);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	constexpr idx_t classes = 32;
	string inputs = "i", outputs;
	for (idx_t i = 0; i < classes; i++) {
		inputs += ", i AS c" + to_string(i);
	}
	for (idx_t i = 0; i < classes * 2; i++) {
		if (i) {
			outputs += ", ";
		}
		outputs += i < classes ? "sum(" : "max(";
		outputs += "sign(c" + to_string(i % classes) + ")) FILTER (WHERE i > 2)";
	}
	Parser parser(*con.context);
	parser.ParseQuery("SELECT " + outputs + " FROM (SELECT " + inputs + " FROM range(8) t(i)) w" +
	                  (grouped ? " GROUP BY i % 2" : ""));
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto aggregate = std::move(planner.plan->children.at(0));
	planner.plan = std::move(aggregate);
	REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);
	REQUIRE(planner.plan->expressions.size() == 2 * classes);
	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeCommonSubExpressionRules(registry);
	for (const bool sliced : {false, true}) {
		CAPTURE(sliced);
		auto shared = GenerateDenseCSE(planner, *con.context, optimizer, registry, sliced, slice, 512, 50000);
		REQUIRE(shared->expressions.size() == 2 * classes);
		REQUIRE(shared->children.at(0)->type == LogicalOperatorType::LOGICAL_PROJECTION);
		auto &first = shared->expressions.front()->Cast<BoundAggregateExpression>().GetFilter();
		REQUIRE(first);
		for (auto &expression : shared->expressions) {
			auto &filter = expression->Cast<BoundAggregateExpression>().GetFilter();
			REQUIRE(filter);
			CHECK(filter->Equals(*first));
		}
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(shared)));
		REQUIRE_NO_FAIL(*result);
		auto &rows = result->Collection();
		REQUIRE(rows.Count() == (grouped ? 2 : 1));
		REQUIRE(rows.ColumnCount() == 2 * classes + (grouped ? 1 : 0));
		for (idx_t row = 0; row < rows.Count(); row++) {
			const auto sum = grouped ? (rows.GetValue(0, row) == Value::BIGINT(0) ? 2 : 3) : 5;
			for (idx_t i = 0; i < classes; i++) {
				CHECK(rows.GetValue(i + grouped, row) == Value::HUGEINT(sum));
				CHECK(rows.GetValue(classes + i + grouped, row) == Value::TINYINT(1));
			}
		}
	}
	con.Rollback();
}

TEST_CASE("CSE preserves wide grouping sets and opposite aggregate orderings across stage stops",
          "[cbo][cbo_native_rules][cbo_cse_ordered_groups]") {
	const idx_t slice = GENERATE(63, 64, 65);
	CAPTURE(slice);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE ordered_input AS SELECT g, h, base + n AS i, k, keep_row "
	                          "FROM (VALUES (-1,-1,10), (-1,1,20), (1,-1,30), (1,1,40)) t(g,h,base) "
	                          "CROSS JOIN (VALUES (-1,NULL,false), (0,NULL,true), (1,-10,true), "
	                          "(2,10,true), (3,5,true)) v(n,k,keep_row)"));
	constexpr idx_t width = 65;
	string inputs = "i, k, keep_row", keys;
	for (idx_t i = 0; i < width; i++) {
		inputs += string(i % 2 ? ", h AS c" : ", g AS c") + to_string(i);
		if (i) {
			keys += ", ";
		}
		keys += "sign(c" + to_string(i) + ")";
	}
	Parser parser(*con.context);
	parser.ParseQuery("SELECT first(i ORDER BY sign(k) ASC NULLS FIRST, i ASC) FILTER (WHERE keep_row), "
	                  "first(i ORDER BY sign(k) ASC NULLS LAST, i ASC) FILTER (WHERE keep_row), "
	                  "first(i ORDER BY sign(k) DESC NULLS LAST, i ASC) FILTER (WHERE keep_row), "
	                  "first(i ORDER BY sign(k) DESC NULLS LAST, i DESC) FILTER (WHERE keep_row), min(abs(sign(k))) "
	                  "FROM (SELECT " +
	                  inputs + " FROM ordered_input) w GROUP BY GROUPING SETS ((" + keys + "), ())");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto aggregate = std::move(planner.plan->children.at(0));
	planner.plan = std::move(aggregate);
	auto &original = planner.plan->Cast<LogicalAggregate>();
	REQUIRE(original.groups.size() == width);
	REQUIRE(original.expressions.size() == 5);
	REQUIRE(original.grouping_sets.size() == 2);
	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeCommonSubExpressionRules(registry);
	for (const bool sliced : {false, true}) {
		CAPTURE(sliced);
		auto shared = GenerateDenseCSE(planner, *con.context, optimizer, registry, sliced, slice, 512, 50000);
		auto &rewritten = shared->Cast<LogicalAggregate>();
		REQUIRE(rewritten.groups.size() == width);
		REQUIRE(rewritten.grouping_sets == original.grouping_sets);
		REQUIRE(rewritten.expressions.size() == 5);
		ColumnBinding key;
		for (idx_t i = 0; i < 4; i++) {
			auto &agg = rewritten.expressions[i]->Cast<BoundAggregateExpression>();
			REQUIRE(agg.GetFilter());
			REQUIRE(agg.GetOrderBys());
			auto &orders = agg.GetOrderBys()->orders;
			REQUIRE(orders.size() == 2);
			CHECK(orders[0].type == (i < 2 ? OrderType::ASCENDING : OrderType::DESCENDING));
			CHECK(orders[0].null_order == (i == 0 ? OrderByNullType::NULLS_FIRST : OrderByNullType::NULLS_LAST));
			CHECK(orders[1].type == (i == 3 ? OrderType::DESCENDING : OrderType::ASCENDING));
			REQUIRE(orders[0].expression->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF);
			auto binding = orders[0].expression->Cast<BoundColumnRefExpression>().Binding();
			if (i == 0) {
				key = binding;
			}
			CHECK(binding == key);
		}
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(shared)));
		REQUIRE_NO_FAIL(*result);
		auto &rows = result->Collection();
		REQUIRE(rows.Count() == 5);
		REQUIRE(rows.ColumnCount() == width + 5);
		set<idx_t> seen;
		for (idx_t row = 0; row < rows.Count(); row++) {
			CHECK(rows.GetValue(width + 4, row) == Value::TINYINT(1));
			const auto total = rows.GetValue(0, row).IsNull();
			const auto group = total ? 4
			                         : (rows.GetValue(0, row) == Value::TINYINT(1) ? 2 : 0) +
			                               (rows.GetValue(1, row) == Value::TINYINT(1) ? 1 : 0);
			REQUIRE(seen.insert(group).second);
			for (idx_t i = 0; i < width; i++) {
				if (total) {
					CHECK(rows.GetValue(i, row).IsNull());
				} else {
					CHECK(rows.GetValue(i, row) == Value::TINYINT((group & (i % 2 ? 1 : 2)) ? 1 : -1));
				}
			}
			for (idx_t i = 0; i < 4; i++) {
				const auto base = total ? (i == 3 ? 40 : 10) : 10 * (group + 1);
				CHECK(rows.GetValue(width + i, row) == Value::INTEGER(int32_t(base + i)));
			}
		}
	}
	con.Rollback();
}

TEST_CASE("Nested CSE resumes within a single scalar tree and compares both operands",
          "[cbo][cbo_native_rules][cbo_cse_deep]") {
	const idx_t depth = GENERATE(24, 40, 80, 96);
	const idx_t slice = GENERATE(63, 64, 65);
	CAPTURE(depth, slice);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	string expr = "i";
	for (idx_t i = 0; i < depth; i++) {
		expr = "sign(" + expr + ")";
	}
	Parser parser(*con.context);
	parser.ParseQuery("SELECT " + expr + " AS a, " + expr + " AS b FROM range(-1,2) t(i)");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeCommonSubExpressionRules(registry);
	for (const bool sliced : {false, true}) {
		CAPTURE(sliced);
		auto shared = GenerateDenseCSE(planner, *con.context, optimizer, registry, sliced, slice, 1024, 100000);
		REQUIRE(shared->children.at(0)->expressions.size() == 1);
		auto &projection = *shared->children.at(0);
		optional_ptr<const Expression> current = *projection.expressions[0];
		for (idx_t i = 0; i < depth; i++) {
			REQUIRE(current->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION);
			const auto &function = current->Cast<BoundFunctionExpression>();
			REQUIRE(function.GetChildren().size() == 1);
			current = *function.GetChildren()[0];
		}
		REQUIRE(current->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF);
		CHECK(current->Cast<BoundColumnRefExpression>().Binding() ==
		      projection.children.at(0)->GetColumnBindings().at(0));
		REQUIRE(shared->expressions.size() == 2);
		for (auto &output : shared->expressions) {
			CHECK(output->Cast<BoundColumnRefExpression>().Binding().column_index == ProjectionIndex(0));
		}
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(shared)));
		REQUIRE_NO_FAIL(*result);
		auto &rows = result->Collection();
		REQUIRE(rows.Count() == 3);
		for (idx_t row = 0; row < 3; row++) {
			CHECK(rows.GetValue(0, row) == Value::TINYINT(int8_t(row) - 1));
			CHECK(rows.GetValue(1, row) == rows.GetValue(0, row));
		}
	}
	con.Rollback();
}

TEST_CASE("CSE resumes a single wide expression with repeated sibling arguments",
          "[cbo][cbo_native_rules][cbo_cse_deep]") {
	const idx_t slice = GENERATE(63, 64, 65);
	const idx_t width = GENERATE(128, 512);
	const bool alternating = width == 512;
	CAPTURE(slice, width);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	string arguments = "sign(i)";
	for (idx_t i = 1; i < width; i++) {
		arguments += alternating && i % 2 ? ", sign(j)" : ", sign(i)";
	}
	const auto sql = "SELECT hash(" + arguments + ") AS h FROM (SELECT i, -i AS j FROM range(-1,2) t(i)) s";
	auto baseline = con.Query(sql);
	REQUIRE_NO_FAIL(*baseline);
	REQUIRE(baseline->Collection().Count() == 3);
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeCommonSubExpressionRules(registry);
	for (const bool sliced : {false, true}) {
		CAPTURE(sliced);
		auto shared = GenerateDenseCSE(planner, *con.context, optimizer, registry, sliced, slice, 1024, 100000);
		REQUIRE(shared->children.at(0)->expressions.size() == (alternating ? 2 : 1));
		REQUIRE(shared->expressions.size() == 1);
		auto &children = shared->expressions[0]->Cast<BoundFunctionExpression>().GetChildren();
		REQUIRE(children.size() == width);
		for (idx_t i = 0; i < children.size(); i++) {
			auto &child = children[i];
			REQUIRE(child->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF);
			CHECK(child->Cast<BoundColumnRefExpression>().Binding().column_index ==
			      ProjectionIndex(alternating ? i % 2 : 0));
		}
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(shared)));
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 3);
		for (idx_t row = 0; row < 3; row++) {
			CHECK(result->Collection().GetValue(0, row) == baseline->Collection().GetValue(0, row));
		}
	}
	con.Rollback();
}

static unique_ptr<LogicalOperator> ApplyGuardedCSE(Connection &con, Binder &binder, Memo &memo, GroupId root,
                                                   bool native, bool share) {
	auto plan = memo.CopyRepresentativePlan(root);
	const bool filtered = plan->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY;
	if (native) {
		CommonSubExpressionOptimizer cse(binder);
		cse.VisitOperator(*plan);
	} else {
		Optimizer optimizer(binder, *con.context);
		NativeRuleRegistry registry;
		RegisterNativeCommonSubExpressionRules(registry);
		SearchBudget budget(*con.context, 100000);
		NativeRuleSearch search(optimizer, memo, budget, registry);
		REQUIRE(search.ApplyRule(memo.GetRepresentativeExpressionId(root), RuleId(filtered ? 1 : 0)) ==
		        NativeRuleResult::COMPLETED);
		REQUIRE(search.GetCandidateRecords().size() == (share ? 1 : 0));
		if (share) {
			plan = memo.ExtractLogicalPlan(search.GetCandidateRecords()[0].insertion.expression, binder, budget);
		}
	}
	return plan;
}

static void CheckGuardedCSEResult(QueryResult &actual, QueryResult &independent) {
	REQUIRE(actual.RowCount() == independent.RowCount());
	REQUIRE(actual.ColumnCount() == 2);
	REQUIRE(actual.Equals(independent));
}

TEST_CASE("CSE preserves argument evaluation after constant NULL vectors",
          "[cbo][cbo_native_rules][cbo_cse_null_guard]") {
	const bool native = GENERATE(false, true);
	enum class Guard { LITERAL, RUNTIME, THROWING, FIRST, SPECIAL, NON_NULL };
	const auto guard =
	    GENERATE(Guard::LITERAL, Guard::RUNTIME, Guard::THROWING, Guard::FIRST, Guard::SPECIAL, Guard::NON_NULL);
	CAPTURE(native, guard);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query(
	    "SET threads=1; CREATE TABLE guarded(v INTEGER,s VARCHAR); INSERT INTO guarded VALUES (1,'bad'), (2,'bad')"));
	auto calls = make_shared_ptr<idx_t>(0);
	ScalarFunction probe("guard_probe", {LogicalType::INTEGER}, LogicalType::INTEGER,
	                     [calls](DataChunk &args, ExpressionState &, Vector &result) {
		                     *calls += args.size();
		                     result.Reference(args.data[0]);
	                     });
	CreateScalarFunctionInfo info(std::move(probe));
	con.context->RegisterFunction(info);
	con.BeginTransaction();
	const bool share = guard == Guard::FIRST || guard == Guard::SPECIAL || guard == Guard::NON_NULL;
	string first = "NULL::INTEGER", second = "NULL::INTEGER";
	if (guard == Guard::RUNTIME || guard == Guard::THROWING || guard == Guard::FIRST) {
		first = "(CASE WHEN v>0 THEN NULL::INTEGER ELSE v END)";
		second = "(CASE WHEN v<5 THEN NULL::INTEGER ELSE v END)";
	} else if (guard == Guard::NON_NULL) {
		first = "1";
		second = "2";
	}
	const string argument = guard == Guard::THROWING ? "s::INTEGER" : "guard_probe(v)";
	string projection = first + " + " + argument + ", " + second + " - " + argument;
	if (guard == Guard::FIRST) {
		projection = argument + " + " + first + ", " + argument + " - " + second;
	}
	if (guard == Guard::SPECIAL) {
		projection = "hash(NULL," + argument + "), hash(NULL," + argument + ",v)";
	}
	Parser parser(*con.context);
	parser.ParseQuery("SELECT " + projection + " FROM guarded");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto baseline = memo.CopyRepresentativePlan(root);
	auto plan = ApplyGuardedCSE(con, *planner.binder, memo, root, native, share);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto independent = con.Query(make_uniq<LogicalPlanStatement>(std::move(baseline)));
	REQUIRE_NO_FAIL(*independent);
	CHECK(*calls == (share ? 4 : 0));
	*calls = 0;
	auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
	REQUIRE_NO_FAIL(*result);
	CHECK(*calls == (share ? 2 : 0));
	REQUIRE(result->RowCount() == 2);
	CheckGuardedCSEResult(*result, *independent);
	con.Rollback();
}

TEST_CASE("CBO shares a guarded projection with a full input in either column order",
          "[cbo][cbo_native_rules][cbo_cse_guard_order]") {
	const bool guarded_first = GENERATE(false, true);
	const bool full_input = GENERATE(false, true);
	CAPTURE(guarded_first, full_input);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE guarded(v INTEGER); INSERT INTO guarded VALUES (1),(2)"));
	auto calls = make_shared_ptr<idx_t>(0);
	ScalarFunction probe("order_probe", {LogicalType::INTEGER}, LogicalType::INTEGER,
	                     [calls](DataChunk &args, ExpressionState &, Vector &result) {
		                     *calls += args.size();
		                     result.Reference(args.data[0]);
	                     });
	CreateScalarFunctionInfo info(std::move(probe));
	con.context->RegisterFunction(info);
	con.BeginTransaction();
	const string guarded = "CASE WHEN v=1 THEN order_probe(v) END";
	const string other = full_input ? "order_probe(v)" : "CASE WHEN v<0 THEN order_probe(v) END";
	Parser parser(*con.context);
	parser.ParseQuery("SELECT " + (guarded_first ? guarded + "," + other : other + "," + guarded) + " FROM guarded");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto plan = ApplyGuardedCSE(con, *planner.binder, memo, root, false, full_input);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto independent = con.Query(make_uniq<LogicalPlanStatement>(memo.CopyRepresentativePlan(root)));
	REQUIRE_NO_FAIL(*independent);
	REQUIRE(*calls == (full_input ? 3 : 1));
	*calls = 0;
	auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
	REQUIRE_NO_FAIL(*result);
	CHECK(*calls == (full_input ? 2 : 1));
	CheckGuardedCSEResult(*result, *independent);
	con.Rollback();
}

TEST_CASE("CBO shares deterministic inputs without merging volatile projection calls",
          "[cbo][cbo_native_rules][cbo_cse_volatile_projection]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE inputs(v INTEGER); INSERT INTO inputs VALUES (1),(2)"));
	auto rows = make_shared_ptr<idx_t>(0);
	ScalarFunction probe("input_probe", {LogicalType::INTEGER}, LogicalType::INTEGER,
	                     [rows](DataChunk &args, ExpressionState &, Vector &result) {
		                     *rows += args.size();
		                     result.Reference(args.data[0]);
	                     });
	CreateScalarFunctionInfo info(std::move(probe));
	con.context->RegisterFunction(info);
	auto calls = make_shared_ptr<idx_t>(0);
	ScalarFunction counter("volatile_call", {LogicalType::INTEGER}, LogicalType::INTEGER,
	                       [calls](DataChunk &args, ExpressionState &, Vector &result) {
		                       auto writer = FlatVector::Writer<int32_t>(result, args.size());
		                       for (auto entry : args.data[0].Values<int32_t>()) {
			                       writer.WriteValue(entry.GetValue() + NumericCast<int32_t>(++*calls));
		                       }
	                       });
	counter.SetVolatile();
	CreateScalarFunctionInfo counter_info(std::move(counter));
	con.context->RegisterFunction(counter_info);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT volatile_call(input_probe(v)), volatile_call(input_probe(v)) FROM inputs");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto baseline = memo.CopyRepresentativePlan(root);
	auto shared = ApplyGuardedCSE(con, *planner.binder, memo, root, false, true);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto expected = con.Query(make_uniq<LogicalPlanStatement>(std::move(baseline)));
	REQUIRE_NO_FAIL(*expected);
	CHECK(*rows == 4);
	CHECK(*calls == 4);
	*rows = 0;
	*calls = 0;
	auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(shared)));
	REQUIRE_NO_FAIL(*actual);
	CHECK(*rows == 2);
	CHECK(*calls == 4);
	CheckGuardedCSEResult(*actual, *expected);
	con.Rollback();
}

TEST_CASE("CSE distinguishes selected conjunctions from projected values",
          "[cbo][cbo_native_rules][cbo_cse_select_guard]") {
	enum class Domain { WHEN, FILTER, PROJECTION };
	const auto domain = GENERATE(Domain::WHEN, Domain::FILTER, Domain::PROJECTION);
	const bool disjunction = GENERATE(false, true);
	const bool native = GENERATE(false, true);
	const idx_t batches = GENERATE(2, 25, 40);
	const idx_t count = batches * STANDARD_VECTOR_SIZE + 1;
	CAPTURE(domain, disjunction, native, batches);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; CREATE TABLE guarded(v INTEGER); INSERT INTO guarded SELECT i FROM range(1," +
	              to_string(count + 1) + ") t(i)"));
	struct Probe {
		idx_t rows = 0;
		vector<int32_t> starts;
	};
	auto trace = make_shared_ptr<Probe>();
	ScalarFunction probe("select_probe", {LogicalType::INTEGER}, LogicalType::INTEGER,
	                     [trace](DataChunk &args, ExpressionState &, Vector &result) {
		                     if (args.size()) {
			                     trace->starts.push_back(args.GetValue(0, 0).GetValue<int32_t>());
			                     trace->rows += args.size();
		                     }
		                     result.Reference(args.data[0]);
	                     });
	CreateScalarFunctionInfo info(std::move(probe));
	con.context->RegisterFunction(info);
	con.BeginTransaction();
	const string condition = disjunction ? "(v>0 OR select_probe(v)>1)" : "(v<0 AND select_probe(v)>1)";
	string projection;
	switch (domain) {
	case Domain::WHEN:
		projection = "CASE WHEN " + condition + " THEN 1 ELSE 2 END, CASE WHEN " + condition + " THEN 3 ELSE 4 END";
		break;
	case Domain::FILTER: {
		const string op = disjunction ? " AND " : " OR ";
		// Both outer guards let the inner selection run even when the outer order changes.
		const string first = disjunction ? "v>0" : "v<0";
		const string second = disjunction ? "v>=1" : "v<=0";
		projection = "sum(v) FILTER (WHERE " + condition + op + first + "),max(v) FILTER (WHERE " + condition + op +
		             second + ")";
		break;
	}
	case Domain::PROJECTION:
		projection = condition + ", " + condition;
		break;
	}
	Parser parser(*con.context);
	parser.ParseQuery("SELECT " + projection + " FROM guarded");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan);
	const bool filtered = domain == Domain::FILTER;
	if (filtered) {
		REQUIRE(plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
		auto child = std::move(plan->children.at(0));
		plan = std::move(child);
		REQUIRE(plan->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);
	}
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto baseline = memo.CopyRepresentativePlan(root);
	const bool share = domain == Domain::PROJECTION;
	plan = ApplyGuardedCSE(con, *planner.binder, memo, root, native, share);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto independent = con.Query(make_uniq<LogicalPlanStatement>(std::move(baseline)));
	REQUIRE_NO_FAIL(*independent);
	auto check_trace = [&](bool shared) {
		if (share) {
			CHECK(trace->rows == count * (shared ? 1 : 2));
			return;
		}
		// Two predicates swap after five warmup and twenty measured batches.
		const idx_t initial = 25 * STANDARD_VECTOR_SIZE;
		if (count <= initial) {
			CHECK(trace->rows == 0);
			return;
		}
		REQUIRE(trace->starts.size() >= 2);
		CHECK(trace->starts[0] == int32_t(initial + 1));
		CHECK(trace->starts[1] == int32_t(initial + 1));
		// Timing decides whether each trial is kept. Both must reach the first trial batch.
		CHECK(trace->rows >= 2 * MinValue<idx_t>(STANDARD_VECTOR_SIZE, count - initial));
		CHECK(trace->rows <= 2 * (count - initial));
	};
	check_trace(false);
	*trace = Probe();
	auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
	REQUIRE_NO_FAIL(*actual);
	check_trace(true);
	REQUIRE(actual->RowCount() == (filtered ? 1 : count));
	CheckGuardedCSEResult(*actual, *independent);
	con.Rollback();
}

TEST_CASE("CBO counts identical order keys once across sorted aggregate projections", "[cbo][cbo_cse_candidate]") {
	const bool same_argument = GENERATE(false, true);
	const bool filtered = GENERATE(false, true);
	const bool nested = GENERATE(false, true);
	CAPTURE(same_argument, filtered, nested);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE t AS SELECT i AS v FROM range(4097) r(i)"));
	auto calls = make_shared_ptr<idx_t>(0);
	ScalarFunction probe("order_probe", {LogicalType::BIGINT}, LogicalType::BIGINT,
	                     [calls](DataChunk &args, ExpressionState &, Vector &result) {
		                     *calls += args.size();
		                     result.Reference(args.data[0]);
	                     });
	CreateScalarFunctionInfo info(std::move(probe));
	con.context->RegisterFunction(info);
	con.BeginTransaction();
	Parser parser(*con.context);
	const string arg = same_argument ? "order_probe(v)" : "v";
	const string filter = filtered ? " FILTER (WHERE v>0)" : "";
	parser.ParseQuery("SELECT first(" + arg + " ORDER BY order_probe(v) ASC)" + filter + ",first(" + arg +
	                  " ORDER BY order_probe(v) DESC)" + filter + (nested ? ",max(abs(order_probe(v)))" : "") +
	                  " FROM t");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan->children[0]));
	auto source = memo.GetRepresentativeExpressionId(root);
	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeCommonSubExpressionRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.ApplyRule(source, RuleId(1)) == NativeRuleResult::COMPLETED);
	REQUIRE(search.GetCandidateRecords().size() == idx_t(nested));
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto execute = [&](GroupExpressionId id, idx_t evaluations) {
		auto plan = memo.ExtractLogicalPlan(id, *planner.binder, budget);
		*calls = 0;
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
		REQUIRE_NO_FAIL(*result);
		CHECK(*calls == 4097 * evaluations);
		REQUIRE(result->RowCount() == 1);
		auto &rows = result->Collection();
		CHECK(rows.GetValue(0, 0) == Value::BIGINT(filtered ? 1 : 0));
		CHECK(rows.GetValue(1, 0) == Value::BIGINT(4096));
		if (nested) {
			CHECK(rows.GetValue(2, 0) == Value::BIGINT(4096));
		}
	};
	execute(source, 1 + idx_t(nested));
	if (nested) {
		execute(search.GetCandidateRecords().front().insertion.expression, 1);
	}
	con.Rollback();
}

TEST_CASE("CBO preserves physical aggregate argument slots during scalar sharing", "[cbo][cbo_cse_candidate]") {
	const bool grouped = GENERATE(false, true);
	const bool distinct = GENERATE(false, true);
	const bool nested = GENERATE(false, true);
	CAPTURE(grouped, distinct, nested);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE t AS SELECT i AS v FROM range(4097) r(i)"));
	auto calls = make_shared_ptr<idx_t>(0);
	ScalarFunction probe("arg_probe", {LogicalType::BIGINT}, LogicalType::BIGINT,
	                     [calls](DataChunk &args, ExpressionState &, Vector &result) {
		                     *calls += args.size();
		                     result.Reference(args.data[0]);
	                     });
	CreateScalarFunctionInfo info(std::move(probe));
	con.context->RegisterFunction(info);
	con.BeginTransaction();
	Parser parser(*con.context);
	const string arg = "abs(arg_probe(v))";
	parser.ParseQuery("SELECT sum(" + arg + "),count(" + (distinct ? "DISTINCT " : "") + arg + ")" +
	                  (nested ? ",min(arg_probe(v))" : "") + " FROM t" + (grouped ? " GROUP BY v%2" : ""));
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan->children[0]));
	auto source = memo.GetRepresentativeExpressionId(root);
	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeCommonSubExpressionRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.ApplyRule(source, RuleId(1)) == NativeRuleResult::COMPLETED);
	REQUIRE(search.GetCandidateRecords().size() == idx_t(distinct || nested));
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto execute = [&](GroupExpressionId id, idx_t evaluations) {
		auto plan = memo.ExtractLogicalPlan(id, *planner.binder, budget);
		*calls = 0;
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
		REQUIRE_NO_FAIL(*result);
		CHECK(*calls == 4097 * evaluations);
		REQUIRE(result->RowCount() == (grouped ? 2 : 1));
		for (idx_t row = 0; row < result->RowCount(); row++) {
			auto &rows = result->Collection();
			const auto key = grouped ? rows.GetValue(0, row).GetValue<int64_t>() : 0;
			const auto count = grouped ? (key ? 2048 : 2049) : 4097;
			CHECK(rows.GetValue(idx_t(grouped), row) == Value::HUGEINT(count * 2048));
			CHECK(rows.GetValue(idx_t(grouped) + 1, row) == Value::BIGINT(count));
			if (nested) {
				CHECK(rows.GetValue(idx_t(grouped) + 2, row) == Value::BIGINT(key));
			}
		}
	};
	execute(source, 1 + idx_t(distinct) + idx_t(nested));
	if (distinct || nested) {
		execute(search.GetCandidateRecords().front().insertion.expression, 1);
	}
	con.Rollback();
}

TEST_CASE("CBO reuses an earlier argument of the current aggregate after scalar extraction",
          "[cbo][cbo_cse_candidate]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT corr(abs(sign(v)::DOUBLE), abs(sign(v)::DOUBLE)), min(sign(v)) FROM range(8) t(v)");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto aggregate = std::move(planner.plan->children.at(0));
	planner.plan = std::move(aggregate);
	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeCommonSubExpressionRules(registry);
	auto shared = GenerateDenseCSE(planner, *con.context, optimizer, registry, true, 7, 512, 50000);
	auto &args = shared->expressions.front()->Cast<BoundAggregateExpression>().GetChildren();
	REQUIRE(args.size() == 2);
	CHECK(args[0]->Equals(*args[1]));
	REQUIRE(shared->children[0]->expressions.size() == 1);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(shared)));
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->RowCount() == 1);
	CHECK(result->Collection().GetValue(0, 0).GetValue<double>() == Approx(1.0));
	CHECK(result->Collection().GetValue(1, 0) == Value::TINYINT(0));
	con.Rollback();
}

TEST_CASE("CBO skips grouped filters already shared by the aggregate projection", "[cbo][cbo_cse_candidate]") {
	const bool distinct = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t(k BIGINT, v BIGINT)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	const string filter = " FILTER (WHERE abs(v)>2)";
	parser.ParseQuery("SELECT sum(v)" + filter + "," + (distinct ? "count(DISTINCT v)" : "max(v)") + filter +
	                  " FROM t GROUP BY k");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan->children[0]));
	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeCommonSubExpressionRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.ApplyRule(memo.GetRepresentativeExpressionId(root), RuleId(1)) == NativeRuleResult::COMPLETED);
	CHECK(search.GetCandidateRecords().empty());
	CHECK_FALSE(budget.IsExhausted());
	con.Rollback();
}

TEST_CASE("CBO common expression candidates share evaluation and keep the original plan",
          "[cbo][cbo_native_rules][cbo_cse_candidate]") {
	const idx_t profile = GENERATE(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23,
	                               24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41);
	const bool grouped = (profile == 3 || profile == 6) ? GENERATE(false, true) : false;
	CAPTURE(profile, grouped);
	enum class BooleanShape {
		PLAIN,
		WHEN_LAST,
		WHEN_FIRST,
		NEGATED,
		COALESCE_FIRST,
		COALESCE_LAST,
		NULL_TEST,
		NESTED,
		DEEP,
		INLINE_FIRST,
		INLINE_LAST,
		WHEN_NOT,
		WHEN_NULL_TEST,
		LATER_WHEN,
		THEN_ARM,
		WHEN_NOT_NULL_TEST
	};
	const auto shape = profile >= 10 ? static_cast<BooleanShape>((profile - 10) / 2) : BooleanShape::PLAIN;
	const bool inline_selection = shape == BooleanShape::INLINE_FIRST || shape == BooleanShape::INLINE_LAST;
	const bool conjunction = profile >= 10 && !inline_selection;
	const idx_t depth = shape == BooleanShape::DEEP ? 8 : 1;
	const bool selection = inline_selection || shape == BooleanShape::WHEN_LAST || shape == BooleanShape::WHEN_FIRST ||
	                       shape == BooleanShape::COALESCE_LAST || shape == BooleanShape::LATER_WHEN ||
	                       shape == BooleanShape::THEN_ARM;
	const bool nested = profile >= 7 && profile < 10;
	const bool aggregate = inline_selection || (profile >= 2 && profile < 7);
	const bool filtered = aggregate && profile >= 3;
	const bool no_values = profile == 4 || profile == 5;
	const bool distinct = profile == 6;
	auto calls = make_shared_ptr<idx_t>(0);
	auto filter_calls = make_shared_ptr<idx_t>(0);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE cse_candidates(v BIGINT)"));
	if (conjunction) {
		REQUIRE_NO_FAIL(con.Query("INSERT INTO cse_candidates SELECT nullif(i, 10) FROM range(4097) r(i)"));
	} else if (!no_values) {
		REQUIRE_NO_FAIL(con.Query("INSERT INTO cse_candidates SELECT i FROM range(4097) r(i)"));
	} else if (profile == 5) {
		REQUIRE_NO_FAIL(con.Query("INSERT INTO cse_candidates VALUES (NULL)"));
	}
	ScalarFunction probe("cse_probe", {LogicalType::BIGINT}, LogicalType::BIGINT,
	                     [calls](DataChunk &args, ExpressionState &, Vector &result) {
		                     *calls += args.size();
		                     result.Reference(args.data[0]);
	                     });
	CreateScalarFunctionInfo info(std::move(probe));
	con.context->RegisterFunction(info);
	ScalarFunction filter_probe("cse_filter_probe", {LogicalType::BOOLEAN}, LogicalType::BOOLEAN,
	                            [filter_calls](DataChunk &args, ExpressionState &, Vector &result) {
		                            *filter_calls += args.size();
		                            result.Reference(args.data[0]);
	                            });
	CreateScalarFunctionInfo filter_info(std::move(filter_probe));
	con.context->RegisterFunction(filter_info);
	const vector<string> sql {
	    "SELECT cse_probe(v) AS a, cse_probe(v) AS b, v FROM cse_candidates",
	    "SELECT cse_probe(cse_probe(v)) AS a, cse_probe(cse_probe(v)) AS b, v FROM cse_candidates",
	    "SELECT sum(cse_probe(v)), max(abs(cse_probe(v))) FROM cse_candidates"};
	const string filter = " FILTER (WHERE cse_filter_probe(cse_probe(v) >= 2048))";
	const auto filtered_sql = "SELECT sum(cse_probe(v))" + filter + "," + (distinct ? "count(DISTINCT v)" : "max(v)") +
	                          filter + " FROM cse_candidates" + (grouped ? " GROUP BY cse_probe(v)%4" : "");
	con.BeginTransaction();
	Parser parser(*con.context);
	if (inline_selection) {
		const string op = profile % 2 ? " OR " : " AND ";
		auto condition = [&](const string &probe, const string &guard) -> string {
			return shape == BooleanShape::INLINE_FIRST ? probe + op + guard : guard + op + probe;
		};
		parser.ParseQuery("SELECT sum(v) FILTER (WHERE " + condition("cse_probe(v)>1", "v<100") +
		                  "), max(v) FILTER (WHERE " + condition("cse_probe(v)<4100", "v>=3997") +
		                  ") FROM cse_candidates");
	} else if (conjunction) {
		const string op = profile % 2 ? " OR " : " AND ";
		auto predicate = [&](const string &first, const string &second, const string &guard) {
			const auto expr = first + op + second;
			switch (shape) {
			case BooleanShape::WHEN_NOT:
				return "CASE WHEN NOT (" + expr + ") THEN 1 ELSE 0 END";
			case BooleanShape::WHEN_NOT_NULL_TEST:
				return "CASE WHEN (" + expr + ") IS NOT NULL THEN 1 ELSE 0 END";
			case BooleanShape::WHEN_NULL_TEST:
				return "CASE WHEN (" + expr + ") IS NULL THEN 1 ELSE 0 END";
			case BooleanShape::LATER_WHEN:
				return "CASE WHEN v=" + guard + " THEN 2 WHEN NOT (" + expr + ") THEN 1 ELSE 0 END";
			case BooleanShape::THEN_ARM:
				return "CASE WHEN v=" + guard + " THEN NOT (" + expr + ") ELSE false END";
			case BooleanShape::WHEN_FIRST:
				return "CASE WHEN " + second + op + first + " THEN 1 ELSE 0 END";
			case BooleanShape::WHEN_LAST:
				return "CASE WHEN " + expr + " THEN 1 ELSE 0 END";
			case BooleanShape::NEGATED:
				return "NOT (" + expr + ")";
			case BooleanShape::COALESCE_FIRST:
				return "coalesce(" + expr + ",false)";
			case BooleanShape::COALESCE_LAST:
				return "coalesce(v = " + guard + ", " + expr + ")";
			case BooleanShape::NULL_TEST:
				return "(" + expr + ") IS NULL";
			case BooleanShape::DEEP:
			case BooleanShape::NESTED:
				return "v=" + guard + string(profile % 2 ? " AND " : " OR ") + "(" + expr + ")";
			default:
				return expr;
			}
		};
		string probe_sql = "v";
		for (idx_t i = 0; i < depth; i++) {
			probe_sql = "cse_probe(" + probe_sql + ")";
		}
		parser.ParseQuery("SELECT " + predicate("v<100", probe_sql + ">1", "2") + ", " +
		                  predicate("v>=3997", probe_sql + "<4100", "3") + " FROM cse_candidates");
	} else if (nested) {
		const string outer = "cse_probe(cse_probe(v))";
		const string guarded = "CASE WHEN v < 100 THEN cse_probe(v) END";
		const string inner = profile == 8 ? guarded : "cse_probe(v)";
		const string first = profile == 9 ? guarded + ", " : "";
		parser.ParseQuery("SELECT " + outer + ", " + outer + ", " + first + inner + ", " +
		                  (profile == 8 ? "CASE WHEN v >= 3997 THEN cse_probe(v) END" : inner) +
		                  " FROM cse_candidates");
	} else {
		parser.ParseQuery(filtered ? filtered_sql : sql.at(profile));
	}
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan);
	if (aggregate) {
		REQUIRE(plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
		REQUIRE(plan->children.size() == 1);
		auto child = std::move(plan->children[0]);
		plan = std::move(child);
	}
	REQUIRE(plan->type == (aggregate ? LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY
	                                 : LogicalOperatorType::LOGICAL_PROJECTION));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto original = memo.GetLogicalGroupExpressions(root).at(0);
	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeCommonSubExpressionRules(registry);
	const auto rule_id = RuleId(aggregate ? 1 : 0);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	const auto revision = memo.GetVersion();
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='common_subexpressions'"));
	REQUIRE(search.ApplyRule(original, rule_id) == NativeRuleResult::COMPLETED);
	CHECK(search.GetCandidateRecords().empty());
	CHECK(memo.GetVersion() == revision);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers=''"));
	REQUIRE(search.ApplyRule(original, rule_id) == NativeRuleResult::COMPLETED);
	if (selection) {
		CHECK(search.GetCandidateRecords().empty());
		CHECK(memo.GetVersion() == revision);
		con.Rollback();
		return;
	}
	REQUIRE(search.GetCandidateRecords().size() == 1);
	const auto selected = search.GetCandidateRecords()[0].insertion.expression;
	CHECK(selected != original);
	CHECK(memo.GetLogicalGroupExpressions(root).size() == 2);
	REQUIRE(search.ApplyRule(original, rule_id) == NativeRuleResult::COMPLETED);
	REQUIRE(search.ApplyRule(selected, rule_id) == NativeRuleResult::COMPLETED);
	REQUIRE(search.GetCandidateRecords().size() == 1);

	if (conjunction) {
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		const auto expected = depth > 1 ? selected : original;
		double minimum = 0;
		for (bool pruning : {false, true}) {
			SearchEngine engine(memo, statistics, budget, provider, pruning);
			auto result = engine.Optimize(root, required);
			REQUIRE(result.outcome == SearchOutcome::COMPLETED);
			REQUIRE(result.best);
			if (!pruning) {
				optional_ptr<const CostContext> independent, shared;
				for (auto &candidate : engine.GetOptimizationContext(result.best->context).cost_contexts) {
					if (!candidate->IsExecutable()) {
						continue;
					}
					if (candidate->expression == original) {
						independent = candidate.get();
					}
					if (candidate->expression == selected) {
						shared = candidate.get();
					}
				}
				REQUIRE(independent);
				REQUIRE(shared);
				minimum = MinValue(independent->cost.total, shared->cost.total);
				CHECK((shared->cost.total < independent->cost.total) == (depth > 1));
			}
			CHECK(result.best->expression == expected);
			CHECK(result.best->cost.total == minimum);
		}
	}
	const auto extract = [&](GroupExpressionId expression) {
		return memo.ExtractLogicalPlan(expression, *planner.binder, budget);
	};
	auto independent_plan = extract(original);
	auto shared_plan = extract(selected);
	REQUIRE(shared_plan->children.size() == 1);
	REQUIRE(shared_plan->children[0]->type == LogicalOperatorType::LOGICAL_PROJECTION);
	const idx_t expected_slots = profile == 9 ? 3 : (aggregate && !filtered ? 1 : 2);
	CHECK(shared_plan->children[0]->expressions.size() == expected_slots);
	if (filtered) {
		const auto &first = shared_plan->expressions[0]->Cast<BoundAggregateExpression>().GetFilter();
		const auto &second = shared_plan->expressions[1]->Cast<BoundAggregateExpression>().GetFilter();
		REQUIRE(first);
		REQUIRE(second);
		CHECK(first->Equals(*second));
	}
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	*calls = 0;
	auto baseline = con.Query(make_uniq<LogicalPlanStatement>(std::move(independent_plan)));
	REQUIRE_NO_FAIL(*baseline);
	const idx_t per_value = profile == 1 ? 2 : depth;
	if (grouped) {
		CHECK(*calls == 3 * 4097);
		CHECK(*filter_calls == 4097);
	} else if (profile < 4 || conjunction) {
		CHECK(*calls == 4097 * per_value * 2);
		CHECK(*filter_calls == (filtered ? 4097 : 0));
	}
	if (nested) {
		CHECK(*calls == 4 * 4097 + (profile == 8 ? 200 : 2 * 4097) + (profile == 9 ? 100 : 0));
	}
	const auto baseline_filter_calls = *filter_calls;
	const auto baseline_calls = *calls;
	*calls = 0;
	*filter_calls = 0;
	auto candidate = con.Query(make_uniq<LogicalPlanStatement>(std::move(shared_plan)));
	REQUIRE_NO_FAIL(*candidate);
	if (grouped) {
		CHECK(*filter_calls == 4097);
		CHECK(*calls == 4097);
		auto verify_groups = [&](QueryResult &result) {
			REQUIRE(result.RowCount() == 4);
			REQUIRE(result.ColumnCount() == 3);
			unordered_set<int64_t> keys;
			for (idx_t row = 0; row < result.RowCount(); row++) {
				const auto key = result.Collection().GetValue(0, row).GetValue<int64_t>();
				REQUIRE(key >= 0);
				REQUIRE(key < 4);
				CHECK(keys.insert(key).second);
				const int64_t count = key == 0 ? 513 : 512;
				const int64_t last = 2048 + key + 4 * (count - 1);
				CHECK(result.Collection().GetValue(1, row) == Value::HUGEINT((2048 + key + last) * count / 2));
				CHECK(result.Collection().GetValue(2, row) == Value::BIGINT(distinct ? count : last));
			}
		};
		CHECK(candidate->GetTypes() == baseline->GetTypes());
		CHECK(candidate->GetNames() == baseline->GetNames());
		verify_groups(*baseline);
		verify_groups(*candidate);
		con.Rollback();
		return;
	}
	CHECK(*filter_calls == baseline_filter_calls);
	if (distinct) {
		CHECK(*calls < baseline_calls);
	}
	if (profile < 4 || conjunction) {
		CHECK(*calls == 4097 * per_value);
	}
	if (nested) {
		CHECK(*calls == 2 * 4097 + (profile == 8 ? 200 : 4097) + (profile == 9 ? 100 : 0));
	}
	REQUIRE(candidate->RowCount() == (aggregate ? 1 : 4097));
	REQUIRE(candidate->RowCount() == baseline->RowCount());
	REQUIRE(candidate->ColumnCount() == baseline->ColumnCount());
	CHECK(candidate->GetTypes() == baseline->GetTypes());
	CHECK(candidate->GetNames() == baseline->GetNames());
	if (no_values) {
		CHECK(candidate->Collection().GetValue(0, 0).IsNull());
		CHECK(candidate->Collection().GetValue(1, 0).IsNull());
	} else if (filtered) {
		CHECK(candidate->Collection().GetValue(0, 0) == Value::HUGEINT(6294528));
		CHECK(candidate->Collection().GetValue(1, 0) == Value::BIGINT(distinct ? 2049 : 4096));
	}
	for (idx_t row = 0; row < candidate->RowCount(); row++) {
		for (idx_t col = 0; col < candidate->ColumnCount(); col++) {
			REQUIRE(Value::NotDistinctFrom(candidate->Collection().GetValue(col, row),
			                               baseline->Collection().GetValue(col, row)));
		}
	}
	con.Rollback();
}

TEST_CASE("CBO common expression candidates preserve reordered child and root layouts",
          "[cbo][cbo_native_rules][cbo_cse_candidate]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE cse_alias(a BIGINT, b VARCHAR, c BIGINT); "
	                          "INSERT INTO cse_alias VALUES (7, 'one', 70), (NULL, 'two', 90)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT sign(a) AS x, b AS label, sign(a) AS y, c AS other FROM (SELECT a,b,c FROM cse_alias) s");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	const auto original_root = memo.InsertLogicalPlan(std::move(planner.plan));
	const auto original = memo.GetRepresentativeExpressionId(original_root);
	const auto original_child = memo.GetChildGroups(original).at(0);
	const auto child = memo.GetRepresentativeExpressionId(original_child);

	const auto permute = [&](GroupExpressionId expression, const vector<idx_t> &slots) {
		const auto &inputs = memo.GetChildGroups(expression);
		REQUIRE(inputs.size() == 1);
		auto projection = memo.GetOperatorSnapshot(expression).CopyOperatorWithoutChildren();
		auto &op = projection->Cast<LogicalProjection>();
		op.table_index = planner.binder->GenerateTableIndex();
		auto old_expressions = std::move(op.expressions);
		for (const auto slot : slots) {
			op.expressions.push_back(std::move(old_expressions.at(slot)));
		}
		op.children.push_back(memo.CopyRepresentativePlan(inputs[0]));
		op.ResolveOperatorTypes();
		auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(projection));
		return memo.InsertGroupExpression(std::move(captured.snapshot), inputs).group;
	};
	const auto root = permute(original, {1, 3, 0, 2});
	const auto reordered_child = permute(child, {2, 0, 1});
	memo.MergeGroups(root, original_root, {2, 0, 3, 1});
	memo.MergeGroups(reordered_child, original_child, {1, 2, 0});
	REQUIRE(memo.ResolveGroup(original_root) == root);
	REQUIRE(memo.ResolveGroup(original_child) == reordered_child);

	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeCommonSubExpressionRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.ApplyRule(original, RuleId(0)) == NativeRuleResult::COMPLETED);
	REQUIRE(search.GetCandidateRecords().size() == 1);
	const auto shared = search.GetCandidateRecords()[0].insertion.expression;
	const auto extract = [&](GroupExpressionId expression) {
		return NativeRuleFragment::ExtractLogicalPlan(
		    memo, root, [&](GroupId group) { return group == root ? expression : GroupExpressionId(); }, budget,
		    *planner.binder);
	};
	auto independent_plan = extract(original);
	auto shared_plan = extract(shared);
	REQUIRE(search.ApplyRule(shared, RuleId(0)) == NativeRuleResult::COMPLETED);
	CHECK(search.GetCandidateRecords().size() == 1);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	const auto check = [&](unique_ptr<LogicalOperator> plan) {
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->RowCount() == 2);
		CHECK(result->GetTypes() == vector<LogicalType> {LogicalType::VARCHAR, LogicalType::BIGINT,
		                                                 LogicalType::TINYINT, LogicalType::TINYINT});
		CHECK(CHECK_COLUMN(result, 0, {"one", "two"}));
		CHECK(CHECK_COLUMN(result, 1, {70, 90}));
		CHECK(CHECK_COLUMN(result, 2, {1, Value()}));
		CHECK(CHECK_COLUMN(result, 3, {1, Value()}));
	};
	check(std::move(independent_plan));
	check(std::move(shared_plan));
	con.Rollback();
}

TEST_CASE("CBO reuses aggregate bindings across stages without merging distinct inputs",
          "[cbo][cbo_grouping_binding][cbo_aggregate_binding]") {
	const string rule =
	    GENERATE("native_grouping_sets", "double_eager_aggregate_pushdown", "single_side_aggregate_pushdown");
	const bool join = rule != "native_grouping_sets";
	CAPTURE(rule);
	DuckDB db(nullptr);
	Connection con(db);
	if (join) {
		NativeAggregateTables(con);
	}
	con.BeginTransaction();
	Parser parser(*con.context);
	if (rule == "single_side_aggregate_pushdown") {
		parser.ParseQuery(
		    "SELECT d.k,sum(f.v) FROM native_fact f JOIN native_dim d ON f.k=d.k GROUP BY d.k UNION ALL "
		    "SELECT d.k,sum(f.v) FROM native_dim d JOIN native_fact f ON d.k=f.k WHERE f.v>0 GROUP BY d.k");
	} else if (join) {
		parser.ParseQuery("SELECT d.k,sum(f.v) FROM native_fact f JOIN native_dim d ON f.k=d.k GROUP BY d.k UNION ALL "
		                  "SELECT d.k,sum(f.v) FROM native_dim d JOIN native_fact f ON d.k=f.k GROUP BY d.k");
	} else {
		parser.ParseQuery("SELECT i, count(*) FROM range(10) t(i) GROUP BY GROUPING SETS ((i),()) UNION ALL "
		                  "SELECT i, count(*) FROM range(10) t(i) GROUP BY GROUPING SETS ((i),(),())");
	}
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto inputs = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root));
	REQUIRE(inputs.size() == 2);
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	vector<RuleId> rules;
	for (idx_t i = 0; i < registry.GetRuleCount(); i++) {
		if (registry.GetRuleName(RuleId(i)) == rule) {
			rules.emplace_back(i);
		}
	}
	REQUIRE(rules.size() == 1);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	for (idx_t stage = 0; stage < 2; stage++) {
		search.GetMemoSearch().Prepare(stage);
		for (auto input : inputs) {
			auto projection = memo.GetRepresentativeExpressionId(input);
			auto head = memo.GetRepresentativeExpressionId(memo.GetChildGroups(projection).at(0));
			REQUIRE(search.ApplyRule(head, rules.front()) == NativeRuleResult::COMPLETED);
		}
		REQUIRE(search.GetRuleTriggers().size() == 2);
		REQUIRE(search.GetCandidateRecords().size() == 2);
	}
	con.Rollback();
}

TEST_CASE("CBO reuses completed TopN bindings across stages without merging different orders",
          "[cbo][cbo_topn_binding]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("(SELECT i FROM range(50) t(i) ORDER BY i LIMIT 3) UNION ALL "
	                  "(SELECT i FROM range(50) t(i) ORDER BY i DESC LIMIT 3 OFFSET 2)");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto inputs = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root));
	REQUIRE(inputs.size() == 2);
	NativeRuleRegistry registry;
	RegisterNativeTopNRules(registry);
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	for (idx_t stage = 0; stage < 2; stage++) {
		search.GetMemoSearch().Prepare(stage);
		for (auto input : inputs) {
			auto head = memo.GetRepresentativeExpressionId(input);
			REQUIRE(search.ApplyRule(head, RuleId(0)) == NativeRuleResult::COMPLETED);
		}
		REQUIRE(search.GetRuleTriggers().size() == 2);
		REQUIRE(search.GetCandidateRecords().size() == 2);
	}
	con.Rollback();
}

TEST_CASE("CBO late fetch pairs a narrow selection with a payload scan of the same table", "[cbo][cbo_late_fetch]") {
	DuckDB db(nullptr);
	Connection con(db);
	const bool ordered = GENERATE(false, true);
	const bool disabled = GENERATE(false, true);
	CAPTURE(ordered, disabled);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET late_materialization_max_rows=10;"
	                          "CREATE TABLE t AS SELECT i, if(i=3,NULL,i::VARCHAR) s FROM range(9) r(i)"));
	if (disabled) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='late_materialization'"));
	}
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(string("SELECT i,s FROM t WHERE i>=1 ") + (ordered ? "ORDER BY i DESC " : "") +
	                  "LIMIT 3 OFFSET 2");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	NativeRuleRegistry registry;
	RegisterNativeTopNRules(registry);
	RegisterNativeLimitRules(registry);
	SearchBudget budget(*con.context, 300000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto status = SchedulerResult::BUDGET_EXHAUSTED;
	for (idx_t i = 0; i < 1024 && status != SchedulerResult::COMPLETED; i++) {
		SearchBudget::WorkScope slice(budget, 7, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		status = search.Explore(root);
	}
	REQUIRE(status == SchedulerResult::COMPLETED);
	idx_t fetched = 0;
	REQUIRE_NO_FAIL(con.Query("PRAGMA disable_optimizer"));
	for (auto id : memo.GetLogicalGroupExpressions(root)) {
		if (!memo.GetAuxiliarySource(id).IsValid()) {
			continue;
		}
		fetched++;
		auto plan = memo.ExtractLogicalPlan(id, *planner.binder, budget);
		auto &join = plan->children.at(0)->children.at(0)->Cast<LogicalComparisonJoin>();
		REQUIRE(join.join_type == JoinType::SEMI);
		auto &payload = join.children.at(0)->Cast<LogicalGet>();
		reference<LogicalOperator> current = *join.children.at(1);
		while (!current.get().children.empty()) {
			current = *current.get().children.front();
		}
		auto &keys = current.get().Cast<LogicalGet>();
		CHECK(keys.GetTable().get() == payload.GetTable().get());
		CHECK(keys.GetColumnIds().size() < payload.GetColumnIds().size());
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 3);
		for (idx_t row = 0; row < 3; row++) {
			auto expected = ordered ? 6 - row : 3 + row;
			CHECK(result->Collection().GetValue(0, row) == Value::BIGINT(expected));
			CHECK(Value::NotDistinctFrom(result->Collection().GetValue(1, row),
			                             expected == 3 ? Value(LogicalType::VARCHAR) : Value(to_string(expected))));
		}
	}
	CHECK(fetched == (disabled ? 0 : 1));
	con.Rollback();
}

TEST_CASE("CBO resumes TopN legality through projected order inputs", "[cbo][cbo_topn_legal_resume]") {
	const string last = GENERATE("v", "random()", "CAST(v AS TINYINT)", "__internal_barrier(v)");
	CAPTURE(last);
	DuckDB db(nullptr);
	Connection con(db);
	NativeAggregateTables(con);
	const auto sql = "SELECT * FROM (SELECT k,v,k,v,k,v,k,v," + last +
	                 " AS x FROM (SELECT k,v FROM native_fact ORDER BY k DESC) q) p LIMIT 2 OFFSET 1";
	auto run = [&](idx_t allowance) {
		CAPTURE(allowance);
		con.BeginTransaction();
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Optimizer optimizer(*planner.binder, *con.context);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		NativeRuleRegistry registry;
		RegisterNativeTopNRules(registry);
		SearchBudget budget(*con.context, 100000);
		NativeRuleSearch search(optimizer, memo, budget, registry);
		auto &jobs = search.GetMemoSearch();
		jobs.Prepare(0, jobs.SelectExplorationRules(vector<RuleId> {RuleId(0)}));
		SearchScheduler scheduler(budget);
		jobs.ScheduleExploration(scheduler, root);
		const auto revision = memo.GetRevision();
		auto result = SchedulerResult::BUDGET_EXHAUSTED;
		for (idx_t i = 0; i < 2048 && result != SchedulerResult::COMPLETED; i++) {
			SearchBudget::WorkScope slice(budget, allowance, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			result = scheduler.ExecuteTasks();
			if (search.GetCandidateRecords().empty()) {
				CHECK(memo.GetRevision() == revision);
			}
		}
		REQUIRE(result == SchedulerResult::COMPLETED);
		REQUIRE(search.GetCandidateRecords().size() == idx_t(last == "v"));
		const auto work = budget.GetConsumedWork(SearchWork::GENERATE);
		string plan;
		if (last == "v") {
			auto &record = search.GetCandidateRecords().front();
			auto tree = memo.ExtractLogicalPlan(record.insertion.expression, *planner.binder, budget);
			plan = tree->ToString();
			reference<const LogicalOperator> node(*tree);
			while (node.get().type == LogicalOperatorType::LOGICAL_PROJECTION) {
				node = *node.get().children.at(0);
			}
			REQUIRE(node.get().type == LogicalOperatorType::LOGICAL_TOP_N);
			auto &topn = node.get().Cast<LogicalTopN>();
			CHECK(topn.limit == 2);
			CHECK(topn.offset == 1);
			REQUIRE(topn.orders.size() == 1);
			CHECK(topn.orders.front().type == OrderType::DESCENDING);
		}
		con.Rollback();
		return make_pair(work, plan);
	};
	auto expected = run(100000);
	CHECK(run(1) == expected);
	CHECK(run(7) == expected);
}

TEST_CASE("CBO frozen rewrites finish fragment copy and capture across short scheduler slices",
          "[cbo][cbo_native_rules][cbo_frozen_rewrite_resume]") {
	const bool topn = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	NativeAggregateTables(con);
	auto run = [&](idx_t allowance) {
		con.BeginTransaction();
		NativeAggregateInput input;
		NativeRuleRegistry registry;
		if (topn) {
			Parser parser(*con.context);
			parser.ParseQuery("SELECT v FROM (SELECT k,v FROM native_fact ORDER BY k DESC) q LIMIT 2 OFFSET 1");
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			input = {planner.binder, std::move(planner.plan)};
			input.plan->ResolveOperatorTypes();
			RegisterNativeTopNRules(registry);
		} else {
			input = BindNativeAggregate(con, "sum(f.v)");
			RegisterNativeAggregateRules(registry);
		}
		Optimizer optimizer(*input.binder, *con.context);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(input.plan));
		SearchBudget budget(*con.context, 100000);
		NativeRuleSearch search(optimizer, memo, budget, registry);
		auto &jobs = search.GetMemoSearch();
		jobs.Prepare(0, jobs.SelectExplorationRules(vector<RuleId> {RuleId(0)}));
		SearchScheduler scheduler(budget);
		jobs.ScheduleExploration(scheduler, root);
		auto revision = memo.GetRevision();
		if (allowance) {
			idx_t pauses = 0;
			for (; pauses < 512; pauses++) {
				SearchBudget::WorkScope slice(budget, allowance, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
				if (scheduler.ExecuteTasks() == SchedulerResult::COMPLETED) {
					break;
				}
				if (search.GetCandidateRecords().empty()) {
					CHECK(memo.GetRevision() == revision);
				}
			}
			CAPTURE(topn, allowance);
			REQUIRE(pauses > 1);
			REQUIRE(pauses < 512);
		} else {
			REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
		}
		REQUIRE(search.GetCandidateRecords().size() == 1);
		auto &record = search.GetCandidateRecords().front();
		auto plan = memo.ExtractLogicalPlan(record.insertion.expression, *input.binder, budget);
		auto result = make_pair(plan->ToString(), record.output_mapping);
		con.Rollback();
		return result;
	};
	auto expected = run(0);
	CHECK(run(16) == expected);
	CHECK(run(12) == expected);
}

TEST_CASE("CBO prunes scan columns after simplifying conjuncts", "[cbo][cbo_scan_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE facts AS SELECT i, i%3 AS k, nullif(i%3,0) AS n FROM range(30) t(i)"));
	auto check = [&](string predicate, idx_t columns, string disabled = "") {
		CAPTURE(predicate, disabled);
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='" + disabled + "'"));
		con.BeginTransaction();
		Parser parser(*con.context);
		parser.ParseQuery("SELECT count(*) FROM facts WHERE i > 5 AND " + predicate);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Optimizer optimizer(*planner.binder, *con.context);
		SearchBudget budget(*con.context, 300000);
		auto plan = NativeRuleAdapter::NormalizeInput(optimizer, std::move(planner.plan), budget);
		reference<LogicalOperator> current = *plan;
		while (current.get().children.size() == 1) {
			current = *current.get().children.front();
		}
		auto &scan = current.get().Cast<LogicalGet>();
		CHECK(scan.GetColumnIds().size() == columns);
		con.Rollback();
	};
	check("k >= 0", 1);
	check("n >= 0", 2);
	check("k > 0", 2);
	check("k >= 0", 2, "statistics_propagation");
	check("k >= 0", 2, "unused_columns");
}

TEST_CASE("CBO drops a proven redundant count payload before freezing inputs", "[cbo][cbo_count_payload]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE facts(k INT, id INT NOT NULL, v INT); "
	                          "INSERT INTO facts VALUES (1,10,5),(1,20,NULL),(2,30,7); "
	                          "CREATE TABLE dims(k INT); INSERT INTO dims VALUES (1),(1),(3)"));
	auto check = [&](string aggregates, bool pruned, string join = "JOIN", string disabled = "") {
		CAPTURE(aggregates, join, disabled);
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='" + disabled + "'"));
		con.BeginTransaction();
		Parser parser(*con.context);
		if (join.empty()) {
			parser.ParseQuery("SELECT " + aggregates + " FROM facts f WHERE f.k = 1");
		} else {
			parser.ParseQuery("SELECT d.k," + aggregates + " FROM dims d " + join + " facts f ON d.k=f.k GROUP BY d.k");
		}
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Optimizer optimizer(*planner.binder, *con.context);
		SearchBudget budget(*con.context, 300000);
		auto plan = NativeRuleAdapter::NormalizeInput(optimizer, std::move(planner.plan), budget);
		auto &aggregate = plan->children.at(0)->Cast<LogicalAggregate>();
		auto &count = aggregate.expressions.at(0)->Cast<BoundAggregateExpression>();
		CHECK(count.GetChildren().empty() == pruned);
		if (pruned) {
			auto &scan = aggregate.children.at(0)->children.at(join.empty() ? 0 : 1)->Cast<LogicalGet>();
			CHECK(scan.GetColumnIds().size() == 2);
		}
		con.Rollback();
	};
	check("count(f.id) FILTER (WHERE f.k > 0),sum(f.v)", true, "");
	check("count(f.v),sum(f.id)", false, "");
	check("count(DISTINCT f.id),sum(f.v)", false, "");
	check("count(f.id),sum(f.id)", false, "");
	check("count(f.id),sum(f.v)", false, "", "statistics_propagation");
	check("count(f.id),sum(f.v)", false, "", "unused_columns");
	check("count(f.id),sum(f.v)", true);
	check("count(f.v),sum(f.id)", false);
	check("count(DISTINCT f.id),sum(f.v)", false);
	check("count(f.id)", false);
	check("count(f.id),sum(f.v)", false, "LEFT JOIN");
	check("count(f.id),sum(f.v)", false, "JOIN", "unused_columns");
	check("count(f.id),sum(f.v)", false, "JOIN", "statistics_propagation");
}

TEST_CASE("CBO keeps conditional partial aggregation and filtered sums in competition", "[cbo][cbo_case_join]") {
	DuckDB db(nullptr);
	Connection con(db);
	NativeAggregateTables(con);
	auto disabled = GENERATE(string(""), string("case_to_filter_aggregate"), string("partial_aggregate_pushdown"));
	CAPTURE(disabled);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='" + disabled + "'"));
	con.BeginTransaction();
	auto input = BindNativeAggregate(con, "sum(CASE WHEN f.v>10 THEN f.v ELSE 0 END), "
	                                      "sum(CASE WHEN f.v<20 THEN f.v ELSE 0 END)");
	Optimizer optimizer(*input.binder, *con.context);
	SearchBudget budget(*con.context, 300000);
	input.plan = NativeRuleAdapter::NormalizeInput(optimizer, std::move(input.plan), budget);
	if (disabled == "partial_aggregate_pushdown") {
		REQUIRE(input.plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
		auto &aggregate = *input.plan->children.at(0);
		REQUIRE(aggregate.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);
		CHECK(aggregate.expressions.at(0)->Cast<BoundAggregateExpression>().GetFilter());
		con.Rollback();
		return;
	}
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	auto original = memo.GetRepresentativeExpressionId(root);
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	bool partial = false;
	bool filtered = false;
	for (auto &record : search.GetCandidateRecords()) {
		if (record.source != original) {
			continue;
		}
		auto &name = registry.GetRuleName(record.rule);
		if (name != "single_side_aggregate_pushdown" && name != "conditional_join_aggregate_filter") {
			continue;
		}
		CAPTURE(name);
		partial |= name == "single_side_aggregate_pushdown";
		filtered |= name == "conditional_join_aggregate_filter";
		auto plan = memo.ExtractLogicalPlan(record.insertion.expression, *input.binder, budget);
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->RowCount() == 2);
		auto &rows = result->Collection();
		CHECK(rows.GetValue(0, 0) != rows.GetValue(0, 1));
		for (idx_t row = 0; row < 2; row++) {
			REQUIRE_FALSE(rows.GetValue(0, row).IsNull());
			const bool first = rows.GetValue(0, row) == Value::INTEGER(1);
			REQUIRE((first || rows.GetValue(0, row) == Value::INTEGER(2)));
			CHECK(rows.GetValue(1, row) == Value::HUGEINT(first ? 40 : 0));
			CHECK(rows.GetValue(2, row) == Value::HUGEINT(first ? 20 : 0));
		}
	}
	CHECK(partial);
	CHECK(filtered == disabled.empty());
	auto revision = memo.GetRevision();
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	CHECK(memo.GetRevision() == revision);
	con.Rollback();
}

TEST_CASE("CBO registered aggregate alternatives converge and execute with original scans",
          "[cbo][cbo_native_rules][cbo_double_eager]") {
	DuckDB db(nullptr);
	Connection con(db);
	NativeAggregateTables(con);
	con.BeginTransaction();
	auto input = BindNativeAggregate(con, "sum(f.v)");
	Optimizer optimizer(*input.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	auto original = memo.GetLogicalGroupExpressions(root)[0];
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 20000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 3);
	REQUIRE(memo.GetLogicalGroupExpressions(root)[0] == original);
	REQUIRE(search.GetCandidateRecords().size() == 2);
	idx_t scans = 0;
	for (idx_t e = 0; e < memo.GetExpressionCount(); e++) {
		if (!memo.IsLogicalExpression(GroupExpressionId(e))) {
			continue;
		}
		scans += memo.GetOperatorSnapshot(GroupExpressionId(e)).GetOperator().type == LogicalOperatorType::LOGICAL_GET;
	}
	REQUIRE(scans == 2);
	auto version = memo.GetVersion();
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	REQUIRE(memo.GetVersion() == version);
	REQUIRE(search.GetCandidateRecords().size() == 2);
	unordered_set<string> rules;
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='partial_aggregate_pushdown'"));
	for (auto &record : search.GetCandidateRecords()) {
		rules.insert(registry.GetRuleName(record.rule));
		auto selected = memo.ExtractLogicalPlan(record.insertion.expression, *input.binder, budget);
		auto types = selected->types;
		auto bindings = selected->GetColumnBindings();
		vector<BoundOrderByNode> orders;
		orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
		                    make_uniq<BoundColumnRefExpression>(types[0], bindings[0]));
		auto sorted = make_uniq<LogicalOrder>(std::move(orders));
		sorted->children.push_back(std::move(selected));
		sorted->ResolveOperatorTypes();
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(sorted)));
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->GetTypes() == types);
		REQUIRE(CHECK_COLUMN(result, 0, {1, 2}));
		REQUIRE(Value::NotDistinctFrom(result->Collection().GetValue(1, 0), Value::HUGEINT(60)));
		REQUIRE(result->Collection().GetValue(1, 1).IsNull());
	}
	CHECK(rules.count("single_side_aggregate_pushdown") == 1);
	CHECK(rules.count("double_eager_aggregate_pushdown") == 1);
	con.Rollback();
}

TEST_CASE("CBO generates partial aggregates through safe projection chains",
          "[cbo][cbo_native_rules][cbo_aggregate_projection_chain]") {
	DuckDB db(nullptr);
	Connection con(db);
	NativeAggregateTables(con);
	const auto scenario = GENERATE(0, 1, 2, 3, 4, 5, 6, 7, 8);
	CAPTURE(scenario);
	if (scenario == 3) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='partial_aggregate_pushdown'"));
	}
	if (scenario >= 6) {
		REQUIRE_NO_FAIL(con.Query("INSERT INTO native_fact VALUES (300, 10, '10')"));
		if (scenario == 7) {
			REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='filter_pushdown'"));
		}
	}
	con.BeginTransaction();
	Parser parser(*con.context);
	const string measure = scenario == 1 ? "random()" : scenario == 2 ? "CAST(f.s AS DOUBLE)" : "f.v::DOUBLE";
	// MAX is order independent. Combining partial DOUBLE sums can change the result.
	const string aggregate = scenario == 5 ? "sum" : "max";
	const string argument = scenario == 4 ? "m+m" : "m";
	if (scenario >= 6) {
		const string source = scenario == 8 ? "fk" : "v";
		parser.ParseQuery("SELECT k, fk, max(" + source +
		                  ") FROM (SELECT k, fk, v*2.0 AS v FROM "
		                  "(SELECT d.k, f.k::TINYINT AS fk, f.v::DOUBLE AS v FROM native_fact f JOIN native_dim d ON "
		                  "f.k=d.k WHERE f.k>0) x) y GROUP BY k, fk");
	} else {
		parser.ParseQuery("SELECT k," + aggregate + "(" + argument +
		                  ") FROM (SELECT k, v*2.0 AS m FROM (SELECT d.k AS k," + measure +
		                  " AS v FROM native_fact f JOIN native_dim d ON f.k=d.k) x) y GROUP BY k");
	}
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan->children.at(0));
	plan->ResolveOperatorTypes();
	REQUIRE(plan->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);
	REQUIRE(plan->children.at(0)->type == LogicalOperatorType::LOGICAL_PROJECTION);
	REQUIRE(plan->children.at(0)->children.at(0)->type == LogicalOperatorType::LOGICAL_PROJECTION);
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto original = memo.GetRepresentativeExpressionId(root);
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	auto version = memo.GetVersion();
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	CHECK(memo.GetVersion() == version);
	unordered_set<string> rules;
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='partial_aggregate_pushdown'"));
	for (auto &record : search.GetCandidateRecords()) {
		auto &name = registry.GetRuleName(record.rule);
		if (record.source != original ||
		    (name != "single_side_aggregate_pushdown" && name != "double_eager_aggregate_pushdown")) {
			continue;
		}
		rules.insert(name);
		auto selected = memo.ExtractLogicalPlan(record.insertion.expression, *planner.binder, budget);
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(selected)));
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->RowCount() == 2);
		auto &rows = result->Collection();
		auto first = rows.GetValue(0, 0) == Value::INTEGER(1) ? 0 : 1;
		CHECK(rows.GetValue(scenario >= 6 ? 2 : 1, first) == Value::DOUBLE(40));
		CHECK(rows.GetValue(scenario >= 6 ? 2 : 1, 1 - first).IsNull());
	}
	CHECK(rules.size() == (scenario == 0 ? 2 : scenario == 6 ? 1 : 0));
	con.Rollback();
}

TEST_CASE("CBO domain rules reject unusable keys before binding either input",
          "[cbo][cbo_native_rules][cbo_rule_promise][cbo_domain_keys]") {
	DuckDB db(nullptr);
	Connection con(db);
	NativeAggregateTables(con);
	con.BeginTransaction();
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	RegisterNativeFilteringJoinRules(registry);
	auto check = [&](const string &condition, bool eligible) {
		CAPTURE(condition);
		auto input = BindNativeAggregate(con, "sum(f.v)", condition);
		auto &join = *input.plan->children.at(0);
		REQUIRE(join.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
		idx_t checked = 0;
		for (idx_t i = 0; i < registry.GetRuleCount(); i++) {
			auto &rule = registry.GetExplorationRule(RuleId(i));
			if (!rule.option || *rule.option != OptimizerType::DUPLICATE_ELIMINATED_DOMAIN) {
				continue;
			}
			CAPTURE(rule.name);
			REQUIRE(rule.root_predicate != nullptr);
			CHECK(rule.root_predicate(join) == eligible);
			checked++;
		}
		CHECK(checked > 0);
	};
	check("f.k=d.k", true);
	check("f.k IS NOT DISTINCT FROM d.k", true);
	check("f.k IS DISTINCT FROM d.k", false);
	check("f.k>=d.k", false);
	check("f.k%7=d.k", false);
	check("f.k=d.k%7", false);
	check("f.k=d.k::BIGINT", false);
	con.Rollback();
}

TEST_CASE("CBO aggregate promise rejects ordered input and DISTINCT before enumerating bindings",
          "[cbo][cbo_native_rules][cbo_rule_promise]") {
	DuckDB db(nullptr);
	Connection con(db);
	NativeAggregateTables(con);
	con.BeginTransaction();
	const bool ordered = GENERATE(false, true);
	auto input = BindNativeAggregate(con, ordered ? "sum(f.v)" : "sum(DISTINCT f.v)");
	input.plan->Cast<LogicalAggregate>().preserve_input_order = ordered;
	Optimizer optimizer(*input.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 0);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.ApplyRule(memo.GetLogicalGroupExpressions(root)[0], RuleId(0)) == NativeRuleResult::COMPLETED);
	REQUIRE(budget.GetConsumedWork() == 0);
	REQUIRE_FALSE(budget.IsExhausted());
	REQUIRE(search.GetRuleTriggers().empty());
	REQUIRE(search.GetCandidateRecords().empty());
	con.Rollback();
}

TEST_CASE("CBO aggregate root eligibility is checked per expression before scheduling transformations",
          "[cbo][cbo_native_rules][cbo_rule_promise]") {
	const bool ordered_first = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	NativeAggregateTables(con);
	con.BeginTransaction();
	auto input = BindNativeAggregate(con, "sum(f.v)");
	Optimizer optimizer(*input.binder, *con.context);
	Memo memo;
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto &jobs = search.GetMemoSearch();
	jobs.Prepare(0, jobs.SelectExplorationRules(vector<RuleId> {RuleId(0)}));
	for (auto ordered : {ordered_first, !ordered_first}) {
		auto plan = BindNativeAggregate(con, ordered ? "max(f.v)" : "sum(f.v)");
		plan.plan->Cast<LogicalAggregate>().preserve_input_order = ordered;
		auto root = memo.InsertLogicalPlan(std::move(plan.plan));
		auto head = memo.GetRepresentativeExpressionId(root);
		vector<SearchEvent> events;
		SearchScheduler scheduler(budget, 100000, events);
		jobs.ScheduleExploration(scheduler, root);
		REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
		idx_t transformations = 0;
		for (auto &event : events) {
			transformations += event.type == SearchEventType::CREATED && event.key.type == SearchTaskType::TRANSFORM &&
			                   event.key.object == head.index && event.key.request == 0;
		}
		CHECK(transformations == (ordered ? 0 : 1));
	}
	con.Rollback();
}

TEST_CASE("CBO exports same-side filtered states before an inner join", "[cbo][cbo_native_rules][cbo_filtered_state]") {
	DuckDB db(nullptr);
	Connection con(db);
	NativeAggregateTables(con);
	con.BeginTransaction();
	auto input = BindNativeAggregate(con, "sum(f.v) FILTER (WHERE f.k=1), count(*) FILTER (WHERE f.v>10), "
	                                      "sum(f.v) FILTER (WHERE f.v<0)");
	auto &join = input.plan->children.at(0)->Cast<LogicalComparisonJoin>();
	join.left_projection_map = {ProjectionIndex(1), ProjectionIndex(0)};
	input.plan->ResolveOperatorTypes();
	Optimizer optimizer(*input.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 20000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.ApplyRule(memo.GetRepresentativeExpressionId(root), RuleId(0)) == NativeRuleResult::COMPLETED);
	REQUIRE(search.GetCandidateRecords().size() == 1);
	auto plan =
	    memo.ExtractLogicalPlan(search.GetCandidateRecords().front().insertion.expression, *input.binder, budget);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='partial_aggregate_pushdown'"));
	auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->RowCount() == 2);
	auto &rows = result->Collection();
	auto first = rows.GetValue(0, 0) == Value::INTEGER(1) ? 0 : 1;
	CHECK(rows.GetValue(1, first) == Value::HUGEINT(60));
	CHECK(rows.GetValue(1, 1 - first).IsNull());
	CHECK(rows.GetValue(2, first) == Value::BIGINT(2));
	CHECK(rows.GetValue(2, 1 - first) == Value::BIGINT(0));
	CHECK(rows.GetValue(3, 0).IsNull());
	CHECK(rows.GetValue(3, 1).IsNull());
	con.Rollback();
}

TEST_CASE("CBO single-side aggregate pushdown preserves semantic barriers", "[cbo][cbo_native_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	NativeAggregateTables(con);
	con.BeginTransaction();
	for (const auto &expression : {"sum(DISTINCT f.v)", "sum(f.v) FILTER (WHERE d.k=1)",
	                               "sum(f.v) FILTER (WHERE f.k=d.k)", "sum(f.v) FILTER (WHERE CAST(f.s AS INTEGER)>1)",
	                               "sum(f.v) FILTER (WHERE random()>0.5)", "avg(f.v) FILTER (WHERE f.k=1)",
	                               "list(f.v ORDER BY f.v)", "sum(f.v+random())", "sum(CAST(f.s AS INTEGER))"}) {
		INFO(expression);
		auto input = BindNativeAggregate(con, expression);
		Optimizer optimizer(*input.binder, *con.context);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(input.plan));
		NativeRuleRegistry registry;
		RegisterNativeAggregateRules(registry);
		SearchBudget budget(*con.context, 20000);
		NativeRuleSearch search(optimizer, memo, budget, registry);
		REQUIRE(search.ApplyRule(memo.GetLogicalGroupExpressions(root)[0], RuleId(0)) == NativeRuleResult::COMPLETED);
		REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 1);
		REQUIRE(search.GetCandidateRecords().empty());
	}
	con.Rollback();
}

TEST_CASE("CBO single-side aggregate pushdown obeys its native disabled option at zero quota",
          "[cbo][cbo_native_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	NativeAggregateTables(con);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='partial_aggregate_pushdown'"));
	con.BeginTransaction();
	auto input = BindNativeAggregate(con, "sum(f.v)");
	Optimizer optimizer(*input.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 0);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.ApplyRule(memo.GetLogicalGroupExpressions(root)[0], RuleId(0)) == NativeRuleResult::COMPLETED);
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 1);
	REQUIRE(search.GetCandidateRecords().empty());
	REQUIRE(budget.GetConsumedWork() == 0);
	con.Rollback();
}

TEST_CASE("CBO aggregate rules preserve correlated expression scope", "[cbo][cbo_native_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	NativeAggregateTables(con);
	con.BeginTransaction();
	auto input = BindNativeAggregate(con, "sum(f.v)");
	auto &argument = input.plan->expressions[0]->Cast<BoundAggregateExpression>().GetChildrenMutable()[0];
	auto &ref = argument->Cast<BoundColumnRefExpression>();
	argument = make_uniq<BoundColumnRefExpression>(ref.GetReturnType(), ref.Binding(), 1);
	Optimizer optimizer(*input.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 20000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	REQUIRE(search.GetCandidateRecords().empty());
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 1);
	auto copy = memo.CopyRepresentativePlan(root);
	REQUIRE(copy->expressions[0]
	            ->Cast<BoundAggregateExpression>()
	            .GetChildren()[0]
	            ->Cast<BoundColumnRefExpression>()
	            .Depth() == 1);
	con.Rollback();
}

TEST_CASE("CBO aggregate generation does not expose overflow from rows discarded by the join",
          "[cbo][cbo_native_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE native_fact(k INTEGER,v HUGEINT); "
	              "INSERT INTO native_fact VALUES (1,1),(99,'170141183460469231731687303715884105727'),(99,1)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE native_dim(k INTEGER); INSERT INTO native_dim VALUES (1)"));
	auto expected = con.Query("SELECT d.k,sum(f.v) FROM native_fact f JOIN native_dim d ON f.k=d.k GROUP BY d.k");
	REQUIRE_NO_FAIL(*expected);
	REQUIRE(expected->Collection().GetValue(1, 0) == Value::HUGEINT(1));
	con.BeginTransaction();
	auto input = BindNativeAggregate(con, "sum(f.v)");
	SECTION("declared fallible aggregate") {
	}
	SECTION("the upper input already has a no-error proof") {
		input.plan->expressions[0]->Cast<BoundAggregateExpression>().FunctionMutable().SetErrorMode(
		    FunctionErrors::CANNOT_ERROR);
	}
	Optimizer optimizer(*input.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 20000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	CHECK(search.GetCandidateRecords().empty());
	if (!search.GetCandidateRecords().empty()) {
		auto selected =
		    memo.ExtractLogicalPlan(search.GetCandidateRecords()[0].insertion.expression, *input.binder, budget);
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(selected)));
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().GetValue(1, 0) == Value::HUGEINT(1));
	}
	con.Rollback();
}

TEST_CASE("CBO aggregate generation preserves inequality and null-safe join predicates", "[cbo][cbo_native_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	NativeAggregateTables(con);
	REQUIRE_NO_FAIL(con.Query("INSERT INTO native_fact VALUES (NULL,7,'7')"));
	string condition;
	SECTION("inequality") {
		condition = "f.k<d.k";
	}
	SECTION("null-safe equality") {
		condition = "f.k IS NOT DISTINCT FROM d.k";
	}
	auto sql = "SELECT d.k,sum(f.v) FROM native_fact f JOIN native_dim d ON " + condition + " GROUP BY d.k ORDER BY 1";
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	con.BeginTransaction();
	auto input = BindNativeAggregate(con, "sum(f.v)", condition);
	Optimizer optimizer(*input.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 20000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	CHECK(search.GetCandidateRecords().empty());
	if (!search.GetCandidateRecords().empty()) {
		auto selected =
		    memo.ExtractLogicalPlan(search.GetCandidateRecords()[0].insertion.expression, *input.binder, budget);
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='partial_aggregate_pushdown'"));
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(selected)));
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == expected->Collection().Count());
	}
	con.Rollback();
}

TEST_CASE("CBO native row-number scan proof preserves values and rejects ordinary schema changes",
          "[cbo][cbo_row_number_proof]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query(
	    "CREATE TABLE rn_proof(i BIGINT,s VARCHAR); INSERT INTO rn_proof VALUES (5,'x'),(NULL,'y'),(8,NULL)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT s,i,row_number() OVER () FROM rn_proof");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan);
	while (plan->type != LogicalOperatorType::LOGICAL_WINDOW) {
		REQUIRE(plan->children.size() == 1);
		auto child = std::move(plan->children[0]);
		plan = std::move(child);
	}
	plan->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto window = memo.GetRepresentativeExpressionId(root);
	auto get = memo.GetRepresentativeExpressionId(memo.GetChildGroups(window)[0]);
	auto version = memo.GetVersion();
	auto expression_count = memo.GetExpressionCount();
	SECTION("approved bounded native rewrite executes with the original output layout") {
		auto candidate =
		    NativeCandidatePlan::CreateRowNumberScan(memo, window, get, planner.binder->GenerateTableIndex());
		REQUIRE(candidate);
		REQUIRE(candidate->GetExpressionCount() == 2);
		idx_t checks = 0;
		idx_t before_insert = 0;
		auto result = memo.InsertEquivalentPlan(
		    root, std::move(*candidate), {},
		    [&]() {
			    if (!before_insert) {
				    before_insert = checks;
			    }
			    return true;
		    },
		    [&]() { checks++; });
		REQUIRE(result);
		CHECK(before_insert <= 6);
		SearchBudget budget(*con.context, 0);
		auto selected = memo.ExtractLogicalPlan(result->expression, *planner.binder, budget);
		REQUIRE(selected->type == LogicalOperatorType::LOGICAL_PROJECTION);
		REQUIRE(selected->children[0]->type == LogicalOperatorType::LOGICAL_GET);
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(selected)));
		REQUIRE_NO_FAIL(*actual);
		const auto &source_types = memo.GetOperatorSnapshot(window).GetOperator().types;
		const idx_t integers = source_types[0] == LogicalType::BIGINT ? 0 : 1;
		REQUIRE(CHECK_COLUMN(actual, integers, {5, Value(), 8}));
		REQUIRE(CHECK_COLUMN(actual, 1 - integers, {"x", "y", Value()}));
		REQUIRE(CHECK_COLUMN(actual, 2, {1, 2, 3}));
	}
	SECTION("an output mapping cannot exchange two BIGINT columns") {
		auto candidate =
		    NativeCandidatePlan::CreateRowNumberScan(memo, window, get, planner.binder->GenerateTableIndex());
		REQUIRE(candidate);
		const auto &types = memo.GetOperatorSnapshot(window).GetOperator().types;
		REQUIRE(types.size() == 3);
		const idx_t integer = types[0] == LogicalType::BIGINT ? 0 : 1;
		REQUIRE(types[integer] == types[2]);
		vector<idx_t> mapping {0, 1, 2};
		std::swap(mapping[integer], mapping[2]);
		CHECK_THROWS_WITH(memo.InsertEquivalentPlan(root, std::move(*candidate), std::move(mapping)),
		                  Catch::Contains("output mapping"));
		CHECK(memo.GetVersion() == version);
		CHECK(memo.GetExpressionCount() == expression_count);
	}
	SECTION("partial insertion rolls back source occurrence and layout changes") {
		auto candidate =
		    NativeCandidatePlan::CreateRowNumberScan(memo, window, get, planner.binder->GenerateTableIndex());
		REQUIRE(candidate);
		idx_t calls = 0;
		REQUIRE_FALSE(memo.InsertEquivalentPlan(root, std::move(*candidate), {}, [&]() { return calls++ == 0; }));
		REQUIRE(calls == 2);
		REQUIRE(memo.GetVersion() == version);
		REQUIRE(memo.GetExpressionCount() == expression_count);
	}
	SECTION("the proof cannot be transferred to another Memo") {
		auto candidate =
		    NativeCandidatePlan::CreateRowNumberScan(memo, window, get, planner.binder->GenerateTableIndex());
		REQUIRE(candidate);
		Memo other;
		auto target = other.InsertLogicalPlan(memo.CopyRepresentativePlan(root));
		auto other_version = other.GetVersion();
		REQUIRE_THROWS_WITH(other.InsertEquivalentPlan(target, std::move(*candidate)),
		                    Catch::Contains("different Memo"));
		REQUIRE(other.GetVersion() == other_version);
	}
	SECTION("the proof cannot be reused after a provisional window is rolled back") {
		auto scan_group = memo.GetChildGroups(window)[0];
		auto make_window = [&](TableIndex index) {
			auto node = memo.GetOperatorSnapshot(window).CopyOperatorWithoutChildren();
			node->Cast<LogicalWindow>().window_index = index;
			node->children.push_back(memo.CopyRepresentativePlan(scan_group));
			node->ResolveOperatorTypes();
			return node;
		};
		auto temporary_index = planner.binder->GenerateTableIndex();
		auto temporary_group = GroupId(memo.GetGroupCount());
		auto temporary_expression = GroupExpressionId(memo.GetExpressionCount());
		NativeCandidatePlan provisional;
		auto node =
		    provisional.AddExpression(NativeOperatorSnapshot::CaptureOperator(make_window(temporary_index)).snapshot,
		                              {NativeCandidateInput::ExistingGroup(scan_group)});
		auto filter = make_uniq<LogicalFilter>();
		filter->children.push_back(make_window(temporary_index));
		filter->ResolveOperatorTypes();
		provisional.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(filter)).snapshot,
		                          {NativeCandidateInput::NewExpression(node)});
		optional<NativeCandidatePlan> stale;
		idx_t inserts = 0;
		REQUIRE_FALSE(memo.InsertEquivalentPlan(root, std::move(provisional), {}, [&]() {
			if (++inserts == 1) {
				return true;
			}
			REQUIRE(memo.GetRepresentativeExpressionId(temporary_group) == temporary_expression);
			stale = NativeCandidatePlan::CreateRowNumberScan(memo, temporary_expression, get,
			                                                 planner.binder->GenerateTableIndex());
			REQUIRE(stale);
			return false;
		}));
		REQUIRE(inserts == 2);
		REQUIRE(memo.GetVersion() == version);
		auto replacement = memo.InsertGroupExpression(
		    NativeOperatorSnapshot::CaptureOperator(make_window(planner.binder->GenerateTableIndex())).snapshot,
		    {scan_group});
		REQUIRE(replacement.group == temporary_group);
		REQUIRE(replacement.expression == temporary_expression);
		auto replacement_version = memo.GetVersion();
		REQUIRE_THROWS_WITH(memo.InsertEquivalentPlan(replacement.group, std::move(*stale)),
		                    Catch::Contains("different Memo, source, target or root"));
		CHECK(memo.GetVersion() == replacement_version);
		CHECK(memo.GetLogicalGroupExpressions(replacement.group) == vector<GroupExpressionId> {replacement.expression});
	}
	SECTION("a sealed candidate does not expose a mutable root expression") {
		auto candidate =
		    NativeCandidatePlan::CreateRowNumberScan(memo, window, get, planner.binder->GenerateTableIndex());
		REQUIRE(candidate);
		REQUIRE_THROWS_WITH(candidate->GetRootSnapshot(), Catch::Contains("sealed row-number"));
		REQUIRE(memo.GetVersion() == version);
		REQUIRE(memo.GetExpressionCount() == expression_count);
	}
	SECTION("interrupting proof validation leaves the Memo unchanged") {
		auto candidate =
		    NativeCandidatePlan::CreateRowNumberScan(memo, window, get, planner.binder->GenerateTableIndex());
		REQUIRE(candidate);
		REQUIRE_THROWS_MATCHES(
		    memo.InsertEquivalentPlan(root, std::move(*candidate), {}, {}, []() { throw InterruptException(); }),
		    std::exception, ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("Interrupted")));
		REQUIRE(memo.GetVersion() == version);
		REQUIRE(memo.GetExpressionCount() == expression_count);
	}
	SECTION("ordinary scan candidates cannot append the virtual output") {
		auto original = memo.CopyRepresentativePlan(root);
		RowNumberRewriter rewriter;
		auto rewritten = rewriter.Optimize(std::move(original));
		REQUIRE(rewritten->type == LogicalOperatorType::LOGICAL_GET);
		auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(rewritten));
		NativeCandidatePlan candidate;
		candidate.AddScanExpression(std::move(captured.snapshot), get);
		REQUIRE_THROWS_WITH(memo.InsertEquivalentPlan(root, std::move(candidate)), Catch::Contains("output layout"));
		REQUIRE(memo.GetVersion() == version);
		REQUIRE(memo.GetExpressionCount() == expression_count);
	}
	con.Rollback();
}

TEST_CASE("CBO row-number scan generation retains native semantic barriers", "[cbo][cbo_row_number_proof]") {
	const auto variant = GENERATE(idx_t(0), idx_t(1), idx_t(2), idx_t(3), idx_t(4), idx_t(5));
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE rn_barrier(i INTEGER); INSERT INTO rn_barrier VALUES (1),(2),(NULL)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	const string window = variant == 0 ? "PARTITION BY i" : variant == 1 ? "ORDER BY i" : "";
	parser.ParseQuery("SELECT i,row_number() OVER (" + window + ") FROM rn_barrier");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan);
	while (plan->type != LogicalOperatorType::LOGICAL_WINDOW) {
		auto child = std::move(plan->children[0]);
		plan = std::move(child);
	}
	auto &op = plan->Cast<LogicalWindow>();
	auto &get = op.children[0]->Cast<LogicalGet>();
	if (variant == 2) {
		op.partition_limit = optional_idx(1);
	} else if (variant == 3) {
		get.virtual_columns.erase(COLUMN_IDENTIFIER_ROW_NUMBER);
	} else if (variant == 4) {
		get.table_filters.PushFilter(ProjectionIndex(0), ExpressionFilter::CreateComparisonFilter(
		                                                     ExpressionType::COMPARE_GREATERTHAN, Value::INTEGER(1)));
	} else if (variant == 5) {
		op.expressions.push_back(op.expressions[0]->Copy());
	}
	REQUIRE_FALSE(RowNumberRewriter::CanRewrite(op, get));
	plan->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto source = memo.GetRepresentativeExpressionId(root);
	auto scan = memo.GetRepresentativeExpressionId(memo.GetChildGroups(source)[0]);
	REQUIRE_FALSE(NativeCandidatePlan::CreateRowNumberScan(memo, source, scan, planner.binder->GenerateTableIndex()));
	con.Rollback();
}

TEST_CASE("CBO resumes row-number scan generation without allocating another projection",
          "[cbo][cbo_row_number_resume]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE rn_resume(i INTEGER, s VARCHAR, d DOUBLE)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT i,s,d,row_number() OVER () FROM rn_resume");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan);
	while (plan->type != LogicalOperatorType::LOGICAL_WINDOW) {
		auto child = std::move(plan->children[0]);
		plan = std::move(child);
	}
	plan->ResolveOperatorTypes();
	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeRowNumberRules(registry);
	idx_t generation = 0;
	for (idx_t slice : {10000, 1, 3}) {
		CAPTURE(slice);
		Memo memo;
		auto root = memo.InsertLogicalPlan(plan->Copy(*con.context));
		SearchBudget budget(*con.context, 10000);
		NativeRuleSearch search(optimizer, memo, budget, registry);
		auto first = planner.binder->GenerateTableIndex();
		auto result = SchedulerResult::BUDGET_EXHAUSTED;
		for (idx_t i = 0; i < 512 && result != SchedulerResult::COMPLETED; i++) {
			const auto before = budget.GetConsumedWork();
			SearchBudget::WorkScope scope(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			result = search.Explore(root);
			REQUIRE(budget.GetConsumedWork() - before <= slice);
			if (search.GetCandidateRecords().empty()) {
				REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 1);
			}
		}
		REQUIRE(result == SchedulerResult::COMPLETED);
		CHECK(planner.binder->GenerateTableIndex() == TableIndex(first.index + 2));
		REQUIRE(search.GetCandidateRecords().size() == 1);
		if (!generation) {
			generation = budget.GetConsumedWork(SearchWork::GENERATE);
			REQUIRE(generation > 3);
		}
		CHECK(budget.GetConsumedWork(SearchWork::GENERATE) == generation);
		auto candidate =
		    memo.ExtractLogicalPlan(search.GetCandidateRecords()[0].insertion.expression, *planner.binder, budget);
		CHECK(candidate->types == plan->types);
		REQUIRE(candidate->type == LogicalOperatorType::LOGICAL_PROJECTION);
		REQUIRE(candidate->children.size() == 1);
		CHECK(candidate->children[0]->type == LogicalOperatorType::LOGICAL_GET);
	}
	con.Rollback();
}

TEST_CASE("CBO row-number rules converge and respect disabled policy and zero work", "[cbo][cbo_row_number_rule]") {
	const auto mode = GENERATE(idx_t(0), idx_t(1), idx_t(2));
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE rn_rule(i INTEGER); INSERT INTO rn_rule VALUES (1),(2),(3)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT row_number() OVER () FROM rn_rule");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan);
	while (plan->type != LogicalOperatorType::LOGICAL_WINDOW) {
		auto child = std::move(plan->children[0]);
		plan = std::move(child);
	}
	plan->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeRowNumberRules(registry);
	NativeRulePolicy policy;
	if (mode == 1) {
		policy.disabled.insert(OptimizerType::ROW_NUMBER_REWRITER);
	}
	SearchBudget budget(*con.context, mode == 2 ? 0 : 20000);
	NativeRuleSearch search(optimizer, memo, budget, registry, policy);
	auto result = search.Explore();
	REQUIRE(result == (mode == 2 ? SchedulerResult::BUDGET_EXHAUSTED : SchedulerResult::COMPLETED));
	REQUIRE(search.GetCandidateRecords().size() == (mode == 0 ? 1 : 0));
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == (mode == 0 ? 2 : 1));
	if (mode == 0) {
		auto version = memo.GetVersion();
		REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
		REQUIRE(memo.GetVersion() == version);
	}
	con.Rollback();
}

TEST_CASE("CBO row-number scan proofs preserve projected and aliased output coordinates",
          "[cbo][cbo_row_number_proof]") {
	const auto alias = GENERATE(false, true);
	const auto scan_projection = GENERATE(false, true);
	CAPTURE(alias, scan_projection);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE rn_layout(i INTEGER,s VARCHAR,h INTEGER); INSERT INTO rn_layout VALUES "
	                          "(7,'a',10),(NULL,'b',20),(9,NULL,30)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT i,s,row_number() OVER () FROM rn_layout");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan);
	while (plan->type != LogicalOperatorType::LOGICAL_WINDOW) {
		auto child = std::move(plan->children[0]);
		plan = std::move(child);
	}
	auto &scan = plan->children[0]->Cast<LogicalGet>();
	if (scan_projection) {
		scan.AddColumnId(2);
		scan.projection_ids = {ProjectionIndex(1), ProjectionIndex(0)};
	}
	plan->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto window = memo.GetRepresentativeExpressionId(root);
	auto scan_group = memo.GetChildGroups(window)[0];
	auto get = memo.GetRepresentativeExpressionId(scan_group);
	auto candidate = NativeCandidatePlan::CreateRowNumberScan(memo, window, get, planner.binder->GenerateTableIndex());
	REQUIRE(candidate);
	vector<idx_t> mapping;
	if (alias) {
		auto sibling = memo.GetOperatorSnapshot(window).CopyOperatorWithoutChildren();
		sibling->Cast<LogicalWindow>().window_index = planner.binder->GenerateTableIndex();
		sibling->children.push_back(memo.GetOperatorSnapshot(get).CopyOperatorWithoutChildren());
		sibling->ResolveOperatorTypes();
		auto bindings = sibling->GetColumnBindings();
		vector<unique_ptr<Expression>> refs;
		for (auto index : {idx_t(1), idx_t(0), idx_t(2)}) {
			refs.push_back(make_uniq<BoundColumnRefExpression>(sibling->types[index], bindings[index]));
		}
		auto reordered = make_uniq<LogicalProjection>(planner.binder->GenerateTableIndex(), std::move(refs));
		reordered->children.push_back(std::move(sibling));
		reordered->ResolveOperatorTypes();
		auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(reordered));
		auto captured_window = NativeOperatorSnapshot::CaptureOperator(std::move(captured.children[0]));
		auto other = memo.InsertGroupExpression(std::move(captured_window.snapshot), {scan_group});
		auto permuted = memo.InsertGroupExpression(std::move(captured.snapshot), {other.group});
		memo.MergeGroups(permuted.group, root, {1, 0, 2});
		root = permuted.group;
		mapping = memo.GetGroupSlotMapping(memo.GetExpressionGroup(window), root);
	}
	auto inserted = memo.InsertEquivalentPlan(root, std::move(*candidate), std::move(mapping));
	REQUIRE(inserted);
	SearchBudget budget(*con.context, 0);
	auto selected = NativeRuleFragment::ExtractLogicalPlan(
	    memo, root,
	    [&](GroupId group) { return group == memo.ResolveGroup(root) ? inserted->expression : GroupExpressionId(); },
	    budget, *planner.binder);
	auto types = memo.GetOperatorSnapshot(window).GetOperator().types;
	if (alias) {
		std::swap(types[0], types[1]);
	}
	REQUIRE(selected->types == types);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(selected)));
	REQUIRE_NO_FAIL(*result);
	const idx_t integers = types[0] == LogicalType::INTEGER ? 0 : 1;
	REQUIRE(CHECK_COLUMN(result, integers, {7, Value(), 9}));
	REQUIRE(CHECK_COLUMN(result, 1 - integers, {"a", "b", Value()}));
	REQUIRE(CHECK_COLUMN(result, 2, {1, 2, 3}));
	con.Rollback();
}

TEST_CASE("CBO row-number native legality rejects a table function even with a virtual row number",
          "[cbo][cbo_row_number_proof]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT row_number() OVER () FROM range(3)");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan);
	while (plan->type != LogicalOperatorType::LOGICAL_WINDOW) {
		auto child = std::move(plan->children[0]);
		plan = std::move(child);
	}
	auto &window = plan->Cast<LogicalWindow>();
	auto &get = window.children[0]->Cast<LogicalGet>();
	get.virtual_columns.emplace(COLUMN_IDENTIFIER_ROW_NUMBER, TableColumn("row_number", LogicalType::BIGINT));
	REQUIRE_FALSE(get.GetTable());
	REQUIRE_FALSE(RowNumberRewriter::CanRewrite(window, get));
	con.Rollback();
}

TEST_CASE("CBO row-number rule maps three-cycle output aliases in candidate-to-target direction",
          "[cbo][cbo_row_number_alias_cycle]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query(
	    "CREATE TABLE rn_cycle(i INTEGER,s VARCHAR); INSERT INTO rn_cycle VALUES (7,'a'),(NULL,'b'),(9,NULL)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT i,s,row_number() OVER () FROM rn_cycle");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan);
	while (plan->type != LogicalOperatorType::LOGICAL_WINDOW) {
		auto child = std::move(plan->children[0]);
		plan = std::move(child);
	}
	plan->ResolveOperatorTypes();
	Memo memo;
	auto original = memo.InsertLogicalPlan(std::move(plan));
	auto window = memo.GetRepresentativeExpressionId(original);
	auto scan_group = memo.GetChildGroups(window)[0];
	auto scan = memo.GetRepresentativeExpressionId(scan_group);
	auto sibling = memo.GetOperatorSnapshot(window).CopyOperatorWithoutChildren();
	sibling->Cast<LogicalWindow>().window_index = planner.binder->GenerateTableIndex();
	sibling->children.push_back(memo.GetOperatorSnapshot(scan).CopyOperatorWithoutChildren());
	sibling->ResolveOperatorTypes();
	auto bindings = sibling->GetColumnBindings();
	vector<unique_ptr<Expression>> refs;
	for (auto index : {idx_t(1), idx_t(2), idx_t(0)}) {
		refs.push_back(make_uniq<BoundColumnRefExpression>(sibling->types[index], bindings[index]));
	}
	auto reordered = make_uniq<LogicalProjection>(planner.binder->GenerateTableIndex(), std::move(refs));
	reordered->children.push_back(std::move(sibling));
	reordered->ResolveOperatorTypes();
	auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(reordered));
	auto captured_window = NativeOperatorSnapshot::CaptureOperator(std::move(captured.children[0]));
	auto other = memo.InsertGroupExpression(std::move(captured_window.snapshot), {scan_group});
	auto permuted = memo.InsertGroupExpression(std::move(captured.snapshot), {other.group});
	memo.MergeGroups(permuted.group, original, {2, 0, 1});
	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeRowNumberRules(registry);
	SearchBudget budget(*con.context, 20000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	REQUIRE_FALSE(search.GetCandidateRecords().empty());
	GroupExpressionId selected_id;
	for (const auto &record : search.GetCandidateRecords()) {
		if (memo.ResolveGroup(record.target) == memo.ResolveGroup(permuted.group)) {
			selected_id = record.insertion.expression;
		}
	}
	REQUIRE(selected_id.IsValid());
	auto selected = NativeRuleFragment::ExtractLogicalPlan(
	    memo, permuted.group,
	    [&](GroupId group) { return group == memo.ResolveGroup(permuted.group) ? selected_id : GroupExpressionId(); },
	    budget, *planner.binder);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(selected)));
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(result, 0, {"a", "b", Value()}));
	REQUIRE(CHECK_COLUMN(result, 1, {1, 2, 3}));
	REQUIRE(CHECK_COLUMN(result, 2, {7, Value(), 9}));
	con.Rollback();
}

namespace {
string AggregateWidthQuery(idx_t width) {
	string sql = "SELECT ";
	for (idx_t i = 0; i < width; i++) {
		if (i) {
			sql += ",";
		}
		sql += "count(DISTINCT (i%" + std::to_string(i + 10) + "))";
	}
	return sql + " FROM aggregate_width";
}

struct AggregateCandidateRows : GlobalSinkState {
	mutex lock;
	vector<vector<Value>> rows;
	idx_t peak_output_buffer_bytes = 0;
	idx_t peak_output_buffers = 0;
	idx_t peak_pool_bytes = 0;
	std::condition_variable overlapping;
	reference_set_t<const VectorBuffer> waiting_buffers;
	idx_t overlapping_output_bytes = 0;
};

class AggregateCandidateExecutor final : public Executor {
public:
	explicit AggregateCandidateExecutor(ClientContext &context) : Executor(context) {
	}
	~AggregateCandidateExecutor() {
		CancelTasks();
	}
};

class AggregateCandidateCollector final : public PhysicalResultCollector {
public:
	explicit AggregateCandidateCollector(PreparedStatementData &data, idx_t observe_output_columns = 0,
	                                     bool observe_overlap = false, bool interrupt_on_overlap = false)
	    : PhysicalResultCollector(*data.physical_plan, data), observe_output_columns(observe_output_columns),
	      observe_overlap(observe_overlap), interrupt_on_overlap(interrupt_on_overlap) {
	}
	bool ParallelSink() const override {
		return observe_overlap;
	}
	unique_ptr<GlobalSinkState> GetGlobalSinkState(ClientContext &) const override {
		return make_uniq<AggregateCandidateRows>();
	}
	SinkResultType Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const override {
		auto &state = input.global_state.Cast<AggregateCandidateRows>();
		unique_lock<mutex> guard(state.lock);
		if (observe_output_columns) {
			reference_set_t<const VectorBuffer> buffers;
			idx_t bytes = 0;
			for (idx_t col = 0; col < observe_output_columns; col++) {
				const auto &vector = chunk.data.at(col);
				const auto &buffer = vector.GetBufferRef();
				if (buffer && buffers.insert(*buffer).second) {
					bytes += vector.GetAllocationSize();
				}
			}
			state.peak_output_buffer_bytes = MaxValue(state.peak_output_buffer_bytes, bytes);
			state.peak_output_buffers = MaxValue<idx_t>(state.peak_output_buffers, buffers.size());
			auto &buffer_manager = BufferManager::GetBufferManager(context.client);
			state.peak_pool_bytes = MaxValue(state.peak_pool_bytes, buffer_manager.GetUsedMemory());
			if (observe_overlap && !state.overlapping_output_bytes) {
				if (state.waiting_buffers.empty()) {
					state.waiting_buffers = std::move(buffers);
					const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
					while (!state.overlapping_output_bytes && !context.client.IsInterrupted()) {
						if (std::chrono::steady_clock::now() >= deadline) {
							throw InternalException("Timed out waiting for two live projection buffers");
						}
						state.overlapping.wait_for(guard, std::chrono::milliseconds(20));
					}
					state.waiting_buffers.clear();
				} else {
					for (const auto &buffer : state.waiting_buffers) {
						buffers.insert(buffer.get());
					}
					for (const auto &buffer : buffers) {
						state.overlapping_output_bytes += buffer.get().GetAllocationSize();
					}
					if (interrupt_on_overlap) {
						context.client.Interrupt();
					}
					state.overlapping.notify_all();
				}
				context.client.InterruptCheck();
			}
		}
		for (idx_t row = 0; row < chunk.size(); row++) {
			vector<Value> values;
			for (idx_t col = 0; col < chunk.ColumnCount(); col++) {
				values.push_back(chunk.GetValue(col, row));
			}
			state.rows.push_back(std::move(values));
		}
		return SinkResultType::NEED_MORE_INPUT;
	}
	unique_ptr<QueryResult> GetResult(GlobalSinkState &) const override {
		throw InternalException("Fixed aggregate candidate tests inspect typed sink rows directly");
	}

private:
	const idx_t observe_output_columns;
	const bool observe_overlap;
	const bool interrupt_on_overlap;
};
struct LegacyWindowSharingProbe : WindowFunctionInfo {
	static void Register(WindowExecutor &executor, WindowSharedExpressions &shared) {
		const auto &window = executor.wexpr;
		auto &probe = window.WindowFunction()->GetExtraFunctionInfo().Cast<LegacyWindowSharingProbe>();
		++probe.registrations;
		executor.child_idx.emplace_back(shared.RegisterCollection(window.GetChildren()[0], window.IgnoreNulls()));
	}

	idx_t registrations = 0;
};
} // namespace

TEST_CASE("CBO Window string work follows sort, frame, FILTER and function slots",
          "[cbo][cbo_native_rules][cbo_a5_window_cost]") {
	const idx_t profile = GENERATE(0, 1, 2, 3, 4, 5, 6, 7, 8);
	const idx_t layers = GENERATE(1, 2);
	CAPTURE(profile, layers);
	const bool streaming = profile == 1;
	const bool hoisted = profile == 2;
	const bool range_frame = profile == 3;
	const bool hashed = profile == 4;
	const bool legacy = profile == 7;
	const bool value_arguments = profile == 5 || legacy;
	const bool evaluate_arguments = profile == 6;
	const bool top_n = profile == 8;
	const idx_t row_limit = 3;
	const idx_t input_rows = 65;
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto scanned_rows = make_shared_ptr<idx_t>(0);
	auto probe = LowerFun::GetFunction();
	auto convert = probe.GetFunctionCallback();
	probe.SetName("window_cost_lower");
	probe.SetStatisticsCallback(nullptr);
	if (hoisted) {
		probe.SetVolatile();
	}
	probe.SetFunctionCallback([scanned_rows, convert](DataChunk &args, ExpressionState &state, Vector &result) {
		*scanned_rows += args.size();
		convert(args, state, result);
	});
	CreateScalarFunctionInfo probe_info(std::move(probe));
	con.context->RegisterFunction(probe_info);
	shared_ptr<LegacyWindowSharingProbe> legacy_probe;
	if (legacy) {
		legacy_probe = make_shared_ptr<LegacyWindowSharingProbe>();
		auto function = FirstValueFun::GetFunction();
		function.SetName("window_cost_legacy_first");
		function.SetSharingCallback(LegacyWindowSharingProbe::Register);
		function.SetExtraFunctionInfo(legacy_probe);
		CreateWindowFunctionInfo info(std::move(function));
		con.context->RegisterFunction(info);
	}
	auto convert_column = [&](string column) {
		for (idx_t i = 0; i < layers; i++) {
			column = "window_cost_lower(" + column + ")";
		}
		return column;
	};
	const auto key = convert_column("s");
	const string filter = range_frame || hashed ? "" : " FILTER (WHERE " + key + " <> 'never')";
	const auto frame = string(" OVER (") + (hashed ? "PARTITION BY " + convert_column("p") + " " : "") +
	                   (streaming                               ? ""
	                    : range_frame                           ? "ORDER BY right(" + key + ",4)::BIGINT "
	                    : value_arguments || evaluate_arguments ? "ORDER BY i "
	                                                            : "ORDER BY " + key + " ") +
	                   (range_frame ? "RANGE BETWEEN 1 PRECEDING AND CURRENT ROW)"
	                                : "ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW)");
	const string argument = "length(" + key + ")";
	string outputs;
	if (legacy) {
		outputs = "window_cost_legacy_first(" + argument + ")" + frame + ",max(i)" + frame;
	} else if (value_arguments) {
		outputs = "first_value(" + argument + ")" + frame + ",last_value(" + argument + ")" + frame;
	} else if (evaluate_arguments) {
		outputs = "lead(i,1," + argument + ")" + frame + ",lag(i,1," + argument + ")" + frame;
	} else if (hoisted || top_n) {
		outputs = "row_number()" + frame;
	} else {
		outputs = "count(i)" + filter + frame + ",max(i)" + filter + frame;
	}
	const auto query = "SELECT i," + outputs + " AS rn FROM window_string_work" +
	                   (top_n ? " QUALIFY rn <= " + to_string(row_limit) + "::BIGINT" : "");

	vector<CostOperation> baseline_operations;
	vector<double> baseline_work;
	for (const idx_t repeats : {0, 64}) {
		CAPTURE(repeats);
		if (legacy) {
			legacy_probe->registrations = 0;
		}
		const auto padding = "repeat('AbCd'," + to_string(repeats) + ")";
		REQUIRE_NO_FAIL(con.Query("CREATE OR REPLACE TABLE window_string_work AS SELECT i, " + padding +
		                          " || lpad(i::VARCHAR,4,'0') AS s, " + padding +
		                          " || lpad((i%2)::VARCHAR,4,'0') AS p FROM range(65) r(i)"));
		con.BeginTransaction();
		Parser parser(*con.context);
		parser.ParseQuery(query);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		if (top_n) {
			Optimizer optimizer(*planner.binder, *con.context);
			planner.plan = optimizer.Optimize(std::move(planner.plan));
		}
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		auto result = engine.Optimize(root, required);
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(result.best);
		auto window = result.best;
		while (window->input.operation != CostOperation::WINDOW) {
			REQUIRE(window->children.size() == 1);
			window = window->children[0];
		}
		const auto &recipe = provider.GetParameters(*window).GetProgram<NativeWindowRecipe>();
		REQUIRE(recipe);
		const auto program = recipe->Copy();
		REQUIRE(program.groups.size() == 1);
		REQUIRE(program.groups[0].mode == (streaming ? NativeWindowMode::STREAMING : NativeWindowMode::BLOCKING));
		CHECK(program.hoisted.size() == idx_t(hoisted));
		const auto &stages = window->input.window_stages;
		if (top_n) {
			REQUIRE(program.partition_limit == optional_idx(row_limit));
			REQUIRE(stages.size() >= 2);
			REQUIRE(stages[0].operation == CostOperation::TOP_N);
			CHECK(stages[0].retained_rows == double(row_limit));
			CHECK(stages[0].inputs[0].local_rows == double(input_rows));
			CHECK(stages[0].output.local_rows == double(row_limit));
		}
		if (hashed) {
			REQUIRE(stages.size() >= 3);
			CHECK(stages[0].operation == CostOperation::MATERIALIZE);
			CHECK(stages[1].operation == CostOperation::SORT);
		}
		if (!repeats) {
			for (const auto &stage : stages) {
				baseline_operations.push_back(stage.operation);
				baseline_work.push_back(stage.extra_cpu_work);
			}
		} else {
			const auto byte_work = double(layers * input_rows * repeats * 4) / sizeof(uint64_t);
			REQUIRE(stages.size() == baseline_work.size());
			for (idx_t i = 0; i < stages.size(); i++) {
				const auto &stage = stages[i];
				REQUIRE(stage.operation == baseline_operations[i]);
				double scans = 0;
				if (hashed || range_frame) {
					scans = i == 0 ? 1 : i == 1 ? (range_frame ? 3 : 2) : 0;
				} else if (!legacy && (value_arguments || evaluate_arguments)) {
					scans = i == 1 ? (value_arguments ? 1 : 2) : 0;
				} else if (top_n) {
					scans = i == 0 ? 1 : 0;
				} else if (!legacy) {
					scans = !streaming && !hoisted ? (i < 2 ? 1 : 0) : (i == 0 ? (streaming ? 2 : 1) : 0);
				}
				CHECK(stage.extra_cpu_work - baseline_work[i] == scans * byte_work);
			}
		}
		auto fixed =
		    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
		PreparedStatementData data(StatementType::SELECT_STATEMENT);
		data.types = fixed->output_types;
		data.physical_plan = SealAndTranslate(*con.context, std::move(fixed));
		AggregateCandidateCollector collector(data);
		AggregateCandidateExecutor executor(*con.context);
		*scanned_rows = 0;
		if (legacy) {
			CHECK(legacy_probe->registrations == 0);
		}
		executor.Initialize(collector);
		const auto start = std::chrono::steady_clock::now();
		for (;;) {
			const auto state = executor.ExecuteTask();
			if (IsTerminal(state)) {
				REQUIRE(state == QueryResultState::FINISHED);
				break;
			}
			REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
			if (state == QueryResultState::BLOCKED || state == QueryResultState::NO_TASKS_AVAILABLE) {
				executor.WaitForTask();
			}
		}
		executor.CancelTasks();
		if (legacy) {
			CHECK(legacy_probe->registrations == 1);
		}
		const auto &rows = collector.sink_state->Cast<AggregateCandidateRows>().rows;
		REQUIRE(rows.size() == (top_n ? row_limit : input_rows));
		const auto scans_per_row = hoisted || value_arguments || top_n ? 1 : range_frame ? 4 : hashed ? 3 : 2;
		CHECK(*scanned_rows == layers * input_rows * scans_per_row);
		for (const auto &row : rows) {
			const auto key = row[0].GetValue<int64_t>();
			const auto width = int64_t((repeats + 1) * 4);
			if (value_arguments) {
				CHECK(row[1] == Value::BIGINT(width));
				CHECK(row[2] == (legacy ? row[0] : Value::BIGINT(width)));
			} else if (evaluate_arguments) {
				CHECK(row[1] == Value::BIGINT(key + 1 == int64_t(input_rows) ? width : key + 1));
				CHECK(row[2] == Value::BIGINT(key == 0 ? width : key - 1));
			} else {
				const auto frame_rows = range_frame ? MinValue<int64_t>(2, key + 1) : hashed ? key / 2 + 1 : key + 1;
				CHECK(row[1] == Value::BIGINT(frame_rows));
				if (!hoisted && !top_n) {
					CHECK(row[2] == row[0]);
				}
			}
		}
		con.Rollback();
	}
}

TEST_CASE("CBO streaming Window value work reflects native argument batches",
          "[cbo][cbo_native_rules][cbo_a5_window_cost]") {
	const auto function = GENERATE("first_value", "last_value", "nth_value", "lag", "lead");
	const string name(function);
	const idx_t layers = GENERATE(1, 2);
	CAPTURE(name, layers);
	const auto input_rows = GENERATE(MinValue<idx_t>(65, STANDARD_VECTOR_SIZE), idx_t(2 * STANDARD_VECTOR_SIZE));
	CAPTURE(input_rows);
	const auto first_batch = MinValue<idx_t>(input_rows, STANDARD_VECTOR_SIZE);
	const auto argument_rows = name == "first_value"                        ? first_batch
	                           : name == "last_value"                       ? input_rows + first_batch
	                           : name == "lead" && input_rows > first_batch ? input_rows + first_batch
	                                                                        : input_rows;
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	idx_t scanned = 0;
	auto probe = LowerFun::GetFunction();
	const auto convert = probe.GetFunctionCallback();
	probe.SetName("streaming_window_lower");
	probe.SetStatisticsCallback(nullptr);
	probe.SetFunctionCallback([&scanned, convert](DataChunk &args, ExpressionState &state, Vector &result) {
		scanned += args.size();
		convert(args, state, result);
	});
	CreateScalarFunctionInfo probe_info(std::move(probe));
	con.context->RegisterFunction(probe_info);
	string arguments = layers == 1 ? "length(streaming_window_lower(s)) + i"
	                               : "length(streaming_window_lower(streaming_window_lower(s))) + i";
	if (name == "nth_value") {
		arguments += "," + to_string(STANDARD_VECTOR_SIZE + 1);
	} else if (name == "lead" || name == "lag") {
		arguments += ",1,-1";
	}
	const auto query = "SELECT i," + name + "(" + arguments +
	                   ") OVER (ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) FROM streaming_window_work";
	double short_work = 0;
	for (const idx_t repeats : {0, 64}) {
		const auto width = int64_t(4 * (repeats + 1));
		REQUIRE_NO_FAIL(con.Query("CREATE OR REPLACE TABLE streaming_window_work AS SELECT i, "
		                          "repeat('AbCd'," +
		                          to_string(repeats) +
		                          ") || lpad((i%10000)::VARCHAR,4,'0') "
		                          "AS s FROM range(" +
		                          to_string(input_rows) + ") r(i)"));
		con.BeginTransaction();
		Parser parser(*con.context);
		parser.ParseQuery(query);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Memo memo;
		const auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		auto result = engine.Optimize(root, required);
		REQUIRE(result.best);
		auto window = result.best;
		while (window->input.operation != CostOperation::WINDOW) {
			REQUIRE(window->children.size() == 1);
			window = window->children[0];
		}
		const auto &recipe = provider.GetParameters(*window).GetProgram<NativeWindowRecipe>();
		REQUIRE(recipe);
		const auto program = recipe->Copy();
		REQUIRE(program.groups.size() == 1);
		REQUIRE(program.groups[0].mode == NativeWindowMode::STREAMING);
		const auto &stage = window->input.window_stages[0];
		REQUIRE(stage.operation == CostOperation::PROJECTION);
		if (!repeats) {
			short_work = stage.extra_cpu_work;
		} else {
			CHECK(stage.extra_cpu_work - short_work == double(layers * argument_rows * repeats * 4) / sizeof(uint64_t));
		}
		auto fixed =
		    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
		PreparedStatementData data(StatementType::SELECT_STATEMENT);
		data.types = fixed->output_types;
		data.physical_plan = SealAndTranslate(*con.context, std::move(fixed));
		AggregateCandidateCollector collector(data);
		AggregateCandidateExecutor executor(*con.context);
		scanned = 0;
		executor.Initialize(collector);
		const auto start = std::chrono::steady_clock::now();
		for (;;) {
			const auto state = executor.ExecuteTask();
			if (IsTerminal(state)) {
				REQUIRE(state == QueryResultState::FINISHED);
				break;
			}
			REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
			if (state == QueryResultState::BLOCKED || state == QueryResultState::NO_TASKS_AVAILABLE) {
				executor.WaitForTask();
			}
		}
		executor.CancelTasks();
		const auto &rows = collector.sink_state->Cast<AggregateCandidateRows>().rows;
		REQUIRE(rows.size() == input_rows);
		CHECK(scanned == layers * argument_rows);
		for (idx_t i = 0; i < rows.size(); i++) {
			REQUIRE(rows[i][0] == Value::BIGINT(int64_t(i)));
			if (name == "nth_value" && i < STANDARD_VECTOR_SIZE) {
				CHECK(rows[i][1].IsNull());
			} else if ((name == "lag" && i == 0) || (name == "lead" && i + 1 == input_rows)) {
				CHECK(rows[i][1] == Value::BIGINT(-1));
			} else {
				const auto value_index = name == "first_value" ? 0
				                         : name == "nth_value" ? STANDARD_VECTOR_SIZE
				                         : name == "lag"       ? i - 1
				                         : name == "lead"      ? i + 1
				                                               : i;
				CHECK(rows[i][1] == Value::BIGINT(width + int64_t(value_index)));
			}
		}
		con.Rollback();
	}
}

TEST_CASE("CBO Window aggregate arguments price native sink and collection slots",
          "[cbo][cbo_native_rules][cbo_a5_window_cost]") {
	const idx_t profile = GENERATE(0, 1, 2, 3);
	const idx_t layers = GENERATE(1, 2);
	CAPTURE(profile, layers);
	const bool streaming = profile == 2;
	const bool same_filter = profile == 3;
	const idx_t input_rows = 65;
	const idx_t expected_evaluations = layers * ((profile == 0 || same_filter) ? 1 : 2);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto scanned_rows = make_shared_ptr<idx_t>(0);
	auto probe = LowerFun::GetFunction();
	auto convert = probe.GetFunctionCallback();
	probe.SetName("window_argument_lower");
	probe.SetStatisticsCallback(nullptr);
	probe.SetFunctionCallback([scanned_rows, convert](DataChunk &args, ExpressionState &state, Vector &result) {
		*scanned_rows += args.size();
		convert(args, state, result);
	});
	CreateScalarFunctionInfo probe_info(std::move(probe));
	con.context->RegisterFunction(probe_info);
	const auto running =
	    string(" OVER (") + (streaming ? "" : "ORDER BY i ") + "ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW)";
	const string full = " OVER (ORDER BY i ROWS BETWEEN UNBOUNDED PRECEDING AND UNBOUNDED FOLLOWING)";
	const string argument =
	    layers == 1 ? "window_argument_lower(s)" : "window_argument_lower(window_argument_lower(s))";
	const string value = "length(" + argument + ")";
	const string predicate = argument + " <> 'never'";
	const string filter = " FILTER (WHERE " + predicate + ")";
	const auto query =
	    same_filter ? "SELECT i,count(" + predicate + ")" + filter + full + ",max(" + predicate + ")" + filter + full
	                : "SELECT i,min(" + value + ")" + running + ",max(" + value + ")" + (profile == 1 ? full : running);

	double short_work = 0;
	for (const idx_t repeats : {0, 64}) {
		CAPTURE(repeats);
		REQUIRE_NO_FAIL(con.Query("CREATE OR REPLACE TABLE window_argument_cost AS SELECT i, repeat('AbCd'," +
		                          to_string(repeats) + ") || lpad(i::VARCHAR,4,'0') AS s FROM range(65) r(i)"));
		con.BeginTransaction();
		Parser parser(*con.context);
		parser.ParseQuery(query + " FROM window_argument_cost");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		auto result = engine.Optimize(root, required);
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(result.best);
		auto window = result.best;
		while (window->input.operation != CostOperation::WINDOW) {
			REQUIRE(window->children.size() == 1);
			window = window->children[0];
		}
		const auto &recipe = provider.GetParameters(*window).GetProgram<NativeWindowRecipe>();
		REQUIRE(recipe);
		const auto program = recipe->Copy();
		REQUIRE(program.groups.size() == 1);
		REQUIRE(program.groups[0].mode == (streaming ? NativeWindowMode::STREAMING : NativeWindowMode::BLOCKING));
		const auto &stages = window->input.window_stages;
		REQUIRE(stages.size() >= 2);
		REQUIRE(stages[stages.size() - 2].operation == CostOperation::PROJECTION);
		const auto scalar_work = stages[stages.size() - 2].extra_cpu_work;
		if (!repeats) {
			short_work = scalar_work;
		} else {
			CHECK(scalar_work - short_work ==
			      double(input_rows * expected_evaluations * repeats * 4) / sizeof(uint64_t));
		}

		auto fixed =
		    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
		PreparedStatementData data(StatementType::SELECT_STATEMENT);
		data.types = fixed->output_types;
		data.physical_plan = SealAndTranslate(*con.context, std::move(fixed));
		AggregateCandidateCollector collector(data);
		AggregateCandidateExecutor executor(*con.context);
		*scanned_rows = 0;
		executor.Initialize(collector);
		const auto start = std::chrono::steady_clock::now();
		for (;;) {
			const auto state = executor.ExecuteTask();
			if (IsTerminal(state)) {
				REQUIRE(state == QueryResultState::FINISHED);
				break;
			}
			REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
			if (state == QueryResultState::BLOCKED || state == QueryResultState::NO_TASKS_AVAILABLE) {
				executor.WaitForTask();
			}
		}
		executor.CancelTasks();
		const auto &rows = collector.sink_state->Cast<AggregateCandidateRows>().rows;
		REQUIRE(rows.size() == input_rows);
		CHECK(*scanned_rows == input_rows * expected_evaluations);
		const auto length = Value::BIGINT(NumericCast<int64_t>(repeats * 4 + 4));
		for (const auto &row : rows) {
			REQUIRE(row.size() == 3);
			CHECK(row[1] == (same_filter ? Value::BIGINT(input_rows) : length));
			CHECK(row[2] == (same_filter ? Value::BOOLEAN(true) : length));
		}
		con.Rollback();
	}
}

TEST_CASE("CBO aggregate string work follows native argument and filter slots",
          "[cbo][cbo_native_rules][cbo_cse_candidate]") {
	const idx_t profile = GENERATE(0, 1, 2, 3, 4, 5, 6, 7, 8, 9);
	CAPTURE(profile);
	const string filter = " FILTER (WHERE aggregate_bytes_lower(s) <> 'never')";
	const string chain = "aggregate_bytes_lower(aggregate_bytes_lower(s))";
	const string nested_filter = " FILTER (WHERE " + chain + " <> 'never')";
	const vector<string> projections {
	    "min(length(aggregate_bytes_lower(s))),max(length(aggregate_bytes_lower(s)))",
	    "min(a)" + filter + ",max(a)" + filter,
	    "count(a)" + filter + ",count(DISTINCT a)" + filter,
	    "count(DISTINCT aggregate_bytes_lower(s)),count(DISTINCT length(aggregate_bytes_lower(s)))",
	    "min(a)" + filter + ",max(a)" + filter,
	    "min(length(aggregate_bytes_lower(s)))" + filter + ",max(length(aggregate_bytes_lower(s)))" + filter,
	    "min(length(" + chain + ")),max(length(" + chain + "))",
	    "min(a)" + nested_filter + ",max(a)" + nested_filter,
	    "count(a)" + nested_filter + ",count(DISTINCT a)" + nested_filter,
	    "min(a)" + nested_filter + ",max(a)" + nested_filter};
	const vector<idx_t> scans {1, 1, 2, 2, 1, 2, 2, 2, 4, 2};
	const idx_t row_count = 65;
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto scanned_rows = make_shared_ptr<idx_t>(0);
	auto probe = LowerFun::GetFunction();
	auto convert = probe.GetFunctionCallback();
	probe.SetName("aggregate_bytes_lower");
	probe.SetStatisticsCallback(nullptr);
	probe.SetFunctionCallback([scanned_rows, convert](DataChunk &args, ExpressionState &state, Vector &result) {
		*scanned_rows += args.size();
		convert(args, state, result);
	});
	CreateScalarFunctionInfo probe_info(std::move(probe));
	con.context->RegisterFunction(probe_info);
	double short_work = 0;
	for (const idx_t repeats : {0, 64}) {
		CAPTURE(repeats);
		const auto length = repeats * 4 + 4;
		REQUIRE_NO_FAIL(con.Query("CREATE OR REPLACE TABLE aggregate_bytes AS "
		                          "SELECT i a, 0::BIGINT g, repeat('AbCd'," +
		                          to_string(repeats) + ") || lpad(i::VARCHAR,4,'0') AS s FROM range(65) r(i)"));
		con.BeginTransaction();
		Parser parser(*con.context);
		parser.ParseQuery("SELECT " + projections[profile] + " FROM aggregate_bytes" +
		                  (profile == 4 || profile == 9 ? " GROUP BY g" : ""));
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
		REQUIRE(planner.plan->children[0]->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan->children[0]));
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEngine engine(memo, statistics, budget, provider);
		const auto selected = engine.Optimize(root, required);
		REQUIRE(selected.outcome == SearchOutcome::COMPLETED);
		REQUIRE(selected.best);
		REQUIRE(selected.best->input.inputs.size() == 1);
		REQUIRE(selected.best->input.inputs[0].local_rows == double(row_count));
		if (!repeats) {
			short_work = selected.best->input.extra_cpu_work;
		} else {
			CHECK(selected.best->input.extra_cpu_work - short_work ==
			      double(scans[profile] * row_count * (length - 4)) / sizeof(uint64_t));
		}
		auto fixed =
		    NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider, budget, *planner.binder);
		PreparedStatementData data(StatementType::SELECT_STATEMENT);
		data.types = fixed->output_types;
		data.physical_plan = SealAndTranslate(*con.context, std::move(fixed));
		AggregateCandidateCollector collector(data);
		AggregateCandidateExecutor executor(*con.context);
		*scanned_rows = 0;
		executor.Initialize(collector);
		const auto start = std::chrono::steady_clock::now();
		for (;;) {
			const auto state = executor.ExecuteTask();
			if (IsTerminal(state)) {
				REQUIRE(state == QueryResultState::FINISHED);
				break;
			}
			REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
			if (state == QueryResultState::BLOCKED || state == QueryResultState::NO_TASKS_AVAILABLE) {
				executor.WaitForTask();
			}
		}
		executor.CancelTasks();
		CHECK(*scanned_rows == scans[profile] * row_count);
		const auto &rows = collector.sink_state->Cast<AggregateCandidateRows>().rows;
		REQUIRE(rows.size() == 1);
		const vector<vector<idx_t>> expected {{length, length},     {0, row_count - 1},    {row_count, row_count},
		                                      {row_count, 1},       {0, 0, row_count - 1}, {length, length},
		                                      {length, length},     {0, row_count - 1},    {row_count, row_count},
		                                      {0, 0, row_count - 1}};
		REQUIRE(rows[0].size() == expected[profile].size());
		for (idx_t col = 0; col < rows[0].size(); col++) {
			CHECK(rows[0][col] == Value::BIGINT(NumericCast<int64_t>(expected[profile][col])));
		}
		con.Rollback();
	}
}

TEST_CASE("CBO projection prices nested vector references only on full batch paths",
          "[cbo][cbo_native_rules][cbo_projection_batch_work]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE batch_input AS SELECT i AS a, i+1 AS b FROM range(4097) r(i)"));
	con.BeginTransaction();
	const auto rows = double(4097);
	const auto batches = std::ceil(rows / double(STANDARD_VECTOR_SIZE));
	auto check = [&](const string &sql, double expected) {
		CAPTURE(sql);
		Parser parser(*con.context);
		parser.ParseQuery("SELECT " + sql + " FROM batch_input");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEngine engine(memo, statistics, budget, provider, false);
		auto result = engine.Optimize(root, required);
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(result.best);
		REQUIRE(result.best->input.operation == CostOperation::PROJECTION);
		CHECK(result.best->input.extra_cpu_work == expected);
	};
	check("a::DOUBLE / b::DOUBLE, a", 3 * rows + 3 * batches);
	check("a + 2147483648", rows + 2 * batches);
	check("CASE WHEN a > b THEN a ELSE b END", 6 * rows);
	check("CASE WHEN NOT (a IS NULL OR b IS NULL) THEN a ELSE b END", 7 * rows + 2 * batches);
	check("CASE WHEN a IS NULL THEN a WHEN b IS NULL THEN b ELSE a END", 7 * rows + batches);
	check("coalesce(a, b)", 2 * rows + batches);
	check("coalesce(a + b, b + a)", 5 * rows + 2 * batches);
	check("coalesce(a, coalesce(b, a))", 4 * rows + batches);
	check("a IS NULL", rows + batches);
	check("a IN (b, a)", rows + 3 * batches);
	// The binder retains NOT above IN.
	check("a NOT IN (b, a)", 2 * rows + 3 * batches);
	check("a IS NULL OR b IS NULL", 3 * rows + 2 * batches);
	check("CASE WHEN a IS NULL OR b IS NULL THEN coalesce(a, b) ELSE b END", 10 * rows);
	con.Rollback();
}

TEST_CASE("CBO projection buffers follow physical sink boundaries",
          "[cbo][cbo_native_rules][cbo_projection_lifetime]") {
	const auto operation = GENERATE(CostOperation::PROJECTION, CostOperation::UNGROUPED_AGGREGATE,
	                                CostOperation::HASH_AGGREGATE, CostOperation::PERFECT_HASH_AGGREGATE,
	                                CostOperation::PARTITIONED_AGGREGATE, CostOperation::SORT, CostOperation::TOP_N);
	const bool blocked = operation != CostOperation::PROJECTION;
	const bool partitioned = operation == CostOperation::PARTITIONED_AGGREGATE;
#ifndef DUCKDB_NO_THREADS
	const bool parallel = blocked && GENERATE(false, true);
#else
	const bool parallel = false;
#endif
	const bool spill = operation == CostOperation::SORT && !parallel && GENERATE(false, true);
	CAPTURE(operation, parallel, spill);
	const idx_t input_rows = spill ? 196609 : 4097;
	const auto file = spill ? TestCreatePath("cbo_phase_sort.db") : string();
	if (spill) {
		DeleteDatabase(file);
	}
	DuckDB db(spill ? file.c_str() : nullptr);
	if (partitioned && ExtensionHelper::LoadExtension(db, "parquet") != ExtensionLoadResult::LOADED_EXTENSION) {
		SKIP_TEST("require parquet");
	}
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; CREATE TABLE phase_input AS SELECT (i%2)::INTEGER g, CASE WHEN i%2=0 THEN 'east' "
	              "ELSE 'west' END region, repeat('Ab',128)||lpad(i::VARCHAR,6,'0') s FROM range(" +
	              to_string(input_rows) + ") t(i)"));
	if (spill) {
		REQUIRE_NO_FAIL(con.Query(
		    "CHECKPOINT; SET debug_force_external=true; SET memory_limit='48MB'; SET max_temp_directory_size='192MB'"));
	}
	string source = "phase_input";
	string directory;
	if (partitioned) {
		directory = TestCreatePath("cbo_phase_partitions");
		TestDeleteDirectory(directory);
		const auto path = StringUtil::Replace(directory, "'", "''");
		REQUIRE_NO_FAIL(con.Query("COPY phase_input TO '" + path + "' (FORMAT parquet, PARTITION_BY(region))"));
		source = "read_parquet('" + path + "/*/*.parquet',hive_partitioning=true)";
	}
	if (parallel) {
		REQUIRE_NO_FAIL(con.Query("SET threads=2; SET preserve_insertion_order=false"));
		ClientConfig::GetConfig(*con.context).verify_parallelism = true;
	}
	struct Observation {
		mutex lock;
		std::condition_variable ready;
		vector<buffer_ptr<VectorBuffer>> buffers;
		bool interrupt = false;
		idx_t input_rows = 0;
		idx_t output_rows = 0;
		bool overlapped = false;
		bool spilled = false;
	};
	auto observed = make_shared_ptr<Observation>();
	auto producer = (partitioned || spill) ? StrlenFun::GetFunction() : LowerFun::GetFunction();
	producer.SetName("phase_producer");
	producer.SetStatisticsCallback(nullptr);
	auto convert = producer.GetFunctionCallback();
	producer.SetFunctionCallback(
	    [observed, convert, parallel](DataChunk &args, ExpressionState &state, Vector &result) {
		    convert(args, state, result);
		    unique_lock<mutex> guard(observed->lock);
		    auto &buffers = observed->buffers;
		    if (std::find(buffers.begin(), buffers.end(), result.GetBufferRef()) == buffers.end()) {
			    buffers.push_back(result.GetBufferRef());
		    }
		    observed->input_rows += args.size();
		    if (parallel && buffers.size() == 1) {
			    if (!observed->ready.wait_for(guard, std::chrono::seconds(5), [&] { return buffers.size() > 1; })) {
				    throw InternalException("Expected overlapping projection tasks before aggregate");
			    }
		    } else if (parallel) {
			    observed->ready.notify_all();
		    }
		    if (observed->interrupt) {
			    guard.unlock();
			    state.GetClientContext().Interrupt();
			    state.GetClientContext().InterruptCheck();
		    }
	    });
	CreateScalarFunctionInfo producer_info(std::move(producer));
	con.context->RegisterFunction(producer_info);
	auto consumer = StrlenFun::GetFunction();
	consumer.SetName("phase_consumer");
	consumer.SetStatisticsCallback(nullptr);
	auto measure = consumer.GetFunctionCallback();
	consumer.SetFunctionCallback([observed, measure](DataChunk &args, ExpressionState &state, Vector &result) {
		lock_guard<mutex> guard(observed->lock);
		for (const auto &buffer : observed->buffers) {
			observed->overlapped |= buffer.use_count() > 1;
		}
		observed->spilled |= BufferManager::GetBufferManager(state.GetClientContext()).GetUsedSwap() > 0;
		observed->output_rows += args.size();
		measure(args, state, result);
	});
	CreateScalarFunctionInfo consumer_info(std::move(consumer));
	con.context->RegisterFunction(consumer_info);
	con.BeginTransaction();
	Parser parser(*con.context);
	string argument = "v";
	string suffix;
	string inner = "SELECT phase_producer(s) v FROM " + source;
	idx_t expected_rows = input_rows;
	PhysicalOperatorType physical = PhysicalOperatorType::PROJECTION;
	switch (operation) {
	case CostOperation::UNGROUPED_AGGREGATE:
		physical = PhysicalOperatorType::UNGROUPED_AGGREGATE;
		argument = "max(v)";
		expected_rows = 1;
		break;
	case CostOperation::HASH_AGGREGATE:
	case CostOperation::PERFECT_HASH_AGGREGATE:
	case CostOperation::PARTITIONED_AGGREGATE: {
		const bool dense = operation == CostOperation::PERFECT_HASH_AGGREGATE;
		physical = dense         ? PhysicalOperatorType::PERFECT_HASH_GROUP_BY
		           : partitioned ? PhysicalOperatorType::PARTITIONED_AGGREGATE
		                         : PhysicalOperatorType::HASH_GROUP_BY;
		inner = string("SELECT ") + (dense ? "g" : "region") + " k, phase_producer(s) v FROM " + source;
		argument = partitioned ? "sum(v)::VARCHAR" : "max(v)";
		suffix = " GROUP BY k";
		expected_rows = 2;
		break;
	}
	case CostOperation::SORT:
		physical = PhysicalOperatorType::ORDER_BY;
		inner = spill ? "SELECT phase_producer(s) k, s v FROM " + source + " ORDER BY k" : inner + " ORDER BY v";
		break;
	case CostOperation::TOP_N:
		physical = PhysicalOperatorType::TOP_N;
		inner += " ORDER BY v LIMIT 7";
		expected_rows = 7;
		break;
	default:
		break;
	}
	parser.ParseQuery("SELECT phase_consumer(" + argument + ") FROM (" + inner + ") t" + suffix);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	const auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, 100000);
	if (operation == CostOperation::TOP_N) {
		Optimizer optimizer(*planner.binder, *con.context);
		NativeRuleRegistry registry;
		RegisterNativeTopNRules(registry);
		NativeRuleSearch rules(optimizer, memo, budget, registry);
		const auto limit = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root)).at(0);
		REQUIRE(rules.ApplyRule(memo.GetRepresentativeExpressionId(limit), RuleId(0)) == NativeRuleResult::COMPLETED);
		REQUIRE_FALSE(rules.GetCandidateRecords().empty());
	}
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider);
	SearchEnvironment environment;
	environment.resources.max_threads = environment.topology.workers_per_host = parallel ? 2 : 1;
	const auto selected = engine.Optimize(root, required, environment);
	REQUIRE(selected.best);
	const auto &top = *selected.best;
	const auto &middle = *top.children.at(0);
	if (partitioned) {
		REQUIRE(middle.input.aggregate_state_work);
		const auto &updates = *middle.input.aggregate_state_work;
		REQUIRE(updates.update_rows > 0);
		CHECK(updates.integer_accumulation_rows == updates.update_rows);
		CHECK(updates.state_pointer_writes == 0);
	}
	REQUIRE(middle.input.operation == operation);
	const auto &bottom = blocked ? *middle.children.at(0) : middle;
	REQUIRE(bottom.input.projection_memory_bytes);
	REQUIRE(top.input.projection_memory_bytes);
	const auto before = *bottom.input.projection_memory_bytes;
	const auto after = *top.input.projection_memory_bytes;
	auto fixed = NativePlanSelection::ExtractPhysicalTree(memo, root, top, provider, budget, *planner.binder);
	PreparedStatementData data(StatementType::SELECT_STATEMENT);
	data.types = fixed->output_types;
	data.physical_plan = SealAndTranslate(*con.context, std::move(fixed));
	const auto &physical_root = data.physical_plan->Root();
	REQUIRE(physical_root.type == PhysicalOperatorType::PROJECTION);
	REQUIRE(physical_root.GetChildren().at(0).get().type == physical);
	// Reuse the fixed tree after normal completion and interruption.
	const idx_t executions = blocked ? 3 : 2;
	for (idx_t execution = 0; execution < executions; execution++) {
		CAPTURE(execution);
		observed->interrupt = blocked && execution == 1;
		observed->input_rows = observed->output_rows = 0;
		observed->overlapped = false;
		observed->spilled = false;
		if (spill) {
			REQUIRE(BufferManager::GetBufferManager(*con.context).GetUsedSwap() == 0);
		}
		AggregateCandidateCollector collector(data);
		AggregateCandidateExecutor executor(*con.context);
		executor.Initialize(collector);
		auto run = [&] {
			const auto start = std::chrono::steady_clock::now();
			for (;;) {
				const auto state = executor.ExecuteTask();
				if (IsTerminal(state)) {
					REQUIRE(state == QueryResultState::FINISHED);
					break;
				}
				REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
				if (state == QueryResultState::BLOCKED || state == QueryResultState::NO_TASKS_AVAILABLE) {
					executor.WaitForTask();
				}
			}
		};
		if (observed->interrupt) {
			REQUIRE_THROWS_MATCHES(run(), std::exception,
			                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("Interrupt")));
		} else {
			run();
		}
		executor.CancelTasks();
		REQUIRE_FALSE(observed->buffers.empty());
		if (parallel) {
			CHECK(observed->buffers.size() >= 2);
		}
		for (const auto &buffer : observed->buffers) {
			CHECK(buffer.use_count() == 1);
		}
		observed->buffers.clear();
		if (observed->interrupt) {
			CHECK(observed->output_rows == 0);
			con.context->ClearInterrupt();
			continue;
		}
		const auto &rows = collector.sink_state->Cast<AggregateCandidateRows>().rows;
		REQUIRE(rows.size() == expected_rows);
		for (const auto &row : rows) {
			REQUIRE(row.at(0) == Value::BIGINT(partitioned ? 6 : 262));
		}
		if (spill) {
			CHECK(observed->spilled);
		}
		CHECK(observed->input_rows == input_rows);
		CHECK(observed->output_rows == rows.size());
		CHECK(observed->overlapped == !blocked);
	}
	REQUIRE(top.cost.deferred_memory);
	CHECK(top.cost.deferred_memory->conditional_peak_bytes == (blocked ? MaxValue(before, after) : before + after));
	con.Rollback();
	if (partitioned) {
		TestDeleteDirectory(directory);
	}
}

TEST_CASE("CBO conditional projections retain their result alongside computed branches",
          "[cbo][cbo_native_rules][cbo_cse_candidate]") {
	const bool strings = GENERATE(false, true);
	const bool coalesce = GENERATE(false, true);
	CAPTURE(strings, coalesce);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query(
	    "SET threads=1; CREATE TABLE branch_input AS SELECT i%2=0 flag, repeat('Ab',8) s FROM range(4) r(i)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	if (coalesce) {
		parser.ParseQuery(strings ? "SELECT coalesce(s,'fallback') FROM branch_input"
		                          : "SELECT coalesce(flag,false) FROM branch_input");
	} else {
		parser.ParseQuery(strings ? "SELECT CASE WHEN flag THEN lower(s) ELSE upper(s) END FROM branch_input"
		                          : "SELECT CASE WHEN flag THEN length(s) ELSE bit_length(s) END FROM branch_input");
	}
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	const auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider);
	auto selected = engine.Optimize(root, required);
	REQUIRE(selected.best);
	const auto &cost = *selected.best;
	REQUIRE(cost.input.operation == CostOperation::PROJECTION);
	auto op = memo.CopyRepresentativePlan(cost.expression);
	auto expr = ExpressionIterator::PreorderReplace<BoundColumnRefExpression>(
	    std::move(op->expressions.at(0)), [](const BoundColumnRefExpression &ref) {
		    return make_uniq<BoundReferenceExpression>(ref.GetReturnType(),
		                                               ref.GetReturnType() == LogicalType::BOOLEAN ? 0 : 1);
	    });
	ExpressionExecutor evaluator(*con.context, *expr);
	const auto vector_bytes = GetTypeIdSize(expr->GetReturnType().InternalType()) * STANDARD_VECTOR_SIZE;
	DataChunk input, output;
	input.Initialize(Allocator::DefaultAllocator(), {LogicalType::BOOLEAN, LogicalType::VARCHAR});
	output.Initialize(Allocator::DefaultAllocator(), {expr->GetReturnType()});
	for (const idx_t true_rows : {2, 4, 0}) {
		CAPTURE(true_rows);
		input.Reset();
		output.Reset();
		for (idx_t i = 0; i < 4; i++) {
			if (coalesce && i >= true_rows) {
				input.data[0].Append(Value(LogicalType::BOOLEAN));
				input.data[1].Append(Value(LogicalType::VARCHAR));
				continue;
			}
			input.data[0].Append(Value::BOOLEAN(i < true_rows));
			input.data[1].Append(Value("AbAbAbAbAbAbAbAb"));
		}
		input.CheckCardinality(4);
		evaluator.Execute(input, output);
		const auto &branches = evaluator.GetStates().at(0)->root_state->intermediate_chunk.data;
		reference_set_t<const VectorBuffer> buffers;
		idx_t bytes = 0;
		auto observe = [&](const Vector &v) {
			REQUIRE(v.GetBufferRef());
			REQUIRE(buffers.insert(*v.GetBufferRef()).second);
			bytes += v.GetAllocationSize();
		};
		observe(output.data[0]);
		if (!coalesce) {
			observe(branches.at(1));
			observe(branches.at(2));
		}
		for (idx_t i = 0; i < 4; i++) {
			const bool first = i < true_rows;
			if (coalesce) {
				CHECK(output.GetValue(0, i) ==
				      (strings ? Value(first ? "AbAbAbAbAbAbAbAb" : "fallback") : Value::BOOLEAN(first)));
				continue;
			}
			CHECK(output.GetValue(0, i) ==
			      (strings ? Value(first ? "abababababababab" : "ABABABABABABABAB") : Value::BIGINT(first ? 16 : 128)));
		}
		CAPTURE(bytes, vector_bytes);
		REQUIRE(cost.input.projection_memory_bytes);
		if (!coalesce && strings && true_rows != 2) {
			CHECK(double(bytes) < *cost.input.projection_memory_bytes);
		} else {
			CHECK(double(bytes) == *cost.input.projection_memory_bytes);
		}
		if (coalesce) {
			CHECK(bytes == vector_bytes);
		} else if (!strings) {
			CHECK(bytes == 3 * vector_bytes);
		}
	}
	con.Rollback();
}

TEST_CASE("CBO case conversion widths survive a projection boundary", "[cbo][cbo_native_rules][cbo_cse_candidate]") {
	const bool unicode = GENERATE(false, true);
	const bool lower = GENERATE(false, true);
	CAPTURE(unicode, lower);
	DuckDB db(nullptr);
	Connection con(db);
	const string letters = unicode ? "Ⱥ" : "Az";
	REQUIRE_NO_FAIL(con.Query(
	    "SET threads=1; CREATE TABLE case_input AS SELECT (CASE WHEN i%2=0 THEN 'a' ELSE 'B' END) || repeat('" +
	    letters + "',128) || lpad(i::VARCHAR,3,'0') AS s FROM range(65) t(i)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(lower ? "SELECT upper(v) FROM (SELECT lower(s) v FROM case_input) t"
	                        : "SELECT lower(v) FROM (SELECT upper(s) v FROM case_input) t");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	const auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best);
	REQUIRE(result.best->input.operation == CostOperation::PROJECTION);
	REQUIRE(result.best->children.size() == 1);
	const auto &child = *result.best->children[0];
	REQUIRE(child.input.operation == CostOperation::PROJECTION);
	const auto view = statistics.GetExpressionStatistics(child.expression);
	REQUIRE(view.columns.size() == 1);
	const auto &stats = view.columns[0].statistics;
	REQUIRE(stats);
	CHECK_FALSE(StringStats::HasMinMax(*stats));
	CHECK(StringStats::CanContainUnicode(*stats) == unicode);
	CHECK(result.best->input.projection_memory_bytes);
	REQUIRE(StringStats::HasMaxStringLength(*stats));
	const auto bound = MaxCaseConvertedStringLength(260, unicode);
	CHECK(StringStats::MaxStringLength(*stats) == bound);
	CHECK(result.best->input.extra_cpu_work == 65 * (1 + double(bound) / sizeof(uint64_t)) + 1);
	if (!unicode) {
		REQUIRE(StringStats::MinStringLength(*stats).IsValid());
		CHECK(StringStats::MinStringLength(*stats).GetIndex() == 260);
		REQUIRE(child.input.projection_memory_bytes);
		CHECK(result.best->input.projection_memory_bytes == child.input.projection_memory_bytes);
	}
	con.Rollback();
}

static idx_t CheckProjectionDictionary(ClientContext &context, const PhysicalOperator &root, bool shared) {
	REQUIRE(root.type == PhysicalOperatorType::PROJECTION);
	const auto &compute = shared ? root.GetChildren().at(0).get() : root;
	REQUIRE(compute.type == PhysicalOperatorType::PROJECTION);
	const auto &types = compute.GetChildren().at(0).get().GetTypes();
	REQUIRE(types.size() == 2);
	const idx_t text_slot = types[0] == LogicalType::VARCHAR ? 0 : 1;
	REQUIRE(types[text_slot] == LogicalType::VARCHAR);
	ExpressionExecutor evaluator(context, compute.Cast<PhysicalProjection>().select_list);
	unique_ptr<ExpressionExecutor> forward;
	DataChunk input, intermediate, output;
	input.Initialize(Allocator::DefaultAllocator(), types);
	if (shared) {
		forward = make_uniq<ExpressionExecutor>(context, root.Cast<PhysicalProjection>().select_list);
		compute.InitializeOutputChunk(Allocator::DefaultAllocator(), intermediate);
	}
	root.InitializeOutputChunk(Allocator::DefaultAllocator(), output);
	auto check_references = [&]() {
		if (shared) {
			for (const auto &column : output.data) {
				CHECK_FALSE(column.GetBufferRef());
			}
		}
	};
	check_references();
	auto make_dictionary = [](idx_t size, char letter) {
		auto dictionary = DictionaryVector::CreateReusableDictionary(LogicalType::VARCHAR, size);
		auto writer = FlatVector::Writer<string_t>(dictionary->data, size);
		for (idx_t i = 0; i < size; i++) {
			if (i == 0) {
				writer.WriteNull();
			} else {
				writer.WriteValue(string_t(string(256, letter) + to_string(1000 + i)));
			}
		}
		return dictionary;
	};
	auto execute = [&](const buffer_ptr<DictionaryEntry> &dictionary, idx_t count, idx_t offset, char expected,
	                   bool cached) {
		CAPTURE(shared, count, offset, expected, cached);
		output.Reset();
		input.Reset();
		SelectionVector selection(count);
		for (idx_t i = 0; i < count; i++) {
			selection.set_index(i, (i + offset) % dictionary->data.size());
			input.data[1 - text_slot].Append(Value::BIGINT(NumericCast<int64_t>(i)));
		}
		input.data[text_slot].Dictionary(dictionary, selection, count);
		input.CheckCardinality(count);
		if (shared) {
			intermediate.Reset();
			evaluator.Execute(input, intermediate);
			forward->Execute(intermediate, output);
		} else {
			evaluator.Execute(input, output);
		}
		for (idx_t i = 0; i < count; i++) {
			const auto index = selection.get_index(i);
			const auto value =
			    index == 0 ? Value(LogicalType::VARCHAR) : Value(string(256, expected) + to_string(1000 + index));
			REQUIRE(Value::NotDistinctFrom(output.GetValue(0, i), value));
			REQUIRE(Value::NotDistinctFrom(output.GetValue(1, i), value));
			REQUIRE(output.GetValue(2, i) == Value::BIGINT(NumericCast<int64_t>(i)));
		}
		for (idx_t i = 0; i < 2; i++) {
			REQUIRE((output.data[i].GetVectorType() == VectorType::DICTIONARY_VECTOR) == cached);
		}
		if (cached) {
			const auto &first = DictionaryVector::Child(output.data[0]);
			const auto &second = DictionaryVector::Child(output.data[1]);
			CHECK((first.GetBufferRef() == second.GetBufferRef()) == shared);
			CHECK(first.GetAllocationSize() == second.GetAllocationSize());
		}
	};
	auto entry = [&]() {
		return output.data[0].BufferMutable().Cast<DictionaryBuffer>().GetEntryPtr();
	};
	auto small = make_dictionary(3, 'A');
	execute(small, 4, 0, 'a', true);
	auto previous = entry();
	execute(small, 3, 2, 'a', true);
	CHECK(entry() == previous);
	auto large = make_dictionary(STANDARD_VECTOR_SIZE + 1, 'B');
	execute(large, STANDARD_VECTOR_SIZE / 2, 1, 'b', false);
	execute(small, 3, 1, 'a', true);
	CHECK(entry() == previous);
	execute(large, STANDARD_VECTOR_SIZE, 1, 'b', true);
	CHECK(previous.use_count() == 1);
	auto current = entry();
	execute(large, 3, STANDARD_VECTOR_SIZE, 'b', true);
	CHECK(entry() == current);
	idx_t bytes = 0;
	{
		reference_set_t<const VectorBuffer> buffers;
		for (idx_t i = 0; i < 2; i++) {
			const auto &child = DictionaryVector::Child(output.data[i]);
			if (buffers.insert(*child.GetBufferRef()).second) {
				bytes += child.GetAllocationSize();
			}
		}
		REQUIRE(bytes > STANDARD_VECTOR_SIZE * sizeof(string_t));
	}
	output.Reset();
	check_references();
	if (shared) {
		intermediate.Reset();
	}
	CHECK(current.use_count() == 2);
	for (auto &state : evaluator.GetStates()) {
		state->root_state->ResetDictionaryStates();
	}
	CHECK(current.use_count() == 1);
	execute(large, 3, 0, 'b', false);
	return bytes;
}

TEST_CASE("CBO fixed common expression candidates price and execute the same input",
          "[cbo][cbo_native_rules][cbo_cse_candidate]") {
	const idx_t profile = GENERATE(0, 1, 2, 3, 4, 5, 6, 7, 8);
	const bool length_result = profile == 5 || profile == 6;
	const bool conversion_chain = profile >= 7;
	const idx_t input_rows = profile >= 4 ? 4097 : GENERATE(1, 4097);
	const idx_t depth = profile == 4 ? 3 : profile >= 5 ? 2 : 1;
	const bool strings = profile != 0 && profile != 4;
	const bool uppercase = profile == 3 || profile == 6 || profile == 7;
	const idx_t repeats = strings && profile >= 2 ? 64 : 0;
	const auto length = repeats * 4 + 4;
	CAPTURE(profile, input_rows, length);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE cse_cost AS SELECT i AS a, repeat('AbCd'," +
	                          to_string(repeats) + ") || lpad(i::VARCHAR,4,'0') AS s FROM range(" +
	                          to_string(input_rows) + ") r(i)"));
	con.BeginTransaction();
	string expression = profile == 4 ? "sign(sign(sign(a)))"
	                    : !strings   ? "sign(a)"
	                                 : (uppercase ? "upper(s)" : "lower(s)");
	if (conversion_chain) {
		expression = uppercase ? "upper(lower(s))" : "lower(upper(s))";
	} else if (length_result) {
		expression = "length(" + expression + ")";
	}
	Parser parser(*con.context);
	parser.ParseQuery("SELECT " + expression + " AS x," + expression + " AS y,a FROM cse_cost");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	const auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	const auto original = memo.GetRepresentativeExpressionId(root);
	const auto groups_before = memo.GetGroupCount();
	const auto properties_before = memo.GetLogicalPropertiesVersion(root);
	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeCommonSubExpressionRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	REQUIRE(rules.ApplyRule(original, RuleId(0)) == NativeRuleResult::COMPLETED);
	REQUIRE(rules.GetCandidateRecords().size() == 1);
	const auto shared = rules.GetCandidateRecords()[0].insertion.expression;
	CHECK(memo.GetExpressionGroup(shared) == root);
	CHECK(memo.GetGroupCount() == groups_before + 1);
	CHECK_FALSE(memo.GetLogicalPropertiesVersion(root) == properties_before);

	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider, false);
	const auto selection = engine.Optimize(root, required);
	REQUIRE(selection.outcome == SearchOutcome::COMPLETED);
	REQUIRE(selection.best);
	const auto &context = engine.GetOptimizationContext(selection.best->context);
	optional_ptr<const CostContext> independent;
	optional_ptr<const CostContext> candidate;
	for (const auto &cost : context.cost_contexts) {
		if (!cost->IsExecutable()) {
			continue;
		}
		if (cost->expression == original) {
			independent = cost.get();
		} else if (cost->expression == shared) {
			candidate = cost.get();
		}
	}
	REQUIRE(independent);
	REQUIRE(candidate);
	REQUIRE(independent->input.operation == CostOperation::PROJECTION);
	REQUIRE(candidate->input.operation == CostOperation::VECTOR_PROJECTION);
	REQUIRE(independent->children.size() == 1);
	REQUIRE(candidate->children.size() == 1);
	const auto &compute = *candidate->children[0];
	REQUIRE(compute.input.operation == CostOperation::PROJECTION);
	REQUIRE(compute.children.size() == 1);
	CHECK(compute.children[0]->id == independent->children[0]->id);
	CHECK(compute.input.output.local_rows == independent->input.output.local_rows);
	const auto rows_costed = compute.input.output.local_rows;
	REQUIRE(rows_costed == double(input_rows));
	const auto batches = std::ceil(rows_costed / double(STANDARD_VECTOR_SIZE));
	const auto byte_work = strings ? (conversion_chain ? 2 : 1) * double(length) / sizeof(uint64_t) : 0;
	CHECK(independent->input.extra_cpu_work == 2 * (depth + byte_work) * rows_costed + 3 * batches);
	CHECK(compute.input.extra_cpu_work == (depth + byte_work) * rows_costed + 2 * batches);
	CHECK(candidate->input.extra_cpu_work == 3 * batches);
	CHECK(selection.best->expression == (input_rows == 1 && repeats == 0 ? original : shared));
	SearchEngine pruned(memo, statistics, budget, provider);
	const auto pruned_selection = pruned.Optimize(root, required);
	REQUIRE(pruned_selection.outcome == SearchOutcome::COMPLETED);
	REQUIRE(pruned_selection.best);
	CHECK(pruned_selection.best->expression == selection.best->expression);
	CHECK(pruned_selection.best->cost.total == selection.best->cost.total);

	if (input_rows == 1 && repeats == 0) {
		// A single short value makes independent evaluation cheaper in the absence of memory pressure.
		REQUIRE(selection.best->expression == original);
		REQUIRE(independent->cost.deferred_memory);
		REQUIRE(candidate->cost.deferred_memory);
		REQUIRE(candidate->cost.total > independent->cost.total);
		REQUIRE(independent->cost.peak_memory_bytes > candidate->cost.peak_memory_bytes);
		const auto shared_peak = candidate->cost.peak_memory_bytes;
		const auto independent_peak = independent->cost.peak_memory_bytes;
		REQUIRE(shared_peak > independent->cost.GetRequiredPeakMemory());
		for (const auto limit : {shared_peak - 1, shared_peak, independent_peak - 1, independent_peak}) {
			CAPTURE(limit, shared_peak, independent_peak);
			// With both conditional peaks over budget, the cheaper plan remains executable.
			const auto expected = limit >= shared_peak && limit < independent_peak ? candidate : independent;
			SearchEnvironment memory_bound;
			memory_bound.resources.memory_limit_bytes = limit;
			for (const bool pruning : {false, true}) {
				CAPTURE(pruning);
				SearchEngine bounded(memo, statistics, budget, provider, pruning);
				const auto constrained = bounded.Optimize(root, required, memory_bound);
				REQUIRE(constrained.outcome == SearchOutcome::COMPLETED);
				REQUIRE(constrained.best);
				CHECK(constrained.best->expression == expected->expression);
				CHECK(constrained.best->cost.total == expected->cost.total);
				CHECK(constrained.best->cost.peak_memory_bytes == expected->cost.peak_memory_bytes);
				const auto &alternatives = bounded.GetOptimizationContext(constrained.best->context).cost_contexts;
				for (const auto alternative : {independent, candidate}) {
					const auto found = std::find_if(alternatives.begin(), alternatives.end(), [&](const auto &cost) {
						return cost->expression == alternative->expression && cost->IsExecutable();
					});
					REQUIRE(found != alternatives.end());
					CHECK((*found)->cost.GetRequiredPeakMemory() <= limit);
					CHECK((*found)->cost.peak_memory_bytes == alternative->cost.peak_memory_bytes);
				}
			}
		}
	}

	if (depth > 1) {
		for (auto cost : {independent.get(), &compute}) {
			auto op = memo.CopyRepresentativePlan(cost->expression);
			const idx_t roots = cost == &compute ? 1 : 2;
			vector<unique_ptr<Expression>> expressions;
			for (idx_t i = 0; i < roots; i++) {
				expressions.push_back(ExpressionIterator::PreorderReplace<BoundColumnRefExpression>(
				    std::move(op->expressions.at(i)), [](const BoundColumnRefExpression &ref) {
					    return make_uniq<BoundReferenceExpression>(ref.GetReturnType(), 0);
				    }));
			}
			ExpressionExecutor evaluator(*con.context, expressions);
			DataChunk input, output;
			if (strings) {
				input.Initialize(Allocator::DefaultAllocator(), {LogicalType::VARCHAR});
				for (idx_t row = 0; row < STANDARD_VECTOR_SIZE; row++) {
					input.data[0].Append(Value(string(length, uppercase ? 'a' : 'A')));
				}
				input.CheckCardinality(STANDARD_VECTOR_SIZE);
			} else {
				input.Initialize(Allocator::DefaultAllocator(), {LogicalType::BIGINT});
				input.data[0].Append(Value::BIGINT(-1));
				input.data[0].Append(Value::BIGINT(1));
				input.CheckCardinality(2);
			}
			output.Initialize(Allocator::DefaultAllocator(),
			                  vector<LogicalType>(roots, expressions[0]->GetReturnType()));
			evaluator.Execute(input, output);
			reference_set_t<const VectorBuffer> buffers;
			idx_t bytes = 0;
			for (idx_t i = 0; i < roots; i++) {
				optional_ptr<const ExpressionState> node = evaluator.GetStates().at(i)->root_state.get();
				optional_ptr<const Vector> value = output.data[i];
				for (idx_t j = 0; j < depth; j++) {
					REQUIRE(value->GetBufferRef());
					REQUIRE(buffers.insert(*value->GetBufferRef()).second);
					bytes += value->GetAllocationSize();
					value = node->intermediate_chunk.data.at(0);
					node = node->child_states.at(0).get();
				}
				CHECK(value->GetBufferRef() == input.data[0].GetBufferRef());
			}
			if (strings) {
				REQUIRE(bytes > roots * (depth - idx_t(length_result)) * sizeof(string_t) * STANDARD_VECTOR_SIZE);
				CHECK_FALSE(candidate->input.projection_memory_bytes);
			} else {
				REQUIRE(bytes == roots * depth * STANDARD_VECTOR_SIZE);
			}
			REQUIRE(cost->input.projection_memory_bytes);
			CHECK(*cost->input.projection_memory_bytes == double(bytes));
		}
	}
	idx_t independent_dictionary_bytes = 0;
	idx_t independent_bytes = 0;
	for (const auto cost : {independent, candidate}) {
		CAPTURE(cost.get() == candidate.get(), cost->cost.total, cost->cost.cpu_work, cost->cost.read_bytes,
		        cost->cost.peak_memory_bytes, cost->input.extra_cpu_work, cost->id == selection.best->id);
		CHECK(std::isfinite(cost->cost.total));
		CHECK(selection.best->cost.total <= cost->cost.total);
		auto fixed = NativePlanSelection::ExtractPhysicalTree(memo, root, *cost, provider, budget, *planner.binder);
		PreparedStatementData data(StatementType::SELECT_STATEMENT);
		data.types = fixed->output_types;
		data.physical_plan = SealAndTranslate(*con.context, std::move(fixed));
		if (profile == 2 && input_rows > 1) {
			const bool shared_plan = cost.get() == candidate.get();
			const auto bytes = CheckProjectionDictionary(*con.context, data.physical_plan->Root(), shared_plan);
			if (shared_plan) {
				CHECK(independent_dictionary_bytes == 2 * bytes);
			} else {
				independent_dictionary_bytes = bytes;
			}
		}
		AggregateCandidateCollector collector(data, input_rows > 1 ? 2 : 0);
		AggregateCandidateExecutor executor(*con.context);
		executor.Initialize(collector);
		auto start = std::chrono::steady_clock::now();
		for (;;) {
			const auto state = executor.ExecuteTask();
			if (IsTerminal(state)) {
				REQUIRE(state == QueryResultState::FINISHED);
				break;
			}
			REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
			if (state == QueryResultState::BLOCKED || state == QueryResultState::NO_TASKS_AVAILABLE) {
				executor.WaitForTask();
			}
		}
		executor.CancelTasks();
		const auto &state = collector.sink_state->Cast<AggregateCandidateRows>();
		const auto &rows = state.rows;
		REQUIRE(rows.size() == input_rows);
		if (input_rows == 1) {
			CHECK(state.peak_output_buffers == 0);
		} else if (cost.get() == independent.get()) {
			CHECK(state.peak_output_buffers == 2);
			independent_bytes = state.peak_output_buffer_bytes;
		} else {
			CHECK(state.peak_output_buffers == 1);
			const LogicalType type = length_result ? LogicalType::BIGINT
			                         : strings     ? LogicalType::VARCHAR
			                                       : LogicalType::TINYINT;
			const auto vector_bytes = GetTypeIdSize(type.InternalType()) * STANDARD_VECTOR_SIZE;
			if (strings && !length_result && length > string_t::INLINE_LENGTH) {
				CHECK(state.peak_output_buffer_bytes > vector_bytes);
			} else {
				CHECK(state.peak_output_buffer_bytes == vector_bytes);
			}
			CHECK(independent_bytes == 2 * state.peak_output_buffer_bytes);
			if (!strings) {
				REQUIRE(independent->input.projection_memory_bytes);
				REQUIRE(compute.input.projection_memory_bytes);
				CHECK(*independent->input.projection_memory_bytes == double(depth * independent_bytes));
				CHECK(*compute.input.projection_memory_bytes == double(depth * state.peak_output_buffer_bytes));
				CHECK_FALSE(candidate->input.projection_memory_bytes);
			}
		}
		string prefix;
		for (idx_t i = 0; i < repeats; i++) {
			prefix += uppercase ? "ABCD" : "abcd";
		}
		for (idx_t i = 0; i < rows.size(); i++) {
			auto suffix = to_string(i);
			const auto expected = length_result ? Value::BIGINT(NumericCast<int64_t>(length))
			                      : strings     ? Value(prefix + string(4 - suffix.size(), '0') + suffix)
			                                    : Value::TINYINT(i > 0);
			REQUIRE(rows[i].size() == 3);
			REQUIRE(rows[i][0] == expected);
			REQUIRE(rows[i][1] == expected);
			REQUIRE(rows[i][2] == Value::BIGINT(NumericCast<int64_t>(i)));
		}
	}
	con.Rollback();
}

TEST_CASE("CBO projection scan widths stop at an unrelated scalar", "[cbo][cbo_native_rules][cbo_cse_candidate]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(
	    "SELECT upper(lower(upper(s))), lower(reverse(upper(s))), lower(reverse(s)) FROM (VALUES ('abc')) t(s)");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	const auto scalar = NativeScalarProperties::Derive(*planner.plan, []() {});
	REQUIRE(scalar.string_scan_inputs.size() == 4);
	for (const auto &scan : scalar.string_scan_inputs) {
		CHECK(scan.materializes);
		CHECK(scan.binding == scalar.string_scan_inputs[0].binding);
	}
	con.Rollback();
}

TEST_CASE("CBO case conversion width covers every native Unicode mapping", "[cbo][cbo_cse_candidate]") {
	idx_t max_width[5] = {};
	for (int32_t cp = 0; cp <= 0x10FFFF; cp++) {
		if (cp >= 0xD800 && cp <= 0xDFFF) {
			continue;
		}
		const auto width = Utf8Proc::CodepointLength(cp);
		const auto mapped_width = MaxValue(Utf8Proc::CodepointLength(Utf8Proc::CodepointToLower(cp)),
		                                   Utf8Proc::CodepointLength(Utf8Proc::CodepointToUpper(cp)));
		max_width[width] = MaxValue(max_width[width], idx_t(mapped_width));
	}
	// A chain cannot leave ASCII or map a code point of at most three bytes to four.
	CHECK(max_width[1] == 1);
	CHECK(max_width[2] <= 3);
	CHECK(max_width[3] <= 3);
	for (const uint32_t width : {2, 3, 4}) {
		CAPTURE(width);
		CHECK(max_width[width] <= MaxCaseConvertedStringLength(width, true));
	}
	CHECK(MaxCaseConvertedStringLength(1034, false) == 1034);
	CHECK(MaxCaseConvertedStringLength(1000, true) == 1500);
	CHECK(MaxCaseConvertedStringLength(NumericLimits<uint32_t>::Maximum(), true) == string_t::MAX_STRING_SIZE);
}

TEST_CASE("CBO fixed common expression candidates admit and release wide projection buffers",
          "[cbo][cbo_native_rules][cbo_cse_candidate]") {
#ifndef DUCKDB_NO_THREADS
	const auto profile = GENERATE(0, 1, 2, 3, 4, 5);
#else
	const auto profile = GENERATE(0, 1, 2, 4);
#endif
	const bool lengths = profile >= 4;
	const idx_t length_columns = lengths ? 8 : 0;
	const bool parallel = profile == 3 || profile == 5;
	const idx_t workers = parallel ? 2 : 1;
	const auto unicode = profile != 0;
	const idx_t repetitions = unicode ? 495 : 256;
	const string input_prefix = profile == 0 ? "AbCd" : profile == 2 ? "ȿ" : "Ⱥ";
	const string output_prefix = profile == 0 ? "abcd" : profile == 2 ? "Ȿ" : "ⱥ";
	const string function = profile == 2 ? "upper" : "lower";
	CAPTURE(profile);
	DuckDB db(nullptr);
	Connection con(db);
	const idx_t input_rows = 2 * STANDARD_VECTOR_SIZE + 1;
	const string inputs = lengths ? "i::BIGINT::BIT AS bits, encode(lpad(i::VARCHAR,10,'0')) AS bytes, " : "";
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET memory_limit='64MB'; SET temp_directory=''; "
	                          "CREATE TABLE cse_memory AS SELECT i AS id, " +
	                          inputs + "repeat('" + input_prefix + "'," + to_string(repetitions) +
	                          ") || "
	                          "lpad(i::VARCHAR,10,'0') AS s FROM range(" +
	                          to_string(input_rows) + ") r(i)"));
	if (parallel) {
		REQUIRE_NO_FAIL(con.Query("SET threads=2; SET preserve_insertion_order=false"));
		ClientConfig::GetConfig(*con.context).verify_parallelism = true;
	}
	con.BeginTransaction();
	Parser parser(*con.context);
	const string extra = lengths ? "length(s), length_grapheme(s), strlen(s), bit_length(s), length(bits), "
	                               "bit_length(bits), octet_length(bits), octet_length(bytes), "
	                             : "";
	parser.ParseQuery("SELECT " + function + "(s) AS x, " + function + "(s) AS y, " + extra + "id FROM cse_memory");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	const auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	const auto original = memo.GetRepresentativeExpressionId(root);
	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeCommonSubExpressionRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	REQUIRE(rules.ApplyRule(original, RuleId(0)) == NativeRuleResult::COMPLETED);
	REQUIRE(rules.GetCandidateRecords().size() == 1);
	const auto shared = rules.GetCandidateRecords()[0].insertion.expression;

	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEnvironment environment;
	environment.topology.workers_per_host = workers;
	environment.resources.max_threads = workers;
	SearchEngine engine(memo, statistics, budget, provider, false);
	const auto selection = engine.Optimize(root, required, environment);
	REQUIRE(selection.outcome == SearchOutcome::COMPLETED);
	REQUIRE(selection.best);
	REQUIRE(selection.best->expression == shared);
	optional_ptr<const CostContext> independent;
	for (const auto &cost : engine.GetOptimizationContext(selection.best->context).cost_contexts) {
		if (cost->IsExecutable() && cost->expression == original) {
			independent = *cost;
			break;
		}
	}
	REQUIRE(independent);
	REQUIRE(independent->children.size() == 1);
	REQUIRE(selection.best->children.size() == 1);
	REQUIRE(selection.best->children[0]->children.size() == 1);
	CHECK(selection.best->children[0]->children[0]->id == independent->children[0]->id);
	const auto build = [&](const CostContext &cost) {
		auto fixed = NativePlanSelection::ExtractPhysicalTree(memo, root, cost, provider, budget, *planner.binder);
		auto data = make_uniq<PreparedStatementData>(StatementType::SELECT_STATEMENT);
		data->types = fixed->output_types;
		data->physical_plan = SealAndTranslate(*con.context, std::move(fixed));
		return data;
	};
	auto independent_plan = build(*independent);
	auto shared_plan = build(*selection.best);
	auto &buffers = BufferManager::GetBufferManager(*con.context);
	const auto original_limit = buffers.GetMaxMemory();
	const auto baseline = buffers.GetUsedMemory();
	string prefix;
	for (idx_t i = 0; i < repetitions; i++) {
		prefix += output_prefix;
	}
	CHECK(prefix.size() + 10 == (unicode ? 1495 : 1034));
	const auto execute = [&](PreparedStatementData &data, idx_t expected_buffers, bool interrupt = false) {
		AggregateCandidateCollector collector(data, 2 + length_columns, parallel, interrupt);
		AggregateCandidateExecutor executor(*con.context);
		executor.Initialize(collector);
		const auto run = [&] {
			const auto start = std::chrono::steady_clock::now();
			for (;;) {
				const auto state = executor.ExecuteTask();
				if (IsTerminal(state)) {
					REQUIRE(state == QueryResultState::FINISHED);
					break;
				}
				REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
				if (state == QueryResultState::BLOCKED || state == QueryResultState::NO_TASKS_AVAILABLE) {
					executor.WaitForTask();
				}
			}
		};
		if (interrupt) {
			REQUIRE_THROWS_MATCHES(run(), std::exception,
			                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("Interrupt")));
		} else {
			run();
		}
		executor.CancelTasks();
		const auto &result = collector.sink_state->Cast<AggregateCandidateRows>();
		const auto output_bytes = parallel ? result.overlapping_output_bytes : result.peak_output_buffer_bytes;
		REQUIRE(output_bytes > 0);
		if (parallel) {
			CHECK(output_bytes == 2 * result.peak_output_buffer_bytes);
		}
		if (interrupt) {
			CHECK(result.rows.empty());
			return make_pair(result.peak_pool_bytes, output_bytes);
		}
		REQUIRE(result.rows.size() == input_rows);
		CHECK(result.peak_output_buffers == expected_buffers + length_columns);
		vector<bool> seen(input_rows, false);
		for (idx_t row = 0; row < input_rows; row++) {
			const auto id = result.rows[row][2 + length_columns].GetValue<int64_t>();
			REQUIRE(id >= 0);
			REQUIRE(idx_t(id) < input_rows);
			if (!parallel) {
				CHECK(idx_t(id) == row);
			}
			CHECK_FALSE(seen[idx_t(id)]);
			seen[idx_t(id)] = true;
			const auto suffix = to_string(id);
			const Value expected(prefix + string(10 - suffix.size(), '0') + suffix);
			CHECK(result.rows[row][0] == expected);
			CHECK(result.rows[row][1] == expected);
			if (lengths) {
				const auto chars = Value::BIGINT(NumericCast<int64_t>(repetitions + 10));
				CHECK(result.rows[row][2] == chars);
				CHECK(result.rows[row][3] == chars);
				CHECK(result.rows[row][4] == Value::BIGINT(1000));
				CHECK(result.rows[row][5] == Value::BIGINT(8000));
				CHECK(result.rows[row][6] == Value::BIGINT(64));
				CHECK(result.rows[row][7] == Value::BIGINT(64));
				CHECK(result.rows[row][8] == Value::BIGINT(8));
				CHECK(result.rows[row][9] == Value::BIGINT(10));
			}
		}
		return make_pair(result.peak_pool_bytes, output_bytes);
	};

	const auto independent_peak = execute(*independent_plan, 2);
	REQUIRE(buffers.GetUsedMemory() == baseline);
	const auto shared_peak = execute(*shared_plan, 1);
	REQUIRE(buffers.GetUsedMemory() == baseline);
	CAPTURE(baseline, independent_peak.first, independent_peak.second, shared_peak.first, shared_peak.second);
	const auto length_bytes = workers * length_columns * sizeof(int64_t) * STANDARD_VECTOR_SIZE;
	CHECK(independent_peak.second + length_bytes == 2 * shared_peak.second);
	if (lengths) {
		CHECK(selection.best->input.projection_memory_bytes.value_or(0) == double(length_bytes));
		CHECK(selection.best->children[0]->input.projection_memory_bytes.value_or(0) ==
		      double(shared_peak.second - length_bytes));
	}
	REQUIRE(independent_peak.first > shared_peak.first);
	REQUIRE(shared_peak.first > baseline);
	if (parallel) {
		CHECK(execute(*shared_plan, 1, true).second == shared_peak.second);
		REQUIRE(buffers.GetUsedMemory() == baseline);
		con.context->ClearInterrupt();
	}

	const auto tight_limit = shared_peak.first + (independent_peak.first - shared_peak.first) / 2;
	CAPTURE(tight_limit);
	buffers.SetMemoryLimit(tight_limit);
	REQUIRE_THROWS_MATCHES(execute(*independent_plan, 2), std::exception,
	                       ExceptionMatches(ExceptionType::OUT_OF_MEMORY, Catch::Contains("allocate")));
	REQUIRE(buffers.GetUsedMemory() == baseline);
	// Direct executor calls bypass client query cleanup after failure.
	con.context->ClearInterrupt();
	const auto shared_retry = execute(*shared_plan, 1);
	CHECK(shared_retry.second == shared_peak.second);
	if (!parallel) {
		CHECK(shared_retry.first == shared_peak.first);
	}
	REQUIRE(buffers.GetUsedMemory() == baseline);
	buffers.SetMemoryLimit(original_limit);
	const auto independent_retry = execute(*independent_plan, 2);
	CHECK(independent_retry.second == independent_peak.second);
	if (!parallel) {
		CHECK(independent_retry.first == independent_peak.first);
	}
	REQUIRE(buffers.GetUsedMemory() == baseline);

	REQUIRE(independent->cost.deferred_memory);
	REQUIRE(selection.best->cost.deferred_memory);
	CHECK(independent->cost.deferred_memory->conditional_peak_bytes == double(independent_peak.second));
	CHECK(selection.best->cost.deferred_memory->conditional_peak_bytes == double(shared_peak.second));
	CHECK(independent->cost.GetRequiredPeakMemory() == selection.best->cost.GetRequiredPeakMemory());
	CHECK(selection.best->cost.spill_bytes == 0);
	SearchEnvironment limited = environment;
	limited.resources.memory_limit_bytes = double(tight_limit - baseline);
	for (const bool pruning : {false, true}) {
		CAPTURE(pruning);
		SearchEngine bounded(memo, statistics, budget, provider, pruning);
		const auto result = bounded.Optimize(root, required, limited);
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(result.best);
		CHECK(result.best->expression == shared);
		CHECK(result.best->cost.peak_memory_bytes < limited.resources.memory_limit_bytes);
		const auto &alternatives = bounded.GetOptimizationContext(result.best->context).cost_contexts;
		const auto over_limit = std::find_if(alternatives.begin(), alternatives.end(), [&](const auto &cost) {
			return cost->expression == original && cost->IsExecutable();
		});
		REQUIRE(over_limit != alternatives.end());
		CHECK((*over_limit)->cost.peak_memory_bytes > limited.resources.memory_limit_bytes);
		CHECK((*over_limit)->cost.GetRequiredPeakMemory() <= limited.resources.memory_limit_bytes);
	}
	con.Rollback();
}

TEST_CASE("CBO registers native aggregate function and distinct stage alternatives",
          "[cbo][cbo_native_rules][cbo_a58_aggregate_alternatives]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE rule_aggregate(k INTEGER,v INTEGER,w INTEGER,s VARCHAR); "
	                          "INSERT INTO rule_aggregate VALUES "
	                          "(1,10,1,'A'),(1,10,2,'a'),(2,20,2,'B'),(NULL,NULL,3,NULL),(2,30,NULL,'b')"));
	struct Profile {
		string query;
		bool distinct;
		vector<vector<Value>> rows;
	};
	vector<Profile> profiles {
	    {"SELECT count(*),avg(v) FROM (SELECT v FROM rule_aggregate ORDER BY v)",
	     false,
	     {{Value::BIGINT(5), Value::DOUBLE(17.5)}}},
	    {"SELECT k,count(*),avg(v) FROM rule_aggregate WHERE v IS NOT NULL GROUP BY k",
	     false,
	     {{Value::INTEGER(1), Value::BIGINT(2), Value::DOUBLE(10)},
	      {Value::INTEGER(2), Value::BIGINT(2), Value::DOUBLE(25)}}},
	    {"SELECT avg(v),count(v) FROM rule_aggregate", false, {{Value::DOUBLE(17.5), Value::BIGINT(4)}}},
	    {"SELECT sum(v+5) FROM rule_aggregate", false, {{Value::HUGEINT(90)}}},
	    {"SELECT list(v ORDER BY v DESC) FROM rule_aggregate",
	     false,
	     {{Value::LIST(LogicalType::INTEGER, {Value::INTEGER(30), Value::INTEGER(20), Value::INTEGER(10),
	                                          Value::INTEGER(10), Value(LogicalType::INTEGER)})}}},
	    {"SELECT count(DISTINCT v) FROM rule_aggregate", true, {{Value::BIGINT(3)}}},
	    {"SELECT count(DISTINCT v),count(DISTINCT w),sum(v) FROM rule_aggregate",
	     true,
	     {{Value::BIGINT(3), Value::BIGINT(3), Value::HUGEINT(70)}}},
	    {"SELECT count(DISTINCT v) FILTER (WHERE v>10) FROM rule_aggregate", true, {{Value::BIGINT(2)}}},
	    {"SELECT count(DISTINCT s COLLATE nocase) FROM rule_aggregate", true, {{Value::BIGINT(2)}}},
	    {"SELECT count(DISTINCT v),sum(DISTINCT w) FROM rule_aggregate WHERE false",
	     true,
	     {{Value::BIGINT(0), Value(LogicalType::HUGEINT)}}},
	    {"SELECT k,count(DISTINCT v),count(DISTINCT w),sum(v) FROM rule_aggregate GROUP BY k",
	     true,
	     {{Value::INTEGER(1), Value::BIGINT(1), Value::BIGINT(2), Value::HUGEINT(20)},
	      {Value::INTEGER(2), Value::BIGINT(2), Value::BIGINT(1), Value::HUGEINT(50)},
	      {Value(LogicalType::INTEGER), Value::BIGINT(0), Value::BIGINT(1), Value(LogicalType::HUGEINT)}}}};
	auto check_rows = [](QueryResult &result, const vector<vector<Value>> &expected) {
		REQUIRE_NO_FAIL(result);
		REQUIRE(result.RowCount() == expected.size());
		vector<bool> matched(expected.size(), false);
		for (idx_t row = 0; row < result.RowCount(); row++) {
			bool found = false;
			for (idx_t target = 0; target < expected.size(); target++) {
				if (matched[target]) {
					continue;
				}
				REQUIRE(result.ColumnCount() == expected[target].size());
				bool same = true;
				for (idx_t col = 0; col < result.ColumnCount(); col++) {
					REQUIRE(result.GetTypes()[col] == expected[target][col].type());
					same =
					    same && Value::NotDistinctFrom(result.Collection().GetValue(col, row), expected[target][col]);
				}
				if (same) {
					matched[target] = true;
					found = true;
					break;
				}
			}
			REQUIRE(found);
		}
	};
	con.BeginTransaction();
	for (auto &profile : profiles) {
		INFO(profile.query);
		Parser parser(*con.context);
		parser.ParseQuery(profile.query);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		auto input = std::move(planner.plan);
		while (input->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			REQUIRE(input->children.size() == 1);
			auto child = std::move(input->children[0]);
			input = std::move(child);
		}
		Optimizer optimizer(*planner.binder, *con.context);
		auto control = input->Copy(*con.context);
		if (profile.distinct) {
			MultiStageAggregateRewriter generator(optimizer, AggregateRewritePolicy::UNCONDITIONAL, true);
			generator.VisitOperator(control);
			REQUIRE(generator.WasChanged());
		} else {
			AggregateFunctionRewriter generator(optimizer);
			generator.Optimize(control);
			RemoveRedundantOrder order;
			order.Optimize(control);
			REQUIRE(control->type == LogicalOperatorType::LOGICAL_PROJECTION);
		}
		control->ResolveOperatorTypes();
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		auto native = con.Query(make_uniq<LogicalPlanStatement>(std::move(control)));
		check_rows(*native, profile.rows);
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=true"));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(input));
		auto original = memo.GetLogicalGroupExpressions(root)[0];
		NativeRuleRegistry registry;
		RegisterNativeAggregateRules(registry);
		SearchBudget budget(*con.context, 100000);
		NativeRuleSearch search(optimizer, memo, budget, registry);
		REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
		CHECK_FALSE(search.GetCandidateRecords().empty());
		if (profile.distinct) {
			auto triggers = search.GetRuleTriggers().size();
			search.GetMemoSearch().Prepare(1);
			REQUIRE(search.ApplyRule(original, RuleId(2)) == NativeRuleResult::COMPLETED);
			CHECK(search.GetRuleTriggers().size() == triggers);
		}
		REQUIRE(memo.GetLogicalGroupExpressions(root)[0] == original);
		idx_t root_candidates = 0;
		for (const auto &record : search.GetCandidateRecords()) {
			if (memo.ResolveGroup(record.target) != memo.ResolveGroup(root)) {
				continue;
			}
			root_candidates++;
			auto candidate = memo.ExtractLogicalPlan(record.insertion.expression, *planner.binder, budget);
			REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
			auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(candidate)));
			check_rows(*result, profile.rows);
			REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=true"));
		}
		CHECK(root_candidates > 0);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider, false);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		auto selected = engine.Optimize(root, required);
		REQUIRE(selected.outcome == SearchOutcome::COMPLETED);
		REQUIRE(selected.best);
		const auto &context = engine.GetOptimizationContext(selected.best->context);
		bool costed_original = false;
		bool costed_alternative = false;
		for (const auto &cost : context.cost_contexts) {
			if (!cost->IsExecutable()) {
				continue;
			}
			REQUIRE(cost->statistics);
			REQUIRE(cost->baseline_statistics);
			REQUIRE(std::isfinite(cost->cost.total));
			REQUIRE(selected.best->cost.total <= cost->cost.total);
			costed_original |= cost->expression == original;
			costed_alternative |= cost->expression != original;
			auto fixed = NativePlanSelection::ExtractPhysicalTree(memo, root, *cost, provider, budget, *planner.binder);
			PreparedStatementData data(StatementType::SELECT_STATEMENT);
			data.types = fixed->output_types;
			data.physical_plan = SealAndTranslate(*con.context, std::move(fixed));
			AggregateCandidateCollector collector(data);
			AggregateCandidateExecutor executor(*con.context);
			for (idx_t repeat = 0; repeat < 2; repeat++) {
				executor.Initialize(collector);
				auto start = std::chrono::steady_clock::now();
				for (;;) {
					auto state = executor.ExecuteTask();
					if (IsTerminal(state)) {
						REQUIRE(state == QueryResultState::FINISHED);
						break;
					}
					REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
					if (state == QueryResultState::BLOCKED || state == QueryResultState::NO_TASKS_AVAILABLE) {
						executor.WaitForTask();
					}
				}
				executor.CancelTasks();
				const auto &rows = collector.sink_state->Cast<AggregateCandidateRows>().rows;
				REQUIRE(rows.size() == profile.rows.size());
				vector<bool> matched(profile.rows.size(), false);
				for (const auto &row : rows) {
					bool found = false;
					for (idx_t i = 0; i < profile.rows.size(); i++) {
						if (matched[i] || row.size() != profile.rows[i].size()) {
							continue;
						}
						bool same = true;
						for (idx_t col = 0; col < row.size(); col++) {
							same = same && row[col].type() == profile.rows[i][col].type() &&
							       Value::NotDistinctFrom(row[col], profile.rows[i][col]);
						}
						if (same) {
							matched[i] = true;
							found = true;
							break;
						}
					}
					REQUIRE(found);
				}
				executor.Reset();
			}
		}
		REQUIRE(costed_original);
		REQUIRE(costed_alternative);
	}
	con.Rollback();
}

TEST_CASE("CBO native aggregate alternatives respect disabling and atomic budget exhaustion",
          "[cbo][cbo_native_rules][cbo_a58_aggregate_policy]") {
	for (bool distinct : {false, true}) {
		for (idx_t mode = 0; mode < 5; mode++) {
			INFO("distinct " << distinct << " mode " << mode);
			DuckDB db(nullptr);
			Connection con(db);
			REQUIRE_NO_FAIL(
			    con.Query("CREATE TABLE aggregate_policy(v INTEGER); INSERT INTO aggregate_policy VALUES(1)"));
			if (mode == 0) {
				REQUIRE_NO_FAIL(con.Query(distinct ? "SET disabled_optimizers='distinct_aggregate_rewrite'"
				                                   : "SET disabled_optimizers='aggregate_function_rewriter'"));
			} else if (mode == 2) {
				REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
			}
			con.BeginTransaction();
			Parser parser(*con.context);
			parser.ParseQuery(distinct ? "SELECT count(DISTINCT v) FROM aggregate_policy"
			                           : "SELECT avg(v) FROM aggregate_policy");
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			auto input = std::move(planner.plan);
			while (input->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
				auto child = std::move(input->children[0]);
				input = std::move(child);
			}
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(input));
			auto version = memo.GetVersion();
			Optimizer optimizer(*planner.binder, *con.context);
			NativeRuleRegistry registry;
			RegisterNativeAggregateRules(registry);
			SearchBudget budget(*con.context, mode < 3 ? 10000 : mode - 3);
			optional<NativeRulePolicy> policy;
			if (mode == 1) {
				policy = NativeRulePolicy();
				policy->disabled.insert(distinct ? OptimizerType::DISTINCT_AGGREGATE_REWRITE
				                                 : OptimizerType::AGGREGATE_FUNCTION_REWRITER);
			}
			NativeRuleSearch search(optimizer, memo, budget, registry, policy);
			if (mode < 3) {
				REQUIRE(search.ApplyRule(memo.GetLogicalGroupExpressions(root)[0], RuleId(distinct ? 2 : 1)) ==
				        NativeRuleResult::COMPLETED);
				REQUIRE(budget.GetConsumedWork() == 0);
			}
			REQUIRE(search.Explore() == (mode < 3 ? SchedulerResult::COMPLETED : SchedulerResult::BUDGET_EXHAUSTED));
			REQUIRE(search.GetCandidateRecords().empty());
			REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 1);
			REQUIRE(memo.GetVersion() == version);
			if (mode == 2) {
				REQUIRE(budget.GetConsumedWork() == 0);
			}
			con.Rollback();
		}
	}
}

TEST_CASE("CBO distinct aggregate staging preserves volatile evaluation occurrences",
          "[cbo][cbo_native_rules][cbo_a58_aggregate_volatile]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE aggregate_occurrence; "
	                          "CREATE TABLE aggregate_occurrence_input(v INTEGER); "
	                          "INSERT INTO aggregate_occurrence_input VALUES(10),(10),(20),(NULL),(30)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT count(DISTINCT nextval('aggregate_occurrence')),sum(v) FROM aggregate_occurrence_input");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto input = std::move(planner.plan);
	while (input->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		auto child = std::move(input->children[0]);
		input = std::move(child);
	}
	input->ResolveOperatorTypes();
	Optimizer optimizer(*planner.binder, *con.context);
	auto control = input->Copy(*con.context);
	MultiStageAggregateRewriter generator(optimizer, AggregateRewritePolicy::UNCONDITIONAL, true);
	generator.VisitOperator(control);
	REQUIRE(generator.WasChanged());
	control->ResolveOperatorTypes();
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto native = con.Query(make_uniq<LogicalPlanStatement>(std::move(control)));
	REQUIRE_NO_FAIL(*native);
	REQUIRE(native->RowCount() == 1);
	REQUIRE((native->GetTypes() == vector<LogicalType> {LogicalType::BIGINT, LogicalType::HUGEINT}));
	REQUIRE(native->Collection().GetValue(0, 0) == Value::BIGINT(5));
	REQUIRE(native->Collection().GetValue(1, 0) == Value::HUGEINT(70));
	auto before = con.Query("SELECT currval('aggregate_occurrence')");
	REQUIRE_NO_FAIL(*before);
	REQUIRE(before->Collection().GetValue(0, 0) == Value::BIGINT(5));
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=true"));
	{
		Memo raw;
		auto raw_root = raw.InsertLogicalPlan(input->Copy(*con.context));
		auto version = raw.GetVersion();
		NativeRuleRegistry registry;
		RegisterNativeAggregateRules(registry);
		SearchBudget raw_budget(*con.context, 100000);
		NativeRuleSearch search(optimizer, raw, raw_budget, registry);
		REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
		REQUIRE(search.GetCandidateRecords().empty());
		REQUIRE(raw.GetVersion() == version);
		REQUIRE(raw.GetLogicalGroupExpressions(raw_root).size() == 1);
	}
	SearchBudget budget(*con.context, 100000);
	auto types = input->types;
	auto bindings = input->GetColumnBindings();
	input = NativeRuleAdapter::NormalizeInput(optimizer, std::move(input), budget);
	REQUIRE_FALSE(input->expressions[0]->IsVolatile());
	REQUIRE(input->types == types);
	REQUIRE(input->GetColumnBindings() == bindings);
	REQUIRE(input->children[0]->type == LogicalOperatorType::LOGICAL_PROJECTION);
	REQUIRE(input->children[0]->HasVolatileExpressions());
	auto projection_bindings = input->children[0]->GetColumnBindings();
	input = NativeRuleAdapter::NormalizeInput(optimizer, std::move(input), budget);
	REQUIRE(input->children[0]->GetColumnBindings() == projection_bindings);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input));
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	REQUIRE_FALSE(search.GetCandidateRecords().empty());
	auto after = con.Query("SELECT currval('aggregate_occurrence')");
	REQUIRE_NO_FAIL(*after);
	REQUIRE(after->Collection().GetValue(0, 0) == Value::BIGINT(5));
	idx_t executions = 0;
	for (const auto &record : search.GetCandidateRecords()) {
		if (memo.ResolveGroup(record.target) != memo.ResolveGroup(root)) {
			continue;
		}
		auto candidate = memo.ExtractLogicalPlan(record.insertion.expression, *planner.binder, budget);
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(candidate)));
		REQUIRE_NO_FAIL(*actual);
		REQUIRE(actual->RowCount() == 1);
		REQUIRE(actual->Collection().GetValue(0, 0) == Value::BIGINT(5));
		REQUIRE(actual->Collection().GetValue(1, 0) == Value::HUGEINT(70));
		executions++;
		auto sequence = con.Query("SELECT currval('aggregate_occurrence')");
		REQUIRE_NO_FAIL(*sequence);
		REQUIRE(sequence->Collection().GetValue(0, 0) == Value::BIGINT(5 * (1 + executions)));
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=true"));
	}
	REQUIRE(executions > 0);
	con.Rollback();
}

TEST_CASE("CBO public aggregate staging preserves argument order filter and empty evaluation counts",
          "[cbo][cbo_client][cbo_a58_aggregate_public]") {
	for (idx_t quota : {idx_t(0), idx_t(300000)}) {
		for (idx_t kind = 0; kind < 8; kind++) {
			INFO("quota " << quota << " kind " << kind);
			DuckDB db(nullptr);
			Connection con(db);
			REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE aggregate_public(v INTEGER); "
			                          "INSERT INTO aggregate_public VALUES(10),(10),(20),(NULL),(30); "
			                          "CREATE SEQUENCE aggregate_public_seq; CREATE SEQUENCE aggregate_public_seq2; "
			                          "SELECT nextval('aggregate_public_seq'),nextval('aggregate_public_seq2')"));
			vector<string> queries {
			    "SELECT count(DISTINCT nextval('aggregate_public_seq')),sum(v) FROM aggregate_public",
			    "SELECT count(DISTINCT nextval('aggregate_public_seq')),"
			    "sum(DISTINCT nextval('aggregate_public_seq2')) FROM aggregate_public",
			    "SELECT count(DISTINCT v) FILTER (WHERE nextval('aggregate_public_seq')%2=0),sum(v) "
			    "FROM aggregate_public",
			    "SELECT count(DISTINCT nextval('aggregate_public_seq')) FILTER (WHERE false),sum(v) "
			    "FROM aggregate_public",
			    "SELECT first(v ORDER BY nextval('aggregate_public_seq')),count(DISTINCT v) FROM aggregate_public",
			    "SELECT count(DISTINCT (nextval('aggregate_public_seq')%2)),sum(v) FROM aggregate_public",
			    "SELECT count(DISTINCT nextval('aggregate_public_seq')),sum(v) FROM aggregate_public WHERE false",
			    "SELECT count(DISTINCT nextval('aggregate_public_seq')) FILTER (WHERE false) FROM aggregate_public"};
			vector<vector<Value>> expected {
			    {Value::BIGINT(5), Value::HUGEINT(70)},          {Value::BIGINT(5), Value::HUGEINT(20)},
			    {Value::BIGINT(3), Value::HUGEINT(70)},          {Value::BIGINT(0), Value::HUGEINT(70)},
			    {Value::INTEGER(10), Value::BIGINT(3)},          {Value::BIGINT(2), Value::HUGEINT(70)},
			    {Value::BIGINT(0), Value(LogicalType::HUGEINT)}, {Value::BIGINT(0)}};
			REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true; SET debug_cbo_budget=" + std::to_string(quota)));
			con.context->RunFunctionInTransaction([&]() {
				Parser parser(*con.context);
				parser.ParseQuery(queries[kind]);
				Planner planner(*con.context);
				planner.CreatePlan(std::move(parser.statements[0]));
				REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *planner.plan));
				REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
				CostBasedOptimizerOptions options;
				options.optional_work_limit = quota;
				CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
				auto physical = optimizer.Optimize(std::move(planner.plan));
				REQUIRE(physical);
				REQUIRE(optimizer.GetInfo().had_incumbent);
				REQUIRE(optimizer.GetInfo().physical_built);
			});
			auto prepared = con.Prepare(queries[kind]);
			REQUIRE_FALSE(prepared->HasError());
			REQUIRE(prepared->GetStatementProperties().always_require_rebind);
			for (idx_t repeat = 0; repeat < 2; repeat++) {
				auto actual = prepared->Execute();
				REQUIRE_NO_FAIL(*actual);
				REQUIRE(actual->RowCount() == 1);
				REQUIRE(actual->ColumnCount() == expected[kind].size());
				for (idx_t col = 0; col < expected[kind].size(); col++) {
					auto value = expected[kind][col];
					if (repeat && kind == 1 && col == 1) {
						value = Value::HUGEINT(45);
					} else if (repeat && kind == 2 && col == 0) {
						value = Value::BIGINT(1);
					}
					REQUIRE(actual->GetTypes()[col] == value.type());
					REQUIRE(Value::NotDistinctFrom(actual->Collection().GetValue(col, 0), value));
				}
				auto sequence = con.Query("SELECT currval('aggregate_public_seq'),currval('aggregate_public_seq2')");
				REQUIRE_NO_FAIL(*sequence);
				REQUIRE(sequence->Collection().GetValue(0, 0) == Value::BIGINT(1 + (kind == 6 ? 0 : 5 * (repeat + 1))));
				REQUIRE(sequence->Collection().GetValue(1, 0) == Value::BIGINT(1 + (kind == 1 ? 5 * (repeat + 1) : 0)));
			}
		}
	}
}

TEST_CASE("CBO aggregate scalar preparation respects options without evaluating inputs",
          "[cbo][cbo_normalize][cbo_a58_aggregate_staging_options]") {
	for (idx_t mode = 0; mode < 5; mode++) {
		INFO(mode);
		DuckDB db(nullptr);
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE SEQUENCE aggregate_staging_option; "
		                          "SELECT nextval('aggregate_staging_option'); "
		                          "CREATE TABLE aggregate_staging_option_input(v INTEGER); "
		                          "INSERT INTO aggregate_staging_option_input VALUES(10),(NULL)"));
		if (mode == 1) {
			REQUIRE_NO_FAIL(
			    con.Query("SET disabled_optimizers='aggregate_function_rewriter,distinct_aggregate_rewrite'"));
		} else if (mode == 2) {
			REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		} else if (mode == 3) {
			REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='distinct_aggregate_rewrite'"));
		} else if (mode == 4) {
			REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='aggregate_function_rewriter'"));
		}
		const string sql = "SELECT count(DISTINCT nextval('aggregate_staging_option')),sum(v) "
		                   "FROM aggregate_staging_option_input";
		con.context->RunFunctionInTransaction([&]() {
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			auto input = std::move(planner.plan);
			while (input->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
				auto child = std::move(input->children[0]);
				input = std::move(child);
			}
			input->ResolveOperatorTypes();
			auto types = input->types;
			auto bindings = input->GetColumnBindings();
			Optimizer optimizer(*planner.binder, *con.context);
			SearchBudget budget(*con.context, 0);
			input = NativeRuleAdapter::NormalizeInput(optimizer, std::move(input), budget);
			REQUIRE(input->expressions[0]->IsVolatile() == (mode == 1 || mode == 2));
			REQUIRE(input->types == types);
			REQUIRE(input->GetColumnBindings() == bindings);
			REQUIRE(budget.GetConsumedWork() == 0);
			REQUIRE_FALSE(budget.IsExhausted());
		});
		auto before = con.Query("SELECT currval('aggregate_staging_option')");
		REQUIRE_NO_FAIL(*before);
		REQUIRE(before->Collection().GetValue(0, 0) == Value::BIGINT(1));
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
		auto actual = con.Query(sql);
		REQUIRE_NO_FAIL(*actual);
		REQUIRE(actual->RowCount() == 1);
		REQUIRE(actual->Collection().GetValue(0, 0) == Value::BIGINT(2));
		REQUIRE(actual->Collection().GetValue(1, 0) == Value::HUGEINT(10));
		auto after = con.Query("SELECT currval('aggregate_staging_option')");
		REQUIRE_NO_FAIL(*after);
		REQUIRE(after->Collection().GetValue(0, 0) == Value::BIGINT(3));
	}
}

TEST_CASE("CBO wide native DISTINCT alternatives preserve valid query execution",
          "[cbo][cbo_native_rules][cbo_a58_aggregate_width]") {
	for (idx_t width : {idx_t(8), idx_t(64)}) {
		INFO(width);
		DuckDB db(nullptr);
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE aggregate_width(i BIGINT); "
		                          "INSERT INTO aggregate_width VALUES (0),(1),(2),(3),(4)"));
		auto sql = AggregateWidthQuery(width);
		auto check = [&](QueryResult &result) {
			REQUIRE_NO_FAIL(result);
			REQUIRE(result.RowCount() == 1);
			REQUIRE(result.ColumnCount() == width);
			for (idx_t col = 0; col < width; col++) {
				REQUIRE(result.GetTypes()[col] == LogicalType::BIGINT);
				REQUIRE(result.Collection().GetValue(col, 0) == Value::BIGINT(5));
			}
		};
		con.BeginTransaction();
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Optimizer native(*planner.binder, *con.context);
		auto control = planner.plan->Copy(*con.context);
		MultiStageAggregateRewriter generator(native, AggregateRewritePolicy::UNCONDITIONAL, true);
		generator.VisitOperator(control);
		REQUIRE(generator.WasChanged());
		control->ResolveOperatorTypes();
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		auto positive = con.Query(make_uniq<LogicalPlanStatement>(std::move(control)));
		check(*positive);
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=true; SET debug_enable_cbo=true"));
		REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *planner.plan));
		REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
		CostBasedOptimizer optimizer(*planner.binder, *con.context);
		auto physical = optimizer.Optimize(std::move(planner.plan));
		REQUIRE(physical);
		REQUIRE(optimizer.GetInfo().had_incumbent);
		REQUIRE(optimizer.GetInfo().physical_built);
		REQUIRE(optimizer.GetInfo().aggregate_candidates > 0);
		con.Commit();
		auto actual = con.Query(sql);
		check(*actual);
	}
}

TEST_CASE("CBO native DISTINCT generation stops atomically at rule limits and resumes",
          "[cbo][cbo_native_rules][cbo_a58_aggregate_generation_limits]") {
	for (idx_t limit : {idx_t(32), idx_t(128), idx_t(1024), idx_t(4096)}) {
		INFO(limit);
		DuckDB db(nullptr);
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE aggregate_width(i BIGINT); "
		                          "INSERT INTO aggregate_width VALUES (0),(1),(2),(3),(4)"));
		con.BeginTransaction();
		Parser parser(*con.context);
		parser.ParseQuery(AggregateWidthQuery(64));
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		auto input = std::move(planner.plan);
		while (input->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			auto child = std::move(input->children[0]);
			input = std::move(child);
		}
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(input));
		auto original = memo.GetLogicalGroupExpressions(root)[0];
		auto version = memo.GetVersion();
		Optimizer optimizer(*planner.binder, *con.context);
		NativeRuleRegistry registry;
		RegisterNativeAggregateRules(registry);
		SearchBudget budget(*con.context, 100000);
		NativeRulePolicy policy;
		policy.work_limit = limit;
		NativeRuleSearch limited(optimizer, memo, budget, registry, policy);
		REQUIRE(limited.ApplyRule(original, RuleId(2)) == NativeRuleResult::WORK_LIMIT);
		REQUIRE(budget.GetConsumedWork() == limit);
		REQUIRE_FALSE(budget.IsExhausted());
		REQUIRE(limited.GetCandidateRecords().empty());
		REQUIRE(memo.GetVersion() == version);
		REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 1);
		NativeRuleSearch resumed(optimizer, memo, budget, registry);
		REQUIRE(resumed.ApplyRule(original, RuleId(2)) == NativeRuleResult::COMPLETED);
		REQUIRE(budget.GetConsumedWork() > limit);
		REQUIRE(resumed.GetCandidateRecords().size() == 1);
		REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 2);
		auto candidate =
		    memo.ExtractLogicalPlan(resumed.GetCandidateRecords()[0].insertion.expression, *planner.binder, budget);
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(candidate)));
		REQUIRE_NO_FAIL(*actual);
		REQUIRE(actual->RowCount() == 1);
		REQUIRE(actual->ColumnCount() == 64);
		for (idx_t col = 0; col < actual->ColumnCount(); col++) {
			REQUIRE(actual->GetTypes()[col] == LogicalType::BIGINT);
			REQUIRE(actual->Collection().GetValue(col, 0) == Value::BIGINT(5));
		}
		con.Rollback();
	}
}

TEST_CASE("CBO native DISTINCT generation keeps originals when expansion exceeds Memo shape",
          "[cbo][cbo_native_rules][cbo_a58_aggregate_generation_shape]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE aggregate_width(i BIGINT); INSERT INTO aggregate_width VALUES(1)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(AggregateWidthQuery(64));
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto input = std::move(planner.plan);
	while (input->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		auto child = std::move(input->children[0]);
		input = std::move(child);
	}
	Memo memo(20, 1000);
	auto root = memo.InsertLogicalPlan(std::move(input));
	auto version = memo.GetVersion();
	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.ApplyRule(memo.GetLogicalGroupExpressions(root)[0], RuleId(2)) == NativeRuleResult::COMPLETED);
	REQUIRE(budget.GetConsumedWork() > 0);
	REQUIRE_FALSE(budget.IsExhausted());
	REQUIRE(search.GetCandidateRecords().empty());
	REQUIRE(memo.GetVersion() == version);
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 1);
	con.Rollback();
}

TEST_CASE("Native aggregate generation checkpoints propagate cancellation and recover",
          "[cbo][cbo_native_rules][cbo_a58_aggregate_generation_cancel]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE aggregate_width(i BIGINT); "
	                          "INSERT INTO aggregate_width VALUES (0),(1),(2),(3),(4)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(AggregateWidthQuery(64));
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Optimizer optimizer(*planner.binder, *con.context);
	idx_t checkpoints = 0;
	SearchBudget budget(*con.context, 100000);
	auto checkpoint = [&]() {
		if (++checkpoints == 20) {
			con.context->Interrupt();
		}
		budget.CheckInterrupt();
	};
	auto cancelled = planner.plan->Copy(*con.context);
	MultiStageAggregateRewriter generator(optimizer, AggregateRewritePolicy::UNCONDITIONAL, true, nullptr, checkpoint);
	REQUIRE_THROWS_MATCHES(generator.VisitOperator(cancelled), std::exception,
	                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("Interrupted")));
	REQUIRE(checkpoints == 20);
	con.context->ClearInterrupt();
	REQUIRE_FALSE(generator.WasChanged());
	auto recovered = planner.plan->Copy(*con.context);
	MultiStageAggregateRewriter retry(optimizer, AggregateRewritePolicy::UNCONDITIONAL, true);
	retry.VisitOperator(recovered);
	REQUIRE(retry.WasChanged());
	recovered->ResolveOperatorTypes();
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(recovered)));
	REQUIRE_NO_FAIL(*actual);
	REQUIRE(actual->RowCount() == 1);
	REQUIRE(actual->ColumnCount() == 64);
	for (idx_t col = 0; col < actual->ColumnCount(); col++) {
		REQUIRE(actual->Collection().GetValue(col, 0) == Value::BIGINT(5));
	}
	con.Rollback();
}

TEST_CASE("CBO aggregate alternatives consume native order and non-null input contexts",
          "[cbo][cbo_native_rules][cbo_a58_aggregate_context]") {
	for (bool grouped : {false, true}) {
		INFO(grouped);
		DuckDB db(nullptr);
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE aggregate_context(g INTEGER,v BIGINT NOT NULL); "
		                          "INSERT INTO aggregate_context VALUES(1,2),(1,4),(2,9)"));
		con.BeginTransaction();
		Parser parser(*con.context);
		parser.ParseQuery(grouped ? "SELECT g,count(*),avg(v) FROM aggregate_context GROUP BY g"
		                          : "SELECT count(*),avg(v) FROM (SELECT v FROM aggregate_context ORDER BY v)");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		auto input = std::move(planner.plan);
		while (input->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			REQUIRE(input->children.size() == 1);
			auto child = std::move(input->children[0]);
			input = std::move(child);
		}
		input->ResolveOperatorTypes();
		auto suitable = [&](const LogicalOperator &root) {
			bool avg = false;
			bool order = false;
			vector<reference<const LogicalOperator>> pending {root};
			while (!pending.empty()) {
				auto &node = pending.back().get();
				pending.pop_back();
				order |= node.type == LogicalOperatorType::LOGICAL_ORDER_BY;
				if (node.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
					for (auto &expr : node.expressions) {
						avg |= expr->Cast<BoundAggregateExpression>().Function().GetName() == "avg";
					}
				}
				for (auto &child : node.children) {
					pending.push_back(*child);
				}
			}
			return !avg && !order;
		};
		auto check = [&](QueryResult &result) {
			REQUIRE_NO_FAIL(result);
			REQUIRE(result.RowCount() == (grouped ? 2 : 1));
			REQUIRE(result.ColumnCount() == (grouped ? 3 : 2));
			REQUIRE(result.GetTypes().back() == LogicalType::DOUBLE);
			if (!grouped) {
				REQUIRE(result.Collection().GetValue(0, 0) == Value::BIGINT(3));
				REQUIRE(result.Collection().GetValue(1, 0) == Value::DOUBLE(5));
			} else {
				bool first = false;
				bool second = false;
				for (idx_t row = 0; row < result.RowCount(); row++) {
					auto group = result.Collection().GetValue(0, row).GetValue<int32_t>();
					REQUIRE((group == 1 || group == 2));
					REQUIRE(result.Collection().GetValue(1, row) == Value::BIGINT(group == 1 ? 2 : 1));
					REQUIRE(result.Collection().GetValue(2, row) == Value::DOUBLE(group == 1 ? 3 : 9));
					first |= group == 1;
					second |= group == 2;
				}
				REQUIRE(first);
				REQUIRE(second);
			}
		};
		Optimizer optimizer(*planner.binder, *con.context);
		auto control = input->Copy(*con.context);
		AggregateFunctionRewriter native(optimizer);
		native.Optimize(control);
		RemoveRedundantOrder order;
		order.Optimize(control);
		control->ResolveOperatorTypes();
		REQUIRE(suitable(*control));
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		auto positive = con.Query(make_uniq<LogicalPlanStatement>(std::move(control)));
		check(*positive);
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=true"));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(input));
		auto original = memo.GetLogicalGroupExpressions(root)[0];
		NativeRuleRegistry registry;
		RegisterNativeAggregateRules(registry);
		SearchBudget budget(*con.context, 100000);
		NativeRuleSearch search(optimizer, memo, budget, registry);
		REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
		CHECK(memo.GetLogicalGroupExpressions(root)[0] == original);
		bool found = false;
		for (auto &record : search.GetCandidateRecords()) {
			if (record.target != root) {
				continue;
			}
			auto candidate = memo.ExtractLogicalPlan(record.insertion.expression, *planner.binder, budget);
			if (!suitable(*candidate)) {
				continue;
			}
			found = true;
			REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
			auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(candidate)));
			check(*actual);
		}
		CHECK(found);
		con.Rollback();
	}
}

namespace {
struct AggregateContextShape {
	bool avg = false;
	bool order = false;
};

AggregateContextShape InspectAggregateContext(const LogicalOperator &root) {
	AggregateContextShape result;
	vector<reference<const LogicalOperator>> pending {root};
	while (!pending.empty()) {
		auto &node = pending.back().get();
		pending.pop_back();
		result.order |= node.type == LogicalOperatorType::LOGICAL_ORDER_BY;
		if (node.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			for (auto &expr : node.expressions) {
				result.avg |= expr->Cast<BoundAggregateExpression>().Function().GetName() == "avg";
			}
		}
		for (auto &child : node.children) {
			pending.push_back(*child);
		}
	}
	return result;
}

NativeAggregateInput BindAggregateContext(Connection &con, const string &sql) {
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto input = std::move(planner.plan);
	while (input->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		REQUIRE(input->children.size() == 1);
		auto child = std::move(input->children[0]);
		input = std::move(child);
	}
	input->ResolveOperatorTypes();
	return {planner.binder, std::move(input)};
}

string WideAggregateContextQuery() {
	string sql = "SELECT count(*)";
	for (idx_t col = 0; col < 64; col++) {
		sql += ",avg(v+" + std::to_string(col) + ")";
	}
	return sql + " FROM aggregate_context";
}

void CheckWideAggregateContext(QueryResult &result) {
	REQUIRE_NO_FAIL(result);
	REQUIRE(result.RowCount() == 1);
	REQUIRE(result.ColumnCount() == 65);
	REQUIRE(result.Collection().GetValue(0, 0) == Value::BIGINT(3));
	for (idx_t col = 1; col < result.ColumnCount(); col++) {
		REQUIRE(result.GetTypes()[col] == LogicalType::DOUBLE);
		REQUIRE(result.Collection().GetValue(col, 0) == Value::DOUBLE(2 + col));
	}
}
} // namespace

TEST_CASE("Aggregate rewrites reuse the same output while retaining different input orders",
          "[cbo][cbo_native_rules][cbo_aggregate_output]") {
	const bool ordered = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE measures(v BIGINT); INSERT INTO measures VALUES (3),(NULL),(1)"));
	con.BeginTransaction();
	auto input = BindAggregateContext(con, ordered ? "SELECT avg(v) FROM (SELECT v FROM measures ORDER BY v)"
	                                               : "SELECT avg(v) FROM measures");
	Optimizer optimizer(*input.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	auto original = memo.GetLogicalGroupExpressions(root)[0];
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.ApplyRule(original, RuleId(1)) == NativeRuleResult::COMPLETED);
	REQUIRE(search.GetCandidateRecords().size() == 1);
	auto direct = search.GetCandidateRecords().back().insertion.expression;
	REQUIRE(search.ApplyRule(original, RuleId(3)) == NativeRuleResult::COMPLETED);
	REQUIRE(search.GetCandidateRecords().size() == 2);
	auto contextual = search.GetCandidateRecords().back().insertion.expression;
	CHECK((direct != contextual) == ordered);
	auto alternatives = memo.GetLogicalGroupExpressions(root);
	search.GetMemoSearch().Prepare(1);
	REQUIRE(search.ApplyRule(original, RuleId(3)) == NativeRuleResult::COMPLETED);
	CHECK(memo.GetLogicalGroupExpressions(root) == alternatives);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	for (auto expression : {direct, contextual}) {
		auto plan = memo.ExtractLogicalPlan(expression, *input.binder, budget);
		auto shape = InspectAggregateContext(*plan);
		CHECK_FALSE(shape.avg);
		CHECK(shape.order == (ordered && expression == direct));
		auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
		REQUIRE_NO_FAIL(*actual);
		REQUIRE(actual->RowCount() == 1);
		CHECK(actual->Collection().GetValue(0, 0) == Value::DOUBLE(2));
	}
	con.Rollback();
}

TEST_CASE("CBO native aggregate contexts respect policies nullability order consumers and occurrence boundaries",
          "[cbo][cbo_native_rules][cbo_a58_aggregate_context_policy]") {
	for (idx_t mode = 0; mode < 16; mode++) {
		INFO(mode);
		DuckDB db(nullptr);
		Connection con(db);
		const bool nullable = mode == 9 || mode == 10;
		const bool grouped = mode <= 6 || nullable || mode == 13 || mode == 14;
		REQUIRE_NO_FAIL(con.Query(nullable ? "CREATE TABLE aggregate_context(g INTEGER,v BIGINT); "
		                                     "INSERT INTO aggregate_context VALUES(1,2),(1,NULL),(2,9)"
		                                   : "CREATE TABLE aggregate_context(g INTEGER,v BIGINT NOT NULL); "
		                                     "INSERT INTO aggregate_context VALUES(1,2),(1,4),(2,9)"));
		REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE aggregate_context_sequence"));
		if (mode == 3 || mode == 13) {
			REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='common_aggregate'"));
		} else if (mode == 4) {
			REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='statistics_propagation'"));
		} else if (mode == 6) {
			REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='aggregate_function_rewriter'"));
		} else if (mode == 7) {
			REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='redundant_order'"));
		}
		con.BeginTransaction();
		string sql = grouped ? "SELECT g,count(*),avg(v) FROM aggregate_context" : "SELECT count(*),avg(v)";
		if (grouped) {
			if (mode == 10) {
				sql += " WHERE v IS NOT NULL";
			}
			sql += " GROUP BY g";
		} else {
			if (mode == 11) {
				sql += ",first(v)";
			}
			sql += mode == 12 ? " FROM (SELECT nextval('aggregate_context_sequence') AS v FROM aggregate_context "
			                    "ORDER BY v DESC)"
			                  : " FROM (SELECT v FROM aggregate_context ORDER BY v DESC)";
		}
		auto input = BindAggregateContext(con, sql);
		Optimizer optimizer(*input.binder, *con.context);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(input.plan));
		auto original = memo.GetLogicalGroupExpressions(root)[0];
		NativeRuleRegistry registry;
		RegisterNativeAggregateRules(registry);
		NativeRulePolicy policy;
		if (mode == 1 || mode == 13) {
			policy.disabled.insert(OptimizerType::COMMON_AGGREGATE);
		} else if (mode == 2) {
			policy.disabled.insert(OptimizerType::STATISTICS_PROPAGATION);
		} else if (mode == 5) {
			policy.disabled.insert(OptimizerType::AGGREGATE_FUNCTION_REWRITER);
		} else if (mode == 8) {
			policy.disabled.insert(OptimizerType::REDUNDANT_ORDER);
		}
		if (mode == 13) {
			REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers=''"));
		} else if (mode == 14) {
			REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='common_aggregate'"));
		} else if (mode == 15) {
			REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='redundant_order'"));
		}
		SearchBudget budget(*con.context, 100000);
		optional<NativeRulePolicy> frozen = policy;
		if (mode == 3 || mode == 4 || mode == 6 || mode == 7) {
			frozen = nullopt;
		}
		NativeRuleSearch search(optimizer, memo, budget, registry, frozen);
		REQUIRE(search.ApplyRule(original, RuleId(3)) == NativeRuleResult::COMPLETED);
		REQUIRE(memo.GetLogicalGroupExpressions(root)[0] == original);
		const bool rewritten = mode == 0 || (mode >= 7 && mode != 9 && mode != 13);
		if (mode == 5 || mode == 6) {
			REQUIRE(budget.GetConsumedWork() == 0);
			REQUIRE(search.GetCandidateRecords().empty());
		}
		auto check = [&](QueryResult &actual) {
			REQUIRE_NO_FAIL(actual);
			vector<LogicalType> types =
			    grouped ? vector<LogicalType> {LogicalType::INTEGER, LogicalType::BIGINT, LogicalType::DOUBLE}
			            : vector<LogicalType> {LogicalType::BIGINT, LogicalType::DOUBLE};
			if (mode == 11) {
				types.push_back(LogicalType::BIGINT);
			}
			REQUIRE(actual.GetTypes() == types);
			REQUIRE(actual.RowCount() == (grouped ? 2 : 1));
			if (!grouped) {
				REQUIRE(actual.Collection().GetValue(0, 0) == Value::BIGINT(3));
				REQUIRE(actual.Collection().GetValue(1, 0) == Value::DOUBLE(mode == 12 ? 2 : 5));
				if (mode == 11) {
					REQUIRE(actual.Collection().GetValue(2, 0) == Value::BIGINT(9));
				}
			} else {
				bool first = false;
				bool second = false;
				for (idx_t row = 0; row < actual.RowCount(); row++) {
					auto key = actual.Collection().GetValue(0, row).GetValue<int32_t>();
					REQUIRE((key == 1 || key == 2));
					REQUIRE(actual.Collection().GetValue(1, row) == Value::BIGINT(key == 1 && mode != 10 ? 2 : 1));
					REQUIRE(actual.Collection().GetValue(2, row) == Value::DOUBLE(key == 2 ? 9 : nullable ? 2 : 3));
					first |= key == 1;
					second |= key == 2;
				}
				REQUIRE(first);
				REQUIRE(second);
			}
		};
		bool found = false;
		for (auto &record : search.GetCandidateRecords()) {
			auto candidate = memo.ExtractLogicalPlan(record.insertion.expression, *input.binder, budget);
			auto shape = InspectAggregateContext(*candidate);
			REQUIRE(shape.avg == !rewritten);
			if (!grouped) {
				REQUIRE(shape.order == (mode == 7 || mode == 8 || mode == 11));
			}
			found |= !shape.avg;
			REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
			auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(candidate)));
			check(*actual);
		}
		if (search.GetCandidateRecords().empty()) {
			auto base = memo.ExtractLogicalPlan(original, *input.binder, budget);
			REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
			auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(base)));
			check(*actual);
		}
		CHECK(found == rewritten);
		if (mode == 12) {
			auto sequence = con.Query("SELECT currval('aggregate_context_sequence')");
			REQUIRE_NO_FAIL(*sequence);
			REQUIRE(sequence->Collection().GetValue(0, 0) == Value::BIGINT(3));
		}
		con.Rollback();
	}
}

TEST_CASE("Unary aggregate rewriting preserves projection scopes across every checkpoint",
          "[cbo][cbo_native_rules][cbo_function_resume]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE mixed(g INTEGER,v INTEGER); INSERT INTO mixed VALUES(1,5),(1,NULL),(1,3)"));
	con.BeginTransaction();
	auto input =
	    BindAggregateContext(con, "SELECT g,avg(v),sum(v+1),count(v),list(v ORDER BY v) FROM mixed GROUP BY g");
	Optimizer optimizer(*input.binder, *con.context);
	AggregateFunctionRewriter generator(optimizer);
	auto control = input.plan->Copy(*con.context);
	idx_t work = 0;
	generator.Optimize(control, [&]() { work++; });
	control->ResolveOperatorTypes();
	REQUIRE_FALSE(InspectAggregateContext(*control).avg);
	auto plan = std::move(input.plan);
	AggregateFunctionRewriter::UnaryProgress progress;
	struct Yield {};
	bool complete = false;
	idx_t consumed = 0;
	for (idx_t i = 0; i < work && !complete; i++) {
		bool available = true;
		try {
			generator.Optimize(
			    plan,
			    [&]() {
				    if (!available) {
					    throw Yield();
				    }
				    available = false;
				    consumed++;
			    },
			    {}, {}, &progress);
			complete = true;
		} catch (const Yield &) {
		}
	}
	REQUIRE(complete);
	REQUIRE(consumed == work);
	plan->ResolveOperatorTypes();
	REQUIRE(plan->types == control->types);
	REQUIRE_FALSE(InspectAggregateContext(*plan).avg);
	auto shape = [](const LogicalOperator &root) {
		vector<pair<LogicalOperatorType, idx_t>> result;
		reference<const LogicalOperator> node(root);
		for (;;) {
			result.emplace_back(node.get().type, node.get().expressions.size());
			if (node.get().children.empty()) {
				return result;
			}
			node = *node.get().children[0];
		}
	};
	REQUIRE(shape(*plan) == shape(*control));
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto expected = con.Query(make_uniq<LogicalPlanStatement>(std::move(control)));
	auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
	REQUIRE_NO_FAIL(*expected);
	REQUIRE_NO_FAIL(*actual);
	REQUIRE(actual->RowCount() == 1);
	REQUIRE(actual->ColumnCount() == 5);
	for (idx_t i = 0; i < 5; i++) {
		REQUIRE(actual->Collection().GetValue(i, 0) == expected->Collection().GetValue(i, 0));
	}
	con.Rollback();
}

TEST_CASE("DISTINCT staging preserves filtered branches at every generation checkpoint",
          "[cbo][cbo_native_rules][cbo_distinct_resume]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE stage_input(i INTEGER); INSERT INTO stage_input VALUES (0),(1),(1),(2),(3),(NULL)"));
	con.BeginTransaction();
	auto input = BindAggregateContext(con, "SELECT count(DISTINCT i) FILTER(WHERE i>0),count(DISTINCT i) FILTER(WHERE "
	                                       "i<2),count(DISTINCT i%3),sum(i) FROM stage_input");
	Optimizer optimizer(*input.binder, *con.context);
	auto control = input.plan->Copy(*con.context);
	struct FragmentRewriter final : MultiStageAggregateRewriter {
		using MultiStageAggregateRewriter::MultiStageAggregateRewriter;
		void VisitOperator(unique_ptr<LogicalOperator> &) override {
			FAIL("Staging a fragment must not visit the frozen input");
		}
	};
	idx_t work = 0;
	FragmentRewriter serial(optimizer, AggregateRewritePolicy::UNCONDITIONAL, true, nullptr, [&]() { work++; });
	unordered_map<TableIndex, TableIndex> distinct_bindings;
	shared_ptr<MultiStageAggregateRewriter::Progress> progress;
	REQUIRE(serial.RewriteFragment(control, progress, distinct_bindings));
	progress.reset();
	control->ResolveOperatorTypes();
	struct Yield {};
	bool complete = false;
	idx_t consumed = 0;
	for (idx_t i = 0; i < work && !complete; i++) {
		bool available = true;
		FragmentRewriter step(optimizer, AggregateRewritePolicy::UNCONDITIONAL, true, nullptr, [&]() {
			if (!available) {
				throw Yield();
			}
			available = false;
			consumed++;
		});
		try {
			auto changed = step.RewriteFragment(input.plan, progress, distinct_bindings);
			REQUIRE(changed);
			complete = true;
		} catch (const Yield &) {
		}
	}
	REQUIRE(complete);
	REQUIRE(consumed == work);
	CHECK(distinct_bindings.empty());
	progress.reset();
	input.plan->ResolveOperatorTypes();
	REQUIRE(input.plan->types == control->types);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(input.plan)));
	REQUIRE_NO_FAIL(*actual);
	REQUIRE(actual->RowCount() == 1);
	REQUIRE(actual->ColumnCount() == 4);
	const vector<int64_t> expected {3, 2, 3, 7};
	for (idx_t col = 0; col < expected.size(); col++) {
		REQUIRE(actual->Collection().GetValue(col, 0).GetValue<int64_t>() == expected[col]);
	}
	con.Rollback();
}

TEST_CASE("Shared DISTINCT input preserves same-type columns used by filters and aggregate ordering",
          "[cbo][cbo_native_rules][cbo_distinct_resume]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE l(k INTEGER, v INTEGER, pos INTEGER); "
	                          "CREATE TABLE r(k INTEGER, v INTEGER, flag INTEGER); "
	                          "INSERT INTO l VALUES (1,7,3),(2,8,1),(3,NULL,2),(4,7,4); "
	                          "INSERT INTO r VALUES (1,20,1),(1,20,1),(2,30,0),(3,40,1),(4,NULL,NULL)"));
	con.BeginTransaction();
	auto input = BindAggregateContext(con, "SELECT count(DISTINCT l.v) FILTER (WHERE r.flag=1),"
	                                       "sum(DISTINCT r.v),first(l.v ORDER BY l.pos) FROM l JOIN r USING(k)");
	Optimizer optimizer(*input.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 30000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore(root) == SchedulerResult::COMPLETED);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	bool found = false;
	for (auto id : memo.GetLogicalGroupExpressions(root)) {
		if (memo.GetOperatorSnapshot(id).GetOperator().type != LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
			continue;
		}
		found = true;
		auto plan = memo.ExtractLogicalPlan(id, *input.binder, budget);
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(result, 0, {1}));
		REQUIRE(CHECK_COLUMN(result, 1, {90}));
		REQUIRE(CHECK_COLUMN(result, 2, {8}));
	}
	REQUIRE(found);
	con.Rollback();
}

TEST_CASE("DISTINCT staging shares deduplication across column pruning orders", "[cbo][cbo_distinct_resume]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE stage_input(k INTEGER, v INTEGER); "
	                          "INSERT INTO stage_input VALUES (0,3),(1,1),(2,1),(2,NULL),(3,2)"));
	con.BeginTransaction();
	auto input = BindAggregateContext(con, "SELECT count(DISTINCT v) FROM stage_input WHERE k > 0");
	Optimizer optimizer(*input.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	auto outputs = memo.GetOriginalOutputBindings(root);
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	RegisterNativeFilterRules(registry);
	SearchBudget budget(*con.context, 30000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore(root) == SchedulerResult::COMPLETED);

	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	set<idx_t> input_widths;
	set<idx_t> local_groups;
	for (auto id : memo.GetLogicalGroupExpressions(root)) {
		auto &snapshot = memo.GetOperatorSnapshot(id);
		auto &op = snapshot.GetOperator();
		if (op.type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY || op.expressions.size() != 1) {
			continue;
		}
		if (op.expressions.front()->Cast<BoundAggregateExpression>().IsDistinct()) {
			input_widths.insert(snapshot.GetChildOutputBindings().front().size());
			continue;
		}
		CHECK(snapshot.GetOutputBindings() == outputs);
		local_groups.insert(memo.ResolveGroup(memo.GetChildGroups(id).front()).index);
		auto plan = memo.ExtractLogicalPlan(id, *input.binder, budget);
		REQUIRE(plan->children.front()->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(result, 0, {2}));
	}
	CHECK(input_widths == set<idx_t> {1, 2});
	CHECK(local_groups.size() == 1);
	con.Rollback();
}

TEST_CASE("DISTINCT staging resumes with single and shared branches and preserves NULL groups",
          "[cbo][cbo_native_rules][cbo_distinct_resume]") {
	const idx_t slice = GENERATE(1, 2, 7, 63, 64, 65);
	const bool grouped = GENERATE(false, true);
	const bool shared = GENERATE(false, true);
	idx_t outputs = 0;
	if (!shared && grouped) {
		outputs = GENERATE(0, 1, 2);
	}
	CAPTURE(slice, grouped, shared, outputs);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE aggregate_width(i BIGINT); INSERT INTO aggregate_width "
	                          "VALUES(0),(1),(2),(3),(4),(11),(NULL)"));
	con.BeginTransaction();
	auto sql = AggregateWidthQuery(shared ? 16 : 1);
	if (shared && grouped) {
		sql.insert(sql.find(" FROM"), ",count(*),sum(DISTINCT i%10)");
	}
	if (outputs) {
		sql.insert(sql.find(" FROM"), ",sum(DISTINCT i%10)");
	}
	if (outputs == 2) {
		sql.insert(sql.find(" FROM"), ",grouping(i%2)");
	}
	if (grouped) {
		sql += " GROUP BY i%2";
	}
	auto input = BindAggregateContext(con, sql);
	Optimizer optimizer(*input.binder, *con.context);
	Memo memo;
	auto baseline = input.plan->Copy(*con.context);
	baseline->ResolveOperatorTypes();
	REQUIRE(baseline->types == input.plan->types);
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	auto original = memo.GetLogicalGroupExpressions(root)[0];
	auto version = memo.GetVersion();
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	NativeRulePolicy policy;
	policy.disabled = {OptimizerType::PARTIAL_AGGREGATE_PUSHDOWN,
	                   OptimizerType::STATISTICS_PROPAGATION,
	                   OptimizerType::AGGREGATE_FUNCTION_REWRITER,
	                   OptimizerType::COMMON_AGGREGATE,
	                   OptimizerType::UNUSED_COLUMNS,
	                   OptimizerType::SET_OPERATION_AGGREGATE};
	SearchBudget budget(*con.context, 20000);
	NativeRuleSearch search(optimizer, memo, budget, registry, policy);
	auto status = SchedulerResult::BUDGET_EXHAUSTED;
	idx_t stages = 0;
	while (status != SchedulerResult::COMPLETED && stages < (slice < 63 ? 8192 : 128)) {
		const auto before = budget.GetConsumedWork();
		SearchBudget::WorkScope stop(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		status = search.Explore(root);
		stages++;
		REQUIRE(budget.GetConsumedWork() - before <= slice);
		if (search.GetCandidateRecords().empty()) {
			REQUIRE(memo.GetVersion() == version);
		}
	}
	REQUIRE(status == SchedulerResult::COMPLETED);
	REQUIRE(stages > 1);

	REQUIRE(search.GetCandidateRecords().size() == 1);
	Memo serial_memo;
	auto serial_root = serial_memo.InsertLogicalPlan(baseline->Copy(*con.context));
	SearchBudget serial_budget(*con.context, 20000);
	NativeRuleSearch serial(optimizer, serial_memo, serial_budget, registry, policy);
	REQUIRE(serial.Explore(serial_root) == SchedulerResult::COMPLETED);
	REQUIRE(serial.GetCandidateRecords().size() == 1);
	REQUIRE(budget.GetConsumedWork(SearchWork::GENERATE) == serial_budget.GetConsumedWork(SearchWork::GENERATE));
	auto &record = search.GetCandidateRecords().front();
	REQUIRE(record.source == original);
	auto candidate = memo.ExtractLogicalPlan(record.insertion.expression, *input.binder, budget);
	if (shared) {
		REQUIRE(candidate->type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE);
	} else if (outputs == 2) {
		REQUIRE(candidate->type == LogicalOperatorType::LOGICAL_PROJECTION);
		REQUIRE(candidate->expressions.back()->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT);
	} else {
		REQUIRE(candidate->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);
		CHECK(memo.GetOperatorSnapshot(record.insertion.expression).GetOutputBindings() ==
		      memo.GetOriginalOutputBindings(root));
		REQUIRE(candidate->children.size() == 1);
		CHECK(candidate->children.front()->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);
	}
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(candidate)));
	auto expected = con.Query(make_uniq<LogicalPlanStatement>(std::move(baseline)));
	REQUIRE_NO_FAIL(*actual);
	REQUIRE_NO_FAIL(*expected);
	REQUIRE(actual->GetTypes() == expected->GetTypes());
	REQUIRE(actual->RowCount() == (grouped ? 3 : 1));
	REQUIRE(actual->RowCount() == expected->RowCount());
	vector<bool> matched(actual->RowCount(), false);
	for (idx_t row = 0; row < actual->RowCount(); row++) {
		idx_t target = 0;
		if (grouped) {
			while (target < expected->RowCount() &&
			       !Value::NotDistinctFrom(actual->Collection().GetValue(0, row),
			                               expected->Collection().GetValue(0, target))) {
				target++;
			}
		}
		REQUIRE(target < expected->RowCount());
		REQUIRE_FALSE(matched[target]);
		matched[target] = true;
		for (idx_t col = 0; col < actual->ColumnCount(); col++) {
			REQUIRE(Value::NotDistinctFrom(actual->Collection().GetValue(col, row),
			                               expected->Collection().GetValue(col, target)));
		}
	}
	con.Rollback();
}

static NativeRulePolicy WideAggregateFunctionPolicy() {
	NativeRulePolicy policy;
	policy.disabled = {OptimizerType::PARTIAL_AGGREGATE_PUSHDOWN,
	                   OptimizerType::STATISTICS_PROPAGATION,
	                   OptimizerType::DISTINCT_AGGREGATE_REWRITE,
	                   OptimizerType::COMMON_AGGREGATE,
	                   OptimizerType::UNUSED_COLUMNS,
	                   OptimizerType::SET_OPERATION_AGGREGATE};
	return policy;
}

TEST_CASE("Aggregate function rewrites finish wide AVG passes under repeated stage limits",
          "[cbo][cbo_native_rules][cbo_function_resume]") {
	const idx_t slice = GENERATE(1, 2, 7, 63, 64, 65);
	CAPTURE(slice);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE aggregate_context(v BIGINT); "
	                          "INSERT INTO aggregate_context VALUES(1),(3),(5)"));
	con.BeginTransaction();
	auto input = BindAggregateContext(con, WideAggregateContextQuery());
	Optimizer optimizer(*input.binder, *con.context);
	Memo memo;
	auto baseline = input.plan->Copy(*con.context);
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	auto original = memo.GetLogicalGroupExpressions(root)[0];
	auto version = memo.GetVersion();
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	auto policy = WideAggregateFunctionPolicy();
	SearchBudget budget(*con.context, 20000);
	NativeRuleSearch search(optimizer, memo, budget, registry, policy);
	auto status = SchedulerResult::BUDGET_EXHAUSTED;
	idx_t stages = 0;
	while (status != SchedulerResult::COMPLETED && stages < (slice < 63 ? 8192 : 128)) {
		const auto before = budget.GetConsumedWork();
		SearchBudget::WorkScope stop(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		status = search.Explore(root);
		stages++;
		REQUIRE(budget.GetConsumedWork() - before <= slice);
		if (search.GetCandidateRecords().empty()) {
			REQUIRE(memo.GetVersion() == version);
		}
	}
	REQUIRE(status == SchedulerResult::COMPLETED);
	REQUIRE(stages > 1);

	REQUIRE_FALSE(search.GetCandidateRecords().empty());
	REQUIRE(memo.GetOperatorSnapshot(original).GetOperator().expressions.size() == 65);
	Memo serial;
	auto serial_root = serial.InsertLogicalPlan(std::move(baseline));
	SearchBudget full(*con.context, 20000);
	NativeRuleSearch control(optimizer, serial, full, registry, policy);
	REQUIRE(control.Explore(serial_root) == SchedulerResult::COMPLETED);
	auto records = [](const NativeRuleSearch &run) {
		vector<vector<idx_t>> publications;
		vector<vector<idx_t>> by_source;
		for (const auto &record : run.GetCandidateRecords()) {
			vector<idx_t> key {record.source.index,
			                   record.rule.index,
			                   record.target.index,
			                   record.insertion.group.index,
			                   record.insertion.expression.index,
			                   idx_t(record.memo_changed)};
			key.insert(key.end(), record.output_mapping.begin(), record.output_mapping.end());
			by_source.push_back(key);
			// Only a no-op on the original expression may interleave with another source's publications.
			if (record.memo_changed || record.insertion.expression != record.source) {
				key.push_back(record.memo_version);
				publications.push_back(std::move(key));
			}
		}
		std::stable_sort(by_source.begin(), by_source.end(),
		                 [](const vector<idx_t> &a, const vector<idx_t> &b) { return a.front() < b.front(); });
		return make_pair(std::move(publications), std::move(by_source));
	};
	REQUIRE(memo.GetVersion() == serial.GetVersion());
	REQUIRE(records(search) == records(control));
	REQUIRE(budget.GetConsumedWork(SearchWork::GENERATE) == full.GetConsumedWork(SearchWork::GENERATE));
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	idx_t executed = 0;
	for (auto &record : search.GetCandidateRecords()) {
		if (record.insertion.group != root) {
			continue;
		}
		REQUIRE(record.source == original);
		executed++;
		auto plan = memo.ExtractLogicalPlan(record.insertion.expression, *input.binder, budget);
		REQUIRE_FALSE(InspectAggregateContext(*plan).avg);
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
		CheckWideAggregateContext(*result);
	}
	REQUIRE(executed > 0);
	con.Rollback();
}

template <class CHECK_RESULT>
static void CheckAggregateSearchGraph(Connection &con, const string &sql, const NativeRulePolicy &policy,
                                      idx_t publications, idx_t minimum_costs, CHECK_RESULT check) {
	auto run = [&](idx_t slice, bool prune) {
		CAPTURE(slice, prune);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		con.BeginTransaction();
		auto input = BindAggregateContext(con, sql);
		Optimizer optimizer(*input.binder, *con.context);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(input.plan));
		NativeRuleRegistry registry;
		RegisterNativeAggregateRules(registry);
		SearchBudget budget(*con.context, 300000);
		NativeRuleSearch search(optimizer, memo, budget, registry, policy);
		auto status = SchedulerResult::BUDGET_EXHAUSTED;
		for (idx_t i = 0; i < 8192 && status != SchedulerResult::COMPLETED; i++) {
			SearchBudget::WorkScope stop(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			status = search.Explore(root);
		}
		REQUIRE(status == SchedulerResult::COMPLETED);
		REQUIRE(search.GetCandidateRecords().size() == publications);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider, prune);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		auto result = engine.Optimize(root, required);
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(result.best);
		auto graph = InspectCostGraph(memo, engine, *result.best);
		REQUIRE(engine.GetOptimizationContext(result.best->context).cost_contexts.size() >= minimum_costs);
		auto fixed =
		    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *input.binder);
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = SealAndTranslate(*con.context, std::move(fixed));
		owner.properties.always_require_rebind = false;
		con.Commit();
		optional_ptr<PhysicalOperator> selected = owner.physical_plan->Root();
		idx_t calls = 0;
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			REQUIRE(&data.physical_plan->Root() == selected.get());
			calls++;
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			auto rows = prepared->Execute();
			check(*rows);
		}
		config.get_result_collector = nullptr;
		CHECK(calls == 2);
		return graph;
	};
	const auto reference = run(300000, false);
	CheckCostGraph(run(300000, true), reference);
	for (idx_t slice : {1, 2, 7, 63, 64, 65}) {
		CheckCostGraph(run(slice, false), reference);
		CheckCostGraph(run(slice, true), reference);
	}
}

TEST_CASE("CBO wide AVG keeps the cost graph across interleaved rule publications",
          "[cbo][cbo_avg_graph][cbo_exploration_closure]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE aggregate_context(v BIGINT); "
	                          "INSERT INTO aggregate_context VALUES(1),(3),(5)"));
	const auto sql = WideAggregateContextQuery();
	CheckAggregateSearchGraph(con, sql, WideAggregateFunctionPolicy(), 4, 2,
	                          [](QueryResult &rows) { CheckWideAggregateContext(rows); });
}

TEST_CASE("CBO single and double eager alternatives survive interleaved publication",
          "[cbo][cbo_double_eager][cbo_exploration_closure]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	NativeAggregateTables(con);
	const string sql = "SELECT d.k,sum(f.v) FROM native_fact f JOIN native_dim d ON f.k=d.k GROUP BY d.k";
	CheckAggregateSearchGraph(con, sql, NativeRulePolicy(), 2, 3, [](QueryResult &rows) {
		REQUIRE_NO_FAIL(rows);
		REQUIRE(rows.RowCount() == 2);
		idx_t first = rows.Collection().GetValue(0, 0) == Value::INTEGER(1) ? 0 : 1;
		CHECK(rows.Collection().GetValue(0, first) == Value::INTEGER(1));
		CHECK(rows.Collection().GetValue(1, first) == Value::HUGEINT(60));
		CHECK(rows.Collection().GetValue(0, 1 - first) == Value::INTEGER(2));
		CHECK(rows.Collection().GetValue(1, 1 - first).IsNull());
	});
}

TEST_CASE("CBO aggregate function contexts stop atomically at local limits and resume with the same query budget",
          "[cbo][cbo_native_rules][cbo_a58_aggregate_context_budget]") {
	for (idx_t limit : {idx_t(32), idx_t(128), idx_t(512)}) {
		INFO(limit);
		DuckDB db(nullptr);
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE aggregate_context(v BIGINT); "
		                          "INSERT INTO aggregate_context VALUES(1),(3),(5)"));
		con.BeginTransaction();
		auto input = BindAggregateContext(con, WideAggregateContextQuery());
		Optimizer optimizer(*input.binder, *con.context);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(input.plan));
		auto original = memo.GetLogicalGroupExpressions(root)[0];
		auto version = memo.GetVersion();
		NativeRuleRegistry registry;
		RegisterNativeAggregateRules(registry);
		SearchBudget budget(*con.context, 100000);
		NativeRulePolicy policy;
		policy.work_limit = limit;
		NativeRuleSearch limited(optimizer, memo, budget, registry, policy);
		REQUIRE(limited.ApplyRule(original, RuleId(3)) == NativeRuleResult::WORK_LIMIT);
		REQUIRE(budget.GetConsumedWork() == limit);
		REQUIRE_FALSE(budget.IsExhausted());
		REQUIRE(limited.GetCandidateRecords().empty());
		REQUIRE(memo.GetVersion() == version);
		NativeRuleSearch resumed(optimizer, memo, budget, registry);
		REQUIRE(resumed.ApplyRule(original, RuleId(3)) == NativeRuleResult::COMPLETED);
		REQUIRE(resumed.GetCandidateRecords().size() == 1);
		REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 2);
		auto candidate =
		    memo.ExtractLogicalPlan(resumed.GetCandidateRecords()[0].insertion.expression, *input.binder, budget);
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(candidate)));
		CheckWideAggregateContext(*actual);
		con.Rollback();
	}
}

TEST_CASE("CBO aggregate function expansion preserves its original at shape limits",
          "[cbo][cbo_native_rules][cbo_a58_aggregate_context_shape]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE aggregate_context(v BIGINT); INSERT INTO aggregate_context VALUES(1),(3),(5)"));
	con.BeginTransaction();
	auto input = BindAggregateContext(con, WideAggregateContextQuery());
	Optimizer optimizer(*input.binder, *con.context);
	REQUIRE(input.plan->children.size() == 1);
	REQUIRE(input.plan->children[0]->type == LogicalOperatorType::LOGICAL_GET);
	auto control = input.plan->Copy(*con.context);
	AggregateFunctionRewriter native(optimizer);
	native.Optimize(control);
	REQUIRE_FALSE(InspectAggregateContext(*control).avg);
	REQUIRE(control->type == LogicalOperatorType::LOGICAL_PROJECTION);
	Memo memo(2, 1000);
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	auto version = memo.GetVersion();
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.ApplyRule(memo.GetLogicalGroupExpressions(root)[0], RuleId(3)) == NativeRuleResult::COMPLETED);
	REQUIRE_FALSE(budget.IsExhausted());
	REQUIRE(search.GetCandidateRecords().empty());
	REQUIRE(memo.GetVersion() == version);
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 1);
	auto base = memo.ExtractLogicalPlan(memo.GetLogicalGroupExpressions(root)[0], *input.binder, budget);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(base)));
	CheckWideAggregateContext(*actual);
	con.Rollback();
}

TEST_CASE("Native aggregate function work checkpoints propagate interrupt and allow recovery",
          "[cbo][cbo_native_rules][cbo_a58_aggregate_context_cancel]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE aggregate_context(v BIGINT); INSERT INTO aggregate_context VALUES(1),(3),(5)"));
	con.BeginTransaction();
	auto input = BindAggregateContext(con, WideAggregateContextQuery());
	Optimizer optimizer(*input.binder, *con.context);
	SearchBudget budget(*con.context, 100000);
	idx_t checkpoints = 0;
	auto checkpoint = [&]() {
		if (++checkpoints == 200) {
			con.context->Interrupt();
		}
		budget.CheckInterrupt();
	};
	AggregateFunctionRewriter generator(optimizer);
	auto cancelled = input.plan->Copy(*con.context);
	REQUIRE_THROWS_MATCHES(generator.Optimize(cancelled, checkpoint), std::exception,
	                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("Interrupted")));
	REQUIRE(checkpoints == 200);
	con.context->ClearInterrupt();
	auto recovered = input.plan->Copy(*con.context);
	generator.Optimize(recovered);
	recovered->ResolveOperatorTypes();
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(recovered)));
	CheckWideAggregateContext(*actual);
	con.Rollback();
}

TEST_CASE("CBO public aggregate input contexts construct and execute through normal prepared rebind",
          "[cbo][cbo_client][cbo_a58_aggregate_context_public]") {
	const vector<string> queries {
	    "SELECT count(*),avg(v) FROM (SELECT v FROM aggregate_context_public ORDER BY v)",
	    "SELECT g,count(*),avg(v) FROM aggregate_context_public GROUP BY g",
	    "SELECT g,count(*),avg(v) FROM aggregate_context_nullable WHERE v IS NOT NULL GROUP BY g",
	    "SELECT count(*),avg(v),first(v) FROM (SELECT v FROM aggregate_context_public ORDER BY v DESC)",
	    "SELECT avg(v),count(v) FROM aggregate_context_nullable",
	    "SELECT g,avg(v),count(v) FROM aggregate_context_nullable GROUP BY g"};
	const vector<vector<vector<Value>>> expected {{{Value::BIGINT(3), Value::DOUBLE(5)}},
	                                              {{Value::INTEGER(1), Value::BIGINT(2), Value::DOUBLE(3)},
	                                               {Value::INTEGER(2), Value::BIGINT(1), Value::DOUBLE(9)}},
	                                              {{Value::INTEGER(1), Value::BIGINT(1), Value::DOUBLE(2)},
	                                               {Value::INTEGER(2), Value::BIGINT(1), Value::DOUBLE(9)}},
	                                              {{Value::BIGINT(3), Value::DOUBLE(5), Value::BIGINT(9)}},
	                                              {{Value::DOUBLE(5.5), Value::BIGINT(2)}},
	                                              {{Value::INTEGER(1), Value::DOUBLE(2), Value::BIGINT(1)},
	                                               {Value::INTEGER(2), Value::DOUBLE(9), Value::BIGINT(1)}}};
	for (idx_t quota : {idx_t(0), idx_t(300000)}) {
		for (idx_t kind = 0; kind < queries.size(); kind++) {
			CAPTURE(quota, kind);
			DuckDB db(nullptr);
			Connection con(db);
			REQUIRE_NO_FAIL(
			    con.Query("SET threads=1; CREATE TABLE aggregate_context_public(g INTEGER,v BIGINT NOT NULL); "
			              "INSERT INTO aggregate_context_public VALUES(1,2),(1,4),(2,9); "
			              "CREATE TABLE aggregate_context_nullable(g INTEGER,v BIGINT); "
			              "INSERT INTO aggregate_context_nullable VALUES(1,2),(1,NULL),(2,9)"));
			REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true; SET debug_cbo_budget=" + std::to_string(quota)));
			con.context->RunFunctionInTransaction([&]() {
				Parser parser(*con.context);
				parser.ParseQuery(queries[kind]);
				Planner planner(*con.context);
				planner.CreatePlan(std::move(parser.statements[0]));
				REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *planner.plan));
				REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
				CostBasedOptimizerOptions options;
				options.optional_work_limit = quota;
				CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
				auto physical = optimizer.Optimize(std::move(planner.plan));
				REQUIRE(physical);
				REQUIRE(optimizer.GetInfo().had_incumbent);
				REQUIRE(optimizer.GetInfo().physical_built);
				if (quota) {
					REQUIRE(optimizer.GetInfo().aggregate_candidates > 0);
				}
			});
			auto prepared = con.Prepare(queries[kind]);
			REQUIRE_FALSE(prepared->HasError());
			REQUIRE(prepared->GetStatementProperties().always_require_rebind);
			for (idx_t repeat = 0; repeat < 2; repeat++) {
				auto actual = prepared->Execute();
				REQUIRE_NO_FAIL(*actual);
				REQUIRE(actual->RowCount() == expected[kind].size());
				vector<bool> matched(expected[kind].size(), false);
				for (idx_t row = 0; row < actual->RowCount(); row++) {
					bool found = false;
					for (idx_t target = 0; target < expected[kind].size(); target++) {
						if (matched[target]) {
							continue;
						}
						REQUIRE(actual->ColumnCount() == expected[kind][target].size());
						bool same = true;
						for (idx_t col = 0; col < actual->ColumnCount(); col++) {
							REQUIRE(actual->GetTypes()[col] == expected[kind][target][col].type());
							same &= Value::NotDistinctFrom(actual->Collection().GetValue(col, row),
							                               expected[kind][target][col]);
						}
						if (same) {
							matched[target] = true;
							found = true;
							break;
						}
					}
					REQUIRE(found);
				}
			}
		}
	}
}

namespace {
idx_t CommonAggregateCalls(const LogicalOperator &root, const string &name) {
	idx_t result = 0;
	vector<reference<const LogicalOperator>> pending {root};
	while (!pending.empty()) {
		auto &node = pending.back().get();
		pending.pop_back();
		if (node.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			for (auto &expr : node.expressions) {
				result += expr->Cast<BoundAggregateExpression>().Function().GetName() == name;
			}
		}
		for (auto &child : node.children) {
			pending.push_back(*child);
		}
	}
	return result;
}

idx_t CommonAggregateCalls(const cbo::PhysicalExpression &node, const string &name) {
	auto calls = CommonAggregateCalls(*NativeBinding(node).local_operator, name);
	if (name == "sum") {
		calls += CommonAggregateCalls(*NativeBinding(node).local_operator, "sum_no_overflow");
	}
	for (const auto &child : node.children) {
		calls += CommonAggregateCalls(*child, name);
	}
	return calls;
}
} // namespace

TEST_CASE("CBO native common aggregate alternatives share generated helper states without changing result slots",
          "[cbo][cbo_native_rules][cbo_a58_common_aggregate]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE aggregate_common(v INTEGER); "
	                          "INSERT INTO aggregate_common VALUES(10),(10),(20),(NULL),(30)"));
	con.BeginTransaction();
	auto input = BindAggregateContext(con, "SELECT avg(v),count(v) FROM aggregate_common");
	Optimizer optimizer(*input.binder, *con.context);

	auto check = [](QueryResult &result) {
		REQUIRE_NO_FAIL(result);
		REQUIRE(result.GetTypes() == vector<LogicalType> {LogicalType::DOUBLE, LogicalType::BIGINT});
		REQUIRE(result.RowCount() == 1);
		REQUIRE(result.Collection().GetValue(0, 0) == Value::DOUBLE(17.5));
		REQUIRE(result.Collection().GetValue(1, 0) == Value::BIGINT(4));
	};
	auto control = input.plan->Copy(*con.context);
	AggregateFunctionRewriter functions(optimizer);
	functions.Optimize(control);
	control->ResolveOperatorTypes();
	REQUIRE(CommonAggregateCalls(*control, "avg") == 0);
	REQUIRE(CommonAggregateCalls(*control, "count") == 2);
	REQUIRE(CommonAggregateCalls(*control, "sum") == 1);
	auto bindings = control->GetColumnBindings();
	auto types = control->types;
	CommonAggregateOptimizer common;
	common.VisitOperator(*control);
	control->ResolveOperatorTypes();
	REQUIRE(CommonAggregateCalls(*control, "count") == 1);
	REQUIRE(CommonAggregateCalls(*control, "sum") == 1);
	REQUIRE(control->GetColumnBindings() == bindings);
	REQUIRE(control->types == types);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto positive = con.Query(make_uniq<LogicalPlanStatement>(std::move(control)));
	check(*positive);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=true"));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	auto original = memo.GetLogicalGroupExpressions(root)[0];
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	REQUIRE(memo.GetLogicalGroupExpressions(root)[0] == original);
	bool found = false;
	for (auto &record : search.GetCandidateRecords()) {
		if (memo.ResolveGroup(record.target) != memo.ResolveGroup(root)) {
			continue;
		}
		auto candidate = memo.ExtractLogicalPlan(record.insertion.expression, *input.binder, budget);
		if (CommonAggregateCalls(*candidate, "avg") || CommonAggregateCalls(*candidate, "count") != 1 ||
		    CommonAggregateCalls(*candidate, "sum") != 1) {
			continue;
		}
		found = true;
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(candidate)));
		check(*actual);
	}
	CHECK(found);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=true"));
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider, false);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto selected = engine.Optimize(root, required);
	REQUIRE(selected.outcome == SearchOutcome::COMPLETED);
	REQUIRE(selected.best);
	bool shared_costed = false;
	bool native_state_checked = false;
	const auto &context = engine.GetOptimizationContext(selected.best->context);
	for (const auto &cost : context.cost_contexts) {
		if (!cost->IsExecutable()) {
			continue;
		}
		REQUIRE(cost->statistics);
		REQUIRE(cost->baseline_statistics);
		REQUIRE(std::isfinite(cost->cost.total));
		REQUIRE(selected.best->cost.total <= cost->cost.total);
		auto fixed = NativePlanSelection::ExtractPhysicalTree(memo, root, *cost, provider, budget, *input.binder);
		if (CommonAggregateCalls(*fixed, "avg") || CommonAggregateCalls(*fixed, "count") != 1 ||
		    CommonAggregateCalls(*fixed, "sum") != 1) {
			continue;
		}
		shared_costed = true;
		PreparedStatementData data(StatementType::SELECT_STATEMENT);
		data.types = fixed->output_types;
		data.physical_plan = SealAndTranslate(*con.context, std::move(fixed));
		vector<const_reference<PhysicalOperator>> pending {data.physical_plan->Root()};
		while (!pending.empty()) {
			auto &node = pending.back().get();
			pending.pop_back();
			if (node.type == PhysicalOperatorType::UNGROUPED_AGGREGATE) {
				const auto &aggregate = node.Cast<PhysicalUngroupedAggregate>();
				idx_t counts = 0;
				for (auto &expr : aggregate.aggregates) {
					counts += expr->Cast<BoundAggregateExpression>().Function().GetName() == "count";
				}
				REQUIRE(counts == 1);
				REQUIRE(aggregate.aggregates.size() == 2);
				native_state_checked = true;
			}
			for (auto child : node.GetChildren()) {
				pending.push_back(child);
			}
		}
		AggregateCandidateCollector collector(data);
		AggregateCandidateExecutor executor(*con.context);
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			executor.Initialize(collector);
			auto start = std::chrono::steady_clock::now();
			for (;;) {
				auto state = executor.ExecuteTask();
				if (IsTerminal(state)) {
					REQUIRE(state == QueryResultState::FINISHED);
					break;
				}
				REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
				if (state == QueryResultState::BLOCKED || state == QueryResultState::NO_TASKS_AVAILABLE) {
					executor.WaitForTask();
				}
			}
			executor.CancelTasks();
			const auto &rows = collector.sink_state->Cast<AggregateCandidateRows>().rows;
			REQUIRE(rows.size() == 1);
			REQUIRE(rows[0].size() == 2);
			REQUIRE(rows[0][0].type() == LogicalType::DOUBLE);
			REQUIRE(rows[0][1].type() == LogicalType::BIGINT);
			REQUIRE(rows[0][0] == Value::DOUBLE(17.5));
			REQUIRE(rows[0][1] == Value::BIGINT(4));
			executor.Reset();
		}
	}
	REQUIRE(shared_costed);
	REQUIRE(native_state_checked);
	con.Rollback();
}

namespace {
void CommonAggregateTables(Connection &con) {
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE aggregate_common(k INTEGER,v INTEGER,w INTEGER,s VARCHAR); "
	                          "INSERT INTO aggregate_common VALUES "
	                          "(1,10,1,'A'),(1,10,2,'a'),(2,20,2,'B'),(NULL,NULL,3,NULL),(2,30,NULL,'b')"));
}

NativeAggregateInput CommonAggregateInput(Connection &con, const string &sql) {
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Optimizer optimizer(*planner.binder, *con.context);
	AggregateFunctionRewriter functions(optimizer);
	functions.Optimize(planner.plan);
	planner.plan->ResolveOperatorTypes();
	REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
	return {planner.binder, std::move(planner.plan)};
}

void CheckCommonAggregateRows(QueryResult &actual, const vector<vector<Value>> &expected) {
	REQUIRE_NO_FAIL(actual);
	REQUIRE(actual.RowCount() == expected.size());
	vector<bool> matched(expected.size(), false);
	for (idx_t row = 0; row < actual.RowCount(); row++) {
		bool found = false;
		for (idx_t target = 0; target < expected.size(); target++) {
			if (matched[target]) {
				continue;
			}
			REQUIRE(actual.ColumnCount() == expected[target].size());
			bool same = true;
			for (idx_t col = 0; col < actual.ColumnCount(); col++) {
				REQUIRE(actual.GetTypes()[col] == expected[target][col].type());
				same &= Value::NotDistinctFrom(actual.Collection().GetValue(col, row), expected[target][col]);
			}
			if (same) {
				matched[target] = true;
				found = true;
				break;
			}
		}
		REQUIRE(found);
	}
}

string WideCommonAggregateQuery() {
	string sql = "SELECT ";
	for (idx_t col = 0; col < 64; col++) {
		if (col) {
			sql += ",";
		}
		auto argument = "v+" + std::to_string(col);
		sql += "avg(" + argument + "),count(" + argument + ")";
	}
	return sql + " FROM aggregate_common";
}

void CheckWideCommonAggregate(QueryResult &actual) {
	REQUIRE_NO_FAIL(actual);
	REQUIRE(actual.RowCount() == 1);
	REQUIRE(actual.ColumnCount() == 128);
	for (idx_t col = 0; col < 64; col++) {
		REQUIRE(actual.GetTypes()[2 * col] == LogicalType::DOUBLE);
		REQUIRE(actual.GetTypes()[2 * col + 1] == LogicalType::BIGINT);
		REQUIRE(actual.Collection().GetValue(2 * col, 0) == Value::DOUBLE(17.5 + col));
		REQUIRE(actual.Collection().GetValue(2 * col + 1, 0) == Value::BIGINT(4));
	}
}
} // namespace

TEST_CASE("CBO native common aggregate layouts preserve distinct filter order collation and grouping semantics",
          "[cbo][cbo_native_rules][cbo_a58_common_layouts]") {
	struct Profile {
		string sql;
		idx_t counts;
		idx_t lists;
		vector<vector<Value>> rows;
	};
	const vector<Profile> profiles {
	    {"SELECT avg(v),count(v) FROM aggregate_common", 1, 0, {{Value::DOUBLE(17.5), Value::BIGINT(4)}}},
	    {"SELECT avg(v),count(v) FILTER(WHERE v>10) FROM aggregate_common",
	     2,
	     0,
	     {{Value::DOUBLE(17.5), Value::BIGINT(2)}}},
	    {"SELECT avg(v),count(DISTINCT v) FROM aggregate_common", 2, 0, {{Value::DOUBLE(17.5), Value::BIGINT(3)}}},
	    {"SELECT avg(v),count(v),count(v) FILTER(WHERE v>10),count(DISTINCT v) FROM aggregate_common",
	     3,
	     0,
	     {{Value::DOUBLE(17.5), Value::BIGINT(4), Value::BIGINT(2), Value::BIGINT(3)}}},
	    {"SELECT avg(v),count(v),avg(w),count(w) FROM aggregate_common",
	     2,
	     0,
	     {{Value::DOUBLE(17.5), Value::BIGINT(4), Value::DOUBLE(2), Value::BIGINT(4)}}},
	    {"SELECT k,avg(v),count(v) FROM aggregate_common GROUP BY k",
	     1,
	     0,
	     {{Value::INTEGER(1), Value::DOUBLE(10), Value::BIGINT(2)},
	      {Value::INTEGER(2), Value::DOUBLE(25), Value::BIGINT(2)},
	      {Value(LogicalType::INTEGER), Value(LogicalType::DOUBLE), Value::BIGINT(0)}}},
	    {"SELECT avg(v),count(v) FROM aggregate_common WHERE false",
	     1,
	     0,
	     {{Value(LogicalType::DOUBLE), Value::BIGINT(0)}}},
	    {"SELECT list(v ORDER BY v),list(v ORDER BY v DESC) FROM aggregate_common",
	     1,
	     1,
	     {{Value::LIST(LogicalType::INTEGER, {Value::INTEGER(10), Value::INTEGER(10), Value::INTEGER(20),
	                                          Value::INTEGER(30), Value(LogicalType::INTEGER)}),
	       Value::LIST(LogicalType::INTEGER, {Value::INTEGER(30), Value::INTEGER(20), Value::INTEGER(10),
	                                          Value::INTEGER(10), Value(LogicalType::INTEGER)})}}},
	    {"SELECT avg(v),count(v),first(v) FROM (SELECT v FROM aggregate_common ORDER BY v DESC NULLS LAST)",
	     1,
	     0,
	     {{Value::DOUBLE(17.5), Value::BIGINT(4), Value::INTEGER(30)}}},
	    {"SELECT avg(v),count(v) FROM aggregate_common WHERE v>10", 1, 0, {{Value::DOUBLE(25), Value::BIGINT(2)}}},
	    {"SELECT avg(v),count(v),count(DISTINCT s COLLATE nocase),count(DISTINCT s) FROM aggregate_common",
	     3,
	     0,
	     {{Value::DOUBLE(17.5), Value::BIGINT(4), Value::BIGINT(2), Value::BIGINT(4)}}},
	    {"SELECT count(v) AS c,avg(v) AS a,count(v) AS c2 FROM aggregate_common",
	     1,
	     0,
	     {{Value::BIGINT(4), Value::DOUBLE(17.5), Value::BIGINT(4)}}}};
	for (const auto &profile : profiles) {
		INFO(profile.sql);
		DuckDB db(nullptr);
		Connection con(db);
		CommonAggregateTables(con);
		con.BeginTransaction();
		auto input = CommonAggregateInput(con, profile.sql);
		auto types = input.plan->types;
		auto bindings = input.plan->GetColumnBindings();
		auto count_before = CommonAggregateCalls(*input.plan, "count");
		auto list_before = CommonAggregateCalls(*input.plan, "list");
		auto control = input.plan->Copy(*con.context);
		CommonAggregateOptimizer native;
		native.VisitOperator(*control);
		control->ResolveOperatorTypes();
		REQUIRE(CommonAggregateCalls(*control, "count") == profile.counts);
		REQUIRE(CommonAggregateCalls(*control, "list") == profile.lists);
		REQUIRE(control->types == types);
		REQUIRE(control->GetColumnBindings() == bindings);
		const bool changed = count_before != profile.counts || list_before != profile.lists;
		REQUIRE(native.WasChanged() == changed);
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		auto positive = con.Query(make_uniq<LogicalPlanStatement>(std::move(control)));
		CheckCommonAggregateRows(*positive, profile.rows);
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=true"));
		Optimizer optimizer(*input.binder, *con.context);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(input.plan));
		auto original = memo.GetLogicalGroupExpressions(root)[0];
		NativeRuleRegistry registry;
		RegisterNativeAggregateRules(registry);
		SearchBudget budget(*con.context, 100000);
		NativeRuleSearch search(optimizer, memo, budget, registry);
		REQUIRE(search.ApplyRule(original, RuleId(4)) == NativeRuleResult::COMPLETED);
		REQUIRE(memo.GetLogicalGroupExpressions(root)[0] == original);
		if (changed) {
			REQUIRE_FALSE(search.GetCandidateRecords().empty());
		} else {
			REQUIRE(search.GetCandidateRecords().empty());
		}
		auto selected =
		    search.GetCandidateRecords().empty() ? original : search.GetCandidateRecords()[0].insertion.expression;
		auto candidate = memo.ExtractLogicalPlan(selected, *input.binder, budget);
		REQUIRE(CommonAggregateCalls(*candidate, "count") == profile.counts);
		REQUIRE(CommonAggregateCalls(*candidate, "list") == profile.lists);
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(candidate)));
		CheckCommonAggregateRows(*actual, profile.rows);
		con.Rollback();
	}
}

TEST_CASE("CBO native common aggregate policy is independent and frozen without changing original slots",
          "[cbo][cbo_native_rules][cbo_a58_common_policy]") {
	for (idx_t mode = 0; mode < 10; mode++) {
		INFO(mode);
		DuckDB db(nullptr);
		Connection con(db);
		CommonAggregateTables(con);
		con.BeginTransaction();
		auto input = CommonAggregateInput(con, "SELECT avg(v),count(v) FROM aggregate_common");
		Optimizer optimizer(*input.binder, *con.context);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(input.plan));
		auto original = memo.GetLogicalGroupExpressions(root)[0];
		auto version = memo.GetVersion();
		NativeRuleRegistry registry;
		RegisterNativeAggregateRules(registry);
		optional<NativeRulePolicy> policy;
		if (mode == 2 || mode == 4 || mode == 5 || mode == 6 || mode == 9) {
			policy = NativeRulePolicy();
		}
		if (mode == 2 || mode == 6) {
			policy->disabled.insert(OptimizerType::COMMON_AGGREGATE);
		} else if (mode == 4) {
			policy->disabled.insert(OptimizerType::AGGREGATE_FUNCTION_REWRITER);
		}
		if (mode == 1 || mode == 5) {
			REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='common_aggregate'"));
		} else if (mode == 3) {
			REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='aggregate_function_rewriter'"));
		} else if (mode == 8 || mode == 9) {
			REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		}
		SearchBudget budget(*con.context, mode == 7 ? 0 : 100000);
		NativeRuleSearch search(optimizer, memo, budget, registry, policy);
		REQUIRE(search.ApplyRule(original, RuleId(4)) ==
		        (mode == 7 ? NativeRuleResult::BUDGET_EXHAUSTED : NativeRuleResult::COMPLETED));
		const bool shared = mode == 0 || mode == 3 || mode == 4 || mode == 5 || mode == 9;
		if (!shared) {
			REQUIRE(search.GetCandidateRecords().empty());
			REQUIRE(budget.GetConsumedWork() == 0);
			REQUIRE(memo.GetVersion() == version);
		} else {
			REQUIRE(search.GetCandidateRecords().size() == 1);
		}
		REQUIRE(memo.GetLogicalGroupExpressions(root)[0] == original);
		auto selected = shared ? search.GetCandidateRecords()[0].insertion.expression : original;
		auto candidate = memo.ExtractLogicalPlan(selected, *input.binder, budget);
		REQUIRE(CommonAggregateCalls(*candidate, "count") == (shared ? 1 : 2));
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(candidate)));
		CheckCommonAggregateRows(*actual, {{Value::DOUBLE(17.5), Value::BIGINT(4)}});
		con.Rollback();
	}
}

TEST_CASE("Common aggregate remaps each nested reference exactly once across checkpoints",
          "[cbo][cbo_native_rules][cbo_common_resume]") {
	DuckDB db(nullptr);
	Connection con(db);
	CommonAggregateTables(con);
	con.BeginTransaction();
	auto input = CommonAggregateInput(con, "SELECT count(v),count(w),count(*)+count(v) FROM aggregate_common");
	auto &aggr = *input.plan->children.at(0);
	REQUIRE(aggr.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);
	REQUIRE(aggr.expressions.size() == 3);
	// Simulate a helper introduced after binding. Slots 1 and 2 now map to 0 and 1.
	aggr.expressions[1] = aggr.expressions[0]->Copy();
	auto control = input.plan->Copy(*con.context);
	idx_t work = 0;
	CommonAggregateOptimizer native([&]() { work++; });
	native.VisitOperator(*control);
	REQUIRE(native.WasChanged());
	CommonAggregateOptimizer::UnaryProgress progress;
	struct Yield {};
	bool complete = false;
	idx_t consumed = 0;
	for (idx_t i = 0; i < work && !complete; i++) {
		bool available = true;
		CommonAggregateOptimizer step([&]() {
			if (!available) {
				throw Yield();
			}
			available = false;
			consumed++;
		});
		try {
			step.VisitUnary(*input.plan, progress);
			complete = true;
			REQUIRE(step.WasChanged());
		} catch (const Yield &) {
		}
	}
	REQUIRE(complete);
	REQUIRE(consumed == work);
	REQUIRE(aggr.expressions.size() == 2);
	input.plan->ResolveOperatorTypes();
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(input.plan)));
	CheckCommonAggregateRows(*actual, {{Value::BIGINT(4), Value::BIGINT(4), Value::BIGINT(9)}});
	con.Rollback();
}

TEST_CASE("Common aggregate rewrites resume wide projections without replaying column replacements",
          "[cbo][cbo_native_rules][cbo_common_resume]") {
	const idx_t slice = GENERATE(1, 2, 3, 63, 64, 65);
	CAPTURE(slice);
	DuckDB db(nullptr);
	Connection con(db);
	CommonAggregateTables(con);
	con.BeginTransaction();
	auto input = CommonAggregateInput(con, WideCommonAggregateQuery());
	auto types = input.plan->types;
	auto bindings = input.plan->GetColumnBindings();
	auto control = input.plan->Copy(*con.context);
	CommonAggregateOptimizer native;
	native.VisitOperator(*control);
	REQUIRE(native.WasChanged());
	Optimizer optimizer(*input.binder, *con.context);
	Memo memo;
	auto baseline = input.plan->Copy(*con.context);

	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	auto original = memo.GetLogicalGroupExpressions(root)[0];
	auto version = memo.GetVersion();
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	NativeRulePolicy policy;
	policy.disabled = {OptimizerType::PARTIAL_AGGREGATE_PUSHDOWN,
	                   OptimizerType::STATISTICS_PROPAGATION,
	                   OptimizerType::DISTINCT_AGGREGATE_REWRITE,
	                   OptimizerType::AGGREGATE_FUNCTION_REWRITER,
	                   OptimizerType::UNUSED_COLUMNS,
	                   OptimizerType::SET_OPERATION_AGGREGATE};
	SearchBudget budget(*con.context, 20000);
	NativeRuleSearch search(optimizer, memo, budget, registry, policy);
	auto status = SchedulerResult::BUDGET_EXHAUSTED;
	idx_t stages = 0;
	Memo serial_memo;
	auto serial_root = serial_memo.InsertLogicalPlan(std::move(baseline));
	SearchBudget serial_budget(*con.context, 20000);
	NativeRuleSearch serial(optimizer, serial_memo, serial_budget, registry, policy);
	REQUIRE(serial.Explore(serial_root) == SchedulerResult::COMPLETED);
	// Bound the smallest slices by the serial work plus a fixed retry margin.
	const idx_t max_stages = slice <= 2 ? serial_budget.GetConsumedWork() + 128 : (slice == 3 ? 63 * 128 / slice : 128);
	CAPTURE(max_stages, serial_budget.GetConsumedWork(SearchWork::GENERATE));
	while (status != SchedulerResult::COMPLETED && stages < max_stages) {
		const auto before = budget.GetConsumedWork();
		SearchBudget::WorkScope stop(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		status = search.Explore(root);
		stages++;
		REQUIRE(budget.GetConsumedWork() - before <= slice);
		if (search.GetCandidateRecords().empty()) {
			REQUIRE(memo.GetVersion() == version);
		}
	}
	CAPTURE(stages, budget.GetConsumedWork(SearchWork::MATCH), budget.GetConsumedWork(SearchWork::GENERATE),
	        budget.GetConsumedWork(SearchWork::INSERT), budget.GetConsumedWork(SearchWork::CONTEXT),
	        budget.GetConsumedWork(SearchWork::DEPENDENCY));
	REQUIRE(status == SchedulerResult::COMPLETED);
	REQUIRE(stages > 1);
	REQUIRE(search.GetCandidateRecords().size() == serial.GetCandidateRecords().size());
	REQUIRE(budget.GetConsumedWork(SearchWork::GENERATE) == serial_budget.GetConsumedWork(SearchWork::GENERATE));

	REQUIRE_FALSE(search.GetCandidateRecords().empty());
	REQUIRE(memo.GetLogicalGroupExpressions(root).front() == original);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	idx_t executed = 0;
	for (auto &record : search.GetCandidateRecords()) {
		if (record.insertion.group != root) {
			continue;
		}
		// A reused projection group can still have the original aggregate as its representative.
		auto candidate = NativeRuleFragment::ExtractLogicalPlan(
		    memo, root,
		    [&](GroupId group) {
			    if (group == memo.ResolveGroup(root)) {
				    return record.insertion.expression;
			    }
			    for (auto &child : search.GetCandidateRecords()) {
				    if (memo.ResolveGroup(child.target) == group) {
					    return child.insertion.expression;
				    }
			    }
			    return GroupExpressionId();
		    },
		    budget, *input.binder);
		REQUIRE(candidate->types == types);
		REQUIRE(memo.GetOriginalOutputBindings(root) == bindings);
		REQUIRE(record.output_mapping.size() == bindings.size());
		for (idx_t slot = 0; slot < bindings.size(); slot++) {
			REQUIRE(record.output_mapping[slot] == slot);
		}

		for (auto name : {"count", "sum"}) {
			REQUIRE(CommonAggregateCalls(*candidate, name) == CommonAggregateCalls(*control, name));
		}
		auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(candidate)));
		CheckWideCommonAggregate(*actual);
		executed++;
	}
	REQUIRE(executed > 0);
	con.Rollback();
}

TEST_CASE("CBO common aggregate native work limits are atomic and recover without resetting query work",
          "[cbo][cbo_native_rules][cbo_a58_common_budget]") {
	for (idx_t limit : {idx_t(32), idx_t(128), idx_t(512), idx_t(1024), idx_t(1536), idx_t(2048)}) {
		INFO(limit);
		DuckDB db(nullptr);
		Connection con(db);
		CommonAggregateTables(con);
		con.BeginTransaction();
		auto input = CommonAggregateInput(con, WideCommonAggregateQuery());
		Optimizer optimizer(*input.binder, *con.context);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(input.plan));
		auto original = memo.GetLogicalGroupExpressions(root)[0];
		auto version = memo.GetVersion();
		NativeRuleRegistry registry;
		RegisterNativeAggregateRules(registry);
		SearchBudget budget(*con.context, 100000);
		NativeRulePolicy policy;
		policy.work_limit = limit;
		NativeRuleSearch limited(optimizer, memo, budget, registry, policy);
		auto result = limited.ApplyRule(original, RuleId(4));
		INFO("result=" << idx_t(result) << ", work=" << budget.GetConsumedWork()
		               << ", insert=" << budget.GetConsumedWork(SearchWork::INSERT));
		REQUIRE_FALSE(budget.IsExhausted());
		GroupExpressionId selected;
		if (limit >= 1536) {
			REQUIRE(result == NativeRuleResult::COMPLETED);
			CHECK(budget.GetConsumedWork() - budget.GetConsumedWork(SearchWork::INSERT) <= limit);
			REQUIRE(limited.GetCandidateRecords().size() == 1);
			selected = limited.GetCandidateRecords()[0].insertion.expression;
		} else {
			REQUIRE(result == NativeRuleResult::WORK_LIMIT);
			REQUIRE(budget.GetConsumedWork() == limit);
			REQUIRE(limited.GetCandidateRecords().empty());
			REQUIRE(memo.GetVersion() == version);
			auto before_retry = budget.GetConsumedWork();
			NativeRuleSearch resumed(optimizer, memo, budget, registry);
			CHECK(budget.GetConsumedWork() == before_retry);
			REQUIRE(resumed.ApplyRule(original, RuleId(4)) == NativeRuleResult::COMPLETED);
			REQUIRE(resumed.GetCandidateRecords().size() == 1);
			CHECK(budget.GetConsumedWork() > before_retry);
			selected = resumed.GetCandidateRecords()[0].insertion.expression;
		}
		auto candidate = memo.ExtractLogicalPlan(selected, *input.binder, budget);
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(candidate)));
		CheckWideCommonAggregate(*actual);
		con.Rollback();
	}
}

TEST_CASE("Native common aggregate checkpoints propagate cancellation and preserve fresh retry execution",
          "[cbo][cbo_native_rules][cbo_a58_common_cancel]") {
	DuckDB db(nullptr);
	Connection con(db);
	CommonAggregateTables(con);
	con.BeginTransaction();
	auto input = CommonAggregateInput(con, WideCommonAggregateQuery());
	auto cancelled = input.plan->Copy(*con.context);
	SearchBudget budget(*con.context, 100000);
	idx_t checkpoints = 0;
	CommonAggregateOptimizer native([&]() {
		if (++checkpoints == 100) {
			con.context->Interrupt();
		}
		budget.CheckInterrupt();
	});
	REQUIRE_THROWS_MATCHES(native.VisitOperator(*cancelled), std::exception,
	                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("Interrupted")));
	REQUIRE(checkpoints == 100);
	con.context->ClearInterrupt();
	auto recovered = input.plan->Copy(*con.context);
	CommonAggregateOptimizer retry;
	retry.VisitOperator(*recovered);
	recovered->ResolveOperatorTypes();
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(recovered)));
	CheckWideCommonAggregate(*actual);
	con.Rollback();
}

TEST_CASE("CBO common aggregate states retain the exact volatile input boundary evaluation count",
          "[cbo][cbo_native_rules][cbo_a58_common_volatile_input]") {
	DuckDB db(nullptr);
	Connection con(db);
	CommonAggregateTables(con);
	REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE common_aggregate_sequence"));
	con.BeginTransaction();
	auto input = CommonAggregateInput(con, "SELECT avg(x),count(x) FROM "
	                                       "(SELECT nextval('common_aggregate_sequence') AS x FROM aggregate_common)");
	auto control = input.plan->Copy(*con.context);
	CommonAggregateOptimizer native;
	native.VisitOperator(*control);
	control->ResolveOperatorTypes();
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto positive = con.Query(make_uniq<LogicalPlanStatement>(std::move(control)));
	CheckCommonAggregateRows(*positive, {{Value::DOUBLE(3), Value::BIGINT(5)}});
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=true"));
	Optimizer optimizer(*input.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	auto original = memo.GetLogicalGroupExpressions(root)[0];
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.ApplyRule(original, RuleId(4)) == NativeRuleResult::COMPLETED);
	REQUIRE(search.GetCandidateRecords().size() == 1);
	auto before = con.Query("SELECT currval('common_aggregate_sequence')");
	REQUIRE_NO_FAIL(*before);
	REQUIRE(before->Collection().GetValue(0, 0) == Value::BIGINT(5));
	auto candidate =
	    memo.ExtractLogicalPlan(search.GetCandidateRecords()[0].insertion.expression, *input.binder, budget);
	REQUIRE(CommonAggregateCalls(*candidate, "count") == 1);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(candidate)));
	CheckCommonAggregateRows(*actual, {{Value::DOUBLE(8), Value::BIGINT(5)}});
	auto after = con.Query("SELECT currval('common_aggregate_sequence')");
	REQUIRE_NO_FAIL(*after);
	REQUIRE(after->Collection().GetValue(0, 0) == Value::BIGINT(10));
	con.Rollback();
}

TEST_CASE("CBO weighs shared integer updates against finalization on dense and ungrouped inputs",
          "[cbo][cbo_native_rules][cbo_dense_aggregate_updates]") {
	const bool large = GENERATE(false, true);
	const bool reuse_sum = GENERATE(false, true);
	const auto groups = GENERATE(0, 2, 16, 32);
	const bool grouped = groups != 0;
	const auto rows = large ? 1048576 : (grouped ? 32768 : 128);
	CAPTURE(groups, rows, reuse_sum);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE dense_input AS SELECT (i%" +
	                          to_string(grouped ? groups : 16) +
	                          ")::INTEGER AS g, "
	                          "CASE WHEN i%7 != 0 THEN (i%101)::INTEGER END AS x FROM range(" +
	                          to_string(rows) + ") t(i)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(string(grouped ? "SELECT g,avg(x)," : "SELECT avg(x),") + (reuse_sum ? "sum" : "count") +
	                  "(x) FROM dense_input" + (grouped ? " GROUP BY g" : ""));
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 300000);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	optional<double> total;
	for (bool prune : {false, true}) {
		SearchEngine engine(memo, statistics, budget, provider, prune);
		auto result = engine.Optimize(root, required);
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(result.best);
		if (total) {
			CHECK(result.best->cost.total == *total);
		}
		total = result.best->cost.total;
		auto fixed =
		    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
		const bool shared = large && (!grouped || (reuse_sum && groups != 2));
		CHECK(CommonAggregateCalls(*fixed, "avg") == (shared ? 0 : 1));
		CHECK(CommonAggregateCalls(*fixed, "sum") == (shared || reuse_sum ? 1 : 0));
		CHECK(CommonAggregateCalls(*fixed, "count") == (shared || !reuse_sum ? 1 : 0));
		auto node = result.best;
		while (!node->input.aggregate_state_work) {
			REQUIRE(node->children.size() == 1);
			node = node->children[0];
		}
		REQUIRE(node->input.operation ==
		        (grouped ? CostOperation::PERFECT_HASH_AGGREGATE : CostOperation::UNGROUPED_AGGREGATE));
		CHECK(node->input.aggregate_state_work->update_rows == 2 * rows);
	}
	con.Rollback();
}

TEST_CASE("CBO prices clustered integer accumulation separately from validity updates",
          "[cbo][cbo_scalar_accumulation]") {
	const bool sum = GENERATE(false, true);
	const idx_t rows = GENERATE(16384, 65536);
	CAPTURE(sum, rows);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query(
	    "SET threads=1; CREATE TABLE terms AS SELECT CASE WHEN i%4<>0 THEN (i%4)::INTEGER END AS x FROM range(" +
	    to_string(rows) + ") t(i)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(sum ? "SELECT avg(x),sum(x) FROM terms" : "SELECT avg(x),count(x) FROM terms");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 300000);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	optional<double> best;
	for (auto prune : {false, true}) {
		SearchEngine engine(memo, statistics, budget, provider, prune);
		auto selected = engine.Optimize(root, required);
		REQUIRE(selected.outcome == SearchOutcome::COMPLETED);
		REQUIRE(selected.best);
		if (best) {
			CHECK(*best == selected.best->cost.total);
		}
		best = selected.best->cost.total;
		auto aggregate = selected.best;
		while (!aggregate->input.aggregate_state_work) {
			REQUIRE(aggregate->children.size() == 1);
			aggregate = aggregate->children[0];
		}
		const auto &work = *aggregate->input.aggregate_state_work;
		CHECK(work.update_rows == 2 * rows);
		auto fixed =
		    NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider, budget, *planner.binder);
		const bool shared = sum || rows == 65536;
		CHECK(CommonAggregateCalls(*fixed, "avg") == idx_t(!shared));
		CHECK(work.integer_accumulation_rows == (shared || sum ? rows : 0));
	}
	con.Rollback();
}

TEST_CASE("CBO grouped and scalar AVG alternatives have costs and fixed native execution",
          "[cbo][cbo_native_rules][cbo_a58_avg_sum_cost]") {
	const bool scalar = GENERATE(false, true);
	CAPTURE(scalar);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE avg_inputs(g INTEGER,x INTEGER,y INTEGER,d DECIMAL(12,2)); "
	                          "INSERT INTO avg_inputs VALUES(1,10,100,1.5),(1,NULL,200,NULL),(1,20,NULL,3.5),"
	                          "(2,NULL,NULL,NULL),(2,NULL,400,NULL)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(scalar ? "SELECT avg(x) AS a0 FROM avg_inputs"
	                         : "SELECT g,avg(x) AS a0,sum(x) FROM avg_inputs GROUP BY g");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	Optimizer optimizer(*planner.binder, *con.context);
	vector<vector<Value>> expected {{Value::INTEGER(1), Value::DOUBLE(15), Value::HUGEINT(30)},
	                                {Value::INTEGER(2), Value(LogicalType::DOUBLE), Value(LogicalType::HUGEINT)}};
	if (scalar) {
		expected = {{Value::DOUBLE(15)}};
	}
	auto control = planner.plan->Copy(*con.context);
	AggregateFunctionRewriter functions(optimizer);
	functions.Optimize(control);
	CommonAggregateOptimizer common;
	common.VisitOperator(*control);
	control->ResolveOperatorTypes();
	REQUIRE(CommonAggregateCalls(*control, "avg") == 0);
	REQUIRE(CommonAggregateCalls(*control, "sum") == 1);
	REQUIRE(CommonAggregateCalls(*control, "count") == 1);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto positive = con.Query(make_uniq<LogicalPlanStatement>(std::move(control)));
	CheckCommonAggregateRows(*positive, expected);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=true"));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, scalar ? 300000 : 1000000);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
	bool present = false;
	for (auto expression : memo.GetLogicalGroupExpressions(root)) {
		auto plan = memo.ExtractLogicalPlan(expression, *planner.binder, budget);
		present |= CommonAggregateCalls(*plan, "avg") == 0 && CommonAggregateCalls(*plan, "sum") == 1 &&
		           CommonAggregateCalls(*plan, "count") == 1;
	}
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider, false);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto selected = engine.Optimize(root, required);
	REQUIRE(selected.outcome == SearchOutcome::COMPLETED);
	REQUIRE(selected.best);
	const auto report_path = FileSystem::GetEnvVariable("CBO_AGGREGATE_COST_AUDIT");
	std::ofstream report;
	if (!scalar && !report_path.empty()) {
		report.open(report_path);
		REQUIRE(report.good());
		report << std::setprecision(17) << "{\"candidates\":[";
	}
	bool first = true;
	bool shared_costed = false;
	bool original_costed = false;
	const auto &context = engine.GetOptimizationContext(selected.best->context);
	for (const auto &cost : context.cost_contexts) {
		if (!cost->IsExecutable()) {
			continue;
		}
		REQUIRE(cost->statistics);
		REQUIRE(cost->baseline_statistics);
		REQUIRE(std::isfinite(cost->cost.total));
		REQUIRE(selected.best->cost.total <= cost->cost.total);
		auto fixed = NativePlanSelection::ExtractPhysicalTree(memo, root, *cost, provider, budget, *planner.binder);
		auto avgs = CommonAggregateCalls(*fixed, "avg");
		auto sums = CommonAggregateCalls(*fixed, "sum");
		auto counts = CommonAggregateCalls(*fixed, "count");
		shared_costed |= !avgs && sums == 1 && counts == 1;
		original_costed |= avgs == 1 && sums == (scalar ? 0 : 1);
		if (scalar && cost->id == selected.best->id) {
			CHECK(avgs == 1);
			CHECK(sums == 0);
			CHECK(counts == 0);
		}
		if (!avgs && sums == 1 && counts == 1) {
			REQUIRE(cost->cost.deferred_memory);
			CHECK(cost->cost.deferred_memory->conditional_peak_bytes == double(sizeof(double) * STANDARD_VECTOR_SIZE));
		}
		if (report.is_open()) {
			if (!first) {
				report << ",";
			}
			first = false;
			report << "{\"avg\":" << avgs << ",\"sum\":" << sums << ",\"count\":" << counts
			       << ",\"selected\":" << (cost->id == selected.best->id ? "true" : "false")
			       << ",\"total\":" << cost->cost.total << ",\"cost_nodes\":[";
			vector<reference<const CostContext>> pending {*cost};
			bool first_node = true;
			while (!pending.empty()) {
				auto &node = pending.back().get();
				pending.pop_back();
				if (!first_node) {
					report << ",";
				}
				first_node = false;
				report << "{\"operation\":" << static_cast<idx_t>(node.input.operation)
				       << ",\"total\":" << node.cost.total << ",\"cpu_work\":" << node.cost.cpu_work
				       << ",\"extra_cpu\":" << node.input.extra_cpu_work << ",\"rows\":" << node.input.output.local_rows
				       << ",\"memory\":" << node.cost.peak_memory_bytes << "}";
				for (auto &child : node.children) {
					pending.push_back(*child);
				}
			}
			report << "]}";
		}
		PreparedStatementData data(StatementType::SELECT_STATEMENT);
		data.types = fixed->output_types;
		data.physical_plan = SealAndTranslate(*con.context, std::move(fixed));
		AggregateCandidateCollector collector(data);
		AggregateCandidateExecutor executor(*con.context);
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			executor.Initialize(collector);
			auto start = std::chrono::steady_clock::now();
			for (;;) {
				auto state = executor.ExecuteTask();
				if (IsTerminal(state)) {
					REQUIRE(state == QueryResultState::FINISHED);
					break;
				}
				REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
				if (state == QueryResultState::BLOCKED || state == QueryResultState::NO_TASKS_AVAILABLE) {
					executor.WaitForTask();
				}
			}
			executor.CancelTasks();
			const auto &rows = collector.sink_state->Cast<AggregateCandidateRows>().rows;
			REQUIRE(rows.size() == expected.size());
			vector<bool> matched(expected.size(), false);
			for (auto &row : rows) {
				bool found = false;
				for (idx_t target = 0; target < expected.size(); target++) {
					if (matched[target]) {
						continue;
					}
					REQUIRE(row.size() == expected[target].size());
					bool same = true;
					for (idx_t col = 0; col < row.size(); col++) {
						REQUIRE(row[col].type() == expected[target][col].type());
						same &= Value::NotDistinctFrom(row[col], expected[target][col]);
					}
					if (same) {
						matched[target] = true;
						found = true;
						break;
					}
				}
				REQUIRE(found);
			}
			executor.Reset();
		}
	}
	if (report.is_open()) {
		report << "],\"representative_extract_shared\":" << (present ? "true" : "false")
		       << ",\"shared_costed\":" << (shared_costed ? "true" : "false") << "}\n";
		report.close();
	}
	REQUIRE(original_costed);
	REQUIRE(shared_costed);
	if (scalar) {
		SearchEngine pruned(memo, statistics, budget, provider, true);
		const auto winner = pruned.Optimize(root, required);
		REQUIRE(winner.outcome == SearchOutcome::COMPLETED);
		REQUIRE(winner.best);
		CHECK(winner.best->cost.total == selected.best->cost.total);
		auto fixed =
		    NativePlanSelection::ExtractPhysicalTree(memo, root, *winner.best, provider, budget, *planner.binder);
		CHECK(CommonAggregateCalls(*fixed, "avg") == 1);
	}
	con.Rollback();
}

TEST_CASE("CBO nonnull COUNT statistics normalization enables native common state sharing",
          "[cbo][cbo_native_rules][cbo_a58_count_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE count_inputs(v INTEGER NOT NULL); "
	                          "INSERT INTO count_inputs VALUES(10),(20),(30)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT count(v),count(*) FROM count_inputs GROUP BY v%2");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	Optimizer optimizer(*planner.binder, *con.context);
	INFO(planner.plan->ToString());
	auto &original_aggregate = *planner.plan->children[0];
	REQUIRE(original_aggregate.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);
	auto &argument = *original_aggregate.expressions[0]->Cast<BoundAggregateExpression>().GetChildren()[0];
	NotNullExpressionAnalyzer original_nonnull(*con.context, *planner.plan);
	CHECK(original_nonnull.IsNotNull(*original_aggregate.children[0], argument));
	auto control = planner.plan->Copy(*con.context);
	StatisticsPropagator propagator(optimizer, control);
	propagator.PropagateStatistics(control);
	REQUIRE(CommonAggregateCalls(*control, "count") == 0);
	REQUIRE(CommonAggregateCalls(*control, "count_star") == 2);
	auto bindings = control->GetColumnBindings();
	auto types = control->types;
	CommonAggregateOptimizer common;
	common.VisitOperator(*control);
	control->ResolveOperatorTypes();
	REQUIRE(CommonAggregateCalls(*control, "count_star") == 1);
	REQUIRE(control->GetColumnBindings() == bindings);
	REQUIRE(control->types == types);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto positive = con.Query(make_uniq<LogicalPlanStatement>(std::move(control)));
	CheckCommonAggregateRows(*positive, {{Value::BIGINT(3), Value::BIGINT(3)}});
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=true"));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
	INFO("records " << rules.GetCandidateRecords().size());
	bool normalized = false;
	bool shared = false;
	for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
		auto expression = GroupExpressionId(i);
		if (!memo.IsLogicalExpression(expression)) {
			continue;
		}
		auto &node = memo.GetOperatorSnapshot(expression).GetOperator();
		normalized |= CommonAggregateCalls(node, "count_star") == 2;
		shared |= CommonAggregateCalls(node, "count_star") == 1 && CommonAggregateCalls(node, "count") == 0;
	}
	CHECK(normalized);
	CHECK(shared);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=true"));
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider, false);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto selected = engine.Optimize(root, required);
	REQUIRE(selected.outcome == SearchOutcome::COMPLETED);
	REQUIRE(selected.best);
	bool shared_costed = false;
	for (const auto &cost : engine.GetOptimizationContext(selected.best->context).cost_contexts) {
		if (!cost->IsExecutable()) {
			continue;
		}
		REQUIRE(cost->statistics);
		REQUIRE(cost->baseline_statistics);
		REQUIRE(std::isfinite(cost->cost.total));
		REQUIRE(selected.best->cost.total <= cost->cost.total);
		auto fixed = NativePlanSelection::ExtractPhysicalTree(memo, root, *cost, provider, budget, *planner.binder);
		if (CommonAggregateCalls(*fixed, "count_star") != 1 || CommonAggregateCalls(*fixed, "count")) {
			continue;
		}
		shared_costed = true;
		PreparedStatementData data(StatementType::SELECT_STATEMENT);
		data.types = fixed->output_types;
		data.physical_plan = SealAndTranslate(*con.context, std::move(fixed));
		vector<const_reference<PhysicalOperator>> pending {data.physical_plan->Root()};
		bool native_state = false;
		while (!pending.empty()) {
			auto &node = pending.back().get();
			pending.pop_back();
			optional_ptr<const vector<unique_ptr<Expression>>> aggregates;
			if (node.type == PhysicalOperatorType::HASH_GROUP_BY) {
				aggregates = node.Cast<PhysicalHashAggregate>().grouped_aggregate_data.aggregates;
			} else if (node.type == PhysicalOperatorType::PERFECT_HASH_GROUP_BY) {
				aggregates = node.Cast<PhysicalPerfectHashAggregate>().aggregates;
			}
			if (aggregates) {
				REQUIRE(aggregates->size() == 1);
				REQUIRE((*aggregates)[0]->Cast<BoundAggregateExpression>().Function().GetName() == "count_star");
				native_state = true;
			}
			for (auto child : node.GetChildren()) {
				pending.push_back(child);
			}
		}
		REQUIRE(native_state);
		AggregateCandidateCollector collector(data);
		AggregateCandidateExecutor executor(*con.context);
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			executor.Initialize(collector);
			auto start = std::chrono::steady_clock::now();
			for (;;) {
				auto state = executor.ExecuteTask();
				if (IsTerminal(state)) {
					REQUIRE(state == QueryResultState::FINISHED);
					break;
				}
				REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
				if (state == QueryResultState::BLOCKED || state == QueryResultState::NO_TASKS_AVAILABLE) {
					executor.WaitForTask();
				}
			}
			executor.CancelTasks();
			const auto &rows = collector.sink_state->Cast<AggregateCandidateRows>().rows;
			REQUIRE(rows.size() == 1);
			REQUIRE(rows[0].size() == 2);
			for (auto &value : rows[0]) {
				REQUIRE(value.type() == LogicalType::BIGINT);
				REQUIRE(value == Value::BIGINT(3));
			}
			executor.Reset();
		}
	}
	CHECK(shared_costed);
	con.Rollback();
}

TEST_CASE("CBO native aggregate statistics obeys independent frozen policy and preserves original expressions",
          "[cbo][cbo_native_rules][cbo_a58_count_statistics]") {
	for (idx_t mode = 0; mode < 8; mode++) {
		INFO(mode);
		DuckDB db(nullptr);
		Connection con(db);
		REQUIRE_NO_FAIL(
		    con.Query("CREATE TABLE count_inputs(v INTEGER NOT NULL); INSERT INTO count_inputs VALUES(10)"));
		con.BeginTransaction();
		auto input = BindAggregateContext(con, "SELECT count(v),count(*) FROM count_inputs GROUP BY v%2");
		Optimizer optimizer(*input.binder, *con.context);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(input.plan));
		auto original = memo.GetLogicalGroupExpressions(root)[0];
		auto version = memo.GetVersion();
		NativeRuleRegistry registry;
		RegisterNativeAggregateRules(registry);
		optional<NativeRulePolicy> policy;
		if (mode == 2 || mode == 3 || mode == 4) {
			policy = NativeRulePolicy();
		}
		if (mode == 2) {
			policy->disabled.insert(OptimizerType::STATISTICS_PROPAGATION);
		} else if (mode == 4) {
			policy->enabled = false;
		}
		if (mode == 1 || mode == 3) {
			REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='statistics_propagation'"));
		} else if (mode == 5) {
			REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='common_aggregate'"));
		} else if (mode == 6) {
			REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		}
		SearchBudget budget(*con.context, mode == 7 ? 0 : 100000);
		NativeRuleSearch rules(optimizer, memo, budget, registry, policy);
		REQUIRE(rules.ApplyRule(original, RuleId(5)) ==
		        (mode == 7 ? NativeRuleResult::BUDGET_EXHAUSTED : NativeRuleResult::COMPLETED));
		bool normalized = mode == 0 || mode == 3 || mode == 5;
		if (!normalized) {
			REQUIRE(rules.GetCandidateRecords().empty());
			REQUIRE(memo.GetVersion() == version);
			REQUIRE(budget.GetConsumedWork() == 0);
		} else {
			REQUIRE(rules.GetCandidateRecords().size() == 1);
			auto &node = memo.GetOperatorSnapshot(rules.GetCandidateRecords()[0].insertion.expression).GetOperator();
			REQUIRE(CommonAggregateCalls(node, "count_star") == 2);
			REQUIRE(CommonAggregateCalls(node, "count") == 0);
		}
		REQUIRE(CommonAggregateCalls(memo.GetOperatorSnapshot(original).GetOperator(), "count") == 1);
		con.Rollback();
	}
}

TEST_CASE("CBO COUNT statistics alternatives preserve nullable distinct filtered and empty semantics",
          "[cbo][cbo_native_rules][cbo_a58_count_statistics]") {
	struct Profile {
		string expressions;
		string filter;
		bool shared;
		vector<vector<Value>> rows;
	};
	const vector<Profile> profiles {
	    {"count(v),count(*)", "", false, {{Value::BIGINT(3), Value::BIGINT(4)}}},
	    {"count(v),count(*)", " WHERE v IS NOT NULL", true, {{Value::BIGINT(3), Value::BIGINT(3)}}},
	    {"count(v),count(*)", " WHERE v>10", true, {{Value::BIGINT(2), Value::BIGINT(2)}}},
	    {"count(DISTINCT v),count(*)", " WHERE v IS NOT NULL", false, {{Value::BIGINT(3), Value::BIGINT(3)}}},
	    {"count(v) FILTER(WHERE v>10),count(*)", " WHERE v IS NOT NULL", false, {{Value::BIGINT(2), Value::BIGINT(3)}}},
	    {"count(v),count(*)", " WHERE v>100", true, {}}};
	for (auto &profile : profiles) {
		INFO(profile.expressions << profile.filter);
		DuckDB db(nullptr);
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE count_inputs(v INTEGER); "
		                          "INSERT INTO count_inputs VALUES(10),(20),(NULL),(30)"));
		con.BeginTransaction();
		Parser parser(*con.context);
		parser.ParseQuery("SELECT " + profile.expressions + " FROM count_inputs" + profile.filter +
		                  " GROUP BY coalesce(v%2,0)");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		planner.plan->ResolveOperatorTypes();
		Optimizer optimizer(*planner.binder, *con.context);
		auto control = planner.plan->Copy(*con.context);
		StatisticsPropagator native(optimizer, control);
		native.PropagateStatistics(control);
		CommonAggregateOptimizer common;
		common.VisitOperator(*control);
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		auto positive = con.Query(make_uniq<LogicalPlanStatement>(std::move(control)));
		CheckCommonAggregateRows(*positive, profile.rows);
		REQUIRE(positive->GetTypes() == vector<LogicalType> {LogicalType::BIGINT, LogicalType::BIGINT});
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=true"));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		NativeRuleRegistry registry;
		RegisterNativeAggregateRules(registry);
		SearchBudget budget(*con.context, 100000);
		NativeRuleSearch rules(optimizer, memo, budget, registry);
		REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider, false);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		auto selected = engine.Optimize(root, required);
		REQUIRE(selected.outcome == SearchOutcome::COMPLETED);
		REQUIRE(selected.best);
		bool shared = false;
		vector<unique_ptr<LogicalOperator>> candidates;
		for (auto &cost : engine.GetOptimizationContext(selected.best->context).cost_contexts) {
			if (!cost->IsExecutable()) {
				continue;
			}
			auto fixed = NativePlanSelection::ExtractPhysicalTree(memo, root, *cost, provider, budget, *planner.binder);
			shared |= CommonAggregateCalls(*fixed, "count_star") == 1 && !CommonAggregateCalls(*fixed, "count");
			candidates.push_back(
			    NativePlanSelection::ConsumeLogicalTree(std::move(fixed), [&]() { budget.RecordMandatoryWork(); }));
		}
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		for (auto &candidate : candidates) {
			auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(candidate)));
			CheckCommonAggregateRows(*actual, profile.rows);
			REQUIRE(actual->GetTypes() == vector<LogicalType> {LogicalType::BIGINT, LogicalType::BIGINT});
		}
		REQUIRE(shared == profile.shared);
		con.Rollback();
	}
}

TEST_CASE("CBO aggregate rewrites use only proven non-null materialized CTE columns",
          "[cbo][cbo_native_rules][cbo_cte_aggregate_nullability]") {
	const auto mode = GENERATE(0, 1, 2, 3, 4, 5);
	CAPTURE(mode);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cte_input(g INTEGER, x INTEGER, y INTEGER); "
	                          "INSERT INTO cte_input VALUES (1,10,NULL),(1,12,4),(2,20,NULL)"));
	if (mode == 2) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='statistics_propagation'"));
	}
	con.BeginTransaction();
	string source = mode == 3 ? "SELECT a.g,b.x AS v FROM cte_input a LEFT JOIN cte_input b ON a.g=b.g+1"
	                          : "SELECT g,y AS nullable_value,x AS v FROM cte_input";
	string value = mode == 1 ? "nullable_value" : "v";
	string consumer = "SELECT g,avg(" + value + "),count(*) FROM c GROUP BY g";
	if (mode == 4) {
		consumer += " UNION ALL SELECT g,avg(nullable_value),count(*) FROM c GROUP BY g";
	} else if (mode == 5) {
		consumer = "SELECT g,avg(a),count(*) FROM (SELECT v AS a,g FROM c) q GROUP BY g";
	}
	Parser parser(*con.context);
	parser.ParseQuery("WITH c AS MATERIALIZED (" + source + ") " + consumer);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	memo.InsertLogicalPlan(std::move(planner.plan));
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 300000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	idx_t rewritten = 0;
	for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
		GroupExpressionId id(i);
		if (!memo.IsLogicalExpression(id)) {
			continue;
		}
		auto &op = memo.GetOperatorSnapshot(id).GetOperator();
		if (CommonAggregateCalls(op, "sum") == 1 && CommonAggregateCalls(op, "count_star") == 1 &&
		    !CommonAggregateCalls(op, "count")) {
			rewritten++;
		}
	}
	CHECK(rewritten == (mode == 0 || mode == 4 || mode == 5 ? 1 : 0));
	con.Rollback();
}

TEST_CASE("CBO aggregate statistics prepare input columns once per binding", "[cbo][cbo_a58_count_statistics]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE count_inputs(v INTEGER NOT NULL); INSERT INTO count_inputs VALUES(10)"));
	con.BeginTransaction();
	auto work = [&](idx_t width, idx_t calls) {
		string sql = "SELECT count(v)";
		for (idx_t i = 1; i < calls; i++) {
			sql += ",count(v) FILTER (WHERE v>" + to_string(i) + ")";
		}
		sql += " FROM (SELECT v";
		for (idx_t i = 1; i < width; i++) {
			sql += ",v AS v" + to_string(i);
		}
		auto input = BindAggregateContext(con, sql + " FROM count_inputs) t");
		REQUIRE(input.plan->children[0]->types.size() == width);
		Optimizer optimizer(*input.binder, *con.context);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(input.plan));
		NativeRuleRegistry registry;
		RegisterNativeAggregateRules(registry);
		SearchBudget budget(*con.context, 100000);
		NativeRuleSearch search(optimizer, memo, budget, registry);
		REQUIRE(search.ApplyRule(memo.GetRepresentativeExpressionId(root), RuleId(5)) == NativeRuleResult::COMPLETED);
		REQUIRE(search.GetCandidateRecords().size() == 1);
		auto &node = memo.GetOperatorSnapshot(search.GetCandidateRecords()[0].insertion.expression).GetOperator();
		REQUIRE(CommonAggregateCalls(node, "count_star") == calls);
		return budget.GetConsumedWork(SearchWork::GENERATE);
	};
	const auto narrow = work(1, 1);
	const auto wide = work(32, 1);
	CHECK(wide > narrow);
	CHECK(work(32, 32) - wide == work(1, 32) - narrow);
	con.Rollback();
}

TEST_CASE("COALESCE statistics retain nullable arguments in order through the first non-null input",
          "[cbo][cbo_stats_resume][cbo_native_rules]") {
	const bool sliced = GENERATE(false, true);
	CAPTURE(sliced);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	// N is always NULL, V is nullable, C is never NULL, X lacks statistics.
	const vector<pair<string, vector<idx_t>>> cases {{"NNNN", {3}}, {"VNVN", {0, 2}}, {"NVNVNCNVV", {1, 3, 5}},
	                                                 {"NCVV", {1}}, {"VV", {0, 1}},   {"VNXV", {0, 1, 2, 3}}};
	for (const auto &entry : cases) {
		const auto &shape = entry.first;
		CAPTURE(shape);
		vector<unique_ptr<Expression>> children;
		column_binding_map_t<unique_ptr<BaseStatistics>> columns;
		for (idx_t i = 0; i < shape.size(); i++) {
			auto binding = ColumnBinding(TableIndex(0), ProjectionIndex(i));
			children.push_back(make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, binding));
			if (shape[i] == 'X') {
				continue;
			}
			auto stats = BaseStatistics::CreateUnknown(LogicalType::INTEGER).ToUnique();
			if (shape[i] == 'N') {
				stats->Set(StatsInfo::CANNOT_HAVE_VALID_VALUES);
			} else if (shape[i] == 'C') {
				stats->Set(StatsInfo::CANNOT_HAVE_NULL_VALUES);
			}
			columns.emplace(binding, std::move(stats));
		}
		unique_ptr<Expression> expr = make_uniq<BoundOperatorExpression>(ExpressionType::OPERATOR_COALESCE,
		                                                                 LogicalType::INTEGER, std::move(children));
		StatisticsPropagator::ExpressionProgress progress;
		struct Stop {};
		idx_t work = 0;
		for (;;) {
			bool paid = false;
			StatisticsPropagator propagator(*con.context, [&]() {
				if (paid && sliced) {
					throw Stop();
				}
				paid = true;
				work++;
			});
			try {
				auto stats =
				    propagator.PropagateExpressionStatistics(expr, std::move(columns), sliced ? &progress : nullptr);
				REQUIRE(bool(stats) == (shape.find('X') == string::npos));
				CHECK(propagator.HasRemovedExpressions() == (entry.second.size() < shape.size()));
				break;
			} catch (const Stop &) {
				REQUIRE(work <= shape.size());
				columns = propagator.GetStatisticsMap();
			}
		}
		CHECK(work == shape.size() + 1);
		vector<idx_t> slots;
		auto record = [&](const Expression &child) {
			slots.push_back(child.Cast<BoundColumnRefExpression>().Binding().column_index.GetIndex());
		};
		if (expr->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
			record(*expr);
		} else {
			ExpressionIterator::EnumerateChildren(static_cast<const Expression &>(*expr), record);
		}
		CHECK(slots == entry.second);
	}
	con.Rollback();
}

TEST_CASE("Local statistics resume at every recursive checkpoint in native order",
          "[cbo][cbo_native_rules][cbo_stats_resume]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE count_inputs(v INTEGER NOT NULL)"));
	con.BeginTransaction();
	for (const string filter : {"true AND v > 0 AND true AND v < 10", "v BETWEEN 0 AND 10",
	                            "CASE WHEN v > 0 THEN true WHEN v = 0 THEN NULL ELSE false END",
	                            "coalesce(NULL::BOOLEAN, NULL::BOOLEAN, v > 0)", "v = NULL::INTEGER", "v IS NOT NULL",
	                            "greatest(v, 1, 2, 3) > 0", "false AND v > 1"}) {
		CAPTURE(filter);
		auto input = BindAggregateContext(con, "SELECT count(v) FILTER (WHERE " + filter + ") FROM count_inputs");
		auto &aggregate = *input.plan;
		auto &child = *aggregate.children[0];
		auto bindings = child.GetColumnBindings();
		auto make_columns = [&]() {
			column_binding_map_t<unique_ptr<BaseStatistics>> columns;
			for (idx_t i = 0; i < bindings.size(); i++) {
				auto stats = BaseStatistics::CreateUnknown(child.types[i]).ToUnique();
				stats->Set(StatsInfo::CANNOT_HAVE_NULL_VALUES);
				columns.emplace(bindings[i], std::move(stats));
			}
			return columns;
		};
		auto direct = aggregate.expressions.at(0)->Copy();
		auto sliced = direct->Copy();
		idx_t work = 0;
		StatisticsPropagator reference(*con.context, [&]() { work++; });
		auto expected = reference.PropagateExpressionStatistics(direct, make_columns());
		StatisticsPropagator::ExpressionProgress progress;
		auto columns = make_columns();
		bool removed = false;
		struct Stop {};
		idx_t stages = 0;
		for (; stages < work; stages++) {
			bool paid = false;
			StatisticsPropagator propagator(*con.context, [&]() {
				if (paid) {
					throw Stop();
				}
				paid = true;
			});
			try {
				auto stats = propagator.PropagateExpressionStatistics(sliced, std::move(columns), progress);
				REQUIRE(stages + 1 == work);
				REQUIRE(Expression::Equals(*direct, *sliced));
				REQUIRE(bool(expected) == bool(stats));
				if (stats) {
					CHECK(stats->ToString() == expected->ToString());
				}
				CHECK((removed || propagator.HasRemovedExpressions()) == reference.HasRemovedExpressions());
				break;
			} catch (const Stop &) {
				removed |= propagator.HasRemovedExpressions();
				columns = propagator.GetStatisticsMap();
			}
		}
		REQUIRE(stages < work);
	}
	con.Rollback();
}

TEST_CASE("Aggregate statistics resume late column proofs through wide materialized CTE aliases",
          "[cbo][cbo_native_rules][cbo_stats_resume]") {
	const idx_t slice = GENERATE(1, 2, 7, 63, 64, 65);
	CAPTURE(slice);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query(
	    "CREATE TABLE proof_input(v INTEGER NOT NULL, n INTEGER); INSERT INTO proof_input VALUES(1,NULL),(2,3)"));
	con.BeginTransaction();
	string fields;
	for (idx_t i = 0; i < 128; i++) {
		fields += "v AS a" + to_string(i) + ",";
	}
	Parser parser(*con.context);
	parser.ParseQuery("WITH c AS MATERIALIZED (SELECT * FROM (SELECT " + fields +
	                  "n FROM proof_input) t) SELECT count(a127),count(n) FROM c");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	Optimizer optimizer(*planner.binder, *con.context);
	auto insert = [&](Memo &target) {
		auto cte = target.InsertLogicalPlan(planner.plan->Copy(*con.context));
		auto group = target.GetChildGroups(target.GetRepresentativeExpressionId(cte)).at(1);
		while (target.GetOperatorSnapshot(target.GetRepresentativeExpressionId(group)).GetOperator().type ==
		       LogicalOperatorType::LOGICAL_PROJECTION) {
			group = target.GetChildGroups(target.GetRepresentativeExpressionId(group)).at(0);
		}
		return group;
	};
	Memo memo;
	auto root = insert(memo);
	auto original = memo.GetRepresentativeExpressionId(root);
	auto version = memo.GetVersion();
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	NativeRulePolicy policy;
	policy.disabled = {OptimizerType::PARTIAL_AGGREGATE_PUSHDOWN,
	                   OptimizerType::AGGREGATE_FUNCTION_REWRITER,
	                   OptimizerType::DISTINCT_AGGREGATE_REWRITE,
	                   OptimizerType::COMMON_AGGREGATE,
	                   OptimizerType::UNUSED_COLUMNS,
	                   OptimizerType::SET_OPERATION_AGGREGATE};
	SearchBudget budget(*con.context, 20000);
	NativeRuleSearch search(optimizer, memo, budget, registry, policy);
	auto status = SchedulerResult::BUDGET_EXHAUSTED;
	idx_t stages = 0;
	while (status != SchedulerResult::COMPLETED && stages < (slice < 63 ? 8192 : 128)) {
		const auto before = budget.GetConsumedWork();
		SearchBudget::WorkScope stop(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		status = search.Explore(root);
		stages++;
		REQUIRE(budget.GetConsumedWork() - before <= slice);
		if (search.GetCandidateRecords().empty()) {
			REQUIRE(memo.GetVersion() == version);
		}
	}
	REQUIRE(status == SchedulerResult::COMPLETED);
	REQUIRE(stages > 1);
	REQUIRE(search.GetCandidateRecords().size() == 1);
	const auto &record = search.GetCandidateRecords().front();
	REQUIRE(record.source == original);
	auto &node = memo.GetOperatorSnapshot(record.insertion.expression).GetOperator();
	REQUIRE(CommonAggregateCalls(node, "count_star") == 1);
	REQUIRE(CommonAggregateCalls(node, "count") == 1);
	REQUIRE(node.expressions.at(1)->Equals(*memo.GetOperatorSnapshot(original).GetOperator().expressions.at(1)));
	Memo serial;
	auto serial_root = insert(serial);
	SearchBudget full(*con.context, 20000);
	NativeRuleSearch control(optimizer, serial, full, registry, policy);
	REQUIRE(control.Explore(serial_root) == SchedulerResult::COMPLETED);
	REQUIRE(control.GetCandidateRecords().size() == 1);
	CHECK(budget.GetConsumedWork(SearchWork::GENERATE) == full.GetConsumedWork(SearchWork::GENERATE));
	con.Rollback();
}

TEST_CASE("Aggregate statistics resume across filtered calls without publishing partial results",
          "[cbo][cbo_native_rules][cbo_stats_resume]") {
	const idx_t slice = GENERATE(1, 2, 7, 63, 64, 65);
	const idx_t shape = GENERATE(0, 1, 2, 3, 4, 5);
	CAPTURE(slice, shape);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE count_inputs(v INTEGER NOT NULL); INSERT INTO count_inputs VALUES(10)"));
	con.BeginTransaction();
	string sql = "SELECT count(*)";
	const idx_t calls = shape ? 1 : 128;
	const bool wide_filter = shape >= 1 && shape <= 3;
	string prefix;
	for (idx_t i = 0; wide_filter && i < 512; i++) {
		prefix += "NULL::BOOLEAN,";
	}
	for (idx_t i = 0; i < calls; i++) {
		auto predicate = "v > " + to_string(i);
		if (wide_filter) {
			predicate = "coalesce(" + prefix + predicate + ")";
		}
		if (shape == 2) {
			predicate = "true AND v > 0 AND " + predicate;
		} else if (shape == 3) {
			predicate = "CASE WHEN v < 0 THEN false ELSE " + predicate + " END";
		}
		sql += ", count(v) FILTER (WHERE " + predicate + ")";
	}
	string source = "count_inputs";
	if (shape == 4) {
		string projection = "v";
		for (idx_t i = 1; i < 256; i++) {
			projection += ",v AS v" + to_string(i);
		}
		source = "(SELECT " + projection + " FROM count_inputs) t";
	} else if (shape == 5) {
		for (idx_t i = 0; i < 40; i++) {
			source = "(SELECT v FROM " + source + ") t";
		}
	}
	auto input = BindAggregateContext(con, sql + " FROM " + source + " GROUP BY v%2");
	if (shape == 4) {
		REQUIRE(input.plan->children[0]->types.size() == 256);
	}
	Optimizer optimizer(*input.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	auto original = memo.GetRepresentativeExpressionId(root);
	auto version = memo.GetVersion();
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	NativeRulePolicy policy;
	policy.disabled = {OptimizerType::PARTIAL_AGGREGATE_PUSHDOWN,
	                   OptimizerType::AGGREGATE_FUNCTION_REWRITER,
	                   OptimizerType::DISTINCT_AGGREGATE_REWRITE,
	                   OptimizerType::COMMON_AGGREGATE,
	                   OptimizerType::UNUSED_COLUMNS,
	                   OptimizerType::SET_OPERATION_AGGREGATE};
	SearchBudget budget(*con.context, 20000);
	NativeRuleSearch search(optimizer, memo, budget, registry, policy);
	auto status = SchedulerResult::BUDGET_EXHAUSTED;
	idx_t stages = 0;
	while (status != SchedulerResult::COMPLETED && stages < (slice < 63 ? 8192 : 128)) {
		const auto before = budget.GetConsumedWork();
		SearchBudget::WorkScope stop(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		status = search.Explore(root);
		stages++;
		REQUIRE(budget.GetConsumedWork() - before <= slice);
		if (search.GetCandidateRecords().empty()) {
			REQUIRE(memo.GetVersion() == version);
		}
	}
	REQUIRE(status == SchedulerResult::COMPLETED);
	REQUIRE(stages > 1);
	REQUIRE(search.GetCandidateRecords().size() == 1);
	const auto &record = search.GetCandidateRecords().front();
	REQUIRE(record.source == original);
	auto &node = memo.GetOperatorSnapshot(record.insertion.expression).GetOperator();
	REQUIRE(CommonAggregateCalls(node, "count_star") == calls + 1);
	REQUIRE(CommonAggregateCalls(memo.GetOperatorSnapshot(original).GetOperator(), "count") == calls);
	auto plan = memo.ExtractLogicalPlan(record.insertion.expression, *input.binder, budget);
	auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->Collection().Count() == 1);
	for (idx_t i = 0; i < calls; i++) {
		CHECK(result->Collection().GetValue(i + 2, 0) == Value::BIGINT(i < 10 ? 1 : 0));
	}
	con.Rollback();
}

TEST_CASE("CBO aggregate statistics local limits preserve atomic retry and original count expressions",
          "[cbo][cbo_native_rules][cbo_a58_count_statistics]") {
	const bool selective = GENERATE(false, true);
	for (auto scenario : {pair<idx_t, idx_t> {32, 64}, {128, 64}, {512, 64}, {512, 128}}) {
		const auto limit = scenario.first;
		const auto calls = scenario.second;
		CAPTURE(limit, calls, selective);
		DuckDB db(nullptr);
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE count_inputs(v INTEGER NOT NULL)"));
		REQUIRE_NO_FAIL(
		    con.Query(selective ? "INSERT INTO count_inputs VALUES(-1),(200)" : "INSERT INTO count_inputs VALUES(10)"));
		con.BeginTransaction();
		string sql = "SELECT count(*)";
		for (idx_t i = 0; i < calls; i++) {
			sql += ",count(v) FILTER(WHERE v>" + std::to_string(i) + ")";
		}
		auto input = BindAggregateContext(con, sql + " FROM count_inputs GROUP BY v%2");
		Optimizer optimizer(*input.binder, *con.context);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(input.plan));
		auto original = memo.GetLogicalGroupExpressions(root)[0];
		auto version = memo.GetVersion();
		NativeRuleRegistry registry;
		RegisterNativeAggregateRules(registry);
		SearchBudget budget(*con.context, 100000);
		NativeRulePolicy policy;
		policy.work_limit = limit;
		NativeRuleSearch limited(optimizer, memo, budget, registry, policy);
		const auto result = limited.ApplyRule(original, RuleId(5));
		if (selective && limit == 512 && calls == 64) {
			REQUIRE(result == NativeRuleResult::COMPLETED);
			REQUIRE(limited.GetCandidateRecords().size() == 1);
			auto &record = limited.GetCandidateRecords()[0];
			auto &node = memo.GetOperatorSnapshot(record.insertion.expression).GetOperator();
			REQUIRE(CommonAggregateCalls(node, "count_star") == calls + 1);
			REQUIRE(CommonAggregateCalls(memo.GetOperatorSnapshot(original).GetOperator(), "count") == calls);
			con.Rollback();
			continue;
		}
		REQUIRE(result == NativeRuleResult::WORK_LIMIT);
		REQUIRE(budget.GetConsumedWork() == limit);
		REQUIRE_FALSE(budget.IsExhausted());
		REQUIRE(limited.GetCandidateRecords().empty());
		REQUIRE(memo.GetVersion() == version);
		NativeRuleSearch resumed(optimizer, memo, budget, registry);
		REQUIRE(resumed.ApplyRule(original, RuleId(5)) == NativeRuleResult::COMPLETED);
		REQUIRE(resumed.GetCandidateRecords().size() == 1);
		auto &node = memo.GetOperatorSnapshot(resumed.GetCandidateRecords()[0].insertion.expression).GetOperator();
		REQUIRE(CommonAggregateCalls(node, "count") == 0);
		REQUIRE(CommonAggregateCalls(node, "count_star") == calls + 1);
		REQUIRE(CommonAggregateCalls(memo.GetOperatorSnapshot(original).GetOperator(), "count") == calls);
		con.Rollback();
	}
}

TEST_CASE("CBO native aggregate statistics recursive expressions stop within the shared local work limit",
          "[cbo][cbo_native_rules][cbo_a58_count_statistics_recursion]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE count_inputs(v INTEGER NOT NULL); "
	                          "INSERT INTO count_inputs VALUES(10),(20),(30)"));
	con.BeginTransaction();
	string filter = "coalesce(";
	for (idx_t i = 0; i < 512; i++) {
		filter += "NULL::BOOLEAN,";
	}
	filter += "true)";
	Parser parser(*con.context);
	parser.ParseQuery("SELECT count(v) FILTER(WHERE " + filter + "),count(*) FROM count_inputs GROUP BY v%2");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	Optimizer optimizer(*planner.binder, *con.context);
	auto &original_filter = planner.plan->children[0]->expressions[0]->Cast<BoundAggregateExpression>().GetFilter();
	REQUIRE(original_filter);
	idx_t expression_nodes = 0;
	vector<reference<const Expression>> pending {*original_filter};
	while (!pending.empty()) {
		auto &node = pending.back().get();
		pending.pop_back();
		expression_nodes++;
		ExpressionIterator::EnumerateChildren(node, [&](const Expression &child) { pending.push_back(child); });
	}
	REQUIRE(expression_nodes > 512);
	auto control = planner.plan->Copy(*con.context);
	StatisticsPropagator native(optimizer, control);
	native.PropagateStatistics(control);
	CommonAggregateOptimizer common;
	common.VisitOperator(*control);
	control->ResolveOperatorTypes();
	REQUIRE(CommonAggregateCalls(*control, "count") == 0);
	REQUIRE(CommonAggregateCalls(*control, "count_star") == 1);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto positive = con.Query(make_uniq<LogicalPlanStatement>(std::move(control)));
	CheckCommonAggregateRows(*positive, {{Value::BIGINT(3), Value::BIGINT(3)}});
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=true"));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto aggregate_group = memo.GetChildGroups(memo.GetLogicalGroupExpressions(root)[0])[0];
	auto original = memo.GetLogicalGroupExpressions(aggregate_group)[0];
	auto version = memo.GetVersion();
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRulePolicy policy;
	policy.work_limit = 128;
	NativeRuleSearch limited(optimizer, memo, budget, registry, policy);
	CHECK(limited.ApplyRule(original, RuleId(5)) == NativeRuleResult::WORK_LIMIT);
	CHECK(budget.GetConsumedWork() == 128);
	CHECK(limited.GetCandidateRecords().empty());
	CHECK(memo.GetVersion() == version);
	REQUIRE_FALSE(budget.IsExhausted());
	NativeRuleSearch resumed(optimizer, memo, budget, registry);
	REQUIRE(resumed.ApplyRule(original, RuleId(5)) == NativeRuleResult::COMPLETED);
	REQUIRE(resumed.GetCandidateRecords().size() == 1);
	REQUIRE(budget.GetConsumedWork() > 128);
	auto &normalized = memo.GetOperatorSnapshot(resumed.GetCandidateRecords()[0].insertion.expression).GetOperator();
	REQUIRE(CommonAggregateCalls(normalized, "count_star") == 2);
	REQUIRE(CommonAggregateCalls(normalized, "count") == 0);
	REQUIRE(CommonAggregateCalls(memo.GetOperatorSnapshot(original).GetOperator(), "count") == 1);

	auto cancelled = memo.ExtractLogicalPlan(root, *planner.binder, budget);
	SearchBudget cancellation_budget(*con.context, 100000);
	idx_t checkpoints = 0;
	StatisticsPropagator cancellation(optimizer, cancelled, StatisticsPropagationMode::FULL, [&]() {
		if (++checkpoints == 100) {
			con.context->Interrupt();
		}
		cancellation_budget.CheckInterrupt();
	});
	REQUIRE_THROWS_MATCHES(cancellation.PropagateStatistics(cancelled), std::exception,
	                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("Interrupted")));
	REQUIRE(checkpoints == 100);
	con.context->ClearInterrupt();
	auto recovered = memo.ExtractLogicalPlan(root, *planner.binder, budget);
	StatisticsPropagator retry(optimizer, recovered);
	retry.PropagateStatistics(recovered);
	CommonAggregateOptimizer common_retry;
	common_retry.VisitOperator(*recovered);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(recovered)));
	CheckCommonAggregateRows(*actual, {{Value::BIGINT(3), Value::BIGINT(3)}});
	con.Rollback();
}

TEST_CASE("CBO native unused aggregate alternatives remove unreferenced list helper states",
          "[cbo][cbo_native_rules][cbo_a58_unused_aggregate]") {
	DuckDB db(nullptr);
	Connection con(db);
	CommonAggregateTables(con);
	con.BeginTransaction();
	auto input = CommonAggregateInput(con, "SELECT list(v ORDER BY v),list(v ORDER BY v DESC) FROM aggregate_common");
	Optimizer optimizer(*input.binder, *con.context);
	const vector<vector<Value>> expected {
	    {Value::LIST(LogicalType::INTEGER, {Value::INTEGER(10), Value::INTEGER(10), Value::INTEGER(20),
	                                        Value::INTEGER(30), Value(LogicalType::INTEGER)}),
	     Value::LIST(LogicalType::INTEGER, {Value::INTEGER(30), Value::INTEGER(20), Value::INTEGER(10),
	                                        Value::INTEGER(10), Value(LogicalType::INTEGER)})}};
	auto control = input.plan->Copy(*con.context);
	CommonAggregateOptimizer common;
	common.VisitOperator(*control);
	control->ResolveOperatorTypes();
	REQUIRE(CommonAggregateCalls(*control, "count") == 1);
	REQUIRE(CommonAggregateCalls(*control, "list") == 1);
	auto bindings = control->GetColumnBindings();
	auto types = control->types;
	RemoveUnusedColumns unused(optimizer);
	unused.VisitOperator(control);
	control->ResolveOperatorTypes();
	REQUIRE(CommonAggregateCalls(*control, "count") == 0);
	REQUIRE(CommonAggregateCalls(*control, "list") == 1);
	REQUIRE(control->GetColumnBindings() == bindings);
	REQUIRE(control->types == types);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto positive = con.Query(make_uniq<LogicalPlanStatement>(std::move(control)));
	CheckCommonAggregateRows(*positive, expected);
	REQUIRE(positive->GetTypes() == types);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=true"));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider, false);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto selected = engine.Optimize(root, required);
	REQUIRE(selected.outcome == SearchOutcome::COMPLETED);
	REQUIRE(selected.best);
	bool pruned_costed = false;
	for (const auto &cost : engine.GetOptimizationContext(selected.best->context).cost_contexts) {
		if (!cost->IsExecutable()) {
			continue;
		}
		REQUIRE(cost->statistics);
		REQUIRE(cost->baseline_statistics);
		REQUIRE(std::isfinite(cost->cost.total));
		REQUIRE(selected.best->cost.total <= cost->cost.total);
		auto fixed = NativePlanSelection::ExtractPhysicalTree(memo, root, *cost, provider, budget, *input.binder);
		if (CommonAggregateCalls(*fixed, "list") != 1 || CommonAggregateCalls(*fixed, "count") ||
		    CommonAggregateCalls(*fixed, "count_star")) {
			continue;
		}
		pruned_costed = true;
		PreparedStatementData data(StatementType::SELECT_STATEMENT);
		data.types = fixed->output_types;
		data.physical_plan = SealAndTranslate(*con.context, std::move(fixed));
		bool native_state = false;
		vector<const_reference<PhysicalOperator>> pending {data.physical_plan->Root()};
		while (!pending.empty()) {
			auto &node = pending.back().get();
			pending.pop_back();
			if (node.type == PhysicalOperatorType::UNGROUPED_AGGREGATE) {
				auto &aggregates = node.Cast<PhysicalUngroupedAggregate>().aggregates;
				REQUIRE(aggregates.size() == 1);
				REQUIRE(aggregates[0]->Cast<BoundAggregateExpression>().Function().GetName() == "list");
				native_state = true;
			}
			for (auto child : node.GetChildren()) {
				pending.push_back(child);
			}
		}
		REQUIRE(native_state);
		AggregateCandidateCollector collector(data);
		AggregateCandidateExecutor executor(*con.context);
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			executor.Initialize(collector);
			auto start = std::chrono::steady_clock::now();
			for (;;) {
				auto state = executor.ExecuteTask();
				if (IsTerminal(state)) {
					REQUIRE(state == QueryResultState::FINISHED);
					break;
				}
				REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
				if (state == QueryResultState::BLOCKED || state == QueryResultState::NO_TASKS_AVAILABLE) {
					executor.WaitForTask();
				}
			}
			executor.CancelTasks();
			const auto &rows = collector.sink_state->Cast<AggregateCandidateRows>().rows;
			REQUIRE(rows.size() == 1);
			REQUIRE(rows[0].size() == 2);
			for (idx_t col = 0; col < 2; col++) {
				REQUIRE(rows[0][col].type() == types[col]);
				REQUIRE(Value::NotDistinctFrom(rows[0][col], expected[0][col]));
			}
			executor.Reset();
		}
	}
	CHECK(pruned_costed);
	con.Rollback();
}

TEST_CASE("CBO unused aggregate policy is independent frozen and preserves original state slots",
          "[cbo][cbo_native_rules][cbo_a58_unused_aggregate_policy]") {
	for (idx_t mode = 0; mode < 10; mode++) {
		INFO(mode);
		DuckDB db(nullptr);
		Connection con(db);
		CommonAggregateTables(con);
		con.BeginTransaction();
		auto input =
		    CommonAggregateInput(con, "SELECT list(v ORDER BY v),list(v ORDER BY v DESC) FROM aggregate_common");
		Optimizer optimizer(*input.binder, *con.context);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(input.plan));
		auto original = memo.GetLogicalGroupExpressions(root)[0];
		auto aggregate = original;
		while (memo.GetOperatorSnapshot(aggregate).GetOperator().type == LogicalOperatorType::LOGICAL_PROJECTION) {
			aggregate = memo.GetLogicalGroupExpressions(memo.GetChildGroups(aggregate)[0])[0];
		}
		REQUIRE(CommonAggregateCalls(memo.GetOperatorSnapshot(aggregate).GetOperator(), "count") == 2);
		auto version = memo.GetVersion();
		NativeRuleRegistry registry;
		RegisterNativeAggregateRules(registry);
		optional<NativeRulePolicy> policy;
		if (mode == 2 || mode == 3 || mode == 4 || mode == 9) {
			policy = NativeRulePolicy();
		}
		if (mode == 2) {
			policy->disabled.insert(OptimizerType::UNUSED_COLUMNS);
		} else if (mode == 4) {
			policy->enabled = false;
		}
		if (mode == 1 || mode == 3) {
			REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='unused_columns'"));
		} else if (mode == 5) {
			REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='common_aggregate'"));
		} else if (mode == 6) {
			REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='aggregate_function_rewriter'"));
		} else if (mode == 7 || mode == 9) {
			REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		}
		SearchBudget budget(*con.context, mode == 8 ? 0 : 100000);
		NativeRuleSearch rules(optimizer, memo, budget, registry, policy);
		REQUIRE(rules.ApplyRule(original, RuleId(6)) ==
		        (mode == 8 ? NativeRuleResult::BUDGET_EXHAUSTED : NativeRuleResult::COMPLETED));
		const bool pruned = mode == 0 || mode == 3 || mode == 5 || mode == 6 || mode == 9;
		if (!pruned) {
			REQUIRE(rules.GetCandidateRecords().empty());
			REQUIRE(memo.GetVersion() == version);
			REQUIRE(budget.GetConsumedWork() == 0);
		} else {
			REQUIRE(rules.GetCandidateRecords().size() == 1);
			bool found = false;
			for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
				auto expression = GroupExpressionId(i);
				if (!memo.IsLogicalExpression(expression)) {
					continue;
				}
				auto &node = memo.GetOperatorSnapshot(expression).GetOperator();
				found |= node.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY &&
				         !CommonAggregateCalls(node, "count") && CommonAggregateCalls(node, "list") == 2;
			}
			REQUIRE(found);
		}
		REQUIRE(CommonAggregateCalls(memo.GetOperatorSnapshot(aggregate).GetOperator(), "count") == 2);
		con.Rollback();
	}
}

TEST_CASE("Aggregate pruning remaps a reversed HAVING layout across every checkpoint",
          "[cbo][cbo_native_rules][cbo_unused_resume]") {
	DuckDB db(nullptr);
	Connection con(db);
	CommonAggregateTables(con);
	con.BeginTransaction();
	auto input = CommonAggregateInput(
	    con,
	    "SELECT k,n FROM (SELECT k,sum(v) AS unused,min(w) AS n FROM aggregate_common GROUP BY k HAVING count(*)>1) q");
	reference<LogicalOperator> node(*input.plan);
	while (node.get().type == LogicalOperatorType::LOGICAL_PROJECTION) {
		node = *node.get().children.at(0);
	}
	REQUIRE(node.get().type == LogicalOperatorType::LOGICAL_FILTER);
	auto &filter = node.get().Cast<LogicalFilter>();
	REQUIRE(filter.children.at(0)->GetColumnBindings().size() == 4);
	filter.projection_map = {ProjectionIndex(3), ProjectionIndex(2), ProjectionIndex(1), ProjectionIndex(0)};
	input.plan->ResolveOperatorTypes();
	Optimizer optimizer(*input.binder, *con.context);
	auto control = input.plan->Copy(*con.context);
	idx_t work = 0;
	AggregateOutputPruner serial(optimizer, *control, [&]() { work++; });
	REQUIRE(serial.Prune());
	struct Yield {};
	bool available = false;
	idx_t consumed = 0;
	AggregateOutputPruner interrupted(optimizer, *input.plan, [&]() {
		if (!available) {
			throw Yield();
		}
		available = false;
		consumed++;
	});
	bool complete = false;
	for (idx_t i = 0; i < work && !complete; i++) {
		available = true;
		try {
			auto changed = interrupted.Prune();
			REQUIRE(changed);
			complete = true;
		} catch (const Yield &) {
		}
	}
	REQUIRE(complete);
	REQUIRE(consumed == work);
	REQUIRE(filter.projection_map ==
	        vector<ProjectionIndex> {ProjectionIndex(2), ProjectionIndex(1), ProjectionIndex(0)});
	REQUIRE(CommonAggregateCalls(*input.plan, "sum") == 0);
	REQUIRE(CommonAggregateCalls(*input.plan, "count_star") == 1);
	input.plan->ResolveOperatorTypes();
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(input.plan)));
	CheckCommonAggregateRows(*result, {{Value::INTEGER(1), Value::INTEGER(1)}, {Value::INTEGER(2), Value::INTEGER(2)}});
	con.Rollback();
}

TEST_CASE("Unused aggregate pruning resumes through wide projections and HAVING",
          "[cbo][cbo_native_rules][cbo_unused_resume]") {
	const idx_t slice = GENERATE(1, 2, 3, 63, 64, 65);
	const bool nested = GENERATE(false, true);
	CAPTURE(slice, nested);
	DuckDB db(nullptr);
	Connection con(db);
	CommonAggregateTables(con);
	con.BeginTransaction();
	string fields;
	string args;
	for (idx_t i = 0; i < 128; i++) {
		fields += ",sum(v+" + to_string(i) + ") AS unused" + to_string(i);
		args += "min(w),";
	}
	string live = nested ? "coalesce(" + args + "min(w))" : "min(w)";
	auto input =
	    CommonAggregateInput(con, "SELECT k,n FROM (SELECT k" + fields + "," + live +
	                                  " AS n FROM aggregate_common GROUP BY k HAVING sum(w)>2 AND count(*)>1) q");
	REQUIRE(CommonAggregateCalls(*input.plan, "sum") == 129);
	Optimizer optimizer(*input.binder, *con.context);
	Memo memo;
	auto baseline = input.plan->Copy(*con.context);

	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	auto original = memo.GetLogicalGroupExpressions(root)[0];
	auto version = memo.GetVersion();
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	NativeRulePolicy policy;
	policy.disabled = {OptimizerType::PARTIAL_AGGREGATE_PUSHDOWN, OptimizerType::STATISTICS_PROPAGATION,
	                   OptimizerType::DISTINCT_AGGREGATE_REWRITE, OptimizerType::AGGREGATE_FUNCTION_REWRITER,
	                   OptimizerType::COMMON_AGGREGATE,           OptimizerType::SET_OPERATION_AGGREGATE};
	SearchBudget budget(*con.context, 20000);
	NativeRuleSearch search(optimizer, memo, budget, registry, policy);
	auto status = SchedulerResult::BUDGET_EXHAUSTED;
	idx_t stages = 0;
	Memo serial_memo;
	auto serial_root = serial_memo.InsertLogicalPlan(std::move(baseline));
	SearchBudget serial_budget(*con.context, 20000);
	NativeRuleSearch serial(optimizer, serial_memo, serial_budget, registry, policy);
	REQUIRE(serial.Explore(serial_root) == SchedulerResult::COMPLETED);
	// Preserve the previous bounds for larger slices.
	const idx_t max_stages = slice <= 3 ? serial_budget.GetConsumedWork() / (slice == 3 ? 2 : 1) + 128 : 128;
	CAPTURE(max_stages, serial_budget.GetConsumedWork(SearchWork::GENERATE));
	while (status != SchedulerResult::COMPLETED && stages < max_stages) {
		const auto before = budget.GetConsumedWork();
		SearchBudget::WorkScope stop(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		status = search.Explore(root);
		stages++;
		REQUIRE(budget.GetConsumedWork() - before <= slice);
		if (search.GetCandidateRecords().empty()) {
			REQUIRE(memo.GetVersion() == version);
		}
	}
	CAPTURE(stages, budget.GetConsumedWork(SearchWork::MATCH), budget.GetConsumedWork(SearchWork::GENERATE),
	        budget.GetConsumedWork(SearchWork::INSERT), budget.GetConsumedWork(SearchWork::CONTEXT));
	REQUIRE(status == SchedulerResult::COMPLETED);
	REQUIRE(stages > 1);
	REQUIRE(search.GetCandidateRecords().size() == serial.GetCandidateRecords().size());
	REQUIRE(budget.GetConsumedWork(SearchWork::GENERATE) == serial_budget.GetConsumedWork(SearchWork::GENERATE));

	REQUIRE_FALSE(search.GetCandidateRecords().empty());
	REQUIRE(memo.GetLogicalGroupExpressions(root).front() == original);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	idx_t executed = 0;
	for (auto &record : search.GetCandidateRecords()) {
		if (record.insertion.group != root) {
			continue;
		}
		auto candidate = memo.ExtractLogicalPlan(record.insertion.expression, *input.binder, budget);
		REQUIRE(CommonAggregateCalls(*candidate, "sum") == 1);
		REQUIRE(CommonAggregateCalls(*candidate, "min") == 1);
		REQUIRE(CommonAggregateCalls(*candidate, "count_star") == 1);
		auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(candidate)));
		CheckCommonAggregateRows(*actual, {{Value::INTEGER(1), Value::INTEGER(1)}});
		executed++;
	}
	REQUIRE(executed > 0);
	con.Rollback();
}

TEST_CASE("CBO unused aggregate native limits stop atomically and resume the same query budget",
          "[cbo][cbo_native_rules][cbo_a58_unused_aggregate_budget]") {
	for (idx_t limit : {idx_t(32), idx_t(128), idx_t(512)}) {
		INFO(limit);
		DuckDB db(nullptr);
		Connection con(db);
		CommonAggregateTables(con);
		con.BeginTransaction();
		string sql = "SELECT ";
		for (idx_t i = 0; i < 64; i++) {
			if (i) {
				sql += ",";
			}
			auto expression = "v+" + std::to_string(i);
			sql += "list(" + expression + " ORDER BY " + expression + ")";
		}
		auto input = CommonAggregateInput(con, sql + " FROM aggregate_common");
		Optimizer optimizer(*input.binder, *con.context);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(input.plan));
		auto original = memo.GetLogicalGroupExpressions(root)[0];
		auto version = memo.GetVersion();
		NativeRuleRegistry registry;
		RegisterNativeAggregateRules(registry);
		SearchBudget budget(*con.context, 1000000);
		NativeRulePolicy policy;
		policy.work_limit = limit;
		NativeRuleSearch limited(optimizer, memo, budget, registry, policy);
		REQUIRE(limited.ApplyRule(original, RuleId(6)) == NativeRuleResult::WORK_LIMIT);
		REQUIRE(budget.GetConsumedWork() == limit);
		REQUIRE_FALSE(budget.IsExhausted());
		REQUIRE(limited.GetCandidateRecords().empty());
		REQUIRE(memo.GetVersion() == version);
		NativeRuleSearch resumed(optimizer, memo, budget, registry);
		REQUIRE(resumed.ApplyRule(original, RuleId(6)) == NativeRuleResult::COMPLETED);
		REQUIRE(resumed.GetCandidateRecords().size() == 1);
		REQUIRE(budget.GetConsumedWork() > limit);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider, false);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		auto selected = engine.Optimize(root, required);
		REQUIRE(selected.outcome == SearchOutcome::COMPLETED);
		REQUIRE(selected.best);
		bool found = false;
		for (auto &cost : engine.GetOptimizationContext(selected.best->context).cost_contexts) {
			if (!cost->IsExecutable()) {
				continue;
			}
			auto fixed = NativePlanSelection::ExtractPhysicalTree(memo, root, *cost, provider, budget, *input.binder);
			if (CommonAggregateCalls(*fixed, "count") || CommonAggregateCalls(*fixed, "list") != 64) {
				continue;
			}
			found = true;
			REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
			auto actual = con.Query(make_uniq<LogicalPlanStatement>(
			    NativePlanSelection::ConsumeLogicalTree(std::move(fixed), [&]() { budget.RecordMandatoryWork(); })));
			REQUIRE_NO_FAIL(*actual);
			REQUIRE(actual->RowCount() == 1);
			REQUIRE(actual->ColumnCount() == 64);
			for (idx_t i = 0; i < 64; i++) {
				auto value = NumericCast<int32_t>(i);
				auto expected =
				    Value::LIST(LogicalType::INTEGER,
				                {Value::INTEGER(10 + value), Value::INTEGER(10 + value), Value::INTEGER(20 + value),
				                 Value::INTEGER(30 + value), Value(LogicalType::INTEGER)});
				REQUIRE(actual->GetTypes()[i] == expected.type());
				REQUIRE(Value::NotDistinctFrom(actual->Collection().GetValue(i, 0), expected));
			}
			break;
		}
		REQUIRE(found);
		con.Rollback();
	}
}

TEST_CASE("Native unused aggregate checkpoints propagate interruption and preserve fresh retry",
          "[cbo][cbo_native_rules][cbo_a58_unused_aggregate_cancel]") {
	DuckDB db(nullptr);
	Connection con(db);
	CommonAggregateTables(con);
	con.BeginTransaction();
	string sql = "SELECT ";
	for (idx_t i = 0; i < 64; i++) {
		if (i) {
			sql += ",";
		}
		auto expression = "v+" + std::to_string(i);
		sql += "list(" + expression + " ORDER BY " + expression + ")";
	}
	auto input = CommonAggregateInput(con, sql + " FROM aggregate_common");
	Optimizer optimizer(*input.binder, *con.context);
	auto cancelled = input.plan->Copy(*con.context);
	SearchBudget budget(*con.context, 100000);
	idx_t checkpoints = 0;
	RemoveUnusedColumns native(optimizer, [&]() {
		if (++checkpoints == 100) {
			con.context->Interrupt();
		}
		budget.CheckInterrupt();
	});
	REQUIRE_THROWS_MATCHES(native.VisitOperator(cancelled), std::exception,
	                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("Interrupted")));
	REQUIRE(checkpoints == 100);
	con.context->ClearInterrupt();
	auto recovered = input.plan->Copy(*con.context);
	RemoveUnusedColumns retry(optimizer);
	retry.VisitOperator(recovered);
	recovered->ResolveOperatorTypes();
	REQUIRE(CommonAggregateCalls(*recovered, "count") == 0);
	REQUIRE(CommonAggregateCalls(*recovered, "list") == 64);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(recovered)));
	REQUIRE_NO_FAIL(*actual);
	REQUIRE(actual->RowCount() == 1);
	REQUIRE(actual->ColumnCount() == 64);
	for (idx_t i = 0; i < 64; i++) {
		auto value = NumericCast<int32_t>(i);
		auto expected = Value::LIST(LogicalType::INTEGER,
		                            {Value::INTEGER(10 + value), Value::INTEGER(10 + value), Value::INTEGER(20 + value),
		                             Value::INTEGER(30 + value), Value(LogicalType::INTEGER)});
		REQUIRE(actual->GetTypes()[i] == expected.type());
		REQUIRE(Value::NotDistinctFrom(actual->Collection().GetValue(i, 0), expected));
	}
	REQUIRE(checkpoints == 100);
	con.Rollback();
}

TEST_CASE("CBO unused aggregate alternatives preserve grouped empty filtered typed and duplicate outputs",
          "[cbo][cbo_native_rules][cbo_a58_unused_aggregate_layouts]") {
	const auto asc = Value::LIST(LogicalType::INTEGER, {Value::INTEGER(10), Value::INTEGER(10), Value::INTEGER(20),
	                                                    Value::INTEGER(30), Value(LogicalType::INTEGER)});
	const auto desc = Value::LIST(LogicalType::INTEGER, {Value::INTEGER(30), Value::INTEGER(20), Value::INTEGER(10),
	                                                     Value::INTEGER(10), Value(LogicalType::INTEGER)});
	struct Profile {
		string sql;
		idx_t lists;
		idx_t count_stars;
		vector<vector<Value>> rows;
	};
	const vector<Profile> profiles {
	    {"SELECT list(v ORDER BY v) a,list(v ORDER BY v) a2,list(v ORDER BY v DESC) d FROM aggregate_common",
	     1,
	     0,
	     {{asc, asc, desc}}},
	    {"SELECT list(v ORDER BY v),list(v ORDER BY v DESC) FROM aggregate_common WHERE false",
	     1,
	     0,
	     {{Value(LogicalType::LIST(LogicalType::INTEGER)), Value(LogicalType::LIST(LogicalType::INTEGER))}}},
	    {"SELECT list(v ORDER BY v) FILTER(WHERE v>10),list(v ORDER BY v DESC) FILTER(WHERE v>10) FROM "
	     "aggregate_common",
	     1,
	     0,
	     {{Value::LIST(LogicalType::INTEGER, {Value::INTEGER(20), Value::INTEGER(30)}),
	       Value::LIST(LogicalType::INTEGER, {Value::INTEGER(30), Value::INTEGER(20)})}}},
	    {"SELECT list(v ORDER BY v) FILTER(WHERE v>10),list(v ORDER BY v DESC) FILTER(WHERE v<30) FROM "
	     "aggregate_common",
	     2,
	     0,
	     {{Value::LIST(LogicalType::INTEGER, {Value::INTEGER(20), Value::INTEGER(30)}),
	       Value::LIST(LogicalType::INTEGER, {Value::INTEGER(20), Value::INTEGER(10), Value::INTEGER(10)})}}},
	    {"SELECT list(v ORDER BY v),count(*) FROM aggregate_common", 1, 1, {{asc, Value::BIGINT(5)}}},
	    {"SELECT list(s ORDER BY s),list(s ORDER BY s DESC) FROM aggregate_common",
	     1,
	     0,
	     {{Value::LIST(LogicalType::VARCHAR,
	                   {Value("A"), Value("B"), Value("a"), Value("b"), Value(LogicalType::VARCHAR)}),
	       Value::LIST(LogicalType::VARCHAR,
	                   {Value("b"), Value("a"), Value("B"), Value("A"), Value(LogicalType::VARCHAR)})}}},
	    {"SELECT k FROM (SELECT k,list(v ORDER BY v) AS unused FROM aggregate_common GROUP BY k)",
	     0,
	     0,
	     {{Value::INTEGER(1)}, {Value::INTEGER(2)}, {Value(LogicalType::INTEGER)}}}};
	for (auto &profile : profiles) {
		INFO(profile.sql);
		DuckDB db(nullptr);
		Connection con(db);
		CommonAggregateTables(con);
		con.BeginTransaction();
		auto input = CommonAggregateInput(con, profile.sql);
		Optimizer optimizer(*input.binder, *con.context);
		auto control = input.plan->Copy(*con.context);
		CommonAggregateOptimizer common;
		common.VisitOperator(*control);
		control->ResolveOperatorTypes();
		auto types = control->types;
		auto bindings = control->GetColumnBindings();
		RemoveUnusedColumns native(optimizer);
		native.VisitOperator(control);
		control->ResolveOperatorTypes();
		REQUIRE(CommonAggregateCalls(*control, "count") == 0);
		REQUIRE(CommonAggregateCalls(*control, "list") == profile.lists);
		REQUIRE(CommonAggregateCalls(*control, "count_star") == profile.count_stars);
		REQUIRE(control->types == types);
		REQUIRE(control->GetColumnBindings() == bindings);
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		auto positive = con.Query(make_uniq<LogicalPlanStatement>(std::move(control)));
		CheckCommonAggregateRows(*positive, profile.rows);
		REQUIRE(positive->GetTypes() == types);
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=true"));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(input.plan));
		NativeRuleRegistry registry;
		RegisterNativeAggregateRules(registry);
		SearchBudget budget(*con.context, 100000);
		NativeRuleSearch rules(optimizer, memo, budget, registry);
		REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider, false);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		auto selected = engine.Optimize(root, required);
		REQUIRE(selected.outcome == SearchOutcome::COMPLETED);
		REQUIRE(selected.best);
		vector<unique_ptr<LogicalOperator>> candidates;
		for (auto &cost : engine.GetOptimizationContext(selected.best->context).cost_contexts) {
			if (!cost->IsExecutable()) {
				continue;
			}
			auto fixed = NativePlanSelection::ExtractPhysicalTree(memo, root, *cost, provider, budget, *input.binder);
			if (!CommonAggregateCalls(*fixed, "count") && CommonAggregateCalls(*fixed, "list") == profile.lists &&
			    CommonAggregateCalls(*fixed, "count_star") == profile.count_stars) {
				candidates.push_back(
				    NativePlanSelection::ConsumeLogicalTree(std::move(fixed), [&]() { budget.RecordMandatoryWork(); }));
			}
		}
		REQUIRE_FALSE(candidates.empty());
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		for (auto &candidate : candidates) {
			auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(candidate)));
			CheckCommonAggregateRows(*actual, profile.rows);
			REQUIRE(actual->GetTypes() == types);
		}
		con.Rollback();
	}
}

TEST_CASE("CBO unused aggregate rule does not publish a candidate when every state remains referenced",
          "[cbo][cbo_native_rules][cbo_a58_unused_aggregate_noop]") {
	DuckDB db(nullptr);
	Connection con(db);
	CommonAggregateTables(con);
	con.BeginTransaction();
	auto input = CommonAggregateInput(con, "SELECT avg(v),count(v) FROM aggregate_common");
	Optimizer optimizer(*input.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	auto original = memo.GetLogicalGroupExpressions(root)[0];
	auto version = memo.GetVersion();
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	REQUIRE(rules.ApplyRule(original, RuleId(6)) == NativeRuleResult::COMPLETED);
	REQUIRE(rules.GetCandidateRecords().empty());
	REQUIRE(memo.GetVersion() == version);
	con.Rollback();
}

TEST_CASE("CBO unused aggregate states preserve volatile input evaluation through fixed native replay",
          "[cbo][cbo_native_rules][cbo_a58_unused_aggregate_volatile]") {
	DuckDB db(nullptr);
	Connection con(db);
	CommonAggregateTables(con);
	REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE unused_aggregate_sequence"));
	con.BeginTransaction();
	auto input = CommonAggregateInput(con, "SELECT list(v ORDER BY v),list(v ORDER BY v DESC) FROM "
	                                       "(SELECT nextval('unused_aggregate_sequence') AS v FROM aggregate_common)");
	Optimizer optimizer(*input.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider, false);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto selected = engine.Optimize(root, required);
	REQUIRE(selected.outcome == SearchOutcome::COMPLETED);
	REQUIRE(selected.best);
	bool executed = false;
	for (auto &cost : engine.GetOptimizationContext(selected.best->context).cost_contexts) {
		if (!cost->IsExecutable()) {
			continue;
		}
		auto fixed = NativePlanSelection::ExtractPhysicalTree(memo, root, *cost, provider, budget, *input.binder);
		if (CommonAggregateCalls(*fixed, "count") || CommonAggregateCalls(*fixed, "count_star") ||
		    CommonAggregateCalls(*fixed, "list") != 1) {
			continue;
		}
		executed = true;
		PreparedStatementData data(StatementType::SELECT_STATEMENT);
		data.types = fixed->output_types;
		data.physical_plan = SealAndTranslate(*con.context, std::move(fixed));
		AggregateCandidateCollector collector(data);
		AggregateCandidateExecutor executor(*con.context);
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			executor.Initialize(collector);
			auto start = std::chrono::steady_clock::now();
			for (;;) {
				auto state = executor.ExecuteTask();
				if (IsTerminal(state)) {
					REQUIRE(state == QueryResultState::FINISHED);
					break;
				}
				REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
				if (state == QueryResultState::BLOCKED || state == QueryResultState::NO_TASKS_AVAILABLE) {
					executor.WaitForTask();
				}
			}
			executor.CancelTasks();
			const auto &rows = collector.sink_state->Cast<AggregateCandidateRows>().rows;
			REQUIRE(rows.size() == 1);
			REQUIRE(rows[0].size() == 2);
			vector<Value> asc;
			vector<Value> desc;
			for (idx_t i = 0; i < 5; i++) {
				asc.push_back(Value::BIGINT(NumericCast<int64_t>(5 * repeat + i + 1)));
				desc.push_back(Value::BIGINT(NumericCast<int64_t>(5 * repeat + 5 - i)));
			}
			auto expected_asc = Value::LIST(LogicalType::BIGINT, std::move(asc));
			auto expected_desc = Value::LIST(LogicalType::BIGINT, std::move(desc));
			REQUIRE(rows[0][0].type() == expected_asc.type());
			REQUIRE(rows[0][1].type() == expected_desc.type());
			REQUIRE(Value::NotDistinctFrom(rows[0][0], expected_asc));
			REQUIRE(Value::NotDistinctFrom(rows[0][1], expected_desc));
			executor.Reset();
		}
		break;
	}
	REQUIRE(executed);
	auto sequence = con.Query("SELECT currval('unused_aggregate_sequence')");
	REQUIRE_NO_FAIL(*sequence);
	REQUIRE(sequence->Collection().GetValue(0, 0) == Value::BIGINT(10));
	con.Rollback();
}

namespace {
void RegisterAggregateOutputContextRules(NativeRuleRegistry &registry) {
	RegisterNativeRowNumberRules(registry);
	RegisterNativeAggregateRules(registry);
	RegisterNativeSetOperationRules(registry);
	RegisterNativeJoinRules(registry);
	RegisterNativeTopNRules(registry);
	RegisterNativeScanRules(registry);
	RegisterNativeFilterRules(registry);
	RegisterNativeCompressionRules(registry);
	RegisterNativePartitionedExecutionRules(registry);
}
} // namespace

TEST_CASE("CBO aggregate join layouts retain scan occurrences and respect disabled passes",
          "[cbo][cbo_native_rules][cbo_grouped_join_layout]") {
	const auto disabled = GENERATE(string(""), string("statistics_propagation"), string("build_side_probe_side"),
	                               string("filter_pushdown"));
	enum class Input : uint8_t { GROUPED, FILTERED, OUTER, EIGHT, NINE };
	const auto input = GENERATE(Input::GROUPED, Input::FILTERED, Input::OUTER, Input::EIGHT, Input::NINE);
	auto run = [&](idx_t allowance) {
		CAPTURE(disabled, input, allowance);
		DuckDB db(nullptr);
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE f AS SELECT i%5 k, i%3 j, i::DOUBLE v FROM range(30) t(i);"
		                          "CREATE TABLE d AS SELECT i k, i%2 g FROM range(5) t(i);"
		                          "CREATE TABLE e AS SELECT i j FROM range(3) t(i)"));
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='" + disabled + "'"));
		con.BeginTransaction();
		Parser parser(*con.context);
		if (input == Input::OUTER) {
			parser.ParseQuery("SELECT count(v) FROM d LEFT JOIN f ON d.k=f.k AND d.g=f.j WHERE v IS NULL OR v<10");
		} else if (input != Input::GROUPED) {
			string sql = "SELECT d.g,count(*) FROM f JOIN d USING(k) JOIN e USING(j)";
			const idx_t extra = input == Input::FILTERED ? 0 : input == Input::EIGHT ? 5 : 6;
			for (idx_t i = 0; i < extra; i++) {
				sql += " JOIN d d" + to_string(i) + " USING(k)";
			}
			parser.ParseQuery(sql + " WHERE f.k>0 AND e.j>0 GROUP BY d.g");
		} else {
			parser.ParseQuery("SELECT g,sum(v) FROM f JOIN d USING(k) JOIN e USING(j) GROUP BY g");
		}
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		planner.plan->ResolveOperatorTypes();
		Optimizer optimizer(*planner.binder, *con.context);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		NativeRuleRegistry registry;
		RegisterNativeAggregateRules(registry);
		vector<RuleId> selected;
		for (idx_t i = 0; i < registry.GetRuleCount(); i++) {
			if (registry.GetRuleName(RuleId(i)) == "grouped_join_layout") {
				selected.emplace_back(i);
			}
		}
		REQUIRE(selected.size() == 1);
		SearchBudget budget(*con.context, 100000);
		NativeRuleSearch search(optimizer, memo, budget, registry);
		auto &jobs = search.GetMemoSearch();
		jobs.Prepare(0, jobs.SelectExplorationRules(selected));
		SearchScheduler scheduler(budget);
		jobs.ScheduleExploration(scheduler, root);
		if (allowance) {
			const auto revision = memo.GetRevision();
			while (true) {
				const auto before = budget.GetConsumedWork();
				SearchBudget::WorkScope slice(budget, allowance, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
				if (scheduler.ExecuteTasks() == SchedulerResult::COMPLETED) {
					break;
				}
				REQUIRE(budget.GetConsumedWork() > before);
				if (search.GetCandidateRecords().empty()) {
					CHECK(memo.GetRevision() == revision);
				}
			}
		} else {
			REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
		}
		const auto triggers = search.GetRuleTriggers().size();
		jobs.Prepare(1, jobs.SelectExplorationRules(selected));
		SearchScheduler next(budget);
		jobs.ScheduleExploration(next, root);
		REQUIRE(next.ExecuteTasks() == SchedulerResult::COMPLETED);
		CHECK(search.GetRuleTriggers().size() == triggers);
		if (disabled.empty() && input != Input::NINE) {
			REQUIRE(search.GetCandidateRecords().size() == 1);
			auto &record = search.GetCandidateRecords().front();
			REQUIRE(memo.GetLogicalGroupExpressions(record.target).size() == 2);
			auto plan = memo.ExtractLogicalPlan(record.insertion.expression, *planner.binder, budget);
			REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
			auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
			REQUIRE_NO_FAIL(*result);
			if (input == Input::OUTER) {
				REQUIRE(result->RowCount() == 1);
				CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(3));
			} else {
				REQUIRE(result->RowCount() == 2);
				for (idx_t row = 0; row < 2; row++) {
					auto group = result->Collection().GetValue(0, row).GetValue<int64_t>();
					if (input != Input::GROUPED) {
						CHECK(result->Collection().GetValue(1, row) == Value::BIGINT(8));
					} else {
						CHECK(result->Collection().GetValue(1, row) == Value::DOUBLE(group == 0 ? 261 : 174));
					}
				}
			}
		} else {
			CHECK(search.GetCandidateRecords().empty());
		}
		con.Rollback();
		return budget.GetConsumedWork(SearchWork::GENERATE);
	};
	const auto expected = run(0);
	CHECK(run(1) == expected);
	CHECK(run(32) == expected);
}

TEST_CASE("CBO scan pushdown resumes without publishing a partial scan", "[cbo][cbo_native_rules][cbo_scan_resume]") {
	const auto allowance = GENERATE(idx_t(100000), idx_t(8), idx_t(6));
	const auto residual = GENERATE(false, true);
	CAPTURE(allowance, residual);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE sliced_scan AS SELECT i::INTEGER AS k, 2::INTEGER AS v FROM range(6) t(i)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	string sql = "SELECT k FROM sliced_scan WHERE k>=3";
	if (residual) {
		sql += " AND k%v=1";
	}
	for (idx_t i = 1; i <= 16; i++) {
		sql += " AND k>=-" + to_string(i);
	}
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	NativeRuleRegistry registry;
	RegisterNativeScanRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto &jobs = search.GetMemoSearch();
	jobs.Prepare(0, jobs.SelectExplorationRules(vector<RuleId> {RuleId(0)}));
	SearchScheduler scheduler(budget);
	jobs.ScheduleExploration(scheduler, root);
	auto revision = memo.GetRevision();
	idx_t pauses = 0;
	for (; pauses < 512; pauses++) {
		SearchBudget::WorkScope slice(budget, allowance, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		if (scheduler.ExecuteTasks() == SchedulerResult::COMPLETED) {
			break;
		}
		if (search.GetCandidateRecords().empty()) {
			CHECK(memo.GetRevision() == revision);
		}
	}
	REQUIRE(pauses < 512);
	CHECK((pauses > 0) == (allowance < 100000));
	REQUIRE(search.GetCandidateRecords().size() == 1);
	auto &record = search.GetCandidateRecords().front();
	REQUIRE(memo.GetLogicalGroupExpressions(record.target).size() == 2);
	auto plan = memo.ExtractLogicalPlan(record.insertion.expression, *planner.binder, budget);
	REQUIRE(plan->type == (residual ? LogicalOperatorType::LOGICAL_FILTER : LogicalOperatorType::LOGICAL_GET));
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->Collection().Count() == (residual ? 2 : 3));
	for (idx_t i = 0; i < result->Collection().Count(); i++) {
		CHECK(result->Collection().GetValue(0, i) == Value::INTEGER(3 + i * (residual ? 2 : 1)));
	}
	con.Rollback();
}

TEST_CASE("CBO pushdown without pullup only reads constraints required through projections",
          "[cbo][cbo_native_rules][cbo_filter_demand]") {
	const auto filtered = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	string columns = "i::INTEGER AS k";
	for (idx_t i = 1; i < 64; i++) {
		columns += ", i::INTEGER AS c" + to_string(i);
	}
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE demand AS SELECT " + columns + " FROM range(5) t(i)"));
	con.BeginTransaction();
	auto measure = [&](bool pull_up, const string &key) {
		CAPTURE(pull_up, key);
		Parser parser(*con.context);
		string sql = "SELECT * FROM (SELECT " + key + " AS filter_key, * FROM (SELECT * FROM demand) a) b";
		if (filtered) {
			sql += " WHERE filter_key>=3";
		}
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		planner.plan->ResolveOperatorTypes();
		if (filtered) {
			auto child = std::move(planner.plan->children[0]);
			planner.plan = std::move(child);
		}
		Optimizer optimizer(*planner.binder, *con.context);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		auto head = memo.GetRepresentativeExpressionId(root);
		NativeRuleRegistry registry;
		RegisterNativeFilterRules(registry);
		NativeRulePolicy policy;
		if (!pull_up) {
			policy.disabled.insert(OptimizerType::FILTER_PULLUP);
		}
		SearchBudget budget(*con.context, 100000);
		NativeRuleSearch rules(optimizer, memo, budget, registry, policy);
		REQUIRE(rules.ApplyRule(head, RuleId(0)) == NativeRuleResult::COMPLETED);
		REQUIRE(rules.GetCandidateRecords().size() == (filtered ? 1 : 0));
		if (filtered) {
			auto plan = memo.ExtractLogicalPlan(rules.GetCandidateRecords().front().insertion.expression,
			                                    *planner.binder, budget);
			auto rows = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
			REQUIRE_NO_FAIL(*rows);
			REQUIRE(rows->Collection().Count() == 2);
			CHECK(rows->Collection().GetValue(0, 0) == Value::INTEGER(3));
			CHECK(rows->Collection().GetValue(0, 1) == Value::INTEGER(4));
		}
		return budget.GetConsumedWork(SearchWork::GENERATE);
	};
	auto full = measure(true, "c63");
	auto restricted = measure(false, "c63");
	CAPTURE(full, restricted, filtered);
	CHECK(restricted + 63 * 2 <= full);
	if (filtered) {
		const auto early = measure(false, "least(k, c1)");
		const auto late = measure(false, "least(k, c63)");
		CHECK(early < late);
	}
	con.Rollback();
}

TEST_CASE("CBO relation filter resumes across opaque inputs and scan rewrites",
          "[cbo][cbo_native_rules][cbo_relation_resume]") {
	const auto allowance = GENERATE(idx_t(100000), idx_t(8), idx_t(16));
	const auto opaque = GENERATE(false, true);
	const auto pull_up = GENERATE(false, true);
	CAPTURE(allowance, opaque, pull_up);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE sliced_scan AS SELECT i::INTEGER AS k, 2::INTEGER AS v FROM range(6) t(i)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	string sql = "SELECT k FROM sliced_scan WHERE k>=3";
	if (opaque) {
		sql = "SELECT k FROM (SELECT k FROM (SELECT k FROM sliced_scan WHERE k>=1) a) b WHERE k>=3";
	}
	for (idx_t i = 1; i <= 16; i++) {
		sql += " AND k>=-" + to_string(i);
	}
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	NativeRuleRegistry registry;
	RegisterNativeFilterRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRulePolicy policy;
	if (!pull_up) {
		policy.disabled.insert(OptimizerType::FILTER_PULLUP);
	}
	NativeRuleSearch search(optimizer, memo, budget, registry, policy);
	auto &jobs = search.GetMemoSearch();
	jobs.Prepare(0, jobs.SelectExplorationRules(vector<RuleId> {RuleId(0)}));
	SearchScheduler scheduler(budget);
	jobs.ScheduleExploration(scheduler, root);
	auto revision = memo.GetRevision();
	idx_t pauses = 0;
	for (; pauses < 4096; pauses++) {
		SearchBudget::WorkScope slice(budget, allowance, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		if (scheduler.ExecuteTasks() == SchedulerResult::COMPLETED) {
			break;
		}
		if (search.GetCandidateRecords().empty()) {
			CHECK(memo.GetRevision() == revision);
		}
	}
	REQUIRE(pauses < 4096);
	CHECK((pauses > 0) == (allowance < 100000));
	REQUIRE_FALSE(search.GetCandidateRecords().empty());
	bool selected = false;
	auto plan = NativeRuleFragment::ExtractLogicalPlan(
	    memo, root,
	    [&](GroupId group) {
		    for (auto &record : search.GetCandidateRecords()) {
			    if (record.target == group) {
				    selected = true;
				    return record.insertion.expression;
			    }
		    }
		    return GroupExpressionId();
	    },
	    budget, *planner.binder);
	REQUIRE(selected);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->Collection().Count() == 3);
	for (idx_t i = 0; i < result->Collection().Count(); i++) {
		CHECK(result->Collection().GetValue(0, i) == Value::INTEGER(3 + i));
	}
	con.Rollback();
}

TEST_CASE("CBO full registry propagates aggregate consumers across HAVING before pruning unused states",
          "[cbo][cbo_native_rules][cbo_a58_aggregate_output_context]") {
	DuckDB db(nullptr);
	Connection con(db);
	CommonAggregateTables(con);
	const string sql = "SELECT k FROM (SELECT k,avg(v) AS unused FROM aggregate_common GROUP BY k HAVING count(*)>1)";
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	auto client = con.Query(sql);
	CheckCommonAggregateRows(*client, {{Value::INTEGER(1)}, {Value::INTEGER(2)}});
	REQUIRE(client->GetTypes() == vector<LogicalType> {LogicalType::INTEGER});
	con.BeginTransaction();
	auto input = CommonAggregateInput(con, sql);
	REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *input.plan));
	REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *input.plan));
	Optimizer optimizer(*input.binder, *con.context);
	auto control = input.plan->Copy(*con.context);
	CommonAggregateOptimizer common;
	common.VisitOperator(*control);
	control->ResolveOperatorTypes();
	auto bindings = control->GetColumnBindings();
	auto types = control->types;
	RemoveUnusedColumns native(optimizer);
	native.VisitOperator(control);
	control->ResolveOperatorTypes();
	REQUIRE(CommonAggregateCalls(*control, "avg") == 0);
	REQUIRE(CommonAggregateCalls(*control, "sum") == 0);
	REQUIRE(CommonAggregateCalls(*control, "count") == 0);
	REQUIRE(CommonAggregateCalls(*control, "count_star") == 1);
	REQUIRE(control->GetColumnBindings() == bindings);
	REQUIRE(control->types == types);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto positive = con.Query(make_uniq<LogicalPlanStatement>(std::move(control)));
	CheckCommonAggregateRows(*positive, {{Value::INTEGER(1)}, {Value::INTEGER(2)}});
	REQUIRE(positive->GetTypes() == types);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=true"));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	NativeRuleRegistry registry;
	RegisterAggregateOutputContextRules(registry);
	SearchBudget budget(*con.context, 300000);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider, false);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto selected = engine.Optimize(root, required);
	REQUIRE(selected.outcome == SearchOutcome::COMPLETED);
	REQUIRE(selected.best);
	bool logical_pruned = false;
	bool physical_pruned = false;
	string audit;
	for (auto &cost : engine.GetOptimizationContext(selected.best->context).cost_contexts) {
		if (!cost->IsExecutable()) {
			continue;
		}
		REQUIRE(cost->statistics);
		REQUIRE(cost->baseline_statistics);
		REQUIRE(std::isfinite(cost->cost.total));
		REQUIRE(selected.best->cost.total <= cost->cost.total);
		auto fixed = NativePlanSelection::ExtractPhysicalTree(memo, root, *cost, provider, budget, *input.binder);
		auto avgs = CommonAggregateCalls(*fixed, "avg");
		auto sums = CommonAggregateCalls(*fixed, "sum");
		auto counts = CommonAggregateCalls(*fixed, "count");
		auto stars = CommonAggregateCalls(*fixed, "count_star");
		logical_pruned |= !avgs && !sums && !counts && stars == 1;
		audit += " avg=" + std::to_string(avgs) + " sum=" + std::to_string(sums) + " count=" + std::to_string(counts) +
		         " star=" + std::to_string(stars);
		PreparedStatementData data(StatementType::SELECT_STATEMENT);
		data.types = fixed->output_types;
		data.physical_plan = SealAndTranslate(*con.context, std::move(fixed));
		vector<const_reference<PhysicalOperator>> pending {data.physical_plan->Root()};
		bool saw_aggregate = false;
		bool count_only = true;
		while (!pending.empty()) {
			auto &node = pending.back().get();
			pending.pop_back();
			optional_ptr<const vector<unique_ptr<Expression>>> aggregates;
			if (node.type == PhysicalOperatorType::HASH_GROUP_BY) {
				aggregates = node.Cast<PhysicalHashAggregate>().grouped_aggregate_data.aggregates;
			} else if (node.type == PhysicalOperatorType::PERFECT_HASH_GROUP_BY) {
				aggregates = node.Cast<PhysicalPerfectHashAggregate>().aggregates;
			}
			if (aggregates) {
				saw_aggregate = true;
				count_only &= aggregates->size() == 1 &&
				              (*aggregates)[0]->Cast<BoundAggregateExpression>().Function().GetName() == "count_star";
			}
			for (auto child : node.GetChildren()) {
				pending.push_back(child);
			}
		}
		physical_pruned |= saw_aggregate && count_only;
		AggregateCandidateCollector collector(data);
		AggregateCandidateExecutor executor(*con.context);
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			executor.Initialize(collector);
			auto start = std::chrono::steady_clock::now();
			for (;;) {
				auto state = executor.ExecuteTask();
				if (IsTerminal(state)) {
					REQUIRE(state == QueryResultState::FINISHED);
					break;
				}
				REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
				if (state == QueryResultState::BLOCKED || state == QueryResultState::NO_TASKS_AVAILABLE) {
					executor.WaitForTask();
				}
			}
			executor.CancelTasks();
			const auto &rows = collector.sink_state->Cast<AggregateCandidateRows>().rows;
			REQUIRE(rows.size() == 2);
			bool one = false;
			bool two = false;
			for (auto &row : rows) {
				REQUIRE(row.size() == 1);
				REQUIRE(row[0].type() == LogicalType::INTEGER);
				one |= row[0] == Value::INTEGER(1);
				two |= row[0] == Value::INTEGER(2);
			}
			REQUIRE(one);
			REQUIRE(two);
			executor.Reset();
		}
	}
	INFO(audit);
	CHECK(logical_pruned);
	CHECK(physical_pruned);
	con.Rollback();
}

TEST_CASE("CBO aggregate output matching retains input opacity and old projection-only contracts",
          "[cbo][cbo_native_rules][cbo_a58_aggregate_output_pattern]") {
	DuckDB db(nullptr);
	Connection con(db);
	CommonAggregateTables(con);
	con.BeginTransaction();
	auto input = CommonAggregateInput(con, "SELECT k FROM (SELECT k,avg(v) AS unused FROM aggregate_common "
	                                       "GROUP BY k HAVING count(*)>1)");
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	SearchBudget budget(*con.context, 100000);
	auto old_pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                      {MemoPattern::CreateProjectionAggregatePattern()});
	idx_t old_matches = 0;
	REQUIRE(NativeRuleAdapter::EnumerateBindings(memo, root, old_pattern, budget, [&](const MemoBinding &) {
		        old_matches++;
		        return true;
	        }) == MemoMatchResult::COMPLETED);
	REQUIRE(old_matches == 0);
	auto output = MemoPattern::CreateAggregateOutputPattern();
	REQUIRE_FALSE(output.IsFullySpecified());
	auto pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION, {output});
	idx_t matches = 0;
	REQUIRE(NativeRuleAdapter::EnumerateBindings(memo, root, pattern, budget, [&](const MemoBinding &binding) {
		        matches++;
		        idx_t filters = 0;
		        idx_t aggregates = 0;
		        idx_t opaque = 0;
		        vector<reference<const MemoBinding>> pending {binding};
		        while (!pending.empty()) {
			        auto &node = pending.back().get();
			        pending.pop_back();
			        if (!node.expression.IsValid()) {
				        opaque++;
			        } else {
				        auto type = memo.GetOperatorSnapshot(node.expression).GetOperator().type;
				        filters += type == LogicalOperatorType::LOGICAL_FILTER;
				        aggregates += type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY;
				        REQUIRE(type != LogicalOperatorType::LOGICAL_GET);
			        }
			        for (auto &child : node.children) {
				        pending.push_back(child);
			        }
		        }
		        REQUIRE(filters == 1);
		        REQUIRE(aggregates == 1);
		        REQUIRE(opaque == 1);
		        return true;
	        }) == MemoMatchResult::COMPLETED);
	REQUIRE(matches == 1);
	NativeRuleRegistry registry;
	NativeRuleDefinition invalid;
	invalid.name = "invalid_aggregate_output_dependency";
	invalid.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	invalid.pattern = pattern;
	invalid.legal = [](const MemoBinding &, NativeRuleContext &) {
		return true;
	};
	invalid.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	REQUIRE_THROWS_MATCHES(registry.RegisterRule(std::move(invalid)), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("fully specified")));
	con.Rollback();
}

TEST_CASE("CBO aggregate consumers preserve nullable HAVING counts sums and nested filters",
          "[cbo][cbo_native_rules][cbo_a58_aggregate_output_layouts]") {
	struct Profile {
		string sql;
		idx_t counts;
		idx_t sums;
		idx_t stars;
		vector<vector<Value>> rows;
	};
	const vector<Profile> profiles {
	    {"SELECT k FROM (SELECT k,avg(v) AS unused FROM aggregate_common GROUP BY k HAVING count(v)=0)",
	     1,
	     0,
	     0,
	     {{Value(LogicalType::INTEGER)}}},
	    {"SELECT k FROM (SELECT k,avg(v) AS unused FROM aggregate_common GROUP BY k HAVING sum(v)>20)",
	     0,
	     1,
	     0,
	     {{Value::INTEGER(2)}}},
	    {"SELECT k FROM (SELECT k,avg(v) AS unused FROM aggregate_common GROUP BY k HAVING count(*)>1) WHERE k>=2",
	     0,
	     0,
	     1,
	     {{Value::INTEGER(2)}}},
	    {"SELECT k,n FROM (SELECT k,avg(v) AS unused,count(*)+1 AS n FROM aggregate_common GROUP BY k "
	     "HAVING count(*)>1)",
	     0,
	     0,
	     1,
	     {{Value::INTEGER(1), Value::BIGINT(3)}, {Value::INTEGER(2), Value::BIGINT(3)}}}};
	idx_t profile_number = 0;
	for (auto &profile : profiles) {
		auto current_profile = profile_number++;
		INFO(profile.sql);
		DuckDB db(nullptr);
		Connection con(db);
		CommonAggregateTables(con);
		con.BeginTransaction();
		auto input = CommonAggregateInput(con, profile.sql);
		Optimizer optimizer(*input.binder, *con.context);
		auto control = input.plan->Copy(*con.context);
		CommonAggregateOptimizer common;
		common.VisitOperator(*control);
		control->ResolveOperatorTypes();
		auto types = control->types;
		auto bindings = control->GetColumnBindings();
		RemoveUnusedColumns native(optimizer);
		native.VisitOperator(control);
		control->ResolveOperatorTypes();
		REQUIRE(CommonAggregateCalls(*control, "avg") == 0);
		REQUIRE(CommonAggregateCalls(*control, "count") == profile.counts);
		REQUIRE(CommonAggregateCalls(*control, "sum") == profile.sums);
		REQUIRE(CommonAggregateCalls(*control, "count_star") == profile.stars);
		REQUIRE(control->types == types);
		REQUIRE(control->GetColumnBindings() == bindings);
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		auto positive = con.Query(make_uniq<LogicalPlanStatement>(std::move(control)));
		CheckCommonAggregateRows(*positive, profile.rows);
		REQUIRE(positive->GetTypes() == types);
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=true"));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(input.plan));
		NativeRuleRegistry registry;
		RegisterAggregateOutputContextRules(registry);
		SearchBudget budget(*con.context, 10000000);
		NativeRuleSearch rules(optimizer, memo, budget, registry);
		auto outcome = rules.Explore();
		INFO("work=" << budget.GetConsumedWork() << " groups=" << memo.GetGroupCount() << " expressions="
		             << memo.GetExpressionCount() << " records=" << rules.GetCandidateRecords().size());
		vector<idx_t> triggers(registry.GetRuleCount(), 0);
		vector<idx_t> emissions(registry.GetRuleCount(), 0);
		for (auto &trigger : rules.GetRuleTriggers()) {
			triggers[trigger.rule.index]++;
			emissions[trigger.rule.index] += trigger.candidates;
		}
		string trace;
		for (idx_t i = 0; i < triggers.size(); i++) {
			if (triggers[i]) {
				trace += " rule" + std::to_string(i) + ":" + std::to_string(triggers[i]) + "/" +
				         std::to_string(emissions[i]);
			}
		}
		INFO(trace);
		const auto report_path = FileSystem::GetEnvVariable("CBO_AGGREGATE_COST_AUDIT");
		if (!report_path.empty()) {
			std::ofstream report(report_path + ".output_context.jsonl", std::ios::app);
			REQUIRE(report.good());
			report << "{\"profile\":" << current_profile << ",\"work\":" << budget.GetConsumedWork()
			       << ",\"groups\":" << memo.GetGroupCount() << ",\"expressions\":" << memo.GetExpressionCount()
			       << ",\"records\":" << rules.GetCandidateRecords().size()
			       << ",\"complete\":" << (outcome == SchedulerResult::COMPLETED ? "true" : "false") << "}\n";
		}
		REQUIRE(outcome == SchedulerResult::COMPLETED);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider, false);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		auto selected = engine.Optimize(root, required);
		REQUIRE(selected.outcome == SearchOutcome::COMPLETED);
		REQUIRE(selected.best);
		vector<unique_ptr<LogicalOperator>> candidates;
		for (auto &cost : engine.GetOptimizationContext(selected.best->context).cost_contexts) {
			if (!cost->IsExecutable()) {
				continue;
			}
			REQUIRE(cost->statistics);
			REQUIRE(cost->baseline_statistics);
			auto fixed = NativePlanSelection::ExtractPhysicalTree(memo, root, *cost, provider, budget, *input.binder);
			if (!CommonAggregateCalls(*fixed, "avg") && CommonAggregateCalls(*fixed, "count") == profile.counts &&
			    CommonAggregateCalls(*fixed, "sum") == profile.sums &&
			    CommonAggregateCalls(*fixed, "count_star") == profile.stars) {
				candidates.push_back(
				    NativePlanSelection::ConsumeLogicalTree(std::move(fixed), [&]() { budget.RecordMandatoryWork(); }));
			}
		}
		REQUIRE_FALSE(candidates.empty());
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		for (auto &candidate : candidates) {
			auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(candidate)));
			CheckCommonAggregateRows(*actual, profile.rows);
			REQUIRE(actual->GetTypes() == types);
		}
		con.Rollback();
	}
}

TEST_CASE("CBO unused aggregate output contexts preserve separately evaluated HAVING filters",
          "[cbo][cbo_native_rules][cbo_a58_aggregate_output_effects]") {
	DuckDB db(nullptr);
	Connection con(db);
	CommonAggregateTables(con);
	con.BeginTransaction();
	auto input = CommonAggregateInput(con, "SELECT k FROM (SELECT k,avg(v) AS unused FROM aggregate_common "
	                                       "GROUP BY k HAVING count(*)>1 AND random()>=0)");
	Optimizer optimizer(*input.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	auto original = memo.GetLogicalGroupExpressions(root)[0];
	bool saw_volatile_filter = false;
	for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
		auto expression = GroupExpressionId(i);
		if (memo.IsLogicalExpression(expression)) {
			auto &snapshot = memo.GetOperatorSnapshot(expression);
			saw_volatile_filter |= snapshot.GetOperator().type == LogicalOperatorType::LOGICAL_FILTER &&
			                       snapshot.RequiresSeparateEvaluation();
		}
	}
	REQUIRE(saw_volatile_filter);
	auto version = memo.GetVersion();
	NativeRuleRegistry registry;
	RegisterNativeAggregateRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	REQUIRE(rules.ApplyRule(original, RuleId(6)) == NativeRuleResult::COMPLETED);
	REQUIRE(rules.GetCandidateRecords().empty());
	REQUIRE(memo.GetVersion() == version);
	REQUIRE(budget.GetConsumedWork() > 0);
	con.Rollback();
}

TEST_CASE("CBO aggregate output reference propagation stops atomically at local work limits",
          "[cbo][cbo_native_rules][cbo_a58_aggregate_output_budget]") {
	for (idx_t limit : {idx_t(32), idx_t(128), idx_t(512)}) {
		INFO(limit);
		DuckDB db(nullptr);
		Connection con(db);
		CommonAggregateTables(con);
		con.BeginTransaction();
		string sql = "SELECT k FROM (SELECT k";
		for (idx_t i = 0; i < 128; i++) {
			sql += ",avg(v+" + std::to_string(i) + ") AS a" + std::to_string(i);
		}
		sql += " FROM aggregate_common GROUP BY k HAVING count(*)>1)";
		auto input = CommonAggregateInput(con, sql);
		Optimizer optimizer(*input.binder, *con.context);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(input.plan));
		auto original = memo.GetLogicalGroupExpressions(root)[0];
		auto version = memo.GetVersion();
		NativeRuleRegistry registry;
		RegisterNativeAggregateRules(registry);
		SearchBudget budget(*con.context, 1000000);
		NativeRulePolicy policy;
		policy.work_limit = limit;
		NativeRuleSearch limited(optimizer, memo, budget, registry, policy);
		REQUIRE(limited.ApplyRule(original, RuleId(6)) == NativeRuleResult::WORK_LIMIT);
		REQUIRE(limited.GetCandidateRecords().empty());
		REQUIRE(memo.GetVersion() == version);
		REQUIRE(budget.GetConsumedWork() == limit);
		REQUIRE_FALSE(budget.IsExhausted());
		NativeRuleSearch resumed(optimizer, memo, budget, registry);
		REQUIRE(resumed.ApplyRule(original, RuleId(6)) == NativeRuleResult::COMPLETED);
		REQUIRE(resumed.GetCandidateRecords().size() == 1);
		bool found = false;
		for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
			auto expression = GroupExpressionId(i);
			if (!memo.IsLogicalExpression(expression)) {
				continue;
			}
			auto &node = memo.GetOperatorSnapshot(expression).GetOperator();
			found |= node.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY && node.expressions.size() == 1 &&
			         CommonAggregateCalls(node, "count_star") == 1;
		}
		REQUIRE(found);
		REQUIRE(budget.GetConsumedWork() > limit);
		con.Rollback();
	}
}

TEST_CASE("CBO unused aggregate consumers prune projection slots without removing aggregate states",
          "[cbo][cbo_native_rules][cbo_a58_aggregate_projection_slots]") {
	DuckDB db(nullptr);
	Connection con(db);
	CommonAggregateTables(con);
	const string sql = "SELECT k,a FROM (SELECT k,sum(v) AS a,k+100 AS unused FROM aggregate_common GROUP BY k)";
	const vector<vector<Value>> rows {{Value::INTEGER(1), Value::HUGEINT(20)},
	                                  {Value::INTEGER(2), Value::HUGEINT(50)},
	                                  {Value(LogicalType::INTEGER), Value(LogicalType::HUGEINT)}};
	auto shape = [](const LogicalOperator &root) {
		pair<idx_t, idx_t> result {0, 0};
		vector<const_reference<LogicalOperator>> pending {root};
		while (!pending.empty()) {
			auto &node = pending.back().get();
			pending.pop_back();
			if (node.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
				result.first += node.expressions.size();
			} else if (node.type == LogicalOperatorType::LOGICAL_PROJECTION) {
				result.second += node.expressions.size();
			}
			for (auto &child : node.children) {
				pending.push_back(*child);
			}
		}
		return result;
	};
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	auto client = con.Query(sql);
	CheckCommonAggregateRows(*client, rows);
	con.BeginTransaction();
	auto input = CommonAggregateInput(con, sql);
	Optimizer optimizer(*input.binder, *con.context);
	auto original_shape = shape(*input.plan);
	auto control = input.plan->Copy(*con.context);
	control->ResolveOperatorTypes();
	auto bindings = control->GetColumnBindings();
	auto types = control->types;
	RemoveUnusedColumns native(optimizer);
	native.VisitOperator(control);
	control->ResolveOperatorTypes();
	auto native_shape = shape(*control);
	INFO(input.plan->ToString());
	INFO(control->ToString());
	REQUIRE(native_shape.first == original_shape.first);
	REQUIRE(native_shape.second < original_shape.second);
	REQUIRE(control->GetColumnBindings() == bindings);
	REQUIRE(control->types == types);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto positive = con.Query(make_uniq<LogicalPlanStatement>(std::move(control)));
	CheckCommonAggregateRows(*positive, rows);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=true"));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	NativeRuleRegistry registry;
	RegisterAggregateOutputContextRules(registry);
	SearchBudget budget(*con.context, 1000000);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider, false);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto selected = engine.Optimize(root, required);
	REQUIRE(selected.outcome == SearchOutcome::COMPLETED);
	REQUIRE(selected.best);
	vector<unique_ptr<LogicalOperator>> pruned;
	bool physical_pruned = false;
	bool single_projection = false;
	for (auto &cost : engine.GetOptimizationContext(selected.best->context).cost_contexts) {
		if (!cost->IsExecutable()) {
			continue;
		}
		REQUIRE(std::isfinite(cost->cost.total));
		REQUIRE(selected.best->cost.total <= cost->cost.total);
		auto fixed = NativePlanSelection::ExtractPhysicalTree(memo, root, *cost, provider, budget, *input.binder);
		bool selected_pruned_layout = false;
		fixed = NativePlanSelection::WithLogicalView(
		    std::move(fixed),
		    [&](LogicalOperator &logical) {
			    const auto candidate_shape = shape(logical);
			    selected_pruned_layout =
			        candidate_shape.first == native_shape.first && candidate_shape.second <= native_shape.second;
			    if (selected_pruned_layout) {
				    single_projection |=
				        logical.type == LogicalProjection::TYPE && candidate_shape.second == types.size();
				    auto copy = logical.Copy(*con.context);
				    copy->ResolveOperatorTypes();
				    pruned.push_back(std::move(copy));
			    }
		    },
		    [&]() { budget.RecordMandatoryWork(); });
		if (selected_pruned_layout) {
			PreparedStatementData data(StatementType::SELECT_STATEMENT);
			data.types = fixed->output_types;
			data.physical_plan = SealAndTranslate(*con.context, std::move(fixed));
			idx_t slots = 0;
			vector<const_reference<PhysicalOperator>> pending {data.physical_plan->Root()};
			while (!pending.empty()) {
				auto &node = pending.back().get();
				pending.pop_back();
				if (node.type == PhysicalOperatorType::PROJECTION) {
					slots += node.Cast<PhysicalProjection>().select_list.size();
				}
				for (auto child : node.GetChildren()) {
					pending.push_back(child);
				}
			}
			physical_pruned |= slots <= native_shape.second;
			AggregateCandidateCollector collector(data);
			AggregateCandidateExecutor executor(*con.context);
			for (idx_t repeat = 0; repeat < 2; repeat++) {
				executor.Initialize(collector);
				auto start = std::chrono::steady_clock::now();
				for (;;) {
					auto state = executor.ExecuteTask();
					if (IsTerminal(state)) {
						REQUIRE(state == QueryResultState::FINISHED);
						break;
					}
					REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
					if (state == QueryResultState::BLOCKED || state == QueryResultState::NO_TASKS_AVAILABLE) {
						executor.WaitForTask();
					}
				}
				executor.CancelTasks();
				const auto &actual = collector.sink_state->Cast<AggregateCandidateRows>().rows;
				REQUIRE(actual.size() == rows.size());
				vector<bool> matched(rows.size(), false);
				for (auto &row : actual) {
					REQUIRE(row.size() == types.size());
					bool found = false;
					for (idx_t target = 0; target < rows.size(); target++) {
						if (matched[target]) {
							continue;
						}
						bool same = true;
						for (idx_t col = 0; col < row.size(); col++) {
							REQUIRE(row[col].type() == types[col]);
							same &= Value::NotDistinctFrom(row[col], rows[target][col]);
						}
						if (same) {
							matched[target] = true;
							found = true;
							break;
						}
					}
					REQUIRE(found);
				}
				executor.Reset();
			}
		}
	}
	REQUIRE_FALSE(pruned.empty());
	REQUIRE(physical_pruned);
	REQUIRE(single_projection);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	for (auto &candidate : pruned) {
		auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(candidate)));
		CheckCommonAggregateRows(*actual, rows);
		REQUIRE(actual->GetTypes() == types);
	}
	con.Rollback();
}

namespace {
struct IntrinsicVolatileAggregateInfo : public AggregateFunctionInfo {
	explicit IntrinsicVolatileAggregateInfo(aggregate_finalize_t finalize_p) : native_finalize(finalize_p) {
	}

	aggregate_finalize_t native_finalize;
	std::atomic<int64_t> finalizations {0};
};

void FinalizeIntrinsicVolatileAggregate(Vector &states, AggregateFinalizeInputData &input, Vector &result, idx_t count,
                                        idx_t offset) {
	auto &info = input.function.GetExtraFunctionInfo().Cast<IntrinsicVolatileAggregateInfo>();
	Vector counts(LogicalType::BIGINT, count);
	info.native_finalize(states, input, counts, count, 0);
	FlatVector::SetSize(counts, count_t(count));
	auto values = counts.Values<int64_t>();
	auto writer = FlatVector::Writer<int64_t>(result, count, offset);
	for (auto entry : values) {
		writer.WriteValue(entry.GetValue() + 1000 * ++info.finalizations);
	}
}

shared_ptr<IntrinsicVolatileAggregateInfo> RegisterIntrinsicVolatileAggregate(Connection &con) {
	auto functions = CountFun::GetFunctions();
	auto function = *functions.GetFunctionByArguments(*con.context, {LogicalType::BIGINT});
	auto info = make_shared_ptr<IntrinsicVolatileAggregateInfo>(function.GetStateFinalizeCallback());
	function.SetName("cbo_intrinsic_volatile_count");
	function.SetVolatile();
	function.SetStatisticsCallback(nullptr);
	function.SetStateFinalizeCallback(FinalizeIntrinsicVolatileAggregate);
	function.SetExtraFunctionInfo(info);
	CreateAggregateFunctionInfo create(function);
	con.context->RunFunctionInTransaction(
	    [&]() { Catalog::GetSystemCatalog(*con.context).CreateFunction(*con.context, create); });
	return info;
}
} // namespace

TEST_CASE("CBO and native binding preserve independent intrinsically volatile aggregate calls",
          "[cbo][cbo_native_rules][cbo_a58_intrinsic_volatile_aggregate]") {
	auto cbo = GENERATE(false, true);
	INFO(cbo);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query(cbo ? "SET debug_enable_cbo=true" : "SET debug_enable_cbo=false"));
	auto info = RegisterIntrinsicVolatileAggregate(con);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE intrinsic_volatile_inputs(v BIGINT); "
	                          "INSERT INTO intrinsic_volatile_inputs VALUES (1),(2),(2),(NULL)"));
	auto prepared = con.Prepare("SELECT cbo_intrinsic_volatile_count(v),cbo_intrinsic_volatile_count(v) "
	                            "FROM intrinsic_volatile_inputs");
	REQUIRE_FALSE(prepared->HasError());
	REQUIRE(info->finalizations.load() == 0);
	auto result = prepared->Execute();
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->GetTypes() == vector<LogicalType> {LogicalType::BIGINT, LogicalType::BIGINT});
	REQUIRE(result->RowCount() == 1);
	auto first = result->Collection().GetValue(0, 0).GetValue<int64_t>();
	auto second = result->Collection().GetValue(1, 0).GetValue<int64_t>();
	CHECK(first != second);
	CHECK(info->finalizations.load() == 2);
	CHECK(first % 1000 == 3);
	CHECK(second % 1000 == 3);
}

TEST_CASE("CBO and native aliases retain one intrinsically volatile aggregate occurrence",
          "[cbo][cbo_native_rules][cbo_a58_intrinsic_volatile_alias]") {
	auto cbo = GENERATE(false, true);
	INFO(cbo);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query(cbo ? "SET debug_enable_cbo=true" : "SET debug_enable_cbo=false"));
	auto info = RegisterIntrinsicVolatileAggregate(con);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE intrinsic_volatile_inputs(v BIGINT); "
	                          "INSERT INTO intrinsic_volatile_inputs VALUES (1),(2),(2),(NULL)"));
	auto result = con.Query("SELECT cbo_intrinsic_volatile_count(v) AS a,a FROM intrinsic_volatile_inputs");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->RowCount() == 1);
	CHECK(result->Collection().GetValue(0, 0) == result->Collection().GetValue(1, 0));
	CHECK(info->finalizations.load() == 1);
}

TEST_CASE("CBO volatile aggregate occurrences survive aliases clauses macros and prepared replay",
          "[cbo][cbo_native_rules][cbo_a58_intrinsic_volatile_contexts]") {
	struct Profile {
		string sql;
		idx_t finalizations;
		idx_t columns;
		int64_t payload;
		bool shared;
		bool sum;
	};
	const vector<Profile> profiles {
	    {"SELECT cbo_intrinsic_volatile_count(v) a,a FROM intrinsic_volatile_inputs", 1, 2, 3, true, false},
	    {"SELECT cbo_intrinsic_volatile_count(v) a,a b,b FROM intrinsic_volatile_inputs", 1, 3, 3, true, false},
	    {"SELECT cbo_intrinsic_volatile_count(v) a,a FROM intrinsic_volatile_inputs HAVING a>0", 1, 2, 3, true, false},
	    {"SELECT cbo_intrinsic_volatile_count(v) a,a FROM intrinsic_volatile_inputs "
	     "HAVING cbo_intrinsic_volatile_count(v)>0",
	     2, 2, 3, true, false},
	    {"SELECT cbo_intrinsic_volatile_count(DISTINCT v),cbo_intrinsic_volatile_count(DISTINCT v) "
	     "FROM intrinsic_volatile_inputs",
	     2, 2, 2, false, false},
	    {"SELECT cbo_intrinsic_volatile_count(v) FILTER(WHERE v>=2),"
	     "cbo_intrinsic_volatile_count(v) FILTER(WHERE v>=2) FROM intrinsic_volatile_inputs",
	     2, 2, 2, false, false},
	    {"SELECT cbo_intrinsic_volatile_count(v ORDER BY v DESC),"
	     "cbo_intrinsic_volatile_count(v ORDER BY v DESC) FROM intrinsic_volatile_inputs",
	     2, 2, 3, false, false},
	    {"SELECT cbo_intrinsic_volatile_count(v),cbo_intrinsic_volatile_count(v) "
	     "FROM intrinsic_volatile_inputs WHERE false",
	     2, 2, 0, false, false},
	    {"SELECT cbo_intrinsic_volatile_count(v) FILTER(WHERE false),"
	     "cbo_intrinsic_volatile_count(v) FILTER(WHERE false) FROM intrinsic_volatile_inputs",
	     2, 2, 0, false, false},
	    {"SELECT intrinsic_volatile_macro(v) a,a FROM intrinsic_volatile_inputs", 1, 2, 3, true, false},
	    {"SELECT intrinsic_volatile_macro(v),intrinsic_volatile_macro(v) FROM intrinsic_volatile_inputs", 2, 2, 3,
	     false, false},
	    {"SELECT intrinsic_volatile_macro(v)+intrinsic_volatile_macro(v) a,a FROM intrinsic_volatile_inputs", 2, 2, 6,
	     true, true},
	    {"WITH q AS (SELECT cbo_intrinsic_volatile_count(v) a FROM intrinsic_volatile_inputs) SELECT a,a FROM q", 1, 2,
	     3, true, false},
	    {"SELECT cbo_intrinsic_volatile_count(v) a,a FROM intrinsic_volatile_inputs "
	     "QUALIFY row_number() OVER ()=1 AND a>0",
	     1, 2, 3, true, false}};
	auto profile_index = GENERATE(range(idx_t(0), idx_t(14)));
	auto cbo = GENERATE(false, true);
	auto &profile = profiles[profile_index];
	INFO(profile.sql);
	INFO(cbo);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query(cbo ? "SET debug_enable_cbo=true" : "SET debug_enable_cbo=false"));
	auto info = RegisterIntrinsicVolatileAggregate(con);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE intrinsic_volatile_inputs(v BIGINT); "
	                          "INSERT INTO intrinsic_volatile_inputs VALUES (1),(2),(2),(NULL); "
	                          "CREATE MACRO intrinsic_volatile_macro(x) AS cbo_intrinsic_volatile_count(x)"));
	if (cbo) {
		con.BeginTransaction();
		Parser parser(*con.context);
		parser.ParseQuery(profile.sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		planner.plan->ResolveOperatorTypes();
		REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *planner.plan));
		REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
		con.Rollback();
	}
	auto prepared = con.Prepare(profile.sql);
	REQUIRE_FALSE(prepared->HasError());
	REQUIRE(info->finalizations.load() == 0);
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto before = info->finalizations.load();
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->RowCount() == 1);
		REQUIRE(result->ColumnCount() == profile.columns);
		REQUIRE(info->finalizations.load() == before + NumericCast<int64_t>(profile.finalizations));
		int64_t first = 0;
		for (idx_t col = 0; col < profile.columns; col++) {
			REQUIRE(result->GetTypes()[col] == LogicalType::BIGINT);
			auto value = result->Collection().GetValue(col, 0).GetValue<int64_t>();
			REQUIRE(value % 1000 == profile.payload);
			if (profile.sum) {
				REQUIRE(value == 1000 * (2 * before + 3) + profile.payload);
			} else {
				REQUIRE(value / 1000 > before);
				REQUIRE(value / 1000 <= info->finalizations.load());
			}
			if (!col) {
				first = value;
			} else if (profile.shared) {
				REQUIRE(value == first);
			} else {
				REQUIRE(value != first);
			}
		}
	}
}

TEST_CASE("CBO intrinsic volatile aggregates retain both actual states in every fixed physical root",
          "[cbo][cbo_native_rules][cbo_a58_intrinsic_volatile_fixed]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true"));
	auto info = RegisterIntrinsicVolatileAggregate(con);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE intrinsic_volatile_inputs(v BIGINT); "
	                          "INSERT INTO intrinsic_volatile_inputs VALUES (1),(2),(2),(NULL)"));
	con.BeginTransaction();
	auto input = CommonAggregateInput(con, "SELECT v,cbo_intrinsic_volatile_count(v),cbo_intrinsic_volatile_count(v) "
	                                       "FROM intrinsic_volatile_inputs GROUP BY v");
	REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *input.plan));
	REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *input.plan));
	REQUIRE(CommonAggregateCalls(*input.plan, "cbo_intrinsic_volatile_count") == 2);
	auto check_rows = [](const vector<vector<Value>> &rows, int64_t before) {
		REQUIRE(rows.size() == 3);
		vector<bool> groups(3, false);
		vector<bool> occurrences(6, false);
		for (auto &row : rows) {
			REQUIRE(row.size() == 3);
			for (auto &value : row) {
				REQUIRE(value.type() == LogicalType::BIGINT);
			}
			auto group = row[0].IsNull() ? 0 : row[0].GetValue<int64_t>();
			REQUIRE(group >= 0);
			REQUIRE(group <= 2);
			REQUIRE_FALSE(groups[NumericCast<idx_t>(group)]);
			groups[NumericCast<idx_t>(group)] = true;
			for (idx_t col = 1; col < 3; col++) {
				auto value = row[col].GetValue<int64_t>();
				REQUIRE(value % 1000 == group);
				auto ordinal = value / 1000 - before;
				REQUIRE(ordinal >= 1);
				REQUIRE(ordinal <= 6);
				REQUIRE_FALSE(occurrences[NumericCast<idx_t>(ordinal - 1)]);
				occurrences[NumericCast<idx_t>(ordinal - 1)] = true;
			}
		}
	};
	auto control = input.plan->Copy(*con.context);
	CommonAggregateOptimizer common;
	common.VisitOperator(*control);
	control->ResolveOperatorTypes();
	REQUIRE(CommonAggregateCalls(*control, "cbo_intrinsic_volatile_count") == 2);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto positive = con.Query(make_uniq<LogicalPlanStatement>(std::move(control)));
	REQUIRE_NO_FAIL(*positive);
	vector<vector<Value>> positive_rows;
	for (idx_t row = 0; row < positive->RowCount(); row++) {
		positive_rows.push_back({positive->Collection().GetValue(0, row), positive->Collection().GetValue(1, row),
		                         positive->Collection().GetValue(2, row)});
	}
	check_rows(positive_rows, 0);
	REQUIRE(info->finalizations.load() == 6);
	info->finalizations.store(0);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=true"));
	Optimizer optimizer(*input.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input.plan));
	NativeRuleRegistry registry;
	RegisterAggregateOutputContextRules(registry);
	SearchBudget budget(*con.context, 1000000);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider, false);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto selected = engine.Optimize(root, required);
	REQUIRE(selected.outcome == SearchOutcome::COMPLETED);
	REQUIRE(selected.best);
	REQUIRE(info->finalizations.load() == 0);
	idx_t roots = 0;
	for (auto &cost : engine.GetOptimizationContext(selected.best->context).cost_contexts) {
		if (!cost->IsExecutable()) {
			continue;
		}
		roots++;
		REQUIRE(cost->statistics);
		REQUIRE(cost->baseline_statistics);
		REQUIRE(std::isfinite(cost->cost.total));
		REQUIRE(selected.best->cost.total <= cost->cost.total);
		auto fixed = NativePlanSelection::ExtractPhysicalTree(memo, root, *cost, provider, budget, *input.binder);
		REQUIRE(CommonAggregateCalls(*fixed, "cbo_intrinsic_volatile_count") == 2);
		PreparedStatementData data(StatementType::SELECT_STATEMENT);
		data.types = fixed->output_types;
		data.physical_plan = SealAndTranslate(*con.context, std::move(fixed));
		idx_t states = 0;
		vector<const_reference<PhysicalOperator>> pending {data.physical_plan->Root()};
		while (!pending.empty()) {
			auto &node = pending.back().get();
			pending.pop_back();
			optional_ptr<const vector<unique_ptr<Expression>>> aggregates;
			if (node.type == PhysicalOperatorType::HASH_GROUP_BY) {
				aggregates = node.Cast<PhysicalHashAggregate>().grouped_aggregate_data.aggregates;
			} else if (node.type == PhysicalOperatorType::PERFECT_HASH_GROUP_BY) {
				aggregates = node.Cast<PhysicalPerfectHashAggregate>().aggregates;
			}
			if (aggregates) {
				for (auto &expr : *aggregates) {
					REQUIRE(expr->Cast<BoundAggregateExpression>().Function().GetStability() ==
					        FunctionStability::VOLATILE);
					states++;
				}
			}
			for (auto child : node.GetChildren()) {
				pending.push_back(child);
			}
		}
		REQUIRE(states == 2);
		AggregateCandidateCollector collector(data);
		AggregateCandidateExecutor executor(*con.context);
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			auto before = info->finalizations.load();
			executor.Initialize(collector);
			auto start = std::chrono::steady_clock::now();
			for (;;) {
				auto state = executor.ExecuteTask();
				if (IsTerminal(state)) {
					REQUIRE(state == QueryResultState::FINISHED);
					break;
				}
				REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
				if (state == QueryResultState::BLOCKED || state == QueryResultState::NO_TASKS_AVAILABLE) {
					executor.WaitForTask();
				}
			}
			executor.CancelTasks();
			check_rows(collector.sink_state->Cast<AggregateCandidateRows>().rows, before);
			REQUIRE(info->finalizations.load() == before + 6);
			executor.Reset();
		}
	}
	REQUIRE(roots > 0);
	con.Rollback();
}

TEST_CASE("CBO volatile aggregate identities preserve consistent aggregate reuse",
          "[cbo][cbo_native_rules][cbo_a58_intrinsic_volatile_consistent]") {
	auto cbo = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query(cbo ? "SET debug_enable_cbo=true" : "SET debug_enable_cbo=false"));
	auto info = RegisterIntrinsicVolatileAggregate(con);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE intrinsic_volatile_inputs(v BIGINT); "
	                          "INSERT INTO intrinsic_volatile_inputs VALUES (1),(2),(2),(NULL)"));
	const string sql = "SELECT cbo_intrinsic_volatile_count(v),count(v),count(v),cbo_intrinsic_volatile_count(v) "
	                   "FROM intrinsic_volatile_inputs";
	con.BeginTransaction();
	auto input = CommonAggregateInput(con, sql);
	REQUIRE(CommonAggregateCalls(*input.plan, "count") == 1);
	REQUIRE(CommonAggregateCalls(*input.plan, "cbo_intrinsic_volatile_count") == 2);
	REQUIRE(info->finalizations.load() == 0);
	con.Rollback();
	auto result = con.Query(sql);
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->RowCount() == 1);
	REQUIRE(result->ColumnCount() == 4);
	REQUIRE(result->Collection().GetValue(1, 0) == Value::BIGINT(3));
	REQUIRE(result->Collection().GetValue(2, 0) == Value::BIGINT(3));
	REQUIRE(result->Collection().GetValue(0, 0) != result->Collection().GetValue(3, 0));
	REQUIRE(info->finalizations.load() == 2);
}

TEST_CASE("CBO table-in-out functions optimize their actual input and replay one fixed native graph",
          "[cbo][cbo_native_rules][cbo_a58_table_in_out]") {
	auto limit = GENERATE(idx_t(0), idx_t(300000));
	INFO(limit);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	const string sql = "SELECT range FROM range((SELECT 3::BIGINT))";
	auto native = con.Query(sql);
	CheckCommonAggregateRows(*native, {{Value::BIGINT(0)}, {Value::BIGINT(1)}, {Value::BIGINT(2)}});
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	idx_t in_out = 0;
	vector<const_reference<LogicalOperator>> pending {*planner.plan};
	while (!pending.empty()) {
		auto &node = pending.back().get();
		pending.pop_back();
		if (node.type == LogicalOperatorType::LOGICAL_GET && !node.children.empty()) {
			auto &get = node.Cast<LogicalGet>();
			REQUIRE(get.children.size() == 1);
			REQUIRE(get.function.in_out_function);
			REQUIRE_FALSE(get.input_table_types.empty());
			in_out++;
		}
		for (auto &child : node.children) {
			pending.push_back(*child);
		}
	}
	REQUIRE(in_out == 1);
	REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *planner.plan));
	REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
	CostBasedOptimizerOptions options;
	options.optional_work_limit = limit;
	CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
	PreparedStatementData data(StatementType::SELECT_STATEMENT);
	data.types = planner.plan->types;
	data.physical_plan = optimizer.Optimize(std::move(planner.plan));
	REQUIRE(optimizer.GetInfo().had_incumbent);
	REQUIRE(optimizer.GetInfo().physical_built);
	idx_t physical_in_out = 0;
	vector<const_reference<PhysicalOperator>> physical {data.physical_plan->Root()};
	while (!physical.empty()) {
		auto &node = physical.back().get();
		physical.pop_back();
		physical_in_out += node.type == PhysicalOperatorType::INOUT_FUNCTION;
		for (auto child : node.GetChildren()) {
			physical.push_back(child);
		}
	}
	REQUIRE(physical_in_out == 1);
	AggregateCandidateCollector collector(data);
	AggregateCandidateExecutor executor(*con.context);
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		executor.Initialize(collector);
		auto start = std::chrono::steady_clock::now();
		for (;;) {
			auto state = executor.ExecuteTask();
			if (IsTerminal(state)) {
				REQUIRE(state == QueryResultState::FINISHED);
				break;
			}
			REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
			if (state == QueryResultState::BLOCKED || state == QueryResultState::NO_TASKS_AVAILABLE) {
				executor.WaitForTask();
			}
		}
		executor.CancelTasks();
		const auto &rows = collector.sink_state->Cast<AggregateCandidateRows>().rows;
		REQUIRE(rows.size() == 3);
		vector<bool> seen(3, false);
		for (auto &row : rows) {
			REQUIRE(row.size() == 1);
			REQUIRE(row[0].type() == LogicalType::BIGINT);
			auto value = row[0].GetValue<int64_t>();
			REQUIRE(value >= 0);
			REQUIRE(value < 3);
			REQUIRE_FALSE(seen[NumericCast<idx_t>(value)]);
			seen[NumericCast<idx_t>(value)] = true;
		}
		executor.Reset();
	}
	con.Rollback();
}

TEST_CASE("CBO table-in-out functions retain native TABLE casts ordinality nulls and finalize behavior",
          "[cbo][cbo_native_rules][cbo_a58_table_in_out_layouts]") {
	const vector<string> queries {
	    "SELECT count(*) AS n FROM unnest([1, 2, 2, NULL]) AS t(x) WHERE x IS NOT NULL",
	    "SELECT * FROM unnest(['a',NULL,'ß']::VARCHAR[3]) WITH ORDINALITY",
	    "SELECT * FROM unnest([]::INTEGER[])",
	    "SELECT * FROM unnest(NULL::INTEGER[])",
	    "SELECT * FROM unnest(range(2051)) WITH ORDINALITY",
	    "SELECT * FROM unnest((SELECT xs FROM in_out_inputs WHERE i=1))",
	    "SELECT * FROM range((SELECT 3::INTEGER))",
	    "SELECT * FROM generate_series((SELECT 3::BIGINT))",
	    "SELECT * FROM range((SELECT 1),(SELECT 5),(SELECT 2))",
	    "SELECT * FROM range((SELECT NULL::BIGINT))",
	    "SELECT * FROM range((SELECT 0::BIGINT))",
	    "SELECT * FROM range((SELECT 3::BIGINT)) WITH ORDINALITY",
	    "SELECT * FROM cbo_in_out_identity((SELECT i,s,xs FROM in_out_inputs))",
	    "SELECT * FROM cbo_in_out_identity((SELECT i,s,xs FROM in_out_inputs)) WITH ORDINALITY",
	    "SELECT * FROM cbo_in_out_count((SELECT i,s,xs FROM in_out_inputs))",
	    "SELECT * FROM cbo_in_out_count((SELECT i,s,xs FROM in_out_inputs WHERE false))",
	    "SELECT * FROM cbo_in_out_cast((SELECT i FROM in_out_inputs))",
	    "SELECT * FROM cbo_in_out_identity((SELECT range AS i FROM range(2051))) WITH ORDINALITY",
	    "SELECT * FROM cbo_in_out_count((SELECT range AS i FROM range(2051)))",
	    "SELECT * FROM range(TIMESTAMP '2020-01-01',TIMESTAMP '2020-01-04',INTERVAL '1 day')",
	    "SELECT * FROM generate_series(TIMESTAMP '2020-01-01',TIMESTAMP '2020-01-04',INTERVAL '1 day')",
	    "SELECT * FROM range((SELECT TIMESTAMP '2020-01-01'),(SELECT TIMESTAMP '2020-01-04'),(SELECT INTERVAL '1 "
	    "day'))",
	    "SELECT * FROM generate_series((SELECT TIMESTAMP '2020-01-01'),(SELECT TIMESTAMP '2020-01-04'),(SELECT "
	    "INTERVAL '1 day'))"};
	const vector<string> correlated {
	    "SELECT b.id, r.x, r.ord FROM (VALUES (1,6,1,2),(2,6,1,2),(3,1,5,-2),(4,NULL,1,2),(5,0,0,1)) "
	    "b(id,hi,lo,step_by) LEFT JOIN LATERAL range(b.lo,b.hi,b.step_by) WITH ORDINALITY r(x,ord) ON true",
	    "SELECT b.id, r.x, r.ord FROM (VALUES (1,6,1,2),(2,6,1,2),(3,1,5,-2),(4,NULL,1,2),(5,0,0,1)) "
	    "b(id,hi,lo,step_by), LATERAL generate_series(b.lo,b.hi,b.step_by) WITH ORDINALITY r(x,ord)"};
	const auto count = queries.size() + correlated.size();
	auto profile = GENERATE_COPY(range(idx_t(0), count));
	auto quota = GENERATE(idx_t(0), idx_t(300000));
	const bool lateral = profile >= queries.size();
	const auto &sql = lateral ? correlated[profile - queries.size()] : queries[profile];
	INFO(sql);
	INFO(quota);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	CBOTestTableInOut::Register(con);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE in_out_inputs(i INTEGER,s VARCHAR,xs INTEGER[]); "
	                          "INSERT INTO in_out_inputs VALUES (1,'a',[1,2]),(2,NULL,[]),(NULL,'z',[NULL])"));
	auto native = con.Query(sql);
	REQUIRE_NO_FAIL(*native);
	vector<vector<Value>> expected;
	for (idx_t row = 0; row < native->RowCount(); row++) {
		vector<Value> tuple;
		for (idx_t col = 0; col < native->ColumnCount(); col++) {
			tuple.push_back(native->Collection().GetValue(col, row));
		}
		expected.push_back(std::move(tuple));
	}
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	idx_t projected_inputs = 0;
	string admission_details = planner.plan->ToString();
	vector<reference<LogicalOperator>> admission_nodes {*planner.plan};
	while (!admission_nodes.empty()) {
		auto &node = admission_nodes.back().get();
		admission_nodes.pop_back();
		admission_details += "\n" + node.GetName();
		if (node.type == LogicalOperatorType::LOGICAL_GET) {
			auto &get = node.Cast<LogicalGet>();
			projected_inputs += get.projected_input.size();
			admission_details += StringUtil::Format(" copy=%d inputs=%llu child_types=%llu",
			                                        get.function.supports_bind_data_copy, get.input_table_types.size(),
			                                        get.children.empty() ? 0 : get.children[0]->types.size());
		}
		try {
			NativeOperatorSnapshot::ValidateSupportedOperator(node);
		} catch (const std::exception &error) {
			admission_details += " " + ErrorData(error).RawMessage();
		}
		for (auto &child : node.children) {
			admission_nodes.push_back(*child);
		}
	}
	INFO(admission_details);
	REQUIRE(projected_inputs == (lateral ? 3 : 0));
	REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *planner.plan));
	REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
	CostBasedOptimizerOptions options;
	options.optional_work_limit = quota;
	CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
	PreparedStatementData data(StatementType::SELECT_STATEMENT);
	data.types = planner.plan->types;
	REQUIRE(data.types == native->GetTypes());
	data.physical_plan = optimizer.Optimize(std::move(planner.plan));
	REQUIRE(optimizer.GetInfo().had_incumbent);
	REQUIRE(optimizer.GetInfo().physical_built);
	AggregateCandidateCollector collector(data);
	AggregateCandidateExecutor executor(*con.context);
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		executor.Initialize(collector);
		auto start = std::chrono::steady_clock::now();
		for (;;) {
			auto state = executor.ExecuteTask();
			if (IsTerminal(state)) {
				REQUIRE(state == QueryResultState::FINISHED);
				break;
			}
			REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
			if (state == QueryResultState::BLOCKED || state == QueryResultState::NO_TASKS_AVAILABLE) {
				executor.WaitForTask();
			}
		}
		executor.CancelTasks();
		const auto &rows = collector.sink_state->Cast<AggregateCandidateRows>().rows;
		REQUIRE(rows.size() == expected.size());
		vector<bool> seen(expected.size(), false);
		for (auto &row : rows) {
			REQUIRE(row.size() == data.types.size());
			bool found = false;
			for (idx_t target = 0; target < expected.size(); target++) {
				if (seen[target]) {
					continue;
				}
				bool same = true;
				for (idx_t col = 0; col < row.size(); col++) {
					REQUIRE(row[col].type() == data.types[col]);
					same &= Value::NotDistinctFrom(row[col], expected[target][col]);
				}
				if (same) {
					seen[target] = true;
					found = true;
					break;
				}
			}
			REQUIRE(found);
		}
		executor.Reset();
	}
	con.Rollback();
	auto actual = con.Query(sql);
	CheckCommonAggregateRows(*actual, expected);
	REQUIRE(actual->GetTypes() == native->GetTypes());
}

TEST_CASE("CBO table input resumes across every cast and expression checkpoint",
          "[cbo][cbo_a58_table_in_out_cast_cost]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	vector<LogicalType> input(16, LogicalType::INTEGER);
	auto target = input;
	target[3] = LogicalType::BIGINT;
	idx_t steps = 0;
	auto reference_plan = NativeTableInOutInputPlan::Prepare(*con.context, input, target, [&]() { ++steps; });
	NativeTableInputBuilder builder(input, target);
	struct Suspend {};
	shared_ptr<const NativeTableInOutInputPlan> plan;
	idx_t stops = 0;
	while (!plan) {
		bool paid = false;
		try {
			plan = builder.Resume(*con.context, [&]() {
				if (paid) {
					throw Suspend {};
				}
				paid = true;
			});
		} catch (const Suspend &) {
			REQUIRE(++stops < steps);
		}
	}
	CHECK(stops + 1 == steps);
	CHECK(plan->types == target);
	CHECK(plan->expression_work == reference_plan->expression_work);
	CHECK(Expression::ListEquals(plan->expressions, reference_plan->expressions));
	REQUIRE_THROWS(builder.Resume(*con.context, {}));
	con.Rollback();
}

TEST_CASE("CBO table-in-out cost includes the native implicit input cast projection",
          "[cbo][cbo_native_rules][cbo_a58_table_in_out_cast_cost]") {
	DuckDB db(nullptr);
	Connection con(db);
	CBOTestTableInOut::Register(con);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE in_out_cast_input(i INTEGER); INSERT INTO in_out_cast_input VALUES(1),(2)"));
	const string sql = "SELECT * FROM cbo_in_out_cast((SELECT i FROM in_out_cast_input))";
	auto native = con.Query(sql);
	CheckCommonAggregateRows(*native, {{Value::BIGINT(1)}, {Value::BIGINT(2)}});
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	while (planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION) {
		auto child = std::move(planner.plan->children[0]);
		planner.plan = std::move(child);
	}
	planner.plan->ResolveOperatorTypes();
	auto &get = planner.plan->Cast<LogicalGet>();
	REQUIRE(get.input_table_types == vector<LogicalType> {LogicalType::BIGINT});
	REQUIRE(get.children[0]->types == vector<LogicalType> {LogicalType::INTEGER});
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider, false);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto selected = engine.Optimize(root, required);
	REQUIRE(selected.outcome == SearchOutcome::COMPLETED);
	REQUIRE(selected.best);
	idx_t roots = 0;
	for (auto &cost : engine.GetOptimizationContext(selected.best->context).cost_contexts) {
		if (!cost->IsExecutable()) {
			continue;
		}
		roots++;
		REQUIRE(cost->input.operation == CostOperation::TABLE_IN_OUT);
		REQUIRE(cost->children.size() == 1);
		// One cast and its reference, plus the native projection operator.
		CHECK(cost->input.extra_cpu_work == 3 * cost->input.inputs[0].local_rows);
	}
	REQUIRE(roots > 0);
	con.Rollback();
}

TEST_CASE("Native empty-result pullup preserves table-in-out finalize output without input",
          "[cbo][cbo_native_rules][cbo_a58_table_in_out_empty_finalize]") {
	DuckDB db(nullptr);
	Connection con(db);
	CBOTestTableInOut::Register(con);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE in_out_empty_input(i INTEGER); INSERT INTO in_out_empty_input VALUES(1)"));
	const string sql = "SELECT * FROM cbo_in_out_count((SELECT i FROM in_out_empty_input WHERE false))";
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto unoptimized = con.Query(sql);
	CheckCommonAggregateRows(*unoptimized, {{Value::BIGINT(0)}});
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=true"));
	auto optimized = con.Query(sql);
	CheckCommonAggregateRows(*optimized, {{Value::BIGINT(0)}});
}

TEST_CASE("CBO table-in-out snapshots reject invalid input layouts and unsafe copies",
          "[cbo][cbo_native_rules][cbo_a58_table_in_out_guards]") {
	DuckDB db(nullptr);
	Connection con(db);
	CBOTestTableInOut::Register(con);
	con.BeginTransaction();
	auto make_get = [&]() {
		Parser parser(*con.context);
		parser.ParseQuery("SELECT * FROM cbo_in_out_cast((SELECT 1::INTEGER AS i))");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		while (planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION) {
			auto child = std::move(planner.plan->children[0]);
			planner.plan = std::move(child);
		}
		planner.plan->ResolveOperatorTypes();
		return std::move(planner.plan);
	};
	for (idx_t shape = 0; shape < 5; shape++) {
		INFO(shape);
		auto logical = make_get();
		auto &get = logical->Cast<LogicalGet>();
		switch (shape) {
		case 0:
			get.children.clear();
			break;
		case 1:
			get.input_table_types.push_back(LogicalType::VARCHAR);
			break;
		case 2:
			get.projected_input.push_back(get.children[0]->types.size());
			break;
		case 3:
			get.projected_input.push_back(0);
			get.function.in_out_function_final = CBOTestTableInOut::FinalizeCount;
			break;
		case 4:
			get.function.supports_bind_data_copy = false;
			break;
		}
		REQUIRE_FALSE(CostBasedOptimizer::CanOptimize(*con.context, get));
	}
	auto logical = make_get();
	auto &get = logical->Cast<LogicalGet>();
	auto types = get.types;
	auto bindings = get.GetColumnBindings();
	auto child_types = get.children[0]->types;
	auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(logical));
	REQUIRE(captured.snapshot->GetChildOutputTypes()[0] == child_types);
	auto copy = captured.snapshot->CopyOperatorWithoutChildren();
	copy->children = std::move(captured.children);
	copy->ResolveOperatorTypes();
	REQUIRE(copy->types == types);
	REQUIRE(copy->GetColumnBindings() == bindings);
	REQUIRE(copy->Cast<LogicalGet>().input_table_types == vector<LogicalType> {LogicalType::BIGINT});
	REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *copy));
	con.Rollback();
}

TEST_CASE("CBO frozen table-in-out input casts reject a changed selected schema",
          "[cbo][cbo_native_rules][cbo_a58_table_in_out_frozen]") {
	DuckDB db(nullptr);
	Connection con(db);
	CBOTestTableInOut::Register(con);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT * FROM cbo_in_out_cast((SELECT 1::INTEGER AS i))");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	while (planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION) {
		auto child = std::move(planner.plan->children[0]);
		planner.plan = std::move(child);
	}
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto selected = engine.Optimize(root, required);
	REQUIRE(selected.best);
	auto artifact =
	    NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider, budget, *planner.binder);
	NativeBinding(*artifact).local_operator->Cast<LogicalGet>().input_table_types[0] = LogicalType::VARCHAR;
	REQUIRE_THROWS_MATCHES(
	    SealAndTranslate(*con.context, std::move(artifact)), std::exception,
	    ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("Stale native table-in-out input projection")));
	con.Rollback();
}

TEST_CASE("CBO table-in-out input casts defer runtime errors and recover after execution failure",
          "[cbo][cbo_native_rules][cbo_a58_table_in_out_cast_recovery]") {
	DuckDB db(nullptr);
	Connection con(db);
	CBOTestTableInOut::Register(con);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE in_out_bad_cast(s VARCHAR); INSERT INTO in_out_bad_cast VALUES('bad')"));
	const string sql = "SELECT * FROM cbo_in_out_cast((SELECT s FROM in_out_bad_cast))";
	auto native = con.Query(sql);
	REQUIRE(native->HasError());
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *planner.plan));
	REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
	con.Rollback();
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	for (idx_t attempt = 0; attempt < 2; attempt++) {
		auto bad = prepared->Execute();
		REQUIRE(bad->HasError());
	}
	REQUIRE_NO_FAIL(con.Query("UPDATE in_out_bad_cast SET s='42'"));
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto recovered = prepared->Execute();
		CheckCommonAggregateRows(*recovered, {{Value::BIGINT(42)}});
	}
}

TEST_CASE("CBO limited distinct owns fixed early-stop aggregation and preserves full-input alternatives",
          "[cbo][cbo_native_rules][cbo_a58_limited_distinct]") {
	const vector<string> queries {
	    "SELECT count(*),count(DISTINCT v),bool_and(v>=0 AND v<100) FROM "
	    "(SELECT DISTINCT i%100 v FROM range(1000000) t(i) LIMIT 10)",
	    "SELECT count(*),count(DISTINCT v),bool_and(v>=0 AND v<100) FROM "
	    "(SELECT i%100 v FROM range(1000000) t(i) GROUP BY 1 LIMIT 10)",
	    "SELECT count(*),count(DISTINCT v),bool_and(v>=0 AND v<100) FROM "
	    "(SELECT DISTINCT i%100 v FROM range(1000000) t(i) LIMIT 5 OFFSET 3)",
	    "SELECT count(*),count(DISTINCT v),bool_and(v>=0 AND v<8) FROM "
	    "(SELECT i%8 v FROM range(1000000) t(i) GROUP BY 1 LIMIT 100)",
	    "SELECT count(*),count(DISTINCT v),bool_and(n=10000) FROM "
	    "(SELECT i%100 v,count(*) n FROM range(1000000) t(i) GROUP BY 1 LIMIT 10)",
	    "SELECT count(*),count(DISTINCT v),bool_and(v>=0 AND v<10) FROM "
	    "(SELECT DISTINCT i%100 v FROM range(1000000) t(i) ORDER BY v LIMIT 10)",
	    "SELECT count(*),count(DISTINCT v),bool_and(length(v)>40) FROM "
	    "(SELECT DISTINCT repeat('x',40)||CAST(i%100 AS VARCHAR) v FROM range(1000000) t(i) LIMIT 10)",
	    "SELECT count(*),count(DISTINCT v),bool_and(v.k IS NULL OR (v.k>=0 AND v.k<100)) FROM "
	    "(SELECT DISTINCT struct_pack(k:=CASE WHEN i%100=0 THEN NULL ELSE i%100 END) v "
	    "FROM range(1000000) t(i) LIMIT 10)",
	    "SELECT count(*),count(DISTINCT v),bool_and(len(v)=2) FROM "
	    "(SELECT DISTINCT [i%100,NULL] v FROM range(1000000) t(i) LIMIT 10)"};
	auto profile = GENERATE(range(idx_t(0), idx_t(9)));
	auto quota = GENERATE(idx_t(0), idx_t(300000));
	auto threads = GENERATE(idx_t(1), idx_t(2));
	INFO(queries[profile]);
	INFO(quota);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=" + to_string(threads)));
	const int64_t count = profile == 2 ? 5 : profile == 3 ? 8 : 10;
	const vector<vector<Value>> expected {{Value::BIGINT(count), Value::BIGINT(count), Value::BOOLEAN(true)}};
	auto native = con.Query(queries[profile]);
	CheckCommonAggregateRows(*native, expected);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(queries[profile]);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *planner.plan));
	REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
	CostBasedOptimizerOptions options;
	options.optional_work_limit = quota;
	CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
	PreparedStatementData data(StatementType::SELECT_STATEMENT);
	data.types = planner.plan->types;
	data.physical_plan = optimizer.Optimize(std::move(planner.plan));
	REQUIRE(optimizer.GetInfo().had_incumbent);
	REQUIRE(optimizer.GetInfo().physical_built);
	idx_t limited = 0;
	idx_t perfect = 0;
	idx_t perfect_below_limit = 0;
	idx_t cte_scans = 0;
	vector<const_reference<PhysicalOperator>> pending {data.physical_plan->Root()};
	while (!pending.empty()) {
		auto &node = pending.back().get();
		pending.pop_back();
		limited += node.type == PhysicalOperatorType::LIMITED_DISTINCT;
		perfect += node.type == PhysicalOperatorType::PERFECT_HASH_GROUP_BY;
		cte_scans += node.type == PhysicalOperatorType::CTE_SCAN;
		for (auto &child : node.GetChildren()) {
			if (node.type == PhysicalOperatorType::LIMIT || node.type == PhysicalOperatorType::STREAMING_LIMIT) {
				perfect_below_limit += child.get().type == PhysicalOperatorType::PERFECT_HASH_GROUP_BY;
			}
			pending.push_back(child);
		}
	}
	CHECK(limited == ((profile < 3 || profile >= 6) ? 1 : 0));
	if (profile == 3) {
		// The shared plan also deduplicates the COUNT(DISTINCT) input above the limit.
		CHECK(perfect_below_limit == 1);
		CHECK(cte_scans == (quota ? 2 : 0));
		CHECK(perfect == (quota ? 2 : 1));
	}
	AggregateCandidateCollector collector(data);
	AggregateCandidateExecutor executor(*con.context);
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		executor.Initialize(collector);
		auto start = std::chrono::steady_clock::now();
		for (;;) {
			auto state = executor.ExecuteTask();
			if (IsTerminal(state)) {
				REQUIRE(state == QueryResultState::FINISHED);
				break;
			}
			REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(20));
			if (state == QueryResultState::BLOCKED || state == QueryResultState::NO_TASKS_AVAILABLE) {
				executor.WaitForTask();
			}
		}
		executor.CancelTasks();
		const auto &rows = collector.sink_state->Cast<AggregateCandidateRows>().rows;
		REQUIRE(rows.size() == 1);
		REQUIRE(rows[0].size() == 3);
		for (idx_t col = 0; col < 3; col++) {
			REQUIRE(rows[0][col].type() == expected[0][col].type());
			CHECK(Value::NotDistinctFrom(rows[0][col], expected[0][col]));
		}
		executor.Reset();
	}
	con.Rollback();
	auto actual = con.Query(queries[profile]);
	CheckCommonAggregateRows(*actual, expected);
}

TEST_CASE("CBO projection statistics retain native scalar bounds without source range metadata",
          "[cbo][cbo_native_rules][cbo_a58_limited_distinct_projection]") {
	const vector<string> expressions {"i%8", "CAST(i%8 AS SMALLINT)", "(i%8)+1"};
	auto profile = GENERATE(range(idx_t(0), idx_t(3)));
	DuckDB db(nullptr);
	Connection con(db);
	const string sql = "SELECT " + expressions[profile] + " v FROM range(100) t(i)";
	auto native = con.Query("SELECT min(v)::BIGINT,max(v)::BIGINT FROM (" + sql + ")");
	CheckCommonAggregateRows(*native, {{Value::BIGINT(profile == 2 ? 1 : 0), Value::BIGINT(profile == 2 ? 8 : 7)}});
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	auto view = statistics.GetGroupStatistics(root);
	REQUIRE(view.columns.size() == 1);
	REQUIRE(view.columns[0].statistics);
	CHECK(NumericStats::HasMinMax(*view.columns[0].statistics));
	CHECK(NumericStats::Min(*view.columns[0].statistics).DefaultCastAs(LogicalType::BIGINT) ==
	      Value::BIGINT(profile == 2 ? -6 : -7));
	CHECK(NumericStats::Max(*view.columns[0].statistics).DefaultCastAs(LogicalType::BIGINT) ==
	      Value::BIGINT(profile == 2 ? 8 : 7));
	con.Rollback();
}

TEST_CASE("CBO distinct filter and shared-input rewrites have priced fixed native alternatives",
          "[cbo][cbo_native_rules][cbo_a58_distinct_cost]") {
	auto profile = GENERATE(idx_t(0), idx_t(1));
	auto full_rules = GENERATE(false, true);
	auto threads = GENERATE(idx_t(1), idx_t(2));
	double reference_cost = 0;
	for (auto pruning : {false, true}) {
		DuckDB db(nullptr);
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("SET threads=" + to_string(threads) +
		                          "; CREATE TABLE distinct_filter_cost AS "
		                          "SELECT i x,i%10=0 keep FROM range(20) t(i); "
		                          "CREATE TABLE distinct_fanout_cost AS "
		                          "SELECT CASE WHEN i%5=0 THEN NULL ELSE i%7 END x,i%11 y FROM range(100) t(i)"));
		const string sql = profile ? "SELECT count(DISTINCT x),count(DISTINCT y) FROM distinct_fanout_cost"
		                           : "SELECT count(DISTINCT x) FILTER (WHERE keep) FROM distinct_filter_cost";
		const vector<vector<Value>> expected = profile ? vector<vector<Value>> {{Value::BIGINT(7), Value::BIGINT(11)}}
		                                               : vector<vector<Value>> {{Value::BIGINT(2)}};
		auto native = con.Query(sql);
		CheckCommonAggregateRows(*native, expected);
		con.BeginTransaction();
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		planner.plan->ResolveOperatorTypes();
		Optimizer optimizer(*planner.binder, *con.context);
		Parser product_parser(*con.context);
		product_parser.ParseQuery(sql);
		Planner product_planner(*con.context);
		product_planner.CreatePlan(std::move(product_parser.statements[0]));
		product_planner.plan->ResolveOperatorTypes();
		CostBasedOptimizerOptions product_options;
		product_options.enable_pruning = pruning;
		CostBasedOptimizer product(*product_planner.binder, *con.context, product_options);
		auto product_plan = product.OptimizeLogicalForInspection(std::move(product_planner.plan));
		REQUIRE(product.GetInfo().had_incumbent);
		REQUIRE(product.GetInfo().search_finished);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		NativeRuleRegistry registry;
		RegisterNativeAggregateRules(registry);
		if (full_rules) {
			RegisterNativeRowNumberRules(registry);
			RegisterNativeSetOperationRules(registry);
			RegisterNativeJoinRules(registry);
			RegisterNativeTopNRules(registry);
			RegisterNativeScanRules(registry);
			RegisterNativeFilterRules(registry);
			RegisterNativeCompressionRules(registry);
			RegisterNativePartitionedExecutionRules(registry);
		}

		SearchBudget budget(*con.context, 1000000);
		NativeRuleSearch rules(optimizer, memo, budget, registry);
		REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider, pruning);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		auto selected = engine.Optimize(root, required);
		REQUIRE(selected.best);
		if (!pruning) {
			reference_cost = selected.best->cost.total;
		} else {
			CHECK(selected.best->cost.total == Approx(reference_cost));
		}
		const auto report_path = FileSystem::GetEnvVariable("CBO_AGGREGATE_COST_AUDIT");
		std::ofstream report;
		if (!report_path.empty()) {
			report.open(report_path + ".distinct_" + to_string(profile) + "_" + to_string(full_rules) + "_" +
			            to_string(threads) + "_" + to_string(pruning) + ".json");
			REQUIRE(report.good());
			report << std::setprecision(17) << "{\"public_cost\":" << product.GetInfo().selected_cost
			       << ",\"public_work\":" << product.GetInfo().optional_work
			       << ",\"public_outcome\":" << static_cast<idx_t>(product.GetInfo().outcome) << ",\"candidates\":[";
		}
		bool first = true;
		bool original_costed = false;
		bool rewritten_costed = false;
		for (auto &cost : engine.GetOptimizationContext(selected.best->context).cost_contexts) {
			if (!cost->IsExecutable()) {
				continue;
			}
			auto fixed = NativePlanSelection::ExtractPhysicalTree(memo, root, *cost, provider, budget, *planner.binder);
			idx_t distinct = 0;
			idx_t filters = 0;
			idx_t ctes = 0;
			vector<const_reference<cbo::PhysicalExpression>> operators {*fixed};
			while (!operators.empty()) {
				const auto &physical = operators.back().get();
				operators.pop_back();
				const auto &node = *NativeBinding(physical).local_operator;
				filters += node.type == LogicalOperatorType::LOGICAL_FILTER;
				if (node.type == LogicalOperatorType::LOGICAL_GET) {
					filters += node.Cast<LogicalGet>().table_filters.HasFilters();
				}
				ctes += node.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE;
				if (node.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
					for (auto &expr : node.expressions) {
						distinct += expr->Cast<BoundAggregateExpression>().IsDistinct();
					}
				}
				for (auto &child : physical.children) {
					operators.push_back(*child);
				}
			}
			original_costed |= distinct > 0;
			rewritten_costed |= !distinct && (profile ? ctes > 0 : filters > 0);
			if (report.is_open()) {
				if (!first) {
					report << ",";
				}
				first = false;
				report << "{\"distinct\":" << distinct << ",\"filters\":" << filters << ",\"ctes\":" << ctes
				       << ",\"selected\":" << (cost->id == selected.best->id ? "true" : "false")
				       << ",\"total\":" << cost->cost.total << ",\"nodes\":[";
				bool first_node = true;
				vector<const_reference<CostContext>> pending {*cost};
				while (!pending.empty()) {
					auto &node = pending.back().get();
					pending.pop_back();
					if (!first_node) {
						report << ",";
					}
					first_node = false;
					report << "{\"operation\":" << static_cast<idx_t>(node.input.operation) << ",\"logical\":"
					       << static_cast<idx_t>(memo.GetOperatorSnapshot(node.expression).GetOperator().type)
					       << ",\"total\":" << node.cost.total << ",\"cpu_work\":" << node.cost.cpu_work
					       << ",\"extra_cpu\":" << node.input.extra_cpu_work
					       << ",\"rows\":" << node.input.output.local_rows
					       << ",\"memory\":" << node.cost.peak_memory_bytes << "}";
					for (auto &child : node.children) {
						pending.push_back(*child);
					}
				}
				report << "]}";
			}
			PreparedStatementData data(StatementType::SELECT_STATEMENT);
			data.types = fixed->output_types;
			data.physical_plan = SealAndTranslate(*con.context, std::move(fixed));
			AggregateCandidateCollector collector(data);
			AggregateCandidateExecutor executor(*con.context);
			for (idx_t repeat = 0; repeat < 2; repeat++) {
				executor.Initialize(collector);
				auto start = std::chrono::steady_clock::now();
				for (;;) {
					auto state = executor.ExecuteTask();
					if (IsTerminal(state)) {
						REQUIRE(state == QueryResultState::FINISHED);
						break;
					}
					REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
					if (state == QueryResultState::BLOCKED || state == QueryResultState::NO_TASKS_AVAILABLE) {
						executor.WaitForTask();
					}
				}
				executor.CancelTasks();
				const auto &rows = collector.sink_state->Cast<AggregateCandidateRows>().rows;
				REQUIRE(rows.size() == 1);
				REQUIRE(rows[0].size() == expected[0].size());
				for (idx_t col = 0; col < rows[0].size(); col++) {
					REQUIRE(rows[0][col].type() == expected[0][col].type());
					CHECK(Value::NotDistinctFrom(rows[0][col], expected[0][col]));
				}
				executor.Reset();
			}
		}
		if (report.is_open()) {
			report << "],\"rewritten_costed\":" << (rewritten_costed ? "true" : "false") << "}\n";
			report.close();
		}
		if (!pruning) {
			REQUIRE(original_costed);
			REQUIRE(rewritten_costed);
		}
		con.Rollback();
	}
}

TEST_CASE("CBO grouped output retains native ranges and grouping-set nullability",
          "[cbo][cbo_native_rules][cbo_a58_group_metadata]") {
	auto profile = GENERATE(idx_t(0), idx_t(1), idx_t(2), idx_t(3), idx_t(4));
	INFO(profile);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE group_metadata(x INTEGER NOT NULL,y INTEGER); "
	                          "INSERT INTO group_metadata SELECT (i%10)::INTEGER,"
	                          "CASE WHEN i%10=0 THEN NULL ELSE (i%10)::INTEGER END FROM range(20) t(i)"));
	const vector<string> queries {
	    "SELECT x v FROM group_metadata GROUP BY x", "SELECT i%8 v FROM range(100) t(i) GROUP BY 1",
	    "SELECT x v FROM group_metadata GROUP BY ROLLUP(x)", "SELECT y v FROM group_metadata GROUP BY y",
	    "SELECT x v FROM group_metadata GROUP BY GROUPING SETS ((x),(x))"};
	const int64_t rows = profile == 1 ? 8 : profile == 2 ? 11 : profile == 4 ? 20 : 10;
	const bool nullable = profile == 2 || profile == 3;
	auto native =
	    con.Query("SELECT count(*),count(*)-count(v),min(v)::BIGINT,max(v)::BIGINT FROM (" + queries[profile] + ")");
	CheckCommonAggregateRows(*native, {{Value::BIGINT(rows), Value::BIGINT(nullable ? 1 : 0),
	                                    Value::BIGINT(profile == 3 ? 1 : 0), Value::BIGINT(profile == 1 ? 7 : 9)}});
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(queries[profile]);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	auto view = statistics.GetGroupStatistics(root);
	REQUIRE(view.columns.size() == 1);
	REQUIRE(view.columns[0].statistics);
	auto &metadata = *view.columns[0].statistics;
	// Range has no native column metadata, so its key remains conservatively nullable.
	CHECK(metadata.CanHaveNull() == (nullable || profile == 1));
	REQUIRE(NumericStats::HasMinMax(metadata));
	CHECK(NumericStats::Min(metadata).DefaultCastAs(LogicalType::BIGINT) == Value::BIGINT(profile == 1   ? -7
	                                                                                      : profile == 3 ? 1
	                                                                                                     : 0));
	CHECK(NumericStats::Max(metadata).DefaultCastAs(LogicalType::BIGINT) == Value::BIGINT(profile == 1 ? 7 : 9));
	con.Rollback();
}

TEST_CASE("CBO group output metadata preserves bounded compression search and aggregate alternatives",
          "[cbo][cbo_native_rules][cbo_a58_group_metadata_search]") {
	auto compression = GENERATE(false, true);
	auto pruning = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE metadata_fact(k INTEGER,v INTEGER); "
	                          "INSERT INTO metadata_fact SELECT i%10,i FROM range(10000) t(i); "
	                          "CREATE TABLE metadata_dim(k INTEGER); "
	                          "INSERT INTO metadata_dim SELECT i FROM range(10) t(i)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(
	    "SELECT d.k,sum(f.v) FROM metadata_fact f JOIN metadata_dim d ON f.k=d.k GROUP BY d.k ORDER BY d.k");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, 300000);
	auto plan = NativeRuleAdapter::NormalizeInput(optimizer, std::move(planner.plan), budget);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	NativeRuleRegistry registry;
	RegisterNativeRowNumberRules(registry);
	RegisterNativeAggregateRules(registry);
	RegisterNativeSetOperationRules(registry);
	RegisterNativeJoinRules(registry);
	RegisterNativeTopNRules(registry);
	RegisterNativeScanRules(registry);
	RegisterNativeFilterRules(registry);
	auto compression_start = registry.GetRuleCount();
	RegisterNativeCompressionRules(registry);
	RegisterNativePartitionedExecutionRules(registry);
	NativeRulePolicy policy;
	if (!compression) {
		policy.disabled.insert(OptimizerType::COMPRESSED_MATERIALIZATION);
	}
	NativeRuleSearch rules(optimizer, memo, budget, registry, policy);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider, pruning, 100000, &rules);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	vector<SearchStage> stages {{SearchStageId(0), vector<RuleId> {}, 4096}, {SearchStageId(1)}};
	auto incumbent = engine.CreateIncumbent(root, required, SearchEnvironment {}, stages[0].id);
	REQUIRE(incumbent);
	auto selected = engine.OptimizeStages(root, required, stages);
	REQUIRE(selected.best);
	CHECK(selected.outcome == SearchOutcome::COMPLETED);
	CHECK(selected.best->cost.total < incumbent->cost.total);
	for (auto &record : rules.GetCandidateRecords()) {
		if (!record.memo_changed || record.rule.index < compression_start ||
		    record.rule.index >= compression_start + 3) {
			continue;
		}
		REQUIRE(memo.GetOperatorSnapshot(record.insertion.expression).GetOperator().type ==
		        LogicalOperatorType::LOGICAL_PROJECTION);
		auto middle = memo.GetChildGroups(record.insertion.expression);
		REQUIRE(middle.size() == 1);
		auto materializer = memo.GetRepresentativeExpressionId(middle[0]);
		CHECK(memo.GetOperatorSnapshot(materializer).GetOperator().type ==
		      memo.GetOperatorSnapshot(record.source).GetOperator().type);
		auto inputs = memo.GetChildGroups(materializer);
		auto original = memo.GetChildGroups(record.source);
		REQUIRE(inputs.size() == original.size());
		for (idx_t i = 0; i < inputs.size(); i++) {
			if (memo.ResolveGroup(inputs[i]) == memo.ResolveGroup(original[i])) {
				continue;
			}
			auto projection = memo.GetRepresentativeExpressionId(inputs[i]);
			REQUIRE(memo.GetOperatorSnapshot(projection).GetOperator().type == LogicalOperatorType::LOGICAL_PROJECTION);
			auto boundary = memo.GetChildGroups(projection);
			REQUIRE(boundary.size() == 1);
			CHECK(memo.ResolveGroup(boundary[0]) == memo.ResolveGroup(original[i]));
		}
	}

	const auto report_path = FileSystem::GetEnvVariable("CBO_AGGREGATE_COST_AUDIT");
	if (!report_path.empty()) {
		std::ofstream report(report_path + ".metadata_search_" + to_string(compression) + "_" + to_string(pruning) +
		                     ".txt");
		report << "cost=" << selected.best->cost.total << " incumbent=" << incumbent->cost.total
		       << " outcome=" << idx_t(selected.outcome) << " work=" << budget.GetConsumedWork()
		       << " groups=" << memo.GetGroupCount() << " expressions=" << memo.GetExpressionCount() << "\n";
		for (auto &trigger : rules.GetRuleTriggers()) {
			report << "trigger rule=" << trigger.rule.index << " expression=" << trigger.expression.index
			       << " candidates=" << trigger.candidates << " completed=" << trigger.completed << "\n";
		}
		for (auto &record : rules.GetCandidateRecords()) {
			report << "candidate rule=" << record.rule.index << " source=" << record.source.index
			       << " inserted=" << record.insertion.expression.index << " new=" << record.memo_changed << "\n"
			       << memo.GetOperatorSnapshot(record.insertion.expression).GetOperator().ToString() << "\n";
		}
		auto fixed =
		    NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider, budget, *planner.binder);
		auto logical =
		    NativePlanSelection::ConsumeLogicalTree(std::move(fixed), [&]() { budget.RecordMandatoryWork(); });
		report << "SELECTED\n" << logical->ToString() << "\n";
	}
	auto fixed =
	    NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider, budget, *planner.binder);
	PreparedStatementData data(StatementType::SELECT_STATEMENT);
	data.types = fixed->output_types;
	data.physical_plan = SealAndTranslate(*con.context, std::move(fixed));
	AggregateCandidateCollector collector(data);
	AggregateCandidateExecutor executor(*con.context);
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		executor.Initialize(collector);
		auto start = std::chrono::steady_clock::now();
		for (;;) {
			auto state = executor.ExecuteTask();
			if (IsTerminal(state)) {
				REQUIRE(state == QueryResultState::FINISHED);
				break;
			}
			REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
			if (state == QueryResultState::BLOCKED || state == QueryResultState::NO_TASKS_AVAILABLE) {
				executor.WaitForTask();
			}
		}
		executor.CancelTasks();
		const auto &rows = collector.sink_state->Cast<AggregateCandidateRows>().rows;
		REQUIRE(rows.size() == 10);
		for (idx_t row = 0; row < rows.size(); row++) {
			REQUIRE(rows[row].size() == 2);
			CHECK(rows[row][0].type() == LogicalType::INTEGER);
			CHECK(rows[row][1].type() == LogicalType::HUGEINT);
			CHECK(rows[row][0] == Value::INTEGER(NumericCast<int32_t>(row)));
			CHECK(rows[row][1] == Value::HUGEINT(4995000 + 1000 * row));
		}
		executor.Reset();
	}
	con.Rollback();
}

TEST_CASE("CBO resumes compression across order, grouping sets and both join inputs",
          "[cbo][cbo_native_rules][cbo_compression_resume]") {
	const idx_t rule = GENERATE(0, 1, 2);
	CAPTURE(rule);
	DuckDB db(nullptr);
	Connection con(db);
	string columns = "i::INTEGER k";
	for (idx_t i = 0; i < 48; i++) {
		columns += ",i::INTEGER c" + to_string(i);
	}
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE compress_input AS SELECT " + columns + " FROM range(10) t(i)"));
	con.BeginTransaction();
	string sql = "SELECT k FROM compress_input GROUP BY GROUPING SETS (";
	for (idx_t i = 0; i < 128; i++) {
		sql += "(k),";
	}
	sql += "())";
	if (rule == 0) {
		sql = "SELECT * FROM compress_input ORDER BY k";
	} else if (rule == 2) {
		sql = "SELECT * FROM compress_input l JOIN compress_input r ON l.k=r.k";
	}
	auto generate = [&](idx_t slice) {
		CAPTURE(slice);
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		auto type = rule == 0   ? LogicalOperatorType::LOGICAL_ORDER_BY
		            : rule == 2 ? LogicalOperatorType::LOGICAL_COMPARISON_JOIN
		                        : LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY;
		while (planner.plan->type != type) {
			REQUIRE(planner.plan->children.size() == 1);
			auto child = std::move(planner.plan->children[0]);
			planner.plan = std::move(child);
		}
		planner.plan->ResolveOperatorTypes();
		Optimizer optimizer(*planner.binder, *con.context);
		Memo memo;
		auto root = memo.InsertLogicalPlan(planner.plan->Copy(*con.context));
		auto source = memo.GetRepresentativeExpressionId(root);
		NativeRuleRegistry registry;
		RegisterNativeCompressionRules(registry);
		SearchBudget budget(*con.context, 100000);
		NativeRuleSearch search(optimizer, memo, budget, registry);
		if (slice) {
			auto status = SchedulerResult::BUDGET_EXHAUSTED;
			idx_t stages = 0;
			for (; stages < (slice < 64 ? 8192 : 512) && status != SchedulerResult::COMPLETED; stages++) {
				auto before = budget.GetConsumedWork();
				SearchBudget::WorkScope limit(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
				status = search.Explore(root);
				REQUIRE(budget.GetConsumedWork() - before <= slice);
				if (search.GetCandidateRecords().empty()) {
					REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 1);
				}
			}
			REQUIRE(status == SchedulerResult::COMPLETED);
			if (slice <= 64) {
				REQUIRE(stages > 1);
			} else {
				REQUIRE(stages == 1);
			}
		} else {
			REQUIRE(search.ApplyRule(source, RuleId(rule)) == NativeRuleResult::COMPLETED);
		}
		auto triggers = search.GetRuleTriggers().size();
		search.GetMemoSearch().Prepare(1);
		REQUIRE(search.ApplyRule(source, RuleId(rule)) == NativeRuleResult::COMPLETED);
		CHECK(search.GetRuleTriggers().size() == triggers);
		REQUIRE(search.GetCandidateRecords().size() == 1);
		auto &record = search.GetCandidateRecords()[0];
		REQUIRE(record.source == source);
		auto plan = memo.ExtractLogicalPlan(record.insertion.expression, *planner.binder, budget);
		REQUIRE(plan->types == planner.plan->types);
		return make_pair(plan->ToString(), budget.GetConsumedWork(SearchWork::GENERATE));
	};
	const auto full = generate(0);
	const auto continuous = generate(100000);
	CHECK(continuous.first == full.first);
	CHECK(generate(64) == continuous);
	CHECK(generate(1) == continuous);
	CHECK(generate(7) == continuous);
	con.Rollback();
}

TEST_CASE("CBO pre-encodes projected string CASE results only for constant arms", "[cbo][cbo_case_encoding]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE events AS SELECT i FROM range(6) t(i); SET debug_enable_cbo=true"));
	auto check = [&](string fallback, bool encoded, string disabled = "") {
		CAPTURE(fallback, disabled);
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='" + disabled + "'"));
		auto sql = "SELECT bucket, count(*) FROM (SELECT CASE WHEN prev < 2 THEN 'low' WHEN prev < 3 THEN 'low' ELSE " +
		           fallback +
		           " END AS bucket FROM (SELECT lag(i) OVER (ORDER BY i) prev FROM events) w "
		           "WHERE prev IS NOT NULL) s GROUP BY bucket ORDER BY bucket";
		con.BeginTransaction();
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Optimizer optimizer(*planner.binder, *con.context);
		SearchBudget budget(*con.context, 300000);
		auto plan = NativeRuleAdapter::NormalizeInput(optimizer, std::move(planner.plan), budget);
		idx_t cases = 0;
		reference<LogicalOperator> current = *plan;
		while (current.get().children.size() == 1) {
			for (auto &expr : current.get().expressions) {
				if (expr->GetExpressionClass() == ExpressionClass::BOUND_CASE) {
					cases++;
					CHECK((expr->GetReturnType().id() != LogicalTypeId::VARCHAR) == encoded);
				}
			}
			current = *current.get().children.front();
		}
		CHECK(cases == 1);
		con.Rollback();
		return con.Query(sql);
	};
	auto result = check("NULL", true);
	CheckCommonAggregateRows(*result,
	                         {{Value("low"), Value::BIGINT(3)}, {Value(LogicalType::VARCHAR), Value::BIGINT(2)}});
	result = check("'high'", false, "compressed_materialization");
	CheckCommonAggregateRows(*result, {{Value("low"), Value::BIGINT(3)}, {Value("high"), Value::BIGINT(2)}});
	result = check("CAST(prev AS VARCHAR)", false);
	CheckCommonAggregateRows(
	    *result, {{Value("low"), Value::BIGINT(3)}, {Value("3"), Value::BIGINT(1)}, {Value("4"), Value::BIGINT(1)}});
}

TEST_CASE("CBO folds a Memo string encoder over a projected CASE", "[cbo][cbo_case_encoding]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	for (const string fallback : {"'hi'", "NULL", "i::VARCHAR"}) {
		CAPTURE(fallback);
		auto sql = "SELECT bucket,count(*) FROM (SELECT CASE WHEN i%3=0 THEN 'lo' WHEN i%3=1 THEN 'lo' ELSE " +
		           fallback + " END bucket FROM range(60) t(i)) s GROUP BY bucket";
		con.BeginTransaction();
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CostBasedOptimizer optimizer(*planner.binder, *con.context);
		idx_t folds = 0;
		optimizer.OptimizePhysicalSelectionForTesting(
		    std::move(planner.plan), [&](const Memo &memo, const SearchEngine &, const CostContext &) {
			    for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
				    GroupExpressionId id(i);
				    if (!memo.IsLogicalExpression(id) || !memo.GetExpressionOrigin(id)) {
					    continue;
				    }
				    auto &op = memo.GetOperatorSnapshot(id).GetOperator();
				    if (op.type != LogicalOperatorType::LOGICAL_PROJECTION || op.expressions.size() != 1 ||
				        op.expressions.front()->GetExpressionClass() != ExpressionClass::BOUND_CASE) {
					    continue;
				    }
				    folds++;
				    CHECK(op.expressions.front()->GetReturnType().IsIntegral());
				    CHECK(memo.GetLogicalGroupExpressions(memo.GetExpressionGroup(id)).size() >= 2);
			    }
		    });
		CHECK(folds == (fallback == "i::VARCHAR" ? 0 : 1));
		con.Rollback();
		if (fallback == "NULL") {
			auto result = con.Query(sql + " ORDER BY bucket NULLS LAST");
			CheckCommonAggregateRows(
			    *result, {{Value("lo"), Value::BIGINT(40)}, {Value(LogicalType::VARCHAR), Value::BIGINT(20)}});
		}
	}
}

TEST_CASE("CBO compression charges grouping sets through the first missing key",
          "[cbo][cbo_native_rules][cbo_compression_sets]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE compression_sets(k INTEGER NOT NULL); "
	                          "INSERT INTO compression_sets VALUES (1),(2),(3)"));
	con.BeginTransaction();
	auto work = [&](idx_t missing) {
		string sets;
		for (idx_t i = 0; i < 32; i++) {
			if (i) {
				sets += ",";
			}
			sets += i == missing ? "()" : "(k)";
		}
		auto input = BindAggregateContext(con, "SELECT k FROM compression_sets GROUP BY GROUPING SETS (" + sets + ")");
		REQUIRE(input.plan->Cast<LogicalAggregate>().grouping_sets.size() == 32);
		Optimizer optimizer(*input.binder, *con.context);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(input.plan));
		NativeRuleRegistry registry;
		RegisterNativeCompressionRules(registry);
		SearchBudget budget(*con.context, 100000);
		NativeRuleSearch search(optimizer, memo, budget, registry);
		REQUIRE(search.ApplyRule(memo.GetRepresentativeExpressionId(root), RuleId(1)) == NativeRuleResult::COMPLETED);
		REQUIRE(search.GetCandidateRecords().size() == 1);
		return budget.GetConsumedWork(SearchWork::GENERATE);
	};
	const auto first = work(0);
	CHECK(work(15) == first + 15);
	CHECK(work(31) == first + 31);
	con.Rollback();
}

TEST_CASE("CBO fixed compression preserves opaque volatile input evaluation",
          "[cbo][cbo_native_rules][cbo_a58_compression_boundary]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE compression_volatile_input(k INTEGER); "
	                          "INSERT INTO compression_volatile_input VALUES(3),(1),(2); "
	                          "CREATE SEQUENCE compression_volatile_sequence START 100"));
	auto initial = con.Query("SELECT nextval('compression_volatile_sequence')");
	CheckCommonAggregateRows(*initial, {{Value::BIGINT(100)}});
	con.BeginTransaction();
	PreparedStatementData data(StatementType::SELECT_STATEMENT);
	{
		Parser parser(*con.context);
		parser.ParseQuery("SELECT nextval('compression_volatile_sequence') x,k "
		                  "FROM compression_volatile_input ORDER BY k");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		auto source = memo.GetRepresentativeExpressionId(root);
		REQUIRE(memo.GetOperatorSnapshot(source).GetOperator().type == LogicalOperatorType::LOGICAL_ORDER_BY);
		Optimizer native(*planner.binder, *con.context);
		SearchBudget budget(*con.context, 100000);
		NativeRuleRegistry registry;
		RegisterNativeCompressionRules(registry);
		NativeRuleSearch rules(native, memo, budget, registry);
		REQUIRE(rules.Explore(root) == SchedulerResult::COMPLETED);
		GroupExpressionId candidate;
		for (auto &record : rules.GetCandidateRecords()) {
			if (record.source == source && record.memo_changed) {
				candidate = record.insertion.expression;
				break;
			}
		}
		REQUIRE(candidate.IsValid());
		auto selected = NativeRuleFragment::ExtractLogicalPlan(
		    memo, root, [&](GroupId group) { return group == root ? candidate : GroupExpressionId(); }, budget,
		    *planner.binder);
		CostBasedOptimizerOptions options;
		options.optional_work_limit = 0;
		CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
		data.physical_plan = optimizer.Optimize(std::move(selected));
		data.types = data.physical_plan->Root().GetTypes();
	}
	auto planned = con.Query("SELECT currval('compression_volatile_sequence')");
	CheckCommonAggregateRows(*planned, {{Value::BIGINT(100)}});
	AggregateCandidateCollector collector(data);
	AggregateCandidateExecutor executor(*con.context);
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		executor.Initialize(collector);
		auto start = std::chrono::steady_clock::now();
		for (;;) {
			auto state = executor.ExecuteTask();
			if (IsTerminal(state)) {
				REQUIRE(state == QueryResultState::FINISHED);
				break;
			}
			REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
			if (state == QueryResultState::BLOCKED || state == QueryResultState::NO_TASKS_AVAILABLE) {
				executor.WaitForTask();
			}
		}
		executor.CancelTasks();
		const auto &rows = collector.sink_state->Cast<AggregateCandidateRows>().rows;
		REQUIRE(rows.size() == 3);
		const int64_t expected[] {102, 103, 101};
		for (idx_t row = 0; row < rows.size(); row++) {
			REQUIRE(rows[row].size() == 2);
			CHECK(rows[row][0].type() == LogicalType::BIGINT);
			CHECK(rows[row][1].type() == LogicalType::INTEGER);
			CHECK(rows[row][0] == Value::BIGINT(expected[row] + NumericCast<int64_t>(3 * repeat)));
			CHECK(rows[row][1] == Value::INTEGER(NumericCast<int32_t>(row + 1)));
		}
		executor.Reset();
	}
	auto executed = con.Query("SELECT currval('compression_volatile_sequence')");
	CheckCommonAggregateRows(*executed, {{Value::BIGINT(106)}});
	con.Rollback();
}

TEST_CASE("CBO compression and TopKey retain certified evaluation occurrences",
          "[cbo][cbo_native_rules][cbo_a58_compression_topkey]") {
	auto nested = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE compression_topkey_source AS "
	                          "SELECT (i%20)::BIGINT k FROM range(500) r(i)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(nested
	                      ? "SELECT k,sum(n) FROM (SELECT k,count(*) n FROM compression_topkey_source "
	                        "GROUP BY k ORDER BY k LIMIT 10) d GROUP BY k ORDER BY k LIMIT 3 OFFSET 1"
	                      : "SELECT k,count(*) FROM compression_topkey_source GROUP BY k ORDER BY k LIMIT 3 OFFSET 1");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, nested ? 5000000 : 1000000);
	auto plan = NativeRuleAdapter::NormalizeInput(optimizer, std::move(planner.plan), budget);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	NativeRuleRegistry registry;
	RegisterNativeRowNumberRules(registry);
	RegisterNativeAggregateRules(registry);
	RegisterNativeSetOperationRules(registry);
	RegisterNativeJoinRules(registry);
	auto topn_start = registry.GetRuleCount();
	RegisterNativeTopNRules(registry);
	RegisterNativeScanRules(registry);
	RegisterNativeFilterRules(registry);
	auto compression_start = registry.GetRuleCount();
	RegisterNativeCompressionRules(registry);
	RegisterNativePartitionedExecutionRules(registry);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider, true, 100000, &rules);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	vector<SearchStage> stages {{SearchStageId(0), vector<RuleId> {}, 4096}, {SearchStageId(1)}};
	REQUIRE(engine.CreateIncumbent(root, required, SearchEnvironment {}, stages[0].id));
	SearchResult selected;
	try {
		selected = engine.OptimizeStages(root, required, stages);
	} catch (const std::exception &error) {
		const auto &triggers = rules.GetRuleTriggers();
		if (!triggers.empty()) {
			auto &last = triggers.back();
			INFO("rule=" << last.rule.index << " source=" << last.expression.index << " topn_start=" << topn_start
			             << " compression_start=" << compression_start);
			auto source = memo.ExtractLogicalPlan(last.expression, *planner.binder, budget);
			INFO(source->ToString());
			FAIL(error.what());
		}
		throw;
	}
	REQUIRE(selected.best);
	bool compressed = false;
	bool top_key = false;
	bool outer_key = false;
	bool inner_key = false;
	for (auto &record : rules.GetCandidateRecords()) {
		compressed |= record.rule.index >= compression_start && record.rule.index < compression_start + 3;
		top_key |= record.rule.index > topn_start && record.rule.index < topn_start + 3;
		if (record.rule.index > topn_start && record.rule.index < topn_start + 3) {
			outer_key |= memo.ResolveGroup(record.target) == memo.ResolveGroup(root);
			inner_key |= memo.GetOperatorSnapshot(record.source).GetOperator().types ==
			             vector<LogicalType> {LogicalType::BIGINT, LogicalType::BIGINT};
			REQUIRE(memo.GetAuxiliarySource(record.insertion.expression).IsValid());
		}
	}
	REQUIRE(compressed);
	REQUIRE(top_key);
	REQUIRE(outer_key);
	if (nested) {
		REQUIRE(inner_key);
	}
	auto fixed =
	    NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider, budget, *planner.binder);
	PreparedStatementData data(StatementType::SELECT_STATEMENT);
	data.types = fixed->output_types;
	data.physical_plan = SealAndTranslate(*con.context, std::move(fixed));
	AggregateCandidateCollector collector(data);
	AggregateCandidateExecutor executor(*con.context);
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		executor.Initialize(collector);
		auto start = std::chrono::steady_clock::now();
		for (;;) {
			auto state = executor.ExecuteTask();
			if (IsTerminal(state)) {
				REQUIRE(state == QueryResultState::FINISHED);
				break;
			}
			REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
			if (state == QueryResultState::BLOCKED || state == QueryResultState::NO_TASKS_AVAILABLE) {
				executor.WaitForTask();
			}
		}
		executor.CancelTasks();
		const auto &rows = collector.sink_state->Cast<AggregateCandidateRows>().rows;
		REQUIRE(rows.size() == 3);
		for (idx_t row = 0; row < rows.size(); row++) {
			REQUIRE(rows[row].size() == 2);
			CHECK(rows[row][0].type() == LogicalType::BIGINT);
			CHECK(rows[row][1].type() == (nested ? LogicalType::HUGEINT : LogicalType::BIGINT));
			CHECK(rows[row][0] == Value::BIGINT(NumericCast<int64_t>(row + 1)));
			CHECK(rows[row][1] == (nested ? Value::HUGEINT(25) : Value::BIGINT(25)));
		}
		executor.Reset();
	}
	con.Rollback();
}

TEST_CASE("Materialized CTE fragments preserve producer slots and consumer bindings across stops",
          "[cbo][cbo_cte_fragment]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("WITH p AS MATERIALIZED (SELECT i::VARCHAR tag, i k FROM range(8) t(i)), "
	                  "m AS MATERIALIZED (SELECT min(k) k FROM p) SELECT p.k,p.tag FROM p JOIN m USING(k)");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	std::function<MemoBinding(GroupId)> bind = [&](GroupId group) {
		auto id = memo.GetOriginalRepresentativeExpressionId(group);
		MemoBinding result {group, id, memo.GetVersion(), {}};
		for (auto child : memo.GetChildGroups(id)) {
			result.children.push_back(bind(child));
		}
		return result;
	};
	const bool reorder = GENERATE(false, true);
	GroupExpressionId replacement;
	if (reorder) {
		auto producer = memo.GetChildGroups(memo.GetOriginalRepresentativeExpressionId(root))[0];
		auto head = memo.GetOriginalRepresentativeExpressionId(producer);
		auto alternative = memo.GetOperatorSnapshot(head).CopyOperatorWithoutChildren();
		auto &projection = alternative->Cast<LogicalProjection>();
		projection.table_index = planner.binder->GenerateTableIndex();
		std::swap(projection.expressions[0], projection.expressions[1]);
		alternative->children.push_back(memo.CopyRepresentativePlan(memo.GetChildGroups(head)[0]));
		alternative->ResolveOperatorTypes();
		auto alternate = memo.InsertGroupExpression(
		    NativeOperatorSnapshot::CaptureOperator(std::move(alternative)).snapshot, memo.GetChildGroups(head));
		replacement = alternate.expression;
		memo.MergeGroups(producer, alternate.group, {1, 0});
	}
	auto binding = bind(root);
	if (reorder) {
		binding.children[0].expression = replacement;
	}
	idx_t expected_work = 0;
	for (auto slice : {idx_t(10000), idx_t(1)}) {
		SearchBudget budget(*con.context, 10000);
		NativeRuleFragment::CopyProgress progress;
		unique_ptr<NativeRuleFragment> fragment;
		idx_t producers = 0;
		idx_t consumers = 0;
		auto observe = [&](const MemoBinding &input, const LogicalOperator &node, bool unchanged) {
			const auto &snapshot = memo.GetOperatorSnapshot(input.expression);
			CHECK(unchanged == !(reorder && input.group == root));
			CHECK(node.types == snapshot.GetOperator().types);
			if (node.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
				producers++;
				auto &producer = *node.children[0];
				CHECK(producer.types == snapshot.GetChildOutputTypes()[0]);
				if (reorder && input.group == root) {
					auto &layout = producer.Cast<LogicalProjection>();
					auto slots = layout.children[0]->GetColumnBindings();
					REQUIRE(slots.size() == 2);
					REQUIRE(layout.expressions.size() == 2);
					for (idx_t i = 0; i < 2; i++) {
						CHECK(layout.expressions[i]->Cast<BoundColumnRefExpression>().Binding() == slots[1 - i]);
					}
				} else {
					CHECK(producer.GetColumnBindings() == snapshot.GetChildOutputBindings()[0]);
				}
				CHECK(node.children[1]->GetColumnBindings() == snapshot.GetChildOutputBindings()[1]);
			} else if (node.type == LogicalOperatorType::LOGICAL_CTE_REF) {
				consumers++;
				CHECK(node.Cast<LogicalCTERef>().cte_index == snapshot.GetOperator().Cast<LogicalCTERef>().cte_index);
			}
		};
		while (!fragment && budget.GetRemainingWork()) {
			SearchBudget::WorkScope scope(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			fragment = NativeRuleFragment::ResumeBindingCopy(memo, binding, budget, *planner.binder, progress, false,
			                                                 64, 64, true, observe);
			REQUIRE((fragment || scope.IsSearchStopped()));
		}
		REQUIRE(fragment);
		CHECK(producers == 2);
		CHECK(consumers == 3);
		CHECK(fragment->GetOutputBindings() == memo.GetOriginalOutputBindings(root));
		CHECK(fragment->GetOutputMapping() == vector<idx_t> {0, 1});
		if (!expected_work) {
			expected_work = budget.GetConsumedWork();
		}
		CHECK(budget.GetConsumedWork() == expected_work);
	}
	con.Rollback();
}

TEST_CASE("Rewrite-capable fragments reuse unchanged scan boundaries without hiding real changes",
          "[cbo][cbo_fragment_scan_reuse]") {
	const auto mutation = GENERATE(idx_t(0), idx_t(1), idx_t(2), idx_t(3), idx_t(4), idx_t(5), idx_t(6), idx_t(7),
	                               idx_t(8), idx_t(9), idx_t(10), idx_t(11));
	CAPTURE(mutation);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE fragment_scan_inputs(x INTEGER,y INTEGER)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT x,y FROM fragment_scan_inputs WHERE x>0");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	while (planner.plan->type != LogicalOperatorType::LOGICAL_FILTER) {
		REQUIRE(planner.plan->children.size() == 1);
		auto child = std::move(planner.plan->children[0]);
		planner.plan = std::move(child);
	}
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto scan_group = memo.GetChildGroups(expression)[0];
	auto source = memo.GetRepresentativeExpressionId(scan_group);
	const auto original_order =
	    memo.GetOperatorSnapshot(source).GetOperator().Cast<LogicalGet>().function.order_preservation_type;
	const auto original_parallelism =
	    memo.GetOperatorSnapshot(source).GetOperator().Cast<LogicalGet>().function.parallelism;
	SearchBudget budget(*con.context, 100000);
	GroupId previous_input;
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		MemoBinding binding {root, expression, memo.GetVersion(), {{scan_group, source, memo.GetVersion(), {}}}};
		auto fragment = NativeRuleFragment::CopyBinding(memo, binding, budget, *planner.binder, 64, 64, true);
		REQUIRE(fragment);
		auto &get = fragment->GetPlan()->children[0]->Cast<LogicalGet>();
		switch (mutation) {
		case 1:
			get.table_filters.PushFilter(
			    ProjectionIndex(0),
			    ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_GREATERTHAN, Value::INTEGER(0)));
			break;
		case 2:
			get.bind_data.write().Cast<TableScanBindData>().is_index_scan = true;
			break;
		case 3:
			get.extra_info.file_filter_expressions.emplace();
			get.extra_info.file_filter_expressions->push_back(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
			break;
		case 4:
			get.extra_info.sample_options = make_uniq<SampleOptions>(42);
			get.extra_info.sample_options->sample_size = Value::DOUBLE(50);
			get.extra_info.sample_options->is_percentage = true;
			get.extra_info.sample_options->method = SampleMethod::SYSTEM_SAMPLE;
			break;
		case 5:
			get.row_group_order_options =
			    make_uniq<RowGroupOrderOptions>(StorageIndex(0), OrderByStatistics::MIN, OrderType::ASCENDING,
			                                    OrderByNullType::NULLS_LAST, OrderByColumnType::NUMERIC);
			break;
		case 6:
			get.at_clause = make_uniq<BoundAtClause>(Identifier("version"), Value::BIGINT(1));
			break;
		case 7:
			get.scan_partition_indices = {1};
			break;
		case 8:
			get.virtual_columns.emplace(999, TableColumn(Identifier("virtual"), LogicalType::INTEGER));
			break;
		case 9:
			get.has_pushed_projection = true;
			break;
		case 10:
			get.function.order_preservation_type = original_order == OrderPreservationType::NO_ORDER
			                                           ? OrderPreservationType::FIXED_ORDER
			                                           : OrderPreservationType::NO_ORDER;
			break;
		case 11:
			get.function.parallelism = original_parallelism == TableFunctionParallelism::FORCE_SINGLE_THREADED
			                               ? TableFunctionParallelism::SELF_MANAGED_PARALLELISM
			                               : TableFunctionParallelism::FORCE_SINGLE_THREADED;
			break;
		default:
			break;
		}
		optional<NativeCandidatePlan> candidate;
		if (!repeat) {
			candidate = fragment->CreateCandidatePlan();
		} else {
			for (idx_t i = 0; i < 128 && !candidate; i++) {
				SearchBudget::WorkScope scope(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
				candidate = fragment->ResumeCandidateCapture();
				REQUIRE((candidate || scope.IsSearchStopped()));
			}
		}
		REQUIRE(candidate);
		auto inserted = memo.InsertEquivalentPlan(root, std::move(*candidate));
		REQUIRE(inserted);
		auto actual_input = memo.GetChildGroups(inserted->expression)[0];
		CHECK((actual_input == scan_group) == (mutation == 0));
		if (repeat) {
			CHECK((actual_input == previous_input) == (mutation != 2));
		}
		previous_input = actual_input;
		const auto &original = memo.GetOperatorSnapshot(source).GetOperator().Cast<LogicalGet>();
		CHECK_FALSE(original.table_filters.HasFilters());
		CHECK_FALSE(original.bind_data.read().Cast<TableScanBindData>().is_index_scan);
		CHECK_FALSE(original.extra_info.file_filter_expressions);
		CHECK_FALSE(original.extra_info.sample_options);
		CHECK_FALSE(original.at_clause);
		CHECK_FALSE(original.row_group_order_options);
		CHECK(original.scan_partition_indices.empty());
		CHECK_FALSE(original.has_pushed_projection);
		CHECK(original.function.order_preservation_type == original_order);
		CHECK(original.function.parallelism == original_parallelism);
	}
	con.Rollback();
}

TEST_CASE("Column lifetime map checkpoints preserve repeated output slots",
          "[cbo][cbo_column_locality][cbo_lifetime_resume]") {
	vector<ColumnBinding> bindings;
	column_binding_set_t required;
	vector<ProjectionIndex> expected;
	for (idx_t i = 0; i < 257; i++) {
		bindings.emplace_back(TableIndex(1), ProjectionIndex(i % 11));
		if (i % 11 == 3 || i % 11 == 7) {
			required.insert(bindings.back());
			expected.emplace_back(i);
		}
	}
	struct Pause {};
	ColumnLifetimeAnalyzer::UnusedColumns unused;
	vector<ProjectionIndex> projection {ProjectionIndex(0)};
	for (bool project : {false, true}) {
		idx_t position = 0;
		while (position < bindings.size()) {
			auto before = position;
			bool consumed = false;
			auto step = [&]() {
				if (consumed) {
					throw Pause();
				}
				consumed = true;
			};
			try {
				if (project) {
					ColumnLifetimeAnalyzer::GenerateProjectionMap(bindings, unused, projection, step, position);
				} else {
					ColumnLifetimeAnalyzer::ExtractUnusedColumnBindings(bindings, required, unused, step, position);
				}
			} catch (const Pause &) {
			}
			REQUIRE(position > before);
		}
	}
	CHECK(unused.bindings.size() == 9);
	CHECK_FALSE(unused.AllUnused());
	CHECK(projection == expected);
}

TEST_CASE("CBO column lifetime resumes wide projection maps and publishes a complete candidate",
          "[cbo][cbo_column_locality][cbo_lifetime_resume]") {
	const auto allowance = GENERATE(idx_t(100000), idx_t(16), idx_t(10));
	const auto shape = GENERATE(0, 1, 2, 3);
	const auto verify = GENERATE(false, true);
	CAPTURE(shape, allowance, verify);
	DuckDB db(nullptr);
	Connection con(db);
	string columns, predicates;
	for (idx_t i = 0; i < 65; i++) {
		columns += ", k AS c" + to_string(i);
		predicates += " AND c" + to_string(i) + ">0";
	}
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE lifetime_wide AS SELECT k" + columns + " FROM range(4) t(k)"));
	if (verify) {
		REQUIRE_NO_FAIL(con.Query("SET debug_verification_projection=true"));
	}
	con.BeginTransaction();
	Parser parser(*con.context);
	string sql = shape == 0 ? "SELECT k FROM lifetime_wide WHERE k<3" : "SELECT count(*) FROM lifetime_wide WHERE k<3";
	sql += predicates;
	if (shape == 2) {
		sql = "SELECT a.k FROM lifetime_wide a JOIN lifetime_wide b ON a.k=b.k AND a.c0=b.c0";
	}
	if (shape == 3) {
		sql = "SELECT a.k FROM lifetime_wide a, lifetime_wide b WHERE a.c0>0 AND b.c1>0";
	}
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	if (shape == 1 && GENERATE(false, true)) {
		auto &filter = planner.plan->children.at(0)->children.at(0)->Cast<LogicalFilter>();
		auto &scan = filter.children.at(0)->Cast<LogicalGet>();
		REQUIRE(scan.projection_ids.empty());
		for (auto slot : ProjectionIndex::GetIndexes(scan.GetColumnIds().size())) {
			scan.projection_ids.push_back(slot);
		}
		scan.projection_ids.emplace_back(0);
		planner.plan->ResolveOperatorTypes();
	}
	if (shape <= 1 && !verify && GENERATE(false, true)) {
		// Pushdown can separate the output map from the predicates it used to accompany.
		auto &parent = shape == 0 ? planner.plan : planner.plan->children.at(0);
		auto &input = parent->children.at(0);
		REQUIRE(input->type == LogicalOperatorType::LOGICAL_FILTER);
		auto projection = make_uniq<LogicalFilter>();
		if (shape == 0) {
			projection->projection_map.emplace_back(0);
		} else {
			projection->project_none = true;
		}
		projection->children.push_back(std::move(input));
		input = std::move(projection);
		planner.plan->ResolveOperatorTypes();
	}
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, 100000);
	NativeRuleRegistry registry;
	RegisterNativeFilterRules(registry);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	auto &jobs = rules.GetMemoSearch();
	jobs.Prepare(0, jobs.SelectExplorationRules(vector<RuleId> {RuleId(1)}));
	SearchScheduler scheduler(budget);
	jobs.ScheduleExploration(scheduler, root);
	auto revision = memo.GetRevision();
	idx_t pauses = 0;
	for (; pauses < 1024; pauses++) {
		SearchBudget::WorkScope scope(budget, allowance, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		if (scheduler.ExecuteTasks() == SchedulerResult::COMPLETED) {
			break;
		}
		if (rules.GetCandidateRecords().empty()) {
			CHECK(memo.GetRevision() == revision);
		}
	}
	REQUIRE(pauses < 1024);
	CHECK((pauses > 0) == (allowance < 100000));
	REQUIRE(rules.GetCandidateRecords().size() == 1);
	const auto triggers = rules.GetRuleTriggers().size();
	const auto source = rules.GetCandidateRecords().front().source;
	jobs.Prepare(1);
	REQUIRE(rules.ApplyRule(source, RuleId(1)) == NativeRuleResult::COMPLETED);
	CHECK(rules.GetRuleTriggers().size() == triggers);
	REQUIRE(rules.GetCandidateRecords().size() == 1);
	auto &record = rules.GetCandidateRecords().front();
	REQUIRE(memo.GetLogicalGroupExpressions(record.target).size() == 2);
	auto plan = memo.ExtractLogicalPlan(record.insertion.expression, *planner.binder, budget);
	auto &input = *plan->children.at(0);
	if (shape == 2) {
		auto &join = input.Cast<LogicalComparisonJoin>();
		REQUIRE(join.left_projection_map.size() == 1);
	} else {
		auto &filter = input.Cast<LogicalFilter>();
		CHECK_FALSE(filter.expressions.empty());
		CHECK(filter.project_none == (shape == 1));
		CHECK(filter.projection_map.size() == (shape == 1 ? 0 : 1));
	}
	for (auto &child : input.children) {
		REQUIRE((child->type == LogicalOperatorType::LOGICAL_PROJECTION) == verify);
		if (verify) {
			REQUIRE(child->children.size() == 1);
			auto width = child->children[0]->types.size();
			REQUIRE(child->expressions.size() == width * 2 + 1);
			for (idx_t i = 0; i < child->expressions.size(); i += 2) {
				CHECK(child->expressions[i]->Cast<BoundConstantExpression>().GetValue().IsNull());
			}
		}
	}
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
	REQUIRE_NO_FAIL(*result);
	if (shape >= 2) {
		auto count = result->Collection().Count();
		REQUIRE(count == (shape == 2 ? 4 : 9));
		vector<int64_t> values;
		for (idx_t i = 0; i < count; i++) {
			values.push_back(result->Collection().GetValue(0, i).GetValue<int64_t>());
		}
		std::sort(values.begin(), values.end());
		if (shape == 2) {
			CHECK(values == vector<int64_t> {0, 1, 2, 3});
		} else {
			CHECK(values == vector<int64_t> {1, 1, 1, 2, 2, 2, 3, 3, 3});
		}
	} else if (shape == 1) {
		REQUIRE(CHECK_COLUMN(result, 0, {2}));
	} else {
		REQUIRE(CHECK_COLUMN(result, 0, {1, 2}));
	}
	con.Rollback();
}

TEST_CASE("Column lifetime factors independent input alternatives and preserves their evaluation",
          "[cbo][cbo_column_locality]") {
	const auto mode = GENERATE(idx_t(0), idx_t(1), idx_t(2), idx_t(3));
	CAPTURE(mode);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE local_columns(x INTEGER,y INTEGER); "
	                          "INSERT INTO local_columns VALUES (1,2),(2,3),(NULL,4),(4,0),"
	                          "(2147483647,1),(-2147483648,1); CREATE SEQUENCE local_evaluation"));
	con.BeginTransaction();
	Parser parser(*con.context);
	const auto output = mode == 1 ? "42" : mode == 2 ? "count(*)" : "x";
	const auto extra = mode == 3 ? ",nextval('local_evaluation') AS v" : "";
	parser.ParseQuery(string("SELECT ") + output + " FROM (SELECT x,y" + extra +
	                  " FROM local_columns WHERE y>0) q WHERE x>0");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	if (mode == 2) {
		while (planner.plan->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			REQUIRE(planner.plan->children.size() == 1);
			auto child = std::move(planner.plan->children[0]);
			planner.plan = std::move(child);
		}
	}
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto head = memo.GetRepresentativeExpressionId(root);
	auto filter = memo.GetRepresentativeExpressionId(memo.GetChildGroups(head)[0]);
	REQUIRE(memo.GetOperatorSnapshot(filter).GetOperator().type == LogicalOperatorType::LOGICAL_FILTER);
	auto inner_group = memo.GetChildGroups(filter)[0];
	auto inner = memo.GetRepresentativeExpressionId(inner_group);
	REQUIRE(memo.GetOperatorSnapshot(inner).GetOperator().type == LogicalOperatorType::LOGICAL_PROJECTION);
	for (idx_t i = 1; i <= (mode == 3 ? 0 : 8); i++) {
		auto node = memo.GetOperatorSnapshot(inner).CopyOperatorWithoutChildren();
		auto value = node->expressions[0]->Copy();
		for (idx_t j = 0; j < i; j++) {
			value = BoundCastExpression::AddCastToType(*con.context, std::move(value), LogicalType::BIGINT);
			value = BoundCastExpression::AddCastToType(*con.context, std::move(value), LogicalType::INTEGER);
		}
		node->expressions[0] = std::move(value);
		node->children.push_back(memo.CopyRepresentativePlan(memo.GetChildGroups(inner)[0]));
		node->ResolveOperatorTypes();
		memo.InsertEquivalentExpression(inner_group, NativeOperatorSnapshot::CaptureOperator(std::move(node)).snapshot,
		                                memo.GetChildGroups(inner));
	}
	REQUIRE(memo.GetLogicalGroupExpressions(inner_group).size() == (mode == 3 ? 1 : 9));
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, 100000);
	NativeRuleRegistry registry;
	RegisterNativeFilterRules(registry);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	REQUIRE(rules.ApplyRule(head, RuleId(1)) == NativeRuleResult::COMPLETED);
	idx_t generated = 0;
	for (auto &trigger : rules.GetRuleTriggers()) {
		generated += trigger.legal;
	}
	CHECK(generated == 1);
	REQUIRE(rules.GetCandidateRecords().size() == 1);
	auto selected = rules.GetCandidateRecords()[0].insertion.expression;
	auto mapped_filter = memo.GetRepresentativeExpressionId(memo.GetChildGroups(selected)[0]);
	const auto &mapped = memo.GetOperatorSnapshot(mapped_filter).GetOperator().Cast<LogicalFilter>();
	CHECK(mapped.project_none == (mode == 1 || mode == 2));
	if (!mapped.project_none) {
		REQUIRE(mapped.projection_map.size() == 1);
		CHECK(mapped.projection_map[0].GetIndex() == 0);
	}
	CHECK(memo.ResolveGroup(memo.GetChildGroups(mapped_filter)[0]) == memo.ResolveGroup(inner_group));
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto plan = memo.ExtractLogicalPlan(selected, *planner.binder, budget);
		auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
		REQUIRE_NO_FAIL(*actual);
		if (mode == 2) {
			REQUIRE(CHECK_COLUMN(actual, 0, {3}));
		} else if (mode == 1) {
			REQUIRE(CHECK_COLUMN(actual, 0, {42, 42, 42}));
		} else {
			REQUIRE(CHECK_COLUMN(actual, 0, {1, 2, 2147483647}));
		}
	}
	if (mode == 3) {
		auto calls = con.Query("SELECT nextval('local_evaluation')");
		REQUIRE_NO_FAIL(*calls);
		REQUIRE(CHECK_COLUMN(calls, 0, {11}));
	}
	con.Rollback();
}

TEST_CASE("Local column analysis retains parent join maps above independently trimmed inputs",
          "[cbo][cbo_column_locality]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE local_join_columns(x INTEGER,y INTEGER,z INTEGER); "
	                          "INSERT INTO local_join_columns VALUES (1,5,1),(1,6,1),(2,7,0),(NULL,8,1)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT l.x FROM (SELECT x,y FROM local_join_columns WHERE z>0) l "
	                  "JOIN (SELECT x,y FROM local_join_columns WHERE z>0) r ON l.x=r.x");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto head = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 100000);
	NativeRuleRegistry registry;
	RegisterNativeFilterRules(registry);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	REQUIRE(rules.ApplyRule(head, RuleId(1)) == NativeRuleResult::COMPLETED);
	REQUIRE(rules.GetCandidateRecords().size() == 1);
	auto selected = rules.GetCandidateRecords()[0].insertion.expression;
	auto join = memo.GetRepresentativeExpressionId(memo.GetChildGroups(selected)[0]);
	const auto &mapped = memo.GetOperatorSnapshot(join).GetOperator().Cast<LogicalComparisonJoin>();
	REQUIRE(mapped.left_projection_map.size() == 1);
	CHECK(mapped.left_projection_map[0].GetIndex() == 0);
	REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
	bool trimmed_input = false;
	for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
		auto id = GroupExpressionId(i);
		if (!memo.IsLogicalExpression(id)) {
			continue;
		}
		const auto &op = memo.GetOperatorSnapshot(id).GetOperator();
		if (op.type == LogicalOperatorType::LOGICAL_FILTER) {
			trimmed_input = trimmed_input || op.Cast<LogicalFilter>().projection_map.size() == 2;
		}
	}
	CHECK(trimmed_input);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto plan = memo.ExtractLogicalPlan(selected, *planner.binder, budget);
		auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
		REQUIRE_NO_FAIL(*actual);
		REQUIRE(CHECK_COLUMN(actual, 0, {1, 1, 1, 1}));
	}
	con.Rollback();
}

TEST_CASE("Local column trimming preserves a volatile input below a comma filter in a fixed graph",
          "[cbo][cbo_column_locality]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE local_barrier_a(k INTEGER); "
	                          "INSERT INTO local_barrier_a VALUES (1),(2),(NULL); "
	                          "CREATE TABLE local_barrier_b(k INTEGER); "
	                          "INSERT INTO local_barrier_b VALUES (1),(1),(2),(NULL); "
	                          "CREATE SEQUENCE local_barrier_seq"));
	con.BeginTransaction();
	PreparedStatementData data(StatementType::SELECT_STATEMENT);
	{
		Parser parser(*con.context);
		parser.ParseQuery("SELECT a.v,b.k FROM (SELECT k,nextval('local_barrier_seq') v FROM local_barrier_a) a,"
		                  "local_barrier_b b WHERE a.k=b.k");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Optimizer optimizer(*planner.binder, *con.context);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, 100000);
		NativeRuleRegistry registry;
		RegisterNativeFilterRules(registry);
		NativeRuleSearch rules(optimizer, memo, budget, registry);
		REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
		REQUIRE(rules.GetCandidateRecords().size() == 1);
		const auto &candidate = rules.GetCandidateRecords()[0];
		REQUIRE(candidate.rule == RuleId(1));
		REQUIRE(memo.ResolveGroup(candidate.target) == memo.ResolveGroup(root));
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider, false);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		auto result = engine.Optimize(root, required);
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(result.best);
		bool found = false;
		for (auto &cost : engine.GetOptimizationContext(result.best->context).cost_contexts) {
			if (cost->expression != candidate.insertion.expression || !cost->IsExecutable()) {
				continue;
			}
			auto fixed = NativePlanSelection::ExtractPhysicalTree(memo, root, *cost, provider, budget, *planner.binder);
			data.types = fixed->output_types;
			data.physical_plan = SealAndTranslate(*con.context, std::move(fixed));
			found = true;
			break;
		}
		REQUIRE(found);
	}
	REQUIRE(data.types == vector<LogicalType> {LogicalType::BIGINT, LogicalType::INTEGER});
	idx_t cross_products = 0;
	vector<reference<const PhysicalOperator>> pending {data.physical_plan->Root()};
	while (!pending.empty()) {
		const auto &op = pending.back().get();
		pending.pop_back();
		cross_products += op.type == PhysicalOperatorType::CROSS_PRODUCT;
		REQUIRE(op.type != PhysicalOperatorType::HASH_JOIN);
		REQUIRE(op.type != PhysicalOperatorType::NESTED_LOOP_JOIN);
		for (auto child : op.GetChildren()) {
			pending.emplace_back(child.get());
		}
	}
	REQUIRE(cross_products == 1);
	auto untouched = con.Query("SELECT nextval('local_barrier_seq')");
	REQUIRE_NO_FAIL(*untouched);
	REQUIRE(CHECK_COLUMN(untouched, 0, {1}));
	optional_ptr<const PhysicalOperator> root = data.physical_plan->Root();
	AggregateCandidateCollector collector(data);
	AggregateCandidateExecutor executor(*con.context);
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		REQUIRE(&data.physical_plan->Root() == root.get());
		executor.Initialize(collector);
		auto start = std::chrono::steady_clock::now();
		for (;;) {
			auto state = executor.ExecuteTask();
			if (IsTerminal(state)) {
				REQUIRE(state == QueryResultState::FINISHED);
				break;
			}
			REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
			if (state == QueryResultState::BLOCKED || state == QueryResultState::NO_TASKS_AVAILABLE) {
				executor.WaitForTask();
			}
		}
		executor.CancelTasks();
		const auto &rows = collector.sink_state->Cast<AggregateCandidateRows>().rows;
		REQUIRE(rows.size() == 3);
		idx_t ones = 0;
		for (const auto &row : rows) {
			REQUIRE(row.size() == 2);
			REQUIRE(row[0].type() == LogicalType::BIGINT);
			REQUIRE(row[1].type() == LogicalType::INTEGER);
			if (row[1] == Value::INTEGER(1)) {
				ones++;
				REQUIRE(row[0] == Value::BIGINT(repeat ? 5 : 2));
			} else {
				REQUIRE(row[1] == Value::INTEGER(2));
				REQUIRE(row[0] == Value::BIGINT(repeat ? 6 : 3));
			}
		}
		REQUIRE(ones == 2);
		executor.Reset();
	}
	auto calls = con.Query("SELECT nextval('local_barrier_seq')");
	REQUIRE_NO_FAIL(*calls);
	REQUIRE(CHECK_COLUMN(calls, 0, {8}));
	con.Rollback();
}

TEST_CASE("Relation filter matching factors independent grandchild alternatives and retains inferred constraints",
          "[cbo][cbo_filter_locality]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE local_filter_l(k INTEGER); INSERT INTO local_filter_l VALUES "
	                          "(1),(8),(9),(NULL); CREATE TABLE local_filter_r(k INTEGER); "
	                          "INSERT INTO local_filter_r VALUES (1),(8),(9),(NULL)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT l.k FROM (SELECT k FROM local_filter_l) l SEMI JOIN "
	                  "(SELECT k FROM local_filter_r WHERE k>=8) r ON l.k=r.k WHERE l.k<10");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	while (planner.plan->type != LogicalOperatorType::LOGICAL_FILTER) {
		REQUIRE(planner.plan->children.size() == 1);
		auto child = std::move(planner.plan->children[0]);
		planner.plan = std::move(child);
	}
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto head = memo.GetRepresentativeExpressionId(root);
	auto join = memo.GetRepresentativeExpressionId(memo.GetChildGroups(head)[0]);
	REQUIRE(memo.GetOperatorSnapshot(join).GetOperator().type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
	auto left = memo.GetChildGroups(join)[0];
	auto projection = memo.GetRepresentativeExpressionId(left);
	REQUIRE(memo.GetOperatorSnapshot(projection).GetOperator().type == LogicalOperatorType::LOGICAL_PROJECTION);
	for (idx_t i = 1; i <= 8; i++) {
		auto node = memo.GetOperatorSnapshot(projection).CopyOperatorWithoutChildren();
		auto value = node->expressions[0]->Copy();
		for (idx_t j = 0; j < i; j++) {
			value = BoundCastExpression::AddCastToType(*con.context, std::move(value), LogicalType::BIGINT);
			value = BoundCastExpression::AddCastToType(*con.context, std::move(value), LogicalType::INTEGER);
		}
		node->expressions[0] = std::move(value);
		node->children.push_back(memo.CopyRepresentativePlan(memo.GetChildGroups(projection)[0]));
		node->ResolveOperatorTypes();
		memo.InsertEquivalentExpression(left, NativeOperatorSnapshot::CaptureOperator(std::move(node)).snapshot,
		                                memo.GetChildGroups(projection));
	}
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, 100000);
	NativeRuleRegistry registry;
	RegisterNativeFilterRules(registry);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	REQUIRE(rules.ApplyRule(head, RuleId(0)) == NativeRuleResult::COMPLETED);
	idx_t generated = 0;
	for (auto &trigger : rules.GetRuleTriggers()) {
		generated += trigger.legal;
	}
	CHECK(generated == 1);
	REQUIRE_FALSE(rules.GetCandidateRecords().empty());
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	for (auto &candidate : rules.GetCandidateRecords()) {
		REQUIRE(memo.GetOperatorSnapshot(candidate.insertion.expression).GetOperator().type ==
		        LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
		auto left_group = memo.GetChildGroups(candidate.insertion.expression)[0];
		auto input = memo.ExtractLogicalPlan(left_group, *planner.binder, budget);
		auto input_rows = con.Query(make_uniq<LogicalPlanStatement>(std::move(input)));
		REQUIRE_NO_FAIL(*input_rows);
		REQUIRE(CHECK_COLUMN(input_rows, 0, {8, 9}));
		auto plan = memo.ExtractLogicalPlan(candidate.insertion.expression, *planner.binder, budget);
		auto rows = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
		REQUIRE_NO_FAIL(*rows);
		REQUIRE(CHECK_COLUMN(rows, 0, {8, 9}));
	}
	con.Rollback();
}

TEST_CASE("CBO join range filters follow projected scan bindings", "[cbo][cbo_filter_scan_binding]") {
	const auto project_left = GENERATE(false, true);
	const auto project_right = GENERATE(false, true);
	const auto disabled = GENERATE(false, true);
	CAPTURE(project_left, project_right, disabled);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE l AS SELECT i k, 42 v, 24 h FROM range(10) t(i); "
	                          "CREATE TABLE r AS SELECT i*15 k, 43 v, 34 h FROM range(2) t(i)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT l.k, r.k FROM l JOIN r ON l.k=r.k");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan->children[0]);
	REQUIRE(plan->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
	for (idx_t i = 0; i < 2; i++) {
		auto &scan = plan->children[i]->Cast<LogicalGet>();
		REQUIRE(scan.GetColumnIds().size() == 1);
		scan.AddColumnId(1);
		if (i ? project_right : project_left) {
			scan.AddColumnId(2);
			scan.projection_ids = {ProjectionIndex(1), ProjectionIndex(0)};
		}
	}
	plan->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, 100000);
	NativeRuleRegistry registry;
	RegisterNativeFilterRules(registry);
	NativeRulePolicy policy;
	if (disabled) {
		policy.disabled.insert(OptimizerType::STATISTICS_PROPAGATION);
	}
	NativeRuleSearch rules(optimizer, memo, budget, registry, policy);
	REQUIRE(rules.ApplyRule(memo.GetRepresentativeExpressionId(root), RuleId(0)) == NativeRuleResult::COMPLETED);
	bool filtered = false;
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	for (auto &candidate : rules.GetCandidateRecords()) {
		auto join = memo.ExtractLogicalPlan(candidate.insertion.expression, *planner.binder, budget);
		REQUIRE(join->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
		filtered |= join->children[1]->Cast<LogicalGet>().table_filters.HasFilters();
		auto rows = con.Query(make_uniq<LogicalPlanStatement>(std::move(join)));
		REQUIRE_NO_FAIL(*rows);
		REQUIRE(CHECK_COLUMN(rows, project_left ? 1 : 0, {0}));
		REQUIRE(CHECK_COLUMN(rows, project_right ? 3 : 2, {0}));
		REQUIRE(CHECK_COLUMN(rows, project_left ? 0 : 1, {42}));
		REQUIRE(CHECK_COLUMN(rows, project_right ? 2 : 3, {43}));
	}
	CHECK(filtered == !disabled);
	con.Rollback();
}

TEST_CASE(
    "Memo filter properties track equivalent alternatives and raw output mappings without publishing partial facts",
    "[cbo][cbo_filter_locality]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE memo_filter_properties(k INTEGER); "
	                          "INSERT INTO memo_filter_properties VALUES (1),(8),(9),(NULL); "
	                          "CREATE SEQUENCE memo_filter_volatile"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT k,42 AS b FROM memo_filter_properties WHERE k>=8");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto head = memo.GetRepresentativeExpressionId(root);
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, 100000);
	NativeFilterProperties properties(optimizer, memo, budget);
	auto original = memo.GetOriginalOutputBindings(root);
	BoundColumnRefExpression key(LogicalType::INTEGER, original[0]);
	vector<idx_t> before;
	auto dependency_start = budget.GetConsumedWork();
	REQUIRE(properties.AppendDependencyKey(root, before));
	const auto cold_dependency_work = budget.GetConsumedWork() - dependency_start;
	REQUIRE(cold_dependency_work > 4);
	vector<idx_t> cached_dependency;
	dependency_start = budget.GetConsumedWork();
	REQUIRE(properties.AppendDependencyKey(root, cached_dependency));
	CHECK(cached_dependency == before);
	CHECK(budget.GetConsumedWork() - dependency_start <= 4);
	Parser unrelated_parser(*con.context);
	unrelated_parser.ParseQuery("SELECT 117");
	Planner unrelated_planner(*con.context);
	unrelated_planner.CreatePlan(std::move(unrelated_parser.statements[0]));
	memo.InsertLogicalPlan(std::move(unrelated_planner.plan));
	vector<idx_t> unchanged_dependency;
	REQUIRE(properties.AppendDependencyKey(root, unchanged_dependency));
	CHECK(unchanged_dependency == before);
	for (auto mode : {SearchBudget::WorkScope::LimitMode::THROW, SearchBudget::WorkScope::LimitMode::STOP_SEARCH}) {
		NativeFilterProperties limited_keys(optimizer, memo, budget);
		vector<idx_t> prefix {91, 92};
		{
			SearchBudget::WorkScope scope(budget, 2, mode);
			if (mode == SearchBudget::WorkScope::LimitMode::THROW) {
				CHECK_THROWS_AS(limited_keys.AppendDependencyKey(root, prefix), SearchBudget::WorkLimitReached);
			} else {
				CHECK_FALSE(limited_keys.AppendDependencyKey(root, prefix));
			}
		}
		CHECK(prefix == vector<idx_t> {91, 92});
		REQUIRE(limited_keys.AppendDependencyKey(root, prefix));
		CHECK(prefix[0] == 91);
		CHECK(prefix[1] == 92);
	}
	{
		SearchBudget::WorkScope scope(budget, 1);
		CHECK_THROWS_AS(properties.IsRewriteSafe(root), SearchBudget::WorkLimitReached);
	}
	CHECK(properties.IsRewriteSafe(root));
	vector<unique_ptr<Expression>> filters;
	auto start = budget.GetConsumedWork();
	REQUIRE(properties.CollectGuaranteedFilters(root, key, filters));
	auto first = budget.GetConsumedWork() - start;
	REQUIRE(filters.size() == 1);
	CHECK(FilterCombiner::IsKeyConstraint(*filters[0], {key}));
	auto weaker =
	    ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_GREATERTHANOREQUALTO, Value::INTEGER(7));
	auto stronger =
	    ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_GREATERTHANOREQUALTO, Value::INTEGER(9));
	CHECK(properties.IsFilterImplied(root, *weaker->ToExpression(key)));
	CHECK_FALSE(properties.IsFilterImplied(root, *stronger->ToExpression(key)));
	for (auto mode : {SearchBudget::WorkScope::LimitMode::THROW, SearchBudget::WorkScope::LimitMode::STOP_SEARCH}) {
		SearchBudget::WorkScope scope(budget, 16, mode);
		CHECK(properties.IsFilterImplied(root, *weaker->ToExpression(key)));
		CHECK_FALSE(properties.IsFilterImplied(root, *stronger->ToExpression(key)));
	}

	filters.clear();
	start = budget.GetConsumedWork();
	REQUIRE(properties.CollectGuaranteedFilters(root, key, filters));
	CHECK(budget.GetConsumedWork() - start < first);
	REQUIRE(filters.size() == 1);
	auto alternative = memo.GetOperatorSnapshot(head).CopyOperatorWithoutChildren();
	auto &projection = alternative->Cast<LogicalProjection>();
	projection.table_index = planner.binder->GenerateTableIndex();
	std::swap(projection.expressions[0], projection.expressions[1]);
	alternative->children.push_back(memo.CopyRepresentativePlan(memo.GetChildGroups(head)[0]));
	alternative->ResolveOperatorTypes();
	auto alternate = memo.InsertGroupExpression(
	    NativeOperatorSnapshot::CaptureOperator(std::move(alternative)).snapshot, memo.GetChildGroups(head));
	auto alias = memo.GetOriginalOutputBindings(alternate.group);
	memo.MergeGroups(root, alternate.group, {1, 0});
	vector<idx_t> after;
	REQUIRE(properties.AppendDependencyKey(root, after));
	CHECK(before != after);
	CHECK(properties.IsRewriteSafe(root));
	BoundColumnRefExpression alias_key(LogicalType::INTEGER, alias[1]);
	filters.clear();
	REQUIRE(properties.CollectGuaranteedFilters(alternate.group, alias_key, filters));
	REQUIRE(filters.size() == 1);
	CHECK(FilterCombiner::IsKeyConstraint(*filters[0], {alias_key}));
	BoundColumnRefExpression constant_key(LogicalType::INTEGER, alias[0]);
	filters.clear();
	REQUIRE(properties.CollectGuaranteedFilters(alternate.group, constant_key, filters));
	CHECK(filters.empty());
	NativeFilterProperties retry(optimizer, memo, budget);
	{
		SearchBudget::WorkScope scope(budget, 3);
		CHECK_THROWS_AS(retry.CollectGuaranteedFilters(root, key, filters), SearchBudget::WorkLimitReached);
	}
	CHECK(filters.empty());
	REQUIRE(retry.CollectGuaranteedFilters(root, key, filters));
	REQUIRE(filters.size() == 1);
	CHECK(FilterCombiner::IsKeyConstraint(*filters[0], {key}));
	NativeFilterProperties stopped(optimizer, memo, budget);
	filters.clear();
	{
		SearchBudget::WorkScope scope(budget, 3, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		CHECK_FALSE(stopped.CollectGuaranteedFilters(root, key, filters));
		CHECK(filters.empty());
	}
	REQUIRE(stopped.CollectGuaranteedFilters(root, key, filters));
	REQUIRE(filters.size() == 1);
	NativeFilterProperties stopped_safe(optimizer, memo, budget);
	{
		SearchBudget::WorkScope scope(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		CHECK_FALSE(stopped_safe.IsRewriteSafe(root));
	}
	CHECK(stopped_safe.IsRewriteSafe(root));
	CHECK_THROWS_WITH(
	    retry.CollectGuaranteedFilters(root, BoundColumnRefExpression(LogicalType::BIGINT, original[0]), filters),
	    Catch::Contains("incompatible group column type"));
	Parser volatile_parser(*con.context);
	volatile_parser.ParseQuery("SELECT nextval('memo_filter_volatile') FROM memo_filter_properties");
	Planner volatile_planner(*con.context);
	volatile_planner.CreatePlan(std::move(volatile_parser.statements[0]));
	Memo volatile_memo;
	auto volatile_root = volatile_memo.InsertLogicalPlan(std::move(volatile_planner.plan));
	Optimizer volatile_optimizer(*volatile_planner.binder, *con.context);
	NativeFilterProperties volatile_properties(volatile_optimizer, volatile_memo, budget);
	CHECK_FALSE(volatile_properties.IsRewriteSafe(volatile_root));
	con.Rollback();
}

TEST_CASE("CBO aggregate filter regions retain both input predicates and extractable filters",
          "[cbo][cbo_filter_locality][cbo_aggregate_filter_region]") {
	const auto shape = GENERATE(0, 1, 2, 3, 4, 5);
	const bool at_projection = GENERATE(false, true);
	const vector<string> queries {"SELECT sum(k), max(k) FROM agg_region",
	                              "SELECT sum(k) FILTER (WHERE k>1), max(k) FROM agg_region",
	                              "SELECT sum(k), max(k) FILTER (WHERE k>1) FROM agg_region",
	                              "SELECT k, max(k) FILTER (WHERE k>1) FROM agg_region GROUP BY k",
	                              "SELECT sum(k) FILTER (WHERE k>1), max(k) FILTER (WHERE k>1) FROM agg_region",
	                              "SELECT sum(k), max(k) FROM agg_region WHERE k>1"};
	CAPTURE(queries[shape], at_projection);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE agg_region(k INTEGER); INSERT INTO agg_region VALUES (1),(2),(NULL)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(queries[shape]);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto group = memo.InsertLogicalPlan(std::move(planner.plan));
	auto expression = memo.GetRepresentativeExpressionId(group);
	while (!at_projection && memo.GetOperatorSnapshot(expression).GetOperator().type !=
	                             LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		REQUIRE(memo.GetChildGroups(expression).size() == 1);
		expression = memo.GetRepresentativeExpressionId(memo.GetChildGroups(expression)[0]);
	}
	SearchBudget budget(*con.context, 100000);
	NativeRuleRegistry registry;
	RegisterNativeFilterRules(registry);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.ApplyRule(expression, RuleId(0)) == NativeRuleResult::COMPLETED);
	REQUIRE(search.GetRuleTriggers().size() == 1);
	const bool rewrite = shape == 4 || (shape == 5 && !at_projection);
	CHECK(search.GetRuleTriggers().front().legal == rewrite);
	CHECK(search.GetCandidateRecords().empty() == !rewrite);
	con.Rollback();
}

TEST_CASE("CBO filter safety resumes both join inputs one work unit at a time",
          "[cbo][cbo_filter_locality][cbo_safety_resume]") {
	const auto mode =
	    GENERATE(SearchBudget::WorkScope::LimitMode::STOP_SEARCH, SearchBudget::WorkScope::LimitMode::THROW);
	const bool unsafe = GENERATE(false, true);
	const bool literals = GENERATE(false, true);
	CAPTURE(literals, unsafe);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE safety_input(k INTEGER); CREATE SEQUENCE safety_seq"));
	con.BeginTransaction();
	idx_t expected = 0;
	for (bool sliced : {false, true}) {
		Parser parser(*con.context);
		if (literals) {
			parser.ParseQuery("SELECT k FROM safety_input WHERE k IN (1,2,3,4,5,6)");
		} else {
			string value = unsafe ? "nextval('safety_seq')" : "k+1";
			parser.ParseQuery("SELECT a.k,b.v FROM (SELECT k FROM safety_input WHERE k>0) a JOIN "
			                  "(SELECT k," +
			                  value + " AS v FROM safety_input) b ON a.k=b.k");
		}
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Optimizer optimizer(*planner.binder, *con.context);
		if (literals) {
			InClauseRewriter rewrite(*con.context, optimizer, InClauseRewriter::BuildInput::VALUES);
			planner.plan = rewrite.Rewrite(std::move(planner.plan));
			planner.plan->ResolveOperatorTypes();
			auto &join = *planner.plan->children.at(0)->children.at(0);
			REQUIRE(join.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
			REQUIRE(join.children.at(1)->type == LogicalOperatorType::LOGICAL_EXPRESSION_GET);
			if (unsafe) {
				Parser scalar(*con.context);
				scalar.ParseQuery("SELECT nextval('safety_seq')::INTEGER");
				Planner source(*con.context);
				source.CreatePlan(std::move(scalar.statements[0]));
				auto &values = join.children[1]->Cast<LogicalExpressionGet>().expressions;
				REQUIRE(values.size() == 6);
				values.back()[0] = std::move(source.plan->expressions.at(0));
				REQUIRE(values.back()[0]->IsVolatile());
			}
		}
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, 10000);
		NativeFilterProperties properties(optimizer, memo, budget);
		if (!sliced) {
			REQUIRE(properties.IsRewriteSafe(root) == !unsafe);
			expected = budget.GetConsumedWork();
			REQUIRE(expected > 10);
			continue;
		}
		idx_t pauses = 0;
		while (pauses < expected) {
			SearchBudget::WorkScope scope(budget, 1, mode);
			try {
				auto safe = properties.IsRewriteSafe(root);
				if (!scope.IsSearchStopped()) {
					REQUIRE(safe == !unsafe);
					break;
				}
				REQUIRE_FALSE(safe);
			} catch (const SearchBudget::WorkLimitReached &) {
				REQUIRE(mode == SearchBudget::WorkScope::LimitMode::THROW);
			}
			pauses++;
		}
		CHECK(pauses == expected - 1);
		CHECK(budget.GetConsumedWork() == expected);
		CHECK(properties.IsRewriteSafe(root) == !unsafe);
		CHECK(budget.GetConsumedWork() == expected + 1);
	}
	con.Rollback();
}

TEST_CASE("CBO filter regions resume local safety checks and share completed results across stages",
          "[cbo][cbo_filter_locality][cbo_safety_resume]") {
	const auto mode =
	    GENERATE(SearchBudget::WorkScope::LimitMode::STOP_SEARCH, SearchBudget::WorkScope::LimitMode::THROW);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	string sql = "SELECT 0";
	for (idx_t i = 1; i < 64; i++) {
		sql += ", " + to_string(i);
	}
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto head = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 10000);
	NativeFilterProperties properties(optimizer, memo, budget);
	{
		SearchBudget::WorkScope scope(budget, 16, mode);
		if (mode == SearchBudget::WorkScope::LimitMode::THROW) {
			CHECK_THROWS_AS(properties.IsRewriteSafe(root), SearchBudget::WorkLimitReached);
		} else {
			CHECK_FALSE(properties.IsRewriteSafe(root));
			CHECK(scope.IsSearchStopped());
		}
	}
	auto start = budget.GetConsumedWork(SearchWork::GENERATE);
	REQUIRE(properties.IsRewriteSafe(root));
	// Resume with 50 projection expressions and two visits for the dummy scan.
	CHECK(budget.GetConsumedWork(SearchWork::GENERATE) - start == 52);
	NativeRuleRegistry registry;
	RegisterNativeFilterRules(registry);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	for (idx_t stage = 0; stage < 2; stage++) {
		search.GetMemoSearch().Prepare(stage);
		start = budget.GetConsumedWork(SearchWork::GENERATE);
		REQUIRE(search.ApplyRule(head, RuleId(0)) == NativeRuleResult::COMPLETED);
		// The projection and dummy scan still need a region visit in each stage.
		CHECK(budget.GetConsumedWork(SearchWork::GENERATE) - start == 2);
		REQUIRE(search.GetRuleTriggers().size() == stage + 1);
		CHECK_FALSE(search.GetRuleTriggers().back().legal);
	}
	con.Rollback();
}

TEST_CASE("CBO local rewrite safety resumes before a late parameter without caching a partial verdict",
          "[cbo][cbo_filter_locality][cbo_safety_resume]") {
	const bool parameter = GENERATE(false, true);
	const bool order = GENERATE(false, true);
	CAPTURE(parameter, order);
	vector<unique_ptr<Expression>> expressions;
	for (idx_t i = 0; i < 32; i++) {
		expressions.push_back(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
	}
	if (parameter) {
		expressions.push_back(make_uniq<BoundParameterExpression>(Identifier("p")));
	}
	unique_ptr<LogicalOperator> op;
	if (order) {
		vector<BoundOrderByNode> orders;
		for (auto &expression : expressions) {
			orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST, std::move(expression));
		}
		op = make_uniq<LogicalOrder>(std::move(orders));
	} else {
		op = make_uniq<LogicalFilter>();
		op->expressions = std::move(expressions);
	}
	op->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	op->ResolveOperatorTypes();
	auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(op));
	auto &snapshot = *captured.snapshot;
	for (idx_t i = 0; i < 32; i++) {
		idx_t visits = 0;
		bool safe = snapshot.IsLocalRewriteSafe([&]() { return visits++ == 0; });
		bool done = !parameter && i == 31;
		REQUIRE(safe == done);
		REQUIRE(visits == (done ? 1 : 2));
	}
	idx_t remaining = 0;
	auto check = [&]() {
		remaining++;
		return true;
	};
	CHECK(snapshot.IsLocalRewriteSafe(check) == !parameter);
	CHECK(snapshot.IsLocalRewriteSafe(check) == !parameter);
	CHECK(remaining == (parameter ? 1 : 0));
}

TEST_CASE("CBO local rewrite safety retains a parameter barrier on repeated reads", "[cbo][cbo_filter_locality]") {
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(1)));
	expressions.push_back(make_uniq<BoundParameterExpression>(Identifier("p")));
	auto project = make_uniq<LogicalProjection>(TableIndex(1), std::move(expressions));
	project->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	project->ResolveOperatorTypes();
	auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(project));
	idx_t visits = 0;
	auto check = [&]() {
		visits++;
		return true;
	};
	CHECK_FALSE(captured.snapshot->IsLocalRewriteSafe(check));
	CHECK(visits == 2);
	CHECK_FALSE(captured.snapshot->IsLocalRewriteSafe(check));
	CHECK(visits == 2);
}

TEST_CASE("Local column lifetime closure covers full native projection maps on every binding",
          "[cbo][cbo_lifetime_closure]") {
	const auto sql =
	    GENERATE("SELECT k FROM lifetime_l WHERE v>0", "SELECT count(*) FROM lifetime_l WHERE v>0",
	             "SELECT q.k FROM (SELECT v,k FROM lifetime_l WHERE v>0) q WHERE q.v<7",
	             "SELECT l.k,r.v FROM lifetime_l l LEFT JOIN lifetime_r r ON l.v=r.k WHERE l.k>0",
	             "SELECT l.v FROM lifetime_l l SEMI JOIN lifetime_r r ON l.k=r.k",
	             "SELECT l.v,r.k FROM lifetime_l l JOIN lifetime_r r ON l.k=r.k WHERE r.v>0",
	             "SELECT sum(l.v) FROM lifetime_l l JOIN lifetime_r r ON l.k=r.k",
	             "SELECT k FROM (SELECT k,v FROM lifetime_l UNION ALL SELECT k,v FROM lifetime_r) q WHERE v>0",
	             "SELECT s COLLATE NOCASE FROM lifetime_l WHERE v>0");
	INFO(sql);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE lifetime_l(k INTEGER, v INTEGER, s VARCHAR); "
	                          "CREATE TABLE lifetime_r(k INTEGER, v INTEGER)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, 1000000);
	NativeRuleRegistry registry;
	RegisterNativeFilterRules(registry);
	NativeRuleSearch local(optimizer, memo, budget, registry);
	REQUIRE(local.Explore(root) == SchedulerResult::COMPLETED);
	const auto version = memo.GetVersion();
	const auto members = memo.GetExpressionCount();

	// Expand through projections, aggregates and sets that the production rule treats as opaque.
	idx_t checked = 0;
	NativeRuleRegistry oracle;
	NativeRuleDefinition full;
	full.name = "test_full_native_column_lifetime";
	full.legal = [](const MemoBinding &, NativeRuleContext &) {
		return true;
	};
	full.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	full.pattern = MemoPattern::CreateFilterRegionPattern();
	full.root_types = {LogicalOperatorType::LOGICAL_PROJECTION, LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY};
	full.generate = [&](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		auto fragment =
		    NativeRuleFragment::CopyBinding(context.memo, binding, context.budget, context.optimizer.binder);
		REQUIRE(fragment);
		auto &plan = *fragment->GetPlan();
		ColumnLifetimeAnalyzer analyzer(context.optimizer, plan, true, true);
		analyzer.VisitOperator(plan);
		plan.ResolveOperatorTypes();
		auto candidate = fragment->CreateCandidatePlan();
		REQUIRE(candidate);
		checked++;
		emit.EmitPlanCandidate(std::move(*candidate), fragment->GetOutputMapping());
	};
	oracle.RegisterRule(std::move(full));
	NativeRuleSearch reference(optimizer, memo, budget, oracle);
	REQUIRE(reference.Explore(root) == SchedulerResult::COMPLETED);
	REQUIRE(checked > 0);
	CHECK(memo.GetExpressionCount() == members);
	CHECK(memo.GetVersion() == version);
	con.Rollback();
}

TEST_CASE("Local filter closure retains the native full region transformations on small candidate spaces",
          "[cbo][cbo_filter_locality]") {
	const auto sql =
	    GENERATE("SELECT l.k FROM (SELECT k FROM closure_l) l SEMI JOIN "
	             "(SELECT k FROM closure_r WHERE k>=8) r ON l.k=r.k WHERE l.k<10",
	             "SELECT k FROM closure_l WHERE k>=8 INTERSECT ALL SELECT k FROM closure_r",
	             "SELECT k FROM (SELECT k FROM closure_l EXCEPT ALL SELECT k FROM closure_r WHERE k<8) q WHERE k<10",
	             "SELECT l.k FROM closure_l l JOIN closure_r r ON l.k=r.k WHERE l.k>=8 AND r.k<10",
	             "SELECT k FROM (SELECT k FROM closure_l WHERE k>=8 UNION ALL SELECT k FROM closure_r) q WHERE k<10",
	             "SELECT * FROM (SELECT s COLLATE NOCASE s FROM closure_s INTERSECT ALL SELECT 'A' COLLATE NOCASE) t "
	             "WHERE s='a'",
	             "SELECT k FROM (SELECT k FROM closure_l WHERE k<10) q WHERE k<20");
	INFO(sql);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE closure_l(k INTEGER); INSERT INTO closure_l VALUES "
	                          "(1),(8),(8),(9),(NULL); CREATE TABLE closure_r(k INTEGER); "
	                          "INSERT INTO closure_r VALUES (1),(8),(9),(NULL); CREATE TABLE closure_s(s VARCHAR); "
	                          "INSERT INTO closure_s VALUES ('a'),('bad'),(NULL)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, 1000000);
	NativeRuleRegistry registry;
	RegisterNativeFilterRules(registry);
	NativeRuleSearch local(optimizer, memo, budget, registry);
	REQUIRE(local.Explore(root) == SchedulerResult::COMPLETED);
	const auto closed_version = memo.GetVersion();
	NativeRuleRegistry oracle;
	NativeRuleDefinition full;
	full.name = "test_full_native_filter_closure";
	full.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	full.pattern = MemoPattern::CreateFilterRegionPattern();
	full.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		vector<reference<const MemoBinding>> pending {binding};
		while (!pending.empty()) {
			auto &node = pending.back().get();
			pending.pop_back();
			if (!node.expression.IsValid()) {
				return false;
			}
			auto &op = context.memo.GetOperatorSnapshot(node.expression).GetOperator();
			if (op.HasVolatileExpressions() || op.HasSideEffects()) {
				return false;
			}
			for (auto &child : node.children) {
				pending.push_back(child);
			}
		}
		return true;
	};
	full.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		auto fragment = NativeRuleFragment::CopyBinding(context.memo, binding, context.budget, context.optimizer.binder,
		                                                64, 64, true);
		if (!fragment) {
			return;
		}
		vector<pair<optional_ptr<LogicalOperator>, unique_ptr<TableFilterSet>>> scans;
		vector<optional_ptr<LogicalOperator>> leaves;
		idx_t original_cross = 0;
		vector<reference<LogicalOperator>> pending {*fragment->GetPlan()};
		while (!pending.empty()) {
			auto &op = pending.back().get();
			pending.pop_back();
			original_cross += op.type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT;
			for (auto &child : op.children) {
				pending.push_back(*child);
			}
			if (op.children.empty()) {
				leaves.emplace_back(op);
			}
			if (op.type == LogicalOperatorType::LOGICAL_GET) {
				scans.emplace_back(op, op.Cast<LogicalGet>().table_filters.Copy());
			}
		}
		FilterPullup pullup(context.optimizer.context);
		fragment->GetPlan() = pullup.Rewrite(std::move(fragment->GetPlan()));
		FilterPushdown pushdown(context.optimizer, FilterPushdown::ProjectionMode::PRESERVE_COMPUTED_EXPRESSIONS);
		fragment->GetPlan() = pushdown.Rewrite(std::move(fragment->GetPlan()));
		bool changed = false;
		idx_t remaining_cross = 0;
		idx_t remaining_leaves = 0;
		pending = {*fragment->GetPlan()};
		while (!pending.empty()) {
			auto &op = pending.back().get();
			pending.pop_back();
			remaining_cross += op.type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT;
			for (auto &child : op.children) {
				pending.push_back(*child);
			}
			if (!op.children.empty()) {
				continue;
			}
			bool retained = false;
			for (auto &leaf : leaves) {
				retained = retained || leaf.get() == &op;
			}
			if (!retained) {
				return;
			}
			remaining_leaves++;
			for (auto &scan : scans) {
				if (scan.first.get() == &op) {
					changed = changed || !op.Cast<LogicalGet>().table_filters.Equals(*scan.second);
				}
			}
		}
		if (remaining_leaves != leaves.size() || (!changed && original_cross == remaining_cross)) {
			return;
		}
		fragment->GetPlan()->ResolveOperatorTypes();
		auto candidate = fragment->CreateCandidatePlan();
		if (candidate) {
			emit.EmitPlanCandidate(std::move(*candidate), fragment->GetOutputMapping());
		}
	};
	oracle.RegisterRule(std::move(full));
	NativeRuleSearch reference(optimizer, memo, budget, oracle);
	REQUIRE(reference.Explore(root) == SchedulerResult::COMPLETED);
	CHECK(memo.GetVersion() == closed_version);
	con.Rollback();
}

TEST_CASE("A locally inferred filter candidate replays its fixed native physical graph after Memo destruction",
          "[cbo][cbo_filter_locality]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE fixed_filter_l(k INTEGER); "
	                          "INSERT INTO fixed_filter_l VALUES (1),(8),(8),(9),(NULL); "
	                          "CREATE TABLE fixed_filter_r(k INTEGER); "
	                          "INSERT INTO fixed_filter_r VALUES (1),(8),(9),(NULL)"));
	con.BeginTransaction();
	PreparedStatementData data(StatementType::SELECT_STATEMENT);
	{
		Parser parser(*con.context);
		parser.ParseQuery("SELECT l.k FROM (SELECT k FROM fixed_filter_l) l SEMI JOIN "
		                  "(SELECT k FROM fixed_filter_r WHERE k>=8) r ON l.k=r.k WHERE l.k<10");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		while (planner.plan->type != LogicalOperatorType::LOGICAL_FILTER) {
			REQUIRE(planner.plan->children.size() == 1);
			auto child = std::move(planner.plan->children[0]);
			planner.plan = std::move(child);
		}
		Optimizer optimizer(*planner.binder, *con.context);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, 100000);
		NativeRuleRegistry registry;
		RegisterNativeFilterRules(registry);
		NativeRuleSearch rules(optimizer, memo, budget, registry);
		REQUIRE(rules.ApplyRule(memo.GetRepresentativeExpressionId(root), RuleId(0)) == NativeRuleResult::COMPLETED);
		REQUIRE(rules.GetCandidateRecords().size() == 1);
		auto candidate = rules.GetCandidateRecords()[0].insertion.expression;
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider, false);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		auto result = engine.Optimize(root, required);
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(result.best);
		bool found = false;
		for (auto &cost : engine.GetOptimizationContext(result.best->context).cost_contexts) {
			if (cost->expression != candidate || !cost->IsExecutable()) {
				continue;
			}
			auto fixed = NativePlanSelection::ExtractPhysicalTree(memo, root, *cost, provider, budget, *planner.binder);
			data.types = fixed->output_types;
			data.physical_plan = SealAndTranslate(*con.context, std::move(fixed));
			found = true;
			break;
		}
		REQUIRE(found);
	}
	REQUIRE(data.types == vector<LogicalType> {LogicalType::INTEGER});
	optional_ptr<const PhysicalOperator> root = data.physical_plan->Root();
	AggregateCandidateCollector collector(data);
	AggregateCandidateExecutor executor(*con.context);
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		REQUIRE(&data.physical_plan->Root() == root.get());
		executor.Initialize(collector);
		auto start = std::chrono::steady_clock::now();
		for (;;) {
			auto state = executor.ExecuteTask();
			if (IsTerminal(state)) {
				REQUIRE(state == QueryResultState::FINISHED);
				break;
			}
			REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
			if (state == QueryResultState::BLOCKED || state == QueryResultState::NO_TASKS_AVAILABLE) {
				executor.WaitForTask();
			}
		}
		executor.CancelTasks();
		const auto &rows = collector.sink_state->Cast<AggregateCandidateRows>().rows;
		REQUIRE(rows.size() == 3);
		idx_t eights = 0;
		idx_t nines = 0;
		for (auto &row : rows) {
			REQUIRE(row.size() == 1);
			REQUIRE(row[0].type() == LogicalType::INTEGER);
			eights += row[0] == Value::INTEGER(8);
			nines += row[0] == Value::INTEGER(9);
		}
		CHECK(eights == 2);
		CHECK(nines == 1);
	}
	con.Rollback();
}

namespace {
bool SlicedFilterLookup(NativeFilterProperties &properties, GroupId group, const Expression &filter,
                        SearchBudget &budget, bool hint) {
	for (idx_t i = 0; i < 128; i++) {
		SearchBudget::WorkScope scope(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		auto found =
		    hint ? properties.HasAppliedOptionalFilter(group, filter) : properties.IsFilterImplied(group, filter);
		if (!scope.IsSearchStopped()) {
			return found;
		}
		REQUIRE_FALSE(found);
	}
	FAIL("Filter lookup did not finish");
	return false;
}
} // namespace

TEST_CASE("Memo optional input hints remain available without becoming guaranteed row predicates",
          "[cbo][cbo_filter_locality]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE input_hints(k INTEGER); INSERT INTO input_hints VALUES (1),(8),(9)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT k FROM input_hints");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
	auto &input = planner.plan->children[0];
	BoundColumnRefExpression input_key(LogicalType::INTEGER, input->GetColumnBindings()[0]);
	auto comparison =
	    ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_GREATERTHANOREQUALTO, Value::INTEGER(8));
	ExpressionFilter hint(CreateOptionalFilterExpression(comparison->expr->Copy(), LogicalType::INTEGER));
	auto filter = make_uniq<LogicalFilter>(hint.ToExpression(input_key));
	filter->children.push_back(std::move(input));
	input = std::move(filter);
	planner.plan->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, 100000);
	NativeFilterProperties properties(optimizer, memo, budget);
	BoundColumnRefExpression key(LogicalType::INTEGER, memo.GetOriginalOutputBindings(root)[0]);
	auto mapped_hint = hint.ToExpression(key);
	CHECK(SlicedFilterLookup(properties, root, *mapped_hint, budget, true));
	CHECK_FALSE(properties.IsFilterImplied(root, *mapped_hint));
	vector<unique_ptr<Expression>> constraints;
	REQUIRE(properties.CollectGuaranteedFilters(root, key, constraints));
	CHECK(constraints.empty());
	auto root_expression = memo.GetRepresentativeExpressionId(root);
	auto filter_expression = memo.GetRepresentativeExpressionId(memo.GetChildGroups(root_expression)[0]);
	auto scan = memo.GetChildGroups(filter_expression)[0];
	CHECK_FALSE(properties.HasAppliedOptionalFilter(scan, *hint.ToExpression(input_key)));
	auto other_comparison =
	    ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_GREATERTHANOREQUALTO, Value::INTEGER(9));
	ExpressionFilter other_hint(CreateOptionalFilterExpression(other_comparison->expr->Copy(), LogicalType::INTEGER));
	CHECK_FALSE(SlicedFilterLookup(properties, root, *other_hint.ToExpression(key), budget, true));
	auto native_plan = memo.ExtractLogicalPlan(root, *planner.binder, budget);
	FilterPushdown pushdown(optimizer);
	native_plan = pushdown.Rewrite(std::move(native_plan));
	native_plan->ResolveOperatorTypes();
	Memo scanned;
	auto scanned_root = scanned.InsertLogicalPlan(std::move(native_plan));
	NativeFilterProperties scanned_properties(optimizer, scanned, budget);
	BoundColumnRefExpression scanned_key(LogicalType::INTEGER, scanned.GetOriginalOutputBindings(scanned_root)[0]);
	CHECK(scanned_properties.HasAppliedOptionalFilter(scanned_root, *hint.ToExpression(scanned_key)));
	REQUIRE(scanned_properties.CollectGuaranteedFilters(scanned_root, scanned_key, constraints));
	CHECK(constraints.empty());
	con.Rollback();
}

TEST_CASE("Native projection filter splitting reaches a fixed point while preserving guarded computations",
          "[cbo][cbo_filter_locality][filter_pushdown]") {
	const bool guarded = GENERATE(false, true);
	CAPTURE(guarded);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE split_input(k INTEGER,s VARCHAR); INSERT INTO split_input VALUES "
	                          "(1,'bad'),(2,'20'),(2,'30'),(NULL,'bad')"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(guarded ? "SELECT * FROM (SELECT k::BIGINT k,CAST(s AS INTEGER) x FROM split_input) q WHERE k>=2"
	                          : "SELECT * FROM (SELECT k::BIGINT k,s x FROM split_input) q WHERE k>=2");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Optimizer optimizer(*planner.binder, *con.context);
	auto plan = std::move(planner.plan);
	auto projections = [](const LogicalOperator &root) {
		idx_t count = 0;
		vector<reference<const LogicalOperator>> pending {root};
		while (!pending.empty()) {
			auto &op = pending.back().get();
			pending.pop_back();
			count += op.type == LogicalOperatorType::LOGICAL_PROJECTION;
			for (auto &child : op.children) {
				pending.push_back(*child);
			}
		}
		return count;
	};
	const auto expected_projections = projections(*plan) + (guarded ? 1 : 0);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	for (idx_t round = 0; round < 3; round++) {
		CAPTURE(round);
		FilterPushdown pushdown(optimizer, FilterPushdown::ProjectionMode::PRESERVE_COMPUTED_EXPRESSIONS);
		plan = pushdown.Rewrite(std::move(plan));
		plan->ResolveOperatorTypes();
		CHECK(projections(*plan) == expected_projections);
		auto exported = plan->Copy(*con.context);
		exported->ResolveOperatorTypes();
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(exported)));
		CheckCommonAggregateRows(*result, {{Value::BIGINT(2), guarded ? Value::INTEGER(20) : Value("20")},
		                                   {Value::BIGINT(2), guarded ? Value::INTEGER(30) : Value("30")}});
	}
	con.Rollback();
}

TEST_CASE("Range partitions follow deep projection chains and check the final filter", "[cbo][cbo_partition_binding]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; CREATE TABLE partition_keys AS SELECT i::INTEGER k FROM range(5000000) t(i)"));
	con.BeginTransaction();
	for (bool volatile_filter : {false, true}) {
		CAPTURE(volatile_filter);
		string query = "SELECT k FROM partition_keys";
		if (volatile_filter) {
			query += " WHERE random()>0";
		}
		for (idx_t i = 0; i < 64; i++) {
			query = "SELECT k FROM (" + query + ") t";
		}
		Parser parser(*con.context);
		parser.ParseQuery(query + " ORDER BY k");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		planner.plan->ResolveOperatorTypes();
		Optimizer optimizer(*planner.binder, *con.context);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, 100000);
		NativeRuleRegistry registry;
		RegisterNativePartitionedExecutionRules(registry);
		NativeRuleSearch rules(optimizer, memo, budget, registry);
		auto status = SchedulerResult::BUDGET_EXHAUSTED;
		for (idx_t i = 0; i < 1000 && status != SchedulerResult::COMPLETED; i++) {
			const auto before = budget.GetConsumedWork();
			SearchBudget::WorkScope scope(budget, 16, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			status = rules.Explore(root);
			REQUIRE(budget.GetConsumedWork() - before <= 16);
		}
		REQUIRE(status == SchedulerResult::COMPLETED);
		CHECK(rules.GetCandidateRecords().empty() == volatile_filter);
	}
	con.Rollback();
}

TEST_CASE("Range partition bindings follow native input tracing before enumerating unsupported regions",
          "[cbo][cbo_partition_binding]") {
	const auto shape = GENERATE(idx_t(0), idx_t(1), idx_t(2), idx_t(3), idx_t(4), idx_t(5));
	const vector<string> queries {
	    "SELECT a.k,count(*) FROM partition_bind_a a,partition_bind_b b GROUP BY a.k",
	    "SELECT a.k,count(*) FROM partition_bind_a a JOIN partition_bind_b b ON a.k=b.k GROUP BY a.k",
	    "SELECT k,count(*) FROM (SELECT k FROM partition_bind_a UNION ALL SELECT k FROM partition_bind_b) q GROUP BY k",
	    "SELECT k,count(*) FROM (SELECT k,sum(v) FROM partition_bind_a GROUP BY k) q GROUP BY k",
	    "SELECT k,count(*) FROM (SELECT 1 k) q GROUP BY k",
	    "SELECT k,count(*) FROM (SELECT k FROM partition_bind_a WHERE v>0) q GROUP BY k"};
	CAPTURE(shape, queries[shape]);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE partition_bind_a(k INTEGER,v INTEGER); "
	                          "INSERT INTO partition_bind_a VALUES(1,10),(2,20),(3,30); "
	                          "CREATE TABLE partition_bind_b(k INTEGER); INSERT INTO partition_bind_b VALUES(1),(2)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(queries[shape]);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	while (planner.plan->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		REQUIRE(planner.plan->children.size() == 1);
		auto child = std::move(planner.plan->children[0]);
		planner.plan = std::move(child);
	}
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	const auto expression = memo.GetRepresentativeExpressionId(root);
	const auto before = memo.GetExpressionCount();
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, 100000);
	NativeRuleRegistry registry;
	RegisterNativePartitionedExecutionRules(registry);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	REQUIRE(rules.ApplyRule(expression, RuleId(1)) == NativeRuleResult::COMPLETED);
	CHECK(rules.GetRuleTriggers().size() == (shape == 5 ? 1 : 0));
	CHECK(rules.GetCandidateRecords().empty());
	CHECK(memo.GetExpressionCount() == before);
	con.Rollback();
}

TEST_CASE("Memo read-only property fragments survive unrelated inserts while new facts are derived",
          "[cbo][cbo_filter_locality][cbo_filter_fragment_lifetime]") {
	const bool stop = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE fragment_lifetime(k INTEGER CHECK(k>=9)); "
	                          "INSERT INTO fragment_lifetime VALUES (9),(10),(NULL)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT k FROM fragment_lifetime WHERE k>=8");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto head = memo.GetRepresentativeExpressionId(root);
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, 100000);
	NativeFilterProperties properties(optimizer, memo, budget);
	BoundColumnRefExpression key(LogicalType::INTEGER, memo.GetOriginalOutputBindings(root)[0]);
	auto weak =
	    ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_GREATERTHANOREQUALTO, Value::INTEGER(7));
	auto strong =
	    ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_GREATERTHANOREQUALTO, Value::INTEGER(9));
	auto beyond =
	    ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_GREATERTHANOREQUALTO, Value::INTEGER(11));
	REQUIRE(properties.IsFilterImplied(root, *weak->ToExpression(key)));
	const bool strong_before_insert = properties.IsFilterImplied(root, *strong->ToExpression(key));
	CHECK_FALSE(properties.IsFilterImplied(root, *beyond->ToExpression(key)));
	Parser unrelated_parser(*con.context);
	unrelated_parser.ParseQuery("SELECT 117");
	Planner unrelated(*con.context);
	unrelated.CreatePlan(std::move(unrelated_parser.statements[0]));
	memo.InsertLogicalPlan(std::move(unrelated.plan));
	{
		SearchBudget::WorkScope scope(budget, 16,
		                              stop ? SearchBudget::WorkScope::LimitMode::STOP_SEARCH
		                                   : SearchBudget::WorkScope::LimitMode::THROW);
		CHECK(properties.IsFilterImplied(root, *weak->ToExpression(key)));
		CHECK(properties.IsFilterImplied(root, *strong->ToExpression(key)) == strong_before_insert);
	}
	auto filtered = memo.GetChildGroups(head)[0];
	auto filter_expression = memo.GetRepresentativeExpressionId(filtered);
	REQUIRE(memo.GetOperatorSnapshot(filter_expression).GetOperator().type == LogicalOperatorType::LOGICAL_FILTER);
	auto input = memo.GetChildGroups(filter_expression)[0];
	auto alternative = memo.GetOperatorSnapshot(filter_expression).CopyOperatorWithoutChildren();
	alternative->expressions.clear();
	BoundColumnRefExpression input_key(LogicalType::INTEGER, memo.GetOriginalOutputBindings(input)[0]);
	alternative->expressions.push_back(strong->ToExpression(input_key));
	alternative->children.push_back(memo.CopyRepresentativePlan(input));
	alternative->ResolveOperatorTypes();
	auto snapshot = NativeOperatorSnapshot::CaptureOperator(std::move(alternative)).snapshot;
	memo.InsertEquivalentExpression(filtered, std::move(snapshot), {input}, {0});
	CHECK(properties.IsFilterImplied(root, *weak->ToExpression(key)));
	CHECK(properties.IsFilterImplied(root, *strong->ToExpression(key)));
	CHECK_FALSE(properties.IsFilterImplied(root, *beyond->ToExpression(key)));
	con.Rollback();
}

TEST_CASE("Memo property fragment reuse retains child collation validation after a merge",
          "[cbo][cbo_filter_locality][cbo_filter_fragment_lifetime]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	auto input = [](idx_t index, const LogicalType &type) {
		vector<unique_ptr<Expression>> expressions;
		auto value = make_uniq<BoundConstantExpression>(Value("x"));
		value->SetReturnType(type);
		expressions.push_back(std::move(value));
		auto node = make_uniq<LogicalProjection>(TableIndex(index), std::move(expressions));
		node->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(1000)));
		node->ResolveOperatorTypes();
		return node;
	};
	Memo memo;
	auto earlier = memo.InsertLogicalPlan(input(1, LogicalType::VARCHAR_COLLATION("nocase")));
	auto plain = memo.InsertLogicalPlan(input(2, LogicalType::VARCHAR));
	BoundColumnRefExpression column(LogicalType::VARCHAR, memo.GetOriginalOutputBindings(plain)[0]);
	auto predicate = ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_EQUAL, Value("x"));
	auto filter = make_uniq<LogicalFilter>(predicate->ToExpression(column));
	filter->children.push_back(memo.CopyRepresentativePlan(plain));
	filter->ResolveOperatorTypes();
	auto root = memo.InsertLogicalPlan(std::move(filter));
	SearchBudget budget(*con.context, 100000);
	NativeFilterProperties properties(optimizer, memo, budget);
	REQUIRE(properties.IsFilterImplied(root, *predicate->ToExpression(column)));
	memo.MergeGroups(earlier, plain, {0});
	CHECK_THROWS_MATCHES(properties.IsFilterImplied(root, *predicate->ToExpression(column)), std::exception,
	                     ExceptionMatches(ExceptionType::INTERNAL,
	                                      Catch::Contains("Memo property child output type or position changed")));
	con.Rollback();
}

TEST_CASE("Memo filter dependency traversal shares completed descendant identities",
          "[cbo][cbo_filter_locality][cbo_filter_dependency_descendants]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE dependency_descendants(k INTEGER); INSERT INTO dependency_descendants VALUES (1)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(
	    "SELECT k+1 FROM (SELECT k FROM (SELECT k FROM dependency_descendants WHERE k>0) a WHERE k<10) b");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, 100000);
	NativeFilterProperties properties(optimizer, memo, budget);
	vector<idx_t> root_key;
	REQUIRE(properties.AppendDependencyKey(root, root_key));
	vector<GroupId> pending {root};
	unordered_set<idx_t> seen;
	while (!pending.empty()) {
		auto group = pending.back();
		pending.pop_back();
		if (!seen.insert(group.index).second) {
			continue;
		}
		CAPTURE(group.index);
		auto start = budget.GetConsumedWork();
		vector<idx_t> key;
		REQUIRE(properties.AppendDependencyKey(group, key));
		CHECK(budget.GetConsumedWork() - start <= 1);
		vector<idx_t> repeated;
		REQUIRE(properties.AppendDependencyKey(group, repeated));
		CHECK(repeated == key);
		for (auto expression : memo.GetLogicalGroupExpressions(group)) {
			for (auto child : memo.GetChildGroups(expression)) {
				pending.push_back(child);
			}
		}
	}
	REQUIRE(seen.size() >= 5);
	con.Rollback();
}

TEST_CASE("Memo filter dependency construction does not materialize canonical identity slots",
          "[cbo][cbo_filter_locality][cbo_filter_dependency_identity]") {
	const bool stop = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	string sql = "SELECT 0";
	for (idx_t col = 1; col < 64; col++) {
		sql += "," + to_string(col);
	}
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, 10000);
	NativeFilterProperties properties(optimizer, memo, budget);
	vector<idx_t> key {91, 92};
	{
		SearchBudget::WorkScope scope(budget, 8,
		                              stop ? SearchBudget::WorkScope::LimitMode::STOP_SEARCH
		                                   : SearchBudget::WorkScope::LimitMode::THROW);
		REQUIRE(properties.AppendDependencyKey(root, key));
	}
	CHECK(key[0] == 91);
	CHECK(key[1] == 92);
	vector<idx_t> repeated {91, 92};
	REQUIRE(properties.AppendDependencyKey(root, repeated));
	CHECK(repeated == key);
	con.Rollback();
}

TEST_CASE("Memo filter properties retain full inner join conditions without assuming outer or null-safe equality",
          "[cbo][cbo_filter_locality][cbo_filter_join_properties]") {
	const idx_t mode = GENERATE(0, 1, 2, 3, 4);
	CAPTURE(mode);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE join_facts_a(k INTEGER); INSERT INTO join_facts_a VALUES (1),(NULL); "
	                          "CREATE TABLE join_facts_b(k INTEGER); INSERT INTO join_facts_b VALUES (1),(2),(NULL)"));
	con.BeginTransaction();
	const vector<string> joins {"INNER", "LEFT", "RIGHT", "FULL", "INNER"};
	const auto comparison = mode == 4 ? " IS NOT DISTINCT FROM " : "=";
	Parser parser(*con.context);
	parser.ParseQuery("SELECT a.k,b.k FROM join_facts_a a " + joins[mode] + " JOIN join_facts_b b ON a.k" + comparison +
	                  "b.k");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto group = memo.InsertLogicalPlan(std::move(planner.plan));
	while (memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(group)).GetOperator().type !=
	       LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		auto children = memo.GetChildGroups(memo.GetRepresentativeExpressionId(group));
		REQUIRE(children.size() == 1);
		group = children[0];
	}
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, 100000);
	NativeFilterProperties properties(optimizer, memo, budget);
	auto &join =
	    memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(group)).GetOperator().Cast<LogicalComparisonJoin>();
	REQUIRE(join.conditions.size() == 1);
	auto condition = JoinCondition::CreateExpression(join.conditions[0].Copy());
	CHECK(SlicedFilterLookup(properties, group, *condition, budget, false) == (mode == 0 || mode == 4));
	auto equality = BoundComparisonExpression::Create(ExpressionType::COMPARE_EQUAL, join.conditions[0].GetLHS().Copy(),
	                                                  join.conditions[0].GetRHS().Copy());
	CHECK(properties.IsFilterImplied(group, *equality) == (mode == 0));
	if (mode == 0 || mode == 4) {
		auto expression = memo.GetRepresentativeExpressionId(group);
		auto children = memo.GetChildGroups(expression);
		auto swapped = memo.GetOperatorSnapshot(expression).CopyOperatorWithoutChildren();
		std::swap(children[0], children[1]);
		for (auto child : children) {
			swapped->children.push_back(memo.CopyRepresentativePlan(child));
		}
		swapped->ResolveOperatorTypes();
		auto alias =
		    memo.InsertGroupExpression(NativeOperatorSnapshot::CaptureOperator(std::move(swapped)).snapshot, children);
		memo.MergeGroups(group, alias.group, {1, 0});
		auto bindings = memo.GetOriginalOutputBindings(alias.group);
		auto alias_condition = BoundComparisonExpression::Create(
		    mode == 4 ? ExpressionType::COMPARE_NOT_DISTINCT_FROM : ExpressionType::COMPARE_EQUAL,
		    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, bindings[0]),
		    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, bindings[1]));
		if (mode == 0) {
			CHECK(properties.IsFilterImplied(alias.group, *alias_condition));
		}
		auto mapped_condition = BoundComparisonExpression::Create(
		    mode == 4 ? ExpressionType::COMPARE_NOT_DISTINCT_FROM : ExpressionType::COMPARE_EQUAL,
		    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, bindings[1]),
		    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, bindings[0]));
		CHECK(properties.IsFilterImplied(alias.group, *mapped_condition));
		CHECK(properties.IsFilterImplied(group, *condition));
	}
	con.Rollback();
}

TEST_CASE("Memo logical property lifetime retains unrelated facts and refreshes reachable child changes",
          "[cbo][cbo_filter_locality][cbo_group_property_lifetime]") {
	const bool stop = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE property_lifetime(k INTEGER CHECK(k>=9)); "
	                          "INSERT INTO property_lifetime VALUES(9),(10),(NULL)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT k FROM (SELECT k FROM property_lifetime WHERE k>=8) t");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, 100000);
	NativeFilterProperties properties(optimizer, memo, budget);
	BoundColumnRefExpression key(LogicalType::INTEGER, memo.GetOriginalOutputBindings(root)[0]);
	vector<idx_t> before;
	REQUIRE(properties.AppendDependencyKey(root, before));
	REQUIRE(properties.IsRewriteSafe(root));
	vector<unique_ptr<Expression>> filters;
	REQUIRE(properties.CollectGuaranteedFilters(root, key, filters));
	REQUIRE(filters.size() == 1);
	NativeFilterProperties interrupted(optimizer, memo, budget);
	auto pause_root = [&]() {
		SearchBudget::WorkScope scope(budget, 1,
		                              stop ? SearchBudget::WorkScope::LimitMode::STOP_SEARCH
		                                   : SearchBudget::WorkScope::LimitMode::THROW);
		if (stop) {
			CHECK_FALSE(interrupted.IsRewriteSafe(root));
			CHECK(scope.IsSearchStopped());
		} else {
			CHECK_THROWS_AS(interrupted.IsRewriteSafe(root), SearchBudget::WorkLimitReached);
		}
	};
	pause_root();
	Parser unrelated_parser(*con.context);
	unrelated_parser.ParseQuery("SELECT 117");
	Planner unrelated(*con.context);
	unrelated.CreatePlan(std::move(unrelated_parser.statements[0]));
	memo.InsertLogicalPlan(std::move(unrelated.plan));
	{
		SearchBudget::WorkScope scope(budget, 8,
		                              stop ? SearchBudget::WorkScope::LimitMode::STOP_SEARCH
		                                   : SearchBudget::WorkScope::LimitMode::THROW);
		vector<idx_t> unchanged;
		CHECK(properties.AppendDependencyKey(root, unchanged));
		CHECK(unchanged == before);
		CHECK(properties.IsRewriteSafe(root));
		filters.clear();
		CHECK(properties.CollectGuaranteedFilters(root, key, filters));
		CHECK(filters.size() == 1);
	}
	// An unrelated insert keeps the root visit paid. A reachable change must invalidate both visits.
	pause_root();
	auto filtered = root;
	while (memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(filtered)).GetOperator().type !=
	       LogicalOperatorType::LOGICAL_FILTER) {
		auto &children = memo.GetChildGroups(memo.GetRepresentativeExpressionId(filtered));
		REQUIRE(children.size() == 1);
		filtered = children[0];
	}
	auto expression = memo.GetRepresentativeExpressionId(filtered);
	auto input = memo.GetChildGroups(expression)[0];
	auto alternative = memo.GetOperatorSnapshot(expression).CopyOperatorWithoutChildren();
	BoundColumnRefExpression input_key(LogicalType::INTEGER, memo.GetOriginalOutputBindings(input)[0]);
	auto strong =
	    ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_GREATERTHANOREQUALTO, Value::INTEGER(9));
	alternative->expressions.clear();
	alternative->expressions.push_back(strong->ToExpression(input_key));
	alternative->children.push_back(memo.CopyRepresentativePlan(input));
	alternative->ResolveOperatorTypes();
	memo.InsertEquivalentExpression(filtered, NativeOperatorSnapshot::CaptureOperator(std::move(alternative)).snapshot,
	                                {input}, {0});
	auto start = budget.GetConsumedWork();
	REQUIRE(interrupted.IsRewriteSafe(root));
	auto resumed_work = budget.GetConsumedWork() - start;
	NativeFilterProperties fresh(optimizer, memo, budget);
	start = budget.GetConsumedWork();
	REQUIRE(fresh.IsRewriteSafe(root));
	CHECK(budget.GetConsumedWork() - start == resumed_work);
	vector<idx_t> changed;
	REQUIRE(properties.AppendDependencyKey(root, changed));
	CHECK(changed != before);
	filters.clear();
	REQUIRE(properties.CollectGuaranteedFilters(root, key, filters));
	CHECK(properties.IsFilterImplied(root, *strong->ToExpression(key)));
	CHECK(properties.IsRewriteSafe(root));
	con.Rollback();
}

namespace {
struct FilterRequestColumn : public BoundColumnRefExpression {
	explicit FilterRequestColumn(ColumnBinding binding) : BoundColumnRefExpression(LogicalType::INTEGER, binding) {
	}
	unique_ptr<Expression> Copy() const override {
		copies++;
		return BoundColumnRefExpression::Copy();
	}
	mutable idx_t copies = 0;
};

struct PropertyReadCopyObserver : public FunctionData {
	explicit PropertyReadCopyObserver(idx_t &copies_p) : copies(copies_p) {
	}
	unique_ptr<FunctionData> Copy() const override {
		copies++;
		return make_uniq<PropertyReadCopyObserver>(copies);
	}
	bool Equals(const FunctionData &other) const override {
		return &other.Cast<PropertyReadCopyObserver>().copies == &copies;
	}
	idx_t &copies;
};
} // namespace

TEST_CASE("CBO guaranteed filters resume nested collection and deduplication without leaking partial facts",
          "[cbo][cbo_filter_locality][cbo_collect_resume]") {
	const auto mode =
	    GENERATE(SearchBudget::WorkScope::LimitMode::STOP_SEARCH, SearchBudget::WorkScope::LimitMode::THROW);
	const bool join = GENERATE(false, true);
	CAPTURE(mode, join);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE nested_facts(k INTEGER, v INTEGER)"));
	con.BeginTransaction();
	string sql = "SELECT k,v FROM nested_facts WHERE k>=9 AND k<30 AND k<>13";
	if (join) {
		sql = "SELECT a.k,a.v FROM (" + sql + ") a JOIN (SELECT k FROM nested_facts WHERE k<23) b ON a.k=b.k";
	}
	for (idx_t i = 0; i < 6; i++) {
		sql = "SELECT k,v FROM (" + sql + ") t";
	}
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto head = memo.GetRepresentativeExpressionId(root);
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, 100000);
	NativeFilterProperties sliced(optimizer, memo, budget);
	BoundColumnRefExpression key(LogicalType::INTEGER, memo.GetOriginalOutputBindings(root)[0]);
	vector<unique_ptr<Expression>> filters;
	filters.push_back(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
	{
		SearchBudget::WorkScope scope(budget, 3, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE_FALSE(sliced.CollectGuaranteedFilters(root, key, filters));
		REQUIRE(scope.IsSearchStopped());
	}
	auto alternative = memo.GetOperatorSnapshot(head).CopyOperatorWithoutChildren();
	alternative->Cast<LogicalProjection>().table_index = planner.binder->GenerateTableIndex();
	std::swap(alternative->expressions[0], alternative->expressions[1]);
	alternative->children.push_back(memo.CopyRepresentativePlan(memo.GetChildGroups(head)[0]));
	alternative->ResolveOperatorTypes();
	auto other = memo.InsertGroupExpression(NativeOperatorSnapshot::CaptureOperator(std::move(alternative)).snapshot,
	                                        memo.GetChildGroups(head));
	memo.MergeGroups(root, other.group, {1, 0});
	NativeFilterProperties continuous(optimizer, memo, budget);
	vector<unique_ptr<Expression>> expected;
	const auto start = budget.GetConsumedWork();
	REQUIRE(continuous.CollectGuaranteedFilters(root, key, expected));
	const auto cold_work = budget.GetConsumedWork() - start;
	REQUIRE(expected.size() >= 3);
	for (auto cached : {false, true}) {
		CAPTURE(cached);
		idx_t pauses = 0;
		for (; pauses < 1024; pauses++) {
			SearchBudget::WorkScope scope(budget, 1, mode);
			try {
				// Each call owns its request only until it returns.
				BoundColumnRefExpression request(LogicalType::INTEGER, key.Binding());
				if (sliced.CollectGuaranteedFilters(root, request, filters)) {
					break;
				}
				REQUIRE(scope.IsSearchStopped());
			} catch (const SearchBudget::WorkLimitReached &) {
				REQUIRE(mode == SearchBudget::WorkScope::LimitMode::THROW);
			}
			REQUIRE(filters.size() == 1);
		}
		REQUIRE(pauses < 1024);
		CHECK(pauses + 1 == (cached ? expected.size() + 1 : cold_work));
		REQUIRE(filters.size() == expected.size() + 1);
		CHECK(filters.front()->Cast<BoundConstantExpression>().GetValue() == Value::BOOLEAN(true));
		for (idx_t i = 0; i < expected.size(); i++) {
			CHECK(filters[i + 1]->Equals(*expected[i]));
			CHECK(FilterCombiner::IsKeyConstraint(*filters[i + 1], {key}));
			for (idx_t j = 0; j < i; j++) {
				CHECK_FALSE(filters[i + 1]->Equals(*filters[j + 1]));
			}
		}
		filters.resize(1);
	}
	FilterRequestColumn warm(key.Binding());
	REQUIRE(continuous.CollectGuaranteedFilters(root, warm, filters));
	CHECK(warm.copies == 0);
	REQUIRE(filters.size() == expected.size() + 1);
	for (idx_t i = 0; i < expected.size(); i++) {
		CHECK(filters[i + 1]->Equals(*expected[i]));
	}
	con.Rollback();
}

TEST_CASE("CBO predicate searches retain separate continuations through equivalent projections",
          "[cbo][cbo_filter_locality][cbo_implication_resume]") {
	const auto mode =
	    GENERATE(SearchBudget::WorkScope::LimitMode::STOP_SEARCH, SearchBudget::WorkScope::LimitMode::THROW);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE deep_facts(k INTEGER)"));
	con.BeginTransaction();
	string sql = "SELECT k FROM deep_facts WHERE k>=9";
	for (idx_t i = 0; i < 8; i++) {
		sql = "SELECT k FROM (" + sql + ") t";
	}
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto head = memo.GetRepresentativeExpressionId(root);
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, 100000);
	NativeFilterProperties properties(optimizer, memo, budget);
	BoundColumnRefExpression key(LogicalType::INTEGER, memo.GetOriginalOutputBindings(root)[0]);
	auto alternative = memo.GetOperatorSnapshot(head).CopyOperatorWithoutChildren();
	alternative->Cast<LogicalProjection>().table_index = planner.binder->GenerateTableIndex();
	alternative->children.push_back(memo.CopyRepresentativePlan(memo.GetChildGroups(head)[0]));
	alternative->ResolveOperatorTypes();
	auto other = memo.InsertGroupExpression(NativeOperatorSnapshot::CaptureOperator(std::move(alternative)).snapshot,
	                                        memo.GetChildGroups(head));
	vector<bool> done(2, false);
	for (idx_t round = 0; round < 512 && (!done[0] || !done[1]); round++) {
		if (round == 4) {
			memo.MergeGroups(root, other.group);
			REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 2);
		}
		for (idx_t i = 0; i < done.size(); i++) {
			if (done[i]) {
				continue;
			}
			auto predicate = ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_GREATERTHANOREQUALTO,
			                                                          Value::INTEGER(9 + i));
			SearchBudget::WorkScope scope(budget, 1, mode);
			try {
				auto implied = properties.IsFilterImplied(root, *predicate->ToExpression(key));
				if (scope.IsSearchStopped()) {
					REQUIRE_FALSE(implied);
					continue;
				}
				REQUIRE(round > 4);
				REQUIRE(implied == (i == 0));
				done[i] = true;
			} catch (const SearchBudget::WorkLimitReached &) {
				REQUIRE(mode == SearchBudget::WorkScope::LimitMode::THROW);
			}
		}
	}
	REQUIRE(done[0]);
	REQUIRE(done[1]);
	con.Rollback();
}

TEST_CASE("CBO filter properties index wide output bindings once across column requests",
          "[cbo][cbo_filter_locality][cbo_output_index]") {
	const auto mode =
	    GENERATE(SearchBudget::WorkScope::LimitMode::STOP_SEARCH, SearchBudget::WorkScope::LimitMode::THROW);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	string sql = "SELECT 0";
	for (idx_t i = 1; i < 128; i++) {
		sql += ", " + to_string(i);
	}
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, 10000);
	NativeFilterProperties properties(optimizer, memo, budget);
	auto &bindings = memo.GetOriginalOutputBindings(root);
	vector<unique_ptr<Expression>> filters;
	auto request = [&](idx_t slot) {
		BoundColumnRefExpression column(LogicalType::INTEGER, bindings[slot]);
		return properties.CollectGuaranteedFilters(root, column, filters);
	};
	REQUIRE(request(0));
	auto before = budget.GetConsumedWork();
	idx_t pauses = 0;
	for (; pauses < 256; pauses++) {
		SearchBudget::WorkScope slice(budget, 1, mode);
		try {
			if (request(127)) {
				break;
			}
			REQUIRE(slice.IsSearchStopped());
		} catch (const SearchBudget::WorkLimitReached &) {
			REQUIRE(mode == SearchBudget::WorkScope::LimitMode::THROW);
		}
		REQUIRE(filters.empty());
	}
	REQUIRE(pauses >= 127);
	REQUIRE(pauses < 256);
	auto cold = budget.GetConsumedWork() - before;
	before = budget.GetConsumedWork();
	REQUIRE(request(126));
	CHECK(cold == budget.GetConsumedWork() - before + 127);
	CHECK(filters.empty());
	con.Rollback();
}

TEST_CASE("CBO filter properties resume logical member reads across implementations and reordered aliases",
          "[cbo][cbo_filter_locality][cbo_filter_member_cursor]") {
	const auto slice = GENERATE(idx_t(1), idx_t(7), idx_t(10000));
	CAPTURE(slice);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cursor_facts(k INTEGER)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT k,42 FROM cursor_facts WHERE k>=9");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto head = memo.GetRepresentativeExpressionId(root);
	Optimizer optimizer(*planner.binder, *con.context);
	auto add_implementations = [&](GroupExpressionId origin) {
		for (idx_t i = 0; i < 65; i++) {
			PhysicalExpressionDescriptor descriptor;
			descriptor.origin = origin;
			descriptor.implementation = PhysicalOperatorId(i);
			descriptor.op = make_shared_ptr<TestPhysicalOperator>(descriptor.implementation);
			REQUIRE(memo.InsertPhysicalExpression(descriptor, memo.GetChildGroups(origin)));
		}
	};
	add_implementations(head);
	auto alternative = memo.GetOperatorSnapshot(head).CopyOperatorWithoutChildren();
	alternative->Cast<LogicalProjection>().table_index = planner.binder->GenerateTableIndex();
	std::swap(alternative->expressions[0], alternative->expressions[1]);
	alternative->children.push_back(memo.CopyRepresentativePlan(memo.GetChildGroups(head)[0]));
	alternative->ResolveOperatorTypes();
	auto alias = memo.InsertGroupExpression(NativeOperatorSnapshot::CaptureOperator(std::move(alternative)).snapshot,
	                                        memo.GetChildGroups(head))
	                 .group;
	memo.MergeGroups(root, alias, {1, 0});
	REQUIRE(memo.ResolveGroup(alias) == root);
	REQUIRE(memo.GetLogicalGroupExpressions(alias).size() == 2);
	Parser unsafe_parser(*con.context);
	unsafe_parser.ParseQuery("SELECT random()");
	Planner unsafe_plan(*con.context);
	unsafe_plan.CreatePlan(std::move(unsafe_parser.statements[0]));
	const auto unsafe = memo.InsertLogicalPlan(std::move(unsafe_plan.plan));
	add_implementations(memo.GetRepresentativeExpressionId(unsafe));
	BoundColumnRefExpression key(LogicalType::INTEGER, memo.GetOriginalOutputBindings(alias)[1]);
	auto condition = [&](int32_t threshold) {
		auto predicate = ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_GREATERTHANOREQUALTO,
		                                                          Value::INTEGER(threshold));
		return predicate->ToExpression(key);
	};
	auto weak = condition(8);
	auto strong = condition(10);
	auto measure = [&](idx_t limit) {
		SearchBudget budget(*con.context, 100000);
		NativeFilterProperties properties(optimizer, memo, budget);
		auto read = [&](const std::function<bool()> &request, bool expected) {
			const auto before = budget.GetConsumedWork(SearchWork::CONTEXT);
			for (idx_t i = 0; i < 1000; i++) {
				SearchBudget::WorkScope scope(budget, limit, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
				auto result = request();
				if (!scope.IsSearchStopped()) {
					REQUIRE(result == expected);
					return budget.GetConsumedWork(SearchWork::CONTEXT) - before;
				}
				REQUIRE_FALSE(result);
			}
			FAIL("Filter property did not resume");
			return idx_t(0);
		};
		vector<idx_t> signature {123};
		auto dependency = read(
		    [&]() {
			    REQUIRE(signature == vector<idx_t> {123});
			    return properties.AppendDependencyKey(alias, signature);
		    },
		    true);
		CHECK(dependency >= 65);
		CHECK(read([&]() { return properties.IsRewriteSafe(unsafe); }, false) == 0);
		CHECK(read([&]() { return properties.IsRewriteSafe(alias); }, true) == 0);
		CHECK(read([&]() { return properties.IsFilterImplied(alias, *weak); }, true) == 0);
		CHECK(read([&]() { return properties.IsFilterImplied(alias, *strong); }, false) == 65);
		vector<unique_ptr<Expression>> filters;
		auto collected = read(
		    [&]() {
			    REQUIRE(filters.empty());
			    return properties.CollectGuaranteedFilters(alias, key, filters);
		    },
		    true);
		CHECK(collected == 65);
		REQUIRE(filters.size() == 1);
		CHECK(FilterSetImplies(*con.context, filters, *weak));
		CHECK_FALSE(FilterSetImplies(*con.context, filters, *strong));
		// A warm guarantee reads the request and its one result, without composing the alias again.
		filters.clear();
		const auto before = budget.GetConsumedWork();
		CHECK(read([&]() { return properties.CollectGuaranteedFilters(alias, key, filters); }, true) == 0);
		REQUIRE(filters.size() == 1);
		CHECK(budget.GetConsumedWork() - before == 2);
		CHECK(FilterSetImplies(*con.context, filters, *weak));
		BoundColumnRefExpression wrong_type(LogicalType::VARCHAR, key.Binding());
		REQUIRE_THROWS_WITH(properties.CollectGuaranteedFilters(alias, wrong_type, filters),
		                    Catch::Contains("incompatible group column type"));
		REQUIRE(filters.size() == 1);
		return budget.GetConsumedWork();
	};
	// Warm immutable operator safety metadata before comparing fresh property services.
	measure(10000);
	const auto serial = measure(10000);
	CHECK(measure(slice) == serial);

	// An unrelated insertion preserves inferred facts but ends the borrowed layout's lifetime.
	SearchBudget budget(*con.context, 100000);
	NativeFilterProperties properties(optimizer, memo, budget);
	vector<unique_ptr<Expression>> filters;
	REQUIRE(properties.CollectGuaranteedFilters(alias, key, filters));
	REQUIRE(filters.size() == 1);
	const auto revision = memo.GetRevision();
	const auto facts = memo.GetLogicalPropertiesVersion(alias);
	memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(planner.binder->GenerateTableIndex()));
	REQUIRE(memo.GetRevision() != revision);
	REQUIRE(memo.GetLogicalPropertiesVersion(alias) == facts);
	idx_t mapping_work = 0;
	memo.GetOutputLayout(alias, [&]() { mapping_work++; });
	REQUIRE(mapping_work > 0);
	filters.clear();
	auto before = budget.GetConsumedWork();
	{
		SearchBudget::WorkScope scope(budget, 2, SearchBudget::WorkScope::LimitMode::THROW);
		REQUIRE_THROWS_AS(properties.CollectGuaranteedFilters(alias, key, filters), SearchBudget::WorkLimitReached);
		REQUIRE(filters.empty());
	}
	REQUIRE(properties.CollectGuaranteedFilters(alias, key, filters));
	CHECK(budget.GetConsumedWork() - before == mapping_work + 2);
	REQUIRE(filters.size() == 1);
	CHECK(FilterSetImplies(*con.context, filters, *weak));
	con.Rollback();
}

TEST_CASE("CBO wide filter properties resume handle attachment and late child bindings",
          "[cbo][cbo_filter_locality][cbo_handle_resume]") {
	const auto mode =
	    GENERATE(SearchBudget::WorkScope::LimitMode::STOP_SEARCH, SearchBudget::WorkScope::LimitMode::THROW);
	const auto operation = GENERATE(0, 1, 2);
	CAPTURE(operation, mode);
	DuckDB db(nullptr);
	Connection con(db);
	string columns;
	for (idx_t i = 0; i < 64; i++) {
		columns += "c" + to_string(i) + " INTEGER,";
	}
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE wide_facts(" + columns + "k INTEGER)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT * FROM wide_facts WHERE k>=9");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto head = memo.GetRepresentativeExpressionId(root);
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, 100000);
	NativeFilterProperties properties(optimizer, memo, budget);
	BoundColumnRefExpression key(LogicalType::INTEGER, memo.GetOriginalOutputBindings(root).back());
	auto predicate =
	    ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_GREATERTHANOREQUALTO, Value::INTEGER(9));
	auto expected = predicate->ToExpression(key);
	vector<unique_ptr<Expression>> baseline;
	if (operation == 2) {
		NativeFilterProperties continuous(optimizer, memo, budget);
		REQUIRE(continuous.CollectGuaranteedFilters(root, key, baseline));
		REQUIRE(baseline.size() == 1);
		REQUIRE(FilterSetImplies(*con.context, baseline, *expected));
	}
	MemoExpressionHandle::InputProgress progress;
	vector<unique_ptr<Expression>> filters;
	idx_t pauses = 0;
	for (; pauses < 512; pauses++) {
		SearchBudget::WorkScope scope(budget, operation == 0 ? 1 : 16, mode);
		try {
			if (operation == 0) {
				auto handle = MemoExpressionHandle::Attach(memo, root, head, budget, progress);
				if (handle) {
					CHECK(handle->GetOutputBindings() == memo.GetOriginalOutputBindings(root));
					break;
				}
			} else if (operation == 1) {
				if (properties.IsFilterImplied(root, *expected)) {
					break;
				}
			} else if (properties.CollectGuaranteedFilters(root, key, filters)) {
				REQUIRE(filters.size() == 1);
				CHECK(filters[0]->Equals(*baseline[0]));
				break;
			}
			REQUIRE(scope.IsSearchStopped());
		} catch (const SearchBudget::WorkLimitReached &) {
			REQUIRE(mode == SearchBudget::WorkScope::LimitMode::THROW);
		}
		REQUIRE(filters.empty());
	}
	REQUIRE(pauses > 1);
	REQUIRE(pauses < 512);
	auto stronger =
	    ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_GREATERTHANOREQUALTO, Value::INTEGER(10));
	if (operation == 2) {
		CHECK_FALSE(FilterSetImplies(*con.context, filters, *stronger->ToExpression(key)));
	}
	CHECK_FALSE(properties.IsFilterImplied(root, *stronger->ToExpression(key)));
	con.Rollback();
}

TEST_CASE("CBO Memo property reads borrow frozen operators without copying unrelated scalar state",
          "[cbo][cbo_filter_locality][cbo_memo_property_handle]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE property_read(k INTEGER); INSERT INTO property_read VALUES (9),(10),(NULL)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT k,k+1 FROM property_read WHERE k>=9");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
	auto &expression = planner.plan->expressions[1]->Cast<BoundFunctionExpression>();
	idx_t copies = 0;
	expression.BindInfoMutable() = make_uniq<PropertyReadCopyObserver>(copies);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	copies = 0;
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, 100000);
	NativeFilterProperties properties(optimizer, memo, budget);
	BoundColumnRefExpression key(LogicalType::INTEGER, memo.GetOriginalOutputBindings(root)[0]);
	vector<unique_ptr<Expression>> filters;
	REQUIRE(properties.CollectGuaranteedFilters(root, key, filters));
	REQUIRE(filters.size() == 1);
	auto expected =
	    ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_GREATERTHANOREQUALTO, Value::INTEGER(9));
	CHECK(properties.IsFilterImplied(root, *expected->ToExpression(key)));
	CHECK(copies == 0);
	con.Rollback();
}

TEST_CASE("CBO filter rewrite comparison borrows unchanged scalar bindings", "[cbo][cbo_filter_locality]") {
	const bool rewrite = GENERATE(false, true);
	CAPTURE(rewrite);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE filter_observation(k INTEGER); "
	                          "INSERT INTO filter_observation VALUES (1),(8),(9),(NULL)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(string("SELECT k+1 AS value FROM filter_observation") + (rewrite ? " WHERE k>=8" : ""));
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
	auto &expression = planner.plan->expressions[0]->Cast<BoundFunctionExpression>();
	idx_t copies = 0;
	expression.BindInfoMutable() = make_uniq<PropertyReadCopyObserver>(copies);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto head = memo.GetRepresentativeExpressionId(root);
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, 100000);
	NativeRuleRegistry registry;
	RegisterNativeFilterRules(registry);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	copies = 0;
	REQUIRE(rules.ApplyRule(head, RuleId(0)) == NativeRuleResult::COMPLETED);
	CHECK(copies == (rewrite ? 2 : 0));
	REQUIRE(rules.GetCandidateRecords().size() == idx_t(rewrite));
	if (rewrite) {
		auto candidate = rules.GetCandidateRecords()[0].insertion.expression;
		auto scan = memo.GetRepresentativeExpressionId(memo.GetChildGroups(candidate)[0]);
		CHECK(memo.GetOperatorSnapshot(scan).GetOperator().Cast<LogicalGet>().table_filters.HasFilters());
		auto plan = memo.ExtractLogicalPlan(candidate, *planner.binder, budget);
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		auto rows = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
		REQUIRE_NO_FAIL(*rows);
		CHECK(CHECK_COLUMN(rows, 0, {9, 10}));
	}
	con.Rollback();
}

TEST_CASE("CBO filter pushdown skips a rebuilt filter on the same input", "[cbo][cbo_filter_locality]") {
	const bool join = GENERATE(false, true);
	CAPTURE(join);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(string("SELECT k FROM range(10) r(k) ") + (join ? "LEFT JOIN range(10) s(i) ON i=k " : "") +
	                  "WHERE k IS NOT NULL");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	REQUIRE(planner.plan->children.at(0)->type == LogicalOperatorType::LOGICAL_FILTER);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto head = memo.GetRepresentativeExpressionId(root);
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, 100000);
	NativeRuleRegistry registry;
	RegisterNativeFilterRules(registry);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	auto version = memo.GetVersion();
	REQUIRE(rules.ApplyRule(head, RuleId(0)) == NativeRuleResult::COMPLETED);
	CHECK(rules.GetRuleTriggers().size() == 1);
	CHECK(memo.GetVersion() == version);
	CHECK(rules.GetCandidateRecords().empty());
	con.Rollback();
}

TEST_CASE("CBO filter comparison distinguishes partition estimates on nested projections",
          "[cbo][cbo_filter_locality][cbo_partition_cover]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT k,count(*) FROM (SELECT k FROM range(10) r(k)) q GROUP BY k");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto first_child = [&](GroupExpressionId id) {
		return memo.GetRepresentativeExpressionId(memo.GetChildGroups(id).at(0));
	};
	auto aggregate = first_child(memo.GetRepresentativeExpressionId(root));
	auto plan = NativeCandidatePlan::CreatePartitionedAggregate(
	    memo, aggregate, {Value::BIGINT(6)}, planner.binder->GenerateTableIndex(), 0, {}, {6, 4}, {0, 0});
	auto cover = memo.InsertEquivalentPlan(memo.GetExpressionGroup(aggregate), std::move(plan));
	REQUIRE(cover);
	auto branch = first_child(cover->expression);
	auto filter = first_child(branch);
	REQUIRE(memo.GetPartitionEstimate(filter));
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, 100000);
	NativeRuleRegistry registry;
	RegisterNativeFilterRules(registry);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	REQUIRE(rules.ApplyRule(filter, RuleId(0)) == NativeRuleResult::COMPLETED);
	REQUIRE_FALSE(rules.GetCandidateRecords().empty());
	auto projection = rules.GetCandidateRecords().front().insertion.expression;
	REQUIRE(memo.GetOperatorSnapshot(projection).GetOperator().type == LogicalOperatorType::LOGICAL_PROJECTION);
	REQUIRE(memo.GetPartitionEstimate(projection));
	REQUIRE(rules.ApplyRule(branch, RuleId(0)) == NativeRuleResult::COMPLETED);
	bool found = false;
	for (auto &record : rules.GetCandidateRecords()) {
		if (record.source != branch) {
			continue;
		}
		auto input = first_child(record.insertion.expression);
		if (memo.GetOperatorSnapshot(input).MatchesParameters(memo.GetOperatorSnapshot(projection)) &&
		    memo.GetChildGroups(input) == memo.GetChildGroups(projection) && !memo.GetPartitionEstimate(input)) {
			found = true;
		}
	}
	CHECK(found);
	con.Rollback();
}

TEST_CASE("CBO filter rewrite comparison retains remapped scalar coordinates", "[cbo][cbo_filter_locality]") {
	const bool callback = GENERATE(false, true);
	CAPTURE(callback);
	static std::atomic<idx_t> callback_calls {0};
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE filter_rebind(k INTEGER, v INTEGER); "
	                          "INSERT INTO filter_rebind VALUES (1,10),(8,20),(NULL,30)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT p.v+1 FROM (SELECT k,v FROM filter_rebind) p");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
	REQUIRE(planner.plan->children[0]->type == LogicalOperatorType::LOGICAL_PROJECTION);
	if (callback) {
		auto &get = planner.plan->children[0]->children[0]->Cast<LogicalGet>();
		get.function.pushdown_complex_filter = [](ClientContext &, LogicalGet &, optional_ptr<const FunctionData>,
		                                          vector<unique_ptr<Expression>> &filters) {
			++callback_calls;
			CHECK(filters.empty());
		};
	}
	auto &expression = planner.plan->expressions[0]->Cast<BoundFunctionExpression>();
	idx_t copies = 0;
	expression.BindInfoMutable() = make_uniq<PropertyReadCopyObserver>(copies);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto head = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(head)[0];
	auto projection = memo.GetRepresentativeExpressionId(child);
	auto reordered = memo.GetOperatorSnapshot(projection).CopyOperatorWithoutChildren();
	reordered->Cast<LogicalProjection>().table_index = planner.binder->GenerateTableIndex();
	std::swap(reordered->expressions[0], reordered->expressions[1]);
	auto inputs = memo.GetChildGroups(projection);
	reordered->children.push_back(memo.CopyRepresentativePlan(inputs[0]));
	reordered->ResolveOperatorTypes();
	memo.InsertEquivalentExpression(child, NativeOperatorSnapshot::CaptureOperator(std::move(reordered)).snapshot,
	                                inputs, {1, 0});
	REQUIRE(memo.GetLogicalGroupExpressions(child).size() == 2);
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, 100000);
	NativeRuleRegistry registry;
	RegisterNativeFilterRules(registry);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	copies = 0;
	callback_calls = 0;
	REQUIRE(rules.ApplyRule(head, RuleId(0)) == NativeRuleResult::COMPLETED);
	CHECK(std::count_if(rules.GetRuleTriggers().begin(), rules.GetRuleTriggers().end(),
	                    [](const NativeRuleTrigger &trigger) { return trigger.legal; }) == (callback ? 2 : 0));
	CHECK(callback_calls == (callback ? 2 : 0));
	CHECK(copies == (callback ? 3 : 0));
	CHECK(rules.GetCandidateRecords().empty());
	con.Rollback();
}

TEST_CASE("CBO filter rewrite compares scan predicates with their frozen source",
          "[cbo][cbo_filter_locality][cbo_scan_filter_observation]") {
	const auto mutation = GENERATE(0, 1, 2, 3);
	CAPTURE(mutation);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE scan_observation(k INTEGER); "
	                          "INSERT INTO scan_observation VALUES (1),(8),(9),(NULL)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	const bool incoming = mutation == 3;
	parser.ParseQuery(string("SELECT k+1 FROM scan_observation") + (incoming ? " WHERE k<9" : ""));
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
	auto value = std::move(planner.plan->expressions[0]);
	auto &function = value->Cast<BoundFunctionExpression>();
	idx_t copies = 0;
	function.BindInfoMutable() = make_uniq<PropertyReadCopyObserver>(copies);
	function.GetChildrenMutable()[0] = make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, 0);
	auto input = std::move(planner.plan->children[0]);
	auto &get = (incoming ? input->children.at(0) : input)->Cast<LogicalGet>();
	auto predicate = BoundComparisonExpression::Create(ExpressionType::COMPARE_GREATERTHANOREQUALTO, std::move(value),
	                                                   make_uniq<BoundConstantExpression>(Value::INTEGER(9)));
	get.table_filters.PushFilter(ProjectionIndex(0), make_uniq<ExpressionFilter>(std::move(predicate)));
	if (mutation == 1) {
		get.function.pushdown_complex_filter = [](ClientContext &, LogicalGet &scan, optional_ptr<const FunctionData>,
		                                          vector<unique_ptr<Expression>> &filters) {
			REQUIRE(filters.empty());
			scan.table_filters.PushFilter(
			    ProjectionIndex(0),
			    make_uniq<ExpressionFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true))));
		};
	} else if (mutation == 2) {
		get.function.pushdown_complex_filter = [](ClientContext &, LogicalGet &scan, optional_ptr<const FunctionData>,
		                                          vector<unique_ptr<Expression>> &filters) {
			REQUIRE(filters.empty());
			scan.extra_info.total_files = 3;
			scan.extra_info.filtered_files = 2;
		};
	}
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(input));
	auto source = memo.GetRepresentativeExpressionId(root);
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, 100000);
	NativeRuleRegistry registry;
	RegisterNativeFilterRules(registry);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	copies = 0;
	REQUIRE(rules.ApplyRule(source, RuleId(0)) == NativeRuleResult::COMPLETED);
	REQUIRE(rules.GetCandidateRecords().size() == (mutation ? 1 : 0));
	if (!mutation) {
		CHECK(copies == 0);
		REQUIRE(rules.GetRuleTriggers().size() == 1);
		CHECK_FALSE(rules.GetRuleTriggers()[0].legal);
	} else {
		auto candidate = rules.GetCandidateRecords()[0].insertion.expression;
		const auto scan = incoming ? memo.GetRepresentativeExpressionId(memo.GetChildGroups(source)[0]) : source;
		const auto &before = memo.GetOperatorSnapshot(scan).GetOperator().Cast<LogicalGet>();
		const auto &after = memo.GetOperatorSnapshot(candidate).GetOperator().Cast<LogicalGet>();
		const auto &original = before.table_filters.GetFilterByColumnIndex(ProjectionIndex(0)).Cast<ExpressionFilter>();
		const auto &rewritten = after.table_filters.GetFilterByColumnIndex(ProjectionIndex(0)).Cast<ExpressionFilter>();
		CHECK(original.Equals(rewritten) == (mutation == 2));
		CHECK_FALSE(before.extra_info.total_files.IsValid());
		CHECK(after.extra_info.total_files == (mutation == 2 ? optional_idx(3) : optional_idx()));
		CHECK(after.extra_info.filtered_files == (mutation == 2 ? optional_idx(2) : optional_idx()));
		auto plan = memo.ExtractLogicalPlan(candidate, *planner.binder, budget);
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		auto rows = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
		REQUIRE_NO_FAIL(*rows);
		if (incoming) {
			CHECK(CHECK_COLUMN(rows, 0, {8}));
		} else {
			CHECK(CHECK_COLUMN(rows, 0, {8, 9}));
		}
	}
	con.Rollback();
}
