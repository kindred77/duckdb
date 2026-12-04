#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/optimizer/cbo/memo.hpp"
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
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"

using namespace duckdb;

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
	auto a = memo.Import(std::move(first));
	auto second = MemoConstant(1, 42);
	second->SetEstimatedCardinality(999);
	auto b = memo.Import(std::move(second));
	REQUIRE(a == b);
	REQUIRE(memo.GroupCount() == 2);
	REQUIRE(memo.ExpressionCount() == 2);
	REQUIRE(memo.Import(MemoConstant(1, 43)) != a);
	auto materialized = memo.Materialize(a);
	REQUIRE(materialized->expressions[0]->Cast<BoundConstantExpression>().GetValue() == Value::INTEGER(42));
	materialized->expressions.clear();
	REQUIRE(memo.Materialize(a)->expressions.size() == 1);
}

TEST_CASE("CBO Memo preserves ordered inputs and distinct relation identities", "[cbo]") {
	Memo memo;
	auto left = MemoConstant(1, 7);
	auto right = MemoConstant(2, 9);
	auto a = memo.Import(make_uniq<LogicalCrossProduct>(std::move(left), std::move(right)));
	auto b = memo.Import(make_uniq<LogicalCrossProduct>(MemoConstant(2, 9), MemoConstant(1, 7)));
	REQUIRE(a != b);
	REQUIRE(memo.Import(MemoConstant(3, 7)) != memo.Import(MemoConstant(4, 7)));
}

TEST_CASE("CBO Memo merges canonical groups and preserves output mappings", "[cbo]") {
	Memo memo;
	auto a = memo.Import(MemoConstant(1, 42));
	auto b = memo.Import(MemoConstant(2, 42));
	auto version = memo.Version();
	memo.Merge(a, b);
	REQUIRE(memo.Canonical(a) == memo.Canonical(b));
	REQUIRE(memo.Version() > version);
	REQUIRE(memo.OutputBindings(b)[0] == ColumnBinding(TableIndex(1), ProjectionIndex(0)));
	REQUIRE(memo.OutputSlots(b) == vector<idx_t> {0});
	REQUIRE(memo.Import(MemoConstant(2, 42)) == memo.Canonical(a));
}

TEST_CASE("CBO Memo rejects merging an ancestor with its input", "[cbo]") {
	Memo memo;
	auto leaf = memo.Import(make_uniq<LogicalDummyScan>(TableIndex(0)));
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(0), ProjectionIndex(0))));
	auto projection = make_uniq<LogicalProjection>(TableIndex(1), std::move(expressions));
	projection->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto parent = memo.Import(std::move(projection));
	REQUIRE_THROWS(memo.Merge(parent, leaf));
	REQUIRE(memo.Canonical(parent) != memo.Canonical(leaf));
	REQUIRE(memo.Materialize(parent)->children.size() == 1);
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
	auto group = memo.Import(std::move(scan));
	auto first = memo.Materialize(group);
	first->Cast<LogicalGet>().bind_data.write().Cast<MemoBindData>().value = 99;
	auto second = memo.Materialize(group);
	REQUIRE(second->Cast<LogicalGet>().bind_data.read().Cast<MemoBindData>().value == 42);
	REQUIRE(memo.Import(MemoScan(5)) != group);
	REQUIRE(memo.Import(MemoScan(6)) != group);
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
	auto group = memo.Import(std::move(filter));
	auto copy = memo.Materialize(group);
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
		groups.push_back(memo.Import(std::move(projection)));
	}
	REQUIRE(groups[0] != groups[1]);
	REQUIRE(memo.Materialize(groups[1])->expressions[0]->Cast<BoundColumnRefExpression>().Depth() == 1);
}

TEST_CASE("CBO Memo validates mappings even for an already canonical group", "[cbo]") {
	Memo memo;
	auto group = memo.Import(MemoConstant(1, 42));
	REQUIRE_THROWS(memo.Merge(group, group, {99}));
	REQUIRE(memo.Materialize(group)->expressions[0]->Cast<BoundConstantExpression>().GetValue() == Value::INTEGER(42));
}

TEST_CASE("CBO Memo closes congruence through parents after merging inputs", "[cbo]") {
	Memo memo;
	auto a = memo.Import(MemoConstant(1, 42));
	auto b = memo.Import(MemoConstant(2, 42));
	vector<GroupId> parents;
	for (idx_t table = 1; table <= 2; table++) {
		auto filter = make_uniq<LogicalFilter>();
		filter->children.push_back(MemoConstant(table, 42));
		parents.push_back(memo.Import(std::move(filter)));
	}
	REQUIRE(parents[0] != parents[1]);
	memo.Merge(a, b);
	REQUIRE(memo.Canonical(parents[0]) == memo.Canonical(parents[1]));
	REQUIRE(memo.Materialize(parents[1])->GetColumnBindings()[0] == ColumnBinding(TableIndex(1), ProjectionIndex(0)));
}

TEST_CASE("CBO Memo preserves typed slot permutations in parent references", "[cbo]") {
	auto pair = [](idx_t table, int32_t a, int32_t b) {
		auto node = MemoConstant(table, a);
		node->expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(b)));
		return node;
	};
	Memo memo;
	auto a = memo.Import(pair(1, 10, 20));
	auto b = memo.Import(pair(2, 20, 10));
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(2), ProjectionIndex(0))));
	auto parent = make_uniq<LogicalProjection>(TableIndex(3), std::move(expressions));
	parent->children.push_back(pair(2, 20, 10));
	auto group = memo.Import(std::move(parent));
	memo.Merge(a, b, {1, 0});
	REQUIRE(memo.OutputSlots(b) == vector<idx_t> {1, 0});
	auto materialized = memo.Materialize(group);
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
		groups.push_back(memo.Import(std::move(node)));
	}
	REQUIRE_THROWS(memo.Merge(groups[0], groups[1]));
	REQUIRE(memo.Canonical(groups[0]) != memo.Canonical(groups[1]));
}

TEST_CASE("CBO Memo returns stable expression IDs from insertion", "[cbo]") {
	Memo memo;
	auto child = memo.Import(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto capture = NativeOperatorSnapshot::Capture(MemoConstant(1, 42));
	auto first = memo.Insert(std::move(capture.snapshot), {child});
	auto other = NativeOperatorSnapshot::Capture(MemoConstant(1, 42));
	auto repeated = memo.Insert(std::move(other.snapshot), {child});
	REQUIRE(first.group == repeated.group);
	REQUIRE(first.expression == repeated.expression);
	REQUIRE(memo.Expressions(first.group) == vector<GroupExpressionId> {first.expression});
	REQUIRE(memo.Snapshot(first.expression).Bindings()[0] == ColumnBinding(TableIndex(1), ProjectionIndex(0)));
	REQUIRE(memo.Children(first.expression) == vector<GroupId> {child});
}

TEST_CASE("CBO Memo insertion checks input types as well as binding names", "[cbo]") {
	Memo memo;
	auto string_child = MemoConstant(1, 42);
	string_child->expressions[0] = make_uniq<BoundConstantExpression>(Value("text"));
	auto child = memo.Import(std::move(string_child));
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(1), ProjectionIndex(0))));
	auto parent = make_uniq<LogicalProjection>(TableIndex(2), std::move(expressions));
	parent->children.push_back(MemoConstant(1, 42));
	parent->ResolveOperatorTypes();
	auto captured = NativeOperatorSnapshot::Capture(std::move(parent));
	REQUIRE_THROWS(memo.Insert(std::move(captured.snapshot), {child}));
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
	REQUIRE_THROWS_WITH(memo.Import(std::move(scan)), Catch::Matchers::Contains("This source cannot be copied"));
	REQUIRE(memo.GroupCount() == 0);
	REQUIRE(memo.ExpressionCount() == 0);
}

TEST_CASE("CBO Memo enforces import and expansion limits atomically", "[cbo]") {
	Memo shallow(1);
	REQUIRE_THROWS(shallow.Import(MemoConstant(1, 42)));
	REQUIRE(shallow.GroupCount() == 0);
	Memo small(100, 1);
	REQUIRE_THROWS(small.Import(MemoConstant(1, 42)));
	REQUIRE(small.GroupCount() == 0);
	Memo expansion(100, 3);
	auto group = expansion.Import(make_uniq<LogicalCrossProduct>(MemoConstant(1, 42), MemoConstant(1, 42)));
	REQUIRE(expansion.GroupCount() == 3);
	REQUIRE_THROWS(expansion.Materialize(group));
}

TEST_CASE("CBO Memo keeps IDs valid through allocations and rejected merges", "[cbo]") {
	Memo memo;
	vector<GroupId> groups;
	vector<GroupExpressionId> ids;
	for (idx_t i = 1; i <= 128; i++) {
		auto group = memo.Import(MemoConstant(i, 42));
		groups.push_back(group);
		ids.push_back(memo.Expressions(group)[0]);
	}
	auto version = memo.Version();
	REQUIRE_THROWS(memo.Merge(groups[0], groups[1], {1}));
	REQUIRE(memo.Version() == version);
	REQUIRE(memo.Canonical(groups[0]) != memo.Canonical(groups[1]));
	for (idx_t i = 1; i < groups.size(); i++) {
		memo.Merge(groups[0], groups[i]);
	}
	auto expressions = memo.Expressions(groups[0]);
	for (idx_t i = 0; i < groups.size(); i++) {
		REQUIRE(memo.Canonical(groups[i]) == memo.Canonical(groups[0]));
		REQUIRE(std::find(expressions.begin(), expressions.end(), ids[i]) != expressions.end());
		REQUIRE(memo.Materialize(groups[i])->expressions[0]->Cast<BoundConstantExpression>().GetValue() ==
		        Value::INTEGER(42));
	}
}

TEST_CASE("CBO Memo does not merge independent source occurrences", "[cbo]") {
	Memo memo;
	auto a = memo.Import(MemoScan(1));
	auto b = memo.Import(MemoScan(2));
	REQUIRE_THROWS(memo.Merge(a, b));
	REQUIRE(memo.Canonical(a) != memo.Canonical(b));
}

TEST_CASE("CBO Memo composes output mappings through multiple unions", "[cbo]") {
	auto pair = [](idx_t table, int32_t a, int32_t b) {
		auto node = MemoConstant(table, a);
		node->expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(b)));
		return node;
	};
	Memo memo;
	auto a = memo.Import(pair(1, 10, 20));
	auto b = memo.Import(pair(2, 20, 10));
	auto c = memo.Import(pair(3, 10, 20));
	memo.Merge(a, b, {1, 0});
	memo.Merge(c, a);
	REQUIRE(memo.Canonical(b) == c);
	REQUIRE(memo.OutputSlots(b) == vector<idx_t> {1, 0});
	REQUIRE(memo.OutputBindings(b) == vector<ColumnBinding> {ColumnBinding(TableIndex(3), ProjectionIndex(0)),
	                                                         ColumnBinding(TableIndex(3), ProjectionIndex(1))});
}

TEST_CASE("CBO Memo refuses opaque mutable scan state", "[cbo]") {
	Memo memo;
	auto source = MemoScan(1);
	source->Cast<LogicalGet>().bind_info = make_shared_ptr<TableFunctionInfo>();
	REQUIRE_THROWS(memo.Import(std::move(source)));
	REQUIRE(memo.GroupCount() == 0);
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
	auto a = memo.Import(std::move(planner.plan));
	auto b = memo.Import(std::move(repeated));
	REQUIRE(a != b);
	REQUIRE_THROWS(memo.Merge(a, b));
	connection.Rollback();
}

TEST_CASE("CBO Memo merge mappings use the argument groups original slots", "[cbo]") {
	auto pair = [](idx_t table, int32_t first, int32_t second) {
		auto node = MemoConstant(table, first);
		node->expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(second)));
		return node;
	};
	Memo memo;
	auto a = memo.Import(pair(1, 10, 20));
	auto b = memo.Import(pair(2, 20, 10));
	auto c = memo.Import(pair(3, 20, 10));
	memo.Merge(a, b, {1, 0});
	memo.Merge(b, c, {0, 1});
	REQUIRE(memo.OutputSlots(c) == vector<idx_t> {1, 0});
	REQUIRE_NOTHROW(memo.Merge(a, b, {1, 0}));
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
	auto a = memo.Import(make_uniq<LogicalDummyScan>(TableIndex(10)));
	auto b = memo.Import(make_uniq<LogicalDummyScan>(TableIndex(11)));
	auto p = memo.Import(projection(1, 10, 10, 20));
	auto q = memo.Import(projection(1, 11, 10, 20));
	auto x = memo.Import(projection(2, 11, 20, 10));
	memo.Merge(x, q, {1, 0});
	memo.Merge(a, b);
	REQUIRE(memo.Canonical(p) == memo.Canonical(q));
	REQUIRE(memo.Canonical(q) == memo.Canonical(x));
	REQUIRE(memo.OutputSlots(p) == memo.OutputSlots(q));
	auto reversed = memo.OutputSlots(p);
	std::reverse(reversed.begin(), reversed.end());
	REQUIRE(memo.OutputSlots(x) == reversed);
}

TEST_CASE("CBO Memo explicitly rejects table-in-out scan payloads", "[cbo]") {
	Memo memo;
	auto source = MemoScan(5);
	auto &get = source->Cast<LogicalGet>();
	get.input_table_types = {LogicalType::INTEGER};
	get.input_table_names = {"input"};
	get.projected_input = {0};
	get.children.push_back(MemoConstant(1, 42));
	REQUIRE_THROWS_WITH(memo.Import(std::move(source)), Catch::Matchers::Contains("table-in-out"));
	REQUIRE(memo.GroupCount() == 0);
}

TEST_CASE("CBO Memo bounds occurrence traversal on a shared pure DAG", "[cbo]") {
	Memo memo(100, 64);
	auto child = memo.Import(MemoConstant(1, 42));
	for (idx_t layer = 0; layer < 8; layer++) {
		auto node = make_uniq<LogicalComparisonJoin>(JoinType::SEMI);
		node->children.push_back(MemoConstant(1, 42));
		node->children.push_back(MemoConstant(1, 42));
		node->ResolveOperatorTypes();
		auto captured = NativeOperatorSnapshot::Capture(std::move(node));
		child = memo.Insert(std::move(captured.snapshot), {child, child}).group;
	}
	auto other = memo.Import(MemoConstant(2, 42));
	REQUIRE_THROWS_WITH(memo.Merge(child, other), Catch::Matchers::Contains("occurrence traversal limit"));
	REQUIRE(memo.Canonical(child) != memo.Canonical(other));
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
		plan = memo.Materialize(memo.Import(std::move(plan)));
		auto &info = static_cast<MemoRoundTripInfo &>(*input.info);
		info.calls++;
		info.groups += memo.GroupCount();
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
