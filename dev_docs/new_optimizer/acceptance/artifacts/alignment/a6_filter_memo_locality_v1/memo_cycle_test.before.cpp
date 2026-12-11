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
	REQUIRE(memo.CopyRepresentativePlan(parent)->children.size() == 1);
}
