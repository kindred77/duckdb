#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/optimizer/cbo/memo.hpp"
#include "duckdb/optimizer/cbo/native_candidate_plan.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_cross_product.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/parser/statement/logical_plan_statement.hpp"
#include "duckdb/optimizer/cbo/physical_candidate.hpp"

using namespace duckdb;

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
				if (memo.GetOperatorSnapshot(GroupExpressionId(i)).GetOperator().type ==
				    LogicalOperatorType::LOGICAL_ORDER_BY) {
					source = GroupExpressionId(i);
				}
			}
			REQUIRE(source.IsValid());
			auto target = memo.GetExpressionGroup(source);
			auto original = con.Query(make_uniq<LogicalPlanStatement>(memo.ExtractLogicalPlan(source)));
			REQUIRE_NO_FAIL(*original);
			auto plan = NativeCandidatePlan::CreatePartitionedOrder(
			    memo, source, {Value::INTEGER(0), Value::INTEGER(3)}, TableIndex(1000000));
			auto inserted = memo.InsertEquivalentPlan(target, std::move(plan));
			REQUIRE(inserted);
			REQUIRE(memo.ResolveGroup(inserted->group) == memo.ResolveGroup(target));
			SearchBudget budget(*con.context, 100000);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			NativePhysicalCandidateProvider provider(*con.context, memo, statistics);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(target, budget);
			auto candidates = provider.GetCandidates(target, required, {}, budget);
			bool found = false;
			for (auto &candidate : candidates.candidates) {
				if (candidate.expression != inserted->expression) {
					continue;
				}
				found = true;
				auto properties = candidate.derive(required, {});
				REQUIRE(properties.order.keys.size() == 2);
				REQUIRE(properties.order.scope == PropertyScope::GLOBAL);
				REQUIRE(properties.order.keys[0].direction ==
				        (direction == "ASC" ? OrderType::ASCENDING : OrderType::DESCENDING));
				REQUIRE(properties.order.keys[0].null_order ==
				        (nulls == "FIRST" ? OrderByNullType::NULLS_FIRST : OrderByNullType::NULLS_LAST));
			}
			REQUIRE(found);
			auto extracted = memo.ExtractLogicalPlan(inserted->expression);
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
	auto bind = [&](const string &sql, bool volatile_scan = false) {
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		if (volatile_scan) {
			reference<LogicalOperator> leaf = *planner.plan;
			while (!leaf.get().children.empty()) {
				leaf = *leaf.get().children[0];
			}
			leaf.get().Cast<LogicalGet>().function.stability = FunctionStability::VOLATILE;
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
	SECTION("unrelated additions preserve the source identity") {
		auto plan = NativeCandidatePlan::CreatePartitionedOrder(memo, source, {Value::INTEGER(0)}, TableIndex(1000000));
		bind("SELECT k,id FROM cover_contract ORDER BY k DESC");
		REQUIRE(memo.InsertEquivalentPlan(target, std::move(plan)));
	}
	SECTION("another Memo cannot reuse the certificate") {
		auto plan = NativeCandidatePlan::CreatePartitionedOrder(memo, source, {Value::INTEGER(0)}, TableIndex(1000000));
		Memo other;
		other.InsertLogicalPlan(memo.ExtractLogicalPlan(source));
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
	auto extracted = memo.ExtractLogicalPlan(first);
	extracted->Cast<LogicalTopN>().orders.clear();
	REQUIRE(memo.ExtractLogicalPlan(first)->Cast<LogicalTopN>().orders.size() == 1);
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
	auto materialized = memo.ExtractLogicalPlan(a);
	REQUIRE(materialized->expressions[0]->Cast<BoundConstantExpression>().GetValue() == Value::INTEGER(42));
	materialized->expressions.clear();
	REQUIRE(memo.ExtractLogicalPlan(a)->expressions.size() == 1);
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

TEST_CASE("CBO Memo rejects merging an ancestor with its input", "[cbo]") {
	Memo memo;
	auto leaf = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(0), ProjectionIndex(0))));
	auto projection = make_uniq<LogicalProjection>(TableIndex(1), std::move(expressions));
	projection->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto parent = memo.InsertLogicalPlan(std::move(projection));
	REQUIRE_THROWS(memo.MergeGroups(parent, leaf));
	REQUIRE(memo.ResolveGroup(parent) != memo.ResolveGroup(leaf));
	REQUIRE(memo.ExtractLogicalPlan(parent)->children.size() == 1);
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
	auto first = memo.ExtractLogicalPlan(group);
	first->Cast<LogicalGet>().bind_data.write().Cast<MemoBindData>().value = 99;
	auto second = memo.ExtractLogicalPlan(group);
	REQUIRE(second->Cast<LogicalGet>().bind_data.read().Cast<MemoBindData>().value == 42);
	REQUIRE(memo.InsertLogicalPlan(MemoScan(5)) != group);
	REQUIRE(memo.InsertLogicalPlan(MemoScan(6)) != group);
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
	auto copy = memo.ExtractLogicalPlan(group);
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
	REQUIRE(memo.ExtractLogicalPlan(groups[1])->expressions[0]->Cast<BoundColumnRefExpression>().Depth() == 1);
}

TEST_CASE("CBO Memo validates mappings even for an already canonical group", "[cbo]") {
	Memo memo;
	auto group = memo.InsertLogicalPlan(MemoConstant(1, 42));
	REQUIRE_THROWS(memo.MergeGroups(group, group, {99}));
	REQUIRE(memo.ExtractLogicalPlan(group)->expressions[0]->Cast<BoundConstantExpression>().GetValue() ==
	        Value::INTEGER(42));
}

TEST_CASE("CBO Memo closes congruence through parents after merging inputs", "[cbo]") {
	Memo memo;
	auto a = memo.InsertLogicalPlan(MemoConstant(1, 42));
	auto b = memo.InsertLogicalPlan(MemoConstant(2, 42));
	vector<GroupId> parents;
	for (idx_t table = 1; table <= 2; table++) {
		auto filter = make_uniq<LogicalFilter>();
		filter->children.push_back(MemoConstant(table, 42));
		parents.push_back(memo.InsertLogicalPlan(std::move(filter)));
	}
	REQUIRE(parents[0] != parents[1]);
	memo.MergeGroups(a, b);
	REQUIRE(memo.ResolveGroup(parents[0]) == memo.ResolveGroup(parents[1]));
	REQUIRE(memo.ExtractLogicalPlan(parents[1])->GetColumnBindings()[0] ==
	        ColumnBinding(TableIndex(1), ProjectionIndex(0)));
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
	auto materialized = memo.ExtractLogicalPlan(group);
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
	REQUIRE(memo.GetGroupExpressions(first.group) == vector<GroupExpressionId> {first.expression});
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
	REQUIRE_THROWS(expansion.ExtractLogicalPlan(group));
}

TEST_CASE("CBO Memo keeps IDs valid through allocations and rejected merges", "[cbo]") {
	Memo memo;
	vector<GroupId> groups;
	vector<GroupExpressionId> ids;
	for (idx_t i = 1; i <= 128; i++) {
		auto group = memo.InsertLogicalPlan(MemoConstant(i, 42));
		groups.push_back(group);
		ids.push_back(memo.GetGroupExpressions(group)[0]);
	}
	auto version = memo.GetVersion();
	REQUIRE_THROWS(memo.MergeGroups(groups[0], groups[1], {1}));
	REQUIRE(memo.GetVersion() == version);
	REQUIRE(memo.ResolveGroup(groups[0]) != memo.ResolveGroup(groups[1]));
	for (idx_t i = 1; i < groups.size(); i++) {
		memo.MergeGroups(groups[0], groups[i]);
	}
	auto expressions = memo.GetGroupExpressions(groups[0]);
	for (idx_t i = 0; i < groups.size(); i++) {
		REQUIRE(memo.ResolveGroup(groups[i]) == memo.ResolveGroup(groups[0]));
		REQUIRE(std::find(expressions.begin(), expressions.end(), ids[i]) != expressions.end());
		REQUIRE(memo.ExtractLogicalPlan(groups[i])->expressions[0]->Cast<BoundConstantExpression>().GetValue() ==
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
		plan = memo.ExtractLogicalPlan(memo.InsertLogicalPlan(std::move(plan)));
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
	auto copy = memo.ExtractLogicalPlan(group);
	auto &restored = copy->Cast<LogicalAggregate>();
	REQUIRE(restored.group_index == TableIndex(10));
	REQUIRE(restored.aggregate_index == TableIndex(11));
	REQUIRE(restored.groupings_index == TableIndex(12));
	REQUIRE(restored.grouping_sets.size() == 1);
	REQUIRE(restored.grouping_functions[0][0] == ProjectionIndex(0));
	REQUIRE(restored.preserve_input_order);
	restored.groups.clear();
	REQUIRE(memo.ExtractLogicalPlan(group)->Cast<LogicalAggregate>().groups.size() == 1);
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
	auto restored = memo.ExtractLogicalPlan(limited);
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
	extension.pre_optimize_function = [](OptimizerExtensionInput &, unique_ptr<LogicalOperator> &plan) {
		Memo memo;
		plan = memo.ExtractLogicalPlan(memo.InsertLogicalPlan(std::move(plan)));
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
	REQUIRE(memo.GetGroupExpressions(group).size() == 2);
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
	REQUIRE(memo.GetGroupExpressions(group).size() == 3);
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
	auto copy = memo.ExtractLogicalPlan(first);
	copy->Cast<LogicalSetOperation>().comparison_types.clear();
	REQUIRE(memo.ExtractLogicalPlan(first)->Cast<LogicalSetOperation>().comparison_types.size() == 1);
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
	auto extracted = memo.ExtractLogicalPlan(root);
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
	auto extracted = memo.ExtractLogicalPlan(root);
	// B's first value is A's second value, independent of the raw names of those columns.
	REQUIRE(extracted->expressions[0]->Cast<BoundColumnRefExpression>().Binding() ==
	        extracted->children[0]->GetColumnBindings()[1]);
}
