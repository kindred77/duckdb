#include "duckdb/planner/expression/expression_barrier.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "catch.hpp"

#include "duckdb.hpp"
#include "duckdb/optimizer/filter_pushdown.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/logical_plan_statement.hpp"
#include "duckdb/planner/operator/logical_any_join.hpp"
#include "duckdb/planner/planner.hpp"

using namespace duckdb;

TEST_CASE("Inner join pushdown preserves projected columns when the join disappears", "[optimizer][filter_pushdown]") {
	string predicate;
	SECTION("One-sided predicate pushed below a cross product") {
		predicate = "l.i > 0";
	}
	SECTION("IN predicate deferred above a cross product") {
		predicate = "(l.i + r.i) IN (0, 2, 4, 6, 8, 10, 12, 14)";
	}

	DuckDB db;
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT l.i, l.s, r.i, " + predicate +
	                  " FROM (VALUES (1, 'left'), (0, 'rejected')) l(i,s) CROSS JOIN (VALUES (3)) r(i)");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto &project = *planner.plan;
	REQUIRE(project.type == LogicalOperatorType::LOGICAL_PROJECTION);
	REQUIRE(project.children[0]->type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT);
	auto join = make_uniq<LogicalAnyJoin>(JoinType::INNER);
	join->condition = std::move(project.expressions[3]);
	join->children = std::move(project.children[0]->children);
	join->left_projection_map = {ProjectionIndex(1), ProjectionIndex(0)};
	join->ResolveOperatorTypes();
	const auto bindings = join->GetColumnBindings();
	const auto types = join->types;

	Optimizer optimizer(*planner.binder, *con.context);
	FilterPushdown pushdown(optimizer);
	auto rewritten = pushdown.Rewrite(std::move(join));
	rewritten->ResolveOperatorTypes();
	CAPTURE(rewritten->GetName(), LogicalOperator::ColumnBindingsToString(rewritten->GetColumnBindings()),
	        LogicalOperator::ColumnBindingsToString(bindings));
	CHECK(rewritten->GetColumnBindings() == bindings);
	REQUIRE(rewritten->types == types);
	con.Query("SET enable_optimizer = false")->ThrowIfError();
	auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(rewritten)));
	result->ThrowIfError();
	REQUIRE(result->RowCount() == 1);
	auto row = result->Fetch();
	REQUIRE(row->GetValue(0, 0) == Value("left"));
	REQUIRE(row->GetValue(1, 0) == Value::INTEGER(1));
	REQUIRE(row->GetValue(2, 0) == Value::INTEGER(3));
}

TEST_CASE("Mapped pure filters retain native pushdown and exact output layout",
          "[optimizer][filter_pushdown][mapped_filter]") {
	const auto mode = GENERATE(idx_t(0), idx_t(1), idx_t(2), idx_t(3), idx_t(4), idx_t(5), idx_t(6));
	CAPTURE(mode);
	DuckDB db;
	Connection con(db);
	con.Query("SET threads=1; CREATE TABLE mapped_l(k INTEGER,s VARCHAR COLLATE NOCASE); "
	          "INSERT INTO mapped_l VALUES (1,'1'),(1,'1'),(2,'2'),(NULL,NULL); "
	          "CREATE TABLE mapped_r(k INTEGER); INSERT INTO mapped_r VALUES(1),(1),(2),(NULL); "
	          "CREATE SEQUENCE mapped_filter_calls")
	    ->ThrowIfError();
	con.BeginTransaction();
	string predicate = "l.k=r.k AND l.k<3";
	if (mode == 2) {
		predicate += " AND CAST(l.s AS INTEGER)>0";
	} else if (mode == 3) {
		predicate += " AND nextval('mapped_filter_calls')>0";
	} else if (mode == 4) {
		predicate += " AND FALSE";
	}
	Parser parser(*con.context);
	parser.ParseQuery(string("SELECT ") + (mode == 1 ? "count(*)" : "l.k,l.s,r.k") +
	                  " FROM mapped_l l,mapped_r r WHERE " + predicate);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto find_filter = [](unique_ptr<LogicalOperator> &root) -> reference<unique_ptr<LogicalOperator>> {
		reference<unique_ptr<LogicalOperator>> slot = root;
		while (slot.get()->type != LogicalOperatorType::LOGICAL_FILTER) {
			REQUIRE(slot.get()->children.size() == 1);
			slot = slot.get()->children[0];
		}
		return slot;
	};
	auto source = find_filter(planner.plan);
	auto &filter = source.get()->Cast<LogicalFilter>();
	filter.project_none = mode == 1;
	if (!filter.project_none) {
		filter.projection_map = {ProjectionIndex(1), ProjectionIndex(0), ProjectionIndex(1)};
	}
	if (mode == 6) {
		filter.projection_map = {ProjectionIndex(0), ProjectionIndex(1), ProjectionIndex(2)};
	}
	if (mode == 5) {
		filter.expressions[0] = ExpressionBarrier::Wrap(std::move(filter.expressions[0]));
	}
	filter.ResolveOperatorTypes();
	const auto bindings = filter.GetColumnBindings();
	const auto types = filter.types;
	auto plan = mode == 1 ? std::move(planner.plan) : std::move(source.get());
	plan->ResolveOperatorTypes();
	auto original = plan->Copy(*con.context);
	original->ResolveOperatorTypes();
	Optimizer optimizer(*planner.binder, *con.context);
	FilterPushdown pushdown(optimizer);
	auto target = find_filter(plan);
	target.get() = pushdown.Rewrite(std::move(target.get()));
	plan->ResolveOperatorTypes();
	CHECK(target.get()->GetColumnBindings() == bindings);
	REQUIRE(target.get()->types.size() == types.size());
	for (idx_t i = 0; i < types.size(); i++) {
		CHECK(target.get()->types[i].EqualsIncludingCollation(types[i]));
	}
	idx_t crosses = 0;
	idx_t joins = 0;
	vector<reference<LogicalOperator>> pending {*plan};
	while (!pending.empty()) {
		auto &node = pending.back().get();
		pending.pop_back();
		crosses += node.type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT;
		joins += node.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN;
		for (auto &child : node.children) {
			pending.push_back(*child);
		}
	}
	CHECK(crosses == (mode == 2 || mode == 3 || mode == 5 ? 1 : 0));
	CHECK(joins == (mode == 0 || mode == 1 || mode == 6 ? 1 : 0));
	if (mode == 6) {
		CHECK(target.get()->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
	}
	con.Query("SET enable_optimizer=false")->ThrowIfError();
	auto expected = con.Query(make_uniq<LogicalPlanStatement>(std::move(original)));
	expected->ThrowIfError();
	int64_t calls = 0;
	if (mode == 3) {
		auto value = con.Query("SELECT currval('mapped_filter_calls')");
		value->ThrowIfError();
		calls = value->Collection().GetRows().GetValue(0, 0).GetValue<int64_t>();
		REQUIRE(calls > 0);
	}
	auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
	actual->ThrowIfError();
	REQUIRE(actual->GetTypes() == expected->GetTypes());
	REQUIRE(actual->RowCount() == expected->RowCount());
	CHECK(actual->RowCount() == (mode == 1 ? 1 : mode == 4 ? 0 : 5));
	auto actual_rows = actual->Collection().GetRows();
	auto expected_rows = expected->Collection().GetRows();
	vector<bool> matched(expected->RowCount(), false);
	for (idx_t row = 0; row < actual->RowCount(); row++) {
		bool found = false;
		for (idx_t expected_row = 0; expected_row < expected->RowCount(); expected_row++) {
			if (matched[expected_row]) {
				continue;
			}
			bool equal = true;
			for (idx_t column = 0; column < actual->ColumnCount(); column++) {
				equal = equal && Value::NotDistinctFrom(actual_rows.GetValue(column, row),
				                                        expected_rows.GetValue(column, expected_row));
			}
			if (equal) {
				matched[expected_row] = found = true;
				break;
			}
		}
		CHECK(found);
	}
	if (mode == 1) {
		CHECK(actual_rows.GetValue(0, 0) == Value::BIGINT(5));
	} else if (mode == 3) {
		auto value = con.Query("SELECT currval('mapped_filter_calls')");
		value->ThrowIfError();
		CHECK(value->Collection().GetRows().GetValue(0, 0) == Value::BIGINT(2 * calls));
	}
	con.Rollback();
}
