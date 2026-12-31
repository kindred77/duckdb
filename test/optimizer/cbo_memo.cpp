#include "cbo_test_operator.hpp"
#include "cbo_plan_fixture.hpp"
#include "duckdb/optimizer/cbo/operators/physical_expression.hpp"
#include "cbo_test_helpers.hpp"
#include <set>
#include <optional>
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/execution/operator/helper/physical_result_collector.hpp"
#include "duckdb/execution/sample_plan.hpp"
#include "duckdb/execution/operator/set/physical_cte.hpp"
#include "duckdb/execution/operator/helper/physical_streaming_sample.hpp"
#include "duckdb/execution/operator/helper/physical_reservoir_sample.hpp"
#include "duckdb/execution/operator/helper/physical_limit.hpp"
#include "duckdb/execution/operator/helper/physical_streaming_limit.hpp"
#include "test_exception_matcher.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/common/random_engine.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/execution/window_planner.hpp"
#include "duckdb/execution/column_binding_resolver.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/operator/scan/physical_dummy_scan.hpp"
#include "duckdb/optimizer/apply_functional_dependencies.hpp"
#include "duckdb/optimizer/common_subplan_optimizer.hpp"
#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/optimizer/cbo/search/memo.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rules.hpp"
#include "duckdb/optimizer/cbo/optimizer/cost_based_optimizer.hpp"
#include "duckdb/optimizer/cbo/engine/native_plan_selection.hpp"
#include "duckdb/optimizer/cbo/operators/native_implementation.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_adapter.hpp"
#include "duckdb/optimizer/cbo/xforms/native_candidate_plan.hpp"
#include "duckdb/optimizer/cbo/search/memo_expression_handle.hpp"
#include "duckdb/optimizer/cbo/base/native_filter_properties.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/planner/operator/logical_window.hpp"
#include "duckdb/planner/operator/logical_sample.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_cross_product.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/expression_barrier.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/parser/statement/logical_plan_statement.hpp"
#include "duckdb/optimizer/cbo/engine/physical_search_session.hpp"
#include "duckdb/parser/parsed_data/sample_options.hpp"
#include "duckdb/optimizer/sampling_pushdown.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/profiler/profiler_print_format.hpp"

#include <algorithm>
#include <type_traits>

using namespace duckdb;

static_assert(!std::is_copy_constructible<Memo>::value && !std::is_copy_assignable<Memo>::value,
              "Copying a Memo must not duplicate session-local group and expression identities");
static_assert(!std::is_move_constructible<Memo>::value && !std::is_move_assignable<Memo>::value,
              "Moving a Memo must not invalidate statistics, provider and engine references");
static_assert(!std::is_copy_constructible<NativeOperatorSnapshot>::value &&
                  !std::is_copy_assignable<NativeOperatorSnapshot>::value &&
                  !std::is_move_constructible<NativeOperatorSnapshot>::value &&
                  !std::is_move_assignable<NativeOperatorSnapshot>::value,
              "Published native snapshots must retain stable addresses and exclusive ownership");

TEST_CASE("Memo coordinate facts preserve nonidentity edges and composed identity layouts",
          "[cbo][cbo_output_layout][cbo_history_normalization]") {
	auto input = [](idx_t table, bool swapped) {
		vector<unique_ptr<Expression>> values;
		for (auto value : {swapped ? 20 : 10, swapped ? 10 : 20, 30}) {
			values.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(value)));
		}
		auto plan = make_uniq<LogicalProjection>(TableIndex(table), std::move(values));
		plan->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
		return plan;
	};
	Memo memo;
	auto first = memo.InsertLogicalPlan(input(1, false));
	auto second = memo.InsertLogicalPlan(input(2, true));
	auto third = memo.InsertLogicalPlan(input(3, false));
	CHECK_FALSE(memo.HasSameOutputCoordinates(first, second));
	auto original = memo.GetOutputBindings(first);
	memo.MergeGroups(second, first, {1, 0, 2});
	auto intermediate = memo.GetOutputBindings(first);
	CHECK(intermediate == memo.GetOutputBindings(second));
	CHECK(memo.GetOutputSlotMapping(first) == vector<idx_t> {1, 0, 2});
	CHECK_FALSE(memo.HasSameOutputCoordinates(first, second));
	memo.MergeGroups(third, second, {1, 0, 2});
	CHECK(original == memo.GetOriginalOutputBindings(first));
	CHECK(intermediate == memo.GetOriginalOutputBindings(second));
	CHECK(memo.GetOutputBindings(first) == memo.GetOriginalOutputBindings(third));
	CHECK(memo.GetOutputSlotMapping(first) == vector<idx_t> {0, 1, 2});
	CHECK(memo.GetOutputSlotMapping(second) == vector<idx_t> {1, 0, 2});
	CHECK(memo.HasSameOutputCoordinates(first, third));
	CHECK_FALSE(memo.HasSameOutputCoordinates(second, third));
	CHECK(memo.GetSlotMapping(first, third).IsIdentity());
	CHECK_FALSE(memo.GetSlotMapping(second, third).IsIdentity());
	auto fourth = memo.InsertLogicalPlan(input(4, false));
	memo.MergeGroups(third, fourth);
	idx_t checkpoints = 0;
	CHECK(memo.HasSameOutputCoordinates(fourth, third, [&]() { checkpoints++; }));
	CHECK(checkpoints <= 1);
	checkpoints = 0;
	CHECK(memo.HasSameOutputCoordinates(first, first, [&]() { checkpoints++; }));
	CHECK(checkpoints == 0);
	auto layout = memo.GetOutputLayout(first);
	REQUIRE(layout.GetColumnCount() == 3);
	CHECK(layout.GetBinding(0) == ColumnBinding(TableIndex(1), ProjectionIndex(0)));
	CHECK(layout.GetType(0) == LogicalType::INTEGER);
	CHECK_THROWS_WITH(memo.HasSameOutputCoordinates(GroupId(), first), Catch::Contains("Group ID"));
}

TEST_CASE("Memo output layouts retain alias positions and current representative collation",
          "[cbo][cbo_output_layout]") {
	auto input = [](idx_t table, bool reversed, const LogicalType &text_type) {
		vector<unique_ptr<Expression>> values;
		auto text = make_uniq<BoundConstantExpression>(Value("x"));
		text->SetReturnType(text_type);
		values.push_back(std::move(text));
		values.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(7)));
		if (reversed) {
			std::swap(values[0], values[1]);
		}
		auto node = make_uniq<LogicalProjection>(TableIndex(table), std::move(values));
		node->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(1000)));
		return node;
	};
	Memo memo;
	auto canonical = memo.InsertLogicalPlan(input(1, false, LogicalType::VARCHAR_COLLATION("nocase")));
	auto alias = memo.InsertLogicalPlan(input(2, true, LogicalType::VARCHAR));
	REQUIRE(memo.GetOutputLayout(alias).GetType(1).EqualsIncludingCollation(LogicalType::VARCHAR));
	memo.MergeGroups(canonical, alias, {1, 0});
	idx_t checkpoints = 0;
	auto direct = memo.GetOutputLayout(canonical, [&]() { checkpoints++; });
	CHECK(checkpoints == 0);
	CHECK(direct.GetColumnCount() == 2);
	CHECK(direct.GetType(0).EqualsIncludingCollation(LogicalType::VARCHAR_COLLATION("nocase")));
	CHECK(direct.GetType(1) == LogicalType::INTEGER);
	auto mapped = memo.GetOutputLayout(alias, [&]() { checkpoints++; });
	CHECK(checkpoints > 0);
	CHECK(mapped.GetColumnCount() == 2);
	CHECK(mapped.GetType(0) == LogicalType::INTEGER);
	CHECK(mapped.GetType(1).EqualsIncludingCollation(LogicalType::VARCHAR_COLLATION("nocase")));
	CHECK(mapped.GetBinding(0) == ColumnBinding(TableIndex(2), ProjectionIndex(0)));
	CHECK(mapped.GetBinding(1) == ColumnBinding(TableIndex(2), ProjectionIndex(1)));
	auto version = memo.GetVersion();
	CHECK_THROWS_WITH(memo.GetOutputLayout(alias, []() { throw InvalidInputException("cancel layout mapping"); }),
	                  Catch::Contains("cancel layout mapping"));
	CHECK(memo.GetVersion() == version);
	CHECK(memo.GetOutputLayout(alias).GetType(0) == LogicalType::INTEGER);
	CHECK_THROWS_WITH(memo.GetOutputLayout(GroupId()), Catch::Contains("Group ID"));
}

TEST_CASE("Memo output layout resumes alias composition without revisiting paid slots",
          "[cbo][cbo_output_layout][cbo_layout_resume]") {
	const idx_t width = GENERATE(2, 65);
	const bool compose = GENERATE(false, true);
	CAPTURE(width, compose);
	Memo memo;
	const auto text = LogicalType::VARCHAR_COLLATION("nocase");
	auto input = [&](idx_t table, bool reversed) {
		vector<LogicalType> types(width, LogicalType::INTEGER);
		types[reversed ? width - 1 : 0] = text;
		return memo.InsertLogicalPlan(make_uniq<LogicalEmptyResult>(
		    std::move(types), LogicalOperator::GenerateColumnBindings(TableIndex(table), width)));
	};
	auto root = input(1, false);
	auto middle = input(2, true);
	auto alias = input(3, !compose);
	vector<idx_t> reverse;
	for (idx_t i = 0; i < width; i++) {
		reverse.push_back(width - 1 - i);
	}
	if (compose) {
		memo.MergeGroups(middle, alias, reverse);
	}
	memo.MergeGroups(root, compose ? middle : alias, reverse);
	idx_t work = 0;
	auto serial = memo.GetOutputLayout(alias, [&]() { work++; });
	REQUIRE(work >= width);
	Memo::SlotMappingProgress progress;
	struct Stop {};
	idx_t paid = 0;
	optional<MemoOutputLayout> resumed;
	for (idx_t i = 0; i < work && !resumed; i++) {
		try {
			resumed = memo.GetOutputLayout(
			    alias,
			    [&]() {
				    if (paid != i) {
					    throw Stop();
				    }
				    paid++;
			    },
			    progress);
		} catch (const Stop &) {
			REQUIRE(paid == i + 1);
		}
	}
	REQUIRE(resumed);
	CHECK(paid == work);
	REQUIRE(resumed->GetColumnCount() == width);
	for (idx_t i = 0; i < width; i++) {
		auto &type = resumed->GetType(i);
		CHECK(type.EqualsIncludingCollation(serial.GetType(i)));
		CHECK(type.EqualsIncludingCollation(i == (compose ? 0 : width - 1) ? text : LogicalType::INTEGER));
		CHECK(resumed->GetBinding(i) == ColumnBinding(TableIndex(3), ProjectionIndex(i)));
	}
}

TEST_CASE("CBO self slot mappings avoid traversing the same alias coordinates twice",
          "[cbo][cbo_memo_alias_cycle][cbo_identity_mapping]") {
	Memo memo;
	auto constants = [](idx_t table, bool swapped) {
		vector<unique_ptr<Expression>> expressions;
		expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(swapped ? 9 : 7)));
		expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(swapped ? 7 : 9)));
		auto result = make_uniq<LogicalProjection>(TableIndex(table), std::move(expressions));
		result->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
		return result;
	};
	auto first = memo.InsertLogicalPlan(constants(1, false));
	auto second = memo.InsertLogicalPlan(constants(2, true));
	memo.MergeGroups(first, second, {1, 0});
	auto version = memo.GetVersion();
	for (auto group : {first, second}) {
		idx_t work = 0;
		auto slots = memo.GetGroupSlotMapping(group, group, [&]() { work++; });
		CHECK(slots == vector<idx_t> {0, 1});
		CHECK(work <= slots.size());

		work = 0;
		auto direct = memo.GetSlotMapping(group, group, [&]() { work++; });
		CHECK(direct.GetColumnCount() == 2);
		CHECK(direct.GetTarget(0) == 0);
		CHECK(direct.FindSource(1).GetIndex() == 1);
		CHECK_FALSE(direct.FindSource(2).IsValid());
		CHECK(work == 0);
	}
	CHECK(memo.GetGroupSlotMapping(first, second) == vector<idx_t> {1, 0});
	CHECK(memo.GetGroupSlotMapping(second, first) == vector<idx_t> {1, 0});
	auto mapping = memo.GetSlotMapping(first, second);
	CHECK(mapping.GetColumnCount() == 2);
	CHECK(mapping.GetTarget(0) == 1);
	CHECK(mapping.FindSource(0).GetIndex() == 1);
	CHECK_FALSE(mapping.FindSource(2).IsValid());
	REQUIRE_THROWS_WITH(memo.GetSlotMapping(first, second, []() { throw InvalidInputException("cancel permutation"); }),
	                    Catch::Contains("cancel permutation"));
	CHECK(memo.GetSlotMapping(second, first).GetTarget(1) == 0);
	auto unrelated = memo.GetChildGroups(memo.GetRepresentativeExpressionId(first))[0];
	CHECK_THROWS_WITH(memo.GetGroupSlotMapping(first, unrelated), Catch::Contains("unrelated"));
	CHECK_THROWS_WITH(memo.GetGroupSlotMapping(GroupId(), GroupId()), Catch::Contains("Group ID"));
	CHECK_THROWS_WITH(memo.GetSlotMapping(first, unrelated), Catch::Contains("unrelated"));
	CHECK_THROWS_WITH(memo.GetSlotMapping(GroupId(), GroupId()), Catch::Contains("Group ID"));
	CHECK(memo.GetVersion() == version);
}

TEST_CASE("CBO Memo compares immutable physical parameters after a hash collision", "[cbo][cbo_physical_memo]") {
	class TestScan final : public cbo::TypedPhysicalOperator<TestScan> {
	public:
		explicit TestScan(idx_t slot_p) : TypedPhysicalOperator(PhysicalOperatorId(17)), slot(slot_p) {
		}
		hash_t HashParameters() const override {
			return 42;
		}
		bool Equals(const TestScan &other) const {
			return slot == other.slot;
		}

	private:
		const idx_t slot;
	};

	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	PhysicalExpressionDescriptor definition;
	definition.origin = memo.GetRepresentativeExpressionId(root);
	definition.implementation = PhysicalOperatorId(17);
	REQUIRE_THROWS_WITH(memo.InsertPhysicalExpression(definition, {}), Catch::Contains("operator definition"));
	REQUIRE(memo.GetExpressionCount() == 1);
	definition.op = make_shared_ptr<TestScan>(1);
	auto first = memo.InsertPhysicalExpression(definition, {});
	REQUIRE(first);
	definition.op = make_shared_ptr<TestScan>(2);
	auto second = memo.InsertPhysicalExpression(definition, {});
	REQUIRE(second);
	REQUIRE(first->expression != second->expression);
	definition.op = make_shared_ptr<TestScan>(1);
	auto duplicate = memo.InsertPhysicalExpression(definition, {});
	REQUIRE(duplicate);
	REQUIRE(duplicate->expression == first->expression);
	definition.implementation = PhysicalOperatorId(18);
	REQUIRE_THROWS_WITH(memo.InsertPhysicalExpression(definition, {}), Catch::Contains("family"));
}

TEST_CASE("CBO Memo interns physical templates separately from logical snapshots", "[cbo][cbo_physical_memo]") {
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto source = memo.GetRepresentativeExpressionId(root);
	auto version = memo.GetVersion();
	PhysicalExpressionDescriptor definition;
	definition.origin = source;
	definition.implementation = PhysicalOperatorId(17);
	definition.op = make_shared_ptr<TestPhysicalOperator>(definition.implementation);
	definition.implementation_version = 8;
	auto first = memo.InsertPhysicalExpression(definition, {});
	REQUIRE(first);
	REQUIRE(first->group == root);
	REQUIRE(first->expression != source);
	REQUIRE_FALSE(memo.IsLogicalExpression(first->expression));
	REQUIRE(memo.GetGroupExpressions(root).size() == 2);
	REQUIRE(memo.GetLogicalGroupExpressions(root) == vector<GroupExpressionId> {source});
	REQUIRE(memo.GetChildGroups(first->expression).empty());
	REQUIRE(memo.GetPhysicalExpression(first->expression).implementation == PhysicalOperatorId(17));
	REQUIRE(memo.GetPhysicalExpression(first->expression).memo_version == version);
	REQUIRE_THROWS_WITH(memo.GetOperatorSnapshot(first->expression), Catch::Contains("no logical operator snapshot"));
	auto duplicate = memo.InsertPhysicalExpression(definition, {});
	REQUIRE(duplicate);
	REQUIRE(duplicate->expression == first->expression);
	REQUIRE(memo.GetExpressionCount() == 2);
	definition.implementation = PhysicalOperatorId(18);
	definition.op = make_shared_ptr<TestPhysicalOperator>(definition.implementation);
	auto alternate = memo.InsertPhysicalExpression(definition, {});
	REQUIRE(alternate);
	REQUIRE(alternate->expression != first->expression);
	REQUIRE(memo.GetVersion() == version);
}

TEST_CASE("CBO Memo invalidates physical templates after logical changes", "[cbo][cbo_physical_memo]") {
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	PhysicalExpressionDescriptor definition;
	definition.origin = memo.GetRepresentativeExpressionId(root);
	definition.implementation = PhysicalOperatorId(1);
	definition.op = make_shared_ptr<TestPhysicalOperator>(definition.implementation);
	auto first = memo.InsertPhysicalExpression(definition, {});
	REQUIRE(first);
	cbo::PhysicalExpressionHandle handle(memo, first->expression);
	REQUIRE(handle.ChildGroups().empty());
	auto version = memo.GetVersion();
	memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(99)));
	REQUIRE(memo.GetVersion() != version);
	REQUIRE_THROWS_WITH(memo.GetPhysicalExpression(first->expression), Catch::Contains("Stale physical Memo"));
	REQUIRE_THROWS(handle.Descriptor());
	REQUIRE_THROWS(handle.ChildGroups());
	auto replacement = memo.InsertPhysicalExpression(definition, {});
	REQUIRE(replacement);
	REQUIRE(replacement->expression != first->expression);
	auto expressions = memo.GetGroupExpressions(root);
	REQUIRE(std::find(expressions.begin(), expressions.end(), first->expression) == expressions.end());
	REQUIRE(std::find(expressions.begin(), expressions.end(), replacement->expression) != expressions.end());
}

TEST_CASE("CBO Memo physical insertion is bounded and atomic under a shared permit", "[cbo][cbo_physical_memo]") {
	Memo memo(1000, 1);
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	PhysicalExpressionDescriptor definition;
	definition.origin = memo.GetRepresentativeExpressionId(root);
	definition.implementation = PhysicalOperatorId(1);
	definition.op = make_shared_ptr<TestPhysicalOperator>(definition.implementation);
	definition.enforcer = true;
	for (idx_t allowance = 0; allowance < 3; allowance++) {
		idx_t used = 0;
		REQUIRE_FALSE(memo.InsertPhysicalExpression(definition, {root}, [&]() { return used++ < allowance; }));
		REQUIRE(memo.GetExpressionCount() == 1);
	}
	REQUIRE_THROWS_WITH(memo.InsertPhysicalExpression(definition, {root}, []() -> bool { throw InterruptException(); }),
	                    Catch::Contains("Interrupted!"));
	REQUIRE(memo.GetExpressionCount() == 1);
	auto first = memo.InsertPhysicalExpression(definition, {root});
	REQUIRE(first);
	REQUIRE(memo.GetChildGroups(first->expression) == vector<GroupId> {root});
	CHECK_FALSE(memo.ContainsCircularDependencies(first->expression));
	auto members = memo.GetGroupExpressions(root);
	CHECK(std::find(members.begin(), members.end(), first->expression) != members.end());
	definition.implementation = PhysicalOperatorId(2);
	definition.op = make_shared_ptr<TestPhysicalOperator>(definition.implementation);
	REQUIRE_THROWS_WITH(memo.InsertPhysicalExpression(definition, {}), Catch::Contains("physical expression limit"));
	REQUIRE(memo.GetExpressionCount() == 2);
}

TEST_CASE("CBO Memo executable exports own independent bindings and preserve layout caches", "[cbo][cbo_memo_export]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	auto dummy_index = binder->GenerateTableIndex();
	vector<unique_ptr<Expression>> values;
	values.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
	auto projection = make_uniq<LogicalProjection>(binder->GenerateTableIndex(), std::move(values));
	projection->children.push_back(make_uniq<LogicalDummyScan>(dummy_index));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(projection));
	auto bindings = memo.GetOutputBindings(root);
	auto slots = memo.GetOutputSlotMapping(root);
	auto version = memo.GetVersion();
	SearchBudget budget(*con.context, 0);
	vector<unique_ptr<LogicalOperator>> plans;
	plans.push_back(memo.ExtractLogicalPlan(root, *binder, budget));
	plans.push_back(memo.ExtractLogicalPlan(root, *binder, budget));
	REQUIRE(plans[0]->GetColumnBindings() != plans[1]->GetColumnBindings());
	REQUIRE(memo.GetOutputBindings(root) == bindings);
	REQUIRE(memo.GetOutputSlotMapping(root) == slots);
	REQUIRE(memo.GetVersion() == version);
	REQUIRE(budget.GetConsumedWork() == 0);
	REQUIRE(budget.GetMandatoryWorkCount() > 0);
	for (auto &plan : plans) {
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(result, 0, {42}));
	}
}

TEST_CASE("CBO Memo executable exports preserve requested alias output coordinates", "[cbo][cbo_memo_export]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	auto dummy_index = binder->GenerateTableIndex();
	auto make_values = [&](bool reversed) {
		vector<unique_ptr<Expression>> values;
		values.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(reversed ? 9 : 7)));
		values.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(reversed ? 7 : 9)));
		auto projection = make_uniq<LogicalProjection>(binder->GenerateTableIndex(), std::move(values));
		projection->children.push_back(make_uniq<LogicalDummyScan>(dummy_index));
		return projection;
	};
	Memo memo;
	auto first = memo.InsertLogicalPlan(make_values(false));
	auto alias = memo.InsertLogicalPlan(make_values(true));
	memo.MergeGroups(first, alias, {1, 0});
	SearchBudget budget(*con.context, 0);
	auto logical = memo.ExtractLogicalPlan(alias, *binder, budget);
	auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(logical)));
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(result, 0, {9}));
	REQUIRE(CHECK_COLUMN(result, 1, {7}));
}

TEST_CASE("Filters after pushed seeded sampling preserve the materialized sample", "[cbo][cbo_sample_filter]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; CREATE TABLE filter_sample AS SELECT i::INTEGER k FROM range(500000) t(i); "
	              "CREATE TABLE sample_reference AS SELECT k FROM filter_sample "
	              "TABLESAMPLE SYSTEM (50 PERCENT) REPEATABLE (42)"));
	for (auto cut : {245760, 250001}) {
		CAPTURE(cut);
		auto predicate = "k >= " + std::to_string(cut);
		auto expected = con.Query("SELECT k FROM sample_reference WHERE " + predicate + " ORDER BY k");
		REQUIRE_NO_FAIL(*expected);
		REQUIRE(expected->RowCount() > 0);
		con.BeginTransaction();
		Parser parser(*con.context);
		parser.ParseQuery("SELECT k FROM filter_sample TABLESAMPLE SYSTEM (50 PERCENT) REPEATABLE (42) WHERE " +
		                  predicate + " ORDER BY k");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		SamplingPushdown pushdown(*con.context);
		auto logical = pushdown.Optimize(std::move(planner.plan));
		logical->ResolveOperatorTypes();
		auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(logical)));
		REQUIRE_NO_FAIL(*actual);
		REQUIRE(actual->GetTypes() == expected->GetTypes());
		string error;
		auto equal = ColumnDataCollection::ResultEquals(expected->Collection(), actual->Collection(), error);
		INFO(error);
		REQUIRE(equal);
		con.Rollback();
	}
}

TEST_CASE("CBO repeatable sampled range covers preserve the sampled row set", "[cbo][cbo_sampled_cover]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; CREATE TABLE cover_sample AS SELECT i::INTEGER k FROM range(500000) t(i)"));
	idx_t cut = 245760;
	SECTION("row-group boundary") {
	}
	SECTION("inside a vector") {
		cut = 250001;
	}
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT k FROM cover_sample TABLESAMPLE SYSTEM (50 PERCENT) REPEATABLE (42) ORDER BY k");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	SamplingPushdown pushdown(*con.context);
	Memo memo;
	memo.InsertLogicalPlan(pushdown.Optimize(std::move(planner.plan)));
	SearchBudget export_budget(*con.context, 0);
	GroupExpressionId source;
	for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
		if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
			continue;
		}
		auto id = GroupExpressionId(i);
		if (memo.GetOperatorSnapshot(id).GetOperator().type == LogicalOperatorType::LOGICAL_ORDER_BY) {
			source = id;
		}
	}
	REQUIRE(source.IsValid());
	con.EnableProfiling();
	ClientConfig::GetConfig(*con.context).profiler_print_format = "no_output";
	auto original =
	    con.Query(make_uniq<LogicalPlanStatement>(memo.ExtractLogicalPlan(source, *planner.binder, export_budget)));
	REQUIRE_NO_FAIL(*original);
	auto original_profile = con.GetProfilingInformation(ProfilerPrintFormat::JSON());
	REQUIRE(original->RowCount() > 0);
	REQUIRE(original->RowCount() < 500000);
	auto candidate =
	    NativeCandidatePlan::CreatePartitionedOrder(memo, source, {Value::INTEGER(int32_t(cut))}, TableIndex(1000000));
	auto inserted = memo.InsertEquivalentPlan(memo.GetExpressionGroup(source), std::move(candidate));
	REQUIRE(inserted);
	auto actual = con.Query(
	    make_uniq<LogicalPlanStatement>(memo.ExtractLogicalPlan(inserted->expression, *planner.binder, export_budget)));
	REQUIRE_NO_FAIL(*actual);
	auto actual_profile = con.GetProfilingInformation(ProfilerPrintFormat::JSON());
	string error;
	auto equal = ColumnDataCollection::ResultEquals(original->Collection(), actual->Collection(), error);
	INFO(error);
	INFO(original_profile);
	INFO(actual_profile);
	CAPTURE(original->RowCount(), actual->RowCount());
	REQUIRE(equal);
	con.Rollback();
}

TEST_CASE("CBO range partition cover preserves ordered bags and null placement", "[cbo][cbo_partition_cover]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cover_input(k INTEGER,id INTEGER); "
	                          "INSERT INTO cover_input VALUES(-3,1),(0,2),(0,3),(5,4),(NULL,5),(NULL,6)"));
	for (auto direction : {string("ASC"), string("DESC")}) {
		for (auto nulls : {string("FIRST"), string("LAST")}) {
			CAPTURE(direction, nulls);
			con.BeginTransaction();
			Parser parser(*con.context);
			parser.ParseQuery("SELECT k,id FROM cover_input ORDER BY k " + direction + " NULLS " + nulls + ",id DESC");
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			Memo memo;
			memo.InsertLogicalPlan(std::move(planner.plan));
			GroupExpressionId source;
			for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
				if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
					continue;
				}
				if (memo.GetOperatorSnapshot(GroupExpressionId(i)).GetOperator().type ==
				    LogicalOperatorType::LOGICAL_ORDER_BY) {
					source = GroupExpressionId(i);
				}
			}
			REQUIRE(source.IsValid());
			auto target = memo.GetExpressionGroup(source);
			SearchBudget export_budget(*con.context, 0);
			auto original = con.Query(
			    make_uniq<LogicalPlanStatement>(memo.ExtractLogicalPlan(source, *planner.binder, export_budget)));
			REQUIRE_NO_FAIL(*original);
			auto plan = NativeCandidatePlan::CreatePartitionedOrder(
			    memo, source, {Value::INTEGER(0), Value::INTEGER(3)}, TableIndex(1000000));
			auto inserted = memo.InsertEquivalentPlan(target, std::move(plan));
			REQUIRE(inserted);
			REQUIRE(memo.ResolveGroup(inserted->group) == memo.ResolveGroup(target));
			SearchBudget budget(*con.context, 100000);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(target, budget);
			auto candidates = CollectCandidatesForTest(provider, memo, target, required, {}, budget);
			bool found = false;
			for (auto &candidate : candidates.candidates) {
				if (candidate.expression != inserted->expression) {
					continue;
				}
				found = true;
				auto properties = candidate.properties->Derive(required, {});
				REQUIRE(properties.order.keys.size() == 2);
				REQUIRE(properties.order.scope == PropertyScope::GLOBAL);
				REQUIRE(properties.order.keys[0].direction ==
				        (direction == "ASC" ? OrderType::ASCENDING : OrderType::DESCENDING));
				REQUIRE(properties.order.keys[0].null_order ==
				        (nulls == "FIRST" ? OrderByNullType::NULLS_FIRST : OrderByNullType::NULLS_LAST));
			}
			REQUIRE(found);
			auto extracted = memo.ExtractLogicalPlan(inserted->expression, *planner.binder, export_budget);
			REQUIRE(extracted->type == LogicalOperatorType::LOGICAL_UNION);
			REQUIRE_FALSE(extracted->Cast<LogicalSetOperation>().allow_out_of_order);
			auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(extracted)));
			REQUIRE_NO_FAIL(*actual);
			REQUIRE(actual->RowCount() == 6);
			for (idx_t row = 0; row < 6; row++) {
				for (idx_t col = 0; col < 2; col++) {
					REQUIRE(Value::NotDistinctFrom(actual->Collection().GetValue(col, row),
					                               original->Collection().GetValue(col, row)));
				}
			}
			con.Rollback();
		}
	}
}

TEST_CASE("CBO partition covers reject invalid provenance and preserve atomic insertion",
          "[cbo][cbo_partition_cover]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cover_contract(k INTEGER,id INTEGER); "
	                          "INSERT INTO cover_contract VALUES(0,1),(5,2),(NULL,3)"));
	con.BeginTransaction();
	Memo memo;
	auto bind = [&](const string &sql, bool volatile_scan = false, bool sampled_scan = false) {
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		if (volatile_scan || sampled_scan) {
			reference<LogicalOperator> leaf = *planner.plan;
			while (!leaf.get().children.empty()) {
				leaf = *leaf.get().children[0];
			}
			auto &get = leaf.get().Cast<LogicalGet>();
			if (volatile_scan) {
				get.function.stability = FunctionStability::VOLATILE;
			}
			if (sampled_scan) {
				get.extra_info.sample_options = make_uniq<SampleOptions>();
				get.extra_info.sample_options->method = SampleMethod::SYSTEM_SAMPLE;
				get.extra_info.sample_options->is_percentage = true;
				get.extra_info.sample_options->sample_size = Value::DOUBLE(50);
			}
		}
		auto begin = memo.GetExpressionCount();
		memo.InsertLogicalPlan(std::move(planner.plan));
		for (idx_t i = begin; i < memo.GetExpressionCount(); i++) {
			if (memo.GetOperatorSnapshot(GroupExpressionId(i)).GetOperator().type ==
			    LogicalOperatorType::LOGICAL_ORDER_BY) {
				return GroupExpressionId(i);
			}
		}
		throw InternalException("Missing partition test order");
	};
	auto source = bind("SELECT k,id FROM cover_contract ORDER BY k");
	auto target = memo.GetExpressionGroup(source);
	SECTION("invalid cut points") {
		for (auto cuts :
		     {vector<Value> {}, vector<Value> {Value()}, vector<Value> {Value::INTEGER(3), Value::INTEGER(0)},
		      vector<Value> {Value::INTEGER(0), Value::INTEGER(0)}, vector<Value> {Value::BIGINT(0)}}) {
			REQUIRE_THROWS(
			    NativeCandidatePlan::CreatePartitionedOrder(memo, source, std::move(cuts), TableIndex(1000000)));
		}
	}
	SECTION("volatile scan") {
		auto unsafe = bind("SELECT k,id FROM cover_contract ORDER BY k", true);
		REQUIRE_THROWS(
		    NativeCandidatePlan::CreatePartitionedOrder(memo, unsafe, {Value::INTEGER(0)}, TableIndex(1000000)));
	}
	SECTION("volatile projection") {
		auto unsafe = bind("SELECT k,random() FROM cover_contract ORDER BY k");
		REQUIRE_THROWS(
		    NativeCandidatePlan::CreatePartitionedOrder(memo, unsafe, {Value::INTEGER(0)}, TableIndex(1000000)));
	}
	SECTION("non-repeatable pushed sample") {
		auto unsafe = bind("SELECT k,id FROM cover_contract ORDER BY k", false, true);
		auto version = memo.GetVersion();
		auto expressions = memo.GetExpressionCount();
		REQUIRE_THROWS_WITH(
		    NativeCandidatePlan::CreatePartitionedOrder(memo, unsafe, {Value::INTEGER(0)}, TableIndex(1000000)),
		    Catch::Contains("repeatable"));
		REQUIRE(memo.GetVersion() == version);
		REQUIRE(memo.GetExpressionCount() == expressions);
	}
	SECTION("unrelated additions preserve the source identity") {
		auto plan = NativeCandidatePlan::CreatePartitionedOrder(memo, source, {Value::INTEGER(0)}, TableIndex(1000000));
		bind("SELECT k,id FROM cover_contract ORDER BY k DESC");
		REQUIRE(memo.InsertEquivalentPlan(target, std::move(plan)));
	}
	SECTION("another Memo cannot reuse the certificate") {
		auto plan = NativeCandidatePlan::CreatePartitionedOrder(memo, source, {Value::INTEGER(0)}, TableIndex(1000000));
		Memo other;
		other.InsertLogicalPlan(memo.CopyRepresentativePlan(source));
		auto other_source = other.GetRepresentativeExpressionId(GroupId(other.GetGroupCount() - 1));
		REQUIRE_THROWS(other.InsertEquivalentPlan(other.GetExpressionGroup(other_source), std::move(plan)));
	}
	SECTION("staged covers survive earlier insertion") {
		auto first =
		    NativeCandidatePlan::CreatePartitionedOrder(memo, source, {Value::INTEGER(0)}, TableIndex(1000000));
		auto second =
		    NativeCandidatePlan::CreatePartitionedOrder(memo, source, {Value::INTEGER(3)}, TableIndex(1000001));
		REQUIRE(memo.InsertEquivalentPlan(target, std::move(first)));
		REQUIRE(memo.InsertEquivalentPlan(target, std::move(second)));
	}
	SECTION("different target") {
		auto other = bind("SELECT k,id FROM cover_contract ORDER BY k DESC");
		auto plan = NativeCandidatePlan::CreatePartitionedOrder(memo, source, {Value::INTEGER(0)}, TableIndex(1000000));
		REQUIRE_THROWS(memo.InsertEquivalentPlan(memo.GetExpressionGroup(other), std::move(plan)));
	}
	SECTION("changed root") {
		auto plan = NativeCandidatePlan::CreatePartitionedOrder(memo, source, {Value::INTEGER(0)}, TableIndex(1000000));
		const auto &root = plan.GetRootSnapshot();
		auto filter = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
		filter->children.push_back(make_uniq<LogicalEmptyResult>(root.GetOperator().types, root.GetOutputBindings()));
		filter->ResolveOperatorTypes();
		auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(filter));
		plan.AddExpression(std::move(captured.snapshot),
		                   {NativeCandidateInput::NewExpression(CandidateExpressionId(plan.GetExpressionCount() - 1))});
		REQUIRE_THROWS(memo.InsertEquivalentPlan(target, std::move(plan)));
	}
	SECTION("partial insertion rolls back") {
		auto plan = NativeCandidatePlan::CreatePartitionedOrder(memo, source, {Value::INTEGER(0), Value::INTEGER(3)},
		                                                        TableIndex(1000000));
		auto groups = memo.GetGroupCount();
		auto expressions = memo.GetExpressionCount();
		auto version = memo.GetVersion();
		idx_t inserts = 0;
		REQUIRE_FALSE(memo.InsertEquivalentPlan(target, std::move(plan), {}, [&]() { return ++inserts <= 3; }));
		REQUIRE(memo.GetGroupCount() == groups);
		REQUIRE(memo.GetExpressionCount() == expressions);
		REQUIRE(memo.GetVersion() == version);
	}
	SECTION("ordinary UNION does not inherit the cover certificate") {
		auto plan = NativeCandidatePlan::CreatePartitionedOrder(memo, source, {Value::INTEGER(0)}, TableIndex(1000000));
		auto inserted = memo.InsertEquivalentPlan(target, std::move(plan));
		REQUIRE(inserted);
		const auto &snapshot = memo.GetOperatorSnapshot(inserted->expression);
		auto plain = snapshot.CopyOperatorWithoutChildren();
		for (idx_t i = 0; i < snapshot.GetChildOutputBindings().size(); i++) {
			plain->children.push_back(
			    make_uniq<LogicalEmptyResult>(snapshot.GetChildOutputTypes()[i], snapshot.GetChildOutputBindings()[i]));
		}
		plain->ResolveOperatorTypes();
		auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(plain));
		auto groups = memo.GetGroupCount();
		auto expressions = memo.GetExpressionCount();
		auto version = memo.GetVersion();
		REQUIRE_THROWS(memo.InsertEquivalentExpression(target, std::move(captured.snapshot),
		                                               memo.GetChildGroups(inserted->expression)));
		REQUIRE(memo.GetGroupCount() == groups);
		REQUIRE(memo.GetExpressionCount() == expressions);
		REQUIRE(memo.GetVersion() == version);
	}
	con.Rollback();
}

TEST_CASE("CBO Memo preserves TopN limits offsets direction and null placement", "[cbo][cbo_topn]") {
	auto make_topn = [](idx_t limit, idx_t offset, OrderType direction, OrderByNullType null_order) {
		vector<BoundOrderByNode> orders;
		orders.emplace_back(direction, null_order, make_uniq<BoundConstantExpression>(Value::INTEGER(1)));
		auto topn = make_uniq<LogicalTopN>(std::move(orders), limit, offset);
		topn->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
		topn->ResolveOperatorTypes();
		return topn;
	};
	Memo memo;
	auto first = memo.InsertLogicalPlan(make_topn(5, 2, OrderType::ASCENDING, OrderByNullType::NULLS_LAST));
	REQUIRE(memo.InsertLogicalPlan(make_topn(5, 2, OrderType::ASCENDING, OrderByNullType::NULLS_LAST)) == first);
	REQUIRE(memo.InsertLogicalPlan(make_topn(6, 2, OrderType::ASCENDING, OrderByNullType::NULLS_LAST)) != first);
	REQUIRE(memo.InsertLogicalPlan(make_topn(5, 3, OrderType::ASCENDING, OrderByNullType::NULLS_LAST)) != first);
	REQUIRE(memo.InsertLogicalPlan(make_topn(5, 2, OrderType::DESCENDING, OrderByNullType::NULLS_LAST)) != first);
	REQUIRE(memo.InsertLogicalPlan(make_topn(5, 2, OrderType::ASCENDING, OrderByNullType::NULLS_FIRST)) != first);
	auto extracted = memo.CopyRepresentativePlan(first);
	extracted->Cast<LogicalTopN>().orders.clear();
	REQUIRE(memo.CopyRepresentativePlan(first)->Cast<LogicalTopN>().orders.size() == 1);
}

namespace {
unique_ptr<LogicalOperator> MemoConstant(idx_t table, int32_t value) {
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(value)));
	auto result = make_uniq<LogicalProjection>(TableIndex(table), std::move(expressions));
	result->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	result->ResolveOperatorTypes();
	return std::move(result);
}
} // namespace

TEST_CASE("Memo registers fresh equivalent roots directly in the target group",
          "[cbo][cbo_target_group_insertion][cbo_group_property_lifetime]") {
	const bool plan_candidate = GENERATE(false, true);
	Memo memo;
	auto original = MemoConstant(1, 7);
	const auto target = memo.InsertLogicalPlan(MemoConstant(1, 7));
	auto project = [](TableIndex table, unique_ptr<LogicalOperator> child) {
		vector<unique_ptr<Expression>> expressions;
		expressions.push_back(make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, child->GetColumnBindings()[0]));
		auto node = make_uniq<LogicalProjection>(table, std::move(expressions));
		node->children.push_back(std::move(child));
		node->ResolveOperatorTypes();
		return node;
	};
	const auto ancestor = memo.InsertLogicalPlan(project(TableIndex(3), std::move(original)));
	const auto unrelated = memo.InsertLogicalPlan(MemoConstant(4, 99));
	const auto target_before = memo.GetLogicalMembersVersion(target);
	const auto ancestor_before = memo.GetLogicalPropertiesVersion(ancestor);
	const auto unrelated_before = memo.GetLogicalPropertiesVersion(unrelated);
	const auto dummy = memo.GetChildGroups(memo.GetRepresentativeExpressionId(target))[0];
	auto make_candidate = [&]() {
		NativeCandidatePlan candidate;
		auto child = candidate.AddExpression(NativeOperatorSnapshot::CaptureOperator(MemoConstant(2, 7)).snapshot,
		                                     {NativeCandidateInput::ExistingGroup(dummy)});
		auto root = project(TableIndex(1), MemoConstant(2, 7));
		candidate.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(root)).snapshot,
		                        {NativeCandidateInput::NewExpression(child)});
		return candidate;
	};
	auto group_count = memo.GetGroupCount();
	const auto expression_count = memo.GetExpressionCount();
	const auto version = memo.GetVersion();
	GroupExpressionId inserted;
	if (plan_candidate) {
		idx_t attempts = 0;
		CHECK_FALSE(memo.InsertEquivalentPlan(target, make_candidate(), {}, [&]() { return ++attempts < 2; }));
		CHECK(memo.GetVersion() == version);
		CHECK(memo.GetGroupCount() == group_count);
		CHECK(memo.GetExpressionCount() == expression_count);
		CHECK(memo.GetLogicalMembersVersion(target) == target_before);
		CHECK(memo.GetLogicalPropertiesVersion(ancestor) == ancestor_before);
		auto result = memo.InsertEquivalentPlan(target, make_candidate());
		REQUIRE(result);
		inserted = result->expression;
		group_count++;
	} else {
		const auto child = memo.InsertLogicalPlan(MemoConstant(2, 7));
		auto root = project(TableIndex(1), MemoConstant(2, 7));
		inserted = memo.InsertEquivalentExpression(
		                   target, NativeOperatorSnapshot::CaptureOperator(std::move(root)).snapshot, {child})
		               .expression;
		group_count++;
	}
	CHECK(memo.GetExpressionGroup(inserted) == target);
	const auto inserted_identity = memo.GetLogicalExpressionIdentity(inserted);
	const auto original_identity = memo.GetLogicalExpressionIdentity(memo.GetRepresentativeExpressionId(target));
	CHECK(inserted_identity != original_identity);
	CHECK(memo.IsCurrentLogicalExpression(inserted, inserted_identity));
	CHECK_FALSE(memo.IsCurrentLogicalExpression(inserted, original_identity));
	CHECK(memo.GetGroupCount() == group_count);
	CHECK_FALSE(memo.GetLogicalMembersVersion(target) == target_before);
	CHECK_FALSE(memo.GetLogicalPropertiesVersion(ancestor) == ancestor_before);
	CHECK(memo.GetLogicalPropertiesVersion(unrelated) == unrelated_before);
	auto duplicate = memo.InsertEquivalentPlan(target, make_candidate());
	REQUIRE(duplicate);
	CHECK(duplicate->expression == inserted);
	CHECK(memo.GetGroupCount() == group_count);
}

TEST_CASE("CBO Memo deduplicates native semantics independently of estimates", "[cbo]") {
	Memo memo;
	auto first = MemoConstant(1, 42);
	first->SetEstimatedCardinality(7);
	auto a = memo.InsertLogicalPlan(std::move(first));
	auto second = MemoConstant(1, 42);
	second->SetEstimatedCardinality(999);
	auto b = memo.InsertLogicalPlan(std::move(second));
	REQUIRE(a == b);
	REQUIRE(memo.GetGroupCount() == 2);
	REQUIRE(memo.GetExpressionCount() == 2);
	REQUIRE(memo.InsertLogicalPlan(MemoConstant(1, 43)) != a);
	auto materialized = memo.CopyRepresentativePlan(a);
	REQUIRE(materialized->expressions[0]->Cast<BoundConstantExpression>().GetValue() == Value::INTEGER(42));
	materialized->expressions.clear();
	REQUIRE(memo.CopyRepresentativePlan(a)->expressions.size() == 1);
}

TEST_CASE("CBO Memo preserves ordered inputs and distinct relation identities", "[cbo]") {
	Memo memo;
	auto left = MemoConstant(1, 7);
	auto right = MemoConstant(2, 9);
	auto a = memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(std::move(left), std::move(right)));
	auto b = memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(MemoConstant(2, 9), MemoConstant(1, 7)));
	REQUIRE(a != b);
	REQUIRE(memo.InsertLogicalPlan(MemoConstant(3, 7)) != memo.InsertLogicalPlan(MemoConstant(4, 7)));
}

TEST_CASE("CBO Memo merges canonical groups and preserves output mappings", "[cbo]") {
	Memo memo;
	auto a = memo.InsertLogicalPlan(MemoConstant(1, 42));
	auto b = memo.InsertLogicalPlan(MemoConstant(2, 42));
	auto version = memo.GetVersion();
	memo.MergeGroups(a, b);
	REQUIRE(memo.ResolveGroup(a) == memo.ResolveGroup(b));
	REQUIRE(memo.GetVersion() > version);
	REQUIRE(memo.GetOutputBindings(b)[0] == ColumnBinding(TableIndex(1), ProjectionIndex(0)));
	REQUIRE(memo.GetOutputSlotMapping(b) == vector<idx_t> {0});
	REQUIRE(memo.InsertLogicalPlan(MemoConstant(2, 42)) == memo.ResolveGroup(a));
}

TEST_CASE("Memo revalidates frozen scalar bindings after interrupted parent reindexing", "[cbo][cbo_scalar_identity]") {
	MemoProfile profile;
	Memo memo(1000, 100000, &profile);
	auto &computed = profile.counters[static_cast<idx_t>(MemoProfileKind::SCALAR_HASH_COMPUTE)].calls;
	auto &reused = profile.counters[static_cast<idx_t>(MemoProfileKind::SCALAR_HASH_REUSE)].calls;
	auto project = [](idx_t table) {
		auto child = MemoConstant(table, 42);
		vector<unique_ptr<Expression>> expressions;
		expressions.push_back(make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, child->GetColumnBindings()[0]));
		auto parent = make_uniq<LogicalProjection>(TableIndex(3), std::move(expressions));
		parent->children.push_back(std::move(child));
		parent->ResolveOperatorTypes();
		return parent;
	};
	auto left = memo.InsertLogicalPlan(MemoConstant(1, 42));
	auto right = memo.InsertLogicalPlan(MemoConstant(2, 42));
	auto first = memo.InsertLogicalPlan(project(1));
	auto second = memo.InsertLogicalPlan(project(2));
	REQUIRE(first != second);
	REQUIRE(computed > 0);
	auto version = memo.GetLogicalPropertiesVersion(second);
	auto before = reused;
	auto interrupt = [&]() {
		if (reused > before) {
			throw InterruptException();
		}
	};
	REQUIRE_THROWS_WITH(memo.MergeGroups(left, right, {}, interrupt), Catch::Contains("Interrupted!"));
	CHECK(memo.GetLogicalPropertiesVersion(second) == version);
	CHECK(memo.InsertLogicalPlan(project(1)) == first);
	CHECK(memo.InsertLogicalPlan(project(2)) == second);
	before = reused;
	auto initial = computed;
	memo.MergeGroups(left, right);
	CHECK(reused > before);
	CHECK(computed == initial);
	CHECK_FALSE(memo.GetLogicalPropertiesVersion(second) == version);
	REQUIRE(memo.ResolveGroup(first) == memo.ResolveGroup(second));
	auto count = memo.GetExpressionCount();
	CHECK(memo.InsertLogicalPlan(project(2)) == memo.ResolveGroup(first));
	CHECK(memo.GetExpressionCount() == count);
}

TEST_CASE("CBO Memo cursors isolate implementation origins across publication and invalidation",
          "[cbo][cbo_physical_memo][cbo_member_cursor]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto left = memo.InsertLogicalPlan(MemoConstant(1, 42));
	auto right = memo.InsertLogicalPlan(MemoConstant(2, 42));
	auto first = memo.GetRepresentativeExpressionId(left);
	auto second = memo.GetRepresentativeExpressionId(right);
	memo.MergeGroups(left, right);
	idx_t position = 0;
	REQUIRE(memo.NextGroupExpression(right, position) == first);
	REQUIRE(memo.NextGroupExpression(right, position) == second);
	REQUIRE_FALSE(memo.NextGroupExpression(right, position));

	PhysicalExpressionDescriptor definition;
	auto publish = [&](GroupExpressionId origin, idx_t implementation, bool enforcer) {
		definition.origin = origin;
		definition.implementation = PhysicalOperatorId(implementation);
		definition.op = make_shared_ptr<TestPhysicalOperator>(definition.implementation);
		definition.enforcer = enforcer;
		auto inserted = memo.InsertPhysicalExpression(definition, {});
		REQUIRE(inserted);
		return inserted->expression;
	};
	auto a = publish(first, 1, false);
	auto b = publish(second, 1, false);
	auto sort = publish(first, 2, true);
	REQUIRE(publish(first, 1, false) == a);
	idx_t physical_position = 0;
	SearchBudget initial(*con.context, 3);
	for (auto expected : {a, b, sort}) {
		CHECK(memo.NextPhysicalGroupExpression(right, physical_position, initial) == expected);
	}
	CHECK_FALSE(memo.NextPhysicalGroupExpression(left, physical_position, initial));
	CHECK_FALSE(initial.IsExhausted());
	REQUIRE(memo.NextImplementation(first) == a);
	REQUIRE_FALSE(memo.NextImplementation(first, a));
	auto c = publish(first, 3, false);
	SearchBudget appended(*con.context, 1);
	CHECK(memo.NextPhysicalGroupExpression(left, physical_position, appended) == c);
	for (auto expected : {a, b, sort, c}) {
		REQUIRE(memo.NextGroupExpression(left, position) == expected);
	}
	CHECK_FALSE(memo.NextGroupExpression(left, position));
	CHECK(memo.NextImplementation(first) == a);
	CHECK(memo.NextImplementation(first, a) == c);
	CHECK_FALSE(memo.NextImplementation(first, c));
	CHECK(memo.NextImplementation(second) == b);
	CHECK_FALSE(memo.NextImplementation(second, b));
	CHECK_THROWS_WITH(memo.NextImplementation(a), Catch::Contains("logical origin"));
	for (auto invalid : {first, b, sort}) {
		CHECK_THROWS_WITH(memo.NextImplementation(first, invalid), Catch::Contains("implementation cursor"));
	}

	memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(99)));
	CHECK_FALSE(memo.NextImplementation(first));
	CHECK_FALSE(memo.NextImplementation(second));
	physical_position = 0;
	SearchBudget empty(*con.context, 0);
	CHECK_FALSE(memo.NextPhysicalGroupExpression(right, physical_position, empty));
	CHECK_FALSE(empty.IsExhausted());
	auto fresh = publish(first, 1, false);
	CHECK(fresh != a);
	CHECK(memo.NextImplementation(first) == fresh);
	CHECK_FALSE(memo.NextImplementation(first, fresh));
	CHECK_THROWS_WITH(memo.NextImplementation(first, a), Catch::Contains("implementation cursor"));
	auto last = fresh;
	for (idx_t i = 2; i <= 64; i++) {
		last = publish(first, i, false);
	}
	physical_position = 0;
	auto previous = GroupExpressionId();
	for (idx_t i = 1; i <= 64; i++) {
		auto next = memo.NextImplementation(first, previous);
		REQUIRE(next);
		SearchBudget step(*con.context, 1);
		REQUIRE(memo.NextPhysicalGroupExpression(right, physical_position, step) == next);
		CHECK(step.GetConsumedWork(SearchWork::CONTEXT) == 1);
		CHECK(memo.GetPhysicalExpression(*next).implementation == PhysicalOperatorId(i));
		previous = *next;
	}
	CHECK(previous == last);
	CHECK_FALSE(memo.NextImplementation(first, last));
	position = 0;
	CHECK(memo.NextGroupExpression(right, position) == first);
	CHECK(memo.NextGroupExpression(right, position) == second);
	CHECK(memo.NextGroupExpression(right, position) == fresh);
	for (idx_t i = 2; i <= 64; i++) {
		auto id = memo.NextGroupExpression(right, position);
		REQUIRE(id);
		CHECK(memo.GetPhysicalExpression(*id).implementation == PhysicalOperatorId(i));
	}
	CHECK_FALSE(memo.NextGroupExpression(right, position));
}

TEST_CASE("CBO Memo retains finite alternatives when equivalent parent and input groups merge",
          "[cbo][cbo_memo_alias_cycle]") {
	Memo memo;
	auto leaf = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(0), ProjectionIndex(0))));
	auto projection = make_uniq<LogicalProjection>(TableIndex(1), std::move(expressions));
	projection->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto parent = memo.InsertLogicalPlan(std::move(projection));
	auto finite = memo.GetRepresentativeExpressionId(leaf);
	auto circular = memo.GetRepresentativeExpressionId(parent);
	auto version = memo.GetVersion();
	memo.MergeGroups(parent, leaf);
	REQUIRE(memo.ResolveGroup(parent) == memo.ResolveGroup(leaf));
	CHECK(memo.GetVersion() > version);
	CHECK(memo.GetRepresentativeExpressionId(parent) == finite);
	CHECK(memo.GetLogicalGroupExpressions(parent) == vector<GroupExpressionId> {finite});
	CHECK(memo.ContainsCircularDependencies(circular));
	CHECK_FALSE(memo.ContainsCircularDependencies(finite));
	CHECK(memo.GetExpressionGroup(circular) == parent);
	CHECK(memo.GetChildGroups(circular) == vector<GroupId> {leaf});
	CHECK(memo.GetOutputSlotMapping(parent) == vector<idx_t> {0});
	CHECK(memo.CopyRepresentativePlan(parent)->type == LogicalOperatorType::LOGICAL_DUMMY_SCAN);
	CHECK_THROWS_WITH(memo.CopyRepresentativePlan(circular), Catch::Contains("circular"));
	vector<unique_ptr<Expression>> repeated_expressions;
	repeated_expressions.push_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(0), ProjectionIndex(0))));
	auto repeated = make_uniq<LogicalProjection>(TableIndex(1), std::move(repeated_expressions));
	repeated->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	CHECK(memo.InsertLogicalPlan(std::move(repeated)) == memo.ResolveGroup(parent));
}

TEST_CASE("CBO Memo keeps indirect dependency cycles outside active group merges", "[cbo][cbo_memo_alias_cycle]") {
	Memo memo;
	auto leaf = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	unique_ptr<LogicalOperator> plan = make_uniq<LogicalDummyScan>(TableIndex(0));
	for (idx_t i = 1; i <= 2; i++) {
		vector<unique_ptr<Expression>> expressions;
		expressions.push_back(make_uniq<BoundColumnRefExpression>(
		    LogicalType::INTEGER, ColumnBinding(TableIndex(i - 1), ProjectionIndex(0))));
		auto projection = make_uniq<LogicalProjection>(TableIndex(i), std::move(expressions));
		projection->children.push_back(std::move(plan));
		plan = std::move(projection);
	}
	auto parent = memo.InsertLogicalPlan(std::move(plan));
	auto version = memo.GetVersion();
	CHECK_THROWS_WITH(memo.MergeGroups(parent, leaf), Catch::Contains("cycle"));
	CHECK(memo.GetVersion() == version);
	CHECK(memo.ResolveGroup(parent) != memo.ResolveGroup(leaf));
	CHECK(memo.CopyRepresentativePlan(parent)->children[0]->children.size() == 1);
}

TEST_CASE("CBO Memo direct ancestor aliases preserve reordered executable outputs and finite bindings",
          "[cbo][cbo_memo_alias_cycle]") {
	const bool reverse_merge = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto binder = Binder::CreateBinder(*con.context);
	vector<unique_ptr<Expression>> constants;
	constants.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(7)));
	constants.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(9)));
	auto input = make_uniq<LogicalProjection>(binder->GenerateTableIndex(), std::move(constants));
	input->children.push_back(make_uniq<LogicalDummyScan>(binder->GenerateTableIndex()));
	input->ResolveOperatorTypes();
	auto input_bindings = input->GetColumnBindings();
	vector<unique_ptr<Expression>> swapped;
	swapped.push_back(make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, input_bindings[1]));
	swapped.push_back(make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, input_bindings[0]));
	auto parent = make_uniq<LogicalProjection>(binder->GenerateTableIndex(), std::move(swapped));
	parent->children.push_back(std::move(input));
	Memo memo;
	auto output_index = parent->table_index;
	auto ancestor = memo.InsertLogicalPlan(std::move(parent));
	auto circular = memo.GetRepresentativeExpressionId(ancestor);
	auto child = memo.GetChildGroups(circular)[0];
	auto finite = memo.GetRepresentativeExpressionId(child);
	CHECK_THROWS(memo.MergeGroups(ancestor, child, {0, 0}));
	CHECK(memo.ResolveGroup(ancestor) != memo.ResolveGroup(child));
	CHECK_FALSE(memo.ContainsCircularDependencies(circular));
	memo.MergeGroups(reverse_merge ? child : ancestor, reverse_merge ? ancestor : child, {1, 0});
	CHECK(memo.GetLogicalGroupExpressions(ancestor) == vector<GroupExpressionId> {finite});
	CHECK(memo.GetOutputSlotMapping(ancestor) == vector<idx_t> {1, 0});
	SearchBudget budget(*con.context, 100000);
	NativeBindingCursor excluded(memo, circular, MemoPattern::CreateFilterRegionPattern(), budget);
	MemoBinding binding;
	CHECK(excluded.Next(binding) == MemoBindingResult::EXHAUSTED);
	for (auto requested : {ancestor, child}) {
		NativeBindingCursor cursor(memo, requested, MemoPattern::CreateFilterRegionPattern(), budget);
		REQUIRE(cursor.Next(binding) == MemoBindingResult::MATCHED);
		CHECK(binding.group == requested);
		CHECK(binding.expression == finite);
		REQUIRE(binding.children.size() == 1);
		CHECK(binding.children.front().group == memo.GetChildGroups(finite).front());
		CHECK(cursor.Next(binding) == MemoBindingResult::EXHAUSTED);
		auto exported = memo.ExtractLogicalPlan(requested, *binder, budget);
		CHECK(exported->types == vector<LogicalType> {LogicalType::INTEGER, LogicalType::INTEGER});
		CHECK(exported->GetColumnBindings().size() == 2);
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(exported)));
		REQUIRE_NO_FAIL(*result);
		CHECK(CHECK_COLUMN(result, 0, {requested == ancestor ? 9 : 7}));
		CHECK(CHECK_COLUMN(result, 1, {requested == ancestor ? 7 : 9}));
	}
	vector<unique_ptr<Expression>> other_constants;
	other_constants.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(7)));
	other_constants.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(9)));
	auto other_input = make_uniq<LogicalProjection>(binder->GenerateTableIndex(), std::move(other_constants));
	other_input->children.push_back(make_uniq<LogicalDummyScan>(binder->GenerateTableIndex()));
	other_input->ResolveOperatorTypes();
	auto other_bindings = other_input->GetColumnBindings();
	vector<unique_ptr<Expression>> other_swapped;
	other_swapped.push_back(make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, other_bindings[1]));
	other_swapped.push_back(make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, other_bindings[0]));
	auto other_parent = make_uniq<LogicalProjection>(output_index, std::move(other_swapped));
	other_parent->children.push_back(std::move(other_input));
	auto other = memo.InsertLogicalPlan(std::move(other_parent));
	auto other_child = memo.GetChildGroups(memo.GetRepresentativeExpressionId(other))[0];
	memo.MergeGroups(child, other_child);
	CHECK(memo.ResolveGroup(other) == memo.ResolveGroup(ancestor));
	CHECK(memo.GetOutputSlotMapping(other) == vector<idx_t> {1, 0});
	auto exported = memo.ExtractLogicalPlan(other, *binder, budget);
	auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(exported)));
	REQUIRE_NO_FAIL(*result);
	CHECK(CHECK_COLUMN(result, 0, {9}));
	CHECK(CHECK_COLUMN(result, 1, {7}));
}

TEST_CASE("CBO Memo equivalent ancestor merges preserve an existing finite representative",
          "[cbo][cbo_memo_alias_cycle]") {
	Memo memo;
	auto target = memo.InsertLogicalPlan(MemoConstant(1, 42));
	auto finite = memo.GetRepresentativeExpressionId(target);
	auto original_bindings = memo.GetOutputBindings(target);
	auto filter = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
	filter->children.push_back(MemoConstant(2, 42));
	auto wrapper = memo.InsertLogicalPlan(std::move(filter));
	auto circular = memo.GetRepresentativeExpressionId(wrapper);
	auto input = memo.GetChildGroups(circular)[0];
	memo.MergeGroups(target, wrapper);
	CHECK(memo.GetRepresentativeExpressionId(target) == finite);
	memo.MergeGroups(target, input);
	CHECK(memo.ResolveGroup(target) == target);
	CHECK(memo.GetRepresentativeExpressionId(target) == finite);
	CHECK(memo.GetOutputBindings(target) == original_bindings);
	CHECK(memo.GetRepresentativeExpressionId(wrapper) == finite);
	CHECK(memo.GetOriginalRepresentativeExpressionId(wrapper) == circular);
	CHECK_FALSE(memo.IsCurrentLogicalExpression(circular, memo.GetLogicalExpressionIdentity(circular)));
	CHECK_THROWS(memo.GetOriginalRepresentativeExpressionId(GroupId()));
	CHECK(memo.ContainsCircularDependencies(circular));
	auto active = memo.GetLogicalGroupExpressions(target);
	CHECK(std::find(active.begin(), active.end(), finite) != active.end());
	CHECK(std::find(active.begin(), active.end(), circular) == active.end());
}

TEST_CASE("CBO native candidate interning retains the earlier group and requested output slots",
          "[cbo][cbo_memo_alias_cycle]") {
	const bool swapped = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	auto values = [](idx_t table, bool reverse) {
		auto plan = MemoConstant(table, reverse ? 9 : 7);
		plan->expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(reverse ? 7 : 9)));
		plan->ResolveOperatorTypes();
		return plan;
	};
	Memo memo;
	auto earlier = memo.InsertLogicalPlan(values(1, false));
	auto finite = memo.GetRepresentativeExpressionId(earlier);
	auto target = memo.InsertLogicalPlan(values(2, swapped));
	auto declared = memo.GetRepresentativeExpressionId(target);
	auto original_bindings = memo.GetOriginalOutputBindings(target);
	auto candidate = [&]() {
		auto captured = NativeOperatorSnapshot::CaptureOperator(values(1, false));
		NativeCandidatePlan plan;
		plan.AddExpression(std::move(captured.snapshot),
		                   {NativeCandidateInput::ExistingGroup(memo.GetChildGroups(finite)[0])});
		return plan;
	};
	auto version = memo.GetVersion();
	CHECK_THROWS_WITH(memo.InsertEquivalentPlan(target, candidate(), {1, 1}), Catch::Contains("output bijection"));
	CHECK(memo.GetVersion() == version);
	CHECK(memo.ResolveGroup(earlier) != memo.ResolveGroup(target));
	auto inserted = memo.InsertEquivalentPlan(target, candidate(), swapped ? vector<idx_t> {1, 0} : vector<idx_t> {});
	REQUIRE(inserted);
	CHECK(inserted->expression == finite);
	CHECK(inserted->group == earlier);
	CHECK(memo.ResolveGroup(target) == earlier);
	CHECK(memo.GetRepresentativeExpressionId(target) == finite);
	CHECK(memo.GetOriginalRepresentativeExpressionId(target) == declared);
	CHECK(memo.IsCurrentLogicalExpression(declared, memo.GetLogicalExpressionIdentity(declared)));
	CHECK(memo.GetOriginalOutputBindings(target) == original_bindings);
	CHECK(memo.GetOutputSlotMapping(target) == (swapped ? vector<idx_t> {1, 0} : vector<idx_t> {0, 1}));
	SearchBudget budget(*con.context, 100000);
	auto exported = memo.ExtractLogicalPlan(target, *binder, budget);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(exported)));
	REQUIRE_NO_FAIL(*result);
	CHECK(CHECK_COLUMN(result, 0, {swapped ? 9 : 7}));
	CHECK(CHECK_COLUMN(result, 1, {swapped ? 7 : 9}));
}

namespace {
struct MemoBindData : public TableFunctionData {
	int32_t value = 42;
	unique_ptr<FunctionData> Copy() const override {
		auto result = make_uniq<MemoBindData>();
		result->value = value;
		return std::move(result);
	}
	bool Equals(const FunctionData &other) const override {
		return other.Cast<MemoBindData>().value == value;
	}
};

struct MemoRoundTripInfo : public OptimizerExtensionInfo {
	idx_t calls = 0;
	idx_t groups = 0;
};

unique_ptr<LogicalOperator> MemoScan(idx_t table) {
	TableFunction function("memo_scan", vector<LogicalType> {}, nullptr);
	auto result = make_uniq<LogicalGet>(TableIndex(table), BoundTableFunction(function),
	                                    cow_ptr<FunctionData>(make_uniq<MemoBindData>()),
	                                    vector<LogicalType> {LogicalType::INTEGER}, vector<Identifier> {"v"});
	result->AddColumnId(0);
	return std::move(result);
}
} // namespace

TEST_CASE("CBO Memo copies scan bind data without serialization or mutable sharing", "[cbo]") {
	Memo memo;
	auto scan = MemoScan(5);
	REQUIRE_FALSE(scan->Cast<LogicalGet>().function.HasSerializationCallbacks());
	auto group = memo.InsertLogicalPlan(std::move(scan));
	auto first = memo.CopyRepresentativePlan(group);
	first->Cast<LogicalGet>().bind_data.write().Cast<MemoBindData>().value = 99;
	auto second = memo.CopyRepresentativePlan(group);
	REQUIRE(second->Cast<LogicalGet>().bind_data.read().Cast<MemoBindData>().value == 42);
	REQUIRE(memo.InsertLogicalPlan(MemoScan(5)) != group);
	REQUIRE(memo.InsertLogicalPlan(MemoScan(6)) != group);
}

TEST_CASE("Memo refreshes merged output bindings without copying an unchanged scan", "[cbo][cbo_output_layout]") {
	MemoProfile profile;
	Memo memo(1000, 100000, &profile);
	auto replacement = memo.InsertLogicalPlan(MemoConstant(1, 42));
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(MemoConstant(2, 42), MemoScan(5)));
	auto first = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root))[0];
	memo.MergeGroups(replacement, first);
	auto &copies = profile.counters[static_cast<idx_t>(MemoProfileKind::REMAP)].calls;
	auto before = copies;
	auto bindings = memo.GetOutputBindings(root);
	REQUIRE(bindings.size() == 2);
	CHECK(bindings[0] == ColumnBinding(TableIndex(1), ProjectionIndex(0)));
	CHECK(bindings[1] == ColumnBinding(TableIndex(5), ProjectionIndex(0)));
	CHECK(copies - before <= 1);
	auto plan = memo.CopyRepresentativePlan(root);
	CHECK(plan->GetColumnBindings() == bindings);
	REQUIRE(plan->children.size() == 2);
	CHECK(plan->children[1]->type == LogicalOperatorType::LOGICAL_GET);
}

TEST_CASE("Memo normalizes implicit and explicit filter outputs during lookup", "[cbo][cbo_output_layout]") {
	Memo memo;
	auto insert = [&](vector<ProjectionIndex> projection, int32_t value) {
		auto filter = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
		filter->projection_map = std::move(projection);
		filter->children.push_back(MemoConstant(1, value));
		return memo.InsertLogicalPlan(std::move(filter));
	};
	auto root = insert({}, 42);
	CHECK(insert({ProjectionIndex(0)}, 42) == root);
	CHECK(insert({ProjectionIndex(0)}, 43) != root);
	auto repeated = insert({ProjectionIndex(0), ProjectionIndex(0)}, 42);
	CHECK(repeated != root);
	CHECK(insert({ProjectionIndex(0), ProjectionIndex(0)}, 42) == repeated);
}

TEST_CASE("CBO Memo preserves repeated filter outputs", "[cbo]") {
	Memo memo;
	auto filter = make_uniq<LogicalFilter>();
	filter->projection_map = {ProjectionIndex(1), ProjectionIndex(0), ProjectionIndex(1)};
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
	expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(99)));
	auto projection = make_uniq<LogicalProjection>(TableIndex(1), std::move(expressions));
	projection->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	filter->children.push_back(std::move(projection));
	auto group = memo.InsertLogicalPlan(std::move(filter));
	auto copy = memo.CopyRepresentativePlan(group);
	REQUIRE(copy->GetColumnBindings() == vector<ColumnBinding> {ColumnBinding(TableIndex(1), ProjectionIndex(1)),
	                                                            ColumnBinding(TableIndex(1), ProjectionIndex(0)),
	                                                            ColumnBinding(TableIndex(1), ProjectionIndex(1))});
}

TEST_CASE("CBO Memo distinguishes correlated reference depth", "[cbo]") {
	Memo memo;
	vector<GroupId> groups;
	for (idx_t depth = 0; depth < 2; depth++) {
		vector<unique_ptr<Expression>> expressions;
		expressions.push_back(make_uniq<BoundColumnRefExpression>(
		    LogicalType::INTEGER, ColumnBinding(TableIndex(9), ProjectionIndex(0)), depth));
		auto projection = make_uniq<LogicalProjection>(TableIndex(1), std::move(expressions));
		projection->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
		groups.push_back(memo.InsertLogicalPlan(std::move(projection)));
	}
	REQUIRE(groups[0] != groups[1]);
	REQUIRE(memo.CopyRepresentativePlan(groups[1])->expressions[0]->Cast<BoundColumnRefExpression>().Depth() == 1);
}

TEST_CASE("CBO Memo validates mappings even for an already canonical group", "[cbo]") {
	Memo memo;
	auto group = memo.InsertLogicalPlan(MemoConstant(1, 42));
	REQUIRE_THROWS(memo.MergeGroups(group, group, {99}));
	REQUIRE(memo.CopyRepresentativePlan(group)->expressions[0]->Cast<BoundConstantExpression>().GetValue() ==
	        Value::INTEGER(42));
}

TEST_CASE("CBO Memo closes congruence through parents after merging inputs", "[cbo][cbo_memo_congruence]") {
	const bool merge_parents_first = GENERATE(false, true);
	const bool reverse_outputs = GENERATE(false, true);
	CAPTURE(merge_parents_first, reverse_outputs);
	auto input = [&](idx_t table) {
		auto result = MemoConstant(table, 42);
		if (reverse_outputs) {
			result->expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
			result->ResolveOperatorTypes();
		}
		return result;
	};
	Memo memo;
	auto a = memo.InsertLogicalPlan(input(1));
	auto b = memo.InsertLogicalPlan(input(2));
	vector<GroupId> parents;
	for (idx_t table = 1; table <= 2; table++) {
		auto filter = make_uniq<LogicalFilter>();
		filter->children.push_back(input(table));
		parents.push_back(memo.InsertLogicalPlan(std::move(filter)));
	}
	REQUIRE(parents[0] != parents[1]);
	vector<GroupExpressionId> original_ids;
	for (auto parent : parents) {
		original_ids.push_back(memo.GetRepresentativeExpressionId(parent));
	}
	if (merge_parents_first) {
		memo.MergeGroups(parents[1], parents[0], reverse_outputs ? vector<idx_t> {1, 0} : vector<idx_t> {});
	}
	memo.MergeGroups(a, b);
	REQUIRE(memo.ResolveGroup(parents[0]) == memo.ResolveGroup(parents[1]));
	auto active = memo.GetLogicalGroupExpressions(parents[0]);
	CHECK(active.size() == (merge_parents_first && reverse_outputs ? 2 : 1));
	CHECK(std::find(active.begin(), active.end(), memo.GetRepresentativeExpressionId(parents[0])) != active.end());
	for (auto id : original_ids) {
		CHECK(memo.GetOperatorSnapshot(id).GetOperator().type == LogicalOperatorType::LOGICAL_FILTER);
	}
	REQUIRE(memo.CopyRepresentativePlan(parents[1])->GetColumnBindings()[0] ==
	        ColumnBinding(TableIndex(1), ProjectionIndex(0)));
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false; SET threads=1"));
	for (auto parent : parents) {
		auto rows = con.Query(make_uniq<LogicalPlanStatement>(memo.CopyRepresentativePlan(parent)));
		REQUIRE_NO_FAIL(*rows);
		REQUIRE(rows->ColumnCount() == (reverse_outputs ? 2 : 1));
		REQUIRE(rows->RowCount() == 1);
		REQUIRE(CHECK_COLUMN(rows, 0, {42}));
		if (reverse_outputs) {
			REQUIRE(CHECK_COLUMN(rows, 1, {42}));
		}
	}
}

TEST_CASE("CBO Memo preserves typed slot permutations in parent references", "[cbo]") {
	auto pair = [](idx_t table, int32_t a, int32_t b) {
		auto node = MemoConstant(table, a);
		node->expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(b)));
		return node;
	};
	Memo memo;
	auto a = memo.InsertLogicalPlan(pair(1, 10, 20));
	auto b = memo.InsertLogicalPlan(pair(2, 20, 10));
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(2), ProjectionIndex(0))));
	auto parent = make_uniq<LogicalProjection>(TableIndex(3), std::move(expressions));
	parent->children.push_back(pair(2, 20, 10));
	auto group = memo.InsertLogicalPlan(std::move(parent));
	memo.MergeGroups(a, b, {1, 0});
	REQUIRE(memo.GetOutputSlotMapping(b) == vector<idx_t> {1, 0});
	auto materialized = memo.CopyRepresentativePlan(group);
	REQUIRE(materialized->expressions[0]->Cast<BoundColumnRefExpression>().Binding() ==
	        ColumnBinding(TableIndex(1), ProjectionIndex(1)));
	REQUIRE(materialized->children[0]->expressions[1]->Cast<BoundConstantExpression>().GetValue() ==
	        Value::INTEGER(20));
}

TEST_CASE("CBO Memo rejects incompatible correlation scopes", "[cbo]") {
	Memo memo;
	vector<GroupId> groups;
	for (idx_t depth = 1; depth <= 2; depth++) {
		vector<unique_ptr<Expression>> expressions;
		expressions.push_back(make_uniq<BoundColumnRefExpression>(
		    LogicalType::INTEGER, ColumnBinding(TableIndex(9), ProjectionIndex(0)), depth));
		auto node = make_uniq<LogicalProjection>(TableIndex(1), std::move(expressions));
		node->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
		groups.push_back(memo.InsertLogicalPlan(std::move(node)));
	}
	REQUIRE_THROWS(memo.MergeGroups(groups[0], groups[1]));
	REQUIRE(memo.ResolveGroup(groups[0]) != memo.ResolveGroup(groups[1]));
}

TEST_CASE("CBO Memo returns stable expression IDs from insertion", "[cbo]") {
	Memo memo;
	auto child = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto capture = NativeOperatorSnapshot::CaptureOperator(MemoConstant(1, 42));
	auto first = memo.InsertGroupExpression(std::move(capture.snapshot), {child});
	auto other = NativeOperatorSnapshot::CaptureOperator(MemoConstant(1, 42));
	auto repeated = memo.InsertGroupExpression(std::move(other.snapshot), {child});
	REQUIRE(first.group == repeated.group);
	REQUIRE(first.expression == repeated.expression);
	REQUIRE(memo.GetLogicalGroupExpressions(first.group) == vector<GroupExpressionId> {first.expression});
	REQUIRE(memo.GetOperatorSnapshot(first.expression).GetOutputBindings()[0] ==
	        ColumnBinding(TableIndex(1), ProjectionIndex(0)));
	REQUIRE(memo.GetChildGroups(first.expression) == vector<GroupId> {child});
}

TEST_CASE("CBO Memo insertion checks input types as well as binding names", "[cbo]") {
	Memo memo;
	auto string_child = MemoConstant(1, 42);
	string_child->expressions[0] = make_uniq<BoundConstantExpression>(Value("text"));
	auto child = memo.InsertLogicalPlan(std::move(string_child));
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0))));
	auto parent = make_uniq<LogicalProjection>(TableIndex(2), std::move(expressions));
	parent->children.push_back(MemoConstant(1, 42));
	parent->ResolveOperatorTypes();
	auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(parent));
	REQUIRE_THROWS(memo.InsertGroupExpression(std::move(captured.snapshot), {child}));
}

namespace {
struct UncopyableMemoData : public TableFunctionData {
	unique_ptr<FunctionData> Copy() const override {
		throw NotImplementedException("This source cannot be copied");
	}
	bool Equals(const FunctionData &) const override {
		return false;
	}
};
} // namespace

TEST_CASE("CBO Memo refuses an uncopyable payload without retaining partial groups", "[cbo]") {
	Memo memo;
	auto scan = MemoScan(5);
	scan->Cast<LogicalGet>().bind_data = cow_ptr<FunctionData>(make_uniq<UncopyableMemoData>());
	REQUIRE_THROWS_WITH(memo.InsertLogicalPlan(std::move(scan)),
	                    Catch::Matchers::Contains("This source cannot be copied"));
	REQUIRE(memo.GetGroupCount() == 0);
	REQUIRE(memo.GetExpressionCount() == 0);
}

TEST_CASE("CBO Memo enforces import and expansion limits atomically", "[cbo]") {
	Memo shallow(1);
	REQUIRE_THROWS(shallow.InsertLogicalPlan(MemoConstant(1, 42)));
	REQUIRE(shallow.GetGroupCount() == 0);
	Memo small(100, 1);
	REQUIRE_THROWS(small.InsertLogicalPlan(MemoConstant(1, 42)));
	REQUIRE(small.GetGroupCount() == 0);
	Memo expansion(100, 3);
	auto group = expansion.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(MemoConstant(1, 42), MemoConstant(1, 42)));
	REQUIRE(expansion.GetGroupCount() == 3);
	REQUIRE_THROWS(expansion.CopyRepresentativePlan(group));
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	SearchBudget budget(*con.context, 0);
	REQUIRE_THROWS(expansion.ExtractLogicalPlan(group, *binder, budget));
}

TEST_CASE("CBO Memo keeps IDs valid through allocations and rejected merges", "[cbo]") {
	Memo memo;
	vector<GroupId> groups;
	vector<GroupExpressionId> ids;
	for (idx_t i = 1; i <= 128; i++) {
		auto group = memo.InsertLogicalPlan(MemoConstant(i, 42));
		groups.push_back(group);
		ids.push_back(memo.GetLogicalGroupExpressions(group)[0]);
	}
	auto version = memo.GetVersion();
	REQUIRE_THROWS(memo.MergeGroups(groups[0], groups[1], {1}));
	REQUIRE(memo.GetVersion() == version);
	REQUIRE(memo.ResolveGroup(groups[0]) != memo.ResolveGroup(groups[1]));
	for (idx_t i = 1; i < groups.size(); i++) {
		memo.MergeGroups(groups[0], groups[i]);
	}
	auto expressions = memo.GetLogicalGroupExpressions(groups[0]);
	for (idx_t i = 0; i < groups.size(); i++) {
		REQUIRE(memo.ResolveGroup(groups[i]) == memo.ResolveGroup(groups[0]));
		REQUIRE(std::find(expressions.begin(), expressions.end(), ids[i]) != expressions.end());
		REQUIRE(memo.CopyRepresentativePlan(groups[i])->expressions[0]->Cast<BoundConstantExpression>().GetValue() ==
		        Value::INTEGER(42));
	}
}

TEST_CASE("CBO Memo does not merge independent source occurrences", "[cbo]") {
	Memo memo;
	auto a = memo.InsertLogicalPlan(MemoScan(1));
	auto b = memo.InsertLogicalPlan(MemoScan(2));
	REQUIRE_THROWS(memo.MergeGroups(a, b));
	REQUIRE(memo.ResolveGroup(a) != memo.ResolveGroup(b));
}

TEST_CASE("CBO sibling matching reads each output layout once and observes cancellation",
          "[cbo][cbo_shared_interrupt]") {
	const bool timeout = GENERATE(false, true);
	const bool reordered = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a(k BIGINT)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	const string branch = "SELECT k, count(*) FROM a GROUP BY k";
	parser.ParseQuery(branch + " UNION ALL " + (reordered ? "SELECT count(*), k FROM a GROUP BY k" : branch));
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto copy = memo.CopyRepresentativePlan(root);
	struct ObservedProjection : public LogicalProjection {
		ObservedProjection(LogicalProjection &source, std::function<void()> observe_p)
		    : LogicalProjection(source.table_index, std::move(source.expressions)), observe(std::move(observe_p)) {
			children = std::move(source.children);
			types = std::move(source.types);
		}
		vector<ColumnBinding> GetColumnBindings() override {
			observe();
			return LogicalProjection::GetColumnBindings();
		}
		std::function<void()> observe;
	};
	bool armed = false;
	bool interrupt = true;
	idx_t left_reads = 0;
	idx_t right_reads = 0;
	for (idx_t i = 0; i < 2; i++) {
		auto &child = copy->children[i];
		REQUIRE(child->type == LogicalOperatorType::LOGICAL_PROJECTION);
		child = make_uniq<ObservedProjection>(child->Cast<LogicalProjection>(), [&, i]() {
			if (!armed) {
				return;
			}
			if (i) {
				right_reads++;
				return;
			}
			left_reads++;
			if (!interrupt) {
				return;
			}
			if (timeout) {
				con.context->query_deadline = optional_idx(0);
			} else {
				con.Interrupt();
			}
		});
	}
	auto before = copy->ToString();
	armed = true;
	REQUIRE_THROWS_WITH(CommonSubplanOptimizer::MatchSiblingOutputs(*con.context, copy),
	                    Catch::Contains(timeout ? "Query exceeded maximum execution time" : "Interrupted!"));
	armed = false;
	con.context->query_deadline = optional_idx();
	con.context->ClearInterrupt();
	CHECK(left_reads == 1);
	CHECK(right_reads == 0);
	CHECK(copy->ToString() == before);
	auto slots = CommonSubplanOptimizer::MatchSiblingOutputs(*con.context, copy);
	CHECK(slots == (reordered ? vector<idx_t> {1, 0} : vector<idx_t> {0, 1}));
	const auto &expected =
	    memo.GetOriginalOutputBindings(memo.GetChildGroups(memo.GetRepresentativeExpressionId(root))[0]);
	interrupt = false;
	for (idx_t slice : {1, 3, 10000}) {
		CAPTURE(slice);
		left_reads = right_reads = 0;
		armed = true;
		SiblingOutputMatcher matcher(*con.context, copy, expected);
		optional<vector<idx_t>> result;
		idx_t after_read = 0;
		for (idx_t stage = 0; stage < 256 && !result; stage++) {
			idx_t spent = 0;
			result = matcher.Resume([&]() {
				if (spent == slice) {
					return false;
				}
				spent++;
				if (right_reads) {
					after_read++;
				}
				return true;
			});
		}
		armed = false;
		REQUIRE(result);
		CHECK(*result == slots);
		CHECK(left_reads == 1);
		CHECK(right_reads == 1);
		CHECK(after_read >= (reordered ? 4U : 2U));
		CHECK(copy->ToString() == before);
	}
	for (idx_t i = 0; i <= expected.size(); i++) {
		auto wrong = expected;
		if (i == expected.size()) {
			wrong.pop_back();
		} else {
			wrong[i] = ColumnBinding(TableIndex(999), ProjectionIndex(i));
		}
		SiblingOutputMatcher matcher(*con.context, copy, wrong);
		optional<vector<idx_t>> result;
		for (idx_t stage = 0; stage < 256 && !result; stage++) {
			bool spent = false;
			result = matcher.Resume([&]() {
				if (spent) {
					return false;
				}
				spent = true;
				return true;
			});
		}
		REQUIRE(result);
		CHECK(result->empty());
	}
	con.Rollback();
}

TEST_CASE("CBO matches the row domain and output permutations of independent aggregate branches",
          "[cbo][cbo_memo][cbo_shared_match]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a(k BIGINT, v BIGINT); CREATE TABLE b(k BIGINT, v BIGINT)"));
	con.BeginTransaction();
	idx_t last_work = 0;
	auto matches = [&](const string &left, const string &right, optional<bool> duplicate_day = nullopt) {
		CAPTURE(left);
		CAPTURE(right);
		Parser parser(*con.context);
		parser.ParseQuery(left + " UNION ALL " + right);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		auto copy = memo.CopyRepresentativePlan(root);
		if (duplicate_day) {
			for (idx_t i = 0; i < 2; i++) {
				auto &expressions = copy->children[i]->expressions;
				REQUIRE(expressions.size() == 3);
				expressions[0] =
				    make_uniq<BoundConstantExpression>(i ? Value::INTERVAL(0, 1, 0) : Value::INTERVAL(1, 0, 0));
				expressions[1] = make_uniq<BoundConstantExpression>(i && !*duplicate_day ? Value::INTERVAL(1, 0, 0)
				                                                                         : Value::INTERVAL(0, 1, 0));
				REQUIRE(expressions[0]->Hash() == expressions[1]->Hash());
				if (!i) {
					REQUIRE_FALSE(expressions[0]->Equals(*expressions[1]));
				}
			}
		}
		const auto before = copy->ToString();
		auto result = CommonSubplanOptimizer::MatchSiblingOutputs(*con.context, copy);
		CHECK(copy->ToString() == before);
		idx_t reference_work = 0;
		for (idx_t slice : {10000, 1, 3}) {
			CAPTURE(slice);
			SiblingOutputMatcher matcher(*con.context, copy);
			idx_t work = 0;
			optional<vector<idx_t>> resumed;
			for (idx_t stage = 0; stage < 2048 && !resumed; stage++) {
				idx_t spent = 0;
				resumed = matcher.Resume([&]() {
					if (spent == slice) {
						return false;
					}
					spent++;
					return true;
				});
				work += spent;
				CHECK(copy->ToString() == before);
				if (!resumed) {
					REQUIRE(spent == slice);
				}
			}
			REQUIRE(resumed);
			CHECK(*resumed == result);
			if (slice == 10000) {
				reference_work = work;
			}
			CHECK(work == reference_work);
			REQUIRE_THROWS(matcher.Resume([]() { return true; }));
		}
		last_work = reference_work;
		return result;
	};
	const string branch = "SELECT k, count(*) FROM a GROUP BY k";
	CHECK(matches(branch, branch) == vector<idx_t> {0, 1});
	CHECK(matches(branch, "SELECT x.k AS key_col, count(*) AS n FROM a x GROUP BY x.k") == vector<idx_t> {0, 1});
	CHECK(matches(branch, "SELECT count(*), k FROM a GROUP BY k") == vector<idx_t> {1, 0});
	const string repeated = "SELECT k, k, count(*) FROM a GROUP BY k";
	CHECK(matches(repeated, "SELECT count(*), k, k FROM a GROUP BY k") == vector<idx_t> {2, 0, 1});
	CHECK(matches(repeated, "SELECT count(*), k, count(*) FROM a GROUP BY k").empty());
	CHECK(matches(branch, "SELECT count(*), k::DOUBLE FROM a GROUP BY k").empty());
	CHECK(matches(branch, "SELECT v, count(*) FROM a GROUP BY v").empty());
	CHECK(matches(branch, "SELECT k, count(*) FROM b GROUP BY k").empty());
	CHECK(matches(branch, "SELECT k, count(v) FROM a GROUP BY k").empty());
	const string filtered = "SELECT k, count(*) FROM a WHERE v > ";
	CHECK(matches(filtered + "1 GROUP BY k", filtered + "1 GROUP BY k") == vector<idx_t> {0, 1});
	CHECK(matches(filtered + "1 GROUP BY k", filtered + "2 GROUP BY k").empty());
	const string random = "SELECT k, random() FROM a GROUP BY k";
	CHECK(matches(random, random).empty());
	const idx_t width = 16;
	string keys;
	vector<idx_t> permutation {width - 1};
	for (idx_t i = 0; i < width - 1; i++) {
		if (i) {
			keys += ",";
		}
		keys += "k";
		permutation.push_back(i);
	}
	CHECK(matches("SELECT " + keys + ",count(*) FROM a GROUP BY k", "SELECT count(*)," + keys + " FROM a GROUP BY k") ==
	      permutation);
	// Types and two slot passes, both projection lists, then one match per output.
	CHECK(last_work >= 6 * width);
	CHECK(last_work <= 7 * width);
	const idx_t distinct = 32;
	string ascending = "SELECT ", descending = "SELECT ";
	vector<idx_t> reversed;
	for (idx_t i = 0; i < distinct; i++) {
		ascending += to_string(i) + ",";
		descending += to_string(distinct - 1 - i) + ",";
		reversed.push_back(distinct - 1 - i);
	}
	reversed.push_back(distinct);
	CHECK(matches(ascending + "k FROM a GROUP BY k", descending + "k FROM a GROUP BY k") == reversed);
	CHECK(last_work <= 10 * (distinct + 1));
	vector<idx_t> suffix_swap;
	for (idx_t i = 0; i < distinct; i++) {
		suffix_swap.push_back(i);
	}
	suffix_swap.push_back(distinct + 1);
	suffix_swap.push_back(distinct);
	CHECK(matches(ascending + "k,count(*) FROM a GROUP BY k", ascending + "count(*),k FROM a GROUP BY k") ==
	      suffix_swap);
	CHECK(last_work <= 8 * (distinct + 2));
	const string conjunction = "SELECT k>0 AND k<10 FROM a GROUP BY k";
	CHECK(matches(conjunction, conjunction) == vector<idx_t> {0});
	CHECK(matches(conjunction, "SELECT k<10 AND k>0 FROM a GROUP BY k").empty());
	const string intervals = "SELECT INTERVAL '1 month',INTERVAL '1 day',k FROM a GROUP BY k";
	CHECK(matches(intervals, intervals, false) == vector<idx_t> {1, 0, 2});
	CHECK(matches(intervals, intervals, true).empty());
	con.Rollback();
}

TEST_CASE("CBO maps every sibling independently after a suspended common subplan match", "[cbo][cbo_shared_match]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a(k BIGINT, v BIGINT)"));
	con.BeginTransaction();
	const bool mismatch = GENERATE(false, true);
	const string input = " FROM (SELECT k, count(*) n, count(v) z FROM a GROUP BY k) t";
	const string query = "SELECT k, n, z" + input + " UNION ALL SELECT n, z, k" + input + " UNION ALL SELECT z, k, n" +
	                     input + (mismatch ? " WHERE n > 1" : "");
	Parser parser(*con.context);
	parser.ParseQuery(query);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto plan = memo.CopyRepresentativePlan(root);
	REQUIRE(plan->children.size() == 3);
	const auto before = plan->ToString();
	const vector<vector<idx_t>> mappings {{}, {1, 2, 0}, {2, 0, 1}};
	idx_t reference_work = 0;
	for (idx_t slice : {10000, 1, 7}) {
		CAPTURE(mismatch, slice);
		SiblingOutputMatcher matcher(*con.context, plan);
		optional<SiblingOutputMatcher::Group> result;
		idx_t work = 0;
		for (idx_t stage = 0; stage < 1024 && !result; stage++) {
			idx_t spent = 0;
			result = matcher.ResumeGroup([&]() {
				if (spent == slice) {
					return false;
				}
				spent++;
				return true;
			});
			work += spent;
			CHECK(plan->ToString() == before);
		}
		REQUIRE(result);
		CHECK(result->members == (mismatch ? vector<idx_t> {0, 1} : vector<idx_t> {0, 1, 2}));
		CHECK_FALSE(result->saved_work);
		CHECK(result->mappings == (mismatch ? vector<vector<idx_t>> {{}, {1, 2, 0}} : mappings));
		if (!reference_work) {
			reference_work = work;
		}
		CHECK(work == reference_work);
		REQUIRE_THROWS(matcher.ResumeGroup([]() { return true; }));
	}
	con.Rollback();
}

TEST_CASE("CBO ranks repeated aggregate groups by saved operators and first occurrence",
          "[cbo][cbo_shared_match][cbo_shared_certificate]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a(k BIGINT); CREATE TABLE b(k BIGINT)"));
	con.BeginTransaction();
	const bool more = GENERATE(false, true);
	const string left = "SELECT k, count(*) FROM a GROUP BY k";
	const string right = "SELECT k, count(*) FROM b GROUP BY k";
	const string separator = " UNION ALL ";
	// The second group reaches two occurrences first. Equal savings must still favor the first group.
	const auto sql = left + separator + right + separator + right + separator + left + (more ? separator + right : "");
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	const auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	const auto source = memo.GetRepresentativeExpressionId(root);
	const auto branches = memo.GetChildGroups(source);
	for (const auto second : {0, 16, 64}) {
		CAPTURE(more, second);
		auto plan = memo.CopyRepresentativePlan(root);
		SiblingOutputMatcher matcher(*con.context, plan);
		idx_t reads = 0;
		auto estimate = [&](idx_t first, optional<double> &work) {
			if (++reads == 2) {
				return false;
			}
			if (!first) {
				work = 64;
			} else if (second) {
				work = second;
			}
			return true;
		};
		auto checkpoint = []() {
			return true;
		};
		REQUIRE_FALSE(matcher.ResumeGroup(checkpoint, {}, estimate));
		auto result = matcher.ResumeGroup(checkpoint, {}, estimate);
		REQUIRE(result);
		CHECK(reads == 3);
		const bool choose_right = more && second != 16;
		CHECK(result->members == (choose_right ? vector<idx_t> {1, 2, 4} : vector<idx_t> {0, 3}));
		if (second) {
			REQUIRE(result->saved_work);
			CHECK(*result->saved_work == (choose_right ? 128 : 64));
		} else {
			// The structural fallback cannot inherit the first group's estimate.
			CHECK_FALSE(result->saved_work);
		}
	}
	SearchBudget budget(*con.context, 100000);
	auto candidate = NativeCandidatePlan::CreateSharedAggregate(memo, source, budget, *planner.binder,
	                                                            SharedAggregateLayout::BRANCH_OUTPUT);
	REQUIRE(candidate);
	auto inserted = memo.InsertEquivalentPlan(root, std::move(*candidate));
	REQUIRE(inserted);
	const auto &cte = memo.GetChildGroups(inserted->expression);
	REQUIRE(cte[0] == branches[more ? 1 : 0]);
	const auto &body = memo.GetChildGroups(memo.GetRepresentativeExpressionId(cte[1]));
	REQUIRE(body.size() == branches.size());
	for (idx_t i = 0; i < branches.size(); i++) {
		const bool from_a = i == 0 || i == 3;
		CHECK((body[i] == branches[i]) == (from_a == more));
	}
	con.Rollback();
}

TEST_CASE("CBO favors repeated aggregate work over the number of UNION branches", "[cbo][cbo_shared_ranking]") {
	const bool large_first = GENERATE(false, true);
	CAPTURE(large_first);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE large_input AS SELECT i%4 AS k FROM range(65536) t(i); "
	                          "CREATE TABLE small_input AS SELECT 0::BIGINT AS k"));
	con.BeginTransaction();
	const string large = "SELECT k,count(*),k FROM large_input GROUP BY k";
	const string small = "SELECT k,count(*),k FROM small_input GROUP BY k";
	const string sep = " UNION ALL ";
	const string sql =
	    (large_first ? large + sep + small : small + sep + large) + sep + small + sep + large + sep + small;
	auto optimize = [&](bool enabled, bool pruning) {
		REQUIRE_NO_FAIL(con.Query(enabled ? "RESET disabled_optimizers" : "SET disabled_optimizers='common_subplan'"));
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CostBasedOptimizerOptions options;
		options.enable_pruning = pruning;
		options.optional_work_limit = 300000;
		CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
		auto physical = optimizer.Optimize(std::move(planner.plan));
		auto &info = optimizer.GetInfo();
		REQUIRE(info.outcome == SearchOutcome::COMPLETED);
		REQUIRE(info.physical_built);
		CHECK(physical->Root().type == (enabled ? PhysicalOperatorType::CTE : PhysicalOperatorType::UNION));
		return info.selected_cost;
	};
	auto independent = optimize(false, false);
	auto full = optimize(true, false);
	auto pruned = optimize(true, true);
	CAPTURE(independent, full, pruned);
	CHECK(full < independent);
	CHECK(pruned == Approx(full));

	idx_t work = 0;
	for (idx_t slice : {10000, 1, 7}) {
		CAPTURE(slice);
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		auto source = memo.GetRepresentativeExpressionId(root);
		const auto branches = memo.GetChildGroups(source);
		REQUIRE(branches.size() == 5);
		Optimizer optimizer(*planner.binder, *con.context);
		NativeRuleRegistry registry;
		RegisterNativeCommonSubExpressionRules(registry);
		NativeRulePolicy policy;
		policy.disabled.insert(OptimizerType::COMMON_SUBEXPRESSIONS);
		SearchBudget budget(*con.context, 20000);
		NativeRuleSearch rules(optimizer, memo, budget, registry, policy);
		auto result = SchedulerResult::BUDGET_EXHAUSTED;
		for (idx_t i = 0; i < 20000 && result != SchedulerResult::COMPLETED; i++) {
			const auto before = budget.GetConsumedWork();
			SearchBudget::WorkScope scope(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			result = rules.Explore(root);
			REQUIRE(budget.GetConsumedWork() - before <= slice);
		}
		REQUIRE(result == SchedulerResult::COMPLETED);
		REQUIRE(rules.GetCandidateRecords().size() == 3);
		const auto producer = branches[large_first ? 0 : 1];
		const auto small = branches[large_first ? 1 : 0];
		for (auto &record : rules.GetCandidateRecords()) {
			auto &cte = memo.GetChildGroups(record.insertion.expression);
			if (memo.GetExpressionGroup(record.insertion.expression) != root) {
				CHECK(cte[0] == memo.GetChildGroups(memo.GetOriginalRepresentativeExpressionId(small))[0]);
				continue;
			}
			const bool compact = memo.GetOperatorSnapshot(record.insertion.expression)
			                         .GetOperator()
			                         .Cast<LogicalMaterializedCTE>()
			                         .column_count == 2;
			CHECK(cte[0] ==
			      (compact ? memo.GetChildGroups(memo.GetRepresentativeExpressionId(producer))[0] : producer));
		}
		if (!work) {
			work = budget.GetConsumedWork(SearchWork::GENERATE);
		}
		CHECK(budget.GetConsumedWork(SearchWork::GENERATE) == work);
	}
	con.Rollback();
}

TEST_CASE("CBO restores nonadjacent aggregate consumers among independent UNION inputs",
          "[cbo][cbo_shared_certificate]") {
	const bool compact = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a(k BIGINT); CREATE TABLE b(k BIGINT)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT a.k,b.k,b.k FROM a CROSS JOIN b UNION ALL "
	                  "SELECT k,count(*),k FROM a GROUP BY k UNION ALL "
	                  "SELECT k,count(*),k FROM b GROUP BY k UNION ALL "
	                  "SELECT count(*),k,k FROM a GROUP BY k UNION ALL "
	                  "SELECT 1::BIGINT,2::BIGINT,3::BIGINT");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	const auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	const auto source = memo.GetRepresentativeExpressionId(root);
	const auto branches = memo.GetChildGroups(source);
	REQUIRE(branches.size() == 5);
	SearchBudget budget(*con.context, 100000);
	const auto layout = compact ? SharedAggregateLayout::AGGREGATE_OUTPUT : SharedAggregateLayout::BRANCH_OUTPUT;
	auto make = [&]() {
		auto plan = NativeCandidatePlan::CreateSharedAggregate(memo, source, budget, *planner.binder, layout);
		REQUIRE(plan);
		return std::move(*plan);
	};
	const auto groups = memo.GetGroupCount();
	const auto expressions = memo.GetExpressionCount();
	auto partial = make();
	const auto permits = partial.GetExpressionCount() - 1;
	idx_t calls = 0;
	CHECK_FALSE(memo.InsertEquivalentPlan(root, std::move(partial), {}, [&]() { return calls++ < permits; }));
	CHECK(memo.GetGroupCount() == groups);
	CHECK(memo.GetExpressionCount() == expressions);
	auto inserted = memo.InsertEquivalentPlan(root, make());
	REQUIRE(inserted);
	const auto &cte = memo.GetChildGroups(inserted->expression);
	const auto first = branches[1];
	CHECK(cte[0] == (compact ? memo.GetChildGroups(memo.GetRepresentativeExpressionId(first))[0] : first));
	const auto &body = memo.GetChildGroups(memo.GetRepresentativeExpressionId(cte[1]));
	REQUIRE(body.size() == branches.size());
	for (idx_t i = 0; i < branches.size(); i++) {
		CHECK((body[i] == branches[i]) == (i != 1 && i != 3));
	}
	con.Rollback();
}

TEST_CASE("CBO certifies aggregate consumers in the original UNION ALL group",
          "[cbo][cbo_memo][cbo_shared_certificate]") {
	const idx_t profile = GENERATE(4, 5, 6, 7);
	const bool layered = profile == 7;
	const bool third = GENERATE(false, true);
	const bool compact = profile >= 6;
	const idx_t nodes = (layered ? 6 : profile) + (third ? (compact ? 2 : 1) : 0);
	const auto layout = compact ? SharedAggregateLayout::AGGREGATE_OUTPUT : SharedAggregateLayout::BRANCH_OUTPUT;
	const bool reordered = profile == 5;
	CAPTURE(profile, third);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a(k BIGINT, v BIGINT); CREATE TABLE b(k BIGINT, v BIGINT)"));
	con.BeginTransaction();
	const string branch = layered   ? "SELECT k,n,k FROM (SELECT count(*) AS n,k FROM a GROUP BY k) t"
	                      : compact ? "SELECT k, count(*), k FROM a GROUP BY k"
	                                : "SELECT k, count(*) FROM a GROUP BY k";
	Parser parser(*con.context);
	const string other_branch =
	    layered   ? "SELECT n,n,n FROM (SELECT k,n,k AS duplicate FROM (SELECT k,count(*) AS n FROM a GROUP BY k) t) u"
	    : compact ? "SELECT count(*), count(*), count(*) FROM a GROUP BY k"
	    : reordered ? "SELECT count(*), k FROM a GROUP BY k"
	                : branch;
	parser.ParseQuery(branch + " UNION ALL " + other_branch + (third ? " UNION ALL " + branch : ""));
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto source = memo.GetRepresentativeExpressionId(root);
	const auto branches = memo.GetChildGroups(source);
	const auto version = memo.GetVersion();
	const auto groups = memo.GetGroupCount();
	const auto expressions = memo.GetExpressionCount();
	SearchBudget empty(*con.context, 0);
	CHECK_FALSE(NativeCandidatePlan::CreateSharedAggregate(memo, source, empty, *planner.binder, layout));
	SearchBudget budget(*con.context, 100000);
	auto make = [&]() {
		auto plan = NativeCandidatePlan::CreateSharedAggregate(memo, source, budget, *planner.binder, layout);
		REQUIRE(plan);
		REQUIRE(plan->GetExpressionCount() == nodes);
		REQUIRE_THROWS(plan->GetRootSnapshot());
		return std::move(*plan);
	};
	auto invalid = compact ? vector<idx_t> {1, 0, 2} : vector<idx_t> {1, 0};
	REQUIRE_THROWS(memo.InsertEquivalentPlan(root, make(), invalid));
	Memo other;
	auto other_root = other.InsertLogicalPlan(memo.CopyRepresentativePlan(root));
	REQUIRE_THROWS(other.InsertEquivalentPlan(other_root, make()));
	for (idx_t allowed = 0; allowed < nodes; allowed++) {
		idx_t calls = 0;
		CHECK_FALSE(memo.InsertEquivalentPlan(root, make(), {}, [&]() { return calls++ < allowed; }));
		CHECK(memo.GetGroupCount() == groups);
		CHECK(memo.GetExpressionCount() == expressions);
		CHECK(memo.GetVersion() == version);
		CHECK(memo.GetLogicalGroupExpressions(root).size() == 1);
	}
	auto stale = make();
	auto inserted = memo.InsertEquivalentPlan(root, make());
	REQUIRE(inserted);
	CHECK(inserted->group == root);
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 2);
	CHECK(memo.GetRepresentativeExpressionId(root) == source);
	CHECK(memo.GetChildGroups(source) == branches);
	REQUIRE_THROWS(memo.InsertEquivalentPlan(root, std::move(stale)));
	auto shared = memo.CopyRepresentativePlan(inserted->expression);
	REQUIRE(shared->type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE);
	auto &cte = shared->Cast<LogicalMaterializedCTE>();
	auto &body = shared->children[1]->Cast<LogicalSetOperation>();
	REQUIRE(body.setop_all);
	REQUIRE(body.children.size() == (third ? 3 : 2));
	REQUIRE(cte.column_count == 2);
	auto consumer = [&](idx_t index, bool projected) -> LogicalCTERef & {
		auto &child = body.children[index];
		REQUIRE(child->type ==
		        (projected ? LogicalOperatorType::LOGICAL_PROJECTION : LogicalOperatorType::LOGICAL_CTE_REF));
		return (projected ? child->children.at(0) : child)->Cast<LogicalCTERef>();
	};
	auto &left = consumer(0, compact);
	auto &right = consumer(1, compact || reordered);
	CHECK(left.cte_index == cte.table_index);
	CHECK(right.cte_index == cte.table_index);
	CHECK(left.table_index != right.table_index);
	if (third) {
		auto &last = consumer(2, compact);
		CHECK(last.cte_index == cte.table_index);
		CHECK(last.table_index != left.table_index);
		CHECK(last.table_index != right.table_index);
	}
	CHECK(shared->GetColumnBindings() == memo.GetOriginalOutputBindings(root));
	auto producer = compact ? memo.GetChildGroups(memo.GetRepresentativeExpressionId(branches[0]))[0] : branches[0];
	if (layered) {
		producer = memo.GetChildGroups(memo.GetRepresentativeExpressionId(producer))[0];
	}
	CHECK(memo.GetChildGroups(inserted->expression)[0] == producer);
	con.Rollback();
}

TEST_CASE("CBO rejects unproven shared aggregate sources before publication",
          "[cbo][cbo_memo][cbo_shared_certificate]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a(k BIGINT, v BIGINT); CREATE TABLE b(k BIGINT, v BIGINT)"));
	con.BeginTransaction();
	const string branch = "SELECT k, count(*) FROM a GROUP BY k";
	const string random = "SELECT k, random() FROM a GROUP BY k";
	const string ordered = "SELECT k, first(v) FROM a GROUP BY k";
	const string plain = "SELECT k, v FROM a";
	const string external = "SELECT i, count(*) FROM range(10) t(i) GROUP BY i";
	const vector<string> queries {
	    // Grouped aggregates with different internal expression orders have distinct native signatures.
	    "SELECT k,count(*),count(v) FROM a GROUP BY k UNION ALL SELECT count(v),k,count(*) FROM a GROUP BY k",
	    branch + " UNION " + branch,
	    branch + " UNION ALL " + branch + " UNION ALL SELECT k, random()::BIGINT FROM a",
	    branch + " UNION ALL " + branch +
	        " UNION ALL SELECT l.k, r.k FROM a l CROSS JOIN (SELECT random()::BIGINT k FROM b) r",
	    branch + " UNION ALL SELECT k, count(*) FROM b GROUP BY k UNION ALL SELECT k, count(*) FROM a WHERE v > 0 "
	             "GROUP BY k",
	    branch + " UNION ALL " + branch +
	        " UNION ALL SELECT k,v FROM (SELECT k,v FROM a EXCEPT ALL SELECT k,random()::BIGINT FROM b) t",
	    branch + " INTERSECT ALL SELECT k, count(*) FROM b GROUP BY k",
	    branch + " EXCEPT ALL SELECT k, count(*) FROM a WHERE v > 0 GROUP BY k",
	    ordered + " INTERSECT ALL " + ordered,
	    random + " EXCEPT ALL " + random,
	    branch + " UNION ALL SELECT k, count(*) FROM b GROUP BY k",
	    branch + " UNION ALL SELECT k, k FROM a GROUP BY k",
	    branch + " UNION ALL SELECT k, count(*) FROM a WHERE v > 0 GROUP BY k",
	    random + " UNION ALL " + random,
	    ordered + " UNION ALL " + ordered,
	    plain + " UNION ALL " + plain,
	    external + " UNION ALL " + external,
	    "SELECT k,n,k FROM (SELECT k,count(*) AS n,42 AS unused FROM a GROUP BY k) t UNION ALL "
	    "SELECT n,k,n FROM (SELECT k,count(*) AS n FROM a GROUP BY k) u",
	    "SELECT k,n,k FROM (SELECT k,count(*) AS n FROM a GROUP BY k) t WHERE n>1 AND random()>0 UNION ALL "
	    "SELECT n,k,n FROM (SELECT k,count(*) AS n FROM a GROUP BY k) u",
	};
	for (auto &sql : queries) {
		CAPTURE(sql);
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		auto version = memo.GetVersion();
		SearchBudget budget(*con.context, 100000);
		auto source = memo.GetRepresentativeExpressionId(root);
		for (auto layout : {SharedAggregateLayout::BRANCH_OUTPUT, SharedAggregateLayout::AGGREGATE_OUTPUT}) {
			CHECK_FALSE(NativeCandidatePlan::CreateSharedAggregate(memo, source, budget, *planner.binder, layout));
		}
		CHECK(memo.GetVersion() == version);
		CHECK(memo.GetLogicalGroupExpressions(root).size() == 1);
	}
	con.Rollback();
}

struct SharedAggregateInput {
	idx_t rows;
	idx_t groups;
	idx_t key_columns;
	bool constant = false;
};

static string SharedAggregateBranch(idx_t key_columns, bool constant) {
	if (key_columns == 3) {
		return "SELECT k,dup,k,k FROM (SELECT n AS dup,k,n,k AS unused FROM (SELECT "
		       "k,count(*) AS n FROM a GROUP BY k) s) t";
	}
	string branch = "SELECT k, count(*)";
	for (idx_t i = 1; i < key_columns; i++) {
		branch += constant && i == 1 ? ", 42" : ", k";
	}
	return branch + " FROM a GROUP BY k";
}

TEST_CASE("CBO charges shared join root predicates to the scalar walk", "[cbo][cbo_memo][cbo_shared_properties]") {
	const idx_t allowance = GENERATE(1, 3, 4, 5, 7, 8);
	CAPTURE(allowance);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a(k BIGINT)"));
	con.BeginTransaction();
	const string branch = "(SELECT k,count(*) n FROM a GROUP BY k)";
	Parser parser(*con.context);
	parser.ParseQuery("SELECT * FROM " + branch + " l JOIN " + branch + " r ON l.k=r.k AND l.n=r.n");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan->children.at(0)));
	auto source = memo.GetRepresentativeExpressionId(root);
	const auto &snapshot = memo.GetOperatorSnapshot(source);
	REQUIRE(snapshot.GetOperator().Cast<LogicalComparisonJoin>().conditions.size() == 2);
	REQUIRE(snapshot.IsLocalRewriteSafe([]() { return true; }));
	SearchBudget budget(*con.context, allowance);
	const auto before = planner.binder->GenerateTableIndex();
	CHECK_FALSE(NativeCandidatePlan::CreateSharedAggregate(memo, source, budget, *planner.binder,
	                                                       SharedAggregateLayout::AGGREGATE_OUTPUT));
	CHECK(budget.IsExhausted());
	CHECK(planner.binder->GenerateTableIndex().index == before.index + 1);
	idx_t remaining = 0;
	const auto &properties = snapshot.GetScalarProperties([&]() { remaining++; });
	REQUIRE(properties.node_count == 4);
	CHECK(remaining == 8 - allowance);
	SearchBudget retry(*con.context, 100000);
	REQUIRE(NativeCandidatePlan::CreateSharedAggregate(memo, source, retry, *planner.binder,
	                                                   SharedAggregateLayout::AGGREGATE_OUTPUT));
	con.Rollback();
}

TEST_CASE("CBO shared aggregate checks derive only the scalar properties covered by the stage",
          "[cbo][cbo_memo][cbo_shared_properties]") {
	const idx_t allowance = GENERATE(0, 1, 64, 65, 66, 129, 130);
	CAPTURE(allowance);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a(k BIGINT)"));
	con.BeginTransaction();
	constexpr idx_t width = 65;
	const auto branch = SharedAggregateBranch(width - 1, false);
	Parser parser(*con.context);
	parser.ParseQuery(branch + " UNION ALL " + branch);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto source = memo.GetRepresentativeExpressionId(root);
	auto group = memo.GetChildGroups(source)[0];
	auto projection = memo.GetRepresentativeExpressionId(group);
	const auto &snapshot = memo.GetOperatorSnapshot(projection);
	REQUIRE(snapshot.GetOutputBindings().size() == width);
	REQUIRE(snapshot.IsLocalRewriteSafe([]() { return true; }));
	SearchBudget layout(*con.context, 10000);
	REQUIRE(MemoExpressionHandle::Attach(memo, group, projection, layout));
	// Visit the UNION member, attach its first branch and check the original output slots.
	SearchBudget budget(*con.context, 1 + layout.GetConsumedWork() + width + allowance);
	const auto before = planner.binder->GenerateTableIndex();
	CHECK_FALSE(NativeCandidatePlan::CreateSharedAggregate(memo, source, budget, *planner.binder,
	                                                       SharedAggregateLayout::BRANCH_OUTPUT));
	CHECK(budget.IsExhausted());
	CHECK(planner.binder->GenerateTableIndex().index == before.index + 1);
	idx_t remaining = 0;
	const auto &properties = snapshot.GetScalarProperties([&]() { remaining++; });
	REQUIRE(properties.node_count == width);
	CHECK(remaining == 2 * width - allowance);
	SearchBudget retry(*con.context, 100000);
	REQUIRE(NativeCandidatePlan::CreateSharedAggregate(memo, source, retry, *planner.binder,
	                                                   SharedAggregateLayout::BRANCH_OUTPUT));
	con.Rollback();
}

static void RotateSharedBranch(Memo &memo, GroupId branch, optional_ptr<Binder> binder, bool plain_text = false) {
	auto expression = memo.GetRepresentativeExpressionId(branch);
	const auto &snapshot = memo.GetOperatorSnapshot(expression);
	auto copy = snapshot.CopyOperatorWithoutChildren();
	const auto width = snapshot.GetOutputBindings().size();
	REQUIRE(width >= 2);
	vector<idx_t> slots;
	if (copy->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		auto &aggregate = copy->Cast<LogicalAggregate>();
		REQUIRE(aggregate.groups.size() == 1);
		REQUIRE(aggregate.expressions.size() == 2);
		aggregate.group_index = binder->GenerateTableIndex();
		aggregate.aggregate_index = binder->GenerateTableIndex();
		std::swap(aggregate.expressions[0], aggregate.expressions[1]);
		slots = {0, 2, 1};
	} else if (copy->type == LogicalOperatorType::LOGICAL_FILTER) {
		auto &filter = copy->Cast<LogicalFilter>();
		REQUIRE_FALSE(filter.HasProjectionMap());
		for (idx_t i = 0; i < width; i++) {
			filter.projection_map.emplace_back((i + 1) % width);
		}
	} else {
		auto &projection = copy->Cast<LogicalProjection>();
		if (binder) {
			projection.table_index = binder->GenerateTableIndex();
		}
		auto &columns = projection.expressions;
		REQUIRE(columns.size() == width);
		if (plain_text) {
			columns[0]->SetReturnType(LogicalType::VARCHAR);
		}
		std::rotate(columns.begin(), columns.begin() + 1, columns.end());
	}
	if (slots.empty()) {
		slots.push_back(width - 1);
		for (idx_t i = 1; i < width; i++) {
			slots.push_back(i - 1);
		}
	}
	copy->children.push_back(
	    make_uniq<LogicalEmptyResult>(snapshot.GetChildOutputTypes()[0], snapshot.GetChildOutputBindings()[0]));
	copy->ResolveOperatorTypes();
	auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(copy));
	auto canonical = memo.InsertGroupExpression(std::move(captured.snapshot), memo.GetChildGroups(expression)).group;
	memo.MergeGroups(canonical, branch, std::move(slots));
	REQUIRE(memo.ResolveGroup(branch) == canonical);
	REQUIRE(canonical != branch);
}

static void RotateSharedLayers(Memo &memo, GroupId branch, optional_ptr<Binder> binder, idx_t levels) {
	while (levels) {
		auto expression = memo.GetRepresentativeExpressionId(branch);
		auto child = memo.GetChildGroups(expression).at(0);
		if (levels & 1) {
			RotateSharedBranch(memo, branch, binder);
		}
		levels >>= 1;
		branch = child;
	}
}

TEST_CASE("CBO shared projections validate the original UNION input collation after a merge",
          "[cbo][cbo_memo][cbo_shared_alias_types]") {
	const auto conflict = GENERATE(false, true);
	const idx_t side = GENERATE(0, 1);
	const bool inside = GENERATE(false, true);
	CAPTURE(conflict, side, inside);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a(k VARCHAR)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	const string branch =
	    inside ? "SELECT k, n, k FROM (SELECT k, count(*) n FROM a GROUP BY k) t" : SharedAggregateBranch(2, false);
	parser.ParseQuery(branch + " UNION ALL " + branch);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	if (conflict) {
		auto &top = planner.plan->children.at(side);
		auto &projection = (inside ? top->children.at(0) : top)->Cast<LogicalProjection>();
		projection.expressions.at(0)->SetReturnType(LogicalType::VARCHAR_COLLATION("nocase"));
	}
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto source = memo.GetRepresentativeExpressionId(root);
	auto input = memo.GetChildGroups(source)[side];
	if (inside) {
		input = memo.GetChildGroups(memo.GetRepresentativeExpressionId(input))[0];
	}
	RotateSharedBranch(memo, input, *planner.binder, true);
	SearchBudget budget(*con.context, 100000);
	for (auto layout : {SharedAggregateLayout::BRANCH_OUTPUT, SharedAggregateLayout::AGGREGATE_OUTPUT}) {
		auto plan = NativeCandidatePlan::CreateSharedAggregate(memo, source, budget, *planner.binder, layout);
		CHECK(bool(plan) == !conflict);
		if (plan && !conflict) {
			REQUIRE(memo.InsertEquivalentPlan(root, std::move(*plan)));
		}
	}
	CHECK_FALSE(budget.IsExhausted());
	CHECK(memo.GetLogicalGroupExpressions(root).size() == (conflict ? 1 : 3));
	con.Rollback();
}

enum class SharedInput { TABLE, PROJECTION, FILTER, FILTER_MAP, AGGREGATE, NESTED };

static idx_t SharedInputLevels(SharedInput input) {
	// The output projection and aggregate precede the input layer.
	const idx_t first = idx_t(1) << 2;
	if (input == SharedInput::NESTED) {
		return first | (first << 1);
	}
	if (input == SharedInput::AGGREGATE) {
		return (first >> 1) | first;
	}
	if (input == SharedInput::FILTER_MAP) {
		return first | (first << 1);
	}
	return input == SharedInput::FILTER ? first << 1 : first;
}

static string SharedInputBranch(SharedInput input, bool reversed, bool duplicates = false) {
	if (input == SharedInput::NESTED) {
		string columns = reversed ? "max(v), k, k" : "k, max(v), k";
		return "SELECT " + columns + " FROM (SELECT k, count(*) AS v, min(k) AS unused FROM a GROUP BY k) t GROUP BY k";
	}
	string sql = reversed ? "SELECT count(v), k, k" : "SELECT k, count(v), k";
	if (duplicates) {
		sql = reversed ? "SELECT count(v), count(unused), count(v), count(unused)"
		               : "SELECT count(v), count(v), count(unused), count(unused)";
	} else if (input == SharedInput::AGGREGATE) {
		sql += ", count(unused)";
	}
	sql += " FROM (SELECT k, 1::BIGINT AS v, NULL::BIGINT AS unused FROM a) t";
	if (input == SharedInput::FILTER || input == SharedInput::FILTER_MAP) {
		sql += " WHERE v=1";
	}
	return sql + " GROUP BY k";
}

TEST_CASE("CBO checks predicates and aggregate arguments through merged filter outputs",
          "[cbo][cbo_memo][cbo_shared_filter_merge]") {
	const auto mismatch = GENERATE(0, 1, 2);
	const auto side = GENERATE(0, 1);
	CAPTURE(mismatch, side);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a(k BIGINT)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	const auto input = GENERATE(SharedInput::FILTER_MAP, SharedInput::NESTED);
	auto left = SharedInputBranch(input, false);
	auto right = SharedInputBranch(input, true);
	if (input == SharedInput::NESTED && mismatch) {
		if (mismatch == 2) {
			left = StringUtil::Replace(left, "count(*)", "first(k)");
		}
		right = StringUtil::Replace(right, "count(*)", mismatch == 1 ? "count(k)" : "first(k)");
	} else if (mismatch == 1) {
		right = StringUtil::Replace(right, "v=1", "v=2");
	} else if (mismatch == 2) {
		right = StringUtil::Replace(right, "count(v)", "count(unused)");
	}
	parser.ParseQuery(left + " UNION ALL " + right);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto source = memo.GetRepresentativeExpressionId(root);
	RotateSharedLayers(memo, memo.GetChildGroups(source)[side], *planner.binder, SharedInputLevels(input));
	SearchBudget budget(*con.context, 100000);
	for (auto layout : {SharedAggregateLayout::BRANCH_OUTPUT, SharedAggregateLayout::AGGREGATE_OUTPUT}) {
		auto plan = NativeCandidatePlan::CreateSharedAggregate(memo, source, budget, *planner.binder, layout);
		CHECK(bool(plan) == (mismatch == 0));
	}
	CHECK_FALSE(budget.IsExhausted());
	con.Rollback();
}

enum class IndependentInput {
	FILTERED_AGGREGATE,
	CONSTANT,
	SCAN,
	JOIN,
	GROUPED_CONSTANT,
	HAVING,
	FULL_WIDTH,
	SET_SCAN,
	SET_OPERATION
};

static string SharedSetQuery(const string &left, const string &operation, const string &right, idx_t branches,
                             idx_t separate, IndependentInput independent) {
	string sql;
	for (idx_t i = 0; i < branches; i++) {
		if (i) {
			sql += operation;
		}
		auto branch = i % 2 ? right : left;
		if (i != separate) {
			sql += branch;
		} else if (independent == IndependentInput::FILTERED_AGGREGATE) {
			sql += StringUtil::Replace(branch, " GROUP BY k", " WHERE k <> 3 GROUP BY k");
		} else {
			sql += "SELECT 91::BIGINT, 92::BIGINT, 93::BIGINT, 94::BIGINT";
			if (independent == IndependentInput::SCAN) {
				sql += " FROM a WHERE k=1";
			} else if (independent == IndependentInput::JOIN) {
				sql += " FROM a l JOIN a r ON l.k=r.k WHERE l.k=1";
			} else if (independent == IndependentInput::SET_SCAN) {
				sql += " FROM (SELECT k FROM a WHERE k=1 EXCEPT ALL SELECT k FROM a WHERE k=2) t";
			} else if (independent == IndependentInput::SET_OPERATION) {
				sql += " FROM (SELECT k,count(*) FROM a WHERE k=1 GROUP BY k EXCEPT ALL SELECT k,count(*) FROM a WHERE "
				       "k=2 GROUP BY k) t";
			} else if (independent == IndependentInput::GROUPED_CONSTANT) {
				sql += " FROM a GROUP BY k";
			} else if (independent == IndependentInput::HAVING) {
				sql += " FROM a GROUP BY k HAVING k=1";
			} else if (independent == IndependentInput::FULL_WIDTH) {
				sql += " FROM a GROUP BY k, k IS NULL, k IS NOT NULL, k=1";
			}
		}
	}
	return sql;
}

TEST_CASE("CBO resumes both shared aggregate layouts through bounded stages", "[cbo][cbo_memo][cbo_shared_resume]") {
	const auto width = GENERATE(2, 3);
	const auto input = width == 2 ? GENERATE(SharedInput::TABLE, SharedInput::PROJECTION, SharedInput::FILTER,
	                                         SharedInput::FILTER_MAP, SharedInput::AGGREGATE, SharedInput::NESTED)
	                              : SharedInput::TABLE;
	const idx_t extra = input == SharedInput::AGGREGATE ? 1 : 0;
	const string operation = extra ? GENERATE(" UNION ALL ", " EXCEPT ALL ", " INTERSECT ALL ") : " UNION ALL ";
	const idx_t branches = extra && operation == " UNION ALL " ? GENERATE(2, 3, 5) : 2;
	const idx_t separate = branches == 3 ? GENERATE(0, 1, 2, 3) : branches;
	const auto residual =
	    separate < branches
	        ? GENERATE(IndependentInput::FILTERED_AGGREGATE, IndependentInput::CONSTANT, IndependentInput::SCAN,
	                   IndependentInput::JOIN, IndependentInput::GROUPED_CONSTANT, IndependentInput::HAVING,
	                   IndependentInput::FULL_WIDTH, IndependentInput::SET_SCAN, IndependentInput::SET_OPERATION)
	        : IndependentInput::FILTERED_AGGREGATE;
	const bool mixed = residual != IndependentInput::FILTERED_AGGREGATE;
	const auto alias = input != SharedInput::TABLE ? (SharedInputLevels(input) | 1)
	                   : width == 3                ? GENERATE(0, 1, 2, 4, 7)
	                                               : GENERATE(0, 1);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a(k BIGINT)"));
	con.BeginTransaction();
	const auto branch =
	    input == SharedInput::TABLE ? SharedAggregateBranch(width, false) : SharedInputBranch(input, false);
	const auto right = input != SharedInput::TABLE ? SharedInputBranch(input, true)
	                   : width == 2                ? "SELECT count(*), k, k FROM a GROUP BY k"
	                                               : branch;
	idx_t generation = 0;
	idx_t indexes = 0;
	for (idx_t slice : {10000, 1, 7}) {
		CAPTURE(width, slice, alias, input, operation, branches, separate, residual);
		Parser parser(*con.context);
		parser.ParseQuery(SharedSetQuery(branch, operation, right, branches, separate, residual));
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		const auto source = memo.GetRepresentativeExpressionId(root);
		REQUIRE(memo.GetChildGroups(source).size() == branches);
		if (alias) {
			for (idx_t i = 0; i < branches; i++) {
				RotateSharedLayers(memo, memo.GetChildGroups(source)[i], *planner.binder,
				                   mixed && i == separate ? 1 : alias);
			}
		}
		constexpr idx_t count = 65;
		auto add_templates = [&](idx_t start) {
			for (idx_t i = 0; i < count; i++) {
				PhysicalExpressionDescriptor descriptor;
				descriptor.origin = source;
				descriptor.implementation = PhysicalOperatorId(start + i);
				descriptor.op = make_shared_ptr<TestPhysicalOperator>(descriptor.implementation);
				REQUIRE(memo.InsertPhysicalExpression(descriptor, memo.GetChildGroups(source)));
			}
		};
		// Physical templates must not consume the budget for an unchanged logical group.
		SearchBudget logical(*con.context, count);
		CHECK_FALSE(NativeCandidatePlan::CreateSharedAggregate(memo, source, logical, *planner.binder,
		                                                       SharedAggregateLayout::BRANCH_OUTPUT));
		REQUIRE(logical.IsExhausted());
		add_templates(0);
		SearchBudget partial(*con.context, count);
		CHECK_FALSE(NativeCandidatePlan::CreateSharedAggregate(memo, source, partial, *planner.binder,
		                                                       SharedAggregateLayout::BRANCH_OUTPUT));
		CHECK(partial.IsExhausted());
		CHECK(partial.GetConsumedWork() == logical.GetConsumedWork());
		CHECK(partial.GetConsumedWork(SearchWork::CONTEXT) == logical.GetConsumedWork(SearchWork::CONTEXT));
		CHECK(partial.GetConsumedWork(SearchWork::GENERATE) == logical.GetConsumedWork(SearchWork::GENERATE));
		Optimizer optimizer(*planner.binder, *con.context);
		NativeRuleRegistry registry;
		RegisterNativeCommonSubExpressionRules(registry);
		NativeRulePolicy policy;
		policy.disabled.insert(OptimizerType::COMMON_SUBEXPRESSIONS);
		SearchBudget budget(*con.context, 20000);
		NativeRuleSearch search(optimizer, memo, budget, registry, policy);
		const auto first = planner.binder->GenerateTableIndex();
		auto result = SchedulerResult::BUDGET_EXHAUSTED;
		for (idx_t i = 0; i < 4096 && result != SchedulerResult::COMPLETED; i++) {
			const auto before = budget.GetConsumedWork();
			SearchBudget::WorkScope scope(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			result = search.Explore(root);
			REQUIRE(budget.GetConsumedWork() - before <= slice);
			REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 1 + search.GetCandidateRecords().size());
		}
		const auto allocated = planner.binder->GenerateTableIndex().index - first.index - 1;
		CAPTURE(allocated, budget.GetConsumedWork(SearchWork::GENERATE), search.GetCandidateRecords().size());
		REQUIRE(result == SchedulerResult::COMPLETED);
		REQUIRE(search.GetCandidateRecords().size() == 2);
		if (!generation) {
			generation = budget.GetConsumedWork(SearchWork::GENERATE);
			indexes = allocated;
		}
		CHECK(generation == budget.GetConsumedWork(SearchWork::GENERATE));
		CHECK(indexes == allocated);
		add_templates(count);
		for (idx_t i = 0; i < 2; i++) {
			const auto layout = i ? SharedAggregateLayout::AGGREGATE_OUTPUT : SharedAggregateLayout::BRANCH_OUTPUT;
			SearchBudget duplicate(*con.context, 10000);
			CHECK_FALSE(NativeCandidatePlan::CreateSharedAggregate(memo, source, duplicate, *planner.binder, layout));
			CHECK_FALSE(duplicate.IsExhausted());
			CHECK(duplicate.GetConsumedWork(SearchWork::CONTEXT) == count);
			CHECK(duplicate.GetConsumedWork(SearchWork::GENERATE) == 2 + i);
			auto plan = memo.CopyRepresentativePlan(search.GetCandidateRecords()[i].insertion.expression);
			auto &cte = plan->Cast<LogicalMaterializedCTE>();
			CHECK(cte.column_count == ((i ? 2 : width + 1) + extra));
			REQUIRE(cte.children[1]->children.size() == branches);
			for (auto &consumer : cte.children[1]->children) {
				CHECK(consumer->types.size() == width + 1 + extra);
			}
		}
	}
	con.Rollback();
}

TEST_CASE("CBO common subplan rule replays fixed and adaptive aggregate plans in one Memo",
          "[cbo][cbo_memo][cbo_shared_certificate]") {
	const SharedAggregateInput inputs[] = {{100, 4, 1}, {1024, 4, 640},       {1024, 1024, 640},
	                                       {100, 4, 2}, {1024, 4, 640, true}, {1024, 1024, 640, true},
	                                       {100, 4, 3}};
	const auto [rows, groups, key_columns, constant] = inputs[GENERATE(0, 1, 2, 3, 4, 5, 6)];
	const bool reordered = key_columns == 2;
	const auto input = reordered ? GENERATE(SharedInput::TABLE, SharedInput::PROJECTION, SharedInput::FILTER,
	                                        SharedInput::FILTER_MAP, SharedInput::AGGREGATE, SharedInput::NESTED)
	                             : SharedInput::TABLE;
	const idx_t extra = input == SharedInput::AGGREGATE ? 1 : 0;
	const auto aliases = (reordered || key_columns == 3) ? GENERATE(0, 1, 2, 3) : 0;
	const bool keep_table = key_columns == 3 && aliases ? GENERATE(false, true) : false;
	const string operation =
	    extra && !aliases ? GENERATE(" UNION ALL ", " EXCEPT ALL ", " INTERSECT ALL ") : " UNION ALL ";
	const bool is_union = operation == " UNION ALL ";
	const idx_t branches = extra && is_union && !aliases ? GENERATE(2, 3, 5) : 2;
	const idx_t separate = branches == 3 ? GENERATE(0, 1, 2, 3) : branches;
	const auto residual =
	    separate < branches
	        ? GENERATE(IndependentInput::FILTERED_AGGREGATE, IndependentInput::CONSTANT, IndependentInput::SCAN,
	                   IndependentInput::JOIN, IndependentInput::GROUPED_CONSTANT, IndependentInput::HAVING,
	                   IndependentInput::FULL_WIDTH, IndependentInput::SET_SCAN, IndependentInput::SET_OPERATION)
	        : IndependentInput::FILTERED_AGGREGATE;
	const bool mixed = residual != IndependentInput::FILTERED_AGGREGATE;
	const bool swap_right = is_union ? reordered : GENERATE(false, true);
	const bool duplicates = !is_union && GENERATE(false, true);
	CAPTURE(aliases, keep_table, input, operation, swap_right, duplicates, branches, separate, residual);
	const bool adaptive = GENERATE(false, true);
	const auto policy = adaptive ? CTEExecutionPolicy::ADAPTIVE : CTEExecutionPolicy::MATERIALIZE;
	CAPTURE(rows, groups, key_columns, constant, adaptive);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE a AS SELECT i % " + to_string(groups) + " AS k FROM range(" +
	                          to_string(rows) + ") t(i)"));
	const string branch = input == SharedInput::TABLE ? SharedAggregateBranch(key_columns, constant)
	                                                  : SharedInputBranch(input, false, duplicates);
	const string right = input != SharedInput::TABLE ? SharedInputBranch(input, swap_right, duplicates)
	                     : reordered                 ? "SELECT count(*), k, k FROM a GROUP BY k"
	                                                 : branch;
	const string sql = SharedSetQuery(branch, operation, right, branches, separate, residual);
	auto independent = con.Prepare(sql);
	auto shared = con.Prepare(sql);
	const bool compact = !constant && key_columns > 1;
	auto narrow = compact ? con.Prepare(sql) : nullptr;
	vector<reference<PreparedStatement>> statements {*independent, *shared};
	if (narrow) {
		REQUIRE_FALSE(narrow->HasError());
		statements.emplace_back(*narrow);
	}
	REQUIRE_FALSE(independent->HasError());
	REQUIRE_FALSE(shared->HasError());
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		auto source = memo.GetRepresentativeExpressionId(root);
		for (idx_t i = 0; i < 2; i++) {
			if (aliases & (1 << i)) {
				const auto levels = input != SharedInput::TABLE ? SharedInputLevels(input)
				                    : key_columns == 3          ? (i == 0 ? 7 : 6)
				                                                : 1;
				RotateSharedLayers(memo, memo.GetChildGroups(source)[i], keep_table ? nullptr : planner.binder.get(),
				                   levels);
			}
		}
		Optimizer optimizer(*planner.binder, *con.context);
		NativeRuleRegistry registry;
		RegisterNativeCommonSubExpressionRules(registry);
		auto branch_rule = RuleId(registry.GetRuleCount() - 2);
		auto aggregate_rule = RuleId(registry.GetRuleCount() - 1);
		SearchBudget budget(*con.context, 300000);
		NativeRuleSearch rules(optimizer, memo, budget, registry);
		auto apply = [&](GroupExpressionId expression) {
			for (auto rule : {branch_rule, aggregate_rule}) {
				REQUIRE(rules.ApplyRule(expression, rule) == NativeRuleResult::COMPLETED);
			}
		};
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='common_subplan'"));
		apply(source);
		CHECK(rules.GetCandidateRecords().empty());
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers=''"));
		apply(source);
		REQUIRE(rules.GetCandidateRecords().size() == (compact ? 2 : 1));
		auto alternative = rules.GetCandidateRecords().front().insertion.expression;
		auto aggregate = rules.GetCandidateRecords().back().insertion.expression;
		auto shared_plan = memo.CopyRepresentativePlan(aggregate);
		auto &cte = shared_plan->Cast<LogicalMaterializedCTE>();
		auto &body = cte.children[1]->Cast<LogicalSetOperation>();
		CHECK(body.type == memo.GetOperatorSnapshot(source).GetOperator().type);
		CHECK(body.setop_all);
		REQUIRE(body.children.size() == branches);
		if (!is_union) {
			CHECK(body.comparison_types == vector<LogicalType>(4, LogicalType::BIGINT));
		}
		REQUIRE(cte.column_count == ((compact ? 2 : key_columns + 1) + extra));
		CHECK(cte.children[0]->types.size() == cte.column_count);
		if (compact) {
			CHECK(cte.children[0]->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);
			for (idx_t i = 0; i < branches; i++) {
				auto &consumer = body.children[i];
				if (i == separate) {
					auto body_id = memo.GetRepresentativeExpressionId(memo.GetChildGroups(aggregate)[1]);
					CHECK(memo.GetChildGroups(body_id)[i] == memo.GetChildGroups(source)[i]);
					continue;
				}
				REQUIRE(consumer->type == LogicalOperatorType::LOGICAL_PROJECTION);
				CHECK(consumer->types.size() == key_columns + 1 + extra);
				REQUIRE(consumer->children[0]->type == LogicalOperatorType::LOGICAL_CTE_REF);
				CHECK(consumer->children[0]->types.size() == 2 + extra);
			}
		}
		apply(source);
		apply(alternative);
		apply(aggregate);
		REQUIRE(rules.GetCandidateRecords().size() == (compact ? 2 : 1));
		REQUIRE(memo.GetLogicalGroupExpressions(root).size() == (compact ? 3 : 2));
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEngine engine(memo, statistics, budget, provider, false);
		auto selected = engine.Optimize(root, required);
		REQUIRE(selected.best);
		REQUIRE(selected.outcome == SearchOutcome::COMPLETED);
		if (reordered) {
			CHECK(selected.best->expression != source);
		} else {
			CHECK(selected.best->expression == (compact ? aggregate : (groups == rows ? source : alternative)));
		}
		auto &candidates = engine.GetOptimizationContext(selected.best->context).cost_contexts;
		for (auto &candidate : candidates) {
			if (candidate->expression != selected.best->expression && candidate->IsExecutable() &&
			    candidate->cost.feasible) {
				CHECK(selected.best->cost.total < candidate->cost.total);
			}
		}
		auto install = [&](PreparedStatement &statement, GroupExpressionId expression, PhysicalOperatorType type) {
			auto found = std::find_if(candidates.begin(), candidates.end(), [&](const auto &candidate) {
				return candidate->expression == expression && candidate->IsExecutable() && candidate->cost.feasible &&
				       (expression == source || candidate->input.cte_policy == policy);
			});
			REQUIRE(found != candidates.end());
			auto tree =
			    NativePlanSelection::ExtractPhysicalTree(memo, root, **found, provider, budget, *planner.binder);
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(statement.GetName()));
			owner.physical_plan = SealAndTranslate(*con.context, std::move(tree));
			owner.names = planner.names;
			owner.types = planner.types;
			owner.properties = planner.properties;
			REQUIRE(owner.physical_plan->Root().type == type);
		};
		install(*independent, source, is_union ? PhysicalOperatorType::UNION : PhysicalOperatorType::PROJECTION);
		install(*shared, alternative, PhysicalOperatorType::CTE);
		if (narrow) {
			install(*narrow, aggregate, PhysicalOperatorType::CTE);
		}
	}
	con.Commit();
	for (idx_t run = 0; run < 2; run++) {
		for (auto &statement : statements) {
			auto result = statement.get().Execute();
			REQUIRE_NO_FAIL(*result);
			// Swapping the right columns makes the two inputs disjoint.
			const bool keep_left = operation == " EXCEPT ALL " ? swap_right : !swap_right;
			const idx_t copies = is_union ? branches : idx_t(keep_left);
			const auto per_key = rows / groups;
			const idx_t extra_rows =
			    (residual == IndependentInput::GROUPED_CONSTANT || residual == IndependentInput::FULL_WIDTH) ? groups
			    : residual == IndependentInput::JOIN                                           ? per_key * per_key
			    : residual == IndependentInput::SCAN || residual == IndependentInput::SET_SCAN ? per_key
			                                                                                   : idx_t(mixed);
			const auto expected_rows =
			    mixed ? groups * (copies - 1) + extra_rows : groups * copies - idx_t(separate < branches);
			REQUIRE(result->Collection().Count() == expected_rows);
			if (&statement.get() != independent.get()) {
				auto &owner =
				    *ClientData::Get(*con.context).prepared_statements.at(Identifier(statement.get().GetName()));
				auto &cte = owner.physical_plan->Root().Cast<PhysicalCTE>();
				// Both consumers exhaust their input in this single-threaded graph.
				CHECK(cte.GetExecutionMode() == CTEExecutionMode::MATERIALIZED);
				REQUIRE(cte.working_table);
				CHECK(cte.working_table->Count() == groups);
			}
			REQUIRE(result->GetTypes().size() == key_columns + 1 + extra);
			auto values = result->Collection().GetRows();
			if (duplicates) {
				for (idx_t row = 0; row < expected_rows; row++) {
					for (idx_t col = 0; col < 4; col++) {
						CHECK(values.GetValue(col, row) == Value::BIGINT(col < 2 ? rows / groups : 0));
					}
				}
				continue;
			}
			idx_t independent_rows = 0;
			vector<idx_t> counts(groups, 0);
			vector<idx_t> reversed(groups, 0);
			for (idx_t row = 0; row < expected_rows; row++) {
				if (mixed && values.GetValue(0, row) == Value::BIGINT(91)) {
					for (idx_t col = 1; col < 4; col++) {
						CHECK(values.GetValue(col, row) == Value::BIGINT(91 + col));
					}
					independent_rows++;
					continue;
				}
				if (extra) {
					CHECK(values.GetValue(3, row) == Value::BIGINT(0));
				}
				const bool swapped = reordered && values.GetValue(0, row) == Value::BIGINT(rows / groups);
				auto key = values.GetValue(swapped ? 1 : 0, row);
				(swapped ? reversed : counts).at(key.GetValue<int64_t>())++;
				for (idx_t col = 2; col <= key_columns; col++) {
					if (values.GetValue(col, row) != (constant && col == 2 ? Value::INTEGER(42) : key)) {
						CAPTURE(col, row);
						FAIL("Shared aggregate key changed");
					}
				}
				CHECK(values.GetValue(swapped ? 0 : 1, row) == Value::BIGINT(rows / groups));
			}
			vector<idx_t> expected(groups, is_union && reordered ? (branches + 1) / 2 : copies);
			vector<idx_t> expected_reversed(groups, is_union && reordered ? branches / 2 : 0);
			CHECK(independent_rows == extra_rows);
			if (separate < branches) {
				auto &separate_counts = separate % 2 ? expected_reversed : expected;
				if (mixed) {
					for (auto &count : separate_counts) {
						count--;
					}
				} else {
					separate_counts.at(3)--;
				}
			}
			CHECK(counts == expected);
			CHECK(reversed == expected_reversed);
		}
	}
}

TEST_CASE("CBO chooses the shared aggregate chain by saved rows across layouts", "[cbo][cbo_shared_layout_rank]") {
	const idx_t rows = GENERATE(256, 512, 768);
	const bool first = GENERATE(false, true);
	const bool delayed = GENERATE(false, true);
	CAPTURE(rows, first, delayed);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a AS SELECT i%4 k FROM range(1024) t(i); "
	                          "CREATE TABLE b AS SELECT i%4 k FROM range(" +
	                          to_string(rows) + ") t(i)"));
	con.BeginTransaction();
	const string a = "SELECT k,count(*) FROM a GROUP BY k";
	const string b = "SELECT k,count(*) FROM b GROUP BY k";
	const string sep = " UNION ALL ";
	const string sql =
	    (first ? b + sep + a : a + sep + b) + sep + b + " HAVING k<3" + sep + a + sep + b + " HAVING k>1";
	const bool aggregate_first = rows * 2 > 1024 || (rows * 2 == 1024 && first);
	for (bool reverse : {false, true}) {
		idx_t work = 0;
		for (idx_t slice : {10000, 1, 7}) {
			CAPTURE(reverse, slice);
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(planner.plan));
			auto source = memo.GetRepresentativeExpressionId(root);
			const auto branches = memo.GetChildGroups(source);
			REQUIRE(branches.size() == 5);
			auto aggregate = [&](GroupId group) {
				return memo.GetChildGroups(memo.GetOriginalRepresentativeExpressionId(group))[0];
			};
			const auto direct = branches[first ? 1 : 0];
			const auto grouped = aggregate(branches[first ? 0 : 1]);
			Optimizer optimizer(*planner.binder, *con.context);
			NativeRuleRegistry registry;
			RegisterNativeCommonSubExpressionRules(registry);
			NativeRulePolicy policy;
			policy.disabled.insert(OptimizerType::COMMON_SUBEXPRESSIONS);
			SearchBudget budget(*con.context, 30000);
			NativeRuleSearch rules(optimizer, memo, budget, registry, policy);
			const auto whole = RuleId(registry.GetRuleCount() - 2);
			const auto inputs = RuleId(registry.GetRuleCount() - 1);
			REQUIRE(rules.ApplyRule(source, reverse ? inputs : whole) == NativeRuleResult::COMPLETED);
			const bool early_extension = delayed && reverse == aggregate_first;
			if (delayed) {
				REQUIRE(rules.GetCandidateRecords().size() == 1);
				auto outer = rules.GetCandidateRecords().front().insertion.expression;
				auto body = memo.GetOriginalRepresentativeExpressionId(memo.GetChildGroups(outer)[1]);
				REQUIRE(rules.ApplyRule(body, inputs) == NativeRuleResult::COMPLETED);
				CHECK(rules.GetCandidateRecords().size() == (early_extension ? 2 : 1));
			}
			REQUIRE(rules.ApplyRule(source, reverse ? whole : inputs) == NativeRuleResult::COMPLETED);
			REQUIRE(rules.GetCandidateRecords().size() == (early_extension ? 3 : 2));
			auto outcome = SchedulerResult::BUDGET_EXHAUSTED;
			for (idx_t i = 0; i < 30000 && outcome != SchedulerResult::COMPLETED; i++) {
				auto before = budget.GetConsumedWork();
				SearchBudget::WorkScope scope(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
				outcome = rules.Explore(root);
				REQUIRE(budget.GetConsumedWork() - before <= slice);
			}
			REQUIRE(outcome == SchedulerResult::COMPLETED);
			REQUIRE(rules.GetCandidateRecords().size() == 3);
			for (auto id : memo.GetLogicalGroupExpressions(root)) {
				if (id == source) {
					continue;
				}
				auto &cte = memo.GetChildGroups(id);
				REQUIRE((cte[0] == direct || cte[0] == grouped));
				const auto extend = cte[0] == (aggregate_first ? grouped : direct);
				auto members = memo.GetLogicalGroupExpressions(cte[1]);
				REQUIRE(members.size() == (extend ? 2 : 1));
				if (extend) {
					CHECK(memo.GetChildGroups(members[1])[0] == (aggregate_first ? aggregate(direct) : grouped));
				}
			}
			if (!work) {
				work = budget.GetConsumedWork(SearchWork::GENERATE);
			}
			CHECK(budget.GetConsumedWork(SearchWork::GENERATE) == work);
		}
	}
	con.Rollback();
}

TEST_CASE("CBO rechecks shared aggregate limits at publication", "[cbo][cbo_shared_publication]") {
	const bool parent = GENERATE(false, true);
	const bool fits = GENERATE(false, true);
	const bool compact = GENERATE(false, true);
	const string path = GENERATE("Memo", "Sink", "Search");
	const bool nested = GENERATE(false, true);
	CAPTURE(parent, fits, compact, path, nested);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a(k BIGINT); CREATE TABLE b(k BIGINT)"));
	con.BeginTransaction();
	const string branch = compact ? "SELECT k,count(*),k FROM a GROUP BY k" : "SELECT k,count(*) FROM a GROUP BY k";
	Parser parser(*con.context);
	const string other = compact ? "SELECT count(*),count(*),count(*) FROM a GROUP BY k" : branch;
	const string separate = compact ? "SELECT k,count(*),k FROM b GROUP BY k" : "SELECT k,count(*) FROM b GROUP BY k";
	parser.ParseQuery(branch + " UNION ALL " +
	                  (nested ? "(" + other + " EXCEPT ALL " + separate + ")" : other + " UNION ALL " + separate));
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	const idx_t initial = 10 + idx_t(nested);
	const idx_t nodes = (compact ? 6 : 4) + idx_t(nested);
	// The untouched third branch gains a level when shared consumers move under the CTE.
	Memo memo(parent ? 5 + idx_t(nested) + idx_t(fits) : 100, parent ? 100 : initial + nodes + idx_t(fits));
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto source = memo.GetRepresentativeExpressionId(root);
	REQUIRE(memo.GetExpressionCount() == initial);
	SearchBudget budget(*con.context, 50000);
	GroupId outer;
	auto occupy = [&]() {
		if (parent) {
			auto filter = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
			filter->children.push_back(memo.CopyRepresentativePlan(root));
			filter->ResolveOperatorTypes();
			auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(filter));
			outer = memo.InsertGroupExpression(std::move(captured.snapshot), {root}).group;
		} else {
			memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(1000)));
		}
		REQUIRE(memo.GetExpressionCount() == initial + 1);
		REQUIRE(memo.GetGroupCount() == initial + 1);
	};
	if (path == "Search") {
		Optimizer optimizer(*planner.binder, *con.context);
		NativeRuleRegistry registry;
		RegisterNativeCommonSubExpressionRules(registry);
		NativeRulePolicy policy;
		policy.disabled.insert(OptimizerType::COMMON_SUBEXPRESSIONS);
		NativeRuleSearch rules(optimizer, memo, budget, registry, policy);
		auto outcome = SchedulerResult::BUDGET_EXHAUSTED;
		bool suspended = false;
		for (idx_t i = 0; i < 50000 && outcome != SchedulerResult::COMPLETED; i++) {
			SearchBudget::WorkScope scope(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			outcome = rules.Explore(root);
			if (!suspended && budget.GetConsumedWork(SearchWork::INSERT) == nodes - 1) {
				REQUIRE(rules.GetCandidateRecords().empty());
				occupy();
				suspended = true;
			}
		}
		REQUIRE(suspended);
		REQUIRE(outcome == SchedulerResult::COMPLETED);
		CHECK(rules.GetCandidateRecords().size() == idx_t(fits));
	} else {
		auto layout = compact ? SharedAggregateLayout::AGGREGATE_OUTPUT : SharedAggregateLayout::BRANCH_OUTPUT;
		auto candidate = NativeCandidatePlan::CreateSharedAggregate(memo, source, budget, *planner.binder, layout);
		REQUIRE(candidate);
		REQUIRE(candidate->GetExpressionCount() == nodes);
		occupy();
		const auto revision = memo.GetRevision();
		const auto epoch = memo.GetLogicalPropertiesEpoch();
		if (path == "Memo") {
			idx_t calls = 0;
			auto result = memo.InsertEquivalentPlan(root, std::move(*candidate), {}, [&]() {
				calls++;
				return true;
			});
			CHECK(bool(result) == fits);
			CHECK(calls == (fits ? nodes : 0));
		} else {
			NativeCandidateSink sink(memo, budget);
			auto result = sink.InsertPlanCandidate(RuleId(0), source, root, std::move(*candidate));
			CHECK(bool(result) == fits);
			CHECK(sink.GetCandidateRecords().size() == idx_t(fits));
			CHECK_FALSE(budget.IsExhausted());
		}
		if (!fits) {
			CHECK(memo.GetRevision() == revision);
			CHECK(memo.GetLogicalPropertiesEpoch() == epoch);
		}
	}
	CHECK(memo.GetGroupCount() == initial + 1 + (fits ? nodes - 1 : 0));
	CHECK(memo.GetExpressionCount() == initial + 1 + (fits ? nodes : 0));
	CHECK(memo.GetLogicalGroupExpressions(root).size() == 1 + idx_t(fits));
	CHECK(memo.GetRepresentativeExpressionId(root) == source);
	REQUIRE(memo.CopyRepresentativePlan(parent ? outer : root) != nullptr);
	con.Rollback();
}

TEST_CASE("CBO keeps feasible shared aggregate prefixes at Memo limits", "[cbo][cbo_shared_limits]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE a AS SELECT i%4 k FROM range(4096) t(i); "
	                          "CREATE TABLE b AS SELECT i%4 k FROM range(1024) t(i); "
	                          "CREATE TABLE c AS SELECT i%4 k FROM range(256) t(i)"));
	const string a = "SELECT k,count(*) FROM a GROUP BY k";
	const string b = "SELECT k,count(*) FROM b GROUP BY k";
	const string c = "SELECT k,count(*) FROM c GROUP BY k";
	const string sep = " UNION ALL ";
	const auto sql = a + sep + b + sep + c + sep + a + sep + b + sep + c;
	con.BeginTransaction();
	auto check = [&](idx_t depth, idx_t nodes, idx_t levels, bool wrapped = false, bool filtered = false) {
		CAPTURE(depth, nodes, levels, wrapped, filtered);
		const idx_t initial = filtered ? 8 : 19 + idx_t(wrapped);
		const auto query = filtered ? a + sep + a + " HAVING k<2" : sql;
		idx_t work = 0;
		for (idx_t slice : {10000, 1}) {
			CAPTURE(slice);
			Parser parser(*con.context);
			parser.ParseQuery(wrapped ? "SELECT * FROM (" + query + ") t" : query);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			Memo memo(depth, nodes);
			auto root = memo.InsertLogicalPlan(std::move(planner.plan));
			auto target = wrapped ? memo.GetChildGroups(memo.GetRepresentativeExpressionId(root)).at(0) : root;
			auto source = memo.GetRepresentativeExpressionId(target);
			const auto branches = memo.GetChildGroups(source);
			REQUIRE(branches.size() == (filtered ? 2 : 6));
			REQUIRE(memo.GetExpressionCount() == initial);
			PhysicalExpressionDescriptor descriptor;
			descriptor.origin = source;
			descriptor.implementation = PhysicalOperatorId(1);
			descriptor.op = make_shared_ptr<TestPhysicalOperator>(descriptor.implementation);
			REQUIRE(memo.InsertPhysicalExpression(descriptor, branches));
			Optimizer optimizer(*planner.binder, *con.context);
			NativeRuleRegistry registry;
			RegisterNativeCommonSubExpressionRules(registry);
			NativeRulePolicy policy;
			policy.disabled.insert(OptimizerType::COMMON_SUBEXPRESSIONS);
			SearchBudget budget(*con.context, 500000);
			NativeRuleSearch rules(optimizer, memo, budget, registry, policy);
			auto outcome = SchedulerResult::BUDGET_EXHAUSTED;
			for (idx_t i = 0; i < 50000 && outcome != SchedulerResult::COMPLETED; i++) {
				auto before = budget.GetConsumedWork();
				SearchBudget::WorkScope scope(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
				outcome = rules.Explore(root);
				REQUIRE(budget.GetConsumedWork() - before <= slice);
			}
			REQUIRE(outcome == SchedulerResult::COMPLETED);
			auto &records = rules.GetCandidateRecords();
			REQUIRE(records.size() == levels);
			const idx_t added = levels ? (filtered ? 7 : 4) + (levels - 1) * 6 : 0;
			CHECK(memo.GetExpressionCount() == initial + 1 + added);
			REQUIRE(memo.CopyRepresentativePlan(root) != nullptr);
			CHECK(memo.GetChildGroups(source) == branches);
			auto group = target;
			for (idx_t i = 0; i < levels; i++) {
				auto alternatives = memo.GetLogicalGroupExpressions(group);
				REQUIRE(alternatives.size() == 2);
				group = memo.GetChildGroups(alternatives[1])[1];
			}
			CHECK(memo.GetLogicalGroupExpressions(group).size() == 1);
			if (work) {
				CHECK(budget.GetConsumedWork(SearchWork::GENERATE) == work);
			}
			work = budget.GetConsumedWork(SearchWork::GENERATE);
		}
	};
	check(100, 22, 0);
	check(100, 23, 1);
	check(100, 28, 1);
	check(100, 29, 2);
	check(100, 34, 2);
	check(100, 35, 3);
	check(4, 100, 0);
	check(5, 100, 1);
	check(6, 100, 3);
	check(5, 100, 0, true);
	check(6, 100, 1, true);
	check(7, 100, 3, true);
	check(5, 14, 0, false, true);
	check(5, 15, 1, false, true);
	con.Rollback();
}

TEST_CASE("CBO shares disjoint aggregate groups without extracting prior consumers", "[cbo][cbo_shared_combination]") {
	const bool prune = GENERATE(false, true);
	const auto filtered = GENERATE(0, 1, 3);
	const bool nested = !filtered && GENERATE(false, true);
	const bool same = nested && GENERATE(false, true);
	const bool across = !nested && GENERATE(false, true);
	const auto overlap = !filtered && !nested && !across ? GENERATE(0, 2, 3) : 0;
	CAPTURE(prune, filtered, nested, same, across, overlap);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE a AS SELECT i%4 k FROM range(4096) t(i); "
	                          "CREATE TABLE b AS SELECT i%4 k FROM range(1024) t(i); "
	                          "CREATE TABLE c AS SELECT i%4 k FROM range(256) t(i)"));
	const string a = "SELECT k,count(*) FROM a GROUP BY k";
	const string b = "SELECT k,count(*) FROM b GROUP BY k";
	const string c = "SELECT k,count(*) FROM c GROUP BY k";
	const string sep = " UNION ALL ";
	const string local = same ? a : "SELECT k,count(*) FROM a WHERE k>=0 GROUP BY k";
	const string middle =
	    nested ? "SELECT * FROM (" + local + " INTERSECT ALL " + local + ") t" : "SELECT 8::BIGINT,9::BIGINT";
	const string first_a = across ? "(" + a + " EXCEPT ALL SELECT 10::BIGINT,11::BIGINT)" : a;
	auto sql = b + sep + c + sep + first_a + sep + middle + sep + b + (filtered ? " HAVING k<2" : "") + sep + a +
	           (filtered == 3 ? " HAVING k<3" : "") + sep + c + (filtered == 3 ? " HAVING k=1" : "");
	if (overlap == 2) {
		sql = "(" + a + sep + b + sep + c + ") EXCEPT ALL (" + a + " INTERSECT ALL " + b + " INTERSECT ALL " + c + ")";
	} else if (overlap == 3) {
		sql = "(" + a + " EXCEPT ALL " + b + ")" + sep + "(" + b + " EXCEPT ALL " + c + ")" + sep + "(" + c +
		      " EXCEPT ALL " + a + ")";
	}
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	idx_t work = 0;
	double best_cost = 0;
	for (idx_t slice : {10000, 1, 7}) {
		CAPTURE(slice);
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		auto source = memo.GetRepresentativeExpressionId(root);
		const auto branches = memo.GetChildGroups(source);
		REQUIRE(branches.size() == (overlap ? idx_t(overlap) : 7));
		auto inputs_in_order = [&](const vector<GroupId> &inputs) {
			if (!overlap) {
				return inputs;
			}
			vector<GroupId> leaves;
			auto children = [&](GroupId group) -> const vector<GroupId> & {
				return memo.GetChildGroups(memo.GetOriginalRepresentativeExpressionId(group));
			};
			for (auto branch : inputs) {
				for (auto child : children(branch)) {
					auto id = memo.GetOriginalRepresentativeExpressionId(child);
					if (memo.GetOperatorSnapshot(id).GetOperator().type == LogicalOperatorType::LOGICAL_INTERSECT) {
						leaves.insert(leaves.end(), children(child).begin(), children(child).end());
					} else {
						leaves.push_back(child);
					}
				}
			}
			REQUIRE(leaves.size() == 6);
			return leaves;
		};
		const auto original = inputs_in_order(branches);
		Optimizer optimizer(*planner.binder, *con.context);
		NativeRuleRegistry registry;
		RegisterNativeCommonSubExpressionRules(registry);
		NativeRulePolicy policy;
		policy.disabled.insert(OptimizerType::COMMON_SUBEXPRESSIONS);
		SearchBudget budget(*con.context, 500000);
		NativeRuleSearch rules(optimizer, memo, budget, registry, policy);
		auto outcome = SchedulerResult::BUDGET_EXHAUSTED;
		for (idx_t i = 0; i < 50000 && outcome != SchedulerResult::COMPLETED; i++) {
			auto before = budget.GetConsumedWork();
			SearchBudget::WorkScope scope(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			outcome = rules.Explore(root);
			REQUIRE(budget.GetConsumedWork() - before <= slice);
		}
		REQUIRE(outcome == SchedulerResult::COMPLETED);
		auto &records = rules.GetCandidateRecords();
		REQUIRE(records.size() == (filtered == 1 || nested ? 4 : 3));
		auto group = root;
		set<TableIndex> ids;
		if (nested) {
			auto inner = memo.GetChildGroups(memo.GetOriginalRepresentativeExpressionId(branches[3])).at(0);
			auto alternatives = memo.GetLogicalGroupExpressions(inner);
			REQUIRE(alternatives.size() == 2);
			auto &cte = memo.GetOperatorSnapshot(alternatives[1]).GetOperator().Cast<LogicalMaterializedCTE>();
			CHECK(ids.insert(cte.table_index).second);
			CHECK(memo.GetChildGroups(alternatives[1])[0] == memo.GetChildGroups(alternatives[0])[0]);
		}
		vector<GroupId> previous = original;
		for (idx_t level = 0; level < 3; level++) {
			auto members = memo.GetLogicalGroupExpressions(group);
			REQUIRE(members.size() == (filtered == 1 && !level ? 3 : 2));
			auto id = members[1];
			auto &cte = memo.GetOperatorSnapshot(id).GetOperator().Cast<LogicalMaterializedCTE>();
			CHECK(ids.insert(cte.table_index).second);
			auto &inputs = memo.GetChildGroups(id);
			const idx_t flat[][2] = {{2, 5}, {0, 4}, {1, 6}};
			const idx_t binary[][2] = {{0, 3}, {1, 4}, {2, 5}};
			const idx_t ternary[][2] = {{0, 5}, {1, 2}, {3, 4}};
			const auto &positions = overlap == 2 ? binary[level] : overlap == 3 ? ternary[level] : flat[level];
			const auto first = positions[0];
			const auto second = positions[1];
			auto branch = original[first];
			if (across && !level) {
				branch = memo.GetChildGroups(memo.GetOriginalRepresentativeExpressionId(branch))[0];
			}
			const auto producer = (level || filtered == 3)
			                          ? memo.GetChildGroups(memo.GetOriginalRepresentativeExpressionId(branch))[0]
			                          : branch;
			CHECK(inputs[0] == producer);
			auto body = inputs_in_order(memo.GetChildGroups(memo.GetOriginalRepresentativeExpressionId(inputs[1])));
			REQUIRE(body.size() == original.size());
			idx_t replaced = 0;
			for (idx_t i = 0; i < body.size(); i++) {
				if (body[i] != previous[i]) {
					CHECK(previous[i] == original[i]);
					CHECK((i == first || i == second || (same && !level && i == 3)));
					replaced++;
				}
			}
			CHECK(replaced == (same && !level ? 3 : 2));
			if (same && !level) {
				const auto projection = memo.GetOriginalRepresentativeExpressionId(body[3]);
				const auto inner = memo.GetOriginalRepresentativeExpressionId(memo.GetChildGroups(projection).at(0));
				REQUIRE(memo.GetChildGroups(inner).size() == 2);
				for (auto input : memo.GetChildGroups(inner)) {
					const auto ref = memo.GetOriginalRepresentativeExpressionId(input);
					CHECK(memo.GetOperatorSnapshot(ref).GetOperator().Cast<LogicalCTERef>().cte_index ==
					      cte.table_index);
				}
			} else if (!overlap) {
				CHECK(body[3] == previous[3]);
			}
			previous = body;
			group = inputs[1];
		}
		CHECK(memo.GetLogicalGroupExpressions(group).size() == 1);
		if (work) {
			CHECK(budget.GetConsumedWork(SearchWork::GENERATE) == work);
			if (!nested || slice != 1) {
				continue;
			}
		}
		work = budget.GetConsumedWork(SearchWork::GENERATE);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider, slice == 1 ? !prune : prune);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		auto result = engine.Optimize(root, required);
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(result.best);
		auto &costs = engine.GetOptimizationContext(result.best->context).cost_contexts;
		shared_ptr<const CostContext> combined;
		bool independent = false;
		for (auto &cost : costs) {
			if (!cost->IsExecutable()) {
				continue;
			}
			independent |= cost->expression == source;
			auto node = cost;
			idx_t depth = 0;
			while (node->input.operation == CostOperation::CTE) {
				depth++;
				node = node->children[1];
			}
			if (depth == 3) {
				combined = cost;
			}
		}
		CHECK(independent);
		REQUIRE(combined);
		CHECK(result.best->cost.total <= combined->cost.total);
		if (nested) {
			if (slice == 1) {
				CHECK(result.best->cost.total == Approx(best_cost));
			}
			best_cost = result.best->cost.total;
			auto body = result.best;
			for (idx_t i = 0; i < 3; i++) {
				REQUIRE(body->input.operation == CostOperation::CTE);
				body = body->children[1];
			}
			REQUIRE(body->children.size() == 7);
			CHECK((body->children[3]->children.at(0)->input.operation == CostOperation::CTE) == !same);
			combined = result.best;
		}
		auto tree = NativePlanSelection::ExtractPhysicalTree(memo, root, *combined, provider, budget, *planner.binder);
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = SealAndTranslate(*con.context, std::move(tree));
		owner.properties = planner.properties;
		owner.properties.always_require_rebind = false;
	}
	con.Commit();
	std::multiset<pair<int64_t, int64_t>> expected;
	if (!nested && !overlap) {
		expected.emplace(8, 9);
	}
	for (int64_t key = 0; key < 4; key++) {
		if (nested) {
			expected.emplace(key, 1024);
		}
		for (idx_t copy = 0; copy < (overlap ? 1 : 2); copy++) {
			if (filtered != 3 || !copy || key < 3) {
				expected.emplace(key, 1024);
			}
			if (!filtered || !copy || key < 2) {
				expected.emplace(key, 256);
			}
			if (filtered != 3 || !copy || key == 1) {
				expected.emplace(key, 64);
			}
		}
	}
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	auto &fixed = owner.physical_plan->Root();
	idx_t collections = 0;
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		REQUIRE(&data.physical_plan->Root() == &fixed);
		collections++;
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		auto rows = result->Collection().GetRows();
		std::multiset<pair<int64_t, int64_t>> actual;
		for (idx_t i = 0; i < result->Collection().Count(); i++) {
			actual.emplace(rows.GetValue(0, i).GetValue<int64_t>(), rows.GetValue(1, i).GetValue<int64_t>());
		}
		CHECK(actual == expected);
	}
	config.get_result_collector = nullptr;
	CHECK(collections == 2);
}

TEST_CASE("CBO ranks aggregate outputs after a later consumer qualifies the group",
          "[cbo][cbo_shared_ranking][cbo_shared_consumer_filter]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a AS SELECT i%4 k FROM range(65536) t(i); "
	                          "CREATE TABLE b AS SELECT i%4 k FROM range(4) t(i); "
	                          "CREATE TABLE c AS SELECT i%4 k FROM range(1024) t(i)"));
	con.BeginTransaction();
	const string a = "SELECT k,count(*) FROM a GROUP BY k";
	const string b = "SELECT k,count(*) FROM b GROUP BY k";
	const string c = "SELECT k,count(*) FROM c GROUP BY k";
	const string sep = " UNION ALL ";
	const string sql =
	    a + sep + b + sep + c + sep + b + sep + a + sep + a + sep + b + " HAVING k=0" + sep + c + " HAVING k=1";
	idx_t work = 0;
	for (idx_t slice : {10000, 1, 7}) {
		CAPTURE(slice);
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		auto source = memo.GetRepresentativeExpressionId(root);
		const auto branches = memo.GetChildGroups(source);
		REQUIRE(branches.size() == 8);
		Optimizer optimizer(*planner.binder, *con.context);
		NativeRuleRegistry registry;
		RegisterNativeCommonSubExpressionRules(registry);
		NativeRulePolicy policy;
		policy.disabled.insert(OptimizerType::COMMON_SUBEXPRESSIONS);
		SearchBudget budget(*con.context, 30000);
		NativeRuleSearch rules(optimizer, memo, budget, registry, policy);
		auto outcome = SchedulerResult::BUDGET_EXHAUSTED;
		for (idx_t i = 0; i < 30000 && outcome != SchedulerResult::COMPLETED; i++) {
			auto before = budget.GetConsumedWork();
			SearchBudget::WorkScope scope(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			outcome = rules.Explore(root);
			REQUIRE(budget.GetConsumedWork() - before <= slice);
		}
		REQUIRE(outcome == SchedulerResult::COMPLETED);
		REQUIRE(rules.GetCandidateRecords().size() == 4);
		const auto b_aggregate = memo.GetChildGroups(memo.GetOriginalRepresentativeExpressionId(branches[1]))[0];
		const auto c_aggregate = memo.GetChildGroups(memo.GetOriginalRepresentativeExpressionId(branches[2]))[0];
		set<idx_t> producers;
		for (auto &record : rules.GetCandidateRecords()) {
			auto id = record.insertion.expression;
			auto &cte = memo.GetChildGroups(id);
			if (memo.GetExpressionGroup(id) != root) {
				CHECK((cte[0] == b_aggregate || cte[0] == c_aggregate));
				continue;
			}
			producers.insert(cte[0].index);
			CHECK(memo.GetOperatorSnapshot(id).GetOperator().Cast<LogicalMaterializedCTE>().column_count == 2);
			auto &body = memo.GetChildGroups(memo.GetOriginalRepresentativeExpressionId(cte[1]));
			REQUIRE(body.size() == branches.size());
			for (idx_t i = 0; i < branches.size(); i++) {
				const bool replaced = cte[0] == c_aggregate ? i == 2 || i == 7 : i == 0 || i == 4 || i == 5;
				CHECK((body[i] != branches[i]) == replaced);
			}
		}
		CHECK(producers == set<idx_t> {branches[0].index, c_aggregate.index});
		if (!work) {
			work = budget.GetConsumedWork(SearchWork::GENERATE);
		}
		CHECK(work == budget.GetConsumedWork(SearchWork::GENERATE));
	}
	con.Rollback();
}

template <class CELL>
static void CheckSharedConsumers(Connection &con, const string &sql, bool prune,
                                 const std::multiset<vector<CELL>> &expected, SharedAggregateLayout layout,
                                 const std::function<void(const Memo &, GroupExpressionId, GroupExpressionId)> &check,
                                 bool join_root = false) {
	auto independent = con.Prepare(sql);
	auto adaptive = con.Prepare(sql);
	auto materialized = con.Prepare(sql);
	con.BeginTransaction();
	idx_t work = 0;
	vector<idx_t> output_slots;
	for (idx_t slice : {10000, 1, 7}) {
		CAPTURE(slice);
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Memo memo;
		if (join_root) {
			REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
			auto join = std::move(planner.plan->children.at(0));
			// RIGHT joins can be normalized to LEFT. Replay the removed SELECT list's output permutation.
			if (output_slots.empty()) {
				const auto bindings = join->GetColumnBindings();
				for (const auto &expr : planner.plan->expressions) {
					const auto binding = expr->Cast<BoundColumnRefExpression>().Binding();
					auto found = std::find(bindings.begin(), bindings.end(), binding);
					REQUIRE(found != bindings.end());
					output_slots.push_back(idx_t(found - bindings.begin()));
				}
				REQUIRE(output_slots.size() == bindings.size());
			}
			planner.plan = std::move(join);
		}
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		auto source = memo.GetRepresentativeExpressionId(root);
		Optimizer optimizer(*planner.binder, *con.context);
		NativeRuleRegistry registry;
		RegisterNativeCommonSubExpressionRules(registry);
		NativeRulePolicy policy;
		policy.disabled.insert(OptimizerType::COMMON_SUBEXPRESSIONS);
		SearchBudget budget(*con.context, 300000);
		NativeRuleSearch rules(optimizer, memo, budget, registry, policy);
		auto outcome = SchedulerResult::BUDGET_EXHAUSTED;
		for (idx_t i = 0; i < 4096 && outcome != SchedulerResult::COMPLETED; i++) {
			auto before = budget.GetConsumedWork();
			SearchBudget::WorkScope scope(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			outcome = rules.Explore(root);
			REQUIRE(budget.GetConsumedWork() - before <= slice);
		}
		REQUIRE(outcome == SchedulerResult::COMPLETED);
		REQUIRE(rules.GetCandidateRecords().size() == 1);
		auto shared = rules.GetCandidateRecords().front().insertion.expression;
		check(memo, source, shared);
		SearchBudget duplicate(*con.context, 10000);
		CHECK_FALSE(NativeCandidatePlan::CreateSharedAggregate(memo, source, duplicate, *planner.binder, layout));
		CHECK_FALSE(duplicate.IsExhausted());
		if (work) {
			CHECK(budget.GetConsumedWork(SearchWork::GENERATE) == work);
			continue;
		}
		work = budget.GetConsumedWork(SearchWork::GENERATE);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider, prune);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		auto result = engine.Optimize(root, required);
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(result.best);
		auto &records = engine.GetOptimizationContext(result.best->context).cost_contexts;
		auto install = [&](PreparedStatement &statement, GroupExpressionId expression, CTEExecutionPolicy mode) {
			REQUIRE_FALSE(statement.HasError());
			for (auto &record : records) {
				if (record->expression != expression || !record->IsExecutable() ||
				    (expression == shared && record->input.cte_policy != mode)) {
					continue;
				}
				CHECK(result.best->cost.total <= record->cost.total);
				auto tree =
				    NativePlanSelection::ExtractPhysicalTree(memo, root, *record, provider, budget, *planner.binder);
				auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(statement.GetName()));
				owner.physical_plan = SealAndTranslate(*con.context, std::move(tree));
				owner.properties = planner.properties;
				owner.properties.always_require_rebind = false;
				return;
			}
			FAIL("Missing aggregate plan");
		};
		install(*independent, source, CTEExecutionPolicy::ADAPTIVE);
		install(*adaptive, shared, CTEExecutionPolicy::ADAPTIVE);
		install(*materialized, shared, CTEExecutionPolicy::MATERIALIZE);
	}
	con.Commit();
	auto &config = ClientConfig::GetConfig(*con.context);
	for (auto &statement : vector<reference<PreparedStatement>> {*independent, *adaptive, *materialized}) {
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(statement.get().GetName()));
		auto &fixed = owner.physical_plan->Root();
		idx_t collections = 0;
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			REQUIRE(&data.physical_plan->Root() == &fixed);
			collections++;
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		for (idx_t run = 0; run < 2; run++) {
			auto result = statement.get().Execute();
			REQUIRE_NO_FAIL(*result);
			auto rows = result->Collection().GetRows();
			std::multiset<vector<CELL>> actual;
			for (idx_t i = 0; i < result->Collection().Count(); i++) {
				vector<CELL> tuple;
				for (idx_t col = 0; col < result->GetTypes().size(); col++) {
					const auto value = rows.GetValue(join_root ? output_slots.at(col) : col, i);
					if constexpr (std::is_same<CELL, std::optional<int64_t>>::value) {
						if (value.IsNull()) {
							tuple.emplace_back(std::nullopt);
							continue;
						}
					}
					tuple.emplace_back(value.GetValue<int64_t>());
				}
				actual.insert(std::move(tuple));
			}
			CHECK(actual == expected);
		}
		config.get_result_collector = nullptr;
		CHECK(collections == 2);
	}
}

TEST_CASE("CBO keeps consumer expressions and filters above the shared aggregate",
          "[cbo][cbo_shared_consumer_filter]") {
	const bool prune = GENERATE(false, true);
	const auto variant = GENERATE(0, 1, 2, 3, 4, 5, 6, 7);
	const bool one_sided = variant == 2 || variant == 4;
	CAPTURE(prune, variant);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE a AS SELECT i%4 AS k FROM range(101) t(i)"));
	const string left = variant == 1
	                        ? "SELECT k,n,k FROM (SELECT count(*) n,k FROM a GROUP BY k HAVING k<>2) t WHERE n=25"
	                        : "SELECT k,count(*),k FROM a GROUP BY k HAVING k<>2 AND count(*)=25";
	string sql = one_sided ? "SELECT k,n,k FROM (SELECT k,count(*) AS n FROM a GROUP BY k) t WHERE n>25 "
	                         "UNION ALL SELECT n,k,n FROM (SELECT k,count(*) AS n FROM a GROUP BY k) u"
	                       : left + " UNION ALL SELECT count(*),k,k FROM a GROUP BY k HAVING k<2";
	if (variant == 3) {
		sql = "SELECT k,count(*) FROM a GROUP BY k HAVING count(*)=25 "
		      "UNION ALL SELECT count(*),k FROM a GROUP BY k HAVING k<2";
	} else if (variant == 4) {
		sql = "SELECT k,count(*) FROM a GROUP BY k HAVING k=0 UNION ALL SELECT count(*),k FROM a GROUP BY k";
	} else if (variant == 5) {
		sql = "SELECT k FROM a GROUP BY k HAVING count(*)=25 UNION ALL SELECT k FROM a GROUP BY k HAVING count(*)>25";
	} else if (variant == 6) {
		sql = "SELECT CASE WHEN k=1 THEN count(*) ELSE k END, k FROM a GROUP BY k HAVING k<>2 "
		      "UNION ALL SELECT count(*), CASE WHEN k=0 THEN count(*) ELSE k END FROM a GROUP BY k HAVING k<2";
	} else if (variant == 7) {
		sql = "SELECT x,n,x FROM (SELECT CASE WHEN a=1 THEN n ELSE a END x,n "
		      "FROM (SELECT count(*) n,k AS a FROM a GROUP BY k) t) s WHERE x>1 "
		      "UNION ALL SELECT k,n,n FROM (SELECT k,count(*) n FROM a GROUP BY k) u";
	}
	std::multiset<vector<int64_t>> expected {{1, 25, 1}, {3, 25, 3}, {26, 0, 0}, {25, 1, 1}};
	if (variant == 3) {
		expected = {{1, 25}, {2, 25}, {3, 25}, {26, 0}, {25, 1}};
	} else if (variant == 4) {
		expected = {{0, 26}, {26, 0}, {25, 1}, {25, 2}, {25, 3}};
	} else if (variant == 5) {
		expected = {{0}, {1}, {2}, {3}};
	} else if (variant == 6) {
		expected = {{0, 0}, {25, 1}, {3, 3}, {26, 26}, {25, 1}};
	} else if (variant == 7) {
		expected = {{25, 25, 25}, {2, 25, 2}, {3, 25, 3}, {0, 26, 26}, {1, 25, 25}, {2, 25, 25}, {3, 25, 25}};
	} else if (one_sided) {
		expected = {{0, 26, 0}, {26, 0, 26}, {25, 1, 25}, {25, 2, 25}, {25, 3, 25}};
	}
	CheckSharedConsumers(con, sql, prune, expected, SharedAggregateLayout::AGGREGATE_OUTPUT,
	                     [&](const Memo &memo, GroupExpressionId, GroupExpressionId shared) {
		                     auto plan = memo.CopyRepresentativePlan(shared);
		                     auto &cte = plan->Cast<LogicalMaterializedCTE>();
		                     CHECK(cte.column_count == 2);
		                     CHECK(cte.children[0]->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);
		                     REQUIRE(cte.children[1]->children.size() == 2);
		                     for (idx_t i = 0; i < 2; i++) {
			                     auto &branch = cte.children[1]->children[i];
			                     REQUIRE(branch->type == LogicalOperatorType::LOGICAL_PROJECTION);
			                     auto &input = branch->children[0];
			                     if (variant == 7 && !i) {
				                     REQUIRE(input->type == LogicalOperatorType::LOGICAL_FILTER);
				                     REQUIRE(input->children[0]->type == LogicalOperatorType::LOGICAL_PROJECTION);
				                     CHECK(input->children[0]->children[0]->type ==
				                           LogicalOperatorType::LOGICAL_CTE_REF);
			                     } else if ((one_sided || variant == 7) && i == 1) {
				                     CHECK(input->type == LogicalOperatorType::LOGICAL_CTE_REF);
			                     } else {
				                     REQUIRE(input->type == LogicalOperatorType::LOGICAL_FILTER);
				                     if (variant == 1 && i == 0) {
					                     CHECK(input->children[0]->type == LogicalOperatorType::LOGICAL_FILTER);
				                     }
			                     }
		                     }
	                     });
}

TEST_CASE("CBO only shares safe inputs at their common ancestor", "[cbo][cbo_shared_paths]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a(k BIGINT); CREATE TABLE b(k BIGINT)"));
	con.BeginTransaction();
	const string a = "SELECT k,count(*) FROM a GROUP BY k";
	const string b = "SELECT k,count(*) FROM b GROUP BY k";
	auto check = [&](const string &sql, bool expected, vector<idx_t> producer_path = {}, bool merged = false) {
		CAPTURE(sql);
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		auto source = memo.GetRepresentativeExpressionId(root);
		if (merged) {
			RotateSharedLayers(memo, memo.GetChildGroups(source).at(0), *planner.binder, 1);
		}
		SearchBudget budget(*con.context, 100000);
		auto plan = NativeCandidatePlan::CreateSharedAggregate(memo, source, budget, *planner.binder,
		                                                       SharedAggregateLayout::BRANCH_OUTPUT);
		REQUIRE(bool(plan) == expected);
		if (plan) {
			auto producer = root;
			for (auto slot : producer_path) {
				producer = memo.GetChildGroups(memo.GetOriginalRepresentativeExpressionId(producer)).at(slot);
			}
			auto inserted = memo.InsertEquivalentPlan(root, std::move(*plan));
			REQUIRE(inserted);
			CHECK(memo.GetChildGroups(inserted->expression)[0] == producer);
		}
		CHECK_FALSE(budget.IsExhausted());
	};
	check(a + " UNION ALL (" + b + " EXCEPT ALL " + a + ")", true, {0});
	check(a + " UNION ALL SELECT * FROM (" + a + " INTERSECT ALL " + a + ") t UNION ALL " + a, true, {0});
	check("SELECT n FROM (" + b + " EXCEPT ALL " + a + ") t(k,n) UNION ALL SELECT count(*) FROM a GROUP BY k", false);
	check("SELECT n FROM (" + b + " EXCEPT ALL " + a + ") t(k,n) UNION ALL SELECT n FROM (" + a +
	          " EXCEPT ALL SELECT 0::BIGINT,1::BIGINT) u(k,n)",
	      true, {0, 0, 1});
	check("SELECT n,k FROM (" + b + " EXCEPT ALL " + a + ") t(k,n) UNION ALL " + a, true, {0, 0, 1}, true);
	// The larger repeated group belongs to the inner UNION, even when it has a higher estimated saving.
	const auto inner = "(" + b + " UNION ALL " + b + " UNION ALL " + b + " UNION ALL " + a + ")";
	check(a + " UNION ALL " + inner, true, {0});
	check(inner + " EXCEPT ALL " + a, true, {0, 3});
	check("SELECT 1::BIGINT,2::BIGINT UNION ALL " + inner + " UNION ALL " + a, true, {1, 3});
	check(b + " UNION ALL (" + a + " EXCEPT ALL " + a + ")", false);
	check(a + " UNION ALL SELECT t.k,t.n FROM (" + b + " UNION ALL " + a +
	          ") t(k,n) JOIN b ON t.k=b.k AND random()>0.5",
	      false);
	check(a + " UNION ALL SELECT k,first(n) FROM (" + b + " UNION ALL " + a + ") t(k,n) GROUP BY k", false);
	check(a + " UNION ALL SELECT k,count(n) FILTER (WHERE random()>0.5) FROM (" + b + " UNION ALL " + a +
	          ") t(k,n) GROUP BY k",
	      false);
	check(a + " UNION ALL (" + b + " EXCEPT " + a + ")", false);
	check(a + " UNION ALL (" + b + " HAVING random()>0.5 EXCEPT ALL " + a + ")", false);
	check(a + " UNION ALL SELECT k,n FROM (" + b + " EXCEPT ALL " + a + ") t(k,n) WHERE random()>0.5", false);
	check(a + " UNION ALL SELECT k,CAST(random() AS BIGINT) FROM (" + b + " EXCEPT ALL " + a + ") t(k,n)", false);
	check(a + " UNION ALL SELECT k+1,n FROM (" + b + " EXCEPT ALL " + a + ") t(k,n)", false);
	check(a + " UNION ALL (" + b + " EXCEPT ALL SELECT k,count(k) FROM a GROUP BY k)", false);
	for (const string condition : {"t.k=b.k AND random()>0.5", "CAST(t.k AS TINYINT)=b.k"}) {
		Parser parser(*con.context);
		parser.ParseQuery(a + " UNION ALL SELECT t.k,t.n FROM (" + a + ") t(k,n) JOIN b ON " + condition);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, 10000);
		CHECK_FALSE(NativeCandidatePlan::CreateSharedAggregate(memo, memo.GetRepresentativeExpressionId(root), budget,
		                                                       *planner.binder,
		                                                       SharedAggregateLayout::AGGREGATE_OUTPUT));
		CHECK_FALSE(budget.IsExhausted());
	}
	con.Rollback();
}

TEST_CASE("CBO rejects unsupported join roots before publishing shared aggregates", "[cbo][cbo_shared_join_root]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a(k BIGINT); CREATE TABLE b(k BIGINT); CREATE TABLE c(k BIGINT)"));
	con.BeginTransaction();
	const string branch = "SELECT k,count(*) FROM a GROUP BY k";
	const string left = "(" + branch + " UNION ALL SELECT k,count(*) FROM b GROUP BY k) l(k,n)";
	const string right = "(SELECT k,count(*) FROM c GROUP BY k UNION ALL " + branch + ") r(k,n)";
	auto check = [&](const string &from, bool eligible) {
		CAPTURE(from);
		Parser parser(*con.context);
		parser.ParseQuery("SELECT * FROM " + from);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan->children.at(0)));
		auto source = memo.GetRepresentativeExpressionId(root);
		REQUIRE(memo.GetOperatorSnapshot(source).GetOperator().type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
		CHECK(MemoPattern::MatchesSharedRoot(memo, source) == eligible);
		Optimizer optimizer(*planner.binder, *con.context);
		NativeRuleRegistry registry;
		RegisterNativeCommonSubExpressionRules(registry);
		SearchBudget budget(*con.context, 10000);
		NativeRuleSearch search(optimizer, memo, budget, registry);
		auto version = memo.GetVersion();
		for (idx_t rule : {2, 3}) {
			REQUIRE(search.ApplyRule(source, RuleId(rule)) == NativeRuleResult::COMPLETED);
		}
		if (!eligible) {
			CHECK(search.GetRuleTriggers().empty());
			CHECK(budget.GetConsumedWork() == 0);
		}
		CHECK(search.GetCandidateRecords().empty());
		CHECK(memo.GetVersion() == version);
		CHECK_FALSE(budget.IsExhausted());
	};
	check("(SELECT k FROM (SELECT k FROM a) q) l JOIN (SELECT k FROM a) r ON l.k=r.k", false);
	check("(" + branch + " HAVING random() > 0.5) l JOIN (" + branch + ") r ON l.k=r.k", true);
	check("a l JOIN a r ON l.k=r.k", false);
	check(left + " JOIN a r ON l.k=r.k", false);
	check(left + " LEFT JOIN a r ON l.k=r.k", false);
	check(left + " JOIN " + right + " ON l.k+random()=r.k", true);
	check(left + " JOIN " + right + " ON sign(__internal_barrier(l.k))=sign(r.k)", true);
	check(left + " JOIN " + right + " ON CAST(l.k AS TINYINT)=r.k", true);
	con.Rollback();
}

TEST_CASE("CBO shared aggregates preserve uncorrelated MARK truth values",
          "[cbo][cbo_shared_join_root][cbo_shared_mark_root]") {
	const bool prune = GENERATE(false, true);
	const auto mode = GENERATE(0, 1, 2);
	const bool inequality = GENERATE(false, true);
	const bool tuple = !inequality && GENERATE(false, true);
	CAPTURE(prune, mode, inequality, tuple);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1;CREATE TABLE a(k BIGINT);INSERT INTO a VALUES (1),(1),(2),(NULL),(NULL)"));
	const string having = mode == 0 ? "count(*)>1" : mode == 1 ? "count(*)>1 AND k IS NOT NULL" : "count(*)>2";
	const auto sql = string("SELECT k,n,") + (tuple ? "(k,n) " : "k ") + (inequality ? "<> ANY" : "IN") +
	                 (tuple ? " (SELECT k,count(*)" : " (SELECT k") + " FROM a GROUP BY k HAVING " + having +
	                 ") AS matched FROM (SELECT k,count(*) n FROM a GROUP BY k) l";
	using Cell = std::optional<int64_t>;
	// (2, 1) cannot match (NULL, 2) because the second key is different.
	const Cell unmatched = mode == 0 && !tuple ? Cell() : Cell(0);
	const Cell matched = mode == 2 ? 0 : 1;
	const std::multiset<vector<Cell>> expected {{1, 2, inequality ? unmatched : matched},
	                                            {2, 1, inequality ? matched : unmatched},
	                                            {Cell(), 2, mode == 2 ? Cell(0) : Cell()}};
	CheckSharedConsumers(
	    con, sql, prune, expected, SharedAggregateLayout::AGGREGATE_OUTPUT,
	    [tuple](const Memo &memo, GroupExpressionId source, GroupExpressionId shared) {
		    auto body = memo.GetOriginalRepresentativeExpressionId(memo.GetChildGroups(shared)[1]);
		    const auto &before = memo.GetOperatorSnapshot(source);
		    const auto &after = memo.GetOperatorSnapshot(body);
		    const auto &join = after.GetOperator().Cast<LogicalComparisonJoin>();
		    REQUIRE(join.join_type == JoinType::MARK);
		    CHECK(join.conditions.size() == (tuple ? 2 : 1));
		    CHECK(join.mark_index == before.GetOperator().Cast<LogicalComparisonJoin>().mark_index);
		    auto correlated = before.CopyOperatorWithoutChildren();
		    auto &mark = correlated->Cast<LogicalComparisonJoin>();
		    mark.mark_types.push_back(LogicalType::BIGINT);
		    CHECK_FALSE(MemoPattern::MatchesSharedJoin(mark, 2));
		    mark.mark_types.clear();
		    mark.delim_flipped = true;
		    CHECK_FALSE(MemoPattern::MatchesSharedJoin(mark, 2));
		    mark.delim_flipped = false;
		    mark.conditions.clear();
		    CHECK_FALSE(MemoPattern::MatchesSharedJoin(mark, 2));
		    CHECK(after.GetOutputBindings() == before.GetOutputBindings());
		    CHECK(after.GetChildOutputBindings() == before.GetChildOutputBindings());
	    },
	    true);
}

TEST_CASE("CBO shared aggregates preserve unmatched and null-safe join rows", "[cbo][cbo_shared_join_root]") {
	const bool prune = GENERATE(false, true);
	const bool null_safe = GENERATE(false, true);
	const auto kind = GENERATE(JoinType::LEFT, JoinType::RIGHT, JoinType::OUTER, JoinType::SEMI, JoinType::ANTI);
	const string name = kind == JoinType::OUTER ? "FULL" : EnumUtil::ToString(kind);
	const bool keep_right = kind == JoinType::RIGHT && GENERATE(false, true);
	CAPTURE(prune, null_safe, name, keep_right);
	DuckDB db(nullptr);
	Connection con(db);
	if (keep_right) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='build_side_probe_side'"));
	}
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE a(k BIGINT); INSERT INTO a VALUES "
	                          "(0),(1),(1),(2),(2),(2),(NULL),(NULL),(NULL),(NULL)"));
	const string sql = "SELECT * FROM (SELECT k,count(*) n FROM a GROUP BY k HAVING k IS NULL OR k<>2) l " + name +
	                   " JOIN (SELECT count(*) n,k FROM a GROUP BY k HAVING k IS NULL OR k<>0) r ON l.k " +
	                   (null_safe ? "IS NOT DISTINCT FROM" : "=") + " r.k";
	using Cell = std::optional<int64_t>;
	const Cell nil;
	std::multiset<vector<Cell>> expected;
	if (kind == JoinType::SEMI) {
		expected.insert({1, 2});
		if (null_safe) {
			expected.insert({nil, 4});
		}
	} else if (kind == JoinType::ANTI) {
		expected.insert({0, 1});
		if (!null_safe) {
			expected.insert({nil, 4});
		}
	} else {
		expected.insert({1, 2, 2, 1});
		if (null_safe) {
			expected.insert({nil, 4, 4, nil});
		}
		if (IsLeftOuterJoin(kind)) {
			expected.insert({0, 1, nil, nil});
			if (!null_safe) {
				expected.insert({nil, 4, nil, nil});
			}
		}
		if (IsRightOuterJoin(kind)) {
			expected.insert({nil, nil, 3, 2});
			if (!null_safe) {
				expected.insert({nil, nil, 4, nil});
			}
		}
	}
	CheckSharedConsumers(
	    con, sql, prune, expected, SharedAggregateLayout::AGGREGATE_OUTPUT,
	    [&](const Memo &memo, GroupExpressionId source, GroupExpressionId shared) {
		    auto body = memo.GetOriginalRepresentativeExpressionId(memo.GetChildGroups(shared)[1]);
		    auto &before = memo.GetOperatorSnapshot(source);
		    auto &after = memo.GetOperatorSnapshot(body);
		    auto &join = after.GetOperator().Cast<LogicalComparisonJoin>();
		    CHECK(join.join_type == before.GetOperator().Cast<LogicalComparisonJoin>().join_type);
		    CHECK(join.join_type == (kind == JoinType::RIGHT && !keep_right ? JoinType::LEFT : kind));
		    REQUIRE(join.conditions.size() == 1);
		    CHECK(join.conditions[0].GetComparisonType() ==
		          (null_safe ? ExpressionType::COMPARE_NOT_DISTINCT_FROM : ExpressionType::COMPARE_EQUAL));
		    CHECK(before.GetChildOutputBindings() == after.GetChildOutputBindings());
		    CHECK(before.GetOutputBindings() == after.GetOutputBindings());
	    },
	    true);
}

TEST_CASE("CBO preserves separate HAVING and projection chains at shared join inputs", "[cbo][cbo_shared_join_root]") {
	const bool prune = GENERATE(false, true);
	const bool cross = GENERATE(false, true);
	CAPTURE(prune, cross);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE a AS SELECT i%4 k FROM range(10) t(i)"));
	const string sql =
	    "SELECT * FROM (SELECT k,count(*) n FROM a GROUP BY k HAVING count(*)>2) l " +
	    string(cross ? "CROSS JOIN " : "JOIN ") +
	    "(SELECT n,k,k AS copy FROM (SELECT k,count(*) n FROM a GROUP BY k HAVING k<>0) q WHERE n>=2) r" +
	    (cross ? "" : " ON l.k=r.copy");
	std::multiset<vector<int64_t>> expected;
	for (int64_t l = 0; l < 2; l++) {
		for (int64_t r = 1; r < 4; r++) {
			if (cross || l == r) {
				expected.insert({l, 3, r == 1 ? 3 : 2, r, r});
			}
		}
	}
	CheckSharedConsumers(
	    con, sql, prune, expected, SharedAggregateLayout::AGGREGATE_OUTPUT,
	    [&](const Memo &memo, GroupExpressionId source, GroupExpressionId shared) {
		    auto body = memo.GetOriginalRepresentativeExpressionId(memo.GetChildGroups(shared)[1]);
		    CHECK(memo.GetOperatorSnapshot(source).GetChildOutputBindings() ==
		          memo.GetOperatorSnapshot(body).GetChildOutputBindings());
		    for (idx_t side = 0; side < 2; side++) {
			    auto before = memo.GetChildGroups(source)[side];
			    REQUIRE(memo.IsOriginalProjectedAggregate(before));
			    auto after = memo.GetChildGroups(body)[side];
			    CHECK_FALSE(memo.IsOriginalProjectedAggregate(after));
			    CHECK(memo.GetOriginalOutputBindings(before) == memo.GetOriginalOutputBindings(after));
		    }
	    },
	    true);
}

TEST_CASE("CBO matches aggregate sharing at a join of projected and set inputs", "[cbo][cbo_shared_join_root]") {
	const bool prune = GENERATE(false, true);
	const bool cross = GENERATE(false, true);
	const bool left_set = GENERATE(false, true);
	const bool right_set = GENERATE(false, true);
	CAPTURE(prune, cross, left_set, right_set);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE a AS SELECT i%2 k FROM range(8) t(i); "
	                          "CREATE TABLE b AS SELECT 0::BIGINT k; CREATE TABLE c AS SELECT 1::BIGINT k"));
	const string a = "SELECT k,count(*) FROM a GROUP BY k";
	const string lhs = left_set ? a + " UNION ALL SELECT k,count(*) FROM b GROUP BY k" : a;
	const string rhs =
	    right_set ? "SELECT k,count(*) FROM c GROUP BY k UNION ALL " + a : "SELECT count(*),k FROM a GROUP BY k";
	const auto sql = "SELECT * FROM (" + lhs + ") l(k,n) " + (cross ? "CROSS JOIN " : "JOIN ") + "(" + rhs +
	                 (right_set ? ") r(k,n)" : ") r(n,k)") + (cross ? "" : " ON l.k=r.k");
	std::multiset<vector<int64_t>> expected;
	vector<vector<int64_t>> left_rows {{0, 4}, {1, 4}};
	auto right_rows = left_rows;
	if (left_set) {
		left_rows.push_back({0, 1});
	}
	if (right_set) {
		right_rows.push_back({1, 1});
	}
	for (const auto &left : left_rows) {
		for (const auto &right : right_rows) {
			if (cross || left[0] == right[0]) {
				expected.insert({left[0], left[1], right[!right_set], right[right_set]});
			}
		}
	}
	CheckSharedConsumers(
	    con, sql, prune, expected,
	    left_set && right_set ? SharedAggregateLayout::BRANCH_OUTPUT : SharedAggregateLayout::AGGREGATE_OUTPUT,
	    [&](const Memo &memo, GroupExpressionId source, GroupExpressionId shared) {
		    auto body = memo.GetOriginalRepresentativeExpressionId(memo.GetChildGroups(shared)[1]);
		    auto &before = memo.GetOperatorSnapshot(source);
		    auto &after = memo.GetOperatorSnapshot(body);
		    CHECK(before.GetOperator().type ==
		          (cross ? LogicalOperatorType::LOGICAL_CROSS_PRODUCT : LogicalOperatorType::LOGICAL_COMPARISON_JOIN));
		    CHECK(after.GetOperator().type == before.GetOperator().type);
		    CHECK(before.GetChildOutputBindings() == after.GetChildOutputBindings());
		    CHECK(before.GetOutputBindings() == after.GetOutputBindings());
		    for (idx_t i = 0; i < 2; i++) {
			    CHECK(memo.GetChildGroups(source)[i] != memo.GetChildGroups(body)[i]);
		    }
	    },
	    true);
}

TEST_CASE("CBO preserves join bindings when sharing projected and set inputs below a join",
          "[cbo][cbo_shared_join_path]") {
	const bool prune = GENERATE(false, true);
	const bool reverse = GENERATE(false, true);
	const bool cross = GENERATE(false, true);
	const bool direct = GENERATE(false, true);
	CAPTURE(prune, reverse, cross, direct);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; CREATE TABLE a AS SELECT i%4 k FROM range(100) t(i); "
	              "CREATE TABLE b AS SELECT i%3 k FROM range(76) t(i); CREATE TABLE c AS SELECT 0::BIGINT k"));
	const string a = "SELECT k,count(*) FROM a GROUP BY k";
	const string nested = direct ? "(SELECT count(*),k FROM a GROUP BY k HAVING k<>2) t(n,k)"
	                             : "(SELECT k,count(*) FROM b GROUP BY k UNION ALL " + a + ") t(k,n)";
	const string other = "c";
	const auto sql = a + " UNION ALL SELECT t.k,t.n FROM " + (reverse ? other : nested) +
	                 (cross ? " CROSS JOIN " : " JOIN ") + (reverse ? nested : other) + (cross ? "" : " ON t.k=c.k");
	std::multiset<vector<int64_t>> expected {{0, 25}, {1, 25}, {2, 25}, {3, 25}, {0, 25}};
	if (!direct) {
		expected.insert({0, 26});
	}
	if (cross) {
		expected.insert({{1, 25}, {3, 25}});
		if (!direct) {
			expected.insert({{1, 25}, {2, 25}, {2, 25}});
		}
	}
	CheckSharedConsumers(
	    con, sql, prune, expected,
	    direct ? SharedAggregateLayout::AGGREGATE_OUTPUT : SharedAggregateLayout::BRANCH_OUTPUT,
	    [&](const Memo &memo, GroupExpressionId source, GroupExpressionId shared) {
		    auto body = memo.GetOriginalRepresentativeExpressionId(memo.GetChildGroups(shared)[1]);
		    auto join = [&](GroupExpressionId root) {
			    auto projection = memo.GetOriginalRepresentativeExpressionId(memo.GetChildGroups(root).at(1));
			    return memo.GetOriginalRepresentativeExpressionId(memo.GetChildGroups(projection).at(0));
		    };
		    auto before = join(source);
		    auto after = join(body);
		    auto &snapshot = memo.GetOperatorSnapshot(after);
		    CHECK(snapshot.GetOperator().type ==
		          (cross ? LogicalOperatorType::LOGICAL_CROSS_PRODUCT : LogicalOperatorType::LOGICAL_COMPARISON_JOIN));
		    CHECK(snapshot.GetChildOutputBindings() == memo.GetOperatorSnapshot(before).GetChildOutputBindings());
		    CHECK(snapshot.GetOutputBindings() == memo.GetOperatorSnapshot(before).GetOutputBindings());
		    CHECK(memo.GetChildGroups(before).at(!reverse) == memo.GetChildGroups(after).at(!reverse));
		    CHECK(memo.GetChildGroups(before).at(reverse) != memo.GetChildGroups(after).at(reverse));
	    });
}

TEST_CASE("CBO shares a projected aggregate across a set and nested preserving join", "[cbo][cbo_shared_join_path]") {
	const bool prune = GENERATE(false, true);
	const string join = GENERATE("LEFT", "SEMI", "ANTI", "FULL");
	CAPTURE(prune, join);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE a AS SELECT i%3 k FROM range(9) t(i); "
	                          "CREATE TABLE b AS SELECT * FROM (VALUES (0::BIGINT),(0),(4)) t(k)"));
	const string a = "SELECT k,count(*) FROM a GROUP BY k";
	const auto sql =
	    a + " UNION ALL SELECT coalesce(t.k,-1),coalesce(t.n,0) FROM (" + a + ") t(k,n) " + join + " JOIN b ON t.k=b.k";
	std::multiset<vector<int64_t>> expected {{0, 3}, {1, 3}, {2, 3}};
	if (join != "ANTI") {
		expected.insert({0, 3});
	}
	if (join != "SEMI") {
		expected.insert({{1, 3}, {2, 3}});
	}
	if (join == "LEFT" || join == "FULL") {
		expected.insert({0, 3});
	}
	if (join == "FULL") {
		expected.insert({-1, 0});
	}
	CheckSharedConsumers(con, sql, prune, expected, SharedAggregateLayout::AGGREGATE_OUTPUT,
	                     [](const Memo &memo, GroupExpressionId source, GroupExpressionId shared) {
		                     const auto body =
		                         memo.GetOriginalRepresentativeExpressionId(memo.GetChildGroups(shared)[1]);
		                     CHECK(memo.IsOriginalSharingPath(memo.GetChildGroups(source)[1]));
		                     CHECK_FALSE(memo.IsOriginalSharingPath(memo.GetChildGroups(body)[1]));
	                     });
}

TEST_CASE("CBO preserves distinct set joins above a shared aggregate", "[cbo][cbo_shared_distinct_sets]") {
	const bool prune = GENERATE(false, true);
	const bool intersect = GENERATE(false, true);
	const bool first = GENERATE(false, true);
	const bool left = GENERATE(false, true);
	CAPTURE(left, prune, intersect, first);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE a(k BIGINT); INSERT INTO a VALUES (1),(1),(2),(NULL); "
	                          "CREATE TABLE b(k BIGINT,n BIGINT); INSERT INTO b VALUES "
	                          "(1,2),(1,2),(NULL,1),(NULL,1),(2,3),(2,3),(NULL,2),(NULL,2)"));
	const string branch = "SELECT k,count(*) FROM a GROUP BY k";
	const string other = "SELECT k,n FROM b";
	const auto nested =
	    "(" + (left ? branch : other) + (intersect ? " INTERSECT " : " EXCEPT ") + (left ? other : branch) + ")";
	const auto sql = first ? nested + " UNION ALL " + branch : branch + " UNION ALL " + nested;
	using Cell = std::optional<int64_t>;
	std::multiset<vector<Cell>> expected {{1, 2}, {2, 1}, {Cell(), 1}};
	if (intersect) {
		expected.insert({{1, 2}, {Cell(), 1}});
	} else if (left) {
		expected.insert({2, 1});
	} else {
		expected.insert({{2, 3}, {Cell(), 2}});
	}
	CheckSharedConsumers(
	    con, sql, prune, expected, SharedAggregateLayout::AGGREGATE_OUTPUT,
	    [&](const Memo &memo, GroupExpressionId source, GroupExpressionId shared) {
		    auto body = memo.GetOriginalRepresentativeExpressionId(memo.GetChildGroups(shared)[1]);
		    auto original = memo.GetChildGroups(source).at(idx_t(!first));
		    auto replacement = memo.GetChildGroups(body).at(idx_t(!first));
		    for (;;) {
			    auto before = memo.GetOriginalRepresentativeExpressionId(original);
			    auto after = memo.GetOriginalRepresentativeExpressionId(replacement);
			    const auto &op = memo.GetOperatorSnapshot(after).GetOperator();
			    REQUIRE(op.type == memo.GetOperatorSnapshot(before).GetOperator().type);
			    CHECK(memo.GetOriginalOutputBindings(original) == memo.GetOriginalOutputBindings(replacement));
			    if (op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
				    auto &join = op.Cast<LogicalComparisonJoin>();
				    REQUIRE(join.join_type == (intersect ? JoinType::SEMI : JoinType::ANTI));
				    REQUIRE(join.conditions.size() == 2);
				    for (auto &condition : join.conditions) {
					    CHECK(condition.GetComparisonType() == ExpressionType::COMPARE_NOT_DISTINCT_FROM);
				    }
				    break;
			    }
			    REQUIRE(memo.GetChildGroups(before).size() == 1);
			    REQUIRE(memo.GetChildGroups(after).size() == 1);
			    original = memo.GetChildGroups(before)[0];
			    replacement = memo.GetChildGroups(after)[0];
		    }
	    });
}

TEST_CASE("CBO preserves grouping above nested UNION during aggregate sharing", "[cbo][cbo_shared_union_distinct]") {
	const bool prune = GENERATE(false, true);
	const bool first = GENERATE(false, true);
	const auto shape = GENERATE(0, 1, 2);
	CAPTURE(prune, first, shape);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE a AS SELECT i%4 k FROM range(100) t(i); "
	                          "CREATE TABLE b AS SELECT i%3 k FROM range(76) t(i)"));
	const string a = "SELECT k,count(*) FROM a GROUP BY k";
	const string b = "SELECT k,count(*) FROM b GROUP BY k";
	std::multiset<vector<int64_t>> expected {{0, 25}, {1, 25}, {2, 25}, {3, 25}};
	string nested;
	if (shape == 0) {
		nested = "(" + b + " UNION " + a + ")";
		expected.insert({{0, 26}, {0, 25}, {1, 25}, {2, 25}, {3, 25}});
	} else {
		const string count = shape == 1 ? "count(DISTINCT n)" : "count(n) FILTER (WHERE n=25)";
		nested = "SELECT k," + count + " FROM (" + b + " UNION ALL " + a + ") t(k,n) GROUP BY k";
		if (shape == 1) {
			expected.insert({{0, 2}, {1, 1}, {2, 1}, {3, 1}});
		} else {
			expected.insert({{0, 1}, {1, 2}, {2, 2}, {3, 1}});
		}
	}
	const auto sql = first ? nested + " UNION ALL " + a : a + " UNION ALL " + nested;
	CheckSharedConsumers(con, sql, prune, expected, SharedAggregateLayout::BRANCH_OUTPUT,
	                     [&](const Memo &memo, GroupExpressionId source, GroupExpressionId shared) {
		                     auto body = memo.GetOriginalRepresentativeExpressionId(memo.GetChildGroups(shared)[1]);
		                     auto original = memo.GetChildGroups(source).at(idx_t(!first));
		                     auto replacement = memo.GetChildGroups(body).at(idx_t(!first));
		                     for (auto type : {LogicalOperatorType::LOGICAL_PROJECTION,
		                                       LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY,
		                                       LogicalOperatorType::LOGICAL_UNION}) {
			                     auto before = memo.GetOriginalRepresentativeExpressionId(original);
			                     auto after = memo.GetOriginalRepresentativeExpressionId(replacement);
			                     REQUIRE(memo.GetOperatorSnapshot(after).GetOperator().type == type);
			                     CHECK(memo.GetOriginalOutputBindings(original) ==
			                           memo.GetOriginalOutputBindings(replacement));
			                     original = memo.GetChildGroups(before).at(0);
			                     replacement = memo.GetChildGroups(after).at(0);
		                     }
		                     CHECK(original == replacement);
	                     });
}

TEST_CASE("CBO preserves filters between shared aggregate set operations", "[cbo][cbo_shared_filter_path]") {
	const bool prune = GENERATE(false, true);
	const bool first = GENERATE(false, true);
	CAPTURE(prune, first);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE a AS SELECT i%4 k FROM range(100) t(i); "
	                          "CREATE TABLE b AS SELECT i%3 k FROM range(76) t(i)"));
	const string a = "SELECT k,count(*) FROM a GROUP BY k";
	const string nested = "SELECT n,k FROM (SELECT k,count(*) FROM b GROUP BY k UNION ALL " + a + ") t(k,n) WHERE k<>1";
	const auto sql = first ? nested + " UNION ALL " + a : a + " UNION ALL " + nested;
	const std::multiset<vector<int64_t>> expected {{0, 25}, {1, 25}, {2, 25}, {3, 25}, {26, 0},
	                                               {25, 2}, {25, 0}, {25, 2}, {25, 3}};
	CheckSharedConsumers(
	    con, sql, prune, expected, SharedAggregateLayout::BRANCH_OUTPUT,
	    [&](const Memo &memo, GroupExpressionId source, GroupExpressionId shared) {
		    auto body = memo.GetOriginalRepresentativeExpressionId(memo.GetChildGroups(shared)[1]);
		    auto original = memo.GetChildGroups(source).at(idx_t(!first));
		    auto replacement = memo.GetChildGroups(body).at(idx_t(!first));
		    for (auto type : {LogicalOperatorType::LOGICAL_PROJECTION, LogicalOperatorType::LOGICAL_FILTER,
		                      LogicalOperatorType::LOGICAL_UNION}) {
			    auto before = memo.GetOriginalRepresentativeExpressionId(original);
			    auto after = memo.GetOriginalRepresentativeExpressionId(replacement);
			    REQUIRE(memo.GetOperatorSnapshot(after).GetOperator().type == type);
			    CHECK(memo.GetOriginalOutputBindings(original) == memo.GetOriginalOutputBindings(replacement));
			    original = memo.GetChildGroups(before).at(0);
			    replacement = memo.GetChildGroups(after).at(0);
		    }
		    CHECK(original == replacement);
	    });
}

TEST_CASE("CBO preserves nested ALL edges when sharing across branches", "[cbo][cbo_shared_paths]") {
	const bool prune = GENERATE(false, true);
	const bool nested_first = GENERATE(false, true);
	const bool filtered = GENERATE(false, true);
	const bool deeper = GENERATE(false, true);
	const bool extra = GENERATE(false, true);
	const auto projected = !extra ? GENERATE(0, 1, 2) : 0;
	CAPTURE(prune, nested_first, filtered, deeper, extra, projected);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE a AS SELECT i%4 k FROM range(100) t(i); "
	                          "CREATE TABLE b AS SELECT i%3 k FROM range(76) t(i)"));
	const string a = "SELECT k,count(*) FROM a GROUP BY k";
	const string b = "SELECT k,count(*) FROM b GROUP BY k";
	const string rhs = deeper ? "(" + a + " INTERSECT ALL SELECT k,count(*) FROM b WHERE k<>0 GROUP BY k)" : a;
	string nested = "(" + b + " EXCEPT ALL " + rhs + ")";
	if (projected) {
		nested = "SELECT n,k FROM " + nested + " t(k,n)";
		if (projected == 2) {
			nested = "SELECT CASE WHEN k=0 THEN 1 ELSE k END,n FROM (" + nested + ") u";
		}
	}
	const string outer = a + (filtered ? " HAVING k<>3" : "");
	const string prefix = extra ? "SELECT 8::BIGINT,9::BIGINT UNION ALL " : "";
	const string sql = prefix + (nested_first ? nested + " UNION ALL " + outer : outer + " UNION ALL " + nested);
	std::multiset<vector<int64_t>> expected {{0, 25}, {1, 25}, {2, 25}};
	expected.insert(projected == 2 ? vector<int64_t> {1, 26}
	                : projected    ? vector<int64_t> {26, 0}
	                               : vector<int64_t> {0, 26});
	if (extra) {
		expected.insert({8, 9});
	}
	if (!filtered) {
		expected.insert({3, 25});
	}
	const auto layout = filtered ? SharedAggregateLayout::AGGREGATE_OUTPUT : SharedAggregateLayout::BRANCH_OUTPUT;
	CheckSharedConsumers(
	    con, sql, prune, expected, layout, [&](const Memo &memo, GroupExpressionId source, GroupExpressionId shared) {
		    const idx_t position = idx_t(extra) + idx_t(!nested_first);
		    auto original = memo.GetChildGroups(source)[position];
		    auto body = memo.GetOriginalRepresentativeExpressionId(memo.GetChildGroups(shared)[1]);
		    if (extra) {
			    CHECK(memo.GetChildGroups(body)[0] == memo.GetChildGroups(source)[0]);
		    }
		    auto replacement = memo.GetChildGroups(body)[position];
		    for (int32_t layer = 0; layer < projected; layer++) {
			    auto before = memo.GetOriginalRepresentativeExpressionId(original);
			    auto after = memo.GetOriginalRepresentativeExpressionId(replacement);
			    REQUIRE(memo.GetOperatorSnapshot(after).GetOperator().type == LogicalOperatorType::LOGICAL_PROJECTION);
			    CHECK(memo.GetOriginalOutputBindings(original) == memo.GetOriginalOutputBindings(replacement));
			    original = memo.GetChildGroups(before).at(0);
			    replacement = memo.GetChildGroups(after).at(0);
		    }
		    for (idx_t depth = 0; depth <= idx_t(deeper); depth++) {
			    auto before = memo.GetOriginalRepresentativeExpressionId(original);
			    auto after = memo.GetOriginalRepresentativeExpressionId(replacement);
			    CHECK(memo.GetOperatorSnapshot(after).GetOperator().type ==
			          (depth ? LogicalOperatorType::LOGICAL_INTERSECT : LogicalOperatorType::LOGICAL_EXCEPT));
			    CHECK(memo.GetChildGroups(before)[depth] == memo.GetChildGroups(after)[depth]);
			    original = memo.GetChildGroups(before)[1 - depth];
			    replacement = memo.GetChildGroups(after)[1 - depth];
			    CHECK(original != replacement);
		    }
	    });
}

TEST_CASE("CBO common aggregate sharing competes with independent execution under pruning",
          "[cbo][cbo_memo][cbo_shared_certificate]") {
	const SharedAggregateInput inputs[] = {{4, 4, 1},         {100000, 4, 1},       {1024, 4, 640},
	                                       {1024, 1024, 640}, {1024, 4, 640, true}, {1024, 1024, 640, true},
	                                       {100, 4, 3}};
	const auto [rows, groups, key_columns, constant] = inputs[GENERATE(0, 1, 2, 3, 4, 5, 6)];
	CAPTURE(rows, groups, key_columns, constant);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE a AS SELECT i % " + to_string(groups) + " AS k FROM range(" +
	                          to_string(rows) + ") t(i)"));
	con.BeginTransaction();
	const string branch = SharedAggregateBranch(key_columns, constant);
	auto optimize = [&](bool enabled, bool pruning, idx_t quota, bool constrained = false) {
		REQUIRE_NO_FAIL(con.Query(enabled ? "RESET disabled_optimizers" : "SET disabled_optimizers='common_subplan'"));
		Parser parser(*con.context);
		parser.ParseQuery(branch + " UNION ALL " + branch);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CostBasedOptimizerOptions options;
		options.enable_pruning = pruning;
		options.optional_work_limit = quota;
		if (constrained) {
			options.environment.resources.memory_limit_bytes = 128 * 1024;
		}
		CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
		auto physical = optimizer.Optimize(std::move(planner.plan));
		auto &info = optimizer.GetInfo();
		REQUIRE(info.physical_built);
		CHECK(info.optional_work <= quota);
		CHECK((physical->Root().type == PhysicalOperatorType::UNION ||
		       physical->Root().type == PhysicalOperatorType::CTE));
		return info;
	};
	auto materialized = [](const CostBasedOptimizerInfo &info) {
		return std::count(info.implementations.begin(), info.implementations.end(),
		                  NativePhysicalImplementation::MATERIALIZED_CTE);
	};
	auto zero = optimize(true, true, 0);
	CHECK(materialized(zero) == 0);
	auto disabled = optimize(false, false, 300000);
	CHECK(materialized(disabled) == 0);
	auto full = optimize(true, false, 300000);
	auto pruned = optimize(true, true, 300000);
	CAPTURE(disabled.selected_cost, full.selected_cost, pruned.selected_cost);
	CHECK(full.logical_candidates > disabled.logical_candidates);
	CHECK(full.selected_cost <= disabled.selected_cost);
	CHECK(pruned.selected_cost == Approx(full.selected_cost));
	CHECK(materialized(pruned) == materialized(full));
	REQUIRE(full.outcome == SearchOutcome::COMPLETED);
	REQUIRE(pruned.outcome == SearchOutcome::COMPLETED);
	if (key_columns > 1) {
		const bool independent = constant && groups == rows;
		CHECK(materialized(full) == (independent ? 0 : 1));
		CHECK((full.selected_cost < disabled.selected_cost) == !independent);
		CHECK(full.logical_candidates == disabled.logical_candidates + (constant ? 1 : 2));
		con.Rollback();
		return;
	}
	CHECK(materialized(full) == 1);
	auto limited_disabled = optimize(false, false, 300000, true);
	auto limited = optimize(true, false, 300000, true);
	auto limited_pruned = optimize(true, true, 300000, true);
	CHECK(limited.logical_candidates > limited_disabled.logical_candidates);
	CHECK(materialized(limited) == 0);
	CHECK(materialized(limited_pruned) == 0);
	CHECK(limited.selected_cost == Approx(limited_disabled.selected_cost));
	CHECK(limited_pruned.selected_cost == Approx(limited.selected_cost));
	con.Rollback();
}

TEST_CASE("CBO ordinary Memo equivalence rejects a shared aggregate without scan coverage",
          "[cbo][cbo_memo][cbo_shared_occurrences]") {
	const bool second = GENERATE(false, true);
	CAPTURE(second);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE share_input AS SELECT i % 4 AS k FROM range(100) t(i)"));
	con.BeginTransaction();
	const string branch = "SELECT k, count(*) AS n FROM share_input GROUP BY k";
	Parser parser(*con.context);
	parser.ParseQuery(branch + " UNION ALL " + branch);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto original = memo.GetRepresentativeExpressionId(root);
	REQUIRE(memo.GetOperatorSnapshot(original).GetOperator().type == LogicalOperatorType::LOGICAL_UNION);
	const auto branches = memo.GetChildGroups(original);
	REQUIRE(branches.size() == 2);
	REQUIRE(branches[0] != branches[1]);
	auto producer = branches[second ? 1 : 0];
	auto source = memo.CopyRepresentativePlan(producer);
	const auto index = planner.binder->GenerateTableIndex();
	vector<unique_ptr<LogicalOperator>> refs;
	for (idx_t i = 0; i < 2; i++) {
		refs.push_back(make_uniq<LogicalCTERef>(planner.binder->GenerateTableIndex(), index, source->types,
		                                        vector<Identifier> {"k", "n"}));
	}
	auto consumers = make_uniq<LogicalSetOperation>(planner.binder->GenerateTableIndex(), 2, std::move(refs),
	                                                LogicalOperatorType::LOGICAL_UNION, true, false);
	auto shared = make_uniq<LogicalMaterializedCTE>("shared", index, 2, std::move(source), std::move(consumers),
	                                                CTEMaterialize::CTE_MATERIALIZE_ALWAYS);
	shared->ResolveOperatorTypes();
	REQUIRE(shared->types == memo.GetOperatorSnapshot(original).GetOperator().types);
	auto cte = NativeOperatorSnapshot::CaptureOperator(std::move(shared));
	auto query = NativeOperatorSnapshot::CaptureOperator(std::move(cte.children[1]));
	NativeCandidatePlan candidate;
	vector<NativeCandidateInput> inputs;
	for (auto &ref : query.children) {
		auto id = candidate.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(ref)).snapshot, {});
		inputs.push_back(NativeCandidateInput::NewExpression(id));
	}
	auto body = candidate.AddExpression(std::move(query.snapshot), std::move(inputs));
	candidate.AddExpression(std::move(cte.snapshot),
	                        {NativeCandidateInput::ExistingGroup(producer), NativeCandidateInput::NewExpression(body)});
	const auto groups = memo.GetGroupCount();
	const auto expressions = memo.GetExpressionCount();
	const auto version = memo.GetVersion();
	const auto members = memo.GetLogicalGroupExpressions(root);
	REQUIRE_THROWS_WITH(memo.InsertEquivalentPlan(root, std::move(candidate)),
	                    Catch::Contains("evaluation occurrences"));
	CHECK(memo.GetGroupCount() == groups);
	CHECK(memo.GetExpressionCount() == expressions);
	CHECK(memo.GetVersion() == version);
	CHECK(memo.GetLogicalGroupExpressions(root) == members);
	CHECK(memo.GetChildGroups(original) == branches);
	CHECK(memo.ResolveGroup(branches[0]) != memo.ResolveGroup(branches[1]));
	con.Rollback();
}

TEST_CASE("CBO Memo composes output mappings through multiple unions", "[cbo]") {
	auto pair = [](idx_t table, int32_t a, int32_t b) {
		auto node = MemoConstant(table, a);
		node->expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(b)));
		return node;
	};
	Memo memo;
	auto a = memo.InsertLogicalPlan(pair(1, 10, 20));
	auto b = memo.InsertLogicalPlan(pair(2, 20, 10));
	auto c = memo.InsertLogicalPlan(pair(3, 10, 20));
	memo.MergeGroups(a, b, {1, 0});
	memo.MergeGroups(c, a);
	REQUIRE(memo.ResolveGroup(b) == c);
	REQUIRE(memo.GetOutputSlotMapping(b) == vector<idx_t> {1, 0});
	REQUIRE(memo.GetOutputBindings(b) == vector<ColumnBinding> {ColumnBinding(TableIndex(3), ProjectionIndex(0)),
	                                                            ColumnBinding(TableIndex(3), ProjectionIndex(1))});
}

TEST_CASE("CBO Memo refuses opaque mutable scan state", "[cbo]") {
	Memo memo;
	auto source = MemoScan(1);
	source->Cast<LogicalGet>().bind_info = make_shared_ptr<TableFunctionInfo>();
	REQUIRE_THROWS(memo.InsertLogicalPlan(std::move(source)));
	REQUIRE(memo.GetGroupCount() == 0);
}

TEST_CASE("CBO Memo preserves independent volatile evaluation occurrences", "[cbo]") {
	DuckDB db;
	Connection connection(db);
	connection.BeginTransaction();
	Parser parser(*connection.context);
	parser.ParseQuery("SELECT random()");
	Planner planner(*connection.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
	REQUIRE(planner.plan->expressions[0]->IsVolatile());
	auto &original = planner.plan->Cast<LogicalProjection>();
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(original.expressions[0]->Copy());
	auto repeated = make_uniq<LogicalProjection>(original.table_index, std::move(expressions));
	repeated->children.push_back(
	    make_uniq<LogicalDummyScan>(original.children[0]->Cast<LogicalDummyScan>().table_index));
	Memo memo;
	auto a = memo.InsertLogicalPlan(std::move(planner.plan));
	auto b = memo.InsertLogicalPlan(std::move(repeated));
	REQUIRE(a != b);
	REQUIRE_THROWS(memo.MergeGroups(a, b));
	connection.Rollback();
}

TEST_CASE("CBO Memo merge mappings use the argument groups original slots", "[cbo]") {
	auto pair = [](idx_t table, int32_t first, int32_t second) {
		auto node = MemoConstant(table, first);
		node->expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(second)));
		return node;
	};
	Memo memo;
	auto a = memo.InsertLogicalPlan(pair(1, 10, 20));
	auto b = memo.InsertLogicalPlan(pair(2, 20, 10));
	auto c = memo.InsertLogicalPlan(pair(3, 20, 10));
	memo.MergeGroups(a, b, {1, 0});
	memo.MergeGroups(b, c, {0, 1});
	REQUIRE(memo.GetOutputSlotMapping(c) == vector<idx_t> {1, 0});
	REQUIRE_NOTHROW(memo.MergeGroups(a, b, {1, 0}));
}

TEST_CASE("CBO Memo congruence preserves a nonrepresentative expression layout", "[cbo]") {
	auto projection = [](idx_t table, idx_t input, int32_t first, int32_t second) {
		vector<unique_ptr<Expression>> expressions;
		expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(first)));
		expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(second)));
		auto node = make_uniq<LogicalProjection>(TableIndex(table), std::move(expressions));
		node->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(input)));
		return node;
	};
	Memo memo;
	auto a = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(10)));
	auto b = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(11)));
	auto p = memo.InsertLogicalPlan(projection(1, 10, 10, 20));
	auto q = memo.InsertLogicalPlan(projection(1, 11, 10, 20));
	auto x = memo.InsertLogicalPlan(projection(2, 11, 20, 10));
	memo.MergeGroups(x, q, {1, 0});
	memo.MergeGroups(a, b);
	REQUIRE(memo.ResolveGroup(p) == memo.ResolveGroup(q));
	REQUIRE(memo.ResolveGroup(q) == memo.ResolveGroup(x));
	REQUIRE(memo.GetOutputSlotMapping(p) == memo.GetOutputSlotMapping(q));
	auto reversed = memo.GetOutputSlotMapping(p);
	std::reverse(reversed.begin(), reversed.end());
	REQUIRE(memo.GetOutputSlotMapping(x) == reversed);
}

TEST_CASE("CBO Memo explicitly rejects table-in-out scan payloads", "[cbo]") {
	Memo memo;
	auto source = MemoScan(5);
	auto &get = source->Cast<LogicalGet>();
	get.input_table_types = {LogicalType::INTEGER};
	get.input_table_names = {"input"};
	get.projected_input = {0};
	get.children.push_back(MemoConstant(1, 42));
	REQUIRE_THROWS_WITH(memo.InsertLogicalPlan(std::move(source)), Catch::Matchers::Contains("table-in-out"));
	REQUIRE(memo.GetGroupCount() == 0);
}

TEST_CASE("CBO Memo bounds occurrence traversal on a shared pure DAG", "[cbo]") {
	Memo memo(100, 64);
	auto child = memo.InsertLogicalPlan(MemoConstant(1, 42));
	for (idx_t layer = 0; layer < 8; layer++) {
		auto node = make_uniq<LogicalComparisonJoin>(JoinType::SEMI);
		node->children.push_back(MemoConstant(1, 42));
		node->children.push_back(MemoConstant(1, 42));
		node->ResolveOperatorTypes();
		auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(node));
		child = memo.InsertGroupExpression(std::move(captured.snapshot), {child, child}).group;
	}
	auto other = memo.InsertLogicalPlan(MemoConstant(2, 42));
	REQUIRE_THROWS_WITH(memo.MergeGroups(child, other), Catch::Matchers::Contains("occurrence traversal limit"));
	REQUIRE(memo.ResolveGroup(child) != memo.ResolveGroup(other));
}

TEST_CASE("CBO Memo owns native payloads beyond the search session", "[cbo]") {
	DuckDB db;
	Connection connection(db);
	REQUIRE_NO_FAIL(connection.Query("CREATE TABLE memo_values(i INTEGER, s VARCHAR)"));
	REQUIRE_NO_FAIL(connection.Query("INSERT INTO memo_values VALUES (1,'a'),(2,'b'),(2,'c'),(NULL,'n')"));
	OptimizerExtension extension;
	auto info = make_shared_ptr<MemoRoundTripInfo>();
	extension.optimizer_info = info;
	extension.pre_optimize_function = [](OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
		Memo memo;
		SearchBudget budget(input.context, 0);
		plan = memo.ExtractLogicalPlan(memo.InsertLogicalPlan(std::move(plan)), input.optimizer.binder, budget);
		auto &info = static_cast<MemoRoundTripInfo &>(*input.info);
		info.calls++;
		info.groups += memo.GetGroupCount();
	};
	OptimizerExtension::Register(DBConfig::GetConfig(*connection.context), std::move(extension));
	for (idx_t repeat = 0; repeat < 3; repeat++) {
		auto filtered = connection.Query("SELECT i AS kept_i, s AS kept_s FROM memo_values WHERE s='b'");
		REQUIRE_NO_FAIL(*filtered);
		REQUIRE(filtered->GetNames() == vector<Identifier> {"kept_i", "kept_s"});
		REQUIRE(CHECK_COLUMN(filtered, 0, {2}));
		REQUIRE(CHECK_COLUMN(filtered, 1, {"b"}));
		auto joined = connection.Query("SELECT a.i,b.i FROM memo_values a JOIN memo_values b ON a.i<b.i "
		                               "WHERE a.s='a' AND b.s='b'");
		REQUIRE_NO_FAIL(*joined);
		REQUIRE(CHECK_COLUMN(joined, 0, {1}));
		REQUIRE(CHECK_COLUMN(joined, 1, {2}));
		auto nested = connection.Query("SELECT {'v':[7,NULL]} AS nested");
		REQUIRE_NO_FAIL(*nested);
		REQUIRE(nested->Collection().GetValue(0, 0) ==
		        Value::STRUCT(
		            {{"v", Value::LIST(LogicalType::INTEGER, {Value::INTEGER(7), Value(LogicalType::INTEGER)})}}));
	}
	REQUIRE(info->calls == 9);
	REQUIRE(info->groups > 0);
}

namespace {
unique_ptr<LogicalOperator> MemoGroupingPlan() {
	auto aggregate = make_uniq<LogicalAggregate>(TableIndex(10), TableIndex(11), vector<unique_ptr<Expression>> {});
	aggregate->groups.push_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0))));
	aggregate->grouping_sets.push_back({ProjectionIndex(0)});
	aggregate->children.push_back(MemoConstant(1, 42));
	aggregate->ResolveOperatorTypes();
	return std::move(aggregate);
}

unique_ptr<LogicalOperator> MemoOrderedPlan(OrderType direction = OrderType::ASCENDING,
                                            OrderByNullType null_order = OrderByNullType::NULLS_LAST) {
	vector<BoundOrderByNode> orders;
	orders.emplace_back(
	    direction, null_order,
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0))));
	auto order = make_uniq<LogicalOrder>(std::move(orders));
	order->children.push_back(MemoConstant(1, 42));
	order->ResolveOperatorTypes();
	return std::move(order);
}

unique_ptr<LogicalOperator> MemoLimitedPlan(idx_t count, idx_t offset) {
	auto limit = make_uniq<LogicalLimit>(BoundLimitNode::ConstantValue(count), BoundLimitNode::ConstantValue(offset));
	limit->unpruned_offset = offset + 7;
	limit->children.push_back(MemoOrderedPlan());
	limit->ResolveOperatorTypes();
	return std::move(limit);
}
} // namespace

TEST_CASE("CBO aggregate snapshots preserve grouping semantics and ownership", "[cbo][cbo_traits]") {
	Memo memo;
	auto original = MemoGroupingPlan();
	auto &aggregate = original->Cast<LogicalAggregate>();
	aggregate.groupings_index = TableIndex(12);
	aggregate.grouping_functions.push_back({ProjectionIndex(0)});
	aggregate.preserve_input_order = true;
	aggregate.ResolveOperatorTypes();
	auto group = memo.InsertLogicalPlan(std::move(original));
	auto copy = memo.CopyRepresentativePlan(group);
	auto &restored = copy->Cast<LogicalAggregate>();
	REQUIRE(restored.group_index == TableIndex(10));
	REQUIRE(restored.aggregate_index == TableIndex(11));
	REQUIRE(restored.groupings_index == TableIndex(12));
	REQUIRE(restored.grouping_sets.size() == 1);
	REQUIRE(restored.grouping_functions[0][0] == ProjectionIndex(0));
	REQUIRE(restored.preserve_input_order);
	restored.groups.clear();
	REQUIRE(memo.CopyRepresentativePlan(group)->Cast<LogicalAggregate>().groups.size() == 1);
	auto a = memo.InsertLogicalPlan(MemoGroupingPlan());
	REQUIRE(a == memo.InsertLogicalPlan(MemoGroupingPlan()));
	auto other = MemoGroupingPlan();
	other->Cast<LogicalAggregate>().preserve_input_order = true;
	REQUIRE(a != memo.InsertLogicalPlan(std::move(other)));
	other = MemoGroupingPlan();
	other->Cast<LogicalAggregate>().grouping_sets.push_back({});
	REQUIRE(a != memo.InsertLogicalPlan(std::move(other)));
}

TEST_CASE("CBO order and limit snapshots distinguish all modifiers", "[cbo][cbo_traits]") {
	Memo memo;
	auto ascending = memo.InsertLogicalPlan(MemoOrderedPlan());
	REQUIRE(ascending == memo.InsertLogicalPlan(MemoOrderedPlan()));
	REQUIRE(ascending != memo.InsertLogicalPlan(MemoOrderedPlan(OrderType::DESCENDING)));
	REQUIRE(ascending != memo.InsertLogicalPlan(MemoOrderedPlan(OrderType::ASCENDING, OrderByNullType::NULLS_FIRST)));
	auto limited = memo.InsertLogicalPlan(MemoLimitedPlan(3, 2));
	REQUIRE(limited == memo.InsertLogicalPlan(MemoLimitedPlan(3, 2)));
	REQUIRE(limited != memo.InsertLogicalPlan(MemoLimitedPlan(4, 2)));
	REQUIRE(limited != memo.InsertLogicalPlan(MemoLimitedPlan(3, 1)));
	auto restored = memo.CopyRepresentativePlan(limited);
	REQUIRE(restored->Cast<LogicalLimit>().limit_val.GetConstantValue() == 3);
	REQUIRE(restored->Cast<LogicalLimit>().offset_val.GetConstantValue() == 2);
	REQUIRE(restored->Cast<LogicalLimit>().unpruned_offset.GetIndex() == 9);
	REQUIRE(restored->children[0]->Cast<LogicalOrder>().orders[0].null_order == OrderByNullType::NULLS_LAST);
}

TEST_CASE("CBO aggregate order and limit round trips retain SQL results", "[cbo][cbo_traits]") {
	DuckDB db(nullptr);
	Connection connection(db);
	REQUIRE_NO_FAIL(connection.Query("CREATE TABLE memo_groups(i INTEGER, s VARCHAR)"));
	REQUIRE_NO_FAIL(connection.Query("INSERT INTO memo_groups VALUES (1,'a'),(1,'a'),(NULL,'z'),(2,NULL)"));
	vector<string> queries {
	    "SELECT i,sum(i),count(*) FROM memo_groups GROUP BY i ORDER BY i NULLS LAST LIMIT 2 OFFSET 1",
	    "SELECT s COLLATE nocase,count(*) FROM memo_groups GROUP BY s COLLATE nocase ORDER BY 1 NULLS LAST",
	    "SELECT i,count(*) FROM memo_groups GROUP BY GROUPING SETS ((i),()) ORDER BY 1 NULLS FIRST,2",
	    "SELECT sum(i) FILTER (WHERE s='a'),count(DISTINCT s) FROM memo_groups"};
	vector<unique_ptr<QueryResult>> expected;
	for (auto &query : queries) {
		auto result = connection.Query(query);
		REQUIRE_NO_FAIL(*result);
		expected.push_back(std::move(result));
	}
	OptimizerExtension extension;
	extension.pre_optimize_function = [](OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
		Memo memo;
		SearchBudget budget(input.context, 0);
		plan = memo.ExtractLogicalPlan(memo.InsertLogicalPlan(std::move(plan)), input.optimizer.binder, budget);
	};
	OptimizerExtension::Register(DBConfig::GetConfig(*connection.context), std::move(extension));
	for (idx_t q = 0; q < queries.size(); q++) {
		auto result = connection.Query(queries[q]);
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->GetNames() == expected[q]->GetNames());
		REQUIRE(result->GetTypes() == expected[q]->GetTypes());
		REQUIRE(result->Collection().Count() == expected[q]->Collection().Count());
		for (idx_t row = 0; row < result->Collection().Count(); row++) {
			for (idx_t col = 0; col < result->GetTypes().size(); col++) {
				REQUIRE(Value::NotDistinctFrom(result->Collection().GetValue(col, row),
				                               expected[q]->Collection().GetValue(col, row)));
			}
		}
	}
}

TEST_CASE("CBO registered scan variants preserve lineage without merging independent invocations",
          "[cbo][cbo_scan_pushdown]") {
	Memo memo;
	auto group = memo.InsertLogicalPlan(MemoScan(1));
	auto source = memo.GetRepresentativeExpressionId(group);
	auto copy = memo.GetOperatorSnapshot(source).CopyOperatorWithoutChildren();
	NativeCandidatePlan variant;
	variant.AddScanExpression(NativeOperatorSnapshot::CaptureOperator(std::move(copy)).snapshot, source);
	REQUIRE(memo.InsertEquivalentPlan(group, std::move(variant)));
	REQUIRE(memo.GetLogicalGroupExpressions(group).size() == 2);
	auto independent = memo.InsertLogicalPlan(MemoScan(1));
	REQUIRE_THROWS_WITH(memo.MergeGroups(group, independent), Catch::Contains("evaluation occurrences"));
	REQUIRE(memo.ResolveGroup(group) != memo.ResolveGroup(independent));
	auto groups = memo.GetGroupCount();
	auto expressions = memo.GetExpressionCount();
	auto version = memo.GetVersion();
	copy = memo.GetOperatorSnapshot(source).CopyOperatorWithoutChildren();
	copy->Cast<LogicalGet>().parameters.push_back(Value::INTEGER(99));
	NativeCandidatePlan changed_invocation;
	changed_invocation.AddScanExpression(NativeOperatorSnapshot::CaptureOperator(std::move(copy)).snapshot, source);
	REQUIRE_THROWS_WITH(memo.InsertEquivalentPlan(group, std::move(changed_invocation)), Catch::Contains("invocation"));
	REQUIRE(memo.GetGroupCount() == groups);
	REQUIRE(memo.GetExpressionCount() == expressions);
	REQUIRE(memo.GetVersion() == version);

	const auto &snapshot = memo.GetOperatorSnapshot(source);
	auto empty = make_uniq<LogicalEmptyResult>(snapshot.GetOperator().types, snapshot.GetOutputBindings());
	empty->ResolveOperatorTypes();
	NativeCandidatePlan pruned;
	pruned.AddEmptyScanExpression(NativeOperatorSnapshot::CaptureOperator(std::move(empty)).snapshot, source);
	REQUIRE(memo.InsertEquivalentPlan(group, std::move(pruned)));
	REQUIRE(memo.GetLogicalGroupExpressions(group).size() == 3);
	REQUIRE(memo.GetOperatorSnapshot(source).GetOperator().Cast<LogicalGet>().parameters.empty());
}

TEST_CASE("CBO set operation snapshots distinguish comparison and execution semantics", "[cbo][cbo_setops]") {
	auto make_setop = [](LogicalOperatorType type, bool all, bool unordered, idx_t correlated, string collation) {
		vector<unique_ptr<LogicalOperator>> children;
		children.push_back(MemoConstant(1, 42));
		children.push_back(MemoConstant(2, 42));
		auto result = make_uniq<LogicalSetOperation>(TableIndex(3), 1, std::move(children), type, all, unordered);
		result->correlated_column_count = correlated;
		result->comparison_types = {LogicalType::VARCHAR_COLLATION(collation)};
		result->ResolveOperatorTypes();
		return result;
	};
	Memo memo;
	auto first = memo.InsertLogicalPlan(make_setop(LogicalOperatorType::LOGICAL_UNION, true, true, 0, "nocase"));
	REQUIRE(memo.InsertLogicalPlan(make_setop(LogicalOperatorType::LOGICAL_UNION, true, true, 0, "nocase")) == first);
	REQUIRE(memo.InsertLogicalPlan(make_setop(LogicalOperatorType::LOGICAL_UNION, false, true, 0, "nocase")) != first);
	REQUIRE(memo.InsertLogicalPlan(make_setop(LogicalOperatorType::LOGICAL_UNION, true, false, 0, "nocase")) != first);
	REQUIRE(memo.InsertLogicalPlan(make_setop(LogicalOperatorType::LOGICAL_EXCEPT, true, true, 0, "nocase")) != first);
	REQUIRE(memo.InsertLogicalPlan(make_setop(LogicalOperatorType::LOGICAL_INTERSECT, true, true, 0, "nocase")) !=
	        first);
	REQUIRE(memo.InsertLogicalPlan(make_setop(LogicalOperatorType::LOGICAL_UNION, true, true, 1, "nocase")) != first);
	REQUIRE(memo.InsertLogicalPlan(make_setop(LogicalOperatorType::LOGICAL_UNION, true, true, 0, "noaccent")) != first);
	auto copy = memo.CopyRepresentativePlan(first);
	copy->Cast<LogicalSetOperation>().comparison_types.clear();
	REQUIRE(memo.CopyRepresentativePlan(first)->Cast<LogicalSetOperation>().comparison_types.size() == 1);
}

TEST_CASE("CBO empty result identity retains independent output bindings", "[cbo][cbo_setops]") {
	Memo memo;
	auto make_empty = [](idx_t index) {
		return make_uniq<LogicalEmptyResult>(
		    vector<LogicalType> {LogicalType::INTEGER},
		    vector<ColumnBinding> {ColumnBinding(TableIndex(index), ProjectionIndex(0))});
	};
	auto first = memo.InsertLogicalPlan(make_empty(1));
	REQUIRE(memo.InsertLogicalPlan(make_empty(1)) == first);
	REQUIRE(memo.InsertLogicalPlan(make_empty(2)) != first);
}

TEST_CASE("CBO deduplication preserves raw child layouts after equivalent inputs merge", "[cbo][cbo_compression]") {
	Memo memo;
	auto first = memo.InsertLogicalPlan(MemoConstant(10, 42));
	auto second = memo.InsertLogicalPlan(MemoConstant(20, 42));
	memo.MergeGroups(first, second);
	auto make_filter = [](idx_t index) {
		auto filter = make_uniq<LogicalFilter>(BoundComparisonExpression::Create(
		    ExpressionType::COMPARE_EQUAL,
		    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER,
		                                        ColumnBinding(TableIndex(index), ProjectionIndex(0))),
		    make_uniq<BoundConstantExpression>(Value::INTEGER(42))));
		filter->children.push_back(MemoConstant(index, 42));
		filter->ResolveOperatorTypes();
		return filter;
	};
	memo.InsertLogicalPlan(make_filter(10));
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(20), ProjectionIndex(0))));
	auto projection = make_uniq<LogicalProjection>(TableIndex(30), std::move(expressions));
	projection->children.push_back(make_filter(20));
	projection->ResolveOperatorTypes();
	auto root = memo.InsertLogicalPlan(std::move(projection));
	auto extracted = memo.CopyRepresentativePlan(root);
	REQUIRE(extracted->types == vector<LogicalType> {LogicalType::INTEGER});
	REQUIRE(extracted->GetColumnBindings() ==
	        vector<ColumnBinding> {ColumnBinding(TableIndex(30), ProjectionIndex(0))});
	auto group_count = memo.GetGroupCount();
	auto expression_count = memo.GetExpressionCount();
	auto version = memo.GetVersion();
	NativeCandidatePlan invalid;
	auto filter_snapshot = NativeOperatorSnapshot::CaptureOperator(make_filter(20)).snapshot;
	auto filter = invalid.AddExpression(std::move(filter_snapshot), {NativeCandidateInput::ExistingGroup(second)});
	vector<unique_ptr<Expression>> invalid_expressions;
	invalid_expressions.push_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::BIGINT, ColumnBinding(TableIndex(20), ProjectionIndex(0))));
	auto parent = make_uniq<LogicalProjection>(TableIndex(40), std::move(invalid_expressions));
	parent->children.push_back(
	    make_uniq<LogicalEmptyResult>(vector<LogicalType> {LogicalType::BIGINT},
	                                  vector<ColumnBinding> {ColumnBinding(TableIndex(20), ProjectionIndex(0))}));
	parent->ResolveOperatorTypes();
	invalid.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(parent)).snapshot,
	                      {NativeCandidateInput::NewExpression(filter)});
	REQUIRE_THROWS(memo.InsertEquivalentPlan(root, std::move(invalid)));
	REQUIRE(memo.GetGroupCount() == group_count);
	REQUIRE(memo.GetExpressionCount() == expression_count);
	REQUIRE(memo.GetVersion() == version);
	REQUIRE(memo.ResolveGroup(second) == memo.ResolveGroup(first));
}

TEST_CASE("CBO deduplication keeps reordered passthrough values distinct", "[cbo][cbo_compression]") {
	auto make_input = [](idx_t table, bool reversed) {
		vector<unique_ptr<Expression>> expressions;
		expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(reversed ? 2 : 1)));
		expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(reversed ? 1 : 2)));
		auto projection = make_uniq<LogicalProjection>(TableIndex(table), std::move(expressions));
		projection->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
		projection->ResolveOperatorTypes();
		return projection;
	};
	Memo memo;
	auto a = memo.InsertLogicalPlan(make_input(10, false));
	auto b = memo.InsertLogicalPlan(make_input(20, true));
	memo.MergeGroups(a, b, {1, 0});
	auto cross = make_uniq<LogicalCrossProduct>(make_input(10, false), MemoConstant(30, 3));
	memo.InsertLogicalPlan(std::move(cross));
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(20), ProjectionIndex(0))));
	auto projection = make_uniq<LogicalProjection>(TableIndex(40), std::move(expressions));
	projection->children.push_back(make_uniq<LogicalCrossProduct>(make_input(20, true), MemoConstant(30, 3)));
	auto root = memo.InsertLogicalPlan(std::move(projection));
	auto extracted = memo.CopyRepresentativePlan(root);
	// B's first value is A's second value, independent of the raw names of those columns.
	REQUIRE(extracted->expressions[0]->Cast<BoundColumnRefExpression>().Binding() ==
	        extracted->children[0]->GetColumnBindings()[1]);
}

static unique_ptr<LogicalOperator> MemoBoundWindowPlan(Planner &planner) {
	Parser parser(planner.context);
	parser.ParseQuery("SELECT a, sum(a) FILTER (WHERE a > 0) OVER "
	                  "(PARTITION BY a ORDER BY a DESC NULLS FIRST "
	                  "ROWS BETWEEN 1 PRECEDING AND 1 FOLLOWING) FROM (SELECT 7::INTEGER a) t");
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan);
	while (plan->type != LogicalOperatorType::LOGICAL_WINDOW) {
		REQUIRE(plan->children.size() == 1);
		auto child = std::move(plan->children[0]);
		plan = std::move(child);
	}
	plan->ResolveOperatorTypes();
	return plan;
}

TEST_CASE("CBO window snapshots own frame expressions and partition limits", "[cbo][cbo_window_traits]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Planner planner(*con.context);
	auto plan = MemoBoundWindowPlan(planner);
	plan->Cast<LogicalWindow>().partition_limit = optional_idx(5);
	auto bindings = plan->GetColumnBindings();
	auto types = plan->types;
	REQUIRE(bindings.size() == 2);
	auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(plan));
	auto copy = captured.snapshot->CopyOperatorWithoutChildren();
	auto independent = captured.snapshot->CopyOperatorWithoutChildren();
	REQUIRE(copy->type == LogicalOperatorType::LOGICAL_WINDOW);
	REQUIRE(copy->children.empty());
	REQUIRE(copy->types == types);
	REQUIRE(copy->Cast<LogicalWindow>().window_index == bindings.back().table_index);
	REQUIRE(copy->Cast<LogicalWindow>().partition_limit.GetIndex() == 5);
	REQUIRE(copy->expressions[0]->Equals(*captured.snapshot->GetOperator().expressions[0]));
	REQUIRE(copy->expressions[0].get() != independent->expressions[0].get());
	copy->Cast<LogicalWindow>().partition_limit = optional_idx(3);
	copy->expressions[0]->Cast<BoundWindowExpression>().StartExprMutable() =
	    make_uniq<BoundConstantExpression>(Value::BIGINT(2));
	REQUIRE_FALSE(copy->expressions[0]->Equals(*independent->expressions[0]));
	captured.snapshot.reset();
	REQUIRE(independent->Cast<LogicalWindow>().partition_limit.GetIndex() == 5);
	REQUIRE(independent->expressions[0]->Cast<BoundWindowExpression>().StartExpr());
	con.Rollback();
}

TEST_CASE("CBO window identities and executable exports retain child bindings", "[cbo][cbo_window_traits]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Planner planner(*con.context);
	auto plan = MemoBoundWindowPlan(planner);
	auto original_bindings = plan->GetColumnBindings();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	REQUIRE(root == memo.InsertLogicalPlan(memo.CopyRepresentativePlan(root)));
	auto limited = memo.CopyRepresentativePlan(root);
	limited->Cast<LogicalWindow>().partition_limit = optional_idx(3);
	REQUIRE(root != memo.InsertLogicalPlan(std::move(limited)));
	auto renamed = memo.CopyRepresentativePlan(root);
	renamed->Cast<LogicalWindow>().window_index = planner.binder->GenerateTableIndex();
	REQUIRE(root != memo.InsertLogicalPlan(std::move(renamed)));
	SearchBudget budget(*con.context, 0);
	vector<unique_ptr<LogicalOperator>> exports;
	exports.push_back(memo.ExtractLogicalPlan(root, *planner.binder, budget));
	exports.push_back(memo.ExtractLogicalPlan(root, *planner.binder, budget));
	REQUIRE(exports[0]->GetColumnBindings().back().table_index != exports[1]->GetColumnBindings().back().table_index);
	REQUIRE(exports[0]->GetColumnBindings().back().table_index != original_bindings.back().table_index);
	REQUIRE(memo.GetOutputBindings(root) == original_bindings);
	REQUIRE(budget.GetConsumedWork() == 0);
	for (auto &exported : exports) {
		REQUIRE(exported->type == LogicalOperatorType::LOGICAL_WINDOW);
		REQUIRE(exported->GetColumnBindings()[0] == exported->children[0]->GetColumnBindings()[0]);
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(exported)));
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(result, 0, {7}));
		REQUIRE(CHECK_COLUMN(result, 1, {7}));
	}
	con.Rollback();
}

TEST_CASE("CBO window round trips preserve multirow frames and evaluation counts", "[cbo][cbo_window_roundtrip]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE memo_window_rows AS SELECT i::BIGINT k, (i % 3)::INTEGER p, "
	                          "CASE WHEN i % 4 = 0 THEN NULL ELSE (i % 5)::INTEGER END v, "
	                          "CASE WHEN i % 2 = 0 THEN 'A' ELSE 'a' END s FROM range(12) t(i)"));
	REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE memo_window_expected"));
	REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE memo_window_actual"));
	vector<string> queries {
	    "SELECT k, sum(v) FILTER (WHERE v > 1) OVER (PARTITION BY p ORDER BY k "
	    "ROWS BETWEEN 1 PRECEDING AND 1 FOLLOWING) w FROM memo_window_rows ORDER BY k",
	    "SELECT k, sum(v) OVER (ORDER BY k RANGE BETWEEN 2 PRECEDING AND 1 FOLLOWING) w "
	    "FROM memo_window_rows ORDER BY k",
	    "SELECT k, list(v ORDER BY k DESC) FILTER (WHERE v IS NOT NULL) OVER (PARTITION BY p ORDER BY k "
	    "ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) w FROM memo_window_rows ORDER BY k",
	    "SELECT k, lag(v, 2, -1 IGNORE NULLS) OVER (PARTITION BY p ORDER BY k) w "
	    "FROM memo_window_rows ORDER BY k",
	    "SELECT k, rank() OVER (ORDER BY s COLLATE NOCASE) r, count(*) OVER (ORDER BY s COLLATE NOCASE "
	    "GROUPS BETWEEN CURRENT ROW AND CURRENT ROW EXCLUDE TIES) w FROM memo_window_rows ORDER BY k",
	    "SELECT k, row_number() OVER (PARTITION BY p ORDER BY k DESC NULLS LAST) n, "
	    "dense_rank() OVER (ORDER BY v NULLS FIRST) d, sum(v) OVER "
	    "(ORDER BY k ROWS BETWEEN CURRENT ROW AND UNBOUNDED FOLLOWING) w FROM memo_window_rows ORDER BY k",
	    "SELECT k, count(DISTINCT v) FILTER (WHERE v >= 1) OVER (PARTITION BY p ORDER BY k "
	    "ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) w FROM memo_window_rows ORDER BY k",
	    "SELECT k, sum(v) OVER (ORDER BY k ROWS BETWEEN 2 PRECEDING AND 1 FOLLOWING) w "
	    "FROM memo_window_rows WHERE k < 0 ORDER BY k"};
	vector<unique_ptr<QueryResult>> expected;
	for (auto &query : queries) {
		auto result = con.Query(query);
		REQUIRE_NO_FAIL(*result);
		expected.push_back(std::move(result));
	}
	auto volatile_query = [](const string &sequence) {
		return "SELECT k, row_number() OVER (PARTITION BY nextval('" + sequence +
		       "') % 3 ORDER BY k) w FROM memo_window_rows ORDER BY k";
	};
	auto expected_volatile = con.Query(volatile_query("memo_window_expected"));
	REQUIRE_NO_FAIL(*expected_volatile);
	OptimizerExtension extension;
	extension.pre_optimize_function = [](OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
		Memo memo;
		SearchBudget budget(input.context, 0);
		plan = memo.ExtractLogicalPlan(memo.InsertLogicalPlan(std::move(plan)), input.optimizer.binder, budget);
		REQUIRE(budget.GetConsumedWork() == 0);
	};
	OptimizerExtension::Register(DBConfig::GetConfig(*con.context), std::move(extension));
	auto compare = [](QueryResult &actual, QueryResult &reference) {
		REQUIRE_NO_FAIL(actual);
		REQUIRE(actual.GetNames() == reference.GetNames());
		REQUIRE(actual.GetTypes() == reference.GetTypes());
		REQUIRE(actual.Collection().Count() == reference.Collection().Count());
		for (idx_t row = 0; row < actual.Collection().Count(); row++) {
			for (idx_t col = 0; col < actual.GetTypes().size(); col++) {
				REQUIRE(Value::NotDistinctFrom(actual.Collection().GetValue(col, row),
				                               reference.Collection().GetValue(col, row)));
			}
		}
	};
	for (idx_t i = 0; i < queries.size(); i++) {
		CAPTURE(queries[i]);
		auto actual = con.Query(queries[i]);
		compare(*actual, *expected[i]);
	}
	auto actual_volatile = con.Query(volatile_query("memo_window_actual"));
	compare(*actual_volatile, *expected_volatile);
	auto counters = con.Query("SELECT currval('memo_window_expected'), currval('memo_window_actual')");
	REQUIRE_NO_FAIL(*counters);
	REQUIRE(CHECK_COLUMN(counters, 0, {12}));
	REQUIRE(CHECK_COLUMN(counters, 1, {12}));
}

static NativeWindowPlan PlanWindowAcrossDeadlines(ClientContext &context, LogicalWindow &window,
                                                  const vector<column_binding_set_t> &unique_sets,
                                                  const vector<ColumnBinding> &bindings, bool single_source,
                                                  const NativeWindowPartitionCheck &check, idx_t interval) {
	NativeWindowPlanner planner(context, window, bindings.size());
	idx_t steps = 0;
	struct Pause {};
	auto checkpoint = [&]() {
		steps++;
		if (interval && steps % interval == 0) {
			throw Pause();
		}
	};
	for (idx_t attempt = 0; attempt < 128; attempt++) {
		try {
			auto recipe = planner.Plan(unique_sets, bindings, single_source, check, checkpoint);
			CHECK(steps > window.expressions.size());
			return recipe;
		} catch (const Pause &) {
			// Give the next slice to the same planner.
		}
	}
	throw InternalException("Window planning did not finish within the fixture bound");
}

TEST_CASE("Native Window recipes own modes output restoration and independent copies", "[cbo][cbo_window_program]") {
	const auto single_source = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE wp_input AS SELECT i::INTEGER a,(i%3)::INTEGER b FROM range(12) t(i)"));
	con.BeginTransaction();
	const bool can_stream = single_source && Settings::Get<EnableOptimizerSetting>(*con.context);
	Parser parser(*con.context);
	parser.ParseQuery("SELECT a,b,row_number() OVER () s,"
	                  "sum(a) OVER (PARTITION BY b ROWS BETWEEN UNBOUNDED PRECEDING AND UNBOUNDED FOLLOWING) p,"
	                  "sum(a) OVER (ORDER BY a ROWS BETWEEN CURRENT ROW AND CURRENT ROW) d FROM wp_input");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto logical = std::move(planner.plan);
	while (logical->type != LogicalOperatorType::LOGICAL_WINDOW) {
		REQUIRE(logical->children.size() == 1);
		auto child = std::move(logical->children[0]);
		logical = std::move(child);
	}
	logical->ResolveOperatorTypes();
	auto unique_sets = ApplyFunctionalDependencies::GetUniqueColumnCombinations(*logical->children[0]);
	auto bindings = logical->children[0]->GetColumnBindings();
	ColumnBindingResolver resolver;
	resolver.VisitOperator(*logical);
	auto &window = logical->Cast<LogicalWindow>();
	window.partition_limit = optional_idx(5);
	const auto interval = GENERATE(idx_t(0), idx_t(1));
	CAPTURE(interval);
	idx_t calls = 0;
	auto recipe = PlanWindowAcrossDeadlines(
	    *con.context, window, unique_sets, bindings, single_source,
	    [&](const vector<unique_ptr<Expression>> &, vector<column_t> &columns) {
		    calls++;
		    columns = {1};
		    return true;
	    },
	    interval);
	CHECK(calls == 1);
	REQUIRE(recipe.groups.size() == 2);
	REQUIRE(recipe.groups[0].mode == (can_stream ? NativeWindowMode::STREAMING : NativeWindowMode::PARTITIONED));
	REQUIRE(recipe.groups[1].mode == NativeWindowMode::BLOCKING);
	REQUIRE(recipe.projection.size() == 5);
	REQUIRE(recipe.projection[2]->Cast<BoundReferenceExpression>().Index() == (can_stream ? 2 : 3));
	REQUIRE(recipe.projection[3]->Cast<BoundReferenceExpression>().Index() == (can_stream ? 3 : 2));
	REQUIRE(recipe.projection[4]->GetExpressionClass() != ExpressionClass::BOUND_REF);
	auto copy = recipe.Copy();
	REQUIRE(copy.groups[0].expressions[0].get() != recipe.groups[0].expressions[0].get());
	REQUIRE(copy.projection[0].get() != recipe.projection[0].get());
	REQUIRE(copy.groups[0].expressions[0]->Equals(*recipe.groups[0].expressions[0]));
	recipe.partition_limit = optional_idx(3);
	REQUIRE(copy.partition_limit.GetIndex() == 5);
	logical.reset();
	PhysicalPlanGenerator generator(*con.context);
	generator.ArenaRef();
	auto &child = generator.Make<PhysicalDummyScan>(copy.child_types, 12);
	if (can_stream) {
		auto &physical = BuildNativeWindowPlan(*con.context, generator, child, std::move(copy), 12);
		REQUIRE(physical.GetSources().size() == 1);
		REQUIRE(physical.GetTypes().size() == 5);
	} else {
		REQUIRE_THROWS_WITH(BuildNativeWindowPlan(*con.context, generator, child, std::move(copy), 12),
		                    Catch::Contains("partition"));
	}
	con.Rollback();
}

TEST_CASE("Native Window recipes hoist volatile RANGE keys without evaluating them", "[cbo][cbo_window_program]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE wp_sequence; SELECT nextval('wp_sequence')"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT sum(i) OVER (ORDER BY nextval('wp_sequence') RANGE BETWEEN 1 PRECEDING AND CURRENT ROW) "
	                  "FROM range(12) t(i)");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto logical = std::move(planner.plan);
	while (logical->type != LogicalOperatorType::LOGICAL_WINDOW) {
		REQUIRE(logical->children.size() == 1);
		auto child = std::move(logical->children[0]);
		logical = std::move(child);
	}
	logical->ResolveOperatorTypes();
	auto bindings = logical->children[0]->GetColumnBindings();
	ColumnBindingResolver resolver;
	resolver.VisitOperator(*logical);
	auto recipe =
	    CreateNativeWindowPlan(*con.context, logical->Cast<LogicalWindow>(), {}, bindings, true,
	                           [](const vector<unique_ptr<Expression>> &, vector<column_t> &) { return false; });
	REQUIRE(recipe.hoisted.size() == 1);
	REQUIRE(recipe.input_types.size() == recipe.child_types.size() + 1);
	REQUIRE(recipe.groups.size() == 1);
	REQUIRE(recipe.groups[0].mode == NativeWindowMode::BLOCKING);
	auto &expression = recipe.groups[0].expressions[0]->Cast<BoundWindowExpression>();
	REQUIRE(expression.OrderBy()[0].expression->GetExpressionClass() == ExpressionClass::BOUND_REF);
	auto copy = recipe.Copy();
	REQUIRE(copy.hoisted[0].get() != recipe.hoisted[0].get());
	REQUIRE(copy.hoisted[0]->Equals(*recipe.hoisted[0]));
	logical.reset();
	auto counter = con.Query("SELECT currval('wp_sequence')");
	REQUIRE(CHECK_COLUMN(counter, 0, {1}));
	con.Rollback();
}

static unique_ptr<LogicalOperator> BindWindowWithDuplicate(Connection &con, vector<ColumnBinding> &bindings) {
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE wp_input AS SELECT i::INTEGER a,(i%3)::INTEGER b FROM range(12) t(i)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT a,b,sum(a) OVER (PARTITION BY b ORDER BY a) x,"
	                  "count(*) OVER (PARTITION BY b ORDER BY a,b) y,"
	                  "sum(a) OVER (PARTITION BY b ORDER BY a DESC) z FROM wp_input");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto logical = std::move(planner.plan);
	while (logical->type != LogicalOperatorType::LOGICAL_WINDOW) {
		REQUIRE(logical->children.size() == 1);
		auto child = std::move(logical->children[0]);
		logical = std::move(child);
	}
	REQUIRE(logical->expressions.size() == 3);
	logical->expressions.push_back(logical->expressions[0]->Copy());
	logical->ResolveOperatorTypes();
	bindings = logical->children[0]->GetColumnBindings();
	ColumnBindingResolver resolver;
	resolver.VisitOperator(*logical);
	return logical;
}

TEST_CASE("Native Window planning stops before consuming groups after cancellation", "[cbo][cbo_window_interrupt]") {
	const auto stop = GENERATE(0, 1, 4);
	const bool timeout = GENERATE(false, true);
	CAPTURE(stop, timeout);
	DuckDB db(nullptr);
	Connection con(db);
	vector<ColumnBinding> bindings;
	auto logical = BindWindowWithDuplicate(con, bindings);
	idx_t calls = 0;
	auto cancel = [&]() {
		if (timeout) {
			con.context->query_deadline = optional_idx(0);
		} else {
			con.Interrupt();
		}
	};
	auto check = [&](const vector<unique_ptr<Expression>> &, vector<column_t> &) {
		if (++calls == idx_t(stop)) {
			cancel();
		}
		return false;
	};
	if (!stop) {
		cancel();
	}
	REQUIRE_THROWS_WITH(CreateNativeWindowPlan(*con.context, logical->Cast<LogicalWindow>(), {}, bindings, true, check),
	                    Catch::Contains(timeout ? "Query exceeded maximum execution time" : "Interrupted!"));
	CHECK(calls == idx_t(stop));
	for (auto &expression : logical->expressions) {
		CHECK(expression);
	}
	con.context->query_deadline = optional_idx();
	con.context->ClearInterrupt();
	con.Rollback();
}

TEST_CASE("Native Window recipes freeze compatible order groups and duplicate output slots",
          "[cbo][cbo_window_program]") {
	DuckDB db(nullptr);
	Connection con(db);
	vector<ColumnBinding> bindings;
	auto logical = BindWindowWithDuplicate(con, bindings);
	const auto interval = GENERATE(idx_t(0), idx_t(1), idx_t(3));
	CAPTURE(interval);
	idx_t calls = 0;
	auto recipe = PlanWindowAcrossDeadlines(
	    *con.context, logical->Cast<LogicalWindow>(), {}, bindings, true,
	    [&](const vector<unique_ptr<Expression>> &, vector<column_t> &) {
		    calls++;
		    return false;
	    },
	    interval);
	CHECK(calls == 4);
	REQUIRE(recipe.groups.size() == 2);
	REQUIRE(recipe.groups[0].mode == NativeWindowMode::BLOCKING);
	REQUIRE(recipe.groups[0].expressions.size() == 2);
	REQUIRE(recipe.groups[1].expressions.size() == 1);
	REQUIRE(recipe.projection.size() == 6);
	REQUIRE(recipe.projection[2]->Cast<BoundReferenceExpression>().Index() == 2);
	REQUIRE(recipe.projection[3]->Cast<BoundReferenceExpression>().Index() == 3);
	REQUIRE(recipe.projection[4]->Cast<BoundReferenceExpression>().Index() == 4);
	REQUIRE(recipe.projection[5]->Cast<BoundReferenceExpression>().Index() == 2);
	logical.reset();
	PhysicalPlanGenerator generator(*con.context);
	generator.ArenaRef();
	auto &child = generator.Make<PhysicalDummyScan>(recipe.child_types, 12);
	auto &physical = BuildNativeWindowPlan(*con.context, generator, child, std::move(recipe), 12);
	REQUIRE(physical.children[0].get().type == PhysicalOperatorType::WINDOW);
	REQUIRE(physical.children[0].get().children[0].get().type == PhysicalOperatorType::WINDOW);
	REQUIRE(physical.GetTypes().size() == 6);
	con.Rollback();
}

TEST_CASE("CBO sample snapshots own all options and preserve evaluation occurrences", "[cbo][cbo_sample_traits]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	for (auto method : {SampleMethod::RESERVOIR_SAMPLE, SampleMethod::BERNOULLI_SAMPLE, SampleMethod::SYSTEM_SAMPLE}) {
		for (auto seeded : {false, true}) {
			CAPTURE(method, seeded);
			RandomEngine expected_rng(123);
			RandomEngine::Get(*con.context).SetSeed(123);
			auto options = make_uniq<SampleOptions>(seeded ? 42 : -1);
			options->method = method;
			options->is_percentage = method != SampleMethod::RESERVOIR_SAMPLE;
			options->sample_size = options->is_percentage ? Value::DOUBLE(12.5) : Value::BIGINT(7);
			options->repeatable = true;
			options->sample_rate = 0.125;
			auto sample =
			    make_uniq<LogicalSample>(std::move(options), make_uniq<LogicalDummyScan>(binder->GenerateTableIndex()));
			sample->ResolveOperatorTypes();
			auto bindings = sample->GetColumnBindings();
			auto types = sample->types;
			auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(sample));
			REQUIRE(captured.snapshot->RequiresSeparateEvaluation());
			REQUIRE(captured.snapshot->GetOutputBindings() == bindings);
			REQUIRE(captured.children.size() == 1);
			auto copy = captured.snapshot->CopyOperatorWithoutChildren();
			auto independent = captured.snapshot->CopyOperatorWithoutChildren();
			REQUIRE(copy->children.empty());
			REQUIRE(copy->types == types);
			auto &a = *copy->Cast<LogicalSample>().sample_options;
			auto &b = *independent->Cast<LogicalSample>().sample_options;
			REQUIRE(&a != &b);
			REQUIRE(a.method == method);
			REQUIRE(a.is_percentage == (method != SampleMethod::RESERVOIR_SAMPLE));
			REQUIRE(a.sample_size == (a.is_percentage ? Value::DOUBLE(12.5) : Value::BIGINT(7)));
			REQUIRE(a.seed.IsValid() == seeded);
			REQUIRE(a.GetSeed() == (seeded ? 42 : -1));
			REQUIRE(a.repeatable);
			REQUIRE(a.sample_rate == 0.125);
			a.method = SampleMethod::INVALID;
			a.sample_size = Value::BIGINT(99);
			a.SetSeed(99);
			a.repeatable = false;
			a.sample_rate = 0.75;
			captured.snapshot.reset();
			REQUIRE(b.method == method);
			REQUIRE(b.sample_size == (b.is_percentage ? Value::DOUBLE(12.5) : Value::BIGINT(7)));
			REQUIRE(b.GetSeed() == (seeded ? 42 : -1));
			REQUIRE(b.repeatable);
			REQUIRE(b.sample_rate == 0.125);
			independent->children.push_back(std::move(captured.children[0]));
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(independent));
			auto second = memo.InsertLogicalPlan(memo.CopyRepresentativePlan(root));
			REQUIRE(memo.ResolveGroup(root) != memo.ResolveGroup(second));
			SearchBudget budget(*con.context, 0);
			auto exported = memo.ExtractLogicalPlan(root, *binder, budget);
			REQUIRE(exported->GetColumnBindings() == exported->children[0]->GetColumnBindings());
			REQUIRE(exported->Cast<LogicalSample>().sample_options->GetSeed() == (seeded ? 42 : -1));
			REQUIRE(budget.GetConsumedWork() == 0);
			REQUIRE(RandomEngine::Get(*con.context).NextRandomInteger64() == expected_rng.NextRandomInteger64());
			auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(exported)));
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->GetTypes() == types);
			REQUIRE(result->Collection().Count() <= 1);
			if (method == SampleMethod::RESERVOIR_SAMPLE) {
				REQUIRE(result->Collection().Count() == 1);
			}
		}
	}
}

TEST_CASE("Native sample lowering freezes options, rates and limit modes without RNG", "[cbo][cbo_sample_lowering]") {
	DuckDB db(nullptr);
	Connection con(db);
	for (auto method : {SampleMethod::RESERVOIR_SAMPLE, SampleMethod::BERNOULLI_SAMPLE, SampleMethod::SYSTEM_SAMPLE}) {
		for (auto percentage : {false, true}) {
			if (method == SampleMethod::BERNOULLI_SAMPLE && !percentage) {
				continue;
			}
			for (auto seeded : {false, true}) {
				for (auto preserve : {false, true}) {
					for (auto batch : {false, true}) {
						CAPTURE(method, percentage, seeded, preserve, batch);
						SampleOptions options(seeded ? 42 : -1);
						options.method = method;
						options.is_percentage = percentage;
						options.sample_size = percentage ? Value::DOUBLE(12.5) : Value::BIGINT(7);
						options.repeatable = true;
						options.sample_rate = 0.75;
						RandomEngine expected_rng(123);
						RandomEngine::Get(*con.context).SetSeed(123);
						auto plan = CreateNativeSamplePlan(options, 100, preserve, batch);
						REQUIRE(plan.options->method == method);
						REQUIRE(plan.options->sample_size == options.sample_size);
						REQUIRE(plan.options->is_percentage == percentage);
						REQUIRE(plan.options->GetSeed() == options.GetSeed());
						REQUIRE(plan.options->repeatable);
						const bool wrapped = method == SampleMethod::SYSTEM_SAMPLE && !percentage;
						REQUIRE(plan.row_limit == (wrapped ? 7 : 0));
						REQUIRE(plan.options->sample_rate == (wrapped ? 0.07 : 0.75));
						auto mode = !wrapped ? NativeSampleLimitMode::NONE
						                     : (!preserve ? NativeSampleLimitMode::STREAMING_PARALLEL
						                                  : (batch ? NativeSampleLimitMode::BATCH
						                                           : NativeSampleLimitMode::STREAMING_ORDERED));
						REQUIRE(plan.limit_mode == mode);
						NativeSampleRecipe recipe(std::move(plan));
						auto copy = recipe.Copy();
						copy.options->SetSeed(99);
						copy.options->repeatable = false;
						copy.options->sample_rate = 0.25;
						auto independent = recipe.Copy();
						REQUIRE(independent.options->GetSeed() == options.GetSeed());
						REQUIRE(independent.options->repeatable);
						REQUIRE(independent.options->sample_rate == (wrapped ? 0.07 : 0.75));
						REQUIRE(options.sample_rate == 0.75);
						REQUIRE(options.GetSeed() == (seeded ? 42 : -1));
						REQUIRE(options.method == method);
						REQUIRE(options.is_percentage == percentage);
						REQUIRE(options.repeatable);
						REQUIRE(RandomEngine::Get(*con.context).NextRandomInteger64() ==
						        expected_rng.NextRandomInteger64());
					}
				}
			}
		}
	}
	SampleOptions rows;
	rows.method = SampleMethod::SYSTEM_SAMPLE;
	rows.is_percentage = false;
	rows.sample_size = Value::BIGINT(7);
	REQUIRE(CreateNativeSamplePlan(rows, 0, true, false).options->sample_rate == 1.0);
	REQUIRE(CreateNativeSamplePlan(rows, 2, true, false).options->sample_rate == 3.5);
	rows.sample_size = Value::BIGINT(0);
	REQUIRE(CreateNativeSamplePlan(rows, 100, true, false).options->sample_rate == 0.0);
	rows.method = SampleMethod::BERNOULLI_SAMPLE;
	REQUIRE_THROWS_MATCHES(CreateNativeSamplePlan(rows, 100, true, false), std::exception,
	                       ExceptionMatches(ExceptionType::PARSER, Catch::Contains("discrete sample count")));
}

namespace {
class SampleCapabilityScan : public PhysicalDummyScan {
public:
	SampleCapabilityScan(PhysicalPlan &plan, bool ordered_p, bool batch_p)
	    : PhysicalDummyScan(plan, {LogicalType::INTEGER}, 100), ordered(ordered_p), batch(batch_p) {
	}
	bool SupportsPartitioning(const OperatorPartitionInfo &info) const override {
		return batch;
	}
	OrderPreservationType SourceOrder() const override {
		return ordered ? OrderPreservationType::FIXED_ORDER : OrderPreservationType::NO_ORDER;
	}

private:
	bool ordered;
	bool batch;
};
} // namespace

TEST_CASE("Native sample fixed construction validates modes and draws only an unassigned seed",
          "[cbo][cbo_sample_lowering]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=2"));
	for (auto ordered : {false, true}) {
		for (auto batch : {false, true}) {
			for (auto seeded : {false, true}) {
				CAPTURE(ordered, batch, seeded);
				PhysicalPlanGenerator generator(*con.context);
				generator.ArenaRef();
				auto &child = generator.Make<SampleCapabilityScan>(ordered, batch);
				SampleOptions options(seeded ? 42 : -1);
				options.method = SampleMethod::SYSTEM_SAMPLE;
				options.sample_size = Value::BIGINT(7);
				options.is_percentage = false;
				options.repeatable = true;
				auto plan = CreateNativeSamplePlan(options, 100, ordered, batch);
				NativeSampleRecipe recipe(std::move(plan));
				RandomEngine expected_rng(123);
				RandomEngine::Get(*con.context).SetSeed(123);
				auto expected_seed = seeded ? 42 : expected_rng.NextSeed32();
				auto &physical = BuildNativeSamplePlan(*con.context, generator, child, recipe.Copy(), 7);
				REQUIRE(physical.type ==
				        (ordered && batch ? PhysicalOperatorType::LIMIT : PhysicalOperatorType::STREAMING_LIMIT));
				auto &sample = physical.children[0].get().Cast<PhysicalStreamingSample>();
				REQUIRE(sample.sample_options->GetSeed() == expected_seed);
				REQUIRE(sample.sample_options->repeatable);
				REQUIRE(sample.sample_options->sample_rate == 0.07);
				REQUIRE(&sample.children[0].get() == &child);
				REQUIRE_FALSE(sample.ParallelOperator());
				if (physical.type == PhysicalOperatorType::STREAMING_LIMIT) {
					REQUIRE(physical.Cast<PhysicalStreamingLimit>().parallel == !ordered);
				}
				REQUIRE(recipe.Copy().options->GetSeed() == options.GetSeed());
				REQUIRE(RandomEngine::Get(*con.context).NextRandomInteger64() == expected_rng.NextRandomInteger64());
				if (ordered) {
					auto changed = CreateNativeSamplePlan(options, 100, false, batch);
					RandomEngine::Get(*con.context).SetSeed(123);
					RandomEngine reference(123);
					REQUIRE_THROWS_MATCHES(BuildNativeSamplePlan(*con.context, generator, child, std::move(changed), 7),
					                       std::exception,
					                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("capabilities")));
					REQUIRE(RandomEngine::Get(*con.context).NextRandomInteger64() == reference.NextRandomInteger64());
				}
			}
		}
	}
}

TEST_CASE("Native sample nonwrapping builds preserve repeatability and reject corrupt recipes",
          "[cbo][cbo_sample_lowering]") {
	DuckDB db(nullptr);
	Connection con(db);
	for (auto method : {SampleMethod::RESERVOIR_SAMPLE, SampleMethod::BERNOULLI_SAMPLE, SampleMethod::SYSTEM_SAMPLE}) {
		for (auto percentage : {false, true}) {
			if (!percentage && method != SampleMethod::RESERVOIR_SAMPLE) {
				continue;
			}
			for (auto seeded : {false, true}) {
				for (auto repeatable : {false, true}) {
					CAPTURE(method, percentage, seeded, repeatable);
					PhysicalPlanGenerator generator(*con.context);
					generator.ArenaRef();
					auto &child = generator.Make<PhysicalDummyScan>(vector<LogicalType> {LogicalType::INTEGER}, 100);
					SampleOptions options(seeded ? 42 : -1);
					options.method = method;
					options.is_percentage = percentage;
					options.sample_size = percentage ? Value::DOUBLE(12.5) : Value::BIGINT(7);
					options.repeatable = repeatable;
					NativeSampleRecipe recipe(CreateNativeSamplePlan(options, 100, true, false));
					RandomEngine expected_rng(123);
					RandomEngine::Get(*con.context).SetSeed(123);
					auto expected_seed = seeded ? 42 : expected_rng.NextSeed32();
					auto &physical = BuildNativeSamplePlan(*con.context, generator, child, recipe.Copy(), 12);
					REQUIRE(physical.GetTypes() == child.GetTypes());
					REQUIRE(physical.children.size() == 1);
					REQUIRE(&physical.children[0].get() == &child);
					if (method == SampleMethod::RESERVOIR_SAMPLE) {
						REQUIRE(physical.type == PhysicalOperatorType::RESERVOIR_SAMPLE);
						auto &sample = physical.Cast<PhysicalReservoirSample>();
						REQUIRE(sample.options->GetSeed() == expected_seed);
						REQUIRE(sample.options->repeatable == repeatable);
						REQUIRE(sample.ParallelSink() == !repeatable);
					} else {
						REQUIRE(physical.type == PhysicalOperatorType::STREAMING_SAMPLE);
						auto &sample = physical.Cast<PhysicalStreamingSample>();
						REQUIRE(sample.sample_options->GetSeed() == expected_seed);
						REQUIRE(sample.sample_options->repeatable == repeatable);
						REQUIRE(sample.ParallelOperator() == !repeatable);
					}
					REQUIRE(recipe.Copy().options->GetSeed() == (seeded ? 42 : -1));
					REQUIRE(RandomEngine::Get(*con.context).NextRandomInteger64() ==
					        expected_rng.NextRandomInteger64());
				}
			}
		}
	}
	PhysicalPlanGenerator generator(*con.context);
	generator.ArenaRef();
	auto &child = generator.Make<PhysicalDummyScan>(vector<LogicalType> {LogicalType::INTEGER}, 100);
	SampleOptions options;
	options.method = SampleMethod::SYSTEM_SAMPLE;
	options.is_percentage = false;
	options.sample_size = Value::BIGINT(7);
	const auto ordered = PhysicalPlanGenerator::PreserveInsertionOrder(*con.context, child);
	const auto batch = PhysicalPlanGenerator::UseBatchIndex(*con.context, child);
	auto wrong_limit = CreateNativeSamplePlan(options, 100, ordered, batch);
	wrong_limit.row_limit++;
	RandomEngine expected_rng(123);
	RandomEngine::Get(*con.context).SetSeed(123);
	REQUIRE_THROWS_MATCHES(BuildNativeSamplePlan(*con.context, generator, child, std::move(wrong_limit), 7),
	                       std::exception, ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("row limit")));
	options.method = SampleMethod::BERNOULLI_SAMPLE;
	options.is_percentage = true;
	options.sample_size = Value::DOUBLE(12.5);
	auto unexpected_limit = CreateNativeSamplePlan(options, 100, ordered, batch);
	unexpected_limit.row_limit = 1;
	REQUIRE_THROWS_MATCHES(BuildNativeSamplePlan(*con.context, generator, child, std::move(unexpected_limit), 7),
	                       std::exception,
	                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("unexpected limit")));
	NativeSamplePlan missing;
	REQUIRE_THROWS_MATCHES(missing.Copy(), std::exception,
	                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("no options")));
	REQUIRE_THROWS_MATCHES(BuildNativeSamplePlan(*con.context, generator, child, std::move(missing), 7), std::exception,
	                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("no options")));
	REQUIRE(RandomEngine::Get(*con.context).NextRandomInteger64() == expected_rng.NextRandomInteger64());
}

TEST_CASE("Shared native sampling executes empty sources without optimizing the sample away",
          "[cbo][cbo_sample_lowering]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=2; CREATE TABLE sample_empty(i INTEGER,s VARCHAR)"));
	for (auto method : {SampleMethod::RESERVOIR_SAMPLE, SampleMethod::BERNOULLI_SAMPLE, SampleMethod::SYSTEM_SAMPLE}) {
		for (auto percentage : {false, true}) {
			if (method == SampleMethod::BERNOULLI_SAMPLE && !percentage) {
				continue;
			}
			for (auto seeded : {false, true}) {
				CAPTURE(method, percentage, seeded);
				const string name = method == SampleMethod::RESERVOIR_SAMPLE   ? "reservoir"
				                    : method == SampleMethod::BERNOULLI_SAMPLE ? "bernoulli"
				                                                               : "system";
				const string size = percentage ? "12.5 PERCENT" : "7 ROWS";
				const string seed = seeded ? ",42" : "";
				const string sql = "SELECT count(*) FROM (SELECT i,s FROM sample_empty) t USING SAMPLE " + size + " (" +
				                   name + seed + ")";
				auto prepared = con.Prepare(sql);
				REQUIRE_FALSE(prepared->HasError());
				con.BeginTransaction();
				Parser parser(*con.context);
				parser.ParseQuery(sql);
				Planner planner(*con.context);
				planner.CreatePlan(std::move(parser.statements[0]));
				PhysicalPlanGenerator generator(*con.context);
				auto physical = generator.Plan(std::move(planner.plan));
				std::function<idx_t(const PhysicalOperator &)> count_samples = [&](const PhysicalOperator &node) {
					idx_t count = node.type == PhysicalOperatorType::RESERVOIR_SAMPLE ||
					              node.type == PhysicalOperatorType::STREAMING_SAMPLE;
					for (auto &child : node.children) {
						count += count_samples(child.get());
					}
					return count;
				};
				REQUIRE(count_samples(physical->Root()) == 1);
				auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
				owner.physical_plan = std::move(physical);
				owner.properties.always_require_rebind = false;
				optional_ptr<const PhysicalOperator> root = owner.physical_plan->Root();
				con.Commit();
				idx_t calls = 0;
				auto &config = ClientConfig::GetConfig(*con.context);
				config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
					REQUIRE(&data.physical_plan->Root() == root.get());
					calls++;
					return PhysicalResultCollector::GetResultCollector(context, data);
				};
				for (idx_t repeat = 0; repeat < 2; repeat++) {
					auto result = prepared->Execute();
					REQUIRE_NO_FAIL(*result);
					REQUIRE(result->GetTypes() == vector<LogicalType> {LogicalType::BIGINT});
					REQUIRE(result->Collection().Count() == 1);
					REQUIRE(result->Collection().GetRows().GetValue(0, 0) == Value::BIGINT(0));
				}
				config.get_result_collector = nullptr;
				REQUIRE(calls == 2);
			}
		}
	}
}

TEST_CASE("CBO Memo retains materialized CTE policy and consumer producer identities",
          "[cbo][cbo_memo][cbo_a54_cte_statistics]") {
	Memo memo;
	vector<unique_ptr<Expression>> values;
	values.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(7)));
	auto source = make_uniq<LogicalProjection>(TableIndex(1), std::move(values));
	source->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto consumer = make_uniq<LogicalCTERef>(TableIndex(2), TableIndex(77), vector<LogicalType> {LogicalType::INTEGER},
	                                         vector<Identifier> {"k"});
	auto plan = make_uniq<LogicalMaterializedCTE>("ct", TableIndex(77), 1, std::move(source), std::move(consumer),
	                                              CTEMaterialize::CTE_MATERIALIZE_ALWAYS);
	GroupId root;
	CHECK_NOTHROW(root = memo.InsertLogicalPlan(std::move(plan)));
	if (!root.IsValid()) {
		return;
	}
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto &snapshot = memo.GetOperatorSnapshot(expression);
	auto copy = memo.CopyRepresentativePlan(root);
	auto &cte = copy->Cast<LogicalMaterializedCTE>();
	CHECK(cte.table_index == TableIndex(77));
	CHECK(cte.ctename == Identifier("ct"));
	CHECK(cte.column_count == 1);
	CHECK(cte.materialize == CTEMaterialize::CTE_MATERIALIZE_ALWAYS);
	CHECK(cte.children[1]->Cast<LogicalCTERef>().cte_index == TableIndex(77));
	CHECK(copy->GetColumnBindings() == vector<ColumnBinding> {ColumnBinding(TableIndex(2), ProjectionIndex(0))});
	auto policy = snapshot.CopyOperatorWithoutChildren();
	policy->Cast<LogicalMaterializedCTE>().materialize = CTEMaterialize::CTE_MATERIALIZE_DEFAULT;
	for (idx_t i = 0; i < 2; i++) {
		policy->children.push_back(
		    make_uniq<LogicalEmptyResult>(snapshot.GetChildOutputTypes()[i], snapshot.GetChildOutputBindings()[i]));
	}
	policy->ResolveOperatorTypes();
	auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(policy));
	auto alternative = memo.InsertGroupExpression(std::move(captured.snapshot), memo.GetChildGroups(expression));
	CHECK(memo.ResolveGroup(alternative.group) != memo.ResolveGroup(root));
	auto consumer_group = memo.GetChildGroups(expression)[1];
	auto consumer_expression = memo.GetRepresentativeExpressionId(consumer_group);
	auto &consumer_snapshot = memo.GetOperatorSnapshot(consumer_expression);
	for (idx_t field = 0; field < 4; field++) {
		auto changed = consumer_snapshot.CopyOperatorWithoutChildren();
		auto &ref = changed->Cast<LogicalCTERef>();
		if (field == 0) {
			ref.cte_index = TableIndex(78);
		} else if (field == 1) {
			ref.table_index = TableIndex(3);
		} else if (field == 2) {
			ref.correlated_columns = 1;
		} else {
			ref.bound_columns = {"renamed"};
		}
		auto definition = NativeOperatorSnapshot::CaptureOperator(std::move(changed));
		auto inserted = memo.InsertGroupExpression(std::move(definition.snapshot), {});
		CHECK(memo.ResolveGroup(inserted.group) != memo.ResolveGroup(consumer_group));
	}
	CHECK(consumer_snapshot.GetOperator().Cast<LogicalCTERef>().cte_index == TableIndex(77));
	CHECK(consumer_snapshot.GetOperator().Cast<LogicalCTERef>().correlated_columns == 0);
}

TEST_CASE("Memo reuses raw binding aliases through representative changes and cancelled plan insertion",
          "[cbo][cbo_alias_interning]") {
	auto input = [](idx_t table, int32_t value) -> unique_ptr<LogicalOperator> {
		vector<unique_ptr<Expression>> expressions;
		expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(value)));
		auto result = make_uniq<LogicalProjection>(TableIndex(table), std::move(expressions));
		result->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
		result->ResolveOperatorTypes();
		return std::move(result);
	};
	auto filter = [&](idx_t table) -> unique_ptr<LogicalOperator> {
		auto result = make_uniq<LogicalFilter>();
		result->expressions.push_back(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
		result->children.push_back(input(table, 42));
		result->ResolveOperatorTypes();
		return std::move(result);
	};
	auto snapshot = [&](idx_t table) {
		return NativeOperatorSnapshot::CaptureOperator(filter(table)).snapshot;
	};
	Memo memo;
	auto left = memo.InsertLogicalPlan(input(10, 42));
	auto right = memo.InsertLogicalPlan(input(11, 42));
	memo.MergeGroups(left, right);
	auto base = memo.InsertGroupExpression(snapshot(10), {left});
	auto alias = memo.InsertGroupExpression(snapshot(11), {right});
	for (idx_t phase = 0; phase < 2; phase++) {
		if (phase) {
			auto other = memo.InsertLogicalPlan(input(12, 42));
			auto replacement = memo.InsertGroupExpression(snapshot(12), {other});
			memo.MergeGroups(replacement.group, base.group);
		}
		auto groups = memo.GetGroupCount();
		auto expressions = memo.GetExpressionCount();
		auto version = memo.GetVersion();
		for (idx_t repeat = 0; repeat < 3; repeat++) {
			auto again = memo.InsertGroupExpression(snapshot(11), {right});
			CHECK(again.expression == alias.expression);
			CHECK(again.group == memo.ResolveGroup(alias.group));
			CHECK(memo.GetGroupCount() == groups);
			CHECK(memo.GetExpressionCount() == expressions);
			CHECK(memo.GetVersion() == version);
		}
	}
	auto fourth = memo.InsertLogicalPlan(input(13, 42));
	memo.MergeGroups(left, fourth);
	vector<unique_ptr<Expression>> target_expressions;
	target_expressions.push_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(10), ProjectionIndex(0))));
	auto target_plan = make_uniq<LogicalProjection>(TableIndex(90), std::move(target_expressions));
	target_plan->children.push_back(filter(10));
	auto target = memo.InsertLogicalPlan(std::move(target_plan));
	auto candidate = [&]() {
		NativeCandidatePlan result;
		auto child = result.AddExpression(snapshot(13), {NativeCandidateInput::ExistingGroup(fourth)});
		vector<unique_ptr<Expression>> expressions;
		expressions.push_back(make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER,
		                                                          ColumnBinding(TableIndex(13), ProjectionIndex(0))));
		auto root = make_uniq<LogicalProjection>(TableIndex(99), std::move(expressions));
		root->children.push_back(filter(13));
		root->ResolveOperatorTypes();
		result.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(root)).snapshot,
		                     {NativeCandidateInput::NewExpression(child)});
		return result;
	};
	auto groups = memo.GetGroupCount();
	auto expressions = memo.GetExpressionCount();
	auto version = memo.GetVersion();
	idx_t permitted = 0;
	CHECK_FALSE(memo.InsertEquivalentPlan(target, candidate(), {}, [&]() { return ++permitted < 2; }));
	CHECK(memo.GetGroupCount() == groups);
	CHECK(memo.GetExpressionCount() == expressions);
	CHECK(memo.GetVersion() == version);
	auto unrelated = memo.InsertLogicalPlan(input(13, 99));
	auto retried = memo.InsertEquivalentPlan(target, candidate());
	REQUIRE(retried);
	auto selected_child = memo.GetChildGroups(retried->expression)[0];
	CHECK_FALSE(memo.TryGetOriginalRepresentativeExpressionId(selected_child).IsValid());
	CHECK_THROWS(memo.GetOriginalRepresentativeExpressionId(selected_child));
	CHECK_FALSE(memo.IsOriginalSharingInput(selected_child));
	CHECK(memo.GetOutputLayout(selected_child).GetBinding(0) == ColumnBinding(TableIndex(13), ProjectionIndex(0)));
	CHECK(memo.GetRepresentativeExpressionId(selected_child) == memo.GetRepresentativeExpressionId(base.group));
	CHECK(memo.ResolveGroup(selected_child) == memo.ResolveGroup(base.group));
	CHECK(memo.ResolveGroup(selected_child) != memo.ResolveGroup(unrelated));
	CHECK(memo.GetOriginalOutputBindings(selected_child) ==
	      vector<ColumnBinding> {ColumnBinding(TableIndex(13), ProjectionIndex(0))});
	const auto fifth = memo.InsertLogicalPlan(input(14, 42));
	memo.MergeGroups(left, fifth);
	groups = memo.GetGroupCount();
	expressions = memo.GetExpressionCount();
	version = memo.GetVersion();
	CHECK_THROWS(memo.InsertEquivalentExpression(base.group, snapshot(14), {fifth}, {1}));
	CHECK(memo.GetGroupCount() == groups);
	CHECK(memo.GetExpressionCount() == expressions);
	CHECK(memo.GetVersion() == version);
	REQUIRE_NOTHROW(memo.InsertEquivalentExpression(base.group, snapshot(14), {fifth}));
}

TEST_CASE("Memo pure filter conjunctions preserve multiplicity while ignoring predicate order",
          "[cbo][cbo_filter_conjunction]") {
	const bool repeated = GENERATE(false, true);
	const bool null_input = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	auto make_filter = [&](bool reverse, bool different) {
		auto column =
		    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0)));
		auto lower = BoundComparisonExpression::Create(ExpressionType::COMPARE_GREATERTHANOREQUALTO, column->Copy(),
		                                               make_uniq<BoundConstantExpression>(Value::INTEGER(0)));
		auto upper = BoundComparisonExpression::Create(ExpressionType::COMPARE_LESSTHAN, column->Copy(),
		                                               make_uniq<BoundConstantExpression>(Value::INTEGER(50)));
		auto filter = make_uniq<LogicalFilter>();
		filter->expressions.push_back(reverse ? upper->Copy() : lower->Copy());
		filter->expressions.push_back(reverse ? lower->Copy() : upper->Copy());
		if (repeated) {
			filter->expressions.push_back(different ? upper->Copy() : lower->Copy());
		} else if (different) {
			filter->expressions[1] = filter->expressions[0]->Copy();
		}
		auto input = MemoConstant(1, 42);
		if (null_input) {
			input->expressions[0] = make_uniq<BoundConstantExpression>(Value(LogicalType::INTEGER));
		}
		filter->children.push_back(std::move(input));
		filter->ResolveOperatorTypes();
		return filter;
	};
	Memo memo;
	auto first = memo.InsertLogicalPlan(make_filter(false, false));
	auto representative = memo.GetRepresentativeExpressionId(first);
	auto original = memo.GetOperatorSnapshot(representative).GetOperator().expressions[0]->ToString();
	auto reversed = memo.InsertLogicalPlan(make_filter(true, false));
	CHECK(reversed == first);
	CHECK(memo.GetRepresentativeExpressionId(first) == representative);
	CHECK(memo.GetOperatorSnapshot(representative).GetOperator().expressions[0]->ToString() == original);
	CHECK(memo.InsertLogicalPlan(make_filter(false, true)) != first);
	auto hidden = make_filter(false, false);
	hidden->project_none = true;
	hidden->ResolveOperatorTypes();
	CHECK(memo.InsertLogicalPlan(std::move(hidden)) != first);
	auto duplicated = make_filter(false, false);
	duplicated->projection_map = {ProjectionIndex(0), ProjectionIndex(0)};
	duplicated->ResolveOperatorTypes();
	CHECK(memo.InsertLogicalPlan(std::move(duplicated)) != first);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	SearchBudget budget(*con.context, 100000);
	for (auto group : {first, reversed}) {
		auto plan = memo.ExtractLogicalPlan(group, *binder, budget);
		auto actual = con.Query(make_uniq<LogicalPlanStatement>(std::move(plan)));
		REQUIRE_NO_FAIL(*actual);
		REQUIRE(actual->GetTypes() == vector<LogicalType> {LogicalType::INTEGER});
		REQUIRE(actual->Collection().Count() == (null_input ? 0 : 1));
		if (!null_input) {
			CHECK(actual->Collection().GetValue(0, 0) == Value::INTEGER(42));
		}
	}
	con.Rollback();
}

TEST_CASE("Memo filter conjunctions retain observable predicate ordering", "[cbo][cbo_filter_conjunction]") {
	const idx_t kind = GENERATE(0, 1, 2);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE memo_conjunction_sequence"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT nextval('memo_conjunction_sequence') > 0");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto observable = planner.plan->expressions[0]->Copy();
	if (kind == 0) {
		auto cast = BoundCastExpression::AddCastToType(*con.context, make_uniq<BoundConstantExpression>(Value("bad")),
		                                               LogicalType::INTEGER);
		observable = BoundComparisonExpression::Create(ExpressionType::COMPARE_GREATERTHAN, std::move(cast),
		                                               make_uniq<BoundConstantExpression>(Value::INTEGER(0)));
		REQUIRE(observable->CanThrow());
	} else if (kind == 1) {
		observable = ExpressionBarrier::Wrap(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
		REQUIRE(ExpressionBarrier::Contains(*observable));
	} else {
		REQUIRE(observable->IsVolatile());
	}
	auto make_filter = [&](bool reverse) {
		auto filter = make_uniq<LogicalFilter>();
		auto pure = BoundComparisonExpression::Create(
		    ExpressionType::COMPARE_GREATERTHAN,
		    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0))),
		    make_uniq<BoundConstantExpression>(Value::INTEGER(0)));
		filter->expressions.push_back(reverse ? observable->Copy() : pure->Copy());
		filter->expressions.push_back(reverse ? pure->Copy() : observable->Copy());
		filter->children.push_back(MemoConstant(1, 42));
		filter->ResolveOperatorTypes();
		return filter;
	};
	Memo memo;
	auto first = memo.InsertLogicalPlan(make_filter(false));
	CHECK(memo.InsertLogicalPlan(make_filter(true)) != first);
	con.Rollback();
}

TEST_CASE("Memo logical property versions follow all reachable parents and raw aliases",
          "[cbo][cbo_group_property_lifetime]") {
	Memo memo;
	auto source = memo.InsertLogicalPlan(MemoConstant(1, 7));
	auto alias = GroupId(memo.GetGroupCount());
	memo.InsertLogicalPlan(MemoConstant(2, 7));
	REQUIRE(memo.GetGroupCount() == alias.index + 1);
	memo.MergeGroups(source, alias);
	auto snapshot = [&](GroupId child, idx_t table, bool filter, bool constant, int32_t lower = 0) {
		auto bindings = memo.GetOriginalOutputBindings(child);
		unique_ptr<LogicalOperator> node;
		if (filter) {
			auto value = make_uniq<LogicalFilter>();
			value->expressions.push_back(
			    constant ? unique_ptr<Expression>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)))
			             : BoundComparisonExpression::Create(
			                   ExpressionType::COMPARE_GREATERTHANOREQUALTO,
			                   make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, bindings[0]),
			                   make_uniq<BoundConstantExpression>(Value::INTEGER(lower))));
			node = std::move(value);
		} else {
			vector<unique_ptr<Expression>> expressions;
			expressions.push_back(make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, bindings[0]));
			node = make_uniq<LogicalProjection>(TableIndex(table), std::move(expressions));
		}
		node->children.push_back(make_uniq<LogicalEmptyResult>(vector<LogicalType> {LogicalType::INTEGER}, bindings));
		node->ResolveOperatorTypes();
		return NativeOperatorSnapshot::CaptureOperator(std::move(node)).snapshot;
	};
	auto left = memo.InsertGroupExpression(snapshot(source, 3, false, false), {source}).group;
	auto right = memo.InsertGroupExpression(snapshot(source, 4, true, false), {source}).group;
	auto parent = memo.InsertGroupExpression(snapshot(left, 5, false, false), {left}).group;
	auto through_alias = memo.InsertGroupExpression(snapshot(alias, 6, true, false, 1), {alias}).group;
	vector<GroupId> affected {source, alias, left, right, parent, through_alias};
	vector<GroupPropertyVersion> before;
	for (auto group : affected) {
		before.push_back(memo.GetLogicalPropertiesVersion(group));
	}
	CHECK(before[0].group_identity != before[1].group_identity);
	CHECK(before[0].revision == before[1].revision);
	auto unrelated = memo.InsertLogicalPlan(MemoConstant(7, 9));
	auto unrelated_version = memo.GetLogicalPropertiesVersion(unrelated);
	PhysicalExpressionDescriptor definition;
	definition.origin = memo.GetRepresentativeExpressionId(source);
	definition.implementation = PhysicalOperatorId(17);
	definition.op = make_shared_ptr<TestPhysicalOperator>(definition.implementation);
	definition.implementation_version = 1;
	auto memo_version = memo.GetVersion();
	REQUIRE(memo.InsertPhysicalExpression(definition, memo.GetChildGroups(definition.origin)));
	CHECK(memo.GetVersion() == memo_version);
	for (idx_t i = 0; i < affected.size(); i++) {
		CHECK(memo.GetLogicalPropertiesVersion(affected[i]) == before[i]);
	}
	CHECK_THROWS(memo.MergeGroups(source, unrelated, {1}));
	for (idx_t i = 0; i < affected.size(); i++) {
		CHECK(memo.GetLogicalPropertiesVersion(affected[i]) == before[i]);
	}
	auto alternative = memo.InsertGroupExpression(snapshot(source, 8, true, true), {source});
	memo.MergeGroups(source, alternative.group);
	CHECK(memo.ContainsCircularDependencies(alternative.expression));
	CHECK(memo.GetLogicalPropertiesVersion(unrelated) == unrelated_version);
	for (idx_t i = 0; i < affected.size(); i++) {
		auto after = memo.GetLogicalPropertiesVersion(affected[i]);
		CHECK(after.group_identity == before[i].group_identity);
		CHECK_FALSE(after == before[i]);
	}
	CHECK(memo.GetLogicalPropertiesVersion(source).revision == memo.GetLogicalPropertiesVersion(alias).revision);
}

TEST_CASE("Memo logical property identities and reverse parents survive cancelled insertion and ID reuse",
          "[cbo][cbo_group_property_lifetime]") {
	const bool throws = GENERATE(false, true);
	const bool alias = GENERATE(false, true);
	Memo memo;
	auto source = memo.InsertLogicalPlan(MemoConstant(1, 7));
	GroupId first_alias;
	GroupId second_alias;
	if (alias) {
		first_alias = memo.InsertLogicalPlan(MemoConstant(55, 7));
		second_alias = memo.InsertLogicalPlan(MemoConstant(56, 7));
		memo.MergeGroups(source, first_alias);
		memo.MergeGroups(source, second_alias);
	}
	auto make_filter = [&](GroupId child) {
		auto filter = make_uniq<LogicalFilter>();
		filter->expressions.push_back(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
		filter->children.push_back(make_uniq<LogicalEmptyResult>(vector<LogicalType> {LogicalType::INTEGER},
		                                                         memo.GetOriginalOutputBindings(child)));
		filter->ResolveOperatorTypes();
		return filter;
	};
	if (alias) {
		memo.InsertGroupExpression(NativeOperatorSnapshot::CaptureOperator(make_filter(source)).snapshot, {source});
	}
	auto source_version = memo.GetLogicalPropertiesVersion(source);
	auto candidate = [&]() {
		NativeCandidatePlan result;
		auto input = alias ? first_alias : source;
		auto node = make_filter(input);
		auto bindings = node->GetColumnBindings();
		auto child = result.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(node)).snapshot,
		                                  {NativeCandidateInput::ExistingGroup(input)});
		vector<unique_ptr<Expression>> expressions;
		expressions.push_back(make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, bindings[0]));
		auto parent = make_uniq<LogicalProjection>(TableIndex(99), std::move(expressions));
		parent->children.push_back(make_uniq<LogicalEmptyResult>(vector<LogicalType> {LogicalType::INTEGER}, bindings));
		parent->ResolveOperatorTypes();
		result.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(parent)).snapshot,
		                     {NativeCandidateInput::NewExpression(child)});
		return result;
	};
	auto groups = memo.GetGroupCount();
	auto expressions = memo.GetExpressionCount();
	auto version = memo.GetVersion();
	GroupPropertyVersion transient {0, 0};
	idx_t calls = 0;
	auto permit = [&]() {
		if (++calls == 1) {
			return true;
		}
		transient = memo.GetLogicalPropertiesVersion(GroupId(groups));
		if (throws) {
			throw InvalidInputException("cancel logical property fixture");
		}
		return false;
	};
	if (throws) {
		CHECK_THROWS_WITH(memo.InsertEquivalentPlan(source, candidate(), {}, permit),
		                  Catch::Contains("cancel logical property fixture"));
	} else {
		CHECK_FALSE(memo.InsertEquivalentPlan(source, candidate(), {}, permit));
	}
	REQUIRE(calls == 2);
	CHECK(memo.GetGroupCount() == groups);
	CHECK(memo.GetExpressionCount() == expressions);
	CHECK(memo.GetVersion() == version);
	CHECK(memo.GetLogicalPropertiesVersion(source) == source_version);
	CHECK(memo.GetOutputLayout(source).GetType(0) == LogicalType::INTEGER);
	if (alias) {
		memo.InsertGroupExpression(NativeOperatorSnapshot::CaptureOperator(make_filter(second_alias)).snapshot,
		                           {second_alias});
	} else {
		memo.InsertLogicalPlan(MemoConstant(56, 9));
	}
	REQUIRE(memo.GetGroupCount() == groups + 1);
	auto reused = GroupId(groups);
	auto reused_version = memo.GetLogicalPropertiesVersion(reused);
	CHECK(memo.GetOutputLayout(reused).GetType(0) == LogicalType::INTEGER);
	CHECK(reused_version.group_identity != transient.group_identity);
	if (alias) {
		CHECK(reused_version.revision == transient.revision);
	}
	auto replacement =
	    memo.InsertGroupExpression(NativeOperatorSnapshot::CaptureOperator(make_filter(source)).snapshot, {source});
	memo.MergeGroups(source, replacement.group);
	if (alias) {
		CHECK_FALSE(memo.GetLogicalPropertiesVersion(reused) == reused_version);
	} else {
		CHECK(memo.GetLogicalPropertiesVersion(reused) == reused_version);
	}
}

TEST_CASE("Memo exact property dependency keys distinguish rolled-back raw aliases with reused IDs",
          "[cbo][cbo_group_property_lifetime][cbo_filter_locality]") {
	const bool throws = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto input = memo.InsertLogicalPlan(MemoConstant(1, 7));
	auto first = memo.InsertLogicalPlan(MemoConstant(55, 7));
	auto second = memo.InsertLogicalPlan(MemoConstant(56, 7));
	memo.MergeGroups(input, first);
	memo.MergeGroups(input, second);
	auto snapshot = [&](GroupId child) {
		auto filter = make_uniq<LogicalFilter>();
		filter->expressions.push_back(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
		filter->children.push_back(make_uniq<LogicalEmptyResult>(vector<LogicalType> {LogicalType::INTEGER},
		                                                         memo.GetOriginalOutputBindings(child)));
		filter->ResolveOperatorTypes();
		return NativeOperatorSnapshot::CaptureOperator(std::move(filter)).snapshot;
	};
	auto source = memo.InsertGroupExpression(snapshot(input), {input}).group;
	SearchBudget budget(*con.context, 100000);
	NativeFilterProperties properties(optimizer, memo, budget);
	vector<idx_t> original_key;
	REQUIRE(properties.AppendDependencyKey(source, original_key));
	NativeCandidatePlan candidate;
	auto child = candidate.AddExpression(snapshot(first), {NativeCandidateInput::ExistingGroup(first)});
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(55), ProjectionIndex(0))));
	auto parent = make_uniq<LogicalProjection>(TableIndex(99), std::move(expressions));
	parent->children.push_back(MemoConstant(55, 7));
	parent->ResolveOperatorTypes();
	candidate.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(parent)).snapshot,
	                        {NativeCandidateInput::NewExpression(child)});
	auto groups = memo.GetGroupCount();
	vector<idx_t> transient;
	idx_t calls = 0;
	auto permit = [&]() {
		if (++calls == 1) {
			return true;
		}
		REQUIRE(properties.AppendDependencyKey(GroupId(groups), transient));
		if (throws) {
			throw InvalidInputException("cancel exact dependency alias");
		}
		return false;
	};
	if (throws) {
		CHECK_THROWS_WITH(memo.InsertEquivalentPlan(source, std::move(candidate), {}, permit),
		                  Catch::Contains("cancel exact dependency alias"));
	} else {
		CHECK_FALSE(memo.InsertEquivalentPlan(source, std::move(candidate), {}, permit));
	}
	REQUIRE(calls == 2);
	REQUIRE(memo.GetGroupCount() == groups);
	memo.InsertGroupExpression(snapshot(second), {second});
	REQUIRE(memo.GetGroupCount() == groups + 1);
	auto reused = GroupId(groups);
	vector<idx_t> current;
	REQUIRE(properties.AppendDependencyKey(reused, current));
	CHECK(current != transient);
	vector<idx_t> unchanged;
	REQUIRE(properties.AppendDependencyKey(source, unchanged));
	CHECK(unchanged == original_key);
	con.Rollback();
}

TEST_CASE("Memo logical property invalidation agrees with a serial reachable-input oracle",
          "[cbo][cbo_group_property_lifetime]") {
	const idx_t target = GENERATE(0, 1, 4, 8);
	const vector<idx_t> inputs {0, 1, 0, 1, 2, 0, 3, 2, 4, 6, 1, 9, 8, 5};
	Memo memo;
	vector<GroupId> nodes {memo.InsertLogicalPlan(MemoConstant(1, 7)), memo.InsertLogicalPlan(MemoConstant(2, 9))};
	for (idx_t i = 2; i < inputs.size(); i++) {
		auto child = nodes[inputs[i]];
		auto bindings = memo.GetOriginalOutputBindings(child);
		vector<unique_ptr<Expression>> expressions;
		expressions.push_back(make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, bindings[0]));
		expressions.push_back(make_uniq<BoundConstantExpression>(Value::BIGINT(100 + i)));
		auto projection = make_uniq<LogicalProjection>(TableIndex(10 + i), std::move(expressions));
		auto types = memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(child)).GetOperator().types;
		projection->children.push_back(make_uniq<LogicalEmptyResult>(types, bindings));
		projection->ResolveOperatorTypes();
		nodes.push_back(
		    memo.InsertGroupExpression(NativeOperatorSnapshot::CaptureOperator(std::move(projection)).snapshot, {child})
		        .group);
	}
	vector<GroupPropertyVersion> before;
	for (auto node : nodes) {
		before.push_back(memo.GetLogicalPropertiesVersion(node));
	}
	vector<bool> changed(nodes.size(), false);
	changed[target] = true;
	bool progress = true;
	while (progress) {
		progress = false;
		for (idx_t i = 2; i < nodes.size(); i++) {
			if (!changed[i] && changed[inputs[i]]) {
				changed[i] = true;
				progress = true;
			}
		}
	}
	auto filter = make_uniq<LogicalFilter>();
	filter->expressions.push_back(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
	auto types = memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(nodes[target])).GetOperator().types;
	filter->children.push_back(make_uniq<LogicalEmptyResult>(types, memo.GetOriginalOutputBindings(nodes[target])));
	filter->ResolveOperatorTypes();
	auto alternative = memo.InsertGroupExpression(NativeOperatorSnapshot::CaptureOperator(std::move(filter)).snapshot,
	                                              {nodes[target]});
	memo.MergeGroups(nodes[target], alternative.group);
	for (idx_t i = 0; i < nodes.size(); i++) {
		CAPTURE(target, i);
		CHECK(!(memo.GetLogicalPropertiesVersion(nodes[i]) == before[i]) == changed[i]);
	}
}
