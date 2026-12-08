#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/optimizer/cbo/native_candidate_plan.hpp"
#include "duckdb/optimizer/cbo/native_rule_adapter.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"

using namespace duckdb;

namespace {
unique_ptr<LogicalOperator> CandidateConstant(idx_t table) {
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
	auto node = make_uniq<LogicalProjection>(TableIndex(table), std::move(expressions));
	node->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	node->ResolveOperatorTypes();
	return std::move(node);
}

NativeCandidatePlan FilteredCandidate(GroupId input) {
	NativeCandidatePlan candidate;
	auto projection = candidate.AddExpression(NativeOperatorSnapshot::CaptureOperator(CandidateConstant(2)).snapshot,
	                                          {NativeCandidateInput::ExistingGroup(input)});
	auto filter = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
	filter->children.push_back(CandidateConstant(2));
	filter->ResolveOperatorTypes();
	candidate.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(filter)).snapshot,
	                        {NativeCandidateInput::NewExpression(projection)});
	return candidate;
}
} // namespace

TEST_CASE("CBO multi-node candidate submission retains originals and deduplicates", "[cbo][cbo_candidate_plan]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto target = memo.InsertLogicalPlan(CandidateConstant(1));
	auto source = memo.GetLogicalGroupExpressions(target)[0];
	auto child = memo.GetChildGroups(source)[0];
	SearchBudget budget(*con.context, 100);
	NativeCandidateSink sink(memo, budget);
	REQUIRE(sink.InsertPlanCandidate(RuleId(0), source, target, FilteredCandidate(child)));
	REQUIRE(memo.GetLogicalGroupExpressions(target).size() == 2);
	REQUIRE(memo.GetLogicalGroupExpressions(target)[0] == source);
	REQUIRE(sink.GetCandidateRecords().size() == 1);
	REQUIRE(sink.GetCandidateRecords()[0].invalidates_all);
	auto version = memo.GetVersion();
	auto count = memo.GetExpressionCount();
	REQUIRE(sink.InsertPlanCandidate(RuleId(0), source, target, FilteredCandidate(child)));
	REQUIRE(memo.GetVersion() == version);
	REQUIRE(memo.GetExpressionCount() == count);
	REQUIRE_FALSE(sink.GetCandidateRecords()[1].invalidates_all);
}

TEST_CASE("CBO multi-node submission rolls back all prefixes on quota or invalid mapping",
          "[cbo][cbo_candidate_plan]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto target = memo.InsertLogicalPlan(CandidateConstant(1));
	auto source = memo.GetLogicalGroupExpressions(target)[0];
	auto child = memo.GetChildGroups(source)[0];
	auto groups = memo.GetGroupCount();
	auto expressions = memo.GetExpressionCount();
	auto version = memo.GetVersion();
	SECTION("quota expires after the first new node") {
		SearchBudget budget(*con.context, 1);
		NativeCandidateSink sink(memo, budget);
		REQUIRE_FALSE(sink.InsertPlanCandidate(RuleId(0), source, target, FilteredCandidate(child)));
		REQUIRE(budget.IsExhausted());
		REQUIRE(budget.GetConsumedWork(SearchWork::INSERT) == 1);
		REQUIRE(sink.GetCandidateRecords().empty());
	}
	SECTION("final merge refuses the mapping") {
		SearchBudget budget(*con.context, 100);
		NativeCandidateSink sink(memo, budget);
		REQUIRE_THROWS_WITH(sink.InsertPlanCandidate(RuleId(0), source, target, FilteredCandidate(child), {9}),
		                    Catch::Contains("type-preserving output bijection"));
		REQUIRE(sink.GetCandidateRecords().empty());
	}
	REQUIRE(memo.GetGroupCount() == groups);
	REQUIRE(memo.GetExpressionCount() == expressions);
	REQUIRE(memo.GetVersion() == version);
	REQUIRE(memo.GetLogicalGroupExpressions(target) == vector<GroupExpressionId> {source});
}

TEST_CASE("CBO candidate plans reject forward references and unused expressions", "[cbo][cbo_candidate_plan]") {
	NativeCandidatePlan candidate;
	REQUIRE_THROWS_WITH(candidate.AddExpression(NativeOperatorSnapshot::CaptureOperator(CandidateConstant(2)).snapshot,
	                                            {NativeCandidateInput::NewExpression(CandidateExpressionId(0))}),
	                    Catch::Contains("earlier expression"));
	Memo memo;
	auto target = memo.InsertLogicalPlan(CandidateConstant(1));
	auto source = memo.GetLogicalGroupExpressions(target)[0];
	auto child = memo.GetChildGroups(source)[0];
	candidate.AddExpression(NativeOperatorSnapshot::CaptureOperator(CandidateConstant(2)).snapshot,
	                        {NativeCandidateInput::ExistingGroup(child)});
	candidate.AddExpression(NativeOperatorSnapshot::CaptureOperator(CandidateConstant(3)).snapshot,
	                        {NativeCandidateInput::ExistingGroup(child)});
	auto count = memo.GetGroupCount();
	REQUIRE_THROWS_WITH(memo.InsertEquivalentPlan(target, std::move(candidate)), Catch::Contains("unused expression"));
	REQUIRE(memo.GetGroupCount() == count);
}

TEST_CASE("CBO multi-node submission rolls back after native cancellation and errors", "[cbo][cbo_candidate_plan]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto target = memo.InsertLogicalPlan(CandidateConstant(1));
	auto source = memo.GetLogicalGroupExpressions(target)[0];
	auto child = memo.GetChildGroups(source)[0];
	auto expressions = memo.GetExpressionCount();
	auto groups = memo.GetGroupCount();
	auto version = memo.GetVersion();
	idx_t writes = 0;
	SearchBudget budget(*con.context, 10);
	bool cancel = false;
	SECTION("query cancellation") {
		cancel = true;
	}
	SECTION("native internal error") {
	}
	auto insert = [&]() {
		writes++;
		return true;
	};
	auto checkpoint = [&]() {
		if (writes != 1) {
			return;
		}
		if (cancel) {
			con.Interrupt();
			budget.CheckInterrupt();
		} else {
			throw InternalException("native candidate insertion failure");
		}
	};
	REQUIRE_THROWS_WITH(memo.InsertEquivalentPlan(target, FilteredCandidate(child), {}, insert, checkpoint),
	                    Catch::Contains(cancel ? "Interrupted!" : "native candidate insertion failure"));
	REQUIRE(writes == 1);
	REQUIRE(memo.GetGroupCount() == groups);
	REQUIRE(memo.GetExpressionCount() == expressions);
	REQUIRE(memo.GetVersion() == version);
}
