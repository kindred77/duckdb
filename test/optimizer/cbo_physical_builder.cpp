#include "cbo_plan_fixture.hpp"
#include "duckdb/optimizer/cbo/engine/source_requests.hpp"
#include "duckdb/optimizer/cbo/operators/physical_scope.hpp"
#include "duckdb/optimizer/cbo/translate/hash_join_execution.hpp"
#include "duckdb/optimizer/cbo/operators/physical_pipeline.hpp"
#include "duckdb/optimizer/cbo/operators/physical_access.hpp"
#include "duckdb/optimizer/cbo/operators/native_relational.hpp"
#include "duckdb/optimizer/cbo/operators/physical_blocking.hpp"
#include "duckdb/optimizer/cbo/operators/physical_multi.hpp"
#include "duckdb/optimizer/cbo/operators/physical_join.hpp"
#include "duckdb/optimizer/cbo/operators/physical_statement.hpp"
#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/optimizer/cbo/operators/native_implementation.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/optimizer/cbo/search/memo.hpp"
#include "duckdb/optimizer/cbo/optimizer/cost_based_optimizer.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_fragment.hpp"
#include "duckdb/optimizer/cbo/search/search_scheduler.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/execution/operator/set/physical_cte.hpp"
#include "duckdb/execution/operator/scan/physical_column_data_scan.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/execution/operator/helper/physical_prepare.hpp"
#include "duckdb/execution/operator/helper/physical_result_collector.hpp"

using namespace duckdb;

namespace {
thread_local idx_t direct_preflight_dependency_calls = 0;

unique_ptr<LogicalOperator> BindPhysicalQuery(Connection &con, const string &sql) {
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	return std::move(planner.plan);
}

NativePhysicalImplementation FixtureImplementation(LogicalOperator &op, NativePhysicalImplementation join) {
	NativePhysicalImplementation implementation;
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_GET:
		implementation = NativePhysicalImplementation::TABLE_SCAN;
		break;
	case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
		implementation = NativePhysicalImplementation::DUMMY_SCAN;
		break;
	case LogicalOperatorType::LOGICAL_PROJECTION:
		implementation = NativePhysicalImplementation::PROJECTION;
		break;
	case LogicalOperatorType::LOGICAL_FILTER:
		implementation = NativePhysicalImplementation::FILTER;
		break;
	case LogicalOperatorType::LOGICAL_CTE_REF:
		implementation = NativePhysicalImplementation::COLUMN_DATA_SCAN;
		break;
	case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
		implementation = NativePhysicalImplementation::CROSS_PRODUCT;
		break;
	case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE:
		implementation = NativePhysicalImplementation::MATERIALIZED_CTE;
		break;
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
		implementation = join;
		break;
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
		implementation = op.Cast<LogicalAggregate>().groups.empty() ? NativePhysicalImplementation::UNGROUPED_AGGREGATE
		                                                            : NativePhysicalImplementation::HASH_AGGREGATE;
		break;
	case LogicalOperatorType::LOGICAL_ORDER_BY:
		implementation = NativePhysicalImplementation::ORDER;
		break;
	case LogicalOperatorType::LOGICAL_LIMIT:
		implementation = NativePhysicalImplementation::STREAMING_LIMIT;
		break;
	default:
		throw InternalException("Unexpected physical builder test operator");
	}
	return implementation;
}

template <class OP>
shared_ptr<const cbo::PhysicalOperator> FixtureDefinition(PhysicalOperatorId family,
                                                          unique_ptr<LogicalOperator> &logical) {
	logical->ResolveOperatorTypes();
	auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(logical));
	logical = captured.snapshot->CopyOperatorWithoutChildren();
	logical->children = std::move(captured.children);
	shared_ptr<const NativeOperatorSnapshot> snapshot(std::move(captured.snapshot));
	return make_shared_ptr<OP>(family, 0, std::move(snapshot));
}

unique_ptr<cbo::PhysicalExpression>
MakeNativeBuilderFixture(ClientContext &context, unique_ptr<LogicalOperator> logical,
                         NativePhysicalImplementation join = NativePhysicalImplementation::HASH_JOIN,
                         CTEExecutionPolicy policy = CTEExecutionPolicy::ADAPTIVE) {
	auto kind = FixtureImplementation(*logical, join);
	auto family = kind == NativePhysicalImplementation::MATERIALIZED_CTE && policy == CTEExecutionPolicy::MATERIALIZE
	                  ? PhysicalOperatorId(native_family::MATERIALIZED)
	                  : NativeFamily(kind);
	shared_ptr<const cbo::PhysicalOperator> definition;
	switch (kind) {
	case NativePhysicalImplementation::MATERIALIZED_CTE:
		if (policy == CTEExecutionPolicy::MATERIALIZE) {
			definition = FixtureDefinition<cbo::PhysicalMaterializedCTE>(family, logical);
		} else {
			definition = FixtureDefinition<cbo::PhysicalAdaptiveCTE>(family, logical);
		}
		break;
	case NativePhysicalImplementation::ORDER:
		definition = FixtureDefinition<cbo::PhysicalOrder>(family, logical);
		break;
	case NativePhysicalImplementation::HASH_AGGREGATE:
		definition = FixtureDefinition<cbo::PhysicalHashAggregate>(family, logical);
		break;
	case NativePhysicalImplementation::UNGROUPED_AGGREGATE:
		definition = FixtureDefinition<cbo::PhysicalUngroupedAggregate>(family, logical);
		break;
	case NativePhysicalImplementation::CROSS_PRODUCT:
		definition = FixtureDefinition<cbo::PhysicalCrossProduct>(family, logical);
		break;
	case NativePhysicalImplementation::NESTED_LOOP_JOIN:
		definition = FixtureDefinition<cbo::PhysicalNestedLoopJoin>(family, logical);
		break;
	case NativePhysicalImplementation::HASH_JOIN:
		definition = FixtureDefinition<cbo::PhysicalHashJoin>(family, logical);
		break;
	case NativePhysicalImplementation::COLUMN_DATA_SCAN:
		definition = FixtureDefinition<cbo::PhysicalCTEReference>(family, logical);
		break;
	case NativePhysicalImplementation::TABLE_SCAN:
		definition = FixtureDefinition<cbo::PhysicalScan>(family, logical);
		break;
	case NativePhysicalImplementation::DUMMY_SCAN:
		definition = FixtureDefinition<cbo::PhysicalDummyScan>(family, logical);
		break;
	case NativePhysicalImplementation::EMPTY_RESULT:
		definition = FixtureDefinition<cbo::PhysicalEmptyResult>(family, logical);
		break;
	case NativePhysicalImplementation::STREAMING_LIMIT:
		definition = FixtureDefinition<cbo::PhysicalStreamingLimit>(family, logical);
		break;
	case NativePhysicalImplementation::FILTER:
		definition = FixtureDefinition<cbo::PhysicalFilter>(family, logical);
		break;
	case NativePhysicalImplementation::PROJECTION:
		definition = FixtureDefinition<cbo::PhysicalProjection>(family, logical);
		break;
	default:
		throw InternalException("Missing physical builder fixture definition");
	}
	auto selected = MakeNativeExpression(std::move(definition));
	NativeBinding(*selected).implementation = kind;
	NativeBinding(*selected).physical_operator = family;
	if (NativeBinding(*selected).implementation == NativePhysicalImplementation::MATERIALIZED_CTE) {
		logical->ResolveOperatorTypes();
		NativeBinding(*selected).Set(NativeCTEParameters::Freeze(context, logical->children[0]->types,
		                                                         logical->Cast<LogicalMaterializedCTE>().materialize));
	}
	for (auto &child : logical->children) {
		selected->children.push_back(MakeNativeBuilderFixture(context, std::move(child), join));
	}
	logical->children.clear();
	vector<PhysicalSourceCapabilities> sources;
	for (auto &child : selected->children) {
		sources.push_back(*child->sources);
	}
	selected->sources = cbo::DescribeSources(*selected->op, sources);
	NativeBinding(*selected).local_operator = std::move(logical);
	return selected;
}

cbo::PhysicalExpression &NativeFixtureCTEConsumer(cbo::PhysicalExpression &node) {
	if (NativeBinding(node).local_operator->type == LogicalOperatorType::LOGICAL_CTE_REF) {
		return node;
	}
	REQUIRE(node.children.size() == 1);
	return NativeFixtureCTEConsumer(*node.children[0]);
}

optional_ptr<LogicalOperator> FindLogicalType(LogicalOperator &op, LogicalOperatorType type) {
	if (op.type == type) {
		return op;
	}
	for (auto &child : op.children) {
		auto result = FindLogicalType(*child, type);
		if (result) {
			return result;
		}
	}
	return nullptr;
}

optional_ptr<const PhysicalOperator> FindPhysicalType(const PhysicalOperator &op, PhysicalOperatorType type) {
	if (op.type == type) {
		return op;
	}
	for (auto &child : op.children) {
		auto result = FindPhysicalType(child, type);
		if (result) {
			return result;
		}
	}
	return nullptr;
}

idx_t CountPhysicalType(const PhysicalOperator &op, PhysicalOperatorType type) {
	idx_t count = op.type == type;
	for (auto &child : op.children) {
		count += CountPhysicalType(child.get(), type);
	}
	return count;
}
} // namespace

TEST_CASE("CBO builder constructs the fixed join algorithm without legacy reselection", "[cbo][cbo_physical_builder]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cb_left(k INTEGER,v VARCHAR); CREATE TABLE cb_right(k INTEGER)"));
	con.BeginTransaction();
	for (auto implementation :
	     {NativePhysicalImplementation::HASH_JOIN, NativePhysicalImplementation::NESTED_LOOP_JOIN}) {
		auto logical = BindPhysicalQuery(con, "SELECT a.v,b.k FROM cb_left a JOIN cb_right b ON a.k=b.k");
		auto join = FindLogicalType(*logical, LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
		REQUIRE(join);
		join->Cast<LogicalComparisonJoin>().left_projection_map = {ProjectionIndex(1)};
		LogicalDependencyList dependencies;
		auto plan = SealAndTranslate(
		    *con.context, MakeNativeBuilderFixture(*con.context, std::move(logical), implementation), dependencies);
		REQUIRE(dependencies.Set().size() == 2);
		auto expected = implementation == NativePhysicalImplementation::HASH_JOIN
		                    ? PhysicalOperatorType::HASH_JOIN
		                    : PhysicalOperatorType::NESTED_LOOP_JOIN;
		REQUIRE(CountPhysicalType(plan->Root(), expected) == 1);
		auto physical_join = FindPhysicalType(plan->Root(), expected);
		REQUIRE(physical_join);
		REQUIRE(physical_join->children[0].get().GetTypes() ==
		        vector<LogicalType> {LogicalType::INTEGER, LogicalType::VARCHAR});
		REQUIRE(physical_join->children[1].get().GetTypes() == vector<LogicalType> {LogicalType::INTEGER});
		REQUIRE(plan->Root().GetTypes() == vector<LogicalType> {LogicalType::VARCHAR, LogicalType::INTEGER});
		plan->Root().Verify();
	}
	con.Rollback();
}

TEST_CASE("CBO seals hash keys and payload slots before translating the join",
          "[cbo][cbo_physical_builder][cbo_hash_layout]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE hp(k INTEGER, v VARCHAR); CREATE TABLE hb(k INTEGER, v BIGINT)"));
	con.BeginTransaction();
	auto logical = BindPhysicalQuery(con, "SELECT a.v, b.v FROM hp a JOIN hb b ON a.k IS NOT DISTINCT FROM b.k");
	auto join = FindLogicalType(*logical, LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
	REQUIRE(join);
	auto &op = join->Cast<LogicalComparisonJoin>();
	op.left_projection_map = {ProjectionIndex(1)};
	op.right_projection_map = {ProjectionIndex(1)};
	cbo::PhysicalPlan selection;
	selection.root = MakeNativeBuilderFixture(*con.context, std::move(logical));
	auto &selected = *selection.root->children.at(0);
	REQUIRE(NativeBinding(selected).implementation == NativePhysicalImplementation::HASH_JOIN);
	auto sealed = NativePlanSelection::Seal(*con.context, std::move(selection));
	auto &layout = NativeBinding(selected).Execution<cbo::HashJoinExecution>().layout;
	REQUIRE(layout.keys.conditions.size() == 1);
	CHECK(layout.keys.conditions[0].GetComparisonType() == ExpressionType::COMPARE_NOT_DISTINCT_FROM);
	CHECK(layout.lhs_output_columns.col_idxs == vector<idx_t> {1});
	CHECK(layout.payload_columns.col_idxs == vector<idx_t> {1});
	CHECK(layout.rhs_output_columns.col_idxs == vector<idx_t> {1});
	auto plan = CBOPlanTranslator::Translate(*con.context, std::move(sealed));
	auto node = FindPhysicalType(plan->Root(), PhysicalOperatorType::HASH_JOIN);
	REQUIRE(node);
	const auto &hash = node->Cast<PhysicalHashJoin>();
	CHECK(hash.conditions.at(0).GetComparisonType() == ExpressionType::COMPARE_NOT_DISTINCT_FROM);
	CHECK(hash.lhs_output_columns.col_types == vector<LogicalType> {LogicalType::VARCHAR});
	CHECK(hash.payload_columns.col_types == vector<LogicalType> {LogicalType::BIGINT});
	plan->Root().Verify();
	con.Rollback();
}

TEST_CASE("CBO builder rejects incomplete or mismatched selected nodes before construction",
          "[cbo][cbo_physical_builder]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	REQUIRE_THROWS_WITH(SealAndTranslate(*con.context, nullptr), Catch::Contains("no root"));
	auto selected = MakeNativeBuilderFixture(*con.context, BindPhysicalQuery(con, "SELECT 42"));
	NativeBinding(*selected).implementation = NativePhysicalImplementation::HASH_JOIN;
	REQUIRE_THROWS_WITH(SealAndTranslate(*con.context, std::move(selected)), Catch::Contains("implementation"));
	con.Rollback();
}

TEST_CASE("CBO fixed native graphs execute and reuse after binder destruction", "[cbo][cbo_physical_builder]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cb_exec_left(k INTEGER,v INTEGER,p INTEGER[]); "
	                          "INSERT INTO cb_exec_left VALUES(1,10,[1,NULL]),(1,20,[]),(2,NULL,NULL),(3,7,[3]); "
	                          "CREATE TABLE cb_exec_right(k INTEGER); "
	                          "INSERT INTO cb_exec_right VALUES(1),(1),(2),(3),(NULL)"));
	const vector<string> queries {
	    "SELECT a.k,a.p FROM cb_exec_left a JOIN cb_exec_right b ON a.k=b.k ORDER BY a.k,a.p NULLS LAST LIMIT 4",
	    "SELECT a.k,sum(a.v) total FROM cb_exec_left a JOIN cb_exec_right b ON a.k=b.k "
	    "WHERE a.k<3 GROUP BY a.k ORDER BY a.k LIMIT 2 OFFSET 0",
	    "SELECT sum(v) total FROM cb_exec_left WHERE k<3"};
	for (auto implementation :
	     {NativePhysicalImplementation::HASH_JOIN, NativePhysicalImplementation::NESTED_LOOP_JOIN}) {
		for (auto &sql : queries) {
			CAPTURE(sql, implementation);
			auto expected = con.Query(sql);
			REQUIRE_NO_FAIL(*expected);
			auto prepared = con.Prepare(sql);
			REQUIRE_FALSE(prepared->HasError());
			optional_ptr<PhysicalOperator> selected;
			con.BeginTransaction();
			{
				Parser parser(*con.context);
				parser.ParseQuery(sql);
				Planner planner(*con.context);
				planner.CreatePlan(std::move(parser.statements[0]));
				auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
				owner.physical_plan = SealAndTranslate(
				    *con.context, MakeNativeBuilderFixture(*con.context, std::move(planner.plan), implementation));
				owner.names = planner.names;
				owner.types = planner.types;
				// The legacy optimizer forces data-source prepares to rebind; use this bound tree's properties.
				owner.properties = planner.properties;
				selected = owner.physical_plan->Root();
			}
			con.Commit();
			idx_t collections = 0;
			auto &config = ClientConfig::GetConfig(*con.context);
			config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
				collections++;
				REQUIRE(&data.physical_plan->Root() == selected.get());
				return PhysicalResultCollector::GetResultCollector(context, data);
			};
			for (idx_t repeat = 0; repeat < 3; repeat++) {
				auto result = prepared->Execute();
				REQUIRE_NO_FAIL(*result);
				REQUIRE(result->GetTypes() == expected->GetTypes());
				REQUIRE(result->GetNames() == expected->GetNames());
				REQUIRE(result->Collection().Count() == expected->Collection().Count());
				for (idx_t row = 0; row < result->Collection().Count(); row++) {
					for (idx_t col = 0; col < result->ColumnCount(); col++) {
						REQUIRE(Value::NotDistinctFrom(result->Collection().GetValue(col, row),
						                               expected->Collection().GetValue(col, row)));
					}
				}
			}
			config.get_result_collector = nullptr;
			REQUIRE(collections == 3);
		}
	}
}

TEST_CASE("CBO fixed native builder rejects illegal join algorithms and malformed child slots",
          "[cbo][cbo_physical_builder]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cb_illegal_left(k INTEGER); CREATE TABLE cb_illegal_right(k INTEGER)"));
	con.BeginTransaction();
	auto selected = MakeNativeBuilderFixture(
	    *con.context, BindPhysicalQuery(con, "SELECT * FROM cb_illegal_left a JOIN cb_illegal_right b ON a.k<b.k"));
	REQUIRE_THROWS_WITH(SealAndTranslate(*con.context, std::move(selected)), Catch::Contains("requires equality"));
	selected = MakeNativeBuilderFixture(*con.context, BindPhysicalQuery(con, "SELECT 42"));
	selected->children.emplace_back(nullptr);
	REQUIRE_THROWS_WITH(SealAndTranslate(*con.context, std::move(selected)), Catch::Contains("missing child"));
	selected = MakeNativeBuilderFixture(*con.context, BindPhysicalQuery(con, "SELECT 42"));
	selected->children.push_back(MakeNativeBuilderFixture(*con.context, BindPhysicalQuery(con, "SELECT 43")));
	REQUIRE_THROWS_WITH(SealAndTranslate(*con.context, std::move(selected)),
	                    Catch::Contains("does not match logical operator"));
	con.Rollback();
}

TEST_CASE("CBO native builder checks selection ownership before dependency callbacks", "[cbo][cbo_physical_builder]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cb_preflight(k INTEGER)"));
	con.BeginTransaction();
	auto logical = BindPhysicalQuery(con, "SELECT * FROM cb_preflight");
	auto get = FindLogicalType(*logical, LogicalOperatorType::LOGICAL_GET);
	REQUIRE(get);
	get->Cast<LogicalGet>().function.dependency = [](LogicalDependencyList &, const FunctionData *) {
		throw InvalidInputException("dependency callback must not run before validation");
	};
	auto selected = MakeNativeBuilderFixture(*con.context, std::move(logical));
	selected->children.emplace_back(nullptr);
	REQUIRE_THROWS_WITH(SealAndTranslate(*con.context, std::move(selected)), Catch::Contains("missing child"));
	selected = MakeNativeBuilderFixture(*con.context, BindPhysicalQuery(con, "SELECT 42"));
	con.Interrupt();
	REQUIRE_THROWS_WITH(SealAndTranslate(*con.context, std::move(selected)), Catch::Contains("Interrupted!"));
	con.Rollback();
}

TEST_CASE("CBO direct native preflight rejects a later child before any dependency callback",
          "[cbo][cbo_physical_builder][cbo_direct_physical_builder]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE r3_left(k INTEGER); CREATE TABLE r3_right(k INTEGER)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT l.k,r.k FROM r3_left l CROSS JOIN r3_right r");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto cross = FindLogicalType(*planner.plan, LogicalOperatorType::LOGICAL_CROSS_PRODUCT);
	REQUIRE(cross);
	REQUIRE(cross->children[0]->type == LogicalOperatorType::LOGICAL_GET);
	direct_preflight_dependency_calls = 0;
	cross->children[0]->Cast<LogicalGet>().function.dependency = [](LogicalDependencyList &, const FunctionData *) {
		direct_preflight_dependency_calls++;
	};
	CostBasedOptimizerOptions options;
	options.optional_work_limit = 0;
	CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
	auto selected = optimizer.OptimizePhysicalSelectionForTesting(std::move(planner.plan));
	auto &join = NativeBinding(*selected.root).implementation == NativePhysicalImplementation::CROSS_PRODUCT
	                 ? *selected.root
	                 : *selected.root->children.at(0);
	REQUIRE(NativeBinding(join).implementation == NativePhysicalImplementation::CROSS_PRODUCT);
	REQUIRE(join.children.size() == 2);
	REQUIRE(NativeBinding(*join.children[1]).implementation == NativePhysicalImplementation::TABLE_SCAN);
	NativeBinding(*join.children[1]).implementation = NativePhysicalImplementation::DUMMY_SCAN;
	REQUIRE_THROWS_WITH(SealAndTranslate(*con.context, std::move(selected.root)),
	                    Catch::Contains("does not match logical operator"));
	CHECK(direct_preflight_dependency_calls == 0);
	con.Rollback();
}

TEST_CASE("CBO direct physical builder executes ordinary selected plans",
          "[cbo][cbo_physical_builder][cbo_direct_physical_builder]") {
	DuckDB db(nullptr);
	Connection con(db);
	const auto sql =
	    GENERATE("SELECT 42::BIGINT k", "SELECT i+1 k FROM range(6) t(i) WHERE i>1 ORDER BY i",
	             "SELECT i k FROM range(6) t(i) LIMIT 3", "SELECT unnest([1,2,3])::BIGINT k",
	             "SELECT a.i k FROM range(6) a(i) JOIN range(6) b(i) ON a.i=b.i ORDER BY k",
	             "SELECT sum(i) k FROM range(6) t(i)", "SELECT 7::BIGINT k UNION ALL SELECT 9::BIGINT ORDER BY k",
	             "SELECT sum(i) OVER () k FROM range(6) t(i)",
	             "SELECT i k FROM range(6) t(i) USING SAMPLE 2 ROWS (reservoir,42) ORDER BY i");
	CAPTURE(sql);
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	optional_ptr<PhysicalOperator> root;
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CostBasedOptimizerOptions options;
		options.optional_work_limit = 0;
		CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
		auto selected = optimizer.OptimizePhysicalSelectionForTesting(std::move(planner.plan));
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = SealAndTranslate(*con.context, std::move(selected.root));
		owner.properties.always_require_rebind = false;
		root = owner.physical_plan->Root();
	}
	con.Commit();
	auto &config = ClientConfig::GetConfig(*con.context);
	idx_t collections = 0;
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		REQUIRE(&data.physical_plan->Root() == root.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	auto actual = prepared->Execute();
	REQUIRE_NO_FAIL(*actual);
	CHECK(actual->GetTypes() == expected->GetTypes());
	REQUIRE(actual->Collection().Count() == expected->Collection().Count());
	for (idx_t row = 0; row < actual->Collection().Count(); row++) {
		CHECK(actual->Collection().GetValue(0, row) == expected->Collection().GetValue(0, row));
	}
	config.get_result_collector = nullptr;
	CHECK(collections == 1);
}

TEST_CASE("CBO native builder retains the native debug vector wrapper",
          "[cbo][cbo_physical_builder][cbo_root_verification]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_verify_vector='dictionary_operator'"));
	con.BeginTransaction();
	auto logical = BindPhysicalQuery(con, "SELECT 42");
	cbo::PhysicalPlan selection;
	selection.root = MakeNativeBuilderFixture(*con.context, std::move(logical));
	auto sealed = NativePlanSelection::Seal(*con.context, std::move(selection));
	REQUIRE_NO_FAIL(con.Query("RESET debug_verify_vector"));
	auto plan = CBOPlanTranslator::Translate(*con.context, std::move(sealed));
	REQUIRE(plan->Root().type == PhysicalOperatorType::VERIFY_VECTOR);
	REQUIRE(plan->Root().GetTypes() == vector<LogicalType> {LogicalType::INTEGER});
	con.Rollback();
}

TEST_CASE("CBO freezes verification for PREPARE and its independent plan",
          "[cbo][cbo_physical_builder][cbo_direct_statement][cbo_root_verification]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("PREPARE frozen_check AS SELECT 17 AS answer");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	CostBasedOptimizer optimizer(*planner.binder, *con.context);
	auto selected = optimizer.OptimizePhysicalSelectionForTesting(std::move(planner.plan));
	auto sealed = NativePlanSelection::Seal(*con.context, std::move(selected));
	REQUIRE_NO_FAIL(con.Query("SET debug_verify_vector='dictionary_operator'"));
	auto plan = CBOPlanTranslator::Translate(*con.context, std::move(sealed));
	REQUIRE(plan->Root().type == PhysicalOperatorType::PREPARE);
	auto &inner = plan->Root().Cast<PhysicalPrepare>().prepared->physical_plan;
	REQUIRE(inner);
	CHECK(inner->Root().type != PhysicalOperatorType::VERIFY_VECTOR);
	con.Rollback();
}

TEST_CASE("CBO fixed CTE graphs retain selected join kernels and execute complete correlated tuples",
          "[cbo][cbo_physical_builder][cbo_a54_cte_fixed]") {
	const auto implementation =
	    GENERATE(NativePhysicalImplementation::HASH_JOIN, NativePhysicalImplementation::NESTED_LOOP_JOIN);
	CAPTURE(implementation);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cb_corr_outer(id INTEGER,k INTEGER,v INTEGER); "
	                          "INSERT INTO cb_corr_outer VALUES(1,1,10),(2,1,10),(3,1,20),(4,2,10),(5,NULL,0),(6,3,0); "
	                          "CREATE TABLE cb_corr_inner(k INTEGER,v INTEGER,p INTEGER[]); "
	                          "INSERT INTO cb_corr_inner VALUES(1,15,[1,NULL]),(1,25,[]),(1,25,[2]),"
	                          "(2,5,NULL),(NULL,7,[7]),(3,NULL,[3])"));
	const string sql = "SELECT o.id,l.v,l.p FROM cb_corr_outer o, LATERAL "
	                   "(SELECT i.v,i.p FROM cb_corr_inner i WHERE i.k=o.k AND i.v>o.v GROUP BY i.v,i.p) l "
	                   "ORDER BY o.id,l.v,l.p";
	auto expected = con.Query("SELECT * FROM (VALUES (1,15,[1,NULL]),(1,25,[]),(1,25,[2]),"
	                          "(2,15,[1,NULL]),(2,25,[]),(2,25,[2]),(3,25,[]),(3,25,[2])) t(id,v,p) "
	                          "ORDER BY id,v,p");
	REQUIRE_NO_FAIL(*expected);
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	optional_ptr<PhysicalOperator> selected;
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		INFO(planner.plan->ToString());
		REQUIRE(FindLogicalType(*planner.plan, LogicalOperatorType::LOGICAL_MATERIALIZED_CTE));
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan.reset();
		CHECK_NOTHROW(owner.physical_plan =
		                  SealAndTranslate(*con.context, MakeNativeBuilderFixture(*con.context, std::move(planner.plan),
		                                                                          implementation)));
		if (!owner.physical_plan) {
			con.Rollback();
			return;
		}
		auto wrapper = FindPhysicalType(owner.physical_plan->Root(), PhysicalOperatorType::CTE);
		REQUIRE(wrapper);
		auto &physical = wrapper->Cast<PhysicalCTE>();
		REQUIRE(physical.working_table);
		REQUIRE_FALSE(physical.cte_scans.empty());
		for (auto &scan : physical.cte_scans) {
			CHECK(scan.get().Cast<PhysicalColumnDataScan>().collection == physical.working_table.get());
		}
		auto chosen_join = implementation == NativePhysicalImplementation::HASH_JOIN
		                       ? PhysicalOperatorType::HASH_JOIN
		                       : PhysicalOperatorType::NESTED_LOOP_JOIN;
		auto unchosen_join = implementation == NativePhysicalImplementation::HASH_JOIN
		                         ? PhysicalOperatorType::NESTED_LOOP_JOIN
		                         : PhysicalOperatorType::HASH_JOIN;
		CHECK(CountPhysicalType(owner.physical_plan->Root(), chosen_join) > 0);
		CHECK(CountPhysicalType(owner.physical_plan->Root(), unchosen_join) == 0);
		owner.names = planner.names;
		owner.types = planner.types;
		owner.properties = planner.properties;
		selected = owner.physical_plan->Root();
	}
	con.Commit();
	idx_t collections = 0;
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		REQUIRE(&data.physical_plan->Root() == selected.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 3; repeat++) {
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		CHECK(result->GetTypes() == expected->GetTypes());
		CHECK(result->GetNames() == expected->GetNames());
		REQUIRE(result->Collection().Count() == 8);
		for (idx_t row = 0; row < 8; row++) {
			for (idx_t col = 0; col < 3; col++) {
				CHECK(Value::NotDistinctFrom(result->Collection().GetValue(col, row),
				                             expected->Collection().GetValue(col, row)));
			}
		}
	}
	config.get_result_collector = nullptr;
	CHECK(collections == 3);
}

TEST_CASE("CBO fixed CTE scopes reject invalid consumers before dependency callbacks",
          "[cbo][cbo_physical_builder][cbo_a54_cte_fixed]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cb_cte_invalid(k INTEGER)"));
	con.BeginTransaction();
	auto logical = BindPhysicalQuery(con, "WITH x AS MATERIALIZED (SELECT k FROM cb_cte_invalid) SELECT k FROM x");
	auto cte = FindLogicalType(*logical, LogicalOperatorType::LOGICAL_MATERIALIZED_CTE);
	auto reference = FindLogicalType(*logical, LogicalOperatorType::LOGICAL_CTE_REF);
	auto source = FindLogicalType(*logical, LogicalOperatorType::LOGICAL_GET);
	REQUIRE(cte);
	REQUIRE(reference);
	REQUIRE(source);
	source->Cast<LogicalGet>().function.dependency = [](LogicalDependencyList &, const FunctionData *) {
		throw InvalidInputException("Unexpected dependency callback before scope preflight");
	};
	auto &ref = reference->Cast<LogicalCTERef>();
	SECTION("foreign producer") {
		ref.cte_index = TableIndex(999999);
	}
	SECTION("wrong consumer column type") {
		ref.chunk_types[0] = LogicalType::VARCHAR;
	}
	SECTION("wrong consumer column count") {
		ref.chunk_types.push_back(LogicalType::INTEGER);
	}
	SECTION("recurring reference without a recursive producer") {
		ref.is_recurring = true;
	}
	SECTION("reference in its own producer is not a nonrecursive CTE") {
		auto &owner = cte->Cast<LogicalMaterializedCTE>();
		auto self = make_uniq<LogicalCTERef>(TableIndex(999999), owner.table_index,
		                                     vector<LogicalType> {LogicalType::INTEGER}, vector<Identifier> {"k"});
		owner.children[0] = std::move(self);
	}
	auto selection = MakeNativeBuilderFixture(*con.context, std::move(logical));
	CHECK_THROWS_WITH(SealAndTranslate(*con.context, std::move(selection)), Catch::Contains("CTE"));
	con.Rollback();
}

TEST_CASE("CBO fixed CTE producers evaluate side effects once per row and per execution",
          "[cbo][cbo_physical_builder][cbo_a54_cte_fixed]") {
	const auto implementation =
	    GENERATE(NativePhysicalImplementation::HASH_JOIN, NativePhysicalImplementation::NESTED_LOOP_JOIN);
	CAPTURE(implementation);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE cb_cte_sequence START 1"));
	const string sql = "WITH x AS MATERIALIZED (SELECT i,nextval('cb_cte_sequence') v FROM range(4) t(i)) "
	                   "SELECT a.i,a.v,b.v FROM x a JOIN x b ON a.i=b.i ORDER BY a.i";
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	optional_ptr<PhysicalOperator> selected;
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = SealAndTranslate(
		    *con.context, MakeNativeBuilderFixture(*con.context, std::move(planner.plan), implementation));
		auto cte = FindPhysicalType(owner.physical_plan->Root(), PhysicalOperatorType::CTE);
		REQUIRE(cte);
		CHECK(cte->Cast<PhysicalCTE>().cte_scans.size() == 2);
		owner.names = planner.names;
		owner.types = planner.types;
		owner.properties = planner.properties;
		selected = owner.physical_plan->Root();
	}
	con.Commit();
	idx_t collections = 0;
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		REQUIRE(&data.physical_plan->Root() == selected.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 3; repeat++) {
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 4);
		for (idx_t row = 0; row < 4; row++) {
			CHECK(result->Collection().GetValue(0, row) == Value::BIGINT(row));
			CHECK(result->Collection().GetValue(1, row) == Value::BIGINT(repeat * 4 + row + 1));
			CHECK(result->Collection().GetValue(2, row) == result->Collection().GetValue(1, row));
		}
	}
	config.get_result_collector = nullptr;
	CHECK(collections == 3);
}

TEST_CASE("CBO CTE extraction isolates producer and consumer identities across fixed executions",
          "[cbo][cbo_physical_builder][cbo_a54_cte_extraction]") {
	const auto implementation =
	    GENERATE(NativePhysicalImplementation::HASH_JOIN, NativePhysicalImplementation::NESTED_LOOP_JOIN);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cb_extract_cte(k INTEGER,v INTEGER); "
	                          "INSERT INTO cb_extract_cte VALUES(1,10),(1,20),(2,NULL),(NULL,40)"));
	const string sql = "WITH a AS MATERIALIZED (SELECT k,v FROM cb_extract_cte), "
	                   "b AS MATERIALIZED (SELECT k,v FROM a) "
	                   "SELECT a.k,a.v,b.v FROM a JOIN b ON a.k=b.k ORDER BY a.k,a.v,b.v";
	auto expected = con.Query("SELECT * FROM (VALUES (1,10,10),(1,10,20),(1,20,10),(1,20,20),"
	                          "(2,NULL,NULL)) t(k,v,w) ORDER BY k,v,w");
	REQUIRE_NO_FAIL(*expected);
	for (idx_t extraction = 0; extraction < 2; extraction++) {
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		optional_ptr<PhysicalOperator> selected;
		con.BeginTransaction();
		{
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			vector<TableIndex> original_ids;
			std::function<void(LogicalOperator &)> original = [&](LogicalOperator &op) {
				if (op.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
					original_ids.push_back(op.Cast<LogicalMaterializedCTE>().table_index);
				} else if (op.type == LogicalOperatorType::LOGICAL_CTE_REF) {
					original_ids.push_back(op.Cast<LogicalCTERef>().table_index);
				}
				for (auto &child : op.children) {
					original(*child);
				}
			};
			original(*planner.plan);
			REQUIRE(original_ids.size() == 5);
			auto source_cte = FindLogicalType(*planner.plan, LogicalOperatorType::LOGICAL_MATERIALIZED_CTE);
			REQUIRE(source_cte);
			source_cte->Cast<LogicalMaterializedCTE>().filter_dependency =
			    make_uniq<CTEFilterDependency>(original_ids[2], original_ids[3]);
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(planner.plan));
			auto version = memo.GetVersion();
			SearchBudget budget(*con.context, 0);
			vector<TableIndex> exported_ids;
			for (idx_t copy = 0; copy < 2; copy++) {
				auto logical = memo.ExtractLogicalPlan(root, *planner.binder, budget);
				vector<TableIndex> visible;
				std::function<void(LogicalOperator &)> inspect = [&](LogicalOperator &op) {
					if (op.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
						auto &cte = op.Cast<LogicalMaterializedCTE>();
						exported_ids.push_back(cte.table_index);
						CHECK_FALSE(cte.filter_dependency);
						inspect(*op.children[0]);
						visible.push_back(cte.table_index);
						inspect(*op.children[1]);
						visible.pop_back();
						return;
					}
					if (op.type == LogicalOperatorType::LOGICAL_CTE_REF) {
						auto &ref = op.Cast<LogicalCTERef>();
						exported_ids.push_back(ref.table_index);
						CHECK(std::find(visible.begin(), visible.end(), ref.cte_index) != visible.end());
					}
					for (auto &child : op.children) {
						inspect(*child);
					}
				};
				inspect(*logical);
				for (auto id : exported_ids) {
					CHECK(std::find(original_ids.begin(), original_ids.end(), id) == original_ids.end());
					CHECK(std::count(exported_ids.begin(), exported_ids.end(), id) == 1);
				}
				auto retained = memo.CopyRepresentativePlan(root);
				auto retained_cte = FindLogicalType(*retained, LogicalOperatorType::LOGICAL_MATERIALIZED_CTE);
				auto &dependency = retained_cte->Cast<LogicalMaterializedCTE>().filter_dependency;
				REQUIRE(dependency);
				CHECK(dependency->row_scan == original_ids[2]);
				CHECK(dependency->domain_scan == original_ids[3]);
				auto expected_ids = original_ids;
				original_ids.clear();
				original(*retained);
				CHECK(original_ids == expected_ids);
				CHECK(memo.GetVersion() == version);
				CHECK(budget.GetConsumedWork() == 0);
				if (copy == 1) {
					auto selection = MakeNativeBuilderFixture(*con.context, std::move(logical), implementation);
					auto &owner =
					    *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
					owner.physical_plan = SealAndTranslate(*con.context, std::move(selection));
					owner.names = planner.names;
					owner.types = planner.types;
					owner.properties = planner.properties;
					selected = owner.physical_plan->Root();
				}
			}
		}
		con.Commit();
		idx_t collections = 0;
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			collections++;
			REQUIRE(&data.physical_plan->Root() == selected.get());
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		for (idx_t repeat = 0; repeat < 3; repeat++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->Collection().Count() == 5);
			CHECK(result->GetTypes() == expected->GetTypes());
			for (idx_t row = 0; row < 5; row++) {
				for (idx_t col = 0; col < 3; col++) {
					CHECK(Value::NotDistinctFrom(result->Collection().GetValue(col, row),
					                             expected->Collection().GetValue(col, row)));
				}
			}
		}
		config.get_result_collector = nullptr;
		CHECK(collections == 3);
	}
}

TEST_CASE("CBO CTE extraction restores a selected producer permutation before consumer binding",
          "[cbo][cbo_physical_builder][cbo_a54_cte_extraction]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("WITH a AS MATERIALIZED (SELECT 7::INTEGER k,'z'::VARCHAR v) SELECT k,v FROM a");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto cte_expression = memo.GetRepresentativeExpressionId(root);
	REQUIRE(memo.GetOperatorSnapshot(cte_expression).GetOperator().type ==
	        LogicalOperatorType::LOGICAL_MATERIALIZED_CTE);
	auto producer = memo.GetChildGroups(cte_expression)[0];
	auto consumer = memo.GetChildGroups(cte_expression)[1];
	Parser reverse_parser(*con.context);
	reverse_parser.ParseQuery("SELECT 'z'::VARCHAR v,7::INTEGER k");
	Planner reverse_planner(*con.context);
	reverse_planner.CreatePlan(std::move(reverse_parser.statements[0]));
	auto reverse = memo.InsertLogicalPlan(std::move(reverse_planner.plan));
	auto reverse_expression = memo.GetRepresentativeExpressionId(reverse);
	memo.MergeGroups(producer, reverse, {1, 0});
	SearchBudget budget(*con.context, 0);
	auto logical = NativeRuleFragment::ExtractLogicalPlan(
	    memo, root,
	    [&](GroupId group) { return group == memo.ResolveGroup(producer) ? reverse_expression : GroupExpressionId(); },
	    budget, *planner.binder);
	auto cte = FindLogicalType(*logical, LogicalOperatorType::LOGICAL_MATERIALIZED_CTE);
	REQUIRE(cte);
	CHECK(cte->children[0]->types == vector<LogicalType> {LogicalType::INTEGER, LogicalType::VARCHAR});
	auto selection = MakeNativeBuilderFixture(*con.context, std::move(logical));
	REQUIRE_NOTHROW(SealAndTranslate(*con.context, std::move(selection)));
	REQUIRE_THROWS(memo.ExtractLogicalPlan(consumer, *planner.binder, budget));
	con.Rollback();
}

TEST_CASE("CBO frozen CTE parameters reject missing or changed logical contracts before dependencies",
          "[cbo][cbo_physical_builder][cbo_a54_cte_parameters]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cb_cte_parameters(k INTEGER)"));
	con.BeginTransaction();
	auto logical = BindPhysicalQuery(con, "WITH q AS MATERIALIZED (SELECT k FROM cb_cte_parameters) SELECT k FROM q");
	auto source = FindLogicalType(*logical, LogicalOperatorType::LOGICAL_GET);
	REQUIRE(source);
	source->Cast<LogicalGet>().function.dependency = [](LogicalDependencyList &, const FunctionData *) {
		throw InvalidInputException("Unexpected dependency callback");
	};
	auto selection = MakeNativeBuilderFixture(*con.context, std::move(logical));
	auto parameters = NativeBinding(*selection).Require<NativeCTEParameters>();
	REQUIRE(parameters);
	SECTION("missing parameters") {
		NativeBinding(*selection).parameters.reset();
	}
	SECTION("different producer type") {
		NativeBinding(*selection)
		    .Set(NativeCTEParameters::Freeze(*con.context, {LogicalType::VARCHAR}, parameters->materialize));
	}
	SECTION("different producer arity") {
		NativeBinding(*selection).Set(NativeCTEParameters::Freeze(*con.context, {}, parameters->materialize));
	}
	SECTION("different materialization policy") {
		NativeBinding(*selection).local_operator->Cast<LogicalMaterializedCTE>().materialize =
		    CTEMaterialize::CTE_MATERIALIZE_NEVER;
	}
	SECTION("parameters attached to a consumer") {
		NativeBinding(NativeFixtureCTEConsumer(*selection->children[1])).Set(parameters);
	}
	CHECK_THROWS_WITH(SealAndTranslate(*con.context, std::move(selection)), Catch::Contains("CTE"));
	con.Rollback();
}

TEST_CASE("CBO native CTE preflight preserves the selected execution policy",
          "[cbo][cbo_physical_builder][cbo_a54_cte_parameters][cbo_cte_fixed_policy]") {
	const auto selected_policy = GENERATE(CTEExecutionPolicy::ADAPTIVE, CTEExecutionPolicy::MATERIALIZE);
	const auto same_policy = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cb_cte_policy(k INTEGER)"));
	con.BeginTransaction();
	auto logical = BindPhysicalQuery(con, "WITH q AS MATERIALIZED (SELECT k FROM cb_cte_policy) SELECT k FROM q");
	auto source = FindLogicalType(*logical, LogicalOperatorType::LOGICAL_GET);
	REQUIRE(source);
	if (!same_policy) {
		source->Cast<LogicalGet>().function.dependency = [](LogicalDependencyList &, const FunctionData *) {
			throw InternalException("CTE dependency ran before policy validation");
		};
	}
	auto selection = MakeNativeBuilderFixture(*con.context, std::move(logical), NativePhysicalImplementation::HASH_JOIN,
	                                          selected_policy);
	const auto &parameters = *NativeBinding(*selection).Require<NativeCTEParameters>();
	const auto program_policy = same_policy
	                                ? selected_policy
	                                : (selected_policy == CTEExecutionPolicy::ADAPTIVE ? CTEExecutionPolicy::MATERIALIZE
	                                                                                   : CTEExecutionPolicy::ADAPTIVE);
	NativeBinding(*selection)
	    .Set(NativeCTEParameters::Freeze(*con.context, parameters.producer_types, parameters.materialize, nullopt,
	                                     nullopt, program_policy));
	if (same_policy) {
		auto result = SealAndTranslate(*con.context, std::move(selection));
		REQUIRE(result->Root().type == PhysicalOperatorType::CTE);
		CHECK(bool(result->Root().Cast<PhysicalCTE>().exchange) == (selected_policy == CTEExecutionPolicy::ADAPTIVE));
	} else {
		CHECK_THROWS_WITH(SealAndTranslate(*con.context, std::move(selection)),
		                  Catch::Contains("selected CTE execution policy"));
	}
	con.Rollback();
}

TEST_CASE("CBO frozen CTE parameters verify selected source declarations against native construction",
          "[cbo][cbo_physical_builder][cbo_a54_cte_parameters]") {
	const auto batch = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cb_cte_source(k INTEGER)"));
	con.BeginTransaction();
	auto logical = BindPhysicalQuery(con, "WITH q AS MATERIALIZED (SELECT k FROM cb_cte_source) SELECT k FROM q");
	auto selection = MakeNativeBuilderFixture(*con.context, std::move(logical));
	auto parameters = NativeBinding(*selection).Require<NativeCTEParameters>();
	REQUIRE(parameters);
	NativeBinding(*selection)
	    .Set(NativeCTEParameters::Freeze(*con.context, parameters->producer_types, parameters->materialize,
	                                     batch ? optional<OrderPreservationType>() : OrderPreservationType::FIXED_ORDER,
	                                     batch ? optional<bool>(false) : optional<bool>()));
	CHECK_THROWS_WITH(SealAndTranslate(*con.context, std::move(selection)),
	                  Catch::Contains("CTE producer source declarations"));
	con.Rollback();
}

TEST_CASE("CBO frozen CTE producer types preserve collation in constructor validation",
          "[cbo][cbo_physical_builder][cbo_a54_cte_parameters]") {
	const auto changed = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cb_cte_collation(k VARCHAR COLLATE nocase)"));
	con.BeginTransaction();
	auto logical = BindPhysicalQuery(con, "WITH q AS MATERIALIZED (SELECT k FROM cb_cte_collation) SELECT k FROM q");
	auto selection = MakeNativeBuilderFixture(*con.context, std::move(logical));
	auto parameters = NativeBinding(*selection).Require<NativeCTEParameters>();
	REQUIRE(parameters);
	REQUIRE(parameters->producer_types.size() == 1);
	REQUIRE(parameters->producer_types[0].EqualsIncludingCollation(LogicalType::VARCHAR_COLLATION("nocase")));
	if (changed) {
		NativeBinding(*selection)
		    .Set(NativeCTEParameters::Freeze(*con.context, {LogicalType::VARCHAR}, parameters->materialize));
		CHECK_THROWS_WITH(SealAndTranslate(*con.context, std::move(selection)),
		                  Catch::Contains("CTE producer type changed"));
	} else {
		CHECK_NOTHROW(SealAndTranslate(*con.context, std::move(selection)));
	}
	con.Rollback();
}
