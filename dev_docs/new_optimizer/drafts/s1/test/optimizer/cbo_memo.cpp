#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/optimizer/cbo/memo.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_cross_product.hpp"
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
	REQUIRE(materialized->expressions[0]->Cast<BoundConstantExpression>().value == Value::INTEGER(42));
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
	REQUIRE(memo.Materialize(groups[1])->expressions[0]->Cast<BoundColumnRefExpression>().depth == 1);
}
