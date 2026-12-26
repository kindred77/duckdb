#include "cbo_test_helpers.hpp"
#include "duckdb/optimizer/cbo/engine/physical_search_session.hpp"
#include "cbo_plan_fixture.hpp"
#include "catch.hpp"
#include "test_helpers.hpp"
#include "test_exception_matcher.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/top_key_plan.hpp"
#include "duckdb/execution/top_n_plan.hpp"
#include "duckdb/execution/operator/filter/physical_top_key_filter.hpp"
#include "duckdb/execution/operator/order/physical_top_n.hpp"
#include "duckdb/execution/operator/helper/physical_result_collector.hpp"
#include "duckdb/execution/operator/scan/physical_table_scan.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/optimizer/cbo/optimizer/cost_based_optimizer.hpp"
#include "duckdb/optimizer/cbo/operators/native_operator_view.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rules.hpp"
#include "duckdb/optimizer/cbo/search/memo_search.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_fragment.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/common/random_engine.hpp"
#include "duckdb/optimizer/cbo/metadata/statistics_provider.hpp"
#include "duckdb/optimizer/cbo/engine/native_plan_selection.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/group_by_top_key.hpp"
#include "duckdb/optimizer/topn_optimizer.hpp"
#include "duckdb/optimizer/native_dynamic_filter_plan.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/filter/table_filter_functions.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_top_key_filter.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"

#include <exception>
#include <thread>

using namespace duckdb;

namespace {
const string TOP_KEY_SQL = "SELECT k, count(*) FROM cbo_top_key_source GROUP BY k ORDER BY k LIMIT 3 OFFSET 1";

void InitializeTopKeyInput(Connection &con, idx_t rows = 5000, bool nullable = false) {
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET external_threads=1; SET debug_enable_cbo=false; "
	                          "SET disabled_optimizers='compressed_materialization'"));
	const string key = nullable ? "CASE WHEN i<5 THEN NULL::BIGINT ELSE (i%1000)::BIGINT END" : "(i%1000)::BIGINT";
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cbo_top_key_source AS SELECT " + key + " k FROM range(" +
	                          std::to_string(rows) + ") t(i)"));
}

unique_ptr<LogicalOperator> BindNativeTopKeyPlan(Connection &con, shared_ptr<Binder> &binder,
                                                 const string &sql = TOP_KEY_SQL) {
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	binder = planner.binder;
	Optimizer optimizer(*binder, *con.context);
	auto result = optimizer.Optimize(std::move(planner.plan));
	result->ResolveOperatorTypes();
	return result;
}

LogicalTopKeyFilter &FindLogicalTopKey(LogicalOperator &root) {
	optional_ptr<LogicalTopKeyFilter> result;
	vector<reference<LogicalOperator>> pending {root};
	while (!pending.empty()) {
		auto &op = pending.back().get();
		pending.pop_back();
		if (op.type == LogicalOperatorType::LOGICAL_TOP_KEY_FILTER) {
			REQUIRE_FALSE(result);
			result = op.Cast<LogicalTopKeyFilter>();
		}
		for (auto &child : op.children) {
			pending.push_back(*child);
		}
	}
	REQUIRE(result);
	return *result;
}

unique_ptr<LogicalOperator> &FindUnaryTopKeyScan(unique_ptr<LogicalOperator> &root) {
	if (root->type == LogicalOperatorType::LOGICAL_GET) {
		return root;
	}
	REQUIRE(root->children.size() == 1);
	return FindUnaryTopKeyScan(root->children[0]);
}

unique_ptr<LogicalOperator> &FindUnaryTopKeyOwner(unique_ptr<LogicalOperator> &root) {
	if (root->type == LogicalOperatorType::LOGICAL_TOP_KEY_FILTER) {
		return root;
	}
	REQUIRE(root->children.size() == 1);
	return FindUnaryTopKeyOwner(root->children[0]);
}

unique_ptr<LogicalOperator> &FindUnaryTopNOwner(unique_ptr<LogicalOperator> &root) {
	if (root->type == LogicalOperatorType::LOGICAL_TOP_N) {
		return root;
	}
	REQUIRE(root->children.size() == 1);
	return FindUnaryTopNOwner(root->children[0]);
}
LogicalTopN &FindLogicalTopN(LogicalOperator &root) {
	reference<LogicalOperator> node = root;
	while (node.get().type != LogicalOperatorType::LOGICAL_TOP_N) {
		REQUIRE(node.get().children.size() == 1);
		node = *node.get().children[0];
	}
	return node.get().Cast<LogicalTopN>();
}

void CollectTopKeyFilterData(const Expression &expression, vector<shared_ptr<DynamicFilterData>> &result) {
	if (expression.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
		auto &function = expression.Cast<BoundFunctionExpression>();
		if (function.Function().GetName() == DynamicFilterScalarFun::NAME && function.BindInfo()) {
			auto data = function.BindInfo()->Cast<DynamicFilterFunctionData>().filter_data;
			if (data) {
				result.push_back(std::move(data));
			}
		}
	}
	if (auto optional_child = ExpressionFilter::GetOptionalFilterChild(expression)) {
		CollectTopKeyFilterData(*optional_child, result);
	}
	ExpressionIterator::EnumerateChildren(expression,
	                                      [&](const Expression &child) { CollectTopKeyFilterData(child, result); });
}

bool HasTopKeyReceiver(const TableFilterSet &filters, const shared_ptr<DynamicFilterData> &wanted) {
	vector<shared_ptr<DynamicFilterData>> data;
	filters.VisitFilters([&](const TableFilter &filter, array_ptr<const ProjectionIndex>) {
		REQUIRE(filter.filter_type == TableFilterType::EXPRESSION_FILTER);
		CollectTopKeyFilterData(*filter.Cast<ExpressionFilter>().expr, data);
	});
	for (auto &entry : data) {
		if (entry.get() == wanted.get()) {
			return true;
		}
	}
	return false;
}

PhysicalTopKeyFilter &FindPhysicalTopKey(PhysicalOperator &root) {
	optional_ptr<PhysicalTopKeyFilter> result;
	vector<reference<PhysicalOperator>> pending {root};
	while (!pending.empty()) {
		auto &op = pending.back().get();
		pending.pop_back();
		if (op.type == PhysicalOperatorType::TOP_KEY_FILTER) {
			REQUIRE_FALSE(result);
			result = op.Cast<PhysicalTopKeyFilter>();
		}
		for (auto &child : op.children) {
			pending.push_back(child);
		}
	}
	REQUIRE(result);
	return *result;
}

PhysicalTopN &FindPhysicalTopN(PhysicalOperator &root) {
	optional_ptr<PhysicalTopN> result;
	vector<reference<PhysicalOperator>> pending {root};
	while (!pending.empty()) {
		auto &op = pending.back().get();
		pending.pop_back();
		if (op.type == PhysicalOperatorType::TOP_N) {
			REQUIRE_FALSE(result);
			result = op.Cast<PhysicalTopN>();
		}
		for (auto &child : op.children) {
			pending.push_back(child);
		}
	}
	REQUIRE(result);
	return *result;
}

bool HasPhysicalTopKeyReceiver(PhysicalOperator &root, const shared_ptr<DynamicFilterData> &data) {
	vector<reference<PhysicalOperator>> pending {root};
	while (!pending.empty()) {
		auto &op = pending.back().get();
		pending.pop_back();
		if (op.type == PhysicalOperatorType::TABLE_SCAN) {
			auto &scan = op.Cast<PhysicalTableScan>();
			if (scan.table_filters && HasTopKeyReceiver(*scan.table_filters, data)) {
				return true;
			}
		}
		for (auto &child : op.children) {
			pending.push_back(child);
		}
	}
	return false;
}
} // namespace

TEST_CASE("CBO paired top key plans own fresh producer and receiver state", "[cbo][cbo_top_key_state]") {
	DuckDB db(nullptr);
	Connection con(db);
	InitializeTopKeyInput(con);
	vector<unique_ptr<PreparedStatement>> prepared;
	vector<optional_ptr<PhysicalOperator>> roots;
	vector<shared_ptr<DynamicFilterData>> filters;
	vector<shared_ptr<DynamicFilterData>> upper_filters;
	shared_ptr<DynamicFilterData> original;
	shared_ptr<DynamicFilterData> original_upper;
	con.BeginTransaction();
	{
		shared_ptr<Binder> binder;
		auto logical = BindNativeTopKeyPlan(con, binder);
		auto &native_filter = FindLogicalTopKey(*logical);
		REQUIRE(native_filter.limit == 4);
		REQUIRE(native_filter.dynamic_filter);
		original = native_filter.dynamic_filter;
		original_upper = FindUnaryTopNOwner(logical)->Cast<LogicalTopN>().dynamic_filter;
		REQUIRE(original_upper);
		REQUIRE(original_upper.get() != original.get());
		auto &scan = FindUnaryTopKeyScan(logical)->Cast<LogicalGet>();
		REQUIRE(HasTopKeyReceiver(scan.table_filters, original));
		original->SetValue(Value::BIGINT(-1));
		original_upper->SetValue(Value::BIGINT(-1));
		vector<NativeTopKeyPair> pairs;
		REQUIRE(GroupByTopKey::DescribeExistingPairs(*logical, pairs));
		REQUIRE(pairs.size() == 1);
		REQUIRE(pairs[0].dynamic_filter_candidate);
		optional_ptr<const LogicalOperator> described = *logical;
		for (auto index : pairs[0].filter_path) {
			described = *described->children[index];
		}
		REQUIRE(described->type == LogicalOperatorType::LOGICAL_TOP_KEY_FILTER);
		REQUIRE(described->Cast<LogicalTopKeyFilter>().dynamic_filter.get() == original.get());
		REQUIRE(pairs[0].filter.get() == &native_filter);
		REQUIRE(GroupByTopKey::DescribeExistingPairs(*logical, pairs, {}, false));
		REQUIRE(pairs.size() == 1);
		CHECK(pairs[0].filter.get() == &native_filter);
		CHECK(pairs[0].filter_path.empty());
		CHECK(pairs[0].dynamic_filter_candidate);
		REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(logical));
		for (idx_t limit : {idx_t(0), idx_t(1000000)}) {
			CAPTURE(limit);
			SearchBudget budget(*con.context, limit);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics);
			SearchEngine engine(memo, statistics, budget, provider);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			SearchEnvironment environment;
			environment.resources.max_threads = 1;
			environment.topology.workers_per_host = 1;
			auto selected = engine.Optimize(root, required, environment);
			REQUIRE(selected.best);
			auto direct =
			    NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider, budget, *binder);
			bool bound_top = false;
			bool bound_key = false;
			vector<reference<const cbo::PhysicalExpression>> pending {*direct};
			while (!pending.empty()) {
				const auto &node = pending.back().get();
				pending.pop_back();
				if (NativeBinding(node).implementation == NativePhysicalImplementation::TOP_N) {
					REQUIRE(NativeBinding(node).Require<NativeTopNRecipe>());
					const auto &top = NativeBinding(node).local_operator->Cast<LogicalTopN>();
					REQUIRE(top.dynamic_filter);
					CHECK(top.dynamic_filter.get() != original_upper.get());
					bound_top = true;
				} else if (NativeBinding(node).implementation == NativePhysicalImplementation::TOP_KEY_FILTER) {
					REQUIRE(NativeBinding(node).Require<NativeTopKeyRecipe>());
					const auto &filter = NativeBinding(node).local_operator->Cast<LogicalTopKeyFilter>();
					REQUIRE(filter.dynamic_filter);
					CHECK(filter.dynamic_filter.get() != original.get());
					bound_key = true;
				}
				for (auto &child : node.children) {
					pending.emplace_back(*child);
				}
			}
			CHECK(bound_top);
			CHECK(bound_key);
			auto physical = SealAndTranslate(*con.context, std::move(direct));
			auto &filter = FindPhysicalTopKey(physical->Root());
			REQUIRE(filter.dynamic_filter);
			REQUIRE(filter.dynamic_filter.get() != original.get());
			REQUIRE_FALSE(filter.dynamic_filter->initialized.load());
			REQUIRE(HasPhysicalTopKeyReceiver(physical->Root(), filter.dynamic_filter));
			auto &upper = FindPhysicalTopN(physical->Root());
			REQUIRE(upper.dynamic_filter);
			REQUIRE(upper.dynamic_filter.get() != original_upper.get());
			REQUIRE(upper.dynamic_filter.get() != original.get());
			REQUIRE(upper.dynamic_filter.get() != filter.dynamic_filter.get());
			REQUIRE_FALSE(upper.dynamic_filter->initialized.load());
			REQUIRE(HasPhysicalTopKeyReceiver(physical->Root(), upper.dynamic_filter));
			REQUIRE_FALSE(HasPhysicalTopKeyReceiver(physical->Root(), original));
			REQUIRE_FALSE(HasPhysicalTopKeyReceiver(physical->Root(), original_upper));
			if (!upper_filters.empty()) {
				REQUIRE(upper.dynamic_filter.get() != upper_filters[0].get());
				REQUIRE_FALSE(HasPhysicalTopKeyReceiver(physical->Root(), upper_filters[0]));
				REQUIRE_FALSE(HasPhysicalTopKeyReceiver(physical->Root(), filters[0]));
			}
			upper_filters.push_back(upper.dynamic_filter);
			if (!filters.empty()) {
				REQUIRE(filter.dynamic_filter.get() != filters[0].get());
			}
			filters.push_back(filter.dynamic_filter);
			auto statement = con.Prepare(TOP_KEY_SQL);
			REQUIRE_FALSE(statement->HasError());
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(statement->GetName()));
			owner.physical_plan = std::move(physical);
			owner.properties.always_require_rebind = false;
			roots.push_back(owner.physical_plan->Root());
			prepared.push_back(std::move(statement));
			if (!limit) {
				REQUIRE(budget.GetConsumedWork() == 0);
			}
		}
	}
	con.Commit();
	for (idx_t index = 0; index < prepared.size(); index++) {
		CAPTURE(index);
		REQUIRE_FALSE(filters[index]->initialized.load());
		REQUIRE_FALSE(upper_filters[index]->initialized.load());
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			CAPTURE(repeat);
			filters[index]->SetValue(Value::BIGINT(-1));
			upper_filters[index]->SetValue(Value::BIGINT(-1));
			auto &config = ClientConfig::GetConfig(*con.context);
			config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
				REQUIRE(&data.physical_plan->Root() == roots[index].get());
				return PhysicalResultCollector::GetResultCollector(context, data);
			};
			auto result = prepared[index]->Execute();
			config.get_result_collector = nullptr;
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->Collection().Count() == 3);
			auto rows = result->Collection().GetRows();
			for (idx_t row = 0; row < 3; row++) {
				REQUIRE(rows.GetValue(0, row).GetValue<int64_t>() == int64_t(row + 1));
				REQUIRE(rows.GetValue(1, row).GetValue<int64_t>() == 5);
			}
			REQUIRE(original->initialized.load());
			REQUIRE(original_upper->initialized.load());
			if (!index) {
				REQUIRE_FALSE(filters[1]->initialized.load());
				REQUIRE_FALSE(upper_filters[1]->initialized.load());
			}
			REQUIRE(filters[index]->initialized.load());
		}
	}
}

namespace {
void CheckDetachedTopKeyScan(idx_t input_rows, bool nullable, const string &predicate, idx_t expected_rows,
                             int64_t expected_sum, idx_t expected_nulls) {
	DuckDB db(nullptr);
	Connection con(db);
	InitializeTopKeyInput(con, input_rows, nullable);
	const string scan_sql = "SELECT k FROM cbo_top_key_source " + predicate;
	const string grouped_sql = "SELECT k,count(*) FROM cbo_top_key_source " + predicate +
	                           " GROUP BY k ORDER BY k NULLS FIRST LIMIT 3 OFFSET 1";
	auto prepared = con.Prepare(scan_sql);
	REQUIRE_FALSE(prepared->HasError());
	shared_ptr<DynamicFilterData> original;
	optional_ptr<PhysicalOperator> fixed_root;
	con.BeginTransaction();
	{
		shared_ptr<Binder> binder;
		auto logical = BindNativeTopKeyPlan(con, binder, grouped_sql);
		original = FindLogicalTopKey(*logical).dynamic_filter;
		REQUIRE(original);
		auto &scan = FindUnaryTopKeyScan(logical);
		REQUIRE(HasTopKeyReceiver(scan->Cast<LogicalGet>().table_filters, original));
		if (!predicate.empty()) {
			bool required = false;
			scan->Cast<LogicalGet>().table_filters.VisitFilters(
			    [&](const TableFilter &filter, array_ptr<const ProjectionIndex>) {
				    required = required || !ExpressionFilter::IsOptionalFilter(filter);
			    });
			REQUIRE(required);
		}
		original->SetValue(Value::BIGINT(-1));
		auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(scan));
		auto copy = captured.snapshot->CopyOperatorWithoutChildren();
		PhysicalPlanGenerator generator(*con.context);
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = generator.Plan(std::move(copy));
		owner.properties.always_require_rebind = false;
		fixed_root = owner.physical_plan->Root();
	}
	con.Commit();
	auto fresh = con.Query(scan_sql);
	REQUIRE_NO_FAIL(*fresh);
	REQUIRE(fresh->Collection().Count() == expected_rows);
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		REQUIRE(&data.physical_plan->Root() == fixed_root.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	auto result = prepared->Execute();
	config.get_result_collector = nullptr;
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->GetTypes() == fresh->GetTypes());
	REQUIRE(result->Collection().Count() == expected_rows);
	int64_t sum = 0;
	idx_t nulls = 0;
	auto rows = result->Collection().GetRows();
	for (idx_t row = 0; row < expected_rows; row++) {
		auto value = rows.GetValue(0, row);
		if (value.IsNull()) {
			nulls++;
		} else {
			sum += value.GetValue<int64_t>();
		}
	}
	REQUIRE(sum == expected_sum);
	REQUIRE(nulls == expected_nulls);
	REQUIRE_FALSE(HasPhysicalTopKeyReceiver(*fixed_root, original));
	REQUIRE(original->initialized.load());
}
} // namespace

TEST_CASE("CBO scan snapshots do not retain a previous top key pruning boundary", "[cbo][cbo_top_key_state]") {
	CheckDetachedTopKeyScan(5000, false, "", 5000, 2497500, 0);
}

TEST_CASE("CBO scan snapshot state isolation preserves required predicates", "[cbo][cbo_top_key_state]") {
	CheckDetachedTopKeyScan(5000, false, "WHERE k>=2", 4990, 2497495, 0);
}

TEST_CASE("CBO scan snapshot state isolation preserves nulls first rows", "[cbo][cbo_top_key_state]") {
	CheckDetachedTopKeyScan(300000, true, "", 300000, 149849990, 5);
}

TEST_CASE("CBO scan snapshots reject row-filtering dynamic state", "[cbo][cbo_top_key_state]") {
	for (bool selectivity_optional : {false, true}) {
		DuckDB db(nullptr);
		Connection con(db);
		InitializeTopKeyInput(con);
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto logical = BindNativeTopKeyPlan(con, binder);
		auto original = FindLogicalTopKey(*logical).dynamic_filter;
		REQUIRE(original);
		auto scan = std::move(FindUnaryTopKeyScan(logical));
		auto &get = scan->Cast<LogicalGet>();
		get.table_filters.ClearFilters();
		auto expression = CreateDynamicFilterExpression(original, LogicalType::BIGINT);
		if (selectivity_optional) {
			expression = CreateSelectivityOptionalFilterExpression(std::move(expression), LogicalType::BIGINT, 0.5f, 5);
		}
		get.table_filters.PushFilter(ProjectionIndex(0), make_uniq<ExpressionFilter>(std::move(expression)));
		original->SetValue(Value::BIGINT(-1));
		INFO("selectivity_optional=" << selectivity_optional);
		CHECK_FALSE(CostBasedOptimizer::CanOptimize(*con.context, get));
		CHECK_THROWS_MATCHES(
		    NativeOperatorSnapshot::CaptureOperator(std::move(scan)), std::exception,
		    ExceptionMatches(ExceptionType::NOT_IMPLEMENTED, Catch::Contains("live scan filter state")));
		REQUIRE(original->initialized.load());
		con.Rollback();
	}
}

TEST_CASE("CBO scan snapshots retain static optional pruning hints", "[cbo][cbo_top_key_state]") {
	DuckDB db(nullptr);
	Connection con(db);
	InitializeTopKeyInput(con);
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindNativeTopKeyPlan(con, binder);
	auto scan = std::move(FindUnaryTopKeyScan(logical));
	auto &get = scan->Cast<LogicalGet>();
	get.table_filters.ClearFilters();
	auto predicate = ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_GREATERTHAN, Value::BIGINT(2));
	auto optional = CreateOptionalFilterExpression(std::move(predicate->expr), LogicalType::BIGINT);
	optional_ptr<const Expression> original = *optional;
	auto expected = optional->Copy();
	get.table_filters.PushFilter(ProjectionIndex(0), make_uniq<ExpressionFilter>(std::move(optional)));
	REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, get));
	auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(scan));
	const auto &frozen = captured.snapshot->GetOperator().Cast<LogicalGet>().table_filters;
	REQUIRE(frozen.GetFilterByColumnIndex(ProjectionIndex(0)).Cast<ExpressionFilter>().expr.get() == original.get());
	auto copy = captured.snapshot->CopyOperatorWithoutChildren();
	auto &filters = copy->Cast<LogicalGet>().table_filters;
	REQUIRE(filters.ColumnFilterCount() == 1);
	auto &retained = filters.GetFilterByColumnIndex(ProjectionIndex(0)).Cast<ExpressionFilter>();
	REQUIRE(retained.expr.get() != original.get());
	REQUIRE(retained.expr->Equals(*expected));
	con.Rollback();
}

TEST_CASE("CBO top key snapshots own parameters without live boundaries", "[cbo][cbo_top_key_state]") {
	DuckDB db(nullptr);
	Connection con(db);
	InitializeTopKeyInput(con);
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindNativeTopKeyPlan(con, binder);
	auto node = std::move(FindUnaryTopKeyOwner(logical));
	auto &source = node->Cast<LogicalTopKeyFilter>();
	auto original = source.dynamic_filter;
	REQUIRE(original);
	original->SetValue(Value::BIGINT(-1));
	auto bindings = node->GetColumnBindings();
	auto types = node->types;
	const auto limit = source.limit;
	auto order = source.orders[0].Copy();
	auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(node));
	REQUIRE(captured.children.size() == 1);
	REQUIRE(captured.snapshot->RequiresSeparateEvaluation());
	REQUIRE(captured.snapshot->GetOutputBindings() == bindings);
	REQUIRE_FALSE(captured.snapshot->GetOperator().Cast<LogicalTopKeyFilter>().dynamic_filter);
	auto first = captured.snapshot->CopyOperatorWithoutChildren();
	auto second = captured.snapshot->CopyOperatorWithoutChildren();
	REQUIRE(first->children.empty());
	REQUIRE(first->types == types);
	auto &changed = first->Cast<LogicalTopKeyFilter>();
	changed.limit++;
	changed.orders[0].type = OrderType::DESCENDING;
	changed.orders[0].null_order = OrderByNullType::NULLS_FIRST;
	changed.orders[0].expression = make_uniq<BoundConstantExpression>(Value::BIGINT(999));
	auto &unchanged = second->Cast<LogicalTopKeyFilter>();
	REQUIRE(unchanged.limit == limit);
	REQUIRE(unchanged.orders[0].type == order.type);
	REQUIRE(unchanged.orders[0].null_order == order.null_order);
	REQUIRE(unchanged.orders[0].expression->Equals(*order.expression));
	REQUIRE_FALSE(changed.dynamic_filter);
	REQUIRE_FALSE(unchanged.dynamic_filter);
	REQUIRE(original->initialized.load());
	con.Rollback();
}

TEST_CASE("CBO top key occurrences remain separate over the same memo child", "[cbo][cbo_top_key_state]") {
	DuckDB db(nullptr);
	Connection con(db);
	InitializeTopKeyInput(con);
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindNativeTopKeyPlan(con, binder);
	auto node = std::move(FindUnaryTopKeyOwner(logical));
	auto first = NativeOperatorSnapshot::CaptureOperator(std::move(node));
	auto duplicate = first.snapshot->CopyOperatorWithoutChildren();
	duplicate->children = std::move(first.children);
	duplicate->ResolveOperatorTypes();
	auto second = NativeOperatorSnapshot::CaptureOperator(std::move(duplicate));
	Memo memo;
	auto child = memo.InsertLogicalPlan(std::move(second.children[0]));
	auto a = memo.InsertGroupExpression(std::move(first.snapshot), {child});
	auto b = memo.InsertGroupExpression(std::move(second.snapshot), {child});
	REQUIRE(a.group != b.group);
	REQUIRE(a.expression != b.expression);
	REQUIRE(memo.GetChildGroups(a.expression) == memo.GetChildGroups(b.expression));
	con.Rollback();
}

TEST_CASE("CBO top key statistics do not treat key limit as a row or domain bound", "[cbo][cbo_top_key_state]") {
	DuckDB db(nullptr);
	Connection con(db);
	InitializeTopKeyInput(con);
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindNativeTopKeyPlan(con, binder);
	auto node = std::move(FindUnaryTopKeyOwner(logical));
	const auto limit = node->Cast<LogicalTopKeyFilter>().limit;
	auto original = node->Cast<LogicalTopKeyFilter>().dynamic_filter;
	REQUIRE(original);
	original->SetValue(Value::BIGINT(-1));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(node));
	auto child = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root))[0];
	for (idx_t work : {idx_t(0), idx_t(1000000)}) {
		SearchBudget budget(*con.context, work);
		NativeStatisticsProvider provider(*con.context, memo, budget);
		auto input = provider.GetGroupStatistics(child);
		REQUIRE(input.GetEstimatedRows() == 5000);
		REQUIRE(input.relation.columns[0].current_domain.distinct_count.GetDouble() > double(limit));
		auto output = provider.GetGroupStatistics(root);
		REQUIRE(output.GetEstimatedRows() == input.GetEstimatedRows());
		REQUIRE(output.relation.max_cardinality.IsValid() == input.relation.max_cardinality.IsValid());
		if (input.relation.max_cardinality.IsValid()) {
			REQUIRE(output.relation.max_cardinality.GetIndex() == input.relation.max_cardinality.GetIndex());
		}
		REQUIRE(output.relation.columns[0].current_domain.distinct_count.HasSameRepresentation(
		    input.relation.columns[0].current_domain.distinct_count));
		REQUIRE(original->initialized.load());
	}
	con.Rollback();
}

TEST_CASE("CBO top key statistics preserve native column ranges and nullability", "[cbo][cbo_top_key_state]") {
	for (bool nullable : {false, true}) {
		DuckDB db(nullptr);
		Connection con(db);
		InitializeTopKeyInput(con, 5000, nullable);
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto logical = BindNativeTopKeyPlan(con, binder);
		auto node = std::move(FindUnaryTopKeyOwner(logical));
		auto original = node->Cast<LogicalTopKeyFilter>().dynamic_filter;
		REQUIRE(original);
		original->SetValue(Value::BIGINT(-1));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(node));
		auto child = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root))[0];
		for (idx_t work : {idx_t(0), idx_t(1000000)}) {
			INFO("nullable=" << nullable << ", work=" << work);
			SearchBudget budget(*con.context, work);
			NativeStatisticsProvider provider(*con.context, memo, budget);
			auto input = provider.GetGroupStatistics(child);
			REQUIRE(input.columns[0].statistics);
			REQUIRE(NumericStats::GetMin<int64_t>(*input.columns[0].statistics) == 0);
			REQUIRE(NumericStats::GetMax<int64_t>(*input.columns[0].statistics) == 999);
			REQUIRE(input.columns[0].statistics->CanHaveNull() == nullable);
			auto output = provider.GetGroupStatistics(root);
			REQUIRE(output.columns[0].statistics);
			REQUIRE(NumericStats::GetMin<int64_t>(*output.columns[0].statistics) == 0);
			REQUIRE(NumericStats::GetMax<int64_t>(*output.columns[0].statistics) == 999);
			REQUIRE(output.columns[0].statistics->CanHaveNull() == nullable);
			REQUIRE(original->initialized.load());
		}
		con.Rollback();
	}
}

TEST_CASE("CBO top key snapshots reject malformed key and limit parameters", "[cbo][cbo_top_key_state]") {
	for (bool empty_keys : {false, true}) {
		DuckDB db(nullptr);
		Connection con(db);
		InitializeTopKeyInput(con);
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto logical = BindNativeTopKeyPlan(con, binder);
		auto node = std::move(FindUnaryTopKeyOwner(logical));
		auto &filter = node->Cast<LogicalTopKeyFilter>();
		REQUIRE_FALSE(filter.orders.empty());
		REQUIRE(filter.limit == 4);
		auto original = filter.dynamic_filter;
		REQUIRE(original);
		original->SetValue(Value::BIGINT(-1));
		if (empty_keys) {
			filter.orders.clear();
		} else {
			filter.limit = 0;
		}
		INFO("empty_keys=" << empty_keys);
		CHECK_THROWS_MATCHES(NativeOperatorSnapshot::ValidateSupportedOperator(*node), std::exception,
		                     ExceptionMatches(ExceptionType::NOT_IMPLEMENTED, Catch::Contains("malformed TopKey")));
		CHECK_THROWS_MATCHES(NativeOperatorSnapshot::CaptureOperator(std::move(node)), std::exception,
		                     ExceptionMatches(ExceptionType::NOT_IMPLEMENTED, Catch::Contains("malformed TopKey")));
		REQUIRE(original->initialized.load());
		con.Rollback();
	}
}

TEST_CASE("CBO top key imports retain atomic depth and node limits", "[cbo][cbo_top_key_state]") {
	for (bool depth_limit : {false, true}) {
		DuckDB db(nullptr);
		Connection con(db);
		InitializeTopKeyInput(con);
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto logical = BindNativeTopKeyPlan(con, binder);
		auto node = std::move(FindUnaryTopKeyOwner(logical));
		auto original = node->Cast<LogicalTopKeyFilter>().dynamic_filter;
		REQUIRE(original);
		original->SetValue(Value::BIGINT(-1));
		Memo memo(depth_limit ? 1 : 1000, depth_limit ? 100000 : 1);
		const auto version = memo.GetVersion();
		INFO("depth_limit=" << depth_limit);
		REQUIRE_THROWS_MATCHES(memo.InsertLogicalPlan(std::move(node)), std::exception,
		                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("limit exceeded")));
		REQUIRE(memo.GetGroupCount() == 0);
		REQUIRE(memo.GetExpressionCount() == 0);
		REQUIRE(memo.GetVersion() == version);
		REQUIRE(original->initialized.load());
		con.Rollback();
	}
}

TEST_CASE("CBO rejects top key plans without a matching complete upper region", "[cbo][cbo_top_key_state]") {
	for (idx_t mode = 0; mode < 5; mode++) {
		DuckDB db(nullptr);
		Connection con(db);
		InitializeTopKeyInput(con, 5000, true);
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto logical = BindNativeTopKeyPlan(con, binder);
		auto &owner = FindUnaryTopNOwner(logical);
		auto &topn = owner->Cast<LogicalTopN>();
		auto &filter = FindLogicalTopKey(*logical);
		REQUIRE(topn.limit == 3);
		REQUIRE(topn.offset == 1);
		REQUIRE(filter.limit == 4);
		REQUIRE(topn.orders[0].type == OrderType::ASCENDING);
		REQUIRE(topn.orders[0].null_order == OrderByNullType::NULLS_LAST);
		auto original = filter.dynamic_filter;
		REQUIRE(original);
		REQUIRE_FALSE(original->initialized.load());
		if (mode == 0) {
			auto child = std::move(owner->children[0]);
			owner = std::move(child);
		} else if (mode == 1) {
			topn.limit = 5;
		} else if (mode == 2) {
			topn.orders[0].type = OrderType::DESCENDING;
		} else if (mode == 3) {
			topn.orders[0].null_order = OrderByNullType::NULLS_FIRST;
		} else {
			REQUIRE(topn.children[0]->GetColumnBindings().size() == 2);
			auto &reference = topn.orders[0].expression->Cast<BoundColumnRefExpression>();
			auto binding = reference.Binding();
			binding.column_index = ProjectionIndex(1);
			topn.orders[0].expression = reference.WithBinding(binding);
		}
		logical->ResolveOperatorTypes();
		INFO("invalid_pair_mode=" << mode);
		vector<NativeTopKeyPair> pairs;
		REQUIRE_FALSE(GroupByTopKey::DescribeExistingPairs(*logical, pairs));
		REQUIRE(pairs.empty());
		REQUIRE_FALSE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
		REQUIRE(filter.dynamic_filter.get() == original.get());
		REQUIRE_FALSE(original->initialized.load());
		REQUIRE(HasTopKeyReceiver(FindUnaryTopKeyScan(logical)->Cast<LogicalGet>().table_filters, original));
		con.Rollback();
	}
}

TEST_CASE("Shared top key descriptions bound expansion and retain interrupt checkpoints", "[cbo][cbo_top_key_state]") {
	for (idx_t mode = 0; mode < 3; mode++) {
		DuckDB db(nullptr);
		Connection con(db);
		InitializeTopKeyInput(con);
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto logical = BindNativeTopKeyPlan(con, binder);
		auto root = std::move(FindUnaryTopNOwner(logical));
		auto original = FindLogicalTopKey(*root).dynamic_filter;
		REQUIRE(original);
		original->SetValue(Value::BIGINT(-1));
		vector<NativeTopKeyPair> pairs;
		INFO("description_limit_mode=" << mode);
		if (mode == 0) {
			REQUIRE_THROWS_MATCHES(
			    GroupByTopKey::DescribeExistingPairs(*root, pairs, []() { throw InterruptException(); }),
			    std::exception, ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("Interrupted")));
		} else {
			auto &topn = root->Cast<LogicalTopN>();
			const idx_t levels = mode == 1 ? 1000 : 45;
			for (idx_t i = 0; i < levels; i++) {
				auto child = std::move(topn.children[0]);
				auto bindings = child->GetColumnBindings();
				REQUIRE(bindings.size() == 2);
				vector<unique_ptr<Expression>> expressions;
				for (idx_t column = 0; column < bindings.size(); column++) {
					auto reference = make_uniq<BoundColumnRefExpression>(child->types[column], bindings[column]);
					if (mode == 2 && column == 0) {
						expressions.push_back(make_uniq<BoundOperatorExpression>(ExpressionType::OPERATOR_COALESCE,
						                                                         child->types[column],
						                                                         reference->Copy(), reference->Copy()));
					} else {
						expressions.push_back(std::move(reference));
					}
				}
				auto projection = make_uniq<LogicalProjection>(binder->GenerateTableIndex(), std::move(expressions));
				projection->types = child->types;
				projection->children.push_back(std::move(child));
				topn.orders[0].expression = make_uniq<BoundColumnRefExpression>(
				    projection->types[0], ColumnBinding(projection->table_index, ProjectionIndex(0)));
				topn.children[0] = std::move(projection);
			}
			REQUIRE_FALSE(GroupByTopKey::DescribeExistingPairs(*root, pairs));
		}
		REQUIRE(pairs.empty());
		REQUIRE(original->initialized.load());
		con.Rollback();
	}
}

TEST_CASE("Native dynamic filter descriptions bind independent state only after freezing targets",
          "[cbo][cbo_top_key_state]") {
	DuckDB db(nullptr);
	Connection con(db);
	InitializeTopKeyInput(con);
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindNativeTopKeyPlan(con, binder);
	auto &filter = FindLogicalTopKey(*logical);
	auto original = filter.dynamic_filter;
	REQUIRE(original);
	original->SetValue(Value::BIGINT(-1));
	auto &key = filter.orders[0].expression->Cast<BoundColumnRefExpression>();
	auto &input = *filter.children[0];
	auto before = FindUnaryTopKeyScan(logical)->Cast<LogicalGet>().table_filters.Copy();
	auto description = TopN::DescribeDynamicFilterIntoScans(*con.context, input, key.Binding(), key.GetReturnType(),
	                                                        false, ExpressionType::COMPARE_LESSTHANOREQUALTO);
	REQUIRE(description);
	REQUIRE(description->TargetCount() == 1);
	REQUIRE(description->GetKeyType() == LogicalType::BIGINT);
	REQUIRE(FindUnaryTopKeyScan(logical)->Cast<LogicalGet>().table_filters.Equals(*before));
	REQUIRE(original->initialized.load());
	auto copied = description->Copy();
	auto first = TopN::BindDynamicFilterIntoScans(*con.context, input, *description);
	auto second = TopN::BindDynamicFilterIntoScans(*con.context, input, *copied);
	REQUIRE(first.get() != second.get());
	REQUIRE(first.get() != original.get());
	REQUIRE(second.get() != original.get());
	REQUIRE_FALSE(first->initialized.load());
	REQUIRE_FALSE(second->initialized.load());
	auto &scan = FindUnaryTopKeyScan(logical)->Cast<LogicalGet>();
	REQUIRE(HasTopKeyReceiver(scan.table_filters, first));
	REQUIRE(HasTopKeyReceiver(scan.table_filters, second));
	first->SetValue(Value::BIGINT(100));
	REQUIRE_FALSE(second->initialized.load());
	REQUIRE(original->initialized.load());
	con.Rollback();
}

TEST_CASE("Frozen native dynamic filter placements reject changed source signatures", "[cbo][cbo_top_key_state]") {
	DuckDB db(nullptr);
	Connection con(db);
	InitializeTopKeyInput(con);
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindNativeTopKeyPlan(con, binder);
	auto &filter = FindLogicalTopKey(*logical);
	auto &key = filter.orders[0].expression->Cast<BoundColumnRefExpression>();
	auto description =
	    TopN::DescribeDynamicFilterIntoScans(*con.context, *filter.children[0], key.Binding(), key.GetReturnType(),
	                                         true, ExpressionType::COMPARE_LESSTHANOREQUALTO);
	REQUIRE(description);
	auto &scan = FindUnaryTopKeyScan(logical)->Cast<LogicalGet>();
	auto before = scan.table_filters.Copy();
	NativeDynamicFilterPlan empty;
	REQUIRE_THROWS_MATCHES(
	    TopN::BindDynamicFilterIntoScans(*con.context, *filter.children[0], empty), std::exception,
	    ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("Frozen dynamic filter placement")));
	scan.function.SetName("changed_frozen_scan");
	REQUIRE_THROWS_MATCHES(
	    TopN::BindDynamicFilterIntoScans(*con.context, *filter.children[0], *description), std::exception,
	    ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("Frozen dynamic filter placement")));
	REQUIRE(scan.table_filters.Equals(*before));
	con.Rollback();
}

TEST_CASE("Native dynamic filter descriptions outlive source planning owners", "[cbo][cbo_top_key_state]") {
	DuckDB db(nullptr);
	Connection con(db);
	InitializeTopKeyInput(con);
	con.BeginTransaction();
	unique_ptr<NativeDynamicFilterPlan> description;
	unique_ptr<LogicalOperator> independent;
	shared_ptr<DynamicFilterData> original;
	{
		shared_ptr<Binder> binder;
		auto logical = BindNativeTopKeyPlan(con, binder);
		auto &filter = FindLogicalTopKey(*logical);
		original = filter.dynamic_filter;
		REQUIRE(original);
		original->SetValue(Value::BIGINT(-1));
		auto &key = filter.orders[0].expression->Cast<BoundColumnRefExpression>();
		description =
		    TopN::DescribeDynamicFilterIntoScans(*con.context, *filter.children[0], key.Binding(), key.GetReturnType(),
		                                         true, ExpressionType::COMPARE_LESSTHANOREQUALTO);
		REQUIRE(description);
		auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(FindUnaryTopKeyScan(logical)));
		independent = captured.snapshot->CopyOperatorWithoutChildren();
	}
	auto fresh = TopN::BindDynamicFilterIntoScans(*con.context, *independent, *description);
	REQUIRE(fresh.get() != original.get());
	REQUIRE_FALSE(fresh->initialized.load());
	REQUIRE(original->initialized.load());
	auto &scan = independent->Cast<LogicalGet>();
	REQUIRE_FALSE(HasTopKeyReceiver(scan.table_filters, original));
	REQUIRE(HasTopKeyReceiver(scan.table_filters, fresh));
	con.Rollback();
}

namespace {
unique_ptr<LogicalOperator> CopyOwnedTopKeySubtree(Connection &con, shared_ptr<DynamicFilterData> &original) {
	shared_ptr<Binder> binder;
	auto native = BindNativeTopKeyPlan(con, binder);
	original = FindLogicalTopKey(*native).dynamic_filter;
	REQUIRE(original);
	original->SetValue(Value::BIGINT(-1));
	auto subtree = std::move(FindUnaryTopKeyOwner(native));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(subtree));
	SearchBudget budget(*con.context, 0);
	return memo.ExtractLogicalPlan(root, *binder, budget);
}
} // namespace

TEST_CASE("Frozen top key recipes bind modes and reject different producer receiver links",
          "[cbo][cbo_top_key_state]") {
	for (bool dynamic : {false, true}) {
		DuckDB db(nullptr);
		Connection con(db);
		InitializeTopKeyInput(con);
		con.BeginTransaction();
		shared_ptr<DynamicFilterData> original;
		auto selected = CopyOwnedTopKeySubtree(con, original);
		auto &filter = FindLogicalTopKey(*selected);
		REQUIRE_FALSE(filter.dynamic_filter);
		NativeTopKeyRecipe recipe(*con.context, filter, dynamic);
		REQUIRE(recipe.HasDynamicFilter() == dynamic);
		recipe.Bind(*con.context, filter);
		REQUIRE_NOTHROW(recipe.Validate(*con.context, filter));
		REQUIRE(original->initialized.load());
		if (dynamic) {
			auto fresh = filter.dynamic_filter;
			REQUIRE(fresh);
			REQUIRE(fresh.get() != original.get());
			REQUIRE_FALSE(fresh->initialized.load());
			REQUIRE(HasTopKeyReceiver(FindUnaryTopKeyScan(selected)->Cast<LogicalGet>().table_filters, fresh));
			REQUIRE_THROWS_MATCHES(recipe.Bind(*con.context, filter), std::exception,
			                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("already owns")));
			filter.dynamic_filter =
			    make_shared_ptr<DynamicFilterData>(ExpressionType::COMPARE_LESSTHANOREQUALTO, Value::BIGINT(0));
			REQUIRE_THROWS_MATCHES(recipe.Validate(*con.context, filter), std::exception,
			                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("receiver changed")));
			filter.dynamic_filter = fresh;
			REQUIRE_NOTHROW(recipe.Validate(*con.context, filter));
		} else {
			REQUIRE_FALSE(filter.dynamic_filter);
		}
		con.Rollback();
	}
}

TEST_CASE("Frozen top key recipes reject changed keys schemas context and statement scope",
          "[cbo][cbo_top_key_state]") {
	DuckDB db(nullptr);
	Connection con(db);
	InitializeTopKeyInput(con);
	con.BeginTransaction();
	shared_ptr<DynamicFilterData> original;
	auto selected = CopyOwnedTopKeySubtree(con, original);
	auto &filter = FindLogicalTopKey(*selected);
	NativeTopKeyRecipe recipe(*con.context, filter, false);
	recipe.Bind(*con.context, filter);
	filter.limit++;
	REQUIRE_THROWS_MATCHES(recipe.Validate(*con.context, filter), std::exception,
	                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("parameters or schema")));
	filter.limit--;
	auto null_order = filter.orders[0].null_order;
	filter.orders[0].null_order = OrderByNullType::NULLS_FIRST;
	REQUIRE_THROWS_MATCHES(recipe.Validate(*con.context, filter), std::exception,
	                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("key program")));
	filter.orders[0].null_order = null_order;
	auto type = filter.types[0];
	filter.types[0] = LogicalType::INTEGER;
	REQUIRE_THROWS_MATCHES(recipe.Validate(*con.context, filter), std::exception,
	                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("parameters or schema")));
	filter.types[0] = type;
	Connection other(db);
	other.BeginTransaction();
	REQUIRE_THROWS_MATCHES(recipe.Validate(*other.context, filter), std::exception,
	                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("context changed")));
	other.Rollback();
	REQUIRE_NOTHROW(recipe.Validate(*con.context, filter));
	REQUIRE_NO_FAIL(con.Query("SET threads=2"));
	REQUIRE_THROWS_MATCHES(recipe.Validate(*con.context, filter), std::exception,
	                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("context changed")));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_THROWS_MATCHES(recipe.Validate(*con.context, filter), std::exception,
	                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("context changed")));
	REQUIRE(original->initialized.load());
	con.Rollback();
}

TEST_CASE("Native TopN descriptions retain upper boundary targets across validated top key pairs",
          "[cbo][cbo_top_key_state]") {
	for (bool descending : {false, true}) {
		for (bool nulls_first : {false, true}) {
			for (bool multiple_keys : {false, true}) {
				CAPTURE(descending, nulls_first, multiple_keys);
				DuckDB db(nullptr);
				Connection con(db);
				InitializeTopKeyInput(con, 5000, true);
				if (multiple_keys) {
					REQUIRE_NO_FAIL(con.Query("ALTER TABLE cbo_top_key_source ADD COLUMN g BIGINT DEFAULT 0; "
					                          "UPDATE cbo_top_key_source SET g=(rowid//1000)%2"));
				}
				con.BeginTransaction();
				shared_ptr<Binder> binder;
				const string direction = descending ? " DESC" : " ASC";
				const string nulls = nulls_first ? " NULLS FIRST" : " NULLS LAST";
				auto logical =
				    BindNativeTopKeyPlan(con, binder,
				                         "SELECT k,count(*) FROM cbo_top_key_source GROUP BY k" +
				                             string(multiple_keys ? ",g" : "") + " ORDER BY k" + direction + nulls +
				                             (multiple_keys ? ",count(*) DESC" : "") + " LIMIT 3 OFFSET 1");
				auto &topn = FindUnaryTopNOwner(logical)->Cast<LogicalTopN>();
				REQUIRE(topn.orders.size() == (multiple_keys ? 2 : 1));
				auto &lower = FindLogicalTopKey(*logical);
				auto old_upper = topn.dynamic_filter;
				auto old_lower = lower.dynamic_filter;
				REQUIRE(old_upper);
				REQUIRE(old_lower);
				REQUIRE(old_upper.get() != old_lower.get());
				const auto expected_comparison = descending
				                                     ? (multiple_keys ? ExpressionType::COMPARE_GREATERTHANOREQUALTO
				                                                      : ExpressionType::COMPARE_GREATERTHAN)
				                                     : (multiple_keys ? ExpressionType::COMPARE_LESSTHANOREQUALTO
				                                                      : ExpressionType::COMPARE_LESSTHAN);
				REQUIRE(old_upper->comparison_type == expected_comparison);
				old_upper->SetValue(Value::BIGINT(-1));
				old_lower->SetValue(Value::BIGINT(-1));
				auto &scan = FindUnaryTopKeyScan(logical)->Cast<LogicalGet>();
				REQUIRE(HasTopKeyReceiver(scan.table_filters, old_upper));
				REQUIRE(HasTopKeyReceiver(scan.table_filters, old_lower));
				auto &key = topn.orders[0].expression->Cast<BoundColumnRefExpression>();
				REQUIRE_FALSE(TopN::DescribeDynamicFilterIntoScans(*con.context, *topn.children[0], key.Binding(),
				                                                   key.GetReturnType(), nulls_first,
				                                                   old_upper->comparison_type));
				auto description = TopN::DescribeDynamicFilters(*con.context, topn);
				REQUIRE(description);
				REQUIRE(description->TargetCount() == 1);
				REQUIRE(topn.dynamic_filter.get() == old_upper.get());
				REQUIRE(lower.dynamic_filter.get() == old_lower.get());
				auto copy = description->Copy();
				auto first = TopN::BindDynamicFilters(*con.context, topn, *description);
				auto second = TopN::BindDynamicFilters(*con.context, topn, *copy);
				REQUIRE(first.get() != second.get());
				REQUIRE(first.get() != old_upper.get());
				REQUIRE(first.get() != old_lower.get());
				REQUIRE(first->comparison_type == old_upper->comparison_type);
				REQUIRE_FALSE(first->initialized.load());
				REQUIRE_FALSE(second->initialized.load());
				REQUIRE(HasTopKeyReceiver(scan.table_filters, first));
				REQUIRE(HasTopKeyReceiver(scan.table_filters, second));
				REQUIRE_NOTHROW(TopN::ValidateDynamicFilters(*con.context, topn, *description, first));
				REQUIRE_NOTHROW(TopN::ValidateDynamicFilters(*con.context, topn, *copy, second));
				first->SetValue(Value::BIGINT(100));
				REQUIRE_FALSE(second->initialized.load());
				REQUIRE(old_upper->initialized.load());
				REQUIRE(old_lower->initialized.load());
				auto receivers = [&]() {
					vector<shared_ptr<DynamicFilterData>> result;
					scan.table_filters.VisitFilters([&](const TableFilter &entry, array_ptr<const ProjectionIndex>) {
						CollectTopKeyFilterData(
						    *ExpressionFilter::GetExpressionFilter(entry, "TopN test receivers").expr, result);
					});
					return result;
				};
				auto before_rejection = receivers();
				auto previous_null_order = lower.orders[0].null_order;
				lower.orders[0].null_order = nulls_first ? OrderByNullType::NULLS_LAST : OrderByNullType::NULLS_FIRST;
				REQUIRE_FALSE(TopN::DescribeDynamicFilters(*con.context, topn));
				REQUIRE_THROWS_MATCHES(TopN::BindDynamicFilters(*con.context, topn, *description), std::exception,
				                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("placement")));
				REQUIRE(receivers() == before_rejection);
				lower.orders[0].null_order = previous_null_order;
				const auto previous_order = topn.orders[0].type;
				topn.orders[0].type = descending ? OrderType::ASCENDING : OrderType::DESCENDING;
				lower.orders[0].type = topn.orders[0].type;
				REQUIRE(TopN::DescribeDynamicFilters(*con.context, topn));
				REQUIRE_THROWS_MATCHES(TopN::BindDynamicFilters(*con.context, topn, *description), std::exception,
				                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("placement")));
				REQUIRE(receivers() == before_rejection);
				topn.orders[0].type = previous_order;
				lower.orders[0].type = previous_order;
				REQUIRE_NOTHROW(TopN::ValidateDynamicFilters(*con.context, topn, *description, first));
				con.Rollback();
			}
		}
	}
}

TEST_CASE("CBO native TopN snapshots rebuild independent executable boundaries",
          "[cbo][cbo_top_key_state][cbo_topn_state]") {
	DuckDB db(nullptr);
	Connection con(db);
	InitializeTopKeyInput(con);
	const string sql = "SELECT k FROM cbo_top_key_source ORDER BY k LIMIT 3 OFFSET 1";
	vector<unique_ptr<PreparedStatement>> prepared;
	for (idx_t i = 0; i < 2; i++) {
		auto statement = con.Prepare(sql);
		REQUIRE_FALSE(statement->HasError());
		prepared.push_back(std::move(statement));
	}
	vector<optional_ptr<PhysicalOperator>> roots;
	vector<shared_ptr<DynamicFilterData>> filters;
	shared_ptr<DynamicFilterData> original;
	con.BeginTransaction();
	{
		shared_ptr<Binder> binder;
		auto logical = BindNativeTopKeyPlan(con, binder, sql);
		auto &native = FindUnaryTopNOwner(logical)->Cast<LogicalTopN>();
		REQUIRE(native.limit == 3);
		REQUIRE(native.offset == 1);
		original = native.dynamic_filter;
		REQUIRE(original);
		REQUIRE(HasTopKeyReceiver(FindUnaryTopKeyScan(logical)->Cast<LogicalGet>().table_filters, original));
		original->SetValue(Value::BIGINT(-1));
		REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(logical));
		{
			SearchBudget budget(*con.context, 0);
			auto detached = memo.ExtractLogicalPlan(root, *binder, budget);
			REQUIRE_FALSE(FindUnaryTopNOwner(detached)->Cast<LogicalTopN>().dynamic_filter);
			REQUIRE_FALSE(HasTopKeyReceiver(FindUnaryTopKeyScan(detached)->Cast<LogicalGet>().table_filters, original));
			REQUIRE(original->initialized.load());
		}
		idx_t index = 0;
		for (idx_t limit : {idx_t(0), idx_t(1000000)}) {
			CAPTURE(limit);
			SearchBudget budget(*con.context, limit);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics);
			SearchEngine engine(memo, statistics, budget, provider);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			SearchEnvironment environment;
			environment.resources.max_threads = 1;
			environment.topology.workers_per_host = 1;
			auto selected = engine.Optimize(root, required, environment);
			REQUIRE(selected.best);
			auto artifact =
			    NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider, budget, *binder);
			artifact = NativePlanSelection::WithLogicalView(
			    std::move(artifact),
			    [&](LogicalOperator &logical) {
				    auto &chosen = FindLogicalTopN(logical);
				    REQUIRE(chosen.dynamic_filter);
				    REQUIRE(chosen.dynamic_filter.get() != original.get());
				    REQUIRE_FALSE(chosen.dynamic_filter->initialized.load());
			    },
			    [&]() { budget.RecordMandatoryWork(); });
			auto physical = SealAndTranslate(*con.context, std::move(artifact));
			auto &topn = FindPhysicalTopN(physical->Root());
			REQUIRE(topn.dynamic_filter);
			REQUIRE(topn.dynamic_filter.get() != original.get());
			REQUIRE_FALSE(topn.dynamic_filter->initialized.load());
			REQUIRE(HasPhysicalTopKeyReceiver(physical->Root(), topn.dynamic_filter));
			REQUIRE_FALSE(HasPhysicalTopKeyReceiver(physical->Root(), original));
			if (!filters.empty()) {
				REQUIRE(topn.dynamic_filter.get() != filters[0].get());
				REQUIRE_FALSE(HasPhysicalTopKeyReceiver(physical->Root(), filters[0]));
			}
			filters.push_back(topn.dynamic_filter);
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared[index]->GetName()));
			owner.physical_plan = std::move(physical);
			owner.properties.always_require_rebind = false;
			roots.push_back(owner.physical_plan->Root());
			index++;
			if (!limit) {
				REQUIRE(budget.GetConsumedWork() == 0);
			}
		}
	}
	con.Commit();
	for (idx_t index = 0; index < prepared.size(); index++) {
		CAPTURE(index);
		REQUIRE_FALSE(filters[index]->initialized.load());
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			CAPTURE(repeat);
			filters[index]->SetValue(Value::BIGINT(-1));
			auto &config = ClientConfig::GetConfig(*con.context);
			config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
				REQUIRE(&data.physical_plan->Root() == roots[index].get());
				return PhysicalResultCollector::GetResultCollector(context, data);
			};
			auto result = prepared[index]->Execute();
			config.get_result_collector = nullptr;
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->Collection().Count() == 3);
			auto rows = result->Collection().GetRows();
			for (idx_t row = 0; row < 3; row++) {
				REQUIRE(rows.GetValue(0, row).GetValue<int64_t>() == 0);
			}
			REQUIRE(original->initialized.load());
			if (!index) {
				REQUIRE_FALSE(filters[1]->initialized.load());
			}
		}
	}
}

TEST_CASE("Frozen TopN recipes validate modes parameters and planning scope",
          "[cbo][cbo_top_key_state][cbo_topn_state]") {
	for (bool dynamic : {false, true}) {
		DuckDB db(nullptr);
		Connection con(db);
		InitializeTopKeyInput(con);
		con.BeginTransaction();
		shared_ptr<Binder> binder;
		auto logical = BindNativeTopKeyPlan(con, binder,
		                                    "SELECT k FROM cbo_top_key_source ORDER BY " +
		                                        string(dynamic ? "k" : "[k]") + " LIMIT 3 OFFSET 1");
		auto original = FindUnaryTopNOwner(logical)->Cast<LogicalTopN>().dynamic_filter;
		REQUIRE(bool(original) == dynamic);
		if (original) {
			original->SetValue(Value::BIGINT(-1));
		}
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(logical));
		SearchBudget budget(*con.context, 0);
		auto owned = memo.ExtractLogicalPlan(root, *binder, budget);
		auto &topn = FindUnaryTopNOwner(owned)->Cast<LogicalTopN>();
		NativeTopNRecipe recipe(*con.context, topn);
		REQUIRE(recipe.HasDynamicFilter() == dynamic);
		recipe.Bind(*con.context, topn);
		REQUIRE_NOTHROW(recipe.Validate(*con.context, topn));
		if (dynamic) {
			auto fresh = topn.dynamic_filter;
			REQUIRE(fresh.get() != original.get());
			REQUIRE_FALSE(fresh->initialized.load());
			REQUIRE_THROWS_MATCHES(recipe.Bind(*con.context, topn), std::exception,
			                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("already owns")));
			topn.dynamic_filter =
			    make_shared_ptr<DynamicFilterData>(ExpressionType::COMPARE_LESSTHAN, Value::BIGINT(0));
			REQUIRE_THROWS_MATCHES(recipe.Validate(*con.context, topn), std::exception,
			                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("receiver changed")));
			topn.dynamic_filter = fresh;
			REQUIRE(original->initialized.load());
		}
		topn.limit++;
		REQUIRE_THROWS_MATCHES(recipe.Validate(*con.context, topn), std::exception,
		                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("parameters or schema")));
		topn.limit--;
		topn.offset++;
		REQUIRE_THROWS_MATCHES(recipe.Validate(*con.context, topn), std::exception,
		                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("parameters or schema")));
		topn.offset--;
		auto original_offset = topn.unpruned_offset;
		topn.unpruned_offset = optional_idx(7);
		REQUIRE_THROWS_MATCHES(recipe.Validate(*con.context, topn), std::exception,
		                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("parameters or schema")));
		topn.unpruned_offset = original_offset;
		auto null_order = topn.orders[0].null_order;
		topn.orders[0].null_order = OrderByNullType::NULLS_FIRST;
		REQUIRE_THROWS_MATCHES(recipe.Validate(*con.context, topn), std::exception,
		                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("key program")));
		topn.orders[0].null_order = null_order;
		Connection other(db);
		other.BeginTransaction();
		REQUIRE_THROWS_MATCHES(recipe.Validate(*other.context, topn), std::exception,
		                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("context changed")));
		other.Rollback();
		REQUIRE_NOTHROW(recipe.Validate(*con.context, topn));
		REQUIRE_NO_FAIL(con.Query("SET threads=2"));
		REQUIRE_THROWS_MATCHES(recipe.Validate(*con.context, topn), std::exception,
		                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("context changed")));
		REQUIRE_NO_FAIL(con.Query("SET threads=1"));
		REQUIRE_THROWS_MATCHES(recipe.Validate(*con.context, topn), std::exception,
		                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("context changed")));
		con.Rollback();
	}
}

TEST_CASE("Frozen native boundary scopes reject another table in the same catalog version",
          "[cbo][cbo_top_key_state][cbo_topn_state]") {
	DuckDB db(nullptr);
	Connection con(db);
	InitializeTopKeyInput(con);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cbo_top_key_other AS SELECT k FROM cbo_top_key_source"));
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindNativeTopKeyPlan(con, binder, "SELECT k FROM cbo_top_key_source ORDER BY k LIMIT 3 OFFSET 1");
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(logical));
	SearchBudget budget(*con.context, 0);
	auto owned = memo.ExtractLogicalPlan(root, *binder, budget);
	auto &topn = FindUnaryTopNOwner(owned)->Cast<LogicalTopN>();
	NativeTopNRecipe recipe(*con.context, topn);
	recipe.Bind(*con.context, topn);
	REQUIRE_NOTHROW(recipe.Validate(*con.context, topn));
	shared_ptr<Binder> other_binder;
	auto other = BindNativeTopKeyPlan(con, other_binder, "SELECT k FROM cbo_top_key_other ORDER BY k LIMIT 3 OFFSET 1");
	auto &scan = FindUnaryTopKeyScan(owned)->Cast<LogicalGet>();
	auto &other_scan = FindUnaryTopKeyScan(other)->Cast<LogicalGet>();
	REQUIRE(scan.GetTable().get() != other_scan.GetTable().get());
	auto original_bind_data = scan.bind_data;
	scan.bind_data = other_scan.bind_data;
	REQUIRE_THROWS_MATCHES(recipe.Validate(*con.context, topn), std::exception,
	                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("catalog identity or version")));
	scan.bind_data = std::move(original_bind_data);
	REQUIRE_NOTHROW(recipe.Validate(*con.context, topn));
	con.Rollback();
}

TEST_CASE("Native TopKey memory includes fixed cache and worker key state without a row bound",
          "[cbo][cbo_top_key_state]") {
	auto small = DescribeNativeTopKeyMemory({LogicalType::BIGINT}, 1, 1);
	auto large = DescribeNativeTopKeyMemory({LogicalType::BIGINT}, 1000000, 1);
	auto workers = DescribeNativeTopKeyMemory({LogicalType::BIGINT}, 1, 4);
	REQUIRE(small.initial_bytes >= 4096 * sizeof(hash_t));
	REQUIRE(small.peak_bytes > small.initial_bytes);
	REQUIRE(large.initial_bytes == small.initial_bytes);
	REQUIRE(large.peak_bytes > small.peak_bytes);
	REQUIRE(workers.initial_bytes == small.initial_bytes);
	REQUIRE(workers.peak_bytes > small.peak_bytes);
	REQUIRE_FALSE(small.variable_width);
	REQUIRE(small.key_bytes == 9);
	auto strings = DescribeNativeTopKeyMemory({LogicalType::VARCHAR}, 4, 1);
	REQUIRE(strings.variable_width);
	auto nested = DescribeNativeTopKeyMemory({LogicalType::LIST(LogicalType::BIGINT)}, 4, 1);
	REQUIRE(nested.variable_width);
	REQUIRE_THROWS_MATCHES(DescribeNativeTopKeyMemory({}, 4, 1), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("description")));
	REQUIRE_THROWS_MATCHES(DescribeNativeTopKeyMemory({LogicalType::BIGINT}, 0, 1), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("description")));
	REQUIRE_THROWS_MATCHES(DescribeNativeTopKeyMemory({LogicalType::BIGINT}, 4, 0), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("description")));
	LogicalType deep = LogicalType::BIGINT;
	for (idx_t i = 0; i < 1000; i++) {
		deep = LogicalType::LIST(deep);
	}
	REQUIRE_THROWS_MATCHES(DescribeNativeTopKeyMemory({deep}, 4, 1), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("traversal limit")));
}

TEST_CASE("TopKey key metadata resumes nested types without replaying or bypassing limits",
          "[cbo][cbo_top_key_resume]") {
	const vector<LogicalType> keys {LogicalType::BIGINT,
	                                LogicalType::STRUCT({{"a", LogicalType::LIST(LogicalType::INTEGER)},
	                                                     {"b", LogicalType::ARRAY(LogicalType::VARCHAR, 3)}})};
	auto expected = DescribeNativeTopKeyMemory(keys, 11, 4);
	NativeTopKeyMemoryBuilder builder;
	for (auto &key : keys) {
		builder.AddKey(key);
	}
	idx_t visited = 0;
	optional<NativeTopKeyMemory> memory;
	for (idx_t step = 0; step < 6; step++) {
		try {
			memory = builder.Describe(11, 1, [&]() {
				if (visited > step) {
					throw InterruptException();
				}
				visited++;
			});
		} catch (const InterruptException &) {
			REQUIRE(step < 5);
		}
	}
	REQUIRE(memory);
	CHECK(visited == 6);
	CHECK(memory->variable_width);
	CHECK(memory->key_bytes == expected.key_bytes);
	CHECK(memory->initial_bytes == expected.initial_bytes);
	CHECK(memory->PeakBytes(4) == expected.peak_bytes);
	REQUIRE_THROWS_MATCHES(memory->PeakBytes(0), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("description")));
	NativeTopKeyMemoryBuilder deep;
	LogicalType type = LogicalType::BIGINT;
	for (idx_t i = 0; i < 1000; i++) {
		type = LogicalType::LIST(type);
	}
	deep.AddKey(type);
	for (idx_t attempt = 0; attempt < 2; attempt++) {
		REQUIRE_THROWS_MATCHES(deep.Describe(1, 1, {}), std::exception,
		                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("traversal limit")));
	}
}

TEST_CASE("Native TopKey cost is streaming key work with nonspillable memory admission", "[cbo][cbo_top_key_state]") {
	auto memory = DescribeNativeTopKeyMemory({LogicalType::BIGINT}, 4, 1);
	CostInput input;
	input.operation = CostOperation::TOP_KEY_FILTER;
	input.output = {5000, 5000, 8, false, false};
	input.inputs = {input.output};
	input.retained_rows = 4;
	input.sort_key_bytes = memory.key_bytes;
	input.fixed_memory_bytes = memory.initial_bytes;
	input.top_key_memory_bytes = memory.peak_bytes;
	input.parallel = true;
	CostResources resources;
	resources.memory_limit_bytes = memory.peak_bytes + 1;
	resources.require_known_memory = true;
	CostEstimate child;
	child.total = 10;
	child.global_rows = child.local_rows = 5000;
	NativeCostModel model;
	auto estimate = model.Estimate(input, resources, {child});
	REQUIRE(estimate.feasible);
	REQUIRE(estimate.global_rows == 5000);
	REQUIRE(estimate.local_rows == 5000);
	REQUIRE(estimate.startup < estimate.total);
	REQUIRE(estimate.cpu_work > 5000);
	REQUIRE(estimate.read_bytes == 0);
	REQUIRE(estimate.write_bytes == 0);
	REQUIRE(estimate.spill_bytes == 0);
	REQUIRE(estimate.peak_memory_bytes == memory.peak_bytes);
	auto lower = model.GetLowerBound(input, resources);
	REQUIRE(lower.feasible);
	REQUIRE(lower.peak_memory_bytes == memory.initial_bytes);
	resources.memory_limit_bytes = memory.initial_bytes - 1;
	auto too_small = model.Estimate(input, resources, {child});
	REQUIRE_FALSE(too_small.feasible);
	REQUIRE(too_small.rejection == CostRejection::MEMORY);
	resources.memory_limit_bytes = memory.peak_bytes + 1;
	input.variable_state = true;
	auto unknown = model.Estimate(input, resources, {child});
	REQUIRE_FALSE(unknown.feasible);
	REQUIRE(unknown.rejection == CostRejection::UNKNOWN_MEMORY);
	input.variable_state = false;
	input.can_spill = true;
	REQUIRE_THROWS_MATCHES(model.Estimate(input, resources, {child}), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("without spill")));
}

TEST_CASE("TopKey costs consume complete selected statistics without changing source capacity",
          "[cbo][cbo_a5_top_key_cost]") {
	const auto multiple_sources = GENERATE(false, true);
	const auto limit = GENERATE(idx_t(0), idx_t(100000));
	CAPTURE(multiple_sources, limit);
	DuckDB db(nullptr);
	Connection con(db);
	InitializeTopKeyInput(con, 5001);
	const string sampled = "SELECT k FROM cbo_top_key_source USING SAMPLE 50 PERCENT (bernoulli,42)";
	const string source = "(" + sampled + (multiple_sources ? " UNION ALL " + sampled : "") + ") q";
	const string sql = "SELECT k,count(*) FROM " + source + " GROUP BY k ORDER BY k LIMIT 3 OFFSET 1";
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='compressed_materialization,group_by_top_key'"));
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='compressed_materialization'"));
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto logical = BindNativeTopKeyPlan(con, binder, sql);
	REQUIRE(FindLogicalTopKey(*logical).limit == 4);
	REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(logical));
	SearchBudget budget(*con.context, limit);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEnvironment environment;
	environment.resources.max_threads = 1;
	environment.topology.workers_per_host = 1;
	auto selected = engine.Optimize(root, required, environment);
	REQUIRE(selected.best);
	const double rows = multiple_sources ? 5001.0 : 2500.5;
	const idx_t plan_rows = multiple_sources ? 5001 : 2500;
	vector<shared_ptr<const CostContext>> pending {selected.best};
	idx_t checked = 0;
	while (!pending.empty()) {
		auto plan = pending.back();
		pending.pop_back();
		const auto &recipe = provider.GetParameters(*plan);
		if (recipe.implementation == NativePhysicalImplementation::TOP_KEY_FILTER) {
			checked++;
			REQUIRE(plan->statistics);
			REQUIRE(plan->baseline_statistics);
			REQUIRE(plan->children.size() == 1);
			CHECK(plan->statistics->GetCardinalityForCost().GetDouble() == rows);
			CHECK(plan->baseline_statistics->GetCardinalityForCost().GetDouble() == rows);
			CHECK(plan->input.inputs[0].global_rows == rows);
			CHECK(plan->input.output.global_rows == rows);
			CHECK(recipe.estimated_cardinality == plan_rows);
			SearchBudget control_budget(*con.context, 100000);
			auto candidate =
			    FirstSeedForTest(provider, plan->key->group, plan->key->required, environment, control_budget);
			REQUIRE(candidate);
			REQUIRE(candidate->pricing);
			auto child = make_shared_ptr<CostContext>(*plan->children[0]);
			child->cost.global_rows = 1000;
			child->cost.local_rows = 1000;
			auto owner = *plan;
			owner.children = {child};
			auto finalized = candidate->pricing.Evaluate(owner, control_budget, true);
			REQUIRE(finalized);
			CHECK(finalized->cost.inputs[0].global_rows == rows);
			CHECK(finalized->cost.inputs[0].local_rows == rows);
			CHECK(finalized->cost.output.global_rows == rows);
			CHECK(finalized->cost.output.local_rows == rows);
			CHECK(provider.GetParameters(*finalized).estimated_cardinality == plan_rows);
			REQUIRE(finalized->cost.top_key_memory_bytes);
			CHECK(*finalized->cost.top_key_memory_bytes == *plan->input.top_key_memory_bytes);
			for (idx_t missing = 0; missing < 4; missing++) {
				owner = *plan;
				child = make_shared_ptr<CostContext>(*plan->children[0]);
				owner.children = {child};
				if (missing == 0) {
					owner.statistics.reset();
				} else if (missing == 1) {
					owner.baseline_statistics.reset();
				} else if (missing == 2) {
					child->statistics.reset();
				} else {
					child->baseline_statistics.reset();
				}
				REQUIRE_THROWS_WITH(candidate->pricing.Evaluate(owner, control_budget, true),
				                    Catch::Contains("statistics"));
			}
		}
		for (auto &child : plan->children) {
			pending.push_back(child);
		}
	}
	REQUIRE(checked == 1);
	if (!limit) {
		CHECK(budget.GetConsumedWork() == 0);
	}
	auto artifact = NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider, budget, *binder);
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	owner.physical_plan = SealAndTranslate(*con.context, std::move(artifact));
	owner.properties.always_require_rebind = false;
	optional_ptr<PhysicalOperator> physical_root = owner.physical_plan->Root();
	con.Commit();
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		REQUIRE(&data.physical_plan->Root() == physical_root.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto actual = prepared->Execute();
		REQUIRE_NO_FAIL(*actual);
		REQUIRE(actual->Collection().Count() == expected->Collection().Count());
		for (idx_t row = 0; row < expected->Collection().Count(); row++) {
			for (idx_t col = 0; col < expected->ColumnCount(); col++) {
				CHECK(Value::NotDistinctFrom(actual->Collection().GetValue(col, row),
				                             expected->Collection().GetValue(col, row)));
			}
		}
	}
	config.get_result_collector = nullptr;
}

TEST_CASE("CBO TopKey staged costing retains every selected source", "[cbo][cbo_top_key_resume]") {
	const bool multiple = GENERATE(false, true);
	const bool pruning = GENERATE(false, true);
	CAPTURE(multiple, pruning);
	DuckDB db(nullptr);
	Connection con(db);
	InitializeTopKeyInput(con);
	con.BeginTransaction();
	const string source = multiple ? "(SELECT k FROM cbo_top_key_source UNION ALL SELECT k FROM cbo_top_key_source) q"
	                               : "cbo_top_key_source";
	const string sql = "SELECT k,count(*) FROM " + source + " GROUP BY k ORDER BY k LIMIT 3 OFFSET 1";
	auto expected = DescribeNativeTopKeyMemory({LogicalType::BIGINT}, 4, multiple ? 2 : 1);
	struct Metrics {
		double cost;
		idx_t work;
		idx_t records;
	};
	auto run = [&](idx_t allowance) {
		shared_ptr<Binder> binder;
		auto logical = BindNativeTopKeyPlan(con, binder, sql);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(FindUnaryTopKeyOwner(logical)));
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider, pruning);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEnvironment environment;
		environment.resources.max_threads = 1;
		environment.topology.workers_per_host = 1;
		SearchResult result;
		for (idx_t step = 0; step < 1024; step++) {
			auto start = budget.GetConsumedWork();
			result = engine.OptimizeStages(root, required, {{SearchStageId(0), nullopt, allowance}}, environment);
			CHECK(budget.GetConsumedWork() - start <= allowance);
			REQUIRE(result.best);
			REQUIRE(result.best->IsExecutable());
			REQUIRE(result.best->input.operation == CostOperation::TOP_KEY_FILTER);
			CHECK(result.best->input.fixed_memory_bytes == expected.initial_bytes);
			CHECK(result.best->input.top_key_memory_bytes == expected.peak_bytes);
			if (result.outcome == SearchOutcome::COMPLETED) {
				break;
			}
			REQUIRE(result.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN);
		}
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		auto &records = engine.GetOptimizationContext(result.best->context).cost_contexts;
		REQUIRE_FALSE(records.empty());
		for (auto &record : records) {
			CHECK(record->input.top_key_memory_bytes == expected.peak_bytes);
		}
		return Metrics {result.best->cost.total, budget.GetConsumedWork(SearchWork::GENERATE), records.size()};
	};
	auto serial = run(100000);
	for (idx_t allowance : {2, 3, 7}) {
		CAPTURE(allowance);
		auto resumed = run(allowance);
		CHECK(resumed.cost == serial.cost);
		CHECK(resumed.work == serial.work);
		CHECK(resumed.records == serial.records);
	}
	con.Rollback();
}

TEST_CASE("TopKey memory admission includes separate selected input source pipelines", "[cbo][cbo_top_key_state]") {
	DuckDB db(nullptr);
	Connection con(db);
	InitializeTopKeyInput(con);
	con.BeginTransaction();
	vector<double> memory;
	for (bool multiple_sources : {false, true}) {
		CAPTURE(multiple_sources);
		shared_ptr<Binder> binder;
		const string source = multiple_sources
		                          ? "(SELECT k FROM cbo_top_key_source UNION ALL SELECT k FROM cbo_top_key_source) q"
		                          : "cbo_top_key_source";
		auto logical = BindNativeTopKeyPlan(
		    con, binder, "SELECT k,count(*) FROM " + source + " GROUP BY k ORDER BY k LIMIT 3 OFFSET 1");
		REQUIRE(FindLogicalTopKey(*logical).limit == 4);
		REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(logical));
		SearchBudget budget(*con.context, 0);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEnvironment environment;
		environment.resources.max_threads = 1;
		environment.topology.workers_per_host = 1;
		auto result = engine.Optimize(root, required, environment);
		REQUIRE(result.best);
		vector<shared_ptr<const CostContext>> pending {result.best};
		optional<double> peak;
		while (!pending.empty()) {
			auto plan = pending.back();
			pending.pop_back();
			if (provider.GetParameters(*plan).implementation == NativePhysicalImplementation::TOP_KEY_FILTER) {
				REQUIRE_FALSE(peak);
				peak = plan->cost.peak_memory_bytes;
			}
			for (auto &child : plan->children) {
				pending.push_back(child);
			}
		}
		REQUIRE(peak);
		memory.push_back(*peak);
		REQUIRE(budget.GetConsumedWork() == 0);
	}
	REQUIRE(memory[1] > memory[0]);
	con.Rollback();
}

namespace {
idx_t MatrixLogicalReceivers(LogicalOperator &root, const shared_ptr<DynamicFilterData> &data) {
	idx_t count = 0;
	vector<reference<LogicalOperator>> pending {root};
	while (!pending.empty()) {
		auto &node = pending.back().get();
		pending.pop_back();
		if (node.type == LogicalOperatorType::LOGICAL_GET &&
		    HasTopKeyReceiver(node.Cast<LogicalGet>().table_filters, data)) {
			count++;
		}
		for (auto &child : node.children) {
			pending.push_back(*child);
		}
	}
	return count;
}

idx_t MatrixPhysicalReceivers(PhysicalOperator &root, const shared_ptr<DynamicFilterData> &data) {
	idx_t count = 0;
	vector<reference<PhysicalOperator>> pending {root};
	while (!pending.empty()) {
		auto &node = pending.back().get();
		pending.pop_back();
		if (node.type == PhysicalOperatorType::TABLE_SCAN) {
			auto &get = node.Cast<PhysicalTableScan>();
			if (get.table_filters && HasTopKeyReceiver(*get.table_filters, data)) {
				count++;
			}
		}
		for (auto &child : node.children) {
			pending.push_back(child);
		}
	}
	return count;
}

Value MatrixPoison(const LogicalType &type, OrderType direction) {
	if (type.id() == LogicalTypeId::VARCHAR) {
		return Value(direction == OrderType::DESCENDING ? "~~~~~" : "");
	}
	return direction == OrderType::DESCENDING ? Value::MaximumValue(type) : Value::MinimumValue(type);
}

using TopKeyMatrixInputBuilder = std::function<unique_ptr<LogicalOperator>(Connection &, shared_ptr<Binder> &)>;
using TopKeyMatrixExecutionProbe =
    std::function<void(idx_t, PreparedStatement &, const vector<vector<shared_ptr<DynamicFilterData>>> &,
                       const vector<optional_ptr<PhysicalOperator>> &)>;

void CheckTopKeyMatrix(Connection &con, Connection &oracle, const string &sql, idx_t threads, bool require_dynamic,
                       bool require_nondynamic, bool expect_top_key, const TopKeyMatrixInputBuilder &build_input = {},
                       const string &full_group_oracle = {}, idx_t expected_key_limit = 4,
                       const TopKeyMatrixExecutionProbe &before_execute = {}) {
	auto expected = oracle.Query(full_group_oracle.empty() ? sql : full_group_oracle);
	REQUIRE_NO_FAIL(*expected);
	REQUIRE(expected->Collection().Count() > 0);
	vector<unique_ptr<PreparedStatement>> prepared;
	for (idx_t i = 0; i < 2; i++) {
		auto statement = con.Prepare(sql);
		REQUIRE_FALSE(statement->HasError());
		prepared.push_back(std::move(statement));
	}
	idx_t output_limit = 0;
	idx_t output_offset = 0;
	vector<shared_ptr<DynamicFilterData>> original;
	vector<LogicalType> types;
	vector<OrderType> directions;
	vector<idx_t> receiver_counts;
	vector<vector<shared_ptr<DynamicFilterData>>> fresh;
	vector<optional_ptr<PhysicalOperator>> roots;
	con.BeginTransaction();
	{
		shared_ptr<Binder> binder;
		auto logical = build_input ? build_input(con, binder) : BindNativeTopKeyPlan(con, binder, sql);
		optional_ptr<LogicalTopKeyFilter> lower;
		vector<reference<LogicalOperator>> pending_nodes {*logical};
		while (!pending_nodes.empty()) {
			auto &node = pending_nodes.back().get();
			pending_nodes.pop_back();
			if (node.type == LogicalOperatorType::LOGICAL_TOP_KEY_FILTER) {
				REQUIRE_FALSE(lower);
				lower = node.Cast<LogicalTopKeyFilter>();
			}
			for (auto &child : node.children) {
				pending_nodes.push_back(*child);
			}
		}
		REQUIRE(bool(lower) == expect_top_key);
		auto &upper = FindUnaryTopNOwner(logical)->Cast<LogicalTopN>();
		output_limit = upper.limit;
		output_offset = upper.offset;
		original = {upper.dynamic_filter};
		types = {upper.orders[0].expression->GetReturnType()};
		directions = {upper.orders[0].type};
		if (lower) {
			REQUIRE(lower->limit == expected_key_limit);
			original.push_back(lower->dynamic_filter);
			types.push_back(lower->orders[0].expression->GetReturnType());
			directions.push_back(lower->orders[0].type);
		}
		if (require_dynamic && !build_input) {
			REQUIRE(original[0]);
			REQUIRE(original[1]);
		}
		if (require_nondynamic) {
			REQUIRE_FALSE(original[0]);
			REQUIRE_FALSE(original[1]);
		}
		for (idx_t i = 0; i < original.size(); i++) {
			auto count = original[i] ? MatrixLogicalReceivers(*logical, original[i]) : 0;
			receiver_counts.push_back(count);
			if (original[i]) {
				REQUIRE(count > 0);
				original[i]->SetValue(MatrixPoison(types[i], directions[i]));
			}
		}
		REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(logical));
		idx_t plan_index = 0;
		for (idx_t limit : {idx_t(0), idx_t(1000000)}) {
			CAPTURE(limit, threads);
			SearchBudget budget(*con.context, limit);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics);
			SearchEngine engine(memo, statistics, budget, provider);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			SearchEnvironment environment;
			environment.resources.max_threads = threads;
			environment.topology.workers_per_host = threads;
			auto result = engine.Optimize(root, required, environment);
			REQUIRE(result.best);
			vector<shared_ptr<const CostContext>> pending {result.best};
			shared_ptr<const CostContext> key;
			while (!pending.empty()) {
				auto node = pending.back();
				pending.pop_back();
				if (provider.GetParameters(*node).implementation == NativePhysicalImplementation::TOP_KEY_FILTER) {
					REQUIRE_FALSE(key);
					key = node;
				}
				for (auto &child : node->children) {
					pending.push_back(child);
				}
			}
			REQUIRE(bool(key) == expect_top_key);
			if (key) {
				REQUIRE(key->children.size() == 1);
				auto caps = provider.GetSourceCapabilities(*key, budget);
				auto child_caps = provider.GetSourceCapabilities(*key->children[0], budget);
				REQUIRE(caps.source_order == child_caps.source_order);
				REQUIRE(caps.supports_batch_index == child_caps.supports_batch_index);
				REQUIRE(key->properties.single_source == key->children[0]->properties.single_source);
			}
			auto artifact =
			    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *binder);
			vector<shared_ptr<DynamicFilterData>> selected_states;
			vector<idx_t> selected_receiver_counts;
			artifact = NativePlanSelection::WithLogicalView(
			    std::move(artifact),
			    [&](LogicalOperator &logical) {
				    selected_states.push_back(FindLogicalTopN(logical).dynamic_filter);
				    if (expect_top_key) {
					    selected_states.push_back(FindLogicalTopKey(logical).dynamic_filter);
				    }
				    REQUIRE(selected_states.size() == original.size());
				    for (idx_t i = 0; i < selected_states.size(); i++) {
					    auto count = selected_states[i] ? MatrixLogicalReceivers(logical, selected_states[i]) : 0;
					    selected_receiver_counts.push_back(count);
					    if (build_input) {
						    REQUIRE_FALSE(original[i]);
					    } else {
						    REQUIRE(bool(selected_states[i]) == bool(original[i]));
						    REQUIRE(count == receiver_counts[i]);
					    }
					    if (require_dynamic) {
						    REQUIRE(selected_states[i]);
					    }
					    if (require_nondynamic) {
						    REQUIRE_FALSE(selected_states[i]);
					    }
					    if (selected_states[i]) {
						    REQUIRE(count > 0);
						    REQUIRE_FALSE(selected_states[i]->initialized.load());
					    }
				    }
			    },
			    [&]() { budget.RecordMandatoryWork(); });
			idx_t programs = 0;
			vector<const_reference<cbo::PhysicalExpression>> selected_nodes {*artifact};
			while (!selected_nodes.empty()) {
				const auto &node = selected_nodes.back().get();
				selected_nodes.pop_back();
				if (auto program = NativeBinding(node).Find<NativeTopNRecipe>()) {
					REQUIRE(*program);
					programs++;
					REQUIRE((*program)->HasDynamicFilter() == bool(selected_states[0]));
				}
				if (auto program = NativeBinding(node).Find<NativeTopKeyRecipe>()) {
					REQUIRE(*program);
					programs++;
					REQUIRE(expect_top_key);
					REQUIRE((*program)->HasDynamicFilter() == bool(selected_states[1]));
				}
				for (auto &child : node.children) {
					selected_nodes.emplace_back(*child);
				}
			}
			REQUIRE(programs == (expect_top_key ? 2 : 1));
			auto physical = SealAndTranslate(*con.context, std::move(artifact));
			vector<shared_ptr<DynamicFilterData>> states {FindPhysicalTopN(physical->Root()).dynamic_filter};
			idx_t physical_keys = 0;
			vector<reference<PhysicalOperator>> physical_nodes {physical->Root()};
			while (!physical_nodes.empty()) {
				auto &node = physical_nodes.back().get();
				physical_nodes.pop_back();
				if (node.type == PhysicalOperatorType::TOP_KEY_FILTER) {
					physical_keys++;
				}
				for (auto &child : node.children) {
					physical_nodes.push_back(child);
				}
			}
			REQUIRE(physical_keys == (expect_top_key ? 1 : 0));
			if (key) {
				auto &filter = FindPhysicalTopKey(physical->Root());
				auto caps = provider.GetSourceCapabilities(*key, budget);
				REQUIRE(PhysicalPlanGenerator::OrderPreservationRecursive(filter) == caps.source_order);
				REQUIRE(filter.AllSourcesSupportBatchIndex() == caps.supports_batch_index);
				states.push_back(filter.dynamic_filter);
			}
			for (idx_t i = 0; i < states.size(); i++) {
				CAPTURE(i);
				REQUIRE(states[i].get() == selected_states[i].get());
				if (!states[i]) {
					continue;
				}
				REQUIRE_FALSE(states[i]->initialized.load());
				REQUIRE(MatrixPhysicalReceivers(physical->Root(), states[i]) == selected_receiver_counts[i]);
				for (auto &old : original) {
					if (old) {
						REQUIRE(states[i].get() != old.get());
						REQUIRE(MatrixPhysicalReceivers(physical->Root(), old) == 0);
						REQUIRE(old->initialized.load());
					}
				}
				for (auto &prior : fresh) {
					for (auto &other : prior) {
						if (other) {
							REQUIRE(states[i].get() != other.get());
							REQUIRE(MatrixPhysicalReceivers(physical->Root(), other) == 0);
						}
					}
				}
			}
			if (states.size() == 2 && states[0] && states[1]) {
				REQUIRE(states[0].get() != states[1].get());
			}
			fresh.push_back(std::move(states));
			auto &owner =
			    *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared[plan_index]->GetName()));
			owner.physical_plan = std::move(physical);
			owner.properties.always_require_rebind = false;
			roots.push_back(owner.physical_plan->Root());
			plan_index++;
			if (!limit) {
				REQUIRE(budget.GetConsumedWork() == 0);
			}
		}
	}
	con.Commit();
	for (idx_t plan = 0; plan < prepared.size(); plan++) {
		if (before_execute) {
			before_execute(plan, *prepared[plan], fresh, roots);
		}
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			CAPTURE(plan, repeat);
			for (idx_t i = 0; i < fresh[plan].size(); i++) {
				if (fresh[plan][i]) {
					fresh[plan][i]->SetValue(MatrixPoison(types[i], directions[i]));
				}
			}
			auto &config = ClientConfig::GetConfig(*con.context);
			config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
				REQUIRE(&data.physical_plan->Root() == roots[plan].get());
				return PhysicalResultCollector::GetResultCollector(context, data);
			};
			auto actual = prepared[plan]->Execute();
			config.get_result_collector = nullptr;
			REQUIRE_NO_FAIL(*actual);
			REQUIRE(actual->GetTypes() == expected->GetTypes());
			auto actual_rows = actual->Collection().GetRows();
			auto expected_rows = expected->Collection().GetRows();
			if (full_group_oracle.empty()) {
				REQUIRE(actual->Collection().Count() == expected->Collection().Count());
				for (idx_t row = 0; row < actual->Collection().Count(); row++) {
					for (idx_t column = 0; column < actual->ColumnCount(); column++) {
						auto got = actual_rows.GetValue(column, row);
						auto want = expected_rows.GetValue(column, row);
						CAPTURE(row, column, got, want);
						REQUIRE(Value::NotDistinctFrom(got, want));
					}
				}
			} else {
				auto count = expected->Collection().Count();
				auto available = count > output_offset ? count - output_offset : 0;
				REQUIRE(actual->Collection().Count() == MinValue(output_limit, available));
				vector<bool> used(count, false);
				for (idx_t row = 0; row < actual->Collection().Count(); row++) {
					bool found = false;
					for (idx_t candidate = 0; candidate < count; candidate++) {
						if (used[candidate]) {
							continue;
						}
						bool equal = true;
						for (idx_t column = 0; column < actual->ColumnCount(); column++) {
							equal = equal && Value::NotDistinctFrom(actual_rows.GetValue(column, row),
							                                        expected_rows.GetValue(column, candidate));
						}
						if (equal) {
							used[candidate] = true;
							found = true;
							break;
						}
					}
					CAPTURE(row);
					REQUIRE(found);
				}
			}
			for (auto &old : original) {
				if (old) {
					REQUIRE(old->initialized.load());
				}
			}
			if (!plan) {
				for (auto &other : fresh[1]) {
					if (other) {
						REQUIRE_FALSE(other->initialized.load());
					}
				}
			}
		}
	}
}

struct TopKeyMatrixCase {
	string name;
	string key;
	string query;
	bool dynamic = false;
	bool nondynamic = false;
	bool top_key = true;
};
} // namespace

TEST_CASE("CBO fixed TopKey native key and source matrix matches an unpruned oracle",
          "[cbo][cbo_top_key_state][cbo_top_key_matrix]") {
	vector<TopKeyMatrixCase> cases;
	for (auto type : {"TINYINT", "SMALLINT", "INTEGER", "BIGINT", "HUGEINT", "UTINYINT", "USMALLINT", "UINTEGER",
	                  "UBIGINT", "UHUGEINT", "DECIMAL(4,1)", "DECIMAL(9,2)", "DECIMAL(18,3)", "DECIMAL(38,6)"}) {
		const string modulus = string(type) == "TINYINT" || string(type) == "UTINYINT" ? "100" : "1000";
		cases.push_back({type, "((i*37)%" + modulus + ")::" + type, ""});
	}
	cases.push_back({"boolean", "i%2=0", ""});
	cases.push_back({"nullable", "CASE WHEN i%97=0 THEN NULL ELSE ((i*37)%1000)::BIGINT END", "", true});
	cases.push_back({"float",
	                 "(CASE WHEN i<100 THEN -(0::DOUBLE) WHEN i<200 THEN 0::DOUBLE WHEN i%211=0 THEN 'nan'::DOUBLE "
	                 "ELSE ((i*37)%1000)::DOUBLE END)::FLOAT",
	                 ""});
	cases.push_back({"double",
	                 "CASE WHEN i<100 THEN -(0::DOUBLE) WHEN i<200 THEN 0::DOUBLE WHEN i%211=0 THEN 'nan'::DOUBLE ELSE "
	                 "((i*37)%1000)::DOUBLE END",
	                 ""});
	cases.push_back({"date", "DATE '2024-01-01'+((i*37)%1000)::INTEGER", ""});
	cases.push_back({"time", "TIME '00:00:00'+INTERVAL ((i*37)%1000) SECOND", ""});
	for (auto type : {"TIMESTAMP_S", "TIMESTAMP_MS", "TIMESTAMP", "TIMESTAMP_NS", "TIMESTAMPTZ"}) {
		cases.push_back({type, "(TIMESTAMP '2024-01-01'+INTERVAL ((i*37)%1000) SECOND)::" + string(type), ""});
	}
	cases.push_back({"varchar", "'key'||lpad(((i*37)%1000)::VARCHAR,4,'0')", ""});
	cases.push_back({"blob", "('key'||lpad(((i*37)%1000)::VARCHAR,4,'0'))::BLOB", "", false, true});
	cases.push_back({"uuid", "('00000000-0000-0000-0000-'||lpad(((i*37)%1000)::VARCHAR,12,'0'))::UUID", ""});
	cases.push_back({"enum",
	                 "CASE i%5 WHEN 0 THEN 'red' WHEN 1 THEN 'green' WHEN 2 THEN 'blue' WHEN 3 THEN 'cyan' ELSE 'pink' "
	                 "END::matrix_color",
	                 ""});
	cases.push_back({"struct",
	                 "CASE WHEN i%7=0 THEN NULL ELSE {'a':((i*37)%1000)::BIGINT,'b':CASE WHEN i%11=0 THEN NULL ELSE "
	                 "(i%3)::INTEGER END} END",
	                 "", false, true});
	cases.push_back({"list",
	                 "CASE WHEN i%7=0 THEN NULL WHEN i%7=1 THEN [NULL::BIGINT,(i*37)%1000] WHEN i%7=2 THEN "
	                 "[(i*37)%1000,NULL::BIGINT] ELSE [(i*37)%1000,i%3] END",
	                 "", false, true});
	cases.push_back({"array", "CASE WHEN i%11=0 THEN NULL ELSE [((i*37)%1000)::BIGINT,(i%3)::BIGINT]::BIGINT[2] END",
	                 "", false, true});
	cases.push_back({"nested", "{'a':[((i*37)%1000)::BIGINT,NULL],'b':{'x':i%3}}", "", false, true});
	const string scalar = "((i*37)%1000)::BIGINT";
	cases.push_back(
	    {"descending_nulls_first", "CASE WHEN i%97=0 THEN NULL ELSE " + scalar + " END",
	     "SELECT k,count(*),sum(v) FROM cbo_matrix_source GROUP BY k ORDER BY k DESC NULLS FIRST LIMIT 3 OFFSET 1",
	     true});
	cases.push_back({"projection", scalar,
	                 "SELECT key,count(*),sum(v) FROM (SELECT k AS key,v FROM cbo_matrix_source) q GROUP BY key ORDER "
	                 "BY key LIMIT 3 OFFSET 1",
	                 true});
	cases.push_back({"derived_integer", scalar,
	                 "SELECT k,count(*),sum(v) FROM cbo_matrix_source GROUP BY k ORDER BY k+1 LIMIT 3 OFFSET 1"});
	cases.push_back(
	    {"derived_double", scalar,
	     "SELECT k,count(*),sum(v) FROM cbo_matrix_source GROUP BY k ORDER BY k::DOUBLE/7 DESC LIMIT 3 OFFSET 1"});
	cases.push_back({"multi_key", scalar,
	                 "SELECT k,g,count(*),sum(v) FROM cbo_matrix_source GROUP BY k,g ORDER BY k DESC NULLS FIRST,g "
	                 "LIMIT 3 OFFSET 1",
	                 true});
	cases.push_back(
	    {"aggregate_suffix", scalar,
	     "SELECT k,g,count(*) c,sum(v) FROM cbo_matrix_source GROUP BY k,g ORDER BY k,c DESC,g LIMIT 3 OFFSET 1",
	     true});
	cases.push_back(
	    {"cast", "((i*37)%1000)::INTEGER",
	     "SELECT k::BIGINT key,count(*),sum(v) FROM cbo_matrix_source GROUP BY key ORDER BY key LIMIT 3 OFFSET 1"});
	cases.push_back({"union", scalar,
	                 "SELECT k,count(*),sum(v) FROM (SELECT k,v FROM cbo_matrix_source UNION ALL SELECT k,v FROM "
	                 "cbo_matrix_source) q GROUP BY k ORDER BY k LIMIT 3 OFFSET 1",
	                 true});
	cases.push_back({"union_cast", "((i*37)%1000)::INTEGER",
	                 "SELECT k,count(*),sum(v) FROM (SELECT k,v FROM cbo_matrix_source UNION ALL SELECT k::BIGINT,v "
	                 "FROM cbo_matrix_source) q GROUP BY k ORDER BY k LIMIT 3 OFFSET 1"});
	cases.push_back({"collation",
	                 "(CASE WHEN i%2=0 THEN 'key' ELSE 'KEY' END||lpad(((i*37)%1000)::VARCHAR,4,'0')) COLLATE NOCASE",
	                 "SELECT lower(k),count(*),sum(v) FROM cbo_matrix_source GROUP BY k ORDER BY k LIMIT 3 OFFSET 1",
	                 false, false, false});
	cases.push_back(
	    {"collated_order", "CASE WHEN i%2=0 THEN 'key' ELSE 'KEY' END||lpad(((i*37)%1000)::VARCHAR,4,'0')",
	     "SELECT k,count(*),sum(v) FROM cbo_matrix_source GROUP BY k ORDER BY k COLLATE NOCASE,k LIMIT 3 OFFSET 1",
	     false, false, false});
	for (auto &entry : cases) {
		for (idx_t threads : {idx_t(1), idx_t(2)}) {
			DYNAMIC_SECTION(entry.name << " threads=" << threads) {
				DuckDB db(nullptr);
				Connection con(db);
				REQUIRE_NO_FAIL(
				    con.Query("SET threads=" + std::to_string(threads) +
				              "; SET external_threads=1; "
				              "SET debug_enable_cbo=false; SET disabled_optimizers='compressed_materialization'"));
				REQUIRE_NO_FAIL(con.Query("CREATE TYPE matrix_color AS ENUM ('red','green','blue','cyan','pink')"));
				REQUIRE_NO_FAIL(con.Query("CREATE TABLE cbo_matrix_source AS SELECT " + entry.key +
				                          " k,((i//1000)%2)::INTEGER g,i::BIGINT v FROM range(5000) r(i)"));
				DuckDB reference_db(nullptr);
				Connection reference(reference_db);
				REQUIRE_NO_FAIL(
				    reference.Query("SET threads=1; SET external_threads=1; SET debug_enable_cbo=false; "
				                    "SET disabled_optimizers='compressed_materialization,group_by_top_key'"));
				REQUIRE_NO_FAIL(
				    reference.Query("CREATE TYPE matrix_color AS ENUM ('red','green','blue','cyan','pink')"));
				REQUIRE_NO_FAIL(reference.Query("CREATE TABLE cbo_matrix_source AS SELECT " + entry.key +
				                                " k,((i//1000)%2)::INTEGER g,i::BIGINT v FROM range(5000) r(i)"));
				REQUIRE(TaskScheduler::GetScheduler(*con.context).NumberOfThreads() == threads);
				const string sql =
				    entry.query.empty()
				        ? "SELECT k,count(*),sum(v) FROM cbo_matrix_source GROUP BY k ORDER BY k LIMIT 3 OFFSET 1"
				        : entry.query;
				CAPTURE(entry.name, threads, sql);
				CheckTopKeyMatrix(con, reference, sql, threads, entry.dynamic, entry.nondynamic, entry.top_key);
			}
		}
	}
}

namespace {
struct PairBoundary {
	bool top_key;
	LogicalType type;
	OrderType direction;
	shared_ptr<DynamicFilterData> data;
};

vector<PairBoundary> LogicalPairBoundaries(LogicalOperator &root) {
	vector<PairBoundary> result;
	vector<reference<LogicalOperator>> pending {root};
	while (!pending.empty()) {
		auto &node = pending.back().get();
		pending.pop_back();
		if (node.type == LogicalOperatorType::LOGICAL_TOP_N) {
			auto &upper = node.Cast<LogicalTopN>();
			REQUIRE(upper.orders.size() == 1);
			result.push_back(
			    {false, upper.orders[0].expression->GetReturnType(), upper.orders[0].type, upper.dynamic_filter});
		} else if (node.type == LogicalOperatorType::LOGICAL_TOP_KEY_FILTER) {
			auto &lower = node.Cast<LogicalTopKeyFilter>();
			REQUIRE(lower.limit == 4);
			REQUIRE(lower.orders.size() == 1);
			result.push_back(
			    {true, lower.orders[0].expression->GetReturnType(), lower.orders[0].type, lower.dynamic_filter});
		}
		for (auto &child : node.children) {
			pending.push_back(*child);
		}
	}
	return result;
}

vector<PairBoundary> PhysicalPairBoundaries(PhysicalOperator &root) {
	vector<PairBoundary> result;
	vector<reference<PhysicalOperator>> pending {root};
	while (!pending.empty()) {
		auto &node = pending.back().get();
		pending.pop_back();
		if (node.type == PhysicalOperatorType::TOP_N) {
			auto &upper = node.Cast<PhysicalTopN>();
			REQUIRE(upper.orders.size() == 1);
			result.push_back(
			    {false, upper.orders[0].expression->GetReturnType(), upper.orders[0].type, upper.dynamic_filter});
		} else if (node.type == PhysicalOperatorType::TOP_KEY_FILTER) {
			auto &lower = node.Cast<PhysicalTopKeyFilter>();
			REQUIRE(lower.limit == 4);
			REQUIRE(lower.orders.size() == 1);
			result.push_back(
			    {true, lower.orders[0].expression->GetReturnType(), lower.orders[0].type, lower.dynamic_filter});
		}
		for (auto &child : node.children) {
			pending.push_back(child);
		}
	}
	return result;
}
} // namespace

TEST_CASE("CBO fixed roots isolate multiple TopKey pairs over separate scan occurrences",
          "[cbo][cbo_top_key_state][cbo_top_key_multiple_pairs]") {
	for (idx_t threads : {idx_t(1), idx_t(2)}) {
		DYNAMIC_SECTION("threads=" << threads) {
			DuckDB db(nullptr);
			DuckDB oracle_db(nullptr);
			Connection con(db);
			Connection oracle(oracle_db);
			REQUIRE_NO_FAIL(con.Query("SET threads=" + std::to_string(threads) +
			                          "; SET external_threads=1; SET debug_enable_cbo=false; "
			                          "SET disabled_optimizers='compressed_materialization'"));
			REQUIRE_NO_FAIL(oracle.Query("SET threads=1; SET external_threads=1; SET debug_enable_cbo=false; "
			                             "SET disabled_optimizers='compressed_materialization,group_by_top_key'"));
			const string setup = "CREATE TABLE pair_source AS SELECT ((i*37)%1000)::BIGINT k,"
			                     "'word'||lpad(((i*29)%1000)::VARCHAR,4,'0') s,i::BIGINT v FROM range(5000) r(i)";
			REQUIRE_NO_FAIL(con.Query(setup));
			REQUIRE_NO_FAIL(oracle.Query(setup));
			REQUIRE(TaskScheduler::GetScheduler(*con.context).NumberOfThreads() == threads);
			const string sql =
			    "SELECT a.k ak,a.n an,b.s bs,b.n bn FROM "
			    "(SELECT k,count(*) n FROM pair_source GROUP BY k ORDER BY k LIMIT 3 OFFSET 1) a CROSS JOIN "
			    "(SELECT s,count(*) n FROM pair_source GROUP BY s ORDER BY s DESC LIMIT 2 OFFSET 2) b ORDER BY ak,bs";
			auto expected = oracle.Query(sql);
			REQUIRE_NO_FAIL(*expected);
			REQUIRE(expected->Collection().Count() == 6);
			vector<unique_ptr<PreparedStatement>> prepared;
			for (idx_t i = 0; i < 2; i++) {
				auto statement = con.Prepare(sql);
				REQUIRE_FALSE(statement->HasError());
				prepared.push_back(std::move(statement));
			}
			vector<PairBoundary> original;
			vector<vector<PairBoundary>> fresh;
			vector<optional_ptr<PhysicalOperator>> roots;
			con.BeginTransaction();
			{
				shared_ptr<Binder> binder;
				auto logical = BindNativeTopKeyPlan(con, binder, sql);
				original = LogicalPairBoundaries(*logical);
				REQUIRE(original.size() == 4);
				for (idx_t i = 0; i < original.size(); i++) {
					auto &boundary = original[i];
					REQUIRE(boundary.data);
					REQUIRE(MatrixLogicalReceivers(*logical, boundary.data) == 1);
					for (idx_t j = 0; j < i; j++) {
						REQUIRE(boundary.data.get() != original[j].data.get());
						REQUIRE((boundary.top_key != original[j].top_key || boundary.type != original[j].type));
					}
					boundary.data->SetValue(MatrixPoison(boundary.type, boundary.direction));
				}
				REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
				Memo memo;
				auto root = memo.InsertLogicalPlan(std::move(logical));
				idx_t plan_index = 0;
				for (idx_t limit : {idx_t(0), idx_t(1000000)}) {
					CAPTURE(threads, limit);
					SearchBudget budget(*con.context, limit);
					NativeStatisticsProvider statistics(*con.context, memo, budget);
					PhysicalSearchSession provider(*con.context, memo, statistics);
					SearchEngine engine(memo, statistics, budget, provider);
					RequiredProperties required;
					required.columns = provider.GetOutputColumns(root, budget);
					SearchEnvironment environment;
					environment.resources.max_threads = threads;
					environment.topology.workers_per_host = threads;
					auto result = engine.Optimize(root, required, environment);
					REQUIRE(result.best);
					auto artifact =
					    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *binder);
					auto physical = SealAndTranslate(*con.context, std::move(artifact));
					auto states = PhysicalPairBoundaries(physical->Root());
					REQUIRE(states.size() == 4);
					for (idx_t i = 0; i < states.size(); i++) {
						auto &state = states[i];
						REQUIRE(state.data);
						REQUIRE_FALSE(state.data->initialized.load());
						REQUIRE(MatrixPhysicalReceivers(physical->Root(), state.data) == 1);
						vector<reference<PhysicalOperator>> receivers {physical->Root()};
						while (!receivers.empty()) {
							auto &receiver = receivers.back().get();
							receivers.pop_back();
							if (receiver.type == PhysicalOperatorType::TABLE_SCAN) {
								auto &scan = receiver.Cast<PhysicalTableScan>();
								if (scan.table_filters && HasTopKeyReceiver(*scan.table_filters, state.data)) {
									REQUIRE(scan.GetTypes() == vector<LogicalType> {state.type});
									REQUIRE(scan.column_ids.size() == 1);
									REQUIRE(scan.column_ids[0].GetPrimaryIndex() ==
									        (state.type == LogicalType::BIGINT ? 0 : 1));
								}
							}
							for (auto &child : receiver.children) {
								receivers.push_back(child);
							}
						}

						idx_t matches = 0;
						for (auto &old : original) {
							if (old.top_key == state.top_key && old.type == state.type &&
							    old.direction == state.direction) {
								matches++;
							}
							REQUIRE(state.data.get() != old.data.get());
							REQUIRE(MatrixPhysicalReceivers(physical->Root(), old.data) == 0);
							REQUIRE(old.data->initialized.load());
						}
						REQUIRE(matches == 1);
						for (idx_t j = 0; j < i; j++) {
							REQUIRE(state.data.get() != states[j].data.get());
						}
						for (auto &prior : fresh) {
							for (auto &other : prior) {
								REQUIRE(state.data.get() != other.data.get());
								REQUIRE(MatrixPhysicalReceivers(physical->Root(), other.data) == 0);
							}
						}
					}
					fresh.push_back(std::move(states));
					auto &owner = *ClientData::Get(*con.context)
					                   .prepared_statements.at(Identifier(prepared[plan_index]->GetName()));
					owner.physical_plan = std::move(physical);
					owner.properties.always_require_rebind = false;
					roots.push_back(owner.physical_plan->Root());
					plan_index++;
					if (!limit) {
						REQUIRE(budget.GetConsumedWork() == 0);
					}
				}
			}
			con.Commit();
			for (idx_t plan = 0; plan < prepared.size(); plan++) {
				for (idx_t repeat = 0; repeat < 2; repeat++) {
					CAPTURE(threads, plan, repeat);
					for (auto &state : fresh[plan]) {
						state.data->SetValue(MatrixPoison(state.type, state.direction));
					}
					auto &config = ClientConfig::GetConfig(*con.context);
					config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
						REQUIRE(&data.physical_plan->Root() == roots[plan].get());
						return PhysicalResultCollector::GetResultCollector(context, data);
					};
					auto actual = prepared[plan]->Execute();
					config.get_result_collector = nullptr;
					REQUIRE_NO_FAIL(*actual);
					REQUIRE(actual->GetTypes() == expected->GetTypes());
					REQUIRE(actual->Collection().Count() == expected->Collection().Count());
					auto actual_rows = actual->Collection().GetRows();
					auto expected_rows = expected->Collection().GetRows();
					for (idx_t row = 0; row < actual->Collection().Count(); row++) {
						for (idx_t column = 0; column < actual->ColumnCount(); column++) {
							REQUIRE(Value::NotDistinctFrom(actual_rows.GetValue(column, row),
							                               expected_rows.GetValue(column, row)));
						}
					}
					for (auto &old : original) {
						REQUIRE(old.data->initialized.load());
					}
					if (!plan) {
						for (auto &other : fresh[1]) {
							REQUIRE_FALSE(other.data->initialized.load());
						}
					}
				}
			}
		}
	}
}

namespace {
unique_ptr<LogicalOperator> BindRuleTopN(Connection &con, shared_ptr<Binder> &binder, const string &sql) {
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	binder = planner.binder;
	TopN topn(*con.context);
	auto plan = topn.Optimize(std::move(planner.plan));
	plan->ResolveOperatorTypes();
	return plan;
}
} // namespace

TEST_CASE("CBO TopKey keeps its root and pruner paired across short generation slices",
          "[cbo][cbo_top_key_rule][cbo_top_key_resume]") {
	const auto variant = GENERATE(0, 1, 2);
	const auto slice = GENERATE(idx_t(100000), idx_t(12), idx_t(6));
	CAPTURE(variant, slice);
	DuckDB db(nullptr);
	Connection con(db);
	InitializeTopKeyInput(con);
	con.BeginTransaction();
	const vector<string> queries {
	    TOP_KEY_SQL, "SELECT k,count(*) FROM cbo_top_key_source GROUP BY k ORDER BY k::DOUBLE/7 DESC LIMIT 3 OFFSET 1",
	    "SELECT k,count(*) FROM cbo_top_key_source GROUP BY k LIMIT 3"};
	shared_ptr<Binder> binder;
	auto plan = BindRuleTopN(con, binder, queries[variant]);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto revision = memo.GetRevision();
	Optimizer optimizer(*binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeTopNRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	auto &jobs = rules.GetMemoSearch();
	jobs.Prepare(0, jobs.SelectExplorationRules(vector<RuleId> {RuleId(variant == 2 ? 2 : 1)}));
	SearchScheduler scheduler(budget);
	jobs.ScheduleExploration(scheduler, root);
	idx_t pauses = 0;
	for (; pauses < 512; pauses++) {
		SearchBudget::WorkScope scope(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		if (scheduler.ExecuteTasks() == SchedulerResult::COMPLETED) {
			break;
		}
		if (rules.GetCandidateRecords().empty()) {
			CHECK(memo.GetRevision() == revision);
		}
	}
	REQUIRE(pauses < 512);
	CHECK((pauses > 1) == (slice < 100000));
	REQUIRE(rules.GetCandidateRecords().size() == 1);
	auto &record = rules.GetCandidateRecords().front();
	REQUIRE(memo.GetAuxiliarySource(record.insertion.expression) == record.source);
	auto alternatives = memo.GetLogicalGroupExpressions(record.target);
	REQUIRE(alternatives.size() == 2);
	CHECK(std::find(alternatives.begin(), alternatives.end(), record.source) != alternatives.end());
	auto selected = memo.ExtractLogicalPlan(record.insertion.expression, *binder, budget);
	vector<NativeTopKeyPair> pairs;
	REQUIRE(GroupByTopKey::DescribeExistingPairs(*selected, pairs));
	REQUIRE(pairs.size() == 1);
	auto &filter = FindLogicalTopKey(*selected);
	CHECK(filter.limit == (variant == 2 ? 3 : 4));
	CHECK_FALSE(filter.dynamic_filter);
	CHECK((filter.children[0]->type == LogicalOperatorType::LOGICAL_PROJECTION) == (variant == 1));
	con.Rollback();
}

TEST_CASE("TopKey root rewrite resumes at each checkpoint without replaying its prefix", "[cbo][cbo_top_key_resume]") {
	struct Pause {};
	DuckDB db(nullptr);
	Connection con(db);
	InitializeTopKeyInput(con);
	con.BeginTransaction();
	const vector<string> queries {
	    "SELECT k,count(*) FROM cbo_top_key_source GROUP BY k ORDER BY k::DOUBLE/7 DESC LIMIT 3 OFFSET 1",
	    "SELECT k,count(*) FROM cbo_top_key_source GROUP BY k LIMIT 3"};
	for (auto &sql : queries) {
		CAPTURE(sql);
		idx_t expected = 0;
		for (auto sliced : {false, true}) {
			shared_ptr<Binder> binder;
			auto plan = BindRuleTopN(con, binder, sql);
			reference<unique_ptr<LogicalOperator>> slot(plan);
			while (slot.get()->type == LogicalOperatorType::LOGICAL_PROJECTION) {
				slot = slot.get()->children[0];
			}
			auto index = binder->GenerateTableIndex();
			GroupByTopKey::RootProgress progress;
			idx_t steps = 0;
			while (true) {
				bool consumed = false;
				auto checkpoint = [&]() {
					if (sliced && consumed) {
						throw Pause();
					}
					consumed = true;
					steps++;
				};
				try {
					auto success = GroupByTopKey::ResumeRootRewrite(slot.get(), index, progress, checkpoint);
					REQUIRE(success);
					break;
				} catch (const Pause &) {
					REQUIRE(steps < expected);
				}
			}
			if (!sliced) {
				expected = steps;
				REQUIRE(expected > 1);
			}
			CHECK(steps == expected);
			plan->ResolveOperatorTypes();
			vector<NativeTopKeyPair> pairs;
			REQUIRE(GroupByTopKey::DescribeExistingPairs(*plan, pairs));
			REQUIRE(pairs.size() == 1);
		}
	}
	con.Rollback();
}

TEST_CASE("CBO rooted TopKey rule retains the unpruned alternative without runtime state",
          "[cbo][cbo_top_key_state][cbo_top_key_rule]") {
	const vector<string> queries {
	    TOP_KEY_SQL, "SELECT k,count(*) FROM cbo_top_key_source GROUP BY k ORDER BY k::DOUBLE/7 DESC LIMIT 3 OFFSET 1",
	    "SELECT k,count(*) n FROM cbo_top_key_source GROUP BY k ORDER BY k,n DESC LIMIT 3 OFFSET 1"};
	for (auto &sql : queries) {
		for (idx_t mode : {idx_t(0), idx_t(1), idx_t(2)}) {
			DYNAMIC_SECTION(sql << " mode=" << mode) {
				CAPTURE(sql, mode);
				DuckDB db(nullptr);
				Connection con(db);
				InitializeTopKeyInput(con);
				con.BeginTransaction();
				{
					shared_ptr<Binder> native_binder;
					auto native = BindRuleTopN(con, native_binder, sql);
					Optimizer optimizer(*native_binder, *con.context);
					GroupByTopKey legacy(optimizer);
					native = legacy.Optimize(std::move(native));
					REQUIRE(FindLogicalTopKey(*native).limit == 4);
					REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *native));
				}
				shared_ptr<Binder> binder;
				auto source = BindRuleTopN(con, binder, sql);
				REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *source));
				Memo memo;
				auto root = memo.InsertLogicalPlan(std::move(source));
				GroupExpressionId topn_expression;
				idx_t original_gets = 0;
				for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
					if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
						continue;
					}
					auto expression = GroupExpressionId(i);
					auto &op = memo.GetOperatorSnapshot(expression).GetOperator();
					REQUIRE(op.type != LogicalOperatorType::LOGICAL_TOP_KEY_FILTER);
					if (op.type == LogicalOperatorType::LOGICAL_TOP_N) {
						REQUIRE_FALSE(topn_expression.IsValid());
						topn_expression = expression;
					}
					original_gets += op.type == LogicalOperatorType::LOGICAL_GET;
				}
				REQUIRE(topn_expression.IsValid());
				REQUIRE(original_gets == 1);
				auto topn_group = memo.GetExpressionGroup(topn_expression);
				auto version = memo.GetVersion();
				SearchBudget budget(*con.context, mode == 0 ? 0 : 1000000);
				NativeRuleRegistry registry;
				RegisterNativeTopNRules(registry);
				NativeRulePolicy policy;
				if (mode == 1) {
					policy.disabled.insert(OptimizerType::GROUP_BY_TOP_KEY);
				}
				Optimizer optimizer(*binder, *con.context);
				NativeRuleSearch rules(optimizer, memo, budget, registry, policy);
				RandomEngine expected_rng(123);
				RandomEngine::Get(*con.context).SetSeed(123);
				auto status = rules.Explore();
				REQUIRE(RandomEngine::Get(*con.context).NextRandomInteger64() == expected_rng.NextRandomInteger64());
				if (mode != 0) {
					REQUIRE(status == SchedulerResult::COMPLETED);
				}
				auto &records = rules.GetCandidateRecords();
				if (mode != 2) {
					REQUIRE(records.empty());
					REQUIRE(memo.GetVersion() == version);
					if (mode == 0) {
						REQUIRE(budget.GetConsumedWork() == 0);
					}
				} else {
					REQUIRE(records.size() == 1);
					auto &record = records[0];
					REQUIRE(record.source == topn_expression);
					REQUIRE(memo.ResolveGroup(record.target) == memo.ResolveGroup(topn_group));
					auto alternatives = memo.GetLogicalGroupExpressions(topn_group);
					REQUIRE(alternatives.size() == 2);
					REQUIRE(std::find(alternatives.begin(), alternatives.end(), topn_expression) != alternatives.end());
					auto paired = memo.ExtractLogicalPlan(record.insertion.expression, *binder, budget);
					vector<NativeTopKeyPair> pairs;
					REQUIRE(GroupByTopKey::DescribeExistingPairs(*paired, pairs));
					REQUIRE(pairs.size() == 1);
					REQUIRE(FindLogicalTopKey(*paired).limit == 4);
					REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *paired));
					auto after = memo.GetVersion();
					REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
					REQUIRE(memo.GetVersion() == after);
					REQUIRE(rules.GetCandidateRecords().size() == 1);
				}
				idx_t gets = 0;
				idx_t keys = 0;
				for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
					if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
						continue;
					}
					auto &op = memo.GetOperatorSnapshot(GroupExpressionId(i)).GetOperator();
					if (op.type == LogicalOperatorType::LOGICAL_TOP_KEY_FILTER) {
						keys++;
						REQUIRE_FALSE(op.Cast<LogicalTopKeyFilter>().dynamic_filter);
					} else if (op.type == LogicalOperatorType::LOGICAL_TOP_N) {
						REQUIRE_FALSE(op.Cast<LogicalTopN>().dynamic_filter);
					} else if (op.type == LogicalOperatorType::LOGICAL_GET) {
						gets++;
						REQUIRE_FALSE(op.Cast<LogicalGet>().table_filters.HasFilters());
					}
				}
				REQUIRE(gets == original_gets);
				REQUIRE(keys == (mode == 2 ? 1 : 0));
				REQUIRE(memo.ResolveGroup(root).IsValid());
				con.Rollback();
			}
		}
	}
}

TEST_CASE("Native TopKey root construction separates pure keys from runtime boundary binding",
          "[cbo][cbo_top_key_state][cbo_top_key_rule]") {
	for (auto &sql : vector<string> {
	         TOP_KEY_SQL,
	         "SELECT k,count(*) FROM cbo_top_key_source GROUP BY k ORDER BY k::DOUBLE/7 DESC LIMIT 3 OFFSET 1",
	         "SELECT k,count(*) n FROM cbo_top_key_source GROUP BY k ORDER BY k,n DESC LIMIT 3 OFFSET 1"}) {
		DYNAMIC_SECTION(sql) {
			DuckDB db(nullptr);
			Connection con(db);
			InitializeTopKeyInput(con);
			con.BeginTransaction();
			shared_ptr<Binder> binder;
			auto plan = BindRuleTopN(con, binder, sql);
			auto &native_topn = FindUnaryTopNOwner(plan)->Cast<LogicalTopN>();
			auto old_boundary = native_topn.dynamic_filter;
			if (old_boundary) {
				old_boundary->SetValue(
				    MatrixPoison(native_topn.orders[0].expression->GetReturnType(), native_topn.orders[0].type));
			}
			Memo input;
			auto input_root = input.InsertLogicalPlan(std::move(plan));
			plan = input.CopyRepresentativePlan(input_root);
			auto &topn = *FindUnaryTopNOwner(plan);
			REQUIRE_FALSE(topn.Cast<LogicalTopN>().dynamic_filter);
			idx_t checkpoints = 0;
			RandomEngine expected_rng(123);
			RandomEngine::Get(*con.context).SetSeed(123);
			REQUIRE(GroupByTopKey::TryRewriteTopNRoot(topn, *binder, [&]() { checkpoints++; }));
			REQUIRE(checkpoints > 0);
			REQUIRE(RandomEngine::Get(*con.context).NextRandomInteger64() == expected_rng.NextRandomInteger64());
			plan->ResolveOperatorTypes();
			vector<NativeTopKeyPair> pairs;
			REQUIRE(GroupByTopKey::DescribeExistingPairs(*plan, pairs));
			REQUIRE(pairs.size() == 1);
			REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *plan));
			auto &filter = FindLogicalTopKey(*plan);
			REQUIRE(filter.limit == 4);
			REQUIRE(filter.orders.size() == 1);
			REQUIRE(filter.orders[0].expression->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF);
			if (sql.find("DOUBLE") != string::npos) {
				REQUIRE(filter.children[0]->type == LogicalOperatorType::LOGICAL_PROJECTION);
			}
			REQUIRE_FALSE(GroupByTopKey::TryRewriteTopNRoot(topn, *binder));
			vector<reference<LogicalOperator>> pending {*plan};
			while (!pending.empty()) {
				auto &node = pending.back().get();
				pending.pop_back();
				if (node.type == LogicalOperatorType::LOGICAL_TOP_KEY_FILTER) {
					REQUIRE_FALSE(node.Cast<LogicalTopKeyFilter>().dynamic_filter);
				} else if (node.type == LogicalOperatorType::LOGICAL_TOP_N) {
					REQUIRE_FALSE(node.Cast<LogicalTopN>().dynamic_filter);
				} else if (node.type == LogicalOperatorType::LOGICAL_GET) {
					REQUIRE_FALSE(node.Cast<LogicalGet>().table_filters.HasFilters());
				}
				for (auto &child : node.children) {
					pending.push_back(*child);
				}
			}
			if (old_boundary) {
				REQUIRE(old_boundary->initialized.load());
			}
			con.Rollback();
		}
	}
}

namespace {
MemoBinding FindTopKeyRuleBinding(const Memo &memo, SearchBudget &budget,
                                  LogicalOperatorType root_type = LogicalOperatorType::LOGICAL_TOP_N) {
	vector<MemoBinding> bindings;
	auto pattern = MemoPattern::CreateOperatorPattern(root_type, {MemoPattern::CreateProjectionAggregatePattern()});
	for (idx_t i = 0; i < memo.GetGroupCount(); i++) {
		auto group = GroupId(i);
		if (memo.ResolveGroup(group) != group) {
			continue;
		}
		REQUIRE(NativeRuleAdapter::EnumerateBindings(memo, group, pattern, budget, [&](const MemoBinding &binding) {
			        bindings.push_back(binding);
			        return true;
		        }) == MemoMatchResult::COMPLETED);
	}
	REQUIRE(bindings.size() == 1);
	return bindings[0];
}

struct TopKeyCopyCountData : public FunctionData {
	explicit TopKeyCopyCountData(shared_ptr<idx_t> copies) : copies(std::move(copies)) {
	}
	unique_ptr<FunctionData> Copy() const override {
		(*copies)++;
		return make_uniq<TopKeyCopyCountData>(copies);
	}
	bool Equals(const FunctionData &other) const override {
		return copies == other.Cast<TopKeyCopyCountData>().copies;
	}
	shared_ptr<idx_t> copies;
};
} // namespace

TEST_CASE("Native TopKey captures its aggregate payload in one rewrite",
          "[cbo][cbo_top_key_rule][cbo_top_key_capture]") {
	const bool merge_input = GENERATE(false, true);
	CAPTURE(merge_input);
	DuckDB db(nullptr);
	Connection con(db);
	InitializeTopKeyInput(con);
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto plan = BindRuleTopN(con, binder, "SELECT k,sum(abs(k)) FROM cbo_top_key_source GROUP BY k ORDER BY k LIMIT 3");
	reference<LogicalOperator> current = *plan;
	while (current.get().type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		REQUIRE(current.get().children.size() == 1);
		current = *current.get().children[0];
	}
	REQUIRE(current.get().expressions.size() == 1);
	auto &aggregate = current.get().expressions[0]->Cast<BoundAggregateExpression>();
	auto &arguments = aggregate.GetChildrenMutable();
	REQUIRE(arguments.size() == 1);
	auto copies = make_shared_ptr<idx_t>(0);
	arguments[0]->Cast<BoundFunctionExpression>().BindInfoMutable() = make_uniq<TopKeyCopyCountData>(copies);
	if (merge_input) {
		auto filter = make_uniq<LogicalFilter>();
		filter->children.push_back(std::move(current.get().children[0]));
		filter->ResolveOperatorTypes();
		current.get().children[0] = std::move(filter);
	}
	Memo memo;
	memo.InsertLogicalPlan(std::move(plan));
	SearchBudget budget(*con.context, 100000);
	auto binding = FindTopKeyRuleBinding(memo, budget);
	const auto before = budget.GetConsumedWork(SearchWork::GENERATE);
	*copies = 0;
	vector<idx_t> mapping;
	auto candidate = NativeCandidatePlan::CreateTopKeyRewrite(memo, binding, budget, *binder, mapping);
	REQUIRE(candidate);
	INFO("generate work " << budget.GetConsumedWork(SearchWork::GENERATE) - before);
	CHECK(*copies == 2);
	CHECK(budget.GetConsumedWork(SearchWork::GENERATE) - before < 50);
	if (merge_input) {
		reference<const MemoBinding> aggregate_binding = binding;
		while (memo.GetOperatorSnapshot(aggregate_binding.get().expression).GetOperator().type !=
		       LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			aggregate_binding = aggregate_binding.get().children.at(0);
		}
		auto input = aggregate_binding.get().children.at(0).group;
		auto representative = memo.GetRepresentativeExpressionId(input);
		auto scan = memo.GetChildGroups(representative).at(0);
		REQUIRE(input != scan);
		memo.MergeGroups(scan, input);
		REQUIRE(memo.ResolveGroup(input) == scan);
	}
	REQUIRE(memo.InsertEquivalentPlan(binding.group, std::move(*candidate), mapping));
	CHECK(memo.GetLogicalGroupExpressions(binding.group).size() == 2);
	con.Rollback();
}

TEST_CASE("Native TopKey rejects a candidate from a rolled back source",
          "[cbo][cbo_top_key_rule][cbo_top_key_capture]") {
	DuckDB db(nullptr);
	Connection con(db);
	InitializeTopKeyInput(con);
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	Memo memo;
	memo.InsertLogicalPlan(BindRuleTopN(con, binder, TOP_KEY_SQL));
	SearchBudget budget(*con.context, 100000);
	auto binding = FindTopKeyRuleBinding(memo, budget);
	auto child = memo.GetChildGroups(binding.expression).at(0);
	auto top = [&](idx_t limit) {
		auto node = memo.GetOperatorSnapshot(binding.expression).CopyOperatorWithoutChildren();
		node->Cast<LogicalTopN>().limit = limit;
		node->children.push_back(memo.CopyRepresentativePlan(child));
		node->ResolveOperatorTypes();
		return NativeOperatorSnapshot::CaptureOperator(std::move(node)).snapshot;
	};
	NativeCandidatePlan provisional;
	auto top_node = provisional.AddExpression(top(4), {NativeCandidateInput::ExistingGroup(child)});
	auto filter = make_uniq<LogicalFilter>();
	filter->children.push_back(memo.CopyRepresentativePlan(binding.group));
	filter->ResolveOperatorTypes();
	provisional.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(filter)).snapshot,
	                          {NativeCandidateInput::NewExpression(top_node)});
	const auto reused_group = GroupId(memo.GetGroupCount());
	const auto reused_expression = GroupExpressionId(memo.GetExpressionCount());
	optional<NativeCandidatePlan> stale;
	vector<idx_t> mapping;
	idx_t permits = 0;
	CHECK_FALSE(memo.InsertEquivalentPlan(binding.group, std::move(provisional), {}, [&] {
		if (++permits == 1) {
			return true;
		}
		REQUIRE(memo.GetRepresentativeExpressionId(reused_group) == reused_expression);
		auto pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_TOP_N,
		                                                  {MemoPattern::CreateProjectionAggregatePattern()});
		NativeBindingCursor cursor(memo, reused_expression, std::move(pattern), budget);
		MemoBinding temporary;
		REQUIRE(cursor.Next(temporary) == MemoBindingResult::MATCHED);
		stale = NativeCandidatePlan::CreateTopKeyRewrite(memo, temporary, budget, *binder, mapping);
		REQUIRE(stale);
		return false;
	}));
	REQUIRE(permits == 2);
	auto replacement = memo.InsertGroupExpression(top(5), {child});
	REQUIRE(replacement.group == reused_group);
	REQUIRE(replacement.expression == reused_expression);
	auto version = memo.GetVersion();
	REQUIRE_THROWS_MATCHES(memo.InsertEquivalentPlan(replacement.group, std::move(*stale), mapping), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("TopKey certificate")));
	CHECK(memo.GetVersion() == version);
	CHECK(memo.GetLogicalGroupExpressions(replacement.group) == vector<GroupExpressionId> {replacement.expression});
	con.Rollback();
}

TEST_CASE("TopKey root equivalence cannot be asserted by an unsigned native rewrite",
          "[cbo][cbo_top_key_state][cbo_top_key_rule]") {
	DuckDB db(nullptr);
	Connection con(db);
	InitializeTopKeyInput(con);
	con.BeginTransaction();
	shared_ptr<Binder> binder;
	auto plan = BindRuleTopN(con, binder, TOP_KEY_SQL);
	Memo memo;
	memo.InsertLogicalPlan(std::move(plan));
	SearchBudget budget(*con.context, 1000000);
	auto binding = FindTopKeyRuleBinding(memo, budget);
	auto fragment = NativeRuleFragment::CopyBinding(memo, binding, budget, *binder, 100000, 1000);
	REQUIRE(fragment);
	REQUIRE(GroupByTopKey::TryRewriteTopNRoot(*fragment->GetPlan(), *binder));
	auto mapping = fragment->GetOutputMapping();
	auto candidate = fragment->CreateCandidatePlan();
	REQUIRE(candidate);
	auto groups = memo.GetGroupCount();
	auto expressions = memo.GetExpressionCount();
	auto version = memo.GetVersion();
	REQUIRE_THROWS_MATCHES(memo.InsertEquivalentPlan(binding.group, std::move(*candidate), mapping), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("evaluation occurrences")));
	REQUIRE(memo.GetGroupCount() == groups);
	REQUIRE(memo.GetExpressionCount() == expressions);
	REQUIRE(memo.GetVersion() == version);
	REQUIRE(memo.GetLogicalGroupExpressions(binding.group).size() == 1);
	con.Rollback();
}

TEST_CASE("TopKey root certificates reject changed targets mappings and roots atomically",
          "[cbo][cbo_top_key_state][cbo_top_key_rule]") {
	for (idx_t variant : {idx_t(0), idx_t(1), idx_t(2), idx_t(3), idx_t(4), idx_t(5)}) {
		DYNAMIC_SECTION("variant=" << variant) {
			CAPTURE(variant);
			DuckDB db(nullptr);
			Connection con(db);
			InitializeTopKeyInput(con);
			con.BeginTransaction();
			shared_ptr<Binder> binder;
			auto plan = BindRuleTopN(con, binder, TOP_KEY_SQL);
			Memo memo;
			memo.InsertLogicalPlan(std::move(plan));
			SearchBudget budget(*con.context, 1000000);
			auto binding = FindTopKeyRuleBinding(memo, budget);
			vector<idx_t> mapping;
			auto candidate = NativeCandidatePlan::CreateTopKeyRewrite(memo, binding, budget, *binder, mapping);
			REQUIRE(candidate);
			REQUIRE(mapping.size() == 2);
			auto groups = memo.GetGroupCount();
			auto expressions = memo.GetExpressionCount();
			auto version = memo.GetVersion();
			if (variant == 0) {
				std::swap(mapping[0], mapping[1]);
				REQUIRE_THROWS_MATCHES(memo.InsertEquivalentPlan(binding.group, std::move(*candidate), mapping),
				                       std::exception,
				                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("TopKey")));
			} else if (variant == 1) {
				REQUIRE_THROWS_MATCHES(
				    candidate->GetRootSnapshot(), std::exception,
				    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("sealed TopKey")));
				const auto &snapshot = memo.GetOperatorSnapshot(binding.expression);
				auto changed = snapshot.CopyOperatorWithoutChildren();
				for (idx_t i = 0; i < snapshot.GetChildOutputBindings().size(); i++) {
					changed->children.push_back(make_uniq<LogicalEmptyResult>(snapshot.GetChildOutputTypes()[i],
					                                                          snapshot.GetChildOutputBindings()[i]));
				}
				auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(changed));
				REQUIRE_THROWS_MATCHES(
				    candidate->AddExpression(std::move(captured.snapshot),
				                             {NativeCandidateInput::ExistingGroup(binding.group)}),
				    std::exception, ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("sealed TopKey")));
			} else if (variant == 2) {
				shared_ptr<Binder> foreign_binder;
				auto foreign_plan = BindRuleTopN(con, foreign_binder, TOP_KEY_SQL);
				Memo foreign;
				foreign.InsertLogicalPlan(std::move(foreign_plan));
				auto foreign_binding = FindTopKeyRuleBinding(foreign, budget);
				auto foreign_groups = foreign.GetGroupCount();
				auto foreign_expressions = foreign.GetExpressionCount();
				auto foreign_version = foreign.GetVersion();
				REQUIRE_THROWS_MATCHES(
				    foreign.InsertEquivalentPlan(foreign_binding.group, std::move(*candidate), mapping), std::exception,
				    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("TopKey")));
				REQUIRE(foreign.GetGroupCount() == foreign_groups);
				REQUIRE(foreign.GetExpressionCount() == foreign_expressions);
				REQUIRE(foreign.GetVersion() == foreign_version);
			} else if (variant == 3) {
				idx_t permitted = 0;
				auto insertion = memo.InsertEquivalentPlan(binding.group, std::move(*candidate), mapping,
				                                           [&]() { return ++permitted == 1; });
				REQUIRE_FALSE(insertion);
				REQUIRE(permitted == 2);
			} else if (variant == 4) {
				idx_t permitted = 0;
				REQUIRE_THROWS_MATCHES(memo.InsertEquivalentPlan(
				                           binding.group, std::move(*candidate), mapping,
				                           [&]() {
					                           permitted++;
					                           return true;
				                           },
				                           [&]() {
					                           if (permitted) {
						                           throw InterruptException();
					                           }
				                           }),
				                       std::exception,
				                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("Interrupted")));
				REQUIRE(permitted == 1);
			} else {
				auto wrong_target = memo.GetChildGroups(binding.expression)[0];
				REQUIRE(wrong_target != binding.group);
				REQUIRE_THROWS_MATCHES(memo.InsertEquivalentPlan(wrong_target, std::move(*candidate), mapping),
				                       std::exception,
				                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("TopKey")));
			}
			REQUIRE(memo.GetGroupCount() == groups);
			REQUIRE(memo.GetExpressionCount() == expressions);
			REQUIRE(memo.GetVersion() == version);
			REQUIRE(memo.GetLogicalGroupExpressions(binding.group).size() == 1);
			vector<idx_t> retry_mapping;
			auto retry = NativeCandidatePlan::CreateTopKeyRewrite(memo, binding, budget, *binder, retry_mapping);
			REQUIRE(retry);
			auto inserted = memo.InsertEquivalentPlan(binding.group, std::move(*retry), retry_mapping);
			REQUIRE(inserted);
			REQUIRE(memo.GetLogicalGroupExpressions(binding.group).size() == 2);
			con.Rollback();
		}
	}
}

TEST_CASE("Generated rooted TopKey candidates execute independent fixed query roots",
          "[cbo][cbo_top_key_state][cbo_top_key_rule]") {
	for (const auto &sql : vector<string> {
	         TOP_KEY_SQL,
	         "SELECT k,count(*) FROM cbo_top_key_source GROUP BY k ORDER BY k::DOUBLE/7 DESC LIMIT 3 OFFSET 1",
	         "SELECT k,count(*) n FROM cbo_top_key_source GROUP BY k ORDER BY k,n DESC LIMIT 3 OFFSET 1"}) {
		for (idx_t threads : {idx_t(1), idx_t(2)}) {
			DYNAMIC_SECTION(sql << " threads=" << threads) {
				CAPTURE(sql, threads);
				DuckDB db(nullptr);
				DuckDB oracle_db(nullptr);
				Connection con(db);
				Connection oracle(oracle_db);
				REQUIRE_NO_FAIL(con.Query("SET threads=" + std::to_string(threads) +
				                          "; SET external_threads=1; SET debug_enable_cbo=false; "
				                          "SET disabled_optimizers='compressed_materialization'"));
				REQUIRE_NO_FAIL(oracle.Query("SET threads=1; SET external_threads=1; SET debug_enable_cbo=false; "
				                             "SET disabled_optimizers='compressed_materialization,group_by_top_key'"));
				const string setup = "CREATE TABLE cbo_top_key_source AS "
				                     "SELECT ((i*37)%1000)::BIGINT k FROM range(5000) r(i)";
				REQUIRE_NO_FAIL(con.Query(setup));
				REQUIRE_NO_FAIL(oracle.Query(setup));
				REQUIRE(TaskScheduler::GetScheduler(*con.context).NumberOfThreads() == threads);
				vector<shared_ptr<DynamicFilterData>> old_boundaries;
				auto input = [&](Connection &connection, shared_ptr<Binder> &binder) {
					auto logical = BindRuleTopN(connection, binder, sql);
					auto &upper = FindUnaryTopNOwner(logical)->Cast<LogicalTopN>();
					if (upper.dynamic_filter) {
						upper.dynamic_filter->SetValue(
						    MatrixPoison(upper.orders[0].expression->GetReturnType(), upper.orders[0].type));
						old_boundaries.push_back(upper.dynamic_filter);
					}
					Memo source;
					auto root = source.InsertLogicalPlan(std::move(logical));
					SearchBudget budget(*connection.context, 1000000);
					auto binding = FindTopKeyRuleBinding(source, budget);
					vector<idx_t> mapping;
					auto candidate =
					    NativeCandidatePlan::CreateTopKeyRewrite(source, binding, budget, *binder, mapping);
					REQUIRE(candidate);
					auto insertion = source.InsertEquivalentPlan(binding.group, std::move(*candidate), mapping);
					REQUIRE(insertion);
					auto paired = NativeRuleFragment::ExtractLogicalPlan(
					    source, root,
					    [&](GroupId group) {
						    return source.ResolveGroup(group) == source.ResolveGroup(binding.group)
						               ? insertion->expression
						               : source.GetRepresentativeExpressionId(group);
					    },
					    budget, *binder);
					REQUIRE_FALSE(FindLogicalTopKey(*paired).dynamic_filter);
					REQUIRE_FALSE(FindUnaryTopNOwner(paired)->Cast<LogicalTopN>().dynamic_filter);
					return paired;
				};
				CheckTopKeyMatrix(con, oracle, sql, threads, sql.find("DOUBLE") == string::npos, false, true, input);
				for (auto &old : old_boundaries) {
					REQUIRE(old->initialized.load());
				}
			}
		}
	}
}

TEST_CASE("CBO grouped unordered LIMIT retains fallback and generates a complete paired alternative",
          "[cbo][cbo_top_key_state][cbo_top_key_rule]") {
	for (const auto &sql :
	     vector<string> {"SELECT k,count(*) FROM cbo_top_key_source GROUP BY k LIMIT 3",
	                     "SELECT count(*) FROM cbo_top_key_source GROUP BY k LIMIT 3",
	                     "SELECT k AS key,count(*) n FROM cbo_top_key_source GROUP BY k LIMIT 3 OFFSET 0"}) {
		for (idx_t mode : {idx_t(0), idx_t(1), idx_t(2)}) {
			DYNAMIC_SECTION(sql << " mode=" << mode) {
				CAPTURE(sql, mode);
				DuckDB db(nullptr);
				Connection con(db);
				InitializeTopKeyInput(con);
				con.BeginTransaction();
				{
					shared_ptr<Binder> native_binder;
					auto native = BindRuleTopN(con, native_binder, sql);
					Optimizer optimizer(*native_binder, *con.context);
					GroupByTopKey legacy(optimizer);
					native = legacy.Optimize(std::move(native));
					REQUIRE(FindLogicalTopKey(*native).limit == 3);
					REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *native));
				}
				shared_ptr<Binder> binder;
				auto logical = BindRuleTopN(con, binder, sql);
				REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
				Memo memo;
				memo.InsertLogicalPlan(std::move(logical));
				GroupExpressionId source;
				for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
					if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
						continue;
					}
					auto expression = GroupExpressionId(i);
					auto &op = memo.GetOperatorSnapshot(expression).GetOperator();
					REQUIRE(op.type != LogicalOperatorType::LOGICAL_TOP_KEY_FILTER);
					if (op.type == LogicalOperatorType::LOGICAL_LIMIT) {
						REQUIRE_FALSE(source.IsValid());
						source = expression;
					}
				}
				REQUIRE(source.IsValid());
				auto group = memo.GetExpressionGroup(source);
				auto version = memo.GetVersion();
				SearchBudget budget(*con.context, mode == 0 ? 0 : 1000000);
				NativeRuleRegistry registry;
				RegisterNativeTopNRules(registry);
				NativeRulePolicy policy;
				if (mode == 1) {
					policy.disabled.insert(OptimizerType::GROUP_BY_TOP_KEY);
				}
				Optimizer optimizer(*binder, *con.context);
				NativeRuleSearch rules(optimizer, memo, budget, registry, policy);
				RandomEngine expected_rng(123);
				RandomEngine::Get(*con.context).SetSeed(123);
				auto status = rules.Explore();
				REQUIRE(RandomEngine::Get(*con.context).NextRandomInteger64() == expected_rng.NextRandomInteger64());
				if (mode) {
					REQUIRE(status == SchedulerResult::COMPLETED);
				}
				if (mode != 2) {
					REQUIRE(rules.GetCandidateRecords().empty());
					REQUIRE(memo.GetVersion() == version);
					if (!mode) {
						REQUIRE(budget.GetConsumedWork() == 0);
					}
				} else {
					REQUIRE(rules.GetCandidateRecords().size() == 1);
					auto &record = rules.GetCandidateRecords()[0];
					REQUIRE(record.source == source);
					REQUIRE(memo.ResolveGroup(record.target) == memo.ResolveGroup(group));
					auto alternatives = memo.GetLogicalGroupExpressions(group);
					REQUIRE(alternatives.size() == 2);
					REQUIRE(std::find(alternatives.begin(), alternatives.end(), source) != alternatives.end());
					auto paired = memo.ExtractLogicalPlan(record.insertion.expression, *binder, budget);
					vector<NativeTopKeyPair> pairs;
					REQUIRE(GroupByTopKey::DescribeExistingPairs(*paired, pairs));
					REQUIRE(pairs.size() == 1);
					REQUIRE(FindLogicalTopKey(*paired).limit == 3);
					REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *paired));
					auto after = memo.GetVersion();
					REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
					REQUIRE(memo.GetVersion() == after);
					REQUIRE(rules.GetCandidateRecords().size() == 1);
				}
				idx_t gets = 0;
				for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
					if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
						continue;
					}
					auto &op = memo.GetOperatorSnapshot(GroupExpressionId(i)).GetOperator();
					if (op.type == LogicalOperatorType::LOGICAL_TOP_N) {
						REQUIRE_FALSE(op.Cast<LogicalTopN>().dynamic_filter);
					} else if (op.type == LogicalOperatorType::LOGICAL_TOP_KEY_FILTER) {
						REQUIRE_FALSE(op.Cast<LogicalTopKeyFilter>().dynamic_filter);
					} else if (op.type == LogicalOperatorType::LOGICAL_GET) {
						gets++;
						REQUIRE_FALSE(op.Cast<LogicalGet>().table_filters.HasFilters());
					}
				}
				REQUIRE(gets == 1);
				con.Rollback();
			}
		}
	}
}

TEST_CASE("CBO unordered grouped OFFSET warns at selected fixed construction and not in probes",
          "[cbo][cbo_top_key_state][cbo_top_key_rule]") {
	DuckDB db(nullptr);
	Connection con(db);
	InitializeTopKeyInput(con);
	REQUIRE_NO_FAIL(con.Query("SET enable_logging=true; SET warnings_as_errors=true"));
	const string sql = "SELECT k,count(*) FROM cbo_top_key_source GROUP BY k LIMIT 3 OFFSET 1";
	con.BeginTransaction();
	{
		shared_ptr<Binder> native_binder;
		auto native = BindRuleTopN(con, native_binder, sql);
		Optimizer optimizer(*native_binder, *con.context);
		GroupByTopKey legacy(optimizer);
		REQUIRE_THROWS_MATCHES(
		    legacy.Optimize(std::move(native)), std::exception,
		    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("row order is not guaranteed")));
	}
	shared_ptr<Binder> binder;
	auto logical = BindRuleTopN(con, binder, sql);
	REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
	Memo memo;
	memo.InsertLogicalPlan(std::move(logical));
	SearchBudget budget(*con.context, 1000000);
	NativeRuleRegistry registry;
	RegisterNativeTopNRules(registry);
	Optimizer optimizer(*binder, *con.context);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	RandomEngine expected_rng(123);
	RandomEngine::Get(*con.context).SetSeed(123);
	REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
	REQUIRE(RandomEngine::Get(*con.context).NextRandomInteger64() == expected_rng.NextRandomInteger64());
	REQUIRE(rules.GetCandidateRecords().size() == 1);
	auto paired = memo.ExtractLogicalPlan(rules.GetCandidateRecords()[0].insertion.expression, *binder, budget);
	REQUIRE(FindLogicalTopKey(*paired).limit == 4);
	auto &converted_topn = FindUnaryTopNOwner(paired)->Cast<LogicalTopN>();
	REQUIRE(converted_topn.warn_unordered_offset);
	auto copied = paired->Copy(*con.context);
	REQUIRE(FindUnaryTopNOwner(copied)->Cast<LogicalTopN>().warn_unordered_offset);
	NativeTopNRecipe guarded(*con.context, converted_topn);
	converted_topn.warn_unordered_offset = false;
	REQUIRE_THROWS_MATCHES(guarded.Validate(*con.context, converted_topn), std::exception,
	                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("parameters or schema")));
	converted_topn.warn_unordered_offset = true;
	Memo selected;
	auto root = selected.InsertLogicalPlan(std::move(paired));
	SearchBudget fixed_budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, selected, fixed_budget);
	PhysicalSearchSession provider(*con.context, selected, statistics);
	SearchEngine engine(selected, statistics, fixed_budget, provider);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, fixed_budget);
	auto best = engine.Optimize(root, required);
	REQUIRE(best.best);
	auto artifact =
	    NativePlanSelection::ExtractPhysicalTree(selected, root, *best.best, provider, fixed_budget, *binder);
	REQUIRE_THROWS_MATCHES(
	    SealAndTranslate(*con.context, std::move(artifact)), std::exception,
	    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("row order is not guaranteed")));
	con.Rollback();
	auto recovered = con.Query("SELECT count(*) FROM cbo_top_key_source");
	REQUIRE_NO_FAIL(*recovered);
	REQUIRE(CHECK_COLUMN(recovered, 0, {5000}));
}

TEST_CASE("CBO logical-only explain retains selected unordered OFFSET diagnostics",
          "[cbo][cbo_top_key_state][cbo_top_key_diagnostics]") {
	for (idx_t budget : {idx_t(0), idx_t(1000000)}) {
		for (idx_t kind : {idx_t(0), idx_t(1), idx_t(2), idx_t(3)}) {
			DYNAMIC_SECTION("budget=" << budget << " kind=" << kind) {
				CAPTURE(budget, kind);
				DuckDB db(nullptr);
				Connection con(db);
				REQUIRE_NO_FAIL(con.Query("SET threads=1; SET external_threads=1; SET debug_enable_cbo=true; "
				                          "SET enable_logging=true; SET warnings_as_errors=true; "
				                          "SET debug_cbo_budget=" +
				                          std::to_string(budget)));
				REQUIRE_NO_FAIL(con.Query("CREATE TABLE diagnostic_source AS "
				                          "SELECT (i%20)::BIGINT k FROM range(500) r(i)"));
				if (kind == 3) {
					REQUIRE_NO_FAIL(con.Query("SET explain_output='optimized_only'"));
				}
				const string prefix = kind == 0 ? "" : kind == 2 ? "EXPLAIN (SQL) " : "EXPLAIN ";
				auto warned =
				    con.Query(prefix + "SELECT k,count(*) FROM diagnostic_source GROUP BY k LIMIT 3 OFFSET 1");
				REQUIRE(warned->HasError());
				REQUIRE(warned->GetError().find("row order is not guaranteed") != string::npos);
				REQUIRE_NO_FAIL(
				    con.Query(prefix + "SELECT k,count(*) FROM diagnostic_source GROUP BY k LIMIT 3 OFFSET 0"));
				REQUIRE_NO_FAIL(con.Query(
				    prefix + "SELECT k,count(*) FROM diagnostic_source GROUP BY k ORDER BY k LIMIT 3 OFFSET 1"));
			}
		}
	}
}

TEST_CASE("Generated unordered grouped LIMIT roots retain complete groups under repeated fixed execution",
          "[cbo][cbo_top_key_state][cbo_top_key_rule]") {
	const vector<string> projections {"k,count(*)", "k,count(*) n,sum(v) s", "count(*) n,sum(v) s"};
	for (const auto &projection : projections) {
		for (idx_t source_kind : {idx_t(0), idx_t(1), idx_t(2)}) {
			for (idx_t threads : {idx_t(1), idx_t(2)}) {
				DYNAMIC_SECTION(projection << " source=" << source_kind << " threads=" << threads) {
					CAPTURE(projection, source_kind, threads);
					DuckDB db(nullptr);
					DuckDB oracle_db(nullptr);
					Connection con(db);
					Connection oracle(oracle_db);
					REQUIRE_NO_FAIL(con.Query("SET threads=" + std::to_string(threads) +
					                          "; SET external_threads=1; SET debug_enable_cbo=false; "
					                          "SET disabled_optimizers='compressed_materialization'"));
					REQUIRE_NO_FAIL(
					    oracle.Query("SET threads=1; SET external_threads=1; SET debug_enable_cbo=false; "
					                 "SET disabled_optimizers='compressed_materialization,group_by_top_key'"));
					const string key = source_kind == 2 ? "NULL::BIGINT"
					                   : source_kind == 1
					                       ? "CASE WHEN i%1000=0 THEN NULL::BIGINT ELSE ((i*37)%1000)::BIGINT END"
					                       : "((i*37)%1000)::BIGINT";
					const string setup =
					    "CREATE TABLE cbo_top_key_source AS SELECT " + key + " k,i::BIGINT v FROM range(5000) r(i)";
					REQUIRE_NO_FAIL(con.Query(setup));
					REQUIRE_NO_FAIL(oracle.Query(setup));
					REQUIRE(TaskScheduler::GetScheduler(*con.context).NumberOfThreads() == threads);
					const string full = "SELECT " + projection + " FROM cbo_top_key_source GROUP BY k";
					const string sql = full + " LIMIT 3 OFFSET 0";
					vector<shared_ptr<DynamicFilterData>> old_boundaries;
					auto input = [&](Connection &connection, shared_ptr<Binder> &binder) {
						{
							shared_ptr<Binder> native_binder;
							auto native = BindRuleTopN(connection, native_binder, sql);
							Optimizer optimizer(*native_binder, *connection.context);
							GroupByTopKey legacy(optimizer);
							native = legacy.Optimize(std::move(native));
							auto &filter = FindLogicalTopKey(*native);
							REQUIRE(filter.limit == 3);
							if (filter.dynamic_filter) {
								filter.dynamic_filter->SetValue(
								    MatrixPoison(filter.orders[0].expression->GetReturnType(), filter.orders[0].type));
								old_boundaries.push_back(filter.dynamic_filter);
							}
						}
						auto logical = BindRuleTopN(connection, binder, sql);
						Memo source;
						auto root = source.InsertLogicalPlan(std::move(logical));
						SearchBudget budget(*connection.context, 1000000);
						auto binding = FindTopKeyRuleBinding(source, budget, LogicalOperatorType::LOGICAL_LIMIT);
						vector<idx_t> mapping;
						auto candidate =
						    NativeCandidatePlan::CreateTopKeyRewrite(source, binding, budget, *binder, mapping);
						REQUIRE(candidate);
						auto insertion = source.InsertEquivalentPlan(binding.group, std::move(*candidate), mapping);
						REQUIRE(insertion);
						auto paired = NativeRuleFragment::ExtractLogicalPlan(
						    source, root,
						    [&](GroupId group) {
							    return source.ResolveGroup(group) == source.ResolveGroup(binding.group)
							               ? insertion->expression
							               : source.GetRepresentativeExpressionId(group);
						    },
						    budget, *binder);
						REQUIRE_FALSE(FindUnaryTopNOwner(paired)->Cast<LogicalTopN>().warn_unordered_offset);
						return paired;
					};
					CheckTopKeyMatrix(con, oracle, sql, threads, source_kind != 2, false, true, input, full, 3);
					for (auto &old : old_boundaries) {
						REQUIRE(old->initialized.load());
					}
				}
			}
		}
	}
}

TEST_CASE("CBO TopKey root exploration respects native semantic guards and key capacity boundaries",
          "[cbo][cbo_top_key_state][cbo_top_key_guards]") {
	struct GuardCase {
		string name;
		string sql;
		bool eligible;
		bool override_topn = false;
		idx_t limit = 3;
		idx_t offset = 0;
	};
	const string base = "SELECT k,count(*) FROM guard_source GROUP BY k ORDER BY k LIMIT 3";
	const vector<GuardCase> cases {
	    {"ordered base", base, true},
	    {"ordered distinct", "SELECT k FROM guard_source GROUP BY k ORDER BY k LIMIT 3", true},
	    {"single grouping set",
	     "SELECT k,g,count(*) FROM guard_source GROUP BY GROUPING SETS ((k,g)) ORDER BY k,g LIMIT 3", true},
	    {"multiple grouping sets",
	     "SELECT k,g,count(*) FROM guard_source GROUP BY GROUPING SETS ((k),(g)) ORDER BY k,g LIMIT 3", false},
	    {"grouping function", "SELECT k,GROUPING(k),count(*) FROM guard_source GROUP BY k ORDER BY k LIMIT 3", false},
	    {"rollup", "SELECT k,count(*) FROM guard_source GROUP BY ROLLUP(k) ORDER BY k LIMIT 3", false},
	    {"having barrier", "SELECT k,count(*) FROM guard_source GROUP BY k HAVING count(*)>3 ORDER BY k LIMIT 3",
	     false},
	    {"window barrier", "SELECT k,count(*),count(*) OVER () FROM guard_source GROUP BY k ORDER BY k LIMIT 3", false},
	    {"ungrouped", "SELECT count(*) c FROM guard_source ORDER BY c LIMIT 3", false},
	    {"aggregate leading order", "SELECT k,count(*) c FROM guard_source GROUP BY k ORDER BY c DESC,k LIMIT 3",
	     false},
	    {"throwing projection", "SELECT k,sum(v)::TINYINT FROM guard_source GROUP BY k ORDER BY k LIMIT 3", false},
	    {"throwing decimal sum", "SELECT k,sum(x) FROM guard_source GROUP BY k ORDER BY k LIMIT 3", false},
	    {"throwing histogram", "SELECT k,histogram_exact(v,[1]) FROM guard_source GROUP BY k ORDER BY k LIMIT 3",
	     false},
	    {"volatile argument", "SELECT k,count(nextval('guard_seq')) FROM guard_source GROUP BY k ORDER BY k LIMIT 3",
	     false},
	    {"volatile filter",
	     "SELECT k,count(*) FILTER (WHERE random()>0) FROM guard_source GROUP BY k ORDER BY k LIMIT 3", false},
	    {"volatile grouping",
	     "SELECT nextval('guard_seq') key,count(*) FROM guard_source GROUP BY key ORDER BY key LIMIT 3", false},
	    {"unsupported interval", "SELECT iv,count(*) FROM guard_source GROUP BY iv ORDER BY iv LIMIT 3", false},
	    {"nonexact derived key", "SELECT d,count(*) FROM guard_source GROUP BY d ORDER BY d/7 LIMIT 3", false},
	    {"direct floating key", "SELECT d,count(*) FROM guard_source GROUP BY d ORDER BY d LIMIT 3", true},
	    {"derived exact input", "SELECT k,count(*) FROM guard_source GROUP BY k ORDER BY k::DOUBLE/7 LIMIT 3", true},
	    {"unordered plain", "SELECT k,count(*) FROM guard_source GROUP BY k LIMIT 3", true},
	    {"unordered distinct", "SELECT k FROM guard_source GROUP BY k LIMIT 3", false},
	    {"unordered volatile projection", "SELECT nextval('guard_seq'),count(*) FROM guard_source GROUP BY k LIMIT 3",
	     false},
	    {"unordered throwing projection", "SELECT k::TINYINT,count(*) FROM guard_source GROUP BY k LIMIT 3", false},
	    {"unordered volatile argument", "SELECT k,count(nextval('guard_seq')) FROM guard_source GROUP BY k LIMIT 3",
	     false},
	    {"runtime offset", "SELECT k,count(*) FROM guard_source GROUP BY k LIMIT 3 OFFSET (random()*0+2)::INTEGER",
	     false},
	    {"percentage limit", "SELECT k,count(*) FROM guard_source GROUP BY k LIMIT 3%", false},
	    {"offset only", "SELECT k,count(*) FROM guard_source GROUP BY k OFFSET 2", false},
	    {"unordered nested key", "SELECT l,count(*) FROM guard_source GROUP BY l LIMIT 3", true},
	    {"unordered unsupported interval", "SELECT iv,count(*) FROM guard_source GROUP BY iv LIMIT 3", false},
	    {"unordered throwing aggregate", "SELECT k,sum(x) FROM guard_source GROUP BY k LIMIT 3", false},
	    {"unordered grouping sets", "SELECT k,g,count(*) FROM guard_source GROUP BY GROUPING SETS ((k),(g)) LIMIT 3",
	     false},
	    {"unordered ungrouped", "SELECT count(*) FROM guard_source LIMIT 3", false},
	    {"zero key capacity", base, false, true, 0, 0},
	    {"maximum key capacity", base, true, true, 10000, 0},
	    {"excess key capacity", base, false, true, 10001, 0},
	    {"maximum with offset", base, true, true, 9999, 1},
	    {"excess with offset", base, false, true, 9999, 2},
	    {"overflowing offset", base, false, true, 3, NumericLimits<idx_t>::Maximum()}};
	for (auto &entry : cases) {
		for (idx_t mode : {idx_t(0), idx_t(1), idx_t(2)}) {
			DYNAMIC_SECTION(entry.name << " mode=" << mode) {
				CAPTURE(entry.name, entry.sql, mode);
				DuckDB db(nullptr);
				Connection con(db);
				REQUIRE_NO_FAIL(con.Query("SET threads=1; SET external_threads=1; SET debug_enable_cbo=false; "
				                          "SET disabled_optimizers='compressed_materialization'; "
				                          "CREATE SEQUENCE guard_seq; "
				                          "CREATE TABLE guard_source AS SELECT (i%1000)::BIGINT k,(i%7)::BIGINT g, "
				                          "i::BIGINT v,(i%1000)::DOUBLE d,[i%5,NULL] l, "
				                          "CASE WHEN i%2=0 THEN '50000000000000000000000000000000000'::DECIMAL(38,0) "
				                          "ELSE '-50000000000000000000000000000000000'::DECIMAL(38,0) END x, "
				                          "INTERVAL (i%7) DAY iv FROM range(5000) r(i)"));
				con.BeginTransaction();
				{
					auto bind = [&](shared_ptr<Binder> &binder) {
						auto plan = BindRuleTopN(con, binder, entry.sql);
						if (entry.override_topn) {
							auto &topn = FindUnaryTopNOwner(plan)->Cast<LogicalTopN>();
							topn.limit = entry.limit;
							topn.offset = entry.offset;
						}
						return plan;
					};
					auto count_keys = [](const LogicalOperator &root) {
						idx_t count = 0;
						vector<reference<const LogicalOperator>> nodes {root};
						while (!nodes.empty()) {
							auto &node = nodes.back().get();
							nodes.pop_back();
							count += node.type == LogicalOperatorType::LOGICAL_TOP_KEY_FILTER;
							for (auto &child : node.children) {
								nodes.push_back(*child);
							}
						}
						return count;
					};
					shared_ptr<Binder> native_binder;
					auto native = bind(native_binder);
					Optimizer native_optimizer(*native_binder, *con.context);
					GroupByTopKey legacy(native_optimizer);
					native = legacy.Optimize(std::move(native));
					REQUIRE(count_keys(*native) == (entry.eligible ? 1 : 0));
					shared_ptr<Binder> binder;
					auto logical = bind(binder);
					REQUIRE(count_keys(*logical) == 0);
					if (entry.eligible) {
						REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *logical));
					}
					RandomEngine expected_rng(123);
					RandomEngine::Get(*con.context).SetSeed(123);
					Memo memo;
					memo.InsertLogicalPlan(std::move(logical));
					vector<pair<GroupExpressionId, GroupId>> seeds;
					for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
						if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
							continue;
						}
						auto expression = GroupExpressionId(i);
						seeds.emplace_back(expression, memo.GetExpressionGroup(expression));
					}
					auto version = memo.GetVersion();
					SearchBudget budget(*con.context, mode == 0 ? 0 : 1000000);
					NativeRuleRegistry registry;
					RegisterNativeTopNRules(registry);
					NativeRulePolicy policy;
					policy.disabled.insert(OptimizerType::TOP_N);
					if (mode == 1) {
						policy.disabled.insert(OptimizerType::GROUP_BY_TOP_KEY);
					}
					Optimizer optimizer(*binder, *con.context);
					NativeRuleSearch rules(optimizer, memo, budget, registry, policy);
					auto status = rules.Explore();
					REQUIRE(RandomEngine::Get(*con.context).NextRandomInteger64() ==
					        expected_rng.NextRandomInteger64());
					if (mode) {
						REQUIRE(status == SchedulerResult::COMPLETED);
					}
					const idx_t expected = entry.eligible && mode == 2 ? 1 : 0;
					REQUIRE(rules.GetCandidateRecords().size() == expected);
					idx_t keys = 0;
					for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
						if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
							continue;
						}
						auto &op = memo.GetOperatorSnapshot(GroupExpressionId(i)).GetOperator();
						if (op.type == LogicalOperatorType::LOGICAL_TOP_KEY_FILTER) {
							keys++;
							REQUIRE_FALSE(op.Cast<LogicalTopKeyFilter>().dynamic_filter);
						}
					}
					REQUIRE(keys == expected);
					for (auto &seed : seeds) {
						auto alternatives = memo.GetLogicalGroupExpressions(seed.second);
						REQUIRE(std::find(alternatives.begin(), alternatives.end(), seed.first) != alternatives.end());
					}
					if (!expected) {
						REQUIRE(memo.GetVersion() == version);
					}
					if (!mode) {
						REQUIRE(budget.GetConsumedWork() == 0);
					} else {
						auto after = memo.GetVersion();
						REQUIRE(rules.Explore() == SchedulerResult::COMPLETED);
						REQUIRE(memo.GetVersion() == after);
						REQUIRE(rules.GetCandidateRecords().size() == expected);
					}
				}
				con.Rollback();
				auto sequence = con.Query("SELECT nextval('guard_seq')");
				REQUIRE_NO_FAIL(*sequence);
				REQUIRE(sequence->Collection().Count() == 1);
				REQUIRE(sequence->Collection().GetRows().GetValue(0, 0).GetValue<int64_t>() == 1);
			}
		}
	}
}

#ifndef DUCKDB_NO_THREADS
TEST_CASE("CBO fixed TopKey roots recover after cancellation witnessed beyond an updated native boundary",
          "[cbo][cbo_top_key_state][cbo_top_key_cancel]") {
	for (bool generated : {false, true}) {
		for (idx_t threads : {idx_t(1), idx_t(2)}) {
			DYNAMIC_SECTION("generated=" << generated << " threads=" << threads) {
				CAPTURE(generated, threads);
				DuckDB db(nullptr);
				DuckDB oracle_db(nullptr);
				Connection con(db);
				Connection oracle(oracle_db);
				REQUIRE_NO_FAIL(con.Query("SET threads=" + std::to_string(threads) +
				                          "; SET external_threads=1; SET debug_enable_cbo=false; "
				                          "SET disabled_optimizers='compressed_materialization'; "
				                          "SET max_execution_time=10000"));
				REQUIRE_NO_FAIL(oracle.Query("SET threads=1; SET external_threads=1; SET debug_enable_cbo=false; "
				                             "SET disabled_optimizers='compressed_materialization,group_by_top_key'; "
				                             "SET max_execution_time=10000"));
				const string setup = "CREATE TABLE cbo_top_key_source AS SELECT ((i*37)%10000)::BIGINT k, "
				                     "i::BIGINT v FROM range(1000000) r(i)";
				REQUIRE_NO_FAIL(con.Query(setup));
				REQUIRE_NO_FAIL(oracle.Query(setup));
				REQUIRE(TaskScheduler::GetScheduler(*con.context).NumberOfThreads() == threads);
				const string sql = "SELECT k,count(*) n,sum(v) s FROM cbo_top_key_source GROUP BY k "
				                   "ORDER BY k LIMIT 3 OFFSET 1";
				TopKeyMatrixInputBuilder input;
				if (generated) {
					input = [&](Connection &connection, shared_ptr<Binder> &binder) {
						auto logical = BindRuleTopN(connection, binder, sql);
						Memo source;
						auto root = source.InsertLogicalPlan(std::move(logical));
						SearchBudget budget(*connection.context, 1000000);
						auto binding = FindTopKeyRuleBinding(source, budget);
						vector<idx_t> mapping;
						auto candidate =
						    NativeCandidatePlan::CreateTopKeyRewrite(source, binding, budget, *binder, mapping);
						REQUIRE(candidate);
						auto insertion = source.InsertEquivalentPlan(binding.group, std::move(*candidate), mapping);
						REQUIRE(insertion);
						return NativeRuleFragment::ExtractLogicalPlan(
						    source, root,
						    [&](GroupId group) {
							    return source.ResolveGroup(group) == source.ResolveGroup(binding.group)
							               ? insertion->expression
							               : source.GetRepresentativeExpressionId(group);
						    },
						    budget, *binder);
					};
				}
				idx_t cancellations = 0;
				auto cancel = [&](idx_t plan, PreparedStatement &prepared,
				                  const vector<vector<shared_ptr<DynamicFilterData>>> &fresh,
				                  const vector<optional_ptr<PhysicalOperator>> &roots) {
					CAPTURE(plan);
					REQUIRE(fresh[plan].size() == 2);
					REQUIRE(fresh[plan][0]);
					REQUIRE(fresh[plan][1]);
					auto snapshot = [](const shared_ptr<DynamicFilterData> &data) {
						annotated_lock_guard<annotated_shared_mutex> lock(data->lock);
						return make_pair(data->initialized.load(), data->constant);
					};
					vector<vector<pair<bool, Value>>> other_before(fresh.size());
					for (idx_t other = 0; other < fresh.size(); other++) {
						for (auto &state : fresh[other]) {
							other_before[other].push_back(state ? snapshot(state) : make_pair(false, Value()));
						}
					}
					const auto poison = Value::BIGINT(-1);
					for (auto &state : fresh[plan]) {
						state->SetValue(poison);
					}
					bool requested = false;
					auto &config = ClientConfig::GetConfig(*con.context);
					auto previous_collector = config.get_result_collector;
					idx_t collections = 0;
					config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
						REQUIRE(&data.physical_plan->Root() == roots[plan].get());
						collections++;
						return PhysicalResultCollector::GetResultCollector(context, data);
					};
					unique_ptr<QueryResult> result;
					try {
						result = prepared.Submit();
						result->Materialize();
						for (;;) {
							const auto state = result->ExecuteTask();
							if (IsTerminal(state)) {
								break;
							}
							const auto boundary = snapshot(fresh[plan][1]);
							if (boundary.first && !Value::NotDistinctFrom(boundary.second, poison)) {
								// Hold the driving thread between task slices until the request is delivered.
								std::thread interrupter([&]() { con.Interrupt(); });
								interrupter.join();
								requested = con.context->IsInterrupted();
								break;
							}
							if (state == QueryResultState::BLOCKED || state == QueryResultState::NO_TASKS_AVAILABLE) {
								result->WaitForTask();
							}
						}
						result->Complete();
					} catch (...) {
						config.get_result_collector = previous_collector;
						throw;
					}
					config.get_result_collector = previous_collector;
					CAPTURE(requested);
					REQUIRE(collections == 1);
					REQUIRE(requested);
					REQUIRE(result->HasError());
					REQUIRE(result->GetErrorType() == ExceptionType::INTERRUPT);
					REQUIRE(result->GetError().find(InterruptException::INTERRUPT_MESSAGE) != string::npos);
					cancellations++;
					for (idx_t other = 0; other < fresh.size(); other++) {
						if (other == plan) {
							continue;
						}
						for (idx_t state = 0; state < fresh[other].size(); state++) {
							if (fresh[other][state]) {
								auto after = snapshot(fresh[other][state]);
								REQUIRE(after.first == other_before[other][state].first);
								REQUIRE(Value::NotDistinctFrom(after.second, other_before[other][state].second));
							}
						}
					}
				};
				CheckTopKeyMatrix(con, oracle, sql, threads, true, false, true, input, {}, 4, cancel);
				REQUIRE(cancellations == 2);
			}
		}
	}
}

#endif
